/*
 * A render encoder's pass and state, and its draws recorded from them (the plug-in reads Metal's descriptor and hands
 * over each object with the library's and the core's under it). Nothing runs here: what a draw draws with is what was
 * bound when it was encoded, recorded into a work that src/metal/run.cpp runs at -commit, and the objects it was
 * recorded from listed for the plug-in to keep alive with it.
 */
#include "rwm.h"

#include <stdint.h>
#include <string.h>

namespace {

struct rwa_texture *
mesa_of(const struct rwm_texture *core)
{
	return core != nullptr ? rwm_texture_mesa(core) : nullptr;
}

void
attachment_mip_dims(const struct rwm_texture *tex, unsigned level, unsigned long *out_w, unsigned long *out_h)
{
	const struct rwa_texture_shape *sh = rwm_texture_shape(tex);
	const unsigned shift = level < 31u ? level : 31u;
	const unsigned long mw = sh->width >> shift;
	const unsigned long mh = sh->height >> shift;

	*out_w = mw > 0 ? mw : 1ul;
	*out_h = mh > 0 ? mh : 1ul;
}

void
pass_min_mip_size(const struct rwm_render_state *s, unsigned long *out_w, unsigned long *out_h,
		  bool *out_needs_explicit_vp)
{
	bool have_any = false;
	bool any_level = false;
	bool mixed = false;
	unsigned long min_w = 0, min_h = 0;
	unsigned long first_w = 0, first_h = 0;

	auto consider = [&](const struct rwm_texture *tex, unsigned level) {
		if (tex == nullptr) {
			return;
		}
		unsigned long mw = 0, mh = 0;
		attachment_mip_dims(tex, level, &mw, &mh);
		if (level > 0) {
			any_level = true;
		}
		if (!have_any) {
			have_any = true;
			first_w = mw;
			first_h = mh;
			min_w = mw;
			min_h = mh;
		} else {
			if (mw != first_w || mh != first_h) {
				mixed = true;
			}
			if (mw < min_w) {
				min_w = mw;
			}
			if (mh < min_h) {
				min_h = mh;
			}
		}
	};

	for (unsigned i = 0; i < s->color_count; i++) {
		consider(s->color[i].core, s->color_levels[i]);
	}
	if (s->depth.core != nullptr) {
		consider(s->depth.core, s->has_depth_level_slice ? s->depth_level : 0u);
	}
	if (!have_any) {
		*out_w = 0;
		*out_h = 0;
		*out_needs_explicit_vp = false;
		return;
	}
	*out_w = min_w;
	*out_h = min_h;
	*out_needs_explicit_vp = any_level || mixed;
}

/* the pass's attachments: the colours over a surface copied back after the buffer (attachment 0 alone for a clear, as
 * the copy-back road counted it), and every attachment's surface drawn in place, by attachment */
void
record_targets(const struct rwm_render_state *s, struct rwm_work *w, bool first_only)
{
	for (unsigned i = 0; i < s->color_count; i++) {
		struct rwm_texture *core = s->color[i].core;

		if (core != nullptr && (!first_only || i == 0)) {
			w->targets[w->target_count++] = core;
		}
		w->target_surface[i] = core != nullptr ? rwm_texture_in_place(core) : 0;
		rwm_work_keep(w, s->color[i].object);
	}
	w->target_surface_count = s->color_count;
	rwm_work_keep(w, s->depth.object);
}

void
note_sampled_texture(struct rwm_work *w, struct rwm_texture *core)
{
	if (core == nullptr) {
		return;
	}
	if (rwm_texture_has_copy_in(core) && w->copy_in_count < sizeof(w->copy_in) / sizeof(w->copy_in[0])) {
		w->copy_in[w->copy_in_count++] = core;
	}
	const uint32_t sid = rwm_texture_source_surface_id(core);
	if (sid != 0 &&
	    w->sampled_count < sizeof(w->sampled) / sizeof(w->sampled[0])) {
		w->sampled[w->sampled_count++] = sid;
	}
}

/*
 * A pass's load actions are for its start, once: the draws after the first draw over what the first left. Until 26
 * October every draw of a pass that began with MTLLoadActionClear cleared the attachments again (rwa_render_draw
 * clears when a draw carries a clear colour), and only the last draw of such a pass survived -- an application's
 * snapshot (82 draws, each clearing) came out black, and so did whatever else CoreAnimation drew offscreen that way.
 */
void
loaded(struct rwm_render_state *s)
{
	s->clears = false;
	s->color_clear_mask = 0;
	s->clears_depth = false;
	s->clears_stencil = false;
}

} // namespace

