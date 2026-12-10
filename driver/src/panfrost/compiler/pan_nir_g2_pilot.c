/*
 * Copyright (C) 2026 Mali G2 fork contributors
 * SPDX-License-Identifier: MIT
 */

#include "pan_compiler.h"
#include "pan_nir.h"
#include "nir_builder.h"
#include "nir_constant_expressions.h"
#include "util/log.h"
#include "util/u_debug.h"
#include "util/u_dynarray.h"
#include "util/u_math.h"

/* PAN_G2_PILOT: integer expressions over FAU words and constants leave the shader. Lost
 * Odyssey's translated shaders test packed flag words before every texture component
 * (((flags >> k) & 3) == 3, == 2, ...); each test costs a shift, a mask, a compare and a
 * branch per warp where the vendor driver branches on a word its pilot shader computed
 * once. Here the command stream computes the words per draw (g2_emit_pilot() in the draw
 * code), after the promoted constants were read, so they see the same memory contents.
 *
 * Runs after g2_promote_bda_consts(): every leaf is a 32-bit load_push_constant at a
 * constant FAU offset. A value is hoisted when something outside such expressions uses it
 * (an if, a select condition, arithmetic on varyings). Booleans are kept as a word that is
 * zero or not, the shader compares it with zero, which the branch and select can do
 * themselves. */
#define G2_PILOT_MAX_NODES 2048
#define G2_PILOT_LEAF      0xff

struct g2_pilot_node {
   uint8_t op;      /* pan_g2_pilot_opcode or G2_PILOT_LEAF */
   int16_t a, b;
   uint32_t imm;    /* constant, shift, or FAU word of a leaf */
   uint32_t umax;   /* the value is never above this */
};

struct g2_pilot_val {
   int16_t node;    /* -1: not computable here */
   bool is_bool;    /* true when (node != 0) != inv */
   bool inv;
};

struct g2_pilot_ctx {
   struct g2_pilot_node nodes[G2_PILOT_MAX_NODES];
   unsigned nnodes;
   bool full;
   /* by nir_def::index: 0 not looked at, 1 computable, 2 not */
   uint8_t *state;
   struct g2_pilot_val *vals;
};

static const struct g2_pilot_val g2_pilot_none = {-1, false, false};

static uint32_t
g2_pilot_mask_above(uint32_t x)
{
   return x >= 0x80000000u ? UINT32_MAX : util_next_power_of_two(x + 1) - 1;
}

static int
g2_pilot_node(struct g2_pilot_ctx *c, unsigned op, int a, int b, uint32_t imm)
{
   const struct g2_pilot_node *na = a >= 0 ? &c->nodes[a] : NULL;
   const struct g2_pilot_node *nb = b >= 0 ? &c->nodes[b] : NULL;
   const bool ca = na && na->op == PAN_G2_PILOT_MOVI;
   const bool cb = nb && nb->op == PAN_G2_PILOT_MOVI;
   uint32_t umax = UINT32_MAX;

   switch (op) {
   case PAN_G2_PILOT_AND:
   case PAN_G2_PILOT_OR:
   case PAN_G2_PILOT_XOR:
   case PAN_G2_PILOT_ADD:
   case PAN_G2_PILOT_UMIN:
      if (a > b) {
         const int t = a;
         a = b;
         b = t;
         return g2_pilot_node(c, op, a, b, imm);
      }
      break;
   default:
      break;
   }

   switch (op) {
   case G2_PILOT_LEAF:
      break;
   case PAN_G2_PILOT_MOVI:
      umax = imm;
      break;
   case PAN_G2_PILOT_AND:
      if (ca && cb)
         return g2_pilot_node(c, PAN_G2_PILOT_MOVI, -1, -1, na->imm & nb->imm);
      if (a == b)
         return a;
      umax = MIN2(na->umax, nb->umax);
      break;
   case PAN_G2_PILOT_OR:
      if (ca && cb)
         return g2_pilot_node(c, PAN_G2_PILOT_MOVI, -1, -1, na->imm | nb->imm);
      if (a == b)
         return a;
      umax = g2_pilot_mask_above(MAX2(na->umax, nb->umax));
      break;
   case PAN_G2_PILOT_XOR:
      if (ca && cb)
         return g2_pilot_node(c, PAN_G2_PILOT_MOVI, -1, -1, na->imm ^ nb->imm);
      if (ca && na->imm == 0)
         return b;
      if (cb && nb->imm == 0)
         return a;
      umax = g2_pilot_mask_above(MAX2(na->umax, nb->umax));
      break;
   case PAN_G2_PILOT_ADD:
      if (ca && cb)
         return g2_pilot_node(c, PAN_G2_PILOT_MOVI, -1, -1, na->imm + nb->imm);
      if (na->umax <= UINT32_MAX - nb->umax)
         umax = na->umax + nb->umax;
      break;
   case PAN_G2_PILOT_SUB:
      if (ca && cb)
         return g2_pilot_node(c, PAN_G2_PILOT_MOVI, -1, -1, na->imm - nb->imm);
      break;
   case PAN_G2_PILOT_UMIN:
      if (ca && cb)
         return g2_pilot_node(c, PAN_G2_PILOT_MOVI, -1, -1, MIN2(na->imm, nb->imm));
      if (a == b)
         return a;
      umax = MIN2(na->umax, nb->umax);
      break;
   case PAN_G2_PILOT_NOT:
      if (ca)
         return g2_pilot_node(c, PAN_G2_PILOT_MOVI, -1, -1, ~na->imm);
      break;
   case PAN_G2_PILOT_SHL:
      if (ca)
         return g2_pilot_node(c, PAN_G2_PILOT_MOVI, -1, -1, na->imm << imm);
      if (imm == 0)
         return a;
      if (na->umax <= (UINT32_MAX >> imm))
         umax = na->umax << imm;
      break;
   case PAN_G2_PILOT_SHR:
      if (ca)
         return g2_pilot_node(c, PAN_G2_PILOT_MOVI, -1, -1, na->imm >> imm);
      if (imm == 0)
         return a;
      umax = na->umax >> imm;
      break;
   default:
      UNREACHABLE("pilot op");
   }

   for (unsigned i = 0; i < c->nnodes; i++) {
      const struct g2_pilot_node *n = &c->nodes[i];
      if (n->op == op && n->a == a && n->b == b && n->imm == imm)
         return i;
   }

   if (c->nnodes == G2_PILOT_MAX_NODES) {
      c->full = true;
      return -1;
   }

   c->nodes[c->nnodes] = (struct g2_pilot_node){op, a, b, imm, umax};
   return c->nnodes++;
}

static int
g2_pilot_imm(struct g2_pilot_ctx *c, uint32_t v)
{
   return g2_pilot_node(c, PAN_G2_PILOT_MOVI, -1, -1, v);
}

/* A boolean as 0 or 1. */
static int
g2_pilot_norm(struct g2_pilot_ctx *c, struct g2_pilot_val v)
{
   int n = v.node;

   if (n < 0)
      return -1;
   if (c->nodes[n].umax > 1) {
      const int one = g2_pilot_imm(c, 1);
      n = one < 0 ? -1 : g2_pilot_node(c, PAN_G2_PILOT_UMIN, n, one, 0);
   }
   if (n >= 0 && v.inv) {
      const int one = g2_pilot_imm(c, 1);
      n = one < 0 ? -1 : g2_pilot_node(c, PAN_G2_PILOT_XOR, n, one, 0);
   }
   return n;
}

static struct g2_pilot_val g2_pilot_scalar(struct g2_pilot_ctx *c, nir_scalar s);

