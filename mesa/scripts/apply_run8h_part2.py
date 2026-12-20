#!/usr/bin/env python3
from pathlib import Path

ROOT = Path("/home/boxd/HakiOS-degas/work/degas-mali-mesa-07/mesa-26.2.5")

def replace_exact(rel_path: str, old: str, new: str) -> None:
    p = ROOT / rel_path
    txt = p.read_text()
    cnt = txt.count(old)
    if cnt != 1:
        raise RuntimeError(f"{rel_path}: expected 1 match, got {cnt} for:\n{old[:120]}")
    p.write_text(txt.replace(old, new, 1))
    print(f"OK: {rel_path}")

# 1. panthor_kmod.c log typo fix
replace_exact(
    "src/panfrost/lib/kmod/panthor_kmod.c",
    """      if (ret != -ETIME)
         mesa_loge("DMA_BUF_IOCTL_EXPORT_SYNC_FILE failed (err=%d)", ret);""",
    """      if (ret != -ETIME)
         mesa_loge("drmSyncobjTimelineWait failed (err=%d)", ret);"""
)

# 2. hakios_drm.c syncobj wait return (-ETIME / -error)
replace_exact(
    "src/hakios-drm/hakios_drm.c",
    """static int
panthor_syncobj_return(int error)
{
\tif (error != 0) {
\t\terrno = error;
\t\treturn -1;
\t}
\treturn 0;
}""",
    """#ifndef ETIME
#define ETIME ETIMEDOUT
#endif

static int
panthor_syncobj_return(int error)
{
\tif (error != 0) {
\t\terrno = error;
\t\treturn -1;
\t}
\treturn 0;
}

static int
panthor_syncobj_wait_return(int error)
{
\tif (error == 0) {
\t\treturn 0;
\t}
\tif (error == ETIMEDOUT || error == ETIME) {
\t\terrno = ETIME;
\t\treturn -ETIME;
\t}
\tint pos = error > 0 ? error : -error;
\terrno = pos;
\treturn -pos;
}"""
)

replace_exact(
    "src/hakios-drm/hakios_drm.c",
    """\t\tint error = call(PANTHOR_SEL_SYNCOBJ_WAIT, &req, sizeof(req));
\t\tif (error == 0 && first != NULL) {
\t\t\t*first = req.first_signaled;
\t\t}
\t\treturn panthor_syncobj_return(error);
\t}
\t(void)flags;
\tif (!is_mali_drv()) {
\t\treturn none();
\t}
\tif (first != NULL) {
\t\t*first = 0;
\t}
\tfor (unsigned i = 0; i < count; i++) {
\t\tint error = wait_seq(syncobj_seq[handles[i] % FENCES], timeout);
\t\tif (error != 0) {
\t\t\terrno = error;
\t\t\treturn -1;
\t\t}
\t}""",
    """\t\tint error = call(PANTHOR_SEL_SYNCOBJ_WAIT, &req, sizeof(req));
\t\tif (error == 0 && first != NULL) {
\t\t\t*first = req.first_signaled;
\t\t}
\t\treturn panthor_syncobj_wait_return(error);
\t}
\t(void)flags;
\tif (!is_mali_drv()) {
\t\treturn none();
\t}
\tif (first != NULL) {
\t\t*first = 0;
\t}
\tfor (unsigned i = 0; i < count; i++) {
\t\tint error = wait_seq(syncobj_seq[handles[i] % FENCES], timeout);
\t\tif (error != 0) {
\t\t\treturn panthor_syncobj_wait_return(error);
\t\t}
\t}"""
)

replace_exact(
    "src/hakios-drm/hakios_drm.c",
    """\t\tint error = call(PANTHOR_SEL_SYNCOBJ_TIMELINE_WAIT, &req, sizeof(req));
\t\tif (error == 0 && first != NULL) {
\t\t\t*first = req.first_signaled;
\t\t}
\t\treturn panthor_syncobj_return(error);
\t}
\t(void)flags;
\tif (!is_mali_drv()) {
\t\treturn none();
\t}
\tif (first != NULL) {
\t\t*first = 0;
\t}
\tfor (unsigned i = 0; i < count; i++) {
\t\tuint32_t slot = handles[i] % FENCES;
\t\tuint64_t want = points ? points[i] : 0;
\t\tif (want == 0 && syncobj_seq[slot] == 0) {
\t\t\tcontinue;
\t\t}
\t\tint error = wait_seq(syncobj_seq[slot], timeout);
\t\tif (error != 0) {
\t\t\terrno = error;
\t\t\treturn -1;
\t\t}
\t}""",
    """\t\tint error = call(PANTHOR_SEL_SYNCOBJ_TIMELINE_WAIT, &req, sizeof(req));
\t\tif (error == 0 && first != NULL) {
\t\t\t*first = req.first_signaled;
\t\t}
\t\treturn panthor_syncobj_wait_return(error);
\t}
\t(void)flags;
\tif (!is_mali_drv()) {
\t\treturn none();
\t}
\tif (first != NULL) {
\t\t*first = 0;
\t}
\tfor (unsigned i = 0; i < count; i++) {
\t\tuint32_t slot = handles[i] % FENCES;
\t\tuint64_t want = points ? points[i] : 0;
\t\tif (want == 0 && syncobj_seq[slot] == 0) {
\t\t\tcontinue;
\t\t}
\t\tint error = wait_seq(syncobj_seq[slot], timeout);
\t\tif (error != 0) {
\t\t\treturn panthor_syncobj_wait_return(error);
\t\t}
\t}"""
)

# 3. air_metal.c
# 3a. Includes
replace_exact(
    "src/compiler/air/air_metal.c",
    """#include "util/u_inlines.h"
#include "util/u_gen_mipmap.h\"""",
    """#include "util/u_inlines.h"
#include "util/u_framebuffer.h"
#include "util/u_math.h"
#include "util/u_gen_mipmap.h\""""
)

