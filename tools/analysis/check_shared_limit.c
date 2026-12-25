/* Test sharing the remaining unsigned range in post-lowering comparisons. */
#include "bifrost_nir.c"
#include "nir_constant_expressions.h"

static const nir_shader_compiler_options options = {0};

enum limit_case {
   ADJACENT, DOMINATED, THREE_OFFSETS, NEW_PAIR, COMMUTED, SIBLINGS, DIFFERENT_BASE,
   DIFFERENT_BOUND, SINGLE, EXTRA_USE, OFFSET_64, NEGATIVE, ZERO, UNALIGNED,
   CONSTANT_BOUND, VECTOR, VECTOR_BOUND, NARROW, WIDE, LIMIT_COUNT,
};

static void
validate(nir_shader *s, const char *when)
{
   nir_validate_shader(s, when);
   nir_validate_ssa_dominance(s, when);
}

/* Evaluate the actual scalar SSA expression with its two inputs supplied. */
static uint32_t
eval(nir_def *def, nir_def *base, nir_def *bound, uint32_t x, uint32_t limit)
{
   if (def == base)
      return x;
   if (def == bound)
      return limit;
   if (nir_def_is_const(def))
      return nir_scalar_as_uint(nir_get_scalar(def, 0));
   nir_alu_instr *alu = nir_def_as_alu(def);
   assert(nir_op_infos[alu->op].num_inputs == 2);
   nir_const_value args[2], result;
   for (unsigned i = 0; i < 2; ++i)
      args[i].u32 = eval(alu->src[i].src.ssa, base, bound, x, limit);
   nir_const_value *src[] = {&args[0], &args[1]};
   nir_eval_const_opcode(alu->op, &result, NULL, 1, 32, src, 0);
   return result.u32;
}

static void
check_values(nir_def *cmp, nir_def *base, nir_def *bound, uint32_t k)
{
   const uint32_t bases[] = {0, 64, 0x80000000, 0xffffffc0};
   for (unsigned i = 0; i < ARRAY_SIZE(bases); ++i) {
      uint32_t x = bases[i], sum = x + k;
      uint32_t limits[] = {0, 1, x - 1, x, x + 1, sum - 1, sum, sum + 1, UINT32_MAX};
      for (unsigned j = 0; j < ARRAY_SIZE(limits); ++j) {
         uint32_t expected = sum < limits[j] ? UINT32_MAX : 0;
         if (eval(cmp, base, bound, x, limits[j]) != expected) {
            fprintf(stderr, "wrong mask for (%u + %u) < %u\n", x, k, limits[j]);
            abort();
         }
      }
   }
}