/* Source i of a scalar ALU as an integer word (booleans as 0 or 1). */
static int
g2_pilot_src(struct g2_pilot_ctx *c, nir_scalar s, unsigned i)
{
   const struct g2_pilot_val v = g2_pilot_scalar(c, nir_scalar_chase_alu_src(s, i));

   return v.is_bool ? g2_pilot_norm(c, v) : v.node;
}

static struct g2_pilot_val
g2_pilot_alu(struct g2_pilot_ctx *c, nir_scalar s)
{
   const nir_op op = nir_scalar_alu_op(s);
   const unsigned bits = s.def->bit_size;
   struct g2_pilot_val r = {-1, bits == 1, false};

   if (bits != 1 && bits != 32)
      return g2_pilot_none;

   switch (op) {
   case nir_op_iand:
   case nir_op_ior:
   case nir_op_ixor:
   case nir_op_iadd:
   case nir_op_isub:
   case nir_op_umin: {
      if (bits == 1 && (op == nir_op_iadd || op == nir_op_isub || op == nir_op_umin))
         return g2_pilot_none;
      const int a = g2_pilot_src(c, s, 0), b = g2_pilot_src(c, s, 1);
      if (a < 0 || b < 0)
         return g2_pilot_none;
      r.node = g2_pilot_node(c,
                             op == nir_op_iand ? PAN_G2_PILOT_AND :
                             op == nir_op_ior ? PAN_G2_PILOT_OR :
                             op == nir_op_ixor ? PAN_G2_PILOT_XOR :
                             op == nir_op_iadd ? PAN_G2_PILOT_ADD :
                             op == nir_op_isub ? PAN_G2_PILOT_SUB :
                                                 PAN_G2_PILOT_UMIN,
                             a, b, 0);
      break;
   }
   case nir_op_inot: {
      const struct g2_pilot_val v =
         g2_pilot_scalar(c, nir_scalar_chase_alu_src(s, 0));
      if (v.node < 0)
         return g2_pilot_none;
      if (bits == 1) {
         r = v;
         r.inv = !v.inv;
      } else {
         r.node = g2_pilot_node(c, PAN_G2_PILOT_NOT, v.node, -1, 0);
      }
      break;
   }
   case nir_op_ishl:
   case nir_op_ushr: {
      nir_scalar amount = nir_scalar_chase_movs(nir_scalar_chase_alu_src(s, 1));
      if (bits != 32 || !nir_scalar_is_const(amount))
         return g2_pilot_none;
      const int a = g2_pilot_src(c, s, 0);
      if (a < 0)
         return g2_pilot_none;
      r.node = g2_pilot_node(c, op == nir_op_ishl ? PAN_G2_PILOT_SHL :
                                                    PAN_G2_PILOT_SHR,
                             a, -1, nir_scalar_as_uint(amount) & 31);
      break;
   }
   case nir_op_ieq:
   case nir_op_ine:
   case nir_op_ult:
   case nir_op_uge:
   case nir_op_ilt:
   case nir_op_ige: {
      const unsigned src_bits = nir_scalar_chase_alu_src(s, 0).def->bit_size;
      if (bits != 1 || (src_bits != 32 && src_bits != 1))
         return g2_pilot_none;
      const int a = g2_pilot_src(c, s, 0), b = g2_pilot_src(c, s, 1);
      if (a < 0 || b < 0)
         return g2_pilot_none;
      if (op == nir_op_ieq || op == nir_op_ine) {
         r.node = g2_pilot_node(c, PAN_G2_PILOT_XOR, a, b, 0);
         r.inv = op == nir_op_ieq;
      } else {
         if (src_bits != 32)
            return g2_pilot_none;
         /* Signed compares only where both sides cannot be negative. */
         if ((op == nir_op_ilt || op == nir_op_ige) &&
             (c->nodes[a].umax > INT32_MAX || c->nodes[b].umax > INT32_MAX))
            return g2_pilot_none;
         /* a < b exactly when min(a, b) differs from b. */
         const int m = g2_pilot_node(c, PAN_G2_PILOT_UMIN, a, b, 0);
         if (m < 0)
            return g2_pilot_none;
         r.node = g2_pilot_node(c, PAN_G2_PILOT_XOR, m, b, 0);
         r.inv = op == nir_op_uge || op == nir_op_ige;
      }
      break;
   }
   case nir_op_b2i32: {
      const struct g2_pilot_val v =
         g2_pilot_scalar(c, nir_scalar_chase_alu_src(s, 0));
      if (bits != 32 || !v.is_bool)
         return g2_pilot_none;
      r.node = g2_pilot_norm(c, v);
      break;
   }
   case nir_op_bcsel: {
      const struct g2_pilot_val cond =
         g2_pilot_scalar(c, nir_scalar_chase_alu_src(s, 0));
      if (cond.node < 0 || !cond.is_bool)
         return g2_pilot_none;
      const int x = g2_pilot_src(c, s, 1), y = g2_pilot_src(c, s, 2);
      const int n = g2_pilot_norm(c, cond), zero = g2_pilot_imm(c, 0);
      if (x < 0 || y < 0 || n < 0 || zero < 0)
         return g2_pilot_none;
      /* y ^ ((x ^ y) & -cond) */
      const int mask = g2_pilot_node(c, PAN_G2_PILOT_SUB, zero, n, 0);
      const int d = g2_pilot_node(c, PAN_G2_PILOT_XOR, x, y, 0);
      const int t = mask < 0 || d < 0 ? -1 :
                    g2_pilot_node(c, PAN_G2_PILOT_AND, d, mask, 0);
      r.node = t < 0 ? -1 : g2_pilot_node(c, PAN_G2_PILOT_XOR, y, t, 0);
      break;
   }
   default:
      return g2_pilot_none;
   }

   return r.node < 0 ? g2_pilot_none : r;
}

static struct g2_pilot_val
g2_pilot_scalar(struct g2_pilot_ctx *c, nir_scalar s)
{
   s = nir_scalar_chase_movs(s);

   if (nir_scalar_is_const(s)) {
      if (s.def->bit_size == 1) {
         const int n = g2_pilot_imm(c, nir_scalar_as_bool(s) ? 1 : 0);
         return (struct g2_pilot_val){n, true, false};
      }
      if (s.def->bit_size != 32)
         return g2_pilot_none;
      return (struct g2_pilot_val){g2_pilot_imm(c, nir_scalar_as_uint(s)), false, false};
   }

   if (nir_scalar_is_intrinsic(s)) {
      if (nir_scalar_intrinsic_op(s) != nir_intrinsic_load_push_constant ||
          s.def->bit_size != 32)
         return g2_pilot_none;
      nir_intrinsic_instr *pc = nir_def_as_intrinsic(s.def);
      if (!nir_src_is_const(pc->src[0]))
         return g2_pilot_none;
      const unsigned off = nir_intrinsic_base(pc) + nir_src_as_uint(pc->src[0]);
      if (off % 4 || off / 4 + s.comp > UINT8_MAX)
         return g2_pilot_none;
      return (struct g2_pilot_val){
         g2_pilot_node(c, G2_PILOT_LEAF, -1, -1, off / 4 + s.comp), false, false};
   }

   if (!nir_scalar_is_alu(s) || s.def->num_components != 1)
      return g2_pilot_none;

   const unsigned idx = s.def->index;
   if (c->state[idx] == 0) {
      /* An expression never reaches itself, phis are not followed. */
      c->state[idx] = 2;
      const struct g2_pilot_val v = g2_pilot_alu(c, s);
      c->vals[idx] = v;
      c->state[idx] = v.node >= 0 ? 1 : 2;
   }
   return c->state[idx] == 1 ? c->vals[idx] : g2_pilot_none;
}

