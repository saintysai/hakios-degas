#!/usr/bin/env python3
from pathlib import Path

TARGET = Path("/home/boxd/HakiOS-degas/work/degas-mali-mesa-08/mesa-26.2.5/src/compiler/air/air_metal.c")
txt = TARGET.read_text()

def replace_exact(old: str, new: str, label: str) -> None:
    global txt
    cnt = txt.count(old)
    if cnt != 1:
        raise RuntimeError(f"[{label}] expected 1 match, got {cnt}")
    txt = txt.replace(old, new, 1)
    print(f"OK: {label}")

# 1. Track per-stage bound sampler views and sampler states on struct rwa_device
replace_exact(
    """   bool cur_blend_color_valid;
   struct pipe_blend_color cur_blend_color;""",
    """   bool cur_blend_color_valid;
   struct pipe_blend_color cur_blend_color;

   unsigned stage_bound_views[MESA_SHADER_STAGES];
   struct pipe_sampler_view *stage_views[MESA_SHADER_STAGES][RWA_MAX_TEXTURES];
   bool stage_views_clean[MESA_SHADER_STAGES];
   unsigned stage_bound_samplers[MESA_SHADER_STAGES];
   void *stage_samplers[MESA_SHADER_STAGES][RWA_MAX_TEXTURES];
   bool stage_samplers_clean[MESA_SHADER_STAGES];""",
    "rwa_device stage_bound_views/samplers fields"
)

# 2. Add deferred unbind & mixed-size FBO surface helpers right after rwa_unbind_cur_fb
replace_exact(
    """static void
rwa_unbind_cur_fb(struct rwa_device *device)
{
   if (!device || !device->cur_fb_valid)
      return;
   if (device->pipe)
      device->pipe->set_framebuffer_state(device->pipe,
                                          &(struct pipe_framebuffer_state){ 0 });
   util_unreference_framebuffer_state(&device->cur_fb);
   device->cur_fb_valid = false;
}""",
    """static void
rwa_dirty_stage_views(struct rwa_device *device)
{
   if (!device)
      return;
   memset(device->stage_views_clean, 0, sizeof(device->stage_views_clean));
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
   rwa_dirty_stage_views(device);
}

static void
rwa_unbind_stage_views(struct rwa_device *device, mesa_shader_stage stage)
{
   if (!device || (unsigned)stage >= MESA_SHADER_STAGES)
      return;
   unsigned n = device->stage_bound_views[stage];
   device->stage_views_clean[stage] = false;
   if (!n)
      return;
   if (device->pipe)
      device->pipe->set_sampler_views(device->pipe, stage, 0, 0, n, NULL);
   memset(device->stage_views[stage], 0, n * sizeof(device->stage_views[stage][0]));
   device->stage_bound_views[stage] = 0;
}

static void
rwa_unbind_all_views(struct rwa_device *device)
{
   if (!device)
      return;
   for (unsigned s = 0; s < MESA_SHADER_STAGES; s++)
      rwa_unbind_stage_views(device, (mesa_shader_stage)s);
}

static bool
rwa_res_or_view_in_bound_views(const struct rwa_device *device,
                               const struct pipe_resource *res,
                               const struct pipe_sampler_view *view)
{
   if (!device || (!res && !view))
      return false;
   for (unsigned s = 0; s < MESA_SHADER_STAGES; s++) {
      unsigned n = device->stage_bound_views[s];
      for (unsigned i = 0; i < n; i++) {
         const struct pipe_sampler_view *v = device->stage_views[s][i];
         if (!v)
            continue;
         if ((view && v == view) || (res && v->texture == res))
            return true;
      }
   }
   return false;
}

static void
rwa_unbind_stage_samplers(struct rwa_device *device, mesa_shader_stage stage)
{
   if (!device || (unsigned)stage >= MESA_SHADER_STAGES)
      return;
   unsigned n = device->stage_bound_samplers[stage];
   device->stage_samplers_clean[stage] = false;
   if (!n)
      return;
   if (device->pipe) {
      void *none[RWA_MAX_TEXTURES] = { 0 };
      device->pipe->bind_sampler_states(device->pipe, stage, 0, n, none);
   }
   memset(device->stage_samplers[stage], 0, n * sizeof(device->stage_samplers[stage][0]));
   device->stage_bound_samplers[stage] = 0;
}

static void
rwa_unbind_all_samplers(struct rwa_device *device)
{
   if (!device)
      return;
   for (unsigned s = 0; s < MESA_SHADER_STAGES; s++)
      rwa_unbind_stage_samplers(device, (mesa_shader_stage)s);
}

static bool
rwa_sampler_cso_is_bound(const struct rwa_device *device, const void *cso)
{
   if (!device || !cso)
      return false;
   for (unsigned s = 0; s < MESA_SHADER_STAGES; s++) {
      unsigned n = device->stage_bound_samplers[s];
      for (unsigned i = 0; i < n; i++) {
         if (device->stage_samplers[s][i] == cso)
            return true;
      }
   }
   return false;
}

static bool
rwa_fb_has_oversized_surface(const struct pipe_framebuffer_state *fb)
{
   for (unsigned i = 0; i < fb->nr_cbufs; i++) {
      if (!fb->cbufs[i].texture)
         continue;
      if (pipe_surface_width(&fb->cbufs[i]) > fb->width ||
          pipe_surface_height(&fb->cbufs[i]) > fb->height)
         return true;
   }
   if (fb->zsbuf.texture) {
      if (pipe_surface_width(&fb->zsbuf) > fb->width ||
          pipe_surface_height(&fb->zsbuf) > fb->height)
         return true;
   }
   return false;
}""",
    "deferred unbind and oversized surface helpers"
)

