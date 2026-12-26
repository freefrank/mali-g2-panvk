/* Check the post-lowering image store pass, including opposite store orders. */
#include "bifrost_nir.c"

static const nir_shader_compiler_options options = {0};

enum store_case {
   FOUR, RIGHT_NESTED, BOTH_NESTED, KEEP_COORD, SIXTEEN,
   TOO_FEW, SEVENTEEN, TOO_MANY, FLAT, EXTRA_LEA, EXTRA_PACK, EXTRA_MOV, DYNAMIC_HANDLE,
   CASE_COUNT,
};

static void
validate(nir_shader *s, const char *when)
{
   nir_validate_shader(s, when);
   nir_validate_ssa_dominance(s, when);
}

static void
check_case(enum store_case test)
{
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, &options, "store LEA");
   nir_shader *s = b.shader;
   s->info.shared_size = 64;
   unsigned n = 4;
   switch (test) {
   case TOO_FEW: n = 3; break;
   case BOTH_NESTED: n = 5; break;
   case SIXTEEN: n = 16; break;
   case SEVENTEEN: n = 17; break;
   case TOO_MANY: n = 20; break;
   default: break;
   }
   bool sink = test <= SIXTEEN;
   nir_def *lea[20], *addr[20], *handle[20];
   nir_intrinsic_instr *stores[2][20];
   nir_def *id = nir_load_local_invocation_index(&b);
   nir_def *lo = nir_u2u16(&b, id);
   nir_def *hi = nir_imm_intN_t(&b, 13, 16);
   nir_def *xy = nir_pack_32_2x16_split(&b, lo, hi);
   nir_def *coord = nir_vec2(&b, xy, nir_iadd_imm(&b, id, 37));
   nir_block *parent = nir_def_block(coord);
   for (unsigned i = 0; i < n; i++) {
      handle[i] = (test == DYNAMIC_HANDLE && i == 0) ? id : nir_imm_int(&b, i + 8);
      lea[i] = nir_lea_tex_pan(&b, coord, handle[i], .src_type = 32);
      /* After copy propagation the pack reads xy of the vec3 directly. */
      addr[i] = nir_pack_64_2x32(&b, lea[i]);
   }
   nir_intrinsic_instr *external = NULL;
   if (test == KEEP_COORD)
      external = nir_store_shared(&b, coord, nir_imm_int(&b, 0), .align_mul = 4);
   if (test == EXTRA_LEA)
      nir_store_shared(&b, lea[0], nir_imm_int(&b, 0), .align_mul = 4);
   if (test == EXTRA_PACK)
      nir_store_shared(&b, addr[0], nir_imm_int(&b, 0), .align_mul = 8);

   nir_if *branch = nir_push_if(&b, nir_ine_imm(&b, id, 0));
   for (unsigned side = 0; side < 2; side++) {
      if (side)
         nir_push_else(&b, branch);
      bool nested = side ? test == RIGHT_NESTED || test == BOTH_NESTED :
                           test != FLAT && test != RIGHT_NESTED;
      if (nested) {
         nir_if *inner = nir_push_if(&b, nir_ilt_imm(&b, id, 8));
         nir_store_shared(&b, id, nir_imm_int(&b, 32), .align_mul = 4);
         nir_pop_if(&b, inner);
      }
      for (unsigned j = 0; j < n; j++) {
         unsigned i = side ? n - 1 - j : j;
         nir_def *fmt = nir_channel(&b, lea[i], 2);
         if (test == EXTRA_MOV && side && i == 0)
            nir_store_shared(&b, fmt, nir_imm_int(&b, 16), .align_mul = 4);
         nir_def *value = nir_imm_int(&b, 100 * side + i);
         stores[side][j] = nir_store_global_cvt_pan(&b, value, addr[i], fmt, .src_type = 32);
      }
   }
   nir_pop_if(&b, branch);
   validate(s, "before sinking LEA");
   bool changed = g2_sink_store_lea(s);
   validate(s, "after sinking LEA");
   if (changed != sink) {
      fprintf(stderr, "unexpected progress in store LEA case %u\n", test);
      abort();
   }
   if (changed)
      NIR_PASS(_, s, nir_opt_dce);
   validate(s, "after LEA cleanup");
   if (external)
      assert(external->instr.block == parent && external->src[0].ssa == coord &&
             nir_def_block(coord) == parent);

   unsigned count = 0;
   nir_foreach_block(block, b.impl) {
      nir_foreach_instr(instr, block) {
         if (instr->type == nir_instr_type_intrinsic &&
             nir_instr_as_intrinsic(instr)->intrinsic == nir_intrinsic_lea_tex_pan) {
            assert((block == parent) == !sink);
            count++;
         }
      }
   }
   assert(count == (sink ? 2 * n : n));

   nir_block *arms[] = {nir_if_last_then_block(branch), nir_if_last_else_block(branch)};
   for (unsigned side = 0; side < 2; side++) {
      unsigned j = 0;
      nir_def *shared_coord = NULL;
      nir_foreach_instr(instr, arms[side]) {
         if (instr->type != nir_instr_type_intrinsic)
            continue;
         nir_intrinsic_instr *store = nir_instr_as_intrinsic(instr);
         if (store->intrinsic != nir_intrinsic_store_global_cvt_pan)
            continue;
         assert(j < n && store == stores[side][j]);
         unsigned i = side ? n - 1 - j : j;
         assert(nir_src_as_uint(store->src[0]) == 100 * side + i);
         nir_alu_instr *pack = nir_src_as_alu(store->src[1]);
         nir_alu_instr *mov = nir_src_as_alu(store->src[2]);
         assert(pack && pack->op == nir_op_pack_64_2x32 &&
                pack->src[0].swizzle[0] == 0 && pack->src[0].swizzle[1] == 1);
         assert(mov && mov->op == nir_op_mov && mov->src[0].swizzle[0] == 2);
         nir_intrinsic_instr *tex = nir_src_as_intrinsic(pack->src[0].src);
         assert(tex && tex->intrinsic == nir_intrinsic_lea_tex_pan &&
                tex->src[1].ssa == handle[i] && mov->src[0].src.ssa == &tex->def);
         nir_block *origin = sink ? arms[side] : parent;
         assert(tex->instr.block == origin && pack->instr.block == origin &&
                mov->instr.block == arms[side]);
         nir_alu_instr *vec = nir_src_as_alu(tex->src[0]);
         assert(vec && vec->op == nir_op_vec2 && vec->instr.block == origin);
         assert(!j || shared_coord == &vec->def);
         shared_coord = &vec->def;
         nir_alu_instr *packed = nir_src_as_alu(vec->src[0].src);
         nir_alu_instr *add = nir_src_as_alu(vec->src[1].src);
         assert(packed && packed->instr.block == origin && packed->op == nir_op_pack_32_2x16_split &&
                packed->src[0].src.ssa == lo && packed->src[1].src.ssa == hi);
         assert(add && add->instr.block == origin && add->op == nir_op_iadd && add->src[0].src.ssa == id &&
                nir_src_as_uint(add->src[1].src) == 37);
         j++;
      }
      assert(j == n);
   }
   changed = g2_sink_store_lea(s);
   assert(!changed);
   validate(s, "after second LEA pass");
   ralloc_free(s);
}

int
main(void)
{
   glsl_type_singleton_init_or_ref();
   for (unsigned i = 0; i < CASE_COUNT; i++)
      check_case(i);
   glsl_type_singleton_decref();
   printf("Store LEA: %u cases passed\n", CASE_COUNT);
   return 0;
}
