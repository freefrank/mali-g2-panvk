/* BLEND colours for successive render targets share precoloured registers. */
#include "bi_builder.h"
#include "valhall/va_compiler.h"

static void
check_order(bi_block *block, unsigned targets, bool latency)
{
   unsigned rt = 0, loads = 0;
   bi_index staged = bi_null();
   bi_foreach_instr_in_block(block, I) {
      switch (I->op) {
      case BI_OPCODE_LOAD_I32:
         loads++;
         break;
      case BI_OPCODE_FADD_F32:
         /* Independent reads can still issue together before the first use. */
         if (latency && loads != 2)
            abort();
         break;
      case BI_OPCODE_COLLECT_I32:
         if (!bi_is_null(staged)) {
            fprintf(stderr, "%s scheduling: colour %u overwrote %u before BLEND %u\n",
                    latency ? "latency" : "pressure", I->dest[0].value, staged.value, rt);
            abort();
         }
         staged = I->dest[0];
         break;
      case BI_OPCODE_BLEND:
         if (I->blend_target != rt || !bi_is_equiv(staged, I->src[0]))
            abort();
         staged = bi_null();
         rt++;
         break;
      default:
         break;
      }
   }
   if (rt != targets || loads != 2 || !bi_is_null(staged))
      abort();
}

static void
check(unsigned targets, unsigned mode)
{
   bi_context *ctx = rzalloc(NULL, bi_context);
   ctx->arch = 15;
   ctx->stage = MESA_SHADER_FRAGMENT;
   ctx->g2_latency = BITFIELD_BIT(0) | BITFIELD_BIT(2);
   ctx->g2_sched_mode = mode;
   ctx->num_blocks = 1;
   list_inithead(&ctx->blocks);
   bi_block *block = rzalloc(ctx, bi_block);
   list_inithead(&block->instructions);
   list_addtail(&block->link, &ctx->blocks);
   bi_builder b = bi_init_builder(ctx, bi_after_block(block));
   bi_index coverage = bi_mov_i32(&b, bi_register(0));

   /* The first colour waits for both loads. Later colours are ready
    * immediately, tempting the latency scheduler to stage them too early.
    */
   bi_index sum = va_zero_lut();
   for (unsigned i = 0; i < 2; ++i) {
      bi_index x = bi_temp(ctx);
      bi_load_i32_to(&b, x, bi_fau(BIR_FAU_UNIFORM, false),
                     bi_fau(BIR_FAU_UNIFORM, true), BI_SEG_UBO, i * 4);
      sum = bi_fadd_f32(&b, x, sum);
   }

   for (unsigned rt = 0; rt < targets; ++rt) {
      bi_index rgba = bi_temp(ctx);
      bi_instr *collect = bi_collect_i32_to(&b, rgba, 4);
      collect->src[0] = rt ? bi_fau(BIR_FAU_UNIFORM | rt, false) : sum;
      for (unsigned i = 1; i < 4; ++i)
         collect->src[i] = va_zero_lut();
      unsigned desc = BIR_FAU_UNIFORM | (8 + rt);
      bi_instr *blend = bi_blend_to(&b, bi_temp(ctx), rgba, coverage, bi_fau(desc, false),
                                    bi_fau(desc, true), bi_null(), BI_REGISTER_FORMAT_F32, 4, 0);
      blend->blend_target = rt;
   }

   bi_pressure_schedule(ctx);
   check_order(block, targets, false);
   bi_latency_schedule(ctx);
   check_order(block, targets, true);
   ralloc_free(ctx);
}

int
main(void)
{
   for (unsigned mode = 0; mode <= 1; ++mode) {
      check(2, mode);
      check(5, mode);
   }
   puts("v15 MRT staging passed");
   return 0;
}