# 3. rwa_device_close: unbind deferred views & samplers before destroying default_sampler / blank_view / pipe
replace_exact(
    """   if (!device)
      return;
   rwa_unbind_cur_fb(device);""",
    """   if (!device)
      return;
   rwa_unbind_cur_fb(device);
   rwa_unbind_all_views(device);
   rwa_unbind_all_samplers(device);""",
    "rwa_device_close unbind views & samplers"
)

# 4. rwa_texture_destroy: unbind deferred views referencing texture->res or texture->view & release view cleanly
replace_exact(
    """   if (rwa_res_in_cur_fb(texture->device, texture->res))
      rwa_unbind_cur_fb(texture->device);
   if (texture->view)
      texture->device->pipe->sampler_view_destroy(texture->device->pipe, texture->view);""",
    """   if (rwa_res_in_cur_fb(texture->device, texture->res))
      rwa_unbind_cur_fb(texture->device);
   if (rwa_res_or_view_in_bound_views(texture->device, texture->res, texture->view))
      rwa_unbind_all_views(texture->device);
   if (texture->view)
      pipe_sampler_view_reference(&texture->view, NULL);""",
    "rwa_texture_destroy unbind deferred views"
)

# 5. rwa_texture_write & rwa_texture_copy & rwa_texture_mipmaps: keep cached stage bindings coherent
replace_exact(
    """   texture->device->pipe->texture_subdata(texture->device->pipe, texture->res,
                                          texture->view_first_level + level,
                                          PIPE_MAP_WRITE, &box, bytes, row,
                                          row * box.height);
   return 0;
}""",
    """   texture->device->pipe->texture_subdata(texture->device->pipe, texture->res,
                                          texture->view_first_level + level,
                                          PIPE_MAP_WRITE, &box, bytes, row,
                                          row * box.height);
   rwa_dirty_stage_views(texture->device);
   return 0;
}""",
    "rwa_texture_write dirty stage views"
)

replace_exact(
    """   if (drawable && src->res->nr_samples <= 1 && dst->view_format == src->view_format) {
      rwa_unbind_cur_fb(dst->device);
      dst->device->cur_blend_color_valid = false;""",
    """   if (drawable && src->res->nr_samples <= 1 && dst->view_format == src->view_format) {
      rwa_unbind_cur_fb(dst->device);
      rwa_unbind_all_views(dst->device);
      rwa_unbind_all_samplers(dst->device);
      dst->device->cur_blend_color_valid = false;""",
    "rwa_texture_copy blit unbind views/samplers"
)

replace_exact(
    """   pipe->resource_copy_region(pipe, dst->res, abs_dst_level, dst_origin[0], dst_origin[1],
                              abs_dst_z, src->res, abs_src_level, &from);
   return 0;""",
    """   pipe->resource_copy_region(pipe, dst->res, abs_dst_level, dst_origin[0], dst_origin[1],
                              abs_dst_z, src->res, abs_src_level, &from);
   rwa_dirty_stage_views(dst->device);
   return 0;""",
    "rwa_texture_copy resource_copy_region dirty stage views"
)

replace_exact(
    """   rwa_unbind_cur_fb(texture->device);
   texture->device->cur_blend_color_valid = false;
   unsigned first_layer = texture->view_target == PIPE_TEXTURE_3D ? 0 : texture->view_first_layer;""",
    """   rwa_unbind_cur_fb(texture->device);
   rwa_unbind_all_views(texture->device);
   rwa_unbind_all_samplers(texture->device);
   texture->device->cur_blend_color_valid = false;
   unsigned first_layer = texture->view_target == PIPE_TEXTURE_3D ? 0 : texture->view_first_layer;""",
    "rwa_texture_mipmaps unbind views/samplers"
)

