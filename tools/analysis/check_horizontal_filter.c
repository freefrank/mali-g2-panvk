#include "panvk_vX_shader.c"

enum filter_shape {
   HORIZONTAL, VERTICAL, TRANSPOSED, DYNAMIC_HANDLE, ARRAY_IMAGE,
   IMAGE_3D, FILTERED_SAMPLE, MISSING_HANDLE, MISSING_COORD, SCALAR_COORD,
   DATA_COORD, X_PLUS_Y, Y_PLUS_X, SMALL_CONDITIONAL_OFFSET, LARGE_CONDITIONAL_OFFSET,
};

struct filter_case {
   const char *name;
   enum filter_shape shape;
   unsigned taps, rows, images;
   unsigned local_x, local_y, local_z;
   bool internal, variable_size, shared;
   bool expected;
};

#define FILTER(name, shape, taps, rows, images, expected) \
   {name, shape, taps, rows, images, 8, 8, 1, false, false, false, expected}

static const struct filter_case cases[] = {
   FILTER("horizontal 32 taps", HORIZONTAL, 32, 1, 1, true),
   FILTER("minimum 16 taps", HORIZONTAL, 16, 1, 1, true),
   FILTER("15 taps", HORIZONTAL, 15, 1, 1, false),
   FILTER("three rows", HORIZONTAL, 32, 3, 1, true),
   FILTER("four rows", HORIZONTAL, 32, 4, 1, false),
   FILTER("two textures", HORIZONTAL, 32, 1, 2, true),
   FILTER("four textures", HORIZONTAL, 32, 1, 4, true),
   FILTER("five textures", HORIZONTAL, 32, 1, 5, false),
   FILTER("too few taps per row", HORIZONTAL, 16, 3, 2, false),
   FILTER("vertical 32 taps", VERTICAL, 32, 1, 1, false),
   FILTER("transposed coordinates", TRANSPOSED, 32, 1, 1, false),
   FILTER("data-dependent X", DATA_COORD, 32, 1, 1, false),
   FILTER("X plus Y", X_PLUS_Y, 32, 1, 1, false),
   FILTER("Y plus X", Y_PLUS_X, 32, 1, 1, false),
   FILTER("small conditional offset", SMALL_CONDITIONAL_OFFSET, 32, 1, 1, true),
   FILTER("large conditional offset", LARGE_CONDITIONAL_OFFSET, 32, 1, 1, false),
   FILTER("dynamic texture handle", DYNAMIC_HANDLE, 32, 1, 1, false),
   FILTER("array texture", ARRAY_IMAGE, 32, 1, 1, false),
   FILTER("3D texture", IMAGE_3D, 32, 1, 1, false),
   FILTER("filtered sample", FILTERED_SAMPLE, 32, 1, 1, false),
   FILTER("missing texture handle", MISSING_HANDLE, 32, 1, 1, false),
   FILTER("missing backend coordinates", MISSING_COORD, 32, 1, 1, false),
   FILTER("scalar backend coordinates", SCALAR_COORD, 32, 1, 1, false),
   {"4 by 8 workgroup", HORIZONTAL, 32, 1, 1, 4, 8, 1, false, false, false, false},
   {"8 by 4 workgroup", HORIZONTAL, 32, 1, 1, 8, 4, 1, false, false, false, false},
   {"3D workgroup", HORIZONTAL, 32, 1, 1, 8, 8, 2, false, false, false, false},
   {"internal shader", HORIZONTAL, 32, 1, 1, 8, 8, 1, true, false, false, false},
   {"variable workgroup", HORIZONTAL, 32, 1, 1, 8, 8, 1, false, true, false, false},
   {"shared storage", HORIZONTAL, 32, 1, 1, 8, 8, 1, false, false, true, false},
};

static nir_def *
clamp_coord(nir_builder *b, nir_def *coord)
{
   return nir_imin(b, nir_imax(b, coord, nir_imm_int(b, 0)), nir_imm_int(b, 1023));
}

