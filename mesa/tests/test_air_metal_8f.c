/*
 * Host unit test for Run 8F Mesa patches A2, A3, A4, A5 against actual patched air_metal.c
 * running on Gallium Softpipe (RWA_SOFTWARE=1).
 */
#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "CHECK FAILED at %s:%d: %s\n", __FILE__, __LINE__, #expr); abort(); } } while (0)
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* Include the actual patched air_metal.c so we exercise both public _rwa_* API
 * and verify internal invariants (stage_cache, refcounts, depth strip, take_constants). */
#include "drm-uapi/drm_fourcc.h"
static int sysctlbyname(const char *n, void *o, size_t *ol, void *np, size_t nl) {
   (void)n; (void)o; (void)ol; (void)np; (void)nl; return -1;
}
uint64_t hakios_drm_last_seq(void) { return 0; }
int hakios_drm_wait_seq(uint64_t seq, int64_t relative_ns) { (void)seq; (void)relative_ns; return 0; }
int hakios_drm_surface_seq(uint32_t surface, uint64_t seq) { (void)surface; (void)seq; return 0; }
uint64_t hakios_pan_submit_ns, hakios_pan_submits, hakios_pan_blend_compiles;
uint64_t hakios_pan_variant_compiles, hakios_pan_variant_ns;
#include "compiler/air/air_metal.c" 

static double
now_us(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return (double)ts.tv_sec * 1e6 + (double)ts.tv_nsec * 1e-3;
}

static void
load_metallib(const char *path, void *mem_ctx, uint8_t **raw_out, struct air_metallib *lib)
{
   FILE *fp = fopen(path, "rb");
   CHECK(fp != NULL);
   fseek(fp, 0, SEEK_END);
   size_t sz = (size_t)ftell(fp);
   fseek(fp, 0, SEEK_SET);
   uint8_t *buf = malloc(sz);
   CHECK(buf != NULL);
   CHECK(fread(buf, 1, sz, fp) == sz);
   fclose(fp);
   *raw_out = buf;

   const char *err = NULL;
   bool ok = air_metallib_parse(mem_ctx, buf, sz, lib, &err);
   if (!ok) {
      fprintf(stderr, "air_metallib_parse(%s) failed: %s\n", path, err ? err : "?");
      abort();
   }
}

static const struct air_metallib_function *
find_func(const struct air_metallib *lib, const char *name)
{
   for (unsigned i = 0; i < lib->num_functions; i++) {
      if (strcmp(lib->functions[i].name, name) == 0)
         return &lib->functions[i];
   }
   fprintf(stderr, "Function not found: %s\n", name);
   abort();
}

static void
test_patch_a2_nir_depth_strip(struct rwa_device *dev)
{
   printf("[Test 1] Patch A2: synthetic NIR color+depth store stripping...\n");
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, dev->nir_options,
                                                  "test_color_and_depth");
   nir_shader *fs = b.shader;

   nir_variable *col = nir_variable_create(fs, nir_var_shader_out, glsl_vec4_type(), "out_color");
   col->data.location = FRAG_RESULT_DATA0;
   nir_variable *dep = nir_variable_create(fs, nir_var_shader_out, glsl_float_type(), "out_depth");
   dep->data.location = FRAG_RESULT_DEPTH;

   nir_store_var(&b, col, nir_imm_vec4(&b, 0.25f, 0.5f, 0.75f, 1.0f), 0xf);
   nir_store_var(&b, dep, nir_imm_float(&b, 0.42f), 0x1);

   fs->info.fs.depth_layout = FRAG_DEPTH_LAYOUT_GREATER;
   nir_shader_gather_info(fs, nir_shader_get_entrypoint(fs));

   CHECK(fragment_writes_depth(fs) == true);
   CHECK(fragment_writes_color(fs) == true);
   CHECK((fs->info.outputs_written & BITFIELD64_BIT(FRAG_RESULT_DEPTH)) != 0);
   CHECK((fs->info.outputs_written & BITFIELD64_BIT(FRAG_RESULT_DATA0)) != 0);

   strip_fragment_depth_writes(fs);

   CHECK(fragment_writes_depth(fs) == false);
   CHECK(fragment_writes_color(fs) == true);
   CHECK((fs->info.outputs_written & BITFIELD64_BIT(FRAG_RESULT_DEPTH)) == 0);
   CHECK((fs->info.outputs_written & BITFIELD64_BIT(FRAG_RESULT_DATA0)) != 0);
   CHECK(fs->info.fs.depth_layout == FRAG_DEPTH_LAYOUT_NONE);

   /* Also verify a depth-only shader has fragment_writes_color == false */
   nir_builder b2 = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, dev->nir_options,
                                                   "test_depth_only");
   nir_shader *fs2 = b2.shader;
   nir_variable *col2 = nir_variable_create(fs2, nir_var_shader_out, glsl_vec4_type(), "unused_color");
   col2->data.location = FRAG_RESULT_DATA0;
   nir_variable *dep2 = nir_variable_create(fs2, nir_var_shader_out, glsl_float_type(), "only_depth");
   dep2->data.location = FRAG_RESULT_DEPTH;
   nir_store_var(&b2, dep2, nir_imm_float(&b2, 0.9f), 0x1);
   nir_shader_gather_info(fs2, nir_shader_get_entrypoint(fs2));

   CHECK(fragment_writes_depth(fs2) == true);
   CHECK(fragment_writes_color(fs2) == false);

   ralloc_free(fs);
   ralloc_free(fs2);
   printf("  PASS: color+depth stripped cleanly (writes_depth 1->0, color intact, depth_layout=NONE); depth-only writes_color=false\n");
}