static void
check_case(enum limit_case test)
{
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, &options, "shared limit");
   nir_shader *s = b.shader;
   s->info.shared_size = 64;
   nir_def *id = nir_load_local_invocation_index(&b);
   nir_def *cond = nir_ine_imm(&b, id, 0);
   nir_def *limit = nir_channel(&b, nir_load_workgroup_id(&b), 0);
   unsigned bits = test == NARROW ? 16 : test == WIDE ? 64 : 32;
   nir_def *x = test == UNALIGNED ? id : nir_ishl_imm(&b, nir_u2uN(&b, id, bits), 6);
   limit = test == CONSTANT_BOUND ? nir_imm_int(&b, 96) : nir_u2uN(&b, limit, bits);
   if (test == VECTOR) {
      x = nir_vec2(&b, x, x);
      limit = nir_vec2(&b, limit, limit);
   }

   unsigned n = test == SINGLE ? 1 : (test == THREE_OFFSETS || test == NEW_PAIR) ? 3 : 2;
   uint32_t k[] = {1, 63, 32};
   if (test == OFFSET_64)
      k[1] = 64; /* 0xffffffc0 + 64 wraps to 0. */
   if (test == NEGATIVE)
      k[1] = UINT32_MAX;
   if (test == ZERO)
      k[1] = 0;
   nir_def *base[] = {x, x, x}, *bound[] = {limit, limit, limit};
   if (test == NEW_PAIR)
      base[0] = nir_ishl_imm(&b, id, 7);
   if (test == DIFFERENT_BASE)
      base[1] = nir_ishl_imm(&b, id, 7);
   if (test == DIFFERENT_BOUND)
      bound[1] = id;
   if (test == VECTOR_BOUND)
      bound[0] = bound[1] = nir_vec2(&b, limit, id);
   nir_def *sum[3];
   nir_alu_instr *cmp[3];
   for (unsigned i = 0; i < n; ++i) {
      nir_def *offset = nir_imm_intN_t(&b, k[i], bits);
      sum[i] = test == COMMUTED ? nir_iadd(&b, offset, base[i]) :
                                  nir_iadd(&b, base[i], offset);
   }
   if (test == EXTRA_USE)
      nir_store_shared(&b, sum[0], nir_imm_int(&b, 48), .align_mul = 4);

   nir_if *branch = test == SIBLINGS ? nir_push_if(&b, cond) : NULL;
   for (unsigned i = 0; i < n; ++i) {
      if (i == 1 && test == SIBLINGS)
         nir_push_else(&b, branch);
      if (i == 1 && test == DOMINATED)
         branch = nir_push_if(&b, cond);
      if (test == VECTOR_BOUND) {
         /* Two scalar compares use different lanes of the same SSA value. */
         cmp[i] = nir_def_as_alu(nir_ult_pan(&b, sum[i], limit));
         nir_src_rewrite(&cmp[i]->src[1].src, bound[i]);
         cmp[i]->src[1].swizzle[0] = i;
      } else {
         cmp[i] = nir_def_as_alu(nir_ult_pan(&b, sum[i], bound[i]));
      }
      if (test == SIBLINGS || test == DOMINATED)
         nir_store_shared(&b, &cmp[i]->def, nir_imm_int(&b, 16 * i), .align_mul = 4);
   }
   if (branch)
      nir_pop_if(&b, branch);
   else
      for (unsigned i = 0; i < n; ++i)
         nir_store_shared(&b, &cmp[i]->def, nir_imm_int(&b, 16 * i), .align_mul = 4);

   validate(s, "before limit sharing");
   /* NEW_PAIR must leave the first comparison alone and share the next two. */
   unsigned first = test == NEW_PAIR ? 1 : test <= COMMUTED ? 0 : n;
   bool share = first < n;
   bool changed = g2_share_limit(s);
   validate(s, "after limit sharing");
   if (changed != share) {
      fprintf(stderr, "unexpected limit sharing in case %u\n", test);
      abort();
   }
   nir_def *remaining = share ? cmp[first]->src[1].src.ssa : NULL;
   if (share) {
      nir_alu_instr *sub = nir_def_as_alu(remaining);
      assert(sub->op == nir_op_usub_sat && sub->src[0].src.ssa == limit &&
             sub->src[1].src.ssa == x);
   }
   for (unsigned i = 0; i < n; ++i) {
      if (i >= first) {
         assert(nir_src_as_uint(cmp[i]->src[0].src) == k[i]);
         assert(cmp[i]->src[1].src.ssa == remaining);
      } else {
         assert(cmp[i]->src[0].src.ssa == sum[i] && cmp[i]->src[1].src.ssa == bound[i]);
         if (test == VECTOR_BOUND)
            assert(cmp[i]->src[1].swizzle[0] == i);
      }
      if (i >= first || test == OFFSET_64 || test == NEGATIVE)
         check_values(&cmp[i]->def, base[i], bound[i], k[i]);
   }
   NIR_PASS(_, s, nir_opt_dce);
   validate(s, "after limit cleanup");
   unsigned adds = 0, subs = 0;
   nir_foreach_block(block, b.impl) {
      nir_foreach_instr(instr, block) {
         if (instr->type == nir_instr_type_alu) {
            adds += nir_instr_as_alu(instr)->op == nir_op_iadd;
            subs += nir_instr_as_alu(instr)->op == nir_op_usub_sat;
         }
      }
   }
   assert(adds == first && subs == (share ? 1 : 0));
   ralloc_free(s);
}

int
main(void)
{
   glsl_type_singleton_init_or_ref();
   for (unsigned i = 0; i < LIMIT_COUNT; ++i)
      check_case(i);
   glsl_type_singleton_decref();
   printf("Shared limit: %u cases passed\n", LIMIT_COUNT);
   return 0;
}