extern "C" void
rwm_work_keep(struct rwm_work *w, void *object)
{
	if (object != nullptr && w->keep_count < RWM_WORK_KEEP) {
		w->keep[w->keep_count++] = object;
	}
}

extern "C" void
rwm_render_begin(struct rwm_render_state *s, struct rwa_device *device)
{
	memset(s, 0, sizeof(*s));
	s->device = device;
}

extern "C" void
rwm_render_color_subresource(struct rwm_render_state *s, unsigned index, void *object, struct rwm_texture *core,
			     unsigned level, unsigned slice, bool clears, const double color[4], unsigned long store,
			     bool resolve_texture)
{
	if (index >= 8 || object == nullptr) {
		return;
	}
	s->color[index] = rwm_bound_texture{ object, core };
	s->color_levels[index] = level;
	s->color_slices[index] = slice;
	if (index + 1 > s->color_count) {
		s->color_count = index + 1;
	}
	if (store == 2 || store == 3 || resolve_texture) {
		rwm_print("colour attachment %u asks for a multisample "
			  "resolve (storeAction %lu%s) and this driver resolves nothing: "
			  "the attachment itself is stored and the resolve texture is "
			  "left as it was\n", index, store, resolve_texture ? ", with a resolveTexture" : "");
	}
	if (clears) {
		for (unsigned i = 0; i < 4; i++) {
			s->color_clear_colors[index][i] = (float)color[i];
		}
		s->color_clear_mask |= (1u << index);
		if (index == 0) {
			for (unsigned i = 0; i < 4; i++) {
				s->clear_color[i] = (float)color[i];
			}
			s->clears = true;
		}
	}
}

extern "C" void
rwm_render_color(struct rwm_render_state *s, unsigned index, void *object, struct rwm_texture *core, bool clears,
		 const double color[4], unsigned long store, bool resolve_texture)
{
	rwm_render_color_subresource(s, index, object, core, 0, 0, clears, color, store, resolve_texture);
}

extern "C" void
rwm_render_depth_subresource(struct rwm_render_state *s, void *depth, struct rwm_texture *depth_core, bool clears_depth,
			     double clear_depth, void *stencil, struct rwm_texture *stencil_core, bool clears_stencil,
			     unsigned clear_stencil, unsigned level, unsigned slice)
{
	if (depth != nullptr && stencil != nullptr && depth != stencil) {
		rwm_print("the depth attachment and the stencil attachment are two "
			  "different textures; one texture carries both aspects here, so this "
			  "pass is encoded with neither\n");
		return;
	}
	s->depth = depth != nullptr ? rwm_bound_texture{ depth, depth_core } : rwm_bound_texture{ stencil, stencil_core };
	if (s->depth.object != nullptr) {
		s->has_depth_level_slice = true;
		s->depth_level = level;
		s->depth_slice = slice;
	}
	if (depth != nullptr && clears_depth) {
		s->clear_depth = (float)clear_depth;
		s->clears_depth = true;
	}
	if (stencil != nullptr && clears_stencil) {
		s->clear_stencil = clear_stencil;
		s->clears_stencil = true;
	}
}

extern "C" void
rwm_render_depth(struct rwm_render_state *s, void *depth, struct rwm_texture *depth_core, bool clears_depth,
		 double clear_depth, void *stencil, struct rwm_texture *stencil_core, bool clears_stencil,
		 unsigned clear_stencil)
{
	rwm_render_depth_subresource(s, depth, depth_core, clears_depth, clear_depth, stencil, stencil_core,
				     clears_stencil, clear_stencil, 0, 0);
}

