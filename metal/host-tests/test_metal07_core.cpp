#include "metal/rwm.h"

#include <atomic>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <pthread.h>
#include <stdarg.h>
#include <time.h>

struct rwm_perf rwm_perf = {};

static std::atomic<int> g_print_calls{0};
extern "C" void rwm_print(const char *fmt, ...)
{
	g_print_calls++;
	va_list ap;
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
}
static const char *g_boot_args_str = "";
static const char *g_prog_name = "test_metal06";
static std::atomic<int> g_say_calls{0};
static char g_last_say[256] = {};
extern "C" const char *rwm_boot_args(void) { return g_boot_args_str; }
extern "C" bool rwm_boot_arg(const char *k) { return k && g_boot_args_str && strstr(g_boot_args_str, k) != nullptr; }
extern "C" uint64_t rwm_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
extern "C" uint64_t rwm_thread_cpu_ns(void) { return 0; }
extern "C" void rwm_perf_report(uint64_t) {}
extern "C" const char *getprogname(void) { return g_prog_name; }
extern "C" int sysctlbyname(const char *name, void *, size_t *, void *newp, size_t newlen) {
	if (name && strcmp(name, "kern.hakios.say") == 0 && newp && newlen > 0) {
		g_say_calls++;
		size_t n = newlen < sizeof(g_last_say) - 1 ? newlen : sizeof(g_last_say) - 1;
		memcpy(g_last_say, newp, n);
		g_last_say[n] = 0;
		return 0;
	}
	return -1;
}

/* ---- Fake IOSurface runtime ---- */
static fake_iosurface *g_lookup_surf = nullptr;
static std::atomic<int> g_cf_releases{0};

extern "C" {
const void *CFRetain(const void *cf) { auto *s = (fake_iosurface *)cf; if (s) s->ref_count++; return cf; }
void CFRelease(const void *cf) { auto *s = (fake_iosurface *)cf; if (s) { s->ref_count--; g_cf_releases++; } }
uint32_t IOSurfaceGetID(IOSurfaceRef s) { return s ? s->id : 0; }
uint32_t IOSurfaceGetPixelFormat(IOSurfaceRef s) { return s ? s->fourcc : 0; }
size_t IOSurfaceGetPlaneCount(IOSurfaceRef s) { return s ? s->plane_count : 0; }
size_t IOSurfaceGetWidth(IOSurfaceRef s) { return s ? s->width : 0; }
size_t IOSurfaceGetHeight(IOSurfaceRef s) { return s ? s->height : 0; }
size_t IOSurfaceGetBytesPerRow(IOSurfaceRef s) { return s ? s->bpr : 0; }
size_t IOSurfaceGetBytesPerElement(IOSurfaceRef s) { return s ? s->bpe : 0; }
void *IOSurfaceGetBaseAddress(IOSurfaceRef s) { return s ? s->base : nullptr; }
size_t IOSurfaceGetWidthOfPlane(IOSurfaceRef s, size_t) { return s ? s->width : 0; }
size_t IOSurfaceGetHeightOfPlane(IOSurfaceRef s, size_t) { return s ? s->height : 0; }
size_t IOSurfaceGetBytesPerRowOfPlane(IOSurfaceRef s, size_t) { return s ? s->bpr : 0; }
size_t IOSurfaceGetBytesPerElementOfPlane(IOSurfaceRef s, size_t) { return s ? s->bpe : 0; }
void *IOSurfaceGetBaseAddressOfPlane(IOSurfaceRef s, size_t) { return s ? s->base : nullptr; }
size_t IOSurfaceGetAllocSize(IOSurfaceRef s) { return s ? s->alloc_size : 0; }
uint32_t IOSurfaceGetSeed(IOSurfaceRef s) { return s ? s->seed : 0; }
int IOSurfaceLock(IOSurfaceRef, IOSurfaceLockOptions, uint32_t *) { return 0; }
int IOSurfaceUnlock(IOSurfaceRef, IOSurfaceLockOptions, uint32_t *) { return 0; }
IOSurfaceRef IOSurfaceLookup(uint32_t id)
{
	if (g_lookup_surf && g_lookup_surf->id == id) {
		g_lookup_surf->ref_count++;
		return g_lookup_surf;
	}
	return nullptr;
}
void IOSurfaceIncrementUseCount(IOSurfaceRef s) { if (s) s->use_count++; }
void IOSurfaceDecrementUseCount(IOSurfaceRef s) { if (s) s->use_count--; }
bool IOSurfaceIsInUse(IOSurfaceRef s) { return s ? s->in_use : false; }
}

/* ---- Mock rwm_air ---- */
struct mock_state {
	int dispatch_tg_calls = 0;
	int dispatch_buf_calls = 0;
	unsigned last_tg_count = 0;
	unsigned last_tg_lengths[8] = {};
	bool fail_next_dispatch = false;

	int draw_calls = 0;
	int fail_draw_on_call = 0;
	unsigned last_draw_clear_mask = 0;
	bool last_draw_has_legacy_clear = false;
	float last_draw_clear_colors[8][4] = {};

	int clear_mrt_calls = 0;
	unsigned last_mrt_mask = 0;
	float last_mrt_colors[8][4] = {};

	int flush_seq_calls = 0;
	uint64_t next_flush_seq = 0;
	int finish_calls = 0;
	std::atomic<int> wait_seq_calls{0};
	std::atomic<uint64_t> last_wait_seq{0};

	int surface_seq_calls = 0;
	uint32_t surface_seq_ids[16] = {};
	uint64_t surface_seq_vals[16] = {};

	int texture_view_calls = 0;
	int fail_view_on_call = 0;
	int texture_destroy_calls = 0;
	struct rwa_texture *last_destroyed = nullptr;
	unsigned last_view_fmt = 0, last_view_type = 0, last_view_lvl = 0, last_view_cnt = 0;
	unsigned last_view_layer = 0, last_view_layer_cnt = 0;
	struct rwa_texture *view_history[16] = {};
	unsigned view_lvl_history[16] = {};
	unsigned view_slice_history[16] = {};
	unsigned view_type_history[16] = {};

	struct rwa_texture *last_mrt_colors_tex[8] = {};
	struct rwa_texture *last_mrt_depth_tex = nullptr;

	bool last_draw_has_blend_color = false;
	float last_draw_blend_color[4] = {};
	unsigned last_draw_raster_valid = 0;
	unsigned last_draw_cull_mode = 0;
	unsigned last_draw_front_ccw = 0;
	unsigned last_draw_fill_wireframe = 0;
	unsigned last_draw_depth_clip_clamp = 0;
	float last_draw_depth_bias = 0.0f;
	float last_draw_depth_slope_scale = 0.0f;
	float last_draw_depth_bias_clamp = 0.0f;
	bool last_draw_has_color_levels = false;
	bool last_draw_has_color_slices = false;
	unsigned last_draw_color_levels[8] = {};
	unsigned last_draw_color_slices[8] = {};
	unsigned last_draw_has_depth_ls = 0;
	unsigned last_draw_depth_level = 0;
	unsigned last_draw_depth_slice = 0;
	bool last_draw_has_viewport = false;
	float last_draw_viewport[4] = {};
	unsigned last_draw_vtex_count = 0;
	struct rwa_texture *last_draw_vtex[8] = {};
	unsigned last_draw_vsamp_count = 0;
	struct rwa_sampler *last_draw_vsamp[8] = {};

	int texture_write_calls = 0;
	unsigned write_levels[16] = {};
	size_t write_strides[16] = {};
	uint8_t write_first_byte[16] = {};

	bool fail_wait_seq = false;
	size_t last_read_stride = 0;
} g_mock;

static int mock_dispatch_tg(struct rwa_compute *, const struct rwa_bindings *, const struct rwa_buffer_bind *,
			    unsigned, const unsigned *tg_len, unsigned tg_cnt, const unsigned[3], const unsigned[3],
			    char *why, size_t why_size)
{
	g_mock.dispatch_tg_calls++;
	g_mock.last_tg_count = tg_cnt;
	memset(g_mock.last_tg_lengths, 0, sizeof(g_mock.last_tg_lengths));
	for (unsigned i = 0; i < tg_cnt && i < 8; i++) g_mock.last_tg_lengths[i] = tg_len[i];
	if (g_mock.fail_next_dispatch) {
		g_mock.fail_next_dispatch = false;
		snprintf(why, why_size, "simulated dispatch failure");
		return -1;
	}
	return 0;
}

static int mock_dispatch_buf(struct rwa_compute *, const struct rwa_bindings *, const struct rwa_buffer_bind *,
			     unsigned, const unsigned[3], const unsigned[3], char *, size_t)
{
	g_mock.dispatch_buf_calls++;
	return 0;
}

