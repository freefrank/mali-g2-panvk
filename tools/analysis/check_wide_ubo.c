#include "bi_builder.h"
#include "bi_pressure_schedule.c"

static bi_index
load_row(bi_builder *b, unsigned width, enum bi_seg seg, bi_index address)
{
   bi_index value = bi_temp(b->shader);
   bi_ld_pka_to(b, width, value, address, bi_imm_u32(1))->seg = seg;
   bi_instr *split = bi_split_i32_to(b, width / 32, value);
   for (unsigned i = 0; i < split->nr_dests; i++)
      split->dest[i] = bi_temp(b->shader);
   return split->dest[0];
}

static void
check(unsigned width, enum bi_seg seg, unsigned gap, bool barrier, bool dependent)
{
   bi_context *ctx = rzalloc(NULL, bi_context);
   ctx->arch = 15;
   ctx->stage = MESA_SHADER_VERTEX;
   ctx->g2_latency = BITFIELD_BIT(17);
   ctx->num_blocks = 1;
   list_inithead(&ctx->blocks);
   bi_block *block = rzalloc(ctx, bi_block);
   list_inithead(&block->instructions);
   list_addtail(&block->link, &ctx->blocks);
   bi_builder b = bi_init_builder(ctx, bi_after_block(block));
   bi_index x = load_row(&b, 128, BI_SEG_UBO, bi_imm_u32(0));
   for (unsigned i = 0; i < gap; i++)
      x = bi_iadd_imm_i32(&b, x, 1);
   if (barrier)
      bi_barrier(&b);
   bi_index y = load_row(&b, width, seg, dependent ? x : bi_imm_u32(16));
   bi_fadd_f32(&b, x, y);

   const bool eligible = width >= 96 && seg == BI_SEG_UBO && !barrier && gap + 5 <= 4096;
   if (g2_wide_ubo_block(block) != eligible)
      abort();
   bi_latency_schedule(ctx);
   unsigned pos = 0, second = 0;
   bool *defined = rzalloc_array(ctx, bool, ctx->ssa_alloc);
   bi_foreach_instr_in_block(block, I) {
      bi_foreach_ssa_src(I, s) {
         if (!defined[I->src[s].value])
            abort();
      }
      bi_foreach_dest(I, d) {
         if (defined[I->dest[d].value])
            abort();
         defined[I->dest[d].value] = true;
      }
      if (bi_get_opcode_props(I)->message == BIFROST_MESSAGE_LOAD)
         second = pos;
      pos++;
   }
   bool moved = second == 1;
   if (pos != gap + 5 + barrier || moved != (eligible && !dependent && gap <= 15)) {
      fprintf(stderr, "width=%u gap=%u barrier=%d dependent=%d second=%u count=%u\n",
              width, gap, barrier, dependent, second, pos);
      abort();
   }
   ralloc_free(ctx);
}

int
main(void)
{
   const unsigned gaps[] = {0, 1, 14, 15, 16, 17, 30, 31, 32, 63, 64, 4091, 4092};
   for (unsigned i = 0; i < ARRAY_SIZE(gaps); i++) {
      check(128, BI_SEG_UBO, gaps[i], false, false);
      check(96, BI_SEG_UBO, gaps[i], false, false);
      check(64, BI_SEG_UBO, gaps[i], false, false);
      check(128, BI_SEG_UBO, gaps[i], true, false);
      check(128, BI_SEG_UBO, gaps[i], false, true);
      check(128, BI_SEG_WLS, gaps[i], false, false);
   }
   printf("Wide UBO scheduling: %u cases passed\n", (unsigned)ARRAY_SIZE(gaps) * 6);
   return 0;
}