# 6. [P0] rwa_render_clear_mrt: MIN2 across all bound color + depth attachments + exact software clear bounds
replace_exact(
    """   struct pipe_context *pipe = device->pipe;
   struct pipe_framebuffer_state fb = { 0 };

   for (unsigned i = 0; i < color_count && i < PIPE_MAX_COLOR_BUFS; i++) {
      struct rwa_texture *t = color ? color[i] : NULL;

      if (!t || !t->res)
         continue;
      fb.cbufs[i] = (struct pipe_surface){
         .format = t->view_format,
         .texture = t->res,
         .level = t->view_first_level,
         .first_layer = t->view_first_layer,
         .last_layer = t->view_last_layer,
      };
      fb.nr_cbufs = i + 1;
      fb.width = t->shape.width;
      fb.height = t->shape.height ? t->shape.height : 1;
   }
   if (depth && depth->res) {
      fb.zsbuf = (struct pipe_surface){
         .format = depth->view_format,
         .texture = depth->res,
         .level = depth->view_first_level,
         .first_layer = depth->view_first_layer,
         .last_layer = depth->view_last_layer,
      };
      if (!fb.width) {
         fb.width = depth->shape.width;
         fb.height = depth->shape.height ? depth->shape.height : 1;
      }
   }
   if (!fb.width)
      return 0;

   unsigned ds_mask = 0;
   if (clear_depth && fb.zsbuf.texture && format_has_depth(depth->view_format))
      ds_mask |= PIPE_CLEAR_DEPTH;
   if (clear_stencil && fb.zsbuf.texture && format_has_stencil(depth->view_format))
      ds_mask |= PIPE_CLEAR_STENCIL;

   double dval = clear_depth ? (double)*clear_depth : 0.0;
   unsigned sval = clear_stencil ? (*clear_stencil & 0xffu) : 0u;

   pipe->set_framebuffer_state(pipe, &fb);
   if (clear_mask && clear_colors) {
      for (unsigned i = 0; i < fb.nr_cbufs; i++) {
         if (!(clear_mask & (1u << i)) || !fb.cbufs[i].texture)
            continue;
         union pipe_color_union col = { 0 };
         for (unsigned c = 0; c < 4; c++)
            col.f[c] = clear_colors[i][c];
         unsigned m = (PIPE_CLEAR_COLOR0 << i) | ds_mask;
         pipe->clear(pipe, m, 0xf, 0xff, NULL, &col, dval, sval);
         ds_mask = 0;
      }
   }
   if (ds_mask) {
      union pipe_color_union zero = { 0 };
      pipe->clear(pipe, ds_mask, 0xf, 0xff, NULL, &zero, dval, sval);
   }
   pipe->set_framebuffer_state(pipe, &(struct pipe_framebuffer_state){ 0 });
   util_unreference_framebuffer_state(&device->cur_fb);
   device->cur_fb_valid = false;
   return 0;""",
    """   struct pipe_context *pipe = device->pipe;
   struct pipe_framebuffer_state fb = { 0 };
   unsigned min_w = ~0u, min_h = ~0u;

   for (unsigned i = 0; i < color_count && i < PIPE_MAX_COLOR_BUFS; i++) {
      struct rwa_texture *t = color ? color[i] : NULL;

      if (!t || !t->res)
         continue;
      unsigned tw = u_minify(t->res->width0, t->view_first_level);
      unsigned th = u_minify(t->res->height0 ? t->res->height0 : 1, t->view_first_level);
      fb.cbufs[i] = (struct pipe_surface){
         .format = t->view_format,
         .texture = t->res,
         .level = t->view_first_level,
         .first_layer = t->view_first_layer,
         .last_layer = t->view_last_layer,
      };
      fb.nr_cbufs = i + 1;
      min_w = MIN2(min_w, tw);
      min_h = MIN2(min_h, th);
   }
   if (depth && depth->res) {
      unsigned tw = u_minify(depth->res->width0, depth->view_first_level);
      unsigned th = u_minify(depth->res->height0 ? depth->res->height0 : 1, depth->view_first_level);
      fb.zsbuf = (struct pipe_surface){
         .format = depth->view_format,
         .texture = depth->res,
         .level = depth->view_first_level,
         .first_layer = depth->view_first_layer,
         .last_layer = depth->view_last_layer,
      };
      min_w = MIN2(min_w, tw);
      min_h = MIN2(min_h, th);
   }
   if (min_w == ~0u || min_h == ~0u || min_w == 0 || min_h == 0)
      return 0;
   fb.width = min_w;
   fb.height = min_h;

   unsigned ds_mask = 0;
   if (clear_depth && fb.zsbuf.texture && format_has_depth(depth->view_format))
      ds_mask |= PIPE_CLEAR_DEPTH;
   if (clear_stencil && fb.zsbuf.texture && format_has_stencil(depth->view_format))
      ds_mask |= PIPE_CLEAR_STENCIL;

   double dval = clear_depth ? (double)*clear_depth : 0.0;
   unsigned sval = clear_stencil ? (*clear_stencil & 0xffu) : 0u;

   if (device->software && rwa_fb_has_oversized_surface(&fb)) {
      pipe->set_framebuffer_state(pipe, &(struct pipe_framebuffer_state){ 0 });
      util_unreference_framebuffer_state(&device->cur_fb);
      device->cur_fb_valid = false;
      if (clear_mask && clear_colors && pipe->clear_render_target) {
         for (unsigned i = 0; i < fb.nr_cbufs; i++) {
            if (!(clear_mask & (1u << i)) || !fb.cbufs[i].texture)
               continue;
            union pipe_color_union col = { 0 };
            for (unsigned c = 0; c < 4; c++)
               col.f[c] = clear_colors[i][c];
            pipe->clear_render_target(pipe, &fb.cbufs[i], &col, 0, 0,
                                      fb.width, fb.height, false);
         }
      }
      if (ds_mask && fb.zsbuf.texture && pipe->clear_depth_stencil) {
         pipe->clear_depth_stencil(pipe, &fb.zsbuf, ds_mask, dval, sval,
                                   0, 0, fb.width, fb.height, false);
      }
      rwa_dirty_stage_views(device);
      return 0;
   }

   pipe->set_framebuffer_state(pipe, &fb);
   if (clear_mask && clear_colors) {
      for (unsigned i = 0; i < fb.nr_cbufs; i++) {
         if (!(clear_mask & (1u << i)) || !fb.cbufs[i].texture)
            continue;
         union pipe_color_union col = { 0 };
         for (unsigned c = 0; c < 4; c++)
            col.f[c] = clear_colors[i][c];
         unsigned m = (PIPE_CLEAR_COLOR0 << i) | ds_mask;
         pipe->clear(pipe, m, 0xf, 0xff, NULL, &col, dval, sval);
         ds_mask = 0;
      }
   }
   if (ds_mask) {
      union pipe_color_union zero = { 0 };
      pipe->clear(pipe, ds_mask, 0xf, 0xff, NULL, &zero, dval, sval);
   }
   pipe->set_framebuffer_state(pipe, &(struct pipe_framebuffer_state){ 0 });
   util_unreference_framebuffer_state(&device->cur_fb);
   device->cur_fb_valid = false;
   rwa_dirty_stage_views(device);
   return 0;""",
    "rwa_render_clear_mrt MIN2 + exact mixed-size software clear"
)

