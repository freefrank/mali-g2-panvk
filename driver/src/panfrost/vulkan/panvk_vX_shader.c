/*
 * Copyright © 2025 Arm Ltd.
 * Copyright © 2021 Collabora Ltd.
 * Copyright © 2019-2026 Google LLC
 *
 * Also derived from anv_pipeline.c which is
 * Copyright © 2015 Intel Corporation
 *
 * SPDX-License-Identifier: MIT
 */

#include <unistd.h>

#include "genxml/gen_macros.h"

#include "panvk_cmd_buffer.h"
#include "panvk_descriptor_set_layout.h"
#include "panvk_device.h"
#include "panvk_instance.h"
#include "panvk_mempool.h"
#include "panvk_nir.h"
#include "panvk_physical_device.h"
#include "panvk_sampler.h"
#include "panvk_shader.h"

#include "spirv/nir_spirv.h"
#include "util/memstream.h"
#include "panvk_g2_trace.h"
#include "util/mesa-blake3.h"
#include "util/shader_stats.h"
#include "util/log.h"
#include "util/u_debug.h"
#include "util/u_dynarray.h"
#include "util/hash_table.h"
#include "util/u_hexdump.h"
#include "util/u_memory.h"
#include "nir_builder.h"
#include "nir_conversion_builder.h"
#include "nir_deref.h"
#include "nir_xfb_info.h"

#include "shader_enums.h"
#include "vk_graphics_state.h"
#include "vk_nir_convert_ycbcr.h"
#include "vk_shader_module.h"
#include "vk_ycbcr_conversion.h"

#include "poly/nir/poly_nir.h"
#include "compiler/bifrost/bifrost_nir.h"
#include "compiler/bifrost/bifrost_compile.h"
#include "compiler/pan_compiler.h"
#include "compiler/pan_nir.h"
#include "pan_shader.h"

#include "compiler/nir/nir_serialize.h"
#include "vk_log.h"
#include "vk_pipeline.h"
#include "vk_pipeline_layout.h"
#include "vk_shader.h"
#include "vk_util.h"

#define FAU_WORD_COUNT pan_g2_fau_slots()

/* PANVK_G2_PROMO_IMM (debug.mesa.panvk.g2.promo.imm, default 8): 64-bit FAU slots the driver's
 * promotions (UBO, BDA, texture size words) leave to the compiler's promoted immediates.
 * Immediates that do not fit stay in the code, so every value is correct. */
static unsigned
g2_promo_imm_slots(void)
{
   return MIN2(pan_g2_promo_imm(), FAU_WORD_COUNT);
}


struct panvk_lower_sysvals_context {
   struct panvk_shader_variant *shader;
   const struct vk_graphics_pipeline_state *state;
#if PAN_ARCH == 15
   bool tile_groups;
   bool zero_dispatch_base;
#endif
};

static bool
panvk_lower_sysvals(nir_builder *b, nir_instr *instr, void *data)
{
   if (instr->type != nir_instr_type_intrinsic)
      return false;

   const struct panvk_lower_sysvals_context *ctx = data;
   nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
   unsigned bit_size = intr->def.bit_size;
   nir_def *val = NULL;
   b->cursor = nir_before_instr(instr);

   switch (intr->intrinsic) {
#if PAN_ARCH == 15
   case nir_intrinsic_load_global_invocation_id: {
      if (!ctx->tile_groups)
         return false;

      /* The raw IDs start at zero. nir_lower_compute_system_values
       * adds the dispatch base outside this expression. Swapping bits
       * above the local ID preserves every lane's workgroup membership.
       */
      b->cursor = nir_after_instr(instr);
      nir_def *x = nir_channel(b, &intr->def, 0);
      nir_def *y = nir_channel(b, &intr->def, 1);
      nir_def *z = nir_channel(b, &intr->def, 2);
      nir_def *mask = load_sysval(b, compute, 32, g2_tile_mask);
      nir_def *diff = nir_ixor(b, nir_ushr_imm(b, x, 2), y);
      nir_def *delta = nir_iand(b, diff, mask);
      val = nir_vec3(b, nir_ixor(b, x, nir_ishl_imm(b, delta, 2)),
                     nir_ixor(b, y, delta), z);
      nir_def_rewrite_uses_after(&intr->def, val);
      return true;
   }
#endif
   case nir_intrinsic_load_base_workgroup_id:
#if PAN_ARCH == 15
      if (ctx->zero_dispatch_base) {
         val = nir_imm_zero(b, intr->def.num_components, bit_size);
         break;
      }
#endif
      val = load_sysval(b, compute, bit_size, base);
      break;
   case nir_intrinsic_load_num_workgroups:
      val = load_sysval(b, compute, bit_size, num_work_groups);
      break;
   case nir_intrinsic_load_workgroup_size:
      val = load_sysval(b, compute, bit_size, local_group_size);
      break;
   case nir_intrinsic_load_viewport_scale:
      val = load_sysval(b, graphics, bit_size, viewport.scale);
      break;
   case nir_intrinsic_load_viewport_offset:
      val = load_sysval(b, graphics, bit_size, viewport.offset);
      break;
   case nir_intrinsic_load_first_vertex:
      val = load_sysval(b, graphics, bit_size, vs.first_vertex);
      break;
   case nir_intrinsic_load_base_instance:
      val = load_sysval(b, graphics, bit_size, vs.base_instance);
      break;
   case nir_intrinsic_load_noperspective_varyings_pan:
      /* TODO: use a VS epilog specialized on constant noperspective_varyings
       * with VK_EXT_graphics_pipeline_libraries and VK_EXT_shader_object */
      assert(b->shader->info.stage == MESA_SHADER_VERTEX);
      val = load_sysval(b, graphics, bit_size, vs.noperspective_varyings);
      break;

#if PAN_ARCH < 9
   case nir_intrinsic_load_raw_vertex_offset:
      val = load_sysval(b, graphics, bit_size, vs.raw_vertex_offset);
      break;
   case nir_intrinsic_load_layer_id:
      assert(b->shader->info.stage == MESA_SHADER_FRAGMENT);
      val = load_sysval(b, graphics, bit_size, layer_id);
      break;
   case nir_intrinsic_load_view_index:
      assert(b->shader->info.stage != MESA_SHADER_COMPUTE);
      if (ctx->state->mv->view_mask == 0)
         val = nir_imm_zero(b, 1, 32);
      else
         val = load_sysval(b, graphics, bit_size, layer_id);
      break;
#else
   case nir_intrinsic_load_view_index:
      if (ctx->state->mv->view_mask == 0) {
         val = nir_imm_zero(b, 1, 32);
         break;
      } else if (b->shader->info.stage == MESA_SHADER_VERTEX) {
         /* On v14+ we have real multiview and view_index comes from a preload
          * in the vertex stage.  On earlier generations, view_index in vertex
          * shaders gets lowered away by nir_lower_multiview() so we should
          * never see it here.
          */
         assert(PAN_ARCH >= 14);
         return false;
      }

      /* For fragment shaders, it's the same as layer_id */
      assert(b->shader->info.stage == MESA_SHADER_FRAGMENT);
      FALLTHROUGH;

   case nir_intrinsic_load_layer_id:
      val = nir_load_frame_arg_pan(b);
      val = nir_extract_u8_imm(b, nir_u2u32(b, val), 0);
      break;
#endif

   case nir_intrinsic_load_draw_id:
#if PAN_ARCH >= 10
      /* The vertex shader of a draw with a geometry shader (panvk_compile_sw_vs()). */
      if (b->shader->info.stage == MESA_SHADER_COMPUTE) {
         val = load_sysval(b, graphics, bit_size, poly.draw_id);
         break;
      }
#endif
      /* Multidraw is supported on v10. */
      if (PAN_ARCH >= 10)
         return false;

      /* TODO: We only implement single-draw direct and indirect draws, so this
       * is sufficient. We'll revisit this when we get around to implementing
       * multidraw. */
      assert(b->shader->info.stage == MESA_SHADER_VERTEX);
      val = nir_imm_int(b, 0);
      break;

   case nir_intrinsic_load_printf_buffer_address:
      val = load_sysval(b, common, bit_size, printf_buffer_address);
      break;

   case nir_intrinsic_load_blend_descriptor_pan: {
      uint32_t loc = nir_intrinsic_base(intr);
      val = load_sysval(b, graphics, bit_size, fs.blend_descs[loc]);
      break;
   }

   case nir_intrinsic_load_input_attachment_target_pan: {
      const struct vk_input_attachment_location_state *ial =
         ctx->state ? ctx->state->ial : NULL;

      if (ial && nir_src_is_const(intr->src[0])) {
         uint32_t index = nir_src_as_uint(intr->src[0]);
         uint32_t depth_idx = ial->depth_att == MESA_VK_ATTACHMENT_NO_INDEX
                                 ? 0
                                 : ial->depth_att + 1;
         uint32_t stencil_idx = ial->stencil_att == MESA_VK_ATTACHMENT_NO_INDEX
                                   ? 0
                                   : ial->stencil_att + 1;
         uint32_t target = ~0;

         if (depth_idx == index || stencil_idx == index) {
            target = PANVK_ZS_ATTACHMENT;
         } else {
            for (unsigned i = 0; i < ial->color_attachment_count; i++) {
               if (ial->color_map[i] == MESA_VK_ATTACHMENT_UNUSED)
                  continue;

               if (ial->color_map[i] + 1 == index) {
                  target = PANVK_COLOR_ATTACHMENT(i);
                  break;
               }
            }
         }

         val = nir_imm_int(b, target);
      } else {
         nir_def *ia_info =
            load_sysval_entry(b, graphics, bit_size, iam, intr->src[0].ssa);

         val = nir_channel(b, ia_info, 0);
      }
      break;
   }

   case nir_intrinsic_load_input_attachment_conv_pan: {
      nir_def *ia_info =
         load_sysval_entry(b, graphics, bit_size, iam, intr->src[0].ssa);

      val = nir_channel(b, ia_info, 1);
      break;
   }

   case nir_intrinsic_load_ro_sink_address_poly:
      val = nir_imm_int64(b, PAN_SHADER_OOB_ADDRESS);
      break;

#if PAN_ARCH >= 10
   case nir_intrinsic_load_vertex_param_buffer_poly:
      val = load_sysval(b, graphics, bit_size, poly.vertex_params);
      break;
   case nir_intrinsic_load_geometry_param_buffer_poly:
      val = load_sysval(b, graphics, bit_size, poly.geometry_params);
      break;
   case nir_intrinsic_load_tess_param_buffer_poly:
      val = load_sysval(b, graphics, bit_size, poly.tess_params);
      break;
   case nir_intrinsic_load_rasterization_stream:
      val = load_sysval(b, graphics, bit_size, poly.rasterization_stream);
      break;
   case nir_intrinsic_load_provoking_last:
      val = load_sysval(b, graphics, bit_size, poly.provoking_vertex);
      break;
   case nir_intrinsic_load_stat_query_address_poly:
      /* No pipeline statistics yet */
      val = nir_imm_int64(b, PAN_SHADER_OOB_ADDRESS);
      break;
#endif

   default:
      return false;
   }

   assert(val->num_components == intr->def.num_components);

   b->cursor = nir_after_instr(instr);
   nir_def_rewrite_uses(&intr->def, val);
   return true;
}

#if PAN_ARCH < 9
static bool
lower_gl_pos_layer_writes(nir_builder *b, nir_instr *instr, void *data)
{
   if (instr->type != nir_instr_type_intrinsic)
      return false;

   nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);

   if (intr->intrinsic != nir_intrinsic_copy_deref)
      return false;

   nir_variable *dst_var = nir_intrinsic_get_var(intr, 0);
   nir_variable *src_var = nir_intrinsic_get_var(intr, 1);

   if (!dst_var || dst_var->data.mode != nir_var_shader_out || !src_var ||
       src_var->data.mode != nir_var_shader_temp)
      return false;

   if (dst_var->data.location == VARYING_SLOT_LAYER) {
      /* We don't really write the layer, we just make sure primitives are
       * discarded if gl_Layer doesn't match the layer passed to the draw.
       */
      b->cursor = nir_instr_remove(instr);
      return true;
   }

   if (dst_var->data.location == VARYING_SLOT_POS) {
      nir_variable *temp_layer_var = data;
      nir_variable *temp_pos_var = src_var;

      b->cursor = nir_before_instr(instr);
      nir_def *layer = nir_load_var(b, temp_layer_var);
      nir_def *pos = nir_load_var(b, temp_pos_var);
      nir_def *inf_pos = nir_imm_vec4(b, INFINITY, INFINITY, INFINITY, 1.0f);
      nir_def *ref_layer = load_sysval(b, graphics, 32, layer_id);

      nir_store_var(b, temp_pos_var,
                    nir_bcsel(b, nir_ieq(b, layer, ref_layer), pos, inf_pos),
                    0xf);
      return true;
   }

   return false;
}

static bool
lower_layer_writes(nir_shader *nir)
{
   if (nir->info.stage == MESA_SHADER_FRAGMENT)
      return false;

   nir_variable *temp_layer_var = NULL;
   bool has_layer_var = false;

   nir_foreach_variable_with_modes(var, nir,
                                   nir_var_shader_out | nir_var_shader_temp) {
      if (var->data.mode == nir_var_shader_out &&
          var->data.location == VARYING_SLOT_LAYER)
         has_layer_var = true;

      if (var->data.mode == nir_var_shader_temp &&
          var->data.location == VARYING_SLOT_LAYER)
         temp_layer_var = var;
   }

   if (!has_layer_var)
      return false;

   assert(temp_layer_var);

   return nir_shader_instructions_pass(nir, lower_gl_pos_layer_writes,
                                       nir_metadata_control_flow,
                                       temp_layer_var);
}
#endif

#if PAN_ARCH >= 10
/* There is one viewport, so the only index an application may write is 0: writes go nowhere and a
 * fragment shader reads 0. */
static bool
lower_viewport_index(nir_shader *nir)
{
   const bool fs = nir->info.stage == MESA_SHADER_FRAGMENT;
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_builder b = nir_builder_at(nir_before_impl(impl));
   bool progress = false;

   nir_foreach_variable_with_modes_safe(var, nir, fs ? nir_var_shader_in : nir_var_shader_out) {
      if (var->data.location != VARYING_SLOT_VIEWPORT)
         continue;
      var->data.mode = nir_var_shader_temp;
      var->data.location = 0;
      if (fs)
         nir_store_var(&b, var, nir_imm_int(&b, 0), 1);
      progress = true;
   }
   if (progress)
      nir_fixup_deref_modes(nir);
   return nir_progress(progress, impl, nir_metadata_control_flow);
}

static bool
mark_all_access_non_uniform(nir_builder *b, nir_instr *instr, void *data)
{
   switch (instr->type) {
   case nir_instr_type_tex: {
      nir_tex_instr *tex = nir_instr_as_tex(instr);

      for (unsigned i = 0; i < tex->num_srcs; i++) {
         switch (tex->src[i].src_type) {
         case nir_tex_src_texture_offset:
         case nir_tex_src_texture_handle:
            tex->texture_non_uniform = true;
            break;

         case nir_tex_src_sampler_offset:
         case nir_tex_src_sampler_handle:
            tex->sampler_non_uniform = true;
            break;

         default:
            break;
         }
      }

      return true;
   }
   case nir_instr_type_intrinsic: {
      nir_intrinsic_instr *intrin = nir_instr_as_intrinsic(instr);

      switch (intrin->intrinsic) {
      case nir_intrinsic_load_ubo:
      case nir_intrinsic_load_ssbo:
      case nir_intrinsic_store_ssbo:
      case nir_intrinsic_ssbo_atomic:
      case nir_intrinsic_ssbo_atomic_swap:
      case nir_intrinsic_image_load:
      case nir_intrinsic_image_sparse_load:
      case nir_intrinsic_image_store:
      case nir_intrinsic_image_atomic:
      case nir_intrinsic_image_atomic_swap:
      case nir_intrinsic_image_size:
      case nir_intrinsic_image_samples:
      case nir_intrinsic_image_deref_load:
      case nir_intrinsic_image_deref_sparse_load:
      case nir_intrinsic_image_deref_store:
      case nir_intrinsic_image_deref_atomic:
      case nir_intrinsic_image_deref_atomic_swap:
      case nir_intrinsic_image_deref_levels:
      case nir_intrinsic_image_deref_size:
      case nir_intrinsic_image_deref_samples:
      case nir_intrinsic_image_deref_samples_identical:
         nir_intrinsic_set_access(
            intrin, nir_intrinsic_access(intrin) | ACCESS_NON_UNIFORM);
         return true;
      default:
         return false;
      }
   }
   default:
      return false;
   }
}
#endif

#if PAN_ARCH == 15
/* Check the entire deref tree before changing the layout. In particular, a
 * pointer cast or a copy of a whole row could observe the original stride.
 */
static bool
g2_wls_private_rows(nir_deref_instr *deref, unsigned depth)
{
   nir_foreach_use_including_if(src, &deref->def) {
      if (nir_src_is_if(src))
         return false;

      nir_instr *use = nir_src_use_instr(src);
      if (depth == 2) {
         if (use->type != nir_instr_type_intrinsic)
            return false;
         nir_intrinsic_instr *intr = nir_instr_as_intrinsic(use);
         if ((intr->intrinsic != nir_intrinsic_load_deref &&
              intr->intrinsic != nir_intrinsic_store_deref) ||
             src != &intr->src[0])
            return false;
         continue;
      }

      if (use->type != nir_instr_type_deref)
         return false;
      nir_deref_instr *array = nir_instr_as_deref(use);
      if (array->deref_type != nir_deref_type_array ||
          src != &array->parent)
         return false;

      if (depth == 0) {
         nir_intrinsic_instr *idx =
            nir_def_as_intrinsic_or_null(array->arr.index.ssa);
         if (!idx || idx->intrinsic != nir_intrinsic_load_local_invocation_index)
            return false;
      }
      if (!g2_wls_private_rows(array, depth + 1))
         return false;
   }
   return true;
}

/* Thread-private arrays laid out as shared T a[lanes][items] give a wave
 * strided accesses to each item. Exchange the dimensions so adjacent lanes
 * access adjacent words. This preserves both the size and the alignment.
 */
static bool
g2_transpose_wls(nir_shader *nir)
{
   if (nir->info.stage != MESA_SHADER_COMPUTE ||
       nir->info.shared_memory_explicit_layout || nir->info.workgroup_size_variable)
      return false;

   nir_variable *var = NULL;
   nir_foreach_variable_with_modes(v, nir, nir_var_mem_shared) {
      if (var)
         return false;
      var = v;
   }
   if (!var || var->data.aliased_shared_memory ||
       var->constant_initializer || var->pointer_initializer ||
       !glsl_type_is_array_of_arrays(var->type))
      return false;

   const struct glsl_type *row = glsl_get_array_element(var->type);
   const struct glsl_type *elem = glsl_get_array_element(row);
   unsigned lanes = glsl_get_length(var->type), items = glsl_get_length(row);
   if (lanes != nir_static_workgroup_size(nir) || lanes < 2 || items < 2 ||
       glsl_get_explicit_stride(var->type) || glsl_get_explicit_stride(row) ||
       !glsl_type_is_scalar(elem) || glsl_get_bit_size(elem) != 32)
      return false;

   nir_foreach_function_impl(impl, nir) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_deref)
               continue;
            nir_deref_instr *deref = nir_instr_as_deref(instr);
            if (deref->deref_type == nir_deref_type_var &&
                deref->var == var && !g2_wls_private_rows(deref, 0))
               return false;
         }
      }
   }

   var->type = glsl_array_type(glsl_array_type(elem, lanes, 0), items, 0);
   nir_foreach_function_impl(impl, nir) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr_safe(instr, block) {
            if (instr->type != nir_instr_type_deref)
               continue;
            nir_deref_instr *leaf = nir_instr_as_deref(instr);
            if (leaf->deref_type != nir_deref_type_array ||
                leaf->type != elem || nir_deref_instr_get_variable(leaf) != var)
               continue;

            nir_deref_instr *outer = nir_deref_instr_parent(leaf);
            nir_builder b = nir_builder_at(nir_before_instr(instr));
            nir_deref_instr *base = nir_build_deref_var(&b, var);
            nir_deref_instr *item = nir_build_deref_array(&b, base, leaf->arr.index.ssa);
            nir_deref_instr *lane = nir_build_deref_array(&b, item, outer->arr.index.ssa);
            nir_def_rewrite_uses(&leaf->def, &lane->def);
         }
      }
      nir_progress(true, impl, nir_metadata_control_flow);
   }
   nir_remove_dead_derefs(nir);
   return true;
}
#endif

static void
shared_type_info(const struct glsl_type *type, unsigned *size, unsigned *align)
{
   assert(glsl_type_is_vector_or_scalar(type));

   uint32_t comp_size =
      glsl_type_is_boolean(type) ? 4 : glsl_get_bit_size(type) / 8;
   unsigned length = glsl_get_vector_elements(type);
   *size = comp_size * length, *align = comp_size * (length == 3 ? 4 : length);
}

static inline nir_address_format
panvk_buffer_ubo_addr_format(VkPipelineRobustnessBufferBehaviorEXT robustness)
{
   switch (robustness) {
   case VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_DISABLED_EXT:
   case VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_ROBUST_BUFFER_ACCESS_EXT:
   case VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_ROBUST_BUFFER_ACCESS_2_EXT:
      return PAN_ARCH < 9 ? nir_address_format_32bit_index_offset
                           : nir_address_format_vec2_index_32bit_offset;
   default:
      UNREACHABLE("Invalid robust buffer access behavior");
   }
}

/* A null SSBO (nullDescriptor) is address 0 with size 0 before v9: only the bounds-checked address
 * format keeps accesses through it off address 0, so it is used whenever null descriptors are. */
static inline VkPipelineRobustnessBufferBehaviorEXT
panvk_ssbo_robustness(const struct vk_pipeline_robustness_state *rs)
{
   if (PAN_ARCH < 9 && rs->null_storage_buffer_descriptor &&
       rs->storage_buffers == VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_DISABLED_EXT)
      return VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_ROBUST_BUFFER_ACCESS_EXT;
   return rs->storage_buffers;
}

static inline nir_address_format
panvk_buffer_ssbo_addr_format(VkPipelineRobustnessBufferBehaviorEXT robustness)
{
   switch (robustness) {
   case VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_DISABLED_EXT:
      return PAN_ARCH < 9 ? nir_address_format_64bit_global_32bit_offset
                           : nir_address_format_vec2_index_32bit_offset;
   case VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_ROBUST_BUFFER_ACCESS_EXT:
   case VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_ROBUST_BUFFER_ACCESS_2_EXT:
      return PAN_ARCH < 9 ? nir_address_format_64bit_bounded_global
                           : nir_address_format_vec2_index_32bit_offset;
   default:
      UNREACHABLE("Invalid robust buffer access behavior");
   }
}

/* The vertex streams a geometry shader emits on, from its EmitStreamVertex/EndStreamPrimitive
 * themselves: nir->info.gs.active_stream_mask is not gathered yet where this is needed. */
static unsigned
gs_stream_mask(nir_shader *nir)
{
   unsigned mask = 1;
   nir_foreach_function_impl(impl, nir) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
            switch (intr->intrinsic) {
            case nir_intrinsic_emit_vertex:
            case nir_intrinsic_end_primitive:
            case nir_intrinsic_emit_vertex_with_counter:
            case nir_intrinsic_end_primitive_with_counter:
               mask |= 1u << nir_intrinsic_stream_id(intr);
               break;
            default:
               break;
            }
         }
      }
   }
   return mask;
}

static const nir_shader_compiler_options *
panvk_get_nir_options(UNUSED struct vk_physical_device *vk_pdev,
                      mesa_shader_stage stage,
                      UNUSED const struct vk_pipeline_robustness_state *rs)
{
   return pan_get_nir_shader_compiler_options(PAN_ARCH, stage, false);
}

static struct spirv_to_nir_options
panvk_get_spirv_options(struct vk_physical_device *vk_pdev,
                        UNUSED mesa_shader_stage stage,
                        const struct vk_pipeline_robustness_state *rs)
{
   /* PAN_G2_MEDIUMP: RelaxedPrecision ALU in 16 bits, as the vendor driver does. */
   const bool g2_mediump =
      PAN_ARCH == 15 &&
      (pan_g2_mediump() & (stage == MESA_SHADER_FRAGMENT ? 1 : 2));

   return (struct spirv_to_nir_options){
      .mediump_16bit_alu = g2_mediump,
      .ubo_addr_format = panvk_buffer_ubo_addr_format(rs->uniform_buffers),
      .ssbo_addr_format = panvk_buffer_ssbo_addr_format(panvk_ssbo_robustness(rs)),
      .phys_ssbo_addr_format = nir_address_format_64bit_global,
      .shared_addr_format = nir_address_format_32bit_offset,
      .min_ubo_alignment = 16,
      .min_ssbo_alignment = vk_pdev->properties.minStorageBufferOffsetAlignment,
      .debug_info = pan_want_debug_info(PAN_ARCH),
   };
}

static void
panvk_preprocess_nir(struct vk_physical_device *vk_pdev,
                     nir_shader *nir,
                     UNUSED const struct vk_pipeline_robustness_state *rs)
{
   struct panvk_physical_device *pdev = to_panvk_physical_device(vk_pdev);

   /* Lower mediump temporary vars before NIR has the chance to screw it up
    * and delete the mediump information.  On the old back-end, this might be
    * a performance regression because of all the extra f2f it may insert but
    * Kraid is good enough at fusing float conversions into other ALU ops that
    * it doesn't really matter.
    */
   if (pan_use_kraid(PAN_ARCH, nir->info.stage, nir->info.internal)) {
      NIR_PASS(_, nir, nir_lower_mediump_vars,
               nir_var_shader_temp | nir_var_function_temp);
   }

#if PAN_ARCH >= 10
   NIR_PASS(_, nir, lower_viewport_index);
#endif

   /* Ensure to regroup output variables at the same location */
   if (nir->info.stage == MESA_SHADER_FRAGMENT)
      NIR_PASS(_, nir, nir_opt_vectorize_io_vars, nir_var_shader_out);

   NIR_PASS(_, nir, nir_lower_io_vars_to_temporaries,
            nir_shader_get_entrypoint(nir), nir_var_shader_out);

#if PAN_ARCH < 9
   /* This needs to be done just after the io_to_temporaries pass, because we
    * rely on out temporaries to collect the final layer_id value.
    */
   NIR_PASS(_, nir, lower_layer_writes);
#endif

   NIR_PASS(_, nir, nir_lower_global_vars_to_local);
   NIR_PASS(_, nir, nir_split_var_copies);

   NIR_PASS(_, nir, nir_opt_copy_prop_vars);
   NIR_PASS(_, nir, nir_opt_combine_stores, nir_var_all);
   NIR_PASS(_, nir, nir_opt_loop);

   NIR_PASS(_, nir, nir_opt_barrier_modes);
   NIR_PASS(_, nir, nir_opt_acquire_release_barriers, SCOPE_DEVICE);

   /* Do texture lowering here. We need to lower texture stuff
    * now, before we call panvk_per_arch(nir_lower_descriptors)() because some
    * of the texture lowering generates nir_texop_txs which we handle as part
    * of descriptor lowering.
    *
    * TODO: We really should be doing this in common code, not duplicated in
    * panvk. In order to do that, we need to rework the panfrost compile
    * flow to look more like the Intel flow:
    *
    *  1. Compile SPIR-V to NIR and maybe do a tiny bit of lowering that needs
    *     to be done really early.
    *
    *  2. pan_preprocess_nir: Does common lowering and runs the optimization
    *     loop.  Nothing here should be API-specific.
    *
    *  3. Do additional lowering in panvk
    *
    *  4. pan_postprocess_nir: Does final lowering and runs the optimization
    *     loop again.  This can happen as part of the final compile.
    *
    * This would give us a better place to do panvk-specific lowering.
    */
   NIR_PASS(_, nir, nir_lower_system_values);

#if PAN_ARCH == 15
   /* Match the index before it is expanded into local ID arithmetic. */
   if (pan_g2_bda_push() & BITFIELD_BIT(6))
      NIR_PASS(_, nir, g2_transpose_wls);
#endif

   nir_lower_compute_system_values_options options = {
      .has_base_workgroup_id = true,
      .shuffle_local_ids_for_quad_derivatives = true,
   };

   NIR_PASS(_, nir, nir_lower_compute_system_values, &options);

   if (nir->info.stage == MESA_SHADER_FRAGMENT)
      NIR_PASS(_, nir, nir_lower_wpos_center);

   assert(pdev->kmod.dev->props.shader_present != 0);
   uint64_t core_max_id =
      util_last_bit(pdev->kmod.dev->props.shader_present) - 1;
   NIR_PASS(_, nir, nir_inline_sysval, nir_intrinsic_load_core_max_id_arm,
            core_max_id);

   pan_preprocess_nir(nir, PAN_ARCH);
}

/* Alpha-to-coverage is known to be off for every draw with the pipeline this state is from
 * (PAN_G2_NO_ATEST bit 2). */
static bool
g2_state_a2c_off(const struct vk_graphics_pipeline_state *state)
{
   return state && state->ms && !state->ms->alpha_to_coverage_enable &&
          !BITSET_TEST(state->dynamic, MESA_VK_DYNAMIC_MS_ALPHA_TO_COVERAGE_ENABLE);
}

static bool
g2_early_zs_state(const struct vk_graphics_pipeline_state *state)
{
   return g2_state_a2c_off(state) &&
          state->ms->rasterization_samples == VK_SAMPLE_COUNT_1_BIT &&
          !BITSET_TEST(state->dynamic, MESA_VK_DYNAMIC_MS_RASTERIZATION_SAMPLES);
}

static bool
g2_early_zs(const nir_shader *nir, const struct vk_graphics_pipeline_state *state)
{
   const struct shader_info *info = &nir->info;

   return PAN_ARCH == 15 && (pan_g2_no_atest() & 16) &&
          (info->outputs_written & BITFIELD64_BIT(FRAG_RESULT_DEPTH)) &&
          (info->fs.uses_discard || (pan_g2_no_atest() & 32)) &&
          g2_early_zs_state(state) &&
          !info->fs.early_fragment_tests && !info->fs.post_depth_coverage &&
          !info->fs.sample_mask_in_declared && !info->fs.uses_sample_shading &&
          !info->fs.pixel_interlock_ordered && !info->fs.pixel_interlock_unordered &&
          !info->fs.sample_interlock_ordered && !info->fs.sample_interlock_unordered &&
          !info->writes_memory && !info->outputs_read && !info->fs.uses_fbfetch_output &&
          !info->uses_wide_subgroup_intrinsics && !info->uses_control_barrier &&
          !info->uses_memory_barrier;
}

static void
panvk_hash_state(struct vk_physical_device *device,
                 const struct vk_graphics_pipeline_state *state,
                 const struct vk_features *enabled_features,
                 VkShaderStageFlags stages, blake3_hash blake3_out)
{
   struct mesa_blake3 blake3_ctx;
   _mesa_blake3_init(&blake3_ctx);

   if (state != NULL) {
      /* This doesn't impact the shader compile but it does go in the
       * panvk_shader and gets [de]serialized along with the binary so
       * we need to hash it.
       */
      bool sample_shading_enable =
         state->ms && state->ms->sample_shading_enable;
      _mesa_blake3_update(&blake3_ctx, &sample_shading_enable,
                          sizeof(sample_shading_enable));

      _mesa_blake3_update(&blake3_ctx, &state->mv->view_mask,
                          sizeof(state->mv->view_mask));

      if (state->ial)
         _mesa_blake3_update(&blake3_ctx, state->ial, sizeof(*state->ial));

      if (PAN_ARCH == 15 && (pan_g2_no_atest() & 16)) {
         const bool early_zs = g2_early_zs_state(state);
         _mesa_blake3_update(&blake3_ctx, &early_zs, sizeof(early_zs));
      }

      if (pan_g2_no_atest() & 4) {
         bool a2c_off = g2_state_a2c_off(state);
         _mesa_blake3_update(&blake3_ctx, &a2c_off, sizeof(a2c_off));
      }
   }

   _mesa_blake3_final(&blake3_ctx, blake3_out);
}

#if PAN_ARCH >= 9
static bool
valhall_pack_buf_idx(nir_builder *b, nir_instr *instr, UNUSED void *data)
{
   if (instr->type != nir_instr_type_intrinsic)
      return false;

   nir_intrinsic_instr *intrin = nir_instr_as_intrinsic(instr);
   unsigned index_src;

   switch (intrin->intrinsic) {
   case nir_intrinsic_load_ubo:
   case nir_intrinsic_load_ssbo:
   case nir_intrinsic_ssbo_atomic:
   case nir_intrinsic_ssbo_atomic_swap:
      index_src = 0;
      break;

   case nir_intrinsic_store_ssbo:
      index_src = 1;
      break;

   default:
      return false;
   }

   nir_def *index = intrin->src[index_src].ssa;

   /* The descriptor lowering pass can add UBO loads, and those already have the
    * right index format. */
   if (index->num_components == 1)
      return false;

   b->cursor = nir_before_instr(&intrin->instr);

   /* The valhall backend expects nir_address_format_32bit_index_offset,
    * but address mode is nir_address_format_vec2_index_32bit_offset to allow
    * us to store the array size, set and index without losing information
    * while walking the descriptor deref chain (needed to do a bound check on
    * the array index when we reach the end of the chain).
    * Turn it back to nir_address_format_32bit_index_offset after IOs
    * have been lowered. */
   nir_def *packed_index =
      nir_iadd(b, nir_channel(b, index, 0), nir_channel(b, index, 1));
   nir_src_rewrite(&intrin->src[index_src], packed_index);
   return true;
}
#endif