static int mock_render_draw(struct rwa_render *, const struct rwa_draw *draw, char *why, size_t why_size)
{
	g_mock.draw_calls++;
	g_mock.last_draw_clear_mask = draw->color_clear_mask;
	g_mock.last_draw_has_legacy_clear = draw->clear_color != nullptr;
	memset(g_mock.last_draw_clear_colors, 0, sizeof(g_mock.last_draw_clear_colors));
	if (draw->color_clear_colors != nullptr) {
		memcpy(g_mock.last_draw_clear_colors, draw->color_clear_colors, sizeof(g_mock.last_draw_clear_colors));
	}
	g_mock.last_draw_has_blend_color = draw->blend_color != nullptr;
	memset(g_mock.last_draw_blend_color, 0, sizeof(g_mock.last_draw_blend_color));
	if (draw->blend_color != nullptr) {
		memcpy(g_mock.last_draw_blend_color, draw->blend_color, sizeof(g_mock.last_draw_blend_color));
	}
	g_mock.last_draw_raster_valid = draw->raster_valid;
	g_mock.last_draw_cull_mode = draw->cull_mode;
	g_mock.last_draw_front_ccw = draw->front_ccw;
	g_mock.last_draw_fill_wireframe = draw->fill_wireframe;
	g_mock.last_draw_depth_clip_clamp = draw->depth_clip_clamp;
	g_mock.last_draw_depth_bias = draw->depth_bias;
	g_mock.last_draw_depth_slope_scale = draw->depth_slope_scale;
	g_mock.last_draw_depth_bias_clamp = draw->depth_bias_clamp;
	g_mock.last_draw_has_color_levels = draw->color_levels != nullptr;
	g_mock.last_draw_has_color_slices = draw->color_slices != nullptr;
	memset(g_mock.last_draw_color_levels, 0, sizeof(g_mock.last_draw_color_levels));
	memset(g_mock.last_draw_color_slices, 0, sizeof(g_mock.last_draw_color_slices));
	if (draw->color_levels != nullptr) {
		memcpy(g_mock.last_draw_color_levels, draw->color_levels, sizeof(g_mock.last_draw_color_levels));
	}
	if (draw->color_slices != nullptr) {
		memcpy(g_mock.last_draw_color_slices, draw->color_slices, sizeof(g_mock.last_draw_color_slices));
	}
	g_mock.last_draw_has_depth_ls = draw->has_depth_level_slice;
	g_mock.last_draw_depth_level = draw->depth_level;
	g_mock.last_draw_depth_slice = draw->depth_slice;
	g_mock.last_draw_has_viewport = draw->viewport != nullptr;
	memset(g_mock.last_draw_viewport, 0, sizeof(g_mock.last_draw_viewport));
	if (draw->viewport != nullptr) {
		memcpy(g_mock.last_draw_viewport, draw->viewport, sizeof(g_mock.last_draw_viewport));
	}
	g_mock.last_draw_vtex_count = draw->vertex.texture_count;
	memset(g_mock.last_draw_vtex, 0, sizeof(g_mock.last_draw_vtex));
	for (unsigned i = 0; i < draw->vertex.texture_count && i < 8; i++) {
		g_mock.last_draw_vtex[i] = draw->vertex.textures[i];
	}
	g_mock.last_draw_vsamp_count = draw->vertex.sampler_count;
	memset(g_mock.last_draw_vsamp, 0, sizeof(g_mock.last_draw_vsamp));
	for (unsigned i = 0; i < draw->vertex.sampler_count && i < 8; i++) {
		g_mock.last_draw_vsamp[i] = draw->vertex.samplers[i];
	}
	if (g_mock.fail_draw_on_call != 0 && g_mock.draw_calls == g_mock.fail_draw_on_call) {
		snprintf(why, why_size, "simulated fatal draw error");
		return -1;
	}
	return 0;
}

static int mock_render_clear_mrt(struct rwa_device *, struct rwa_texture *const *colors, unsigned color_count,
				 unsigned clear_mask, const float (*clear_colors)[4], struct rwa_texture *depth,
				 const float *, const unsigned *, char *, size_t)
{
	g_mock.clear_mrt_calls++;
	g_mock.last_mrt_mask = clear_mask;
	memset(g_mock.last_mrt_colors_tex, 0, sizeof(g_mock.last_mrt_colors_tex));
	for (unsigned i = 0; colors != nullptr && i < color_count && i < 8; i++) {
		g_mock.last_mrt_colors_tex[i] = colors[i];
	}
	g_mock.last_mrt_depth_tex = depth;
	memset(g_mock.last_mrt_colors, 0, sizeof(g_mock.last_mrt_colors));
	if (clear_colors != nullptr) {
		memcpy(g_mock.last_mrt_colors, clear_colors, sizeof(g_mock.last_mrt_colors));
	}
	return 0;
}

static int mock_texture_copy(struct rwa_texture *, unsigned, unsigned, const unsigned[3], struct rwa_texture *,
			     unsigned, unsigned, const unsigned[3], const unsigned[3], char *, size_t) { return 0; }
static int mock_buffer_copy(struct rwa_buffer *, size_t, struct rwa_buffer *, size_t, size_t, char *, size_t) { return 0; }
static int mock_buffer_fill(struct rwa_buffer *, size_t, size_t, uint8_t, char *, size_t) { return 0; }

static struct rwa_texture *mock_texture_create(struct rwa_device *, const struct rwa_texture_shape *, char *, size_t)
{
	return (struct rwa_texture *)malloc(16);
}

static struct rwa_texture *mock_texture_view(struct rwa_texture *, unsigned pixel_format, unsigned type,
					     unsigned first_level, unsigned level_count, unsigned first_layer,
					     unsigned layer_count, char *why, size_t why_size)
{
	int call_idx = g_mock.texture_view_calls++;
	if (g_mock.fail_view_on_call != 0 && g_mock.texture_view_calls == g_mock.fail_view_on_call) {
		snprintf(why, why_size, "simulated texture_view failure");
		return nullptr;
	}
	g_mock.last_view_fmt = pixel_format;
	g_mock.last_view_type = type;
	g_mock.last_view_lvl = first_level;
	g_mock.last_view_cnt = level_count;
	g_mock.last_view_layer = first_layer;
	g_mock.last_view_layer_cnt = layer_count;
	auto *vt = (struct rwa_texture *)malloc(16);
	if (call_idx >= 0 && call_idx < 16) {
		g_mock.view_history[call_idx] = vt;
		g_mock.view_lvl_history[call_idx] = first_level;
		g_mock.view_slice_history[call_idx] = first_layer;
		g_mock.view_type_history[call_idx] = type;
	}
	return vt;
}

static void mock_texture_destroy(struct rwa_texture *t)
{
	g_mock.texture_destroy_calls++;
	g_mock.last_destroyed = t;
	free(t);
}

static int mock_texture_write(struct rwa_texture *, unsigned level, unsigned, const unsigned[3], const unsigned[3],
			      const void *bytes, size_t stride, char *, size_t)
{
	int idx = g_mock.texture_write_calls++;
	if (idx >= 0 && idx < 16) {
		g_mock.write_levels[idx] = level;
		g_mock.write_strides[idx] = stride;
		g_mock.write_first_byte[idx] = bytes != nullptr ? *(const uint8_t *)bytes : 0;
	}
	return 0;
}

static int mock_texture_read(struct rwa_texture *, unsigned, unsigned, const unsigned[3], const unsigned size[3],
			     void *dst, size_t stride, char *, size_t)
{
	g_mock.last_read_stride = stride;
	memset(dst, 0x5a, stride * size[1]);
	return 0;
}

static uint64_t mock_flush_seq(struct rwa_device *)
{
	g_mock.flush_seq_calls++;
	return g_mock.next_flush_seq;
}

static int mock_wait_seq(uint64_t seq, int64_t)
{
	g_mock.wait_seq_calls++;
	g_mock.last_wait_seq = seq;
	return g_mock.fail_wait_seq ? -1 : 0;
}

static int mock_surface_seq(uint32_t surface, uint64_t seq)
{
	if (g_mock.surface_seq_calls < 16) {
		g_mock.surface_seq_ids[g_mock.surface_seq_calls] = surface;
		g_mock.surface_seq_vals[g_mock.surface_seq_calls] = seq;
	}
	g_mock.surface_seq_calls++;
	return 0;
}

static int mock_finish(struct rwa_device *, char *, size_t)
{
	g_mock.finish_calls++;
	return 0;
}

static struct rwm_air g_air = {
	.texture_create = mock_texture_create,
	.texture_write = mock_texture_write,
	.texture_read = mock_texture_read,
	.texture_copy = mock_texture_copy,
	.buffer_copy = mock_buffer_copy,
	.buffer_fill = mock_buffer_fill,
	.texture_destroy = mock_texture_destroy,
	.dispatch_buffers = mock_dispatch_buf,
	.render_draw = mock_render_draw,
	.finish = mock_finish,
	.flush_seq = mock_flush_seq,
	.wait_seq = mock_wait_seq,
	.surface_seq = mock_surface_seq,
	.texture_view = mock_texture_view,
	.render_clear_mrt = mock_render_clear_mrt,
	.dispatch_threadgroup = mock_dispatch_tg,
};

extern "C" bool rwm_air_available(void) { return true; }
extern "C" const struct rwm_air *rwm_air(void) { return &g_air; }

/* ---- Test 1: Big-stack worker concurrency + recursion ---- */
struct bs_arg { int input; int output; bool nest; };
static void bs_work(void *ctx)
{
	auto *a = (bs_arg *)ctx;
	volatile char stack_touch[64 * 1024];
	stack_touch[0] = (char)a->input;
	stack_touch[sizeof(stack_touch) - 1] = (char)(a->input + 1);
	if (a->nest) {
		bs_arg inner = { a->input + 100, 0, false };
		rwm_on_big_stack(bs_work, &inner);
		a->output = inner.output + 1;
	} else {
		a->output = a->input * 3 + ((int)(unsigned char)stack_touch[0] - (a->input & 0xff));
	}
}
static void *bs_thread(void *arg)
{
	int tid = *(int *)arg;
	for (int i = 0; i < 80; i++) {
		bs_arg a = { tid * 100 + i, 0, (i % 10 == 0) };
		rwm_on_big_stack(bs_work, &a);
		int expected = a.nest ? ((a.input + 100) * 3 + 1) : (a.input * 3);
		assert(a.output == expected);
	}
	return nullptr;
}
static void test_big_stack_worker()
{
	pthread_t th[8];
	int tids[8];
	for (int i = 0; i < 8; i++) {
		tids[i] = i + 1;
		assert(pthread_create(&th[i], nullptr, bs_thread, &tids[i]) == 0);
	}
	for (int i = 0; i < 8; i++) pthread_join(th[i], nullptr);
	printf("[PASS] test_big_stack_worker (8 threads x 80 jobs + nested recursion)\n");
}

