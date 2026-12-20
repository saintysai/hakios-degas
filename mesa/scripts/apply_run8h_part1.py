#!/usr/bin/env python3
from pathlib import Path

ROOT = Path("/home/boxd/HakiOS-degas/work/degas-mali-mesa-07/mesa-26.2.5")

def replace_exact(rel_path: str, old: str, new: str) -> None:
    p = ROOT / rel_path
    txt = p.read_text()
    cnt = txt.count(old)
    if cnt != 1:
        raise RuntimeError(f"{rel_path}: expected 1 match, got {cnt}")
    p.write_text(txt.replace(old, new, 1))
    print(f"OK: {rel_path}")

# 0. air_metal.h exact locked ABI contract
replace_exact(
    "src/compiler/air/air_metal.h",
    """\tconst float *viewport;
\tconst unsigned *scissor;
\tunsigned color_clear_mask;
\tconst float (*color_clear_colors)[4];
};""",
    """\tconst float *viewport;
\tconst unsigned *scissor;
\tunsigned color_clear_mask;
\tconst float (*color_clear_colors)[4];
\tconst float *blend_color;
\tunsigned raster_valid;
\tunsigned cull_mode;
\tunsigned front_ccw;
\tunsigned fill_wireframe;
\tunsigned depth_clip_clamp;
\tfloat depth_bias;
\tfloat depth_slope_scale;
\tfloat depth_bias_clamp;
\tconst unsigned *color_levels;
\tconst unsigned *color_slices;
\tunsigned has_depth_level_slice;
\tunsigned depth_level;
\tunsigned depth_slice;
};"""
)

# 1a. pan_cmdstream.h: pan_allow_forward_pixel_to_kill
replace_exact(
    "src/gallium/drivers/panfrost/pan_cmdstream.h",
    """static inline bool
pan_allow_forward_pixel_to_kill(struct panfrost_context *ctx,
                                struct panfrost_compiled_shader *fs)
{
   /* Track if any colour buffer is reused across draws, either
    * from reading it directly, or from failing to write it
    */
   unsigned rt_mask = ctx->fb_rt_mask;
   uint64_t rt_written = (fs->info.outputs_written >> FRAG_RESULT_DATA0) &
                         ctx->blend->enabled_mask;
   bool blend_reads_dest = (ctx->blend->load_dest_mask & rt_mask);
   bool alpha_to_coverage = ctx->blend->base.alpha_to_coverage;

   return fs->info.fs.can_fpk && !(rt_mask & ~rt_written) &&
          !alpha_to_coverage && !blend_reads_dest;
}""",
    """static inline bool
pan_allow_forward_pixel_to_kill(struct panfrost_context *ctx,
                                struct panfrost_compiled_shader *fs)
{
   /* Track if any colour buffer is reused across draws, either
    * from reading it directly, or from failing to write it
    */
   unsigned rt_mask = ctx->fb_rt_mask;
   uint64_t rt_written = (fs->info.outputs_written >> FRAG_RESULT_DATA0) &
                         ctx->blend->enabled_mask & rt_mask;
   uint64_t rt_read = ((fs->info.fs.outputs_read >> FRAG_RESULT_DATA0) |
                       (ctx->blend->load_dest_mask & ctx->blend->enabled_mask)) &
                      rt_mask;
   if (fs->info.fs.outputs_read & BITFIELD64_BIT(FRAG_RESULT_COLOR))
      rt_read |= rt_mask;
   bool blend_reads_dest =
      (ctx->blend->load_dest_mask & ctx->blend->enabled_mask & rt_mask) != 0;
   bool alpha_to_coverage = ctx->blend->base.alpha_to_coverage;

   return fs->info.fs.can_fpk && !fs->info.fs.outputs_read &&
          !(rt_mask & ~rt_written) && !(rt_read & rt_written) &&
          !alpha_to_coverage && !blend_reads_dest;
}"""
)

# 1b. pan_csf.c: remove hardcoded DCD2=0 and pack/emit DCD_FLAGS_2
replace_exact(
    "src/gallium/drivers/panfrost/pan_csf.c",
    """   cs_move32_to(b, cs_sr_reg32(b, IDVS, GLOBAL_ATTRIBUTE_OFFSET), 0);
   cs_move32_to(b, cs_sr_reg32(b, IDVS, INSTANCE_OFFSET), 0);
   cs_move32_to(b, cs_sr_reg32(b, IDVS, DCD2), 0);""",
    """   cs_move32_to(b, cs_sr_reg32(b, IDVS, GLOBAL_ATTRIBUTE_OFFSET), 0);
   cs_move32_to(b, cs_sr_reg32(b, IDVS, INSTANCE_OFFSET), 0);"""
)

replace_exact(
    "src/gallium/drivers/panfrost/pan_csf.c",
    """   struct mali_dcd_flags_0_packed dcd_flags0;
   struct mali_dcd_flags_1_packed dcd_flags1;""",
    """   struct mali_dcd_flags_0_packed dcd_flags0;
   struct mali_dcd_flags_1_packed dcd_flags1;
   struct mali_dcd_flags_2_packed dcd_flags2;
   uint32_t rt_written = 0;
   uint32_t rt_read = 0;

   if (fs_required) {
      rt_written = (fs->info.outputs_written >> FRAG_RESULT_DATA0) &
                   ctx->fb_rt_mask & ctx->blend->enabled_mask;

      uint32_t shader_rt_read = fs->info.fs.outputs_read >> FRAG_RESULT_DATA0;
      if (fs->info.fs.outputs_read & BITFIELD64_BIT(FRAG_RESULT_COLOR))
         shader_rt_read |= ctx->fb_rt_mask;

      uint32_t blend_rt_read = 0;
      for (unsigned i = 0; i < ctx->pipe_framebuffer.nr_cbufs; ++i) {
         if ((ctx->fb_rt_mask & (1u << i)) &&
             ctx->blend->info[i].enabled &&
             ctx->blend->info[i].load_dest)
            blend_rt_read |= (1u << i);
      }

      rt_read = (shader_rt_read & ctx->fb_rt_mask) | blend_rt_read;
   }"""
)

