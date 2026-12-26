/* Check the final wait placement as well as the interpolation update mode. */
#include "bi_builder.h"
#include "valhall/va_compiler.h"
#include "valhall/valhall_enums.h"

enum scenario {
   PAIR, CHAIN, NEXT_STORE, CHAIN_OVERLAP, SPLIT_USE, OVERLAP, SAME_SLOT, NONZERO_TABLE, NOT_CENTER,
   FIRST_NOT_CENTER, SPECIAL_SRC, HALF_SRC, HALF_DST, GAP, ACROSS_BLOCK,
   INTERNAL, BLEND, OLD_ARCH, OTHER_STAGE,
};

static bi_instr *
varying(bi_builder *b, unsigned dst, unsigned offset)
{
   return bi_ld_var_buf_imm_f32_to(b, bi_register(dst), va_zero_lut(),
                                   BI_REGISTER_FORMAT_F32, BI_SAMPLE_CENTER,
                                   BI_SOURCE_FORMAT_F32, BI_UPDATE_STORE,
                                   BI_VECSIZE_V4, offset);
}

static void
check(enum scenario test, bool enabled)
{
   struct pan_compile_inputs inputs = {.is_blend = test == BLEND};
   bi_context *ctx = rzalloc(NULL, bi_context);
   ctx->inputs = &inputs;
   ctx->nir = rzalloc(ctx, nir_shader);
   ctx->nir->info.internal = test == INTERNAL;
   ctx->arch = test == OLD_ARCH ? 14 : 15;
   ctx->stage = test == OTHER_STAGE ? MESA_SHADER_VERTEX : MESA_SHADER_FRAGMENT;
   ctx->info.work_reg_count = 32;
   list_inithead(&ctx->blocks);
   bi_block blocks[2] = {0};
   ctx->num_blocks = test == ACROSS_BLOCK ? 2 : 1;
   for (unsigned i = 0; i < ctx->num_blocks; ++i) {
      blocks[i].index = i;
      list_inithead(&blocks[i].instructions);
      list_addtail(&blocks[i].link, &ctx->blocks);
   }

   bi_builder b = bi_init_builder(ctx, bi_after_block(&blocks[0]));
   bi_instr *first = varying(&b, 4, 0);
   if (test == ACROSS_BLOCK) {
      blocks[0].successors[0] = &blocks[1];
      util_dynarray_append(&blocks[1].predecessors, &blocks[0]);
      b = bi_init_builder(ctx, bi_after_block(&blocks[1]));
   }
   if (test == GAP)
      bi_mov_i32_to(&b, bi_register(21), bi_register(22));
   bi_instr *second = varying(&b, test == OVERLAP ? 6 : 8, 16);
   switch (test) {
   case NONZERO_TABLE: second->table = 1; break;
   case NOT_CENTER: second->sample = BI_SAMPLE_CENTROID; break;
   case FIRST_NOT_CENTER: first->sample = BI_SAMPLE_SAMPLE; break;
   case SPECIAL_SRC: second->src[0] = bi_register(24); break;
   case HALF_SRC: second->source_format = BI_SOURCE_FORMAT_F16; break;
   case HALF_DST: second->register_format = BI_REGISTER_FORMAT_F16; break;
   default: break;
   }

   bi_instr *third = NULL;
   if (test == CHAIN || test == NEXT_STORE || test == CHAIN_OVERLAP) {
      third = varying(&b, test == CHAIN_OVERLAP ? 4 : 12, 32);
      if (test == NEXT_STORE)
         third->sample = BI_SAMPLE_CENTROID;
   }
   bi_instr *use = bi_fadd_f32_to(&b, bi_register(16), bi_register(7),
                                   bi_register(test == SPLIT_USE ? 20 : 9));
   if (third)
      bi_fadd_f32_to(&b, bi_register(17), bi_register(third->dest[0].value + 3), bi_register(16));
   if (test == SPLIT_USE)
      bi_fadd_f32_to(&b, bi_register(17), bi_register(11), bi_register(16));

   va_assign_slots(ctx);
   if (test == SAME_SLOT)
      second->slot = first->slot;
   va_insert_flow_control_nops(ctx);
   va_merge_flow(ctx);

   bool reuse = enabled && test <= SPLIT_USE;
   bool ok = first->update == BI_UPDATE_STORE && !va_g2_validate_flow(ctx) &&
             second->update == (reuse ? BI_UPDATE_RETRIEVE : BI_UPDATE_STORE);
   if (third)
      ok &= third->update == (enabled && test == CHAIN ? BI_UPDATE_RETRIEVE : BI_UPDATE_STORE);
   if (test == SPLIT_USE && enabled)
      ok &= second->flow == VA_FLOW_WAIT0 && use->flow == VA_FLOW_WAIT1;
   if (test == PAIR || test == NEXT_STORE || test == CHAIN_OVERLAP) {
      /* The consumer needs both results. A later STORE must also wait on
       * both varyings, even though it touches neither output register.
       */
      if (enabled)
         ok &= bi_next_op(first) == second &&
               (first->flow == VA_FLOW_NONE || first->flow == VA_FLOW_DISCARD);
      else
         ok &= first->flow == VA_FLOW_WAIT0;
      ok &= second->flow == (enabled ? VA_FLOW_WAIT01 : VA_FLOW_WAIT1);
   }
   if (!ok) {
      fprintf(stderr, "center varying case %u enabled=%u updates=%u,%u flows=%u,%u\n",
              test, enabled, first->update, second->update, first->flow, second->flow);
      abort();
   }
   util_dynarray_fini(&blocks[1].predecessors);
   ralloc_free(ctx);
}

int
main(int argc, char **argv)
{
   if (argc != 2)
      return 1;
   for (enum scenario test = PAIR; test <= OTHER_STAGE; ++test)
      check(test, atoi(argv[1]) != 0);
   puts("v15 center varying waits passed");
   return 0;
}
