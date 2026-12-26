#include "csf/panvk_vX_cmd_buffer.c"

/* No registered buffer or diagnostics should be consulted by these cases. */
bool panvk_g2_diagnostics;
bool panvk_g2_bufs_hit(const struct panvk_g2_buf_list *l, uint64_t lo,
                       uint64_t hi)
{
   abort();
}
unsigned long panvk_g2_rec_stats[PANVK_G2_REC_COUNT];
void panvk_g2_trace(const char *fmt, ...) { abort(); }

static struct panvk_device dev;
static struct panvk_cmd_buffer cmd;
static struct panvk_shader shader;

static void track_dispatch(const struct panvk_shader *cs)
{
   if (cmd.state.compute.shader != cs) {
      cmd.state.compute.shader = cs;
      compute_state_set_dirty(&cmd, CS);
   }
   panvk_per_arch(g2_track_dispatch)(&cmd, cs);
   compute_state_clear_all_dirty(&cmd);
}

static void check_dispatch_ranges(void)
{
   struct panvk_descriptor_set set = {0};
   struct panvk_shader cs = {0};
   struct panvk_g2_mem_info *m = &cs.desc_info.g2_mem;
   struct g2_ranges *a = &cmd.state.g2_track.a[PANVK_SUBQUEUE_COMPUTE][1];
   struct g2_ranges *w = &cmd.state.g2_track.w[PANVK_SUBQUEUE_COMPUTE][1];

   cmd.vk.base.device = &dev.vk;
   cmd.state.compute.desc_state.sets[0] = &set;
   set.dyn_bufs[0].dev_addr = 4096;
   set.dyn_bufs[0].size = 32;
   cmd.state.compute.desc_state.dyn_buf_offsets[0][0] = 256;
   m->valid = true;
   m->count = 2;
   m->use[0] = (struct panvk_g2_mem_use){.set = 1, .count = 16};
   m->use[1] = (struct panvk_g2_mem_use){.write = 1, .dyn = 1, .count = 1};
   compute_state_set_dirty(&cmd, DESC_STATE);
   track_dispatch(&cs);
   if (!a->all || w->all || w->count != 1 || w->r[0].lo != 4352 || w->r[0].hi != 4384)
      abort();

   m->count = 0;
   m->simg_count = 2;
   compute_state_set_dirty(&cmd, CS);
   track_dispatch(&cs);
   if (!a->all || w->all || w->count != 1)
      abort();
   m->simg[1].write = true;
   compute_state_set_dirty(&cmd, CS);
   track_dispatch(&cs);
   if (!a->all || !w->all)
      abort();

   g2_ranges_clear(a);
   g2_ranges_clear(w);
   m->simg_count = 0;
   m->count = 2;
   m->use[0].write = true;
   compute_state_set_dirty(&cmd, CS);
   track_dispatch(&cs);
   if (!a->all || !w->all)
      abort();
}

static void expect_ranges(const struct g2_ranges *r, const uint64_t *starts)
{
   unsigned i = 0;
   for (; starts[i]; ++i) {
      if (i >= r->count || r->r[i].lo != starts[i] || r->r[i].hi != starts[i] + 32)
         abort();
   }
   if (r->all || r->count != i)
      abort();
}