# 7. rwa_sampler_destroy & rwa_compute_destroy & rwa_render_destroy: unbind deferred samplers before delete_sampler_state
replace_exact(
    """   argbuf_scrub(sampler->device, NULL, NULL, sampler);
   sampler->device->pipe->delete_sampler_state(sampler->device->pipe, sampler->cso);
   sampler->device->pipe->delete_sampler_state(sampler->device->pipe,
                                               sampler->cso_compare);""",
    """   argbuf_scrub(sampler->device, NULL, NULL, sampler);
   if (rwa_sampler_cso_is_bound(sampler->device, sampler->cso) ||
       rwa_sampler_cso_is_bound(sampler->device, sampler->cso_compare))
      rwa_unbind_all_samplers(sampler->device);
   sampler->device->pipe->delete_sampler_state(sampler->device->pipe, sampler->cso);
   sampler->device->pipe->delete_sampler_state(sampler->device->pipe,
                                               sampler->cso_compare);""",
    "rwa_sampler_destroy unbind deferred samplers"
)

replace_exact(
    """   for (unsigned i = 0; i < RWA_MAX_TEXTURES; i++)
      if (compute->own_sampler[i])
         compute->device->pipe->delete_sampler_state(compute->device->pipe,
                                                     compute->own_sampler[i]);""",
    """   for (unsigned i = 0; i < RWA_MAX_TEXTURES; i++) {
      if (compute->own_sampler[i] &&
          rwa_sampler_cso_is_bound(compute->device, compute->own_sampler[i])) {
         rwa_unbind_all_samplers(compute->device);
         break;
      }
   }
   for (unsigned i = 0; i < RWA_MAX_TEXTURES; i++)
      if (compute->own_sampler[i])
         compute->device->pipe->delete_sampler_state(compute->device->pipe,
                                                     compute->own_sampler[i]);""",
    "rwa_compute_destroy unbind own_sampler if still bound"
)

