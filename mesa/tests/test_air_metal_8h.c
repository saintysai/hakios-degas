/*
 * Host Softpipe + ASan + LSan Unit Test Suite for Run 8H Mesa-07:
 *   1. Render-to-mip-level (color_levels[0] = 1 on 2-mip texture leaves mip 0 untouched,
 *      writes mip 1, refuses OOB level, and subsequent GPU sampling via rwa_texture_view
 *      at mip 1 reads the rendered color even without intermediate rwa_finish!),
 *      plus color_slices[0] = 1 on 2D_ARRAY and has_depth_level_slice (depth_level = 1).
 *   2. blend_color (MTLBlendFactorBlendColor=11, OneMinusBlendColor=12, BlendAlpha=13,
 *      OneMinusBlendAlpha=14) blending with exact draw.blend_color + cur_blend_color cache
 *      updates + NULL -> {0,0,0,0} fallback.
 *   3. Hot cur_fb persistence across consecutive draws + shared dev->quad_vbuf +
 *      RWA_STAGE_CACHE_MAX == 2048 + raster_valid CSO cache (verified via orientation-
 *      invariant Front+Back cull pair!) + clean release on rwa_finish & rwa_texture_destroy
 *      with 0 ASan/LSan leaks!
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

static uint32_t
be32_u(const uint8_t *p)
{
   return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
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

   const uint8_t *slice = buf;
   size_t ssz = sz;
   if (sz >= 8 && be32_u(buf) == 0xcafebabeu) {
      uint32_t nfat = be32_u(buf + 4);
      for (uint32_t i = 0; i < nfat; i++) {
         const uint8_t *e = buf + 8 + i * 20;
         if (be32_u(e) == 0x01000017u) {
            slice = buf + be32_u(e + 8);
            ssz = be32_u(e + 12);
            break;
         }
      }
   }

   const char *err = NULL;
   if (!air_metallib_parse(mem_ctx, slice, ssz, lib, &err)) {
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
read_rgba16f_center(struct rwa_texture *tex, float out[4])
{
   char why[256] = { 0 };
   uint16_t raw[8 * 8 * 4];
   memset(raw, 0, sizeof(raw));
   CHECK(rwa_texture_read(tex, 0, 0, NULL, NULL, raw, 8 * 8, why, sizeof(why)) == 0);
   const uint16_t *p = &raw[(4 * 8 + 4) * 4];
   for (unsigned c = 0; c < 4; c++)
      out[c] = _mesa_half_to_float(p[c]);
}

static void
check_rgba(const char *label, const float got[4], float r, float g, float b, float a, float eps)
{
   if (fabsf(got[0] - r) > eps || fabsf(got[1] - g) > eps ||
       fabsf(got[2] - b) > eps || fabsf(got[3] - a) > eps) {
      fprintf(stderr, "RGBA CHECK FAILED [%s]: got (%.4f, %.4f, %.4f, %.4f), expected (%.4f, %.4f, %.4f, %.4f)\n",
              label, got[0], got[1], got[2], got[3], r, g, b, a);
      abort();
   }
}

static void
test_1_render_to_mip_slice_depth_and_view_sample(struct rwa_device *dev,
                                                 const struct air_metallib *gl_lib,
                                                 const struct air_metallib *qc_lib)
{
   printf("[Test 1] Render-to-mip-level (color_levels[0]=1) + view sampling + color_slices + depth_level...\n");
   char why[512] = { 0 };

   const struct air_metallib_function *f_clear01 = find_func(gl_lib, "clearFragment01");
   struct rwa_render_shape shape_bgra = {
      .color_count = 1,
      .color_format = { 80 }, /* MTLPixelFormatBGRA8Unorm */
   };
   struct rwa_render_info rinfo = { 0 };
   struct rwa_render *pipe = rwa_render_create(dev, NULL, 0, NULL,
                                               f_clear01->bitcode, f_clear01->bitcode_size, f_clear01->name,
                                               &shape_bgra, &rinfo, why, sizeof(why));
   if (!pipe) {
      fprintf(stderr, "rwa_render_create(clearFragment01) failed: %s\n", why);
      abort();
   }

   /* 2-mip 16x16 BGRA8Unorm texture */
   struct rwa_texture_shape ts = {
      .type = RWA_TYPE_2D,
      .pixel_format = 80,
      .width = 16,
      .height = 16,
      .depth = 1,
      .mip_levels = 2,
      .array_length = 1,
      .sample_count = 1,
      .usage = 1 | 4, /* ShaderRead | RenderTarget */
   };
   struct rwa_texture *tex = rwa_texture_create(dev, &ts, why, sizeof(why));
   CHECK(tex != NULL);

   uint8_t mip0_sentinel[16 * 16 * 4];
   for (unsigned i = 0; i < 16 * 16; i++) {
      mip0_sentinel[i * 4 + 0] = 20;  /* B */
      mip0_sentinel[i * 4 + 1] = 40;  /* G */
      mip0_sentinel[i * 4 + 2] = 200; /* R */
      mip0_sentinel[i * 4 + 3] = 255; /* A */
   }
   uint8_t mip1_zero[8 * 8 * 4];
   memset(mip1_zero, 0, sizeof(mip1_zero));
   CHECK(rwa_texture_write(tex, 0, 0, NULL, NULL, mip0_sentinel, 16 * 4, why, sizeof(why)) == 0);
   CHECK(rwa_texture_write(tex, 1, 0, NULL, NULL, mip1_zero, 8 * 4, why, sizeof(why)) == 0);

   /* ClearFragmentInput at [[buffer(14)]]: float4 = (0.25, 0.50, 0.75, 1.00) */
   struct rwa_buffer *buf14 = rwa_buffer_create(dev, 64, why, sizeof(why));
   CHECK(buf14 != NULL);
   float *cf = (float *)rwa_buffer_map(buf14);
   memset(cf, 0, 64);
   cf[0] = 0.25f;
   cf[1] = 0.50f;
   cf[2] = 0.75f;
   cf[3] = 1.00f;

   struct rwa_buffer *fbufs[15] = { 0 };
   fbufs[14] = buf14;
   struct rwa_texture *rts[1] = { tex };

   /* OOB mip level 2 must be cleanly refused */
   const unsigned oob_lvl[1] = { 2 };
   struct rwa_draw draw_oob = {
      .color = rts,
      .color_count = 1,
      .fragment = { .buffers = fbufs, .buffer_count = 15 },
      .primitive = 4, /* TriangleStrip */
      .vertex_count = 4,
      .color_levels = oob_lvl,
   };
   memset(why, 0, sizeof(why));
   CHECK(rwa_render_draw(pipe, &draw_oob, why, sizeof(why)) == -1 && why[0] != '\0');
   printf("  PASS: OOB color_levels[0]=2 refused cleanly: \"%s\"\n", why);

   /* Render into mip 1 (8x8) */
   const unsigned lvl1[1] = { 1 };
   struct rwa_draw draw_mip1 = {
      .color = rts,
      .color_count = 1,
      .fragment = { .buffers = fbufs, .buffer_count = 15 },
      .primitive = 4,
      .vertex_count = 4,
      .color_levels = lvl1,
   };
   if (rwa_render_draw(pipe, &draw_mip1, why, sizeof(why)) != 0) {
      fprintf(stderr, "rwa_render_draw(mip 1) failed: %s\n", why);
      abort();
   }
   CHECK(dev->cur_fb_valid == true);
   CHECK(dev->cur_fb.width == 8 && dev->cur_fb.height == 8);
   CHECK(dev->cur_fb.cbufs[0].level == 1);

   /* Sample mip 1 via rwa_texture_view using compute_average_luma WITHOUT intermediate rwa_finish! */
   struct rwa_texture *view_mip1 = rwa_texture_view(tex, 80, RWA_TYPE_2D, 1, 1, 0, 1, why, sizeof(why));
   CHECK(view_mip1 != NULL && view_mip1->shape.width == 8 && view_mip1->shape.height == 8);

   const struct air_metallib_function *fn_luma = find_func(qc_lib, "compute_average_luma");
   struct rwa_compute_info cinfo = { 0 };
   struct rwa_compute *comp = rwa_compute_create(dev, fn_luma->bitcode, fn_luma->bitcode_size,
                                                 fn_luma->name, &cinfo, why, sizeof(why));
   CHECK(comp != NULL);
   struct rwa_buffer *cbuf0 = rwa_buffer_create(dev, 64, why, sizeof(why));
   struct rwa_buffer *cbuf2 = rwa_buffer_create(dev, 64, why, sizeof(why));
   CHECK(cbuf0 != NULL && cbuf2 != NULL);
   uint16_t *lu = (uint16_t *)rwa_buffer_map(cbuf0);
   memset(lu, 0, 64);
   lu[2] = 8; lu[3] = 8;
   float *lout = (float *)rwa_buffer_map(cbuf2);
   memset(lout, 0, 64);

   struct rwa_buffer *cbufs[3] = { cbuf0, NULL, cbuf2 };
   struct rwa_texture *ctexs[1] = { view_mip1 };
   struct rwa_bindings cbind = {
      .buffers = cbufs, .buffer_count = 3,
      .textures = ctexs, .texture_count = 1,
   };
   const unsigned tg[1] = { 16 * 16 };
   const unsigned g[3] = { 1, 1, 1 }, bs[3] = { 1, 8, 1 };
   CHECK(rwa_dispatch_threadgroup(comp, &cbind, NULL, 0, tg, 1, g, bs, why, sizeof(why)) == 0);
   printf("  Mip-1 view GPU sample sum = (%.3f, %.3f, %.3f, %.3f) [expected ~(16.0, 32.0, 48.0, 64.0)]\n",
          lout[0], lout[1], lout[2], lout[3]);
   CHECK(fabsf(lout[0] - 64.0f * 0.25f) < 0.35f);
   CHECK(fabsf(lout[1] - 64.0f * 0.50f) < 0.35f);
   CHECK(fabsf(lout[2] - 64.0f * 0.75f) < 0.35f);
   CHECK(fabsf(lout[3] - 64.0f * 1.00f) < 0.35f);

   /* Verify mip 0 is 100% untouched byte-for-byte, and mip 1 has rendered BGRA */
   uint8_t rb0[16 * 16 * 4], rb1[8 * 8 * 4];
   CHECK(rwa_texture_read(tex, 0, 0, NULL, NULL, rb0, 16 * 4, why, sizeof(why)) == 0);
   CHECK(memcmp(rb0, mip0_sentinel, sizeof(mip0_sentinel)) == 0);
   CHECK(rwa_texture_read(tex, 1, 0, NULL, NULL, rb1, 8 * 4, why, sizeof(why)) == 0);
   for (unsigned i = 0; i < 8 * 8; i++) {
      CHECK(abs((int)rb1[i * 4 + 0] - 191) <= 1); /* B = 0.75 * 255 */
      CHECK(abs((int)rb1[i * 4 + 1] - 128) <= 1); /* G = 0.50 * 255 */
      CHECK(abs((int)rb1[i * 4 + 2] - 64)  <= 1); /* R = 0.25 * 255 */
      CHECK(rb1[i * 4 + 3] == 255);               /* A = 1.00 * 255 */
   }

   /* Test color_slices[0] = 1 on a 2-slice 2D_ARRAY texture */
   struct rwa_texture_shape arr_ts = {
      .type = RWA_TYPE_2D_ARRAY,
      .pixel_format = 80,
      .width = 8, .height = 8, .depth = 1,
      .mip_levels = 1, .array_length = 2, .sample_count = 1,
      .usage = 1 | 4,
   };
   struct rwa_texture *arr_tex = rwa_texture_create(dev, &arr_ts, why, sizeof(why));
   CHECK(arr_tex != NULL);
   uint8_t s0_sent[8 * 8 * 4];
   memset(s0_sent, 0x33, sizeof(s0_sent));
   CHECK(rwa_texture_write(arr_tex, 0, 0, NULL, NULL, s0_sent, 8 * 4, why, sizeof(why)) == 0);
   CHECK(rwa_texture_write(arr_tex, 0, 1, NULL, NULL, mip1_zero, 8 * 4, why, sizeof(why)) == 0);

   struct rwa_texture *arr_rts[1] = { arr_tex };
   const unsigned oob_slice[1] = { 2 }, slice1[1] = { 1 };
   struct rwa_draw draw_slice = {
      .color = arr_rts, .color_count = 1,
      .fragment = { .buffers = fbufs, .buffer_count = 15 },
      .primitive = 4, .vertex_count = 4,
      .color_slices = oob_slice,
   };
   CHECK(rwa_render_draw(pipe, &draw_slice, why, sizeof(why)) == -1);
   draw_slice.color_slices = slice1;
   CHECK(rwa_render_draw(pipe, &draw_slice, why, sizeof(why)) == 0);
   CHECK(rwa_finish(dev, why, sizeof(why)) == 0);
   uint8_t rbs0[8 * 8 * 4], rbs1[8 * 8 * 4];
   CHECK(rwa_texture_read(arr_tex, 0, 0, NULL, NULL, rbs0, 8 * 4, why, sizeof(why)) == 0);
   CHECK(memcmp(rbs0, s0_sent, sizeof(s0_sent)) == 0);
   CHECK(rwa_texture_read(arr_tex, 0, 1, NULL, NULL, rbs1, 8 * 4, why, sizeof(why)) == 0);
   CHECK(abs((int)rbs1[0] - 191) <= 1 && abs((int)rbs1[2] - 64) <= 1);

   /* Test has_depth_level_slice (depth_level = 1) on 2-mip Depth32Float (252) */
   struct rwa_texture_shape dts = ts;
   dts.pixel_format = 252; /* MTLPixelFormatDepth32Float */
   dts.usage = 4;
   struct rwa_texture *dtex = rwa_texture_create(dev, &dts, why, sizeof(why));
   CHECK(dtex != NULL);
   struct rwa_render_shape shape_bgra_d = {
      .color_count = 1,
      .color_format = { 80 },
      .depth_format = 252,
   };
   struct rwa_render *pipe_d = rwa_render_create(dev, NULL, 0, NULL,
                                                 f_clear01->bitcode, f_clear01->bitcode_size, f_clear01->name,
                                                 &shape_bgra_d, &rinfo, why, sizeof(why));
   CHECK(pipe_d != NULL);
   struct rwa_draw draw_depth_mip = {
      .color = rts, .color_count = 1,
      .depth = dtex,
      .fragment = { .buffers = fbufs, .buffer_count = 15 },
      .primitive = 4, .vertex_count = 4,
      .color_levels = lvl1,
      .has_depth_level_slice = 1,
      .depth_level = 2, /* OOB */
   };
   CHECK(rwa_render_draw(pipe_d, &draw_depth_mip, why, sizeof(why)) == -1);
   draw_depth_mip.depth_level = 1;
   CHECK(rwa_render_draw(pipe_d, &draw_depth_mip, why, sizeof(why)) == 0);
   CHECK(rwa_finish(dev, why, sizeof(why)) == 0);

   rwa_render_destroy(pipe_d);
   rwa_texture_destroy(dtex);
   rwa_texture_destroy(arr_tex);
   rwa_buffer_destroy(cbuf0);
   rwa_buffer_destroy(cbuf2);
   rwa_compute_destroy(comp);
   rwa_texture_destroy(view_mip1);
   rwa_texture_destroy(tex);
   rwa_buffer_destroy(buf14);
   rwa_render_destroy(pipe);
   printf("  PASS: Render-to-mip-1 (mip 0 untouched + GPU view sampling), color_slices=1, and depth_level=1 verified!\n");
}

