#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "compiler/air/nir_air.h"
#include "compiler/glsl_types.h"
#include "compiler/nir/nir.h"
#include "compiler/nir/nir_builder.h"
#include "panfrost/compiler/pan_compiler.h"
#include "panfrost/compiler/bifrost/bifrost_compile.h"
#include "panfrost/compiler/bifrost/valhall/disassemble.h"
#include "panfrost/compiler/bifrost/bifrost/disassemble.h"
#include "panfrost/model/pan_model.h"
#include "util/hash_table.h"
#include "util/ralloc.h"
#include "util/u_dynarray.h"

enum {
   TABLE_UBO = 0,
   TABLE_IMAGE = 1,
   TABLE_TEXTURE = 2,
   TABLE_SAMPLER = 3,
   TABLE_ATTRIBUTE = 4,
   TABLE_ATTRIBUTE_BUFFER = 5,
   TABLE_SSBO = 6,
};

static inline uint32_t
res_handle(uint32_t table, uint32_t index)
{
   return (table << 24) | index;
}

static bool
lower_tex_res(nir_builder *b, nir_tex_instr *tex)
{
   b->cursor = nir_before_instr(&tex->instr);
   nir_def *tex_offset = nir_steal_tex_src(tex, nir_tex_src_texture_offset);
   nir_def *sampler_offset = nir_steal_tex_src(tex, nir_tex_src_sampler_offset);

   if (tex_offset != NULL) {
      tex_offset = nir_ior_imm(b, tex_offset, res_handle(TABLE_TEXTURE, 0));
      nir_tex_instr_add_src(tex, nir_tex_src_texture_offset, tex_offset);
   } else {
      tex->texture_index = res_handle(TABLE_TEXTURE, tex->texture_index);
   }

   if (!nir_tex_instr_need_sampler(tex)) {
      tex->sampler_index = res_handle(TABLE_SAMPLER, 0);
   } else if (sampler_offset != NULL) {
      sampler_offset = nir_ior_imm(b, sampler_offset, res_handle(TABLE_SAMPLER, 0));
      nir_tex_instr_add_src(tex, nir_tex_src_sampler_offset, sampler_offset);
   } else {
      tex->sampler_index = res_handle(TABLE_SAMPLER, tex->sampler_index);
   }
   return true;
}

static bool
lower_res_instr(nir_builder *b, nir_instr *instr, void *data)
{
   const struct pan_compile_inputs *inputs = data;
   if (instr->type == nir_instr_type_tex)
      return lower_tex_res(b, nir_instr_as_tex(instr));
   if (instr->type != nir_instr_type_intrinsic)
      return false;

   nir_intrinsic_instr *intrin = nir_instr_as_intrinsic(instr);
   b->cursor = nir_before_instr(instr);

   switch (intrin->intrinsic) {
   case nir_intrinsic_image_load:
   case nir_intrinsic_image_store:
   case nir_intrinsic_image_texel_address: {
      nir_def *h = nir_ior_imm(b, intrin->src[0].ssa, res_handle(TABLE_IMAGE, 0));
      nir_src_rewrite(&intrin->src[0], h);
      return true;
   }
   case nir_intrinsic_load_input: {
      bool malloc_idvs = !inputs->no_idvs;
      if (b->shader->info.stage == MESA_SHADER_VERTEX ||
          (b->shader->info.stage == MESA_SHADER_FRAGMENT && !malloc_idvs)) {
         nir_intrinsic_set_base(intrin, res_handle(TABLE_ATTRIBUTE, nir_intrinsic_base(intrin)));
         return true;
      }
      return false;
   }
   case nir_intrinsic_load_ubo: {
      nir_def *h = nir_ior_imm(b, intrin->src[0].ssa, res_handle(TABLE_UBO, 0));
      nir_src_rewrite(&intrin->src[0], h);
      return true;
   }
   case nir_intrinsic_load_ssbo:
   case nir_intrinsic_load_ssbo_address: {
      nir_def *h = nir_ior_imm(b, intrin->src[0].ssa, res_handle(TABLE_SSBO, 0));
      nir_src_rewrite(&intrin->src[0], h);
      return true;
   }
   default:
      return false;
   }
}

struct sysval_ctx {
   unsigned arch;
   unsigned sysval_ubo;
   unsigned count;
   struct hash_table_u64 *map;
};