extern "C" void
rwm_render_set_pipeline(struct rwm_render_state *s, void *object, struct rwa_render *render, unsigned stream_mask,
			unsigned stream_count, bool writes_depth)
{
	s->pipeline = object;
	s->render = render;
	s->stream_mask = stream_mask;
	s->stream_count = stream_count;
	s->writes_depth = writes_depth;
}

extern "C" void
rwm_render_set_vertex_buffer(struct rwm_render_state *s, size_t index, void *object, struct rwa_buffer *buffer,
			     size_t offset)
{
	if (index >= RWM_MAX_BUFFERS) {
		rwm_print("vertex buffer %lu is past this driver's limit of %u\n", (unsigned long)index, RWM_MAX_BUFFERS);
		s->complained = true;
		return;
	}
	s->vertex[index] = rwm_bound_buffer{ object, buffer, offset };
	if (index + 1 > s->vertex_count) {
		s->vertex_count = (unsigned)index + 1;
	}
}

extern "C" void
rwm_render_set_fragment_buffer(struct rwm_render_state *s, size_t index, void *object, struct rwa_buffer *buffer,
			       size_t offset)
{
	if (index >= RWM_MAX_BUFFERS) {
		rwm_print("fragment buffer %lu is past this driver's limit of %u\n", (unsigned long)index, RWM_MAX_BUFFERS);
		s->complained = true;
		return;
	}
	s->fragment[index] = rwm_bound_buffer{ object, buffer, offset };
	if (index + 1 > s->fragment_count) {
		s->fragment_count = (unsigned)index + 1;
	}
}

extern "C" void
rwm_render_set_vertex_offset(struct rwm_render_state *s, size_t index, size_t offset)
{
	if (index >= RWM_MAX_BUFFERS) {
		return;
	}
	s->vertex[index].offset = offset;
	if (index + 1 > s->vertex_count) {
		s->vertex_count = (unsigned)index + 1;
	}
}

extern "C" void
rwm_render_set_fragment_offset(struct rwm_render_state *s, size_t index, size_t offset)
{
	if (index >= RWM_MAX_BUFFERS) {
		return;
	}
	s->fragment[index].offset = offset;
	if (index + 1 > s->fragment_count) {
		s->fragment_count = (unsigned)index + 1;
	}
}

extern "C" void
rwm_render_set_texture(struct rwm_render_state *s, size_t index, void *object, struct rwm_texture *core)
{
	if (index >= RWM_MAX_BUFFERS) {
		return;
	}
	s->textures[index] = rwm_bound_texture{ object, core };
	if (index + 1 > s->texture_count) {
		s->texture_count = (unsigned)index + 1;
	}
}

extern "C" void
rwm_render_set_sampler(struct rwm_render_state *s, size_t index, void *object, struct rwa_sampler *sampler)
{
	if (index >= RWM_MAX_BUFFERS) {
		return;
	}
	s->sampler_object[index] = object;
	s->samplers[index] = sampler;
	if (index + 1 > s->sampler_count) {
		s->sampler_count = (unsigned)index + 1;
	}
}

extern "C" void
rwm_render_set_vertex_texture(struct rwm_render_state *s, size_t index, void *object, struct rwm_texture *core)
{
	if (index >= RWM_MAX_BUFFERS) {
		return;
	}
	s->vertex_textures[index] = rwm_bound_texture{ object, core };
	if (index + 1 > s->vertex_texture_count) {
		s->vertex_texture_count = (unsigned)index + 1;
	}
}

extern "C" void
rwm_render_set_vertex_sampler(struct rwm_render_state *s, size_t index, void *object, struct rwa_sampler *sampler)
{
	if (index >= RWM_MAX_BUFFERS) {
		return;
	}
	s->vertex_sampler_object[index] = object;
	s->vertex_samplers[index] = sampler;
	if (index + 1 > s->vertex_sampler_count) {
		s->vertex_sampler_count = (unsigned)index + 1;
	}
}

extern "C" void
rwm_render_set_depth_stencil(struct rwm_render_state *s, void *object, struct rwa_depth_stencil *ds)
{
	s->depth_stencil_object = object;
	s->depth_stencil = ds;
}