static void
test_2_blend_color_factors(struct rwa_device *dev, const struct air_metallib *gl_lib)
{
   printf("[Test 2] blend_color (MTLBlendFactorBlendColor=11..OneMinusBlendAlpha=14) & cur_blend_color cache...\n");
   char why[512] = { 0 };

   const struct air_metallib_function *f_clear01 = find_func(gl_lib, "clearFragment01");
   struct rwa_render_shape shape = {
      .color_count = 1,
      .color_format = { 115 }, /* RGBA16Float */
      .color_blend_count = 1,
      .color_blend = {
         {
            .blending_enabled = 1,
            .rgb_blend_operation = 0,          /* Add */
            .alpha_blend_operation = 0,        /* Add */
            .source_rgb_blend_factor = 11,     /* MTLBlendFactorBlendColor */
            .destination_rgb_blend_factor = 12,/* MTLBlendFactorOneMinusBlendColor */
            .source_alpha_blend_factor = 13,   /* MTLBlendFactorBlendAlpha */
            .destination_alpha_blend_factor = 14, /* MTLBlendFactorOneMinusBlendAlpha */
            .write_mask = 0xf,
         },
      },
   };
   struct rwa_render_info rinfo = { 0 };
   struct rwa_render *pipe = rwa_render_create(dev, NULL, 0, NULL,
                                               f_clear01->bitcode, f_clear01->bitcode_size, f_clear01->name,
                                               &shape, &rinfo, why, sizeof(why));
   if (!pipe) {
      fprintf(stderr, "rwa_render_create(BlendColor) failed: %s\n", why);
      abort();
   }
   CHECK(rinfo.blend_enabled_mask == 1);

   struct rwa_texture_shape ts = {
      .type = RWA_TYPE_2D, .pixel_format = 115,
      .width = 8, .height = 8, .depth = 1,
      .mip_levels = 1, .array_length = 1, .sample_count = 1,
      .usage = 1 | 4,
   };
   struct rwa_texture *rt = rwa_texture_create(dev, &ts, why, sizeof(why));
   CHECK(rt != NULL);
   struct rwa_texture *rts[1] = { rt };

   const float init_clear[1][4] = { { 0.20f, 0.40f, 0.80f, 0.50f } };
   CHECK(rwa_render_clear_mrt(dev, rts, 1, 1u, init_clear, NULL, NULL, NULL, why, sizeof(why)) == 0);

   struct rwa_buffer *buf14 = rwa_buffer_create(dev, 64, why, sizeof(why));
   CHECK(buf14 != NULL);
   float *src = (float *)rwa_buffer_map(buf14);
   memset(src, 0, 64);
   struct rwa_buffer *fbufs[15] = { 0 };
   fbufs[14] = buf14;

   /* Draw 1: src=(1.0, 0.5, 0.0, 1.0), bc1=(0.25, 0.75, 0.50, 0.60) */
   src[0] = 1.00f; src[1] = 0.50f; src[2] = 0.00f; src[3] = 1.00f;
   const float bc1[4] = { 0.25f, 0.75f, 0.50f, 0.60f };
   struct rwa_draw d = {
      .color = rts, .color_count = 1,
      .fragment = { .buffers = fbufs, .buffer_count = 15 },
      .primitive = 4, .vertex_count = 4,
      .blend_color = bc1,
   };
   CHECK(rwa_render_draw(pipe, &d, why, sizeof(why)) == 0);
   CHECK(dev->cur_blend_color_valid == true);
   CHECK(rwa_finish(dev, why, sizeof(why)) == 0);
   float px[4];
   read_rgba16f_center(rt, px);
   check_rgba("blend_color draw1", px, 0.400f, 0.475f, 0.400f, 0.800f, 0.006f);

   /* Draw 2: updated blend_color bc2=(0.50, 0.00, 1.00, 0.50), src=(0.80, 0.20, 0.60, 0.25) */
   src[0] = 0.80f; src[1] = 0.20f; src[2] = 0.60f; src[3] = 0.25f;
   const float bc2[4] = { 0.50f, 0.00f, 1.00f, 0.50f };
   d.blend_color = bc2;
   CHECK(rwa_render_draw(pipe, &d, why, sizeof(why)) == 0);
   CHECK(rwa_finish(dev, why, sizeof(why)) == 0);
   read_rgba16f_center(rt, px);
   check_rgba("blend_color draw2", px, 0.600f, 0.475f, 0.600f, 0.525f, 0.006f);

   /* Draw 3: NULL blend_color -> {0,0,0,0} -> preserves dst! */
   src[0] = 1.00f; src[1] = 1.00f; src[2] = 1.00f; src[3] = 1.00f;
   d.blend_color = NULL;
   CHECK(rwa_render_draw(pipe, &d, why, sizeof(why)) == 0);
   CHECK(dev->cur_blend_color.color[0] == 0.0f && dev->cur_blend_color.color[3] == 0.0f);
   CHECK(rwa_finish(dev, why, sizeof(why)) == 0);
   read_rgba16f_center(rt, px);
   check_rgba("blend_color NULL={0,0,0,0}", px, 0.600f, 0.475f, 0.600f, 0.525f, 0.006f);

   rwa_buffer_destroy(buf14);
   rwa_texture_destroy(rt);
   rwa_render_destroy(pipe);
   printf("  PASS: blend_color (factors 11..14) + cur_blend_color cache + NULL fallback verified!\n");
}

