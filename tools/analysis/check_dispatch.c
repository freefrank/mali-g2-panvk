/* Compile against the actual CSF emitter. Only the backing allocations are
 * synthetic. Non-empty descriptors must stay unique, even across resets.
 */
#include <stdio.h>
#include <stdlib.h>

#include "panvk_cmd_alloc.h"
#include "panvk_priv_bo.h"

static struct mali_local_storage_packed descs[4096];
static unsigned next_desc;
static uint64_t wls_gpu = 0x200000000ull;

static struct pan_ptr test_desc(void)
{
   if (++next_desc >= ARRAY_SIZE(descs))
      abort();
   return (struct pan_ptr){.cpu = &descs[next_desc], .gpu = next_desc * 64ull};
}
#undef panvk_cmd_alloc_desc
#undef panvk_cmd_alloc_dev_mem
#define panvk_cmd_alloc_desc(c, type) test_desc()
#define panvk_cmd_alloc_dev_mem(c, pool, size, align)                          \
   ((struct pan_ptr){.gpu = (wls_gpu += 0x4000000ull)})
#define panvk_priv_bo_create(...) VK_ERROR_OUT_OF_DEVICE_MEMORY
#include "csf/panvk_vX_cmd_dispatch.c"
#include "decode_moves.h"

static void check_indirect_tasks(void)
{
   static struct pan_kmod_dev kmod;
   static struct panvk_physical_device phys;
   phys.kmod.dev = &kmod;
   phys.compute_core_mask = 0xffff;
   struct pan_kmod_dev_props *props = &kmod.props;
   props->gpu_id = 0x0f080600f0000103ull;
   props->max_threads_per_core = 2048;
   props->max_tasks_per_core = 16;
   props->max_threads_per_wg = 1024;
   props->num_registers_per_core = 65536;
   struct panvk_shader_variant cs = {
      .cs.local_size = {8, 8, 1}, .info.work_reg_count = 64,
      .info.wls_size = 2304, .info.tls_size = 80,
   };
   struct pan_compute_dim grid = {6984, 1, 1};
   for (unsigned x = 1; x <= 128; ++x) {
      cs.cs.local_size.x = x;
      unsigned baseline = pan_calc_workgroups_per_task(&cs.cs.local_size, props);
      unsigned groups = g2_indirect_task_increment(&cs, props, baseline);
      unsigned axis, step;
      panvk_per_arch(calculate_task_axis_and_increment)(&cs, &phys, &grid, &axis, &step);
      if (axis != MALI_TASK_AXIS_X || !groups || groups > baseline || groups != step)
         abort();
   }
   cs.cs.local_size.x = 8;
   if (g2_indirect_task_increment(&cs, props, 2) != 1)
      abort();
   for (unsigned i = 0; i < 4; ++i) {
      struct panvk_shader_variant test = cs;
      switch (i) {
      case 0: test.info.wls_size = 0; break;
      case 1: test.info.has_shader_clk_instr = true; break;
      case 2: test.gs.poly = true; break;
      case 3: test.info.work_reg_count = 32; break;
      }
      if (g2_indirect_task_increment(&test, props, 2) != 2)
         abort();
   }
}