static bool
is_robust_ssbo_intr(const nir_intrinsic_instr *intr, UNUSED const void *data)
{
   switch (intr->intrinsic) {
   case nir_intrinsic_store_ssbo:
   case nir_intrinsic_ssbo_atomic:
   case nir_intrinsic_ssbo_atomic_swap:
      return true;
   default:
      return false;
   }
}

static bool
valhall_lower_get_ssbo_size(struct nir_builder *b,
                            nir_intrinsic_instr *intr, void *data)
{
   if (intr->intrinsic != nir_intrinsic_get_ssbo_size)
      return false;

   b->cursor = nir_before_instr(&intr->instr);

   nir_def *res_handle = nir_channel(b, intr->src[0].ssa, 0);
   nir_def *table_idx = nir_ushr_imm(b, res_handle, 24);
   nir_def *res_idx = nir_iand_imm(b, res_handle, BITFIELD_MASK(24));
   nir_def *res_table = nir_ior_imm(b, table_idx, pan_res_handle(62, 0));
   nir_def *buf_idx = nir_iadd(b, res_idx, nir_channel(b, intr->src[0].ssa, 1));
   nir_def *desc_offset = nir_imul_imm(b, buf_idx, PANVK_DESCRIPTOR_SIZE);
   nir_def *size = nir_load_ubo(
      b, 1, 32, res_table, nir_iadd_imm(b, desc_offset, 4), .range = ~0u,
      .align_mul = PANVK_DESCRIPTOR_SIZE, .align_offset = 4);

   nir_def_replace(&intr->def, size);
   return true;
}

static bool
collect_push_constant(struct nir_builder *b, nir_intrinsic_instr *intr,
                      void *data)
{
   if (intr->intrinsic != nir_intrinsic_load_push_constant)
      return false;

   struct panvk_shader_variant *shader = data;
   uint32_t base = nir_intrinsic_base(intr);
   bool is_sysval = base >= SYSVALS_PUSH_CONST_BASE;
   uint32_t offset, size;

   if (is_sysval)
      base -= SYSVALS_PUSH_CONST_BASE;

   /* If the offset is dynamic, we need to flag [base:base+range] as used, to
    * allow global mem access. */
   if (!nir_src_is_const(intr->src[0])) {
      offset = base;
      size = nir_intrinsic_range(intr);

      /* Flag the push_uniforms sysval as needed if we have an indirect offset.
       */
      shader_use_sysval(shader, common, push_uniforms);
   } else {
      offset = base + nir_src_as_uint(intr->src[0]);
      size = (intr->def.bit_size / 8) * intr->def.num_components;
   }

   if (is_sysval)
      shader_use_sysval_range(shader, offset, size);
   else
      shader_use_push_const_range(shader, offset, size);

   return true;
}

static bool
move_push_constant(struct nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   if (intr->intrinsic != nir_intrinsic_load_push_constant)
      return false;

   struct panvk_shader_variant *shader = data;
   unsigned base = nir_intrinsic_base(intr);
   bool is_sysval = base >= SYSVALS_PUSH_CONST_BASE;

   if (is_sysval)
      base -= SYSVALS_PUSH_CONST_BASE;

   b->cursor = nir_before_instr(&intr->instr);

   if (nir_src_is_const(intr->src[0])) {
      unsigned offset = base + nir_src_as_uint(intr->src[0]);

      /* We place the sysvals first, and then comes the user push constants.
       * We do that so we always have the blend constants at offset 0 for
       * blend shaders. */
      if (is_sysval)
         offset = shader_remapped_sysval_offset(shader, offset);
      else
         offset = shader_remapped_push_const_offset(shader, offset);

      nir_src_rewrite(&intr->src[0], nir_imm_int(b, offset));

      /* We always set the range/base to zero, to make sure no pass is using it
       * after that point. */
      nir_intrinsic_set_base(intr, 0);
      nir_intrinsic_set_range(intr, 0);
   } else {
      /* We don't use load_sysval() on purpose, because it would set
       * .base=SYSVALS_PUSH_CONST_BASE, and we're supposed to force a base of
       * zero in this pass. */
      unsigned push_const_buf_offset = shader_remapped_sysval_offset(
         shader, sysval_offset(common, push_uniforms));
      nir_def *push_const_buf = nir_load_push_constant(
         b, 1, 64, nir_imm_int(b, push_const_buf_offset));
      unsigned push_const_offset = is_sysval ?
         shader_remapped_sysval_offset(shader, base) :
         shader_remapped_push_const_offset(shader, base);
      nir_def *offset = nir_iadd_imm(b, intr->src[0].ssa, push_const_offset);
      unsigned align = nir_combined_align(nir_intrinsic_align_mul(intr),
                                          nir_intrinsic_align_offset(intr));

      /* We assume an alignment of 64-bit max for packed push-constants. */
      align = MIN2(align, FAU_WORD_SIZE);
      nir_def *value = nir_load_global(
         b, intr->def.num_components, intr->def.bit_size,
         nir_iadd(b, push_const_buf, nir_u2u64(b, offset)), .align_mul = align);

      nir_def_replace(&intr->def, value);
   }

   return true;
}

static void
lower_load_push_consts(nir_shader *nir, struct panvk_shader_variant *shader)
{
   /* Before we lower load_push_constant()s with a dynamic offset to global
    * loads, we want to run a few optimization passes to get rid of offset
    * calculation involving only constant values. */
   bool progress = false;
   do {
      progress = false;
      NIR_PASS(progress, nir, nir_opt_copy_prop);
      NIR_PASS(progress, nir, nir_opt_remove_phis);
      NIR_PASS(progress, nir, nir_opt_dce);
      NIR_PASS(progress, nir, nir_opt_dead_cf);
      NIR_PASS(progress, nir, nir_opt_cse);

      pan_nir_keep_uniform_ifs(nir);
      nir_opt_peephole_select_options peephole_select_options = {
         .limit = pan_nir_select_limit(nir, PAN_ARCH),
         .expensive_alu_ok = true,
      };
      NIR_PASS(progress, nir, nir_opt_peephole_select, &peephole_select_options);
      NIR_PASS(progress, nir, nir_opt_algebraic);
      NIR_PASS(progress, nir, nir_opt_constant_folding);
   } while (progress);

   /* We always reserve the 4 blend constant words for fragment shaders,
    * because we don't know the blend configuration at this point, and
    * we might end up with a blend shader reading those blend constants. */
   if (nir->info.stage == MESA_SHADER_FRAGMENT) {
      /* We rely on blend constants being placed first and covering 4 words. */
      STATIC_ASSERT(
         offsetof(struct panvk_graphics_sysvals, blend.constants) == 0 &&
         sizeof(((struct panvk_graphics_sysvals *)NULL)->blend.constants) ==
            16);

      shader_use_sysval(shader, graphics, blend.constants);
   }

   progress = false;
   NIR_PASS(progress, nir, nir_shader_intrinsics_pass, collect_push_constant,
            nir_metadata_all, shader);

   /* Some load_push_constant instructions might be eliminated after
    * scalarization+dead-code-elimination. Since these pass happen in
    * bifrost_compile(), we can't run the push_constant packing after the
    * optimization took place, so let's just have our own FAU count instead
    * of using info.fau.end to make it consistent with the
    * used_{sysvals,push_consts} bitmaps, even if it sometimes implies loading
    * more than we really need. Doing that also takes into account the fact
    * blend constants are never loaded from the fragment shader, but might be
    * needed in the blend shader. */
   shader->fau.sysval_count = BITSET_COUNT(shader->fau.used_sysvals);
   /* 32 FAUs (256 bytes) are reserved for API push constants */
   assert(shader->fau.sysval_count <= 64 - 32 &&
          "too many sysval FAUs");
   shader->fau.total_count =
      shader->fau.sysval_count + BITSET_COUNT(shader->fau.used_push_consts);
   assert(shader->fau.total_count <= FAU_WORD_COUNT &&
          "asking for more FAUs than the hardware has to offer");

   if (!progress)
      return;

   NIR_PASS(_, nir, nir_shader_intrinsics_pass, move_push_constant,
            nir_metadata_control_flow, shader);
}

#if PAN_ARCH == 15
/* PAN_G2_BDA_PUSH: like the vendor driver, keep constants read through a
 * 64-bit user push constant pointer at a constant offset (Xenia/DXC
 * RawBufferLoad(ptr + imm)) in FAU words instead of a per-thread global load.
 * The pointer value is known when the draw is recorded, so the command stream
 * copies the words from memory into the FAU buffer right before the draw.
 * Runs after lower_load_push_consts(), so load_push_constant offsets are
 * already final FAU byte offsets.
 *
 * Bits: 0 fragment shaders, 1 vertex shaders, 2 also loads inside control
 * flow, 3 drop the range check on those.
 *
 * A promoted load is read by the command stream for every draw, whether or
 * not the shader would have reached it. A load inside control flow is only
 * promoted when its bytes lie between the first and the last byte the shader
 * reads unconditionally through the same pointer: those bytes belong to the
 * same buffer, so the read cannot fault where the shader would not have.
 * Bit 3 promotes every such load (measurement only).
 *
 * Shaders that write memory are left alone, their loads may see the writes. */
struct g2_promo_load {
   nir_intrinsic_instr *intr;
   uint32_t key; /* ptr_word << 16 | 32-bit word offset */
   bool cf;
};

static char g2_promo_first_fail[64];

/* FAU byte offset of a 32-bit component of a load_push_constant, or -1. */
static int
g2_push_word_off(nir_scalar s)
{
   if (s.def->bit_size != 32 || !nir_scalar_is_intrinsic(s) ||
       nir_scalar_intrinsic_op(s) != nir_intrinsic_load_push_constant)
      return -1;
   nir_intrinsic_instr *pc = nir_def_as_intrinsic(s.def);
   if (!nir_src_is_const(pc->src[0]))
      return -1;
   return nir_intrinsic_base(pc) + nir_src_as_uint(pc->src[0]) + s.comp * 4;
}

static int
g2_promo_cmp_u32(const void *a, const void *b)
{
   const uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
   return x < y ? -1 : x > y;
}

static bool
g2_promo_match(const struct panvk_shader_variant *shader,
               nir_intrinsic_instr *intr, bool allow_cf, uint32_t *key,
               unsigned *why)
{
   if (intr->intrinsic != nir_intrinsic_load_global &&
       intr->intrinsic != nir_intrinsic_load_global_constant)
      return false;

   *why = 1;
   if (intr->def.bit_size != 32 || intr->def.num_components > 4)
      return false;
   if (nir_intrinsic_access(intr) & (ACCESS_VOLATILE | ACCESS_COHERENT))
      return false;

   *why = 2;
   if (!allow_cf &&
       intr->instr.block->cf_node.parent->type != nir_cf_node_function)
      return false;

   nir_scalar s = nir_get_scalar(intr->src[0].ssa, 0);
   uint64_t off = 0;
   for (unsigned depth = 0; depth < 4; depth++) {
      s = nir_scalar_chase_movs(s);
      if (!nir_scalar_is_alu(s) || nir_scalar_alu_op(s) != nir_op_iadd)
         break;
      nir_scalar x = nir_scalar_chase_alu_src(s, 0);
      nir_scalar y = nir_scalar_chase_alu_src(s, 1);
      if (nir_scalar_is_const(y)) {
         off += nir_scalar_as_uint(y);
         s = x;
      } else if (nir_scalar_is_const(x)) {
         off += nir_scalar_as_uint(x);
         s = y;
      } else {
         *why = 3;
         return false;
      }
   }

   /* The pointer may be one 64-bit push constant, or two 32-bit halves of
    * one put back together (possibly from two separate loads). */
   int fau_off;
   if (nir_scalar_is_alu(s) &&
       (nir_scalar_alu_op(s) == nir_op_pack_64_2x32_split ||
        nir_scalar_alu_op(s) == nir_op_pack_64_2x32)) {
      nir_scalar lo, hi;
      if (nir_scalar_alu_op(s) == nir_op_pack_64_2x32_split) {
         lo = nir_scalar_chase_movs(nir_scalar_chase_alu_src(s, 0));
         hi = nir_scalar_chase_movs(nir_scalar_chase_alu_src(s, 1));
      } else {
         nir_alu_instr *alu = nir_def_as_alu(s.def);
         lo = nir_scalar_chase_movs(
            nir_get_scalar(alu->src[0].src.ssa, alu->src[0].swizzle[0]));
         hi = nir_scalar_chase_movs(
            nir_get_scalar(alu->src[0].src.ssa, alu->src[0].swizzle[1]));
      }
      /* The constant offset may have been added to the low half only, the
       * carry dropped because the add cannot wrap. */
      for (unsigned depth = 0; depth < 4; depth++) {
         if (!nir_scalar_is_alu(lo) || nir_scalar_alu_op(lo) != nir_op_iadd)
            break;
         nir_scalar x = nir_scalar_chase_movs(nir_scalar_chase_alu_src(lo, 0));
         nir_scalar y = nir_scalar_chase_movs(nir_scalar_chase_alu_src(lo, 1));
         if (nir_scalar_is_const(y)) {
            off += (uint32_t)nir_scalar_as_uint(y);
            lo = x;
         } else if (nir_scalar_is_const(x)) {
            off += (uint32_t)nir_scalar_as_uint(x);
            lo = y;
         } else {
            break;
         }
      }
      *why = 5;
      const int lo_off = g2_push_word_off(lo), hi_off = g2_push_word_off(hi);
      if (lo_off < 0 || hi_off != lo_off + 4) {
         if (g2_promo_first_fail[0] == 0) {
            snprintf(g2_promo_first_fail, sizeof(g2_promo_first_fail),
                     "lo%d:%s hi%d:%s", lo_off,
                     nir_scalar_is_alu(lo) ? nir_op_infos[nir_scalar_alu_op(lo)].name :
                     nir_scalar_is_intrinsic(lo) ? nir_intrinsic_infos[nir_scalar_intrinsic_op(lo)].name : "o",
                     hi_off,
                     nir_scalar_is_alu(hi) ? nir_op_infos[nir_scalar_alu_op(hi)].name :
                     nir_scalar_is_intrinsic(hi) ? nir_intrinsic_infos[nir_scalar_intrinsic_op(hi)].name : "o");
         }
         return false;
      }
      fau_off = lo_off;
   } else {
      *why = 4;
      if (!nir_scalar_is_intrinsic(s) ||
          nir_scalar_intrinsic_op(s) != nir_intrinsic_load_push_constant) {
         if (g2_promo_first_fail[0] == 0) {
            snprintf(g2_promo_first_fail, sizeof(g2_promo_first_fail), "%s",
                     nir_scalar_is_alu(s) ?
                        nir_op_infos[nir_scalar_alu_op(s)].name :
                     nir_scalar_is_intrinsic(s) ?
                        nir_intrinsic_infos[nir_scalar_intrinsic_op(s)].name :
                        "other");
         }
         return false;
      }
      *why = 5;
      nir_intrinsic_instr *pc = nir_def_as_intrinsic(s.def);
      if (s.def->bit_size != 64 || s.comp != 0 || !nir_src_is_const(pc->src[0]))
         return false;
      fau_off = nir_intrinsic_base(pc) + nir_src_as_uint(pc->src[0]);
   }
   if (fau_off % FAU_WORD_SIZE)
      return false;

   const unsigned fau_idx = fau_off / FAU_WORD_SIZE;
   *why = 6;
   if (fau_idx < shader->fau.sysval_count)
      return false;

   unsigned rank = fau_idx - shader->fau.sysval_count, w, ptr_word = ~0u;
   BITSET_FOREACH_SET(w, shader->fau.used_push_consts, MAX_PUSH_CONST_FAUS) {
      if (rank-- == 0) {
         ptr_word = w;
         break;
      }
   }

   *why = 7;
   if (ptr_word == ~0u || (off % 4) || off >= 32768)
      return false;

   *key = (ptr_word << 16) | (uint32_t)(off / 4);
   return true;
}

static void
g2_promote_bda_consts(nir_shader *nir, struct panvk_shader_variant *shader)
{
   shader->fau.promo_count = 0;

   const unsigned mode = pan_g2_bda_push();
   if (!mode)
      return;
   if (!((nir->info.stage == MESA_SHADER_FRAGMENT && (mode & 1)) ||
         (nir->info.stage == MESA_SHADER_VERTEX && (mode & 2))))
      return;

   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   struct util_dynarray loads = UTIL_DYNARRAY_INIT;
   unsigned seen = 0, why_hist[8] = {0};
   bool writes = nir->info.writes_memory;
   g2_promo_first_fail[0] = 0;

   nir_foreach_block(block, impl) {
      nir_foreach_instr(instr, block) {
         if (instr->type != nir_instr_type_intrinsic)
            continue;
         nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
         switch (intr->intrinsic) {
         case nir_intrinsic_store_global:
         case nir_intrinsic_global_atomic:
         case nir_intrinsic_global_atomic_swap:
         case nir_intrinsic_store_ssbo:
         case nir_intrinsic_ssbo_atomic:
         case nir_intrinsic_ssbo_atomic_swap:
            writes = true;
            break;
         default:
            break;
         }
         if (intr->intrinsic != nir_intrinsic_load_global &&
             intr->intrinsic != nir_intrinsic_load_global_constant)
            continue;
         seen++;
         uint32_t key;
         unsigned why = 0;
         if (g2_promo_match(shader, intr, mode & 12, &key, &why)) {
            struct g2_promo_load l = {
               intr, key,
               block->cf_node.parent->type != nir_cf_node_function,
            };
            util_dynarray_append(&loads, l);
         } else {
            why_hist[why]++;
         }
      }
   }

   if (writes) {
      util_dynarray_fini(&loads);
      if (panvk_g2_diagnostics)
         panvk_g2_trace("bdapush stage=%u globals=%u skipped: writes memory",
                        nir->info.stage, seen);
      return;
   }

   /* Keep loads inside control flow only when they stay within what the
    * shader reads unconditionally through the same pointer. */
   if (!(mode & 8)) {
      struct g2_promo_load *out =
         util_dynarray_begin(&loads);
      const struct g2_promo_load *end = util_dynarray_end(&loads);
      for (const struct g2_promo_load *l = out; l < end; l++) {
         if (l->cf) {
            const uint32_t ptr_word = l->key >> 16;
            const uint32_t lo = l->key & 0xffff;
            const uint32_t hi = lo + l->intr->def.num_components;
            uint32_t hull_lo = UINT32_MAX, hull_hi = 0;
            for (const struct g2_promo_load *u =
                    util_dynarray_begin(&loads); u < end; u++) {
               if (u->cf || (u->key >> 16) != ptr_word)
                  continue;
               hull_lo = MIN2(hull_lo, u->key & 0xffff);
               hull_hi = MAX2(hull_hi, (u->key & 0xffff) +
                                          u->intr->def.num_components);
            }
            if (lo < hull_lo || hi > hull_hi) {
               why_hist[2]++;
               continue;
            }
         }
         *out++ = *l;
      }
      loads.size = (uint8_t *)out - (uint8_t *)loads.data;
   }

   const unsigned nloads = util_dynarray_num_elements(&loads, struct g2_promo_load);
   uint32_t *keys = NULL;
   unsigned nkeys = 0, nwords = 0;
   const unsigned base_word = shader->fau.total_count * 2;
   /* Leave g2_promo_imm_slots() 64-bit FAU slots to the compiler's promoted immediates. */
   const int budget = (int)(FAU_WORD_COUNT - g2_promo_imm_slots()) * 2 - (int)base_word;

   if (nloads && budget > 0) {
      keys = malloc(nloads * 4 * sizeof(uint32_t));
      util_dynarray_foreach(&loads, struct g2_promo_load, l) {
         for (unsigned c = 0; c < l->intr->def.num_components; c++)
            keys[nkeys++] = l->key + c;
      }
      qsort(keys, nkeys, sizeof(uint32_t), g2_promo_cmp_u32);
      unsigned u = 0;
      for (unsigned i = 0; i < nkeys; i++) {
         if (u == 0 || keys[u - 1] != keys[i])
            keys[u++] = keys[i];
      }
      nkeys = u;

      /* Build runs of consecutive source words; keys beyond the FAU budget or
       * the run limit are dropped (their loads stay global loads). */
      for (unsigned i = 0; i < nkeys && (int)nwords < budget; i++) {
         struct panvk_g2_promo_run *run =
            shader->fau.promo_count ?
               &shader->fau.promo[shader->fau.promo_count - 1] : NULL;
         const unsigned ptr_word = keys[i] >> 16, woff = keys[i] & 0xffff;
         if (run && run->ptr_word == ptr_word && run->nwords < 16 &&
             run->src_off / 4 + run->nwords == woff) {
            run->nwords++;
         } else {
            if (shader->fau.promo_count == PANVK_G2_MAX_PROMO_RUNS)
               break;
            shader->fau.promo[shader->fau.promo_count++] =
               (struct panvk_g2_promo_run){
                  .ptr_word = ptr_word,
                  .nwords = 1,
                  .fau_word = base_word + nwords,
                  .src_off = woff * 4,
               };
         }
         nwords++;
      }
   }

   unsigned promoted = 0;
   if (nwords) {
      nir_builder b = nir_builder_create(impl);
      util_dynarray_foreach(&loads, struct g2_promo_load, l) {
         nir_def *comps[4];
         bool ok = true;
         const unsigned ptr_word = l->key >> 16, woff = l->key & 0xffff;
         b.cursor = nir_before_instr(&l->intr->instr);
         for (unsigned c = 0; c < l->intr->def.num_components && ok; c++) {
            ok = false;
            for (unsigned r = 0; r < shader->fau.promo_count; r++) {
               const struct panvk_g2_promo_run *run = &shader->fau.promo[r];
               if (run->ptr_word == ptr_word &&
                   woff + c >= run->src_off / 4 &&
                   woff + c < run->src_off / 4 + run->nwords) {
                  const unsigned fw = run->fau_word + woff + c - run->src_off / 4;
                  comps[c] = nir_load_push_constant(&b, 1, 32,
                                                    nir_imm_int(&b, fw * 4),
                                                    .base = 0, .range = 0);
                  ok = true;
                  break;
               }
            }
         }
         if (!ok)
            continue;
         nir_def_replace(&l->intr->def,
                         nir_vec(&b, comps, l->intr->def.num_components));
         promoted++;
      }
      shader->fau.total_count = DIV_ROUND_UP(base_word + nwords, 2);
      nir_progress(true, impl, nir_metadata_control_flow);
   }

   if (panvk_g2_diagnostics)
      panvk_g2_trace("bdapush stage=%u globals=%u cand=%u promoted=%u words=%u "
                     "runs=%u base=%u keys=%u why=%u/%u/%u/%u/%u/%u/%u base_op=%s",
                     nir->info.stage, seen, nloads, promoted, nwords,
                     shader->fau.promo_count, base_word, nkeys, why_hist[1],
                     why_hist[2], why_hist[3], why_hist[4], why_hist[5],
                     why_hist[6], why_hist[7], g2_promo_first_fail);

   free(keys);
   util_dynarray_fini(&loads);
}

/* PAN_G2_UBO_PUSH: 32-bit loads at a constant offset from a uniform buffer bound through a
 * constant descriptor become FAU words too. The command stream copies them before the draw,
 * from the address the bound descriptor holds when the draw is recorded:
 *  - dynamic uniform buffers (table 0, after the dummy sampler), whose address and range the
 *    command buffer already resolves for every draw;
 *  - uniform buffers in sets whose descriptors can be read from host memory then (the
 *    PAN_G2_TEX_SIZE_FAU rule: no update-after-bind, no push descriptors).
 * The copy is cut to the bound range, words beyond it read zero, so every such load can go,
 * inside control flow or not. Shaders that write memory are left alone unless bit 2 is set.
 *
 * Runs after g2_promote_bda_consts(), the words go after its words. */
/* Byte offset of the size word in a buffer descriptor. */
#define G2_BUF_SIZE_OFFSET 4

struct g2_ubo_load {
   nir_intrinsic_instr *intr;
   uint64_t key; /* resource handle << 32 | 32-bit word offset */
};

static int
g2_promo_cmp_u64(const void *a, const void *b)
{
   const uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
   return x < y ? -1 : x > y;
}

static bool
g2_ubo_handle_src(const struct panvk_shader_desc_info *desc_info, uint32_t handle,
                  uint32_t off, struct panvk_g2_promo_run *run)
{
   const unsigned table = handle >> 24, index = handle & BITFIELD_MASK(24);

   /* PAN_G2_UBO_PUSH bit 5: table 62 holds the descriptors of table "index", the load is the
    * buffer size valhall_lower_get_ssbo_size() reads for a bounds check. */
   if (table == 62) {
      if (!(pan_g2_ubo_push() & 32) ||
          off % PANVK_DESCRIPTOR_SIZE != G2_BUF_SIZE_OFFSET ||
          !g2_ubo_handle_src(desc_info, (index << 24) | (off / PANVK_DESCRIPTOR_SIZE), 0, run))
         return false;
      run->src = run->src == PANVK_G2_PROMO_DYN_UBO ? PANVK_G2_PROMO_DYN_SIZE
                                                    : PANVK_G2_PROMO_SET_SIZE;
      return true;
   }

   if (table == 0) {
      if (index < desc_info->g2_dyn_bufs_start ||
          index - desc_info->g2_dyn_bufs_start >= desc_info->dyn_bufs.count)
         return false;
      const uint32_t copy = desc_info->dyn_bufs.map[index - desc_info->g2_dyn_bufs_start];
      run->src = PANVK_G2_PROMO_DYN_UBO;
      run->ptr_word = COPY_DESC_HANDLE_EXTRACT_TABLE(copy);
      run->src_index = COPY_DESC_HANDLE_EXTRACT_INDEX(copy);
      return true;
   }

   const unsigned set = table - 1;
   if (set >= MAX_SETS || !(desc_info->g2_host_sets & BITFIELD_BIT(set)) ||
       index >= desc_info->g2_host_desc_count[set])
      return false;
   run->src = PANVK_G2_PROMO_SET_UBO;
   run->ptr_word = set;
   run->src_index = index;
   return true;
}

static void
g2_promote_ubo_consts(nir_shader *nir, struct panvk_shader_variant *shader,
                      const struct panvk_shader_desc_info *desc_info)
{
   const unsigned mode = pan_g2_ubo_push();
   /* Bit 4: compute shaders, copied by the compute subqueue at the dispatch. */
   if (!((nir->info.stage == MESA_SHADER_FRAGMENT && (mode & 1)) ||
         (nir->info.stage == MESA_SHADER_VERTEX && (mode & 2)) ||
         (nir->info.stage == MESA_SHADER_COMPUTE && (mode & 16))))
      return;

   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   struct util_dynarray loads = UTIL_DYNARRAY_INIT;
   unsigned seen = 0, why_hist[9] = {0};
   char first_fail[32] = "";
   bool writes = nir->info.writes_memory;

   nir_foreach_block(block, impl) {
      nir_foreach_instr(instr, block) {
         if (instr->type != nir_instr_type_intrinsic)
            continue;
         nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
         switch (intr->intrinsic) {
         case nir_intrinsic_store_global:
         case nir_intrinsic_global_atomic:
         case nir_intrinsic_global_atomic_swap:
         case nir_intrinsic_store_ssbo:
         case nir_intrinsic_ssbo_atomic:
         case nir_intrinsic_ssbo_atomic_swap:
            writes = true;
            break;
         default:
            break;
         }
         if (intr->intrinsic != nir_intrinsic_load_ubo)
            continue;
         seen++;
         /* why_hist: 1 size, 2 handle not constant, 3 offset not constant, 4 access,
          * 5 offset range, 6 dynamic buffer, 7 set not host readable, 8 index range */
         if (intr->def.bit_size != 32 || intr->def.num_components > 4) {
            why_hist[1]++;
            continue;
         }
         if (!nir_src_is_const(intr->src[0])) {
            why_hist[2]++;
            if (!first_fail[0]) {
               nir_instr *p = nir_def_instr(intr->src[0].ssa);
               snprintf(first_fail, sizeof(first_fail), "h:%s",
                        p->type == nir_instr_type_intrinsic
                           ? nir_intrinsic_infos[nir_instr_as_intrinsic(p)->intrinsic].name
                           : p->type == nir_instr_type_alu
                              ? nir_op_infos[nir_instr_as_alu(p)->op].name : "other");
            }
            continue;
         }
         if (!nir_src_is_const(intr->src[1])) {
            why_hist[3]++;
            if (!first_fail[0]) {
               nir_instr *p = nir_def_instr(intr->src[1].ssa);
               snprintf(first_fail, sizeof(first_fail), "o:%s",
                        p->type == nir_instr_type_intrinsic
                           ? nir_intrinsic_infos[nir_instr_as_intrinsic(p)->intrinsic].name
                           : p->type == nir_instr_type_alu
                              ? nir_op_infos[nir_instr_as_alu(p)->op].name : "other");
            }
            continue;
         }
         if (nir_intrinsic_access(intr) & (ACCESS_VOLATILE | ACCESS_COHERENT)) {
            why_hist[4]++;
            continue;
         }
         const uint32_t handle = nir_src_as_uint(intr->src[0]);
         const uint64_t off = nir_src_as_uint(intr->src[1]);
         struct panvk_g2_promo_run probe;
         if ((off % 4) || off >= 32768 - 64) {
            why_hist[5]++;
            continue;
         }
         if (!g2_ubo_handle_src(desc_info, handle, off, &probe)) {
            const unsigned table = handle >> 24;
            why_hist[table == 0 || table == 62 ? 6
                     : table - 1 >= MAX_SETS || !(desc_info->g2_host_sets & BITFIELD_BIT(table - 1))
                        ? 7 : 8]++;
            if (!first_fail[0])
               snprintf(first_fail, sizeof(first_fail), "t%u:i%u", table,
                        handle & BITFIELD_MASK(24));
            continue;
         }
         struct g2_ubo_load l = {intr, ((uint64_t)handle << 32) | (off / 4)};
         util_dynarray_append(&loads, l);
      }
   }

   const unsigned nloads = util_dynarray_num_elements(&loads, struct g2_ubo_load);
   const unsigned first_run = shader->fau.promo_count;
   const unsigned base_word = shader->fau.total_count * 2;
   /* Leave g2_promo_imm_slots() 64-bit FAU slots to the compiler's promoted immediates. */
   const int budget = (int)(FAU_WORD_COUNT - g2_promo_imm_slots()) * 2 - (int)base_word;
   uint32_t run_handle[PANVK_G2_MAX_PROMO_RUNS] = {0};
   unsigned nwords = 0, promoted = 0, nkeys = 0;

   /* Bit 2: shaders that write memory too. A uniform buffer is read-only to shaders, and a
    * store in this draw to memory it also reads as a uniform buffer is a data race in Vulkan, so
    * the copy taken before the draw is a valid value. Earlier draws that write memory are
    * ordered by the g2_vt_synced rule like for every other draw with promoted words. */
   if ((!writes || (mode & 4)) && nloads && budget > 0) {
      uint64_t *keys = malloc(nloads * 4 * sizeof(uint64_t));
      util_dynarray_foreach(&loads, struct g2_ubo_load, l) {
         for (unsigned c = 0; c < l->intr->def.num_components; c++)
            keys[nkeys++] = l->key + c;
      }
      qsort(keys, nkeys, sizeof(uint64_t), g2_promo_cmp_u64);
      /* Bit 3: when the distinct words do not fit the budget, keep the most used ones (ties
       * by address) instead of the lowest addresses. uses[] counts the load components. */
      uint32_t *uses = (mode & 8) ? calloc(nkeys, sizeof(uint32_t)) : NULL;
      unsigned u = 0;
      for (unsigned i = 0; i < nkeys; i++) {
         if (u == 0 || keys[u - 1] != keys[i])
            keys[u++] = keys[i];
         if (uses)
            uses[u - 1]++;
      }
      nkeys = u;
      if (uses && nkeys > (unsigned)budget) {
         uint64_t *ranked = malloc(nkeys * sizeof(uint64_t));
         /* use count in the high bits, inverted address order in the low ones */
         for (unsigned i = 0; i < nkeys; i++)
            ranked[i] = ((uint64_t)MIN2(uses[i], 0xfffff) << 44) | (uint64_t)(nkeys - 1 - i) << 24 | 0;
         qsort(ranked, nkeys, sizeof(uint64_t), g2_promo_cmp_u64);
         uint64_t *kept = malloc(budget * sizeof(uint64_t));
         for (unsigned i = 0; i < (unsigned)budget; i++)
            kept[i] = keys[nkeys - 1 - (unsigned)((ranked[nkeys - 1 - i] >> 24) & 0xfffff)];
         qsort(kept, budget, sizeof(uint64_t), g2_promo_cmp_u64);
         memcpy(keys, kept, budget * sizeof(uint64_t));
         nkeys = budget;
         free(kept);
         free(ranked);
      }
      free(uses);

      /* Runs of consecutive source words, a one-word hole is copied along. Keys beyond the
       * FAU budget or the run limit are dropped, their loads stay. */
      for (unsigned i = 0; i < nkeys; i++) {
         const uint32_t handle = keys[i] >> 32, woff = (uint32_t)keys[i];
         struct panvk_g2_promo_run *run =
            shader->fau.promo_count > first_run ?
               &shader->fau.promo[shader->fau.promo_count - 1] : NULL;
         const bool same = run && run_handle[shader->fau.promo_count - 1] == handle;
         const unsigned end = same ? run->src_off / 4 + run->nwords : 0;

         if (same && woff >= end && woff - end <= 1 && run->nwords + (woff - end) < 16) {
            const unsigned add = woff - end + 1;
            if ((int)(nwords + add) > budget)
               break;
            run->nwords += add;
            nwords += add;
         } else {
            if (shader->fau.promo_count == PANVK_G2_MAX_PROMO_RUNS ||
                (int)(nwords + 1) > budget)
               break;
            struct panvk_g2_promo_run r = {
               .nwords = 1,
               .fau_word = base_word + nwords,
               .src_off = woff * 4,
            };
            g2_ubo_handle_src(desc_info, handle, woff * 4, &r);
            run_handle[shader->fau.promo_count] = handle;
            shader->fau.promo[shader->fau.promo_count++] = r;
            nwords++;
         }
      }
      free(keys);
   }

   if (nwords) {
      nir_builder b = nir_builder_create(impl);
      util_dynarray_foreach(&loads, struct g2_ubo_load, l) {
         const uint32_t handle = l->key >> 32, woff = (uint32_t)l->key;
         nir_def *comps[4];
         bool ok = true;
         b.cursor = nir_before_instr(&l->intr->instr);
         for (unsigned c = 0; c < l->intr->def.num_components && ok; c++) {
            ok = false;
            for (unsigned r = first_run; r < shader->fau.promo_count; r++) {
               const struct panvk_g2_promo_run *run = &shader->fau.promo[r];
               if (run_handle[r] == handle && woff + c >= run->src_off / 4 &&
                   woff + c < run->src_off / 4 + run->nwords) {
                  const unsigned fw = run->fau_word + woff + c - run->src_off / 4;
                  comps[c] = nir_load_push_constant(&b, 1, 32, nir_imm_int(&b, fw * 4),
                                                    .base = 0, .range = 0);
                  ok = true;
                  break;
               }
            }
         }
         if (!ok)
            continue;
         nir_def_replace(&l->intr->def, nir_vec(&b, comps, l->intr->def.num_components));
         promoted++;
      }
      shader->fau.total_count = DIV_ROUND_UP(base_word + nwords, 2);
      nir_progress(true, impl, nir_metadata_control_flow);
   }

   if (panvk_g2_diagnostics)
      panvk_g2_trace("ubopush stage=%u ubo_loads=%u cand=%u promoted=%u words=%u runs=%u "
                     "base=%u keys=%u writes=%u why=%u/%u/%u/%u/%u/%u/%u/%u first=%s",
                     nir->info.stage, seen, nloads, promoted, nwords,
                     shader->fau.promo_count - first_run, base_word, nkeys, writes,
                     why_hist[1], why_hist[2], why_hist[3], why_hist[4], why_hist[5],
                     why_hist[6], why_hist[7], why_hist[8], first_fail);

   util_dynarray_fini(&loads);
}

