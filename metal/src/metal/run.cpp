/*
 * A command buffer's work, run when it is committed -- Metal's rule, kept: the recorded commands run here and not
 * when they were encoded, in the order they were encoded.
 */
#include "rwm.h"
#include <pthread.h>
#include <stdlib.h>
#include <sys/sysctl.h>

#include <stdio.h>
#include <string.h>

namespace {

/* the first, second, fourth... time a site says it, with the count after the first (the plug-in's RW_AGAIN) */
void
say_again(unsigned long &times, const char *what, const char *why)
{
	const unsigned long n = __atomic_add_fetch(&times, 1, __ATOMIC_RELAXED);
	if ((n & (n - 1)) == 0) {
		rwm_print("%s: %s\n", what, why);
		if (n > 1) {
			rwm_print("  ... and that is the %lu'th time\n", n);
		}
	}
}

/* the targets of a command that are over a surface, once each */
void
note_drawn(const struct rwm_work *w, struct rwm_texture **drawn, unsigned &ndrawn, unsigned room)
{
	for (unsigned i = 0; i < w->target_count; i++) {
		struct rwm_texture *t = w->targets[i];
		unsigned k;

		if (t == nullptr || !rwm_texture_has_surface(t)) {
			continue;
		}
		for (k = 0; k < ndrawn && drawn[k] != t; k++) {
		}
		if (k == ndrawn && ndrawn < room) {
			drawn[ndrawn++] = t;
		}
	}
}

bool
has_unconsumed_clears(const struct rwm_draw *d)
{
	return d->color_clear_mask != 0 || d->clear_color != nullptr ||
	       d->clear_depth != nullptr || d->clear_stencil != nullptr;
}

bool
same_pass_targets(const struct rwm_draw *a, const struct rwm_draw *b)
{
	if (a->color_count != b->color_count || a->depth != b->depth) {
		return false;
	}
	const unsigned ccount = a->color_count <= 8u ? a->color_count : 8u;
	for (unsigned i = 0; i < ccount; i++) {
		if (a->color[i] != b->color[i]) {
			return false;
		}
	}
	if (a->color_levels != nullptr && b->color_levels != nullptr) {
		for (unsigned i = 0; i < ccount; i++) {
			if (a->color_levels[i] != b->color_levels[i]) {
				return false;
			}
		}
	}
	if (a->color_slices != nullptr && b->color_slices != nullptr) {
		for (unsigned i = 0; i < ccount; i++) {
			if (a->color_slices[i] != b->color_slices[i]) {
				return false;
			}
		}
	}
	if (a->depth != nullptr && (a->has_depth_level_slice != 0 || b->has_depth_level_slice != 0)) {
		const unsigned al = a->has_depth_level_slice != 0 ? a->depth_level : 0u;
		const unsigned bl = b->has_depth_level_slice != 0 ? b->depth_level : 0u;
		const unsigned as = a->has_depth_level_slice != 0 ? a->depth_slice : 0u;
		const unsigned bs = b->has_depth_level_slice != 0 ? b->depth_slice : 0u;
		if (al != bl || as != bs) {
			return false;
		}
	}
	return true;
}

void
forward_unconsumed_clears(const struct rwm_work *from, struct rwm_work *to)
{
	const struct rwm_draw *src = &from->draw;
	struct rwm_draw *dst = &to->draw;

	if (src->clear_color != nullptr && dst->clear_color == nullptr) {
		memcpy(to->clear_color, src->clear_color, sizeof(to->clear_color));
		dst->clear_color = to->clear_color;
	}
	if (src->color_clear_mask != 0) {
		if (dst->color_clear_mask != 0 && dst->color_clear_colors != nullptr &&
		    dst->color_clear_colors != to->color_clear_colors) {
			memcpy(to->color_clear_colors, dst->color_clear_colors, sizeof(to->color_clear_colors));
		}
		for (unsigned i = 0; i < 8u; i++) {
			if ((src->color_clear_mask & (1u << i)) != 0 &&
			    (dst->color_clear_mask & (1u << i)) == 0) {
				const float *c = src->color_clear_colors != nullptr
						     ? src->color_clear_colors[i]
						     : from->color_clear_colors[i];
				memcpy(to->color_clear_colors[i], c, sizeof(to->color_clear_colors[i]));
				dst->color_clear_mask |= (1u << i);
			}
		}
		if (dst->color_clear_mask != 0) {
			dst->color_clear_colors = to->color_clear_colors;
		}
	}
	if (src->clear_depth != nullptr && dst->clear_depth == nullptr) {
		to->clear_depth = *src->clear_depth;
		dst->clear_depth = &to->clear_depth;
	}
	if (src->clear_stencil != nullptr && dst->clear_stencil == nullptr) {
		to->clear_stencil = *src->clear_stencil;
		dst->clear_stencil = &to->clear_stencil;
	}
}

void
copy_in_direct(struct rwm_texture *texture)
{
	static unsigned long times;
	char why[256] = { 0 };
	size_t bytes = 0;
	const uint64_t began = rwm_ns();

	if (rwm_texture_copy_in(texture, &bytes, why, sizeof(why)) != 0) {
		say_again(times, "copy-in: the surface could not be written into its texture", why);
	}
	if (bytes != 0) {
		__atomic_fetch_add(&rwm_perf.copyins, 1, __ATOMIC_RELAXED);
		__atomic_fetch_add(&rwm_perf.copyin_bytes, bytes, __ATOMIC_RELAXED);
		__atomic_fetch_add(&rwm_perf.copyin_ns, rwm_ns() - began, __ATOMIC_RELAXED);
	}
}

void
copy_in_job(void *ctx)
{
	copy_in_direct((struct rwm_texture *)ctx);
}

} // namespace

