#include <stdio.h>
#include "csf/panvk_vX_cmd_draw.c"

static struct panvk_cmd_buffer cmd;
static struct panvk_descriptor_set set;
static struct panvk_shader_variant shader, other;
static const uint64_t gpu = 0x80000;

static void
check_reuse(unsigned stage, const struct panvk_shader_variant *sh, bool dirty,
            uint64_t cur, bool expect, bool cacheable)
{
   bool known;
   bool hit = g2_promo_reuse(&cmd, stage, sh, dirty, cur, &known);
   if (known != cacheable || hit != expect)
      abort();
   if (known && !hit) {
      if (cmd.state.g2_promo_last[stage].fau)
         abort();
      cmd.state.g2_promo_last[stage].fau = gpu;
   }
}

struct output {
   uint64_t stream[1024];
   uint32_t data[192];
   unsigned count;
};

static void
record(struct output *out, int stage)
{
   memset(out, 0, sizeof(*out));
   memset(out->data, 0xff, sizeof(out->data));
   struct cs_builder b;
   struct cs_builder_conf conf = {.nr_registers = 128};
   cs_builder_init(&b, &conf, (struct cs_buffer){
      .cpu = out->stream, .gpu = 4096, .capacity = ARRAY_SIZE(out->stream)});
   struct pan_ptr fau = {.gpu = gpu, .cpu = out->data};
   g2_copy_promoted_consts(&cmd, &b, &shader, fau, 2, stage);
   if (!cs_is_valid(&b) || b.cur_ls_tracker->pending_stores)
      abort();
   out->count = b.cur_chunk.pos;
   cs_builder_fini(&b);
}

/* Model each loaded word by its byte address. */
static void
execute(struct output *out)
{
   uint32_t regs[128] = {0};
   for (unsigned i = 0; i < out->count; i++) {
      pan_cast_and_unpack(&out->stream[i], CS_BASE, base);
      switch (base.opcode) {
      case MALI_CS_OPCODE_MOVE48: {
         pan_cast_and_unpack(&out->stream[i], CS_MOVE48, m);
         if (m.destination >= 127)
            abort();
         regs[m.destination] = m.immediate;
         regs[m.destination + 1] = m.immediate >> 32;
         break;
      }
      case MALI_CS_OPCODE_MOVE32: {
         pan_cast_and_unpack(&out->stream[i], CS_MOVE32, m);
         if (m.destination >= 128)
            abort();
         regs[m.destination] = m.immediate;
         break;
      }
      case MALI_CS_OPCODE_LOAD_MULTIPLE: {
         pan_cast_and_unpack(&out->stream[i], CS_LOAD_MULTIPLE, ld);
         u_foreach_bit(w, ld.mask) {
            if (ld.address >= 128 || ld.base_register + w >= 128)
               abort();
            regs[ld.base_register + w] = regs[ld.address] + ld.offset + 4 * w;
         }
         break;
      }
      case MALI_CS_OPCODE_STORE_MULTIPLE: {
         pan_cast_and_unpack(&out->stream[i], CS_STORE_MULTIPLE, st);
         u_foreach_bit(w, st.mask) {
            if (st.address >= 128 || st.base_register + w >= 128)
               abort();
            unsigned idx = (regs[st.address] + st.offset - gpu) / 4 + w;
            if (idx >= ARRAY_SIZE(out->data) || out->data[idx] != UINT32_MAX)
               abort();
            out->data[idx] = regs[st.base_register + w];
         }
         break;
      }
      case MALI_CS_OPCODE_WAIT:
         break;
      default:
         abort();
      }
   }
}

