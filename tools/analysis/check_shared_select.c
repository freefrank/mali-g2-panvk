#include "bifrost_nir.c"

static const nir_shader_compiler_options options = {0};

enum select_case {
   NORMAL, FIXED_X, REPEATED_INDEX, STORE, BARRIER, EXTRA_USE,
   DIFFERENT_BASE, VOLATILE_LOAD, SECOND_INDEX, CASE_COUNT
};

static void
validate(nir_shader *s, const char *when)
{
   nir_validate_shader(s, when);
   nir_validate_ssa_dominance(s, when);
}

static void
check_case(enum select_case test)
{
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, &options, "shared select");
   nir_shader *s = b.shader;
   s->info.shared_size = 64;
   nir_def *id = nir_load_local_invocation_index(&b);
   nir_def *x = nir_ishl_imm(&b, nir_iand_imm(&b, id, 3), 2);
   nir_def *y = nir_iadd_imm(&b, x, 16);
   nir_def *guard = nir_ine_imm(&b, id, 2);
   nir_def *zero = nir_imm_int(&b, 0);

   /* FIXED_X uses x as both a varying address and a branch-independent
    * fallback. Rewriting every occurrence of x breaks the else path.
    */
   nir_def *left = test == NORMAL ? zero : x;
   nir_def *right = test == REPEATED_INDEX ? y : test == SECOND_INDEX ? zero : left;
   nir_if *branch = nir_push_if(&b, nir_ine_imm(&b, nir_iand_imm(&b, id, 1), 0));
   nir_def *a = nir_load_shared(&b, 1, 32, x, .align_mul = 4);
   nir_def *yes = nir_bcsel(&b, guard, a, left);
   if (test == STORE)
      nir_store_shared(&b, zero, x, .align_mul = 4);
   nir_push_else(&b, branch);
   nir_def *c = nir_load_shared(&b, 1, 32, y, .align_mul = 4,
                                .base = test == DIFFERENT_BASE ? 4 : 0,
                                .access = test == VOLATILE_LOAD ? ACCESS_VOLATILE : 0);
   nir_def *no = nir_bcsel(&b, guard, c, right);
   if (test == BARRIER)
      nir_barrier(&b, .memory_scope = SCOPE_WORKGROUP, .memory_semantics = NIR_MEMORY_ACQ_REL,
                  .memory_modes = nir_var_mem_shared);
   nir_pop_if(&b, branch);
   nir_def *result = nir_if_phi(&b, yes, no);
   if (test == EXTRA_USE) {
      nir_def *extra = nir_if_phi(&b, zero, c);
      nir_store_shared(&b, extra, nir_imm_int(&b, 40), .align_mul = 4);
   }
   nir_intrinsic_instr *out = nir_store_shared(&b, result, nir_imm_int(&b, 44), .align_mul = 4);

   validate(s, "before shared select");
   bool changed = g2_shared_select(s);
   validate(s, "after shared select");
   bool expected = test == NORMAL || test == FIXED_X || test == REPEATED_INDEX;
   nir_block *then_block = nir_if_first_then_block(branch);
   nir_block *else_block = nir_if_first_else_block(branch);
   nir_block *join = out->instr.block;
   unsigned loads = 0;
   nir_foreach_block(block, nir_shader_get_entrypoint(s)) {
      nir_foreach_instr(instr, block) {
         if (instr->type == nir_instr_type_intrinsic &&
             nir_instr_as_intrinsic(instr)->intrinsic == nir_intrinsic_load_shared)
            loads++;
      }
   }
   if (changed != expected || loads != (expected ? 1 : 2) ||
       out->src[0].ssa != (expected ? yes : result)) {
      fprintf(stderr, "Unexpected shared select in case %u: changed=%d, loads=%u\n",
              test, changed, loads);
      abort();
   }
   if (changed) {
      nir_def *index = nir_def_as_intrinsic(a)->src[0].ssa;
      nir_phi_instr *phi = nir_def_as_phi(index);
      nir_alu_instr *sel = nir_def_as_alu(yes);
      if (nir_def_block(index) != join || nir_def_block(a) != join || nir_def_block(yes) != join ||
          nir_phi_get_src_from_block(phi, then_block)->src.ssa != x ||
          nir_phi_get_src_from_block(phi, else_block)->src.ssa != y ||
          sel->op != nir_op_bcsel || sel->src[0].src.ssa != guard || sel->src[1].src.ssa != a ||
          sel->src[2].src.ssa != (test == REPEATED_INDEX ? index : left)) {
         fprintf(stderr, "Incorrect shared select operands in case %u\n", test);
         abort();
      }
   } else if (nir_def_block(a) != then_block || nir_def_block(c) != else_block ||
              nir_phi_get_src_from_block(nir_def_as_phi(result), then_block)->src.ssa != yes ||
              nir_phi_get_src_from_block(nir_def_as_phi(result), else_block)->src.ssa != no) {
      abort();
   }
   ralloc_free(s);
}

int
main(void)
{
   for (unsigned i = 0; i < CASE_COUNT; i++)
      check_case(i);
   printf("shared select: %u cases passed\n", CASE_COUNT);
   return 0;
}