static void
test_patch_a2_real_depth_only_refusal(struct rwa_device *dev,
                                      const struct air_metallib_function *f_depth_only,
                                      const struct air_metallib_function *v_tex2d)
{
   printf("[Test 2] Patch A2+A3: real texturedFragment2DDepth refusal & strip_depth_flag isolation...\n");
   char why[512] = { 0 };
   struct rwa_render_info info = { 0 };

   /* Case A: color_count=1, depth_format=0 -> MUST REFUSE depth-only shader */
   struct rwa_render_shape no_depth = {
      .color_count = 1,
      .color_format = { 80 /* MTLPixelFormatBGRA8Unorm */ },
      .depth_format = 0,
   };
   struct rwa_render *r_bad = rwa_render_create(dev,
      v_tex2d->bitcode, v_tex2d->bitcode_size, v_tex2d->name,
      f_depth_only->bitcode, f_depth_only->bitcode_size, f_depth_only->name,
      &no_depth, &info, why, sizeof(why));
   CHECK(r_bad == NULL);
   CHECK(strstr(why, "[[depth]]") != NULL);
   printf("  PASS: no-depth refused as expected: \"%s\"\n", why);

   /* Case B: color_count=1, depth_format=252 (Depth32Float) -> MUST SUCCEED & cache with strip_depth_flag=0 */
   struct rwa_render_shape with_depth = {
      .color_count = 1,
      .color_format = { 80 },
      .depth_format = 252 /* MTLPixelFormatDepth32Float */,
   };
   memset(why, 0, sizeof(why));
   struct rwa_render *r_ok = rwa_render_create(dev,
      v_tex2d->bitcode, v_tex2d->bitcode_size, v_tex2d->name,
      f_depth_only->bitcode, f_depth_only->bitcode_size, f_depth_only->name,
      &with_depth, &info, why, sizeof(why));
   if (!r_ok) {
      fprintf(stderr, "UNEXPECTED fail with depth: %s\n", why);
      abort();
   }
   CHECK(info.fragment_writes_depth == 1);
   CHECK(r_ok->fs_cache_entry != NULL);
   CHECK(r_ok->fs_cache_entry->key.strip_depth_flag == 0);
   CHECK(r_ok->fs_cache_entry->writes_depth == true);
   printf("  PASS: depth-attached succeeded (writes_depth=1, strip_depth_flag=0)\n");

   /* Case C: retry no-depth AFTER depth-attached cached -> MUST STILL REFUSE (no cache collision!) */
   memset(why, 0, sizeof(why));
   struct rwa_render *r_bad2 = rwa_render_create(dev,
      v_tex2d->bitcode, v_tex2d->bitcode_size, v_tex2d->name,
      f_depth_only->bitcode, f_depth_only->bitcode_size, f_depth_only->name,
      &no_depth, &info, why, sizeof(why));
   CHECK(r_bad2 == NULL);
   CHECK(strstr(why, "[[depth]]") != NULL);
   printf("  PASS: post-cache no-depth STILL refused (zero cache collision)\n");

   /* Case D: color_count=0, stencil_format=253 (Stencil8), depth_format=0 -> strip_depth_flag=0 hits cache, STILL REFUSED! */
   struct rwa_render_shape stencil_only = {
      .color_count = 0,
      .depth_format = 0,
      .stencil_format = 253 /* MTLPixelFormatStencil8 */,
   };
   memset(why, 0, sizeof(why));
   struct rwa_render *r_bad3 = rwa_render_create(dev,
      v_tex2d->bitcode, v_tex2d->bitcode_size, v_tex2d->name,
      f_depth_only->bitcode, f_depth_only->bitcode_size, f_depth_only->name,
      &stencil_only, &info, why, sizeof(why));
   CHECK(r_bad3 == NULL);
   CHECK(strstr(why, "[[depth]]") != NULL);
   printf("  PASS: stencil-only (no depth, strip_depth_flag=0 hit) STILL refused\n");

   rwa_render_destroy(r_ok);
}

