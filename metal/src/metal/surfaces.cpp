/*
 * A command buffer's surfaces, by their numbers. The ones it READS (either in place or via copy-in from a client
 * IOSurface) are counted in use from -commit until the GPU has finished reading them, as Apple's GPU drivers count
 * them: CoreAnimation's backing stores draw the next picture into a surface that is not in use, and into another one
 * while it is. The ones it DRAWS into in place are refcounted across all in-flight command buffers (pending_cbs) so
 * overlapping async command buffers under rwm_async=1 keep kernel s->drawn at ~0ull until the last pending command
 * buffer targeting that surface flushes its real Panthor sequence number.
 */
#include "rwm.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

namespace {

struct pending_surface {
	uint32_t surface_id;
	unsigned pending_cbs;
	uint64_t last_seq;
};

constexpr unsigned kInlinePendingCap = 256u;
pthread_mutex_t pending_lock = PTHREAD_MUTEX_INITIALIZER;
pending_surface inline_pending[kInlinePendingCap];
pending_surface *heap_pending = nullptr;
unsigned pending_count = 0;
unsigned pending_cap = kInlinePendingCap;

pending_surface *
pending_entries()
{
	return heap_pending != nullptr ? heap_pending : inline_pending;
}

bool
pending_grow()
{
	const unsigned next_cap = pending_cap * 2u;
	pending_surface *grown = (pending_surface *)malloc(next_cap * sizeof(*grown));

	if (grown == nullptr) {
		return false;
	}
	if (pending_count > 0) {
		memcpy(grown, pending_entries(), pending_count * sizeof(*grown));
	}
	if (heap_pending != nullptr) {
		free(heap_pending);
	}
	heap_pending = grown;
	pending_cap = next_cap;
	return true;
}

} // namespace

extern "C" void
rwm_sampled_add(struct rwm_sampled *s, uint32_t surface)
{
	static bool said;
	IOSurfaceRef found;

	if (s == nullptr || surface == 0) {
		return;
	}
	for (unsigned k = 0; k < s->count; k++) {
		if (IOSurfaceGetID(s->at[k]) == surface) {
			return;
		}
	}
	if (s->count == sizeof(s->at) / sizeof(s->at[0])) {
		if (!__atomic_exchange_n(&said, true, __ATOMIC_RELAXED)) {
			rwm_print("NOT DONE: a command buffer sampling more than 32 surfaces; the rest are not counted in use\n");
		}
		return;
	}
	if ((found = IOSurfaceLookup(surface)) == nullptr) {
		return;
	}
	IOSurfaceIncrementUseCount(found);
	s->at[s->count++] = found;
}

/* once the GPU has done with them, or the buffer goes without being run */
extern "C" void
rwm_sampled_release(struct rwm_sampled *s)
{
	if (s == nullptr) {
		return;
	}
	const unsigned count = s->count;

	s->count = 0;
	for (unsigned k = 0; k < count; k++) {
		IOSurfaceDecrementUseCount(s->at[k]);
		CFRelease(s->at[k]);
	}
}