static void check_tsd(unsigned flags)
{
   const bool cache = flags & 2;
   static struct panvk_cmd_buffer cmd;
   static struct panvk_device dev;
   static struct panvk_physical_device phys;
   static struct pan_kmod_dev kmod;
   phys.kmod.dev = &kmod;
   kmod.props.shader_present = 0x4000001;
   kmod.props.max_threads_per_core = 1024;
   kmod.props.max_tasks_per_core = 4;
   kmod.props.max_threads_per_wg = 1024;
   dev.vk.physical = &phys.vk;
   cmd.vk.base.device = &dev.vk;
   cmd.vk.level = VK_COMMAND_BUFFER_LEVEL_SECONDARY;
   const struct pan_compute_dim dim = {32, 1, 1};
   struct panvk_shader_variant shader = {.cs.local_size = {64, 1, 1}};
   uint64_t last = 0;
   for (unsigned pass = 0; pass < 3; pass++) {
      memset(&cmd.state, 0, sizeof(cmd.state));
      uint64_t empty = 0;
      unsigned first = next_desc;
      unsigned patched = 0;
      struct mali_local_storage_packed zero;
      GENX(pan_emit_tls)(&(struct pan_tls_info){0}, &zero);
      for (unsigned i = 0; i < 1024; i++) {
         unsigned code = (i * 5) % 8;
         shader.info.tls_size = (code & 1) ? 64 : 0;
         shader.info.wls_size = (code & 2) ? 2304 : 0;
         uint64_t before = cmd.wls.active_bytes;
         bool copy_tls = !(code & 1);
         uint64_t id = panvk_per_arch(cmd_dispatch_prepare_tls)(
            &cmd, &shader, &dim, code & 4, &copy_tls);
         if (cmd.wls.active_bytes != before + ((code & 2) ? 27 * 16 * 8192 : 0))
            abort();
         if (!id || id == cmd.state.tls.desc.gpu || id % 64 ||
             id / 64 <= first || id / 64 > next_desc)
            abort();
         if ((flags & 8) && (code & 1) && patched < ARRAY_SIZE(cmd.state.tls.patch)) {
            if (copy_tls || cmd.state.tls.patch[patched] != &descs[id / 64])
               abort();
            patched++;
         } else if (copy_tls != !!(code & 1))
            abort();
         if (cmd.state.tls.patch_count != patched)
            abort();
         if ((code & 3) == 0) {
            if (memcmp(&descs[id / 64], &zero, sizeof(zero)))
               abort();
            if (cache && empty && id != empty)
               abort();
            empty = id;
         } else if (id == empty)
            abort();
         if (id <= last && !(cache && id == empty && !(code & 3)))
            abort();
         last = MAX2(last, id);
         if (empty && memcmp(&descs[empty / 64], &zero, sizeof(zero)))
            abort();
      }
      if (cmd.state.tls.info.tls.size != 64)
         abort();
   }
   if (next_desc != 3 * (1 + (cache ? 769 : 1024)))
      abort();
   printf("mixed TSD descriptors %u\n", next_desc);
}

static unsigned check(const struct pan_compute_dim *dim, bool pack)
{
   uint64_t buf[16];
   struct cs_builder b;
   struct cs_builder_conf conf = {.nr_registers = 96};
   cs_builder_init(&b, &conf,
                   (struct cs_buffer){
                       .cpu = buf, .gpu = 4096, .capacity = ARRAY_SIZE(buf)});
   panvk_per_arch(cmd_emit_compute_grid)(&b, dim);
   unsigned count = b.cur_chunk.pos;
   unsigned expected = dim ? 6 : 3;
   if (pack) {
      expected--;
      if (dim)
         expected -= (dim->x <= UINT16_MAX) + (dim->z <= UINT16_MAX);
   }
   if (!cs_is_valid(&b) || count != expected)
      abort();

   uint32_t regs[96], want[96];
   for (unsigned r = 0; r < ARRAY_SIZE(regs); r++)
      want[r] = regs[r] = 0xdead0000u + r;
   want[34] = want[35] = want[36] = 0;
   if (dim) {
      want[37] = dim->x;
      want[38] = dim->y;
      want[39] = dim->z;
   }
   decode_moves(buf, count, regs);
   if (memcmp(want, regs, sizeof(regs)))
      abort();
   cs_builder_fini(&b);
   return count;
}

static unsigned emit(struct panvk_cmd_buffer *cmd, const struct panvk_shader_variant *cs,
                     const struct pan_compute_dim *dim, uint32_t *regs)
{
   uint64_t buf[16];
   struct cs_builder b;
   struct cs_builder_conf conf = {.nr_registers = 96};
   cs_builder_init(&b, &conf, (struct cs_buffer){
      .cpu = buf, .gpu = 4096, .capacity = ARRAY_SIZE(buf)});
   emit_dispatch_grid(cmd, &b, cs, dim);
   if (!cs_is_valid(&b))
      abort();
   unsigned count = b.cur_chunk.pos;
   decode_moves(buf, count, regs);
   cs_builder_fini(&b);
   return count;
}