struct g2_pilot_root {
   nir_def *def;
   struct g2_pilot_val val;
   bool cond;         /* decides an if or a select */
   uint16_t word;     /* destination FAU word */
   float gain;        /* shader instructions it removes, shared ones split */
};

static bool
g2_pilot_use_is_outside(struct g2_pilot_ctx *c, nir_src *use, bool *cond)
{
   if (nir_src_is_if(use)) {
      *cond = true;
      return true;
   }

   nir_instr *user = nir_src_use_instr(use);
   if (user->type == nir_instr_type_alu) {
      nir_alu_instr *alu = nir_instr_as_alu(user);
      if (alu->def.num_components == 1 && c->state[alu->def.index] == 1)
         return false;
      if (alu->op == nir_op_bcsel && &alu->src[0].src == use)
         *cond = true;
   }
   return true;
}

/* Assigns registers for the first nroots roots and writes the program. Returns the
 * number of roots that fit (the program is only valid when that equals nroots). */
static unsigned
g2_pilot_schedule(struct g2_pilot_ctx *c, const struct g2_pilot_root *roots,
                  unsigned nroots, struct pan_g2_pilot *out)
{
   enum { EV_MAX = PAN_G2_PILOT_MAX_OPS };
   struct { int16_t node; int16_t word; } ev[EV_MAX]; /* word < 0: compute */
   unsigned nev = 0;
   int16_t *reg = malloc(c->nnodes * sizeof(int16_t));
   int16_t *last = malloc(c->nnodes * sizeof(int16_t));
   int16_t stack[64];
   unsigned done = nroots;

   memset(out, 0, sizeof(*out));
   for (unsigned i = 0; i < c->nnodes; i++)
      reg[i] = last[i] = -1;

   /* Events in order: every node once, before its first user; a store per root. reg[]
    * doubles as the "already placed" mark here (-2). */
   for (unsigned r = 0; r < nroots && done == nroots; r++) {
      unsigned sp = 0;
      stack[sp++] = roots[r].val.node;
      while (sp && done == nroots) {
         const int n = stack[sp - 1];
         const struct g2_pilot_node *nd = &c->nodes[n];
         if (reg[n] != -1) {
            sp--;
            continue;
         }
         if (nd->op == G2_PILOT_LEAF) {
            if (out->leaf_count == PAN_G2_PILOT_MAX_LEAVES) {
               done = r;
               break;
            }
            out->leaf_word[out->leaf_count++] = nd->imm;
            reg[n] = -2;
            sp--;
            continue;
         }
         const int kids[2] = {nd->a, nd->b};
         bool pushed = false;
         for (unsigned k = 0; k < 2; k++) {
            if (kids[k] >= 0 && reg[kids[k]] == -1) {
               if (sp == ARRAY_SIZE(stack)) {
                  done = r;
                  break;
               }
               stack[sp++] = kids[k];
               pushed = true;
            }
         }
         if (pushed || done != nroots)
            continue;
         if (nev == EV_MAX) {
            done = r;
            break;
         }
         ev[nev].node = n;
         ev[nev++].word = -1;
         reg[n] = -2;
         sp--;
      }
      if (done != nroots)
         break;

      /* Roots that share a word are stored once. */
      bool stored = false;
      for (unsigned q = 0; q < r; q++)
         stored |= roots[q].word == roots[r].word;
      if (!stored) {
         if (nev == EV_MAX) {
            done = r;
            break;
         }
         ev[nev].node = roots[r].val.node;
         ev[nev++].word = roots[r].word;
      }
   }

   if (done == nroots) {
      for (unsigned i = 0; i < nev; i++) {
         const struct g2_pilot_node *nd = &c->nodes[ev[i].node];
         if (ev[i].word >= 0) {
            last[ev[i].node] = i;
         } else {
            if (nd->a >= 0)
               last[nd->a] = i;
            if (nd->b >= 0)
               last[nd->b] = i;
         }
      }

      /* Leaves keep registers 0..leaf_count-1 for the whole program. */
      unsigned nleaf = 0;
      for (unsigned l = 0; l < out->leaf_count; l++) {
         for (unsigned i = 0; i < c->nnodes; i++) {
            if (c->nodes[i].op == G2_PILOT_LEAF && reg[i] == -2 &&
                c->nodes[i].imm == out->leaf_word[l]) {
               reg[i] = nleaf++;
               break;
            }
         }
      }
      assert(nleaf == out->leaf_count);

      /* 0 free, 1 free but read by a store that was not waited for, 2 in use */
      uint8_t state[PAN_G2_PILOT_REGS] = {0};
      bool stored[PAN_G2_PILOT_REGS] = {false};
      unsigned nops = 0, root_of_event = 0;
      for (unsigned l = 0; l < nleaf; l++)
         state[l] = 2;

      for (unsigned i = 0; i < nev && done == nroots; i++) {
         const int n = ev[i].node;
         const struct g2_pilot_node *nd = &c->nodes[n];
         struct pan_g2_pilot_op op = {0};

         if (nops + 2 > PAN_G2_PILOT_MAX_OPS) {
            done = root_of_event;
            break;
         }

         if (ev[i].word >= 0) {
            op.op = PAN_G2_PILOT_STORE;
            op.a = reg[n];
            op.imm = ev[i].word;
            out->ops[nops++] = op;
            stored[reg[n]] = true;
            root_of_event++;
         } else {
            int d = -1;
            for (unsigned pass = 0; pass < 2 && d < 0; pass++) {
               for (unsigned q = nleaf; q < PAN_G2_PILOT_REGS; q++) {
                  if (state[q] == 0) {
                     d = q;
                     break;
                  }
               }
               if (d >= 0 || pass)
                  break;
               bool any = false;
               for (unsigned q = nleaf; q < PAN_G2_PILOT_REGS; q++) {
                  if (state[q] == 1) {
                     state[q] = 0;
                     any = true;
                  }
               }
               if (!any)
                  break;
               out->ops[nops++] =
                  (struct pan_g2_pilot_op){.op = PAN_G2_PILOT_FLUSH};
               memset(stored, 0, sizeof(stored));
            }
            if (d < 0) {
               done = root_of_event;
               break;
            }
            op.op = nd->op;
            op.dst = d;
            op.a = nd->a >= 0 ? reg[nd->a] : 0;
            op.b = nd->b >= 0 ? reg[nd->b] : 0;
            op.imm = nd->imm;
            out->ops[nops++] = op;
            reg[n] = d;
            state[d] = 2;
         }

         /* Give back what this event used last. A node nobody uses after its own
          * computation cannot exist: every node feeds a root. */
         const int used[3] = {ev[i].word >= 0 ? n : nd->a,
                              ev[i].word >= 0 ? -1 : nd->b, -1};
         for (unsigned k = 0; k < 2; k++) {
            const int u = used[k];
            if (u >= 0 && last[u] == (int)i && c->nodes[u].op != G2_PILOT_LEAF &&
                state[reg[u]] == 2)
               state[reg[u]] = stored[reg[u]] ? 1 : 0;
         }
      }
      out->op_count = nops;
   }

   free(reg);
   free(last);
   return done;
}


/* PAN_G2_PILOT_CHECK=N (default 0): before a shader is rewritten, run its pilot program on
 * N made-up sets of FAU words and compare every root with the value the NIR expression
 * has for the same words. A shader that fails is left alone. */