static unsigned
sysval_slot(struct sysval_ctx *ctx, uint64_t key)
{
   void *found = _mesa_hash_table_u64_search(ctx->map, key);
   if (found)
      return (uintptr_t)found - 1;
   unsigned idx = ctx->count++;
   _mesa_hash_table_u64_insert(ctx->map, key, (void *)(uintptr_t)(idx + 1));
   return idx;
}

static bool
lower_sysval_instr(nir_builder *b, nir_instr *instr, void *data)
{
   struct sysval_ctx *ctx = data;
   nir_def *old = NULL;
   uint64_t key = 0;
   unsigned offset = 0;

   if (instr->type == nir_instr_type_intrinsic) {
      nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
      old = &intr->def;
      switch (intr->intrinsic) {
      case nir_intrinsic_get_ssbo_size:
         offset = 8;
         key = 0x10000ull | (nir_src_is_const(intr->src[0]) ? nir_src_as_uint(intr->src[0]) : 0);
         break;
      case nir_intrinsic_load_work_dim:              key = 0x20001; break;
      case nir_intrinsic_load_sample_positions_pan:  key = 0x20002; break;
      case nir_intrinsic_load_num_vertices:          key = 0x20003; break;
      case nir_intrinsic_load_raw_vertex_offset_pan: key = 0x20004; break;
      case nir_intrinsic_load_base_vertex:           key = 0x20004; offset = 4; break;
      case nir_intrinsic_load_base_instance:         key = 0x20004; offset = 8; break;
      case nir_intrinsic_load_multisampled_pan:      key = 0x20006; break;
      case nir_intrinsic_load_viewport_scale:        key = 0x20007; break;
      case nir_intrinsic_load_viewport_offset:       key = 0x20008; break;
      case nir_intrinsic_load_num_workgroups:        key = 0x20009; break;
      case nir_intrinsic_load_workgroup_size:        key = 0x2000a; break;
      case nir_intrinsic_load_rt_conversion_pan: {
         unsigned size = nir_alu_type_get_type_size(nir_intrinsic_src_type(intr));
         unsigned rt = nir_intrinsic_base(intr);
         key = 0x30000ull | rt | (size << 4);
         break;
      }
      case nir_intrinsic_image_size: {
         uint32_t uindex = nir_src_is_const(intr->src[0]) ? nir_src_as_uint(intr->src[0]) : 0;
         key = 0x40000ull | (uindex << 8) | nir_intrinsic_dest_components(intr);
         break;
      }
      default:
         return false;
      }
   } else if (instr->type == nir_instr_type_tex) {
      nir_tex_instr *tex = nir_instr_as_tex(instr);
      if (tex->op != nir_texop_txs && tex->op != nir_texop_query_levels)
         return false;
      old = &tex->def;
      key = 0x50000ull | ((uint64_t)tex->texture_index << 8) |
            ((uint64_t)tex->op << 20) | nir_tex_instr_dest_size(tex);
   } else {
      return false;
   }

   if (ctx->count == 0)
      ctx->sysval_ubo = b->shader->info.num_ubos++;

   unsigned slot = sysval_slot(ctx, key);
   unsigned ubo_offset = slot * 16 + offset;

   b->cursor = nir_after_instr(instr);
   nir_def *val = nir_load_ubo(
      b, old->num_components, old->bit_size,
      nir_imm_int(b, res_handle(TABLE_UBO, ctx->sysval_ubo)),
      nir_imm_int(b, ubo_offset),
      .align_mul = old->bit_size / 8, .align_offset = 0,
      .range_base = offset, .range = old->bit_size / 8);
   nir_def_rewrite_uses(old, val);
   nir_instr_remove(instr);
   return true;
}

static bool
lower_demote_to_terminate(nir_builder *b, nir_intrinsic_instr *intrin, void *data)
{
   (void)b;
   (void)data;
   if (intrin->intrinsic == nir_intrinsic_demote) {
      intrin->intrinsic = nir_intrinsic_terminate;
      return true;
   }
   if (intrin->intrinsic == nir_intrinsic_demote_if) {
      intrin->intrinsic = nir_intrinsic_terminate_if;
      return true;
   }
   return false;
}

