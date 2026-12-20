/*
 * What a render pipeline asks for, said when boot-arg rwm_verbose=1 is set so backboardd's render
 * thread never blocks on synchronous /dev/console writes during normal operation.
 */
#include "rwm.h"

#include <stdio.h>
#include <string.h>
#include <sys/sysctl.h>

namespace {

bool
verbose_wanted()
{
	static int wanted = -1;
	int v = __atomic_load_n(&wanted, __ATOMIC_RELAXED);

	if (v < 0) {
		v = rwm_boot_arg("rwm_verbose=1") ? 1 : 0;
		__atomic_store_n(&wanted, v, __ATOMIC_RELAXED);
	}
	return v != 0;
}

bool
due(unsigned long &times)
{
	const unsigned long n = ++times;
	return (n & (n - 1)) == 0;
}

bool
blend_line(unsigned attachment, unsigned format, const struct rwa_color_blend *b)
{
	static struct {
		unsigned attachment, format;
		struct rwa_color_blend b;
		unsigned long times;
	} seen[32];
	static unsigned nseen;
	static unsigned long beyond;
	unsigned long *times = nullptr;

	for (unsigned i = 0; i < nseen; i++) {
		if (seen[i].attachment == attachment && seen[i].format == format && memcmp(&seen[i].b, b, sizeof(*b)) == 0) {
			times = &seen[i].times;
			break;
		}
	}
	if (times == nullptr && nseen < sizeof(seen) / sizeof(seen[0])) {
		seen[nseen].attachment = attachment;
		seen[nseen].format = format;
		seen[nseen].b = *b;
		times = &seen[nseen].times;
		nseen++;
	}
	if (times == nullptr) {
		times = &beyond;
	}
	if (!due(*times)) {
		return false;
	}
	rwm_print("blend: attachment %u format %u blend %u rgb %u/%u op %u alpha %u/%u op %u writeMask 0x%x\n", attachment,
		  format, b->blending_enabled, b->source_rgb_blend_factor, b->destination_rgb_blend_factor,
		  b->rgb_blend_operation, b->source_alpha_blend_factor, b->destination_alpha_blend_factor,
		  b->alpha_blend_operation, b->write_mask);
	if (*times > 1) {
		rwm_print("  ... and that is the %lu'th pipeline asking for exactly that%s\n", *times,
			  times == &beyond ? ", counting every configuration past the thirty-two this keeps apart" : "");
	}
	return true;
}

bool
ends_with(const char *text, const char *end)
{
	const size_t a = strlen(text), b = strlen(end);

	return a >= b && strcmp(text + a - b, end) == 0;
}

} // namespace

extern "C" void
rwm_shape_say(const char *label, const struct rwa_render_shape *shape, bool has_vertex_descriptor)
{
	const bool verbose = verbose_wanted();

	if (verbose) {
		bool blend_is_new = false;

		for (unsigned i = 0; i < shape->color_count && i < 8; i++) {
			blend_is_new |= blend_line(i, shape->color_format[i], &shape->color_blend[i]);
		}
		if (blend_is_new) {
			rwm_print("blend: ... and the first such pipeline's label is %s\n", label != nullptr ? label : "(none)");
		}
	}
	if (!has_vertex_descriptor) {
		return;
	}

	static int layout_said;

	if (!__atomic_load_n(&layout_said, __ATOMIC_RELAXED) && label != nullptr &&
	    (ends_with(label, "draw.PBGRAXm_A2Xhf") || ends_with(label, ".PBGRAXm_A2Xhf"))) {
		if (!__atomic_exchange_n(&layout_said, 1, __ATOMIC_RELAXED)) {
			const struct rwa_color_blend &b = shape->color_blend[0];
			char line[240];
			int n = snprintf(line, sizeof(line), "!rwm A2Xhf blend %u op %u/%u src %u/%u dst %u/%u mask %#x; layout:",
					 b.blending_enabled, b.rgb_blend_operation, b.alpha_blend_operation, b.source_rgb_blend_factor,
					 b.source_alpha_blend_factor, b.destination_rgb_blend_factor, b.destination_alpha_blend_factor,
					 b.write_mask);

			for (unsigned i = 0; i < RWA_MAX_VERTEX_ATTRIBUTES && n < (int)sizeof(line) - 40; i++) {
				if (shape->vertex_attribute[i].format != 0) {
					const unsigned buffer = shape->vertex_attribute[i].buffer_index;

					n += snprintf(line + n, sizeof(line) - n, " a%u fmt %u off %u buf %u stride %u;", i,
						      shape->vertex_attribute[i].format, shape->vertex_attribute[i].offset, buffer,
						      buffer < RWA_MAX_VERTEX_BUFFERS ? shape->vertex_layout[buffer].stride : 0);
				}
			}
			sysctlbyname("kern.hakios.say", NULL, NULL, line, strlen(line));
		}
	}

	if (!verbose) {
		return;
	}

	unsigned configured = 0, highest = 0;

	for (unsigned i = 0; i < RWA_MAX_VERTEX_ATTRIBUTES; i++) {
		if (shape->vertex_attribute[i].format != 0) {
			configured++;
			if (shape->vertex_attribute[i].buffer_index > highest) {
				highest = shape->vertex_attribute[i].buffer_index;
			}
		}
	}
	if (configured > 0) {
		rwm_print("this pipeline's vertex descriptor configures %u attribute%s, the highest from buffer index %u\n",
			  configured, configured == 1 ? "" : "s", highest);
	}
}

