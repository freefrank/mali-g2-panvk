/*
 * Copyright (C) 2026 Mali G2 fork contributors
 * SPDX-License-Identifier: MIT
 */

#include "pan_compiler.h"
#include "pan_nir.h"
#include "nir_builder.h"
#include "util/u_call_once.h"

/* PAN_G2_LUT3: bitwise expressions of up to three values are rebuilt from their truth table.
 *
 * Shaders translated from Switch code carry that GPU's three-input logic instruction
 * written out as a sum of products: a | b | c arrives as seven AND terms joined by ORs,
 * sixteen instructions where two do. The vendor compiler emits the short form. Every
 * operator involved works on each bit alone, so evaluating the expression with the three
 * values replaced by 0xF0, 0xCC and 0xAA gives its 8-entry truth table, and a table of the
 * cheapest expression for each of the 256 functions gives the replacement. This is exact
 * for every input.
 *
 * A value that is not itself such an operator is a leaf. Constants other than 0 and ~0 are
 * leaves too; when that makes more than three, operators with such a constant operand are
 * taken as leaves instead (a masked value, x & 0xfc, is then one input). */
#define G2_LUT3_MAX_NODES 96
#define G2_LUT3_INF       255

enum g2_lut3_op { G2_LUT3_LEAF, G2_LUT3_NOT, G2_LUT3_AND, G2_LUT3_OR, G2_LUT3_XOR, G2_LUT3_MUX };

static struct {
   uint8_t cost[256];
   uint8_t op[256];
   uint8_t arg[256][3];
} g2_lut3;
static util_once_flag g2_lut3_once = UTIL_ONCE_FLAG_INIT;

static bool
g2_lut3_relax(unsigned t, unsigned cost, enum g2_lut3_op op, unsigned a, unsigned b, unsigned c)
{
   if (cost >= g2_lut3.cost[t])
      return false;
   g2_lut3.cost[t] = cost;
   g2_lut3.op[t] = op;
   g2_lut3.arg[t][0] = a;
   g2_lut3.arg[t][1] = b;
   g2_lut3.arg[t][2] = c;
   return true;
}

/* Cheapest expression tree for each function, one unit per instruction. */
static void
g2_lut3_init(void)
{
   memset(g2_lut3.cost, G2_LUT3_INF, sizeof(g2_lut3.cost));
   g2_lut3.cost[0x00] = g2_lut3.cost[0xff] = 0;
   g2_lut3.cost[0xf0] = g2_lut3.cost[0xcc] = g2_lut3.cost[0xaa] = 0;

   for (bool progress = true; progress;) {
      progress = false;
      for (unsigned s = 0; s < 256; s++) {
         const unsigned cs = g2_lut3.cost[s];
         if (cs == G2_LUT3_INF)
            continue;
         progress |= g2_lut3_relax(~s & 0xff, cs + 1, G2_LUT3_NOT, s, 0, 0);
         for (unsigned t = s + 1; t < 256; t++) {
            const unsigned ct = g2_lut3.cost[t];
            if (ct == G2_LUT3_INF)
               continue;
            progress |= g2_lut3_relax(s & t, cs + ct + 1, G2_LUT3_AND, s, t, 0);
            progress |= g2_lut3_relax(s | t, cs + ct + 1, G2_LUT3_OR, s, t, 0);
            progress |= g2_lut3_relax(s ^ t, cs + ct + 1, G2_LUT3_XOR, s, t, 0);
         }
         /* (s & t) | (~s & u), with cheap operands only: keeps the search small. */
         if (cs > 1)
            continue;
         for (unsigned t = 0; t < 256; t++) {
            const unsigned ct = g2_lut3.cost[t];
            if (ct > 1)
               continue;
            for (unsigned u = 0; u < 256; u++) {
               const unsigned cu = g2_lut3.cost[u];
               if (cu > 1)
                  continue;
               progress |= g2_lut3_relax((s & t) | (~s & u & 0xff), cs + ct + cu + 1,
                                         G2_LUT3_MUX, s, t, u);
            }
         }
      }
   }
}