static bool
lower_image_store_16bit(nir_builder *b, nir_intrinsic_instr *intrin, void *data)
{
   (void)data;
   if (intrin->intrinsic != nir_intrinsic_image_store)
      return false;
   nir_alu_type src_type = nir_intrinsic_src_type(intrin);
   if (nir_alu_type_get_type_size(src_type) == 32 && intrin->src[3].ssa->bit_size == 32)
      return false;

   b->cursor = nir_before_instr(&intrin->instr);
   nir_def *val = intrin->src[3].ssa;
   nir_alu_type base = nir_alu_type_get_base_type(src_type);
   if (base == nir_type_float) {
      val = nir_f2f32(b, val);
      src_type = nir_type_float32;
   } else if (base == nir_type_int) {
      val = nir_i2i32(b, val);
      src_type = nir_type_int32;
   } else {
      val = nir_u2u32(b, val);
      src_type = nir_type_uint32;
   }
   nir_src_rewrite(&intrin->src[3], val);
   nir_intrinsic_set_src_type(intrin, src_type);
   return true;
}

static unsigned
type_size_vec4(const struct glsl_type *type, bool bindless)
{
   (void)bindless;
   return glsl_count_attribute_slots(type, false);
}

static uint32_t
be32(const uint8_t *p)
{
   return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static bool
unwrap_fat_metallib(const uint8_t *data, size_t size, const uint8_t **out_data, size_t *out_size)
{
   if (size >= 8 && be32(data) == 0xcafebabeu) {
      uint32_t nfat = be32(data + 4);
      if (8 + (uint64_t)nfat * 20 > size)
         return false;
      for (uint32_t i = 0; i < nfat; i++) {
         const uint8_t *e = data + 8 + i * 20;
         uint32_t cputype = be32(e);
         uint32_t off = be32(e + 8);
         uint32_t sz = be32(e + 12);
         if (cputype == 0x01000017u && (uint64_t)off + sz <= size) {
            *out_data = data + off;
            *out_size = sz;
            return true;
         }
      }
      return false;
   }
   *out_data = data;
   *out_size = size;
   return true;
}

struct compile_result {
   int air_ok;
   int backend_ok;
   int stage;
   unsigned nir_instrs;
   unsigned binary_bytes;
   unsigned work_regs;
   unsigned push_count;
   unsigned tls_size;
   unsigned wls_size;
   char err[256];
};

static void
compile_one(const struct air_metallib_function *f, uint64_t gpu_id, bool do_disasm,
            struct compile_result *res)
{
   memset(res, 0, sizeof(*res));
   void *mem_ctx = ralloc_context(NULL);
   const char *err = NULL;
   struct air_to_nir_options air_opts = {0};
   struct air_constant_value *fconsts = NULL;
   unsigned nfconsts = air_module_function_constants(mem_ctx, f->bitcode, f->bitcode_size, &fconsts);
   air_opts.constants = fconsts;
   air_opts.num_constants = nfconsts;
   struct air_shader_info air_info = {0};
   unsigned arch = pan_arch(gpu_id);

   /* Determine stage first so we pick the exact arch/stage compiler options */
   const char *calls = NULL;
   int st = air_module_stage(mem_ctx, f->bitcode, f->bitcode_size, &calls, &err);
   mesa_shader_stage stage = (st >= 0 && st <= MESA_SHADER_COMPUTE) ? (mesa_shader_stage)st : MESA_SHADER_FRAGMENT;
   const nir_shader_compiler_options *nir_opts =
      pan_get_nir_shader_compiler_options(arch, stage, false);

   nir_shader *nir = air_to_nir(mem_ctx, f->bitcode, f->bitcode_size, NULL,
                                &air_opts, nir_opts, &air_info, &err);
   if (!nir) {
      snprintf(res->err, sizeof(res->err), "%s", err ? err : "air_to_nir failed");
      ralloc_free(mem_ctx);
      return;
   }

   res->air_ok = 1;
   res->stage = nir->info.stage;

   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_foreach_block(block, impl) {
      nir_foreach_instr(instr, block)
         res->nir_instrs++;
   }

   NIR_PASS(_, nir, nir_lower_system_values);
   static const nir_lower_compute_system_values_options cs_opts = {0};
   NIR_PASS(_, nir, nir_lower_compute_system_values, &cs_opts);
   nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));

   if (nir->info.stage == MESA_SHADER_FRAGMENT &&
       (nir->info.outputs_written & BITFIELD_BIT(FRAG_RESULT_COLOR))) {
      NIR_PASS(_, nir, nir_lower_fragcolor, nir->info.fs.color_is_dual_source ? 1 : 8);
   }
   if (nir->info.stage == MESA_SHADER_FRAGMENT) {
      NIR_PASS(_, nir, nir_shader_intrinsics_pass, lower_demote_to_terminate,
               nir_metadata_control_flow, NULL);
   }
   NIR_PASS(_, nir, nir_shader_intrinsics_pass, lower_image_store_16bit,
            nir_metadata_control_flow, NULL);

   pan_preprocess_nir(nir, gpu_id);

   if (!mesa_shader_stage_is_compute(nir->info.stage)) {
      NIR_PASS(_, nir, nir_lower_indirect_derefs_to_if_else_trees,
               nir_var_shader_in | nir_var_shader_out, UINT32_MAX);
      NIR_PASS(_, nir, nir_lower_io, nir_var_shader_in | nir_var_shader_out,
               type_size_vec4, nir_lower_io_use_interpolated_input_intrinsics);
   }

   struct pan_varying_layout vlayout = {0};
   struct pan_compile_inputs inputs = {
      .gpu_id = gpu_id,
      .robust_descriptors = (arch >= 9),
      .fau = {
         .pushable_ubos = ~0u,
      },
   };
   if (nir->info.stage == MESA_SHADER_VERTEX) {
      pan_varying_collect_formats(&vlayout, nir, gpu_id, false, false);
      pan_build_varying_layout_compact(&vlayout, nir, gpu_id);
      inputs.varying_layout = &vlayout;
   }

   if (arch >= 9) {
      nir_shader_instructions_pass(nir, lower_res_instr, nir_metadata_control_flow, &inputs);
   }

   struct pan_shader_info pan_info = {0};
   pan_postprocess_nir(nir, &inputs, &pan_info);

   if (nir->info.stage == MESA_SHADER_VERTEX) {
      NIR_PASS(_, nir, nir_inline_sysval,
               nir_intrinsic_load_noperspective_varyings_pan, 0);
   }

   bool progress;
   do {
      progress = false;
      NIR_PASS(progress, nir, nir_opt_copy_prop);
      NIR_PASS(progress, nir, nir_opt_constant_folding);
      NIR_PASS(progress, nir, nir_opt_dce);
   } while (progress);

   struct sysval_ctx sctx = {
      .arch = arch,
      .map = _mesa_hash_table_u64_create(NULL),
   };
   nir_shader_instructions_pass(nir, lower_sysval_instr, nir_metadata_control_flow, &sctx);
   _mesa_hash_table_u64_destroy(sctx.map);

   struct util_dynarray binary = UTIL_DYNARRAY_INIT;
   pan_shader_compile(nir, &inputs, &binary, &pan_info);

   res->backend_ok = 1;
   res->binary_bytes = binary.size;
   res->work_regs = pan_info.work_reg_count;
   res->push_count = 0u;
   res->tls_size = pan_info.tls_size;
   res->wls_size = pan_info.wls_size;

   if (do_disasm) {
      printf("=== %s (stage=%s, gpu_id=0x%llx, arch=%u, bytes=%u, regs=%u, push=%u, tls=%u, wls=%u) ===\n",
             f->name, mesa_shader_stage_name(nir->info.stage),
             (unsigned long long)gpu_id, arch,
             (unsigned)binary.size, pan_info.work_reg_count, 0u,
             pan_info.tls_size, pan_info.wls_size);
      if (arch >= 9)
         disassemble_valhall(stdout, (const uint64_t *)binary.data, binary.size, false);
      else
         disassemble_bifrost(stdout, binary.data, binary.size, false);
   }

   util_dynarray_fini(&binary);
   ralloc_free(mem_ctx);
}

