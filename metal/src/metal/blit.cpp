/*
 * A blit encoder's work, run when its command buffer is committed: copies between textures and
 * buffers, a fill, a pass that only clears, a texture's mipmaps -- each one call of the library's.
 */
#include "rwm.h"

#include <stdio.h>
#include <string.h>

namespace {

unsigned
single_slice_view_type(unsigned parent_type)
{
	switch (parent_type) {
	case 0: case 1:
		return 0; /* MTLTextureType1D */
	case 4: case 8:
		return 4; /* MTLTextureType2DMultisample */
	case 7:
		return 7; /* MTLTextureType3D */
	default:
		return 2; /* MTLTextureType2D (covers 2D, 2DArray, Cube, CubeArray) */
	}
}

void
destroy_temp_views(const struct rwm_air *air, struct rwa_texture **views, unsigned count)
{
	if (air->texture_destroy == nullptr) {
		return;
	}
	for (unsigned i = 0; i < count; i++) {
		if (views[i] != nullptr) {
			air->texture_destroy(views[i]);
		}
	}
}

} // namespace

extern "C" void
rwm_blit_record(struct rwm_work *w, const struct rwm_blit *blit, void *from, struct rwm_texture *from_core, void *to,
		struct rwm_texture *to_core)
{
	memset(w, 0, sizeof(*w));
	w->kind = RWM_WORK_BLIT;
	w->blit = *blit;
	rwm_work_keep(w, from);
	rwm_work_keep(w, to);
	if (from_core != nullptr) {
		if (w->copy_in_count < sizeof(w->copy_in) / sizeof(w->copy_in[0])) {
			w->copy_in[w->copy_in_count++] = from_core;
		}
		const uint32_t sid = rwm_texture_source_surface_id(from_core);
		if (sid != 0 && w->sampled_count < sizeof(w->sampled) / sizeof(w->sampled[0])) {
			w->sampled[w->sampled_count++] = sid;
		}
	}
	if (to_core != nullptr) {
		w->targets[w->target_count++] = to_core;
		w->target_surface[0] = rwm_texture_in_place(to_core);
		w->target_surface_count = 1;
	}
}

extern "C" int
rwm_run_blit(const struct rwm_blit *blit, char *why, size_t why_size)
{
	const struct rwm_air *air = rwm_air();

	if (air->texture_copy == nullptr || air->buffer_copy == nullptr || air->buffer_fill == nullptr) {
		snprintf(why, why_size, "the compiler library has no copies (rwa_texture_copy)");
		return -1;
	}
	switch (blit->kind) {
	case RWM_BLIT_TEXTURE_TO_TEXTURE:
		return air->texture_copy(blit->to_texture, blit->to_level, blit->to_slice, blit->to_origin,
					 blit->from_texture, blit->from_level, blit->from_slice, blit->from_origin,
					 blit->size, why, why_size) == 0 ? 0 : -1;
	case RWM_BLIT_BUFFER_TO_BUFFER:
		return air->buffer_copy(blit->to_buffer, blit->to_offset, blit->from_buffer, blit->from_offset,
					blit->bytes, why, why_size) == 0 ? 0 : -1;
	case RWM_BLIT_BUFFER_TO_TEXTURE:
		return air->texture_write(blit->to_texture, blit->to_level, blit->to_slice, blit->to_origin,
					  blit->size, blit->from_contents + blit->from_offset, blit->row_bytes,
					  why, why_size) == 0 ? 0 : -1;
	case RWM_BLIT_TEXTURE_TO_BUFFER:
		return air->texture_read(blit->from_texture, blit->from_level, blit->from_slice,
					 blit->from_origin, blit->size, blit->to_contents + blit->to_offset,
					 blit->row_bytes, why, why_size) == 0 ? 0 : -1;
	case RWM_BLIT_CLEAR: {
		struct rwa_texture *colors[8] = {};
		struct rwa_texture *depth = blit->depth;
		struct rwa_texture *temp_views[9] = {};
		unsigned temp_count = 0;
		const unsigned ccount = blit->color_count <= 8 ? blit->color_count : 8;

		for (unsigned i = 0; i < ccount; i++) {
			colors[i] = blit->colors[i];
			if (colors[i] != nullptr && (blit->color_levels[i] != 0 || blit->color_slices[i] != 0)) {
				if (air->texture_view == nullptr || air->texture_destroy == nullptr) {
					destroy_temp_views(air, temp_views, temp_count);
					snprintf(why, why_size, "compiler library has no rwa_texture_view for mip/slice clear");
					return -1;
				}
				const unsigned vtype = single_slice_view_type(blit->color_types[i]);
				const unsigned layer = blit->color_types[i] == 7 ? 0u : blit->color_slices[i];
				struct rwa_texture *v = air->texture_view(colors[i], rwm_known_format(blit->color_formats[i]),
									  vtype, blit->color_levels[i], 1, layer, 1,
									  why, why_size);
				if (v == nullptr) {
					destroy_temp_views(air, temp_views, temp_count);
					return -1;
				}
				temp_views[temp_count++] = v;
				colors[i] = v;
			}
		}
		if (depth != nullptr && blit->has_depth_level_slice &&
		    (blit->depth_level != 0 || blit->depth_slice != 0)) {
			if (air->texture_view == nullptr || air->texture_destroy == nullptr) {
				destroy_temp_views(air, temp_views, temp_count);
				snprintf(why, why_size, "compiler library has no rwa_texture_view for depth mip/slice clear");
				return -1;
			}
			const unsigned vtype = single_slice_view_type(blit->depth_type);
			const unsigned layer = blit->depth_type == 7 ? 0u : blit->depth_slice;
			struct rwa_texture *v = air->texture_view(depth, rwm_known_format(blit->depth_format),
								  vtype, blit->depth_level, 1, layer, 1,
								  why, why_size);
			if (v == nullptr) {
				destroy_temp_views(air, temp_views, temp_count);
				return -1;
			}
			temp_views[temp_count++] = v;
			depth = v;
		}

		int rc = 0;
		if (air->render_clear_mrt != nullptr) {
			rc = air->render_clear_mrt(blit->device, colors, ccount, blit->color_clear_mask,
						   blit->color_clear_colors, depth, blit->clear_depth,
						   blit->clear_stencil, why, why_size) == 0 ? 0 : -1;
		} else if (air->render_clear != nullptr) {
			rc = air->render_clear(blit->device, colors, ccount, blit->clear_color, depth,
					       blit->clear_depth, blit->clear_stencil, why, why_size) == 0 ? 0 : -1;
		}
		destroy_temp_views(air, temp_views, temp_count);
		return rc;
	}
	case RWM_BLIT_MIPMAPS:
		return air->texture_mipmaps == nullptr ||
		       air->texture_mipmaps(blit->to_texture, why, why_size) == 0 ? 0 : -1;
	case RWM_BLIT_FILL:
		return air->buffer_fill(blit->to_buffer, blit->to_offset, blit->bytes, blit->fill_value, why,
					why_size) == 0 ? 0 : -1;
	}
	return 0;
}