extern "C" void
rwm_render_set_stencil_reference(struct rwm_render_state *s, unsigned front, unsigned back)
{
	s->stencil_reference[0] = front;
	s->stencil_reference[1] = back;
}

extern "C" void
rwm_render_blend_color(struct rwm_render_state *s, float r, float g, float b, float a)
{
	s->blend_color[0] = r;
	s->blend_color[1] = g;
	s->blend_color[2] = b;
	s->blend_color[3] = a;
	s->has_blend_color = true;
}

extern "C" void
rwm_render_set_cull_mode(struct rwm_render_state *s, unsigned mode)
{
	s->cull_mode = mode;
	s->raster_valid = true;
}

extern "C" void
rwm_render_set_front_facing(struct rwm_render_state *s, unsigned winding)
{
	s->front_ccw = winding;
	s->raster_valid = true;
}

extern "C" void
rwm_render_set_fill_mode(struct rwm_render_state *s, unsigned mode)
{
	s->fill_wireframe = mode;
	s->raster_valid = true;
}

extern "C" void
rwm_render_set_depth_clip_mode(struct rwm_render_state *s, unsigned mode)
{
	s->depth_clip_clamp = mode;
	s->raster_valid = true;
}

extern "C" void
rwm_render_set_depth_bias(struct rwm_render_state *s, float bias, float slope_scale, float clamp)
{
	s->depth_bias = bias;
	s->depth_slope_scale = slope_scale;
	s->depth_bias_clamp = clamp;
	s->raster_valid = true;
}

extern "C" void
rwm_render_set_viewport(struct rwm_render_state *s, const double v[6])
{
	unsigned long w = 0, h = 0;
	bool needs_explicit_vp = false;

	pass_min_mip_size(s, &w, &h, &needs_explicit_vp);
	s->has_viewport = needs_explicit_vp || v[0] != 0.0 || v[1] != 0.0 ||
			  v[2] != (double)w || v[3] != (double)h;
	for (unsigned i = 0; i < 4; i++) {
		s->viewport[i] = (float)v[i];
	}
	s->depth_range[0] = (float)v[4];
	s->depth_range[1] = (float)v[5];
	s->has_depth_range = true;
}

extern "C" void
rwm_render_set_scissor(struct rwm_render_state *s, unsigned long x, unsigned long y, unsigned long width,
		       unsigned long height)
{
	s->has_scissor = true;
	s->scissor[0] = (unsigned)x;
	s->scissor[1] = (unsigned)y;
	s->scissor[2] = (unsigned)width;
	s->scissor[3] = (unsigned)height;
}