# 3b. struct rwa_device additions (quad_vbuf, cur_fb, cur_blend_color, rast, rast_cache)
replace_exact(
    "src/compiler/air/air_metal.c",
    """   struct rwa_stage_cache_entry *stage_cache;
   uint64_t stage_cache_clock;
};""",
    """   struct rwa_stage_cache_entry *stage_cache;
   uint64_t stage_cache_clock;

   struct pipe_resource *quad_vbuf;
   void *rast;

   bool cur_fb_valid;
   struct pipe_framebuffer_state cur_fb;

   bool cur_blend_color_valid;
   struct pipe_blend_color cur_blend_color;

   struct {
      bool in_use;
      uint8_t cull_face;
      uint8_t front_ccw;
      uint8_t fill_wireframe;
      uint8_t depth_clip_clamp;
      uint8_t scissor;
      uint8_t clip_halfz;
      uint8_t multisample;
      uint8_t has_bias;
      uint32_t bias_bits;
      uint32_t slope_bits;
      uint32_t clamp_bits;
      void *cso;
      uint64_t last_used;
   } rast_cache[16];
   uint64_t rast_cache_clock;
};

static const float rwa_quad_verts[] = {
   -1, -1, 0, 1,   1, -1, 0, 1,   -1, 1, 0, 1,   1, 1, 0, 1,
};

static bool
rwa_res_in_cur_fb(const struct rwa_device *device, const struct pipe_resource *res)
{
   if (!device || !device->cur_fb_valid || !res)
      return false;
   if (device->cur_fb.zsbuf.texture == res)
      return true;
   for (unsigned i = 0; i < device->cur_fb.nr_cbufs; i++) {
      if (device->cur_fb.cbufs[i].texture == res)
         return true;
   }
   return false;
}

static void
rwa_unbind_cur_fb(struct rwa_device *device)
{
   if (!device || !device->cur_fb_valid)
      return;
   if (device->pipe)
      device->pipe->set_framebuffer_state(device->pipe,
                                          &(struct pipe_framebuffer_state){ 0 });
   util_unreference_framebuffer_state(&device->cur_fb);
   device->cur_fb_valid = false;
}"""
)

# 3c. rwa_device_open & rwa_device_close
replace_exact(
    "src/compiler/air/air_metal.c",
    """   device->ubo_offset_align = MAX2(device->screen->caps.constant_buffer_offset_alignment, 1);
   device->ssbo_offset_align = MAX2(device->screen->caps.shader_buffer_offset_alignment, 1);

   return device;

fail:
   if (device->pipe)
      device->pipe->destroy(device->pipe);""",
    """   device->ubo_offset_align = MAX2(device->screen->caps.constant_buffer_offset_alignment, 1);
   device->ssbo_offset_align = MAX2(device->screen->caps.shader_buffer_offset_alignment, 1);

   device->quad_vbuf = pipe_buffer_create(device->screen, PIPE_BIND_VERTEX_BUFFER,
                                          PIPE_USAGE_DEFAULT, sizeof(rwa_quad_verts));
   if (!device->quad_vbuf) {
      say(why, why_size, "%s would not make the shared full-screen quad vertex buffer",
          device->screen->get_name(device->screen));
      goto fail;
   }
   pipe_buffer_write(device->pipe, device->quad_vbuf, 0, sizeof(rwa_quad_verts),
                     rwa_quad_verts);

   device->rast = device->pipe->create_rasterizer_state(device->pipe,
      &(struct pipe_rasterizer_state){
         .cull_face = PIPE_FACE_NONE, .half_pixel_center = 1, .bottom_edge_rule = 1,
         .depth_clip_near = 1, .depth_clip_far = 1 });
   if (!device->rast) {
      say(why, why_size, "%s would not make the default rasterizer state",
          device->screen->get_name(device->screen));
      goto fail;
   }

   return device;

fail:
   if (device->rast && device->pipe) {
      device->pipe->bind_rasterizer_state(device->pipe, NULL);
      device->pipe->delete_rasterizer_state(device->pipe, device->rast);
   }
   if (device->quad_vbuf)
      pipe_resource_reference(&device->quad_vbuf, NULL);
   if (device->pipe)
      device->pipe->destroy(device->pipe);"""
)

replace_exact(
    "src/compiler/air/air_metal.c",
    """void
rwa_device_close(struct rwa_device *device)
{
   RWA_GUARD();
   if (!device)
      return;
   stage_cache_destroy(device);
   if (device->default_sampler)
      device->pipe->delete_sampler_state(device->pipe, device->default_sampler);""",
    """void
rwa_device_close(struct rwa_device *device)
{
   RWA_GUARD();
   if (!device)
      return;
   rwa_unbind_cur_fb(device);
   if (device->pipe) {
      device->pipe->bind_rasterizer_state(device->pipe, NULL);
      if (device->rast) {
         device->pipe->delete_rasterizer_state(device->pipe, device->rast);
         device->rast = NULL;
      }
      for (unsigned i = 0; i < ARRAY_SIZE(device->rast_cache); i++) {
         if (device->rast_cache[i].in_use && device->rast_cache[i].cso) {
            device->pipe->delete_rasterizer_state(device->pipe, device->rast_cache[i].cso);
            device->rast_cache[i].cso = NULL;
            device->rast_cache[i].in_use = false;
         }
      }
   }
   if (device->quad_vbuf)
      pipe_resource_reference(&device->quad_vbuf, NULL);
   stage_cache_destroy(device);
   if (device->default_sampler)
      device->pipe->delete_sampler_state(device->pipe, device->default_sampler);"""
)

