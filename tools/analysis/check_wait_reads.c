/* Exercise post-RA scheduling with explicit pending slots and register ranges. */
#include "valhall/va_insert_flow.c"

enum test_case {
   CHAIN, ALU_ONLY, FRAGMENT, VERTEX, WAITED_SLOT, READ_PENDING, OVERWRITE_PENDING,
   READ_ALU, OVERWRITE_ALU, CLOBBER_SRC, WAIT_ON_READ, UBO, STORAGE, BARRIER,
};

static bi_instr *
sample(bi_builder *b, unsigned dst, unsigned coord)
{
   bi_instr *tex = bi_tex_single_to(
      b, bi_register(dst), bi_register(coord), bi_register(32), bi_register(34),
      false, BI_DIMENSION_2D, BI_REGISTER_FORMAT_F32, false, false,
      BI_VA_LOD_MODE_ZERO_LOD, false, BI_WRITE_MASK_RGBA, 2);
   tex->slot = 1;
   return tex;
}

static void
check(enum test_case test)
{
   bi_context *ctx = rzalloc(NULL, bi_context);
   ctx->stage = test == FRAGMENT ? MESA_SHADER_FRAGMENT :
                test == VERTEX ? MESA_SHADER_VERTEX : MESA_SHADER_COMPUTE;
   ctx->arch = 15;
   ctx->num_blocks = 1;
   list_inithead(&ctx->blocks);
   bi_block block = {0};
   list_inithead(&block.instructions);
   list_addtail(&block.link, &ctx->blocks);
   block.scoreboard_in.write[0] = BITFIELD64_BIT(4) | BITFIELD64_BIT(7);
   bi_builder b = bi_init_builder(ctx, bi_after_block(&block));
   bi_instr *alu = bi_fadd_f32_to(&b, bi_register(10), bi_register(4), bi_register(14));
   alu->flow = 1;
   bi_instr *first;
   if (test == BARRIER) {
      first = bi_barrier(&b);
   } else if (test == UBO || test == STORAGE) {
      first = bi_load_i32_to(&b, bi_register(16), bi_register(28), bi_register(30),
                             test == UBO ? BI_SEG_UBO : BI_SEG_WLS, 0);
      first->slot = 1;
   } else {
      unsigned dst = test == OVERWRITE_PENDING ? 6 :
                     test == OVERWRITE_ALU ? 8 : test == CLOBBER_SRC ? 12 : 16;
      unsigned coord = test == READ_PENDING ? 6 : test == READ_ALU ? 10 : 28;
      first = sample(&b, dst, coord);
      if (test == WAITED_SLOT)
         first->slot = 0;
      if (test == WAIT_ON_READ)
         first->flow = 4;
   }
   bi_instr *second = sample(&b, 20, 30);
   bi_instr *use = bi_fadd_f32_to(&b, bi_register(24), bi_register(16), bi_register(20));
   use->flow = 2;
   bi_instr *blocked = sample(&b, 36, 16);
   g2_fill_waits(ctx, test != ALU_ONLY, false);

   const bool both = test == CHAIN || test == UBO;
   const bool any = both || test == FRAGMENT || test == VERTEX;
   bi_instr *expected[] = {any ? first : alu, both ? second : any ? alu : first,
                           both ? alu : second, use, blocked};
   unsigned i = 0;
   bi_foreach_instr_in_block(&block, I) {
      if (i >= ARRAY_SIZE(expected) || I != expected[i++]) {
         fprintf(stderr, "unexpected order in case %u at %u\n", test, i);
         abort();
      }
   }
   if (i != ARRAY_SIZE(expected) || alu->flow != 1 || use->flow != 2)
      abort();
   ralloc_free(ctx);
}

enum motion_case {
   INDEPENDENT, LEGACY, LATER_SLOT, LATER_OVERWRITE, TEX_RESULT, TEX_INPUT,
   ALU_RESULT, ALU_INPUT, CURRENT_SLOT, STOP_BARRIER, STOP_STORE, OWN_WAIT,
};