static void
check_filter(const struct filter_case *test)
{
   static const nir_shader_compiler_options options = {0};
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, &options, "%s", test->name);
   nir_shader *s = b.shader;
   s->info.workgroup_size[0] = test->local_x;
   s->info.workgroup_size[1] = test->local_y;
   s->info.workgroup_size[2] = test->local_z;
   s->info.internal = test->internal;
   s->info.workgroup_size_variable = test->variable_size;
   s->info.shared_size = test->shared ? 256 : 0;

   nir_def *id = nir_load_global_invocation_id(&b, 32);
   nir_def *x = nir_channel(&b, id, 0);
   nir_def *y = nir_channel(&b, id, 1);
   nir_def *mixed_y = test->shape == Y_PLUS_X ? nir_iadd(&b, y, x) : NULL;
   nir_def *row[4], *handle[5];
   for (unsigned i = 0; i < test->rows; i++)
      row[i] = clamp_coord(&b, nir_iadd_imm(&b, y, i));
   for (unsigned i = 0; i < test->images; i++)
      handle[i] = nir_imm_ivec2(&b, 0x08000000 + i * 0x10000, 0);

   for (unsigned i = 0; i < test->taps; i++) {
      int offset = (int)i - (int)test->taps / 2;
      nir_def *px = clamp_coord(&b, nir_iadd_imm(&b, x, offset));
      nir_def *py = row[(i / test->images) % test->rows];
      if (test->shape == VERTICAL) {
         px = clamp_coord(&b, x);
         py = clamp_coord(&b, nir_iadd_imm(&b, y, offset));
      } else if (test->shape == TRANSPOSED) {
         px = row[0];
         py = clamp_coord(&b, x);
      } else if (test->shape == DATA_COORD) {
         px = nir_ixor(&b, x, nir_imm_int(&b, 17));
      } else if (test->shape == X_PLUS_Y) {
         px = nir_iadd(&b, x, y);
      } else if (test->shape == Y_PLUS_X) {
         py = mixed_y;
      } else if (test->shape == SMALL_CONDITIONAL_OFFSET ||
                 test->shape == LARGE_CONDITIONAL_OFFSET) {
         nir_def *condition = nir_ine_imm(&b, x, 0);
         nir_def *offset = nir_bcsel(&b, condition,
                                   nir_imm_int(&b, test->shape == SMALL_CONDITIONAL_OFFSET ? -1 : 1),
                                   nir_imm_int(&b, test->shape == SMALL_CONDITIONAL_OFFSET ? -3 : 128));
         px = clamp_coord(&b, nir_iadd(&b, x, offset));
      }

      nir_def *h = handle[i % test->images];
      if (test->shape == DYNAMIC_HANDLE)
         h = nir_vec2(&b, nir_iadd(&b, x, nir_imm_int(&b, 0x08000000)), nir_imm_int(&b, 0));
      nir_def *xy = test->shape == SCALAR_COORD ? px : nir_vec2(&b, px, py);
      nir_tex_instr *tex = nir_tex_instr_create(s, 0);
      tex->op = test->shape == FILTERED_SAMPLE ? nir_texop_txl : nir_texop_txf;
      tex->sampler_dim = test->shape == IMAGE_3D ? GLSL_SAMPLER_DIM_3D : GLSL_SAMPLER_DIM_2D;
      tex->is_array = test->shape == ARRAY_IMAGE;
      tex->dest_type = nir_type_float32;
      tex->coord_components = 2;
      if (test->shape != MISSING_HANDLE)
         nir_tex_instr_add_src(tex, nir_tex_src_texture_handle, h);
      if (test->shape != MISSING_COORD)
         nir_tex_instr_add_src(tex, nir_tex_src_backend1, xy);
      nir_def_init(&tex->instr, &tex->def, 4, 32);
      nir_builder_instr_insert(&b, &tex->instr);
   }

   if (g2_horizontal_filter(s) != test->expected) {
      fprintf(stderr, "horizontal filter classification failed for %s\n", test->name);
      abort();
   }
   ralloc_free(s);
}

int
main(void)
{
   glsl_type_singleton_init_or_ref();
   for (unsigned i = 0; i < ARRAY_SIZE(cases); i++)
      check_filter(&cases[i]);
   glsl_type_singleton_decref();
   printf("Horizontal filter: %zu cases passed\n", ARRAY_SIZE(cases));
   return 0;
}