static bool
g2_split_const(nir_scalar *value, nir_op op, uint32_t *constant)
{
   if (!nir_scalar_is_alu(*value) || nir_scalar_alu_op(*value) != op)
      return false;
   nir_scalar a = nir_scalar_chase_alu_src(*value, 0);
   nir_scalar b = nir_scalar_chase_alu_src(*value, 1);
   if (!nir_scalar_is_const(b)) {
      if (!nir_scalar_is_const(a))
         return false;
      SWAP(a, b);
   }
   *constant = nir_scalar_as_uint(b);
   *value = a;
   return true;
}

struct g2_indexed_load {
   nir_intrinsic_instr *intr;
   uint32_t offset;
};

static int
g2_indexed_cmp(const void *a, const void *b)
{
   uint32_t x = ((const struct g2_indexed_load *)a)->offset;
   uint32_t y = ((const struct g2_indexed_load *)b)->offset;
   return x < y ? -1 : x > y;
}

static void
g2_promote_indexed_ubo(nir_shader *nir, struct panvk_shader_variant *shader,
                       const struct panvk_shader_desc_info *desc_info)
{
   struct panvk_shader_fau_info *fau = &shader->fau;
   fau->indexed = (struct panvk_g2_indexed_ubo){0};
   const unsigned mode = pan_g2_ubo_push();
   const bool fs = nir->info.stage == MESA_SHADER_FRAGMENT;
   const unsigned components = fs ? 3 : 4;
   const bool enabled = fs ? (mode & 128) :
                        nir->info.stage == MESA_SHADER_VERTEX && (mode & 64);
   if (!enabled || !fau->promo_count || nir->info.writes_memory)
      return;

   const unsigned start = fau->total_count * 2;
   const unsigned limit = (FAU_WORD_COUNT - g2_promo_imm_slots()) * 2;
   if (start + 8 > limit)
      return;

   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   struct util_dynarray candidates = UTIL_DYNARRAY_INIT;
   struct panvk_g2_indexed_ubo group = {0};
   uint32_t handle = 0;

   nir_foreach_block(block, impl) {
      nir_foreach_instr(instr, block) {
         if (instr->type != nir_instr_type_intrinsic)
            continue;
         nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
         if (intr->intrinsic != nir_intrinsic_load_ubo ||
             intr->def.bit_size != 32 || intr->def.num_components != components ||
             !nir_src_is_const(intr->src[0]) || intr->src[1].ssa->bit_size != 32 ||
             (nir_intrinsic_access(intr) & (ACCESS_VOLATILE | ACCESS_COHERENT)))
            continue;

         nir_scalar s = nir_scalar_chase_movs(nir_get_scalar(intr->src[1].ssa, 0));
         uint32_t off = 0, stride;
         g2_split_const(&s, nir_op_iadd, &off);
         if ((off & 15) || !g2_split_const(&s, nir_op_imul, &stride) ||
             !stride || (stride & 15) || stride > UINT16_MAX)
            continue;

         const int idx = g2_push_word_off(s);
         if (idx < 0 || idx % 4)
            continue;
         const unsigned word = idx / 4;
         const uint32_t h = nir_src_as_uint(intr->src[0]);
         if (!group.stride) {
            bool promoted = false;
            for (unsigned i = 0; i < fau->promo_count; ++i) {
               const struct panvk_g2_promo_run *run = &fau->promo[i];
               if ((run->src == PANVK_G2_PROMO_DYN_UBO || run->src == PANVK_G2_PROMO_SET_UBO) &&
                   word >= run->fau_word && word - run->fau_word < run->nwords) {
                  promoted = desc_info->g2_indexable_sets & BITFIELD_BIT(run->ptr_word);
                  break;
               }
            }
            /* Dynamic UBO descriptors round their range to 16 bytes on
             * upload. The CPU copy sees the unrounded range. Leave those
             * fragment accesses on the original path.
             */
            if (!promoted || (h >> 24) == 62 || (fs && (h >> 24) == 0) ||
                !g2_ubo_handle_src(desc_info, h, 0, &group.buffer) ||
                !(desc_info->g2_indexable_sets & BITFIELD_BIT(group.buffer.ptr_word)))
               continue;
            group.stride = stride;
            group.index_word = word;
            handle = h;
         }
         if (h == handle && stride == group.stride && word == group.index_word) {
            struct g2_indexed_load load = {intr, off};
            util_dynarray_append(&candidates, load);
         }
      }
   }

   const unsigned count = util_dynarray_num_elements(&candidates, struct g2_indexed_load);
   if (count >= 2) {
      struct g2_indexed_load *loads = candidates.data;
      qsort(loads, count, sizeof(*loads), g2_indexed_cmp);
      unsigned first = 0, best = 0, length = 1;
      const unsigned max_vecs = MIN2(4, (limit - start) / 4);
      for (unsigned i = 1; i < count; ++i) {
         if (loads[i].offset == loads[i - 1].offset)
            continue;
         if (loads[i].offset - loads[i - 1].offset != 16)
            first = i;
         unsigned n = (loads[i].offset - loads[first].offset) / 16 + 1;
         if (n > length) {
            best = first;
            length = n;
            if (length == max_vecs)
               break;
         }
      }
      if (length >= 2) {
         group.buffer.src_off = loads[best].offset;
         group.buffer.fau_word = start;
         group.buffer.nwords = length * 4;
         fau->indexed = group;
         fau->total_count += length * 2;
         nir_builder b = nir_builder_create(impl);
         for (unsigned i = best; i < count; ++i) {
            uint32_t delta = loads[i].offset - group.buffer.src_off;
            if (delta >= length * 16)
               break;
            nir_intrinsic_instr *load = loads[i].intr;
            b.cursor = nir_before_instr(&load->instr);
            nir_def *value = nir_load_push_constant(&b, components, 32,
               nir_imm_int(&b, start * 4 + delta), .base = 0, .range = 0);
            nir_def_replace(&load->def, value);
         }
         nir_progress(true, impl, nir_metadata_control_flow);
      }
   }
   util_dynarray_fini(&candidates);
}

/* PANVK_G2_ZS_GUARD: the early-ZS table of the shader as if it could not discard, used for
 * draws whose guard word says no discard runs. Everything else (depth/stencil writes,
 * alpha-to-coverage, ZS reads, side effects, occlusion queries) goes through the same rules. */
static void
g2_earlyzs_lut_nd(struct panvk_shader_variant *shader)
{
   struct pan_shader_info nd = shader->info;
   nd.fs.can_discard = false;
   shader->fs.earlyzs_lut_nd = pan_earlyzs_analyze(&nd, PAN_ARCH);
}

/* PANVK_G2_ZS_GUARD: find the discard guard once the FAU layout is final, and where the
 * driver gets the word from when a draw is recorded. Always computed (it does not change the
 * code), so cached shaders carry it whatever the switch. Pilot and tex-size words are
 * computed by the driver itself and not accepted. */
static void
g2_zs_guard_find(nir_shader *nir, struct panvk_shader_variant *shader)
{
   struct pan_g2_discard_guard *g = &shader->fau.zs_guard;
   shader->fau.zs_guard_src = PANVK_G2_GUARD_NONE;
   shader->fau.zs_guard_run = 0;
   if (nir->info.stage != MESA_SHADER_FRAGMENT || !pan_nir_g2_discard_guard(nir, g))
      return;

   const unsigned cpu_words =
      (shader->fau.sysval_count + BITSET_COUNT(shader->fau.used_push_consts)) * 2;
   if (g->word < cpu_words) {
      shader->fau.zs_guard_src = PANVK_G2_GUARD_CPU;
      return;
   }
   for (unsigned r = 0; r < shader->fau.promo_count; r++) {
      const struct panvk_g2_promo_run *q = &shader->fau.promo[r];
      if (g->word >= q->fau_word && g->word < (unsigned)q->fau_word + q->nwords) {
         shader->fau.zs_guard_src = PANVK_G2_GUARD_PROMOTED;
         shader->fau.zs_guard_run = r;
         return;
      }
   }
   g->valid = false;
}

/* PAN_G2_TEX_SIZE_FAU: see pan_nir_g2_tex_size(). Resource table t is descriptor set t - 1
 * (table 0 is the driver set). The words go after the pilot's, the CPU fills them in
 * g2_fill_tex_size() when the draw is recorded. */
static bool
g2_tex_size_accept(void *data, unsigned table, unsigned offset)
{
   const struct panvk_shader_desc_info *desc_info = data;
   const unsigned set = table - 1;
   return table >= 1 && set < MAX_SETS && (desc_info->g2_host_sets & BITFIELD_BIT(set)) &&
          offset + PANVK_DESCRIPTOR_SIZE <=
             desc_info->g2_host_desc_count[set] * PANVK_DESCRIPTOR_SIZE;
}

DEBUG_GET_ONCE_NUM_OPTION(g2_texsz_log, "PANVK_G2_TEXSZ_LOG", 0)

static void
g2_tex_size_hoist(nir_shader *nir, struct panvk_shader_variant *shader,
                  const struct panvk_shader_desc_info *desc_info)
{
   memset(&shader->fau.texsz, 0, sizeof(shader->fau.texsz));

   if (!(nir->info.stage == MESA_SHADER_FRAGMENT && pan_g2_tex_size_fau()))
      return;

   const unsigned base_word = shader->fau.total_count * 2;
   /* The same budget as the pilot: 8 64-bit FAU slots stay with the compiler. */
   const int budget = (int)(FAU_WORD_COUNT - g2_promo_imm_slots()) * 2 - (int)base_word;
   const unsigned words =
      budget > 0 ? pan_nir_g2_tex_size(nir, pan_g2_tex_size_fau(), base_word, budget,
                                       g2_tex_size_accept, (void *)desc_info,
                                       &shader->fau.texsz)
                 : 0;
   shader->fau.total_count = DIV_ROUND_UP(base_word + words, 2);

   if (panvk_g2_diagnostics)
      panvk_g2_trace("texsz stage=%u words=%u base=%u", nir->info.stage, words, base_word);
   /* PANVK_G2_TEXSZ_LOG (debug.mesa.panvk.g2.texsz.log, default 0): the same line to logcat
    * ("panvk-texsz"), one per compiled fragment shader, for counting in a game. */
   if (debug_get_option_g2_texsz_log())
      mesa_logi("panvk-texsz words=%u base=%u", words, base_word);
}

/* PAN_G2_PILOT: see pan_nir_g2_pilot(). The new words go after the promoted constants. */
static void
g2_pilot_hoist(nir_shader *nir, struct panvk_shader_variant *shader)
{
   memset(&shader->fau.pilot, 0, sizeof(shader->fau.pilot));

   if (!(nir->info.stage == MESA_SHADER_FRAGMENT && (pan_g2_pilot() & 1)))
      return;

   const unsigned base_word = shader->fau.total_count * 2;
   /* Leave g2_promo_imm_slots() 64-bit FAU slots to the compiler's promoted immediates. */
   const int budget = (int)(FAU_WORD_COUNT - g2_promo_imm_slots()) * 2 - (int)base_word;
   unsigned stats[8] = {0};
   const unsigned words =
      budget > 0 ? pan_nir_g2_pilot(nir, base_word, budget, &shader->fau.pilot, stats) : 0;

   shader->fau.total_count = DIV_ROUND_UP(base_word + words, 2);

   if (panvk_g2_diagnostics)
      panvk_g2_trace("pilot stage=%u nodes=%u cand=%u roots=%u check=%u words=%u "
                     "leaves=%u ops=%u base=%u conds=%u/%u ranked=%u gone=%u",
                     nir->info.stage, stats[0], stats[1], stats[2], stats[3], words,
                     shader->fau.pilot.leaf_count, shader->fau.pilot.op_count, base_word,
                     stats[5], stats[4], stats[6], stats[7]);
}
#endif

struct lower_ycbcr_state {
   uint32_t set_layout_count;
   struct vk_descriptor_set_layout *const *set_layouts;
};

static const struct vk_ycbcr_conversion_state *
lookup_ycbcr_conversion(const void *_state, uint32_t set,
                        uint32_t binding, uint32_t array_index)
{
   const struct lower_ycbcr_state *state = _state;
   assert(set < state->set_layout_count);
   assert(state->set_layouts[set] != NULL);
   const struct panvk_descriptor_set_layout *set_layout =
      to_panvk_descriptor_set_layout(state->set_layouts[set]);
   assert(binding < set_layout->binding_count);

   const struct panvk_descriptor_set_binding_layout *bind_layout =
      &set_layout->bindings[binding];

   if (bind_layout->immutable_samplers == NULL)
      return NULL;

   array_index = MIN2(array_index, bind_layout->desc_count - 1);

   const struct panvk_sampler *sampler =
      bind_layout->immutable_samplers[array_index];

   if (!sampler || !sampler->vk.ycbcr_conversion)
      return NULL;

   const struct vk_ycbcr_conversion_state *conversion =
      &sampler->vk.ycbcr_conversion->state;
   if (panvk_image_use_yuv_tex(PAN_ARCH, conversion->format))
      return NULL;

   return conversion;
}

static unsigned
glsl_type_size(const struct glsl_type *type, bool bindless)
{
   return glsl_count_attribute_slots(type, false);
}

#if PAN_ARCH == 15
/* Whether the descriptors a draw uses can be read from the host copy of the set when the draw is
 * recorded. Push sets can: vkCmdPushDescriptorSet writes that copy in recording order, and the
 * GPU copy is made from it at the next draw (exp305; Eden binds everything through a push set,
 * so before this every Eden shader read unknown memory). */
static bool
g2_set_is_host_readable(const struct panvk_descriptor_set_layout *l)
{
   if (l->flags & (VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT |
                   VK_DESCRIPTOR_SET_LAYOUT_CREATE_DESCRIPTOR_BUFFER_BIT_EXT))
      return false;
   for (uint32_t i = 0; i < l->binding_count; i++) {
      if (l->bindings[i].flags & (VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT |
                                  VK_DESCRIPTOR_BINDING_UPDATE_UNUSED_WHILE_PENDING_BIT |
                                  VK_DESCRIPTOR_BINDING_VARIABLE_DESCRIPTOR_COUNT_BIT))
         return false;
   }
   return true;
}

static void
g2_mem_use_add(struct panvk_g2_mem_info *m, uint32_t set_layout_count,
               struct vk_descriptor_set_layout *const *set_layouts, uint32_t set,
               uint32_t binding, bool write)
{
   const struct panvk_descriptor_set_layout *l =
      set < MIN2(set_layout_count, MAX_SETS) && set_layouts[set]
         ? to_panvk_descriptor_set_layout(set_layouts[set]) : NULL;

   if (l && g2_set_is_host_readable(l) && binding < l->binding_count) {
      const struct panvk_descriptor_set_binding_layout *bl = &l->bindings[binding];
      const bool dyn = vk_descriptor_type_is_dynamic(bl->type);

      for (uint32_t k = 0; k < m->count; k++) {
         struct panvk_g2_mem_use *u = &m->use[k];

         if (u->set == set && u->dyn == dyn && u->index == bl->desc_idx) {
            u->write |= write;
            return;
         }
      }
      if (m->count < PANVK_G2_MEM_USES && bl->desc_count <= 8 && bl->desc_idx <= UINT16_MAX &&
          (dyn || bl->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER ||
           bl->type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER)) {
         m->use[m->count++] = (struct panvk_g2_mem_use){
            .set = set, .dyn = dyn, .write = write,
            .index = bl->desc_idx, .count = bl->desc_count,
         };
         return;
      }
   }
   m->unknown_r = true;
   m->unknown_w |= write;
}

/* A storage image a compute shader names in one way or another. False: not listed. */
static bool
g2_mem_simage_add(struct panvk_g2_mem_info *m, uint32_t set_layout_count,
                  struct vk_descriptor_set_layout *const *set_layouts, nir_intrinsic_instr *intr,
                  bool write)
{
   const char *name = nir_intrinsic_infos[intr->intrinsic].name;
   nir_deref_instr *d = strstr(name, "deref") ? nir_src_as_deref(intr->src[0]) : NULL;
   nir_variable *var = d ? nir_deref_instr_get_variable(d) : NULL;

   if (!var || (d->deref_type != nir_deref_type_var && d->deref_type != nir_deref_type_array))
      return false;

   const uint32_t set = var->data.descriptor_set, binding = var->data.binding;
   const struct panvk_descriptor_set_layout *l =
      set < MIN2(set_layout_count, MAX_SETS) && set_layouts[set]
         ? to_panvk_descriptor_set_layout(set_layouts[set]) : NULL;

   if (!l || !g2_set_is_host_readable(l) || binding >= l->binding_count)
      return false;

   const struct panvk_descriptor_set_binding_layout *bl = &l->bindings[binding];
   uint32_t first = 0, count = 1;

   if (bl->type != VK_DESCRIPTOR_TYPE_STORAGE_IMAGE || bl->textures_per_desc != 1)
      return false;
   if (d->deref_type == nir_deref_type_array) {
      if (nir_deref_instr_parent(d)->deref_type != nir_deref_type_var)
         return false;
      if (nir_src_is_const(d->arr.index))
         first = nir_src_as_uint(d->arr.index);
      else
         count = bl->desc_count;
   }
   if (first >= bl->desc_count || count > PANVK_G2_MEM_SIMAGES)
      return false;

   for (uint32_t e = first; e < first + count; e++) {
      const uint32_t index = panvk_get_desc_index(bl, e, NO_SUBDESC);
      uint32_t k = 0;

      while (k < m->simg_count && (m->simg[k].set != set || m->simg[k].index != index))
         k++;
      if (k == PANVK_G2_MEM_SIMAGES || index > UINT16_MAX)
         return false;
      if (k == m->simg_count) {
         m->simg[k].set = set;
         m->simg[k].index = index;
         m->simg[k].write = false;
         m->simg_count++;
      }
      m->simg[k].write |= write;
   }
   return true;
}

static void
g2_mem_image_add(struct panvk_g2_mem_info *m, uint32_t set_layout_count,
                 struct vk_descriptor_set_layout *const *set_layouts, nir_tex_instr *tex)
{
   const int src = nir_tex_instr_src_index(tex, nir_tex_src_texture_deref);
   nir_deref_instr *d = src >= 0 ? nir_src_as_deref(tex->src[src].src) : NULL;
   nir_variable *var = d ? nir_deref_instr_get_variable(d) : NULL;

   m->img_unknown = true;
   if (!var || (d->deref_type != nir_deref_type_var && d->deref_type != nir_deref_type_array))
      return;

   const uint32_t set = var->data.descriptor_set, binding = var->data.binding;
   const struct panvk_descriptor_set_layout *l =
      set < MIN2(set_layout_count, MAX_SETS) && set_layouts[set]
         ? to_panvk_descriptor_set_layout(set_layouts[set]) : NULL;

   if (!l || !g2_set_is_host_readable(l) || binding >= l->binding_count)
      return;

   const struct panvk_descriptor_set_binding_layout *bl = &l->bindings[binding];
   uint32_t first = 0, count = 1;

   if ((bl->type != VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE &&
        bl->type != VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER) ||
       bl->textures_per_desc != 1)
      return;
   if (d->deref_type == nir_deref_type_array) {
      if (nir_deref_instr_parent(d)->deref_type != nir_deref_type_var)
         return;
      if (nir_src_is_const(d->arr.index))
         first = nir_src_as_uint(d->arr.index);
      else
         count = bl->desc_count;
   }
   if (first >= bl->desc_count || count > PANVK_G2_MEM_IMAGES)
      return;

   for (uint32_t e = first; e < first + count; e++) {
      const uint32_t index = panvk_get_desc_index(bl, e, TEX_SUBDESC(0));
      uint32_t k = 0;

      while (k < m->img_count && (m->img[k].set != set || m->img[k].index != index))
         k++;
      if (k < m->img_count)
         continue;
      if (k == PANVK_G2_MEM_IMAGES || index > UINT16_MAX)
         return;
      m->img[k].set = set;
      m->img[k].index = index;
      m->img_count++;
   }
   m->img_unknown = false;
}

/* Which buffers the shader reads and writes, before descriptors and memory derefs are lowered.
 * Every buffer it has an index of counts as read. A store whose buffer can't be told writes all
 * the storage buffers the shader has. Image stores and texel buffers count as unknown, but for the
 * storage images of compute shaders, which are listed. */
static void
g2_collect_mem_uses(nir_shader *nir, uint32_t set_layout_count,
                    struct vk_descriptor_set_layout *const *set_layouts,
                    struct panvk_g2_mem_info *m)
{
   const bool compute = nir->info.stage == MESA_SHADER_COMPUTE;
   bool write_any = false, img_unknown = !compute && nir->info.stage != MESA_SHADER_VERTEX &&
                                         nir->info.stage != MESA_SHADER_FRAGMENT;

   memset(m, 0, sizeof(*m));
   for (unsigned pass = 0; pass < 2; pass++) {
      nir_foreach_function_impl(impl, nir) {
         nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
               if (instr->type == nir_instr_type_tex) {
                  nir_tex_instr *tex = nir_instr_as_tex(instr);

                  if (tex->sampler_dim == GLSL_SAMPLER_DIM_BUF)
                     m->unknown_r = true;
                  if (pass == 0 && !img_unknown) {
                     g2_mem_image_add(m, set_layout_count, set_layouts, tex);
                     img_unknown = m->img_unknown;
                  }
                  continue;
               }
               if (instr->type != nir_instr_type_intrinsic)
                  continue;

               nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
               const char *name = nir_intrinsic_infos[intr->intrinsic].name;

               if (intr->intrinsic == nir_intrinsic_vulkan_resource_index) {
                  const VkDescriptorType type = nir_intrinsic_desc_type(intr);
                  const bool ssbo = type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER ||
                                    type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC;

                  g2_mem_use_add(m, set_layout_count, set_layouts,
                                 nir_intrinsic_desc_set(intr), nir_intrinsic_binding(intr),
                                 pass == 1 && write_any && ssbo);
                  continue;
               }
               if (pass)
                  continue;

               const bool store = strstr(name, "store") || strstr(name, "atomic");

               if (strstr(name, "image")) {
                  if (compute && g2_mem_simage_add(m, set_layout_count, set_layouts, intr, store))
                     continue;
                  img_unknown = true;
                  m->unknown_r = true;
                  m->unknown_w |= store;
               } else if (strstr(name, "global_invocation") || strstr(name, "global_size")) {
                  /* not memory */
               } else if (strstr(name, "global")) {
                  if (store)
                     m->unknown_r = m->unknown_w = true;
                  else
                     m->global_r = true;
               } else if (strstr(name, "ssbo")) {
                  write_any |= store;
               } else if (strstr(name, "deref")) {
                  for (unsigned s = 0; s < nir_intrinsic_infos[intr->intrinsic].num_srcs; s++) {
                     nir_deref_instr *d = nir_src_as_deref(intr->src[s]);

                     if (!d)
                        continue;
                     if (nir_deref_mode_may_be(d, nir_var_mem_global)) {
                        if (strstr(name, "load") && nir_deref_mode_is(d, nir_var_mem_global))
                           m->global_r = true;
                        else
                           m->unknown_r = true;
                        m->unknown_w |= !strstr(name, "load");
                     }
                     if (nir_deref_mode_may_be(d, nir_var_mem_ssbo) && !strstr(name, "load")) {
                        nir_binding b = s == 0 ? nir_chase_binding(intr->src[s])
                                               : (nir_binding){0};

                        if (b.success)
                           g2_mem_use_add(m, set_layout_count, set_layouts, b.desc_set,
                                          b.binding, true);
                        else if (s == 0)
                           write_any = true;
                     }
                  }
               }
            }
         }
      }
      if (!write_any)
         break;
   }
   m->img_unknown = img_unknown;
   m->valid = true;
}

static bool
g2_no_buffer_writes(const struct panvk_g2_mem_info *m)
{
   if (!m->valid || m->unknown_w)
      return false;

   for (unsigned k = 0; k < m->count; k++) {
      if (m->use[k].write)
         return false;
   }

   return true;
}
#endif

#if PAN_ARCH >= 9
/* Whether threads of several workgroups may share a warp. Then divergence has to be looked at
 * anew, with that in mind. */
static bool
panvk_try_merge_workgroups(nir_shader *nir)
{
   if (!valhall_can_merge_workgroups(nir))
      return false;

   nir->options = pan_get_nir_shader_compiler_options(PAN_ARCH, MESA_SHADER_COMPUTE, true);
   /* Invalidate the old divergence analysis */
   nir_foreach_function_impl(impl, nir)
      nir_progress(true, impl, ~nir_metadata_divergence);
   return true;
}
#endif

static void
panvk_lower_non_uniform(nir_shader *nir, bool allow_merging_workgroups)
{
#if PAN_ARCH >= 10
   if (allow_merging_workgroups) {
      /* get_ssbo_size has no non-uniform flag that nir_opt_non_uniform_access could work out, so an
       * index computed from the size of a buffer would count as uniform. As a load_ubo its result
       * diverges with the buffer index. */
      if (PAN_ARCH == 15 && (pan_g2_bda_push() & BITFIELD_BIT(11)))
         NIR_PASS(_, nir, nir_shader_intrinsics_pass, valhall_lower_get_ssbo_size,
                  nir_metadata_control_flow, NULL);

      /* Accesses that were uniform in the source shader may now be
       * nonuniform. To handle this, we just flag everything as nonuniform and
       * then let nir_opt_non_uniform_access figure out which ones can really
       * be nonuniform based on divergence analysis */
      NIR_PASS(_, nir, nir_shader_instructions_pass,
               mark_all_access_non_uniform,
               nir_metadata_control_flow |
                  nir_metadata_live_defs |
                  nir_metadata_instr_index,
               NULL);

      /* A buffer index still comes out of the same vector as the offset, and divergence is kept per
       * vector: without this a constant index counts as divergent, and the loop put around every
       * access keeps them from being vectorized. PAN_G2_BDA_PUSH bit 11. */
      if (PAN_ARCH == 15 && (pan_g2_bda_push() & BITFIELD_BIT(11))) {
         NIR_PASS(_, nir, nir_opt_copy_prop);
         NIR_PASS(_, nir, nir_opt_dce);
      }
   }
#endif

   /* nir_lower_non_uniform_access needs to run after lowering UBO and SSBO
    * IO. This means we run it after nir_lower_descriptors, which reads the
    * array indices, but it's okay because lower_descriptors treats all
    * dynamic indices the same. */
   enum nir_lower_non_uniform_access_type lower_non_uniform_access_types =
      nir_lower_non_uniform_ubo_access |
      nir_lower_non_uniform_ssbo_access |
      nir_lower_non_uniform_texture_access |
      nir_lower_non_uniform_texture_query |
      nir_lower_non_uniform_image_access |
      nir_lower_non_uniform_image_query |
      nir_lower_non_uniform_get_ssbo_size;
#if PAN_ARCH < 9
   lower_non_uniform_access_types |=
      nir_lower_non_uniform_texture_offset_access;
#endif

   /* In practice, most shaders do not have non-uniform-qualified accesses
    * thus a cheaper and likely to fail check is run first. */
   if (allow_merging_workgroups ||
       nir_has_non_uniform_access(nir, lower_non_uniform_access_types)) {
      NIR_PASS(_, nir, nir_opt_non_uniform_access);
      struct nir_lower_non_uniform_access_options opts = {
         .types = lower_non_uniform_access_types,
      };
      NIR_PASS(_, nir, nir_lower_non_uniform_access, &opts);
   }
}

#if PAN_ARCH == 15
/* A sample index past the last one wraps around in hardware, everything else that is out of bounds
 * is already as robustImageAccess2 wants it (tools/vulkan_imgrobust.c). Move such a fetch out of
 * the image instead. */
static bool
g2_robust_sample_index(nir_builder *b, nir_instr *instr, UNUSED void *data)
{
   if (instr->type != nir_instr_type_tex)
      return false;
   nir_tex_instr *tex = nir_instr_as_tex(instr);
   const int ms = nir_tex_instr_src_index(tex, nir_tex_src_ms_index);
   const int coord = nir_tex_instr_src_index(tex, nir_tex_src_coord);
   const int deref = nir_tex_instr_src_index(tex, nir_tex_src_texture_deref);
   if (ms < 0 || coord < 0 || deref < 0 || tex->sampler_dim != GLSL_SAMPLER_DIM_MS ||
       (nir_src_is_const(tex->src[ms].src) && nir_src_as_uint(tex->src[ms].src) == 0))
      return false;

   b->cursor = nir_before_instr(instr);
   nir_def *samples =
      nir_texture_samples(b, .texture_deref = nir_src_as_deref(tex->src[deref].src),
                          .dim = GLSL_SAMPLER_DIM_MS, .is_array = tex->is_array,
                          .dest_type = nir_type_int32);
   nir_def *in = nir_ult(b, nir_u2u32(b, tex->src[ms].src.ssa), samples);
   nir_def *c = tex->src[coord].src.ssa;
   nir_def *x = nir_bcsel(b, in, nir_channel(b, c, 0), nir_imm_intN_t(b, -1, c->bit_size));
   nir_src_rewrite(&tex->src[coord].src, nir_vector_insert_imm(b, c, x, 0));
   return true;
}
#endif

