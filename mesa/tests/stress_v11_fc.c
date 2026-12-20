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


#include <signal.h>
#include <sys/resource.h>
#include <time.h>

static double now_ms(void) {
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return ts.tv_sec * 1000.0 + ts.tv_nsec * 1e-6;
}

struct stress_result {
   int air_ok;
   int backend_ok;
   int disasm_ok;
   unsigned nfc;
   unsigned nir_instrs;
   unsigned binary_bytes;
   unsigned work_regs;
   unsigned tls_size;
   double elapsed_ms;
   long max_rss_kb;
   char err[256];
};

enum fc_mode {
   FC_ZERO = 0,
   FC_SET_ONE = 1,
   FC_SET_RANGE = 2,
   FC_SET_ALL = 3,
   FC_MASK = 4,
};

struct fc_spec {
   enum fc_mode mode;
   uint64_t val;
   unsigned idx;
   uint64_t mask_lo;
   uint64_t mask_hi;
   bool set_supplied;
};

static void
compile_with_fc(const struct air_metallib_function *f, uint64_t gpu_id,
                const struct fc_spec *spec, struct stress_result *res)
{
   memset(res, 0, sizeof(*res));
   double t0 = now_ms();
   void *mem_ctx = ralloc_context(NULL);
   const char *err = NULL;
   struct air_to_nir_options air_opts = {0};
   struct air_constant_value *fconsts = NULL;
   unsigned nfconsts = air_module_function_constants(mem_ctx, f->bitcode, f->bitcode_size, &fconsts);
   res->nfc = nfconsts;

   for (unsigned k = 0; k < nfconsts; k++) {
      bool hit = false;
      switch (spec->mode) {
      case FC_ZERO:
         break;
      case FC_SET_ONE:
         hit = (fconsts[k].index == spec->idx);
         break;
      case FC_SET_RANGE:
         hit = (fconsts[k].index <= spec->idx);
         break;
      case FC_SET_ALL:
         hit = true;
         break;
      case FC_MASK:
         if (k < 64)
            hit = ((spec->mask_lo >> k) & 1ull) != 0;
         else if (k < 128)
            hit = ((spec->mask_hi >> (k - 64)) & 1ull) != 0;
         break;
      }
      if (hit) {
         fconsts[k].bits = spec->val;
         if (spec->set_supplied)
            fconsts[k].supplied = true;
      }
   }

   air_opts.constants = fconsts;
   air_opts.num_constants = nfconsts;
   struct air_shader_info air_info = {0};
   unsigned arch = pan_arch(gpu_id);

   const char *calls = NULL;
   int st = air_module_stage(mem_ctx, f->bitcode, f->bitcode_size, &calls, &err);
   mesa_shader_stage stage = (st >= 0 && st <= MESA_SHADER_COMPUTE) ? (mesa_shader_stage)st : MESA_SHADER_FRAGMENT;
   const nir_shader_compiler_options *nir_opts =
      pan_get_nir_shader_compiler_options(arch, stage, false);

   nir_shader *nir = air_to_nir(mem_ctx, f->bitcode, f->bitcode_size, NULL,
                                &air_opts, nir_opts, &air_info, &err);
   if (!nir) {
      snprintf(res->err, sizeof(res->err), "%s", err ? err : "air_to_nir failed");
      res->elapsed_ms = now_ms() - t0;
      ralloc_free(mem_ctx);
      return;
   }

   res->air_ok = 1;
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
   unsigned iters = 0;
   do {
      progress = false;
      NIR_PASS(progress, nir, nir_opt_copy_prop);
      NIR_PASS(progress, nir, nir_opt_constant_folding);
      NIR_PASS(progress, nir, nir_opt_dce);
   } while (progress && ++iters < 64);

   struct sysval_ctx sctx = {
      .arch = arch,
      .map = _mesa_hash_table_u64_create(NULL),
   };
   nir_shader_instructions_pass(nir, lower_sysval_instr, nir_metadata_control_flow, &sctx);
   _mesa_hash_table_u64_destroy(sctx.map);

   struct util_dynarray binary = UTIL_DYNARRAY_INIT;
   pan_shader_compile(nir, &inputs, &binary, &pan_info);

   res->backend_ok = (binary.size > 0 && (binary.size % 8) == 0) ? 1 : 0;
   res->binary_bytes = binary.size;
   res->work_regs = pan_info.work_reg_count;
   res->tls_size = pan_info.tls_size;

   if (res->backend_ok) {
      FILE *sink = fopen("/dev/null", "w");
      if (sink) {
         disassemble_valhall(sink, (const uint64_t *)binary.data, binary.size, false);
         fclose(sink);
         res->disasm_ok = 1;
      }
   }

   struct rusage ru;
   getrusage(RUSAGE_SELF, &ru);
   res->max_rss_kb = ru.ru_maxrss;
   res->elapsed_ms = now_ms() - t0;

   util_dynarray_fini(&binary);
   ralloc_free(mem_ctx);
}

