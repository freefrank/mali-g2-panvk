/*
 * Copyright © 2026 Collabora Ltd.
 * SPDX-License-Identifier: MIT
 */

/* Draws with a geometry shader or tessellation, included by panvk_vX_cmd_draw.c. The stages are
 * those panvk_compile_gs() and its neighbours make with src/poly:
 *
 *  compute subqueue:  [unroll primitive restart] [set up an indirect draw] vertex shader,
 *                     [tess control shader, tessellator: count, allocate the indices, write them,
 *                      with a geometry shader: set up what comes next, tess eval shader]
 *                     [geometry shader, when it writes memory or its own index buffer]
 *                     [transform feedback: count the primitives, find out how many fit, the last
 *                      stage once more to write them]
 *  vertex/tiler one:  waits for that, then draws with the last stage's variant for it.
 *
 * Everything the stages hand to each other is allocated for the one draw: by the CPU when it knows
 * the sizes, otherwise from the device's poly heap by the GPU. */

#ifndef PANVK_POLY_DRAW_H
#define PANVK_POLY_DRAW_H

#if PAN_ARCH >= 10

#include "libpan_poly.h"

/* What one draw may store of its vertex shader's outputs, or as indices. */
#define PANVK_POLY_MAX_DRAW_BYTES (1ull << 30)
/* Draws one indirect call is taken apart into. */
#define PANVK_POLY_MAX_MULTI_DRAW 4096

static void
poly_skipped(const char *why)
{
   static uint32_t seen;

   if (!p_atomic_xchg(&seen, 1))
      mesa_logw("panvk: draw with a geometry or tessellation shader left out: %s", why);
}

/* The commands of an indirect draw the GPU has to look at first. */
static bool
poly_unroll_restart_draw(struct panvk_cmd_buffer *cmdbuf, struct panvk_draw_info *draw)
{
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   const struct vk_dynamic_graphics_state *dyns = &cmdbuf->vk.dynamic_graphics_state;

   if (!draw->indirect.buffer_dev_addr) {
      const VkDrawIndexedIndirectCommand cmd = {
         .indexCount = draw->vertex.count,
         .instanceCount = draw->instance.count,
         .firstIndex = draw->index.offset,
         .vertexOffset = draw->vertex.base,
         .firstInstance = draw->instance.base,
      };

      draw->indirect.buffer_dev_addr =
         panvk_cmd_upload_dev_mem(cmdbuf, desc, &cmd, sizeof(cmd), 4).gpu;
   }

   struct pan_ptr out =
      panvk_cmd_alloc_dev_mem(cmdbuf, desc, sizeof(VkDrawIndexedIndirectCommand), 4);
   if (!draw->indirect.buffer_dev_addr || !out.gpu)
      return false;

   const struct panlib_unroll_restart_args args = {
      .out_draw = out.gpu,
      .heap = panvk_priv_mem_dev_addr(dev->poly_heap.state),
      .in_draw = draw->indirect.buffer_dev_addr,
      .index_buffer = draw->index.buffer_dev_addr,
      .index_buffer_range_el = draw->index.buffer_size / draw->index.index_size,
      .index_size_log2 = util_logbase2(draw->index.index_size),
      .restart_index = u_uintN_max(draw->index.index_size * 8),
      /* Fans start at the shared vertex, as they do without restarts (provoking_vertex). */
      .flatshade_first =
         dyns->rs.provoking_vertex == VK_PROVOKING_VERTEX_MODE_FIRST_VERTEX_EXT &&
         draw->prim != MESA_PRIM_TRIANGLE_FAN,
   };
   struct panvk_precomp_ctx ctx = panvk_per_arch(precomp_cs)(cmdbuf);
   panlib_unroll_restart_struct(&ctx, panlib_1d(1), PANLIB_BARRIER_CSF_WAIT, args,
                                poly_compact_prim(draw->prim));

   *draw = (struct panvk_draw_info){
      .index.index_size = draw->index.index_size,
      .index.buffer_dev_addr = dev->poly_heap.buffer->addr.dev,
      .index.buffer_size = PANVK_POLY_HEAP_SIZE,
      .indirect.buffer_dev_addr = out.gpu,
      .indirect.draw_count = 1,
      .prim = u_decomposed_prim(draw->prim),
   };
   return true;
}

static void
poly_init_vertex_params(struct poly_vertex_params *vp, const struct panvk_draw_info *draw,
                        const struct panvk_shader_variant *vs)
{
   /* panvk_poly_make_compute() */
   const uint32_t wg_size[3] = {1, 1, 1};

   poly_vertex_params_init(vp, vs->info.outputs_written, wg_size);
   if (draw->index.index_size) {
      const uint32_t range_el = draw->index.buffer_size / draw->index.index_size;

      vp->index_size_B = draw->index.index_size;
      vp->index_buffer = poly_index_buffer(draw->index.buffer_dev_addr, range_el,
                                           draw->index.offset, draw->index.index_size,
                                           PAN_SHADER_OOB_ADDRESS);
      vp->index_buffer_range_el = poly_index_buffer_range_el(range_el, draw->index.offset);
   }
}

/* Transform feedback of the draw whose geometry parameters are there, by the variant of its last
 * stage that does nothing else. Primitives that have to be counted have been. */
