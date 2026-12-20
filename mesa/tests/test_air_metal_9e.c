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

static uint32_t be32_u(const uint8_t *p) {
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
   CHECK(buf && fread(buf, 1, sz, fp) == sz);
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
   for (unsigned i = 0; i < lib->num_functions; i++)
      if (lib->functions[i].name && strcmp(lib->functions[i].name, name) == 0)
         return &lib->functions[i];
   fprintf(stderr, "Function not found: %s\n", name);
   abort();
}

static bool (*orig_is_fmt_supported)(struct pipe_screen *, enum pipe_format,
                                     enum pipe_texture_target, unsigned, unsigned, unsigned);
static bool
valhall_quirk_is_format_supported(struct pipe_screen *screen, enum pipe_format format,
                                  enum pipe_texture_target target, unsigned sc, unsigned ssc,
                                  unsigned bind)
{
   if (format == PIPE_FORMAT_A8_UNORM && (bind & PIPE_BIND_SHADER_IMAGE))
      return false;
   if (format == PIPE_FORMAT_S8_UINT && (bind & PIPE_BIND_DEPTH_STENCIL))
      return false;
   return orig_is_fmt_supported(screen, format, target, sc, ssc, bind);
}

int main(void)
{
   setvbuf(stdout, NULL, _IONBF, 0);
   setenv("RWA_SOFTWARE", "1", 1);
   char why[512] = "";
   struct rwa_device *dev = rwa_device_open(why, sizeof(why));
   CHECK(dev != NULL);

   /* Hook Valhall v11 format quirks on softpipe screen */
   orig_is_fmt_supported = dev->screen->is_format_supported;
   dev->screen->is_format_supported = valhall_quirk_is_format_supported;

   /* Test 1: MTLPixelFormatA8Unorm (1) with usage == 0 (Valhall no-SHADER_IMAGE fallback) */
   struct rwa_texture_shape a8s = {
      .type = 2, .width = 8, .height = 8, .depth = 1, .pixel_format = 1, .usage = 0,
   };
   struct rwa_texture *a8 = rwa_texture_create(dev, &a8s, why, sizeof(why));
   if (!a8) { fprintf(stderr, "a8 failed: %s\n", why); abort(); }
   uint8_t a8_in[64];
   memset(a8_in, 0xCC, sizeof(a8_in));
   CHECK(rwa_texture_write(a8, 0, 0, NULL, NULL, a8_in, 8, why, sizeof(why)) == 0);
   uint8_t a8_out[64] = {0};
   CHECK(rwa_texture_read(a8, 0, 0, NULL, NULL, a8_out, 8, why, sizeof(why)) == 0);
   CHECK(memcmp(a8_in, a8_out, sizeof(a8_in)) == 0);

   /* Test 2: rwa_texture_set_swizzle */
   CHECK(rwa_texture_set_swizzle(a8, 0, 0, 0, 5) == 0);
   CHECK(a8->has_swizzle == true);
   CHECK(a8->swizzle[0] == PIPE_SWIZZLE_0 && a8->swizzle[3] == PIPE_SWIZZLE_W);
   CHECK(rwa_texture_set_swizzle(a8, 2, 3, 4, 5) == 0);
   CHECK(a8->has_swizzle == false);
   CHECK(rwa_texture_set_swizzle(NULL, 0, 0, 0, 0) != 0);
   rwa_texture_destroy(a8);
   printf("[PASS] Test 1 & 2: A8Unorm (Valhall no-SHADER_IMAGE fallback) + rwa_texture_set_swizzle\n");

   /* Test 3: MTLPixelFormatStencil8 (253) Valhall Z24S8 fallback + rwa_depth_read guard */
   struct rwa_texture_shape s8s = {
      .type = 2, .width = 16, .height = 16, .depth = 1, .pixel_format = 253, .usage = 4,
   };
   struct rwa_texture *s8 = rwa_texture_create(dev, &s8s, why, sizeof(why));
   if (!s8) { fprintf(stderr, "s8 failed: %s\n", why); abort(); }
   CHECK(s8->shape.pixel_format == 253);
   CHECK(s8->res->format == PIPE_FORMAT_Z24_UNORM_S8_UINT);
   float tmp_d[16 * 16];
   CHECK(rwa_depth_read(s8, 0, 0, NULL, NULL, tmp_d, NULL, why, sizeof(why)) != 0);
   printf("[PASS] Test 3: Stencil8 (253) Z24S8 Valhall fallback + depth_read guard\n");

   /* Test 4: REAL QuartzCore CAShapeLayer sparse MRT {80, 0, 25} + draw with color[1]=NULL! */
   void *mctx = ralloc_context(NULL);
   uint8_t *qc_raw = NULL, *gl_raw = NULL;
   struct air_metallib qc_lib = { 0 }, gl_lib = { 0 };
   load_metallib("/home/boxd/HakiOS-degas/work/ios27-rootfs-01/ios27/rootfs/System/Library/Frameworks/QuartzCore.framework/default.metallib",
                 mctx, &qc_raw, &qc_lib);
   load_metallib("/home/boxd/HakiOS-degas/work/ios27-rootfs-01/ios27/rootfs/System/Library/Extensions/AppleMetalGLRenderer.bundle/default.metallib",
                 mctx, &gl_raw, &gl_lib);
   const struct air_metallib_function *fn_clear = find_func(&qc_lib, "path_clear_frag_lph");
   const struct air_metallib_function *fn_c0 = find_func(&gl_lib, "clearFragment01");
   printf("Loaded REAL QuartzCore path_clear_frag_lph (%zu B) + GL clearFragment01 (%zu B)\n",
          fn_clear->bitcode_size, fn_c0->bitcode_size);

   struct rwa_texture_shape rt0s = { .type = 2, .width = 16, .height = 16, .depth = 1, .pixel_format = 80, .usage = 4 };
   struct rwa_texture_shape rt2s = { .type = 2, .width = 16, .height = 16, .depth = 1, .pixel_format = 25, .usage = 4 };
   struct rwa_texture *rt0 = rwa_texture_create(dev, &rt0s, why, sizeof(why));
   struct rwa_texture *rt2 = rwa_texture_create(dev, &rt2s, why, sizeof(why));
   CHECK(rt0 && rt2);

   uint16_t rt2_init[16 * 16];
   for (int i = 0; i < 256; i++) rt2_init[i] = 0x3C00; /* 1.0h */
   CHECK(rwa_texture_write(rt2, 0, 0, NULL, NULL, rt2_init, 32, why, sizeof(why)) == 0);

   struct rwa_render_shape pshape = { 0 };
   pshape.color_count = 3;
   pshape.color_format[0] = 80;
   pshape.color_format[1] = 0;   /* MTLPixelFormatInvalid — previously HARD-REJECTED! */
   pshape.color_format[2] = 25;  /* R16Float coverage buffer [[color(2)]] */
   pshape.color_blend_count = 3;
   pshape.color_blend[0].write_mask = 0x0;
   pshape.color_blend[1].write_mask = 0x0;
   pshape.color_blend[2].write_mask = 0xF;
   pshape.stencil_format = 253;
   pshape.sample_count = 1;

   struct rwa_render_info rinfo = { 0 };
   struct rwa_render *pipe_sparse = rwa_render_create(dev, NULL, 0, NULL,
                                                      fn_clear->bitcode, fn_clear->bitcode_size, fn_clear->name,
                                                      &pshape, &rinfo, why, sizeof(why));
   if (!pipe_sparse) { fprintf(stderr, "Sparse MRT pipeline failed: %s\n", why); abort(); }

   struct rwa_texture *cols[3] = { rt0, NULL, rt2 };
   struct rwa_draw d = { 0 };
   d.color = cols;
   d.color_count = 3;
   d.depth = s8;
   d.primitive = 3;
   d.vertex_count = 3;
   if (rwa_render_draw(pipe_sparse, &d, why, sizeof(why)) != 0) {
      fprintf(stderr, "Sparse MRT draw failed: %s\n", why);
      abort();
   }
   CHECK(rwa_finish(dev, why, sizeof(why)) == 0);

   uint16_t rt2_after[16 * 16];
   CHECK(rwa_texture_read(rt2, 0, 0, NULL, NULL, rt2_after, 32, why, sizeof(why)) == 0);
   CHECK(rt2_after[8 * 16 + 8] == 0x0000);
   printf("[PASS] Test 4: Real QuartzCore path_clear_frag_lph sparse MRT {80, 0, 25} + Stencil8 cleared [[color(2)]] from 1.0h -> 0.0h!\n");

   /* Test 5: Subset pipeline (color_count = 1, {80}) drawn into sparse 3-RT pass {rt0, NULL, rt2} */
   struct rwa_render_shape sub_shape = { 0 };
   sub_shape.color_count = 1;
   sub_shape.color_format[0] = 80;
   sub_shape.color_blend_count = 1;
   sub_shape.color_blend[0].write_mask = 0xF;
   sub_shape.stencil_format = 253;
   sub_shape.sample_count = 1;
   struct rwa_render *pipe_sub = rwa_render_create(dev, NULL, 0, NULL,
                                                   fn_c0->bitcode, fn_c0->bitcode_size, fn_c0->name,
                                                   &sub_shape, &rinfo, why, sizeof(why));
   if (!pipe_sub) { fprintf(stderr, "Subset pipeline failed: %s\n", why); abort(); }
   CHECK(rwa_texture_write(rt2, 0, 0, NULL, NULL, rt2_init, 32, why, sizeof(why)) == 0);
   float clear_col[4] = { 0.25f, 0.5f, 0.75f, 1.0f };
   struct rwa_buffer *ub = rwa_buffer_create(dev, 64, why, sizeof(why));
   CHECK(ub);
   memcpy(rwa_buffer_map(ub), clear_col, sizeof(clear_col));
   struct rwa_buffer *fb[15] = { 0 };
   fb[14] = ub;
   d.fragment.buffers = fb;
   d.fragment.buffer_count = 15;
   if (rwa_render_draw(pipe_sub, &d, why, sizeof(why)) != 0) {
      fprintf(stderr, "Subset draw into 3-RT sparse pass failed: %s\n", why);
      abort();
   }
   CHECK(rwa_finish(dev, why, sizeof(why)) == 0);
   CHECK(rwa_texture_read(rt2, 0, 0, NULL, NULL, rt2_after, 32, why, sizeof(why)) == 0);
   CHECK(rt2_after[8 * 16 + 8] == 0x3C00);
   printf("[PASS] Test 5: Subset pipeline (color_count=1) drawn into sparse 3-RT pass {rt0, NULL, rt2}, rt2 preserved untouched!\n");

   rwa_buffer_destroy(ub);
   rwa_render_destroy(pipe_sub);
   rwa_render_destroy(pipe_sparse);
   rwa_texture_destroy(rt0);
   rwa_texture_destroy(rt2);
   rwa_texture_destroy(s8);
   rwa_device_close(dev);
   ralloc_free(mctx);
   free(qc_raw);
   free(gl_raw);
   printf("ALL 5 RUN 9E AIR/MESA SOFTPIPE + ASAN + LSAN TESTS PASSED!\n");
   return 0;
}