static int
run_isolated(const struct air_metallib_function *f, uint64_t gpu_id,
             const struct fc_spec *spec, unsigned timeout_s,
             struct stress_result *res)
{
   int pfd[2];
   if (pipe(pfd) != 0)
      return -1;
   fflush(stdout);
   fflush(stderr);
   pid_t pid = fork();
   if (pid == 0) {
      close(pfd[0]);
      alarm(timeout_s);
      compile_with_fc(f, gpu_id, spec, res);
      alarm(0);
      ssize_t w = write(pfd[1], res, sizeof(*res));
      (void)w;
      close(pfd[1]);
      _exit(0);
   }
   close(pfd[1]);
   ssize_t n = read(pfd[0], res, sizeof(*res));
   close(pfd[0]);
   int status = 0;
   struct rusage cru;
   wait4(pid, &status, 0, &cru);
   if (n != (ssize_t)sizeof(*res)) {
      memset(res, 0, sizeof(*res));
      res->max_rss_kb = cru.ru_maxrss;
      if (WIFSIGNALED(status)) {
         int sig = WTERMSIG(status);
         snprintf(res->err, sizeof(res->err), sig == SIGALRM ? "TIMEOUT(>10s)" : "SIGNAL %d", sig);
      } else {
         snprintf(res->err, sizeof(res->err), "EXIT %d", WEXITSTATUS(status));
      }
      return 1;
   }
   if (cru.ru_maxrss > res->max_rss_kb)
      res->max_rss_kb = cru.ru_maxrss;
   return (res->air_ok && res->backend_ok && res->disasm_ok) ? 0 : 1;
}

static const struct air_metallib_function *
find_func(const struct air_metallib *lib, const char *name)
{
   for (uint32_t i = 0; i < lib->num_functions; i++) {
      if (!strcmp(lib->functions[i].name, name))
         return &lib->functions[i];
   }
   return NULL;
}