DEBUG_GET_ONCE_NUM_OPTION(g2_pilot_check, "PAN_G2_PILOT_CHECK", 0)

struct g2_pilot_eval {
   const uint32_t *fau;
   uint32_t *val;
   uint32_t *stamp;
   uint32_t now;
};

static uint32_t
g2_pilot_eval_scalar(struct g2_pilot_eval *e, nir_scalar s)
{
   s = nir_scalar_chase_movs(s);

   if (nir_scalar_is_const(s))
      return s.def->bit_size == 1 ? nir_scalar_as_bool(s) : nir_scalar_as_uint(s);

   if (nir_scalar_is_intrinsic(s)) {
      nir_intrinsic_instr *pc = nir_def_as_intrinsic(s.def);
      return e->fau[(nir_intrinsic_base(pc) + nir_src_as_uint(pc->src[0])) / 4 + s.comp];
   }

   const unsigned idx = s.def->index;
   if (e->stamp[idx] == e->now)
      return e->val[idx];

   nir_alu_instr *alu = nir_def_as_alu(s.def);
   nir_const_value src[NIR_ALU_MAX_INPUTS], *srcs[NIR_ALU_MAX_INPUTS], dest;
   const unsigned n = nir_op_infos[alu->op].num_inputs;
   /* The size the opcode is evaluated at, as nir_opt_constant_folding picks it. */
   unsigned bit_size = 0;

   if (!nir_alu_type_get_type_size(nir_op_infos[alu->op].output_type))
      bit_size = s.def->bit_size;

   for (unsigned i = 0; i < n; i++) {
      nir_scalar in = nir_scalar_chase_alu_src(s, i);
      const uint32_t v = g2_pilot_eval_scalar(e, in);
      src[i] = nir_const_value_for_raw_uint(v, in.def->bit_size);
      srcs[i] = &src[i];
      if (bit_size == 0 &&
          !nir_alu_type_get_type_size(nir_op_infos[alu->op].input_types[i]))
         bit_size = in.def->bit_size;
   }
   if (bit_size == 0)
      bit_size = 32;
   nir_eval_const_opcode(alu->op, &dest, NULL, 1, bit_size, srcs, 0);

   const uint32_t r = s.def->bit_size == 1 ? dest.b : dest.u32;
   e->val[idx] = r;
   e->stamp[idx] = e->now;
   return r;
}

static bool
g2_pilot_run(const struct pan_g2_pilot *p, uint32_t *fau)
{
   uint32_t reg[PAN_G2_PILOT_REGS] = {0};
   bool pending[PAN_G2_PILOT_REGS] = {false};

   for (unsigned l = 0; l < p->leaf_count; l++)
      reg[l] = fau[p->leaf_word[l]];

   for (unsigned i = 0; i < p->op_count; i++) {
      const struct pan_g2_pilot_op *op = &p->ops[i];
      const uint32_t x = reg[op->a], y = reg[op->b];
      uint32_t d = 0;

      if (op->op == PAN_G2_PILOT_STORE) {
         fau[op->imm] = x;
         pending[op->a] = true;
         continue;
      }
      if (op->op == PAN_G2_PILOT_FLUSH) {
         memset(pending, 0, sizeof(pending));
         continue;
      }

      switch (op->op) {
      case PAN_G2_PILOT_MOVI: d = op->imm; break;
      case PAN_G2_PILOT_AND:  d = x & y; break;
      case PAN_G2_PILOT_OR:   d = x | y; break;
      case PAN_G2_PILOT_XOR:  d = x ^ y; break;
      case PAN_G2_PILOT_ADD:  d = x + y; break;
      case PAN_G2_PILOT_SUB:  d = x - y; break;
      case PAN_G2_PILOT_UMIN: d = MIN2(x, y); break;
      case PAN_G2_PILOT_NOT:  d = ~x; break;
      case PAN_G2_PILOT_SHL:  d = x << op->imm; break;
      case PAN_G2_PILOT_SHR:  d = x >> op->imm; break;
      default: return false;
      }
      /* A register a store still reads must not change, and leaves stay. */
      if (op->dst >= PAN_G2_PILOT_REGS || op->dst < p->leaf_count || pending[op->dst])
         return false;
      reg[op->dst] = d;
   }
   return true;
}

static bool
g2_pilot_check(nir_function_impl *impl, const struct g2_pilot_root *rs, unsigned nroots,
               const struct pan_g2_pilot *p, unsigned vectors)
{
   uint32_t fau[256], seed = 0x9e3779b9u;
   struct g2_pilot_eval e = {
      .fau = fau,
      .val = calloc(impl->ssa_alloc, sizeof(uint32_t)),
      .stamp = calloc(impl->ssa_alloc, sizeof(uint32_t)),
   };
   bool ok = true;

   for (unsigned v = 0; v < vectors && ok; v++) {
      for (unsigned w = 0; w < ARRAY_SIZE(fau); w++) {
         seed = seed * 1664525u + 1013904223u;
         uint32_t x = seed;
         seed = seed * 1664525u + 1013904223u;
         /* All zero, all ones, small numbers, sparse and dense bit patterns. */
         switch (v % 6) {
         case 0: x = v ? x : 0; break;
         case 1: x = v > 1 ? x & (seed >> 7) : UINT32_MAX; break;
         case 2: x = (x >> 13) & 7; break;
         case 3: x = x | (seed << 3); break;
         case 4: x = (x >> 9) & 0xff; break;
         default: break;
         }
         fau[w] = x;
      }
      e.now = v + 1;

      /* The expressions read the words the program is about to overwrite only through
       * the roots, so evaluate them first. */
      uint32_t *want = malloc(MAX2(nroots, 1) * sizeof(uint32_t));
      for (unsigned r = 0; r < nroots; r++)
         want[r] = g2_pilot_eval_scalar(&e, nir_get_scalar(rs[r].def, 0));

      ok = g2_pilot_run(p, fau);
      if (!ok)
         fprintf(stderr, "PILOT_CHECK program invalid (vector %u)\n", v);
      for (unsigned r = 0; r < nroots && ok; r++) {
         const uint32_t got = fau[rs[r].word];
         ok = rs[r].val.is_bool ? ((got != 0) != rs[r].val.inv) == (want[r] != 0) :
                                  got == want[r];
         if (!ok)
            fprintf(stderr, "PILOT_CHECK vector %u root %u word %u bool=%u inv=%u "
                            "want 0x%x got 0x%x def %u\n",
                    v, r, rs[r].word, rs[r].val.is_bool, rs[r].val.inv, want[r], got,
                    rs[r].def->index);
      }
      free(want);
   }

   free(e.val);
   free(e.stamp);
   return ok;
}

static bool
g2_pilot_hoistable(const struct g2_pilot_ctx *c, const nir_def *def)
{
   const nir_instr *instr = nir_def_instr((nir_def *)def);
   return instr->type == nir_instr_type_alu && def->num_components == 1 &&
          nir_instr_as_alu((nir_instr *)instr)->op != nir_op_mov && c->state[def->index] == 1;
}

/* The expressions that only root r keeps alive are r itself and what it reaches without
 * passing another candidate. pass 0 counts, per expression, the roots that reach it;
 * pass 1 adds up 1/count: an expression two roots share goes away only when both go. */
struct g2_pilot_cone {
   const struct g2_pilot_ctx *c;
   const uint8_t *is_cand;
   uint16_t *stamp, *reach;
   uint16_t now;
   bool sum;
   float gain;
};