replace_exact(
    """   for (unsigned i = 0; i < RWA_MAX_TEXTURES; i++) {
      if (render->frag_own_sampler[i])
         pipe->delete_sampler_state(pipe, render->frag_own_sampler[i]);
      if (render->vert_own_sampler[i])
         pipe->delete_sampler_state(pipe, render->vert_own_sampler[i]);
   }""",
    """   for (unsigned i = 0; i < RWA_MAX_TEXTURES; i++) {
      if ((render->frag_own_sampler[i] &&
           rwa_sampler_cso_is_bound(render->device, render->frag_own_sampler[i])) ||
          (render->vert_own_sampler[i] &&
           rwa_sampler_cso_is_bound(render->device, render->vert_own_sampler[i]))) {
         rwa_unbind_all_samplers(render->device);
         break;
      }
   }
   for (unsigned i = 0; i < RWA_MAX_TEXTURES; i++) {
      if (render->frag_own_sampler[i])
         pipe->delete_sampler_state(pipe, render->frag_own_sampler[i]);
      if (render->vert_own_sampler[i])
         pipe->delete_sampler_state(pipe, render->vert_own_sampler[i]);
   }""",
    "rwa_render_destroy unbind own_sampler if still bound"
)

# 8. [P1] bind_stage & unbind_stage: defer unbinding sampler_views & sampler_states + clear trailing slots cleanly
replace_exact(
    """   if (num_ssbo)
      pipe->set_shader_buffers(pipe, stage, 0, num_ssbo, sb, writable);
   if (num_views)
      pipe->set_sampler_views(pipe, stage, 0, num_views, 0, views);
   if (num_images)
      pipe->set_shader_images(pipe, stage, 0, num_images, 0, images);
   if (num_samplers)
      pipe->bind_sampler_states(pipe, stage, 0, num_samplers, samplers);

   bound->num_ssbo = num_ssbo;
   bound->num_views = num_views;
   bound->num_images = num_images;
   bound->num_samplers = num_samplers;
   return 0;
}

/* Take back the views, images and samplers once the fence is in, which is why it can be
 * done at all: the caller's next call may be rwa_texture_destroy or rwa_sampler_destroy,
 * and a Gallium context that still holds a sampler state is holding a pointer the next
 * delete_sampler_state frees -- softpipe's is a plain FREE (sp_state_sampler.c). The
 * buffers are left bound (see struct rwa_bound).
 */
static void
unbind_stage(struct rwa_device *device, mesa_shader_stage stage,
             const struct rwa_bound *bound)
{
   struct pipe_context *pipe = device->pipe;
   if (bound->num_ssbo)
      pipe->set_shader_buffers(pipe, stage, 0, bound->num_ssbo, NULL, 0);
   if (bound->num_views)
      pipe->set_sampler_views(pipe, stage, 0, 0, bound->num_views, NULL);
   if (bound->num_images)
      pipe->set_shader_images(pipe, stage, 0, 0, bound->num_images, NULL);
   if (bound->num_samplers) {
      void *none[RWA_MAX_TEXTURES] = { 0 };
      pipe->bind_sampler_states(pipe, stage, 0, bound->num_samplers, none);
   }
}""",
    """   if (num_ssbo)
      pipe->set_shader_buffers(pipe, stage, 0, num_ssbo, sb, writable);

   unsigned prev_views = device->stage_bound_views[stage];
   unsigned trailing_views = prev_views > num_views ? prev_views - num_views : 0;
   if (num_views || trailing_views) {
      if (!device->stage_views_clean[stage] ||
          num_views != prev_views ||
          (num_views &&
           memcmp(device->stage_views[stage], views,
                  num_views * sizeof(views[0])) != 0)) {
         pipe->set_sampler_views(pipe, stage, 0, num_views, trailing_views,
                                 num_views ? views : NULL);
         if (num_views)
            memcpy(device->stage_views[stage], views,
                   num_views * sizeof(views[0]));
         if (trailing_views)
            memset(&device->stage_views[stage][num_views], 0,
                   trailing_views * sizeof(views[0]));
         device->stage_bound_views[stage] = num_views;
      }
      device->stage_views_clean[stage] = true;
   }

   if (num_images)
      pipe->set_shader_images(pipe, stage, 0, num_images, 0, images);

   unsigned prev_samplers = device->stage_bound_samplers[stage];
   unsigned sampler_span = MAX2(num_samplers, prev_samplers);
   if (sampler_span) {
      if (!device->stage_samplers_clean[stage] ||
          num_samplers != prev_samplers ||
          (num_samplers &&
           memcmp(device->stage_samplers[stage], samplers,
                  num_samplers * sizeof(samplers[0])) != 0)) {
         pipe->bind_sampler_states(pipe, stage, 0, sampler_span, samplers);
         if (num_samplers)
            memcpy(device->stage_samplers[stage], samplers,
                   num_samplers * sizeof(samplers[0]));
         if (prev_samplers > num_samplers)
            memset(&device->stage_samplers[stage][num_samplers], 0,
                   (prev_samplers - num_samplers) * sizeof(samplers[0]));
         device->stage_bound_samplers[stage] = num_samplers;
      }
      device->stage_samplers_clean[stage] = true;
   }

   bound->num_ssbo = num_ssbo;
   bound->num_views = num_views;
   bound->num_images = num_images;
   bound->num_samplers = num_samplers;
   return 0;
}

/* SSBOs and writable shader images are released per draw/dispatch; sampler views and
 * sampler states stay cached on device->pipe across draws (clearing trailing slots on
 * bind) and are released on flush, finish, texture/sampler/pipeline destroy, and close.
 */
static void
unbind_stage(struct rwa_device *device, mesa_shader_stage stage,
             const struct rwa_bound *bound)
{
   struct pipe_context *pipe = device->pipe;
   if (bound->num_ssbo)
      pipe->set_shader_buffers(pipe, stage, 0, bound->num_ssbo, NULL, 0);
   if (bound->num_images)
      pipe->set_shader_images(pipe, stage, 0, 0, bound->num_images, NULL);
}""",
    "bind_stage & unbind_stage deferred sampler_views/sampler_states"
)

