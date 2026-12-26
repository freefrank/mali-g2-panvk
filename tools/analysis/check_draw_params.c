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

int main(int argc, char **argv)
{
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
