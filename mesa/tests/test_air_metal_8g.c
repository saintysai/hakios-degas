/*
 * Host Softpipe + ASan Unit Test Suite for Run 8G Mesa-06:
 *   1. compute_average_luma end-to-end execution (REAL QuartzCore default.metallib,
 *      2-mip BGRA8Unorm + 1-mip rwa_texture_view, sparse buffer(0)+buffer(2) with buffer(1)=NULL,
 *      dynamic threadgroup memory tg_len[0] = 256*16).
 *   2. Dynamic threadgroup refusal & limit test (NULL, 0, legacy wrapper, > max_shared_bytes)
 *      + verification of all 5 QuartzCore luma/apl dynamic-TG compute shaders.
 *   3. rwa_texture_view test: BGRA8Unorm <-> BGRA8Unorm_sRGB reinterpretation (verified via
 *      live sRGB-decode sampling through compute_average_luma!), sub-mip read/write,
 *      and BOTH destroy orders (parent-first and view-first) with zero ASan leak/UAF.
 *   4. Per-RT MRT clear test (rwa_render_clear_mrt + rwa_render_draw color_clear_mask/colors)
 *      on 2x RGBA16Float attachments + packed formats 90..94 creation check.
 */
#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "CHECK FAILED at %s:%d: %s\n", __FILE__, __LINE__, #expr); abort(); } } while (0)
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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
#include "util/half_float.h"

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
   if (!air_metallib_parse(mem_ctx, buf, sz, lib, &err)) {
      fprintf(stderr, "air_metallib_parse(%s) failed: %s\n", path, err ? err : "?");
      abort();
   }
}

static const struct air_metallib_function *
find_func(const struct air_metallib *lib, const char *name)
{
   for (unsigned i = 0; i < lib->num_functions; i++) {
      if (lib->functions[i].name && strcmp(lib->functions[i].name, name) == 0)
         return &lib->functions[i];
   }
   fprintf(stderr, "Function not found: %s\n", name);
   abort();
}

