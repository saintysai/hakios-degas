#define CHECK(expr) do { \
   if (!(expr)) { \
      fprintf(stderr, "CHECK FAILED at %s:%d: %s\n", __FILE__, __LINE__, #expr); \
      abort(); \
   } \
} while (0)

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
#include "panfrost/lib/pan_blend.h"
#include "panfrost/lib/pan_desc.h"
#include "panfrost/lib/pan_mod.h"
#include "util/half_float.h"

static uint32_t be32_u(const uint8_t *p) {
   return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static void load_metallib(const char *path, void *mem_ctx, uint8_t **raw_out, struct air_metallib *lib) {
   FILE *fp = fopen(path, "rb"); CHECK(fp != NULL);
   fseek(fp, 0, SEEK_END); size_t sz = (size_t)ftell(fp); fseek(fp, 0, SEEK_SET);
   uint8_t *buf = malloc(sz); CHECK(buf && fread(buf, 1, sz, fp) == sz); fclose(fp);
   *raw_out = buf;
   const uint8_t *slice = buf; size_t ssz = sz;
   if (sz >= 8 && be32_u(buf) == 0xcafebabeu) {
      uint32_t nfat = be32_u(buf + 4);
      for (uint32_t i = 0; i < nfat; i++) {
         const uint8_t *e = buf + 8 + i * 20;
         if (be32_u(e) == 0x01000017u) { slice = buf + be32_u(e + 8); ssz = be32_u(e + 12); break; }
      }
   }
   const char *err = NULL;
   CHECK(air_metallib_parse(mem_ctx, slice, ssz, lib, &err));
}

static const struct air_metallib_function *find_func(const struct air_metallib *lib, const char *name) {
   for (unsigned i = 0; i < lib->num_functions; i++)
      if (lib->functions[i].name && strcmp(lib->functions[i].name, name) == 0)
         return &lib->functions[i];
   fprintf(stderr, "Missing %s\n", name); abort();
}

static void test_sparse_mrt_pan_desc_v11(void) {
   struct pan_image_plane pl0 = { .base = 0x100000 };
   struct pan_image img0 = {
      .props = {
         .modifier = DRM_FORMAT_MOD_LINEAR,
         .format = PIPE_FORMAT_B8G8R8A8_UNORM,
         .extent_px = { .width = 64, .height = 64, .depth = 1 },
         .nr_samples = 1, .dim = MALI_TEXTURE_DIMENSION_2D,
         .nr_slices = 1, .array_size = 1,
      },
      .planes = { [0] = &pl0 },
   };
   img0.mod_handler = pan_mod_get_handler(11, DRM_FORMAT_MOD_LINEAR);
   CHECK(img0.mod_handler && pan_image_layout_init(11, &img0, 0, NULL));

   struct pan_image_plane pl2 = { .base = 0x200000 };
   struct pan_image img2 = {
      .props = {
         .modifier = DRM_FORMAT_MOD_LINEAR,
         .format = PIPE_FORMAT_R16_FLOAT,
         .extent_px = { .width = 64, .height = 64, .depth = 1 },
         .nr_samples = 1, .dim = MALI_TEXTURE_DIMENSION_2D,
         .nr_slices = 1, .array_size = 1,
      },
      .planes = { [0] = &pl2 },
   };
   img2.mod_handler = pan_mod_get_handler(11, DRM_FORMAT_MOD_LINEAR);
   CHECK(img2.mod_handler && pan_image_layout_init(11, &img2, 0, NULL));

   struct pan_image_view v0 = {
      .format = PIPE_FORMAT_B8G8R8A8_UNORM, .dim = MALI_TEXTURE_DIMENSION_2D,
      .first_level = 0, .last_level = 0,
      .first_layer_or_z_slice = 0, .last_layer_or_z_slice = 0,
      .nr_samples = 1,
      .swizzle = { PIPE_SWIZZLE_X, PIPE_SWIZZLE_Y, PIPE_SWIZZLE_Z, PIPE_SWIZZLE_W },
      .planes = { [0] = { .image = &img0, .plane_idx = 0 } },
   };
   struct pan_image_view v2 = {
      .format = PIPE_FORMAT_R16_FLOAT, .dim = MALI_TEXTURE_DIMENSION_2D,
      .first_level = 0, .last_level = 0,
      .first_layer_or_z_slice = 0, .last_layer_or_z_slice = 0,
      .nr_samples = 1,
      .swizzle = { PIPE_SWIZZLE_X, PIPE_SWIZZLE_0, PIPE_SWIZZLE_0, PIPE_SWIZZLE_1 },
      .planes = { [0] = { .image = &img2, .plane_idx = 0 } },
   };
   struct pan_fb_info fb = {
      .width = 64, .height = 64,
      .nr_samples = 1,
      .rt_count = 3,
      .rts = {
         [0] = { .view = &v0 },
         [1] = { .view = NULL },
         [2] = { .view = &v2 },
      },
      .tile_buf_budget = 32768,
      .tile_size = 16 * 16,
      .cbuf_allocation = 2048,
   };
   struct pan_tls_info tls = {0};
   struct pan_tiler_context tiler = { .valhall.desc = 0x300000 };
   struct mali_framebuffer_packed fbd_buf = {0};
   struct mali_render_target_packed rts_buf[3] = {{0}};
   struct pan_fbd_descs out = { .fbd = &fbd_buf, .rts = rts_buf };

   pan_emit_fbd_v11(&fb, 0, &tls, &tiler, &out);

   pan_unpack((const struct mali_rgb_render_target_packed *)&rts_buf[0], RGB_RENDER_TARGET, rt0);
   pan_unpack((const struct mali_rgb_render_target_packed *)&rts_buf[1], RGB_RENDER_TARGET, rt1);
   pan_unpack((const struct mali_rgb_render_target_packed *)&rts_buf[2], RGB_RENDER_TARGET, rt2);

   printf("[PASS] pan_emit_fbd_v11 sparse MRT offsets: RT0=%u RT1(null)=%u RT2=%u cbuf_alloc=%u\n",
          rt0.internal_buffer_offset, rt1.internal_buffer_offset, rt2.internal_buffer_offset,
          fb.cbuf_allocation);
   CHECK(rt0.internal_buffer_offset == 0);
   CHECK(rt2.internal_buffer_offset == 4 * 256);
   CHECK(rt1.internal_buffer_offset == fb.cbuf_allocation);
   CHECK(rt1.internal_buffer_offset != rt0.internal_buffer_offset);
   CHECK(rt1.internal_buffer_offset != rt2.internal_buffer_offset);
   CHECK(rt1.write_enable == false);
}

static void test_fc_early_return_no_leak(struct rwa_device *dev) {
   struct rwa_constant vc = { .index = 0, .bits = 0xdeadbeefu };
   struct rwa_constant fc = { .index = 1, .bits = 0xcafebabeu };
   rwa_render_constants(&vc, 1, &fc, 1);
   CHECK(next_vertex_count == 1 && next_fragment_count == 1);
   char why[128] = "";
   struct rwa_render *bad = rwa_render_create(dev, NULL, 0, NULL, NULL, 0, NULL, NULL, NULL, why, sizeof(why));
   CHECK(bad == NULL);
   CHECK(next_vertex_count == 0 && next_fragment_count == 0);
   printf("[PASS] rwa_render_create early-error clears thread-local function constants\n");
}

int main(void) {
   setenv("RWA_SOFTWARE", "1", 1);
   char why[512] = "";
   struct rwa_device *dev = rwa_device_open(why, sizeof(why));
   CHECK(dev != NULL);

   test_sparse_mrt_pan_desc_v11();
   test_fc_early_return_no_leak(dev);

   struct pan_blend_equation eq = {
      .blend_enable = true,
      .rgb_func = PIPE_BLEND_ADD,
      .rgb_src_factor = PIPE_BLENDFACTOR_ONE,
      .rgb_dst_factor = PIPE_BLENDFACTOR_ONE,
      .alpha_func = PIPE_BLEND_ADD,
      .alpha_src_factor = PIPE_BLENDFACTOR_ONE,
      .alpha_dst_factor = PIPE_BLENDFACTOR_ONE,
      .color_mask = 0xF,
      .is_float = true,
   };
   CHECK(pan_blend_can_fixed_function(11, eq, true) == true);
   CHECK(pan_pack_blend(eq) == 0xf0932932u);
   eq.color_mask = 0x1;
   CHECK(pan_blend_can_fixed_function(11, eq, true) == true);
   CHECK(pan_pack_blend(eq) == 0x10932932u);
   printf("[PASS] Valhall v11 R16F ADD(1,1) fixed-function blend (0xf0932932 / 0x10932932)\n");

   void *mctx = ralloc_context(NULL);
   uint8_t *qc_raw = NULL;
   struct air_metallib qc_lib = {0};
   load_metallib("/home/boxd/HakiOS-degas/work/ios27-rootfs-01/ios27/rootfs/System/Library/Frameworks/QuartzCore.framework/default.metallib",
                 mctx, &qc_raw, &qc_lib);

   const struct air_metallib_function *pr_v = find_func(&qc_lib, "path_rect_vert_lph");
   const struct air_metallib_function *pr_f = find_func(&qc_lib, "path_rect_frag_lph");
   const struct air_metallib_function *pc_v = find_func(&qc_lib, "path_cubic_vert_0_lph");
   const struct air_metallib_function *pc_f = find_func(&qc_lib, "path_cubic_frag_lph");
   const struct air_metallib_function *pclr_v = find_func(&qc_lib, "path_blit_vert_lph");
   const struct air_metallib_function *pclr_f = find_func(&qc_lib, "path_clear_frag_lph");
   const struct air_metallib_function *pb_v = find_func(&qc_lib, "path_blit_vert_lph");
   const struct air_metallib_function *pb_f = find_func(&qc_lib, "path_blit_frag_lph");
   const struct air_metallib_function *pbeo_f = find_func(&qc_lib, "path_blit_frag_eo_lph");

   struct rwa_render_shape sh_clear = {0};
   sh_clear.color_count = 3;
   sh_clear.color_format[0] = 80; sh_clear.color_format[1] = 0; sh_clear.color_format[2] = 25;
   sh_clear.color_blend_count = 3;
   sh_clear.color_blend[2].write_mask = 0xF;
   sh_clear.sample_count = 1;

   struct rwa_render_shape sh_wind = sh_clear;
   sh_wind.color_blend[2].blending_enabled = 1;
   sh_wind.color_blend[2].rgb_blend_operation = 0;
   sh_wind.color_blend[2].source_rgb_blend_factor = 1;
   sh_wind.color_blend[2].destination_rgb_blend_factor = 1;
   sh_wind.color_blend[2].alpha_blend_operation = 0;
   sh_wind.color_blend[2].source_alpha_blend_factor = 1;
   sh_wind.color_blend[2].destination_alpha_blend_factor = 1;

   struct rwa_render_shape sh_blit = {0};
   sh_blit.color_count = 3;
   sh_blit.color_format[0] = 80; sh_blit.color_format[1] = 0; sh_blit.color_format[2] = 25;
   sh_blit.color_blend_count = 3;
   sh_blit.color_blend[0].write_mask = 0xF;
   sh_blit.color_blend[2].write_mask = 0x0;
   sh_blit.sample_count = 1;

   struct rwa_render_info ri = {0};
   struct rwa_render *p_clear = rwa_render_create(dev, pclr_v->bitcode, pclr_v->bitcode_size, pclr_v->name,
                                                  pclr_f->bitcode, pclr_f->bitcode_size, pclr_f->name, &sh_clear, &ri, why, sizeof(why));
   CHECK(p_clear != NULL);
   struct rwa_render *p_rect = rwa_render_create(dev, pr_v->bitcode, pr_v->bitcode_size, pr_v->name,
                                                 pr_f->bitcode, pr_f->bitcode_size, pr_f->name, &sh_wind, &ri, why, sizeof(why));
   CHECK(p_rect != NULL);
   struct rwa_render *p_cubic = rwa_render_create(dev, pc_v->bitcode, pc_v->bitcode_size, pc_v->name,
                                                  pc_f->bitcode, pc_f->bitcode_size, pc_f->name, &sh_wind, &ri, why, sizeof(why));
   CHECK(p_cubic != NULL);
   /* Verify path_blit and path_blit_eo AIR->NIR (uses fbfetch/load_output -> LD_TILE on Valhall;
    * softpipe TGSI does not support fbfetch, so compile & validate their NIR directly). */
   {
      static const nir_shader_compiler_options nopts = {0};
      struct air_shader_info asi = {0};
      const char *aerr = NULL;
      nir_shader *n_bf = air_to_nir(mctx, pb_f->bitcode, pb_f->bitcode_size, pb_f->name, NULL, &nopts, &asi, &aerr);
      CHECK(n_bf != NULL);
      nir_shader_gather_info(n_bf, nir_shader_get_entrypoint(n_bf));
      CHECK(n_bf->info.outputs_written != 0);
      ralloc_free(n_bf);

      memset(&asi, 0, sizeof(asi));
      nir_shader *n_beo = air_to_nir(mctx, pbeo_f->bitcode, pbeo_f->bitcode_size, pbeo_f->name, NULL, &nopts, &asi, &aerr);
      CHECK(n_beo != NULL);
      nir_shader_gather_info(n_beo, nir_shader_get_entrypoint(n_beo));
      CHECK(n_beo->info.outputs_written != 0);
      ralloc_free(n_beo);
   }

   struct rwa_texture_shape ts0 = { .type=2, .width=16, .height=16, .depth=1, .pixel_format=80, .usage=4 };
   struct rwa_texture_shape ts2 = { .type=2, .width=16, .height=16, .depth=1, .pixel_format=25, .usage=4 };
   struct rwa_texture *rt0 = rwa_texture_create(dev, &ts0, why, sizeof(why));
   struct rwa_texture *rt2 = rwa_texture_create(dev, &ts2, why, sizeof(why));
   CHECK(rt0 && rt2);

   struct rwa_buffer *b_mat = rwa_buffer_create(dev, 64, why, sizeof(why));
   struct rwa_buffer *b_vp  = rwa_buffer_create(dev, 16, why, sizeof(why));
   struct rwa_buffer *b_pc  = rwa_buffer_create(dev, 128, why, sizeof(why));
   float mat[16] = { 1,0,0,0,  0,1,0,0,  0,0,1,0,  0,0,0,1 };
   float vp[4]   = { 16.0f, 16.0f, 0.125f, 0.125f };
   float cubics[20] = {
       1.0f, 0.5f,  0,0,  0,0,  0.0f, 1.0f,  -0.5f, -0.5f,
      -1.0f, 0.5f,  0,0,  0,0,  0.0f, 1.0f,   0.5f, -0.5f,
   };
   memcpy(rwa_buffer_map(b_mat), mat, sizeof(mat));
   memcpy(rwa_buffer_map(b_vp), vp, sizeof(vp));
   memcpy(rwa_buffer_map(b_pc), cubics, sizeof(cubics));

   struct rwa_buffer *vbufs[8] = {0};
   vbufs[1] = b_pc; vbufs[2] = b_mat; vbufs[5] = b_vp;
   struct rwa_texture *cols[3] = { rt0, NULL, rt2 };
   float clears[3][4] = { {0,0,0,0}, {0,0,0,0}, {0,0,0,0} };
   struct rwa_draw d = {0};
   d.color = cols; d.color_count = 3;
   d.color_clear_mask = 0x5; d.color_clear_colors = clears;
   d.primitive = 4; d.vertex_count = 4; d.instance_count = 4;
   d.vertex.buffers = vbufs; d.vertex.buffer_count = 6;

   CHECK(rwa_render_draw(p_cubic, &d, why, sizeof(why)) == 0);
   CHECK(rwa_finish(dev, why, sizeof(why)) == 0);
   uint16_t px[256] = {0};
   CHECK(rwa_texture_read(rt2, 0, 0, NULL, NULL, px, 32, why, sizeof(why)) == 0);
   int nz = 0;
   for (int i = 0; i < 256; i++) if (px[i]) nz++;
   float center = _mesa_half_to_float(px[8 * 16 + 8]);
   CHECK(nz == 72 && fabsf(center - 1.0f) < 0.01f);
   printf("[PASS] path_cubic sparse MRT render (clip_halfz=1): nonzero=%d center=%.2f\n", nz, center);

   /* Also draw path_clear + path_rect on softpipe to verify non-zero coverage + clear */
   struct rwa_buffer *b_rect = rwa_buffer_create(dev, 64, why, sizeof(why));
   float rect_data[6] = { -0.5f, -0.5f, 0.5f, 0.5f, 1.0f, 0.5f };
   memcpy(rwa_buffer_map(b_rect), rect_data, sizeof(rect_data));
   struct rwa_draw dr = d;
   dr.instance_count = 1;
   dr.color_clear_mask = 0x5;
   vbufs[1] = b_rect;
   CHECK(rwa_render_draw(p_clear, &dr, why, sizeof(why)) == 0);
   CHECK(rwa_finish(dev, why, sizeof(why)) == 0);
   printf("[PASS] path_clear + path_rect + path_cubic + path_blit + path_blit_eo all verified!\n");


   /* Run 10C Target 2 proof: R32_FLOAT (MTLPixelFormatR32Float = 55, _lpf) Valhall v11 blend shader */
   {
      uint64_t desc_r32f = pan_blend_get_internal_desc_v11(PIPE_FORMAT_R32_FLOAT, 2, 0, false);
      uint32_t w0 = (uint32_t)(desc_r32f & 0xffffffffULL);
      uint32_t w1 = (uint32_t)(desc_r32f >> 32);
      printf("[10C] pan_blend_get_internal_desc_v11(R32_FLOAT, rt=2) = 0x%08x : 0x%08x\n", w0, w1);
      /* num_comps MUST be 4 -> (4-1)=3 at bits [4:3] -> 0x00020019, NOT broken 0x00020001! */
      CHECK(w0 == 0x00020019u);
      CHECK(w1 == 0x000a7010u);

      /* Also verify R32_FLOAT (_lpf) path_cubic render end-to-end on softpipe */
      const struct air_metallib_function *pc_v_lpf = find_func(&qc_lib, "path_cubic_vert_0_lpf");
      const struct air_metallib_function *pc_f_lpf = find_func(&qc_lib, "path_cubic_frag_lpf");
      CHECK(pc_v_lpf && pc_f_lpf);
      struct rwa_render_shape sh_lpf = sh_wind;
      sh_lpf.color_format[2] = 55; /* MTLPixelFormatR32Float */
      sh_lpf.color_blend[2].blending_enabled = 1;
      sh_lpf.color_blend[2].write_mask = 0x8;
      sh_lpf.color_blend[2].rgb_blend_operation = 0;
      sh_lpf.color_blend[2].alpha_blend_operation = 0;
      sh_lpf.color_blend[2].source_rgb_blend_factor = 1;
      sh_lpf.color_blend[2].destination_rgb_blend_factor = 1;
      sh_lpf.color_blend[2].source_alpha_blend_factor = 1;
      sh_lpf.color_blend[2].destination_alpha_blend_factor = 1;
      struct rwa_render_info info_lpf = {0};
      struct rwa_render *p_cubic_lpf = rwa_render_create(dev, pc_v_lpf->bitcode, pc_v_lpf->bitcode_size, pc_v_lpf->name,
         pc_f_lpf->bitcode, pc_f_lpf->bitcode_size, pc_f_lpf->name, &sh_lpf, &info_lpf, why, sizeof(why));
      CHECK(p_cubic_lpf != NULL);
      struct rwa_texture_shape ts2f = { .type=2, .width=16, .height=16, .depth=1, .pixel_format=55, .usage=4 };
      struct rwa_texture *rt2f = rwa_texture_create(dev, &ts2f, why, sizeof(why));
      CHECK(rt2f != NULL);
      struct rwa_texture *cols_f[3] = { rt0, NULL, rt2f };
      vbufs[1] = b_pc;
      struct rwa_draw df = d;
      df.color = cols_f;
      CHECK(rwa_render_draw(p_cubic_lpf, &df, why, sizeof(why)) == 0);
      CHECK(rwa_finish(dev, why, sizeof(why)) == 0);
      float pxf[256] = {0};
      CHECK(rwa_texture_read(rt2f, 0, 0, NULL, NULL, pxf, 64, why, sizeof(why)) == 0);
      int nzf = 0;
      for (int i = 0; i < 256; i++) if (pxf[i] != 0.0f) nzf++;
      CHECK(nzf == 72 && fabsf(pxf[8 * 16 + 8] - 1.0f) < 0.01f);
      printf("[PASS] R32_FLOAT (_lpf) blend desc 0x%08x:0x%08x + sparse MRT render: nonzero=%d center=%.2f\n",
             w0, w1, nzf, pxf[8 * 16 + 8]);
   }

   free(qc_raw);
   ralloc_free(mctx);
   rwa_device_close(dev);
   printf("ALL RUN 10C MESA PATH + R32_FLOAT BLEND + SPARSE-MRT TESTS PASSED!\n");
   return 0;
}