replace_exact(
    "src/gallium/drivers/panfrost/pan_csf.c",
    """   pan_pack(&dcd_flags1, DCD_FLAGS_1, cfg) {
      cfg.sample_mask = rast->multisample ? ctx->sample_mask : 0xFFFF;

      if (fs_required) {
         /* See JM Valhall equivalent code */
         cfg.render_target_mask =
            (fs->info.outputs_written >> FRAG_RESULT_DATA0) & ctx->fb_rt_mask;
      }
   }

   cs_move32_to(b, cs_sr_reg32(b, IDVS, DCD0), dcd_flags0.opaque[0]);
   cs_move32_to(b, cs_sr_reg32(b, IDVS, DCD1), dcd_flags1.opaque[0]);""",
    """   pan_pack(&dcd_flags1, DCD_FLAGS_1, cfg) {
      cfg.sample_mask = rast->multisample ? ctx->sample_mask : 0xFFFF;

      if (fs_required) {
         /* See JM Valhall equivalent code */
         cfg.render_target_mask = rt_written;
      }
   }

   pan_pack(&dcd_flags2, DCD_FLAGS_2, cfg) {
      cfg.read_mask = rt_read;
      cfg.write_mask = rt_written;
#if PAN_ARCH >= 12
      if (fs_required) {
         cfg.no_shader_depth_read =
            !(fs->info.fs.outputs_read & BITFIELD64_BIT(FRAG_RESULT_DEPTH));
         cfg.no_shader_stencil_read =
            !(fs->info.fs.outputs_read & BITFIELD64_BIT(FRAG_RESULT_STENCIL));
      }
#endif
   }

   cs_move32_to(b, cs_sr_reg32(b, IDVS, DCD0), dcd_flags0.opaque[0]);
   cs_move32_to(b, cs_sr_reg32(b, IDVS, DCD1), dcd_flags1.opaque[0]);
   cs_move32_to(b, cs_sr_reg32(b, IDVS, DCD2), dcd_flags2.opaque[0]);"""
)

# 2. pan_fb_preload.c: Valhall MRT preload_rt_mask on flags_1 and flags_2
replace_exact(
    "src/gallium/drivers/panfrost/pan_fb_preload.c",
    """   pan_pack(out, DRAW, cfg) {
      if (zs) {
         /* ZS_EMIT requires late update/kill */
         cfg.flags_0.zs_update_operation = MALI_PIXEL_KILL_FORCE_LATE;
         cfg.flags_0.pixel_kill_operation = MALI_PIXEL_KILL_FORCE_LATE;
         cfg.blend_count = 0;
      } else {
         /* Skipping ATEST requires forcing Z/S */
         cfg.flags_0.zs_update_operation = MALI_PIXEL_KILL_FORCE_EARLY;
         cfg.flags_0.pixel_kill_operation = MALI_PIXEL_KILL_FORCE_EARLY;

         cfg.blend = blend.gpu;
         cfg.blend_count = bd_count;
         cfg.flags_1.render_target_mask = 0x1;
      }""",
    """   uint32_t preload_rt_mask =
      zs ? 0x1 : ((preload_shader->info.outputs_written >> FRAG_RESULT_DATA0) & 0xff);

   pan_pack(out, DRAW, cfg) {
      if (zs) {
         /* ZS_EMIT requires late update/kill */
         cfg.flags_0.zs_update_operation = MALI_PIXEL_KILL_FORCE_LATE;
         cfg.flags_0.pixel_kill_operation = MALI_PIXEL_KILL_FORCE_LATE;
         cfg.blend_count = 0;
      } else {
         /* Skipping ATEST requires forcing Z/S */
         cfg.flags_0.zs_update_operation = MALI_PIXEL_KILL_FORCE_EARLY;
         cfg.flags_0.pixel_kill_operation = MALI_PIXEL_KILL_FORCE_EARLY;

         cfg.blend = blend.gpu;
         cfg.blend_count = bd_count;
         cfg.flags_1.render_target_mask = preload_rt_mask ? preload_rt_mask : 0x1;
#if PAN_ARCH >= 10
         cfg.flags_2.write_mask = preload_rt_mask ? preload_rt_mask : 0x1;
#endif
      }
#if PAN_ARCH >= 12
      cfg.flags_2.no_shader_depth_read = true;
      cfg.flags_2.no_shader_stencil_read = true;
#endif"""
)

# 3. air_to_nir.c: skip undef MRT return struct fields
replace_exact(
    "src/compiler/air/air_to_nir.c",
    """         if (!v->elems[i] || v->elems[i]->kind != AIR_VAL_SSA)
            continue; /* a field left undef is a target nothing writes */""",
    """         if (!v->elems[i] || v->elems[i]->kind != AIR_VAL_SSA ||
             nir_def_instr(v->elems[i]->def)->type == nir_instr_type_undef)
            continue; /* a field left undef is a target nothing writes */"""
)
