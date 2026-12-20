#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "compiler/air/nir_air.h"
#include "compiler/glsl_types.h"
#include "compiler/nir/nir.h"
#include "compiler/nir/nir_builder.h"
#include "panfrost/compiler/pan_compiler.h"
#include "panfrost/compiler/bifrost/bifrost_compile.h"
#include "panfrost/model/pan_model.h"
#include "util/hash_table.h"
#include "util/ralloc.h"
#include "util/u_dynarray.h"

enum { TABLE_UBO = 0, TABLE_IMAGE = 1, TABLE_TEXTURE = 2, TABLE_SAMPLER = 3, TABLE_ATTRIBUTE = 4, TABLE_SSBO = 6 };
static inline uint32_t res_handle(uint32_t t, uint32_t i) { return (t << 24) | i; }

static bool lower_tex_res(nir_builder *b, nir_tex_instr *tex) {
   b->cursor = nir_before_instr(&tex->instr);
   nir_def *to = nir_steal_tex_src(tex, nir_tex_src_texture_offset);
   nir_def *so = nir_steal_tex_src(tex, nir_tex_src_sampler_offset);
   if (to) nir_tex_instr_add_src(tex, nir_tex_src_texture_offset, nir_ior_imm(b, to, res_handle(TABLE_TEXTURE, 0)));
   else tex->texture_index = res_handle(TABLE_TEXTURE, tex->texture_index);
   if (!nir_tex_instr_need_sampler(tex)) tex->sampler_index = res_handle(TABLE_SAMPLER, 0);
   else if (so) nir_tex_instr_add_src(tex, nir_tex_src_sampler_offset, nir_ior_imm(b, so, res_handle(TABLE_SAMPLER, 0)));
   else tex->sampler_index = res_handle(TABLE_SAMPLER, tex->sampler_index);
   return true;
}
static bool lower_res_instr(nir_builder *b, nir_instr *instr, void *data) {
   const struct pan_compile_inputs *inputs = data;
   if (instr->type == nir_instr_type_tex) return lower_tex_res(b, nir_instr_as_tex(instr));
   if (instr->type != nir_instr_type_intrinsic) return false;
   nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
   b->cursor = nir_before_instr(instr);
   switch (in->intrinsic) {
   case nir_intrinsic_image_load: case nir_intrinsic_image_store: case nir_intrinsic_image_texel_address:
      nir_src_rewrite(&in->src[0], nir_ior_imm(b, in->src[0].ssa, res_handle(TABLE_IMAGE, 0))); return true;
   case nir_intrinsic_load_input:
      if (b->shader->info.stage == MESA_SHADER_VERTEX || (b->shader->info.stage == MESA_SHADER_FRAGMENT && inputs->no_idvs)) {
         nir_intrinsic_set_base(in, res_handle(TABLE_ATTRIBUTE, nir_intrinsic_base(in))); return true;
      } return false;
   case nir_intrinsic_load_ubo:
      nir_src_rewrite(&in->src[0], nir_ior_imm(b, in->src[0].ssa, res_handle(TABLE_UBO, 0))); return true;
   case nir_intrinsic_load_ssbo: case nir_intrinsic_load_ssbo_address:
      nir_src_rewrite(&in->src[0], nir_ior_imm(b, in->src[0].ssa, res_handle(TABLE_SSBO, 0))); return true;
   default: return false;
   }
}
static bool lower_sysval_dummy(nir_builder *b, nir_instr *instr, void *data) {
   (void)data;
   if (instr->type != nir_instr_type_intrinsic) return false;
   nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
   switch (in->intrinsic) {
   case nir_intrinsic_load_viewport_scale: case nir_intrinsic_load_viewport_offset:
   case nir_intrinsic_load_rt_conversion_pan: case nir_intrinsic_load_multisampled_pan:
   case nir_intrinsic_load_sample_positions_pan: case nir_intrinsic_load_num_vertices:
   case nir_intrinsic_load_raw_vertex_offset_pan: case nir_intrinsic_load_base_vertex:
   case nir_intrinsic_load_base_instance: case nir_intrinsic_get_ssbo_size: {
      b->cursor = nir_before_instr(instr);
      nir_def *v = nir_load_ubo(b, in->def.num_components, in->def.bit_size,
                                nir_imm_int(b, res_handle(TABLE_UBO, 0)), nir_imm_int(b, 0),
                                .align_mul = 4, .align_offset = 0, .range = ~0);
      nir_def_replace(&in->def, v);
      return true;
   }
   default: return false;
   }
}
static bool lower_demote_to_terminate(nir_builder *b, nir_intrinsic_instr *intrin, void *data) {
   (void)b; (void)data;
   if (intrin->intrinsic == nir_intrinsic_demote) { intrin->intrinsic = nir_intrinsic_terminate; return true; }
   if (intrin->intrinsic == nir_intrinsic_demote_if) { intrin->intrinsic = nir_intrinsic_terminate_if; return true; }
   return false;
}
static double now_ms(void) {
   struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
   return ts.tv_sec * 1000.0 + ts.tv_nsec * 1e-6;
}
static uint32_t be32(const uint8_t *p) { return ((uint32_t)p[0]<<24)|((uint32_t)p[1]<<16)|((uint32_t)p[2]<<8)|p[3]; }
static bool extract_air_slice(const uint8_t *data, size_t size, const uint8_t **out_data, size_t *out_size) {
   if (size >= 8 && be32(data) == 0xcafebabeu) {
      uint32_t nfat = be32(data + 4);
      for (uint32_t i = 0; i < nfat; i++) {
         const uint8_t *e = data + 8 + i * 20;
         if (be32(e) == 0x01000017u) { *out_data = data + be32(e + 8); *out_size = be32(e + 12); return true; }
      }
      return false;
   }
   *out_data = data; *out_size = size; return true;
}
static unsigned type_size_vec4(const struct glsl_type *type, bool bindless) {
   (void)bindless; return glsl_count_attribute_slots(type, false);
}
static unsigned count_nir(nir_shader *nir) {
   unsigned n = 0; nir_foreach_block(b, nir_shader_get_entrypoint(nir)) { nir_foreach_instr(i, b) n++; } return n;
}