static void
check_motion(enum motion_case test)
{
   bi_context *ctx = rzalloc(NULL, bi_context);
   ctx->stage = MESA_SHADER_COMPUTE;
   ctx->arch = 15;
   ctx->num_blocks = 1;
   list_inithead(&ctx->blocks);
   bi_block block = {0};
   list_inithead(&block.instructions);
   list_addtail(&block.link, &ctx->blocks);
   block.scoreboard_in.write[0] = BITFIELD64_BIT(4) | BITFIELD64_BIT(5);
   block.scoreboard_in.write[2] = BITFIELD64_BIT(6) | BITFIELD64_BIT(7);
   bi_builder b = bi_init_builder(ctx, bi_after_block(&block));
   bi_instr *first = bi_fadd_f32_to(&b, bi_register(10), bi_register(4), bi_register(14));
   first->flow = 1;
   bi_instr *tex = sample(&b, 16, 28);
   bi_instr *later = bi_fadd_f32_to(&b, bi_register(20), bi_register(6), bi_register(24));
   unsigned later_wait = test == TEX_RESULT ? 6 : 4;
   later->flow = later_wait;
   bi_instr *stop = NULL;
   if (test == STOP_BARRIER)
      stop = bi_barrier(&b);
   if (test == STOP_STORE)
      stop = bi_store_i32(&b, bi_register(36), bi_register(38), bi_register(40), BI_SEG_WLS, 0);
   unsigned src = test == LATER_SLOT ? 7 : test == TEX_RESULT ? 19 :
                  test == ALU_RESULT ? 20 : test == CURRENT_SLOT ? 5 : 42;
   unsigned dst = test == LATER_OVERWRITE ? 7 : test == TEX_INPUT ? 29 :
                  test == ALU_INPUT ? 24 : 44;
   bi_instr *candidate = bi_fadd_f32_to(&b, bi_register(dst), bi_register(src), bi_register(46));
   candidate->flow = test == OWN_WAIT ? 2 : 0;
   g2_fill_waits(ctx, false, test != LEGACY);

   bool before_first = test == INDEPENDENT;
   bool before_later = test == LEGACY || test == TEX_INPUT || test == CURRENT_SLOT;
   bi_instr *expected[5];
   unsigned count = 0;
   if (before_first)
      expected[count++] = candidate;
   expected[count++] = first;
   expected[count++] = tex;
   if (before_later)
      expected[count++] = candidate;
   expected[count++] = later;
   if (stop)
      expected[count++] = stop;
   if (!before_first && !before_later)
      expected[count++] = candidate;
   unsigned i = 0;
   bi_foreach_instr_in_block(&block, I) {
      if (i >= count || I != expected[i++]) {
         fprintf(stderr, "unexpected ALU motion in case %u at %u\n", test, i);
         abort();
      }
   }
   if (i != count || first->flow != 1 || later->flow != later_wait || tex->flow ||
       candidate->flow != (test == OWN_WAIT ? 2 : 0))
      abort();
   ralloc_free(ctx);
}

enum vertex_case {
   ATTR, ATTR_IMM, PKA, LIMIT, WRITE_ADDRESS, READ_RESULT, WRITE_RESULT,
   PREV_TEX, PREV_PKA, PREV_BRANCH, PREV_BARRIER, PREV_FAU, PREV_FLOW,
   ONE_OFFSET, TWO_OFFSETS, OFFSET_BASE, OFFSET_READ, OFFSET_WRITE, OFFSET_FLOW,
   LOAD_TEX, LOAD_UBO, LOAD_STORAGE, LOAD_FAU, LOAD_FLOW,
};