static void
g2_pilot_cone_visit(struct g2_pilot_cone *k, nir_def *def)
{
   if (k->stamp[def->index] == k->now)
      return;
   k->stamp[def->index] = k->now;

   if (k->sum)
      k->gain += 1.0f / k->reach[def->index];
   else
      k->reach[def->index]++;

   nir_alu_instr *alu = nir_def_as_alu(def);
   for (unsigned i = 0; i < nir_op_infos[alu->op].num_inputs; i++) {
      nir_scalar in =
         nir_scalar_chase_movs(nir_scalar_chase_alu_src(nir_get_scalar(def, 0), i));
      if (g2_pilot_hoistable(k->c, in.def) && !k->is_cand[in.def->index])
         g2_pilot_cone_visit(k, in.def);
   }
}

static int
g2_pilot_root_cmp(const void *pa, const void *pb)
{
   const struct g2_pilot_root *a = pa, *b = pb;

   if (a->gain != b->gain)
      return a->gain > b->gain ? -1 : 1;
   if (a->val.node != b->val.node)
      return a->val.node < b->val.node ? -1 : 1;
   return a->def->index < b->def->index ? -1 : a->def->index > b->def->index;
}

/* True when the test is a FAU word against zero: the branch does that on its own. */
static bool
g2_pilot_is_plain_test(const struct g2_pilot_ctx *c, nir_def *def)
{
   nir_alu_instr *alu = nir_def_as_alu(def);

   if (alu->op != nir_op_ieq && alu->op != nir_op_ine)
      return false;
   for (unsigned i = 0; i < 2; i++) {
      nir_scalar x = nir_scalar_chase_movs(nir_scalar_chase_alu_src(nir_get_scalar(def, 0), i));
      nir_scalar y =
         nir_scalar_chase_movs(nir_scalar_chase_alu_src(nir_get_scalar(def, 0), !i));
      if (nir_scalar_is_const(x) && nir_scalar_as_uint(x) == 0 && nir_scalar_is_intrinsic(y))
         return true;
   }
   return false;
}

unsigned
pan_nir_g2_pilot(nir_shader *nir, unsigned base_word, unsigned max_words,
                 struct pan_g2_pilot *out, unsigned stats[8])
{
   memset(out, 0, sizeof(*out));

   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_index_ssa_defs(impl);

   struct g2_pilot_ctx *c = calloc(1, sizeof(*c));
   c->state = calloc(impl->ssa_alloc, 1);
   c->vals = calloc(impl->ssa_alloc, sizeof(*c->vals));
   struct util_dynarray roots = UTIL_DYNARRAY_INIT;

   nir_foreach_block(block, impl) {
      nir_foreach_instr(instr, block) {
         if (instr->type != nir_instr_type_alu)
            continue;
         nir_alu_instr *alu = nir_instr_as_alu(instr);
         if (alu->def.num_components == 1)
            g2_pilot_scalar(c, nir_get_scalar(&alu->def, 0));
      }
   }

   /* Conditions first: they are what the warps pay for, and the FAU words may run out. */
   for (unsigned want_cond = 2; want_cond-- > 0;) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_alu)
               continue;
            nir_alu_instr *alu = nir_instr_as_alu(instr);
            if (alu->op == nir_op_mov || alu->def.num_components != 1 ||
                c->state[alu->def.index] != 1)
               continue;
            const struct g2_pilot_val v = c->vals[alu->def.index];
            const unsigned nop = c->nodes[v.node].op;
            if (nop == G2_PILOT_LEAF || nop == PAN_G2_PILOT_MOVI)
               continue;

            bool outside = false, cond = false;
            nir_foreach_use_including_if(use, &alu->def)
               outside |= g2_pilot_use_is_outside(c, use, &cond);
            if (!outside || cond != (bool)want_cond)
               continue;

            struct g2_pilot_root r = {&alu->def, v, cond, 0};
            util_dynarray_append(&roots, r);
         }
      }
   }

   struct g2_pilot_root *rs = util_dynarray_begin(&roots);
   unsigned nroots = util_dynarray_num_elements(&roots, struct g2_pilot_root);
   const unsigned cand = nroots;
   unsigned nwords = 0, checked = 0, cand_cond = 0, kept_cond = 0, dying = 0;

   /* Rank the candidates by what they remove from the shader. A value read from a FAU
    * word still costs the shader a move or a compare, a test may be free as it is. */
   uint8_t *is_cand = calloc(impl->ssa_alloc, 1);
   uint8_t *dies = calloc(impl->ssa_alloc, 1);
   int16_t *root_of = malloc(impl->ssa_alloc * sizeof(int16_t));
   struct g2_pilot_cone cone = {
      .c = c,
      .is_cand = is_cand,
      .stamp = calloc(impl->ssa_alloc, sizeof(uint16_t)),
      .reach = calloc(impl->ssa_alloc, sizeof(uint16_t)),
   };

   if (nroots > 4096)
      nroots = 4096;
   for (unsigned i = 0; i < nroots; i++) {
      is_cand[rs[i].def->index] = 1;
      cand_cond += rs[i].cond;
   }
   for (unsigned pass = 0; pass < 2; pass++) {
      cone.sum = pass;
      for (unsigned i = 0; i < nroots; i++) {
         cone.now++;
         cone.gain = 0.0f;
         g2_pilot_cone_visit(&cone, rs[i].def);
         if (pass)
            rs[i].gain = cone.gain - (rs[i].cond ? 0.0f : 1.0f);
      }
   }

   /* Roots with the same value share a word (the same test at several places), so the
    * words are ranked: by what all the roots of a value remove together. */
   unsigned ranked = 0;
   {
      float *node_gain = calloc(c->nnodes, sizeof(float));
      unsigned n = 0;

      for (unsigned i = 0; i < nroots; i++) {
         if (rs[i].gain < 0.99f || (rs[i].cond && g2_pilot_is_plain_test(c, rs[i].def)))
            continue;
         node_gain[rs[i].val.node] += rs[i].gain;
         rs[n++] = rs[i];
      }
      for (unsigned i = 0; i < n; i++)
         rs[i].gain = node_gain[rs[i].val.node];
      free(node_gain);
      qsort(rs, n, sizeof(*rs), g2_pilot_root_cmp);
      nroots = ranked = n;
   }

   struct g2_pilot_root *uniq = malloc(MAX2(nroots, 1) * sizeof(*uniq));
   for (unsigned i = 0; i < nroots; i++) {
      if (i == 0 || rs[i].val.node != rs[i - 1].val.node) {
         if (nwords >= max_words || base_word + nwords > UINT8_MAX) {
            nroots = i;
            break;
         }
         uniq[nwords] = rs[i];
         uniq[nwords].word = base_word + nwords;
         nwords++;
      }
      rs[i].word = base_word + nwords - 1;
   }

   while (nwords) {
      const unsigned fit = g2_pilot_schedule(c, uniq, nwords, out);
      if (fit == nwords)
         break;
      nwords = fit;
   }
   free(uniq);
   {
      unsigned n = 0;
      for (unsigned i = 0; i < nroots; i++) {
         if (rs[i].word < base_word + nwords)
            rs[n++] = rs[i];
      }
      nroots = n;
   }

   const unsigned vectors = debug_get_option_g2_pilot_check();
   if (nroots && vectors) {
      checked = vectors;
      if (!g2_pilot_check(impl, rs, nroots, out, vectors)) {
         mesa_loge("PAN_G2_PILOT self-check failed, shader left alone");
         fprintf(stderr, "PILOT_CHECK_FAIL roots=%u\n", nroots);
         nroots = 0;
         checked = UINT32_MAX;
      }
   }

   unsigned top = base_word;
   if (nroots) {
      /* With only some of the candidates taken, an expression goes away when every user
       * of it does; a taken root always does, what still uses it reads the word. */
      memset(root_of, 0xff, impl->ssa_alloc * sizeof(int16_t));
      for (unsigned i = 0; i < nroots; i++) {
         root_of[rs[i].def->index] = i;
         kept_cond += rs[i].cond;
      }
      nir_foreach_block_reverse(block, impl) {
         nir_foreach_instr_reverse(instr, block) {
            if (instr->type != nir_instr_type_alu)
               continue;
            nir_def *def = &nir_instr_as_alu(instr)->def;
            if (!g2_pilot_hoistable(c, def))
               continue;

            bool gone = true;
            if (root_of[def->index] < 0) {
               nir_foreach_use_including_if(use, def) {
                  if (nir_src_is_if(use)) {
                     gone = false;
                     break;
                  }
                  nir_instr *user = nir_src_use_instr(use);
                  if (user->type != nir_instr_type_alu ||
                      !dies[nir_instr_as_alu(user)->def.index]) {
                     gone = false;
                     break;
                  }
               }
            }
            dies[def->index] = gone;
            dying += gone;
         }
      }

      nir_builder b = nir_builder_create(impl);

      for (unsigned i = 0; i < nroots; i++) {
         top = MAX2(top, rs[i].word + 1u);
         b.cursor = nir_after_instr(nir_def_instr(rs[i].def));
         nir_def *repl = nir_load_push_constant(&b, 1, 32,
                                                nir_imm_int(&b, rs[i].word * 4),
                                                .base = 0, .range = 0);
         if (rs[i].val.is_bool)
            repl = rs[i].val.inv ? nir_ieq_imm(&b, repl, 0) : nir_ine_imm(&b, repl, 0);

         nir_foreach_use_including_if_safe(use, rs[i].def) {
            if (!nir_src_is_if(use)) {
               nir_instr *user = nir_src_use_instr(use);
               if (user == nir_def_instr(repl) || user->type == nir_instr_type_load_const)
                  continue;
               if (user->type == nir_instr_type_alu &&
                   dies[nir_instr_as_alu(user)->def.index])
                  continue;
            }
            nir_src_rewrite(use, repl);
         }
      }

      out->root_count = MIN2(nroots, UINT8_MAX);
      nir_progress(true, impl, nir_metadata_control_flow);
      NIR_PASS(_, nir, nir_opt_dce);
   } else {
      memset(out, 0, sizeof(*out));
   }

   if (stats) {
      stats[0] = c->nnodes;
      stats[1] = cand;
      stats[2] = nroots;
      stats[3] = checked;
      stats[4] = cand_cond;
      stats[5] = kept_cond;
      stats[6] = ranked;
      stats[7] = dying;
   }

   free(is_cand);
   free(dies);
   free(root_of);
   free(cone.stamp);
   free(cone.reach);

   util_dynarray_fini(&roots);
   free(c->state);
   free(c->vals);
   free(c);
   return top - base_word;
}

