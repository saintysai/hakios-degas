/*
 * Direct linkage to /hakios/lib/libhakiosair.dylib (Mesa 26.2.5 Valhall v11 + Softpipe fallback)
 * for the base ABI, plus thread-safe dlsym resolution of Run 8G extension entry points
 * (_rwa_texture_view, _rwa_render_clear_mrt, _rwa_dispatch_threadgroup) with graceful fallback.
 */
#include "rwm.h"

#include <dlfcn.h>
#include <pthread.h>

namespace {

struct rwm_air calls = {
	.handle = nullptr,
	.device_open = &rwa_device_open,
	.device_close = &rwa_device_close,
	.device_name = &rwa_device_name,
	.buffer_create = &rwa_buffer_create,
	.buffer_map = &rwa_buffer_map,
	.buffer_size = &rwa_buffer_size,
	.buffer_destroy = &rwa_buffer_destroy,
	.compute_create = &rwa_compute_create,
	.compute_destroy = &rwa_compute_destroy,
	.texture_create = &rwa_texture_create,
	.texture_write = &rwa_texture_write,
	.texture_read = &rwa_texture_read,
	.texture_copy = &rwa_texture_copy,
	.buffer_copy = &rwa_buffer_copy,
	.buffer_fill = &rwa_buffer_fill,
	.texture_mipmaps = &rwa_texture_mipmaps,
	.render_clear = &rwa_render_clear,
	.depth_read = &rwa_depth_read,
	.texture_destroy = &rwa_texture_destroy,
	.sampler_create = &rwa_sampler_create,
	.sampler_destroy = &rwa_sampler_destroy,
	.dispatch = &rwa_dispatch,
	.dispatch_buffers = &rwa_dispatch_buffers,
	.module_argbufs = &rwa_module_argbufs,
	.argbuf_encode_buffer = &rwa_argbuf_encode_buffer,
	.argbuf_encode_texture = &rwa_argbuf_encode_texture,
	.argbuf_encode_sampler = &rwa_argbuf_encode_sampler,
	.argbuf_encoded_members = &rwa_argbuf_encoded_members,
	.render_constants = &rwa_render_constants,
	.render_create = &rwa_render_create,
	.render_destroy = &rwa_render_destroy,
	.render_draw = &rwa_render_draw,
	.depth_stencil_create = &rwa_depth_stencil_create,
	.depth_stencil_destroy = &rwa_depth_stencil_destroy,
	.finish = &rwa_finish,
	.flush_seq = &rwa_flush_seq,
	.wait_seq = &rwa_wait_seq,
	.surface_seq = &rwa_surface_seq,
	.texture_view = nullptr,
	.render_clear_mrt = nullptr,
	.dispatch_threadgroup = nullptr,
	.texture_set_swizzle = nullptr,
};

pthread_once_t ext_once = PTHREAD_ONCE_INIT;

void
load_ext(void)
{
	void *h = dlopen("/hakios/lib/libhakiosair.dylib", RTLD_LAZY | RTLD_NOLOAD);

	if (h == nullptr) {
		h = dlopen("/hakios/lib/libhakiosair.dylib", RTLD_LAZY);
	}
	if (h == nullptr) {
		h = RTLD_DEFAULT;
	}
	calls.handle = h;
	calls.texture_view = reinterpret_cast<__typeof__(&rwa_texture_view)>(dlsym(h, "rwa_texture_view"));
	calls.render_clear_mrt = reinterpret_cast<__typeof__(&rwa_render_clear_mrt)>(dlsym(h, "rwa_render_clear_mrt"));
	calls.dispatch_threadgroup =
	    reinterpret_cast<__typeof__(&rwa_dispatch_threadgroup)>(dlsym(h, "rwa_dispatch_threadgroup"));
	calls.texture_set_swizzle =
	    reinterpret_cast<__typeof__(&rwa_texture_set_swizzle)>(dlsym(h, "rwa_texture_set_swizzle"));
}

} // namespace

extern "C" bool
rwm_air_available(void)
{
	return true;
}

extern "C" const struct rwm_air *
rwm_air(void)
{
	pthread_once(&ext_once, load_ext);
	return &calls;
}