# 3d. rwa_texture_destroy, rwa_texture_copy, rwa_render_clear_mrt, rwa_texture_mipmaps
replace_exact(
    "src/compiler/air/air_metal.c",
    """   if (texture->view)
      texture->device->pipe->sampler_view_destroy(texture->device->pipe, texture->view);
   /* Mesa 26.2.5 embeds pipe_surface by value in pipe_framebuffer_state */
   pipe_resource_reference(&texture->res, NULL);""",
    """   if (rwa_res_in_cur_fb(texture->device, texture->res))
      rwa_unbind_cur_fb(texture->device);
   if (texture->view)
      texture->device->pipe->sampler_view_destroy(texture->device->pipe, texture->view);
   /* Mesa 26.2.5 embeds pipe_surface by value in pipe_framebuffer_state */
   pipe_resource_reference(&texture->res, NULL);"""
)

replace_exact(
    "src/compiler/air/air_metal.c",
    """   if (drawable && src->res->nr_samples <= 1 && dst->view_format == src->view_format) {
      struct pipe_blit_info blit = { 0 };""",
    """   if (rwa_res_in_cur_fb(dst->device, dst->res) ||
       rwa_res_in_cur_fb(dst->device, src->res))
      rwa_unbind_cur_fb(dst->device);
   if (drawable && src->res->nr_samples <= 1 && dst->view_format == src->view_format) {
      rwa_unbind_cur_fb(dst->device);
      dst->device->cur_blend_color_valid = false;
      struct pipe_blit_info blit = { 0 };"""
)

replace_exact(
    "src/compiler/air/air_metal.c",
    """   if (ds_mask) {
      union pipe_color_union zero = { 0 };
      pipe->clear(pipe, ds_mask, 0xf, 0xff, NULL, &zero, dval, sval);
   }
   return 0;
}""",
    """   if (ds_mask) {
      union pipe_color_union zero = { 0 };
      pipe->clear(pipe, ds_mask, 0xf, 0xff, NULL, &zero, dval, sval);
   }
   pipe->set_framebuffer_state(pipe, &(struct pipe_framebuffer_state){ 0 });
   util_unreference_framebuffer_state(&device->cur_fb);
   device->cur_fb_valid = false;
   return 0;
}"""
)

replace_exact(
    "src/compiler/air/air_metal.c",
    """   unsigned first_layer = texture->view_target == PIPE_TEXTURE_3D ? 0 : texture->view_first_layer;
   unsigned last_layer = texture->view_target == PIPE_TEXTURE_3D ? 0 : texture->view_last_layer;
   if (!util_gen_mipmap(texture->device->pipe, res, texture->view_format,""",
    """   rwa_unbind_cur_fb(texture->device);
   texture->device->cur_blend_color_valid = false;
   unsigned first_layer = texture->view_target == PIPE_TEXTURE_3D ? 0 : texture->view_first_layer;
   unsigned last_layer = texture->view_target == PIPE_TEXTURE_3D ? 0 : texture->view_last_layer;
   if (!util_gen_mipmap(texture->device->pipe, res, texture->view_format,"""
)

# 3e. rwa_dispatch_threadgroup async on hardware + rwa_flush_seq + rwa_finish + remove duplicate rwa_quad_verts
replace_exact(
    "src/compiler/air/air_metal.c",
    """   pipe->launch_grid(pipe, &grid);

   if (has_rt_ubo)
      pipe->set_constant_buffer(pipe, MESA_SHADER_COMPUTE, rt_ubo_slot, NULL);

   int rc = finish_or_say_why(device, true, "dispatch", why, why_size);
   unbind_stage(device, MESA_SHADER_COMPUTE, &bound);
   return rc;""",
    """   rwa_unbind_cur_fb(device);
   pipe->launch_grid(pipe, &grid);

   if (has_rt_ubo)
      pipe->set_constant_buffer(pipe, MESA_SHADER_COMPUTE, rt_ubo_slot, NULL);

   static int sync_dispatch = -1;
   if (sync_dispatch < 0)
      sync_dispatch = debug_get_bool_option("RWA_SYNC_DISPATCH", false) ? 1 : 0;

   int rc = 0;
   if (device->software || sync_dispatch)
      rc = finish_or_say_why(device, true, "dispatch", why, why_size);
   unbind_stage(device, MESA_SHADER_COMPUTE, &bound);
   return rc;"""
)

replace_exact(
    "src/compiler/air/air_metal.c",
    """uint64_t
rwa_flush_seq(struct rwa_device *device)
{
   RWA_GUARD();
   if (!hakios_drm_last_seq)
      return 0;
   device->pipe->flush(device->pipe, NULL, 0);
   return hakios_drm_last_seq();
}""",
    """uint64_t
rwa_flush_seq(struct rwa_device *device)
{
   RWA_GUARD();
   rwa_unbind_cur_fb(device);
   if (!hakios_drm_last_seq)
      return 0;
   device->pipe->flush(device->pipe, NULL, 0);
   return hakios_drm_last_seq();
}"""
)

replace_exact(
    "src/compiler/air/air_metal.c",
    """int
rwa_finish(struct rwa_device *device, char *why, size_t why_size)
{
   RWA_GUARD();
   return finish_or_say_why(device, false, "work", why, why_size);
}""",
    """int
rwa_finish(struct rwa_device *device, char *why, size_t why_size)
{
   RWA_GUARD();
   rwa_unbind_cur_fb(device);
   return finish_or_say_why(device, false, "work", why, why_size);
}"""
)