static void
poly_launch_xfb(struct panvk_cmd_buffer *cmdbuf, const struct panvk_shader *shader,
                const struct panvk_shader_desc_state *desc, uint64_t push_uniforms,
                uint32_t vertices_per_prim, bool per_vertex)
{
   const struct panvk_shader_variant *variant = panvk_shader_xfb_variant(shader);
   const struct poly_xfb_key *key = &shader->xfb;
   const uint64_t gp = cmdbuf->state.gfx.poly.gp_addr;
   struct panlib_xfb_draw d = {
      .gp = gp,
      .offsets = cmdbuf->state.gfx.xfb.offsets,
      .buffers_written = key->buffers_written,
      .vertices_per_prim = vertices_per_prim,
      .per_vertex = per_vertex,
   };

   for (uint32_t i = 0; i < 4; i++) {
      d.buffer[i] = cmdbuf->state.gfx.xfb.addr[i];
      d.size[i] = cmdbuf->state.gfx.xfb.size[i];
      d.query[i] = cmdbuf->state.gfx.xfb.query[i];
      d.stride[i] = key->stride[i];
      d.output_end[i] = key->output_end[i];
      d.buffer_to_stream[i] = key->buffer_to_stream[i];
      d.count_index[i] = key->count_index[i];
      d.static_count[i] = key->static_count[i];
      d.count_words += key->count_index[i] >= 0;
   }

   const uint64_t d_addr = panvk_cmd_upload_dev_mem(cmdbuf, desc, &d, sizeof(d), 8).gpu;
   if (!d_addr)
      return;

   struct panvk_precomp_ctx ctx = panvk_per_arch(precomp_cs)(cmdbuf);
   panlib_xfb_setup(&ctx, panlib_1d(1), PANLIB_BARRIER_CSF_WAIT, d_addr);

   const struct panvk_dispatch_info info = {
      .barrier = PANVK_CSF_BARRIER_NONE,
      .indirect.buffer_dev_addr = gp + offsetof(struct poly_geometry_params, grid[3]),
   };
   cmdbuf->state.tls.info.tls.size =
      MAX2(cmdbuf->state.tls.info.tls.size, variant->info.tls_size);
   launch_gfx_cs(cmdbuf, variant, desc, push_uniforms, &info);
}

/* The vertex shader's push uniforms. params: the application's indirect command, whose first
 * vertex and instance only the command stream can put there. */
static uint64_t
poly_vs_push_uniforms(struct panvk_cmd_buffer *cmdbuf, const struct panvk_shader_variant *vs,
                      uint64_t params, bool indexed)
{
   const bool vertex = shader_uses_sysval(vs, graphics, vs.first_vertex);
   const bool instance = shader_uses_sysval(vs, graphics, vs.base_instance);
   struct pan_ptr fau;

   if (panvk_per_arch(cmd_prepare_gfx_push_uniforms)(cmdbuf, vs, &fau, 1) != VK_SUCCESS)
      return 0;
   if (!params || !(vertex || instance))
      return fau.gpu;

   struct cs_builder *b = panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_COMPUTE);
   struct cs_index addr = cs_scratch_reg64(b, 0);
   struct cs_index base = cs_scratch_reg_tuple(b, 2, 2);

   cs_move64_to(b, addr, params);
   cs_load_to(b, base, addr, BITFIELD_MASK(2),
              indexed ? offsetof(VkDrawIndexedIndirectCommand, vertexOffset)
                      : offsetof(VkDrawIndirectCommand, firstVertex));
   cs_move64_to(b, addr, fau.gpu);
   if (vertex)
      cs_store32(b, cs_scratch_reg32(b, 2), addr,
                 shader_remapped_sysval_offset(vs, sysval_offset(graphics, vs.first_vertex)));
   if (instance)
      cs_store32(b, cs_scratch_reg32(b, 3), addr,
                 shader_remapped_sysval_offset(vs, sysval_offset(graphics, vs.base_instance)));
   cs_flush_stores(b);
   return fau.gpu;
}

/* Transform feedback of a vertex shader or a tess eval shader: it runs for every vertex of every
 * primitive of in. app: the draw as the application gave it. */