/* PAN_G2_TEX_SIZE_FAU: textureSize() of a fixed descriptor. pan_nir_load_va_tex_size() reads
 * the descriptor through the resource table (load_ssbo on handle 62 << 24 | table, offset =
 * index * 32) and computes, per thread, null ? 0 : field + 1 from its 16-bit fields; the
 * shaders then convert it to float. With a constant table and offset, every one of these
 * values is the same for the whole draw, so the driver reads the descriptor from the set's host copy when the draw is recorded and fills FAU words. */
struct g2_texsz_match {
   nir_intrinsic_instr *load;
   uint8_t field, kind;
   bool ok;
};

static nir_intrinsic_instr *
g2_texsz_desc_load(nir_scalar s, unsigned *field)
{
   s = nir_scalar_chase_movs(s);
   if (!nir_scalar_is_intrinsic(s) ||
       nir_scalar_intrinsic_op(s) != nir_intrinsic_load_ssbo)
      return NULL;

   nir_intrinsic_instr *load = nir_def_as_intrinsic(s.def);
   if (load->def.bit_size != 16 || load->def.num_components < 4 ||
       !nir_src_is_const(load->src[0]) || !nir_src_is_const(load->src[1]))
      return NULL;

   const uint32_t handle = nir_src_as_uint(load->src[0]);
   const uint32_t offset = nir_src_as_uint(load->src[1]);
   if ((handle >> 24) != 62 || (handle & 0xffffff) == 0 || (handle & 0xffffff) > UINT8_MAX ||
       offset % 32)
      return NULL;

   *field = s.comp;
   return load;
}

static bool
g2_texsz_is_zero(nir_scalar s)
{
   s = nir_scalar_chase_movs(s);
   return nir_scalar_is_const(s) && nir_scalar_as_uint(s) == 0;
}

/* The null test: field 0 of the descriptor == 0 (*ne false) or != 0 (*ne true). */
static nir_intrinsic_instr *
g2_texsz_null_load(nir_scalar cond, bool *ne)
{
   cond = nir_scalar_chase_movs(cond);
   if (!nir_scalar_is_alu(cond))
      return NULL;
   const nir_op cop = nir_scalar_alu_op(cond);
   if (cop != nir_op_ieq && cop != nir_op_ine)
      return NULL;
   *ne = cop == nir_op_ine;

   nir_scalar c0 = nir_scalar_chase_alu_src(cond, 0), c1 = nir_scalar_chase_alu_src(cond, 1);
   unsigned field = ~0u;
   nir_intrinsic_instr *load = NULL;
   if (g2_texsz_is_zero(c1))
      load = g2_texsz_desc_load(c0, &field);
   else if (g2_texsz_is_zero(c0))
      load = g2_texsz_desc_load(c1, &field);
   return field == 0 ? load : NULL;
}

/* u2u32(field) + 1 of the same descriptor load, field 2 (width - 1) or 3 (height - 1) */
static bool
g2_texsz_value(nir_scalar value, const nir_intrinsic_instr *null_load, unsigned *field)
{
   value = nir_scalar_chase_movs(value);
   if (!nir_scalar_is_alu(value) || nir_scalar_alu_op(value) != nir_op_iadd)
      return false;

   for (unsigned i = 0; i < 2; i++) {
      nir_scalar one = nir_scalar_chase_movs(nir_scalar_chase_alu_src(value, i));
      nir_scalar ext = nir_scalar_chase_movs(nir_scalar_chase_alu_src(value, 1 - i));
      if (!nir_scalar_is_const(one) || nir_scalar_as_uint(one) != 1 ||
          !nir_scalar_is_alu(ext) || nir_scalar_alu_op(ext) != nir_op_u2u32)
         continue;

      if (g2_texsz_desc_load(nir_scalar_chase_alu_src(ext, 0), field) == null_load &&
          (*field == 2 || *field == 3))
         return true;
   }
   return false;
}