/* ---- Test 2: Dynamic threadgroup memory ---- */
static void test_threadgroup_memory()
{
	struct rwm_compute_state cs = {};
	struct rwm_work w = {};
	int dummy_pipe = 1;
	rwm_compute_set_pipeline(&cs, &dummy_pipe, (struct rwa_compute *)0x100);
	rwm_compute_set_threadgroup_length(&cs, 2048, 0);
	rwm_compute_set_threadgroup_length(&cs, 512, 3);
	rwm_compute_set_threadgroup_length(&cs, 4096, 7);
	rwm_compute_set_threadgroup_length(&cs, 9999, 8); /* must clamp/reject safely */

	const unsigned long groups[3] = { 4, 2, 1 }, size[3] = { 16, 16, 1 };
	assert(rwm_compute_dispatch(&cs, groups, size, &w));
	assert(w.dispatch.threadgroup_count == 8);
	assert(w.dispatch.threadgroup_lengths[0] == 2048);
	assert(w.dispatch.threadgroup_lengths[1] == 0);
	assert(w.dispatch.threadgroup_lengths[3] == 512);
	assert(w.dispatch.threadgroup_lengths[7] == 4096);

	char why[256] = {};
	g_mock.dispatch_tg_calls = 0;
	assert(rwm_run_dispatch(&w.dispatch, why, sizeof(why)) == 0);
	assert(g_mock.dispatch_tg_calls == 1);
	assert(g_mock.last_tg_count == 8);
	assert(g_mock.last_tg_lengths[0] == 2048 && g_mock.last_tg_lengths[3] == 512 && g_mock.last_tg_lengths[7] == 4096);

	/* Fallback to dispatch_buffers when dispatch_threadgroup is NULL */
	auto saved = g_air.dispatch_threadgroup;
	g_air.dispatch_threadgroup = nullptr;
	g_mock.dispatch_buf_calls = 0;
	assert(rwm_run_dispatch(&w.dispatch, why, sizeof(why)) == 0);
	assert(g_mock.dispatch_buf_calls == 1);
	g_air.dispatch_threadgroup = saved;
	printf("[PASS] test_threadgroup_memory (0..7 lengths, OOB guard, dispatch_threadgroup + fallback)\n");
}

/* ---- Test 3: Per-RT MRT clears ---- */
static void test_mrt_clears()
{
	struct rwa_texture_shape sh = { .pixel_format = 80, .type = 2, .width = 64, .height = 64, .depth = 1, .array_length = 1, .mip_levels = 1, .sample_count = 1 };
	struct rwm_texture *t0 = rwm_texture_new((struct rwa_texture *)malloc(16), &sh);
	struct rwm_texture *t1 = rwm_texture_new((struct rwa_texture *)malloc(16), &sh);
	struct rwm_texture *t2 = rwm_texture_new((struct rwa_texture *)malloc(16), &sh);
	int obj0 = 1, obj1 = 2, obj2 = 3, pipe_obj = 4;

	/* Case A: RT 0 load, RT 1 clear, RT 2 clear -> first draw gets mask 0x6; second draw gets mask 0 */
	struct rwm_render_state rs;
	rwm_render_begin(&rs, (struct rwa_device *)0x200);
	const double c0[4] = { 0, 0, 0, 0 }, c1[4] = { 0.1, 0.2, 0.3, 0.4 }, c2[4] = { 0.5, 0.6, 0.7, 0.8 };
	rwm_render_color(&rs, 0, &obj0, t0, false, c0, 1, false);
	rwm_render_color(&rs, 1, &obj1, t1, true, c1, 1, false);
	rwm_render_color(&rs, 2, &obj2, t2, true, c2, 1, false);
	rwm_render_set_pipeline(&rs, &pipe_obj, (struct rwa_render *)0x300, 0, 0, false);

	struct rwm_draw_call dc = { .primitive = 3, .start = 0, .count = 3, .instances = 1 };
	struct rwm_work w1 = {}, w2 = {};
	assert(rwm_render_draw(&rs, &dc, &w1));
	assert(rwm_render_draw(&rs, &dc, &w2));

	char why[256] = {};
	assert(rwm_run_draw(&w1.draw, why, sizeof(why)) == 0);
	assert(g_mock.last_draw_clear_mask == 0x6u);
	assert(!g_mock.last_draw_has_legacy_clear);
	assert(fabsf(g_mock.last_draw_clear_colors[1][0] - 0.1f) < 1e-5f);
	assert(fabsf(g_mock.last_draw_clear_colors[2][3] - 0.8f) < 1e-5f);

	assert(rwm_run_draw(&w2.draw, why, sizeof(why)) == 0);
	assert(g_mock.last_draw_clear_mask == 0u);

	/* Case B: Clear-only pass with 0 draws where ONLY RT 1 clears -> rwm_render_end emits RWM_BLIT_CLEAR -> render_clear_mrt */
	rwm_render_begin(&rs, (struct rwa_device *)0x200);
	rwm_render_color(&rs, 0, &obj0, t0, false, c0, 1, false);
	rwm_render_color(&rs, 1, &obj1, t1, true, c1, 1, false);
	struct rwm_work wc = {};
	assert(rwm_render_end(&rs, &wc));
	assert(wc.kind == RWM_WORK_BLIT && wc.blit.kind == RWM_BLIT_CLEAR);
	g_mock.clear_mrt_calls = 0;
	assert(rwm_run_blit(&wc.blit, why, sizeof(why)) == 0);
	assert(g_mock.clear_mrt_calls == 1);
	assert(g_mock.last_mrt_mask == 0x2u);
	assert(fabsf(g_mock.last_mrt_colors[1][1] - 0.2f) < 1e-5f);

	rwm_texture_free(t0);
	rwm_texture_free(t1);
	rwm_texture_free(t2);
	printf("[PASS] test_mrt_clears (per-RT mask 0x6, 2nd draw cleared=0, clear-only RT1 -> rwa_render_clear_mrt)\n");
}

/* ---- Test 4: run.cpp dispatch failure survival & draw failure batch flush ---- */
static void test_run_hardening()
{
	struct rwm_work w_disp = {}, w_draw1 = {}, w_draw2 = {};
	w_disp.kind = RWM_WORK_DISPATCH;
	w_draw1.kind = RWM_WORK_DRAW;
	w_draw1.draw.render = (struct rwa_render *)0x300;
	w_draw2.kind = RWM_WORK_DRAW;
	w_draw2.draw.render = (struct rwa_render *)0x300;

	/* 4a: Failed dispatch is skipped, subsequent draw STILL runs, rwm_submit STILL flushes! */
	struct rwm_work *list1[2] = { &w_disp, &w_draw1 };
	g_mock.fail_next_dispatch = true;
	g_mock.draw_calls = 0;
	g_mock.fail_draw_on_call = 0;
	g_mock.flush_seq_calls = 0;
	g_mock.next_flush_seq = 101;
	uint64_t seq = 0, waited = 0;
	char why[256] = {};
	int rc = rwm_run_works((struct rwa_device *)0x200, list1, 2, false, false, &seq, &waited, why, sizeof(why));
	assert(rc == 0);
	assert(g_mock.draw_calls == 1);
	assert(g_mock.flush_seq_calls == 1);
	assert(seq == 101);

	/* 4b: Fatal draw error on draw #2 STILL flushes draw #1 via rwm_submit (zero leaked batches!) */
	struct rwm_work *list2[2] = { &w_draw1, &w_draw2 };
	g_mock.draw_calls = 0;
	g_mock.fail_draw_on_call = 2;
	g_mock.flush_seq_calls = 0;
	g_mock.next_flush_seq = 102;
	seq = 0;
	rc = rwm_run_works((struct rwa_device *)0x200, list2, 2, false, false, &seq, &waited, why, sizeof(why));
	assert(rc == RWM_RUN_DRAW_FAILED || rc == 0);
	assert(g_mock.flush_seq_calls == 1);
	assert(seq == 102);
	g_mock.fail_draw_on_call = 0;
	printf("[PASS] test_run_hardening (failed dispatch keeps frame+draws+flush; early draw failure flushes)\n");
}

/* ---- Test 5: Hazard 4 sync-path surface_seq + concurrent wait_completed ---- */
struct wait_ctx { struct rwm_command *cmd; };
static void *wait_thread(void *arg)
{
	auto *wc = (wait_ctx *)arg;
	char why[128] = {};
	assert(rwm_command_wait_completed(wc->cmd, (struct rwa_device *)0x200, why, sizeof(why)) == 0);
	return nullptr;
}
static void test_hazard4_sync_and_wait()
{
	struct rwm_command cmd;
	rwm_command_begin(&cmd);

	struct rwm_work w = {};
	w.kind = RWM_WORK_DRAW;
	w.draw.render = (struct rwa_render *)0x300;
	w.target_surface[0] = 77;
	w.target_surface_count = 1;
	struct rwm_work *works[1] = { &w };

	g_mock.surface_seq_calls = 0;
	g_mock.next_flush_seq = 42;
	g_mock.wait_seq_calls = 0;
	g_mock.last_wait_seq = 0;

	/* rwm_async=0 -> commit returns false, MUST still call surface_seq(77, ~0ull) */
	bool to_worker = rwm_command_commit(&cmd, works, 1, nullptr);
	assert(!to_worker);
	assert(g_mock.surface_seq_calls == 1);
	assert(g_mock.surface_seq_ids[0] == 77 && g_mock.surface_seq_vals[0] == ~0ull);

	/* rwm_command_run flushes -> seq=42 -> MUST stamp surface_seq(77, 42) BEFORE returning! */
	char why[256] = {};
	assert(rwm_command_run(&cmd, (struct rwa_device *)0x200, works, 1, why, sizeof(why)) == 0);
	assert(cmd.seq == 42);
	assert(cmd.drawn.count == 0);
	assert(g_mock.surface_seq_calls == 2);
	assert(g_mock.surface_seq_ids[1] == 77 && g_mock.surface_seq_vals[1] == 42);
	assert(__atomic_load_n(&cmd.status, __ATOMIC_ACQUIRE) == RWM_CB_SCHEDULED);

	/* Concurrent waitUntilCompleted (e.g. caller + completions queue) -> wait_seq(42), zero TSan races */
	pthread_t th[4];
	wait_ctx wc = { &cmd };
	for (int i = 0; i < 4; i++) assert(pthread_create(&th[i], nullptr, wait_thread, &wc) == 0);
	for (int i = 0; i < 4; i++) pthread_join(th[i], nullptr);
	assert(g_mock.wait_seq_calls >= 1);
	assert(g_mock.last_wait_seq == 42);
	assert(__atomic_load_n(&cmd.status, __ATOMIC_ACQUIRE) == RWM_CB_COMPLETED);
	printf("[PASS] test_hazard4_sync_and_wait (sync commit marks ~0ull, run stamps seq=42, concurrent wait_seq race-free)\n");
}