static void
check_vertex(enum vertex_case test)
{
   bi_context *ctx = rzalloc(NULL, bi_context);
   ctx->stage = MESA_SHADER_VERTEX;
   ctx->arch = 15;
   ctx->num_blocks = 1;
   list_inithead(&ctx->blocks);
   bi_block block = {0};
   list_inithead(&block.instructions);
   list_addtail(&block.link, &ctx->blocks);
   bi_builder b = bi_init_builder(ctx, bi_after_block(&block));

   /* R16..19 is the destination. Exercise overlaps on the last word and
    * the last address operand, even with independent ALU in between.
    */
   bi_instr *stop = NULL;
   switch (test) {
   case WRITE_ADDRESS:
   case READ_RESULT:
   case WRITE_RESULT:
   case PREV_FAU:
   case PREV_FLOW: {
      unsigned dst = test == WRITE_ADDRESS ? 30 : test == WRITE_RESULT ? 19 : 10;
      bi_index src = test == PREV_FAU ? bi_fau(BIR_FAU_LANE_ID, false) :
                     bi_register(test == READ_RESULT ? 19 : 6);
      stop = bi_mov_i32_to(&b, bi_register(dst), src);
      stop->flow = test == PREV_FLOW ? 1 : 0;
      break;
   }
   case PREV_TEX:
      stop = sample(&b, 36, 40);
      break;
   case PREV_PKA:
      stop = bi_ld_pka_i128_to(&b, bi_register(36), bi_register(40), bi_register(42));
      stop->slot = 1;
      break;
   case PREV_BRANCH:
      stop = bi_jump(&b, bi_register(6));
      break;
   case PREV_BARRIER:
      stop = bi_barrier(&b);
      break;
   default:
      break;
   }

   /* R22 -> R24 -> R26 forms a two-add address chain. A hazard on the base
    * or intermediate register must block the group even though the load
    * itself only sees R26. A wait on the first add also pins the second.
    */
   bool two_offsets = test >= TWO_OFFSETS && test <= OFFSET_FLOW;
   bool has_offset = test == ONE_OFFSET || two_offsets;
   bi_instr *alu[25];
   unsigned count = test == LIMIT ? 25 : 2;
   for (unsigned i = 0; i < count; ++i) {
      unsigned dst = i == 1 && test == OFFSET_BASE ? 22 :
                     i == 1 && test == OFFSET_WRITE ? 24 : 8;
      unsigned src = i == 1 && test == OFFSET_READ ? 24 : 8;
      alu[i] = bi_fadd_f32_to(&b, bi_register(dst), bi_register(src), bi_register(12));
   }

   bi_index dst = bi_register(16), src0 = bi_register(26), src1 = bi_register(28);
   bi_index src2 = test == LOAD_FAU ? bi_fau(BIR_FAU_LANE_ID, false) : bi_register(30);
   bi_instr *first = NULL, *last = NULL;
   if (two_offsets) {
      first = bi_iadd_imm_i32_to(&b, bi_register(24), bi_register(22), 8);
      first->flow = test == OFFSET_FLOW ? 1 : 0;
   }
   if (has_offset)
      last = bi_iadd_imm_i32_to(&b, src0, bi_register(24), 16);

   bi_instr *load;
   if (test == ATTR_IMM)
      load = bi_ld_attr_imm_to(&b, dst, src0, src1, BI_REGISTER_FORMAT_F32,
                               BI_VECSIZE_V4, 1);
   else if (test == PKA || has_offset)
      load = bi_ld_pka_i128_to(&b, dst, src0, src1);
   else if (test == LOAD_TEX)
      load = sample(&b, 16, 26);
   else if (test == LOAD_UBO || test == LOAD_STORAGE)
      load = bi_load_i32_to(&b, dst, src0, src1,
                            test == LOAD_UBO ? BI_SEG_UBO : BI_SEG_WLS, 0);
   else
      load = bi_ld_attr_to(&b, dst, src0, src1, src2,
                           BI_REGISTER_FORMAT_F32, BI_VECSIZE_V4);
   load->slot = 2;
   load->flow = test == LOAD_FLOW ? 4 : 0;
   g2_advance_vertex_loads(ctx);

   /* Of 25 ALUs, only the last 24 may be crossed. */
   bool pinned = test >= OFFSET_BASE;
   unsigned pos = pinned ? count : test == LIMIT ? 1 : 0;
   bi_instr *expected[ARRAY_SIZE(alu) + 4];
   unsigned n = 0;
   if (stop)
      expected[n++] = stop;
   for (unsigned i = 0; i < pos; ++i)
      expected[n++] = alu[i];
   if (first)
      expected[n++] = first;
   if (last)
      expected[n++] = last;
   expected[n++] = load;
   for (unsigned i = pos; i < count; ++i)
      expected[n++] = alu[i];

   unsigned i = 0;
   bi_foreach_instr_in_block(&block, I) {
      if (i >= n || I != expected[i] ||
          I->flow != (I == stop && test == PREV_FLOW ? 1 :
                      I == first && test == OFFSET_FLOW ? 1 :
                      I == load && test == LOAD_FLOW ? 4 : 0)) {
         fprintf(stderr, "unexpected vertex load motion in case %u at %u\n", test, i);
         abort();
      }
      ++i;
   }
   if (i != n || load->slot != 2 ||
       ((test == PREV_TEX || test == PREV_PKA) && stop->slot != 1))
      abort();
   ralloc_free(ctx);
}

int main(void)
{
   for (unsigned i = CHAIN; i <= BARRIER; ++i)
      check(i);
   for (unsigned i = INDEPENDENT; i <= OWN_WAIT; ++i)
      check_motion(i);
   for (unsigned i = ATTR; i <= LOAD_FLOW; ++i)
      check_vertex(i);
   puts("v15 independent compute, vertex and fragment read scheduling passed");
}
