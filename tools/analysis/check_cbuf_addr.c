#include "bifrost_nir.c"

static const nir_shader_compiler_options options = {0};

static void
check_offsets(unsigned stride, unsigned count, bool bitfield, uint32_t index, bool compact)
{
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_VERTEX, &options, "UBO words");
   nir_shader *s = b.shader;
   nir_def *id = nir_load_vertex_id(&b);
   nir_def *base = nir_imul_imm(&b, id, stride);
   nir_intrinsic_instr *loads[BI_MAX_REGS + 1];
   nir_alu_instr *first_component = NULL;

   for (unsigned i = 0; i < count; i++) {
      nir_def *x = i ? nir_iadd_imm(&b, base, 4 * i) : base;
      nir_def *row = nir_umin(&b, nir_ushr_imm(&b, x, 4), nir_imm_int(&b, 4095));
      nir_def *word = bitfield ? nir_ubfe(&b, x, nir_imm_int(&b, 2), nir_imm_int(&b, 2))
                               : nir_iand_imm(&b, nir_ushr_imm(&b, x, 2), 3);
      nir_def *component = nir_ishl_imm(&b, word, 2);
      if (i == 0)
         first_component = nir_instr_as_alu(nir_def_instr(component));
      nir_def *addr = nir_iadd(&b, nir_ishl_imm(&b, row, 4), component);
      nir_def *val = nir_load_ubo(&b, 1, 32, nir_imm_int(&b, 0), addr,
                                  .range = ~0u, .align_mul = 4);
      loads[i] = nir_instr_as_intrinsic(nir_def_instr(val));
   }

   nir_validate_shader(s, "before UBO folding");
   bool changed = g2_opt_cbuf_addr(s, true, compact);
   if (changed != (stride == 48 && count > 1 && count <= BI_MAX_REGS))
      abort();
   nir_validate_shader(s, "after UBO folding");
   nir_validate_ssa_dominance(s, "after UBO folding");
   if (changed && (!nir_src_is_const(first_component->src[0].src) ||
                   nir_src_as_uint(first_component->src[0].src)))
      abort();

   b.cursor = nir_before_instr(nir_def_instr(id));
   nir_def_rewrite_uses(id, nir_imm_int(&b, index));
   NIR_PASS(_, s, nir_opt_constant_folding);
   for (unsigned i = 0; i < count; i++) {
      uint32_t x = index * stride + i * 4;
      uint32_t expected = MIN2(x / 16, 4095u) * 16 + (x % 16);
      if (!nir_src_is_const(loads[i]->src[1]) ||
          nir_src_as_uint(loads[i]->src[1]) != expected)
         abort();
   }
   ralloc_free(s);
}

static void
check_compact(uint32_t index, unsigned variant, bool compact)
{
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_VERTEX, &options, "UBO products");
   nir_def *id = nir_load_vertex_id(&b);
   nir_def *other = variant == 1 ? nir_load_instance_id(&b) : id;
   uint32_t k = variant == 2 ? 47 : 48;
   unsigned hi = variant == 3 ? 0 : 1;
   nir_def *lo16 = nir_extract_u16(&b, id, nir_imm_int(&b, 0));
   nir_def *hi16 = nir_extract_u16(&b, other, nir_imm_int(&b, hi));
   nir_def *lo_mul = nir_imul_imm(&b, lo16, 48);
   nir_def *hi_mul = nir_imul_imm(&b, hi16, k << 16);
   nir_def *low = nir_iadd_imm(&b, lo_mul, 16);
   nir_def *sum = variant == 4 ? nir_iadd(&b, low, hi_mul) : nir_iadd(&b, hi_mul, low);
   nir_def *scaled = nir_imul_imm(&b, id, variant == 5 ? 4 : 16);
   uint32_t cap = variant == 6 ? 0x10000000u : 4095;
   nir_def *limit = nir_imm_int(&b, cap);
   nir_def *row = nir_ushr_imm(&b, scaled, variant == 7 ? 3 : 4);
   nir_def *bounded = variant == 4 ? nir_umin(&b, limit, row) : nir_umin(&b, row, limit);
   nir_def *addr = nir_ishl_imm(&b, bounded, 4);
   nir_def *a = nir_load_ubo(&b, 1, 32, nir_imm_int(&b, 0), sum, .range = ~0u);
   nir_def *c = nir_load_ubo(&b, 1, 32, nir_imm_int(&b, 0), addr, .range = ~0u);
   nir_src *product = &nir_instr_as_intrinsic(nir_def_instr(a))->src[1];
   nir_src *clamp = &nir_instr_as_intrinsic(nir_def_instr(c))->src[1];

   const bool fold_product = compact && (variant == 0 || variant >= 4);
   const bool fold_clamp = compact && variant < 5;
   nir_validate_shader(b.shader, "before folding products");
   if (g2_opt_cbuf_addr(b.shader, true, compact) != (fold_product || fold_clamp) ||
       (product->ssa != sum) != fold_product || (clamp->ssa != addr) != fold_clamp)
      abort();
   nir_validate_shader(b.shader, "after folding products");
   nir_validate_ssa_dominance(b.shader, "after folding products");

   b.cursor = nir_before_instr(nir_def_instr(id));
   nir_def_rewrite_uses(id, nir_imm_int(&b, index));
   if (variant == 1)
      nir_def_rewrite_uses(other, nir_imm_int(&b, ~index));
   NIR_PASS(_, b.shader, nir_opt_constant_folding);
   uint32_t upper = ((variant == 1 ? ~index : index) >> (16 * hi)) & 0xffff;
   uint32_t expected = (index & 0xffff) * 48 + 16 + upper * (k << 16);
   uint32_t x = index * (variant == 5 ? 4u : 16u);
   if (!nir_src_is_const(*product) || !nir_src_is_const(*clamp) ||
       nir_src_as_uint(*product) != expected ||
       nir_src_as_uint(*clamp) != (MIN2(x >> (variant == 7 ? 3 : 4), cap) << 4))
      abort();
   ralloc_free(b.shader);
}

int
main(void)
{
   glsl_type_singleton_init_or_ref();
   const uint32_t indices[] = {0, 1, 1365, 1366, 0x55555556, UINT32_MAX};
   for (unsigned i = 0; i < ARRAY_SIZE(indices); i++) {
      for (unsigned v = 0; v < 8; v++) {
         check_compact(indices[i], v, false);
         check_compact(indices[i], v, true);
      }
      for (unsigned mode = 0; mode < 2; mode++) {
         for (unsigned field = 0; field < 2; field++) {
            check_offsets(48, 4, field, indices[i], mode);
            check_offsets(48, BI_MAX_REGS, field, indices[i], mode);
            check_offsets(48, BI_MAX_REGS + 1, field, indices[i], mode);
            check_offsets(48, 1, field, indices[i], mode);
            check_offsets(4, 4, field, indices[i], mode);
         }
      }
   }
   glsl_type_singleton_decref();
   printf("UBO offsets: %u cases passed\n", (unsigned)ARRAY_SIZE(indices) * 36);
   return 0;
}