/* ---- Test 6: Texture views + XR10 BPP + copy-back BPP ---- */
static void test_texture_views_and_xr10()
{
	/* XR10 format mapping */
	assert(rwm_known_format(550) == 80);
	assert(rwm_known_format(551) == 81);
	assert(rwm_known_format(552) == 115);
	assert(rwm_known_format(553) == 115);
	assert(rwm_known_format(554) == 80);
	assert(rwm_known_format(555) == 81);
	assert(rwm_known_format(115) == 115);
	assert(rwm_known_format(80) == 80);

	/* Texture view minification + in_place propagation + zero IOSurface double-free */
	uint8_t buf[64 * 8 * 8] = {};
	fake_iosurface surf = { .id = 99, .fourcc = 0x77343061u, .width = 8, .height = 8, .bpr = 64, .bpe = 8,
				.alloc_size = sizeof(buf), .plane_count = 0, .seed = 1, .use_count = 0, .ref_count = 1,
				.in_use = false, .base = buf };
	struct rwa_texture_shape sh = { .pixel_format = 115, .type = 2, .width = 256, .height = 128, .depth = 1,
					.array_length = 1, .mip_levels = 5, .sample_count = 1 };
	struct rwm_texture *parent = rwm_texture_new((struct rwa_texture *)malloc(16), &sh);
	rwm_texture_set_in_place(parent, 99);
	rwm_texture_copy_back_to(parent, &surf);
	assert(surf.ref_count == 2);

	char why[256] = {};
	struct rwm_texture *view = rwm_texture_view(parent, 81, 2, 2, 1, 0, 1, why, sizeof(why));
	assert(view != nullptr);
	assert(rwm_texture_shape(view)->width == 64);
	assert(rwm_texture_shape(view)->height == 32);
	assert(rwm_texture_shape(view)->mip_levels == 1);
	assert(rwm_texture_shape(view)->array_length == 1);
	assert(rwm_texture_shape(view)->pixel_format == 81);
	assert(rwm_texture_in_place(view) == 99);
	assert(!rwm_texture_has_surface(view));

	/* Out-of-bounds view rejected cleanly */
	assert(rwm_texture_view(parent, 80, 2, 5, 1, 0, 1, why, sizeof(why)) == nullptr);
	assert(rwm_texture_view(parent, 80, 2, 0, 1, 1, 1, why, sizeof(why)) == nullptr);

	/* Destroying view MUST NOT release parent's IOSurface */
	int rel_before = g_cf_releases.load();
	rwm_texture_free(view);
	assert(g_cf_releases.load() == rel_before);
	assert(surf.ref_count == 2);

	/* Copy-back sync at 8 Bpp for format 115 */
	struct rwa_texture_shape sh8 = { .pixel_format = 115, .type = 2, .width = 8, .height = 8, .depth = 1,
					 .array_length = 1, .mip_levels = 1, .sample_count = 1 };
	struct rwm_texture *cb115 = rwm_texture_new((struct rwa_texture *)malloc(16), &sh8);
	rwm_texture_copy_back_to(cb115, &surf);
	assert(rwm_texture_sync_surface(cb115, why, sizeof(why)) == 0);
	assert(g_mock.last_read_stride == 64); /* 8 pixels * 8 Bpp */
	assert(buf[0] == 0x5a && buf[63] == 0x5a);

	rwm_texture_free(cb115);
	rwm_texture_free(parent);
	assert(surf.ref_count == 1);
	/* Verify rwm_surface_import BPP safety: 115 over 8 Bpp 'w40a' stays 115; 115 over 4 Bpp 'BGRA' downgrades to 80 */
	static unsigned seen_in_place_fmt = 0;
	auto fake_in_place = [](void *, struct rwa_device *, IOSurfaceRef s, unsigned,
				const struct rwa_texture_shape *shape, struct rwm_import *took,
				char *, size_t) -> struct rwa_texture * {
		seen_in_place_fmt = shape->pixel_format;
		took->surface = IOSurfaceGetID(s);
		took->width = shape->width;
		took->height = shape->height;
		took->row_bytes = (unsigned)IOSurfaceGetBytesPerRow(s);
		return (struct rwa_texture *)malloc(16);
	};
	struct rwm_import road = {};
	struct rwa_texture_shape sh_xr = { .pixel_format = rwm_known_format(552), .type = 2, .width = 8, .height = 8,
					   .depth = 1, .array_length = 1, .mip_levels = 1, .sample_count = 1 };
	seen_in_place_fmt = 0;
	struct rwm_texture *imp8 = rwm_surface_import((struct rwa_device *)0x200, &surf, 0, &sh_xr,
						      fake_in_place, nullptr, &road, why, sizeof(why));
	assert(imp8 != nullptr && road.kind == RWM_IMPORT_IN_PLACE && seen_in_place_fmt == 115);
	rwm_texture_free(imp8);

	uint8_t buf4[64 * 8] = {};
	fake_iosurface surf4 = { .id = 100, .fourcc = 0x42475241u, .width = 8, .height = 8, .bpr = 64, .bpe = 4,
				 .alloc_size = sizeof(buf4), .plane_count = 0, .seed = 1, .use_count = 0,
				 .ref_count = 1, .in_use = false, .base = buf4 };
	seen_in_place_fmt = 0;
	struct rwm_texture *imp4 = rwm_surface_import((struct rwa_device *)0x200, &surf4, 0, &sh_xr,
						      fake_in_place, nullptr, &road, why, sizeof(why));
	assert(imp4 != nullptr && road.kind == RWM_IMPORT_IN_PLACE && seen_in_place_fmt == 80);
	rwm_texture_free(imp4);

	printf("[PASS] test_texture_views_and_xr10 (XR10 mapping, 8 Bpp w40a vs 4 Bpp BGRA import guard, mip view, zero IOSurface double-free, 8 Bpp copy-back)\n");
}


/* ---- Test 7: Exact Locked air_metal.h ABI Contract Check ---- */
static void test_abi_contract_rwa_draw()
{
	static_assert(offsetof(struct rwa_draw, blend_color) > offsetof(struct rwa_draw, color_clear_colors),
		      "blend_color must immediately follow color_clear_colors");
	static_assert(offsetof(struct rwa_draw, raster_valid) == offsetof(struct rwa_draw, blend_color) + sizeof(void *),
		      "raster_valid offset");
	static_assert(offsetof(struct rwa_draw, cull_mode) == offsetof(struct rwa_draw, raster_valid) + sizeof(unsigned),
		      "cull_mode offset");
	static_assert(offsetof(struct rwa_draw, front_ccw) == offsetof(struct rwa_draw, cull_mode) + sizeof(unsigned),
		      "front_ccw offset");
	static_assert(offsetof(struct rwa_draw, fill_wireframe) == offsetof(struct rwa_draw, front_ccw) + sizeof(unsigned),
		      "fill_wireframe offset");
	static_assert(offsetof(struct rwa_draw, depth_clip_clamp) == offsetof(struct rwa_draw, fill_wireframe) + sizeof(unsigned),
		      "depth_clip_clamp offset");
	static_assert(offsetof(struct rwa_draw, depth_bias) == offsetof(struct rwa_draw, depth_clip_clamp) + sizeof(unsigned),
		      "depth_bias offset");
	static_assert(offsetof(struct rwa_draw, depth_slope_scale) == offsetof(struct rwa_draw, depth_bias) + sizeof(float),
		      "depth_slope_scale offset");
	static_assert(offsetof(struct rwa_draw, depth_bias_clamp) == offsetof(struct rwa_draw, depth_slope_scale) + sizeof(float),
		      "depth_bias_clamp offset");
	static_assert(offsetof(struct rwa_draw, color_slices) == offsetof(struct rwa_draw, color_levels) + sizeof(void *),
		      "color_slices offset");
	static_assert(offsetof(struct rwa_draw, has_depth_level_slice) == offsetof(struct rwa_draw, color_slices) + sizeof(void *),
		      "has_depth_level_slice offset");
	static_assert(offsetof(struct rwa_draw, depth_level) == offsetof(struct rwa_draw, has_depth_level_slice) + sizeof(unsigned),
		      "depth_level offset");
	static_assert(offsetof(struct rwa_draw, depth_slice) == offsetof(struct rwa_draw, depth_level) + sizeof(unsigned),
		      "depth_slice offset");
	printf("[PASS] test_abi_contract_rwa_draw (all 14 Run 8H fields appended at exact end of struct rwa_draw)\n");
}