extern "C" void
rwm_drawn_add(struct rwm_drawn *d, uint32_t surface)
{
	static bool said;
	const struct rwm_air *air = rwm_air();
	unsigned k;

	if (d == nullptr || surface == 0) {
		return;
	}
	for (k = 0; k < d->count && d->at[k] != surface; k++) {
	}
	if (k < d->count) {
		return;
	}
	if (d->count == sizeof(d->at) / sizeof(d->at[0])) {
		if (!__atomic_exchange_n(&said, true, __ATOMIC_RELAXED)) {
			rwm_print("NOT DONE: a command buffer drawing into more than 8 surfaces; the display does not wait for "
				  "the 9th\n");
		}
		return;
	}
	d->at[d->count++] = surface;

	pthread_mutex_lock(&pending_lock);
	pending_surface *entries = pending_entries();
	int found = -1;
	for (unsigned i = 0; i < pending_count; i++) {
		if (entries[i].surface_id == surface) {
			found = (int)i;
			break;
		}
	}
	if (found >= 0) {
		entries[found].pending_cbs++;
	} else if (pending_count < pending_cap || pending_grow()) {
		entries = pending_entries();
		entries[pending_count++] = pending_surface{ surface, 1u, 0ull };
		if (air->surface_seq != nullptr) {
			air->surface_seq(surface, ~0ull);
		}
	}
	pthread_mutex_unlock(&pending_lock);

	static int verbose_inuse = -1;
	int vu = __atomic_load_n(&verbose_inuse, __ATOMIC_RELAXED);
	if (vu < 0) {
		vu = rwm_boot_arg("rwm_verbose=1") ? 1 : 0;
		__atomic_store_n(&verbose_inuse, vu, __ATOMIC_RELAXED);
	}
	if (!vu) {
		return;
	}
	IOSurfaceRef held = IOSurfaceLookup(surface);

	if (held != nullptr) {
		if (IOSurfaceIsInUse(held)) {
			static unsigned over;
			char line[160];
			const unsigned n = __atomic_add_fetch(&over, 1, __ATOMIC_RELAXED);

			if (n <= 4 || (n & 255) == 0) {
				snprintf(line, sizeof(line), "!rwm %s: surface %u drawn into while the display holds it (%u so far)",
					 getprogname(), surface, n);
				sysctlbyname("kern.hakios.say", NULL, NULL, line, strlen(line));
			}
		}
		CFRelease(held);
	}
}

extern "C" void
rwm_drawn_done(struct rwm_drawn *d, uint64_t seq)
{
	if (d == nullptr) {
		return;
	}
	const unsigned count = d->count;
	if (count == 0) {
		return;
	}
	constexpr unsigned kMaxPerCb = (unsigned)(sizeof(d->at) / sizeof(d->at[0]));
	const unsigned n = count <= kMaxPerCb ? count : kMaxPerCb;
	uint32_t local[kMaxPerCb];

	memcpy(local, d->at, n * sizeof(uint32_t));
	d->count = 0;

	const struct rwm_air *air = rwm_air();

	pthread_mutex_lock(&pending_lock);
	pending_surface *entries = pending_entries();
	for (unsigned k = 0; k < n; k++) {
		const uint32_t sid = local[k];
		int found = -1;

		for (unsigned i = 0; i < pending_count; i++) {
			if (entries[i].surface_id == sid) {
				found = (int)i;
				break;
			}
		}
		if (found < 0) {
			if (air->surface_seq != nullptr) {
				air->surface_seq(sid, seq);
			}
			continue;
		}
		pending_surface &e = entries[found];
		if (seq != 0 && seq != ~0ull && seq > e.last_seq) {
			e.last_seq = seq;
		}
		if (e.pending_cbs > 0) {
			e.pending_cbs--;
		}
		if (e.pending_cbs == 0) {
			const uint64_t final_seq = e.last_seq;
			entries[found] = entries[--pending_count];
			if (pending_count == 0 && heap_pending != nullptr) {
				free(heap_pending);
				heap_pending = nullptr;
				pending_cap = kInlinePendingCap;
				entries = inline_pending;
			}
			if (air->surface_seq != nullptr) {
				air->surface_seq(sid, final_seq);
			}
		}
	}
	pthread_mutex_unlock(&pending_lock);
}

/* at -commit: the surfaces a buffer's works read counted in use, and those they draw into pending */
extern "C" void
rwm_works_sampled(struct rwm_work *const *works, unsigned count, struct rwm_sampled *s)
{
	for (unsigned n = 0; n < count; n++) {
		for (unsigned k = 0; k < works[n]->sampled_count; k++) {
			rwm_sampled_add(s, works[n]->sampled[k]);
		}
	}
}

extern "C" void
rwm_works_drawn(struct rwm_work *const *works, unsigned count, struct rwm_drawn *d)
{
	for (unsigned n = 0; n < count; n++) {
		for (unsigned k = 0; k < works[n]->target_surface_count; k++) {
			if (works[n]->target_surface[k] != 0) {
				rwm_drawn_add(d, works[n]->target_surface[k]);
			}
		}
	}
}
