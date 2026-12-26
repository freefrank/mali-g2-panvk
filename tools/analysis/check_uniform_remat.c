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

enum phi_case {
   FOLD_PHI, READ_BEFORE, READ_NOW, UNUSED_PHI, ALREADY_STORED,
   CRITICAL_EDGE, WIDE_PHI, NOT_AT_ENTRY, FOLD_DISABLED, PHI_CASES,
};

/* Evict a loop-carried value. Only a phi not yet read may define its slot
 * directly. Exercise limit() so the fallback store and S are checked too. */
static void
check_header_phi(enum phi_case test)
{
   bi_context *shader = rzalloc(NULL, bi_context);
   shader->arch = 15;
   bi_block pred = {0}, header = {.index = 1, .loop_header = true}, other = {0};
   list_inithead(&shader->blocks);
   list_inithead(&pred.instructions);
   list_inithead(&header.instructions);
   list_addtail(&pred.link, &shader->blocks);
   list_addtail(&header.link, &shader->blocks);
   util_dynarray_init(&header.predecessors, shader);
   util_dynarray_init(&other.predecessors, shader);
   bi_block_add_successor(&pred, &header);
   bi_block_add_successor(&header, &header);
   if (test == CRITICAL_EDGE)
      bi_block_add_successor(&pred, &other);

   bi_builder b = bi_init_builder(shader, bi_after_block(&pred));
   bi_instr *init = bi_mov_i32_to(&b, bi_temp(shader), bi_register(0));
   b = bi_init_builder(shader, bi_after_block(&header));
   bi_instr *phi = bi_phi_to(&b, bi_temp(shader), 2);
   phi->src[0] = init->dest[0];
   phi->src[1] = phi->dest[0];
   bi_instr *I = bi_mov_i32_to(&b, bi_temp(shader),
                                test == READ_NOW ? phi->dest[0] : init->dest[0]);

   struct spill_block blocks[2] = {0};
   struct spill_block *sb = &blocks[1];
   if (test != NOT_AT_ENTRY)
      sb->W_entry[sb->nW_entry++] = 1;
   sb->W_entry[sb->nW_entry++] = 0;
   init_next_uses(&sb->next_use_in, shader);
   const unsigned ip = 7;
   if (test != UNUSED_PHI)
      set_next_use(&sb->next_use_in, 1, test == READ_BEFORE ? ip - 1 :
                                         test == READ_NOW ? ip : ip + 1);
   bi_instr *defs[] = {init, phi, I}, *remat[3] = {0};
   bi_block *origins[] = {&pred, &header, &header};
   uint32_t sizes[] = {1, test == WIDE_PHI ? 2 : 1, 1};
   dist_t next[] = {ip, test == UNUSED_PHI ? DIST_INFINITY : ip + 1, ip + 2};
   BITSET_WORD w = 3, s = 0, stored = test == ALREADY_STORED ? 2 : 0;
   struct spill_ctx ctx = {
      .shader = shader, .block = &header, .blocks = blocks,
      .W = &w, .S = &s, .nW = 1 + sizes[1], .next_uses = next, .ip = ip,
      .size = sizes, .remat = remat, .n_alloc = 3, .spill_base = 3,
      .spill_map_store = &stored, .ssa_defs = defs, .ssa_def_blocks = origins,
      .spill_header_phi = test != FOLD_DISABLED, .arch = 15,
   };
   if (test == UNUSED_PHI && g2_spill_header_phi(&ctx, 1))
      abort();
   limit(&ctx, I, 1);
   bool fold = test == FOLD_PHI;
   bool keep_entry = !fold && test != NOT_AT_ENTRY;
   if (ctx.nW != 1 || w != 1 || s != (test == UNUSED_PHI ? 0 : 2) || stored != s ||
       phi->dest[0].memory != fold || phi->dest[0].value != (fold ? 4 : 1) ||
       sb->nW_entry != (keep_entry ? 2 : 1) || sb->W_entry[sb->nW_entry - 1] != 0 ||
       (keep_entry && sb->W_entry[0] != 1))
      abort();
   bi_instr *prev = bi_prev_op(I);
   if (!fold && test != ALREADY_STORED && test != UNUSED_PHI) {
      if (prev->op != BI_OPCODE_MEMMOV || prev->src[0].memory || prev->src[0].value != 1 ||
          !prev->dest[0].memory || prev->dest[0].value != 4)
         abort();
      prev = bi_prev_op(prev);
   }
   if (prev != phi)
      abort();

   if (fold) {
      /* The backedge carries the same slot, with no register round trip. */
      unsigned node = 1;
      sb->S_exit = &node;
      sb->nS_exit = 1;
      sb->W_exit[sb->nW_exit++] = 0;
      insert_coupling_code(&ctx, &header, &header);
      if (!phi->src[1].memory || phi->src[1].value != 4 ||
          bi_prev_op(I) != phi || I->link.next != &header.instructions)
         abort();
   }
   destroy_next_uses(&sb->next_use_in);
   ralloc_free(shader);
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
   for (unsigned i = 0; i < PHI_CASES; i++)
      check_header_phi(i);
   for (unsigned i = 0; i < 4; i++)
      check_conversion(&b, i & 1, i & 2);
   ralloc_free(ctx);
   puts("v15 backed spills, loop header phis and uniform conversion rematerialization passed");
}