static void
test_1_compute_average_luma_e2e(struct rwa_device *dev, const struct air_metallib *qc_lib)
{
   printf("[Test 1] compute_average_luma end-to-end (real QuartzCore bitcode + 1-mip view + sparse buffer(1)=NULL + dynamic TG)...\n");
   char why[512] = { 0 };
   const struct air_metallib_function *fn = find_func(qc_lib, "compute_average_luma");
   struct rwa_compute_info cinfo = { 0 };
   struct rwa_compute *comp = rwa_compute_create(dev, fn->bitcode, fn->bitcode_size, fn->name,
                                                 &cinfo, why, sizeof(why));
   if (!comp) {
      fprintf(stderr, "rwa_compute_create(compute_average_luma) failed: %s\n", why);
      abort();
   }
   CHECK(comp->dynamic_threadgroup == true);

   /* 2-mip 32x16 BGRA8Unorm texture:
    *   mip 0 (32x16): filled with BLACK (0, 0, 0, 255) -> proves mip 1 is sampled, not mip 0!
    *   mip 1 (16x8 = 128 texels): filled with BGRA = (64, 128, 192, 255) -> R=192/255, G=128/255, B=64/255, A=1.0
    */
   struct rwa_texture_shape ts = {
      .type = RWA_TYPE_2D,
      .pixel_format = 80, /* MTLPixelFormatBGRA8Unorm */
      .width = 32,
      .height = 16,
      .depth = 1,
      .mip_levels = 2,
      .array_length = 1,
      .sample_count = 1,
      .usage = 1 | 4, /* ShaderRead | RenderTarget */
   };
   struct rwa_texture *tex = rwa_texture_create(dev, &ts, why, sizeof(why));
   CHECK(tex != NULL);

   uint8_t mip0[32 * 16 * 4];
   for (unsigned i = 0; i < 32 * 16; i++) {
      mip0[i * 4 + 0] = 0;
      mip0[i * 4 + 1] = 0;
      mip0[i * 4 + 2] = 0;
      mip0[i * 4 + 3] = 255;
   }
   CHECK(rwa_texture_write(tex, 0, 0, NULL, NULL, mip0, 32 * 4, why, sizeof(why)) == 0);

   uint8_t mip1[16 * 8 * 4];
   for (unsigned i = 0; i < 16 * 8; i++) {
      mip1[i * 4 + 0] = 64;   /* B */
      mip1[i * 4 + 1] = 128;  /* G */
      mip1[i * 4 + 2] = 192;  /* R */
      mip1[i * 4 + 3] = 255;  /* A */
   }
   CHECK(rwa_texture_write(tex, 1, 0, NULL, NULL, mip1, 16 * 4, why, sizeof(why)) == 0);

   /* 1-mip texture view over levels:{1, 1}, slices:{0, 1} */
   struct rwa_texture *view = rwa_texture_view(tex, 80, RWA_TYPE_2D, 1, 1, 0, 1, why, sizeof(why));
   if (!view) {
      fprintf(stderr, "rwa_texture_view failed: %s\n", why);
      abort();
   }
   CHECK(view->shape.width == 16 && view->shape.height == 8 && view->shape.mip_levels == 1);

   /* buffer(0): LumaComputeUniforms = { uint16 origin_x=0, origin_y=0, max_x=16, max_y=8 } */
   struct rwa_buffer *buf0 = rwa_buffer_create(dev, 64, why, sizeof(why));
   struct rwa_buffer *buf2 = rwa_buffer_create(dev, 64, why, sizeof(why));
   CHECK(buf0 != NULL && buf2 != NULL);

   uint16_t *u = (uint16_t *)rwa_buffer_map(buf0);
   memset(u, 0, 64);
   u[0] = 0;  /* origin.x */
   u[1] = 0;  /* origin.y */
   u[2] = 16; /* max.x */
   u[3] = 8;  /* max.y */

   float *out = (float *)rwa_buffer_map(buf2);
   memset(out, 0, 64);

   /* Sparse bindings: buffer(0) + buffer(2), intentionally leaving buffer(1) == NULL! */
   struct rwa_buffer *bufs[3] = { buf0, NULL, buf2 };
   struct rwa_texture *texs[1] = { view };
   struct rwa_bindings bind = {
      .buffers = bufs,
      .buffer_count = 3,
      .textures = texs,
      .texture_count = 1,
   };
   const unsigned tg_lens[1] = { 256u * 16u };
   const unsigned groups[3] = { 1, 1, 1 };
   const unsigned group_size[3] = { 16, 16, 1 };

   int rc = rwa_dispatch_threadgroup(comp, &bind, NULL, 0, tg_lens, 1,
                                     groups, group_size, why, sizeof(why));
   if (rc != 0) {
      fprintf(stderr, "rwa_dispatch_threadgroup(compute_average_luma) failed: %s\n", why);
      abort();
   }

   float exp_r = 128.0f * (192.0f / 255.0f);
   float exp_g = 128.0f * (128.0f / 255.0f);
   float exp_b = 128.0f * (64.0f / 255.0f);
   float exp_a = 128.0f * (255.0f / 255.0f);
   printf("  compute_average_luma output float4 = (%.4f, %.4f, %.4f, %.4f) [expected (%.4f, %.4f, %.4f, %.4f)]\n",
          out[0], out[1], out[2], out[3], exp_r, exp_g, exp_b, exp_a);
   CHECK(fabsf(out[0] - exp_r) < 0.25f);
   CHECK(fabsf(out[1] - exp_g) < 0.25f);
   CHECK(fabsf(out[2] - exp_b) < 0.25f);
   CHECK(fabsf(out[3] - exp_a) < 0.25f);
   printf("  PASS: compute_average_luma produced exact non-zero float4 sum over mip-1 view with sparse buffer(1)=NULL!\n");

   rwa_buffer_destroy(buf0);
   rwa_buffer_destroy(buf2);
   rwa_texture_destroy(view);
   rwa_texture_destroy(tex);
   rwa_compute_destroy(comp);
}