static void
poly_capture_vertices(struct panvk_cmd_buffer *cmdbuf, const struct panvk_shader *shader,
                      const struct panvk_shader_desc_state *desc,
                      const struct panvk_draw_info *app, const struct panvk_draw_info *in,
                      uint64_t params, const struct panvk_shader_variant *fs)
{
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   const struct panvk_shader_variant *variant = panvk_shader_xfb_variant(shader);
   struct poly_vertex_params *vp = &cmdbuf->state.gfx.poly.vp;
   struct poly_geometry_params *gp = &cmdbuf->state.gfx.poly.gp;
   const enum mesa_prim reduced = u_reduced_prim(in->prim);
   const uint32_t vertices_per_prim =
      reduced == MESA_PRIM_POINTS ? 1 : reduced == MESA_PRIM_LINES ? 2 : 3;
   /* panvk_poly_make_compute() */
   const uint32_t wg_size[3] = {1, 1, 1};

   poly_init_vertex_params(vp, in, variant);
   poly_geometry_params_init(gp, in->prim, wg_size);
   if (!in->indirect.buffer_dev_addr) {
      poly_vertex_params_set_draw(vp, in->vertex.count, in->instance.count);
      poly_geometry_params_set_draw(gp, in->prim, POLY_GS_SHAPE_STATIC_PER_PRIM, 0,
                                    in->vertex.count, in->instance.count);
   }

   cmdbuf->state.gfx.poly.vp_addr =
      panvk_cmd_upload_dev_mem(cmdbuf, desc, vp, sizeof(*vp), 8).gpu;
   cmdbuf->state.gfx.poly.gp_addr =
      panvk_cmd_upload_dev_mem(cmdbuf, desc, gp, sizeof(*gp), 8).gpu;
   if (!cmdbuf->state.gfx.poly.vp_addr || !cmdbuf->state.gfx.poly.gp_addr)
      return;
   panvk_per_arch(cmd_prepare_draw_sysvals)(cmdbuf, app, fs);

   if (in->indirect.buffer_dev_addr) {
      const struct panlib_gs_setup_indirect_args args = {
         .vp = cmdbuf->state.gfx.poly.vp_addr,
         .gp = cmdbuf->state.gfx.poly.gp_addr,
         .heap = panvk_priv_mem_dev_addr(dev->poly_heap.state),
         .index_buffer = in->index.index_size ? in->index.buffer_dev_addr : 0,
         .index_size_B = in->index.index_size,
         .index_buffer_range_el =
            in->index.index_size ? in->index.buffer_size / in->index.index_size : 0,
         .draw = in->indirect.buffer_dev_addr,
         .prim = in->prim,
         .shape = POLY_GS_SHAPE_STATIC_PER_PRIM,
      };
      struct panvk_precomp_ctx ctx = panvk_per_arch(precomp_cs)(cmdbuf);
      panlib_gs_setup_indirect_struct(&ctx, panlib_1d(1), PANLIB_BARRIER_CSF_WAIT, args);
   }

   poly_launch_xfb(cmdbuf, shader, desc,
                   poly_vs_push_uniforms(cmdbuf, variant, params, app->index.index_size != 0),
                   vertices_per_prim, true);
}

/* The parameters both compute stages and the rasterization variant read. vs: the stage before the
 * geometry shader. */
static bool
poly_prepare_params(struct panvk_cmd_buffer *cmdbuf, const struct panvk_draw_info *draw,
                    const struct panvk_shader_variant *vs, uint32_t count_words)
{
   const struct poly_gs_info *gsi = &cmdbuf->state.gfx.gs.shader->gs_info;
   struct poly_vertex_params *vp = &cmdbuf->state.gfx.poly.vp;
   struct poly_geometry_params *gp = &cmdbuf->state.gfx.poly.gp;
   const bool indirect = draw->indirect.buffer_dev_addr != 0;
   const bool dynamic = gsi->shape == POLY_GS_SHAPE_DYNAMIC_INDEXED;
   /* panvk_poly_make_compute() */
   const uint32_t wg_size[3] = {1, 1, 1};

   poly_init_vertex_params(vp, draw, vs);
   poly_geometry_params_init(gp, draw->prim, wg_size);
   gp->count_buffer_stride = count_words * 4;

   if (!indirect) {
      const uint64_t vertices = (uint64_t)draw->vertex.count * draw->instance.count;
      const uint64_t vb_size = vertices * poly_tcs_in_size(1, vs->info.outputs_written);
      const uint64_t prims =
         (uint64_t)draw->instance.count *
         u_decomposed_prims_for_vertices(draw->prim, draw->vertex.count);
      const uint64_t indices = dynamic ? gsi->max_indices * prims : 0;
      const uint64_t count_size = prims * gp->count_buffer_stride;

      if (vb_size > PANVK_POLY_MAX_DRAW_BYTES || indices * 4 > PANVK_POLY_MAX_DRAW_BYTES ||
          count_size > PANVK_POLY_MAX_DRAW_BYTES) {
         poly_skipped("too many vertices");
         return false;
      }

      poly_vertex_params_set_draw(vp, draw->vertex.count, draw->instance.count);
      poly_geometry_params_set_draw(gp, draw->prim, gsi->shape, gsi->max_indices,
                                    draw->vertex.count, draw->instance.count);

      /* A geometry shader may read outputs nobody writes: those come out of the null sink. */
      vp->output_buffer = vb_size ? panvk_cmd_alloc_dev_mem(cmdbuf, tls, vb_size, 64).gpu
                                  : PAN_SHADER_OOB_ADDRESS;
      if (!vp->output_buffer)
         return false;
      if (count_size) {
         gp->count_buffer = panvk_cmd_alloc_dev_mem(cmdbuf, tls, count_size, 64).gpu;
         if (!gp->count_buffer)
            return false;
      }
      if (dynamic) {
         gp->output_index_buffer = panvk_cmd_alloc_dev_mem(cmdbuf, tls, indices * 4, 64).gpu;
         if (!gp->output_index_buffer)
            return false;
      }
   }

   if (gsi->shape == POLY_GS_SHAPE_STATIC_INDEXED) {
      gp->output_index_buffer =
         panvk_cmd_upload_dev_mem(cmdbuf, desc, gsi->topology,
                                  gsi->max_indices * poly_gs_index_size(gsi->shape), 4).gpu;
      if (!gp->output_index_buffer)
         return false;
   }

   cmdbuf->state.gfx.poly.vp_addr =
      panvk_cmd_upload_dev_mem(cmdbuf, desc, vp, sizeof(*vp), 8).gpu;
   cmdbuf->state.gfx.poly.gp_addr =
      panvk_cmd_upload_dev_mem(cmdbuf, desc, gp, sizeof(*gp), 8).gpu;
   return cmdbuf->state.gfx.poly.vp_addr && cmdbuf->state.gfx.poly.gp_addr;
}