static void
panvk_lower_nir(struct panvk_device *dev, nir_shader *nir,
                uint32_t set_layout_count,
                struct vk_descriptor_set_layout *const *set_layouts,
                const struct vk_pipeline_robustness_state *rs,
                const struct vk_graphics_pipeline_state *state,
                struct panvk_shader_desc_info *desc_info,
                bool allow_merging_workgroups)
{
   mesa_shader_stage stage = nir->info.stage;

   NIR_PASS(_, nir, nir_opt_large_constants, NULL, 32);

   /* Run before descriptor and explicit-IO lowering so the memory derefs this
    * pass emits get lowered by them.
    */
   NIR_PASS(_, nir, panvk_nir_lower_cooperative_matrix,
            pan_subgroup_size(PAN_ARCH));

   const nir_opt_access_options access_options = {
      .is_vulkan = true,
   };
   NIR_PASS(_, nir, nir_opt_access, &access_options);

   const struct lower_ycbcr_state ycbcr_state = {
      .set_layout_count = set_layout_count,
      .set_layouts = set_layouts,
   };
   NIR_PASS(_, nir, nir_vk_lower_ycbcr_tex, lookup_ycbcr_conversion,
            &ycbcr_state);

   /* We need to do this before nir_lower_descriptors so any image_deref_size
    * intrinsics generated can be lowered there.
    */
   if (PAN_ARCH < 9)
      NIR_PASS(_, nir, pan_nir_lower_image_ms);

#if PAN_ARCH == 15
   if (rs->images == VK_PIPELINE_ROBUSTNESS_IMAGE_BEHAVIOR_ROBUST_IMAGE_ACCESS_2_EXT)
      NIR_PASS(_, nir, nir_shader_instructions_pass, g2_robust_sample_index,
               nir_metadata_control_flow, NULL);

   g2_collect_mem_uses(nir, set_layout_count, set_layouts, &desc_info->g2_mem);
   desc_info->g2_no_buffer_writes = g2_no_buffer_writes(&desc_info->g2_mem);
#endif

   panvk_per_arch(nir_lower_descriptors)(nir, dev, rs, set_layout_count,
                                         set_layouts, state, desc_info);

#if PAN_ARCH == 15
   /* PAN_G2_TEX_SIZE_FAU: see g2_tex_size_hoist(). Without the layout (independent sets,
    * shader objects with a missing layout), nothing is read from the host. Push sets too
    * (exp309): what a draw reads from the host copy is what the GPU copy made at that draw
    * holds, see g2_set_is_host_readable(). */
   desc_info->g2_host_sets = 0;
   desc_info->g2_indexable_sets = 0;
   for (uint32_t s = 0; (pan_g2_tex_size_fau() || pan_g2_ubo_push()) &&
                        s < MIN2(set_layout_count, MAX_SETS); s++) {
      if (!set_layouts[s])
         continue;
      const struct panvk_descriptor_set_layout *l =
         to_panvk_descriptor_set_layout(set_layouts[s]);
      if (!g2_set_is_host_readable(l))
         continue;
      desc_info->g2_host_sets |= BITFIELD_BIT(s);
      if (pan_g2_ubo_push() & (64 | 128)) {
         desc_info->g2_indexable_sets |= BITFIELD_BIT(s);
         for (uint32_t i = 0; i < l->binding_count; ++i) {
            if (l->bindings[i].flags & VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT) {
               desc_info->g2_indexable_sets &= ~BITFIELD_BIT(s);
               break;
            }
         }
      }
      desc_info->g2_host_desc_count[s] = l->desc_count;
   }
#endif

   NIR_PASS(_, nir, nir_split_var_copies);
   NIR_PASS(_, nir, nir_lower_var_copies);
   NIR_PASS(_, nir, nir_lower_memcpy);

   NIR_PASS(_, nir, nir_lower_explicit_io, nir_var_mem_ubo,
            panvk_buffer_ubo_addr_format(rs->uniform_buffers));
   NIR_PASS(_, nir, nir_lower_explicit_io, nir_var_mem_ssbo,
            panvk_buffer_ssbo_addr_format(panvk_ssbo_robustness(rs)));
   NIR_PASS(_, nir, nir_lower_explicit_io, nir_var_mem_push_const,
            nir_address_format_32bit_offset);
   NIR_PASS(_, nir, nir_lower_explicit_io, nir_var_mem_global,
            nir_address_format_64bit_global);

   /* nir_lower_ssbo lowers SSBO writes to unbounded store_global, so the
    * descriptor-level bounds check Mali HW does for native buffer
    * loads/stores is bypassed. Insert software bounds checks here for SSBO
    * accesses when robust storage buffer access is requested. */
   const bool robust_ssbo =
      panvk_ssbo_robustness(rs) != VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_DISABLED_EXT;
   if (robust_ssbo)
      NIR_PASS(_, nir, nir_lower_robust_access, is_robust_ssbo_intr, NULL);

   if (robust_ssbo || (PAN_ARCH == 15 && stage == MESA_SHADER_COMPUTE)) {
      NIR_PASS(_, nir, nir_opt_constant_folding);
      NIR_PASS(_, nir, nir_opt_dce);
   }

   panvk_lower_non_uniform(nir, allow_merging_workgroups);

#if PAN_ARCH >= 9
   NIR_PASS(_, nir, nir_shader_intrinsics_pass, valhall_lower_get_ssbo_size,
            nir_metadata_control_flow, NULL);
   NIR_PASS(_, nir, nir_shader_instructions_pass, valhall_pack_buf_idx,
            nir_metadata_control_flow, NULL);
#endif

   if (mesa_shader_stage_uses_workgroup(stage)) {
      NIR_PASS(_, nir, nir_lower_vars_to_explicit_types, nir_var_mem_shared,
               shared_type_info);

      NIR_PASS(_, nir, nir_lower_explicit_io, nir_var_mem_shared,
               nir_address_format_32bit_offset);
   }

   if (nir->info.zero_initialize_shared_memory && nir->info.shared_size > 0) {
      /* Align everything up to 16 bytes to take advantage of load store
       * vectorization. */
      nir->info.shared_size = align(nir->info.shared_size, 16);
      NIR_PASS(_, nir, nir_zero_initialize_shared_memory, nir->info.shared_size,
               16);

      /* We need to call lower_compute_system_values again because
       * nir_zero_initialize_shared_memory generates load_invocation_id which
       * has to be lowered to load_invocation_index.
       */
      NIR_PASS(_, nir, nir_lower_compute_system_values, NULL);
   }

   /* Needed to turn shader_temp into function_temp since the backend only
    * handles the latter for now.
    */
   NIR_PASS(_, nir, nir_lower_global_vars_to_local);

   nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));
   if (PANVK_DEBUG(NIR)) {
      mesa_logi("translated nir:");
      nir_log_shaderi(nir);
   }
}

static void
panvk_lower_nir_io_full_precision(nir_shader *nir)
{
   NIR_PASS(_, nir, nir_lower_var_copies);
   NIR_PASS(_, nir, nir_lower_indirect_derefs_to_if_else_trees,
            nir_var_shader_in | nir_var_shader_out, UINT32_MAX);
   NIR_PASS(_, nir, nir_lower_io, nir_var_shader_in | nir_var_shader_out,
            glsl_type_size, nir_lower_io_use_interpolated_input_intrinsics);

   /* nir_lower_io just computes offsets based on the original deref and
    * lower_indirect_derefs ensures that the array derefs have a constant
    * index.  Constant-fold to get us actual constants in in load/store
    * instructions.
    */
   NIR_PASS(_, nir, nir_opt_constant_folding);
}

static void
panvk_lower_nir_io(nir_shader *nir)
{
   panvk_lower_nir_io_full_precision(nir);
   pan_nir_lower_mediump_io(nir);
}

static VkResult
panvk_compile_nir(struct panvk_device *dev, nir_shader *nir,
                  VkShaderCreateFlagsEXT shader_flags,
                  const struct pan_compile_inputs *compile_input,
                  const struct vk_graphics_pipeline_state *state,
                  const uint32_t *noperspective_varyings,
                  struct panvk_shader_desc_info *desc_info,
                  struct panvk_shader_variant *shader);

#if PAN_ARCH == 9
/*
 * Geometry shader emulation on v9. Valhall's tiler takes vertices from a MALLOC_VERTEX job's
 * position shader and nothing else, so the Bifrost arrangement (vertex job writes varying
 * buffers, a compute job runs the geometry shader over them, the tiler reads what it wrote) is
 * rebuilt around that:
 *
 *  - the vertex shader is compiled a second way for a pipeline with a geometry shader: no IDVS,
 *    run as a COMPUTE job (one invocation per vertex record, y the instance), every output
 *    stored to memory in the record layout the emulation reads (panvk_gs_push in_pos and
 *    in_general: position at 16 bytes a record, one 16-byte slot per generic location);
 *  - the geometry shader is the same lowered compute shader as on Bifrost, leaving clip-space
 *    positions;
 *  - and the geometry shader carries a second variant, a vertex shader that reads its output
 *    vertices back by vertex index and hands them to the tiler, drawn as an indexed MALLOC_VERTEX
 *    job over the emulation's index buffer. The fragment shader is linked against it.
 */

/* One 16-byte slot per generic location in `written`, in location order. */
static uint32_t
v9_gs_record_layout(uint64_t written, uint32_t *offsets)
{
   uint32_t stride = 0;
   for (unsigned i = 0; i < 64; i++)
      offsets[i] = PANVK_GS_SLOT_UNUSED;
   u_foreach_bit64(loc, written) {
      if (loc < VARYING_SLOT_VAR0 || loc >= 64)
         continue;
      offsets[loc] = stride;
      stride += 16;
   }
   return stride;
}

static bool
v9_collect_vs_outputs(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   uint64_t *written = data;
   if (intr->intrinsic != nir_intrinsic_store_output)
      return false;
   nir_io_semantics sem = nir_intrinsic_io_semantics(intr);
   const unsigned loc =
      sem.location + (nir_src_is_const(intr->src[1]) ? nir_src_as_uint(intr->src[1]) : 0);
   if (loc < 64)
      *written |= BITFIELD64_BIT(loc);
   return false;
}

static void
v9_store_record(nir_builder *b, nir_def *base, nir_def *byte, nir_def *val)
{
   for (unsigned c = 0; c < val->num_components; c++) {
      nir_def *addr = nir_iadd(b, base, nir_u2u64(b, nir_iadd_imm(b, byte, c * 4)));
      nir_store_global(b, nir_channel(b, val, c), addr, .align_mul = 4, .write_mask = 0x1);
   }
}

static bool
v9_lower_vs_to_record(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   const struct panvk_shader_variant *v = data;

   switch (intr->intrinsic) {
   case nir_intrinsic_load_vertex_id:
      b->cursor = nir_before_instr(&intr->instr);
      nir_def_replace(&intr->def,
                      nir_iadd(b, nir_load_raw_vertex_id(b),
                               load_sysval(b, graphics, 32, vs.first_vertex)));
      return true;
   case nir_intrinsic_load_vertex_id_zero_base:
      b->cursor = nir_before_instr(&intr->instr);
      nir_def_replace(&intr->def, nir_load_raw_vertex_id(b));
      return true;
   case nir_intrinsic_store_output:
      break;
   default:
      return false;
   }

   b->cursor = nir_before_instr(&intr->instr);
   nir_io_semantics sem = nir_intrinsic_io_semantics(intr);
   const unsigned loc =
      sem.location + (nir_src_is_const(intr->src[1]) ? nir_src_as_uint(intr->src[1]) : 0);
   nir_def *val = intr->src[0].ssa;
   const nir_alu_type type = nir_intrinsic_src_type(intr);

   if (val->bit_size == 16) {
      switch (nir_alu_type_get_base_type(type)) {
      case nir_type_float:
         val = nir_f2f32(b, val);
         break;
      case nir_type_int:
         val = nir_i2i32(b, val);
         break;
      default:
         val = nir_u2u32(b, val);
         break;
      }
   }

   const bool is_pos = loc == VARYING_SLOT_POS;
   const bool is_generic = loc < 64 && v->gs.rec_offsets[loc] != PANVK_GS_SLOT_UNUSED;
   if (val->bit_size == 32 && (is_pos || is_generic)) {
      nir_def *rec =
         nir_iadd(b, nir_load_raw_vertex_id(b),
                  nir_imul(b, nir_load_instance_id(b),
                           load_sysval(b, graphics, 32, gs_io.instance_stride)));
      const unsigned comp = nir_intrinsic_component(intr) * 4;
      if (is_pos) {
         v9_store_record(b, load_sysval(b, graphics, 64, gs_io.pos),
                         nir_iadd_imm(b, nir_imul_imm(b, rec, 16), comp), val);
      } else {
         v9_store_record(b, load_sysval(b, graphics, 64, gs_io.general),
                         nir_iadd_imm(b, nir_imul_imm(b, rec, v->gs.rec_stride),
                                      v->gs.rec_offsets[loc] + comp),
                         val);
      }
   }

   nir_instr_remove(&intr->instr);
   return true;
}

/* The vertex shader of a pipeline with a geometry shader: records instead of varyings. */
static void
v9_lower_vs_for_gs(nir_shader *nir, struct panvk_shader_variant *variant)
{
   uint64_t written = 0;
   nir_shader_intrinsics_pass(nir, v9_collect_vs_outputs, nir_metadata_all, &written);
   variant->gs.rec_stride = v9_gs_record_layout(written, variant->gs.rec_offsets);
   variant->gs.vs_for_gs = true;
   NIR_PASS(_, nir, nir_shader_intrinsics_pass, v9_lower_vs_to_record,
            nir_metadata_control_flow, variant);
   nir->info.outputs_written = 0;
}

struct v9_gs_out {
   unsigned loc;
   unsigned ncomp;
};

/* The geometry shader's generic outputs, before the lowering turns them into stores. */
static unsigned
v9_collect_gs_outputs(nir_shader *nir, struct v9_gs_out *outs, uint64_t *written)
{
   unsigned n = 0;
   *written = 0;
   nir_foreach_shader_out_variable(var, nir) {
      if (var->data.compact || var->data.location < VARYING_SLOT_VAR0)
         continue;
      const struct glsl_type *type = var->type;
      const unsigned elems = glsl_type_is_array(type) ? glsl_get_length(type) : 1;
      const struct glsl_type *elem = glsl_type_is_array(type) ? glsl_get_array_element(type) : type;
      if (!glsl_type_is_vector_or_scalar(elem) || glsl_get_bit_size(elem) != 32)
         continue;
      for (unsigned e = 0; e < elems; e++) {
         const unsigned loc = var->data.location + e;
         if (loc >= 64)
            continue;
         const unsigned ncomp = var->data.location_frac + glsl_get_vector_elements(elem);
         bool found = false;
         for (unsigned i = 0; i < n; i++) {
            if (outs[i].loc == loc) {
               outs[i].ncomp = MAX2(outs[i].ncomp, ncomp);
               found = true;
            }
         }
         if (!found && n < 32)
            outs[n++] = (struct v9_gs_out){.loc = loc, .ncomp = MIN2(ncomp, 4)};
         *written |= BITFIELD64_BIT(loc);
      }
   }
   return n;
}

static nir_def *
v9_load_record(nir_builder *b, nir_def *base, nir_def *byte, unsigned ncomp)
{
   nir_def *c[4];
   for (unsigned i = 0; i < ncomp; i++) {
      nir_def *addr = nir_iadd(b, base, nir_u2u64(b, nir_iadd_imm(b, byte, i * 4)));
      c[i] = nir_load_global(b, 1, 32, addr, .align_mul = 4);
   }
   return nir_vec(b, c, ncomp);
}

/* The rasterization variant of a geometry shader: output vertex gl_VertexIndex of the emulation,
 * position and generic slots, raw 32-bit words (the fragment shader's own format reads them). */
static VkResult
v9_build_gs_rast(struct panvk_device *dev, const struct v9_gs_out *outs, unsigned n,
                 const struct panvk_shader_variant *gs, VkShaderCreateFlagsEXT flags,
                 const struct pan_compile_inputs *gs_inputs,
                 const struct vk_graphics_pipeline_state *state,
                 const uint32_t *noperspective_varyings,
                 const struct vk_pipeline_robustness_state *rs,
                 struct panvk_shader_variant *variant)
{
   const nir_shader_compiler_options *opts =
      pan_get_nir_shader_compiler_options(PAN_ARCH, MESA_SHADER_VERTEX, false);
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_VERTEX, opts, "panvk-gs-rast");
   b.shader->info.internal = true;

   nir_def *vid = nir_load_vertex_id(&b);
   nir_def *pos_base = load_sysval(&b, graphics, 64, gs_io.pos);
   nir_def *gen_base = load_sysval(&b, graphics, 64, gs_io.general);

   nir_variable *pos =
      nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "gl_Position");
   pos->data.location = VARYING_SLOT_POS;
   nir_store_var(&b, pos, v9_load_record(&b, pos_base, nir_imul_imm(&b, vid, 16), 4), 0xf);

   for (unsigned i = 0; i < n; i++) {
      char name[16];
      snprintf(name, sizeof(name), "o%u", outs[i].loc);
      nir_variable *var = nir_variable_create(
         b.shader, nir_var_shader_out, glsl_vector_type(GLSL_TYPE_UINT, outs[i].ncomp), name);
      var->data.location = outs[i].loc;
      nir_def *byte = nir_iadd_imm(&b, nir_imul_imm(&b, vid, gs->gs.rec_stride),
                                   gs->gs.rec_offsets[outs[i].loc]);
      nir_store_var(&b, var, v9_load_record(&b, gen_base, byte, outs[i].ncomp),
                    BITFIELD_MASK(outs[i].ncomp));
   }

   nir_shader *nir = b.shader;
   struct panvk_shader_desc_info desc_info = {0};
   panvk_lower_nir(dev, nir, 0, NULL, rs, state, &desc_info, false);
   nir_assign_io_var_locations(nir, nir_var_shader_out);
   panvk_lower_nir_io(nir);
   NIR_PASS(_, nir, nir_opt_constant_folding);

   struct pan_compile_inputs inputs = *gs_inputs;
   inputs.no_idvs = false;
   struct pan_varying_layout varying_layout;
   pan_varying_collect_formats(&varying_layout, nir, inputs.arch);
   pan_build_varying_layout_compact(&varying_layout, nir, inputs.arch);
   inputs.varying_layout = &varying_layout;

   variant->own_bin = true;
   VkResult result = panvk_compile_nir(dev, nir, flags, &inputs, state, noperspective_varyings,
                                       &desc_info, variant);
   ralloc_free(nir);
   return result;
}
#endif

/* Whether the shader reads textures or images: barrier waits the vertex/tiler
 * subqueue defers have to be emitted before such a vertex shader runs. */
static bool
g2_nir_reads_images(nir_shader *nir)
{
   nir_foreach_function_impl(impl, nir) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type == nir_instr_type_tex)
               return true;
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            const char *name =
               nir_intrinsic_infos[nir_instr_as_intrinsic(instr)->intrinsic].name;
            /* By now sampling may be texs_2d_pan or texc0_pan, and loads from images and texel buffers
             * load_tex_pan. */
            if (strstr(name, "image") || strstr(name, "_tex_") || strstr(name, "texel") ||
                !strncmp(name, "tex", 3))
               return true;
         }
      }
   }
   return false;
}

/* Whether the shader accesses global memory (storage buffers are lowered to it). */
static bool
g2_nir_uses_global(nir_shader *nir)
{
   nir_foreach_function_impl(impl, nir) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            const char *name =
               nir_intrinsic_infos[nir_instr_as_intrinsic(instr)->intrinsic].name;
            if (strstr(name, "global") || strstr(name, "ssbo"))
               return true;
         }
      }
   }
   return false;
}

/* Whether the shader stores to or atomically updates global memory (storage buffers are
 * lowered to it), as opposed to images. */
static bool
g2_nir_writes_buffers(nir_shader *nir)
{
   nir_foreach_function_impl(impl, nir) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            const char *name =
               nir_intrinsic_infos[nir_instr_as_intrinsic(instr)->intrinsic].name;
            if ((strstr(name, "global") || strstr(name, "ssbo")) &&
                (strstr(name, "store") || strstr(name, "atomic")))
               return true;
         }
      }
   }
   return false;
}

#if PAN_ARCH == 15
static bool
g2_filter_offset(nir_scalar offset)
{
   if (!nir_scalar_is_alu(offset) || nir_scalar_alu_op(offset) != nir_op_bcsel)
      return false;

   for (unsigned i = 1; i <= 2; ++i) {
      nir_scalar v = nir_scalar_chase_alu_src(offset, i);
      if (!nir_scalar_is_const(v) || nir_scalar_as_int(v) < -8 || nir_scalar_as_int(v) > 8)
         return false;
   }
   return true;
}

static bool
g2_filter_axis(nir_scalar coord, unsigned axis)
{
   for (unsigned i = 0; i < 8 && nir_scalar_is_alu(coord); ++i) {
      switch (nir_scalar_alu_op(coord)) {
      case nir_op_iadd:
      case nir_op_ishl:
      case nir_op_imin:
      case nir_op_imax:
         if (nir_src_is_divergent(&nir_scalar_as_alu(coord)->src[1].src) &&
             (nir_scalar_alu_op(coord) != nir_op_iadd ||
              !g2_filter_offset(nir_scalar_chase_alu_src(coord, 1))))
            return false;
         coord = nir_scalar_chase_alu_src(coord, 0);
         break;
      default:
         return false;
      }
   }

   return nir_scalar_is_intrinsic(coord) &&
          nir_scalar_intrinsic_op(coord) == nir_intrinsic_load_global_invocation_id &&
          coord.comp == axis;
}

static bool
g2_horizontal_filter(nir_shader *nir)
{
   if (nir->info.internal || nir->info.workgroup_size_variable ||
       nir->info.workgroup_size[0] != 8 || nir->info.workgroup_size[1] != 8 ||
       nir->info.workgroup_size[2] != 1 || nir->info.shared_size)
      return false;

   struct {
      nir_def *handle;
      nir_scalar y[3];
      unsigned rows;
   } image[4];
   unsigned images = 0, rows = 0, taps = 0;

   nir_foreach_function_impl(impl, nir) {
      bool have_divergence = false;
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_tex)
               continue;

            nir_tex_instr *tex = nir_instr_as_tex(instr);
            if (tex->op != nir_texop_txf || tex->sampler_dim != GLSL_SAMPLER_DIM_2D ||
                tex->is_array)
               return false;

            int h = nir_tex_instr_src_index(tex, nir_tex_src_texture_handle);
            int c = nir_tex_instr_src_index(tex, nir_tex_src_backend1);
            if (h < 0 || c < 0 || !nir_src_is_const(tex->src[h].src))
               return false;

            if (!have_divergence) {
               nir_metadata_require(impl, nir_metadata_divergence);
               have_divergence = true;
            }

            nir_def *xy = tex->src[c].src.ssa;
            if (xy->num_components != 2 || !g2_filter_axis(nir_scalar_resolved(xy, 0), 0))
               return false;

            nir_def *handle = tex->src[h].src.ssa;
            unsigned i = 0;
            while (i < images && image[i].handle != handle)
               i++;
            if (i == images) {
               if (images == ARRAY_SIZE(image))
                  return false;
               image[i].handle = handle;
               image[i].rows = 0;
               images++;
            }

            nir_scalar y = nir_scalar_resolved(xy, 1);
            unsigned j = 0;
            while (j < image[i].rows && !nir_scalar_equal(image[i].y[j], y))
               j++;
            if (j == image[i].rows) {
               if (j == ARRAY_SIZE(image[i].y) || !g2_filter_axis(y, 1))
                  return false;
               image[i].y[image[i].rows++] = y;
               rows++;
            }
            taps++;
         }
      }
   }

   return taps >= 16 && taps >= 3 * rows;
}

/* PAN_G2_ISEL bit 27: visit a 4x4 or 4x2 rectangle of workgroups
 * consecutively in image filters. Leave buffer and atomic workloads alone.
 */
static bool
g2_tile_groups(nir_shader *nir)
{
   unsigned size = nir->info.workgroup_size[0];
   if (nir->info.internal || nir->info.workgroup_size_variable ||
       size < 4 || size > 16 || !util_is_power_of_two_nonzero(size) ||
       nir->info.workgroup_size[1] != size || nir->info.workgroup_size[2] != 1)
      return false;

   unsigned samples = 0, instructions = 0;
   bool stores = false, global_id = false;
   nir_foreach_function_impl(impl, nir) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            /* Avoid perturbing allocation in large, spill-prone kernels. */
            if (++instructions > 1024)
               return false;
            if (instr->type == nir_instr_type_tex) {
               nir_tex_instr *tex = nir_instr_as_tex(instr);
               if (tex->sampler_dim == GLSL_SAMPLER_DIM_2D &&
                   !nir_tex_instr_is_query(tex))
                  samples++;
            }
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
            /* pan_nir_lower_image lowers compute image stores to this op. */
            if (intr->intrinsic == nir_intrinsic_store_global_cvt_pan) {
               stores = true;
               continue;
            }
            const char *name = nir_intrinsic_infos[intr->intrinsic].name;
            if (strstr(name, "atomic") || strstr(name, "store_global") ||
                strstr(name, "store_ssbo") ||
                intr->intrinsic == nir_intrinsic_load_workgroup_id ||
                intr->intrinsic == nir_intrinsic_load_workgroup_index)
               return false;
            if (intr->intrinsic == nir_intrinsic_load_global_invocation_id) {
               if (intr->def.bit_size != 32 || intr->def.num_components != 3)
                  return false;
               global_id = true;
            }
         }
      }
   }
   /* Count samples after unrolling. Copies can't amortize the ID arithmetic. */
   return samples >= 8 && stores && global_id;
}
#endif

static VkResult
panvk_compile_nir(struct panvk_device *dev, nir_shader *nir,
                  VkShaderCreateFlagsEXT shader_flags,
                  const struct pan_compile_inputs *compile_input,
                  const struct vk_graphics_pipeline_state *state,
                  const uint32_t *noperspective_varyings,
                  struct panvk_shader_desc_info *desc_info,
                  struct panvk_shader_variant *shader)
{
   const bool dump_asm =
      shader_flags & VK_SHADER_CREATE_CAPTURE_INTERNAL_REPRESENTATIONS_BIT_MESA;

   /* We're going to modify this so make our own copy to be nicer to callers */
   struct pan_compile_inputs input = *compile_input;

   pan_postprocess_nir(nir, &input, &shader->info);
#if PAN_ARCH == 15
   const bool horizontal_filter = nir->info.stage == MESA_SHADER_COMPUTE &&
                                  !shader->gs.poly && g2_horizontal_filter(nir);
#endif

   if (noperspective_varyings && nir->info.stage == MESA_SHADER_VERTEX) {
      NIR_PASS(_, nir, nir_inline_sysval,
               nir_intrinsic_load_noperspective_varyings_pan,
               *noperspective_varyings);
   }

   struct panvk_lower_sysvals_context lower_sysvals_ctx = {
      .shader = shader,
      .state = state,
#if PAN_ARCH == 15
      .tile_groups = nir->info.stage == MESA_SHADER_COMPUTE && !shader->gs.poly &&
                     (pan_g2_isel() & BITFIELD_BIT(27)) && g2_tile_groups(nir),
      /* Only the final shader key includes DISPATCH_BASE. Keep the shared
       * precompiled NIR valid for dispatches with a nonzero base.
       */
      .zero_dispatch_base = nir->info.stage == MESA_SHADER_COMPUTE &&
                            !shader->gs.poly && !nir->info.internal &&
                            !(shader_flags & VK_SHADER_CREATE_DISPATCH_BASE_BIT_EXT) &&
                            (pan_g2_bda_push() & BITFIELD_BIT(8)),
#endif
   };

   NIR_PASS(_, nir, nir_shader_instructions_pass, panvk_lower_sysvals,
            nir_metadata_control_flow, &lower_sysvals_ctx);

   lower_load_push_consts(nir, shader);
#if PAN_ARCH == 15
   if (!shader->gs.poly) {
      g2_promote_bda_consts(nir, shader);
      g2_promote_ubo_consts(nir, shader, desc_info);
      g2_promote_indexed_ubo(nir, shader, desc_info);
      input.fau.prefer_frequent_immediates =
         nir->info.stage == MESA_SHADER_FRAGMENT && shader->fau.indexed.stride;
      g2_pilot_hoist(nir, shader);
      g2_tex_size_hoist(nir, shader, desc_info);
      g2_zs_guard_find(nir, shader);
   }
#endif

   /* Reserve sysvals/push-const, the compiler may fill the remaining space with
    * promoted constants. */
   input.fau.reserved = shader->fau.total_count * 2;
   input.fau.promote_immediates = true;

   struct util_dynarray binary = UTIL_DYNARRAY_INIT;
   const unsigned scratch_B = nir->scratch_size;
   struct blob g2_dump = {0};
   /* PANVK_G2_DUMP_PRE=1: each compiling thread writes the NIR it is about to compile to
    * /data/data/<package>/cache/g2pre-<tid>.nir and deletes it when the compile returns, so
    * after a crash in the compiler the files left are the shaders that were in flight.
    * 2: keep every one, as g2pre-h<hash>.nir. tools/replay_nir reads them. Independent of
    * PANVK_G2_DIAGNOSTICS. */
   static int g2_dump_pre = -1;
   if (g2_dump_pre < 0)
      g2_dump_pre = debug_get_num_option("PANVK_G2_DUMP_PRE", 0);
   if (PAN_ARCH == 15 && (panvk_g2_diagnostics || g2_dump_pre) &&
       (nir->info.stage == MESA_SHADER_VERTEX ||
        nir->info.stage == MESA_SHADER_FRAGMENT)) {
      struct pan_compile_inputs saved_inputs = input;
      saved_inputs.model = NULL;
      saved_inputs.varying_layout = NULL;
      blob_init(&g2_dump);
      blob_write_bytes(&g2_dump, "G2NIR001", 8);
      blob_write_uint32(&g2_dump, nir->info.stage);
      blob_write_uint32(&g2_dump, 1);
      blob_write_uint32(&g2_dump, sizeof(saved_inputs));
      blob_write_uint32(&g2_dump, sizeof(shader->info));
      blob_write_uint32(&g2_dump, input.varying_layout ? sizeof(*input.varying_layout) : 0);
      blob_write_bytes(&g2_dump, &saved_inputs, sizeof(saved_inputs));
      blob_write_bytes(&g2_dump, &shader->info, sizeof(shader->info));
      if (input.varying_layout)
         blob_write_bytes(&g2_dump, input.varying_layout, sizeof(*input.varying_layout));
      nir_serialize(&g2_dump, nir, true);
   }
   /* Before the backend lowers UBO loads it promotes. */
   const bool g2_global = g2_nir_uses_global(nir);
   const bool g2_wbuf = g2_nir_writes_buffers(nir);
   char g2_pre_path[192] = "";
#ifdef __ANDROID__
   if (g2_dump_pre && g2_dump.data && !g2_dump.out_of_memory) {
      char pkg[128] = "";
      FILE *c = fopen("/proc/self/cmdline", "rb");
      if (c) {
         size_t n = fread(pkg, 1, sizeof(pkg) - 1, c);
         pkg[n] = 0;
         fclose(c);
      }
      char *colon = strchr(pkg, ':');
      if (colon)
         *colon = 0;
      if (pkg[0] && !strchr(pkg, '/')) {
         if (g2_dump_pre == 2)
            snprintf(g2_pre_path, sizeof(g2_pre_path), "/data/data/%s/cache/g2pre-h%08x.nir",
                     pkg, _mesa_hash_data(g2_dump.data, g2_dump.size));
         else
            snprintf(g2_pre_path, sizeof(g2_pre_path), "/data/data/%s/cache/g2pre-%d.nir", pkg,
                     (int)gettid());
         FILE *f = fopen(g2_pre_path, "wb");
         if (f) {
            fwrite(g2_dump.data, 1, g2_dump.size, f);
            fclose(f);
         } else {
            g2_pre_path[0] = 0;
         }
      }
   }
#endif
   pan_shader_compile(nir, &input, &binary, &shader->info);
   if (g2_pre_path[0] && g2_dump_pre != 2)
      unlink(g2_pre_path);
   shader->info.reads_images = g2_nir_reads_images(nir);
   shader->info.uses_global = g2_global;
   shader->info.writes_buffers = g2_wbuf;
#if PAN_ARCH == 15
   if (nir->info.stage == MESA_SHADER_COMPUTE)
      shader->info.cs.g2_horizontal_filter = horizontal_filter;
#endif
   /* PANVK_G2_MARK, see panvk_vX_cmd_dispatch.c. */
   if (PAN_ARCH == 15 && (dev->g2_mark || dev->g2_cprof) && nir->info.stage == MESA_SHADER_COMPUTE)
      mesa_logi("panvk mark: compiled %08x (%u bytes) from %02x%02x%02x%02x",
                _mesa_hash_data(binary.data, binary.size), (unsigned)binary.size,
                nir->info.source_blake3[0], nir->info.source_blake3[1],
                nir->info.source_blake3[2], nir->info.source_blake3[3]);
   /* PANVK_G2_DUMP_SPV (see vk_spirv_to_nir()): which module each binary came from. The hash
    * and size are the ones PANVK_G2_DUMP_BIN and PANVK_G2_FS_PROFILE print. */
   if (PAN_ARCH == 15 && nir->info.name && !strncmp(nir->info.name, "g2spv-", 6)) {
      FILE *f = fopen("/storage/emulated/0/Download/panvk-spv/map.txt", "a");
      if (f) {
         /* Then the compiler's stats for the binary (and for the IDVS varying shader of a
          * vertex shader): instrs, ls, t, v, uniforms used (FAU words / 2), spills:fills. */
         const struct valhall_stats *st = &shader->info.stats.valhall;
         const struct valhall_stats *sv = &shader->info.stats_idvs_varying.valhall;
         unsigned promo_words = 0;
         for (unsigned r = 0; r < shader->fau.promo_count; r++)
            promo_words += shader->fau.promo[r].nwords;
         fprintf(f, "%u %08x %u %s i=%u ls=%.0f t=%.0f v=%.0f u=%u sp=%u:%u | i=%u ls=%.0f u=%u "
                    "fau=%u promo=%u:%u\n",
                 (unsigned)nir->info.stage,
                 _mesa_hash_data(binary.data, binary.size), (unsigned)binary.size,
                 nir->info.name, st->instrs, st->ls, st->t, st->v, st->uniforms_used,
                 st->spills, st->fills, sv->instrs, sv->ls, sv->uniforms_used,
                 shader->fau.total_count, shader->fau.promo_count, promo_words);
         fclose(f);
      }
   }
   if (g2_dump.data && nir->info.stage == MESA_SHADER_FRAGMENT) {
      static uint32_t g2_fs_dumped;
      /* PANVK_G2_DUMP_FS_MIN / PANVK_G2_DUMP_FS_COUNT: smallest binary dumped and how many */
      if (panvk_g2_diagnostics && !g2_dump.out_of_memory &&
          binary.size >= debug_get_num_option("PANVK_G2_DUMP_FS_MIN", 14000) &&
          p_atomic_inc_return(&g2_fs_dumped) <=
             debug_get_num_option("PANVK_G2_DUMP_FS_COUNT", 96)) {
         char path[128];
         snprintf(path, sizeof(path),
                  "/storage/emulated/0/Download/panvk-vsdump/fs-%u-bin%u-%08x.nir",
                  g2_fs_dumped, (unsigned)binary.size, _mesa_hash_data(binary.data, binary.size));
         FILE *f = fopen(path, "wb");
         if (f) {
            fwrite(g2_dump.data, 1, g2_dump.size, f);
            fclose(f);
         }
      }
      blob_finish(&g2_dump);
   } else if (g2_dump.data) {
      static uint32_t g2_dumped;
      /* PANVK_G2_DUMP_VS_LS: also dump vertex shaders with at least this many load/store
       * cycles (0: only the ones with a stack); the file name carries the module name. */
      const unsigned vs_ls = debug_get_num_option("PANVK_G2_DUMP_VS_LS", 0);
      if (panvk_g2_diagnostics && !g2_dump.out_of_memory &&
          (shader->info.tls_size >= 256 ||
           (vs_ls && shader->info.stats.valhall.ls >= vs_ls)) &&
          p_atomic_inc_return(&g2_dumped) <= (vs_ls ? 2048 : 64)) {
         char path[160];
         snprintf(path, sizeof(path),
                  "/storage/emulated/0/Download/panvk-vsdump/vs-%u-tls%u-%s.nir",
                  g2_dumped, shader->info.tls_size,
                  nir->info.name ? nir->info.name : "x");
         FILE *f = fopen(path, "wb");
         if (f) {
            fwrite(g2_dump.data, 1, g2_dump.size, f);
            fclose(f);
         }
      }
      blob_finish(&g2_dump);
   }