static void
test_2_dynamic_tg_refusals(struct rwa_device *dev, const struct air_metallib *qc_lib)
{
   printf("[Test 2] Dynamic threadgroup refusal & limit checks + all 5 QuartzCore luma/apl compute kernels...\n");
   char why[512] = { 0 };
   const char *names[] = {
      "compute_average_luma",
      "compute_sum_luma",
      "compute_apl",
      "compute_apl_fast",
      "sum_apl_and_compute_dimming_factor",
   };
   struct rwa_compute *comp_luma = NULL;
   for (unsigned i = 0; i < ARRAY_SIZE(names); i++) {
      const struct air_metallib_function *fn = find_func(qc_lib, names[i]);
      struct rwa_compute_info cinfo = { 0 };
      struct rwa_compute *c = rwa_compute_create(dev, fn->bitcode, fn->bitcode_size, fn->name,
                                                 &cinfo, why, sizeof(why));
      if (!c) {
         fprintf(stderr, "rwa_compute_create(%s) failed: %s\n", names[i], why);
         abort();
      }
      CHECK(c->dynamic_threadgroup == true);
      if (i == 0)
         comp_luma = c;
      else
         rwa_compute_destroy(c);
   }
   printf("  PASS: all 5 QuartzCore luma/apl kernels created cleanly with dynamic_threadgroup=true\n");

   const unsigned groups[3] = { 1, 1, 1 };
   const unsigned group_size[3] = { 16, 16, 1 };

   /* Case A: NULL threadgroup_lengths */
   memset(why, 0, sizeof(why));
   int rc = rwa_dispatch_threadgroup(comp_luma, NULL, NULL, 0, NULL, 0, groups, group_size, why, sizeof(why));
   CHECK(rc == -1 && why[0] != '\0');
   printf("  PASS: NULL lengths refused: \"%s\"\n", why);

   /* Case B: tg_len[0] == 0 */
   const unsigned zero_tg[1] = { 0 };
   memset(why, 0, sizeof(why));
   rc = rwa_dispatch_threadgroup(comp_luma, NULL, NULL, 0, zero_tg, 1, groups, group_size, why, sizeof(why));
   CHECK(rc == -1 && why[0] != '\0');
   printf("  PASS: tg_len[0]==0 refused: \"%s\"\n", why);

   /* Case C: legacy rwa_dispatch_buffers */
   memset(why, 0, sizeof(why));
   rc = rwa_dispatch_buffers(comp_luma, NULL, NULL, 0, groups, group_size, why, sizeof(why));
   CHECK(rc == -1 && why[0] != '\0');
   printf("  PASS: legacy rwa_dispatch_buffers refused: \"%s\"\n", why);

   /* Case D: exceeds max_shared_bytes */
   const unsigned huge_tg[1] = { dev->max_shared_bytes + 4096u };
   memset(why, 0, sizeof(why));
   rc = rwa_dispatch_threadgroup(comp_luma, NULL, NULL, 0, huge_tg, 1, groups, group_size, why, sizeof(why));
   CHECK(rc == -1 && why[0] != '\0');
   printf("  PASS: over-limit (%u > %u) refused: \"%s\"\n", huge_tg[0], dev->max_shared_bytes, why);

   rwa_compute_destroy(comp_luma);
}

