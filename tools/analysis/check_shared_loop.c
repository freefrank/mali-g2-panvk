#include "bifrost_nir.c"
#include "nir_constant_expressions.h"

static const nir_shader_compiler_options options = {0};

static nir_phi_instr *
new_phi(nir_builder *b, nir_def *start)
{
   nir_phi_instr *phi = nir_phi_instr_create(b->shader);
   nir_def_init(&phi->instr, &phi->def, 1, 32);
   nir_phi_instr_add_src(phi, nir_def_block(start), start);
   return phi;
}

static void
finish_phi(nir_loop *loop, nir_phi_instr *phi, nir_def *next)
{
   nir_phi_instr_add_src(phi, nir_loop_last_block(loop), next);
   nir_instr_insert(nir_before_block(nir_loop_first_block(loop)), &phi->instr);
}

static void
validate(nir_shader *s, const char *when)
{
   nir_validate_shader(s, when);
   nir_validate_ssa_dominance(s, when);
}

/* Evaluate the test's scalar integer operations with a distinct word per address. */
static unsigned
eval_block(nir_block *block, nir_const_value *v)
{
   unsigned loads = 0;
   nir_foreach_instr(I, block) {
      if (I->type == nir_instr_type_phi)
         continue;
      if (I->type == nir_instr_type_load_const) {
         nir_load_const_instr *c = nir_instr_as_load_const(I);
         v[c->def.index] = c->value[0];
      } else if (I->type == nir_instr_type_intrinsic) {
         nir_intrinsic_instr *load = nir_instr_as_intrinsic(I);
         assert(load->intrinsic == nir_intrinsic_load_shared);
         v[load->def.index].u32 = 7 + v[load->src[0].ssa->index].u32;
         loads++;
      } else {
         nir_alu_instr *a = nir_instr_as_alu(I);
         assert(nir_op_infos[a->op].num_inputs == 2 && a->def.num_components == 1);
         nir_const_value *src[] = {&v[a->src[0].src.ssa->index], &v[a->src[1].src.ssa->index]};
         nir_eval_const_opcode(a->op, &v[a->def.index], NULL, 1, 32, src, 0);
      }
   }
   return loads;
}

static void
check_result(nir_loop *loop, nir_def *result, unsigned length, unsigned expected_loads)
{
   nir_block *head = nir_loop_first_block(loop);
   nir_block *tail = nir_loop_last_block(loop);
   nir_block *pre = nir_loop_predecessor_block(loop);
   nir_def *stop = nir_block_get_following_if(head)->condition.ssa;
   nir_const_value *v = calloc(head->impl->ssa_alloc, sizeof(*v));
   unsigned loads = eval_block(pre, v);
   nir_block *pred = pre;
   for (unsigned i = 0; ; i++) {
      if (i >= length)
         abort();
      nir_foreach_phi(phi, head)
         v[phi->def.index] = v[nir_phi_get_src_from_block(phi, pred)->src.ssa->index];
      loads += eval_block(head, v);
      if (v[stop->index].b)
         break;
      loads += eval_block(tail, v);
      pred = tail;
   }
   uint32_t expected = 11;
   for (unsigned i = 0; i < length; i++)
      expected = 3 * expected + 7 + 4 * (i / 2) + (i & 1) + i;
   if (v[result->index].u32 != expected || loads != expected_loads) {
      fprintf(stderr, "%u iterations: got %u with %u loads, expected %u with %u loads\n",
              length, v[result->index].u32, loads, expected, expected_loads);
      abort();
   }
   free(v);
}

enum pair_case {
   ODD, MIN_ODD, MAX_ODD, EVEN, SHORT, WRONG_STEP, NONZERO_START,
   EXTRA_STORE, EXTRA_LOAD, VOLATILE_LOAD, VARIANT_ADDRESS, NO_UNROLL, PAIR_COUNT
};