struct g2_lut3_tree {
   nir_def *leaf[3];
   unsigned n_leaves;
   nir_instr *node[G2_LUT3_MAX_NODES];
   uint8_t value[G2_LUT3_MAX_NODES];
   unsigned n_nodes;
   unsigned bit_size;
   bool const_ops_are_leaves;
   bool fail;
};

static bool
g2_lut3_is_op(nir_def *def, const struct g2_lut3_tree *tree)
{
   if (nir_def_instr_type(def) != nir_instr_type_alu)
      return false;

   nir_alu_instr *alu = nir_instr_as_alu(nir_def_instr(def));
   switch (alu->op) {
   case nir_op_iand:
   case nir_op_ior:
   case nir_op_ixor:
   case nir_op_inot:
   case nir_op_bitfield_select:
      break;
   default:
      return false;
   }
   if (def->num_components != 1 || def->bit_size != tree->bit_size)
      return false;

   for (unsigned i = 0; i < nir_op_infos[alu->op].num_inputs; i++) {
      nir_def *src = alu->src[i].src.ssa;
      if (src->num_components != 1)
         return false;
      if (tree->const_ops_are_leaves && nir_src_is_const(alu->src[i].src)) {
         const uint64_t v = nir_src_as_uint(alu->src[i].src);
         if (v != 0 && v != BITFIELD64_MASK(def->bit_size))
            return false;
      }
   }
   return true;
}

static unsigned
g2_lut3_eval(nir_def *def, struct g2_lut3_tree *tree)
{
   if (tree->fail)
      return 0;

   if (nir_def_instr_type(def) == nir_instr_type_load_const && def->num_components == 1) {
      const uint64_t v = nir_instr_as_load_const(nir_def_instr(def))->value[0].u64 &
                         BITFIELD64_MASK(def->bit_size);
      if (v == 0)
         return 0x00;
      if (v == BITFIELD64_MASK(def->bit_size))
         return 0xff;
   }

   if (!g2_lut3_is_op(def, tree)) {
      static const uint8_t pattern[3] = {0xf0, 0xcc, 0xaa};
      for (unsigned i = 0; i < tree->n_leaves; i++) {
         if (tree->leaf[i] == def)
            return pattern[i];
      }
      if (tree->n_leaves == 3 || def->num_components != 1 || def->bit_size != tree->bit_size) {
         tree->fail = true;
         return 0;
      }
      tree->leaf[tree->n_leaves] = def;
      return pattern[tree->n_leaves++];
   }

   nir_instr *instr = nir_def_instr(def);
   for (unsigned i = 0; i < tree->n_nodes; i++) {
      if (tree->node[i] == instr)
         return tree->value[i];
   }

   nir_alu_instr *alu = nir_instr_as_alu(instr);
   unsigned v[3] = {0};
   for (unsigned i = 0; i < nir_op_infos[alu->op].num_inputs; i++)
      v[i] = g2_lut3_eval(alu->src[i].src.ssa, tree);
   if (tree->fail || tree->n_nodes == G2_LUT3_MAX_NODES) {
      tree->fail = true;
      return 0;
   }

   unsigned r;
   switch (alu->op) {
   case nir_op_iand: r = v[0] & v[1]; break;
   case nir_op_ior:  r = v[0] | v[1]; break;
   case nir_op_ixor: r = v[0] ^ v[1]; break;
   case nir_op_inot: r = ~v[0] & 0xff; break;
   default:          r = (v[0] & v[1]) | (~v[0] & v[2] & 0xff); break;
   }
   /* Operands come before the instructions that use them. */
   tree->node[tree->n_nodes] = instr;
   tree->value[tree->n_nodes++] = r;
   return r;
}