struct kv { unsigned idx; uint64_t val; };
static void run_full(const char *label, const struct air_metallib_function *f, const struct kv *kvs, unsigned nkvs, bool push_ubo) {
   uint64_t gpu_id = 0xb8a31030ull;
   unsigned arch = pan_arch(gpu_id);
   void *ctx = ralloc_context(NULL);
   const char *err = NULL;
   double t0 = now_ms();
   struct air_constant_value *fconsts = NULL;
   unsigned nfconsts = air_module_function_constants(ctx, f->bitcode, f->bitcode_size, &fconsts);
   for (unsigned i = 0; i < nfconsts; i++)
      for (unsigned k = 0; k < nkvs; k++)
         if (fconsts[i].index == kvs[k].idx) { fconsts[i].bits = kvs[k].val; fconsts[i].supplied = true; }
   struct air_to_nir_options air_opts = { .constants = fconsts, .num_constants = nfconsts };
   struct air_shader_info air_info = {0};
   const nir_shader_compiler_options *nir_opts = pan_get_nir_shader_compiler_options(arch, MESA_SHADER_FRAGMENT, false);
   nir_shader *nir = air_to_nir(ctx, f->bitcode, f->bitcode_size, NULL, &air_opts, nir_opts, &air_info, &err);
   double t1 = now_ms();
   NIR_PASS(_, nir, nir_lower_system_values);
   static const nir_lower_compute_system_values_options cs_opts = {0};
   NIR_PASS(_, nir, nir_lower_compute_system_values, &cs_opts);
   NIR_PASS(_, nir, nir_shader_intrinsics_pass, lower_demote_to_terminate, nir_metadata_control_flow, NULL);
   nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));
   if (nir->info.outputs_written & BITFIELD_BIT(FRAG_RESULT_COLOR))
      NIR_PASS(_, nir, nir_lower_fragcolor, 8);
   pan_preprocess_nir(nir, gpu_id);
   double t2 = now_ms();
   NIR_PASS(_, nir, nir_lower_indirect_derefs_to_if_else_trees, nir_var_shader_in | nir_var_shader_out, UINT32_MAX);
   NIR_PASS(_, nir, nir_lower_io, nir_var_shader_in | nir_var_shader_out, type_size_vec4, nir_lower_io_use_interpolated_input_intrinsics);
   NIR_PASS(_, nir, nir_opt_constant_folding);
   unsigned n_pre = count_nir(nir);

   struct pan_compile_inputs inputs = {
      .gpu_id = gpu_id,
      .fau = { .pushable_ubos = push_ubo ? ~0u : 0u, .promote_immediates = true },
      .robust_descriptors = true,
   };
   nir_shader_instructions_pass(nir, lower_res_instr, nir_metadata_control_flow, &inputs);
   struct pan_shader_info pan_info = {0};
   pan_postprocess_nir(nir, &inputs, &pan_info);
   double t3 = now_ms();
   unsigned n_post = count_nir(nir);
   nir_shader_instructions_pass(nir, lower_sysval_dummy, nir_metadata_control_flow, NULL);
   struct util_dynarray binary = UTIL_DYNARRAY_INIT;
   pan_shader_compile(nir, &inputs, &binary, &pan_info);
   double t4 = now_ms();
   uint64_t h = 14695981039346656037ULL;
   for (size_t i = 0; i < binary.size; i++) { h ^= ((const uint8_t *)binary.data)[i]; h *= 1099511628211ULL; }
   printf("%-22s push=%d | air=%6.1f pre=%6.1f post=%6.1f COMP=%8.1f TOT=%8.1f ms | nir:%u->%u | bin=%u regs=%u tls=%u fnv=%016llx\n",
          label, push_ubo, t1-t0, t2-t1, t3-t2, t4-t3, t4-t0, n_pre, n_post, (unsigned)binary.size, pan_info.work_reg_count, pan_info.tls_size, (unsigned long long)h);
   fflush(stdout);
   util_dynarray_fini(&binary);
   ralloc_free(ctx);
}

