#include "panvk_vX_shader.c"

enum test_case {
   PRIVATE_ROWS, NEIGHBOR, SECOND_ARRAY, WRONG_SIZE, EXPLICIT_LAYOUT,
   ALIASED, VARIABLE_SIZE, WHOLE_ROW, ZERO_INIT_3D, ROW_STRIDE, OUTER_STRIDE,
   CASE_COUNT
};

static void
check_rows(enum test_case test)
{
   static const nir_shader_compiler_options options = {0};
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, &options, "wls");
   nir_shader *s = b.shader;
   s->info.workgroup_size[0] = 8;
   s->info.workgroup_size[1] = test == ZERO_INIT_3D ? 4 : 8;
   s->info.workgroup_size[2] = test == ZERO_INIT_3D ? 2 : 1;
   s->info.zero_initialize_shared_memory = test == ZERO_INIT_3D;
   const struct glsl_type *type = glsl_array_type(
      glsl_array_type(glsl_uint_type(), 9, test == ROW_STRIDE ? 8 : 0),
      test == WRONG_SIZE ? 65 : 64, test == OUTER_STRIDE ? 48 : 0);
   nir_variable *v = nir_variable_create(s, nir_var_mem_shared, type, "arr");
   nir_def *id = nir_load_local_invocation_index(&b);
   nir_deref_instr *row = nir_build_deref_array(&b, nir_build_deref_var(&b, v), id);

   /* A shared prefix must survive rebuilding the separate leaf derefs. */
   nir_store_deref(&b, nir_build_deref_array_imm(&b, row, 0), id, 1);
   nir_store_deref(&b, nir_build_deref_array_imm(&b, row, 1), id, 1);
   if (test == NEIGHBOR)
      row = nir_build_deref_array(&b, nir_build_deref_var(&b, v),
                                  nir_ixor(&b, id, nir_imm_int(&b, 1)));
   if (test == WHOLE_ROW)
      nir_copy_deref(&b, row, row);
   nir_def *val = nir_load_deref(&b, nir_build_deref_array(&b, row, nir_iand_imm(&b, id, 7)));
   if (test == SECOND_ARRAY)
      nir_variable_create(s, nir_var_mem_shared, type, "extra");
   nir_validate_shader(s, "before WLS transpose");
   s->info.shared_memory_explicit_layout = test == EXPLICIT_LAYOUT;
   s->info.workgroup_size_variable = test == VARIABLE_SIZE;
   v->data.aliased_shared_memory = test == ALIASED;

   bool changed = g2_transpose_wls(s);
   if (changed != (test == PRIVATE_ROWS || test == ZERO_INIT_3D))
      abort();
   if (changed) {
      nir_validate_shader(s, "after WLS transpose");
      nir_validate_ssa_dominance(s, "after WLS transpose");
      if (glsl_get_length(v->type) != 9 ||
          nir_src_as_deref(nir_def_as_intrinsic(val)->src[0])->arr.index.ssa != id)
         abort();
      nir_lower_vars_to_explicit_types(s, nir_var_mem_shared, shared_type_info);
      nir_lower_explicit_io(s, nir_var_mem_shared, nir_address_format_32bit_offset);
      if (test == ZERO_INIT_3D) {
         if (!s->info.zero_initialize_shared_memory ||
             !nir_zero_initialize_shared_memory(s, s->info.shared_size, 16))
            abort();
         nir_lower_compute_system_values(s, NULL);
      }
      nir_validate_shader(s, "lowered WLS");
      if (s->info.shared_size != 64 * 9 * 4)
         abort();
   } else if (v->type != type) {
      abort();
   }
   ralloc_free(s);
}

int
main(void)
{
   glsl_type_singleton_init_or_ref();
   for (unsigned i = 0; i < CASE_COUNT; i++)
      check_rows(i);
   glsl_type_singleton_decref();
   printf("WLS transpose: %u cases passed\n", CASE_COUNT);
   return 0;
}
