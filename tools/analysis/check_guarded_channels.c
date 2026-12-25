#include "bifrost_nir.c"

static const nir_shader_compiler_options options = {0};

enum sample_case {
   REUSE, EQUAL_INPUTS, DIFFERENT_DEFAULT, DIFFERENT_COORD, DIFFERENT_CONDITION, DIFFERENT_HANDLE,
   DYNAMIC_HANDLE, NONUNIFORM, STORE, BARRIER, LOOP, DEPENDENT_DEFAULT, LOCAL_DEFAULT,
   SAMPLE_COUNT
};

static nir_def *
sample(nir_builder *b, nir_def *handle, nir_def *coord, bool nonuniform)
{
   nir_tex_instr *tex = nir_tex_instr_create(b->shader, 2);
   tex->op = nir_texop_txl;
   tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
   tex->dest_type = nir_type_float32;
   tex->coord_components = 2;
   tex->texture_non_uniform = nonuniform;
   tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_texture_handle, handle);
   tex->src[1] = nir_tex_src_for_ssa(nir_tex_src_backend1, coord);
   nir_def_init(&tex->instr, &tex->def, 4, 32);
   nir_builder_instr_insert(b, &tex->instr);
   return &tex->def;
}

static void
validate(nir_shader *s, const char *when)
{
   nir_validate_shader(s, when);
   nir_validate_ssa_dominance(s, when);
}

static void
check_case(enum sample_case test)
{
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, &options, "guarded channels");
   nir_shader *s = b.shader;
   s->info.shared_size = 4;
   nir_def *id = nir_load_local_invocation_index(&b);
   nir_def *cond = nir_ine_imm(&b, id, 0);
   nir_def *zero = nir_imm_float(&b, 0);
   nir_def *fallback = test == DIFFERENT_DEFAULT ? nir_imm_float(&b, 1) : zero;
   nir_def *handle = test == DYNAMIC_HANDLE ? nir_vec2(&b, id, id) : nir_imm_ivec2(&b, 7, 0);
   nir_def *coord = nir_imm_vec2(&b, 0.25, 0.5);

   nir_if *first = nir_push_if(&b, cond);
   nir_def *original = sample(&b, handle, coord, test == NONUNIFORM);
   nir_def *x = nir_channel(&b, original, 0);
   nir_pop_if(&b, first);
   nir_def *a = nir_if_phi(&b, x, zero);

   if (test == EQUAL_INPUTS) {
      coord = nir_imm_vec2(&b, 0.25, 0.5);
      handle = nir_imm_ivec2(&b, 7, 0);
   }
   if (test == DIFFERENT_COORD)
      coord = nir_imm_vec2(&b, 0.75, 0.5);
   if (test == DIFFERENT_CONDITION)
      cond = nir_inot(&b, cond);
   if (test == DIFFERENT_HANDLE)
      handle = nir_imm_ivec2(&b, 8, 0);
   if (test == STORE)
      nir_store_shared(&b, a, nir_imm_int(&b, 0), .align_mul = 4);
   if (test == BARRIER)
      nir_barrier(&b, .execution_scope = SCOPE_WORKGROUP, .memory_scope = SCOPE_WORKGROUP,
                  .memory_semantics = NIR_MEMORY_ACQ_REL, .memory_modes = nir_var_mem_shared);
   if (test == LOOP) {
      nir_loop *loop = nir_push_loop(&b);
      nir_jump(&b, nir_jump_break);
      nir_pop_loop(&b, loop);
   }
   if (test == DEPENDENT_DEFAULT)
      fallback = nir_fadd(&b, a, nir_imm_float(&b, 1));

   nir_if *second = nir_push_if(&b, cond);
   nir_def *z = nir_channel(&b, sample(&b, handle, coord, test == NONUNIFORM), 2);
   if (test == LOCAL_DEFAULT) {
      nir_push_else(&b, second);
      fallback = nir_imm_float(&b, 2);
   }
   nir_pop_if(&b, second);
   nir_def *c = nir_if_phi(&b, z, fallback);
   nir_def *sum = nir_fadd(&b, a, c);
   nir_store_shared(&b, sum, nir_imm_int(&b, 0), .align_mul = 4);

   bool reuse = test == REUSE || test == EQUAL_INPUTS || test == DIFFERENT_DEFAULT;
   validate(s, "before sample reuse");
   bool changed = g2_reuse_guarded_tex(s);
   validate(s, "after sample reuse");
   nir_alu_instr *add = nir_def_as_alu(sum);
   nir_def *result = add->src[1].src.ssa;
   if (changed != reuse || add->src[0].src.ssa != a || (result != c) != reuse) {
      fprintf(stderr, "Unexpected sample reuse in case %u\n", test);
      abort();
   }
   nir_phi_instr *first_phi = nir_def_as_phi(a);
   nir_src old = nir_phi_get_src_from_block(first_phi, nir_if_first_then_block(first))->src;
   if (old.ssa != x || nir_src_as_alu(old)->src[0].swizzle[0] != 0)
      abort();
   if (reuse) {
      nir_phi_instr *phi = nir_def_as_phi(result);
      nir_src yes = nir_phi_get_src_from_block(phi, nir_if_first_then_block(first))->src;
      nir_src no = nir_phi_get_src_from_block(phi, nir_if_first_else_block(first))->src;
      nir_alu_instr *mov = nir_src_as_alu(yes);
      if (mov->op != nir_op_mov || mov->src[0].src.ssa != original ||
          mov->src[0].swizzle[0] != 2 || no.ssa != fallback)
         abort();
   }

   NIR_PASS(_, s, nir_opt_dce);
   NIR_PASS(_, s, nir_opt_dead_cf);
   validate(s, "after sample cleanup");
   unsigned samples = 0;
   nir_foreach_block(block, nir_shader_get_entrypoint(s)) {
      nir_foreach_instr(instr, block)
         samples += instr->type == nir_instr_type_tex;
   }
   if (samples != (reuse ? 1 : 2))
      abort();
   ralloc_free(s);
}

int
main(void)
{
   glsl_type_singleton_init_or_ref();
   for (unsigned i = 0; i < SAMPLE_COUNT; i++)
      check_case(i);
   glsl_type_singleton_decref();
   printf("Guarded channels: %u cases passed\n", SAMPLE_COUNT);
   return 0;
}