int main(void) {
   glsl_type_singleton_init_or_ref();
   const char *path = "/home/boxd/HakiOS-degas/work/ios27-rootfs-01/ios27/rootfs/System/Library/Frameworks/QuartzCore.framework/default.metallib";
   FILE *fp = fopen(path, "rb"); fseek(fp, 0, SEEK_END); size_t fsz = ftell(fp); fseek(fp, 0, SEEK_SET);
   uint8_t *buf = malloc(fsz); if (fread(buf, 1, fsz, fp) != fsz) return 1; fclose(fp);
   const uint8_t *slice; size_t ssz; extract_air_slice(buf, fsz, &slice, &ssz);
   void *mctx = ralloc_context(NULL); const char *err = NULL;
   struct air_metallib mlib = {0}; air_metallib_parse(mctx, slice, ssz, &mlib, &err);
   const struct air_metallib_function *f_cpf = NULL;
   for (unsigned i = 0; i < mlib.num_functions; i++)
      if (!strcmp(mlib.functions[i].name, "fixed_frag_lph_cpf")) f_cpf = &mlib.functions[i];

   struct kv kv_Timg[] = {{4,1},{5,3},{28,1},{29,63},{32,1},{34,1},{39,1},{42,1},{47,21},{53,1}};
   struct kv kv_TcmaA2[] = {{3,1},{4,1},{5,2},{28,13},{29,63}};
   struct kv kv_A2Xghfc[] = {{0,1},{4,1},{5,2},{7,1},{8,1},{9,1},{10,1},{11,1},{15,1},{16,1},{17,1},{18,1},{19,1},{20,1},{21,1},{22,1},{23,1},{24,1},{25,1},{26,1},{27,1}};
   struct kv kv_A3Xghfc[] = {{0,1},{4,1},{5,3},{7,1},{8,1},{9,1},{10,1},{11,1},{15,1},{16,1},{17,1},{18,1},{19,1},{20,1},{21,1},{22,1},{23,1},{24,1},{25,1},{26,1},{27,1}};

   struct kv kv_TimgTex[] = {{4,1},{5,2},{7,1},{15,1},{28,1},{29,63},{32,1},{34,1},{39,1},{51,1},{53,1},{55,1}};
   run_full("TimgA2S1Xhfcu_IsrcM0", f_cpf, kv_TimgTex, 12, true);
   run_full("TimgA3S1Xhfcus_Iscd", f_cpf, kv_Timg, 10, true);
   run_full("TcmaA2LlnXhf", f_cpf, kv_TcmaA2, 5, true);
   run_full("A2Xghfc", f_cpf, kv_A2Xghfc, 21, true);
   run_full("A3Xghfc", f_cpf, kv_A3Xghfc, 21, true);
   return 0;
}