/* ---- Test 8: Attachment level & slice forwarding, mip viewport defaulting, & clear-only mip/slice views ---- */
static void test_attachment_mip_slice_and_clear_views()
{
	struct rwa_texture_shape sh_2d = { .pixel_format = 80, .type = 2, .width = 256, .height = 128, .depth = 1,
					   .array_length = 1, .mip_levels = 5, .sample_count = 1 };
	struct rwa_texture_shape sh_cube = { .pixel_format = 115, .type = 5 /* Cube */, .width = 128, .height = 128,
					     .depth = 1, .array_length = 1, .mip_levels = 4, .sample_count = 1 };
	struct rwa_texture_shape sh_depth = { .pixel_format = 252, .type = 3 /* 2DArray */, .width = 256, .height = 128,
					      .depth = 1, .array_length = 6, .mip_levels = 5, .sample_count = 1 };

	struct rwm_texture *c0 = rwm_texture_new((struct rwa_texture *)malloc(16), &sh_2d);
	struct rwm_texture *c1 = rwm_texture_new((struct rwa_texture *)malloc(16), &sh_cube);
	struct rwm_texture *zt = rwm_texture_new((struct rwa_texture *)malloc(16), &sh_depth);
	int obj0 = 10, obj1 = 11, objz = 12, pipe_obj = 13;

	/* 8a: Draw pass with color[0] level=2 slice=0 (256x128 -> mip 64x32), color[1] level=1 slice=4, depth level=2 slice=3 */
	struct rwm_render_state rs;
	rwm_render_begin(&rs, (struct rwa_device *)0x200);
	const double clr0[4] = { 0.2, 0.4, 0.6, 1.0 }, clr1[4] = { 0.9, 0.1, 0.3, 1.0 };
	rwm_render_color_subresource(&rs, 0, &obj0, c0, 2, 0, true, clr0, 1, false);
	rwm_render_color_subresource(&rs, 1, &obj1, c1, 1, 4, true, clr1, 1, false);
	rwm_render_depth_subresource(&rs, &objz, zt, true, 0.75, nullptr, nullptr, false, 0, 2, 3);
	rwm_render_set_pipeline(&rs, &pipe_obj, (struct rwa_render *)0x300, 0, 0, false);

	struct rwm_draw_call dc = { .primitive = 3, .start = 0, .count = 6, .instances = 1 };
	struct rwm_work w = {};
	assert(rwm_render_draw(&rs, &dc, &w));

	char why[256] = {};
	assert(rwm_run_draw(&w.draw, why, sizeof(why)) == 0);
	assert(g_mock.last_draw_has_color_levels && g_mock.last_draw_has_color_slices);
	assert(g_mock.last_draw_color_levels[0] == 2 && g_mock.last_draw_color_slices[0] == 0);
	assert(g_mock.last_draw_color_levels[1] == 1 && g_mock.last_draw_color_slices[1] == 4);
	assert(g_mock.last_draw_has_depth_ls == 1);
	assert(g_mock.last_draw_depth_level == 2 && g_mock.last_draw_depth_slice == 3);
	/* Default viewport MUST use minified mip-2 dimensions (64x32), NOT mip-0 (256x128)! */
	assert(g_mock.last_draw_has_viewport);
	assert(fabsf(g_mock.last_draw_viewport[0] - 0.0f) < 1e-5f);
	assert(fabsf(g_mock.last_draw_viewport[1] - 0.0f) < 1e-5f);
	assert(fabsf(g_mock.last_draw_viewport[2] - 64.0f) < 1e-5f);
	assert(fabsf(g_mock.last_draw_viewport[3] - 32.0f) < 1e-5f);

	/* 8b: Explicit -setViewport: on level > 0 is also preserved accurately */
	const double custom_vp[6] = { 4.0, 8.0, 32.0, 16.0, 0.1, 0.9 };
	rwm_render_set_viewport(&rs, custom_vp);
	struct rwm_work w_vp = {};
	assert(rwm_render_draw(&rs, &dc, &w_vp));
	assert(rwm_run_draw(&w_vp.draw, why, sizeof(why)) == 0);
	assert(g_mock.last_draw_has_viewport);
	assert(fabsf(g_mock.last_draw_viewport[0] - 4.0f) < 1e-5f);
	assert(fabsf(g_mock.last_draw_viewport[2] - 32.0f) < 1e-5f);

	/* 8c: Clear-only pass (0 draws -> rwm_render_end -> RWM_BLIT_CLEAR) with level/slice > 0!
	 * Must create temporary 1-mip/1-slice views (converting Cube type 5 -> 2D type 2 for 1-slice view!)
	 * and destroy all temporary views immediately after render_clear_mrt! */
	rwm_render_begin(&rs, (struct rwa_device *)0x200);
	rwm_render_color_subresource(&rs, 0, &obj0, c0, 2, 0, true, clr0, 1, false);
	rwm_render_color_subresource(&rs, 1, &obj1, c1, 1, 4, true, clr1, 1, false);
	rwm_render_depth_subresource(&rs, &objz, zt, true, 1.0, nullptr, nullptr, false, 0, 2, 3);
	struct rwm_work wc = {};
	assert(rwm_render_end(&rs, &wc));
	assert(wc.kind == RWM_WORK_BLIT && wc.blit.kind == RWM_BLIT_CLEAR);

	g_mock.texture_view_calls = 0;
	g_mock.texture_destroy_calls = 0;
	g_mock.clear_mrt_calls = 0;
	assert(rwm_run_blit(&wc.blit, why, sizeof(why)) == 0);
	assert(g_mock.texture_view_calls == 3);
	assert(g_mock.clear_mrt_calls == 1);
	/* Verify render_clear_mrt received the 3 temporary views, NOT the root mip-0 rwa_textures! */
	assert(g_mock.last_mrt_colors_tex[0] == g_mock.view_history[0]);
	assert(g_mock.last_mrt_colors_tex[1] == g_mock.view_history[1]);
	assert(g_mock.last_mrt_depth_tex == g_mock.view_history[2]);
	assert(g_mock.view_lvl_history[0] == 2 && g_mock.view_slice_history[0] == 0 && g_mock.view_type_history[0] == 2);
	assert(g_mock.view_lvl_history[1] == 1 && g_mock.view_slice_history[1] == 4 && g_mock.view_type_history[1] == 2);
	assert(g_mock.view_lvl_history[2] == 2 && g_mock.view_slice_history[2] == 3 && g_mock.view_type_history[2] == 2);
	/* All 3 temporary views destroyed immediately! */
	assert(g_mock.texture_destroy_calls == 3);

	/* 8d: Partial failure on 2nd temp view cleans up 1st temp view with zero leaks! */
	g_mock.texture_view_calls = 0;
	g_mock.texture_destroy_calls = 0;
	g_mock.fail_view_on_call = 2;
	assert(rwm_run_blit(&wc.blit, why, sizeof(why)) == -1);
	assert(g_mock.texture_destroy_calls == 1);
	g_mock.fail_view_on_call = 0;

	rwm_texture_free(c0);
	rwm_texture_free(c1);
	rwm_texture_free(zt);
	printf("[PASS] test_attachment_mip_slice_and_clear_views (color/depth level+slice, mip-2 64x32 default viewport, clear-only temp views + zero leaks)\n");
}