static void check_sequence(unsigned mode)
{
   static struct panvk_cmd_buffer cmd;
   struct panvk_shader_variant cs = {.cs.local_size = {64, 1, 1}};
   struct pan_compute_dim dim = {256, 1, 1};
   uint32_t regs[96], want[96];
   for (unsigned r = 0; r < ARRAY_SIZE(regs); r++)
      regs[r] = 0xbeef0000u + r;
   unsigned moves = 0;
   for (unsigned n = 0; n < 512; n++) {
      if (!(n % 128)) {
         memset(&cmd.state, 0, sizeof(cmd.state));
         memset(regs + 32, 0xa5, 8 * sizeof(*regs));
      }
      moves += emit(&cmd, &cs, &dim, regs);
      if (regs[32] || regs[33] != 63 || regs[34] || regs[35] || regs[36] ||
          regs[37] != 256 || regs[38] != 1 || regs[39] != 1)
         abort();
   }
   if (moves != ((mode & 4) ? 4 : 512) * ((mode & 1) ? 5 : 8))
      abort();
   printf("4 batches of 128 direct dispatches: %u grid moves\n", moves);

   moves = 0;
   for (unsigned n = 0; n < 512; n++) {
      if (!(n % 128)) {
         memset(&cmd.state, 0, sizeof(cmd.state));
         memset(regs + 32, 0xa5, 8 * sizeof(*regs));
      }
      moves += emit(&cmd, &cs, NULL, regs);
      if (regs[32] || regs[33] != 63 || regs[34] || regs[35] || regs[36])
         abort();
      memset(regs + 37, n, 3 * sizeof(*regs));
   }
   if (moves != ((mode & 16) ? 4 : 512) * ((mode & 1) ? 4 : 5))
      abort();
   printf("4 batches of 128 indirect dispatches: %u grid moves\n", moves);

   for (unsigned n = 0; n < 2048; n++) {
      const unsigned step = n % 32;
      const bool indirect = (step >= 7 && step <= 9) || step == 13 ||
                            step == 18 || step == 23;
      cmd.state.cond_render.enabled = step == 13;
      cmd.state.g2_meta_compute = step == 17;
      cs.gs.poly = step == 21;
      if (step == 1) dim.x = n * 65537u;
      if (step == 2) dim.y = UINT32_MAX - n;
      if (step == 3) dim.z = n + 65535u;
      if (step == 4) cs.info.cs.allow_merging_workgroups ^= 1;
      if (step == 5) cs.cs.local_size = (struct pan_compute_dim){8, 8, 4};
      if (step == 6) cs.cs.local_size = (struct pan_compute_dim){1, 1, 1};
      if (step == 8) cs.cs.local_size = (struct pan_compute_dim){8, 4, 2};
      if (step == 25) dim = (struct pan_compute_dim){1, 0, 0};
      if (step == 28) dim = (struct pan_compute_dim){UINT32_MAX, 1, 1};
      memcpy(want, regs, sizeof(regs));
      want[32] = 0;
      want[33] = (cs.cs.local_size.x - 1) | ((cs.cs.local_size.y - 1) << 10) |
                 ((cs.cs.local_size.z - 1) << 20) |
                 ((uint32_t)cs.info.cs.allow_merging_workgroups << 31);
      want[34] = want[35] = want[36] = 0;
      if (!indirect) {
         want[37] = dim.x;
         want[38] = dim.y;
         want[39] = dim.z;
      }
      emit(&cmd, &cs, indirect ? NULL : &dim, regs);
      if (memcmp(regs, want, sizeof(regs)))
         abort();
      if (cs.gs.poly || cmd.state.g2_meta_compute || cmd.state.cond_render.enabled ||
          (indirect && !(mode & 16)))
         memset(regs + 32, 0x5a, 8 * sizeof(*regs));
      else if (indirect)
         memset(regs + 37, n, 3 * sizeof(*regs));
   }
}

