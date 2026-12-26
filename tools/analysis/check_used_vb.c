#include <stdio.h>
#include "csf/panvk_vX_cmd_draw.c"

static void
check_masks(struct panvk_cmd_buffer *cmd, uint32_t expected, uint32_t tracked)
{
   if (g2_used_vbs(cmd, vs_attribs_read(cmd)) != expected)
      abort();

   struct g2_draw_mem d;
   const struct panvk_draw_info draw = {0};
   g2_draw_mem_fill(&d, cmd, &draw, NULL);
   uint32_t seen = 0;
   for (unsigned i = d.promo; i < d.vb; ++i) {
      unsigned binding = d.r[i].binding;
      uint64_t addr = (binding + 1) * 4096;
      if (d.r[i].lo != addr || d.r[i].hi != addr + 128 || d.r[i].write ||
          (seen & BITFIELD_BIT(binding)))
         abort();
      seen |= BITFIELD_BIT(binding);
   }
   if (seen != (tracked & cmd->vk.dynamic_graphics_state.vi->bindings_valid))
      abort();
}

static void
check(struct panvk_cmd_buffer *cmd, uint32_t expected)
{
   check_masks(cmd, expected, expected);
}

int
main(void)
{
   const unsigned variants = PANVK_VS_VARIANT_XFB + 1;
   struct panvk_shader *vs = calloc(1, sizeof(*vs) + sizeof(vs->variants[0]) * variants);
   struct panvk_cmd_buffer *cmd = calloc(1, sizeof(*cmd));
   if (!vs || !cmd)
      abort();
   struct vk_vertex_input_state vi = {0};
   cmd->vk.dynamic_graphics_state.vi = &vi;
   cmd->state.gfx.vs.shader = vs;
   cmd->state.gfx.vb.count = MAX_VBS;
   for (unsigned i = 0; i < MAX_VBS; ++i) {
      cmd->state.gfx.vb.bufs[i].address = (i + 1) * 4096;
      cmd->state.gfx.vb.bufs[i].size = 128;
   }
   vs->vk.stage = MESA_SHADER_VERTEX;
   vs->num_variants = variants;
   struct panvk_shader_variant *hw = &vs->variants[PANVK_VS_VARIANT_HW];
   struct panvk_shader_variant *sw = &vs->variants[PANVK_VS_VARIANT_SW];
   vi.bindings_valid = UINT32_MAX;
   vi.attributes_valid = UINT32_MAX;
   vi.attributes[30].binding = 31;
   check(cmd, 0);
   for (unsigned i = 0; i < MAX_VS_ATTRIBS; ++i) {
      hw->info.attributes_read = BITFIELD64_BIT(VERT_ATTRIB_GENERIC0 + i);
      for (unsigned j = 0; j < MAX_VBS; ++j) {
         vi.attributes[i].binding = j;
         check(cmd, BITFIELD_BIT(j));
      }
   }
   vi.attributes[0].binding = 3;
   sw->info.attributes_read = BITFIELD64_BIT(VERT_ATTRIB_GENERIC0);
   check(cmd, BITFIELD_BIT(31));
   sw->spd.bo = 0x1000;
   check(cmd, BITFIELD_BIT(31) | BITFIELD_BIT(3));
   vi.attributes[31].binding = 3;
   check(cmd, BITFIELD_BIT(3));
   vi.bindings_valid = BITFIELD_BIT(31);
   check_masks(cmd, BITFIELD_BIT(3), UINT32_MAX);
   vi.attributes[31].binding = MAX_VBS;
   vi.attributes_valid = BITFIELD_BIT(31);
   check_masks(cmd, 0, UINT32_MAX);
   gfx_state_set_dirty(cmd, VS);
   prepare_vi(cmd);
   if (cmd->state.gfx.vi.attribs_changing_on_base_instance)
      abort();
   vi.attributes[31].binding = 31;
   vi.bindings_valid = UINT32_MAX;
   check_masks(cmd, BITFIELD_BIT(31), UINT32_MAX);
   vi.attributes_valid = UINT32_MAX;
   cmd->state.gfx.poly.last = vs;
   check(cmd, UINT32_MAX);
   cmd->state.gfx.poly.last = NULL;
   cmd->state.gfx.gs.shader = vs;
   check(cmd, UINT32_MAX);
   cmd->state.gfx.gs.shader = NULL;
   vs->variants[PANVK_VS_VARIANT_XFB].spd.bo = 0x2000;
   check(cmd, UINT32_MAX);

   cmd->state.gfx.vs.desc.driver_set.dev_addr = 0x1000;
   if (vs_driver_set_valid(cmd))
      abort();
   gfx_state_clear_all_dirty(cmd);
   gfx_state_set_dirty(cmd, DESC_STATE);
   if (!vs_driver_set_valid(cmd))
      abort();
   gfx_state_set_dirty(cmd, VB);
   if (vs_driver_set_valid(cmd))
      abort();
   gfx_state_clear_all_dirty(cmd);
   const unsigned dirty[] = {MESA_VK_DYNAMIC_VI, MESA_VK_DYNAMIC_VI_BINDINGS_VALID,
                             MESA_VK_DYNAMIC_VI_BINDING_STRIDES};
   for (unsigned i = 0; i < ARRAY_SIZE(dirty); ++i) {
      BITSET_SET(cmd->vk.dynamic_graphics_state.dirty, dirty[i]);
      if (vs_driver_set_valid(cmd))
         abort();
      BITSET_CLEAR(cmd->vk.dynamic_graphics_state.dirty, dirty[i]);
   }
   free(cmd);
   free(vs);
   puts("v15 used vertex buffer masks and tracking passed");
   return 0;
}