/* What the tessellator makes of a patch. Both stages were given what the pipeline says. */
static enum mesa_prim
poly_tess_prim(const struct panvk_shader_variant *tes)
{
   return tes->gs.tess_point_mode                       ? MESA_PRIM_POINTS
          : tes->gs.tess_prim == TESS_PRIMITIVE_ISOLINES ? MESA_PRIM_LINES
                                                         : MESA_PRIM_TRIANGLES;
}

/* Whether its triangles, which are all clockwise, have to be turned around. */
static bool
poly_tess_ccw(const struct panvk_cmd_buffer *cmdbuf, const struct panvk_shader_variant *tes)
{
   return poly_tess_prim(tes) == MESA_PRIM_TRIANGLES &&
          tes->gs.tess_ccw != (cmdbuf->vk.dynamic_graphics_state.ts.domain_origin ==
                               VK_TESSELLATION_DOMAIN_ORIGIN_LOWER_LEFT);
}

static void
poly_launch_tessellator(struct panvk_cmd_buffer *cmdbuf, enum tess_primitive_mode prim,
                        enum poly_tess_mode mode, uint32_t nr_patches, uint64_t grid_addr)
{
   struct panvk_precomp_ctx ctx = panvk_per_arch(precomp_cs)(cmdbuf);
   struct panlib_precomp_grid grid = panlib_1d(nr_patches);
   const uint64_t p = cmdbuf->state.gfx.poly.tp_addr;

   if (grid_addr) {
      struct cs_builder *b = panvk_get_cs_builder(cmdbuf, PANVK_SUBQUEUE_COMPUTE);

      cs_update_compute_ctx(b) {
         cs_move64_to(b, cs_scratch_reg64(b, 0), grid_addr);
         cs_load_to(b, cs_sr_reg_tuple(b, COMPUTE, JOB_SIZE_X, 3), cs_scratch_reg64(b, 0),
                    BITFIELD_MASK(3), 0);
         cs_flush_loads(b);
      }
      grid = panlib_dynamic_csf();
   }

   switch (prim) {
   case TESS_PRIMITIVE_ISOLINES:
      panlib_tess_isoline(&ctx, grid, PANLIB_BARRIER_CSF_WAIT, p, mode);
      break;
   case TESS_PRIMITIVE_QUADS:
      panlib_tess_quad(&ctx, grid, PANLIB_BARRIER_CSF_WAIT, p, mode);
      break;
   default:
      panlib_tess_tri(&ctx, grid, PANLIB_BARRIER_CSF_WAIT, p, mode);
      break;
   }
}

/* Everything up to the tess eval shader. app: the draw as the application gave it, *in: without
 * its count buffer, turned into the draw that comes out of the tessellator. */
static bool
poly_run_tess(struct panvk_cmd_buffer *cmdbuf, const struct panvk_draw_info *app,
              struct panvk_draw_info *in, const struct panvk_shader_variant *fs)
{
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   const struct panvk_shader_variant *vs = panvk_shader_sw_variant(cmdbuf->state.gfx.vs.shader);
   const struct panvk_shader_variant *tcs = panvk_shader_only_variant(cmdbuf->state.gfx.tess.tcs);
   const struct panvk_shader_variant *tes = &cmdbuf->state.gfx.tess.tes->variants[0];
   const uint32_t pcp = MAX2(cmdbuf->vk.dynamic_graphics_state.ts.patch_control_points, 1);
   const uint64_t params = in->indirect.buffer_dev_addr;
   struct poly_vertex_params *vp = &cmdbuf->state.gfx.poly.vp;
   struct poly_tess_params p = {
      .heap = panvk_priv_mem_dev_addr(dev->poly_heap.state),
      .patch_coord_buffer = dev->poly_heap.buffer->addr.dev,
      .tcs_per_vertex_outputs = tcs->gs.tcs_per_vertex_outputs,
      .input_patch_size = pcp,
      .output_patch_size = tcs->gs.tcs_vertices_out,
      .tcs_patch_constants = tcs->gs.tcs_nr_patch_outputs,
      .tcs_stride_el = tcs->gs.tcs_output_stride / 4,
      .partitioning = tes->gs.tess_spacing == TESS_SPACING_FRACTIONAL_ODD
                         ? POLY_TESS_PARTITIONING_FRACTIONAL_ODD
                      : tes->gs.tess_spacing == TESS_SPACING_FRACTIONAL_EVEN
                         ? POLY_TESS_PARTITIONING_FRACTIONAL_EVEN
                         : POLY_TESS_PARTITIONING_INTEGER,
      .points_mode = tes->gs.tess_point_mode,
      .isolines = tes->gs.tess_prim == TESS_PRIMITIVE_ISOLINES,
      /* For the variant that a geometry shader follows. The tiler is told instead. */
      .ccw = poly_tess_ccw(cmdbuf, tes),
   };