extern "C" void
rwm_blend_result(unsigned enabled_mask, unsigned write_masks)
{
	if (!verbose_wanted()) {
		return;
	}

	static struct { unsigned enabled, masks; unsigned long times; } seen[16];
	static unsigned nseen;
	static unsigned long beyond;
	unsigned long *times = nullptr;

	for (unsigned i = 0; i < nseen; i++) {
		if (seen[i].enabled == enabled_mask && seen[i].masks == write_masks) {
			times = &seen[i].times;
			break;
		}
	}
	if (times == nullptr && nseen < sizeof(seen) / sizeof(seen[0])) {
		seen[nseen].enabled = enabled_mask;
		seen[nseen].masks = write_masks;
		times = &seen[nseen].times;
		nseen++;
	}
	if (times == nullptr) {
		times = &beyond;
	}
	if (!due(*times)) {
		return;
	}
	rwm_print("blend: the library blends attachments 0x%x and writes 0x%08x (four Gallium bits per attachment, "
		  "R 0x1 .. A 0x8)\n", enabled_mask, write_masks);
	if (*times > 1) {
		rwm_print("  ... and that is the %lu'th pipeline it made that of\n", *times);
	}
}

#include <cstdio>

static unsigned g_path_pipes[RWM_PATH_KIND_COUNT];
static unsigned g_path_draws[RWM_PATH_KIND_COUNT];
static unsigned g_path_fails;
static unsigned g_path_run_fails;
static unsigned g_path_last_rt2_fmt;

extern "C" void
rwm_path_note_pipe(unsigned kind)
{
	if (kind >= RWM_PATH_KIND_COUNT) {
		kind = RWM_PATH_OTHER;
	}
	__atomic_fetch_add(&g_path_pipes[kind], 1u, __ATOMIC_RELAXED);
}

extern "C" void
rwm_path_note_draw(unsigned kind, bool ok, unsigned rt2_fmt)
{
	if (kind >= RWM_PATH_KIND_COUNT) {
		kind = RWM_PATH_OTHER;
	}
	__atomic_fetch_add(&g_path_draws[kind], 1u, __ATOMIC_RELAXED);
	if (!ok) {
		__atomic_fetch_add(&g_path_fails, 1u, __ATOMIC_RELAXED);
	}
	if (rt2_fmt != 0) {
		__atomic_store_n(&g_path_last_rt2_fmt, rt2_fmt, __ATOMIC_RELAXED);
	}
}

extern "C" void
rwm_path_note_run_fail(void)
{
	__atomic_fetch_add(&g_path_run_fails, 1u, __ATOMIC_RELAXED);
}

extern "C" bool
rwm_path_drain_summary(char *buf, size_t len)
{
	unsigned pp[RWM_PATH_KIND_COUNT], pd[RWM_PATH_KIND_COUNT];
	unsigned ptotal = 0;
	for (unsigned k = 0; k < RWM_PATH_KIND_COUNT; k++) {
		pp[k] = __atomic_exchange_n(&g_path_pipes[k], 0u, __ATOMIC_RELAXED);
		pd[k] = __atomic_exchange_n(&g_path_draws[k], 0u, __ATOMIC_RELAXED);
		ptotal += pp[k] + pd[k];
	}
	const unsigned pfail = __atomic_exchange_n(&g_path_fails, 0u, __ATOMIC_RELAXED);
	const unsigned prfail = __atomic_exchange_n(&g_path_run_fails, 0u, __ATOMIC_RELAXED);
	const unsigned prt2 = __atomic_load_n(&g_path_last_rt2_fmt, __ATOMIC_RELAXED);
	if (ptotal == 0 && pfail == 0 && prfail == 0) {
		return false;
	}
	if (buf != nullptr && len > 0) {
		snprintf(buf, len,
			 "!rwm path_summary: pipes=%u/%u/%u/%u/%u/%u/%u draws=%u/%u/%u/%u/%u/%u/%u fail=%u rfail=%u rt2=%u",
			 pp[0], pp[1], pp[2], pp[3], pp[4], pp[5], pp[6],
			 pd[0], pd[1], pd[2], pd[3], pd[4], pd[5], pd[6],
			 pfail, prfail, prt2);
	}
	return true;
}