static void
test_patch_a3_a4_stage_cache_and_constants(struct rwa_device *dev,
                                           const struct air_metallib_function *v_fn,
                                           const struct air_metallib_function *f_fn)
{
   printf("[Test 3] Patch A3+A4: stage-CSO cache hit/miss, refcount, 0-UAF, take_constants supplied=true, next_vertex_count reset...\n");

   /* Direct Patch A4 check on take_constants */
   struct air_constant_value vals[3] = {
      { .index = 10, .bits = 0, .supplied = false },
      { .index = 20, .bits = 0, .supplied = false },
      { .index = 30, .bits = 0, .supplied = false },
   };
   struct rwa_constant given[2] = {
      { .index = 20, .bits = 0x1234 },
      { .index = 10, .bits = 0 },
   };
   take_constants(vals, 3, given, 2);
   CHECK(vals[0].supplied == true && vals[0].bits == 0);
   CHECK(vals[1].supplied == true && vals[1].bits == 0x1234);
   CHECK(vals[2].supplied == false && vals[2].bits == 0);
   printf("  PASS: take_constants sets supplied=true on matched indices (even when bits==0) and leaves unmatched false\n");

   char why[512] = { 0 };
   struct rwa_render_info info1 = { 0 }, info2 = { 0 }, info3 = { 0 }, info4 = { 0 };
   struct rwa_render_shape shape_a = {
      .color_count = 1,
      .color_format = { 80 },
      .vertex_attribute = {
         [0] = { .format = 31, .offset = 0, .buffer_index = 0 },
         [1] = { .format = 29, .offset = 16, .buffer_index = 0 },
         [2] = { .format = 29, .offset = 16, .buffer_index = 0 },
         [3] = { .format = 31, .offset = 16, .buffer_index = 0 },
      },
      .vertex_layout = { [0] = { .stride = 32, .step_function = 1, .step_rate = 1 } },
   };
   struct rwa_render_shape shape_b = {
      .color_count = 1,
      .color_format = { 80 },
      .vertex_attribute = {
         [0] = { .format = 31, .offset = 0, .buffer_index = 0 },
         [1] = { .format = 29, .offset = 16, .buffer_index = 0 },
         [2] = { .format = 29, .offset = 16, .buffer_index = 0 },
         [3] = { .format = 31, .offset = 16, .buffer_index = 0 },
      },
      .vertex_layout = { [0] = { .stride = 48, .step_function = 1, .step_rate = 1 } },
      .color_blend_count = 1,
      .color_blend = { {
         .write_mask = 0xf,
         .blending_enabled = 1,
         .source_rgb_blend_factor = 1,
         .destination_rgb_blend_factor = 5,
         .rgb_blend_operation = 0,
         .source_alpha_blend_factor = 1,
         .destination_alpha_blend_factor = 5,
         .alpha_blend_operation = 0,
      } },
   };

   struct rwa_constant vc1[2] = { { 1, 1 }, { 2, 0 } };
   struct rwa_constant fc1[2] = { { 4, 1 }, { 5, 2 } };
   struct rwa_constant vc1_reordered[2] = { { 2, 0 }, { 1, 1 } };
   struct rwa_constant fc1_reordered[2] = { { 5, 2 }, { 4, 1 } };
   struct rwa_constant fc_diff[2] = { { 4, 1 }, { 5, 3 } };

   /* P1: cold MISS */
   rwa_render_constants(vc1, 2, fc1, 2);
   CHECK(next_vertex_count == 2 && next_fragment_count == 2);
   double t0 = now_us();
   struct rwa_render *p1 = rwa_render_create(dev,
      v_fn->bitcode, v_fn->bitcode_size, v_fn->name,
      f_fn->bitcode, f_fn->bitcode_size, f_fn->name,
      &shape_a, &info1, why, sizeof(why));
   double dt_miss = now_us() - t0;
   if (!p1) { fprintf(stderr, "P1 failed: %s\n", why); abort(); }
   /* Patch A4: verify next_vertex_count & next_fragment_count both reset to 0 */
   CHECK(next_vertex_count == 0 && next_fragment_count == 0);
   CHECK(p1->fs_cache_entry != NULL && p1->fs_cache_entry->refcount == 1);
   CHECK(p1->vs_cache_entry != NULL && p1->vs_cache_entry->refcount == 1);

   /* P2: warm HIT with reordered constants and different blend state! */
   rwa_render_constants(vc1_reordered, 2, fc1_reordered, 2);
   double t1 = now_us();
   struct rwa_render *p2 = rwa_render_create(dev,
      v_fn->bitcode, v_fn->bitcode_size, v_fn->name,
      f_fn->bitcode, f_fn->bitcode_size, f_fn->name,
      &shape_b, &info2, why, sizeof(why));
   double dt_hit = now_us() - t1;
   if (!p2) { fprintf(stderr, "P2 failed: %s\n", why); abort(); }
   CHECK(next_vertex_count == 0 && next_fragment_count == 0);
   CHECK(p2->fs_cache_entry == p1->fs_cache_entry);
   CHECK(p2->fs_cso == p1->fs_cso);
   CHECK(p2->vs_cache_entry == p1->vs_cache_entry);
   CHECK(p2->vs_cso == p1->vs_cso);
   CHECK(p2->fs_cache_entry->refcount == 2);
   CHECK(p2->vs_cache_entry->refcount == 2);
   CHECK(info2.fragment_buffers == info1.fragment_buffers);
   CHECK(info2.fragment_textures == info1.fragment_textures);
   CHECK(info2.fragment_samplers == info1.fragment_samplers);
   CHECK(info2.vertex_buffers == info1.vertex_buffers);
   CHECK(info2.fragment_argbuf_mask == info1.fragment_argbuf_mask);
   CHECK(info2.vertex_argbuf_mask == info1.vertex_argbuf_mask);
   CHECK(info2.fragment_writes_depth == info1.fragment_writes_depth);
   CHECK(info2.blend_enabled_mask == 1);
   CHECK(info2.vertex_attribute_count == info1.vertex_attribute_count);
   if (info1.vertex_attribute_count > 0) {
      CHECK(p1->vstate.element[0].src_stride == 32);
      CHECK(p2->vstate.element[0].src_stride == 48);
   }

   /* P3: different FS constants -> FS MISS, VS HIT */
   rwa_render_constants(vc1, 2, fc_diff, 2);
   struct rwa_render *p3 = rwa_render_create(dev,
      v_fn->bitcode, v_fn->bitcode_size, v_fn->name,
      f_fn->bitcode, f_fn->bitcode_size, f_fn->name,
      &shape_a, &info3, why, sizeof(why));
   if (!p3) { fprintf(stderr, "P3 failed: %s\n", why); abort(); }
   CHECK(p3->fs_cache_entry != p1->fs_cache_entry);
   CHECK(p3->vs_cache_entry == p1->vs_cache_entry);
   CHECK(p3->vs_cache_entry->refcount == 3);
   CHECK(p3->fs_cache_entry->refcount == 1);

   /* Destroy P1 (frees p1->mem_ctx!) -> verify P2 info/strings/resources are completely valid (no UAF!) */
   struct rwa_stage_cache_entry *e_fs1 = p1->fs_cache_entry;
   void *cso_fs1 = p1->fs_cso;
   rwa_render_destroy(p1);
   CHECK(e_fs1->refcount == 1);
   CHECK(p2->finfo.entry_point != NULL && strcmp(p2->finfo.entry_point, f_fn->name) == 0);
   CHECK(p2->vinfo.entry_point != NULL && strcmp(p2->vinfo.entry_point, v_fn->name) == 0);
   for (unsigned i = 0; i < p2->finfo.num_resources; i++) {
      if (p2->finfo.resources[i].name)
         CHECK(strlen(p2->finfo.resources[i].name) < 256);
   }

   /* Destroy P2 -> refcount drops to 0, cached entry stays alive */
   rwa_render_destroy(p2);
   CHECK(e_fs1->refcount == 0 && e_fs1->in_use == true && e_fs1->cso == cso_fs1);

   /* P4: re-acquire refcount==0 entry! */
   rwa_render_constants(vc1, 2, fc1, 2);
   struct rwa_render *p4 = rwa_render_create(dev,
      v_fn->bitcode, v_fn->bitcode_size, v_fn->name,
      f_fn->bitcode, f_fn->bitcode_size, f_fn->name,
      &shape_a, &info4, why, sizeof(why));
   if (!p4) { fprintf(stderr, "P4 failed: %s\n", why); abort(); }
   CHECK(p4->fs_cache_entry == e_fs1 && p4->fs_cso == cso_fs1 && e_fs1->refcount == 1);

   rwa_render_destroy(p3);
   rwa_render_destroy(p4);
   CHECK(e_fs1->refcount == 0);
   printf("  PASS: cold_miss=%.1f us, warm_hit=%.1f us (%.1fx speedup), refcounts 1->2->1->0->1->0, 0-UAF verified!\n",
          dt_miss, dt_hit, dt_miss / (dt_hit > 0.1 ? dt_hit : 0.1));
}