   poly_init_vertex_params(vp, in, vs);
   if (!params) {
      const uint32_t ppi = in->vertex.count / pcp;
      const uint64_t patches = (uint64_t)ppi * in->instance.count;
      const uint64_t vb_size = patches * pcp * poly_tcs_in_size(1, vs->info.outputs_written);
      const uint64_t tcs_size = patches * tcs->gs.tcs_output_stride;

      if (patches > PANLIB_TESS_MAX_PATCHES || vb_size > PANVK_POLY_MAX_DRAW_BYTES ||
          tcs_size > PANVK_POLY_MAX_DRAW_BYTES) {
         poly_skipped("too many patches");
         return false;
      }

      /* Vertices that make no whole patch are left out: a patch is found by its number. */
      poly_vertex_params_set_draw(vp, ppi * pcp, in->instance.count);
      p.patches_per_instance = ppi;
      p.nr_patches = patches;
      vp->output_buffer = vb_size ? panvk_cmd_alloc_dev_mem(cmdbuf, tls, vb_size, 64).gpu
                                  : PAN_SHADER_OOB_ADDRESS;
      p.tcs_buffer = panvk_cmd_alloc_dev_mem(cmdbuf, tls, tcs_size, 64).gpu;
      p.coord_allocs = panvk_cmd_alloc_dev_mem(cmdbuf, tls, patches * 4, 64).gpu;
      p.counts = panvk_cmd_alloc_dev_mem(cmdbuf, tls, patches * 4, 64).gpu;
      if (!vp->output_buffer || !p.tcs_buffer || !p.coord_allocs || !p.counts)
         return false;
   }

   const struct panlib_tess_draw zero = {0};
   const uint64_t out = panvk_cmd_upload_dev_mem(cmdbuf, desc, &zero, sizeof(zero), 8).gpu;

   cmdbuf->state.gfx.poly.vp_addr =
      panvk_cmd_upload_dev_mem(cmdbuf, desc, vp, sizeof(*vp), 8).gpu;
   cmdbuf->state.gfx.poly.gp_addr = 0;
   cmdbuf->state.gfx.poly.tp_addr = panvk_cmd_upload_dev_mem(cmdbuf, desc, &p, sizeof(p), 8).gpu;
   if (!out || !cmdbuf->state.gfx.poly.vp_addr || !cmdbuf->state.gfx.poly.tp_addr)
      return false;
   panvk_per_arch(cmd_prepare_draw_sysvals)(cmdbuf, app, fs);

   struct panvk_precomp_ctx ctx = panvk_per_arch(precomp_cs)(cmdbuf);
   if (params) {
      const struct panlib_tess_setup_args args = {
         .vp = cmdbuf->state.gfx.poly.vp_addr,
         .p = cmdbuf->state.gfx.poly.tp_addr,
         .out = out,
         .cmd = params,
         .index_buffer = in->index.index_size ? in->index.buffer_dev_addr : 0,
         .index_size_B = in->index.index_size,
         .index_buffer_range_el =
            in->index.index_size ? in->index.buffer_size / in->index.index_size : 0,
      };
      panlib_tess_setup_struct(&ctx, panlib_1d(1), PANLIB_BARRIER_CSF_WAIT, args);
   }

   struct panvk_dispatch_info info = {.barrier = PANVK_CSF_BARRIER_WAIT};
   if (params)
      info.indirect.buffer_dev_addr =
         cmdbuf->state.gfx.poly.vp_addr + offsetof(struct poly_vertex_params, grid);
   else
      info.direct.wg_count.x = vp->grid[0], info.direct.wg_count.y = vp->grid[1],
      info.direct.wg_count.z = 1;
   launch_gfx_cs(cmdbuf, vs, &cmdbuf->state.gfx.vs.desc,
                 poly_vs_push_uniforms(cmdbuf, vs, params, app->index.index_size != 0), &info);

   info = (struct panvk_dispatch_info){.barrier = PANVK_CSF_BARRIER_WAIT};
   if (params)
      info.indirect.buffer_dev_addr = out + offsetof(struct panlib_tess_draw, tcs_grid);
   else
      info.direct.wg_count.x = p.patches_per_instance, info.direct.wg_count.y = in->instance.count,
      info.direct.wg_count.z = 1;
   launch_gfx_cs(cmdbuf, tcs, &cmdbuf->state.gfx.tess.tcs_desc, 0, &info);

   const uint64_t grid = params ? out + offsetof(struct panlib_tess_draw, tess_grid) : 0;
   poly_launch_tessellator(cmdbuf, tes->gs.tess_prim, POLY_TESS_MODE_COUNT, p.nr_patches, grid);
   panlib_tess_alloc_indices(&ctx, panlib_1d(1), PANLIB_BARRIER_CSF_WAIT,
                             cmdbuf->state.gfx.poly.tp_addr, out);
   poly_launch_tessellator(cmdbuf, tes->gs.tess_prim, POLY_TESS_MODE_WITH_COUNTS, p.nr_patches,
                           grid);

   *in = (struct panvk_draw_info){
      .prim = poly_tess_prim(tes),
      .index.index_size = 4,
      .index.buffer_dev_addr = dev->poly_heap.buffer->addr.dev,
      .index.buffer_size = PANVK_POLY_HEAP_SIZE,
      .indirect.buffer_dev_addr = out + offsetof(struct panlib_tess_draw, draw),
      .indirect.draw_count = 1,
   };
   return true;
}