   /* debug.mesa.panvk.g2.log.shaders=1: one logcat line per shader that spills
    * or needs a stack, to tie slow passes to register pressure. */
   if (PAN_ARCH >= 9 && shader->info.stats.isa == PAN_STAT_VALHALL) {
      static int log_shaders = -1;
      if (log_shaders < 0)
         log_shaders = debug_get_bool_option("PANVK_G2_LOG_SHADERS", false);
      const struct valhall_stats *st = &shader->info.stats.valhall;
      if (log_shaders && (shader->info.tls_size || st->spills || st->fills)) {
         mesa_logi("panvk-shader: stage %u instrs %u cycles %.1f regs %u "
                   "threads %u tls %u scratch %u spills %u fills %u bytes %u",
                   nir->info.stage, st->instrs, st->cycles,
                   shader->info.work_reg_count, st->threads,
                   shader->info.tls_size, scratch_B, st->spills, st->fills,
                   (unsigned)binary.size);
      }
   }

   /* Propagate potential additional FAU values into the panvk info struct. */
   /* FAU consts are pushed as 32bit values, but total_count is for 64bit
    * ones. */
   shader->fau.total_count = DIV_ROUND_UP(shader->info.fau.count, 2);
   if (PAN_ARCH == 15 && panvk_g2_diagnostics)
      panvk_g2_trace("shader ready stage=%u regs=%u tls=%u scratch=%u fau=%u bytes=%u",
                     nir->info.stage, shader->info.work_reg_count,
                     shader->info.tls_size, scratch_B, shader->info.fau.count, binary.size);

   void *bin_ptr = util_dynarray_element(&binary, uint8_t, 0);
   unsigned bin_size = util_dynarray_num_elements(&binary, uint8_t);

   shader->bin_size = 0;
   shader->bin_ptr = NULL;

   if (bin_size) {
      void *data = malloc(bin_size);

      if (data == NULL)
         return panvk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);

      memcpy(data, bin_ptr, bin_size);
      shader->bin_size = bin_size;
      shader->bin_ptr = data;
   }
   util_dynarray_fini(&binary);

#if PAN_ARCH < 9
   if (nir->constant_data_size) {
      shader->data_ptr = mem_dup(nir->constant_data, nir->constant_data_size);

      if (shader->data_ptr == NULL)
         return panvk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);

      shader->data_size = nir->constant_data_size;
   }
#endif

   if (dump_asm) {
      shader->nir_str = nir_shader_as_str(nir, NULL);

      char *data = NULL;
      size_t disasm_size = 0;

      if (shader->bin_size) {
         struct u_memstream mem;
         if (u_memstream_open(&mem, &data, &disasm_size)) {
            FILE *const stream = u_memstream_get(&mem);
            struct panvk_physical_device *phys_dev =
               to_panvk_physical_device(dev->vk.physical);
            pan_disassemble(stream, shader->bin_ptr, shader->bin_size,
                            phys_dev->kmod.dev->props.gpu_id, false);
            if (nir->constant_data_size) {
               fprintf(stream, "constant data (%u bytes):\n",
                       nir->constant_data_size);
               u_hexdump_words(stream, nir->constant_data, nir->constant_data_size);
            }
            u_memstream_close(&mem);
         }
      }

      char *asm_str = malloc(disasm_size + 1);
      memcpy(asm_str, data, disasm_size);
      asm_str[disasm_size] = '\0';
      free(data);

      shader->asm_str = asm_str;
   }

   /* Pad the total to the 64-bit-aligned FAU count; it's used to initialize the
    * RSD in pan_shader_prepare_rsd().
    */
   shader->info.fau.count = shader->fau.total_count * 2;

#if PAN_ARCH < 9
   /* Patch the descriptor count */
   shader->info.ubo_count =
      desc_info->others.count[PANVK_BIFROST_DESC_TABLE_UBO] +
      desc_info->dyn_ubos.count;
   shader->info.texture_count =
      desc_info->others.count[PANVK_BIFROST_DESC_TABLE_TEXTURE];
   shader->info.sampler_count =
      desc_info->others.count[PANVK_BIFROST_DESC_TABLE_SAMPLER];

   /* Dummy sampler. */
   if (!shader->info.sampler_count && shader->info.texture_count)
      shader->info.sampler_count++;

   if (nir->info.stage == MESA_SHADER_VERTEX) {
      /* We leave holes in the attribute locations, but pan_shader.c assumes the
       * opposite. Patch attribute_count accordingly, so
       * pan_shader_prepare_rsd() does what we expect.
       */
      uint32_t gen_attribs =
         (shader->info.attributes_read & VERT_BIT_GENERIC_ALL) >>
         VERT_ATTRIB_GENERIC0;

      shader->info.attribute_count = util_last_bit(gen_attribs);

      /* NULL IDVS shaders are not allowed. */
      if (!bin_size)
         shader->info.vs.idvs = false;
   }

   /* Image attributes start at MAX_VS_ATTRIBS in the VS attribute table,
    * and zero in other stages.
    */
   if (desc_info->others.count[PANVK_BIFROST_DESC_TABLE_IMG] > 0)
      shader->info.attribute_count =
         desc_info->others.count[PANVK_BIFROST_DESC_TABLE_IMG] +
         (nir->info.stage == MESA_SHADER_VERTEX ? MAX_VS_ATTRIBS : 0);
#endif

   switch (nir->info.stage) {
   case MESA_SHADER_COMPUTE:
   case MESA_SHADER_KERNEL:
      shader->cs.local_size.x = nir->info.workgroup_size[0];
      shader->cs.local_size.y = nir->info.workgroup_size[1];
      shader->cs.local_size.z = nir->info.workgroup_size[2];
      break;

   case MESA_SHADER_FRAGMENT:
      shader->fs.earlyzs_lut = pan_earlyzs_analyze(&shader->info, PAN_ARCH);
#if PAN_ARCH == 15
      g2_earlyzs_lut_nd(shader);
#endif
      break;

   default:
      break;
   }

   return VK_SUCCESS;
}

#if PAN_ARCH >= 9
static enum mali_flush_to_zero_mode
shader_ftz_mode(struct panvk_shader_variant *shader)
{
   if (shader->info.ftz_fp32) {
      if (shader->info.ftz_fp16)
         return MALI_FLUSH_TO_ZERO_MODE_ALWAYS;
      else
         return MALI_FLUSH_TO_ZERO_MODE_DX11;
   } else {
      /* We don't have a "flush FP16, preserve FP32" mode, but APIs
       * should not be able to generate that.
       */
      assert(!shader->info.ftz_fp16 && !shader->info.ftz_fp32);
      return MALI_FLUSH_TO_ZERO_MODE_PRESERVE_SUBNORMALS;
   }
}
#endif

static VkResult
panvk_shader_upload(struct panvk_device *dev,
                    struct panvk_shader_variant *shader,
                    const VkAllocationCallbacks *pAllocator)
{
   shader->code_mem = (struct panvk_priv_mem){0};

#if PAN_ARCH < 9
   shader->data_mem = (struct panvk_priv_mem){0};
   shader->rsd = (struct panvk_priv_mem){0};
#else
   shader->spd = (struct panvk_priv_mem){0};
#endif

   if (!shader->bin_size)
      return VK_SUCCESS;

   shader->code_mem = panvk_pool_upload_aligned(
      &dev->mempools.exec, shader->bin_ptr, shader->bin_size, 128);
   if (!panvk_priv_mem_check_alloc(shader->code_mem))
      return panvk_error(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY);

#if PAN_ARCH == 15
   if (shader->fau.promo_count && !p_atomic_read(&dev->g2_promo_seen) &&
       !p_atomic_xchg(&dev->g2_promo_seen, 1))
      mesa_logi("panvk g2: first shader with promoted words (stage %u, %u runs)",
                (unsigned)shader->info.stage, (unsigned)shader->fau.promo_count);

   /* debug.mesa.panvk.g2.dump.bin=1: write the code of every shader this process loads
    * (compiled or from a cache) to Download/panvk-bin/<stage>-<hash>.bin, for offline decoding
    * with tools/v15_bin_stats.py (counts of buffer loads, conversions and moves). A 16-byte header
    * holds stage, code size, work registers and FAU words. Off by default. */
   static int g2_dump_bin = -1;
   if (g2_dump_bin < 0)
      g2_dump_bin = debug_get_bool_option("PANVK_G2_DUMP_BIN", false);
   if (g2_dump_bin) {
      char path[160];
      snprintf(path, sizeof(path), "/storage/emulated/0/Download/panvk-bin/%u-%08x.bin",
               shader->info.stage, _mesa_hash_data(shader->bin_ptr, shader->bin_size));
      FILE *f = fopen(path, "wbx");
      if (f) {
         const uint32_t header[4] = {shader->info.stage, shader->bin_size,
                                     shader->info.work_reg_count, shader->info.fau.count};
         fwrite(header, sizeof(header), 1, f);
         fwrite(shader->bin_ptr, 1, shader->bin_size, f);
         fclose(f);
      }
   }
#endif

#if PAN_ARCH >= 9
   /* The inline constant pool is addressed as PC plus a 32-bit offset */
   ASSERTED uint64_t code_dev_addr = panvk_priv_mem_dev_addr(shader->code_mem);
   assert(code_dev_addr >> 32 == (code_dev_addr + shader->bin_size - 1) >> 32);
#endif

#if PAN_ARCH < 9
   if (shader->data_size) {
      shader->data_mem = panvk_pool_upload_aligned(
         &dev->mempools.rw, shader->data_ptr, shader->data_size, 64);
      if (!panvk_priv_mem_check_alloc(shader->data_mem))
         return panvk_error(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY);
   }

   if (shader->info.stage == MESA_SHADER_FRAGMENT)
      return VK_SUCCESS;

   shader->rsd = panvk_pool_alloc_desc(&dev->mempools.rw, RENDERER_STATE);
   if (!panvk_priv_mem_check_alloc(shader->rsd))
      return panvk_error(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY);

   panvk_priv_mem_write_desc(shader->rsd, 0, RENDERER_STATE, cfg) {
      pan_shader_prepare_rsd(&shader->info,
                             panvk_shader_variant_get_dev_addr(shader), &cfg);
   }
#else
   if (shader->info.stage != MESA_SHADER_VERTEX) {
      shader->spd = panvk_pool_alloc_desc(&dev->mempools.rw, SHADER_PROGRAM);
      if (!panvk_priv_mem_check_alloc(shader->spd))
         return panvk_error(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY);

      panvk_priv_mem_write_desc(shader->spd, 0, SHADER_PROGRAM, cfg) {
         cfg.stage = pan_shader_stage(&shader->info);

         if (cfg.stage == MALI_SHADER_STAGE_FRAGMENT)
            cfg.fragment_coverage_bitmask_type = MALI_COVERAGE_BITMASK_TYPE_GL;
#if PAN_ARCH < 12
         else if (cfg.stage == MALI_SHADER_STAGE_VERTEX)
            cfg.vertex_warp_limit = MALI_WARP_LIMIT_HALF;
#endif

         unsigned g2_regs = shader->info.work_reg_count;
         /* Measurement only: declare at least this many registers per thread for fragment
          * shaders, to time the same binary at a lower occupancy. Rounding up is safe. */
         if (cfg.stage == MALI_SHADER_STAGE_FRAGMENT)
            g2_regs = MAX2(g2_regs, debug_get_num_option("PANVK_G2_FS_REGS_MIN", 0));
         cfg.register_allocation = pan_register_allocation(g2_regs);
         cfg.binary = panvk_shader_variant_get_dev_addr(shader);
         cfg.preload.r48_r63 = (shader->info.preload >> (PAN_ARCH >= 15 ? 0 : 48));
         cfg.flush_to_zero_mode = shader_ftz_mode(shader);

         if (cfg.stage == MALI_SHADER_STAGE_FRAGMENT)
            cfg.requires_helper_threads = shader->info.contains_barrier;
      }
   } else {
#if PAN_ARCH >= 12
      /* Measurement only: declare at least this many registers per thread for vertex shaders.
       * Rounding up is safe. */
      const unsigned g2_vs_regs =
         MAX2(shader->info.work_reg_count, debug_get_num_option("PANVK_G2_VS_REGS_MIN", 0));
      shader->spds.all_points =
         panvk_pool_alloc_desc(&dev->mempools.rw, SHADER_PROGRAM);
      if (!panvk_priv_mem_check_alloc(shader->spds.all_points))
         return panvk_error(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY);

      panvk_priv_mem_write_desc(shader->spds.all_points, 0, SHADER_PROGRAM,
                                cfg) {
         cfg.stage = pan_shader_stage(&shader->info);
         cfg.register_allocation =
            pan_register_allocation(g2_vs_regs);
         cfg.binary = panvk_shader_variant_get_dev_addr(shader);
         cfg.preload.r48_r63 = (shader->info.preload >> (PAN_ARCH >= 15 ? 0 : 48));
         cfg.flush_to_zero_mode = shader_ftz_mode(shader);
      }

      shader->spds.all_triangles =
         panvk_pool_alloc_desc(&dev->mempools.rw, SHADER_PROGRAM);
      if (!panvk_priv_mem_check_alloc(shader->spds.all_triangles))
         return panvk_error(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY);

      panvk_priv_mem_write_desc(shader->spds.all_triangles, 0, SHADER_PROGRAM,
                                cfg) {
         cfg.stage = pan_shader_stage(&shader->info);
         cfg.register_allocation =
            pan_register_allocation(g2_vs_regs);
         cfg.binary = panvk_shader_variant_get_dev_addr(shader) +
                      shader->info.vs.no_psiz_offset;
         cfg.preload.r48_r63 = (shader->info.preload >> (PAN_ARCH >= 15 ? 0 : 48));
         cfg.flush_to_zero_mode = shader_ftz_mode(shader);
      }
#else
      shader->spds.pos_points =
         panvk_pool_alloc_desc(&dev->mempools.rw, SHADER_PROGRAM);
      if (!panvk_priv_mem_check_alloc(shader->spds.pos_points))
         return panvk_error(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY);

      panvk_priv_mem_write_desc(shader->spds.pos_points, 0, SHADER_PROGRAM,
                                cfg) {
         cfg.stage = pan_shader_stage(&shader->info);
         cfg.vertex_warp_limit = MALI_WARP_LIMIT_HALF;
         cfg.register_allocation =
            pan_register_allocation(shader->info.work_reg_count);
         cfg.binary = panvk_shader_variant_get_dev_addr(shader);
         cfg.preload.r48_r63 = (shader->info.preload >> (PAN_ARCH >= 15 ? 0 : 48));
         cfg.flush_to_zero_mode = shader_ftz_mode(shader);
      }

      shader->spds.pos_triangles =
         panvk_pool_alloc_desc(&dev->mempools.rw, SHADER_PROGRAM);
      if (!panvk_priv_mem_check_alloc(shader->spds.pos_triangles))
         return panvk_error(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY);

      panvk_priv_mem_write_desc(shader->spds.pos_triangles, 0, SHADER_PROGRAM,
                                cfg) {
         cfg.stage = pan_shader_stage(&shader->info);
         cfg.vertex_warp_limit = MALI_WARP_LIMIT_HALF;
         cfg.register_allocation =
            pan_register_allocation(shader->info.work_reg_count);
         cfg.binary = panvk_shader_variant_get_dev_addr(shader) +
                      shader->info.vs.no_psiz_offset;
         cfg.preload.r48_r63 = (shader->info.preload >> (PAN_ARCH >= 15 ? 0 : 48));
         cfg.flush_to_zero_mode = shader_ftz_mode(shader);
      }

      if (shader->info.vs.secondary_enable) {
         shader->spds.var =
            panvk_pool_alloc_desc(&dev->mempools.rw, SHADER_PROGRAM);
         if (!panvk_priv_mem_check_alloc(shader->spds.var))
            return panvk_error(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY);

         panvk_priv_mem_write_desc(shader->spds.var, 0, SHADER_PROGRAM, cfg) {
            unsigned work_count = shader->info.vs.secondary_work_reg_count;

            cfg.stage = pan_shader_stage(&shader->info);
            cfg.vertex_warp_limit = MALI_WARP_LIMIT_FULL;
            cfg.register_allocation = pan_register_allocation(work_count);
            cfg.binary = panvk_shader_variant_get_dev_addr(shader) +
                         shader->info.vs.secondary_offset;
            cfg.preload.r48_r63 = (shader->info.vs.secondary_preload >> (PAN_ARCH >= 15 ? 0 : 48));
            cfg.flush_to_zero_mode = shader_ftz_mode(shader);
         }
      }
#endif
   }
#endif

   return VK_SUCCESS;
}

static void
panvk_shader_variant_destroy(struct panvk_shader_variant *shader)
{
   free((void *)shader->asm_str);
   ralloc_free((void *)shader->nir_str);

   panvk_pool_free_mem(&shader->code_mem);

#if PAN_ARCH < 9
   panvk_pool_free_mem(&shader->data_mem);
   panvk_pool_free_mem(&shader->rsd);
#else
   if (shader->info.stage != MESA_SHADER_VERTEX) {
      panvk_pool_free_mem(&shader->spd);
   } else {
#if PAN_ARCH >= 12
      panvk_pool_free_mem(&shader->spds.all_points);
      panvk_pool_free_mem(&shader->spds.all_triangles);
#else
      panvk_pool_free_mem(&shader->spds.var);
      panvk_pool_free_mem(&shader->spds.pos_points);
      panvk_pool_free_mem(&shader->spds.pos_triangles);
#endif
   }
#endif

#if PAN_ARCH < 9
   free((void *)shader->data_ptr);
#endif

   if (shader->own_bin)
      free((void *)shader->bin_ptr);
}

static void
panvk_shader_destroy(struct vk_device *vk_dev, struct vk_shader *vk_shader,
                     const VkAllocationCallbacks *pAllocator)
{
   struct panvk_shader *shader =
      container_of(vk_shader, struct panvk_shader, vk);

   panvk_shader_foreach_variant(shader, variant) {
      panvk_shader_variant_destroy(variant);
   }

#if PAN_ARCH < 9
   panvk_pool_free_mem(&shader->desc_info.others.map);
#endif

   vk_shader_free(vk_dev, pAllocator, &shader->vk);
}

static const struct vk_shader_ops panvk_shader_ops;

#if PAN_ARCH < 9
/*
 * Clip and cull distances. Mali has no clipping on user planes, so they are done per fragment:
 * the distances travel to the fragment shader as ordinary varyings in VARYING_SLOT_CLIP_DIST0/1
 * and it discards.
 *
 * A clip distance is exact that way -- the interpolated distance is negative exactly where the
 * clipped part of the primitive is. A cull distance is not: the primitive goes only when EVERY
 * vertex is negative, and an interpolated distance is also negative near a single negative
 * vertex. So the vertex shader writes each cull distance as an indicator instead, 1 for negative
 * and 0 otherwise. Interpolated with weights that sum to one, it reaches 1 only when all three
 * vertices are negative, which is the test the fragment shader makes.
 *
 * A fragment shader compiled without its vertex shader (graphics pipeline libraries) does not
 * know which slots are which, and tests all 8 as clip distances: an indicator is never negative
 * and a slot the vertex shader does not write reads as 0, so clipping stays exact and culling
 * waits for the linked pipeline.
 */
static bool
panvk_nir_lower_cull_vs(nir_shader *nir, unsigned clip_count)
{
   bool progress = false;

   nir_foreach_function_impl(impl, nir) {
      nir_builder b = nir_builder_create(impl);
      nir_foreach_block(block, impl) {
         nir_foreach_instr_safe(instr, block) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
            if (intr->intrinsic != nir_intrinsic_store_deref)
               continue;

            nir_deref_instr *d = nir_src_as_deref(intr->src[0]);
            if (d->deref_type != nir_deref_type_array)
               continue;
            nir_variable *var = nir_deref_instr_get_variable(d);
            if (!var || var->data.mode != nir_var_shader_out || !var->data.compact ||
                var->data.location != VARYING_SLOT_CLIP_DIST0)
               continue;

            b.cursor = nir_before_instr(instr);
            nir_def *v = intr->src[1].ssa;
            nir_def *index = nir_iadd_imm(&b, d->arr.index.ssa, var->data.location_frac);
            nir_def *cull = nir_b2f32(&b, nir_flt_imm(&b, v, 0.0));
            nir_def *out = nir_bcsel(&b, nir_uge_imm(&b, index, clip_count), cull, v);
            nir_src_rewrite(&intr->src[1], out);
            progress = true;
         }
      }
      nir_progress(progress, impl, nir_metadata_control_flow);
   }

   return progress;
}

/*
 * Several viewports, from a geometry shader writing gl_ViewportIndex. The tiler has one scissor,
 * set to the union of all of them (panvk_emit_viewport), and the emulation already moved every
 * vertex with its own viewport's transform; what the tiler cannot do is keep a primitive inside
 * its own viewport. So the fragment shader discards outside the rectangle its viewport index
 * names -- the index arrives flat in PANVK_GS_VIEWPORT_INDEX_SLOT, the rectangles in a table the
 * draw path fills (fs.viewport_rects).
 */
static bool
panvk_nir_lower_viewport_scissor_fs(nir_shader *nir)
{
   nir_variable *in =
      nir_variable_create(nir, nir_var_shader_in, glsl_uint_type(), "panvk_viewport_index");
   in->data.location = PANVK_GS_VIEWPORT_INDEX_SLOT;
   in->data.interpolation = INTERP_MODE_FLAT;

   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_builder b = nir_builder_at(nir_before_impl(impl));

   nir_def *rects = load_sysval(&b, graphics, 64, fs.viewport_rects);
   nir_def *idx = nir_umin(&b, nir_load_var(&b, in), nir_imm_int(&b, PANVK_GS_MAX_VIEWPORTS - 1));
   nir_def *addr = nir_iadd(&b, rects, nir_u2u64(&b, nir_imul_imm(&b, idx, 16)));
   nir_def *r[4];
   for (unsigned i = 0; i < 4; i++)
      r[i] = nir_load_global(&b, 1, 32, nir_iadd_imm(&b, addr, i * 4), .align_mul = 4);

   nir_def *fc = nir_load_frag_coord(&b);
   nir_def *x = nir_channel(&b, fc, 0), *y = nir_channel(&b, fc, 1);
   nir_def *out = nir_ior(&b, nir_ior(&b, nir_flt(&b, x, r[0]), nir_flt(&b, y, r[1])),
                          nir_ior(&b, nir_fge(&b, x, r[2]), nir_fge(&b, y, r[3])));
   nir_discard_if(&b, nir_iand(&b, out, nir_ine_imm(&b, rects, 0)));

   nir_progress(true, impl, nir_metadata_none);
   return true;
}

static bool
panvk_nir_lower_clip_cull_fs(nir_shader *nir, unsigned clip_count, unsigned cull_count)
{
   const unsigned total = clip_count + cull_count;
   if (!total)
      return false;

   /* A fragment shader that reads gl_ClipDistance itself keeps its own variable. */
   nir_foreach_shader_in_variable(var, nir) {
      if (var->data.location == VARYING_SLOT_CLIP_DIST0 ||
          var->data.location == VARYING_SLOT_CLIP_DIST1)
         return false;
   }

   nir_variable *in[2] = {NULL, NULL};
   for (unsigned s = 0; s < DIV_ROUND_UP(total, 4); s++) {
      in[s] = nir_variable_create(nir, nir_var_shader_in, glsl_vec4_type(),
                                  s ? "panvk_clip_dist1" : "panvk_clip_dist0");
      in[s]->data.location = VARYING_SLOT_CLIP_DIST0 + s;
      in[s]->data.interpolation = INTERP_MODE_NONE;
   }

   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_builder b = nir_builder_at(nir_before_impl(impl));

   nir_def *kill = nir_imm_false(&b);
   nir_def *vals[2] = {NULL, NULL};
   for (unsigned i = 0; i < total; i++) {
      if (!vals[i / 4])
         vals[i / 4] = nir_load_var(&b, in[i / 4]);
      nir_def *v = nir_channel(&b, vals[i / 4], i % 4);
      nir_def *out = i < clip_count ? nir_flt_imm(&b, v, 0.0) : nir_fge_imm(&b, v, 0.9999);
      kill = nir_ior(&b, kill, out);
   }
   nir_discard_if(&b, kill);

   nir_progress(true, impl, nir_metadata_none);
   return true;
}
#endif

#if PAN_ARCH >= 10
/*
 * Geometry shaders on CSF, with src/poly. The hardware has no such stage, so for a draw with one
 *
 *  - the vertex shader runs as compute (PANVK_VS_VARIANT_SW) and stores its outputs,
 *  - the geometry shader runs as compute (PANVK_GS_VARIANT_MAIN) for what it writes besides its
 *    vertices and for the index buffer, when that is not known beforehand,
 *  - and the tiler runs a vertex shader made out of the geometry shader (PANVK_GS_VARIANT_RAST),
 *    which works out the output vertex it is asked for from the stored vertex shader outputs.
 *
 * Tessellation is made out of the same parts. The vertex shader runs as above, and then
 *
 *  - the tess control shader as compute, one workgroup per patch, which stores its outputs too,
 *  - the tessellator (libpan/tess.cl), which writes the domain points and an index buffer,
 *  - and the tess eval shader: as the vertex shader the tiler runs (PANVK_TES_VARIANT_HW), or
 *    before a geometry shader once more as compute (PANVK_TES_VARIANT_SW).
 *
 * csf/panvk_poly_draw.h records such a draw.
 */
static void
panvk_poly_make_compute(nir_shader *nir)
{
   nir->info.stage = MESA_SHADER_COMPUTE;
   nir->info.workgroup_size[0] = 1;
   nir->info.workgroup_size[1] = 1;
   nir->info.workgroup_size[2] = 1;
   nir->info.workgroup_size_variable = false;
   nir->info.shared_size = 0;
   memset(&nir->info.cs, 0, sizeof(nir->info.cs));
   nir->xfb_info = NULL;
   /* Or it would count as writing memory: a geometry shader with nothing left to do would run,
    * and an empty shader is a fault. */
   nir->info.has_transform_feedback_varyings = false;
}

static bool
panvk_poly_lower_vs_id(nir_builder *b, nir_intrinsic_instr *intr, UNUSED void *data)
{
   unsigned comp;

   if (intr->intrinsic == nir_intrinsic_load_vertex_id_zero_base)
      comp = 0;
   else if (intr->intrinsic == nir_intrinsic_load_instance_id)
      comp = 1;
   else
      return false;

   b->cursor = nir_before_instr(&intr->instr);
   nir_def_replace(&intr->def, nir_channel(b, nir_load_global_invocation_id(b, 32), comp));
   return true;
}

/* Workgroups are 1x1x1, so that a dispatch is as large as the draw: warps are only filled if
 * they can be merged. Nothing but subgroup operations of the application's stands in the way. */
static VkResult
panvk_compile_poly_cs(struct panvk_device *dev, nir_shader *nir,
                      const struct vk_shader_compile_info *info,
                      const struct pan_compile_inputs *inputs,
                      const struct vk_graphics_pipeline_state *state,
                      struct panvk_shader_desc_info *desc_info, uint64_t outputs_written,
                      struct panvk_shader_variant *variant)
{
   NIR_PASS(_, nir, poly_nir_lower_sysvals);
   NIR_PASS(_, nir, nir_lower_global_vars_to_local);
   nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));

   const bool merge = panvk_try_merge_workgroups(nir);
   if (merge)
      panvk_lower_non_uniform(nir, true);

   struct pan_compile_inputs cs_inputs = *inputs;
   cs_inputs.varying_layout = NULL;

   variant->own_bin = true;
   variant->gs.poly = true;
   VkResult result = panvk_compile_nir(dev, nir, info->flags, &cs_inputs, state, NULL, desc_info,
                                       variant);
   variant->info.cs.allow_merging_workgroups = merge;
   /* What it stores where, for the draw. Its stage has no outputs of its own. */
   variant->info.outputs_written = outputs_written;
   return result;
}

/* nir: the vertex shader after panvk_lower_nir(). */
static VkResult
panvk_compile_sw_vs(struct panvk_device *dev, nir_shader *nir,
                    const struct vk_shader_compile_info *info,
                    const struct pan_compile_inputs *inputs,
                    const struct vk_graphics_pipeline_state *state,
                    struct panvk_shader_desc_info *desc_info,
                    struct panvk_shader_variant *variant)
{
   nir_foreach_shader_in_variable(var, nir)
      var->data.driver_location = var->data.location - VERT_ATTRIB_GENERIC0;
   nir_assign_io_var_locations(nir, nir_var_shader_out);
   /* The geometry shader reads whole 32-bit words. */
   panvk_lower_nir_io_full_precision(nir);
   NIR_PASS(_, nir, nir_opt_copy_prop);
   NIR_PASS(_, nir, nir_opt_constant_folding);
   NIR_PASS(_, nir, nir_opt_dce);

   nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));
   const uint64_t inputs_read = nir->info.inputs_read;

   /* Attribute loads name their vertex, which poly_nir_lower_sw_vs() has to find. */
   NIR_PASS(_, nir, pan_nir_lower_vs_inputs);
   NIR_PASS(_, nir, nir_opt_cse);

   const uint64_t outputs_written = nir->info.outputs_written;
   NIR_PASS(_, nir, poly_nir_lower_sw_vs);
   NIR_PASS(_, nir, poly_nir_lower_vs_before_gs);
   panvk_poly_make_compute(nir);
   NIR_PASS(_, nir, nir_shader_intrinsics_pass, panvk_poly_lower_vs_id,
            nir_metadata_control_flow, NULL);

   VkResult result = panvk_compile_poly_cs(dev, nir, info, inputs, state, desc_info,
                                           outputs_written, variant);
   /* The driver only looks at vertex shaders for these. */
   variant->info.attributes_read = inputs_read;
   return result;
}

static bool
panvk_poly_captures(const struct panvk_device *dev, const nir_shader *nir)
{
   return dev->vk.enabled_features.transformFeedback && nir->xfb_info &&
          nir->xfb_info->buffers_written;
}

/* The outputs of a shader that captures them are variables until here. */
static void
panvk_poly_opt_xfb(nir_shader *nir)
{
   bool progress;

   NIR_PASS(_, nir, nir_lower_global_vars_to_local);
   do {
      progress = false;
      NIR_PASS(progress, nir, nir_lower_var_copies);
      NIR_PASS(progress, nir, nir_lower_vars_to_ssa);
      NIR_PASS(progress, nir, nir_opt_copy_prop);
      NIR_PASS(progress, nir, nir_opt_constant_folding);
      NIR_PASS(progress, nir, nir_opt_algebraic);
      NIR_PASS(progress, nir, nir_opt_cse);
      NIR_PASS(progress, nir, nir_opt_dead_cf);
      NIR_PASS(progress, nir, nir_opt_dce);
      NIR_PASS(progress, nir, nir_opt_loop_unroll);
   } while (progress);
   NIR_PASS(_, nir, nir_remove_dead_variables, nir_var_function_temp, NULL);
   NIR_PASS(_, nir, nir_lower_idiv, &(const nir_lower_idiv_options){.allow_fp16 = true});
}

/* nir: a vertex or tess eval shader with its I/O lowered. */
static VkResult
panvk_compile_vertex_xfb(struct panvk_device *dev, nir_shader *nir,
                         const struct vk_shader_compile_info *info,
                         const struct pan_compile_inputs *inputs,
                         const struct vk_graphics_pipeline_state *state,
                         struct panvk_shader *shader, struct panvk_shader_variant *variant)
{
   p_atomic_set(&dev->poly_seen, 1);