# 9. rwa_dispatch_threadgroup, rwa_flush_seq, rwa_finish
replace_exact(
    """   rwa_unbind_cur_fb(device);
   pipe->launch_grid(pipe, &grid);""",
    """   rwa_unbind_cur_fb(device);
   pipe->launch_grid(pipe, &grid);
   rwa_dirty_stage_views(device);""",
    "rwa_dispatch_threadgroup dirty stage views"
)

replace_exact(
    """uint64_t
rwa_flush_seq(struct rwa_device *device)
{
   RWA_GUARD();
   rwa_unbind_cur_fb(device);
   if (!hakios_drm_last_seq)
      return 0;""",
    """uint64_t
rwa_flush_seq(struct rwa_device *device)
{
   RWA_GUARD();
   if (!device)
      return 0;
   rwa_unbind_cur_fb(device);
   rwa_unbind_all_views(device);
   rwa_unbind_all_samplers(device);
   if (!hakios_drm_last_seq)
      return 0;""",
    "rwa_flush_seq unbind views & samplers"
)

replace_exact(
    """int
rwa_finish(struct rwa_device *device, char *why, size_t why_size)
{
   RWA_GUARD();
   rwa_unbind_cur_fb(device);
   return finish_or_say_why(device, false, "work", why, why_size);
}""",
    """int
rwa_finish(struct rwa_device *device, char *why, size_t why_size)
{
   RWA_GUARD();
   rwa_unbind_cur_fb(device);
   rwa_unbind_all_views(device);
   rwa_unbind_all_samplers(device);
   return finish_or_say_why(device, false, "work", why, why_size);
}""",
    "rwa_finish unbind views & samplers"
)

# 10. [P0] rwa_render_draw: MIN2 mixed-size MRT + depth dimensions
replace_exact(
    """   unsigned samples = render->shape.sample_count ? render->shape.sample_count : 1;
   unsigned w = 0, h = 0;
   unsigned cbuf_lvl[PIPE_MAX_COLOR_BUFS] = { 0 };""",
    """   unsigned samples = render->shape.sample_count ? render->shape.sample_count : 1;
   unsigned w = ~0u, h = ~0u;
   unsigned cbuf_lvl[PIPE_MAX_COLOR_BUFS] = { 0 };""",
    "rwa_render_draw init w=~0u, h=~0u"
)