/* What the tiler does next reads what was recorded on the compute subqueue so far. */
static void
poly_compute_to_tiler(struct panvk_cmd_buffer *cmdbuf)
{
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   const struct panvk_cs_deps deps = {
      .src[PANVK_SUBQUEUE_COMPUTE].wait_sb_mask = dev->csf.sb.all_iters_mask,
      .dst[PANVK_SUBQUEUE_VERTEX_TILER].wait_subqueue_mask = BITFIELD_BIT(PANVK_SUBQUEUE_COMPUTE),
   };

   panvk_per_arch(emit_barrier)(cmdbuf, deps);
#if PAN_ARCH == 15
   panvk_per_arch(g2_poly_throttle)(cmdbuf);
#endif
   /* For the tiler, and none of it is what the last draw left there. */
   gfx_state_set_dirty(cmdbuf, VS_PUSH_UNIFORMS);
}

/* Records the compute half of a draw and turns *draw into the one for the tiler. False: there is
 * nothing to draw. Called once the descriptors are there. */
static bool
panvk_poly_run(struct panvk_cmd_buffer *cmdbuf, struct panvk_draw_info *draw,
               const struct panvk_shader_variant *fs)
{
   struct panvk_device *dev = to_panvk_device(cmdbuf->vk.base.device);
   const struct panvk_shader *gs = cmdbuf->state.gfx.gs.shader;
   const struct panvk_shader *tes = cmdbuf->state.gfx.tess.tes;
   /* What the geometry shader reads, and its descriptors */
   const struct panvk_shader_variant *vs = panvk_shader_sw_variant(cmdbuf->state.gfx.vs.shader);
   const struct panvk_shader_desc_state *vs_desc = &cmdbuf->state.gfx.vs.desc;
   const struct panvk_draw_info app = *draw;
   struct panvk_draw_info in = *draw;
   uint64_t params = in.indirect.buffer_dev_addr;

   /* primitiveTopologyPatchListRestart is not supported. */
   if (tes)
      in.index.restart_enable = false;
   /* Sizes only the GPU knows */
   const bool indirect = params || in.index.restart_enable || tes;

#if PAN_ARCH == 15
   panvk_per_arch(g2_flush_lazy_waits)(cmdbuf, PANVK_SUBQUEUE_COMPUTE);
   /* cmd_dispatch_shader() does it for the stages that read images. */
#endif
   /* The compute stages use the thread storage of the draw. */
   if (update_tls(cmdbuf) != VK_SUCCESS || prepare_blend(cmdbuf) != VK_SUCCESS)
      return false;

   if (indirect) {
      const VkResult result = panvk_per_arch(cmd_init_poly_heap)(cmdbuf);

      if (result != VK_SUCCESS) {
         vk_command_buffer_set_error(&cmdbuf->vk, result);
         return false;
      }
   }

   if (in.indirect.count_buffer_dev_addr) {
      struct pan_ptr out =
         panvk_cmd_alloc_dev_mem(cmdbuf, desc, sizeof(VkDrawIndexedIndirectCommand), 4);
      if (!out.gpu)
         return false;

      const struct panlib_gs_draw_if_counted_args args = {
         .out_draw = out.gpu,
         .in_draw = params,
         .draw_count = in.indirect.count_buffer_dev_addr,
         .draw_id = cmdbuf->state.gfx.poly.draw_id,
         .words = in.index.index_size ? 5 : 4,
      };
      struct panvk_precomp_ctx ctx = panvk_per_arch(precomp_cs)(cmdbuf);
      panlib_gs_draw_if_counted_struct(&ctx, panlib_1d(1), PANLIB_BARRIER_CSF_WAIT, args);
      in.indirect.buffer_dev_addr = params = out.gpu;
      in.indirect.count_buffer_dev_addr = 0;
   }

   /* The vertex shader reads its attributes on the compute subqueue. */
   if (params)
      patch_vs_attribs(cmdbuf, &in, PANVK_SUBQUEUE_COMPUTE);
   cmdbuf->state.gfx.poly.vs_patched = cmdbuf->state.gfx.vs.desc_repeat_count != 0;
   cmdbuf->state.gfx.vs.desc_repeat_count = 0;

   if (in.index.restart_enable && !poly_unroll_restart_draw(cmdbuf, &in))
      return false;

   if (cmdbuf->vk.dynamic_graphics_state.rs.provoking_vertex ==
       VK_PROVOKING_VERTEX_MODE_LAST_VERTEX_EXT)
      cmdbuf->state.gfx.poly.provoking_vertex = 2;
   else
      cmdbuf->state.gfx.poly.provoking_vertex = in.prim == MESA_PRIM_TRIANGLE_FAN ? 1 : 0;

   const bool flip_front =
      tes && !gs && poly_tess_ccw(cmdbuf, &tes->variants[PANVK_TES_VARIANT_HW]);
   if (cmdbuf->state.gfx.poly.flip_front != flip_front) {
      cmdbuf->state.gfx.poly.flip_front = flip_front;
      gfx_state_set_dirty(cmdbuf, IDVS);
   }

   cmdbuf->state.gfx.poly.tp_addr = 0;
   if (cmdbuf->state.gfx.poly.capture) {
      poly_capture_vertices(cmdbuf, cmdbuf->state.gfx.vs.shader, vs_desc, &app, &in, params, fs);
      return false;
   }

   const bool xfb = cmdbuf->state.gfx.xfb.active &&
                    panvk_shader_xfb_variant(cmdbuf->state.gfx.poly.last);

   if (tes) {
      if (!poly_run_tess(cmdbuf, &app, &in, fs))
         return false;
      if (!gs) {
         if (xfb) {
            struct panvk_draw_info vertices = in;

            /* It looks up the indices itself, see below. */
            memset(&vertices.index, 0, sizeof(vertices.index));
            poly_capture_vertices(cmdbuf, tes, &cmdbuf->state.gfx.tess.tes_desc, &app, &vertices,
                                  0, fs);
         }
         poly_compute_to_tiler(cmdbuf);
         *draw = in;
         return true;
      }

      /* The tess eval shader looks up the indices itself, one after the other. */
      memset(&in.index, 0, sizeof(in.index));
      vs = panvk_shader_sw_variant(tes);
      vs_desc = &cmdbuf->state.gfx.tess.tes_desc;
      params = 0;
   }

   const struct panvk_shader_variant *main = &gs->variants[PANVK_GS_VARIANT_MAIN];
   const struct poly_gs_info *gsi = &gs->gs_info;

   const struct panvk_shader_variant *count =
      xfb ? panvk_shader_opt_variant(gs, PANVK_GS_VARIANT_COUNT) : NULL;

   if (!poly_prepare_params(cmdbuf, &in, vs, count ? gsi->count_words : 0))
      return false;
   panvk_per_arch(cmd_prepare_draw_sysvals)(cmdbuf, &app, fs);

   if (indirect) {
      const struct panlib_gs_setup_indirect_args args = {
         .vp = cmdbuf->state.gfx.poly.vp_addr,
         .gp = cmdbuf->state.gfx.poly.gp_addr,
         .heap = panvk_priv_mem_dev_addr(dev->poly_heap.state),
         .index_buffer = in.index.index_size ? in.index.buffer_dev_addr : 0,
         .index_size_B = in.index.index_size,
         .index_buffer_range_el =
            in.index.index_size ? in.index.buffer_size / in.index.index_size : 0,
         .draw = in.indirect.buffer_dev_addr,
         .vs_outputs = vs->info.outputs_written,
         .prim = in.prim,
         .is_prefix_summing = count != NULL,
         .max_indices = gsi->max_indices,
         .shape = gsi->shape,
      };
      struct panvk_precomp_ctx ctx = panvk_per_arch(precomp_cs)(cmdbuf);
      panlib_gs_setup_indirect_struct(&ctx, panlib_1d(1), PANLIB_BARRIER_CSF_WAIT, args);
   }

   /* Nothing else of it is left when the rasterization variant can work out every vertex. */
   const bool run_main = main->info.writes_global || gsi->shape == POLY_GS_SHAPE_DYNAMIC_INDEXED;
   const struct poly_vertex_params *vp = &cmdbuf->state.gfx.poly.vp;
   const struct poly_geometry_params *gp = &cmdbuf->state.gfx.poly.gp;
   struct panvk_dispatch_info info = {
      .barrier = run_main || xfb ? PANVK_CSF_BARRIER_WAIT : PANVK_CSF_BARRIER_NONE,
   };

   if (indirect)
      info.indirect.buffer_dev_addr =
         cmdbuf->state.gfx.poly.vp_addr + offsetof(struct poly_vertex_params, grid);
   else
      info.direct.wg_count.x = vp->grid[0], info.direct.wg_count.y = vp->grid[1],
      info.direct.wg_count.z = 1;
   launch_gfx_cs(cmdbuf, vs, vs_desc,
                 poly_vs_push_uniforms(cmdbuf, vs, params, app.index.index_size != 0), &info);

   /* How often the geometry shader runs */
   info = (struct panvk_dispatch_info){.barrier = PANVK_CSF_BARRIER_NONE};
   if (indirect)
      info.indirect.buffer_dev_addr =
         cmdbuf->state.gfx.poly.gp_addr + offsetof(struct poly_geometry_params, grid);
   else
      info.direct.wg_count.x = gp->grid[0], info.direct.wg_count.y = gp->grid[1],
      info.direct.wg_count.z = 1;

   if (xfb) {
      if (count) {
         struct panvk_dispatch_info count_info = info;

         count_info.barrier = PANVK_CSF_BARRIER_WAIT;
         cmdbuf->state.tls.info.tls.size =
            MAX2(cmdbuf->state.tls.info.tls.size, count->info.tls_size);
         launch_gfx_cs(cmdbuf, count, &cmdbuf->state.gfx.gs.desc, 0, &count_info);
      }
      poly_launch_xfb(cmdbuf, gs, &cmdbuf->state.gfx.gs.desc, 0, gs->xfb.vertices_per_prim, false);
   }

   if (run_main)
      launch_gfx_cs(cmdbuf, main, &cmdbuf->state.gfx.gs.desc, 0, &info);

   poly_compute_to_tiler(cmdbuf);

   struct panvk_draw_info out = {.prim = gsi->mode};
   if (poly_gs_indexed(gsi->shape)) {
      out.index.index_size = poly_gs_index_size(gsi->shape);
      out.index.restart_enable = true;
      if (gsi->shape == POLY_GS_SHAPE_DYNAMIC_INDEXED && indirect) {
         /* The command says where in the heap. */
         out.index.buffer_dev_addr = dev->poly_heap.buffer->addr.dev;
         out.index.buffer_size = PANVK_POLY_HEAP_SIZE;
      } else {
         out.index.buffer_dev_addr = gp->output_index_buffer;
         out.index.buffer_size = (uint64_t)gsi->max_indices * out.index.index_size;
         if (gsi->shape == POLY_GS_SHAPE_DYNAMIC_INDEXED)
            out.index.buffer_size = (uint64_t)gp->draw.index_count * out.index.index_size;
      }
   }
   if (indirect) {
      out.indirect.buffer_dev_addr =
         cmdbuf->state.gfx.poly.gp_addr + offsetof(struct poly_geometry_params, draw);
      out.indirect.draw_count = 1;
   } else {
      out.vertex.count = gp->draw.vertex_count;
      out.instance.count = gp->draw.instance_count;
   }
   *draw = out;
   return true;
}

