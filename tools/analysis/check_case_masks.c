/* Exercise late Panfrost masks (32-bit comparisons returning 0 or ~0). */
#include "bifrost_nir.c"

static const nir_shader_compiler_options options = {0};

static void
validate(nir_shader *s, const char *when)
{
   nir_validate_shader(s, when);
   nir_validate_ssa_dominance(s, when);
}

enum mask_test {
   SINGLE, GROUPED, INVERTED, REVERSED,
   FEW_TERMS, FEW_HITS, FOREIGN_TERM, NON_EQ, NO_REMAINDER, TWO_REMAINDERS,
   NO_FALLBACK, EXTRA_FALLBACK, EXTRA_STORE, EXTRA_IF,
   NUM_TESTS,
};

static nir_def *
from_arm(nir_def *result, nir_if *branch, bool then_arm)
{
   nir_phi_instr *phi = nir_instr_as_phi(nir_def_instr(result));
   nir_block *block = then_arm ? nir_if_last_then_block(branch) :
                                 nir_if_last_else_block(branch);
   return nir_phi_get_src_from_block(phi, block)->src.ssa;
}

static void
check_default(enum mask_test test)
{
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, &options, "case masks");
   nir_shader *s = b.shader;
   s->info.shared_size = 16;
   nir_def *id = nir_load_local_invocation_index(&b);
   nir_def *old = nir_iadd_imm(&b, id, 13);
   unsigned count = test == FEW_TERMS ? 7 : 8;
   nir_def *terms[8], *all = NULL;
   for (unsigned i = 0; i < count; i++) {
      terms[i] = nir_ieq_pan(&b, id, nir_imm_int(&b, i));
      if (test == NON_EQ && i == 0)
         terms[i] = nir_ine_pan(&b, id, nir_imm_int(&b, i));
      all = all ? nir_ior(&b, all, terms[i]) : terms[i];
   }
   nir_def *inv = nir_inot(&b, all);
   nir_def *mask = test == REVERSED ? nir_ior(&b, old, inv) : nir_ior(&b, inv, old);
   if (test == EXTRA_STORE)
      nir_store_shared(&b, mask, nir_imm_int(&b, 4), .align_mul = 4);
   if (test == EXTRA_IF) {
      nir_if *extra = nir_push_if(&b, mask);
      nir_store_shared(&b, id, nir_imm_int(&b, 4), .align_mul = 4);
      nir_pop_if(&b, extra);
   }

   /* Build nested else-if tests, normally leaving terms[0] untested.
    * Some branches consume multiple cases, with the hit in the else arm
    * when the condition has been inverted.
    */
   unsigned remaining = test == NO_REMAINDER ? 0 : test == TWO_REMAINDERS ? 2 : 1;
   unsigned n = test == FEW_HITS ? 3 : test == SINGLE ? count - 1 : 4;
   nir_if *branches[8];
   bool inverted[8];
   unsigned term = remaining;
   for (unsigned i = 0; i < n; i++) {
      unsigned end = remaining + (i + 1) * (count - remaining) / n;
      nir_def *cond = terms[term++];
      while (term < end)
         cond = nir_ior(&b, cond, terms[term++]);
      if (test == FOREIGN_TERM && i == 0)
         cond = nir_ior(&b, cond, nir_ieq_pan(&b, id, nir_imm_int(&b, 90)));
      inverted[i] = (test == INVERTED || test == REVERSED) && (i % 2);
      branches[i] = nir_push_if(&b, inverted[i] ? nir_inot(&b, cond) : cond);
      if (!inverted[i])
         nir_push_else(&b, branches[i]);
   }
   assert(term == count);
   nir_def *result = test == NO_FALLBACK ? old : mask;
   for (int i = n - 1; i >= 0; i--) {
      nir_pop_if(&b, branches[i]);
      result = inverted[i] ? nir_if_phi(&b, result, mask) : nir_if_phi(&b, mask, result);
      if (test == EXTRA_FALLBACK && i == n - 1) {
         nir_def *extra = nir_if_phi(&b, old, mask);
         nir_store_shared(&b, extra, nir_imm_int(&b, 8), .align_mul = 4);
      }
   }
   nir_store_shared(&b, result, nir_imm_int(&b, 0), .align_mul = 4);
   validate(s, "before simplifying case masks");
   bool changed = g2_simplify_cases(s);
   validate(s, "after simplifying case masks");
   if (changed != (test <= REVERSED)) {
      fprintf(stderr, "unexpected case mask progress in test %u\n", test);
      abort();
   }
   NIR_PASS(_, s, nir_opt_dce);
   validate(s, "after case mask cleanup");
   for (unsigned i = 0; i < n; i++) {
      assert(from_arm(result, branches[i], !inverted[i]) == (changed ? old : mask));
      result = from_arm(result, branches[i], inverted[i]);
   }
   if (changed) {
      nir_alu_instr *fallback = nir_def_as_alu_or_null(result);
      assert(fallback && fallback->op == nir_op_ior);
      unsigned side = fallback->src[0].src.ssa == old;
      assert(fallback->src[1 - side].src.ssa == old);
      nir_alu_instr *not = nir_src_as_alu(fallback->src[side].src);
      assert(not && not->op == nir_op_inot && not->src[0].src.ssa == terms[0]);
   } else {
      assert(result == (test == NO_FALLBACK ? old : mask));
   }
   bool again = g2_simplify_cases(s);
   assert(!again);
   validate(s, "second case mask pass");
   ralloc_free(s);
}

