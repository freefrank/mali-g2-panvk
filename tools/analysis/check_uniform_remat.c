#include "bi_spill_ssa.c"

/* Two live scalars compete for one register. Only node 0 has a stack copy. */
static void
check_limit(bi_builder *b, bi_block *block)
{
   bi_instr *defs[3];
   bi_block *blocks[] = {block, block, block};
   uint32_t sizes[] = {1, 1, 1};
   for (unsigned i = 0; i < 3; i++)
      defs[i] = bi_mov_i32_to(b, bi_temp(b->shader), bi_register(i));

   const unsigned ip = 7;
   const struct {
      bool prefer, remat;
      dist_t backed_ip, other_ip;
      unsigned victim;
   } cases[] = {
      {false, false, ip + 1, ip + 128, 1},
      {true,  false, ip + 1, ip + 128, 0},
      {true,  false, ip + 1, ip + 130, 1},
      {true,  false, ip,     ip + 1,   1},
      {true,  true,  ip + 1, ip + 128, 1},
      {true,  false, DIST_INFINITY, ip + 200, 0},
      {true,  false, DIST_INFINITY - 128 + ip, DIST_INFINITY - 1, 1},
   };
   for (unsigned i = 0; i < ARRAY_SIZE(cases); i++) {
      BITSET_WORD w = 3, s = 1, stored = 0;
      dist_t next[] = {cases[i].backed_ip, cases[i].other_ip, ip + 256};
      bi_instr *remat[] = {cases[i].remat ? defs[0] : NULL, NULL, NULL};
      defs[0]->src[0] = cases[i].remat ? va_lut(5) : bi_register(0);
      defs[2]->src[0] = next[0] == ip ? defs[0]->dest[0] : bi_register(2);
      struct spill_ctx ctx = {
         .shader = b->shader, .block = block, .W = &w, .S = &s, .nW = 2,
         .ip = ip, .next_uses = next, .size = sizes, .remat = remat,
         .n_alloc = 3, .spill_base = 3, .spill_map_store = &stored,
         .ssa_defs = defs, .ssa_def_blocks = blocks, .prefer_backed = cases[i].prefer,
      };
      limit(&ctx, defs[2], 1);
      bool write = cases[i].victim == 1;
      if (ctx.nW != 1 || w != (write ? 1 : 2) || s != (write ? 3 : 1) ||
          stored != (write ? 2 : 0))
         abort();
      if (write) {
         bi_instr *spill = bi_prev_op(defs[2]);
         if (spill->op != BI_OPCODE_MEMMOV || spill->src[0].value != 1 ||
             !spill->dest[0].memory || spill->dest[0].value != ctx.spill_base + 1)
            abort();
         bi_remove_instruction(spill);
      }
      if (bi_prev_op(defs[2]) != defs[1])
         abort();
   }
}

static void
check_conversion(bi_builder *b, bool sign, bool high)
{
   bi_index word = bi_fau(BIR_FAU_UNIFORM | 23, high);
   bi_index original = bi_temp(b->shader);
   bi_instr *I = sign ? bi_s32_to_f32_to(b, original, word)
                      : bi_u32_to_f32_to(b, original, word);
   I->round = BI_ROUND_RTN;
   if (can_remat(I, false) || !can_remat(I, true))
      abort();

   struct spill_ctx ctx = {.remat = &I, .spill_max = 1};
   bi_index dst = bi_temp(b->shader);
   bi_instr *J = remat_to(b, dst, &ctx, 0);
   if (J == I || J->op != I->op || J->round != BI_ROUND_RTN ||
       !bi_is_value_equiv(J->src[0], word) || !bi_is_value_equiv(J->dest[0], dst))
      abort();

   I->dest[0].swizzle = BI_SWIZZLE_H00;
   if (can_remat(I, true))
      abort();
   I->dest[0] = original;
   I->dest[0].memory = true;
   if (can_remat(I, true))
      abort();
   I->dest[0] = original;
   bi_index invalid[] = {bi_fau(BIR_FAU_PROGRAM_COUNTER, false),
                         bi_fau(BIR_FAU_LANE_ID, high), va_lut(5),
                         bi_get_index(word.value), bi_register(7)};
   for (unsigned i = 0; i < ARRAY_SIZE(invalid); i++) {
      I->src[0] = invalid[i];
      if (can_remat(I, true))
         abort();
   }
}

int main(void)
{
   bi_context *ctx = rzalloc(NULL, bi_context);
   ctx->arch = 15;
   list_inithead(&ctx->blocks);
   bi_block block = {0};
   list_inithead(&block.instructions);
   list_addtail(&block.link, &ctx->blocks);
   bi_builder b = bi_init_builder(ctx, bi_after_block(&block));
   check_limit(&b, &block);
   for (unsigned i = 0; i < 4; i++)
      check_conversion(&b, i & 1, i & 2);
   ralloc_free(ctx);
   puts("v15 backed spill selection and uniform conversion rematerialization passed");
}