p_am = ROOT / "src/compiler/air/air_metal.c"
txt_am = p_am.read_text()
target_quad = """/* A full-screen quad covering the whole attachment, in clip space. A TRIANGLE_STRIP of
 * these four is what air_run draws and what rwa_render_draw expects when the library
 * supplied the vertex stage.
 */
static const float rwa_quad_verts[] = {
   -1, -1, 0, 1,   1, -1, 0, 1,   -1, 1, 0, 1,   1, 1, 0, 1,
};"""
if txt_am.count(target_quad) != 1:
    raise RuntimeError(f"Expected 1 target_quad, got {txt_am.count(target_quad)}")
p_am.write_text(txt_am.replace(target_quad, "/* rwa_quad_verts is shared per-device via device->quad_vbuf. */", 1))
print("OK: removed duplicate rwa_quad_verts")

# 3f. RWA_STAGE_CACHE_MAX 256 -> 2048
replace_exact(
    "src/compiler/air/air_metal.c",
    "#define RWA_STAGE_CACHE_MAX 256",
    "#define RWA_STAGE_CACHE_MAX 2048"
)

# 3g. rwa_render_create: share device->quad_vbuf
replace_exact(
    "src/compiler/air/air_metal.c",
    """   render->vbuf = pipe_buffer_create(device->screen, PIPE_BIND_VERTEX_BUFFER,
                                     PIPE_USAGE_DEFAULT, sizeof(rwa_quad_verts));
   if (!render->velem || !render->vbuf) {
      say(why, why_size, "%s would not make the quad a draw covers the attachment with",
          rwa_device_name(device));
      goto fail;
   }
   pipe_buffer_write(device->pipe, render->vbuf, 0, sizeof(rwa_quad_verts),
                     rwa_quad_verts);""",
    """   pipe_resource_reference(&render->vbuf, device->quad_vbuf);
   if (!render->velem || !render->vbuf) {
      say(why, why_size, "%s would not make the quad a draw covers the attachment with",
          rwa_device_name(device));
      goto fail;
   }"""
)

# 3h. attachment_shape_fits + rwa_get_cached_rast helper
replace_exact(
    "src/compiler/air/air_metal.c",
    """static bool
attachment_shape_fits(const struct rwa_texture *t, unsigned samples, const char *what,
                      char *why, size_t why_size)
{
   unsigned want_type = samples > 1 ? RWA_TYPE_2D_MULTISAMPLE : RWA_TYPE_2D;
   if (t->shape.type != want_type) {
      say(why, why_size, "%s is a %s and a pass of %u sample%s per pixel renders into a %s",
          what, texture_type_name(t->shape.type), samples, samples == 1 ? "" : "s",
          texture_type_name(want_type));
      return false;
   }
   unsigned have = t->res->nr_samples > 1 ? t->res->nr_samples : 1;
   if (have != samples) {
      say(why, why_size, "%s has %u sample%s per pixel and the pipeline was made for %u",
          what, have, have == 1 ? "" : "s", samples);
      return false;
   }
   return true;
}""",
    """static bool
attachment_shape_fits(const struct rwa_texture *t, unsigned samples, bool has_slice,
                      const char *what, char *why, size_t why_size)
{
   bool ok_type;
   if (samples > 1) {
      ok_type = (t->shape.type == RWA_TYPE_2D_MULTISAMPLE) ||
                (has_slice && t->shape.type == RWA_TYPE_2D_MULTISAMPLE_ARRAY);
   } else {
      ok_type = (t->shape.type == RWA_TYPE_2D ||
                 t->shape.type == RWA_TYPE_2D_ARRAY ||
                 t->shape.type == RWA_TYPE_CUBE ||
                 t->shape.type == RWA_TYPE_CUBE_ARRAY ||
                 t->shape.type == RWA_TYPE_3D);
   }
   if (!ok_type) {
      unsigned want_type = samples > 1 ? RWA_TYPE_2D_MULTISAMPLE : RWA_TYPE_2D;
      say(why, why_size, "%s is a %s and a pass of %u sample%s per pixel renders into a %s",
          what, texture_type_name(t->shape.type), samples, samples == 1 ? "" : "s",
          texture_type_name(want_type));
      return false;
   }
   unsigned have = t->res->nr_samples > 1 ? t->res->nr_samples : 1;
   if (have != samples) {
      say(why, why_size, "%s has %u sample%s per pixel and the pipeline was made for %u",
          what, have, have == 1 ? "" : "s", samples);
      return false;
   }
   return true;
}

static void *
rwa_get_cached_rast(struct rwa_device *device, const struct rwa_draw *draw,
                    bool scissor, bool clip_halfz, bool multisample)
{
   uint8_t cull_face = PIPE_FACE_NONE;
   if (draw->cull_mode == 1)
      cull_face = PIPE_FACE_FRONT;
   else if (draw->cull_mode == 2)
      cull_face = PIPE_FACE_BACK;
   else if (draw->cull_mode == 3)
      cull_face = PIPE_FACE_FRONT_AND_BACK;

   uint8_t front_ccw = draw->front_ccw ? 1 : 0;
   uint8_t fill_wire = draw->fill_wireframe ? 1 : 0;
   uint8_t clamp = draw->depth_clip_clamp ? 1 : 0;
   uint8_t sc = scissor ? 1 : 0;
   uint8_t hz = clip_halfz ? 1 : 0;
   uint8_t ms = multisample ? 1 : 0;
   uint8_t has_bias = (draw->depth_bias != 0.0f || draw->depth_slope_scale != 0.0f) ? 1 : 0;
   uint32_t bias_bits = has_bias ? fui(draw->depth_bias) : 0;
   uint32_t slope_bits = has_bias ? fui(draw->depth_slope_scale) : 0;
   uint32_t clamp_bits = has_bias ? fui(draw->depth_bias_clamp) : 0;

   unsigned free_slot = ARRAY_SIZE(device->rast_cache);
   unsigned lru_slot = 0;
   uint64_t lru_clock = UINT64_MAX;

   for (unsigned i = 0; i < ARRAY_SIZE(device->rast_cache); i++) {
      if (!device->rast_cache[i].in_use) {
         if (free_slot == ARRAY_SIZE(device->rast_cache))
            free_slot = i;
         continue;
      }
      if (device->rast_cache[i].cull_face == cull_face &&
          device->rast_cache[i].front_ccw == front_ccw &&
          device->rast_cache[i].fill_wireframe == fill_wire &&
          device->rast_cache[i].depth_clip_clamp == clamp &&
          device->rast_cache[i].scissor == sc &&
          device->rast_cache[i].clip_halfz == hz &&
          device->rast_cache[i].multisample == ms &&
          device->rast_cache[i].has_bias == has_bias &&
          device->rast_cache[i].bias_bits == bias_bits &&
          device->rast_cache[i].slope_bits == slope_bits &&
          device->rast_cache[i].clamp_bits == clamp_bits) {
         device->rast_cache[i].last_used = ++device->rast_cache_clock;
         return device->rast_cache[i].cso;
      }
      if (device->rast_cache[i].last_used < lru_clock) {
         lru_clock = device->rast_cache[i].last_used;
         lru_slot = i;
      }
   }

   unsigned fill_mode = fill_wire ? PIPE_POLYGON_MODE_LINE : PIPE_POLYGON_MODE_FILL;
   struct pipe_rasterizer_state st = {
      .cull_face = cull_face,
      .front_ccw = front_ccw,
      .fill_front = fill_mode,
      .fill_back = fill_mode,
      .half_pixel_center = 1,
      .bottom_edge_rule = 1,
      .depth_clip_near = !clamp,
      .depth_clip_far = !clamp,
      .depth_clamp = clamp,
      .clip_halfz = hz,
      .multisample = ms,
      .scissor = sc,
      .offset_tri = has_bias,
      .offset_line = has_bias,
      .offset_point = has_bias,
      .offset_units = has_bias ? draw->depth_bias : 0.0f,
      .offset_scale = has_bias ? draw->depth_slope_scale : 0.0f,
      .offset_clamp = has_bias ? draw->depth_bias_clamp : 0.0f,
   };
   void *cso = device->pipe->create_rasterizer_state(device->pipe, &st);
   if (!cso)
      return NULL;

   unsigned slot = (free_slot < ARRAY_SIZE(device->rast_cache)) ? free_slot : lru_slot;
   if (device->rast_cache[slot].in_use && device->rast_cache[slot].cso) {
      device->pipe->bind_rasterizer_state(device->pipe, NULL);
      device->pipe->delete_rasterizer_state(device->pipe, device->rast_cache[slot].cso);
   }
   device->rast_cache[slot].in_use = true;
   device->rast_cache[slot].cull_face = cull_face;
   device->rast_cache[slot].front_ccw = front_ccw;
   device->rast_cache[slot].fill_wireframe = fill_wire;
   device->rast_cache[slot].depth_clip_clamp = clamp;
   device->rast_cache[slot].scissor = sc;
   device->rast_cache[slot].clip_halfz = hz;
   device->rast_cache[slot].multisample = ms;
   device->rast_cache[slot].has_bias = has_bias;
   device->rast_cache[slot].bias_bits = bias_bits;
   device->rast_cache[slot].slope_bits = slope_bits;
   device->rast_cache[slot].clamp_bits = clamp_bits;
   device->rast_cache[slot].cso = cso;
   device->rast_cache[slot].last_used = ++device->rast_cache_clock;
   return cso;
}"""
)