/* null ? 0 : field + 1 as a bcsel, or as the phi after "if (!null) { field + 1 }" */
static nir_intrinsic_instr *
g2_texsz_match_u32(nir_instr *instr, unsigned *field)
{
   bool ne;
   nir_intrinsic_instr *load;

   if (instr->type == nir_instr_type_alu) {
      nir_alu_instr *alu = nir_instr_as_alu(instr);
      if (alu->op != nir_op_bcsel)
         return NULL;
      nir_scalar s = nir_get_scalar(&alu->def, 0);
      load = g2_texsz_null_load(nir_scalar_chase_alu_src(s, 0), &ne);
      if (!load)
         return NULL;
      nir_scalar zero = nir_scalar_chase_alu_src(s, ne ? 2 : 1);
      nir_scalar value = nir_scalar_chase_alu_src(s, ne ? 1 : 2);
      return g2_texsz_is_zero(zero) && g2_texsz_value(value, load, field) ? load : NULL;
   }

   if (instr->type != nir_instr_type_phi)
      return NULL;
   nir_phi_instr *phi = nir_instr_as_phi(instr);
   nir_cf_node *prev = nir_cf_node_prev(&instr->block->cf_node);
   if (!prev || prev->type != nir_cf_node_if || exec_list_length(&phi->srcs) != 2)
      return NULL;
   nir_if *nif = nir_cf_node_as_if(prev);
   load = g2_texsz_null_load(nir_get_scalar(nif->condition.ssa, 0), &ne);
   if (!load)
      return NULL;

   /* ne: the then side has the value; otherwise the else side */
   nir_block *value_pred = ne ? nir_if_last_then_block(nif) : nir_if_last_else_block(nif);
   nir_block *zero_pred = ne ? nir_if_last_else_block(nif) : nir_if_last_then_block(nif);
   bool have_value = false, have_zero = false;
   nir_foreach_phi_src(src, phi) {
      nir_scalar v = nir_get_scalar(src->src.ssa, 0);
      if (src->pred == value_pred)
         have_value = g2_texsz_value(v, load, field);
      else if (src->pred == zero_pred)
         have_zero = g2_texsz_is_zero(v);
   }
   return have_value && have_zero ? load : NULL;
}

static bool
g2_texsz_covered(const struct g2_texsz_match *m, nir_src *use)
{
   if (nir_src_is_if(use))
      return false;
   nir_instr *user = nir_src_use_instr(use);
   return user->type == nir_instr_type_alu && m[nir_instr_as_alu(user)->def.index].ok;
}

unsigned
pan_nir_g2_tex_size(nir_shader *nir, unsigned mode, unsigned base_word, unsigned max_words,
                    bool (*accept)(void *data, unsigned table, unsigned offset), void *data,
                    struct pan_g2_texsz *out)
{
   memset(out, 0, sizeof(*out));
   if (!mode)
      return 0;

   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_index_ssa_defs(impl);
   struct g2_texsz_match *m = calloc(impl->ssa_alloc, sizeof(*m));
   if (!m)
      return 0;

   /* Definitions come before uses (the phis here only join the two sides of the null test),
    * so one pass in order sees the operands first. */
   nir_foreach_block(block, impl) {
      nir_foreach_instr(instr, block) {
         if (instr->type != nir_instr_type_alu && instr->type != nir_instr_type_phi)
            continue;
         nir_def *def = nir_instr_def(instr);
         if (def->num_components != 1 || def->bit_size != 32)
            continue;

         struct g2_texsz_match *d = &m[def->index];
         unsigned field;
         nir_intrinsic_instr *load = g2_texsz_match_u32(instr, &field);
         if (load) {
            *d = (struct g2_texsz_match){load, field, PAN_G2_TEXSZ_U32, true};
         } else if (instr->type == nir_instr_type_alu &&
                    nir_instr_as_alu(instr)->op == nir_op_u2f32) {
            nir_scalar src = nir_scalar_chase_movs(nir_scalar_chase_alu_src(
               nir_get_scalar(def, 0), 0));
            const struct g2_texsz_match *s = &m[src.def->index];
            if (s->ok && s->kind == PAN_G2_TEXSZ_U32)
               *d = (struct g2_texsz_match){s->load, s->field, PAN_G2_TEXSZ_F32, true};
         }

         if (d->ok && accept &&
             !accept(data, nir_src_as_uint(d->load->src[0]) & 0xff,
                     nir_src_as_uint(d->load->src[1])))
            d->ok = false;
      }
   }

   nir_builder b = nir_builder_create(impl);
   unsigned nwords = 0;
   bool progress = false;

   nir_foreach_block(block, impl) {
      nir_foreach_instr_safe(instr, block) {
         if (instr->type != nir_instr_type_alu && instr->type != nir_instr_type_phi)
            continue;
         nir_def *def = nir_instr_def(instr);
         const struct g2_texsz_match *d = &m[def->index];
         if (def->num_components != 1 || def->bit_size != 32 || !d->ok)
            continue;

         bool needed = false;
         nir_foreach_use_including_if(use, def)
            needed |= !g2_texsz_covered(m, use);
         if (!needed)
            continue;

         const uint8_t table = nir_src_as_uint(d->load->src[0]) & 0xff;
         const uint32_t offset = nir_src_as_uint(d->load->src[1]);
         unsigned w;
         for (w = 0; w < out->count; w++) {
            const struct pan_g2_texsz_word *x = &out->w[w];
            if (x->table == table && x->offset == offset && x->field == d->field &&
                x->kind == d->kind)
               break;
         }
         if (w == out->count) {
            if (out->count == PAN_G2_TEXSZ_MAX || nwords >= max_words ||
                base_word + nwords > UINT8_MAX)
               continue;
            out->w[out->count++] = (struct pan_g2_texsz_word){
               .word = base_word + nwords++, .table = table, .field = d->field,
               .kind = d->kind, .offset = offset};
         }

         b.cursor = instr->type == nir_instr_type_phi ? nir_after_phis(block)
                                                      : nir_before_instr(instr);
         nir_def *repl = nir_load_push_constant(&b, 1, 32,
                                                nir_imm_int(&b, out->w[w].word * 4),
                                                .base = 0, .range = 0);
         nir_foreach_use_including_if_safe(use, def) {
            if (!g2_texsz_covered(m, use))
               nir_src_rewrite(use, repl);
         }
         progress = true;
      }
   }

   free(m);
   if (progress) {
      nir_progress(true, impl, nir_metadata_control_flow);
      NIR_PASS(_, nir, nir_opt_dce);
   }
   return nwords;
}

/* PANVK_G2_ZS_GUARD: a "discard guard" is a 32-bit FAU word and a mask such that no
 * discard (demote, terminate, conditional or not) can execute when (word & mask) == 0:
 * every discard sits under a branch, or has a condition, that requires a flag test
 * (word & m) != 0 with m in mask. Xenia's alpha test epilogue looks like that (xeFlags
 * bit 0). The driver can then use the early-ZS state of a shader without discard for the
 * draws where the flag is clear. */
#define G2_GUARD_MAX_TERMS 8

struct g2_guard_terms {
   unsigned count;
   uint8_t word[G2_GUARD_MAX_TERMS];
   uint32_t mask[G2_GUARD_MAX_TERMS];
};

static bool
g2_guard_fau_word(nir_scalar s, unsigned *word)
{
   s = nir_scalar_chase_movs(s);
   if (!nir_scalar_is_intrinsic(s) ||
       nir_scalar_intrinsic_op(s) != nir_intrinsic_load_push_constant ||
       s.def->bit_size != 32)
      return false;
   nir_intrinsic_instr *load = nir_def_as_intrinsic(s.def);
   if (!nir_src_is_const(load->src[0]))
      return false;
   /* component c of a vector load is the word c after the first one */
   const unsigned off = nir_intrinsic_base(load) + nir_src_as_uint(load->src[0]) + 4 * s.comp;
   if (off % 4 || off / 4 > UINT8_MAX)
      return false;
   *word = off / 4;
   return true;
}