/* The next draw has memory of its own, and attributes nobody moved. */
static void
panvk_poly_done(struct panvk_cmd_buffer *cmdbuf)
{
   gfx_state_set_dirty(cmdbuf, VS_PUSH_UNIFORMS);
   if (cmdbuf->state.gfx.poly.vs_patched)
      gfx_state_set_dirty(cmdbuf, VB);
   cmdbuf->state.gfx.poly.vs_patched = false;
}

static void panvk_cmd_draw_one(struct panvk_cmd_buffer *cmdbuf, struct panvk_draw_info draw);

/* One draw at a time: each has its own memory. */
static void
poly_foreach_draw(struct panvk_cmd_buffer *cmdbuf, struct panvk_draw_info draw,
                  void (*record)(struct panvk_cmd_buffer *, struct panvk_draw_info))
{
   if (!draw.indirect.buffer_dev_addr) {
      cmdbuf->state.gfx.poly.draw_id = 0;
      record(cmdbuf, draw);
      return;
   }

   uint32_t count = draw.indirect.draw_count;
   if (count > PANVK_POLY_MAX_MULTI_DRAW) {
      poly_skipped("the last ones of a very large indirect draw");
      count = PANVK_POLY_MAX_MULTI_DRAW;
   }
   draw.indirect.draw_count = 1;
   for (uint32_t i = 0; i < count; i++) {
      cmdbuf->state.gfx.poly.draw_id = i;
      record(cmdbuf, draw);
      draw.indirect.buffer_dev_addr += draw.indirect.stride;
   }
}