static void
check_pair(enum pair_case test)
{
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, &options, "pair");
   nir_shader *s = b.shader;
   s->info.shared_size = 512;
   unsigned length = test == MIN_ODD ? 5 : test == MAX_ODD ? 127 :
                     test == EVEN ? 16 : test == SHORT ? 3 : 17;
   nir_def *zero = nir_imm_int(&b, 0);
   nir_phi_instr *iv = new_phi(&b, test == NONZERO_START ? nir_imm_int(&b, 1) : zero);
   nir_phi_instr *acc = new_phi(&b, nir_imm_int(&b, 11));
   nir_loop *loop = nir_push_loop(&b);
   if (test == NO_UNROLL)
      loop->control = nir_loop_control_dont_unroll;
   nir_def *i = &iv->def;
   nir_def *pair = nir_ushr_imm(&b, i, 1);
   nir_def *bit = nir_iand_imm(&b, i, 1);
   nir_def *word = test == VARIANT_ADDRESS ? nir_iadd(&b, pair, bit) : pair;
   nir_def *addr = nir_ishl_imm(&b, word, 2);
   nir_def *data = nir_load_shared(&b, 1, 32, addr, .align_mul = 4,
                                   .access = test == VOLATILE_LOAD ? ACCESS_VOLATILE : 0);
   if (test == EXTRA_STORE)
      nir_store_shared(&b, i, addr, .align_mul = 4);
   if (test == EXTRA_LOAD)
      data = nir_iadd(&b, data, nir_load_shared(&b, 1, 32, zero, .align_mul = 4));
   nir_def *mix = nir_iadd(&b, nir_iadd(&b, data, bit), i);
   nir_def *result = nir_iadd(&b, nir_imul_imm(&b, &acc->def, 3), mix);
   nir_def *next = nir_iadd_imm(&b, i, test == WRONG_STEP ? 2 : 1);
   nir_if *exit = nir_push_if(&b, nir_uge(&b, next, nir_imm_int(&b, length)));
   nir_jump(&b, nir_jump_break);
   nir_pop_if(&b, exit);
   nir_pop_loop(&b, loop);
   finish_phi(loop, iv, next);
   finish_phi(loop, acc, result);
   nir_store_shared(&b, result, zero, .align_mul = 4);

   bool pairable = test == ODD || test == MIN_ODD || test == MAX_ODD;
   validate(s, "before pairing");
   if (pairable)
      check_result(loop, result, length, length);
   bool changed = g2_pair_shared(s);
   validate(s, "after pairing");
   if (changed != pairable) {
      fprintf(stderr, "Unexpected pairing decision in case %u\n", test);
      abort();
   }
   if (changed)
      check_result(loop, result, length, (length + 1) / 2);
   else if (nir_block_first_instr(nir_loop_last_block(loop)) ||
            nir_phi_get_src_from_block(acc, nir_loop_last_block(loop))->src.ssa != result)
      abort();
   ralloc_free(s);
}

enum hoist_case {
   LIVE_OUT, LOCAL_ONLY, VARIANT_INPUT, SHARED_INPUT, SHORT_LOOP, UNKNOWN_LIMIT, HOIST_COUNT
};

static void
check_hoist(enum hoist_case test)
{
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, &options, "hoist");
   nir_shader *s = b.shader;
   s->info.shared_size = 4;
   nir_def *zero = nir_imm_int(&b, 0);
   nir_def *id = nir_load_local_invocation_index(&b);
   nir_def *limit = test == UNKNOWN_LIMIT ? id : nir_imm_int(&b, test == SHORT_LOOP ? 3 : 17);
   nir_def *one = nir_imm_float(&b, 1.0);
   nir_def *x = nir_u2f32(&b, id);
   nir_phi_instr *iv = new_phi(&b, zero);
   nir_loop *loop = nir_push_loop(&b);
   if (test == VARIANT_INPUT)
      x = nir_u2f32(&b, &iv->def);
   if (test == SHARED_INPUT)
      x = nir_load_shared(&b, 1, 32, zero, .align_mul = 4);
   nir_def *sum = nir_fadd(&b, x, one);
   nir_def *mul = nir_fmul(&b, sum, x);
   nir_def *abs = nir_fabs(&b, mul);
   nir_def *out = nir_frcp(&b, abs);
   nir_intrinsic_instr *store = nir_store_shared(&b, out, zero, .align_mul = 4);
   nir_def *next = nir_iadd_imm(&b, &iv->def, 1);
   nir_if *exit = nir_push_if(&b, nir_uge(&b, next, limit));
   nir_jump(&b, nir_jump_break);
   nir_pop_if(&b, exit);
   nir_pop_loop(&b, loop);
   finish_phi(loop, iv, next);
   if (test != LOCAL_ONLY)
      nir_store_shared(&b, out, zero, .align_mul = 4);

   validate(s, "before hoisting");
   bool changed = g2_hoist_live_out(s);
   validate(s, "after hoisting");
   nir_block *expected = test == LIVE_OUT ? nir_loop_predecessor_block(loop) :
                                           nir_loop_first_block(loop);
   if (changed != (test == LIVE_OUT) || nir_def_block(sum) != expected ||
       nir_def_block(mul) != expected || nir_def_block(abs) != expected ||
       nir_def_block(out) != expected || nir_def_block(next) != nir_loop_first_block(loop) ||
       store->instr.block != nir_loop_first_block(loop)) {
      fprintf(stderr, "Unexpected hoisting result in case %u\n", test);
      abort();
   }
   ralloc_free(s);
}

int
main(void)
{
   glsl_type_singleton_init_or_ref();
   for (unsigned i = 0; i < PAIR_COUNT; i++)
      check_pair(i);
   for (unsigned i = 0; i < HOIST_COUNT; i++)
      check_hoist(i);
   glsl_type_singleton_decref();
   printf("Shared loops: %u pairing and %u hoisting cases passed\n", PAIR_COUNT, HOIST_COUNT);
   return 0;
}