/* x is (word & mask), ((word >> k) & m), or a bitfield extract of word */
static bool
g2_guard_flag(nir_scalar x, unsigned *word, uint32_t *mask)
{
   x = nir_scalar_chase_movs(x);
   if (!nir_scalar_is_alu(x) || x.def->bit_size != 32)
      return false;

   const nir_op op = nir_scalar_alu_op(x);
   if (op == nir_op_ubitfield_extract || op == nir_op_ibitfield_extract) {
      nir_scalar off = nir_scalar_chase_movs(nir_scalar_chase_alu_src(x, 1));
      nir_scalar bits = nir_scalar_chase_movs(nir_scalar_chase_alu_src(x, 2));
      if (!nir_scalar_is_const(off) || !nir_scalar_is_const(bits))
         return false;
      const unsigned o = nir_scalar_as_uint(off) & 31, n = nir_scalar_as_uint(bits);
      if (!n || !g2_guard_fau_word(nir_scalar_chase_alu_src(x, 0), word))
         return false;
      *mask = (n >= 32 ? ~0u : BITFIELD_MASK(n)) << o;
      return *mask != 0;
   }
   if (op != nir_op_iand)
      return false;

   for (unsigned i = 0; i < 2; i++) {
      nir_scalar c = nir_scalar_chase_movs(nir_scalar_chase_alu_src(x, i));
      nir_scalar v = nir_scalar_chase_movs(nir_scalar_chase_alu_src(x, 1 - i));
      if (!nir_scalar_is_const(c))
         continue;
      const uint32_t m = nir_scalar_as_uint(c);
      if (g2_guard_fau_word(v, word)) {
         *mask = m;
         return m != 0;
      }
      if (nir_scalar_is_alu(v) && nir_scalar_alu_op(v) == nir_op_ushr) {
         nir_scalar k = nir_scalar_chase_movs(nir_scalar_chase_alu_src(v, 1));
         if (nir_scalar_is_const(k) && g2_guard_fau_word(nir_scalar_chase_alu_src(v, 0), word)) {
            *mask = m << (nir_scalar_as_uint(k) & 31);
            return *mask != 0;
         }
      }
   }
   return false;
}

/* Terms (word & mask) != 0 that hold whenever s == want. */
static void
g2_guard_collect(nir_scalar s, bool want, struct g2_guard_terms *t, unsigned depth)
{
   s = nir_scalar_chase_movs(s);
   if (depth > 8)
      return;

   /* A boolean phi right after an if (if (c) x = ...; else x = false;): x == want is only
    * possible through the side whose value is not the constant !want, so c is known there. */
   if (nir_def_instr_type(s.def) == nir_instr_type_phi && s.def->bit_size == 1) {
      nir_phi_instr *phi = nir_def_as_phi(s.def);
      nir_cf_node *prev = nir_cf_node_prev(&phi->instr.block->cf_node);
      if (!prev || prev->type != nir_cf_node_if)
         return;
      nir_if *nif = nir_cf_node_as_if(prev);
      int live = -1; /* 0: then side, 1: else side */
      nir_foreach_phi_src(src, phi) {
         nir_scalar v = nir_scalar_chase_movs(nir_get_scalar(src->src.ssa, 0));
         if (nir_scalar_is_const(v) && (nir_scalar_as_uint(v) != 0) != want)
            continue;
         const int side = src->pred == nir_if_last_then_block(nif)   ? 0
                          : src->pred == nir_if_last_else_block(nif) ? 1
                                                                     : 2;
         if (side == 2 || (live >= 0 && live != side))
            return;
         live = side;
      }
      if (live >= 0)
         g2_guard_collect(nir_get_scalar(nif->condition.ssa, 0), live == 0, t, depth + 1);
      return;
   }
   if (!nir_scalar_is_alu(s))
      return;

   const nir_op op = nir_scalar_alu_op(s);
   if (op == nir_op_inot) {
      g2_guard_collect(nir_scalar_chase_alu_src(s, 0), !want, t, depth + 1);
      return;
   }
   /* a && b true: both true; a || b false: both false */
   if ((op == nir_op_iand && want) || (op == nir_op_ior && !want)) {
      if (s.def->bit_size != 1)
         return;
      g2_guard_collect(nir_scalar_chase_alu_src(s, 0), want, t, depth + 1);
      g2_guard_collect(nir_scalar_chase_alu_src(s, 1), want, t, depth + 1);
      return;
   }
   if (!((op == nir_op_ine && want) || (op == nir_op_ieq && !want)))
      return;

   for (unsigned i = 0; i < 2; i++) {
      nir_scalar z = nir_scalar_chase_movs(nir_scalar_chase_alu_src(s, i));
      unsigned word;
      uint32_t mask;
      if (nir_scalar_is_const(z) && nir_scalar_as_uint(z) == 0 &&
          g2_guard_flag(nir_scalar_chase_alu_src(s, 1 - i), &word, &mask) &&
          t->count < G2_GUARD_MAX_TERMS) {
         t->word[t->count] = word;
         t->mask[t->count++] = mask;
         return;
      }
   }
}

static bool
g2_cf_in_list(const nir_cf_node *node, const struct exec_list *list)
{
   foreach_list_typed(nir_cf_node, n, node, list) {
      if (n == node)
         return true;
   }
   return false;
}

bool
pan_nir_g2_discard_guard(nir_shader *nir, struct pan_g2_discard_guard *g)
{
   memset(g, 0, sizeof(*g));
   if (nir->info.stage != MESA_SHADER_FRAGMENT ||
       (nir->info.outputs_written & BITFIELD64_BIT(FRAG_RESULT_SAMPLE_MASK)))
      return false;

   /* Per candidate word: mask so far and how many discards it guards. */
   uint32_t mask[256] = {0};
   uint16_t hits[256] = {0};
   unsigned discards = 0;
   bool bad = false;

   nir_foreach_function_impl(impl, nir) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
            const char *name = nir_intrinsic_infos[intr->intrinsic].name;
            const bool cond = intr->intrinsic == nir_intrinsic_demote_if ||
                              intr->intrinsic == nir_intrinsic_terminate_if;
            if (!cond && intr->intrinsic != nir_intrinsic_demote &&
                intr->intrinsic != nir_intrinsic_terminate) {
               /* Some other way to kill or mask samples: give up. */
               if (strstr(name, "discard") || strstr(name, "demote") ||
                   strstr(name, "terminate"))
                  bad = true;
               continue;
            }
            /* Only the entry point is executed; anything in another function is unknown. */
            if (!impl->function->is_entrypoint) {
               bad = true;
               continue;
            }

            discards++;
            struct g2_guard_terms t = {0};
            if (cond)
               g2_guard_collect(nir_get_scalar(intr->src[0].ssa, 0), true, &t, 0);
            for (nir_cf_node *n = &block->cf_node; n->parent; n = n->parent) {
               if (n->parent->type != nir_cf_node_if)
                  continue;
               nir_if *nif = nir_cf_node_as_if(n->parent);
               g2_guard_collect(nir_get_scalar(nif->condition.ssa, 0),
                                g2_cf_in_list(n, &nif->then_list), &t, 0);
            }

            /* One term per word and discard. */
            for (unsigned i = 0; i < t.count; i++) {
               bool seen = false;
               for (unsigned j = 0; j < i; j++)
                  seen |= t.word[j] == t.word[i];
               if (seen)
                  continue;
               mask[t.word[i]] |= t.mask[i];
               hits[t.word[i]]++;
            }
         }
      }
   }

   g->discards = MIN2(discards, UINT16_MAX);
   if (bad || !discards)
      return false;
   for (unsigned w = 0; w < 256; w++) {
      if (hits[w] == discards) {
         g->valid = true;
         g->word = w;
         g->mask = mask[w];
         return true;
      }
   }
   return false;
}