static void check_dispatch_reuse(void)
{
   memset(&cmd, 0, sizeof(cmd));
   cmd.vk.base.device = &dev.vk;
   struct g2_track *t = &cmd.state.g2_track;
   struct g2_ranges *a = t->a[PANVK_SUBQUEUE_COMPUTE];
   struct g2_ranges *w = t->w[PANVK_SUBQUEUE_COMPUTE];
   struct panvk_descriptor_state *ds = &cmd.state.compute.desc_state;
   struct panvk_descriptor_set first = {0}, next = {0};
   struct panvk_shader writer = {0}, reader = {0}, image = {0};
   writer.desc_info.g2_mem = (struct panvk_g2_mem_info){
      .valid = true, .count = 1, .use = {{.dyn = 1, .count = 1, .write = 1}},
   };
   reader.desc_info.g2_mem = writer.desc_info.g2_mem;
   reader.desc_info.g2_mem.use[0].index = 1;
   reader.desc_info.g2_mem.use[0].write = false;
   image.desc_info.g2_mem = writer.desc_info.g2_mem;
   image.desc_info.g2_mem.simg_count = 1;
   first.dyn_bufs[0].dev_addr = 0x1000;
   next.dyn_bufs[0].dev_addr = 0x2000;
   next.dyn_bufs[1].dev_addr = 0x3000;
   first.dyn_bufs[0].size = next.dyn_bufs[0].size = next.dyn_bufs[1].size = 32;
   ds->sets[0] = &first;
   compute_state_set_dirty(&cmd, DESC_STATE);
   track_dispatch(&writer);

   /* A temporary sentinel distinguishes a skipped scan from an idempotent add. */
   first.dyn_bufs[0].dev_addr = 0x9000;
   compute_state_set_dirty(&cmd, PUSH_UNIFORMS);
   track_dispatch(&writer);
   g2_track_barrier(t, BITFIELD_BIT(PANVK_SUBQUEUE_FRAGMENT));
   compute_state_set_dirty(&cmd, PUSH_UNIFORMS);
   track_dispatch(&writer);
   first.dyn_bufs[0].dev_addr = 0x1000;
   expect_ranges(&w[1], (uint64_t[]){0x1000, 0});
   expect_ranges(&a[0], (uint64_t[]){0x1000, 0});

   ds->dyn_buf_offsets[0][0] = 256;
   compute_state_set_dirty(&cmd, DESC_STATE);
   track_dispatch(&writer);
   ds->sets[0] = &next;
   compute_state_set_dirty(&cmd, DESC_STATE);
   track_dispatch(&writer);
   track_dispatch(&reader);
   expect_ranges(&w[1], (uint64_t[]){0x1000, 0x1100, 0x2100, 0});
   expect_ranges(&a[1], (uint64_t[]){0x1000, 0x1100, 0x2100, 0x3000, 0});
   g2_track_barrier(t, BITFIELD_BIT(PANVK_SUBQUEUE_COMPUTE));
   expect_ranges(&a[0], (uint64_t[]){0x1000, 0x1100, 0x2100, 0x3000, 0});
   if (!g2_ranges_empty(&w[1]) || !g2_ranges_empty(&a[1]))
      abort();
   track_dispatch(&reader);
   expect_ranges(&a[1], (uint64_t[]){0x3000, 0});
   if (!g2_ranges_empty(&w[1]))
      abort();

   cmd.state.g2_meta_compute = 1;
   cmd.state.g2_xfer_known = true;
   cmd.state.g2_xfer_w[0] = 0x4000;
   cmd.state.g2_xfer_w[1] = 0x4020;
   cmd.state.g2_xfer_r[0] = 0x5000;
   cmd.state.g2_xfer_r[1] = 0x5020;
   track_dispatch(&reader);
   expect_ranges(&w[1], (uint64_t[]){0x4000, 0});
   expect_ranges(&a[1], (uint64_t[]){0x3000, 0x4000, 0x5000, 0});
   cmd.state.g2_meta_compute = 0;
   compute_state_set_dirty(&cmd, CS);
   compute_state_set_dirty(&cmd, DESC_STATE);
   track_dispatch(&writer);
   expect_ranges(&w[1], (uint64_t[]){0x2100, 0x4000, 0});

   /* The unresolved read-only image widens accesses but not buffer writes.
    * A second dispatch must still visit its descriptors with clean state.
    */
   track_dispatch(&image);
   next.dyn_bufs[0].dev_addr = 0x6000;
   track_dispatch(&image);
   if (!a[1].all)
      abort();
   expect_ranges(&w[1], (uint64_t[]){0x2100, 0x4000, 0x6100, 0});

   /* Even a clean re-dispatch must notice unaccounted compute work. */
   track_dispatch(&writer);
   struct cs_block block = {0};
   cmd.state.cs[PANVK_SUBQUEUE_COMPUTE].builder.blocks.stack = &block;
   track_dispatch(&writer);
   cmd.state.cs[PANVK_SUBQUEUE_COMPUTE].builder.blocks.stack = NULL;
   if (!w[1].all || !cmd.state.g2_cc.w[1].all)
      abort();
}

static void check_tls_desc(void)
{
   struct panvk_tls_state tls = {0};
   struct mali_local_storage_packed global, expected, jobs[ARRAY_SIZE(tls.patch)];
   struct pan_tls_info inputs[ARRAY_SIZE(jobs)] = {0};
   tls.desc.cpu = &global;
   for (unsigned count = 0; count <= ARRAY_SIZE(jobs); count++) {
      tls.patch_count = count;
      tls.info.tls.ptr = 0x123456780000ull + count * 4096;
      tls.info.tls.size = 16u << (count % 6);
      for (unsigned i = 0; i < ARRAY_SIZE(jobs); i++) {
         struct pan_tls_info info = {.tls.size = 16};
         if (i & 1) {
            info.wls.size = 1024u << (i % 4);
            info.wls.instances = 1u << (i % 5);
            info.wls.ptr = 0x234500000000ull + i * 0x100000;
         }
         inputs[i] = info;
         GENX(pan_emit_tls)(&info, &jobs[i]);
         tls.patch[i] = &jobs[i];
      }
      emit_tls_desc(&tls);
      GENX(pan_emit_tls)(&tls.info, &expected);
      if (memcmp(&global, &expected, sizeof(global)))
         abort();
      for (unsigned i = 0; i < ARRAY_SIZE(jobs); i++) {
         struct pan_tls_info info = inputs[i];
         if (i < count)
            info.tls = tls.info.tls;
         GENX(pan_emit_tls)(&info, &expected);
         if (memcmp(&jobs[i], &expected, sizeof(expected)))
            abort();
      }
   }
}