static void
check_delay(unsigned n, bool early_use)
{
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, &options, "delay masks");
   nir_shader *s = b.shader;
   s->info.shared_size = 32;
   nir_def *id = nir_load_local_invocation_index(&b);
   nir_def *eq[4], *sub[4], *cond[4];
   nir_if *branches[4];
   nir_block *entry = nir_def_block(id);
   for (unsigned i = 0; i < n; i++) {
      eq[i] = nir_ieq_pan(&b, id, nir_imm_int(&b, i));
      sub[i] = nir_ior(&b, eq[i], nir_ieq_pan(&b, id, nir_imm_int(&b, i + 4)));
      cond[i] = nir_ior(&b, sub[i], nir_ieq_pan(&b, id, nir_imm_int(&b, i + 8)));
   }
   if (early_use)
      nir_store_shared(&b, sub[n - 1], nir_imm_int(&b, 16), .align_mul = 4);
   for (unsigned i = 0; i < n; i++) {
      branches[i] = nir_push_if(&b, cond[i]);
      nir_store_shared(&b, id, nir_imm_int(&b, 4 * i), .align_mul = 4);
      nir_pop_if(&b, branches[i]);
   }
   validate(s, "before delaying masks");
   bool changed = g2_delay_masks(s);
   assert(changed == (n >= 4));
   validate(s, "after delaying masks");
   for (unsigned i = 0; i < n; i++) {
      nir_block *target = changed ? nir_src_get_block(&branches[i]->condition) : entry;
      assert(branches[i]->condition.ssa == cond[i] && nir_def_block(cond[i]) == target);
      if (early_use && i == n - 1)
         target = entry;
      assert(nir_def_block(sub[i]) == target && nir_def_block(eq[i]) == target);
   }
   bool again = g2_delay_masks(s);
   assert(!again);
   validate(s, "second mask delay pass");
   ralloc_free(s);
}

int
main(void)
{
   glsl_type_singleton_init_or_ref();
   for (unsigned i = 0; i < NUM_TESTS; i++)
      check_default(i);
   check_delay(3, false);
   check_delay(4, false);
   check_delay(4, true);
   glsl_type_singleton_decref();
   printf("Case masks: %u simplification and 3 delay cases passed\n", NUM_TESTS);
   return 0;
}
