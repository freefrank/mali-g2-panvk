/* Moving the second fetch must preserve post-RA physical register lifetimes. */
#include "bi_builder.h"
#include "valhall/va_compiler.h"

enum scenario {
   PAIR, MAX_GAP, TOO_FAR, NO_CONSUMER, OTHER_XY, FIRST_UNMARKED, SECOND_UNMARKED,
   FIRST_WRITES_XY, FIRST_WRITES_HANDLE, WRITE_Y, WRITE_HANDLE,
   READ_RESULT, WRITE_RESULT, MESSAGE, CROSS_BLOCK, EXTRA_STAGING, OFFSET,
};

static bi_instr *
fetch(bi_builder *b, unsigned dst, unsigned xy, unsigned handle)
{
   bi_instr *I = bi_tex_fetch_to(b, bi_register(dst), bi_register(xy),
                                 bi_register(handle), bi_register(handle + 1),
                                 false, BI_DIMENSION_2D, BI_REGISTER_FORMAT_F32,
                                 false, false, 0xf, 2);
   I->g2_linear_fetch = true;
   return I;
}

static void
check(enum scenario test)
{
   bi_context *ctx = rzalloc(NULL, bi_context);
   ctx->arch = 15;
   ctx->stage = MESA_SHADER_COMPUTE;
   ctx->info.work_reg_count = 32;
   list_inithead(&ctx->blocks);
   bi_block blocks[2] = {0};
   ctx->num_blocks = ARRAY_SIZE(blocks);
   for (unsigned i = 0; i < ctx->num_blocks; ++i) {
      blocks[i].index = i;
      list_inithead(&blocks[i].instructions);
      list_addtail(&blocks[i].link, &ctx->blocks);
   }
   blocks[0].successors[0] = &blocks[1];
   util_dynarray_append(&blocks[1].predecessors, &blocks[0]);

   bi_builder b = bi_init_builder(ctx, bi_after_block(&blocks[0]));
   const bool pair = test == PAIR || test == MAX_GAP;
   bi_instr *expected[16];
   unsigned n = pair ? 2 : 1;
   /* A writes r8..11, B writes r16..19. Exercise the last word of each
    * range, including the Y coordinate and upper descriptor word.
    */
   unsigned xy = test == FIRST_WRITES_XY ? 10 : 2;
   bi_instr *a = expected[0] = fetch(&b, 8, xy, 24);
   a->g2_linear_fetch = test != FIRST_UNMARKED;
   unsigned dst = test == WRITE_Y ? 3 : test == WRITE_HANDLE ? 29 :
                  test == WRITE_RESULT ? 19 : 12;
   expected[n++] = bi_fadd_f32_to(&b, bi_register(dst),
                                   bi_register(test == NO_CONSUMER ? 6 : 11),
                                   bi_register(test == READ_RESULT ? 19 : 7));
   unsigned gap = test == TOO_FAR ? 13 : test == MAX_GAP ? 12 : 2;
   for (unsigned i = 1; i < gap; ++i)
      expected[n++] = bi_fadd_f32_to(&b, bi_register(14), bi_register(12), bi_register(7));
   if (test == MESSAGE)
      expected[n++] = bi_load_tl(&b, 32, bi_register(22), 0);
   if (test == CROSS_BLOCK)
      b = bi_init_builder(ctx, bi_after_block(&blocks[1]));
   bi_instr *z = fetch(&b, 16, test == OTHER_XY ? 4 : xy,
                       test == FIRST_WRITES_HANDLE ? 10 : 28);
   z->g2_linear_fetch = test != SECOND_UNMARKED;
   if (test == EXTRA_STAGING)
      z->sr_count = 3;
   if (test == OFFSET)
      z->texel_offset = true;
   expected[pair ? 1 : n++] = z;

   bi_opt_pair_fetches(ctx);
   unsigned i = 0;
   bi_foreach_block(ctx, block) {
      bi_foreach_instr_in_block(block, I) {
         if (i >= n || I != expected[i] ||
             block != &blocks[test == CROSS_BLOCK && I == z]) {
            fprintf(stderr, "fetch pair scenario %u failed at instruction %u\n", test, i);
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
   for (enum scenario test = PAIR; test <= OFFSET; ++test)
      check(test);
   puts("v15 fetch pair hazards passed");
   return 0;
}