static nir_def *
g2_lut3_build(nir_builder *b, const struct g2_lut3_tree *tree, unsigned t, nir_def **built)
{
   if (built[t])
      return built[t];

   nir_def *r;
   if (t == 0x00 || t == 0xff)
      r = nir_imm_intN_t(b, t ? -1 : 0, tree->bit_size);
   else if (t == 0xf0 || t == 0xcc || t == 0xaa)
      r = tree->leaf[t == 0xf0 ? 0 : t == 0xcc ? 1 : 2];
   else {
      nir_def *a = g2_lut3_build(b, tree, g2_lut3.arg[t][0], built);
      nir_def *c = g2_lut3.op[t] == G2_LUT3_NOT ? NULL
                   : g2_lut3_build(b, tree, g2_lut3.arg[t][1], built);
      switch (g2_lut3.op[t]) {
      case G2_LUT3_NOT: r = nir_inot(b, a); break;
      case G2_LUT3_AND: r = nir_iand(b, a, c); break;
      case G2_LUT3_OR:  r = nir_ior(b, a, c); break;
      case G2_LUT3_XOR: r = nir_ixor(b, a, c); break;
      default:
         r = nir_bitfield_select(b, a, c, g2_lut3_build(b, tree, g2_lut3.arg[t][2], built));
         break;
      }
   }
   built[t] = r;
   return r;
}

/* Marks (pass_flags) and counts the tree's instructions that die with its root. */
static unsigned
g2_lut3_mark_dead(struct g2_lut3_tree *tree, bool mark)
{
   bool dead[G2_LUT3_MAX_NODES] = {false};
   unsigned n = 0;

   for (int i = tree->n_nodes - 1; i >= 0; i--) {
      bool dies = true;
      if (i != (int)tree->n_nodes - 1) {
         nir_def *def = nir_instr_def(tree->node[i]);
         nir_foreach_use_including_if(use, def) {
            bool by_dead = false;
            if (!nir_src_is_if(use)) {
               for (unsigned j = i + 1; j < tree->n_nodes && !by_dead; j++)
                  by_dead = dead[j] && tree->node[j] == nir_src_use_instr(use);
            }
            if (!by_dead) {
               dies = false;
               break;
            }
         }
      }
      dead[i] = dies;
      if (dies) {
         n++;
         if (mark)
            tree->node[i]->pass_flags = 1;
      }
   }
   return n;
}

static bool
g2_lut3_instr(nir_builder *b, nir_alu_instr *alu)
{
   struct g2_lut3_tree tree;
   unsigned table = 0;

   for (unsigned mode = 0; mode < 2; mode++) {
      memset(&tree, 0, sizeof(tree));
      tree.bit_size = alu->def.bit_size;
      tree.const_ops_are_leaves = mode;
      if (!g2_lut3_is_op(&alu->def, &tree))
         return false;
      table = g2_lut3_eval(&alu->def, &tree);
      if (!tree.fail)
         break;
   }
   if (tree.fail || tree.n_nodes < 2)
      return false;

   assert(tree.node[tree.n_nodes - 1] == &alu->instr);
   if (g2_lut3.cost[table] >= g2_lut3_mark_dead(&tree, false))
      return false;

   nir_def *built[256] = {NULL};
   b->cursor = nir_before_instr(&alu->instr);
   nir_def *repl = g2_lut3_build(b, &tree, table, built);
   g2_lut3_mark_dead(&tree, true);
   nir_def_rewrite_uses(&alu->def, repl);
   return true;
}

bool
pan_nir_g2_lut3(nir_shader *shader)
{
   bool progress = false;

   util_call_once(&g2_lut3_once, g2_lut3_init);

   nir_foreach_function_impl(impl, shader) {
      nir_builder b = nir_builder_create(impl);
      bool impl_progress = false;

      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block)
            instr->pass_flags = 0;
      }
      /* Roots first: what a rebuilt root no longer needs is marked and skipped. */
      nir_foreach_block_reverse(block, impl) {
         nir_foreach_instr_reverse_safe(instr, block) {
            if (instr->type != nir_instr_type_alu || instr->pass_flags)
               continue;
            impl_progress |= g2_lut3_instr(&b, nir_instr_as_alu(instr));
         }
      }
      progress |= nir_progress(impl_progress, impl, nir_metadata_control_flow);
   }
   return progress;
}