static void
test_3_hot_cur_fb_raster_cache_and_clean_release(struct rwa_device *dev, const struct air_metallib *gl_lib)
{
   printf("[Test 3] Hot cur_fb persistence, shared quad_vbuf, stage_cache=2048, raster_valid CSO cache & clean release...\n");
   char why[512] = { 0 };

   CHECK(RWA_STAGE_CACHE_MAX == 2048);
   CHECK(dev->quad_vbuf != NULL);

   const struct air_metallib_function *f_clear01 = find_func(gl_lib, "clearFragment01");
   struct rwa_render_shape shape_add = {
      .color_count = 1,
      .color_format = { 115 }, /* RGBA16Float */
      .color_blend_count = 1,
      .color_blend = {
         {
            .blending_enabled = 1,
            .rgb_blend_operation = 0,
            .alpha_blend_operation = 0,
            .source_rgb_blend_factor = 1,      /* One */
            .destination_rgb_blend_factor = 1, /* One */
            .source_alpha_blend_factor = 1,    /* One */
            .destination_alpha_blend_factor = 1,/* One */
            .write_mask = 0xf,
         },
      },
   };
   struct rwa_render_info rinfo = { 0 };
   struct rwa_render *pipe = rwa_render_create(dev, NULL, 0, NULL,
                                               f_clear01->bitcode, f_clear01->bitcode_size, f_clear01->name,
                                               &shape_add, &rinfo, why, sizeof(why));
   CHECK(pipe != NULL);

   struct rwa_texture_shape ts = {
      .type = RWA_TYPE_2D, .pixel_format = 115,
      .width = 8, .height = 8, .depth = 1,
      .mip_levels = 1, .array_length = 1, .sample_count = 1,
      .usage = 1 | 4,
   };
   struct rwa_texture *tex = rwa_texture_create(dev, &ts, why, sizeof(why));
   CHECK(tex != NULL);
   struct rwa_texture *rts[1] = { tex };

   const float zero_clear[1][4] = { { 0.0f, 0.0f, 0.0f, 0.0f } };
   CHECK(rwa_render_clear_mrt(dev, rts, 1, 1u, zero_clear, NULL, NULL, NULL, why, sizeof(why)) == 0);
   CHECK(dev->cur_fb_valid == false);

   struct rwa_buffer *buf14 = rwa_buffer_create(dev, 64, why, sizeof(why));
   CHECK(buf14 != NULL);
   float *src = (float *)rwa_buffer_map(buf14);
   memset(src, 0, 64);
   src[0] = 0.125f; src[1] = 0.250f; src[2] = 0.0625f; src[3] = 0.250f;
   struct rwa_buffer *fbufs[15] = { 0 };
   fbufs[14] = buf14;

   /* 4 consecutive draws to the same FBO without intermediate rwa_finish */
   for (unsigned k = 0; k < 4; k++) {
      struct rwa_draw d = {
         .color = rts, .color_count = 1,
         .fragment = { .buffers = fbufs, .buffer_count = 15 },
         .primitive = 4, .vertex_count = 4,
         .raster_valid = (k >= 1) ? 1u : 0u,
         .cull_mode = 0, /* None */
         .depth_clip_clamp = 1,
         .depth_bias = 0.5f,
         .depth_slope_scale = 1.0f,
      };
      CHECK(rwa_render_draw(pipe, &d, why, sizeof(why)) == 0);
      CHECK(dev->cur_fb_valid == true);
      CHECK(dev->cur_fb.cbufs[0].texture == tex->res);
   }

   /* Verify rast_cache allocated only 1 CSO for the 3 identical raster_valid=1 draws */
   unsigned rast_entries = 0;
   for (unsigned i = 0; i < ARRAY_SIZE(dev->rast_cache); i++)
      if (dev->rast_cache[i].in_use)
         rast_entries++;
   CHECK(rast_entries == 1);

   /* Orientation-invariant Front (1) + Back (2) cull pair: must add src EXACTLY ONCE (5x total)! */
   for (unsigned cm = 1; cm <= 2; cm++) {
      struct rwa_draw dc = {
         .color = rts, .color_count = 1,
         .fragment = { .buffers = fbufs, .buffer_count = 15 },
         .primitive = 4, .vertex_count = 4,
         .raster_valid = 1,
         .cull_mode = cm,
         .front_ccw = 1,
      };
      CHECK(rwa_render_draw(pipe, &dc, why, sizeof(why)) == 0);
      CHECK(dev->cur_fb_valid == true && dev->cur_fb.cbufs[0].texture == tex->res);
   }

   /* rwa_finish must unbind cur_fb cleanly */
   CHECK(rwa_finish(dev, why, sizeof(why)) == 0);
   CHECK(dev->cur_fb_valid == false && dev->cur_fb.nr_cbufs == 0 && dev->cur_fb.cbufs[0].texture == NULL);

   float px[4];
   read_rgba16f_center(tex, px);
   check_rgba("hot cur_fb 4x + front/back cull 1x = 5x", px,
              5.0f * 0.125f, 5.0f * 0.250f, 5.0f * 0.0625f, 5.0f * 0.250f, 0.008f);

   /* Re-bind tex into hot cur_fb, then destroy tex while hot -> must release cur_fb with 0 UAF/leaks! */
   struct rwa_draw d_hot = {
      .color = rts, .color_count = 1,
      .fragment = { .buffers = fbufs, .buffer_count = 15 },
      .primitive = 4, .vertex_count = 4,
   };
   CHECK(rwa_render_draw(pipe, &d_hot, why, sizeof(why)) == 0);
   CHECK(dev->cur_fb_valid == true && dev->cur_fb.cbufs[0].texture == tex->res);

   rwa_texture_destroy(tex);
   CHECK(dev->cur_fb_valid == false && dev->cur_fb.cbufs[0].texture == NULL);

   rwa_buffer_destroy(buf14);
   rwa_render_destroy(pipe);
   printf("  PASS: Hot cur_fb persistence (6 draws), rast_cache CSO hit + live culling, and clean release on finish & texture_destroy verified!\n");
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
   uint8_t *qc_raw = NULL, *gl_raw = NULL;
   struct air_metallib qc_lib = { 0 }, gl_lib = { 0 };
   load_metallib("/home/boxd/HakiOS-degas/work/ios27-rootfs-01/ios27/rootfs/System/Library/Frameworks/QuartzCore.framework/default.metallib",
                 mctx, &qc_raw, &qc_lib);
   load_metallib("/home/boxd/HakiOS-degas/work/ios27-rootfs-01/ios27/rootfs/System/Library/Extensions/AppleMetalGLRenderer.bundle/default.metallib",
                 mctx, &gl_raw, &gl_lib);

   test_1_render_to_mip_slice_depth_and_view_sample(dev, &gl_lib, &qc_lib);
   test_2_blend_color_factors(dev, &gl_lib);
   test_3_hot_cur_fb_raster_cache_and_clean_release(dev, &gl_lib);

   rwa_device_close(dev);
   ralloc_free(mctx);
   free(qc_raw);
   free(gl_raw);

   printf("ALL RUN 8H SOFTPIPE+ASAN+LSAN TESTS PASSED CLEANLY!\n");
   return 0;
}