static void check_buffer_tasks(void)
{
   struct panvk_shader_variant shader = {.cs.local_size = {64, 1, 1}};
   shader.info.work_reg_count = 32;
   shader.info.stats.isa = PAN_STAT_VALHALL;
   shader.info.stats.valhall.instrs = 32;
   shader.info.stats.valhall.ls = 3;
   struct pan_compute_dim grid = {128, 1, 1};
   if (g2_task_budget(&shader, 2) || g2_task_budget(&shader, 3) != 128 ||
       g2_task_budget(&shader, 4) != 128 ||
       g2_buffer_task_increment(&shader, &grid, 0, 1, 128) != 1 ||
       g2_buffer_task_increment(&shader, &grid, 16, 1, 127) != 1 ||
       g2_buffer_task_increment(&shader, &grid, 16, 3, 128) != 3)
      abort();

   for (unsigned cores = 1; cores <= 16; cores *= 2) {
      for (unsigned n = 0; n <= 257; n++) {
         const struct pan_compute_dim dim = {n, 1, 1};
         unsigned step = g2_buffer_task_increment(&shader, &dim, cores, 1, 128);
         if (step != (n >= 8 * cores ? 2 : 1))
            abort();
      }
   }

   for (unsigned i = 0; i < 19; i++) {
      struct panvk_shader_variant cs = shader;
      struct pan_compute_dim dim = grid;
      switch (i) {
      case 0: dim.y = 2; break;
      case 1: dim.z = 2; break;
      case 2: cs.cs.local_size.x = 32; break;
      case 3: cs.cs.local_size.y = 2; break;
      case 4: cs.cs.local_size.z = 2; break;
      case 5: cs.gs.poly = true; break;
      case 6: cs.info.reads_images = true; break;
      case 7: cs.info.work_reg_count = 33; break;
      case 8: cs.info.wls_size = 512; break;
      case 9: cs.info.tls_size = 16; break;
      case 10: cs.info.contains_barrier = true; break;
      case 11: cs.info.has_shader_clk_instr = true; break;
      case 12: cs.info.stats.isa = PAN_STAT_BIFROST; break;
      case 13: cs.info.stats.valhall.instrs = 0; break;
      case 14: cs.info.stats.valhall.instrs = 33; break;
      case 15: cs.info.stats.valhall.loops = 1; break;
      case 16: cs.info.stats.valhall.t = 1; break;
      case 17: cs.info.stats.valhall.ls = 0; break;
      case 18: cs.info.stats.valhall.ls = 4; break;
      }
      if (i >= 2 && i <= 4 && (g2_task_budget(&cs, 3) || g2_task_budget(&cs, 4)))
         abort();
      if (g2_buffer_task_increment(&cs, &dim, 16, 1, 128) != 1)
         abort();
   }
}

