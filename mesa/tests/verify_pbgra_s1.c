#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "compiler/air/nir_air.h"
#include "compiler/glsl_types.h"
#include "compiler/nir/nir.h"
#include "compiler/nir/nir_builder.h"
#include "panfrost/compiler/pan_compiler.h"
#include "panfrost/compiler/bifrost/bifrost_compile.h"
#include "panfrost/compiler/bifrost/valhall/disassemble.h"
#include "panfrost/model/pan_model.h"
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

struct kv { unsigned idx; uint64_t val; };

static void test_case(const char *name, const struct air_metallib_function *f, const struct kv *kvs, unsigned nkvs) {
   uint64_t gpu_id = 0xb8a31030ull;
   unsigned arch = pan_arch(gpu_id);
   void *ctx = ralloc_context(NULL);
   const char *err = NULL;
   struct air_constant_value *fconsts = NULL;
   unsigned nfconsts = air_module_function_constants(ctx, f->bitcode, f->bitcode_size, &fconsts);
   for (unsigned i = 0; i < nfconsts; i++)
      for (unsigned k = 0; k < nkvs; k++)
         if (fconsts[i].index == kvs[k].idx) { fconsts[i].bits = kvs[k].val; fconsts[i].supplied = true; }
   struct air_to_nir_options air_opts = { .constants = fconsts, .num_constants = nfconsts };
   struct air_shader_info air_info = {0};
   const nir_shader_compiler_options *nir_opts = pan_get_nir_shader_compiler_options(arch, MESA_SHADER_FRAGMENT, false);
   nir_shader *nir = air_to_nir(ctx, f->bitcode, f->bitcode_size, NULL, &air_opts, nir_opts, &air_info, &err);
   if (!nir) {
      printf("FAIL %s: air_to_nir: %s\n", name, err ? err : "?");
      ralloc_free(ctx);
      return;
   }
   printf("\n=== CASE %s ===\n", name);
   printf("post-air_to_nir outputs_written=0x%llx outputs_read=0x%llx num_rts=%u fbfetch=0x%x\n",
          (unsigned long long)nir->info.outputs_written,
          (unsigned long long)nir->info.outputs_read,
          air_info.num_render_targets,
          air_info.fbfetch_targets);
   NIR_PASS(_, nir, nir_lower_system_values);
   static const nir_lower_compute_system_values_options cs_opts = {0};
   NIR_PASS(_, nir, nir_lower_compute_system_values, &cs_opts);
   NIR_PASS(_, nir, nir_shader_intrinsics_pass, lower_demote_to_terminate, nir_metadata_control_flow, NULL);
   nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));
   printf("post-gather_info outputs_written=0x%llx (rt_mask=0x%llx) outputs_read=0x%llx\n",
          (unsigned long long)nir->info.outputs_written,
          (unsigned long long)(nir->info.outputs_written >> FRAG_RESULT_DATA0),
          (unsigned long long)nir->info.outputs_read);
   pan_preprocess_nir(nir, gpu_id);
   NIR_PASS(_, nir, nir_lower_indirect_derefs_to_if_else_trees, nir_var_shader_in | nir_var_shader_out, UINT32_MAX);
   NIR_PASS(_, nir, nir_lower_io, nir_var_shader_in | nir_var_shader_out, type_size_vec4, nir_lower_io_use_interpolated_input_intrinsics);
   NIR_PASS(_, nir, nir_opt_constant_folding);
   struct pan_compile_inputs inputs = {
      .gpu_id = gpu_id,
      .fau = { .pushable_ubos = ~0u, .promote_immediates = true },
      .robust_descriptors = true,
   };
   nir_shader_instructions_pass(nir, lower_res_instr, nir_metadata_control_flow, &inputs);
   struct pan_shader_info pan_info = {0};
   pan_postprocess_nir(nir, &inputs, &pan_info);
   nir_shader_instructions_pass(nir, lower_sysval_dummy, nir_metadata_control_flow, NULL);
   struct util_dynarray binary = UTIL_DYNARRAY_INIT;
   pan_shader_compile(nir, &inputs, &binary, &pan_info);
   printf("compiled binary=%u B, work_regs=%u:\n", binary.size, pan_info.work_reg_count);
   disassemble_valhall(stdout, (const uint64_t *)binary.data, binary.size, true);
   util_dynarray_fini(&binary);
   ralloc_free(ctx);
}

int main(void) {
   glsl_type_singleton_init_or_ref();
   const char *path = "/home/boxd/HakiOS-degas/work/ios27-rootfs-01/ios27/rootfs/System/Library/Frameworks/QuartzCore.framework/default.metallib";
   FILE *fp = fopen(path, "rb"); fseek(fp, 0, SEEK_END); size_t fsz = ftell(fp); fseek(fp, 0, SEEK_SET);
   uint8_t *buf = malloc(fsz); if (fread(buf, 1, fsz, fp) != fsz) return 1; fclose(fp);
   const uint8_t *slice = NULL; size_t ssz = 0; extract_air_slice(buf, fsz, &slice, &ssz);
   void *mctx = ralloc_context(NULL); const char *err = NULL;
   struct air_metallib mlib = {0}; air_metallib_parse(mctx, slice, ssz, &mlib, &err);
   const struct air_metallib_function *f_cpf = NULL;
   for (unsigned i = 0; i < mlib.num_functions; i++)
      if (!strcmp(mlib.functions[i].name, "fixed_frag_lph_cpf")) f_cpf = &mlib.functions[i];

   /* 1. PBGRABdotXmw_A3S1Xhfu (A3 + S1 + Xhfu, programmable FBF blend_function=2 reading [[color(1)]] via LD_TILE) */
   struct kv kv_a3s1_fbf[] = {{4,1},{5,3},{29,2},{34,1},{35,1},{39,1}};
   test_case("PBGRABdotXmw_A3S1Xhfu (A3+S1 FBF LD_TILE blend_fn=2)", f_cpf, kv_a3s1_fbf, 6);

   /* 2. PBGRABdotXmw_A3S1Xhfu (A3 + S1 + Xhfu, blend_fn=1) */
   struct kv kv_a3s1_xhfu[] = {{4,1},{5,3},{29,1},{34,1},{35,1},{39,1}};
   test_case("PBGRABdotXmw_A3S1Xhfu (A3+S1 blend_fn=1)", f_cpf, kv_a3s1_xhfu, 6);

   /* 3. TimgA3S1Xhfcus_Iscd (A3 + S1 SDF shader) */
   struct kv kv_timg_a3s1[] = {{4,1},{5,3},{28,1},{29,63},{32,1},{34,1},{39,1},{42,1},{47,21},{53,1}};
   test_case("TimgA3S1Xhfcus_Iscd (A3+S1 SDF)", f_cpf, kv_timg_a3s1, 10);

   /* 4. PBGRAXmw_TdkfBvcm (A1 + RT0 FBF LD_TILE Liquid Glass platter, dest_index=0, dest_count=1, blend_fn=2) */
   struct kv kv_rt0_fbf[] = {{4,1},{5,1},{29,2},{34,0},{35,1},{39,1}};
   test_case("PBGRAXmw_TdkfBvcm (RT0 FBF LD_TILE blend_fn=2)", f_cpf, kv_rt0_fbf, 6);
   return 0;
}
