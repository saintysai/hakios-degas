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

replace_exact(
    "src/compiler/air/air_metal.c",
    """         last_cbuf = cur_cbuf;
         last_zs = cur_zs;
      }
   }
   pipe->set_framebuffer_state(pipe, &fb);""",
    """         last_cbuf = cur_cbuf;
         last_zs = cur_zs;
      }
   }
   if (!device->cur_fb_valid || !util_framebuffer_state_equal(&device->cur_fb, &fb)) {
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