static void
test_3_texture_view_and_lifetime(struct rwa_device *dev, const struct air_metallib *qc_lib)
{
   printf("[Test 3] rwa_texture_view: BGRA8Unorm <-> BGRA8Unorm_sRGB reinterpretation, sub-mip R/W, both destroy orders...\n");
   char why[512] = { 0 };

   /* 3A. Format reinterpretation: BGRA8Unorm (80) <-> BGRA8Unorm_sRGB (81) verified via real GPU sampling! */
   struct rwa_texture_shape ts = {
      .type = RWA_TYPE_2D,
      .pixel_format = 80, /* BGRA8Unorm */
      .width = 8,
      .height = 8,
      .depth = 1,
      .mip_levels = 1,
      .array_length = 1,
      .sample_count = 1,
      .usage = 1 | 4,
   };
   struct rwa_texture *lin = rwa_texture_create(dev, &ts, why, sizeof(why));
   CHECK(lin != NULL);

   uint8_t px[8 * 8 * 4];
   for (unsigned i = 0; i < 64; i++) {
      px[i * 4 + 0] = 128; /* B */
      px[i * 4 + 1] = 128; /* G */
      px[i * 4 + 2] = 128; /* R */
      px[i * 4 + 3] = 255; /* A */
   }
   CHECK(rwa_texture_write(lin, 0, 0, NULL, NULL, px, 8 * 4, why, sizeof(why)) == 0);

   struct rwa_texture *srgb_view = rwa_texture_view(lin, 81, RWA_TYPE_2D, 0, 1, 0, 1, why, sizeof(why));
   CHECK(srgb_view != NULL);
   CHECK(srgb_view->view_format == PIPE_FORMAT_B8G8R8A8_SRGB);

   struct rwa_texture *lin_view2 = rwa_texture_view(srgb_view, 80, RWA_TYPE_2D, 0, 1, 0, 1, why, sizeof(why));
   CHECK(lin_view2 != NULL);
   CHECK(lin_view2->view_format == PIPE_FORMAT_B8G8R8A8_UNORM);

   /* Sample both lin_view2 (linear 128/255 = 0.502) and srgb_view (sRGB decode ~0.2159) with compute_average_luma! */
   const struct air_metallib_function *fn = find_func(qc_lib, "compute_average_luma");
   struct rwa_compute_info cinfo = { 0 };
   struct rwa_compute *comp = rwa_compute_create(dev, fn->bitcode, fn->bitcode_size, fn->name, &cinfo, why, sizeof(why));
   CHECK(comp != NULL);
   struct rwa_buffer *buf0 = rwa_buffer_create(dev, 64, why, sizeof(why));
   struct rwa_buffer *buf2 = rwa_buffer_create(dev, 64, why, sizeof(why));
   uint16_t *u = (uint16_t *)rwa_buffer_map(buf0);
   memset(u, 0, 64);
   u[2] = 8; u[3] = 8;
   float *out = (float *)rwa_buffer_map(buf2);

   struct rwa_buffer *bufs[3] = { buf0, NULL, buf2 };
   const unsigned tg[1] = { 16 * 16 };
   const unsigned g[3] = { 1, 1, 1 }, bs[3] = { 1, 8, 1 };

   struct rwa_texture *t_lin[1] = { lin_view2 };
   struct rwa_bindings b_lin = { .buffers = bufs, .buffer_count = 3, .textures = t_lin, .texture_count = 1 };
   memset(out, 0, 64);
   CHECK(rwa_dispatch_threadgroup(comp, &b_lin, NULL, 0, tg, 1, g, bs, why, sizeof(why)) == 0);
   float lin_r = out[0];

   struct rwa_texture *t_srgb[1] = { srgb_view };
   struct rwa_bindings b_srgb = { .buffers = bufs, .buffer_count = 3, .textures = t_srgb, .texture_count = 1 };
   memset(out, 0, 64);
   CHECK(rwa_dispatch_threadgroup(comp, &b_srgb, NULL, 0, tg, 1, g, bs, why, sizeof(why)) == 0);
   float srgb_r = out[0];

   printf("  Format reinterpret sample sum R: BGRA8Unorm=%.4f (exp ~32.125), BGRA8Unorm_sRGB=%.4f (exp ~13.815)\n",
          lin_r, srgb_r);
   CHECK(fabsf(lin_r - 64.0f * (128.0f / 255.0f)) < 0.2f);
   CHECK(fabsf(srgb_r - 64.0f * 0.21586f) < 0.25f);

   rwa_buffer_destroy(buf0);
   rwa_buffer_destroy(buf2);
   rwa_compute_destroy(comp);
   rwa_texture_destroy(lin_view2);
   rwa_texture_destroy(srgb_view);
   rwa_texture_destroy(lin);

   /* 3B. Sub-mip read/write + destroy order A (PARENT BEFORE VIEW) + destroy order B (VIEW BEFORE PARENT) */
   struct rwa_texture_shape mip_ts = {
      .type = RWA_TYPE_2D,
      .pixel_format = 80,
      .width = 16,
      .height = 16,
      .depth = 1,
      .mip_levels = 3,
      .array_length = 1,
      .sample_count = 1,
      .usage = 1 | 4,
   };
   struct rwa_texture *parentA = rwa_texture_create(dev, &mip_ts, why, sizeof(why));
   CHECK(parentA != NULL);
   uint8_t m0[16 * 16 * 4];
   memset(m0, 0x11, sizeof(m0));
   CHECK(rwa_texture_write(parentA, 0, 0, NULL, NULL, m0, 16 * 4, why, sizeof(why)) == 0);

   struct rwa_texture *viewA = rwa_texture_view(parentA, 80, RWA_TYPE_2D, 1, 2, 0, 1, why, sizeof(why));
   CHECK(viewA != NULL && viewA->shape.width == 8 && viewA->shape.height == 8 && viewA->shape.mip_levels == 2);

   uint8_t m1[8 * 8 * 4], m2[4 * 4 * 4], rb[8 * 8 * 4];
   memset(m1, 0x5A, sizeof(m1));
   memset(m2, 0xA5, sizeof(m2));
   CHECK(rwa_texture_write(viewA, 0, 0, NULL, NULL, m1, 8 * 4, why, sizeof(why)) == 0);
   CHECK(rwa_texture_write(viewA, 1, 0, NULL, NULL, m2, 4 * 4, why, sizeof(why)) == 0);

   /* Verify parent sees view's writes at mip 1 and mip 2, while mip 0 is intact */
   CHECK(rwa_texture_read(parentA, 1, 0, NULL, NULL, rb, 8 * 4, why, sizeof(why)) == 0);
   CHECK(memcmp(rb, m1, sizeof(m1)) == 0);
   CHECK(rwa_texture_read(parentA, 2, 0, NULL, NULL, rb, 4 * 4, why, sizeof(why)) == 0);
   CHECK(memcmp(rb, m2, sizeof(m2)) == 0);
   uint8_t rb0[16 * 16 * 4];
   CHECK(rwa_texture_read(parentA, 0, 0, NULL, NULL, rb0, 16 * 4, why, sizeof(why)) == 0);
   CHECK(memcmp(rb0, m0, sizeof(m0)) == 0);

   /* Destroy PARENT first, then read from surviving VIEW -> proves zero UAF! */
   rwa_texture_destroy(parentA);
   memset(rb, 0, sizeof(rb));
   CHECK(rwa_texture_read(viewA, 0, 0, NULL, NULL, rb, 8 * 4, why, sizeof(why)) == 0);
   CHECK(memcmp(rb, m1, sizeof(m1)) == 0);
   CHECK(rwa_texture_read(viewA, 1, 0, NULL, NULL, rb, 4 * 4, why, sizeof(why)) == 0);
   CHECK(memcmp(rb, m2, sizeof(m2)) == 0);
   rwa_texture_destroy(viewA);

   /* Destroy VIEW first, then read from PARENT -> proves zero UAF/leak! */
   struct rwa_texture *parentB = rwa_texture_create(dev, &mip_ts, why, sizeof(why));
   CHECK(parentB != NULL);
   struct rwa_texture *viewB = rwa_texture_view(parentB, 80, RWA_TYPE_2D, 1, 1, 0, 1, why, sizeof(why));
   CHECK(viewB != NULL);
   CHECK(rwa_texture_write(viewB, 0, 0, NULL, NULL, m1, 8 * 4, why, sizeof(why)) == 0);
   rwa_texture_destroy(viewB);
   memset(rb, 0, sizeof(rb));
   CHECK(rwa_texture_read(parentB, 1, 0, NULL, NULL, rb, 8 * 4, why, sizeof(why)) == 0);
   CHECK(memcmp(rb, m1, sizeof(m1)) == 0);

   /* Invalid view bounds/format refusal */
   CHECK(rwa_texture_view(parentB, 80, RWA_TYPE_2D, 3, 1, 0, 1, why, sizeof(why)) == NULL);
   CHECK(rwa_texture_view(parentB, 115, RWA_TYPE_2D, 0, 1, 0, 1, why, sizeof(why)) == NULL);
   rwa_texture_destroy(parentB);
   printf("  PASS: BGRA8Unorm<->sRGB reinterpretation, sub-mip R/W, parent-first & view-first destroy orders all clean!\n");
}