extern "C" bool
rwm_render_draw(struct rwm_render_state *s, const struct rwm_draw_call *call, struct rwm_work *w)
{
	if (s->pipeline == nullptr || (s->color_count == 0 && s->depth.object == nullptr)) {
		rwm_print("this draw has %s and is dropped\n",
			  s->pipeline == nullptr ? "no pipeline state" : "nothing to draw into");
		return false;
	}
	if (call->base_vertex < INT32_MIN || call->base_vertex > INT32_MAX || call->instances > UINT32_MAX ||
	    call->base_instance > UINT32_MAX || call->count > UINT32_MAX || call->start > UINT32_MAX) {
		rwm_print("this draw does not fit the contract's 32 bits (count %lu, "
			  "start %lu, base vertex %ld, %lu instances from %lu) and is dropped "
			  "rather than wrapped\n", call->count, call->start, call->base_vertex, call->instances,
			  call->base_instance);
		return false;
	}
	if (s->writes_depth && s->depth.object == nullptr && !s->complained) {
		rwm_print("this pipeline's fragment shader stores to [[depth]] and "
			  "this pass has no depth attachment, so those writes go nowhere\n");
		s->complained = true;
	}

	struct rwm_draw *d = &w->draw;

	memset(w, 0, sizeof(*w));
	w->kind = RWM_WORK_DRAW;
	w->pipeline = s->pipeline;
	rwm_work_keep(w, s->pipeline);
	record_targets(s, w, false);
	rwm_work_keep(w, s->depth_stencil_object);
	rwm_work_keep(w, call->index_object);

	d->render = s->render;
	d->stream_mask = s->stream_mask;
	d->stream_count = s->stream_count;
	d->color_count = s->color_count;
	for (unsigned i = 0; i < s->color_count; i++) {
		d->color[i] = mesa_of(s->color[i].core);
	}
	memcpy(w->color_levels, s->color_levels, sizeof(w->color_levels));
	memcpy(w->color_slices, s->color_slices, sizeof(w->color_slices));
	d->color_levels = s->color_count > 0 ? w->color_levels : nullptr;
	d->color_slices = s->color_count > 0 ? w->color_slices : nullptr;

	memcpy(w->clear_color, s->clear_color, sizeof(w->clear_color));
	memcpy(w->color_clear_colors, s->color_clear_colors, sizeof(w->color_clear_colors));
	d->clear_color = s->clears ? w->clear_color : nullptr;
	d->color_clear_mask = s->color_clear_mask;
	d->color_clear_colors = s->color_clear_mask != 0 ? w->color_clear_colors : nullptr;
	d->depth = mesa_of(s->depth.core);
	d->has_depth_level_slice = s->has_depth_level_slice ? 1u : 0u;
	d->depth_level = s->depth_level;
	d->depth_slice = s->depth_slice;
	w->clear_depth = s->clear_depth;
	w->clear_stencil = s->clear_stencil;
	d->clear_depth = s->clears_depth ? &w->clear_depth : nullptr;
	d->clear_stencil = s->clears_stencil ? &w->clear_stencil : nullptr;
	d->depth_stencil = s->depth_stencil;
	d->stencil_reference[0] = s->stencil_reference[0];
	d->stencil_reference[1] = s->stencil_reference[1];
	memcpy(w->depth_range, s->depth_range, sizeof(w->depth_range));
	memcpy(w->scissor, s->scissor, sizeof(w->scissor));
	d->depth_range = s->has_depth_range ? w->depth_range : nullptr;
	if (s->has_viewport) {
		memcpy(w->viewport, s->viewport, sizeof(w->viewport));
		d->viewport = w->viewport;
	} else {
		unsigned long min_w = 0, min_h = 0;
		bool needs_explicit_vp = false;

		pass_min_mip_size(s, &min_w, &min_h, &needs_explicit_vp);
		if (needs_explicit_vp && min_w > 0 && min_h > 0) {
			w->viewport[0] = 0.0f;
			w->viewport[1] = 0.0f;
			w->viewport[2] = (float)min_w;
			w->viewport[3] = (float)min_h;
			d->viewport = w->viewport;
		} else {
			d->viewport = nullptr;
		}
	}
	d->scissor = s->has_scissor ? w->scissor : nullptr;

	memcpy(w->blend_color, s->blend_color, sizeof(w->blend_color));
	d->blend_color = s->has_blend_color ? w->blend_color : nullptr;

	d->raster_valid = s->raster_valid ? 1u : 0u;
	d->cull_mode = s->cull_mode;
	d->front_ccw = s->front_ccw;
	d->fill_wireframe = s->fill_wireframe;
	d->depth_clip_clamp = s->depth_clip_clamp;
	d->depth_bias = s->depth_bias;
	d->depth_slope_scale = s->depth_slope_scale;
	d->depth_bias_clamp = s->depth_bias_clamp;

	d->vertex_count_bound = s->vertex_count;
	for (unsigned i = 0; i < s->vertex_count; i++) {
		d->vertex[i] = s->vertex[i].buffer;
		d->vertex_offset[i] = s->vertex[i].offset;
		d->vertex_bound[i] = s->vertex[i].object != nullptr;
		rwm_work_keep(w, s->vertex[i].object);
	}
	d->fragment_count_bound = s->fragment_count;
	for (unsigned i = 0; i < s->fragment_count; i++) {
		d->fragment[i] = s->fragment[i].buffer;
		d->fragment_offset[i] = s->fragment[i].offset;
		d->fragment_bound[i] = s->fragment[i].object != nullptr;
		rwm_work_keep(w, s->fragment[i].object);
	}
	d->vertex_texture_count = s->vertex_texture_count;
	for (unsigned i = 0; i < s->vertex_texture_count; i++) {
		struct rwm_texture *core = s->vertex_textures[i].core;

		d->vertex_textures[i] = mesa_of(core);
		note_sampled_texture(w, core);
		rwm_work_keep(w, s->vertex_textures[i].object);
	}
	d->vertex_sampler_count = s->vertex_sampler_count;
	for (unsigned i = 0; i < s->vertex_sampler_count; i++) {
		d->vertex_samplers[i] = s->vertex_samplers[i];
		rwm_work_keep(w, s->vertex_sampler_object[i]);
	}
	/* the textures that are another process's surface: copied in before the draw, and read in place counted in use */
	d->texture_count = s->texture_count;
	for (unsigned i = 0; i < s->texture_count; i++) {
		struct rwm_texture *core = s->textures[i].core;

		d->textures[i] = mesa_of(core);
		note_sampled_texture(w, core);
		rwm_work_keep(w, s->textures[i].object);
	}
	d->sampler_count = s->sampler_count;
	for (unsigned i = 0; i < s->sampler_count; i++) {
		d->samplers[i] = s->samplers[i];
		rwm_work_keep(w, s->sampler_object[i]);
	}

	d->primitive = (unsigned)call->primitive;
	d->vertex_start = (unsigned)call->start;
	d->vertex_count = (unsigned)call->count;
	d->index_buffer = call->index_buffer;
	d->index_bound = call->index_object != nullptr;
	d->index_type = (unsigned)call->index_type;
	d->index_offset = call->index_offset;
	d->base_vertex = (int)call->base_vertex;
	d->instance_count = (unsigned)call->instances;
	d->base_instance = (unsigned)call->base_instance;
	loaded(s);
	return true;
}