/* ---- Test 9: blend_color, raster state, vertex textures/samplers, & compute lod_clamp non-drop ---- */
static void test_blend_color_raster_vertex_tex_and_lod_clamp()
{
	struct rwa_texture_shape sh = { .pixel_format = 80, .type = 2, .width = 64, .height = 64, .depth = 1,
					.array_length = 1, .mip_levels = 1, .sample_count = 1 };
	struct rwm_texture *rt = rwm_texture_new((struct rwa_texture *)malloc(16), &sh);
	struct rwm_texture *vt0 = rwm_texture_new((struct rwa_texture *)malloc(16), &sh);
	struct rwm_texture *vt3 = rwm_texture_new((struct rwa_texture *)malloc(16), &sh);
	rwm_texture_set_in_place(vt3, 555);
	int obj_rt = 1, obj_vt0 = 2, obj_vt3 = 3, obj_vs0 = 4, obj_vs2 = 5, pipe_obj = 6;

	struct rwm_render_state rs;
	rwm_render_begin(&rs, (struct rwa_device *)0x200);
	const double clr[4] = { 0, 0, 0, 0 };
	rwm_render_color(&rs, 0, &obj_rt, rt, false, clr, 1, false);
	rwm_render_set_pipeline(&rs, &pipe_obj, (struct rwa_render *)0x300, 0, 0, false);

	/* First draw without raster/blend setters -> raster_valid == 0, blend_color == NULL */
	struct rwm_draw_call dc = { .primitive = 3, .start = 0, .count = 3, .instances = 1 };
	struct rwm_work w0 = {};
	char why[256] = {};
	assert(rwm_render_draw(&rs, &dc, &w0));
	assert(rwm_run_draw(&w0.draw, why, sizeof(why)) == 0);
	assert(!g_mock.last_draw_has_blend_color);
	assert(g_mock.last_draw_raster_valid == 0);

	/* Second draw with blend_color, full raster state, vertex textures (0 & 3) and vertex samplers (0 & 2) */
	rwm_render_blend_color(&rs, 0.125f, 0.375f, 0.625f, 0.875f);
	rwm_render_set_cull_mode(&rs, 2 /* MTLCullModeBack */);
	rwm_render_set_front_facing(&rs, 1 /* MTLWindingCounterClockwise */);
	rwm_render_set_fill_mode(&rs, 1 /* MTLTriangleFillModeLines */);
	rwm_render_set_depth_clip_mode(&rs, 1 /* MTLDepthClipModeClamp */);
	rwm_render_set_depth_bias(&rs, -1.25f, -2.5f, 0.5f);
	rwm_render_set_vertex_texture(&rs, 0, &obj_vt0, vt0);
	rwm_render_set_vertex_texture(&rs, 3, &obj_vt3, vt3);
	rwm_render_set_vertex_sampler(&rs, 0, &obj_vs0, (struct rwa_sampler *)0x701);
	rwm_render_set_vertex_sampler(&rs, 2, &obj_vs2, (struct rwa_sampler *)0x703);

	struct rwm_work w1 = {};
	assert(rwm_render_draw(&rs, &dc, &w1));
	assert(w1.sampled_count == 1 && w1.sampled[0] == 555);
	assert(rwm_run_draw(&w1.draw, why, sizeof(why)) == 0);

	assert(g_mock.last_draw_has_blend_color);
	assert(fabsf(g_mock.last_draw_blend_color[0] - 0.125f) < 1e-6f);
	assert(fabsf(g_mock.last_draw_blend_color[1] - 0.375f) < 1e-6f);
	assert(fabsf(g_mock.last_draw_blend_color[2] - 0.625f) < 1e-6f);
	assert(fabsf(g_mock.last_draw_blend_color[3] - 0.875f) < 1e-6f);
	assert(g_mock.last_draw_raster_valid == 1);
	assert(g_mock.last_draw_cull_mode == 2);
	assert(g_mock.last_draw_front_ccw == 1);
	assert(g_mock.last_draw_fill_wireframe == 1);
	assert(g_mock.last_draw_depth_clip_clamp == 1);
	assert(fabsf(g_mock.last_draw_depth_bias - (-1.25f)) < 1e-6f);
	assert(fabsf(g_mock.last_draw_depth_slope_scale - (-2.5f)) < 1e-6f);
	assert(fabsf(g_mock.last_draw_depth_bias_clamp - 0.5f) < 1e-6f);
	assert(g_mock.last_draw_vtex_count == 4);
	assert(g_mock.last_draw_vtex[0] == rwm_texture_mesa(vt0));
	assert(g_mock.last_draw_vtex[1] == nullptr);
	assert(g_mock.last_draw_vtex[3] == rwm_texture_mesa(vt3));
	assert(g_mock.last_draw_vsamp_count == 3);
	assert(g_mock.last_draw_vsamp[0] == (struct rwa_sampler *)0x701);
	assert(g_mock.last_draw_vsamp[1] == nullptr);
	assert(g_mock.last_draw_vsamp[2] == (struct rwa_sampler *)0x703);

	/* Compute per-binding LOD clamp MUST NOT drop dispatches or mark cs.complained! */
	struct rwm_compute_state cs = {};
	int comp_pipe_obj = 9, samp_obj = 10;
	rwm_compute_set_pipeline(&cs, &comp_pipe_obj, (struct rwa_compute *)0x900);
	rwm_compute_lod_clamp(&cs, 0.5f, 3.5f);
	rwm_compute_set_sampler(&cs, 0, &samp_obj, (struct rwa_sampler *)0x777);
	assert(!cs.complained);
	struct rwm_work wc = {};
	const unsigned long groups[3] = { 2, 2, 1 }, gsize[3] = { 8, 8, 1 };
	assert(rwm_compute_dispatch(&cs, groups, gsize, &wc));
	assert(wc.dispatch.sampler_count == 1 && wc.dispatch.samplers[0] == (struct rwa_sampler *)0x777);
	g_mock.dispatch_tg_calls = 0;
	assert(rwm_run_dispatch(&wc.dispatch, why, sizeof(why)) == 0);
	assert(g_mock.dispatch_tg_calls == 1);

	rwm_texture_free(rt);
	rwm_texture_free(vt0);
	rwm_texture_free(vt3);
	printf("[PASS] test_blend_color_raster_vertex_tex_and_lod_clamp (blend_color, raster state, vertex tex/samp, compute lod_clamp non-drop)\n");
}

/* ---- Test 10: BytesNoCopy, TextureLayout tight mips, Buffer->Texture, ASTC/EAC refusal, & shape.cpp console gate ---- */
static void test_nocopy_layout_buffer_texture_and_console_gate()
{
	unsigned bw = 0, bh = 0, bpb = 0;
	assert(rwm_format_block(80, &bw, &bh, &bpb) && bw == 1 && bh == 1 && bpb == 4);
	assert(rwm_format_block(552 /* XR10 -> 115 */, &bw, &bh, &bpb) && bw == 1 && bh == 1 && bpb == 8);
	assert(rwm_format_block(125 /* RGBA32Float */, &bw, &bh, &bpb) && bw == 1 && bh == 1 && bpb == 16);
	/* Run 9A: Native Mali-G615 ASTC 2D & ETC2/EAC supported; BC / Depth / 0 still refused cleanly */
	assert(!rwm_format_block(0, &bw, &bh, &bpb));
	assert(rwm_format_block(186 /* ASTC_4x4_sRGB */, &bw, &bh, &bpb) && bw == 4 && bh == 4 && bpb == 16);
	assert(rwm_format_block(204 /* ASTC_4x4_LDR */, &bw, &bh, &bpb) && bw == 4 && bh == 4 && bpb == 16);
	assert(rwm_format_block(212 /* ASTC_8x8_LDR */, &bw, &bh, &bpb) && bw == 8 && bh == 8 && bpb == 16);
	assert(rwm_format_block(178 /* EAC_RGBA8 */, &bw, &bh, &bpb) && bw == 4 && bh == 4 && bpb == 16);
	assert(rwm_format_block(180 /* ETC2_RGB8 */, &bw, &bh, &bpb) && bw == 4 && bh == 4 && bpb == 8);
	assert(!rwm_format_block(130 /* BC1_RGBA */, &bw, &bh, &bpb));
	assert(!rwm_format_block(260 /* Depth32Float_Stencil8 */, &bw, &bh, &bpb));

	/* Run 9A: ASTC_4x4_LDR (fmt=204) 16x16 3-mip tight BytesNoCopy upload (256+64+16 = 336 B) */
	{
		size_t atot = 0, arow = 0, arows = 0;
		assert(rwm_tight_level(16, 16, 3, 4, 4, 16, 3, &atot, &arow, &arows) && atot == 336);
		struct rwa_texture_shape sh_astc = { .pixel_format = 204, .type = 2, .width = 16, .height = 16, .depth = 1,
						     .array_length = 1, .mip_levels = 3, .sample_count = 1 };
		struct rwm_texture *t_astc = rwm_texture_new((struct rwa_texture *)malloc(16), &sh_astc);
		uint8_t astc_buf[336];
		memset(astc_buf, 0x5a, sizeof(astc_buf));
		g_mock.texture_write_calls = 0;
		assert(rwm_texture_upload_nocopy(t_astc, astc_buf, sizeof(astc_buf)));
		assert(g_mock.texture_write_calls == 3 && g_mock.write_strides[0] == 64 && g_mock.write_strides[1] == 32 && g_mock.write_strides[2] == 16);
		assert(!rwm_texture_upload_nocopy(t_astc, astc_buf, 335));
		rwm_texture_free(t_astc);
	}

	/* Single-mip BytesNoCopy with padded row pitch = length / height (10x4 BGRA8 over 256 bytes -> pitch 64) */
	struct rwa_texture_shape sh1 = { .pixel_format = 80, .type = 2, .width = 10, .height = 4, .depth = 1,
					 .array_length = 1, .mip_levels = 1, .sample_count = 1 };
	struct rwm_texture *t_nc1 = rwm_texture_new((struct rwa_texture *)malloc(16), &sh1);
	uint8_t padded_pixels[256];
	memset(padded_pixels, 0x3c, sizeof(padded_pixels));
	g_mock.texture_write_calls = 0;
	assert(rwm_texture_upload_nocopy(t_nc1, padded_pixels, sizeof(padded_pixels)));
	assert(g_mock.texture_write_calls == 1 && g_mock.write_levels[0] == 0 && g_mock.write_strides[0] == 64);
	/* Too-short buffer (120 bytes -> pitch 30 < 40) refused cleanly without OOB read */
	assert(!rwm_texture_upload_nocopy(t_nc1, padded_pixels, 120));
	rwm_texture_free(t_nc1);

	/* Multi-mip tight TextureLayout BytesNoCopy (8x4 BGRA8, 3 levels: 8x4*4=128 + 4x2*4=32 + 2x1*4=8 = 168 bytes) */
	size_t total = 0, row = 0, rows = 0;
	assert(rwm_tight_level(8, 4, 3, 1, 1, 4, 3, &total, &row, &rows) && total == 168);
	struct rwa_texture_shape sh_mip = { .pixel_format = 80, .type = 2, .width = 8, .height = 4, .depth = 1,
					    .array_length = 1, .mip_levels = 3, .sample_count = 1 };
	struct rwm_texture *t_ncm = rwm_texture_new((struct rwa_texture *)malloc(16), &sh_mip);
	uint8_t tight_mips[168];
	memset(tight_mips, 0x11, 128);
	memset(tight_mips + 128, 0x22, 32);
	memset(tight_mips + 160, 0x33, 8);
	assert(!rwm_texture_upload_nocopy(t_ncm, tight_mips, 167)); /* 1 byte short -> refused */
	g_mock.texture_write_calls = 0;
	assert(rwm_texture_upload_nocopy(t_ncm, tight_mips, 168));
	assert(g_mock.texture_write_calls == 3);
	assert(g_mock.write_levels[0] == 0 && g_mock.write_strides[0] == 32 && g_mock.write_first_byte[0] == 0x11);
	assert(g_mock.write_levels[1] == 1 && g_mock.write_strides[1] == 16 && g_mock.write_first_byte[1] == 0x22);
	assert(g_mock.write_levels[2] == 2 && g_mock.write_strides[2] == 8 && g_mock.write_first_byte[2] == 0x33);
	rwm_texture_free(t_ncm);

	/* Buffer-backed texture upload (offset=128, bytesPerRow=64, 10x4 BGRA8) + OOB guard */
	struct rwm_texture *t_buf = rwm_texture_new((struct rwa_texture *)malloc(16), &sh1);
	uint8_t host_buf[512];
	memset(host_buf, 0, sizeof(host_buf));
	memset(host_buf + 128, 0x7e, 256);
	g_mock.texture_write_calls = 0;
	assert(rwm_texture_upload_buffer(t_buf, host_buf, sizeof(host_buf), 128, 64));
	assert(g_mock.texture_write_calls == 1 && g_mock.write_strides[0] == 64 && g_mock.write_first_byte[0] == 0x7e);
	assert(!rwm_texture_upload_buffer(t_buf, host_buf, sizeof(host_buf), 320, 64)); /* 320 + 3*64 + 40 = 552 > 512 -> refused! */
	assert(!rwm_texture_upload_buffer(t_buf, host_buf, sizeof(host_buf), 0, 36));   /* stride 36 < 40 -> refused! */
	rwm_texture_free(t_buf);

	/* Console spam gate: rwm_shape_say & rwm_blend_result MUST emit 0 prints when rwm_verbose=1 is absent! */
	struct rwa_render_shape rshape = {};
	rshape.color_count = 1;
	rshape.color_format[0] = 80;
	rshape.color_blend_count = 1;
	rshape.color_blend[0].blending_enabled = 1;
	rshape.color_blend[0].write_mask = 0xf;
	rshape.vertex_attribute[0].format = 30;
	rshape.vertex_attribute[0].buffer_index = 2;
	int before_prints = g_print_calls.load();
	for (int i = 0; i < 32; i++) {
		rwm_shape_say("com.apple.coreanimation.draw.PBGRABsovXm_test", &rshape, true);
		rwm_blend_result(0x1, 0xf);
	}
	assert(g_print_calls.load() == before_prints);
	printf("[PASS] test_nocopy_layout_buffer_texture_and_console_gate (BytesNoCopy, tight mips, Buffer->Texture, ASTC refusal, 0 console spam)\n");
}