replace_exact(
    """      unsigned tw = u_minify(t->res->width0, lvl);
      unsigned th = u_minify(t->res->height0 ? t->res->height0 : 1, lvl);
      if (i == 0) {
         w = tw;
         h = th;
      } else if (tw != w || th != h) {
         say(why, why_size, "colour attachment %u is %ux%u and attachment 0 is %ux%u", i,
             tw, th, w, h);
         return -1;
      }
   }""",
    """      unsigned tw = u_minify(t->res->width0, lvl);
      unsigned th = u_minify(t->res->height0 ? t->res->height0 : 1, lvl);
      w = MIN2(w, tw);
      h = MIN2(h, th);
   }""",
    "rwa_render_draw color MIN2"
)

replace_exact(
    """      unsigned tw = u_minify(t->res->width0, zs_lvl);
      unsigned th = u_minify(t->res->height0 ? t->res->height0 : 1, zs_lvl);
      if (draw->color_count == 0) {
         w = tw;        /* a depth-only pass: the depth attachment is the pass's size */
         h = th;
      } else if (tw != w || th != h) {
         say(why, why_size, "the depth attachment is %ux%u and colour attachment 0 is %ux%u",
             tw, th, w, h);
         return -1;
      }
   }""",
    """      unsigned tw = u_minify(t->res->width0, zs_lvl);
      unsigned th = u_minify(t->res->height0 ? t->res->height0 : 1, zs_lvl);
      w = MIN2(w, tw);
      h = MIN2(h, th);
   }
   if (w == ~0u || h == ~0u || w == 0 || h == 0) {
      say(why, why_size, "render pass has no attachment dimensions");
      return -1;
   }""",
    "rwa_render_draw depth MIN2 + empty dimension check"
)

# 11. rwa_render_draw: dirty stage views on cur_fb change + 64-bit scissor clamp + generated_vertex VS cleanup + mixed-size software load-clear
replace_exact(
    """   if (!device->cur_fb_valid || !util_framebuffer_state_equal(&device->cur_fb, &fb)) {
      pipe->set_framebuffer_state(pipe, &fb);
      util_copy_framebuffer_state(&device->cur_fb, &fb);
      device->cur_fb_valid = true;
   }""",
    """   if (!device->cur_fb_valid || !util_framebuffer_state_equal(&device->cur_fb, &fb)) {
      pipe->set_framebuffer_state(pipe, &fb);
      util_copy_framebuffer_state(&device->cur_fb, &fb);
      device->cur_fb_valid = true;
      rwa_dirty_stage_views(device);
   }""",
    "rwa_render_draw cur_fb switch dirty stage views"
)

replace_exact(
    """   if (draw->scissor) {
      unsigned x0 = MIN2(draw->scissor[0], w), y0 = MIN2(draw->scissor[1], h);
      unsigned x1 = MIN2(draw->scissor[0] + draw->scissor[2], w), y1 = MIN2(draw->scissor[1] + draw->scissor[3], h);

      pipe->set_scissor_states(pipe, 0, 1, &(struct pipe_scissor_state){
         .minx = x0, .miny = y0, .maxx = x1, .maxy = y1 });
   }""",
    """   if (draw->scissor) {
      uint64_t sx1 = (uint64_t)draw->scissor[0] + (uint64_t)draw->scissor[2];
      uint64_t sy1 = (uint64_t)draw->scissor[1] + (uint64_t)draw->scissor[3];
      unsigned x0 = MIN2(draw->scissor[0], w), y0 = MIN2(draw->scissor[1], h);
      unsigned x1 = (unsigned)MIN2(sx1, (uint64_t)w), y1 = (unsigned)MIN2(sy1, (uint64_t)h);

      pipe->set_scissor_states(pipe, 0, 1, &(struct pipe_scissor_state){
         .minx = x0, .miny = y0, .maxx = x1, .maxy = y1 });
   }""",
    "rwa_render_draw 64-bit scissor clamping"
)

replace_exact(
    """   if (!render->generated_vertex &&
       bind_stage(device, MESA_SHADER_VERTEX, &render->vinfo, render->vert_slots,
                  render->vert_own_sampler,
                  render->vert_compare_sampler,
                  &draw->vertex, draw->vertex_buffer_table, draw->vertex_buffer_table_count, vname,
                  &vbound, why, why_size) != 0)
      goto unbind;""",
    """   if (render->generated_vertex) {
      if (device->stage_bound_views[MESA_SHADER_VERTEX])
         rwa_unbind_stage_views(device, MESA_SHADER_VERTEX);
      if (device->stage_bound_samplers[MESA_SHADER_VERTEX])
         rwa_unbind_stage_samplers(device, MESA_SHADER_VERTEX);
   } else if (bind_stage(device, MESA_SHADER_VERTEX, &render->vinfo, render->vert_slots,
                         render->vert_own_sampler,
                         render->vert_compare_sampler,
                         &draw->vertex, draw->vertex_buffer_table, draw->vertex_buffer_table_count, vname,
                         &vbound, why, why_size) != 0) {
      goto unbind;
   }""",
    "rwa_render_draw generated_vertex trailing VS unbind"
)