# 3i. rwa_render_draw: skip WC index_range on hardware Panfrost
replace_exact(
    "src/compiler/air/air_metal.c",
    """   unsigned index_size = 0, index_start = 0;
   unsigned min_index = draw->vertex_start;
   unsigned max_index = draw->vertex_start + draw->vertex_count - 1;""",
    """   unsigned index_size = 0, index_start = 0;
   unsigned min_index = draw->vertex_start;
   unsigned max_index = draw->vertex_start + draw->vertex_count - 1;
   bool index_bounds_valid = true;"""
)

replace_exact(
    "src/compiler/air/air_metal.c",
    """      index_start = (unsigned)(draw->index_buffer_offset / index_size);
      index_range((const uint8_t *)rwa_buffer_map(draw->index_buffer) +
                  draw->index_buffer_offset, draw->vertex_count, index_size, &min_index,
                  &max_index);""",
    """      index_start = (unsigned)(draw->index_buffer_offset / index_size);
      if (device->software || render->generated_vertex) {
         index_range((const uint8_t *)rwa_buffer_map(draw->index_buffer) +
                     draw->index_buffer_offset, draw->vertex_count, index_size, &min_index,
                     &max_index);
      } else {
         index_bounds_valid = false;
         min_index = 0;
         max_index = ~0u;
      }"""
)

replace_exact(
    "src/compiler/air/air_metal.c",
    """      if (!(vst->per_vertex & (1u << k)))
         continue;
      int64_t first = (int64_t)s->offset + (int64_t)vst->stride[k] * low_vertex;""",
    """      if (!index_bounds_valid || !(vst->per_vertex & (1u << k)))
         continue;
      int64_t first = (int64_t)s->offset + (int64_t)vst->stride[k] * low_vertex;"""
)

replace_exact(
    "src/compiler/air/air_metal.c",
    """      struct pipe_draw_info info = {
         .mode = prim, .index_bounds_valid = true,
         .index_size = (uint16_t)index_size,
         .min_index = min_index, .max_index = max_index,
         .instance_count = instances,
         .start_instance = draw->base_instance,
      };""",
    """      struct pipe_draw_info info = {
         .mode = prim, .index_bounds_valid = index_bounds_valid,
         .index_size = (uint16_t)index_size,
         .min_index = index_bounds_valid ? min_index : 0,
         .max_index = index_bounds_valid ? max_index : ~0u,
         .instance_count = instances,
         .start_instance = draw->base_instance,
      };"""
)