   NIR_PASS(_, nir, poly_nir_lower_vertex_xfb, &shader->xfb);
   panvk_poly_make_compute(nir);
   panvk_poly_opt_xfb(nir);
   return panvk_compile_poly_cs(dev, nir, info, inputs, state, &shader->desc_info, 0, variant);
}

/* nir: the vertex shader after panvk_lower_nir(). */
static VkResult
panvk_compile_xfb_vs(struct panvk_device *dev, nir_shader *nir,
                     const struct vk_shader_compile_info *info,
                     const struct pan_compile_inputs *inputs,
                     const struct vk_graphics_pipeline_state *state, struct panvk_shader *shader)
{
   struct panvk_shader_variant *variant = &shader->variants[PANVK_VS_VARIANT_XFB];

   nir_foreach_shader_in_variable(var, nir)
      var->data.driver_location = var->data.location - VERT_ATTRIB_GENERIC0;
   NIR_PASS(_, nir, nir_lower_var_copies);
   NIR_PASS(_, nir, nir_lower_indirect_derefs_to_if_else_trees, nir_var_shader_out, UINT32_MAX);
   nir_assign_io_var_locations(nir, nir_var_shader_out);
   panvk_lower_nir_io_full_precision(nir);
   NIR_PASS(_, nir, nir_opt_copy_prop);
   NIR_PASS(_, nir, nir_opt_constant_folding);
   NIR_PASS(_, nir, nir_opt_dce);

   nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));
   const uint64_t inputs_read = nir->info.inputs_read;

   NIR_PASS(_, nir, pan_nir_lower_vs_inputs);
   NIR_PASS(_, nir, nir_opt_cse);

   VkResult result = panvk_compile_vertex_xfb(dev, nir, info, inputs, state, shader, variant);
   variant->info.attributes_read = inputs_read;
   return result;
}

/* nir: a vertex shader poly made, with its outputs lowered. The tiler runs it. */
static VkResult
panvk_compile_poly_vs(struct panvk_device *dev, nir_shader *nir,
                      const struct vk_shader_compile_info *info,
                      const struct pan_compile_inputs *inputs,
                      const struct vk_graphics_pipeline_state *state,
                      const uint32_t *noperspective_varyings,
                      struct panvk_shader_desc_info *desc_info,
                      struct panvk_shader_variant *variant)
{
   struct pan_compile_inputs vs_inputs = *inputs;
   struct pan_varying_layout varying_layout;

   pan_nir_lower_mediump_io(nir);
   NIR_PASS(_, nir, nir_recompute_io_bases, nir_var_shader_out);
   NIR_PASS(_, nir, poly_nir_lower_sysvals);
   NIR_PASS(_, nir, nir_lower_global_vars_to_local);
   nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));
   pan_varying_collect_formats(&varying_layout, nir, PAN_ARCH);
   pan_build_varying_layout_compact(&varying_layout, nir, PAN_ARCH);
   vs_inputs.varying_layout = &varying_layout;
   variant->own_bin = true;
   variant->gs.poly = true;
   return panvk_compile_nir(dev, nir, info->flags, &vs_inputs, state, noperspective_varyings,
                            desc_info, variant);
}

/* The arrays of vertices are read and written in memory, where any index is as good as a constant
 * one. */
static void
panvk_poly_lower_tess_io(nir_shader *nir)
{
   NIR_PASS(_, nir, nir_lower_var_copies);
   NIR_PASS(_, nir, nir_lower_tess_level_array_vars_to_vec);
   /* Compact arrays always, and what the tiler gets. */
   NIR_PASS(_, nir, nir_lower_indirect_derefs_to_if_else_trees,
            nir->info.stage == MESA_SHADER_TESS_EVAL ? nir_var_shader_out : 0, UINT32_MAX);
   nir_assign_io_var_locations(nir, nir_var_shader_in);
   nir_assign_io_var_locations(nir, nir_var_shader_out);
   NIR_PASS(_, nir, nir_lower_io, nir_var_shader_in | nir_var_shader_out, glsl_type_size, 0);
   NIR_PASS(_, nir, nir_opt_copy_prop);
   NIR_PASS(_, nir, nir_opt_constant_folding);
   NIR_PASS(_, nir, nir_opt_dce);
   nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));
}

/* Either stage may say these. The runtime has given both what the pipeline as a whole says. */
static void
panvk_poly_tess_info(const nir_shader *nir, struct panvk_shader_variant *variant)
{
   variant->gs.tess_prim = nir->info.tess._primitive_mode;
   variant->gs.tess_spacing = nir->info.tess.spacing;
   variant->gs.tess_ccw = nir->info.tess.ccw;
   variant->gs.tess_point_mode = nir->info.tess.point_mode;
}

/* The outputs are in global memory, and a patch need not fit into a warp: poly_nir_lower_tcs()
 * would make subgroup barriers of these. */
static bool
panvk_poly_lower_tcs_barrier(nir_builder *b, nir_intrinsic_instr *intr, UNUSED void *data)
{
   if (intr->intrinsic != nir_intrinsic_barrier ||
       !(nir_intrinsic_memory_modes(intr) & nir_var_shader_out))
      return false;

   nir_intrinsic_set_memory_modes(
      intr, (nir_intrinsic_memory_modes(intr) & ~nir_var_shader_out) | nir_var_mem_global);
   return true;
}

static VkResult
panvk_compile_tcs(struct panvk_device *dev, struct vk_shader_compile_info *info,
                  const struct pan_compile_inputs *inputs,
                  const struct vk_graphics_pipeline_state *state, struct panvk_shader *shader)
{
   struct panvk_shader_variant *variant = &shader->variants[0];
   nir_shader *nir = info->nir;

   p_atomic_set(&dev->poly_seen, 1);

   panvk_poly_tess_info(nir, variant);
   variant->gs.tcs_vertices_out = MAX2(nir->info.tess.tcs_vertices_out, 1);

   panvk_lower_nir(dev, nir, info->set_layout_count, info->set_layouts, info->robustness, state,
                   &shader->desc_info, false);
   panvk_poly_lower_tess_io(nir);

   variant->gs.tcs_per_vertex_outputs = poly_tcs_per_vertex_outputs(nir);
   variant->gs.tcs_nr_patch_outputs = util_last_bit(nir->info.patch_outputs_written);
   variant->gs.tcs_output_stride = poly_tcs_output_stride(nir);

   NIR_PASS(_, nir, nir_shader_intrinsics_pass, panvk_poly_lower_tcs_barrier, nir_metadata_all,
            NULL);
   NIR_PASS(_, nir, poly_nir_lower_tcs, false);

   panvk_poly_make_compute(nir);
   nir->info.workgroup_size[0] = variant->gs.tcs_vertices_out;
   return panvk_compile_poly_cs(dev, nir, info, inputs, state, &shader->desc_info, 0, variant);
}

/* fs_primitive_id: the fragment shader reads gl_PrimitiveID, or may. */
static VkResult
panvk_compile_tes(struct panvk_device *dev, struct vk_shader_compile_info *info,
                  const struct pan_compile_inputs *inputs,
                  const struct vk_graphics_pipeline_state *state,
                  const uint32_t *noperspective_varyings, bool fs_primitive_id,
                  struct panvk_shader *shader)
{
   nir_shader *nir = info->nir;
   VkResult result;

   p_atomic_set(&dev->poly_seen, 1);

   panvk_shader_foreach_variant(shader, variant)
      panvk_poly_tess_info(nir, variant);

   panvk_lower_nir(dev, nir, info->set_layout_count, info->set_layouts, info->robustness, state,
                   &shader->desc_info, false);
   panvk_poly_lower_tess_io(nir);

   if (shader->num_variants > PANVK_TES_VARIANT_XFB) {
      nir_shader *xfb = nir_shader_clone(NULL, nir);

      xfb->info.next_stage = MESA_SHADER_FRAGMENT;
      NIR_PASS(_, xfb, poly_nir_lower_tes, false);
      result = panvk_compile_vertex_xfb(dev, xfb, info, inputs, state, shader,
                                        &shader->variants[PANVK_TES_VARIANT_XFB]);
      ralloc_free(xfb);
      if (result != VK_SUCCESS)
         return result;
   }
   nir->xfb_info = NULL;
   nir->info.has_transform_feedback_varyings = false;

   if (info->next_stage_mask & VK_SHADER_STAGE_GEOMETRY_BIT) {
      nir_shader *sw = nir_shader_clone(NULL, nir);

      sw->info.next_stage = MESA_SHADER_GEOMETRY;
      NIR_PASS(_, sw, poly_nir_lower_tes, false);
      const uint64_t outputs_written = sw->info.outputs_written;
      NIR_PASS(_, sw, poly_nir_lower_vs_before_gs);
      panvk_poly_make_compute(sw);
      result = panvk_compile_poly_cs(dev, sw, info, inputs, state, &shader->desc_info,
                                     outputs_written, &shader->variants[PANVK_TES_VARIANT_SW]);
      ralloc_free(sw);
      if (result != VK_SUCCESS)
         return result;
   }

   /* The tiler would count triangles, not patches. */
   if (fs_primitive_id) {
      nir_builder b = nir_builder_at(nir_after_impl(nir_shader_get_entrypoint(nir)));

      nir_store_output(&b, nir_load_primitive_id(&b), nir_imm_int(&b, 0),
                       .src_type = nir_type_uint32,
                       .io_semantics.location = VARYING_SLOT_PRIMITIVE_ID,
                       .io_semantics.num_slots = 1);
   }
   NIR_PASS(_, nir, poly_nir_lower_tes, true);
   return panvk_compile_poly_vs(dev, nir, info, inputs, state, noperspective_varyings,
                                &shader->desc_info, &shader->variants[PANVK_TES_VARIANT_HW]);
}

static VkResult
panvk_compile_gs(struct panvk_device *dev, struct vk_shader_compile_info *info,
                 const struct pan_compile_inputs *inputs,
                 const struct vk_graphics_pipeline_state *state,
                 const uint32_t *noperspective_varyings, struct panvk_shader *shader)
{
   nir_shader *main = info->nir;
   VkResult result = VK_SUCCESS;

   p_atomic_set(&dev->poly_seen, 1);

   if (!panvk_poly_captures(dev, main)) {
      main->xfb_info = NULL;
      main->info.has_transform_feedback_varyings = false;
   }

   panvk_lower_nir(dev, main, info->set_layout_count, info->set_layouts, info->robustness, state,
                   &shader->desc_info, false);

   nir_assign_io_var_locations(main, nir_var_shader_in);
   nir_assign_io_var_locations(main, nir_var_shader_out);
   panvk_lower_nir_io_full_precision(main);
   NIR_PASS(_, main, nir_opt_copy_prop);
   NIR_PASS(_, main, nir_opt_constant_folding);
   NIR_PASS(_, main, nir_opt_dce);

   nir_shader *count = NULL, *rast = NULL, *pre = NULL, *xfb = NULL;
   NIR_PASS(_, main, poly_nir_lower_gs, &count, &rast, &pre, &xfb, &shader->xfb,
            &shader->gs_info);
   assert(rast && rast->info.stage == MESA_SHADER_VERTEX);

   panvk_poly_make_compute(main);
   rast->xfb_info = NULL;
   rast->info.has_transform_feedback_varyings = false;

   result = panvk_compile_poly_vs(dev, rast, info, inputs, state, noperspective_varyings,
                                  &shader->desc_info, &shader->variants[PANVK_GS_VARIANT_RAST]);

   if (result == VK_SUCCESS)
      result = panvk_compile_poly_cs(dev, main, info, inputs, state, &shader->desc_info, 0,
                                     &shader->variants[PANVK_GS_VARIANT_MAIN]);

   if (result == VK_SUCCESS && xfb) {
      panvk_poly_make_compute(xfb);
      panvk_poly_opt_xfb(xfb);
      result = panvk_compile_poly_cs(dev, xfb, info, inputs, state, &shader->desc_info, 0,
                                     &shader->variants[PANVK_GS_VARIANT_XFB]);
   }
   if (result == VK_SUCCESS && xfb && count) {
      panvk_poly_make_compute(count);
      panvk_poly_opt_xfb(count);
      result = panvk_compile_poly_cs(dev, count, info, inputs, state, &shader->desc_info, 0,
                                     &shader->variants[PANVK_GS_VARIANT_COUNT]);
   }

   /* All of them but main are clones. panlib_xfb_setup() is there instead of pre. */
   ralloc_free(xfb);
   ralloc_free(count);
   ralloc_free(rast);
   ralloc_free(pre);
   return result;
}
#endif

static VkResult
panvk_compile_shader(struct panvk_device *dev,
                     struct vk_shader_compile_info *info,
                     const struct vk_graphics_pipeline_state *state,
                     const struct pan_varying_layout *vs_varying_layout,
                     int prev_clip_count, int prev_cull_count, bool prev_gs_viewport,
                     const uint32_t *noperspective_varyings, UNUSED bool fs_primitive_id,
                     const VkAllocationCallbacks *pAllocator,
                     struct vk_shader **shader_out)
{
   struct panvk_physical_device *phys_dev =
      to_panvk_physical_device(dev->vk.physical);

   struct panvk_shader *shader;
   VkResult result;

   uint32_t num_variants = panvk_shader_num_variants(info->stage);
#if PAN_ARCH >= 10
   /* The runtime compiles every pre-rasterization stage of a pipeline together. */
   const bool needs_sw_vs =
      info->stage == MESA_SHADER_VERTEX &&
      (info->next_stage_mask &
       (VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT | VK_SHADER_STAGE_GEOMETRY_BIT));
   const bool needs_xfb = panvk_poly_captures(dev, info->nir);
   if (info->stage == MESA_SHADER_VERTEX && !needs_xfb)
      num_variants = (needs_sw_vs ? PANVK_VS_VARIANT_SW : PANVK_VS_VARIANT_HW) + 1;
   if (info->stage == MESA_SHADER_TESS_EVAL && !needs_xfb)
      num_variants = (info->next_stage_mask & VK_SHADER_STAGE_GEOMETRY_BIT
                         ? PANVK_TES_VARIANT_SW : PANVK_TES_VARIANT_HW) + 1;
#endif
   size_t size =
      sizeof(struct panvk_shader) + sizeof(struct panvk_shader_variant) * num_variants;
   shader = vk_shader_zalloc(&dev->vk, &panvk_shader_ops, info->stage,
                             pAllocator, size);
   if (shader == NULL)
      return panvk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);
   shader->num_variants = num_variants;

   nir_variable_mode robust_modes = 0;
   if (info->robustness->uniform_buffers != VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_DISABLED_EXT)
      robust_modes |= nir_var_mem_ubo;
   if (panvk_ssbo_robustness(info->robustness) != VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_DISABLED_EXT)
      robust_modes |= nir_var_mem_ssbo;

   struct pan_compile_inputs inputs = {
      .arch = PAN_ARCH,
      .model = phys_dev->model,
      .view_mask = (state && state->rp) ? state->mv->view_mask : 0,
      /* The geometry shader emulation reads the vertex shader's output in clip space and does
       * the viewport transform itself (panvk_nir_lower_gs.c). next_stage_mask is exact here:
       * the runtime links every pre-rasterization stage of a pipeline together. */
      .vs_keep_clip_space = PAN_ARCH < 9 && info->stage == MESA_SHADER_VERTEX &&
                            (info->next_stage_mask & (VK_SHADER_STAGE_GEOMETRY_BIT |
                                                      VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT)),
      .robust_modes = robust_modes,
      .robust_descriptors = dev->vk.enabled_features.nullDescriptor,

      /* IDVS IS OFF ON BIFROST v6/v7, and this is measured, not cautious.
       *
       * With IDVS on, a draw produces nothing: the INDEXED_VERTEX job completes with
       * Exception Status 0x1 and no fault pointer, and the position buffer it should have
       * filled is still entirely zero afterwards. Nothing in the descriptors explains it --
       * the position shader is compiled correctly and stores through r58:r59
       * (ST_CVT.v4 t1, r58, r59), the RSD asks for exactly that preload
       * (Position result address lo/hi: true), the attributes are fetched, the tiler heap and
       * context are valid, and wiring draw->position into the VERTEX_DRAW descriptor as well
       * changes nothing. Turn IDVS off and the identical test renders, matching the vendor
       * driver pixel for pixel (1682 green, 2414 blue of 4096).
       *
       * What decided it: ARM's own driver does not use IDVS on this part either. Its job
       * chain for the same triangle, read out of its own traffic, is a plain VERTEX job
       * (header type 5) chained to a TILER job -- not an INDEXED_VERTEX job -- while its
       * fragment job header is byte-identical to ours. So the path that works here is the
       * path the hardware vendor actually uses.
       *
       * This is a workaround, not a fix: the underlying IDVS problem is unresolved and this
       * only stops us relying on it. Set PANVK_FORCE_IDVS=1 to put it back for anyone
       * chasing the real cause -- the failure is silent, so that knob is the only way to
       * reproduce it. Arch 9+ (Valhall) is untouched; it uses memory-allocated IDVS, which is
       * a different mechanism entirely.
       */
      .no_idvs = PAN_ARCH < 9 && !debug_get_bool_option("PANVK_FORCE_IDVS", false),
   };

   switch (info->stage) {
   case MESA_SHADER_VERTEX: {
      const enum panvk_vs_variant last_variant = PANVK_VS_VARIANT_HW;
#if PAN_ARCH < 9
      const unsigned clip_count = info->nir->info.clip_distance_array_size;
      const unsigned cull_count = info->nir->info.cull_distance_array_size;
      /* Cull distances become indicators for the fragment shader, unless a geometry shader reads
       * them as they are. */
      if (cull_count && !inputs.vs_keep_clip_space) {
         NIR_PASS(_, info->nir, nir_lower_var_copies);
         NIR_PASS(_, info->nir, panvk_nir_lower_cull_vs, clip_count);
      }
#endif
      for (enum panvk_vs_variant v = 0; v <= last_variant; v++) {
         struct panvk_shader_variant *variant = &shader->variants[v];
         variant->gs.vs_clip_space = inputs.vs_keep_clip_space;
#if PAN_ARCH < 9
         variant->gs.vs_clip_count = clip_count;
         variant->gs.vs_cull_count = cull_count;
#endif

         /* Each variant gets its own NIR. To save an extra clone, we use the
          * original NIR for the last stage.
          */
         const bool clone_nir = (v != last_variant);
         nir_shader *nir =
            clone_nir ? nir_shader_clone(NULL, info->nir) : info->nir;

         panvk_lower_nir(dev, nir, info->set_layout_count,
                         info->set_layouts, info->robustness,
                         state, &shader->desc_info, false);

#if PAN_ARCH >= 10
         if (needs_sw_vs) {
            nir_shader *sw_nir = nir_shader_clone(NULL, nir);

            result = panvk_compile_sw_vs(dev, sw_nir, info, &inputs, state, &shader->desc_info,
                                         &shader->variants[PANVK_VS_VARIANT_SW]);
            ralloc_free(sw_nir);
            if (result != VK_SUCCESS) {
               if (clone_nir)
                  ralloc_free(nir);
               panvk_shader_destroy(&dev->vk, &shader->vk, pAllocator);
               return result;
            }
         }
         if (needs_xfb) {
            nir_shader *xfb_nir = nir_shader_clone(NULL, nir);

            result = panvk_compile_xfb_vs(dev, xfb_nir, info, &inputs, state, shader);
            ralloc_free(xfb_nir);
            if (result != VK_SUCCESS) {
               if (clone_nir)
                  ralloc_free(nir);
               panvk_shader_destroy(&dev->vk, &shader->vk, pAllocator);
               return result;
            }
         }
         nir->xfb_info = NULL;
         nir->info.has_transform_feedback_varyings = false;
#endif

#if PAN_ARCH >= 10 && PAN_ARCH < 14
         if (inputs.view_mask) {
            nir_lower_multiview_options options = {
               .view_mask = inputs.view_mask,
               .allowed_per_view_outputs = ~0
            };

            /* The only case where this should fail is with memory/image
             * writes, which we don't support in vertex shaders
             */
            assert(nir_can_lower_multiview(nir, options));
            NIR_PASS(_, nir, nir_lower_multiview, options);

            /* Pull output writes out of the loop and give them constant
             * offsets for pan_lower_store_components
             */
            NIR_PASS(_, nir, nir_lower_io_vars_to_temporaries,
                     nir_shader_get_entrypoint(nir), nir_var_shader_out);
            NIR_PASS(_, nir, nir_lower_global_vars_to_local);
            NIR_PASS(_, nir, nir_split_var_copies);
         }
#endif

         /* We need the driver_location to match the vertex attribute
          * location, so we can use the attribute layout described by
          * vk_vertex_input_state where there are holes in the attribute
          * locations.
          */
         nir_foreach_shader_in_variable(var, nir) {
            assert(var->data.location >= VERT_ATTRIB_GENERIC0 &&
                   var->data.location < VERT_ATTRIB_GENERIC0 + MAX_VS_ATTRIBS);
            var->data.driver_location =
               var->data.location - VERT_ATTRIB_GENERIC0;
         }
         nir_assign_io_var_locations(nir, nir_var_shader_out);
         panvk_lower_nir_io(nir);
         /* This somehow folds the location for multi-slot nir_load/nir_store */
         NIR_PASS(_, nir, nir_opt_constant_folding);

#if PAN_ARCH == 9
         if (info->next_stage_mask & VK_SHADER_STAGE_GEOMETRY_BIT) {
            v9_lower_vs_for_gs(nir, variant);
            struct pan_compile_inputs gs_inputs = inputs;
            gs_inputs.no_idvs = true;
            /* No varyings left: every output went to the records. */
            struct pan_varying_layout no_varyings;
            pan_varying_collect_formats(&no_varyings, nir, inputs.arch);
            pan_build_varying_layout_compact(&no_varyings, nir, inputs.arch);
            gs_inputs.varying_layout = &no_varyings;
            variant->own_bin = true;
            result = panvk_compile_nir(dev, nir, info->flags, &gs_inputs, state,
                                       noperspective_varyings, &shader->desc_info, variant);
            if (clone_nir)
               ralloc_free(nir);
            if (result != VK_SUCCESS) {
               panvk_shader_destroy(&dev->vk, &shader->vk, pAllocator);
               return result;
            }
            continue;
         }
#endif

         struct pan_varying_layout varying_layout;
         if (v == PANVK_VS_VARIANT_HW) {
            pan_varying_collect_formats(&varying_layout, nir, PAN_ARCH);
            pan_build_varying_layout_compact(&varying_layout, nir, PAN_ARCH);
            inputs.varying_layout = &varying_layout;
         }

         variant->own_bin = true;

         result = panvk_compile_nir(dev, nir, info->flags, &inputs, state,
                                    noperspective_varyings,
                                    &shader->desc_info, variant);

         /* If we cloned, it's our job to clean up */
         if (clone_nir)
            ralloc_free(nir);

         if (result != VK_SUCCESS) {
            panvk_shader_destroy(&dev->vk, &shader->vk, pAllocator);
            return result;
         }
      }
      break;
   }

   case MESA_SHADER_FRAGMENT: {
      struct panvk_shader_variant *variant =
         (struct panvk_shader_variant *)panvk_shader_only_variant(shader);

      nir_shader *nir = info->nir;

      if (state && state->ms && state->ms->sample_shading_enable) {
         nir->info.fs.uses_sample_shading = true;
         /* Inputs without a qualifier are interpolated at the sample too */
         NIR_PASS(_, nir, nir_lower_sample_shading);
      }

      /* We need to lower input attachments before we lower descriptors */
      NIR_PASS(_, nir, panvk_per_arch(nir_lower_input_attachment_loads),
               state, &variant->fs.input_attachment_read);

      NIR_PASS(_, nir, panvk_nir_lower_tile_image,
               &variant->fs.tile_image_color_read,
               &variant->fs.tile_image_z_read,
               &variant->fs.tile_image_s_read);

#if PAN_ARCH < 9
      /* Clip and cull distances, see panvk_nir_lower_clip_cull_fs. Unknown counts (a fragment
       * shader compiled on its own) test all 8 as clip distances, when the application may
       * use them at all. */
      if (prev_clip_count < 0) {
         const bool may_clip = dev->vk.enabled_features.shaderClipDistance ||
                               dev->vk.enabled_features.shaderCullDistance;
         prev_clip_count = may_clip ? 8 : 0;
         prev_cull_count = 0;
      }
      NIR_PASS(_, nir, panvk_nir_lower_clip_cull_fs, prev_clip_count, prev_cull_count);
      if (prev_gs_viewport)
         NIR_PASS(_, nir, panvk_nir_lower_viewport_scissor_fs);
#endif

      /* Lower input intrinsics for fragment shaders early to get the max
       * number of varying loads, as this number is required during descriptor
       * lowering for v9+.
       */
      nir_assign_io_var_locations(nir, nir_var_shader_in);

      /* VS (if known) decides the memory layout */
      inputs.varying_layout = vs_varying_layout;

      panvk_lower_nir(dev, nir, info->set_layout_count, info->set_layouts,
                      info->robustness, state, &shader->desc_info, false);

      nir_assign_io_var_locations(nir, nir_var_shader_out);
      panvk_lower_nir_io(nir);

      /* Lower FS outputs now so that we can lower load_blend_descriptor_pan
       * to a driver-provided FAU instead of using the blend descriptors
       * uploaded by the hardware.  See panvk_vX_blend.c for details.
       */
      const bool a2c_off = g2_state_a2c_off(state);
      NIR_PASS(_, nir, pan_nir_lower_fs_outputs,
               g2_early_zs(nir, state)                         ? 3
               : pan_g2_fs_skip_atest(nir, PAN_ARCH, a2c_off)  ? 1
               : pan_g2_fs_early_atest(nir, PAN_ARCH, a2c_off) ? 2
                                                               : 0,
               0 /* fragcolor_nr_cbufs */);

      variant->own_bin = true;

      result = panvk_compile_nir(dev, nir, info->flags, &inputs, state,
                                 noperspective_varyings,
                                 &shader->desc_info, variant);
      if (result != VK_SUCCESS) {
         panvk_shader_destroy(&dev->vk, &shader->vk, pAllocator);
         return result;
      }

      #if PAN_ARCH >= 9
      /* LD_VAR_BUF[_IMM] has a fixed-size offset, when shaders overflow
       * that they fall back to LD_VAR[_IMM] and require descriptors.
       * TODO: We could only emit descriptors that overflow the offset,
       *       saving a bit of space.
       */
      shader->desc_info.fs_varying_attr_desc_count =
         variant->info.bifrost.uses_ld_var ? nir->num_inputs : 0;
      #endif

      break;
   }

   case MESA_SHADER_COMPUTE: {
      struct panvk_shader_variant *variant =
         (struct panvk_shader_variant *)panvk_shader_only_variant(shader);

      nir_shader *nir = info->nir;

      bool allow_merging_workgroups = false;
#if PAN_ARCH >= 9
      nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));
      allow_merging_workgroups = panvk_try_merge_workgroups(nir);
#endif

      panvk_lower_nir(dev, nir, info->set_layout_count, info->set_layouts,
                      info->robustness, state, &shader->desc_info,
                      allow_merging_workgroups);

      variant->own_bin = true;

      result = panvk_compile_nir(dev, nir, info->flags, &inputs, state,
                                 noperspective_varyings,
                                 &shader->desc_info, variant);
      if (result != VK_SUCCESS) {
         panvk_shader_destroy(&dev->vk, &shader->vk, pAllocator);
         return result;
      }
      variant->info.cs.allow_merging_workgroups = allow_merging_workgroups;
      break;
   }

#if PAN_ARCH < 10
   case MESA_SHADER_GEOMETRY: {
      /* Mali has no geometry stage, so the shader is lowered into a COMPUTE shader that runs
       * between the vertex job and the tiler job. See panvk_nir_lower_gs.c. */
      struct panvk_shader_variant *variant =
         (struct panvk_shader_variant *)panvk_shader_only_variant(shader);
      nir_shader *nir = info->nir;

      const unsigned in_verts = mesa_vertices_per_prim(nir->info.gs.input_primitive);
      const unsigned out_verts = mesa_vertices_per_prim(nir->info.gs.output_primitive);


      variant->gs.input_verts_per_prim = in_verts;
      variant->gs.output_verts_per_prim = out_verts;
      variant->gs.max_output_verts = nir->info.gs.vertices_out;
      variant->gs.invocations = MAX2(nir->info.gs.invocations, 1);
      variant->gs.max_output_prims =
         nir->info.gs.vertices_out >= out_verts
            ? nir->info.gs.vertices_out - (out_verts - 1)
            : 0;
      /* From the variables, not nir->info: nothing has gathered info on this NIR yet, and the
       * link lays out the fragment shader's inputs from this mask (link_shaders). */
      variant->gs.outputs_written = 0;
      nir_foreach_shader_out_variable(var, nir) {
         if (var->data.compact)
            continue;
         const unsigned slots = glsl_count_attribute_slots(var->type, false);
         variant->gs.outputs_written |= BITFIELD64_RANGE(var->data.location, slots);
      }
      /* gl_ViewportIndex reaches the fragment shader in a slot of its own. */
      variant->gs.writes_viewport =
         variant->gs.outputs_written & BITFIELD64_BIT(VARYING_SLOT_VIEWPORT);
      if (variant->gs.writes_viewport)
         variant->gs.outputs_written |= BITFIELD64_BIT(PANVK_GS_VIEWPORT_INDEX_SLOT);
      variant->gs.output_prim = nir->info.gs.output_primitive;

      const int xfb_dwords = panvk_gs_xfb_table(nir->xfb_info, variant->gs.xfb_table);
      if (xfb_dwords < 0) {
         panvk_shader_destroy(&dev->vk, &shader->vk, pAllocator);
         return panvk_errorf(dev, VK_ERROR_FEATURE_NOT_PRESENT,
                             "this geometry shader's transform feedback cannot be captured");
      }
      variant->gs.xfb_dwords = xfb_dwords;
      for (unsigned b = 0; b < 4; b++) {
         variant->gs.xfb_strides[b] =
            nir->xfb_info && (nir->xfb_info->buffers_written & BITFIELD_BIT(b))
               ? nir->xfb_info->buffers[b].stride
               : 0;
         variant->gs.xfb_buffer_stream[b] = nir->xfb_info ? nir->xfb_info->buffer_to_stream[b] : 0;
      }
      variant->gs.stream_mask = gs_stream_mask(nir);

#if PAN_ARCH == 9
      struct v9_gs_out v9_outs[32];
      uint64_t v9_written;
      const unsigned v9_nouts = v9_collect_gs_outputs(nir, v9_outs, &v9_written);
      variant->gs.rec_stride = v9_gs_record_layout(v9_written, variant->gs.rec_offsets);
#endif

      const struct panvk_gs_lower_options gs_opts = {
         .stream_mask = variant->gs.stream_mask,
         .input_verts_per_prim = in_verts,
         .output_verts_per_prim = out_verts,
         .max_output_verts = variant->gs.max_output_verts,
         .max_output_prims = variant->gs.max_output_prims,
         .invocations = MAX2(nir->info.gs.invocations, 1),
         .pos_stride = sizeof(uint32_t) * 4,
         .hardpos = getenv("PANVK_GS_HARDPOS") != NULL,
         .echo = getenv("PANVK_GS_ECHO") != NULL,
         .has_psiz = false,
         .params_base = SYSVALS_PUSH_CONST_BASE +
                        offsetof(struct panvk_compute_sysvals, gs),
         .xfb = nir->xfb_info,
      };

      if (!panvk_nir_lower_gs(nir, &gs_opts)) {
         panvk_shader_destroy(&dev->vk, &shader->vk, pAllocator);
         return panvk_errorf(dev, VK_ERROR_FEATURE_NOT_PRESENT,
                             "this geometry shader could not be lowered");
      }

      /* It is a compute shader from here on, so it takes the compute path verbatim;
       * panvk_compile_nir() picks up the workgroup size the lowering set. */
      panvk_lower_nir(dev, nir, info->set_layout_count, info->set_layouts,
                      info->robustness, state, &shader->desc_info, false);

      variant->own_bin = true;
      result = panvk_compile_nir(dev, nir, info->flags, &inputs, state,
                                 noperspective_varyings, &shader->desc_info,
                                 variant);
      if (result != VK_SUCCESS) {
         panvk_shader_destroy(&dev->vk, &shader->vk, pAllocator);
         return result;
      }
#if PAN_ARCH == 9
      result = v9_build_gs_rast(dev, v9_outs, v9_nouts, variant, info->flags, &inputs, state,
                                noperspective_varyings, info->robustness,
                                &shader->variants[1]);
      if (result != VK_SUCCESS) {
         panvk_shader_destroy(&dev->vk, &shader->vk, pAllocator);
         return result;
      }
#endif
      break;
   }