replace_exact(
    """      if (draw->color_clear_mask && draw->color_clear_colors) {
         for (unsigned i = 0; i < draw->color_count; i++) {
            if (!(draw->color_clear_mask & (1u << i)))
               continue;
            union pipe_color_union col = { 0 };
            for (unsigned c = 0; c < 4; c++)
               col.f[c] = draw->color_clear_colors[i][c];
            unsigned m = (PIPE_CLEAR_COLOR0 << i) | ds_mask;
            pipe->clear(pipe, m, 0xf, 0xff, NULL, &col, dval, sval);
            ds_mask = 0;
         }
         if (ds_mask) {
            union pipe_color_union zero = { 0 };
            pipe->clear(pipe, ds_mask, 0xf, 0xff, NULL, &zero, dval, sval);
         }
      } else {
         union pipe_color_union clear = { 0 };
         unsigned mask = ds_mask;
         if (draw->clear_color && draw->color_count > 0) {
            for (unsigned c = 0; c < 4; c++)
               clear.f[c] = draw->clear_color[c];
            mask |= PIPE_CLEAR_COLOR0;
         }
         if (mask)
            pipe->clear(pipe, mask, 0xf, 0xff, NULL, &clear, dval, sval);
      }""",
    """      bool want_color_clear = (draw->color_clear_mask && draw->color_clear_colors) ||
                              (draw->clear_color && draw->color_count > 0);
      if ((want_color_clear || ds_mask) &&
          device->software && fb.samples <= 1 && rwa_fb_has_oversized_surface(&fb)) {
         pipe->set_framebuffer_state(pipe, &(struct pipe_framebuffer_state){ 0 });
         if (draw->color_clear_mask && draw->color_clear_colors && pipe->clear_render_target) {
            for (unsigned i = 0; i < draw->color_count; i++) {
               if (!(draw->color_clear_mask & (1u << i)) || !fb.cbufs[i].texture)
                  continue;
               union pipe_color_union col = { 0 };
               for (unsigned c = 0; c < 4; c++)
                  col.f[c] = draw->color_clear_colors[i][c];
               pipe->clear_render_target(pipe, &fb.cbufs[i], &col, 0, 0,
                                         fb.width, fb.height, false);
            }
         } else if (draw->clear_color && draw->color_count > 0 &&
                    fb.cbufs[0].texture && pipe->clear_render_target) {
            union pipe_color_union col = { 0 };
            for (unsigned c = 0; c < 4; c++)
               col.f[c] = draw->clear_color[c];
            pipe->clear_render_target(pipe, &fb.cbufs[0], &col, 0, 0,
                                      fb.width, fb.height, false);
         }
         if (ds_mask && fb.zsbuf.texture && pipe->clear_depth_stencil) {
            pipe->clear_depth_stencil(pipe, &fb.zsbuf, ds_mask, dval, sval,
                                      0, 0, fb.width, fb.height, false);
         }
         pipe->set_framebuffer_state(pipe, &fb);
      } else if (draw->color_clear_mask && draw->color_clear_colors) {
         for (unsigned i = 0; i < draw->color_count; i++) {
            if (!(draw->color_clear_mask & (1u << i)))
               continue;
            union pipe_color_union col = { 0 };
            for (unsigned c = 0; c < 4; c++)
               col.f[c] = draw->color_clear_colors[i][c];
            unsigned m = (PIPE_CLEAR_COLOR0 << i) | ds_mask;
            pipe->clear(pipe, m, 0xf, 0xff, NULL, &col, dval, sval);
            ds_mask = 0;
         }
         if (ds_mask) {
            union pipe_color_union zero = { 0 };
            pipe->clear(pipe, ds_mask, 0xf, 0xff, NULL, &zero, dval, sval);
         }
      } else {
         union pipe_color_union clear = { 0 };
         unsigned mask = ds_mask;
         if (draw->clear_color && draw->color_count > 0) {
            for (unsigned c = 0; c < 4; c++)
               clear.f[c] = draw->clear_color[c];
            mask |= PIPE_CLEAR_COLOR0;
         }
         if (mask)
            pipe->clear(pipe, mask, 0xf, 0xff, NULL, &clear, dval, sval);
      }""",
    "rwa_render_draw mixed-size software load-action clear"
)

TARGET.write_text(txt)
print("ALL 18 RUN 8I REPLACEMENTS APPLIED CLEANLY TO degas-mali-mesa-08!")