/* a pass that clears and draws nothing still clears (26 October), in its place among the others */
extern "C" bool
rwm_render_needs_end(const struct rwm_render_state *s)
{
	return s != nullptr && (s->clears || s->color_clear_mask != 0 || s->clears_depth || s->clears_stencil);
}

extern "C" bool
rwm_render_end(struct rwm_render_state *s, struct rwm_work *w)
{
	if (!rwm_render_needs_end(s)) {
		return false;
	}

	struct rwm_blit *b = &w->blit;

	memset(w, 0, sizeof(*w));
	w->kind = RWM_WORK_BLIT;
	record_targets(s, w, false);
	b->kind = RWM_BLIT_CLEAR;
	b->device = s->device;
	for (unsigned i = 0; i < s->color_count; i++) {
		struct rwm_texture *core = s->color[i].core;

		b->colors[i] = mesa_of(core);
		b->color_levels[i] = s->color_levels[i];
		b->color_slices[i] = s->color_slices[i];
		if (core != nullptr) {
			b->color_formats[i] = rwm_texture_shape(core)->pixel_format;
			b->color_types[i] = rwm_texture_shape(core)->type;
		}
	}
	b->color_count = s->color_count;
	memcpy(w->clear_color, s->clear_color, sizeof(w->clear_color));
	memcpy(w->color_clear_colors, s->color_clear_colors, sizeof(w->color_clear_colors));
	b->clear_color = s->clears ? w->clear_color : nullptr;
	b->color_clear_mask = s->color_clear_mask;
	b->color_clear_colors = s->color_clear_mask != 0 ? w->color_clear_colors : nullptr;
	b->depth = mesa_of(s->depth.core);
	b->has_depth_level_slice = s->has_depth_level_slice;
	b->depth_level = s->depth_level;
	b->depth_slice = s->depth_slice;
	if (s->depth.core != nullptr) {
		b->depth_format = rwm_texture_shape(s->depth.core)->pixel_format;
		b->depth_type = rwm_texture_shape(s->depth.core)->type;
	}
	w->clear_depth = s->clear_depth;
	w->clear_stencil = s->clear_stencil;
	b->clear_depth = s->clears_depth ? &w->clear_depth : nullptr;
	b->clear_stencil = s->clears_stencil ? &w->clear_stencil : nullptr;
	loaded(s);
	return true;
}