int
main(int argc, char **argv)
{
   if (argc < 2) {
      fprintf(stderr, "Usage: %s <QuartzCore.metallib>\n", argv[0]);
      return 1;
   }
   const char *path = argv[1];
   uint64_t gpu_id = 0xb8a31030ull;

   FILE *fp = fopen(path, "rb");
   if (!fp) { perror("fopen"); return 1; }
   fseek(fp, 0, SEEK_END);
   size_t raw_size = ftell(fp);
   rewind(fp);
   uint8_t *raw = malloc(raw_size);
   if (fread(raw, 1, raw_size, fp) != raw_size) { fprintf(stderr, "short read\n"); return 1; }
   fclose(fp);

   const uint8_t *data = NULL;
   size_t size = 0;
   if (!unwrap_fat_metallib(raw, raw_size, &data, &size)) {
      fprintf(stderr, "unwrap_fat_metallib failed\n");
      return 1;
   }

   glsl_type_singleton_init_or_ref();
   void *lib_ctx = ralloc_context(NULL);
   struct air_metallib lib = {0};
   const char *err = NULL;
   if (!air_metallib_parse(lib_ctx, data, size, &lib, &err)) {
      fprintf(stderr, "parse failed: %s\n", err ? err : "?");
      return 1;
   }

   const char *targets[] = {
      "fixed_frag_lph_cph",
      "fixed_frag_lph_cpf",
      "fixed_vert_lph_spc",
      "fixed_vert_lph_gen",
   };
   const uint64_t rand_masks[5] = {
      0x0000010500210003ull, /* sparse realistic CA draw flags */
      0x0008402008042105ull, /* medium feature mix */
      0x0555555555555555ull, /* every even constant */
      0x0aaaaaaaaaaaaaaaull, /* every odd constant */
      0x0f0f00ff0f00ff0full, /* dense block mix */
   };

   unsigned total_cases = 0, passed = 0, failed = 0;
   double min_ms = 1e9, max_ms = 0.0;
   long max_rss = 0;
   unsigned min_bytes = UINT32_MAX, max_bytes = 0;
   char slowest_desc[128] = "";

   for (unsigned t = 0; t < 4; t++) {
      const struct air_metallib_function *f = find_func(&lib, targets[t]);
      if (!f) {
         fprintf(stderr, "MISSING FUNCTION %s\n", targets[t]);
         return 2;
      }
      void *tmp = ralloc_context(NULL);
      struct air_constant_value *fc = NULL;
      unsigned nfc = air_module_function_constants(tmp, f->bitcode, f->bitcode_size, &fc);
      printf("\n=== TARGET %s (nfc=%u, bitcode=%zu B) ===\n", f->name, nfc, f->bitcode_size);

      /* 1. zero */
      {
         struct fc_spec sp = { .mode = FC_ZERO, .val = 0, .set_supplied = false };
         struct stress_result r;
         int rc = run_isolated(f, gpu_id, &sp, 10, &r);
         total_cases++;
         if (rc == 0) passed++; else failed++;
         if (r.elapsed_ms < min_ms) min_ms = r.elapsed_ms;
         if (r.elapsed_ms > max_ms) { max_ms = r.elapsed_ms; snprintf(slowest_desc, sizeof(slowest_desc), "%s:zero", f->name); }
         if (r.max_rss_kb > max_rss) max_rss = r.max_rss_kb;
         if (rc == 0) { if (r.binary_bytes < min_bytes) min_bytes = r.binary_bytes; if (r.binary_bytes > max_bytes) max_bytes = r.binary_bytes; }
         printf("  %-26s %s  %7.1f ms  rss=%5ld KB  nir=%-5u bytes=%-6u regs=%-2u tls=%-4u %s\n",
                "zero", rc == 0 ? "PASS" : "FAIL", r.elapsed_ms, r.max_rss_kb,
                r.nir_instrs, r.binary_bytes, r.work_regs, r.tls_size, r.err);
      }

      /* 2. set_one(1, k) for ALL constants on fixed_frag_lph_cph, and all constants on the others too! */
      unsigned one_pass = 0, one_fail = 0;
      double one_min = 1e9, one_max = 0.0;
      long one_rss = 0;
      unsigned one_max_bytes = 0, one_max_tls = 0;
      for (unsigned k = 0; k < nfc; k++) {
         struct fc_spec sp = { .mode = FC_SET_ONE, .val = 1, .idx = fc[k].index, .set_supplied = true };
         struct stress_result r;
         int rc = run_isolated(f, gpu_id, &sp, 10, &r);
         total_cases++;
         if (rc == 0) { passed++; one_pass++; } else { failed++; one_fail++; }
         if (r.elapsed_ms < min_ms) min_ms = r.elapsed_ms;
         if (r.elapsed_ms > max_ms) { max_ms = r.elapsed_ms; snprintf(slowest_desc, sizeof(slowest_desc), "%s:set_one(%u)", f->name, fc[k].index); }
         if (r.elapsed_ms < one_min) one_min = r.elapsed_ms;
         if (r.elapsed_ms > one_max) one_max = r.elapsed_ms;
         if (r.max_rss_kb > max_rss) max_rss = r.max_rss_kb;
         if (r.max_rss_kb > one_rss) one_rss = r.max_rss_kb;
         if (rc == 0) {
            if (r.binary_bytes < min_bytes) min_bytes = r.binary_bytes;
            if (r.binary_bytes > max_bytes) max_bytes = r.binary_bytes;
            if (r.binary_bytes > one_max_bytes) one_max_bytes = r.binary_bytes;
            if (r.tls_size > one_max_tls) one_max_tls = r.tls_size;
         } else {
            printf("  FAIL set_one(1, idx=%u): %s (%7.1f ms)\n", fc[k].index, r.err, r.elapsed_ms);
         }
      }
      printf("  %-26s %s (%u/%u)  min=%.1f ms max=%.1f ms  max_rss=%ld KB  max_bytes=%u max_tls=%u\n",
             "set_one(1, all_fc)", one_fail == 0 ? "PASS" : "FAIL", one_pass, nfc,
             one_min, one_max, one_rss, one_max_bytes, one_max_tls);

      /* 3. set_range(1, 10/20/40) + set_all(1) (both supplied=false and supplied=true on set_all) */
      unsigned ranges[] = { 10, 20, 40 };
      for (unsigned ri = 0; ri < 3; ri++) {
         struct fc_spec sp = { .mode = FC_SET_RANGE, .val = 1, .idx = ranges[ri], .set_supplied = true };
         struct stress_result r;
         int rc = run_isolated(f, gpu_id, &sp, 10, &r);
         char label[32];
         snprintf(label, sizeof(label), "set_range(1, %u)", ranges[ri]);
         total_cases++;
         if (rc == 0) passed++; else failed++;
         if (r.elapsed_ms < min_ms) min_ms = r.elapsed_ms;
         if (r.elapsed_ms > max_ms) { max_ms = r.elapsed_ms; snprintf(slowest_desc, sizeof(slowest_desc), "%s:%s", f->name, label); }
         if (r.max_rss_kb > max_rss) max_rss = r.max_rss_kb;
         if (rc == 0) { if (r.binary_bytes < min_bytes) min_bytes = r.binary_bytes; if (r.binary_bytes > max_bytes) max_bytes = r.binary_bytes; }
         printf("  %-26s %s  %7.1f ms  rss=%5ld KB  nir=%-5u bytes=%-6u regs=%-2u tls=%-4u %s\n",
                label, rc == 0 ? "PASS" : "FAIL", r.elapsed_ms, r.max_rss_kb,
                r.nir_instrs, r.binary_bytes, r.work_regs, r.tls_size, r.err);
      }

      /* set_all(1) supplied=true and supplied=false */
      for (int sup = 0; sup <= 1; sup++) {
         struct fc_spec sp = { .mode = FC_SET_ALL, .val = 1, .set_supplied = (sup != 0) };
         struct stress_result r;
         int rc = run_isolated(f, gpu_id, &sp, 10, &r);
         const char *label = sup ? "set_all(1, supplied=1)" : "set_all(1, supplied=0)";
         total_cases++;
         if (rc == 0) passed++; else failed++;
         if (r.elapsed_ms < min_ms) min_ms = r.elapsed_ms;
         if (r.elapsed_ms > max_ms) { max_ms = r.elapsed_ms; snprintf(slowest_desc, sizeof(slowest_desc), "%s:%s", f->name, label); }
         if (r.max_rss_kb > max_rss) max_rss = r.max_rss_kb;
         if (rc == 0) { if (r.binary_bytes < min_bytes) min_bytes = r.binary_bytes; if (r.binary_bytes > max_bytes) max_bytes = r.binary_bytes; }
         printf("  %-26s %s  %7.1f ms  rss=%5ld KB  nir=%-5u bytes=%-6u regs=%-2u tls=%-4u %s\n",
                label, rc == 0 ? "PASS" : "FAIL", r.elapsed_ms, r.max_rss_kb,
                r.nir_instrs, r.binary_bytes, r.work_regs, r.tls_size, r.err);
      }

      /* 4. 5 realistic random subsets */
      for (unsigned m = 0; m < 5; m++) {
         struct fc_spec sp = { .mode = FC_MASK, .val = 1, .mask_lo = rand_masks[m], .mask_hi = rand_masks[m] ^ 0x5a5aull, .set_supplied = true };
         struct stress_result r;
         int rc = run_isolated(f, gpu_id, &sp, 10, &r);
         char label[32];
         snprintf(label, sizeof(label), "rand_subset_%u", m + 1);
         total_cases++;
         if (rc == 0) passed++; else failed++;
         if (r.elapsed_ms < min_ms) min_ms = r.elapsed_ms;
         if (r.elapsed_ms > max_ms) { max_ms = r.elapsed_ms; snprintf(slowest_desc, sizeof(slowest_desc), "%s:%s", f->name, label); }
         if (r.max_rss_kb > max_rss) max_rss = r.max_rss_kb;
         if (rc == 0) { if (r.binary_bytes < min_bytes) min_bytes = r.binary_bytes; if (r.binary_bytes > max_bytes) max_bytes = r.binary_bytes; }
         printf("  %-26s %s  %7.1f ms  rss=%5ld KB  nir=%-5u bytes=%-6u regs=%-2u tls=%-4u %s\n",
                label, rc == 0 ? "PASS" : "FAIL", r.elapsed_ms, r.max_rss_kb,
                r.nir_instrs, r.binary_bytes, r.work_regs, r.tls_size, r.err);
      }

      ralloc_free(tmp);
   }

   /* 5. Apple-passes check on fixed_frag_lph_cph (all key fc cases) + glass_background_sdf_all_lph */
   printf("\n=== APPLE PASSES (HAKIOS_ENABLE_APPLE_PASSES=1: widen_ubo16 + scratch_to_regs) ===\n");
   setenv("HAKIOS_ENABLE_APPLE_PASSES", "1", 1);
   {
      const struct air_metallib_function *f1 = find_func(&lib, "fixed_frag_lph_cph");
      const struct air_metallib_function *f2 = find_func(&lib, "glass_background_sdf_all_lph");
      struct {
         const struct air_metallib_function *f;
         const char *label;
         struct fc_spec sp;
      } ap_cases[] = {
         { f1, "cph:zero",            { .mode = FC_ZERO, .val = 0, .set_supplied = false } },
         { f1, "cph:set_range(1,20)", { .mode = FC_SET_RANGE, .val = 1, .idx = 20, .set_supplied = true } },
         { f1, "cph:set_all(1,sup1)", { .mode = FC_SET_ALL, .val = 1, .set_supplied = true } },
         { f1, "cph:set_all(1,sup0)", { .mode = FC_SET_ALL, .val = 1, .set_supplied = false } },
         { f1, "cph:rand_subset_2",   { .mode = FC_MASK, .val = 1, .mask_lo = rand_masks[1], .set_supplied = true } },
         { f2, "glass_sdf:zero",      { .mode = FC_ZERO, .val = 0, .set_supplied = false } },
         { f2, "glass_sdf:set_all(1)",{ .mode = FC_SET_ALL, .val = 1, .set_supplied = true } },
      };
      for (unsigned i = 0; i < sizeof(ap_cases)/sizeof(ap_cases[0]); i++) {
         struct stress_result r;
         int rc = run_isolated(ap_cases[i].f, gpu_id, &ap_cases[i].sp, 10, &r);
         total_cases++;
         if (rc == 0) passed++; else failed++;
         if (r.elapsed_ms < min_ms) min_ms = r.elapsed_ms;
         if (r.elapsed_ms > max_ms) { max_ms = r.elapsed_ms; snprintf(slowest_desc, sizeof(slowest_desc), "apple:%s", ap_cases[i].label); }
         if (r.max_rss_kb > max_rss) max_rss = r.max_rss_kb;
         if (rc == 0) { if (r.binary_bytes < min_bytes) min_bytes = r.binary_bytes; if (r.binary_bytes > max_bytes) max_bytes = r.binary_bytes; }
         printf("  %-26s %s  %7.1f ms  rss=%5ld KB  nir=%-5u bytes=%-6u regs=%-2u tls=%-4u %s\n",
                ap_cases[i].label, rc == 0 ? "PASS" : "FAIL", r.elapsed_ms, r.max_rss_kb,
                r.nir_instrs, r.binary_bytes, r.work_regs, r.tls_size, r.err);
      }
   }

   printf("\n=== GATE 3 SUMMARY ===\n");
   printf("cases=%u passed=%u failed=%u min_ms=%.1f max_ms=%.1f (%s) max_rss_kb=%ld (%.1f MiB) code_bytes=[%u..%u]\n",
          total_cases, passed, failed, min_ms, max_ms, slowest_desc, max_rss, max_rss / 1024.0,
          min_bytes == UINT32_MAX ? 0 : min_bytes, max_bytes);

   ralloc_free(lib_ctx);
   glsl_type_singleton_decref();
   free(raw);
   return failed == 0 ? 0 : 1;
}
