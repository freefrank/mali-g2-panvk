#include "bi_builder.h"
#include "valhall/va_compiler.h"

enum hazard {
   SAFE, CHAIN, DIFFERENT_OFFSET, DIFFERENT_REG, WRITE_BASE, WRITE_TAIL,
   READ_NEW, HALF_WRITE, STORE, MESSAGE, BRANCH, CROSS_BLOCK, INDIRECT,
   NOT_FORCED, NOT_TLS, CROSS_ROW, REG_OVERFLOW, EARLY_READ, EARLY_WRITE,
};

static void
check(unsigned first, unsigned last, enum hazard hazard)
{
   const bool merge = hazard == SAFE || hazard == CHAIN;
   const bool partial = hazard == EARLY_READ || hazard == EARLY_WRITE;
   const unsigned reg = hazard == REG_OVERFLOW ? 62 : 4;
   const unsigned offset = hazard == CROSS_ROW ? 12 : 16;
   bi_context *ctx = rzalloc(NULL, bi_context);
   ctx->arch = 15;
   ctx->stage = MESA_SHADER_FRAGMENT;
   ctx->info.work_reg_count = 64;
   ctx->info.tls_size = 32;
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
   bi_instr *expected[8];
   unsigned count = 0;
   bi_instr *head = bi_load_tl(&b, first * 32, bi_register(reg), offset);
   expected[count++] = head;

   for (unsigned n = first; hazard == CHAIN && n < last; ++n) {
      expected[count++] = bi_fadd_f32_to(&b, bi_register(16 + n),
                                         bi_register(reg + n - 1), bi_register(22));
      if (n + 1 < last)
         bi_load_tl(&b, (n + 1) * 32, bi_register(reg), offset);
   }

   switch (hazard) {
   case CHAIN:
      break;
   case EARLY_READ:
   case EARLY_WRITE: {
      /* The first two loads can merge. The earlier access to the third
       * word must still block widening the combined load to three words.
       */
      bi_index extra = bi_register(reg + 2), other = bi_register(16);
      expected[count++] = hazard == EARLY_READ ? bi_mov_i32_to(&b, other, extra)
                                               : bi_mov_i32_to(&b, extra, other);
      bi_load_tl(&b, 64, bi_register(reg), offset);
      break;
   }
   case STORE:
      bi_store_tl(&b, 32, bi_register(10), offset);
      expected[count++] = bi_next_op(head);
      break;
   case MESSAGE:
      expected[count++] = bi_load_tl(&b, 32, bi_register(10), 0);
      break;
   case BRANCH:
      expected[count++] = bi_branchz_i16(&b, bi_register(10), bi_zero(), BI_CMPF_EQ);
      expected[count - 1]->branch_target = &blocks[1];
      break;
   case CROSS_BLOCK:
      b = bi_init_builder(ctx, bi_after_block(&blocks[1]));
      break;
   default: {
      unsigned tail = reg + MAX2(first, last) - 1;
      bi_index dst = bi_register(hazard == WRITE_BASE ? reg :
                                 hazard == WRITE_TAIL ? tail : 16);
      if (hazard == HALF_WRITE) {
         dst = bi_register(reg);
         dst.swizzle = BI_SWIZZLE_H00;
      }
      unsigned src = hazard == READ_NEW ? tail : dst.value == reg ? 24 : reg;
      expected[count++] = bi_mov_i32_to(&b, dst, bi_register(src));
      break;
   }
   }

   bi_index dst = bi_register(reg + (hazard == DIFFERENT_REG ? 2 : 0));
   bi_instr *end = bi_load_tl(&b, last * 32, dst, offset + (hazard == DIFFERENT_OFFSET ? 4 : 0));
   if (hazard == INDIRECT)
      end->src[0] = bi_register(24);
   if (hazard == NOT_FORCED)
      end->mem_access = VA_MEMORY_ACCESS_NONE;
   if (hazard == NOT_TLS)
      end->seg = BI_SEG_WLS;
   if (!merge)
      expected[count++] = end;

   /* Check instruction identity and order, not just the number of loads. */
   bool ok = bi_opt_reuse_tls_fills(ctx) == (merge || partial);
   unsigned i = 0;
   bi_foreach_instr_global(ctx, I) {
      ok &= i < count && I == expected[i];
      ++i;
   }
   ok &= i == count && head->byte_offset == offset && head->dest[0].value == reg;
   ok &= va_direct_tls_words(head) == (merge ? MAX2(first, last) : partial ? 2 : first);
   if (!merge)
      ok &= bi_count_write_registers(end, 0) == last;
   if (!ok || bi_opt_reuse_tls_fills(ctx)) {
      fprintf(stderr, "TLS fill reuse failed: first=%u last=%u hazard=%u\n",
              first, last, hazard);
      abort();
   }
   util_dynarray_fini(&blocks[1].predecessors);
   ralloc_free(ctx);
}

int
main(void)
{
   for (unsigned n = 1; n <= 4; ++n) {
      check(n, n, SAFE);
      if (n > 1) {
         check(1, n, CHAIN);
         check(n, 1, SAFE);
         check(n, 1, WRITE_TAIL);
      }
   }
   for (enum hazard h = DIFFERENT_OFFSET; h <= EARLY_WRITE; ++h)
      check(1, 3, h);
   puts("v15 TLS fill reuse passed");
   return 0;
}