int
main(int argc, char **argv)
{
   uint64_t gpu_id = 0xb8a31030ull; /* Mali-G615 r1p3, Valhall v11, arch 11.8 */
   const char *func_filter = NULL;
   bool do_disasm = false;
   bool report = false;
   bool isolate = true;
   const char *path = NULL;

   for (int i = 1; i < argc; i++) {
      if (!strcmp(argv[i], "--gpu-id") && i + 1 < argc) {
         gpu_id = strtoull(argv[++i], NULL, 0);
      } else if (!strcmp(argv[i], "--func") && i + 1 < argc) {
         func_filter = argv[++i];
      } else if (!strcmp(argv[i], "--disasm")) {
         do_disasm = true;
      } else if (!strcmp(argv[i], "--report")) {
         report = true;
      } else if (!strcmp(argv[i], "--no-isolate")) {
         isolate = false;
      } else {
         path = argv[i];
      }
   }

   if (!path) {
      fprintf(stderr, "Usage: %s [--gpu-id 0xb8a31030] [--report] [--func NAME] [--disasm] <file.metallib>\n", argv[0]);
      return 1;
   }

   FILE *fp = fopen(path, "rb");
   if (!fp) {
      perror("fopen");
      return 1;
   }
   fseek(fp, 0, SEEK_END);
   size_t raw_size = ftell(fp);
   rewind(fp);
   uint8_t *raw = malloc(raw_size);
   if (fread(raw, 1, raw_size, fp) != raw_size) {
      fprintf(stderr, "short read\n");
      return 1;
   }
   fclose(fp);

   const uint8_t *data = NULL;
   size_t size = 0;
   if (!unwrap_fat_metallib(raw, raw_size, &data, &size)) {
      fprintf(stderr, "Failed to find AIR64 slice in %s\n", path);
      return 1;
   }

   glsl_type_singleton_init_or_ref();
   void *lib_ctx = ralloc_context(NULL);
   struct air_metallib lib = {0};
   const char *err = NULL;
   if (!air_metallib_parse(lib_ctx, data, size, &lib, &err)) {
      fprintf(stderr, "air_metallib_parse failed: %s\n", err ? err : "unknown");
      return 1;
   }

   unsigned total = 0, entry_total = 0, air_ok = 0, valhall_ok = 0, valhall_crash = 0;
   uint64_t total_bytes = 0;

   for (uint32_t i = 0; i < lib.num_functions; i++) {
      const struct air_metallib_function *f = &lib.functions[i];
      if (func_filter && strcmp(f->name, func_filter) != 0)
         continue;
      total++;
      if (f->type <= 2)
         entry_total++;

      struct compile_result res = {0};

      if (!isolate || func_filter) {
         compile_one(f, gpu_id, do_disasm, &res);
      } else {
         int pfd[2];
         if (pipe(pfd) != 0) {
            perror("pipe");
            return 1;
         }
         fflush(stdout);
         fflush(stderr);
         pid_t pid = fork();
         if (pid == 0) {
            close(pfd[0]);
            if (!freopen("/dev/null", "w", stderr)) {}
            compile_one(f, gpu_id, do_disasm, &res);
            ssize_t w = write(pfd[1], &res, sizeof(res));
            (void)w;
            close(pfd[1]);
            _exit(0);
         }
         close(pfd[1]);
         ssize_t n = read(pfd[0], &res, sizeof(res));
         close(pfd[0]);
         int status = 0;
         waitpid(pid, &status, 0);
         if (n != (ssize_t)sizeof(res)) {
            res.air_ok = 1;
            res.backend_ok = 0;
            if (WIFSIGNALED(status))
               snprintf(res.err, sizeof(res.err), "crash: signal %d", WTERMSIG(status));
            else
               snprintf(res.err, sizeof(res.err), "crash: exit %d", WEXITSTATUS(status));
            valhall_crash++;
         }
      }

      if (res.air_ok)
         air_ok++;
      if (res.backend_ok) {
         valhall_ok++;
         total_bytes += res.binary_bytes;
      }

      if (report) {
         printf("%-42s type=%-9s air=%-4s valhall=%-4s nir=%-5u bytes=%-6u regs=%-2u %s\n",
                f->name, air_metallib_type_name(f->type),
                res.air_ok ? "ok" : "FAIL",
                res.backend_ok ? "ok" : (res.air_ok ? "FAIL" : "-"),
                res.nir_instrs, res.binary_bytes, res.work_regs,
                res.backend_ok ? "" : res.err);
      }
   }

   fprintf(stderr,
           "\nSUMMARY (%s, gpu_id=0x%llx arch=%u): total=%u entry_points=%u air_to_nir=%u valhall_compiled=%u backend_crashes=%u total_code_bytes=%llu\n",
           path, (unsigned long long)gpu_id, pan_arch(gpu_id), total, entry_total, air_ok, valhall_ok, valhall_crash,
           (unsigned long long)total_bytes);

   ralloc_free(lib_ctx);
   glsl_type_singleton_decref();
   free(raw);
   return 0;
}