# 3j. rwa_render_draw: color_levels/color_slices + depth_level/depth_slice + hot cur_fb + blend_color + raster_valid
replace_exact(
    "src/compiler/air/air_metal.c",
    """   unsigned samples = render->shape.sample_count ? render->shape.sample_count : 1;
   unsigned w = 0, h = 0;
   for (unsigned i = 0; i < draw->color_count; i++) {
      struct rwa_texture *t = draw->color ? draw->color[i] : NULL;
      char what[48];
      if (!t) {
         say(why, why_size, "colour attachment %u is not a texture", i);
         return -1;
      }
      snprintf(what, sizeof(what), "colour attachment %u", i);
      if (!attachment_shape_fits(t, samples, what, why, why_size))
         return -1;
      if (!(t->res->bind & PIPE_BIND_RENDER_TARGET)) {
         say(why, why_size, "colour attachment %u (%s) was made without "
                            "MTLTextureUsageRenderTarget", i, t->format_name);
         return -1;
      }
      if (t->shape.pixel_format != render->shape.color_format[i]) {
         say(why, why_size, "colour attachment %u is pixel format %u and the pipeline's "
                            "attachment %u is %u", i, t->shape.pixel_format, i,
             render->shape.color_format[i]);
         return -1;
      }
      unsigned tw = t->shape.width;
      unsigned th = t->shape.height ? t->shape.height : 1;
      if (i == 0) {
         w = tw;
         h = th;
      } else if (tw != w || th != h) {
         say(why, why_size, "colour attachment %u is %ux%u and attachment 0 is %ux%u", i,
             tw, th, w, h);
         return -1;
      }
   }

   /* The depth/stencil attachment, by the same checks and one more: it is the only
    * attachment whose format decides which Gallium binding it needed, so a texture made
    * without MTLTextureUsageRenderTarget has no PIPE_BIND_DEPTH_STENCIL and could not be
    * a zsbuf at all.
    */
   if (draw->depth) {
      struct rwa_texture *t = draw->depth;
      if (!attachment_shape_fits(t, samples, "the depth attachment", why, why_size))
         return -1;
      if (!format_is_depth_stencil(t->view_format)) {
         say(why, why_size, "the depth attachment is %s, which is a colour format",
             t->format_name);
         return -1;
      }
      if (t->shape.pixel_format != zs_format) {
         say(why, why_size, "the depth attachment is pixel format %u and the pipeline's is "
                            "%u", t->shape.pixel_format, zs_format);
         return -1;
      }
      if (!(t->res->bind & PIPE_BIND_DEPTH_STENCIL)) {
         say(why, why_size, "the depth attachment (%s) was made without "
                            "MTLTextureUsageRenderTarget, so the GPU was never told it "
                            "could be drawn into", t->format_name);
         return -1;
      }
      unsigned tw = t->shape.width;
      unsigned th = t->shape.height ? t->shape.height : 1;
      if (draw->color_count == 0) {
         w = tw;        /* a depth-only pass: the depth attachment is the pass's size */
         h = th;
      } else if (tw != w || th != h) {
         say(why, why_size, "the depth attachment is %ux%u and colour attachment 0 is %ux%u",
             tw, th, w, h);
         return -1;
      }
   }""",
    """   unsigned samples = render->shape.sample_count ? render->shape.sample_count : 1;
   unsigned w = 0, h = 0;
   unsigned cbuf_lvl[PIPE_MAX_COLOR_BUFS] = { 0 };
   unsigned cbuf_lyr[PIPE_MAX_COLOR_BUFS] = { 0 };
   unsigned zs_lvl = 0, zs_lyr = 0;

   for (unsigned i = 0; i < draw->color_count; i++) {
      struct rwa_texture *t = draw->color ? draw->color[i] : NULL;
      char what[48];
      if (!t) {
         say(why, why_size, "colour attachment %u is not a texture", i);
         return -1;
      }
      snprintf(what, sizeof(what), "colour attachment %u", i);
      if (!attachment_shape_fits(t, samples, draw->color_slices != NULL, what, why, why_size))
         return -1;
      if (!(t->res->bind & PIPE_BIND_RENDER_TARGET)) {
         say(why, why_size, "colour attachment %u (%s) was made without "
                            "MTLTextureUsageRenderTarget", i, t->format_name);
         return -1;
      }
      if (t->shape.pixel_format != render->shape.color_format[i]) {
         say(why, why_size, "colour attachment %u is pixel format %u and the pipeline's "
                            "attachment %u is %u", i, t->shape.pixel_format, i,
             render->shape.color_format[i]);
         return -1;
      }
      unsigned rel_lvl = draw->color_levels ? draw->color_levels[i] : 0;
      unsigned max_rel_lvl = t->view_last_level - t->view_first_level;
      if (rel_lvl > max_rel_lvl || t->view_first_level + rel_lvl > t->res->last_level) {
         say(why, why_size, "colour attachment %u requests mip level %u of a texture with %u",
             i, rel_lvl, max_rel_lvl + 1);
         return -1;
      }
      unsigned lvl = t->view_first_level + rel_lvl;

      unsigned rel_lyr = draw->color_slices ? draw->color_slices[i] : 0;
      unsigned max_slices = (t->res->target == PIPE_TEXTURE_3D)
                               ? u_minify(t->res->depth0, lvl)
                               : (t->view_last_layer - t->view_first_layer + 1);
      unsigned base_lyr = (t->res->target == PIPE_TEXTURE_3D) ? 0 : t->view_first_layer;
      unsigned hard_max_lyr = (t->res->target == PIPE_TEXTURE_3D)
                                 ? u_minify(t->res->depth0, lvl)
                                 : t->res->array_size;
      if (rel_lyr >= max_slices || base_lyr + rel_lyr >= hard_max_lyr) {
         say(why, why_size, "colour attachment %u requests slice %u of a texture with %u",
             i, rel_lyr, max_slices);
         return -1;
      }
      unsigned lyr = base_lyr + rel_lyr;
      cbuf_lvl[i] = lvl;
      cbuf_lyr[i] = lyr;

      unsigned tw = u_minify(t->res->width0, lvl);
      unsigned th = u_minify(t->res->height0 ? t->res->height0 : 1, lvl);
      if (i == 0) {
         w = tw;
         h = th;
      } else if (tw != w || th != h) {
         say(why, why_size, "colour attachment %u is %ux%u and attachment 0 is %ux%u", i,
             tw, th, w, h);
         return -1;
      }
   }

   /* The depth/stencil attachment, by the same checks and one more: it is the only
    * attachment whose format decides which Gallium binding it needed, so a texture made
    * without MTLTextureUsageRenderTarget has no PIPE_BIND_DEPTH_STENCIL and could not be
    * a zsbuf at all.
    */
   if (draw->depth) {
      struct rwa_texture *t = draw->depth;
      if (!attachment_shape_fits(t, samples, draw->has_depth_level_slice != 0,
                                 "the depth attachment", why, why_size))
         return -1;
      if (!format_is_depth_stencil(t->view_format)) {
         say(why, why_size, "the depth attachment is %s, which is a colour format",
             t->format_name);
         return -1;
      }
      if (t->shape.pixel_format != zs_format) {
         say(why, why_size, "the depth attachment is pixel format %u and the pipeline's is "
                            "%u", t->shape.pixel_format, zs_format);
         return -1;
      }
      if (!(t->res->bind & PIPE_BIND_DEPTH_STENCIL)) {
         say(why, why_size, "the depth attachment (%s) was made without "
                            "MTLTextureUsageRenderTarget, so the GPU was never told it "
                            "could be drawn into", t->format_name);
         return -1;
      }
      unsigned rel_lvl = draw->has_depth_level_slice ? draw->depth_level : 0;
      unsigned max_rel_lvl = t->view_last_level - t->view_first_level;
      if (rel_lvl > max_rel_lvl || t->view_first_level + rel_lvl > t->res->last_level) {
         say(why, why_size, "the depth attachment requests mip level %u of a texture with %u",
             rel_lvl, max_rel_lvl + 1);
         return -1;
      }
      zs_lvl = t->view_first_level + rel_lvl;

      unsigned rel_lyr = draw->has_depth_level_slice ? draw->depth_slice : 0;
      unsigned max_slices = (t->res->target == PIPE_TEXTURE_3D)
                               ? u_minify(t->res->depth0, zs_lvl)
                               : (t->view_last_layer - t->view_first_layer + 1);
      unsigned base_lyr = (t->res->target == PIPE_TEXTURE_3D) ? 0 : t->view_first_layer;
      unsigned hard_max_lyr = (t->res->target == PIPE_TEXTURE_3D)
                                 ? u_minify(t->res->depth0, zs_lvl)
                                 : t->res->array_size;
      if (rel_lyr >= max_slices || base_lyr + rel_lyr >= hard_max_lyr) {
         say(why, why_size, "the depth attachment requests slice %u of a texture with %u",
             rel_lyr, max_slices);
         return -1;
      }
      zs_lyr = base_lyr + rel_lyr;

      unsigned tw = u_minify(t->res->width0, zs_lvl);
      unsigned th = u_minify(t->res->height0 ? t->res->height0 : 1, zs_lvl);
      if (draw->color_count == 0) {
         w = tw;        /* a depth-only pass: the depth attachment is the pass's size */
         h = th;
      } else if (tw != w || th != h) {
         say(why, why_size, "the depth attachment is %ux%u and colour attachment 0 is %ux%u",
             tw, th, w, h);
         return -1;
      }
   }"""
)

