#include "bifrost_nir.c"

static const nir_shader_compiler_options options = {0};

static void
check_offsets(unsigned stride, unsigned count, bool bitfield, uint32_t index)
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
   bool changed = g2_opt_cbuf_addr(s, true);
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

int
main(void)
{
   glsl_type_singleton_init_or_ref();
   const uint32_t indices[] = {0, 1, 1365, 1366, 0x55555556, UINT32_MAX};
   for (unsigned i = 0; i < ARRAY_SIZE(indices); i++) {
      for (unsigned field = 0; field < 2; field++) {
         check_offsets(48, 4, field, indices[i]);
         check_offsets(48, BI_MAX_REGS, field, indices[i]);
         check_offsets(48, BI_MAX_REGS + 1, field, indices[i]);
         check_offsets(48, 1, field, indices[i]);
         check_offsets(4, 4, field, indices[i]);
      }
   }
   glsl_type_singleton_decref();
   printf("UBO offsets: %u cases passed\n", (unsigned)ARRAY_SIZE(indices) * 10);
   return 0;
}
