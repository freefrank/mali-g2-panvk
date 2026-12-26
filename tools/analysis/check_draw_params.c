#include <stdio.h>
#include "csf/panvk_vX_cmd_draw.c"
#include "decode_moves.h"

static unsigned
check_draw(uint32_t count, uint32_t instances, uint32_t first, int32_t base)
{
   const struct panvk_draw_info draw = {
      .vertex = {.count = count, .base = base},
      .instance = {.count = instances, .base = 123},
      .index.offset = first,
   };
   uint64_t buf[16];
   struct cs_builder b;
   struct cs_builder_conf conf = {.nr_registers = 96};
   cs_builder_init(&b, &conf, (struct cs_buffer){
      .cpu = buf, .gpu = 4096, .capacity = ARRAY_SIZE(buf)});
   emit_direct_draw_params(&b, &draw);
   const unsigned moves = b.cur_chunk.pos;
   if (!cs_is_valid(&b) || moves != 3u + (count > UINT16_MAX) + (first > UINT16_MAX))
      abort();

   uint32_t regs[96], want[96];
   for (unsigned r = 0; r < ARRAY_SIZE(regs); r++)
      want[r] = regs[r] = 0xdead0000u + r;
   want[32] = 0;
   want[33] = count;
   want[34] = instances;
   want[35] = first;
   want[36] = base;
   want[37] = 0;
   decode_moves(buf, moves, regs);
   if (memcmp(regs, want, sizeof(regs)))
      abort();
   cs_builder_fini(&b);
   return moves;
}

static void
check_index_state(uint64_t addr, uint64_t size, uint32_t varying, unsigned index_size)
{
   const struct panvk_draw_info draw = {
      .index = {.index_size = index_size, .buffer_size = size, .buffer_dev_addr = addr},
   };
   uint64_t buf[16];
   struct cs_builder b;
   struct cs_builder_conf conf = {.nr_registers = 96};
   cs_builder_init(&b, &conf, (struct cs_buffer){
      .cpu = buf, .gpu = 4096, .capacity = ARRAY_SIZE(buf)});
   prepare_index_and_varyings(&b, &draw, varying);
   const unsigned moves = b.cur_chunk.pos;
   unsigned expected = index_size ? 2u + (addr > 0xffffffffffffull) + (varying > UINT16_MAX) : 1u;
   if (!cs_is_valid(&b) || moves != expected)
      abort();

   uint32_t regs[96], want[96];
   for (unsigned r = 0; r < ARRAY_SIZE(regs); r++)
      want[r] = regs[r] = 0xdead0000u + r;
   if (index_size) {
      want[48] = addr;
      want[49] = addr >> 32;
      want[50] = size;
   }
   want[51] = varying;
   decode_moves(buf, moves, regs);
   if (memcmp(regs, want, sizeof(regs)))
      abort();
   cs_builder_fini(&b);
}

static void
check_vs_sampler(void)
{
   const uint32_t bytes = (MAX_VS_ATTRIBS + 1) * PANVK_DESCRIPTOR_SIZE;
   const unsigned variants = PANVK_VS_VARIANT_SW + 1;
   struct panvk_shader *shader =
      calloc(1, sizeof(*shader) + sizeof(shader->variants[0]) * variants);
   struct panvk_cmd_buffer *cmd = calloc(1, sizeof(*cmd));
   if (!cmd || !shader)
      abort();
   cmd->state.gfx.vs.shader = shader;
   shader->vk.stage = MESA_SHADER_VERTEX;
   shader->num_variants = variants;
   struct panvk_shader_desc_state *desc = &cmd->state.gfx.vs.desc;
   struct panvk_shader_variant *hw = &shader->variants[PANVK_VS_VARIANT_HW];
   struct panvk_shader_variant *sw = &shader->variants[PANVK_VS_VARIANT_SW];
   for (unsigned mask = 0; mask < 256; mask++) {
      gfx_state_clear_all_dirty(cmd);
      uint64_t addr = mask & 1 ? 0 : 0x100001000ull;
      uint32_t size = mask & 2 ? bytes - PANVK_DESCRIPTOR_SIZE :
                      mask & 4 ? bytes : bytes + 3 * PANVK_DESCRIPTOR_SIZE;
      desc->driver_set.dev_addr = addr;
      desc->driver_set.size = size;
      shader->desc_info.dyn_bufs.count = (mask >> 3) & 1;
      hw->info.attributes_read = mask & 16 ? BITFIELD64_BIT(VERT_ATTRIB_GENERIC0 + 31) : 0;
      sw->info.attributes_read = mask & 32 ? BITFIELD64_BIT(VERT_ATTRIB_GENERIC0) : 0;
      sw->spd.bo = mask & 64 ? 0x1000 : 0;
      unsigned repeat = mask & 128 ? 2 : 1;
      bool want = !(mask & (1 | 2 | 8 | 16 | 128)) && (mask & 96) != 96;
      if (g2_reuse_vs_sampler(cmd, repeat, vs_attribs_read(cmd)) != want ||
          !!gfx_state_dirty(cmd, DESC_STATE) != want ||
          desc->driver_set.dev_addr != addr || desc->driver_set.size != (want ? bytes : size))
         abort();
   }
   free(cmd);
   free(shader);
   puts("VS sampler reuse: 256 cases passed");
}

int main(int argc, char **argv)
{
   check_vs_sampler();
   const uint32_t edge[] = {0, 1, 65535, 65536, INT32_MAX, 0x80000000u, UINT32_MAX};
   unsigned cases = 0;
   for (unsigned i = 0; i < ARRAY_SIZE(edge); i++)
      for (unsigned j = 0; j < ARRAY_SIZE(edge); j++)
         for (unsigned k = 0; k < ARRAY_SIZE(edge); k++)
            for (unsigned l = 0; l < ARRAY_SIZE(edge); l++) {
               check_draw(edge[i], edge[j], edge[k], (int32_t)edge[l]);
               cases++;
            }
   printf("IDVS direct draw parameters: %u cases passed\n", cases);
   const uint64_t wide[] = {0, 1, UINT32_MAX, 1ull << 32, (1ull << 48) - 1, 1ull << 48, UINT64_MAX};
   const unsigned indices[] = {0, 1, 2, 4};
   cases = 0;
   for (unsigned i = 0; i < ARRAY_SIZE(wide); i++)
      for (unsigned j = 0; j < ARRAY_SIZE(wide); j++)
         for (unsigned k = 0; k < ARRAY_SIZE(edge); k++)
            for (unsigned l = 0; l < ARRAY_SIZE(indices); l++) {
               check_index_state(wide[i], wide[j], edge[k], indices[l]);
               cases++;
            }
   printf("IDVS index and varying state: %u cases passed\n", cases);
   if (argc == 2) {
      FILE *in = fopen(argv[1], "r");
      if (!in)
         return 1;
      uint32_t count, instances, first;
      int32_t base;
      unsigned draws = 0, moves = 0;
      int fields;
      while ((fields = fscanf(in, "%u %u %u %d", &count, &instances, &first, &base)) == 4) {
         moves += check_draw(count, instances, first, base);
         draws++;
      }
      if (fields != EOF || ferror(in) || !draws)
         abort();
      fclose(in);
      printf("%u direct draws: %u parameter moves\n", draws, moves);
   }
   return 0;
}