static void
check_copy(unsigned stage, unsigned size, unsigned off, uint64_t push)
{
   struct panvk_descriptor_state *ds = &cmd.state.gfx.desc_state;
   set.dyn_bufs[0].dev_addr = 0x20000;
   set.dyn_bufs[0].size = size;
   ds->dyn_buf_offsets[0][0] = off;
   cmd.state.push_constants.data[0] = push;
   check_reuse(stage, &shader, true, gpu, false, true);
   struct output cached, direct;
   record(&cached, stage);
   record(&direct, -1);
   if (memcmp(&cached, &direct, sizeof(cached)))
      abort();
   check_reuse(stage, &shader, false, gpu, true, true);
   execute(&cached);
   uint32_t want[96];
   memset(want, 0xff, sizeof(want));
   want[16] = align(size, 16);
   want[33] = 56;
   for (unsigned i = 0; i < 16; i++) {
      want[i] = push ? push + 4 * i : 0;
      want[17 + i] = 8 + 4 * (i + 1) <= size ? 0x20000 + off + 8 + 4 * i : 0;
      want[34 + i] = i < 14 ? 0x40000 + 4 * i : 0;
      want[50 + i] = 0;
   }
   for (unsigned i = 0; i < 2; i++) {
      if (memcmp(&cached.data[96 * i], want, sizeof(want)))
         abort();
   }
}

int
main(void)
{
   static struct mali_buffer_packed desc;
   pan_pack(&desc, BUFFER, cfg) {
      cfg.address = 0x40000;
      cfg.size = 56;
   }
   set.desc_count = 1;
   set.descs.host = &desc;
   cmd.state.gfx.desc_state.sets[0] = &set;
   shader.fau = (struct panvk_shader_fau_info){
      .total_count = 48, .promo_count = 6, .promo = {
         {.src = PANVK_G2_PROMO_PUSH_PTR, .nwords = 16},
         {.src = PANVK_G2_PROMO_DYN_SIZE, .nwords = 1, .fau_word = 16},
         {.src = PANVK_G2_PROMO_DYN_UBO, .nwords = 16, .fau_word = 17, .src_off = 8},
         {.src = PANVK_G2_PROMO_SET_SIZE, .nwords = 1, .fau_word = 33},
         {.src = PANVK_G2_PROMO_SET_UBO, .nwords = 16, .fau_word = 34},
         {.src = PANVK_G2_PROMO_SET_UBO, .nwords = 16, .fau_word = 50, .ptr_word = 1},
      },
   };
   const unsigned sizes[] = {0, 7, 8, 9, 11, 12, 15, 16, 32, 71, 72, 73, 256};
   for (unsigned stage = 0; stage < 2; stage++) {
      for (unsigned i = 0; i < ARRAY_SIZE(sizes); i++) {
         for (unsigned mask = 0; mask < 4; mask++)
            check_copy(stage, sizes[i], mask & 1 ? 256 : 0, mask & 2 ? 0x10000 : 0);
      }
      cmd.state.gfx.desc_state.dyn_buf_offsets[0][0] += 256;
      check_reuse(stage, &shader, false, gpu, false, true);
      check_reuse(stage, &shader, false, gpu, true, true);
      cmd.state.g2_write_gen++;
      check_reuse(stage, &shader, false, gpu, false, true);
      check_reuse(stage, &shader, false, gpu + 8, false, true);
      set.dyn_bufs[0].size = 272;
      check_reuse(stage, &shader, false, gpu, false, true);
      set.dyn_bufs[0].size = 15;
      check_reuse(stage, &shader, false, gpu, false, true);
      set.dyn_bufs[0].size = 16;
      check_reuse(stage, &shader, false, gpu, false, true);
      other = shader;
      other.fau.indexed.stride = 16;
      other.fau.indexed.buffer.src = PANVK_G2_PROMO_DYN_UBO;
      other.fau.indexed.buffer.src_index = 1;
      check_reuse(stage, &other, false, gpu, false, true);
      check_reuse(stage, &other, false, gpu, true, true);
      set.dyn_bufs[1].dev_addr += 0x60000;
      set.dyn_bufs[1].size = 64;
      check_reuse(stage, &other, false, gpu, false, true);
      set.dyn_bufs[1].size = 128;
      check_reuse(stage, &other, false, gpu, false, true);
      other.fau.promo_count = PANVK_G2_MAX_PROMO_RUNS;
      check_reuse(stage, &other, false, gpu, false, false);
      if (cmd.state.g2_promo_last[stage].shader)
         abort();
   }
   printf("Promoted constants: %u copies and both stage caches passed\n",
          (unsigned)ARRAY_SIZE(sizes) * 8);
   return 0;
}