replace_exact(
    "src/compiler/air/air_metal.c",
    """   struct pipe_framebuffer_state fb = { .width = w, .height = h,
                                        .nr_cbufs = draw->color_count,
                                        .samples = samples };
   for (unsigned i = 0; i < draw->color_count; i++) {
      struct rwa_texture *t = (struct rwa_texture *)draw->color[i];
      fb.cbufs[i] = (struct pipe_surface){
         .format = t->view_format,
         .texture = t->res,
         .level = t->view_first_level,
         .first_layer = t->view_first_layer,
         .last_layer = t->view_last_layer,
      };
   }
   if (draw->depth) {
      struct rwa_texture *t = (struct rwa_texture *)draw->depth;
      fb.zsbuf = (struct pipe_surface){
         .format = t->view_format,
         .texture = t->res,
         .level = t->view_first_level,
         .first_layer = t->view_first_layer,
         .last_layer = t->view_last_layer,
      };
   }""",
    """   struct pipe_framebuffer_state fb = { .width = w, .height = h,
                                        .nr_cbufs = draw->color_count,
                                        .samples = samples };
   for (unsigned i = 0; i < draw->color_count; i++) {
      struct rwa_texture *t = (struct rwa_texture *)draw->color[i];
      unsigned last_lyr = draw->color_slices
                             ? cbuf_lyr[i]
                             : ((t->res->target == PIPE_TEXTURE_3D) ? cbuf_lyr[i] : t->view_last_layer);
      fb.cbufs[i] = (struct pipe_surface){
         .format = t->view_format,
         .texture = t->res,
         .level = cbuf_lvl[i],
         .first_layer = cbuf_lyr[i],
         .last_layer = last_lyr,
      };
   }
   if (draw->depth) {
      struct rwa_texture *t = (struct rwa_texture *)draw->depth;
      unsigned last_lyr = draw->has_depth_level_slice
                             ? zs_lyr
                             : ((t->res->target == PIPE_TEXTURE_3D) ? zs_lyr : t->view_last_layer);
      fb.zsbuf = (struct pipe_surface){
         .format = t->view_format,
         .texture = t->res,
         .level = zs_lvl,
         .first_layer = zs_lyr,
         .last_layer = last_lyr,
      };
   }"""
)