#endif
#if PAN_ARCH < 9
   case MESA_SHADER_TESS_CTRL: {
      /* A compute shader after the vertex job: one workgroup per patch, one invocation per
       * output vertex, writing src/poly's output record. See panvk_gs.h. */
      struct panvk_shader_variant *variant =
         (struct panvk_shader_variant *)panvk_shader_only_variant(shader);
      nir_shader *nir = info->nir;

      variant->gs.tess_prim = nir->info.tess._primitive_mode;
      variant->gs.tess_spacing = nir->info.tess.spacing;
      variant->gs.tess_ccw = nir->info.tess.ccw;
      variant->gs.tess_point_mode = nir->info.tess.point_mode;
      variant->gs.tcs_vertices_out = nir->info.tess.tcs_vertices_out;

      NIR_PASS(_, nir, nir_lower_var_copies);
      NIR_PASS(_, nir, nir_lower_indirect_derefs_to_if_else_trees, nir_var_shader_in, UINT32_MAX);
      NIR_PASS(_, nir, nir_lower_io, nir_var_shader_in | nir_var_shader_out, glsl_type_size, 0);
      NIR_PASS(_, nir, nir_opt_constant_folding);
      nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));

      variant->gs.tcs_per_vertex_outputs = poly_tcs_per_vertex_outputs(nir);
      variant->gs.tcs_nr_patch_outputs = util_last_bit(nir->info.patch_outputs_written);
      variant->gs.tcs_output_stride = poly_tcs_output_stride(nir);

      const struct panvk_gs_lower_options tcs_opts = {
         .input_verts_per_prim = 0,
         .pos_stride = sizeof(uint32_t) * 4,
         .params_base = SYSVALS_PUSH_CONST_BASE + offsetof(struct panvk_compute_sysvals, gs),
      };
      NIR_PASS(_, nir, panvk_nir_lower_tcs_inputs, &tcs_opts);
      NIR_PASS(_, nir, poly_nir_lower_tcs, false);
      NIR_PASS(_, nir, panvk_nir_lower_tess_params, &tcs_opts);

      const unsigned local_size = MAX2(variant->gs.tcs_vertices_out, 1);
      nir->info.stage = MESA_SHADER_COMPUTE;
      memset(&nir->info.cs, 0, sizeof(nir->info.cs));
      nir->info.workgroup_size[0] = local_size;
      nir->info.workgroup_size[1] = 1;
      nir->info.workgroup_size[2] = 1;
      nir->info.workgroup_size_variable = false;
      nir->info.outputs_written = 0;
      nir->info.inputs_read = 0;

      panvk_lower_nir(dev, nir, info->set_layout_count, info->set_layouts,
                      info->robustness, state, &shader->desc_info, false);

      variant->own_bin = true;
      result = panvk_compile_nir(dev, nir, info->flags, &inputs, state,
                                 noperspective_varyings, &shader->desc_info, variant);
      if (result != VK_SUCCESS) {
         panvk_shader_destroy(&dev->vk, &shader->vk, pAllocator);
         return result;
      }
      break;
   }

   case MESA_SHADER_TESS_EVAL: {
      /* Run once per tessellator index as a point-in, point-out geometry shader: the geometry
       * shader emulation then writes the tiler's buffers. See panvk_gs.h. */
      struct panvk_shader_variant *variant =
         (struct panvk_shader_variant *)panvk_shader_only_variant(shader);
      nir_shader *nir = info->nir;

      variant->gs.tess_prim = nir->info.tess._primitive_mode;
      variant->gs.tess_spacing = nir->info.tess.spacing;
      variant->gs.tess_ccw = nir->info.tess.ccw;
      variant->gs.tess_point_mode = nir->info.tess.point_mode;

      NIR_PASS(_, nir, nir_lower_var_copies);
      NIR_PASS(_, nir, nir_lower_indirect_derefs_to_if_else_trees, nir_var_shader_in, UINT32_MAX);
      NIR_PASS(_, nir, nir_lower_io, nir_var_shader_in, glsl_type_size, 0);
      NIR_PASS(_, nir, nir_opt_constant_folding);
      NIR_PASS(_, nir, poly_nir_lower_tes, false);
      panvk_nir_tes_to_gs(nir);

      variant->gs.input_verts_per_prim = 1;
      variant->gs.output_verts_per_prim = 1;
      variant->gs.max_output_verts = 1;
      variant->gs.max_output_prims = 1;
      variant->gs.invocations = 1;
      variant->gs.outputs_written = 0;
      nir_foreach_shader_out_variable(var, nir) {
         if (var->data.compact)
            continue;
         const unsigned slots = glsl_count_attribute_slots(var->type, false);
         variant->gs.outputs_written |= BITFIELD64_RANGE(var->data.location, slots);
      }
      variant->gs.writes_viewport =
         variant->gs.outputs_written & BITFIELD64_BIT(VARYING_SLOT_VIEWPORT);
      if (variant->gs.writes_viewport)
         variant->gs.outputs_written |= BITFIELD64_BIT(PANVK_GS_VIEWPORT_INDEX_SLOT);
      variant->gs.output_prim = MESA_PRIM_POINTS;

      const int xfb_dwords = panvk_gs_xfb_table(nir->xfb_info, variant->gs.xfb_table);
      if (xfb_dwords < 0) {
         panvk_shader_destroy(&dev->vk, &shader->vk, pAllocator);
         return panvk_errorf(dev, VK_ERROR_FEATURE_NOT_PRESENT,
                             "this tess eval shader's transform feedback cannot be captured");
      }
      variant->gs.xfb_dwords = xfb_dwords;
      for (unsigned b = 0; b < 4; b++)
         variant->gs.xfb_strides[b] =
            nir->xfb_info && (nir->xfb_info->buffers_written & BITFIELD_BIT(b))
               ? nir->xfb_info->buffers[b].stride
               : 0;
      variant->gs.stream_mask = 1;

      const struct panvk_gs_lower_options tes_opts = {
         .stream_mask = 1,
         .input_verts_per_prim = 1,
         .output_verts_per_prim = 1,
         .max_output_verts = 1,
         .max_output_prims = 1,
         .invocations = 1,
         .pos_stride = sizeof(uint32_t) * 4,
         .params_base = SYSVALS_PUSH_CONST_BASE + offsetof(struct panvk_compute_sysvals, gs),
         .xfb = nir->xfb_info,
      };
      if (!panvk_nir_lower_gs(nir, &tes_opts)) {
         panvk_shader_destroy(&dev->vk, &shader->vk, pAllocator);
         return panvk_errorf(dev, VK_ERROR_FEATURE_NOT_PRESENT,
                             "this tess eval shader could not be lowered");
      }

      panvk_lower_nir(dev, nir, info->set_layout_count, info->set_layouts,
                      info->robustness, state, &shader->desc_info, false);

      variant->own_bin = true;
      result = panvk_compile_nir(dev, nir, info->flags, &inputs, state,
                                 noperspective_varyings, &shader->desc_info, variant);
      if (result != VK_SUCCESS) {
         panvk_shader_destroy(&dev->vk, &shader->vk, pAllocator);
         return result;
      }
      break;
   }
#else
#if PAN_ARCH >= 10
   case MESA_SHADER_TESS_CTRL:
   case MESA_SHADER_TESS_EVAL:
   case MESA_SHADER_GEOMETRY:
      if (info->stage == MESA_SHADER_TESS_CTRL)
         result = panvk_compile_tcs(dev, info, &inputs, state, shader);
      else if (info->stage == MESA_SHADER_TESS_EVAL)
         result = panvk_compile_tes(dev, info, &inputs, state, noperspective_varyings,
                                    fs_primitive_id, shader);
      else
         result = panvk_compile_gs(dev, info, &inputs, state, noperspective_varyings, shader);
      if (result != VK_SUCCESS) {
         panvk_shader_destroy(&dev->vk, &shader->vk, pAllocator);
         return result;
      }
      break;
#else
   case MESA_SHADER_TESS_CTRL:
   case MESA_SHADER_TESS_EVAL:
#endif
#endif
      /* Bifrost and Valhall have no geometry or tessellation stage: the job manager runs
       * vertex -> tiler -> fragment and nothing else, which is why gallium panfrost caps at
       * GLES 3.1. The vendor driver exposes both by emulating them, and until we do the same
       * these have to fail the call rather than abort the process.
       *
       * This used to fall into UNREACHABLE() below, so a pipeline carrying one of these
       * stages killed the application outright instead of returning an error. panvk reports
       * geometryShader and tessellationShader as false, so a conformant application never gets
       * here -- but a driver has no business calling abort() on input it merely cannot serve.
       */
      panvk_shader_destroy(&dev->vk, &shader->vk, pAllocator);
      return panvk_errorf(dev, VK_ERROR_FEATURE_NOT_PRESENT,
                          "%s shaders are not implemented on this hardware",
                          _mesa_shader_stage_to_string(info->stage));

   default:
      UNREACHABLE("Unknown shader stage");
   }

   panvk_shader_foreach_variant(shader, variant) {
      result = panvk_shader_upload(dev, variant, pAllocator);
      if (result != VK_SUCCESS) {
         panvk_shader_destroy(&dev->vk, &shader->vk, pAllocator);
         return result;
      }
   }

   *shader_out = &shader->vk;

   return result;
}

VkResult
panvk_per_arch(create_shader_from_binary)(struct panvk_device *dev,
                                          const struct pan_shader_info *info,
                                          struct pan_compute_dim local_size,
                                          const void *bin_ptr, size_t bin_size,
                                          struct panvk_shader **shader_out)
{
   struct panvk_shader *shader;
   VkResult result;

   size_t size =
      sizeof(struct panvk_shader) + sizeof(struct panvk_shader_variant) *
                                       panvk_shader_num_variants(info->stage);
   shader = vk_shader_zalloc(&dev->vk, &panvk_shader_ops, info->stage,
                             &dev->vk.alloc, size);
   if (shader == NULL)
      return panvk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);

   assert(panvk_shader_num_variants(info->stage) == 1);
   shader->num_variants = 1;

   struct panvk_shader_variant *variant = &shader->variants[0];
   variant->info = *info;
   /* No NIR to look at: assume the worst. */
   variant->info.reads_images = true;
   variant->cs.local_size = local_size;
   variant->bin_ptr = bin_ptr;
   variant->bin_size = bin_size;
   variant->own_bin = false;
   variant->nir_str = NULL;
   variant->asm_str = NULL;

   result = panvk_shader_upload(dev, variant, &dev->vk.alloc);

   if (result != VK_SUCCESS) {
      panvk_shader_destroy(&dev->vk, &shader->vk, &dev->vk.alloc);
      return result;
   }

   *shader_out = shader;

   return result;
}

/* PAN_G2_LINK_VARY bit 1: link a vertex and a fragment shader with nir_opt_varyings, which drops dead
 * and constant outputs and packs the rest by component. The hardware defers the varying shader
 * only when a vertex has at most 80 bytes of generic varyings (96 is too many), and one vec4
 * per location goes past that easily. */
static void
g2_link_optimize(nir_shader *nir, UNUSED void *data)
{
   bool progress;
   do {
      progress = false;
      NIR_PASS(progress, nir, nir_lower_vars_to_ssa);
      NIR_PASS(progress, nir, nir_opt_copy_prop);
      NIR_PASS(progress, nir, nir_opt_remove_phis);
      NIR_PASS(progress, nir, nir_opt_dce);
      NIR_PASS(progress, nir, nir_opt_dead_cf);
      NIR_PASS(progress, nir, nir_opt_cse);
      NIR_PASS(progress, nir, nir_opt_constant_folding);
   } while (progress);
}

static void
g2_lower_link_io(nir_shader *nir, nir_variable_mode mode)
{
   NIR_PASS(_, nir, nir_lower_var_copies);
   NIR_PASS(_, nir, nir_lower_indirect_derefs_to_if_else_trees, mode, UINT32_MAX);
   nir_assign_io_var_locations(nir, mode);
   NIR_PASS(_, nir, nir_lower_io, mode, glsl_type_size,
            nir_lower_io_use_interpolated_input_intrinsics);
   NIR_PASS(_, nir, nir_opt_constant_folding);
   pan_nir_lower_mediump_io(nir);
   NIR_PASS(_, nir, nir_opt_dce);
   NIR_PASS(_, nir, nir_remove_dead_derefs);
   NIR_PASS(_, nir, nir_remove_dead_variables, mode, NULL);
   nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));
}

static unsigned
g2_generic_vary_bytes(nir_shader *vs)
{
   struct pan_varying_layout l;
   pan_varying_collect_formats(&l, vs, PAN_ARCH);
   pan_build_varying_layout_compact(&l, vs, PAN_ARCH);
   return l.generic_size_B;
}

static void
g2_pack_varyings(nir_shader *vs, nir_shader *fs, uint32_t view_mask)
{
   if (vs->info.stage != MESA_SHADER_VERTEX || fs->info.stage != MESA_SHADER_FRAGMENT ||
       vs->xfb_info || vs->info.has_transform_feedback_varyings || view_mask)
      return;

   g2_lower_link_io(vs, nir_var_shader_out);
   g2_lower_link_io(fs, nir_var_shader_in);
   const unsigned before = g2_generic_vary_bytes(vs);

   nir_shader *pair[] = {vs, fs};
   nir_opt_varyings_bulk(pair, 2, true, 0, 0, g2_link_optimize, NULL);

   panvk_g2_trace("linkpack bytes=%u->%u", before, g2_generic_vary_bytes(vs));
}

static VkResult
compile_shaders(struct vk_device *vk_dev, uint32_t shader_count,
                struct vk_shader_compile_info *infos,
                const struct vk_graphics_pipeline_state *state,
                const struct vk_features *enabled_features,
                const VkAllocationCallbacks *pAllocator,
                struct vk_shader **shaders_out)
{
   struct panvk_device *dev = to_panvk_device(vk_dev);
   bool use_static_noperspective = false;
   uint32_t noperspective_varyings = 0;
   VkResult result;
   int32_t i;

   /* PAN_G2_LINK_VARY: when the VS and FS are compiled together, drop the
    * generic VS outputs the FS never reads, so the vertex packet only holds
    * what is used. */
   if (PAN_ARCH >= 15 && (pan_g2_link_vary() & 2)) {
      for (i = 0; i + 1 < (int32_t)shader_count; i++)
         g2_pack_varyings(infos[i].nir, infos[i + 1].nir,
                          state && state->mv ? state->mv->view_mask : 0);
   } else if (pan_g2_link_vary() & 1) {
      for (i = 0; i + 1 < (int32_t)shader_count; i++) {
         nir_shader *prod = infos[i].nir, *cons = infos[i + 1].nir;
         if (prod->info.stage != MESA_SHADER_VERTEX ||
             cons->info.stage != MESA_SHADER_FRAGMENT || prod->xfb_info)
            continue;
         const uint64_t before = prod->info.outputs_written;
         if (nir_remove_unused_varyings(prod, cons)) {
            NIR_PASS(_, prod, nir_opt_dce);
            NIR_PASS(_, prod, nir_remove_dead_derefs);
            NIR_PASS(_, cons, nir_opt_dce);
            NIR_PASS(_, cons, nir_remove_dead_derefs);
            nir_shader_gather_info(prod, nir_shader_get_entrypoint(prod));
            nir_shader_gather_info(cons, nir_shader_get_entrypoint(cons));
         }
         panvk_g2_trace("linkvary outputs=%" PRIx64 "->%" PRIx64 " fs_inputs=%" PRIx64,
                        before, prod->info.outputs_written, cons->info.inputs_read);
      }
   }

   /* If we are linking VS and FS, we can use the static interpolation
    * qualifiers from the FS in the VS.  Vulkan runtime passes us shaders in
    * stage order, so the FS will always be last if it exists.
    */
   bool fs_primitive_id = true;
   if (infos[shader_count - 1].nir->info.stage == MESA_SHADER_FRAGMENT) {
      nir_shader *nir = infos[shader_count - 1].nir;
      noperspective_varyings = pan_nir_collect_noperspective_varyings_fs(nir);
      use_static_noperspective = true;

      /* Preprocessing has turned the system value into an intrinsic. */
      fs_primitive_id = false;
      nir_foreach_function_impl(impl, nir) {
         nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block)
               fs_primitive_id |=
                  instr->type == nir_instr_type_intrinsic &&
                  nir_instr_as_intrinsic(instr)->intrinsic == nir_intrinsic_load_primitive_id;
         }
      }
   }
#if PAN_ARCH >= 10
   for (i = 1; i < shader_count; i++) {
      if (infos[i].stage == MESA_SHADER_GEOMETRY && infos[i - 1].stage == MESA_SHADER_TESS_EVAL)
         infos[i].nir->info.prev_stage = MESA_SHADER_TESS_EVAL;
   }
#endif

   /* Vulkan runtime passes us shaders in stage order */
   for (i = 0; i < shader_count; i++) {
      const uint32_t *noperspective_varyings_ptr =
         use_static_noperspective ? &noperspective_varyings : NULL;

      /* For fragment shaders, Look at the previous stage to see if we can
       * find a varying layout we can use instead of making up our own.
       */
      const struct pan_varying_layout *vs_varying_layout = NULL;
      /* Clip/cull distances the stage before the FS writes; -1 when it is not known here. A
       * geometry shader passes none on (the emulation does not carry them yet). */
      int prev_clip_count = -1, prev_cull_count = -1;
      bool prev_gs_viewport = false;
      if (infos[i].stage == MESA_SHADER_FRAGMENT && i > 0 &&
          infos[i - 1].next_stage_mask == VK_SHADER_STAGE_FRAGMENT_BIT) {
         struct panvk_shader *prev_shader =
            container_of(shaders_out[i - 1], struct panvk_shader, vk);

         if (infos[i - 1].stage == MESA_SHADER_GEOMETRY ||
             infos[i - 1].stage == MESA_SHADER_TESS_EVAL) {
            prev_clip_count = prev_cull_count = 0;
            prev_gs_viewport = panvk_shader_only_variant(prev_shader)->gs.writes_viewport;
         }

         /* The last geometry stage before the FS will always have a HW vertex
          * shader variant.
          */
         panvk_shader_foreach_variant(prev_shader, variant) {
            if (variant->info.stage == MESA_SHADER_VERTEX) {
               vs_varying_layout = &variant->info.varyings.formats;
               pan_varying_layout_require_layout(vs_varying_layout);
               prev_clip_count = variant->gs.vs_clip_count;
               prev_cull_count = variant->gs.vs_cull_count;
               break;
            }
         }
      }

      result = panvk_compile_shader(dev, &infos[i], state, vs_varying_layout,
                                    prev_clip_count, prev_cull_count, prev_gs_viewport,
                                    noperspective_varyings_ptr, fs_primitive_id, pAllocator,
                                    &shaders_out[i]);

      if (result != VK_SUCCESS)
         goto err_cleanup;

      /* Clean up NIR for the current shader */
      ralloc_free(infos[i].nir);
   }

   /* TODO: If we get multiple shaders here, we can perform part of the link
    * logic at compile time. */

   return VK_SUCCESS;

err_cleanup:
   /* Clean up all the shaders before this point */
   for (int32_t j = 0; j < i; j++)
      panvk_shader_destroy(&dev->vk, shaders_out[j], pAllocator);

   /* Clean up all the NIR from this point */
   for (int32_t j = i; j < shader_count; j++)
      ralloc_free(infos[j].nir);

   /* Memset the output array */
   memset(shaders_out, 0, shader_count * sizeof(*shaders_out));

   return result;
}

static simple_mtx_t compiler_mutex = SIMPLE_MTX_INITIALIZER;

void
panvk_per_arch(compiler_lock)(void)
{
   if (pan_will_dump_shaders(PAN_ARCH) || PANVK_DEBUG(NIR))
      simple_mtx_lock(&compiler_mutex);
}

void
panvk_per_arch(compiler_unlock)(void)
{
   if (pan_will_dump_shaders(PAN_ARCH) || PANVK_DEBUG(NIR))
      simple_mtx_unlock(&compiler_mutex);
}

static VkResult
panvk_compile_shaders(struct vk_device *vk_dev, uint32_t shader_count,
                      struct vk_shader_compile_info *infos,
                      const struct vk_graphics_pipeline_state *state,
                      const struct vk_features *enabled_features,
                      const VkAllocationCallbacks *pAllocator,
                      struct vk_shader **shaders_out)
{
   panvk_per_arch(compiler_lock)();

   VkResult result = compile_shaders(vk_dev, shader_count, infos, state,
                                     enabled_features, pAllocator,
                                     shaders_out);

   panvk_per_arch(compiler_unlock)();

   return result;
}

static VkResult
shader_desc_info_deserialize(struct panvk_device *dev,
                             struct blob_reader *blob,
                             struct panvk_shader *shader)
{
   shader->desc_info.used_set_mask = blob_read_uint32(blob);

#if PAN_ARCH < 9
   shader->desc_info.dyn_ubos.count = blob_read_uint32(blob);
   if (shader->desc_info.dyn_ubos.count >
       ARRAY_SIZE(shader->desc_info.dyn_ubos.map))
      return panvk_error(shader, VK_ERROR_INCOMPATIBLE_SHADER_BINARY_EXT);
   blob_copy_bytes(blob, shader->desc_info.dyn_ubos.map,
                   sizeof(*shader->desc_info.dyn_ubos.map) *
                      shader->desc_info.dyn_ubos.count);
   shader->desc_info.dyn_ssbos.count = blob_read_uint32(blob);
   if (shader->desc_info.dyn_ssbos.count >
       ARRAY_SIZE(shader->desc_info.dyn_ssbos.map))
      return panvk_error(shader, VK_ERROR_INCOMPATIBLE_SHADER_BINARY_EXT);
   blob_copy_bytes(blob, shader->desc_info.dyn_ssbos.map,
                   sizeof(*shader->desc_info.dyn_ssbos.map) *
                      shader->desc_info.dyn_ssbos.count);

   uint32_t others_count = 0;
   for (unsigned i = 0; i < ARRAY_SIZE(shader->desc_info.others.count); i++) {
      shader->desc_info.others.count[i] = blob_read_uint32(blob);
      if (shader->desc_info.others.count[i] > UINT32_MAX - others_count)
         return panvk_error(shader, VK_ERROR_INCOMPATIBLE_SHADER_BINARY_EXT);
      others_count += shader->desc_info.others.count[i];
   }

   if (others_count) {
      struct panvk_pool_alloc_info alloc_info = {
         .size = others_count * sizeof(uint32_t),
         .alignment = sizeof(uint32_t),
      };
      shader->desc_info.others.map =
         panvk_pool_alloc_mem(&dev->mempools.rw, alloc_info);
      if (!panvk_priv_mem_check_alloc(shader->desc_info.others.map))
         return panvk_error(shader, VK_ERROR_OUT_OF_DEVICE_MEMORY);

      panvk_priv_mem_write_array(shader->desc_info.others.map, 0, uint32_t,
                                 others_count, copy_table) {
         blob_copy_bytes(blob, copy_table, others_count * sizeof(*copy_table));
      }
   }
#else
   shader->desc_info.dyn_bufs.count = blob_read_uint32(blob);
   if (shader->desc_info.dyn_bufs.count >
       ARRAY_SIZE(shader->desc_info.dyn_bufs.map))
      return panvk_error(shader, VK_ERROR_INCOMPATIBLE_SHADER_BINARY_EXT);
   blob_copy_bytes(blob, shader->desc_info.dyn_bufs.map,
                   sizeof(*shader->desc_info.dyn_bufs.map) *
                      shader->desc_info.dyn_bufs.count);
   shader->desc_info.fs_varying_attr_desc_count = blob_read_uint32(blob);
   blob_copy_bytes(blob, &shader->desc_info.g2_mem, sizeof(shader->desc_info.g2_mem));
#if PAN_ARCH == 15
   if (blob->overrun || shader->desc_info.g2_mem.count > PANVK_G2_MEM_USES)
      return panvk_error(shader, VK_ERROR_INCOMPATIBLE_SHADER_BINARY_EXT);
   shader->desc_info.g2_no_buffer_writes = g2_no_buffer_writes(&shader->desc_info.g2_mem);
#endif
#endif

   return VK_SUCCESS;
}

static VkResult
panvk_deserialize_shader_variant(struct vk_device *vk_dev,
                                 struct blob_reader *blob,
                                 const VkAllocationCallbacks *pAllocator,
                                 struct panvk_shader_variant *shader)
{
   struct panvk_device *device = to_panvk_device(vk_dev);
   struct pan_shader_info info;
   VkResult result;

   blob_copy_bytes(blob, &info, sizeof(info));
   if (blob->overrun)
      return panvk_error(device, VK_ERROR_INCOMPATIBLE_SHADER_BINARY_EXT);

   shader->info = info;
   blob_copy_bytes(blob, &shader->fau, sizeof(shader->fau));
   /* A lowered geometry shader is a COMPUTE variant; what the draw path needs to run it lives
    * here, not in pan_shader_info, so it has to travel with the binary. */
   blob_copy_bytes(blob, &shader->gs, sizeof(shader->gs));

   switch (shader->info.stage) {
   case MESA_SHADER_COMPUTE:
   case MESA_SHADER_KERNEL:
      blob_copy_bytes(blob, &shader->cs.local_size,
                      sizeof(shader->cs.local_size));
      break;

   case MESA_SHADER_FRAGMENT:
      shader->fs.earlyzs_lut = pan_earlyzs_analyze(&shader->info, PAN_ARCH);
#if PAN_ARCH == 15
      g2_earlyzs_lut_nd(shader);
#endif
      blob_copy_bytes(blob, &shader->fs.input_attachment_read,
                      sizeof(shader->fs.input_attachment_read));
      blob_copy_bytes(blob, &shader->fs.tile_image_color_read,
                      sizeof(shader->fs.tile_image_color_read));
      blob_copy_bytes(blob, &shader->fs.tile_image_z_read,
                      sizeof(shader->fs.tile_image_z_read));
      blob_copy_bytes(blob, &shader->fs.tile_image_s_read,
                      sizeof(shader->fs.tile_image_s_read));
      break;

   default:
      break;
   }

   shader->bin_size = blob_read_uint32(blob);

   if (blob->overrun)
      return panvk_error(device, VK_ERROR_INCOMPATIBLE_SHADER_BINARY_EXT);

   shader->bin_ptr = malloc(shader->bin_size);
   if (shader->bin_ptr == NULL)
      return panvk_error(device, VK_ERROR_OUT_OF_HOST_MEMORY);

   shader->own_bin = true;
   blob_copy_bytes(blob, (void *)shader->bin_ptr, shader->bin_size);

#if PAN_ARCH < 9
   shader->data_size = blob_read_uint32(blob);

   if (shader->data_size) {
      shader->data_ptr = malloc(shader->data_size);

      if (shader->data_ptr == NULL)
         return panvk_error(device, VK_ERROR_OUT_OF_HOST_MEMORY);

      blob_copy_bytes(blob, (void *)shader->data_ptr, shader->data_size);
   }
#endif

   uint32_t nir_str_size = blob_read_uint32(blob);
   uint32_t asm_str_size = blob_read_uint32(blob);
   const char *nir_str = blob_read_bytes(blob, nir_str_size);
   const char *asm_str = blob_read_bytes(blob, asm_str_size);

   if (blob->overrun)
      return panvk_error(device, VK_ERROR_INCOMPATIBLE_SHADER_BINARY_EXT);

   if (nir_str_size > 0) {
      shader->nir_str = ralloc_strndup(NULL, nir_str, nir_str_size);
      if (shader->nir_str == NULL)
         return panvk_error(device, VK_ERROR_OUT_OF_HOST_MEMORY);
   }

   if (asm_str_size > 0) {
      shader->asm_str = strndup(asm_str, asm_str_size);
      if (shader->asm_str == NULL)
         return panvk_error(device, VK_ERROR_OUT_OF_HOST_MEMORY);
   }

   result = panvk_shader_upload(device, shader, pAllocator);

   if (result != VK_SUCCESS)
      return result;

   return result;
}

static VkResult
panvk_deserialize_shader(struct vk_device *vk_dev, struct blob_reader *blob,
                         uint32_t binary_version,
                         const VkAllocationCallbacks *pAllocator,
                         struct vk_shader **shader_out)
{
   struct panvk_device *device = to_panvk_device(vk_dev);
   struct panvk_shader *shader;
   VkResult result;

   mesa_shader_stage stage = blob_read_uint8(blob);
   const uint32_t num_variants = blob_read_uint8(blob);
   if (blob->overrun || !num_variants || num_variants > panvk_shader_num_variants(stage))
      return vk_error(device, VK_ERROR_INCOMPATIBLE_SHADER_BINARY_EXT);

   size_t size =
      sizeof(struct panvk_shader) +
      sizeof(struct panvk_shader_variant) * num_variants;
   shader =
      vk_shader_zalloc(vk_dev, &panvk_shader_ops, stage, pAllocator, size);
   if (shader == NULL)
      return panvk_error(device, VK_ERROR_OUT_OF_HOST_MEMORY);
   shader->num_variants = num_variants;
#if PAN_ARCH >= 10
   if (stage == MESA_SHADER_GEOMETRY)
      blob_copy_bytes(blob, &shader->gs_info, sizeof(shader->gs_info));
   if (stage == MESA_SHADER_VERTEX || stage == MESA_SHADER_TESS_EVAL ||
       stage == MESA_SHADER_GEOMETRY)
      blob_copy_bytes(blob, &shader->xfb, sizeof(shader->xfb));
   if (stage == MESA_SHADER_TESS_CTRL || stage == MESA_SHADER_GEOMETRY ||
       (stage == MESA_SHADER_VERTEX && num_variants > PANVK_VS_VARIANT_XFB))
      p_atomic_set(&device->poly_seen, 1);
#endif

   result = shader_desc_info_deserialize(device, blob, shader);
   if (result != VK_SUCCESS) {
      panvk_shader_destroy(vk_dev, &shader->vk, pAllocator);
      return result;
   }

   panvk_shader_foreach_variant(shader, variant) {
      result = panvk_deserialize_shader_variant(vk_dev, blob, pAllocator,
                                                variant);
      if (result != VK_SUCCESS) {
         panvk_shader_destroy(vk_dev, &shader->vk, pAllocator);
         return result;
      }
   }

   *shader_out = &shader->vk;

   return VK_SUCCESS;
}

static void
shader_desc_info_serialize(struct blob *blob,
                           const struct panvk_shader *shader)
{
   blob_write_uint32(blob, shader->desc_info.used_set_mask);

#if PAN_ARCH < 9
   blob_write_uint32(blob, shader->desc_info.dyn_ubos.count);
   blob_write_bytes(blob, shader->desc_info.dyn_ubos.map,
                    sizeof(*shader->desc_info.dyn_ubos.map) *
                       shader->desc_info.dyn_ubos.count);
   blob_write_uint32(blob, shader->desc_info.dyn_ssbos.count);
   blob_write_bytes(blob, shader->desc_info.dyn_ssbos.map,
                    sizeof(*shader->desc_info.dyn_ssbos.map) *
                       shader->desc_info.dyn_ssbos.count);

   unsigned others_count = 0;
   for (unsigned i = 0; i < ARRAY_SIZE(shader->desc_info.others.count); i++) {
      blob_write_uint32(blob, shader->desc_info.others.count[i]);
      others_count += shader->desc_info.others.count[i];
   }

   /* No need to wrap this one in panvk_priv_mem_readback(), because the
    * GPU is not supposed to touch it. */
   blob_write_bytes(blob,
                    panvk_priv_mem_host_addr(shader->desc_info.others.map),
                    sizeof(uint32_t) * others_count);
#else
   blob_write_uint32(blob, shader->desc_info.dyn_bufs.count);
   blob_write_bytes(blob, shader->desc_info.dyn_bufs.map,
                    sizeof(*shader->desc_info.dyn_bufs.map) *
                       shader->desc_info.dyn_bufs.count);
   blob_write_uint32(blob, shader->desc_info.fs_varying_attr_desc_count);
   blob_write_bytes(blob, &shader->desc_info.g2_mem, sizeof(shader->desc_info.g2_mem));
#endif
}

static bool
panvk_shader_serialize_variant(struct vk_device *vk_dev,
                               const struct panvk_shader_variant *shader,
                               struct blob *blob)
{
   blob_write_bytes(blob, &shader->info, sizeof(shader->info));
   blob_write_bytes(blob, &shader->fau, sizeof(shader->fau));
   blob_write_bytes(blob, &shader->gs, sizeof(shader->gs));

   switch (shader->info.stage) {
   case MESA_SHADER_COMPUTE:
   case MESA_SHADER_KERNEL:
      blob_write_bytes(blob, &shader->cs.local_size,
                       sizeof(shader->cs.local_size));
      break;

   case MESA_SHADER_FRAGMENT:
      blob_write_bytes(blob, &shader->fs.input_attachment_read,
                       sizeof(shader->fs.input_attachment_read));
      blob_write_bytes(blob, &shader->fs.tile_image_color_read,
                       sizeof(shader->fs.tile_image_color_read));
      blob_write_bytes(blob, &shader->fs.tile_image_z_read,
                       sizeof(shader->fs.tile_image_z_read));
      blob_write_bytes(blob, &shader->fs.tile_image_s_read,
                       sizeof(shader->fs.tile_image_s_read));
      break;

   default:
      break;
   }

   blob_write_uint32(blob, shader->bin_size);
   blob_write_bytes(blob, shader->bin_ptr, shader->bin_size);

#if PAN_ARCH < 9
   blob_write_uint32(blob, shader->data_size);
   blob_write_bytes(blob, shader->data_ptr, shader->data_size);
#endif

   /* Include the terminating NULL in the serialization */
   uint32_t nir_str_size = shader->nir_str ? strlen(shader->nir_str) + 1 : 0;
   uint32_t asm_str_size = shader->asm_str ? strlen(shader->asm_str) + 1 : 0;
   blob_write_uint32(blob, nir_str_size);
   blob_write_uint32(blob, asm_str_size);
   blob_write_bytes(blob, shader->nir_str, nir_str_size);
   blob_write_bytes(blob, shader->asm_str, asm_str_size);