static void check_image_tasks(void)
{
   struct panvk_shader_variant shader = {.cs.local_size = {8, 8, 1}, .info.reads_images = true};
   struct pan_compute_dim grid = {80, 46, 1};
   shader.info.work_reg_count = 48;
   shader.info.stats.isa = PAN_STAT_VALHALL;
   shader.info.stats.valhall.instrs = 80;
   shader.info.stats.valhall.t = 8;
   if (g2_task_budget(&shader, 1) != 256 || g2_task_budget(&shader, 0) != 0 ||
       g2_task_budget(&shader, 128) != 128)
      abort();
   if (g2_task_budget(&shader, 2))
      abort();
   for (unsigned flags = 0; flags < 4; flags++) {
      struct panvk_shader_variant cs = shader;
      cs.info.cs.g2_horizontal_filter = true;
      cs.info.contains_barrier = flags & 1;
      cs.info.has_shader_clk_instr = flags & 2;
      if (g2_task_budget(&cs, 2) != (flags ? 0 : 256) ||
          g2_task_budget(&cs, 4) ||
          g2_task_budget(&cs, 3) != g2_task_budget(&cs, 2) ||
          g2_task_budget(&cs, 0) != 0 || g2_task_budget(&cs, 128) != 128 ||
          g2_task_budget(&cs, 256) != 256)
         abort();
   }
   for (unsigned i = 0; i < 8; ++i) {
      struct panvk_shader_variant cs = shader;
      switch (i) {
      case 0: cs.info.stats.valhall.instrs = 81; break;
      case 1: cs.info.stats.valhall.instrs = 0; break;
      case 2: cs.info.stats.valhall.t = 7; cs.info.stats.valhall.instrs = 50; break;
      case 3: cs.info.contains_barrier = true; break;
      case 4: cs.info.has_shader_clk_instr = true; break;
      case 5: cs.info.stats.valhall.ls = 9; break;
      case 6: cs.info.work_reg_count = 32; break;
      case 7: cs.info.stats.isa = PAN_STAT_BIFROST; break;
      }
      if (g2_task_budget(&cs, 1) || g2_task_budget(&cs, 256) != 256)
         abort();
   }
   if (g2_image_task_increment(&shader, &grid, 16, 1, 128) != 2 ||
       g2_image_task_increment(&shader, &grid, 16, 1, 256) != 4 ||
       g2_image_task_increment(&shader, &grid, 16, 1, UINT32_MAX) != 4 ||
       g2_image_task_increment(&shader, &grid, 16, 3, 128) != 3 ||
       g2_image_task_increment(&shader, &grid, 16, 1, 0) != 1)
      abort();

   for (unsigned i = 0; i < 12; ++i) {
      struct panvk_shader_variant cs = shader;
      struct pan_compute_dim dim = grid;
      switch (i) {
      case 0: cs.info.wls_size = 128; break;
      case 1: cs.info.tls_size = 16; break;
      case 2: cs.info.reads_images = false; break;
      case 3: cs.gs.poly = true; break;
      case 4: dim.x = 3; dim.y = 512; break;
      case 5: dim.z = 2; break;
      case 6: dim.x = 16; dim.y = 15; break;
      case 7: dim.y = 1; break;
      case 8: cs.cs.local_size.x = 1; break;
      case 9: cs.cs.local_size.y = 1; break;
      case 10: cs.cs.local_size.z = 2; break;
      case 11: dim.x = 0; break;
      }
      if (g2_image_task_increment(&cs, &dim, 16, 1, 256) != 1)
         abort();
   }
   for (unsigned x = 1; x <= 129; x++) {
      grid.x = x;
      unsigned step = g2_image_task_increment(&shader, &grid, 16, 1, 256);
      unsigned covered = 0;
      for (unsigned start = 0; start < x; start += step)
         covered += MIN2(step, x - start);
      if (step != (x < 8 ? 1 : 4) || covered != x)
         abort();
   }
}

int main(void)
{
   const char *setting = getenv("PANVK_G2_DISPATCH_PACK");
   if (!setting)
      return 2;
   check_tsd(atoi(setting));
   check_buffer_tasks();
   check_image_tasks();
   check_indirect_tasks();
   check_sequence(atoi(setting));
   bool pack = atoi(setting) & 1;
   unsigned limits[] = {0, 1, 65535, 65536, UINT32_MAX};
   unsigned count = 0, moves = 0;
   printf("dynamic %u\n", check(NULL, pack));
   for (unsigned i = 0; i < ARRAY_SIZE(limits); i++)
      for (unsigned j = 0; j < ARRAY_SIZE(limits); j++)
         for (unsigned k = 0; k < ARRAY_SIZE(limits); k++)
            check(&(struct pan_compute_dim){limits[i], limits[j], limits[k]},
                  pack);
   struct pan_compute_dim dim;
   while (scanf("%u %u %u", &dim.x, &dim.y, &dim.z) == 3) {
      moves += check(&dim, pack);
      count++;
   }
   printf("125 boundary grids passed, trace direct dispatches %u moves %u\n",
          count, moves);
   return 0;
}