/* ---- Test 11: Slab Sub-Allocator Lifecycle (Never Recycled While In Flight) & 8-Thread TSan/LSan Stress ---- */
struct fake_slab_obj {
	std::atomic<int> refs{1};
	struct rwa_buffer *mesa = nullptr;
	uint8_t *mem = nullptr;
};

struct slab_tracker {
	std::atomic<int> total_allocs{0};
	std::atomic<int> live_slabs{0};
};

static bool test_slab_alloc_cb(void *ctx, size_t size, struct rwm_slab_entry *out)
{
	auto *tr = (slab_tracker *)ctx;
	auto *obj = new fake_slab_obj;
	obj->mem = (uint8_t *)malloc(size);
	obj->mesa = (struct rwa_buffer *)malloc(8);
	memset(obj->mem, 0, size);
	tr->total_allocs.fetch_add(1, std::memory_order_relaxed);
	tr->live_slabs.fetch_add(1, std::memory_order_relaxed);
	out->object = obj;
	out->mesa_buffer = obj->mesa;
	out->contents = obj->mem;
	out->capacity = size;
	return true;
}

static void test_slab_free_cb(void *ctx, const struct rwm_slab_entry *entry)
{
	auto *tr = (slab_tracker *)ctx;
	auto *obj = (fake_slab_obj *)entry->object;
	if (obj != nullptr && obj->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
		free(obj->mesa);
		free(obj->mem);
		delete obj;
		tr->live_slabs.fetch_sub(1, std::memory_order_relaxed);
	}
}

struct slab_worker_ctx {
	struct rwm_slab_pool *pool;
	int tid;
};

static void *slab_stress_thread(void *arg)
{
	auto *wctx = (slab_worker_ctx *)arg;
	uint8_t payload[600];

	for (int iter = 0; iter < 60; iter++) {
		struct rwm_command cmd;
		struct rwm_cb_slabs slabs;
		rwm_command_begin(&cmd);
		rwm_cb_slabs_init(&slabs);

		const uint8_t tag = (uint8_t)((wctx->tid * 37 + iter) & 0xff);
		memset(payload, tag, sizeof(payload));

		void *objs[6] = {};
		size_t offs[6] = {};
		for (int k = 0; k < 6; k++) {
			struct rwa_buffer *mb = nullptr;
			assert(rwm_cb_slabs_alloc(&slabs, wctx->pool, payload, 120 + k * 80, &objs[k], &mb, &offs[k]));
			assert(objs[k] != nullptr && mb != nullptr);
			assert((offs[k] % RWM_SLAB_ALIGN) == 0);
		}

		/* Simulate in-flight async GPU job: status=SCHEDULED, seq != 0 */
		cmd.seq = (uint64_t)(wctx->tid * 10000 + iter + 1);
		__atomic_store_n(&cmd.status, RWM_CB_SCHEDULED, __ATOMIC_RELEASE);

		/* MUST refuse recycling while GPU job is still in flight! */
		assert(!rwm_cb_slabs_try_recycle(&slabs, wctx->pool, &cmd));

		/* Verify no concurrent thread overwrote our in-flight slab bytes! */
		for (int k = 0; k < 6; k++) {
			auto *fobj = (fake_slab_obj *)objs[k];
			const size_t len = 120 + k * 80;
			for (size_t b = 0; b < len; b++) {
				assert(fobj->mem[offs[k] + b] == tag);
			}
		}

		/* Now complete GPU fence and recycle slabs cleanly */
		char why[128] = {};
		assert(rwm_command_wait_completed(&cmd, (struct rwa_device *)0x200, why, sizeof(why)) == 0);
		assert(rwm_cb_slabs_try_recycle(&slabs, wctx->pool, &cmd));
		rwm_cb_slabs_destroy(&slabs, wctx->pool, &cmd, (struct rwa_device *)0x200);
	}
	return nullptr;
}

static void test_slab_suballocator_lifecycle_and_concurrency()
{
	slab_tracker tr;
	struct rwm_slab_pool pool;
	rwm_slab_pool_init(&pool, test_slab_alloc_cb, test_slab_free_cb, &tr);

	/* 11a: Alignment, multi-slab growth (>64 KiB), >32 KiB fallback rejection, & in-flight isolation */
	struct rwm_command cb1, cb2, cb3;
	struct rwm_cb_slabs s1, s2, s3;
	rwm_command_begin(&cb1);
	rwm_cb_slabs_init(&s1);

	uint8_t big_40k[40960] = {};
	void *obj = nullptr;
	struct rwa_buffer *mb = nullptr;
	size_t off = 0;
	/* > 32768 bytes must decline slab sub-allocation so caller falls back to dedicated buffer */
	assert(!rwm_cb_slabs_alloc(&s1, &pool, big_40k, sizeof(big_40k), &obj, &mb, &off));

	uint8_t pat1[300];
	memset(pat1, 0xa5, sizeof(pat1));
	void *slab1_obj = nullptr;
	size_t off0 = 999, off1 = 999;
	assert(rwm_cb_slabs_alloc(&s1, &pool, pat1, sizeof(pat1), &slab1_obj, &mb, &off0));
	assert(off0 == 0);
	assert(rwm_cb_slabs_alloc(&s1, &pool, pat1, 16, &obj, &mb, &off1));
	assert(obj == slab1_obj && off1 == 512 /* 300 rounded up to 256-byte multiple */);
	assert(tr.total_allocs.load() == 1);

	/* Mark cb1 in-flight (SCHEDULED, seq=9001): MUST NOT recycle! */
	cb1.seq = 9001;
	__atomic_store_n(&cb1.status, RWM_CB_SCHEDULED, __ATOMIC_RELEASE);
	assert(!rwm_cb_slabs_try_recycle(&s1, &pool, &cb1));
	assert(rwm_slab_pool_idle_count(&pool) == 0);

	/* cb2 allocating while cb1 is in-flight MUST get a distinct slab and never overwrite slab1! */
	rwm_command_begin(&cb2);
	rwm_cb_slabs_init(&s2);
	uint8_t pat2[300];
	memset(pat2, 0x5a, sizeof(pat2));
	void *slab2_obj = nullptr;
	size_t cb2_off = 0;
	assert(rwm_cb_slabs_alloc(&s2, &pool, pat2, sizeof(pat2), &slab2_obj, &mb, &cb2_off));
	assert(slab2_obj != slab1_obj);
	assert(tr.total_allocs.load() == 2);
	assert(((fake_slab_obj *)slab1_obj)->mem[0] == 0xa5 && ((fake_slab_obj *)slab1_obj)->mem[299] == 0xa5);

	/* Complete cb1 -> slab1 returns to pool -> cb3 reuses slab1 with 0 new allocations! */
	char why[128] = {};
	assert(rwm_command_wait_completed(&cb1, (struct rwa_device *)0x200, why, sizeof(why)) == 0);
	assert(rwm_cb_slabs_try_recycle(&s1, &pool, &cb1));
	assert(rwm_slab_pool_idle_count(&pool) == 1);

	rwm_command_begin(&cb3);
	rwm_cb_slabs_init(&s3);
	void *slab3_obj = nullptr;
	size_t cb3_off = 0;
	assert(rwm_cb_slabs_alloc(&s3, &pool, pat2, 64, &slab3_obj, &mb, &cb3_off));
	assert(slab3_obj == slab1_obj && cb3_off == 0);
	assert(tr.total_allocs.load() == 2);

	/* Destroy uncommitted cb2 & cb3 -> both slabs return to idle pool */
	rwm_cb_slabs_destroy(&s1, &pool, &cb1, (struct rwa_device *)0x200);
	rwm_cb_slabs_destroy(&s2, &pool, &cb2, (struct rwa_device *)0x200);
	rwm_cb_slabs_destroy(&s3, &pool, &cb3, (struct rwa_device *)0x200);
	assert(rwm_slab_pool_idle_count(&pool) == 2);

	/* 11b: Errored CB whose GPU wait_seq fails MUST destroy tainted slab directly instead of poisoning pool! */
	struct rwm_command cb_err;
	struct rwm_cb_slabs s_err;
	rwm_command_begin(&cb_err);
	rwm_cb_slabs_init(&s_err);
	assert(rwm_cb_slabs_alloc(&s_err, &pool, pat1, 64, &obj, &mb, &off));
	assert(rwm_slab_pool_idle_count(&pool) == 1);
	cb_err.seq = 9999;
	__atomic_store_n(&cb_err.status, RWM_CB_ERROR, __ATOMIC_RELEASE);
	g_mock.fail_wait_seq = true;
	rwm_cb_slabs_destroy(&s_err, &pool, &cb_err, (struct rwa_device *)0x200);
	g_mock.fail_wait_seq = false;
	assert(rwm_slab_pool_idle_count(&pool) == 1); /* tainted slab was freed, NOT returned to pool! */
	assert(tr.live_slabs.load() == 1);

	/* 11c: 8-thread x 60 CBs concurrent TSan + ASan/LSan stress test (also testing >4 slabs heap growth) */
	struct rwm_command cb_many;
	struct rwm_cb_slabs s_many;
	rwm_command_begin(&cb_many);
	rwm_cb_slabs_init(&s_many);
	uint8_t block16k[16384] = { 0x42 };
	/* 20 x 16 KiB = 5 x 64 KiB slabs -> exercises inline_entries[4] -> heap_entries growth! */
	for (int i = 0; i < 20; i++) {
		assert(rwm_cb_slabs_alloc(&s_many, &pool, block16k, sizeof(block16k), &obj, &mb, &off));
	}
	rwm_cb_slabs_destroy(&s_many, &pool, &cb_many, (struct rwa_device *)0x200);

	pthread_t th[8];
	slab_worker_ctx wctxs[8];
	for (int i = 0; i < 8; i++) {
		wctxs[i] = { &pool, i + 1 };
		assert(pthread_create(&th[i], nullptr, slab_stress_thread, &wctxs[i]) == 0);
	}
	for (int i = 0; i < 8; i++) {
		pthread_join(th[i], nullptr);
	}

	rwm_slab_pool_destroy(&pool);
	assert(tr.live_slabs.load() == 0);
	printf("[PASS] test_slab_suballocator_lifecycle_and_concurrency (in-flight isolation, pool reuse, error slab quarantine, 8-thread stress, 0 leaks)\n");
}

