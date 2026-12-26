/* Preserve the predicate, vector producers and relative order on both sides. */
#include "bi_builder.h"

enum scenario {
   EIGHT, AT_64, AFTER_MESSAGE, SEVEN, AT_65, FIRST_DISCARD, OTHER_BLOCK,
   MESSAGE, PHYSICAL_SRC, PHYSICAL_DST, SPECIAL_FAU,
};

static void
check(enum scenario test)
{
   bi_context *ctx = rzalloc(NULL, bi_context);
   ctx->arch = 15;
   ctx->stage = MESA_SHADER_FRAGMENT;
   list_inithead(&ctx->blocks);
   bi_block blocks[2] = {0};
   ctx->num_blocks = test == OTHER_BLOCK ? 2 : 1;
   for (unsigned i = 0; i < ctx->num_blocks; ++i) {
      blocks[i].index = i;
      list_inithead(&blocks[i].instructions);
      list_addtail(&blocks[i].link, &ctx->blocks);
   }
   bi_builder b = bi_init_builder(ctx, bi_after_block(&blocks[0]));
   bi_instr *expected[68];
   unsigned n = 0;
   bi_index zero = va_zero_lut();
   unsigned prefix = test == AT_64 ? 55 : test == AT_65 ? 56 : 0;
   for (unsigned i = 0; i < prefix; ++i)
      expected[n++] = bi_nop(&b);
   if (test == FIRST_DISCARD)
      expected[n++] = bi_discard_f32(&b, zero, zero, BI_CMPF_NE);
   if (test == OTHER_BLOCK || test == AFTER_MESSAGE) {
      expected[n++] = bi_mov_i32_to(&b, bi_temp(ctx), zero);
      if (test == OTHER_BLOCK) {
         blocks[0].successors[0] = &blocks[1];
         util_dynarray_append(&blocks[1].predecessors, &blocks[0]);
         b = bi_init_builder(ctx, bi_after_block(&blocks[1]));
      } else {
         expected[n++] = bi_load_i32_to(&b, bi_temp(ctx), bi_fau(BIR_FAU_UNIFORM, false),
                                         bi_fau(BIR_FAU_UNIFORM, true), BI_SEG_UBO, 0);
      }
   }

   const bool move = test == EIGHT || test == AT_64 || test == AFTER_MESSAGE;
   bi_instr *a = bi_fadd_f32_to(&b, bi_temp(ctx), zero, zero);
   if (!move)
      expected[n++] = a;
   if (test == MESSAGE)
      expected[n++] = bi_load_i32_to(&b, bi_temp(ctx), bi_fau(BIR_FAU_UNIFORM, false),
                                      bi_fau(BIR_FAU_UNIFORM, true), BI_SEG_UBO, 0);
   bi_index root = bi_temp(ctx);
   expected[n++] = bi_fadd_f32_to(&b, root, zero, zero);
   bi_index dst = test == PHYSICAL_DST ? bi_register(6) : bi_temp(ctx);
   bi_index src = test == PHYSICAL_SRC ? bi_register(8) :
                  test == SPECIAL_FAU ? bi_fau(BIR_FAU_LANE_ID, false) : zero;
   bi_instr *x = bi_fadd_f32_to(&b, dst, a->dest[0], src);
   if (!move)
      expected[n++] = x;
   bi_index pair = bi_temp(ctx);
   expected[n++] = bi_shaddx_u64_to(&b, pair, bi_fau(BIR_FAU_UNIFORM, false), root, 0);
   bi_instr *split = bi_split_i32_to(&b, 2, pair);
   split->dest[0] = bi_temp(ctx);
   split->dest[1] = bi_temp(ctx);
   expected[n++] = split;
   bi_instr *y = NULL;
   if (test != SEVEN) {
      y = bi_fadd_f32_to(&b, bi_temp(ctx), dst, split->dest[1]);
      if (!move)
         expected[n++] = y;
   }
   bi_index left = bi_temp(ctx), right = bi_temp(ctx);
   expected[n++] = bi_fadd_f32_to(&b, left, root, zero);
   expected[n++] = bi_fadd_f32_to(&b, right, zero, zero);
   expected[n++] = bi_discard_f32(&b, left, right, BI_CMPF_LT);
   if (move) {
      expected[n++] = a;
      expected[n++] = x;
      expected[n++] = y;
   }
   expected[n++] = bi_mov_i32_to(&b, bi_temp(ctx), y ? y->dest[0] : dst);

   bi_opt_early_discard(ctx);
   unsigned i = 0;
   bi_foreach_block(ctx, block) {
      bi_foreach_instr_in_block(block, I) {
         if (i >= n || I != expected[i] || block != &blocks[test == OTHER_BLOCK && i > 0]) {
            fprintf(stderr, "early discard case %u failed at instruction %u\n", test, i);
            abort();
         }
         ++i;
      }
   }
   if (i != n)
      abort();
   util_dynarray_fini(&blocks[1].predecessors);
   ralloc_free(ctx);
}

int
main(void)
{
   for (enum scenario test = EIGHT; test <= SPECIAL_FAU; ++test)
      check(test);
   puts("v15 early discard dependencies passed");
   return 0;
}