static void
poly_capture_one(struct panvk_cmd_buffer *cmdbuf, struct panvk_draw_info draw)
{
   /* As panvk_cmd_draw_one() does it */
   cmdbuf->state.gfx.fs.required =
      fs_required(&cmdbuf->state.gfx, &cmdbuf->vk.dynamic_graphics_state);
   if (cmdbuf->state.gfx.vi.base_instance != draw.instance.base) {
      cmdbuf->state.gfx.vi.base_instance = draw.instance.base;
      gfx_state_set_dirty(cmdbuf, BASE_INSTANCE);
   }
   if (draw.indirect.buffer_dev_addr) {
      gfx_state_set_dirty(cmdbuf, BASE_INSTANCE);
      gfx_state_set_dirty(cmdbuf, VS_PUSH_UNIFORMS);
   }

#if PAN_ARCH == 15
   prepare_vi(cmdbuf);
#endif
   if (prepare_descs(cmdbuf, &draw) == VK_SUCCESS) {
      cmdbuf->state.gfx.poly.capture = true;
      panvk_poly_run(cmdbuf, &draw, panvk_shader_only_variant(get_fs(cmdbuf)));
      cmdbuf->state.gfx.poly.capture = false;
   }
   panvk_poly_done(cmdbuf);
}

/* The transform feedback of a draw whose last stage is the vertex shader. It is drawn as if there
 * was none. */
static void
panvk_poly_capture_draw(struct panvk_cmd_buffer *cmdbuf, struct panvk_draw_info draw)
{
   if (!panvk_shader_xfb_variant(cmdbuf->state.gfx.vs.shader))
      return;
   if (cmdbuf->state.gfx.render.view_mask) {
      poly_skipped("transform feedback with multiview");
      return;
   }
   if (!draw.indirect.buffer_dev_addr &&
       !u_decomposed_prims_for_vertices(draw.prim, draw.vertex.count))
      return;

#if PAN_ARCH == 15
   /* It comes behind everything recorded so far, as in g2_pm_draw(). */
   if (cmdbuf->state.g2_pm.cont)
      panvk_per_arch(g2_pm_split)(cmdbuf, PANVK_G2_PM_STORE, true);
#endif
   poly_foreach_draw(cmdbuf, draw, poly_capture_one);
}

static void
panvk_poly_cmd_draw(struct panvk_cmd_buffer *cmdbuf, struct panvk_draw_info draw)
{
   const struct panvk_shader *tcs = cmdbuf->state.gfx.tess.tcs;
   const struct panvk_shader *tes = cmdbuf->state.gfx.tess.tes;

   if (!panvk_shader_sw_variant(cmdbuf->state.gfx.vs.shader) || !tcs != !tes ||
       (tes && cmdbuf->state.gfx.gs.shader && !panvk_shader_sw_variant(tes))) {
      poly_skipped("its shaders were compiled for other stages to follow");
      return;
   }
   /* Neither multiviewGeometryShader nor multiviewTessellationShader is supported. */
   if (cmdbuf->state.gfx.render.view_mask) {
      poly_skipped("multiview");
      return;
   }

   if (!draw.indirect.buffer_dev_addr &&
       (tes ? draw.vertex.count < cmdbuf->vk.dynamic_graphics_state.ts.patch_control_points
            : !u_decomposed_prims_for_vertices(draw.prim, draw.vertex.count)))
      return;
   poly_foreach_draw(cmdbuf, draw, panvk_cmd_draw_one);
}

#endif
#endif
