/*
 * Copyright © 2024,2026 Collabora Ltd.
 * SPDX-License-Identifier: MIT
 */

#include "compiler/nir/nir_builder.h"
#include "pan_nir.h"

/* Lowers nir_load_frag_coord_zw and point_coord to nir_load_var_special_pan */

static bool
lower_var_special_pan(nir_builder *b, nir_intrinsic_instr *intrin, void *data)
{
   enum pan_bi_varying_name var_name;

   switch (intrin->intrinsic) {
   case nir_intrinsic_load_frag_coord_z:
      var_name = PAN_VARYING_NAME_FRAG_Z;
      break;
   case nir_intrinsic_load_frag_coord_w:
      var_name = PAN_VARYING_NAME_FRAG_W;
      break;
   case nir_intrinsic_load_point_coord:
      var_name = PAN_VARYING_NAME_POINT;
      break;
   default:
      return false;
   }
   b->cursor = nir_before_instr(&intrin->instr);

   struct pan_bi_var_special_flags flags = {
      .name = var_name,
      .sample_loc = PAN_SAMPLE_LOC_CENTER,
   };

   nir_def *new = nir_load_var_special_pan(b, intrin->def.num_components,
                                           nir_imm_zero(b, 1, 32),
                                           .flags = PAN_AS_U32(flags));
   nir_def_replace(&intrin->def, new);

   return true;
}

bool
pan_nir_lower_var_special_pan(nir_shader *shader)
{
   return nir_shader_intrinsics_pass(shader, lower_var_special_pan,
                                     nir_metadata_control_flow, NULL);
}

/* PAN_G2_FOLD_FRAG_W: (x * gl_FragCoord.w) * (1.0 / gl_FragCoord.w) is x.
 *
 * Shaders translated from another GPU's code (the Switch titles this driver is tuned for)
 * multiply every varying by gl_FragCoord.w and then by its reciprocal, two FMAs per varying
 * component plus the reciprocal and the frag_w load in every fragment thread. The vendor
 * compiler emits none of it. gl_FragCoord.w is finite and not zero for a rasterized
 * fragment, so the product differs from x only by rounding; instructions marked exact are
 * left alone. */
static unsigned
g2_frag_w_kind(nir_scalar s)
{
   s = nir_scalar_resolved(s.def, s.comp);
   if (nir_def_instr_type(s.def) != nir_instr_type_intrinsic)
      return 0;

   nir_intrinsic_instr *intr = nir_instr_as_intrinsic(nir_def_instr(s.def));
   switch (intr->intrinsic) {
   case nir_intrinsic_load_frag_coord_w:
      return 1;
   case nir_intrinsic_load_frag_coord:
      return s.comp == 3 ? 1 : 0;
   case nir_intrinsic_load_var_special_pan: {
      uint32_t raw = nir_intrinsic_flags(intr);
      struct pan_bi_var_special_flags flags;
      memcpy(&flags, &raw, sizeof(flags));
      if (flags.name != PAN_VARYING_NAME_FRAG_W)
         return 0;
      return flags.sample_loc == PAN_SAMPLE_LOC_CENTER ? 1 : 2 + flags.sample_loc;
   }
   default:
      return 0;
   }
}

static nir_alu_instr *
g2_scalar_inexact_alu(nir_scalar s, nir_op op)
{
   if (nir_def_instr_type(s.def) != nir_instr_type_alu)
      return NULL;
   nir_alu_instr *alu = nir_instr_as_alu(nir_def_instr(s.def));
   if (alu->op != op || alu->def.num_components != 1 || (alu->fp_math_ctrl & nir_fp_exact))
      return NULL;
   return alu;
}

/* The frag_w kind s is the reciprocal of, or 0. */
static unsigned
g2_rcp_frag_w_kind(nir_scalar s)
{
   if (g2_scalar_inexact_alu(s, nir_op_frcp))
      return g2_frag_w_kind(nir_scalar_chase_alu_src(s, 0));
   if (g2_scalar_inexact_alu(s, nir_op_fdiv)) {
      nir_scalar one = nir_scalar_chase_alu_src(s, 0);
      if (nir_scalar_is_const(one) && nir_scalar_as_float(one) == 1.0)
         return g2_frag_w_kind(nir_scalar_chase_alu_src(s, 1));
   }
   return 0;
}

/* s is a product with a factor for which kind_of() gives kind: the other factor. */
static bool
g2_mul_other_factor(nir_scalar s, unsigned (*kind_of)(nir_scalar), unsigned kind,
                    nir_scalar *other)
{
   if (!g2_scalar_inexact_alu(s, nir_op_fmul))
      return false;
   for (unsigned i = 0; i < 2; i++) {
      if (kind_of(nir_scalar_chase_alu_src(s, i)) == kind) {
         *other = nir_scalar_chase_alu_src(s, 1 - i);
         return true;
      }
   }
   return false;
}

static bool
g2_fold_frag_w(nir_builder *b, nir_alu_instr *alu, void *data)
{
   if (alu->def.num_components != 1 || alu->def.bit_size != 32 ||
       (alu->fp_math_ctrl & nir_fp_exact))
      return false;

   const nir_scalar self = nir_get_scalar(&alu->def, 0);
   nir_scalar x;
   bool found = false;

   if (alu->op == nir_op_fmul) {
      for (unsigned i = 0; i < 2 && !found; i++) {
         const nir_scalar p = nir_scalar_chase_alu_src(self, i);
         const nir_scalar q = nir_scalar_chase_alu_src(self, 1 - i);
         unsigned kind;
         /* (x * w) * (1 / w) */
         if ((kind = g2_rcp_frag_w_kind(p)))
            found = g2_mul_other_factor(q, g2_frag_w_kind, kind, &x);
         /* (x * (1 / w)) * w */
         if (!found && (kind = g2_frag_w_kind(p)))
            found = g2_mul_other_factor(q, g2_rcp_frag_w_kind, kind, &x);
      }
   } else if (alu->op == nir_op_fdiv) {
      /* (x * w) / w */
      const unsigned kind = g2_frag_w_kind(nir_scalar_chase_alu_src(self, 1));
      if (kind)
         found = g2_mul_other_factor(nir_scalar_chase_alu_src(self, 0), g2_frag_w_kind,
                                     kind, &x);
   }
   if (!found)
      return false;

   b->cursor = nir_before_instr(&alu->instr);
   nir_def_replace(&alu->def, nir_mov_scalar(b, x));
   return true;
}

bool
pan_nir_g2_fold_frag_w(nir_shader *shader)
{
   if (shader->info.stage != MESA_SHADER_FRAGMENT)
      return false;
   return nir_shader_alu_pass(shader, g2_fold_frag_w, nir_metadata_control_flow, NULL);
}