replace_exact(
    "src/compiler/air/air_metal.c",
    """   pipe->set_framebuffer_state(pipe, &fb);""",
    """   if (!device->cur_fb_valid || !util_framebuffer_state_equal(&device->cur_fb, &fb)) {
      pipe->set_framebuffer_state(pipe, &fb);
      util_copy_framebuffer_state(&device->cur_fb, &fb);
      device->cur_fb_valid = true;
   }"""
)

replace_exact(
    "src/compiler/air/air_metal.c",
    """   pipe->bind_blend_state(pipe, render->blend);
   /* The caller's depth/stencil state, or the pipeline's zeroed one, which is Metal's
    * behaviour with no MTLDepthStencilState set: no test and no write.
    */
   pipe->bind_depth_stencil_alpha_state(pipe, draw->depth_stencil ? draw->depth_stencil->cso
                                                                  : render->dsa);
   /* Metal keeps the reference value on the encoder and not in the state object, so it
    * is set per draw. Gallium's is one byte per face, which is the stencil buffer's
    * width; Metal's is a uint32 and only those bits can match anything.
    */
   pipe->set_stencil_ref(pipe, (struct pipe_stencil_ref){
      .ref_value = { (uint8_t)(draw->stencil_reference[0] & 0xff),
                     (uint8_t)(draw->stencil_reference[1] & 0xff) } });
   pipe->bind_rasterizer_state(pipe, draw->scissor && render->rast_scissor ? render->rast_scissor : render->rast);""",
    """   pipe->bind_blend_state(pipe, render->blend);
   {
      struct pipe_blend_color bc = { { 0.0f, 0.0f, 0.0f, 0.0f } };
      if (draw->blend_color) {
         bc.color[0] = draw->blend_color[0];
         bc.color[1] = draw->blend_color[1];
         bc.color[2] = draw->blend_color[2];
         bc.color[3] = draw->blend_color[3];
      }
      if (!device->cur_blend_color_valid ||
          memcmp(&device->cur_blend_color, &bc, sizeof(bc)) != 0) {
         pipe->set_blend_color(pipe, &bc);
         device->cur_blend_color = bc;
         device->cur_blend_color_valid = true;
      }
   }
   /* The caller's depth/stencil state, or the pipeline's zeroed one, which is Metal's
    * behaviour with no MTLDepthStencilState set: no test and no write.
    */
   pipe->bind_depth_stencil_alpha_state(pipe, draw->depth_stencil ? draw->depth_stencil->cso
                                                                  : render->dsa);
   /* Metal keeps the reference value on the encoder and not in the state object, so it
    * is set per draw. Gallium's is one byte per face, which is the stencil buffer's
    * width; Metal's is a uint32 and only those bits can match anything.
    */
   pipe->set_stencil_ref(pipe, (struct pipe_stencil_ref){
      .ref_value = { (uint8_t)(draw->stencil_reference[0] & 0xff),
                     (uint8_t)(draw->stencil_reference[1] & 0xff) } });
   {
      void *rast_cso = NULL;
      if (draw->raster_valid != 0) {
         if (draw->cull_mode > 3) {
            say(why, why_size, "cull mode %u is not one of MTLCullMode's values",
                draw->cull_mode);
            return -1;
         }
         rast_cso = rwa_get_cached_rast(device, draw, draw->scissor != NULL,
                                        zs_format != 0, samples > 1);
         if (!rast_cso) {
            say(why, why_size, "%s would not make the rasterizer state for this draw",
                rwa_device_name(device));
            return -1;
         }
      } else if (!draw->scissor && !zs_format && samples <= 1 && device->rast) {
         rast_cso = device->rast;
      } else {
         rast_cso = (draw->scissor && render->rast_scissor) ? render->rast_scissor : render->rast;
      }
      pipe->bind_rasterizer_state(pipe, rast_cso);
   }"""
)

replace_exact(
    "src/compiler/air/air_metal.c",
    """unbind:
   unbind_stage(device, MESA_SHADER_FRAGMENT, &fbound);
   if (!render->generated_vertex)
      unbind_stage(device, MESA_SHADER_VERTEX, &vbound);
   /* The framebuffer is released before the caller's next call, which may be
    * rwa_texture_destroy on one of these attachments: a context still holding a surface
    * of a freed resource is the same trap as a bound sampler state (rwa_sampler_destroy).
    * The surfaces themselves are the textures' own (rwa_texture.rt) and stay.
    */
   pipe->set_framebuffer_state(pipe, &(struct pipe_framebuffer_state){ 0 });
   rwa_draw_ns[5] += os_time_get_nano() - t5;
   rwa_draw_ns[6]++;
   return rc;""",
    """unbind:
   unbind_stage(device, MESA_SHADER_FRAGMENT, &fbound);
   if (!render->generated_vertex)
      unbind_stage(device, MESA_SHADER_VERTEX, &vbound);
   /* Keep device->cur_fb hot across consecutive draws into the same pass so Panfrost
    * preserves ctx->batch without re-dirtying all state on every quad. cur_fb is unbound
    * on rwa_flush_seq, rwa_finish, rwa_render_clear*, rwa_texture_destroy, and close.
    */
   rwa_draw_ns[5] += os_time_get_nano() - t5;
   rwa_draw_ns[6]++;
   return rc;"""
)