static void
read_rgba16f_pixel(struct rwa_texture *tex, float out[4])
{
   char why[256] = { 0 };
   uint16_t raw[8 * 8 * 4];
   memset(raw, 0, sizeof(raw));
   CHECK(rwa_texture_read(tex, 0, 0, NULL, NULL, raw, 8 * 8, why, sizeof(why)) == 0);
   /* Check center pixel (4, 4) */
   const uint16_t *p = &raw[(4 * 8 + 4) * 4];
   for (unsigned c = 0; c < 4; c++)
      out[c] = _mesa_half_to_float(p[c]);
}

static void
check_rgba(const char *label, const float got[4], float r, float g, float b, float a)
{
   if (fabsf(got[0] - r) > 0.01f || fabsf(got[1] - g) > 0.01f ||
       fabsf(got[2] - b) > 0.01f || fabsf(got[3] - a) > 0.01f) {
      fprintf(stderr, "MRT CHECK FAILED [%s]: got (%.3f, %.3f, %.3f, %.3f), expected (%.3f, %.3f, %.3f, %.3f)\n",
              label, got[0], got[1], got[2], got[3], r, g, b, a);
      abort();
   }
}

static void
test_4_mrt_clear_and_packed_formats(struct rwa_device *dev, const struct air_metallib *gl_lib)
{
   printf("[Test 4] Per-RT MRT clear (rwa_render_clear_mrt + rwa_render_draw) on 2x RGBA16Float + packed formats 90..94...\n");
   char why[512] = { 0 };

   struct rwa_texture_shape ts = {
      .type = RWA_TYPE_2D,
      .pixel_format = 115, /* MTLPixelFormatRGBA16Float */
      .width = 8,
      .height = 8,
      .depth = 1,
      .mip_levels = 1,
      .array_length = 1,
      .sample_count = 1,
      .usage = 1 | 4, /* ShaderRead | RenderTarget */
   };
   struct rwa_texture *rt0 = rwa_texture_create(dev, &ts, why, sizeof(why));
   struct rwa_texture *rt1 = rwa_texture_create(dev, &ts, why, sizeof(why));
   CHECK(rt0 != NULL && rt1 != NULL);

   struct rwa_texture *rts[2] = { rt0, rt1 };
   float p0[4], p1[4];

   /* Step 1: rwa_render_clear_mrt -> RT0 = RED, RT1 = BLUE */
   const float red_blue[2][4] = {
      { 1.0f, 0.0f, 0.0f, 1.0f },
      { 0.0f, 0.0f, 1.0f, 1.0f },
   };
   CHECK(rwa_render_clear_mrt(dev, rts, 2, (1u << 0) | (1u << 1), red_blue,
                              NULL, NULL, NULL, why, sizeof(why)) == 0);
   CHECK(rwa_finish(dev, why, sizeof(why)) == 0);
   read_rgba16f_pixel(rt0, p0);
   read_rgba16f_pixel(rt1, p1);
   check_rgba("clear_mrt step1 rt0=red", p0, 1, 0, 0, 1);
   check_rgba("clear_mrt step1 rt1=blue", p1, 0, 0, 1, 1);

   /* Step 2: rwa_render_draw with color_clear_mask = (1<<1) -> RT0 Load (STILL RED), RT1 Clear GREEN */
   const struct air_metallib_function *f_nop = find_func(gl_lib, "clearFragment00");
   struct rwa_render_shape rshape = {
      .color_count = 2,
      .color_format = { 115, 115 },
      .color_blend_count = 2,
      .color_blend = { { .write_mask = 0 }, { .write_mask = 0 } },
   };
   struct rwa_render_info rinfo = { 0 };
   struct rwa_render *pipe = rwa_render_create(dev, NULL, 0, NULL,
                                               f_nop->bitcode, f_nop->bitcode_size, f_nop->name,
                                               &rshape, &rinfo, why, sizeof(why));
   if (!pipe) {
      fprintf(stderr, "rwa_render_create(2x RGBA16Float) failed: %s\n", why);
      abort();
   }

   const float keep_green[2][4] = {
      { 0.5f, 0.5f, 0.5f, 1.0f }, /* MUST BE IGNORED since bit 0 == 0 */
      { 0.0f, 1.0f, 0.0f, 1.0f }, /* GREEN */
   };
   struct rwa_draw draw1 = {
      .color = rts,
      .color_count = 2,
      .primitive = 4, /* MTLPrimitiveTypeTriangleStrip */
      .vertex_count = 4,
      .color_clear_mask = (1u << 1),
      .color_clear_colors = keep_green,
   };
   if (rwa_render_draw(pipe, &draw1, why, sizeof(why)) != 0) {
      fprintf(stderr, "rwa_render_draw(mask=1<<1) failed: %s\n", why);
      abort();
   }
   CHECK(rwa_finish(dev, why, sizeof(why)) == 0);
   read_rgba16f_pixel(rt0, p0);
   read_rgba16f_pixel(rt1, p1);
   check_rgba("draw mask=1<<1 rt0=STILL red", p0, 1, 0, 0, 1);
   check_rgba("draw mask=1<<1 rt1=green", p1, 0, 1, 0, 1);

   /* Step 3: rwa_render_draw with color_clear_mask = (1<<0) -> RT0 Clear YELLOW, RT1 Load (STILL GREEN) */
   const float yellow_keep[2][4] = {
      { 1.0f, 1.0f, 0.0f, 1.0f }, /* YELLOW */
      { 0.5f, 0.5f, 0.5f, 1.0f }, /* MUST BE IGNORED since bit 1 == 0 */
   };
   struct rwa_draw draw2 = {
      .color = rts,
      .color_count = 2,
      .primitive = 4,
      .vertex_count = 4,
      .color_clear_mask = (1u << 0),
      .color_clear_colors = yellow_keep,
   };
   if (rwa_render_draw(pipe, &draw2, why, sizeof(why)) != 0) {
      fprintf(stderr, "rwa_render_draw(mask=1<<0) failed: %s\n", why);
      abort();
   }
   CHECK(rwa_finish(dev, why, sizeof(why)) == 0);
   read_rgba16f_pixel(rt0, p0);
   read_rgba16f_pixel(rt1, p1);
   check_rgba("draw mask=1<<0 rt0=yellow", p0, 1, 1, 0, 1);
   check_rgba("draw mask=1<<0 rt1=STILL green", p1, 0, 1, 0, 1);

   rwa_render_destroy(pipe);
   rwa_texture_destroy(rt0);
   rwa_texture_destroy(rt1);

   /* Also verify packed formats 90..94 allocate cleanly */
   const unsigned packed_fmts[] = { 90, 91, 92, 93, 94 };
   for (unsigned i = 0; i < ARRAY_SIZE(packed_fmts); i++) {
      struct rwa_texture_shape ps = {
         .type = RWA_TYPE_2D,
         .pixel_format = packed_fmts[i],
         .width = 8, .height = 8, .depth = 1,
         .mip_levels = 1, .array_length = 1, .sample_count = 1,
         .usage = 1, /* ShaderRead */
      };
      struct rwa_texture *pt = rwa_texture_create(dev, &ps, why, sizeof(why));
      if (!pt) {
         fprintf(stderr, "Packed format %u failed: %s\n", packed_fmts[i], why);
         abort();
      }
      rwa_texture_destroy(pt);
   }
   printf("  PASS: Per-RT MRT clear (RED/BLUE -> RED/GREEN -> YELLOW/GREEN) + packed formats 90..94 all verified!\n");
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
   printf("Opened device: %s (software=%d, max_shared_bytes=%u)\n",
          rwa_device_name(dev), dev->software, dev->max_shared_bytes);

   void *mctx = ralloc_context(NULL);
   uint8_t *qc_raw = NULL, *gl_raw = NULL;
   struct air_metallib qc_lib = { 0 }, gl_lib = { 0 };
   load_metallib("/home/boxd/HakiOS-degas/work/ios27-rootfs-01/ios27/rootfs/System/Library/Frameworks/QuartzCore.framework/default.metallib",
                 mctx, &qc_raw, &qc_lib);
   load_metallib("/home/boxd/HakiOS-degas/work/ios27-rootfs-01/ios27/rootfs/System/Library/Extensions/AppleMetalGLRenderer.bundle/default.metallib",
                 mctx, &gl_raw, &gl_lib);

   test_1_compute_average_luma_e2e(dev, &qc_lib);
   test_2_dynamic_tg_refusals(dev, &qc_lib);
   test_3_texture_view_and_lifetime(dev, &qc_lib);
   test_4_mrt_clear_and_packed_formats(dev, &gl_lib);

   rwa_device_close(dev);
   ralloc_free(mctx);
   free(qc_raw);
   free(gl_raw);

   printf("ALL RUN 8G SOFTPIPE+ASAN TESTS PASSED CLEANLY!\n");
   return 0;
}