   return !blob->out_of_memory;
}

static bool
panvk_shader_serialize(struct vk_device *vk_dev,
                       const struct vk_shader *vk_shader, struct blob *blob)
{
   struct panvk_shader *shader =
      container_of(vk_shader, struct panvk_shader, vk);

   blob_write_uint8(blob, vk_shader->stage);
   blob_write_uint8(blob, shader->num_variants);
#if PAN_ARCH >= 10
   if (vk_shader->stage == MESA_SHADER_GEOMETRY)
      blob_write_bytes(blob, &shader->gs_info, sizeof(shader->gs_info));
   if (vk_shader->stage == MESA_SHADER_VERTEX || vk_shader->stage == MESA_SHADER_TESS_EVAL ||
       vk_shader->stage == MESA_SHADER_GEOMETRY)
      blob_write_bytes(blob, &shader->xfb, sizeof(shader->xfb));
#endif

   shader_desc_info_serialize(blob, shader);

   panvk_shader_foreach_variant(shader, variant) {
      panvk_shader_serialize_variant(vk_dev, variant, blob);
   }

   return !blob->out_of_memory;
}

static VkResult
panvk_shader_get_executable_properties(
   UNUSED struct vk_device *device, const struct vk_shader *vk_shader,
   uint32_t *executable_count, VkPipelineExecutablePropertiesKHR *properties)
{
   struct panvk_shader *shader =
      container_of(vk_shader, struct panvk_shader, vk);

   VK_OUTARRAY_MAKE_TYPED(VkPipelineExecutablePropertiesKHR, out, properties,
                          executable_count);

   panvk_shader_foreach_variant(shader, variant) {
      /* Ignore absent variants */
      if (variant->bin_size == 0)
         continue;

      const char *variant_name = panvk_shader_variant_name(shader, variant);
      const char *stage_name = _mesa_shader_stage_to_string(shader->vk.stage);

      vk_outarray_append_typed(VkPipelineExecutablePropertiesKHR, &out, props)
      {
         props->stages = mesa_to_vk_shader_stage(shader->vk.stage);
         props->subgroupSize = pan_subgroup_size(PAN_ARCH);

         if (variant_name != NULL) {
            VK_PRINT_STR(props->name, "%s %s", variant_name, stage_name);
            VK_PRINT_STR(props->description, "%s %s shader", variant_name,
                         stage_name);
         } else {
            VK_COPY_STR(props->name, stage_name);
            VK_PRINT_STR(props->description, "%s shader", stage_name);
         }
      }

      if (variant->info.stage == MESA_SHADER_VERTEX &&
          variant->info.vs.secondary_offset) {
         vk_outarray_append_typed(VkPipelineExecutablePropertiesKHR, &out,
                                  props)
         {
            props->stages = mesa_to_vk_shader_stage(shader->vk.stage);
            props->subgroupSize = pan_subgroup_size(PAN_ARCH);

            if (variant_name != NULL) {
               VK_PRINT_STR(props->name, "%s %s varying", variant_name,
                            stage_name);
               VK_PRINT_STR(props->description, "%s %s varying shader",
                            variant_name, stage_name);
            } else {
               VK_PRINT_STR(props->name, "%s varying", stage_name);
               VK_PRINT_STR(props->description, "%s varying shader",
                            stage_name);
            }
         }
      }
   }

   return vk_outarray_status(&out);
}

static const struct panvk_shader_variant *
get_variant_from_executable_index(struct panvk_shader *shader,
                                  uint32_t executable_index,
                                  bool *idvs_varying)
{
   *idvs_varying = false;
   uint32_t i = 0;

   panvk_shader_foreach_variant(shader, variant) {
      /* Ignore absent variants */
      if (variant->bin_size == 0)
         continue;

      if (i == executable_index)
         return variant;

      i++;

      /* VS variants that have a separate IDVS varying shader get two indices,
       * the first for the position shader and the second for the varying
       * shader
       */
      if (variant->info.stage == MESA_SHADER_VERTEX &&
          variant->info.vs.secondary_offset) {
         if (i == executable_index) {
            *idvs_varying = true;
            return variant;
         }

         i++;
      }
   }

   return NULL;
}

static VkResult
panvk_shader_get_executable_statistics(
   UNUSED struct vk_device *device, const struct vk_shader *vk_shader,
   uint32_t executable_index, uint32_t *statistic_count,
   VkPipelineExecutableStatisticKHR *statistics)
{
   struct panvk_shader *shader =
      container_of(vk_shader, struct panvk_shader, vk);

   bool needs_vary = false;

   const struct panvk_shader_variant *variant =
      get_variant_from_executable_index(shader, executable_index, &needs_vary);
   assert(variant != NULL);

   VK_OUTARRAY_MAKE_TYPED(VkPipelineExecutableStatisticKHR, out, statistics,
                          statistic_count);

   const struct pan_stats *stats =
      needs_vary ? &variant->info.stats_idvs_varying : &variant->info.stats;

   vk_add_pan_stats(out, stats);

   /* The per-thread stack, which the stack allocation multiplies by every thread slot of every
    * core ID: 768 x 23 on the Exynos 9820's G76. */
   vk_outarray_append_typed(VkPipelineExecutableStatisticKHR, &out, stat) {
      VK_COPY_STR(stat->name, "Thread-local storage");
      VK_COPY_STR(stat->description, "Bytes of stack per thread: spills and scratch");
      stat->format = VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_UINT64_KHR;
      stat->value.u64 = variant->info.tls_size;
   }
   return vk_outarray_status(&out);
}

static bool
write_ir_text(VkPipelineExecutableInternalRepresentationKHR *ir,
              const char *data)
{
   ir->isText = VK_TRUE;

   size_t data_len = strlen(data) + 1;

   if (ir->pData == NULL) {
      ir->dataSize = data_len;
      return true;
   }

   strncpy(ir->pData, data, ir->dataSize);
   if (ir->dataSize < data_len)
      return false;

   ir->dataSize = data_len;
   return true;
}

static VkResult
panvk_shader_get_executable_internal_representations(
   UNUSED struct vk_device *device, const struct vk_shader *vk_shader,
   uint32_t executable_index, uint32_t *internal_representation_count,
   VkPipelineExecutableInternalRepresentationKHR *internal_representations)
{
   struct panvk_shader *shader =
      container_of(vk_shader, struct panvk_shader, vk);

   VK_OUTARRAY_MAKE_TYPED(VkPipelineExecutableInternalRepresentationKHR, out,
                          internal_representations,
                          internal_representation_count);

   bool needs_vary = false;

   const struct panvk_shader_variant *variant =
      get_variant_from_executable_index(shader, executable_index, &needs_vary);
   assert(variant != NULL);

   /* XXX: Varying shader assembly */
   if (needs_vary)
      return vk_outarray_status(&out);

   bool incomplete_text = false;

   if (variant->nir_str != NULL) {
      vk_outarray_append_typed(VkPipelineExecutableInternalRepresentationKHR,
                               &out, ir)
      {
         VK_COPY_STR(ir->name, "NIR shader");
         VK_COPY_STR(ir->description,
                     "NIR shader before sending to the back-end compiler");
         if (!write_ir_text(ir, variant->nir_str))
            incomplete_text = true;
      }
   }

   if (variant->asm_str != NULL) {
      vk_outarray_append_typed(VkPipelineExecutableInternalRepresentationKHR,
                               &out, ir)
      {
         VK_COPY_STR(ir->name, "Assembly");
         VK_COPY_STR(ir->description, "Final Assembly");
         if (!write_ir_text(ir, variant->asm_str))
            incomplete_text = true;
      }
   }

   return incomplete_text ? VK_INCOMPLETE : vk_outarray_status(&out);
}

#if PAN_ARCH < 9
static mali_pixel_format
get_varying_format(mesa_shader_stage stage, gl_varying_slot loc,
                   enum pipe_format pfmt)
{
   switch (loc) {
   case VARYING_SLOT_PNTC:
   case VARYING_SLOT_PSIZ:
#if PAN_ARCH <= 6
      return (MALI_R16F << 12) | pan_get_default_swizzle(1);
#else
      return (MALI_R16F << 12) | MALI_RGB_COMPONENT_ORDER_R000;
#endif
   case VARYING_SLOT_POS:
#if PAN_ARCH <= 6
      return (MALI_SNAP_4 << 12) | pan_get_default_swizzle(4);
#else
      return (MALI_SNAP_4 << 12) | MALI_RGB_COMPONENT_ORDER_RGBA;
#endif
   default:
      assert(pfmt != PIPE_FORMAT_NONE);
      return GENX(pan_format_from_pipe_format)(pfmt)->hw;
   }
}

static inline enum panvk_varying_buf_id
varying_buf_id(gl_varying_slot loc)
{
   switch (loc) {
   case VARYING_SLOT_POS:
      return PANVK_VARY_BUF_POSITION;
   case VARYING_SLOT_PSIZ:
      return PANVK_VARY_BUF_PSIZ;
   default:
      return PANVK_VARY_BUF_GENERAL;
   }
}

static mali_pixel_format
varying_format(gl_varying_slot loc, enum pipe_format pfmt)
{
   switch (loc) {
   case VARYING_SLOT_PNTC:
   case VARYING_SLOT_PSIZ:
#if PAN_ARCH <= 6
      return (MALI_R16F << 12) | pan_get_default_swizzle(1);
#else
      return (MALI_R16F << 12) | MALI_RGB_COMPONENT_ORDER_R000;
#endif
   case VARYING_SLOT_POS:
#if PAN_ARCH <= 6
      return (MALI_SNAP_4 << 12) | pan_get_default_swizzle(4);
#else
      return (MALI_SNAP_4 << 12) | MALI_RGB_COMPONENT_ORDER_RGBA;
#endif
   default:
      return GENX(pan_format_from_pipe_format)(pfmt)->hw;
   }
}

/* Slots laid out in the generic varying buffer: user varyings, and the clip/cull distances,
 * which Mali has no fixed-function use for (see panvk_nir_lower_clip_cull_fs). */
static inline bool
varying_is_generic(gl_varying_slot loc)
{
   return loc >= VARYING_SLOT_VAR0 || loc == VARYING_SLOT_CLIP_DIST0 ||
          loc == VARYING_SLOT_CLIP_DIST1 || loc == PANVK_GS_VIEWPORT_INDEX_SLOT;
}

static VkResult
emit_varying_attrs(struct panvk_pool *desc_pool,
                   const struct pan_varying_layout *varyings,
                   const unsigned *bit_sizes, const unsigned *buf_offsets,
                   const unsigned *ncomps_limit,
                   bool pos_clip_space, struct panvk_priv_mem *mem)
{
   const unsigned varying_count = varyings->count;
   if (!varying_count) {
      *mem = (struct panvk_priv_mem){0};
      return VK_SUCCESS;
   }

   *mem = panvk_pool_alloc_desc_array(desc_pool, varying_count, ATTRIBUTE);
   if (!panvk_priv_mem_check_alloc(*mem))
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;

   panvk_priv_mem_write_array(*mem, 0, struct mali_attribute_packed,
                              varying_count, attrs) {
      unsigned attr_idx = 0;

      for (unsigned i = 0; i < varying_count; i++) {
         pan_pack(&attrs[attr_idx++], ATTRIBUTE, cfg) {
            const struct pan_varying_slot *slot =
               pan_varying_layout_slot_at(varyings, i);
            if (!slot)
               continue;

            gl_varying_slot loc = slot->location;

            enum pipe_format pfmt = PIPE_FORMAT_NONE;
            bool is_hw = !varying_is_generic(loc);
            bool is_present = is_hw || bit_sizes[loc] != 0;

            if (is_present && !is_hw) {
               nir_alu_type base_type =
                  nir_alu_type_get_base_type(slot->alu_type);
               /* A clip distance slot the producer wrote fewer components of: the rest read as
                * (0, 0, 1), never a negative distance, instead of the next varying's bytes. */
               const unsigned ncomps =
                  ncomps_limit && ncomps_limit[loc] ? MIN2(slot->ncomps, ncomps_limit[loc])
                                                    : slot->ncomps;
               pfmt = pan_varying_format(base_type | bit_sizes[loc], ncomps);
            }

            if (!is_present) {
#if PAN_ARCH >= 7
               cfg.format =
                  (MALI_CONSTANT << 12) | MALI_RGB_COMPONENT_ORDER_0000;
#else
               cfg.format = (MALI_CONSTANT << 12) | PAN_V6_SWIZZLE(0, 0, 0, 0);
#endif
            } else {
               cfg.buffer_index = varying_buf_id(loc);
               cfg.offset = buf_offsets[loc];
               cfg.format = varying_format(loc, pfmt);
               /* SNAP_4 is the tiler's fixed-point position: 8 fractional bits. In screen
                * space that is 1/256 px; in clip space it moved -0.9 to -0.898, measured, and
                * every geometry shader output with it. The emulation reads plain floats. */
               if (loc == VARYING_SLOT_POS && pos_clip_space)
                  cfg.format =
                     GENX(pan_format_from_pipe_format)(PIPE_FORMAT_R32G32B32A32_FLOAT)->hw;
            }
            cfg.offset_enable = false;
         }
      }
   }

   return VK_SUCCESS;
}

VkResult
panvk_per_arch(link_shaders)(struct panvk_pool *desc_pool,
                             const struct panvk_shader_variant *vs,
                             const struct panvk_shader_variant *gs,
                             const struct panvk_shader_variant *fs,
                             struct panvk_shader_link *link)
{
   unsigned buf_strides[PANVK_VARY_BUF_MAX] = {0};
   unsigned buf_offsets[VARYING_SLOT_MAX] = {0};
   unsigned buf_sizes[VARYING_SLOT_MAX] = {0};
   unsigned vs_ncomps[VARYING_SLOT_MAX] = {0};

   assert(vs && vs->info.stage == MESA_SHADER_VERTEX);
   assert(!fs || fs->info.stage == MESA_SHADER_FRAGMENT);
   const struct pan_varying_layout *vs_layout = &vs->info.varyings.formats;
   pan_varying_layout_require_layout(vs_layout);

   /* Handle the position and point size buffers explicitly, as they are
    * passed through separate buffer pointers to the tiler job.
    */
   const struct pan_varying_slot *vs_pos_slot =
      pan_varying_layout_find_slot(vs_layout, VARYING_SLOT_POS);
   const struct pan_varying_slot *vs_psiz_slot =
      pan_varying_layout_find_slot(vs_layout, VARYING_SLOT_PSIZ);

   /* The position buffer exists even when the vertex shader writes no gl_Position, which is how
    * DXVK compiles a D3D vertex shader without SV_Position (one that feeds a hull or geometry
    * shader, or stream output only): the vertex job accesses it regardless, and a NULL buffer
    * page-faults, which kills every job of the context. */
   buf_strides[PANVK_VARY_BUF_POSITION] = sizeof(uint32_t) * 4;
   if (vs_pos_slot) {
      buf_sizes[VARYING_SLOT_POS] =
         nir_alu_type_get_type_size(vs_pos_slot->alu_type);
   }
   if (vs_psiz_slot) {
      buf_strides[PANVK_VARY_BUF_PSIZ] = sizeof(uint16_t);
      buf_sizes[VARYING_SLOT_PSIZ] =
         nir_alu_type_get_type_size(vs_psiz_slot->alu_type);
   }
   buf_strides[PANVK_VARY_BUF_GENERAL] = vs_layout->generic_size_B;

   /* A geometry shader stands between the two: it may read any generic slot the vertex shader
    * writes, so all of them are kept, and the fragment shader is linked against the emulation's
    * own output buffer below instead. */
   if (gs) {
      for (uint32_t i = 0; i < vs_layout->count; i++) {
         const struct pan_varying_slot *vs_slot = pan_varying_layout_slot_at(vs_layout, i);
         if (!vs_slot || vs_slot->location < VARYING_SLOT_VAR0)
            continue;
         buf_offsets[vs_slot->location] = vs_slot->offset;
         buf_sizes[vs_slot->location] = nir_alu_type_get_type_size(vs_slot->alu_type);
      }
   }

   /* When no fragment shader is present we can just ignore all
    * generic varyings writes.
    */
   const uint32_t fs_var_count = !gs && fs ? fs->info.varyings.formats.count : 0;
   for (uint32_t i = 0; i < fs_var_count; i++) {
      const struct pan_varying_slot *fs_var =
         pan_varying_layout_slot_at(&fs->info.varyings.formats, i);
      if (!fs_var)
         continue;

      const gl_varying_slot pos = fs_var->location;
      /* Skip special varyings. */
      if (!varying_is_generic(pos))
         continue;

      /* Special buffers are handled explicitly before this loop, everything
       * else should be laid out in the general varying buffer.
       */
      assert(varying_buf_id(pos) == PANVK_VARY_BUF_GENERAL);

      const struct pan_varying_slot *vs_slot =
         pan_varying_layout_find_slot(vs_layout, fs_var->location);
      if (vs_slot) {
         buf_offsets[pos] = vs_slot->offset;
         buf_sizes[pos] = nir_alu_type_get_type_size(vs_slot->alu_type);
         vs_ncomps[pos] = vs_slot->ncomps;
      }
   }

   panvk_shader_link_cleanup(link);
   VkResult result = emit_varying_attrs(desc_pool, vs_layout, buf_sizes,
                                        buf_offsets, NULL, vs->gs.vs_clip_space,
                                        &link->vs.attribs);
   if (result != VK_SUCCESS)
      return result;

   /* The geometry shader's output layout: a vec4 of 32-bit components per location it writes
    * and the fragment shader reads, which is what the emulation stores (panvk_nir_lower_gs.c). */
   unsigned gs_sizes[VARYING_SLOT_MAX] = {0};
   unsigned gs_offsets[VARYING_SLOT_MAX] = {0};
   link->gs_out_stride = 0;
   for (unsigned i = 0; i < VARYING_SLOT_MAX; i++)
      link->gs_out_offsets[i] = PANVK_GS_SLOT_UNUSED;
   if (gs && fs) {
      for (uint32_t i = 0; i < fs->info.varyings.formats.count; i++) {
         const struct pan_varying_slot *fs_var =
            pan_varying_layout_slot_at(&fs->info.varyings.formats, i);
         if (!fs_var || !varying_is_generic(fs_var->location) ||
             !(gs->gs.outputs_written & BITFIELD64_BIT(fs_var->location)))
            continue;
         gs_offsets[fs_var->location] = link->gs_out_stride;
         gs_sizes[fs_var->location] = 32;
         link->gs_out_offsets[fs_var->location] = link->gs_out_stride;
         link->gs_out_stride += 16;
      }
   }

   if (fs) {
      pan_varying_layout_require_format(&fs->info.varyings.formats);
      result = emit_varying_attrs(desc_pool, &fs->info.varyings.formats,
                                  gs ? gs_sizes : buf_sizes, gs ? gs_offsets : buf_offsets,
                                  gs ? NULL : vs_ncomps, false, &link->fs.attribs);
      if (result != VK_SUCCESS)
         return result;
   }

   /* Hand the slot offsets to the draw path for the geometry shader emulation. With no fragment
    * shader (rasterizer discard) nothing reads a generic slot, and the table must say so: left
    * stale, the emulation stored its outputs through a zero-sized buffer at address 0 and the
    * MMU fault took the whole job chain down, transform feedback included. */
   for (unsigned i = 0; i < VARYING_SLOT_MAX; i++)
      link->buf_offsets[i] =
         buf_sizes[i] ? buf_offsets[i] : PANVK_GS_SLOT_UNUSED;

   memcpy(link->buf_strides, buf_strides, sizeof(link->buf_strides));
   return VK_SUCCESS;
}
#endif

static const struct vk_shader_ops panvk_shader_ops = {
   .destroy = panvk_shader_destroy,
   .serialize = panvk_shader_serialize,
   .get_executable_properties = panvk_shader_get_executable_properties,
   .get_executable_statistics = panvk_shader_get_executable_statistics,
   .get_executable_internal_representations =
      panvk_shader_get_executable_internal_representations,
};

static void
panvk_cmd_bind_shader(struct panvk_cmd_buffer *cmd, const mesa_shader_stage stage,
                      struct panvk_shader *shader)
{
   switch (stage) {
   case MESA_SHADER_COMPUTE:
      if (cmd->state.compute.shader != shader) {
         cmd->state.compute.shader = shader;
         compute_state_set_dirty(cmd, CS);
         compute_state_set_dirty(cmd, PUSH_UNIFORMS);
      }
      break;
   case MESA_SHADER_VERTEX:
      if (cmd->state.gfx.vs.shader != shader) {
         cmd->state.gfx.vs.shader = shader;
         gfx_state_set_dirty(cmd, VS);
         gfx_state_set_dirty(cmd, VS_PUSH_UNIFORMS);
      }
      break;
   case MESA_SHADER_FRAGMENT:
      if (cmd->state.gfx.fs.shader != shader) {
         cmd->state.gfx.fs.shader = shader;
         gfx_state_set_dirty(cmd, FS);
         gfx_state_set_dirty(cmd, FS_PUSH_UNIFORMS);
      }
      break;
#if PAN_ARCH < 10
   case MESA_SHADER_GEOMETRY:
      /* What the application bound; the draw path decides what actually runs
       * (panvk_select_gs: the polygon-mode shader stands in when there is none). */
      cmd->state.gfx.gs.app_shader = shader;
      if (cmd->state.gfx.gs.shader != shader) {
         cmd->state.gfx.gs.shader = shader;
         gfx_state_set_dirty(cmd, GS);
         gfx_state_set_dirty(cmd, GS_PUSH_UNIFORMS);
      }
      break;
   case MESA_SHADER_TESS_CTRL:
      cmd->state.gfx.tess.tcs = shader;
      break;
   case MESA_SHADER_TESS_EVAL:
      /* panvk_select_gs runs it through the geometry shader emulation. */
      cmd->state.gfx.tess.tes = shader;
      break;
#else
   case MESA_SHADER_TESS_CTRL:
   case MESA_SHADER_TESS_EVAL:
   case MESA_SHADER_GEOMETRY: {
      const struct panvk_shader **bound = stage == MESA_SHADER_TESS_CTRL ? &cmd->state.gfx.tess.tcs
                                          : stage == MESA_SHADER_TESS_EVAL ? &cmd->state.gfx.tess.tes
                                                                           : &cmd->state.gfx.gs.shader;
      if (*bound != shader) {
         *bound = shader;
         cmd->state.gfx.poly.last = cmd->state.gfx.gs.shader ? cmd->state.gfx.gs.shader
                                                             : cmd->state.gfx.tess.tes;
         /* What the tiler runs, and what it reads, changes with it. */
         gfx_state_set_dirty(cmd, GS);
         gfx_state_set_dirty(cmd, VS);
         gfx_state_set_dirty(cmd, FS);
         gfx_state_set_dirty(cmd, VS_PUSH_UNIFORMS);
      }
      break;
   }
#endif
   default:
      assert(!"Unsupported stage");
      break;
   }
}

static void
panvk_cmd_bind_shaders(struct vk_command_buffer *vk_cmd, uint32_t stage_count,
                       const mesa_shader_stage *stages,
                       struct vk_shader **const shaders)
{
   struct panvk_cmd_buffer *cmd =
      container_of(vk_cmd, struct panvk_cmd_buffer, vk);

   for (uint32_t i = 0; i < stage_count; i++) {
      struct panvk_shader *shader =
         container_of(shaders[i], struct panvk_shader, vk);

      panvk_cmd_bind_shader(cmd, stages[i], shader);
   }
}

const struct vk_device_shader_ops panvk_per_arch(device_shader_ops) = {
   .get_nir_options = panvk_get_nir_options,
   .get_spirv_options = panvk_get_spirv_options,
   .preprocess_nir = panvk_preprocess_nir,
   .hash_state = panvk_hash_state,
   .compile = panvk_compile_shaders,
   .deserialize = panvk_deserialize_shader,
   .cmd_set_dynamic_graphics_state = vk_cmd_set_dynamic_graphics_state,
   .cmd_bind_shaders = panvk_cmd_bind_shaders,
};

static void
panvk_internal_shader_destroy(struct vk_device *vk_dev,
                              struct vk_shader *vk_shader,
                              const VkAllocationCallbacks *pAllocator)
{
   struct panvk_device *dev = to_panvk_device(vk_dev);
   struct panvk_internal_shader *shader =
      container_of(vk_shader, struct panvk_internal_shader, vk);

   panvk_pool_free_mem(&shader->code_mem);

#if PAN_ARCH < 9
   panvk_pool_free_mem(&shader->rsd);
#else
   panvk_pool_free_mem(&shader->spd);
#endif

   vk_shader_free(&dev->vk, pAllocator, &shader->vk);
}

static const struct vk_shader_ops panvk_internal_shader_ops = {
   .destroy = panvk_internal_shader_destroy,
};

VkResult
panvk_per_arch(create_internal_shader)(
   struct panvk_device *dev, nir_shader *nir,
   struct pan_compile_inputs *compiler_inputs,
   struct panvk_internal_shader **shader_out)
{
   struct panvk_internal_shader *shader =
      vk_shader_zalloc(&dev->vk, &panvk_internal_shader_ops, nir->info.stage,
                       NULL, sizeof(*shader));
   if (shader == NULL)
      return panvk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);

   VkResult result;
   struct util_dynarray binary;

   panvk_per_arch(compiler_lock)();

   pan_postprocess_nir(nir, compiler_inputs, &shader->info);

   util_dynarray_init(&binary, nir);
   const bool g2_global = g2_nir_uses_global(nir);
   const bool g2_wbuf = g2_nir_writes_buffers(nir);
   pan_shader_compile(nir, compiler_inputs, &binary, &shader->info);
   shader->info.reads_images = g2_nir_reads_images(nir);
   shader->info.uses_global = g2_global;
   shader->info.writes_buffers = g2_wbuf;

   panvk_per_arch(compiler_unlock)();

   unsigned bin_size = util_dynarray_num_elements(&binary, uint8_t);
   if (bin_size) {
      shader->code_mem = panvk_pool_upload_aligned(&dev->mempools.exec,
                                                   binary.data, bin_size, 128);
      if (!panvk_priv_mem_check_alloc(shader->code_mem)) {
         result = panvk_error(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY);
         goto err_free_shader;
      }
   }

   *shader_out = shader;
   return VK_SUCCESS;

err_free_shader:
   vk_shader_free(&dev->vk, NULL, &shader->vk);
   return result;
}

VkResult panvk_per_arch(create_shader)(
   struct panvk_device *dev, nir_shader *nir, struct panvk_shader **shader_out)
{
   const struct vk_pipeline_robustness_state rs = {
      .images = VK_PIPELINE_ROBUSTNESS_IMAGE_BEHAVIOR_DISABLED_EXT,
      .storage_buffers = VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_DISABLED_EXT,
      .uniform_buffers = VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_DISABLED_EXT,
      .vertex_inputs = VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_DISABLED_EXT,
   };

   struct vk_shader_compile_info info = {
      .stage = nir->info.stage,
      .nir = nir,
      .robustness = &rs,
   };

   panvk_preprocess_nir(dev->vk.physical, nir, &rs);

   struct vk_shader *vk_shader;
   VkResult result = panvk_compile_shader(dev, &info, NULL, NULL, -1, -1, false, NULL, false, NULL,
                                          &vk_shader);
   if (result != VK_SUCCESS)
      return result;

   *shader_out = container_of(vk_shader, struct panvk_shader, vk);

   return VK_SUCCESS;
}

#if PAN_ARCH < 9
/*
 * VK_POLYGON_MODE_LINE and _POINT. The tiler only fills triangles, so a triangle draw in either
 * mode goes through the geometry shader emulation with this internal shader bound: it emits the
 * triangle's outline as a line strip (0, 1, 2, 0), or its three vertices as points.
 *
 * It is ONE shader for every vertex shader: it copies gl_Position and all 32 generic locations,
 * and the emulation already skips a location the vertex shader does not write (it reads as zero)
 * and one the fragment shader does not read (no home in the output buffer). Input assembly --
 * strips, fans, restart, indexed, instanced, indirect -- is the emulation's.
 *
 * Culling happens before the polygon mode applies, and the tiler only sees lines and points, so
 * the shader culls faces itself: the facing is the sign of the triangle's area in framebuffer
 * coordinates, from the clip-space positions and the viewport scale (a negative height flips it).
 */
static nir_shader *
build_polygon_mode_gs(bool points)
{
   const nir_shader_compiler_options *opts =
      pan_get_nir_shader_compiler_options(PAN_ARCH, MESA_SHADER_GEOMETRY, false);
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_GEOMETRY, opts,
                                                  "panvk_polygon_mode_%s",
                                                  points ? "point" : "line");
   nir_shader *nir = b.shader;

   nir->info.gs.input_primitive = MESA_PRIM_TRIANGLES;
   nir->info.gs.output_primitive = points ? MESA_PRIM_POINTS : MESA_PRIM_LINE_STRIP;
   nir->info.gs.vertices_in = 3;
   nir->info.gs.vertices_out = points ? 3 : 4;
   nir->info.gs.invocations = 1;
   nir->info.gs.active_stream_mask = 1;

   const struct glsl_type *in_type = glsl_array_type(glsl_vec4_type(), 3, 0);
   nir_variable *in[33], *out[33];
   for (unsigned i = 0; i < 33; i++) {
      const gl_varying_slot loc = i ? VARYING_SLOT_VAR0 + i - 1 : VARYING_SLOT_POS;
      in[i] = nir_variable_create(nir, nir_var_shader_in, in_type, NULL);
      in[i]->data.location = loc;
      out[i] = nir_variable_create(nir, nir_var_shader_out, glsl_vec4_type(), NULL);
      out[i]->data.location = loc;
   }

   /* The emulation's push block: cull flags and the viewport scale. */
   const unsigned push = SYSVALS_PUSH_CONST_BASE + offsetof(struct panvk_compute_sysvals, gs);
   nir_def *cull = nir_load_push_constant(
      &b, 1, 32, nir_imm_int(&b, 0),
      .base = push + offsetof(struct panvk_gs_push, polygon_cull), .range = 4);
   nir_def *scale_x = nir_load_push_constant(
      &b, 1, 32, nir_imm_int(&b, 0),
      .base = push + offsetof(struct panvk_gs_push, viewport_scale), .range = 4);
   nir_def *scale_y = nir_load_push_constant(
      &b, 1, 32, nir_imm_int(&b, 0),
      .base = push + offsetof(struct panvk_gs_push, viewport_scale) + 4, .range = 4);

   nir_def *sx[3], *sy[3];
   for (unsigned k = 0; k < 3; k++) {
      nir_def *p = nir_load_array_var_imm(&b, in[0], k);
      nir_def *rw = nir_frcp(&b, nir_channel(&b, p, 3));
      sx[k] = nir_fmul(&b, nir_fmul(&b, nir_channel(&b, p, 0), rw), scale_x);
      sy[k] = nir_fmul(&b, nir_fmul(&b, nir_channel(&b, p, 1), rw), scale_y);
   }
   /* Twice the shoelace sum; Vulkan's area is minus half of it (framebuffer y points down). */
   nir_def *sum = nir_imm_float(&b, 0.0);
   for (unsigned k = 0; k < 3; k++) {
      const unsigned n = (k + 1) % 3;
      sum = nir_fadd(&b, sum, nir_fsub(&b, nir_fmul(&b, sx[k], sy[n]),
                                       nir_fmul(&b, sx[n], sy[k])));
   }
   nir_def *ccw = nir_ine_imm(&b, nir_iand_imm(&b, cull, PANVK_GS_FRONT_CCW), 0);
   nir_def *front = nir_bcsel(&b, ccw, nir_flt_imm(&b, sum, 0.0), nir_fgt_imm(&b, sum, 0.0));
   nir_def *culled = nir_bcsel(&b, front,
                               nir_ine_imm(&b, nir_iand_imm(&b, cull, PANVK_GS_CULL_FRONT), 0),
                               nir_ine_imm(&b, nir_iand_imm(&b, cull, PANVK_GS_CULL_BACK), 0));

   nir_push_if(&b, nir_inot(&b, culled));
   {
      static const unsigned line_order[4] = {0, 1, 2, 0};
      const unsigned count = points ? 3 : 4;
      for (unsigned v = 0; v < count; v++) {
         const unsigned k = points ? v : line_order[v];
         for (unsigned i = 0; i < 33; i++)
            nir_store_var(&b, out[i], nir_load_array_var_imm(&b, in[i], k), 0xf);
         nir_emit_vertex(&b, 0);
         if (points)
            nir_end_primitive(&b, 0);
      }
      if (!points)
         nir_end_primitive(&b, 0);
   }
   nir_pop_if(&b, NULL);

   return nir;
}

struct panvk_shader *
panvk_per_arch(polygon_mode_gs)(struct panvk_device *dev, bool points)
{
   simple_mtx_lock(&dev->polygon_gs.lock);
   if (!dev->polygon_gs.shader[points]) {
      struct panvk_shader *shader;
      if (panvk_per_arch(create_shader)(dev, build_polygon_mode_gs(points), &shader) ==
          VK_SUCCESS)
         dev->polygon_gs.shader[points] = &shader->vk;
   }
   simple_mtx_unlock(&dev->polygon_gs.lock);

   return dev->polygon_gs.shader[points]
             ? container_of(dev->polygon_gs.shader[points], struct panvk_shader, vk)
             : NULL;
}
#endif