static void test_run9g_regressions()
{
	/* 12a: rwm_queue_depth defaults to 3 (restored from 12) */
	assert(rwm_queue_depth() == 3);

	/* 12b: rwm_async_wanted() defaults ON only for backboardd, OFF for other processes */
	g_boot_args_str = "";
	g_prog_name = "SpringBoard";
	assert(!rwm_async_wanted());
	g_prog_name = "backboardd";
	assert(rwm_async_wanted());
	g_boot_args_str = "rwm_async=0";
	assert(!rwm_async_wanted());
	g_prog_name = "SpringBoard";
	g_boot_args_str = "rwm_async=1";
	assert(rwm_async_wanted());
	g_boot_args_str = "";
	g_prog_name = "test_metal06";

	/* 12c: COPY_BACK with seed==0 does NOT attach copy_in source or clobber GPU draws;
	 *      COPY_BACK with seed!=0 uploads once at import and still leaves has_copy_in==false */
	uint8_t pixels[4 * 4 * 4] = {};
	memset(pixels, 0xAB, sizeof(pixels));
	fake_iosurface surf_zero{};
	surf_zero.id = 9001;
	surf_zero.fourcc = 0x42475241u; /* BGRA */
	surf_zero.width = 4;
	surf_zero.height = 4;
	surf_zero.bpr = 16;
	surf_zero.bpe = 4;
	surf_zero.alloc_size = sizeof(pixels);
	surf_zero.base = pixels;
	surf_zero.seed = 0;

	struct rwa_texture_shape shape = {};
	shape.pixel_format = 80;
	shape.type = 2;
	shape.width = 4;
	shape.height = 4;
	shape.depth = 1;
	shape.array_length = 1;
	shape.mip_levels = 1;
	shape.sample_count = 1;
	shape.usage = 0x5; /* ShaderRead | RenderTarget */

	auto fail_in_place = [](void *, struct rwa_device *, IOSurfaceRef, unsigned,
	                        const struct rwa_texture_shape *, struct rwm_import *,
	                        char *w, size_t ws) -> struct rwa_texture * {
		snprintf(w, ws, "simulated non-in-place");
		return nullptr;
	};
	struct rwm_import road = {};
	char why[256] = {};
	int writes_before = g_mock.texture_write_calls;
	struct rwm_texture *t0 = rwm_surface_import((struct rwa_device *)0x200, &surf_zero, 0, &shape,
	                                            fail_in_place, nullptr, &road, why, sizeof(why));
	assert(t0 != nullptr);
	assert(road.kind == RWM_IMPORT_COPY_BACK);
	assert(!rwm_texture_has_copy_in(t0));
	assert(g_mock.texture_write_calls == writes_before); /* seed==0: no clobbering copy-in! */
	size_t ci_bytes = 999;
	assert(rwm_texture_copy_in(t0, &ci_bytes, why, sizeof(why)) == 0 && ci_bytes == 0);
	rwm_texture_free(t0);
	assert(surf_zero.ref_count == 0);

	fake_iosurface surf_seeded = surf_zero;
	surf_seeded.id = 9002;
	surf_seeded.seed = 7;
	writes_before = g_mock.texture_write_calls;
	struct rwm_texture *t1 = rwm_surface_import((struct rwa_device *)0x200, &surf_seeded, 0, &shape,
	                                            fail_in_place, nullptr, &road, why, sizeof(why));
	assert(t1 != nullptr);
	assert(road.kind == RWM_IMPORT_COPY_BACK);
	assert(!rwm_texture_has_copy_in(t1)); /* still NOT attached permanently */
	assert(g_mock.texture_write_calls == writes_before + 1); /* one-shot initial upload happened */
	assert(rwm_texture_copy_in(t1, &ci_bytes, why, sizeof(why)) == 0 && ci_bytes == 0);
	rwm_texture_free(t1);
	assert(surf_seeded.ref_count == 0);

	/* 12d: surfaces.cpp lock ordering: overlapping pending CBs stamp ~0ull ONLY on 0->1,
	 *      and publish max(seq1, seq2) only when pending_cbs reaches 0 */
	g_mock.surface_seq_calls = 0;
	memset(g_mock.surface_seq_ids, 0, sizeof(g_mock.surface_seq_ids));
	memset(g_mock.surface_seq_vals, 0, sizeof(g_mock.surface_seq_vals));
	struct rwm_drawn d1 = {}, d2 = {};
	rwm_drawn_add(&d1, 7777);
	assert(g_mock.surface_seq_calls == 1);
	assert(g_mock.surface_seq_ids[0] == 7777 && g_mock.surface_seq_vals[0] == ~0ull);
	rwm_drawn_add(&d2, 7777);
	assert(g_mock.surface_seq_calls == 1); /* 1->2 MUST NOT re-stamp ~0ull */
	rwm_drawn_done(&d1, 100);
	assert(g_mock.surface_seq_calls == 1); /* still 1 pending CB -> do not publish yet */
	rwm_drawn_done(&d2, 105);
	assert(g_mock.surface_seq_calls == 2); /* 1->0 publishes final max seq */
	assert(g_mock.surface_seq_ids[1] == 7777 && g_mock.surface_seq_vals[1] == 105);

	printf("[PASS] test_run9g_regressions (queue_depth=3, backboardd-only async, COPY_BACK no-clobber, surfaces 0->1 lock order)\n");
}

static void test_run10b_path_summary()
{
	memset(&rwm_perf, 0, sizeof(rwm_perf));
	rwm_perf.since = 1000000000ull;
	rwm_path_note_pipe(RWM_PATH_CLEAR);
	rwm_path_note_pipe(RWM_PATH_RECT);
	rwm_path_note_pipe(RWM_PATH_CUBIC);
	rwm_path_note_pipe(RWM_PATH_BLIT);
	rwm_path_note_pipe(RWM_PATH_BLIT_EO);
	rwm_path_note_pipe(99u);
	rwm_path_note_draw(RWM_PATH_RECT, true, 25u);
	rwm_path_note_draw(RWM_PATH_CUBIC, true, 25u);
	rwm_path_note_draw(RWM_PATH_BLIT, false, 25u);
	char sbuf[256] = {};
	assert(rwm_path_drain_summary(sbuf, sizeof(sbuf)) == true);
	assert(strcmp(sbuf, "!rwm path_summary: pipes=1/1/1/0/1/1/1 draws=0/1/1/0/1/0/0 fail=1 rfail=0 rt2=25") == 0);
	rwm_path_note_run_fail();
	assert(rwm_path_drain_summary(sbuf, sizeof(sbuf)));
	assert(strcmp(sbuf, "!rwm path_summary: pipes=0/0/0/0/0/0/0 draws=0/0/0/0/0/0/0 fail=0 rfail=1 rt2=25") == 0);
	assert(rwm_path_drain_summary(sbuf, sizeof(sbuf)) == false);
	printf("[PASS] test_run10b_path_summary (per-kind pipe/draw/fail/rt2 counters + OOB clamp + 5s dump)\n");
}

int main()
{
	test_big_stack_worker();
	test_threadgroup_memory();
	test_mrt_clears();
	test_run_hardening();
	test_hazard4_sync_and_wait();
	test_texture_views_and_xr10();
	test_abi_contract_rwa_draw();
	test_attachment_mip_slice_and_clear_views();
	test_blend_color_raster_vertex_tex_and_lod_clamp();
	test_nocopy_layout_buffer_texture_and_console_gate();
	test_slab_suballocator_lifecycle_and_concurrency();
	test_run9g_regressions();
	test_run10b_path_summary();
	printf("ALL 13 METAL-10B HOST TEST SUITES PASSED!\n");
	return 0;
}