static void check(bool secondary, unsigned active, uint64_t bytes, bool wls, bool meta,
                  bool nested, bool cond, bool defer)
{
   memset(&cmd, 0, sizeof(cmd));
   uint64_t buf[64];
   struct cs_builder *b = &cmd.state.cs[PANVK_SUBQUEUE_COMPUTE].builder;
   struct cs_builder_conf conf = {.nr_registers = 96};
   cs_builder_init(b, &conf,
                   (struct cs_buffer){.cpu = buf, .gpu = 4096, .capacity = 64});
   cmd.vk.base.device = &dev.vk;
   cmd.vk.level = secondary ? VK_COMMAND_BUFFER_LEVEL_SECONDARY
                            : VK_COMMAND_BUFFER_LEVEL_PRIMARY;
   cmd.state.g2_meta_compute = meta;
   cmd.state.g2_xfer_known = true;
   cmd.state.cond_render.enabled = cond;
   cmd.wls.active_bytes = bytes;
   cmd.wls.shared_busy = secondary ? 0 : MIN2(active, 16);
   cmd.wls.count = MIN2(32, active - cmd.wls.shared_busy);
   for (unsigned i = 0; i < cmd.wls.count; i++)
      cmd.wls.blocks[i].busy = true;
   shader.desc_info.g2_mem.valid = true;
   bool pending = defer && !secondary && !nested &&
                  (atoi(getenv("PANVK_G2_VT_TRACK")) & 16386) == 16386;
   struct cs_block block = {0};
   cmd.state.g2_cc.pending = pending;
   cmd.state.g2_track.compute_pos = cmd.state.g2_lazy.compute_pos =
       g2_cs_pos(b);
   int limit = atoi(getenv("PANVK_G2_WLS_BUDGET_MB"));
   bool wait = wls && limit > 0 && bytes >= limit * 1048576ull && !meta && !nested;
   /* A deferred dependency already waits when all device slots are busy. */
   wait |= wls && pending && cmd.wls.shared_busy == 16;
   if (nested)
      b->blocks.stack = &block;
   panvk_per_arch(g2_cc_dispatch)(&cmd, &shader, 4096, cond ? 8192 : 0, wls);
   if (util_dynarray_num_elements(&b->blocks.instrs, uint64_t))
      abort();
   b->blocks.stack = NULL;
   if (b->cur_chunk.pos != wait ||
       (cmd.state.g2_cc.pending != (pending && !wait)))
      abort();
   if (wait) {
      pan_cast_and_unpack(buf, CS_WAIT, I);
      pan_cast_and_unpack(buf, CS_BASE, op);
      if (op.opcode != MALI_CS_OPCODE_WAIT ||
          I.wait_mask != dev.csf.sb.all_iters_mask)
         abort();
      if (cmd.wls.shared_busy || cmd.wls.active_bytes)
         abort();
      for (unsigned i = 0; i < cmd.wls.count; i++)
         if (cmd.wls.blocks[i].busy)
            abort();
      if (cmd.state.g2_track.compute_pos != g2_cs_pos(b) ||
          cmd.state.g2_lazy.compute_pos != g2_cs_pos(b))
         abort();
      if (pending && !g2_ranges_hit(&cmd.state.g2_cc.a[1], 4096, 4108))
         abort();
   } else if (cmd.wls.active_bytes != bytes)
      abort();
   cs_builder_fini(b);
}
int main(void)
{
   check_dispatch_ranges();
   check_dispatch_reuse();
   check_tls_desc();
   const char *budget = getenv("PANVK_G2_WLS_BUDGET_MB");
   if (!budget || !getenv("PANVK_G2_VT_TRACK"))
      return 2;
   dev.csf.sb.all_iters_mask = 0xf8;
   uint64_t edge = MAX2(1, atoi(budget)) * 1048576ull;
   const uint64_t bytes[] = {0, 60 * 13824, edge - 1, edge, edge + 1, 1ull << 32};
   const unsigned active[] = {0, 1, 15, 16, 32, 60};
   for (unsigned n = 0; n < ARRAY_SIZE(active); n++)
      for (unsigned j = 0; j < ARRAY_SIZE(bytes); j++)
         for (unsigned i = 0; i < 64; i++)
            check(i & 1, active[n], bytes[j], i & 2, i & 4, i & 8, i & 16, i & 32);
   printf("budget=%s track=%s 2304 cases passed\n", budget, getenv("PANVK_G2_VT_TRACK"));
   return 0;
}