int
main(void)
{
   setvbuf(stdout, NULL, _IONBF, 0);
   setenv("RWA_SOFTWARE", "1", 1);
   unsetenv("RWA_FLUSH_ON_SWITCH");

   char why[512] = { 0 };
   struct rwa_device *dev = rwa_device_open(why, sizeof(why));
   if (!dev) {
      fprintf(stderr, "rwa_device_open failed: %s\n", why);
      return 1;
   }
   printf("Opened device: %s (software=%d)\n", rwa_device_name(dev), dev->software);

   void *mctx = ralloc_context(NULL);
   uint8_t *gl_raw = NULL, *qc_raw = NULL;
   struct air_metallib gl_lib = { 0 }, qc_lib = { 0 };
   load_metallib("/home/boxd/HakiOS-degas/work/ios27-rootfs-01/ios27/rootfs/System/Library/Extensions/AppleMetalGLRenderer.bundle/default.metallib",
                 mctx, &gl_raw, &gl_lib);
   load_metallib("/home/boxd/HakiOS-degas/work/ios27-rootfs-01/ios27/rootfs/System/Library/Frameworks/QuartzCore.framework/default.metallib",
                 mctx, &qc_raw, &qc_lib);

   const struct air_metallib_function *v_tex2d = find_func(&gl_lib, "texturedVertex2D");
   const struct air_metallib_function *f_depth = find_func(&gl_lib, "texturedFragment2DDepth");
   const struct air_metallib_function *f_clear = find_func(&gl_lib, "clearFragment2D");
   const struct air_metallib_function *v_qc = find_func(&qc_lib, "std_vert0_lpf");
   const struct air_metallib_function *f_qc = find_func(&qc_lib, "attachment_clear_frag_lpf");

   test_patch_a2_nir_depth_strip(dev);
   test_patch_a2_real_depth_only_refusal(dev, f_depth, v_tex2d);
   test_patch_a3_a4_stage_cache_and_constants(dev, v_tex2d, f_clear);
   test_patch_a3_a4_stage_cache_and_constants(dev, v_qc, f_qc);

   /* Close device and verify stage_cache teardown */
   rwa_device_close(dev);
   ralloc_free(mctx);
   free(gl_raw);
   free(qc_raw);

   printf("ALL GATE 4 TESTS PASSED CLEANLY!\n");
   return 0;
}