/* a texture over another process's surface brought up to date, counted in rwm_perf (also -[HakiosMetalTexture
 * hakiosCopyInNow]); serialized onto rwm worker when active so it never races device->pipe */
extern "C" void
rwm_copy_in(struct rwm_texture *texture)
{
	if (texture == nullptr) {
		return;
	}
	if (!rwm_worker_on()) {
		rwm_worker_run_sync(copy_in_job, texture);
		return;
	}
	copy_in_direct(texture);
}

extern "C" void
rwm_works_copy_in(struct rwm_work *const *works, unsigned count)
{
	for (unsigned n = 0; n < count; n++) {
		for (unsigned i = 0; i < works[n]->copy_in_count; i++) {
			rwm_copy_in(works[n]->copy_in[i]);
		}
	}
}

extern "C" int
rwm_run_works(struct rwa_device *device, struct rwm_work *const *works, unsigned count, bool copy, bool finish,
	      uint64_t *seq, uint64_t *waited_ns, char *why, size_t why_size)
{
	struct rwm_texture *drawn[64];
	unsigned ndrawn = 0;
	bool issued_gpu = false;
	int fail_rc = 0;
	char fail_why[512] = { 0 };

	*waited_ns = 0;
	for (unsigned n = 0; n < count && fail_rc == 0; n++) {
		struct rwm_work *w = works[n];

		for (unsigned i = 0; copy && i < w->copy_in_count; i++) {
			rwm_copy_in(w->copy_in[i]);
		}
		switch (w->kind) {
		case RWM_WORK_BLIT:
			if (rwm_run_blit(&w->blit, why, why_size) != 0) {
				static unsigned long times;

				say_again(times, "a copy skipped", why);
			} else {
				issued_gpu = true;
				note_drawn(w, drawn, ndrawn, sizeof(drawn) / sizeof(drawn[0]));
			}
			why[0] = '\0';
			break;
		case RWM_WORK_DRAW: {
			int failed;

			__atomic_fetch_add(&rwm_perf.draws, 1, __ATOMIC_RELAXED);
			failed = rwm_run_draw(&w->draw, why, why_size);
			if (failed != 0) {
				if (w->draw.is_path) {
					rwm_path_note_run_fail();
				}
				const bool unbound_uber_buf =
				    strstr(why, "reads buffer") != nullptr && strstr(why, "were bound") != nullptr;

				if (unbound_uber_buf || !rwm_boot_arg("rwm_strict_draw=1")) {
					static unsigned long times;

					if (has_unconsumed_clears(&w->draw) && n + 1 < count &&
					    works[n + 1]->kind == RWM_WORK_DRAW &&
					    same_pass_targets(&w->draw, &works[n + 1]->draw)) {
						forward_unconsumed_clears(w, works[n + 1]);
					}
					say_again(times, "a draw skipped, the frame kept", why);
					{
						static pthread_mutex_t skip_lock = PTHREAD_MUTEX_INITIALIZER;
						static char skip_seen[8][96];
						static unsigned skip_count = 0;
						unsigned slot = 8;
						pthread_mutex_lock(&skip_lock);
						if (skip_count < 8) {
							bool dup = false;
							for (unsigned si = 0; si < skip_count; si++) {
								if (strncmp(skip_seen[si], why, 95) == 0) {
									dup = true;
									break;
								}
							}
							if (!dup) {
								slot = skip_count++;
								snprintf(skip_seen[slot], sizeof(skip_seen[slot]), "%.95s", why);
							}
						}
						pthread_mutex_unlock(&skip_lock);
						if (slot < 8) {
							char sline[200];
							snprintf(sline, sizeof(sline), "!rwm draw_skip[%u] %s: %.130s",
							         slot, getprogname() ? getprogname() : "?", why);
							sysctlbyname("kern.hakios.say", NULL, NULL, sline, strlen(sline));
						}
					}
					why[0] = '\0';
					break;
				}
				snprintf(fail_why, sizeof(fail_why), "%s", why);
				fail_rc = RWM_RUN_DRAW_FAILED;
				break;
			}
			issued_gpu = true;
			note_drawn(w, drawn, ndrawn, sizeof(drawn) / sizeof(drawn[0]));
			break;
		}
		case RWM_WORK_DISPATCH:
			if (rwm_run_dispatch(&w->dispatch, why, why_size) != 0) {
				static unsigned long times;

				say_again(times, "a dispatch skipped, the frame kept", why);
				why[0] = '\0';
				break;
			}
			issued_gpu = true;
			break;
		}
	}

	/*
	 * Sent off and NOT waited for when the kernel queues the Mali's jobs: the window server goes on to its next frame
	 * while the GPU draws this one; the display waits for the surface's last job before it shows it, the completed
	 * handlers and -waitUntilCompleted for the buffer's. A surface drawn by the copy-back road still needs the frame
	 * now, and waits. Also always flush if any GPU work was already issued before a draw error, so unflushed Panfrost
	 * batches can never leak into a later command buffer.
	 */
	if (fail_rc == 0 || issued_gpu) {
		char submit_why[256] = { 0 };
		const uint64_t began = rwm_ns();

		if (rwm_submit(device, ndrawn != 0 || finish, seq, submit_why, sizeof(submit_why)) != 0) {
			rwm_print("THE GPU DID NOT FINISH the command buffer: %s\n", submit_why);
		}
		*waited_ns = rwm_ns() - began;
		for (unsigned k = 0; k < ndrawn; k++) {
			static unsigned long times;
			char reason[256] = { 0 };

			if (rwm_texture_sync_surface(drawn[k], reason, sizeof(reason)) != 0) {
				say_again(times, "copy-back", reason);
			}
		}
	}
	if (fail_rc != 0) {
		snprintf(why, why_size, "%s", fail_why);
		return fail_rc;
	}
	return 0;
}
