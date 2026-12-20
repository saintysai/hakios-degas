/*
 * A command buffer's life, as far as it is not Metal's objects: made, committed -- run here, or handed to the driver's
 * worker --, run, scheduled, completed, and the waits for each. Metal's own rule is kept: the recorded commands run
 * at -commit and not when they were encoded, in the order they were encoded.
 */
#include "rwm.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>

namespace {

bool
finish_wanted()
{
	return rwm_boot_arg("rwm_finish=1");
}

bool
inuse_wanted()
{
	return !rwm_boot_arg("rwm_inuse=0");
}

pthread_mutex_t first_drawn_lock = PTHREAD_MUTEX_INITIALIZER;

/* (the black snapshots: the first command buffer that draws into each surface, what it does) */
void
say_first_drawn(struct rwm_work *const *works, unsigned count, const char *(*label_of)(void *))
{
	static uint32_t seen_ids[64];
	static unsigned seen_n;
	uint32_t sid0 = 0;
	unsigned draws = 0, clears = 0;
	const char *label = "";
	float cc[4] = { 0, 0, 0, 0 };

	for (unsigned n = 0; n < count; n++) {
		const struct rwm_work *w = works[n];
		const uint32_t sid = w->kind == RWM_WORK_DRAW && w->target_surface_count != 0 ? w->target_surface[0] : 0;

		if (sid == 0 || (sid0 != 0 && sid != sid0)) {
			continue;
		}
		sid0 = sid;
		draws++;
		if (w->draw.clear_color != nullptr) {
			clears++;
			memcpy(cc, w->clear_color, sizeof(cc));
		}
		if (*label == 0) {
			const char *l = label_of != nullptr ? label_of(w->pipeline) : nullptr;

			label = l != nullptr ? l : "?";
		}
	}
	if (sid0 == 0) {
		return;
	}
	bool announce = false;
	pthread_mutex_lock(&first_drawn_lock);
	unsigned k = 0;
	for (; k < seen_n && seen_ids[k] != sid0; k++) {
	}
	if (k == seen_n && seen_n < 64) {
		seen_ids[seen_n++] = sid0;
		announce = true;
	}
	pthread_mutex_unlock(&first_drawn_lock);

	if (announce) {
		char line[200];

		snprintf(line, sizeof(line), "!rwm surface %u first drawn: %u draws (%u clearing, to %.2f %.2f %.2f %.2f), first %s",
			 sid0, draws, clears, cc[0], cc[1], cc[2], cc[3], label);
		sysctlbyname("kern.hakios.say", NULL, NULL, line, strlen(line));
	}
}

} // namespace

extern "C" bool
rwm_async_wanted(void)
{
	const struct rwm_air *air = rwm_air();
	if (air->flush_seq == nullptr || air->surface_seq == nullptr) {
		return false;
	}
	if (rwm_boot_arg("rwm_async=0")) {
		return false;
	}
	if (rwm_boot_arg("rwm_async=1")) {
		return true;
	}
	const char *prog = getprogname();
	return prog != nullptr && strcmp(prog, "backboardd") == 0;
}

extern "C" bool
rwm_copyin_late(void)
{
	return rwm_async_wanted() || rwm_boot_arg("rwm_copyin_late=1");
}

extern "C" void
rwm_command_begin(struct rwm_command *c)
{
	memset(c, 0, sizeof(*c));
	c->born = rwm_ns();
	c->born_cpu = rwm_thread_cpu_ns();
	__atomic_store_n(&c->status, RWM_CB_ENQUEUED, __ATOMIC_RELEASE);    /* nothing is pending yet */
}

extern "C" bool
rwm_command_commit(struct rwm_command *c, struct rwm_work *const *works, unsigned count,
		   const char *(*label)(void *pipeline))
{
	static __thread bool bound;

	if (!rwm_worker_on()) {
		__atomic_fetch_add(&rwm_perf.made_cbs, 1, __ATOMIC_RELAXED);
		__atomic_fetch_add(&rwm_perf.made_ns, rwm_ns() - c->born, __ATOMIC_RELAXED);
		__atomic_fetch_add(&rwm_perf.made_cpu, rwm_thread_cpu_ns() - c->born_cpu, __ATOMIC_RELAXED);
	}
	if (!bound) {
		bound = true;
		if (!rwm_worker_on()) {
			rwm_bind_big(7);
		}
	}
	if (inuse_wanted()) {
		rwm_works_sampled(works, count, &c->sampled);
	}
	/* Mark every in-place drawn IOSurface pending unconditionally (both sync and async worker paths)
	 * via surfaces.cpp per-surface pending_cbs refcounting. */
	c->drawn.count = 0;
	say_first_drawn(works, count, label);
	rwm_works_drawn(works, count, &c->drawn);
	if (!rwm_async_wanted()) {
		return false;
	}
	/* Never call rwm_works_copy_in on the caller thread when queuing to rwm worker: copy-in textures have
	 * their source IOSurface useCount held by rwm_works_sampled above and are copied on rwm worker inside
	 * rwm_run_works so two threads never touch device->pipe concurrently. */
	__atomic_store_n(&c->queued, true, __ATOMIC_RELEASE);
	__atomic_store_n(&c->status, RWM_CB_COMMITTED, __ATOMIC_RELEASE);
	return true;
}

extern "C" int
rwm_command_run(struct rwm_command *c, struct rwa_device *device, struct rwm_work *const *works, unsigned count,
		char *why, size_t why_size)
{
	const uint64_t began = rwm_ns();
	uint64_t waited = 0;
	int ran;

	__atomic_fetch_add(&rwm_perf.recording, began - c->born, __ATOMIC_RELAXED);
	const uint64_t prev_end = __atomic_load_n(&rwm_perf.last_end, __ATOMIC_RELAXED);
	if (prev_end != 0 && began > prev_end) {
		__atomic_fetch_add(&rwm_perf.between, began - prev_end, __ATOMIC_RELAXED);
	}
	__atomic_store_n(&c->status, RWM_CB_COMMITTED, __ATOMIC_RELEASE);
	ran = rwm_run_works(device, works, count, true, finish_wanted(), &c->seq,
			    &waited, why, why_size);
	/* Release this CB's pending_cbs reference on every drawn IOSurface (stamping last_seq once pending_cbs == 0). */
	rwm_drawn_done(&c->drawn, c->seq);
	/* submitted; the fence is what makes it completed */
	__atomic_store_n(&c->status, ran == 0 ? RWM_CB_SCHEDULED : RWM_CB_ERROR, __ATOMIC_RELEASE);

	const uint64_t now = rwm_ns(), took = now - began;

	__atomic_store_n(&rwm_perf.last_end, now, __ATOMIC_RELAXED);
	__atomic_fetch_add(&rwm_perf.cbs, 1, __ATOMIC_RELAXED);
	__atomic_fetch_add(&rwm_perf.wait, waited, __ATOMIC_RELAXED);
	__atomic_fetch_add(&rwm_perf.encode, took - waited, __ATOMIC_RELAXED);
	uint64_t cur_worst = __atomic_load_n(&rwm_perf.worst, __ATOMIC_RELAXED);
	while (took > cur_worst &&
	       !__atomic_compare_exchange_n(&rwm_perf.worst, &cur_worst, took, true, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
	}
	rwm_perf_report(now);
	return ran;
}

extern "C" void
rwm_command_processed(struct rwm_command *c)
{
	rwm_drawn_done(&c->drawn, c->seq);
	rwm_worker_mark(&c->processed);
}

extern "C" void
rwm_command_wait_processed(struct rwm_command *c)
{
	if (!__atomic_load_n(&c->queued, __ATOMIC_ACQUIRE) || rwm_worker_on()) {
		return;
	}
	rwm_worker_wait(&c->processed);
}

/*
 * Always ensure rwm worker has finished encoding CPU works and flushed Panthor seq before -waitUntilScheduled returns.
 */
extern "C" void
rwm_command_wait_scheduled(struct rwm_command *c)
{
	rwm_command_wait_processed(c);
}

/* The fence is the whole point: a dispatch that the GPU does not finish must not read as a result. */
extern "C" int
rwm_command_wait_completed(struct rwm_command *c, struct rwa_device *device, char *why, size_t why_size)
{
	const struct rwm_air *air = rwm_air();

	if (__atomic_load_n(&c->queued, __ATOMIC_ACQUIRE) &&
	    !__atomic_load_n(&c->processed, __ATOMIC_ACQUIRE) && !rwm_worker_on()) {
		rwm_command_wait_processed(c);
	}
	const unsigned st = __atomic_load_n(&c->status, __ATOMIC_ACQUIRE);

	if (st == RWM_CB_COMPLETED) {
		return 0;
	}
	if (c->seq != 0) {
		const uint64_t from = rwm_ns();

		/* its own last job, and nothing after it (including partial GPU work flushed before RWM_CB_ERROR) */
		if (air->wait_seq != nullptr && air->wait_seq(c->seq, 5000000000ll) != 0) {
			rwm_print("THE GPU DID NOT FINISH job %llu\n", (unsigned long long)c->seq);
		}
		__atomic_fetch_add(&rwm_perf.completed_waits, 1, __ATOMIC_RELAXED);
		__atomic_fetch_add(&rwm_perf.completed_ns, rwm_ns() - from, __ATOMIC_RELAXED);
		if (st != RWM_CB_ERROR) {
			__atomic_store_n(&c->status, RWM_CB_COMPLETED, __ATOMIC_RELEASE);
		}
		return 0;
	}
	if (st == RWM_CB_ERROR) {
		return 0;
	}
	if (air->finish != nullptr && air->finish(device, why, why_size) != 0) {
		rwm_print("THE GPU DID NOT FINISH: %s\n", why);
		__atomic_store_n(&c->status, RWM_CB_ERROR, __ATOMIC_RELEASE);
		return -1;
	}
	__atomic_store_n(&c->status, RWM_CB_COMPLETED, __ATOMIC_RELEASE);
	return 0;
}

namespace {

struct rwm_cb_handler_item *
cb_handler_list(struct rwm_cb_handler_item *inline_buf, struct rwm_cb_handler_item *heap_buf)
{
	return heap_buf != nullptr ? heap_buf : inline_buf;
}

bool
cb_handler_push(struct rwm_cb_handler_item *inline_buf, struct rwm_cb_handler_item **heap_buf,
		unsigned *count, unsigned *cap, rwm_cb_handler_fn fn, void *ctx)
{
	if (*count == *cap) {
		const unsigned next_cap = *cap == 0 ? 4u : (*cap * 2u);
		if (next_cap > 4u) {
			struct rwm_cb_handler_item *grown = (struct rwm_cb_handler_item *)malloc(next_cap * sizeof(*grown));
			if (grown == nullptr) {
				return false;
			}
			struct rwm_cb_handler_item *cur = cb_handler_list(inline_buf, *heap_buf);
			if (*count > 0) {
				memcpy(grown, cur, (*count) * sizeof(*grown));
			}
			if (*heap_buf != nullptr) {
				free(*heap_buf);
			}
			*heap_buf = grown;
		}
		*cap = next_cap;
	}
	cb_handler_list(inline_buf, *heap_buf)[(*count)++] = rwm_cb_handler_item{ fn, ctx };
	return true;
}

} // namespace

extern "C" void
rwm_cb_handlers_init(struct rwm_cb_handlers *h)
{
	memset(h, 0, sizeof(*h));
	pthread_mutex_init(&h->lock, nullptr);
	h->scheduled_cap = 4u;
	h->completed_cap = 4u;
	h->delivered = false;
	h->initialized = true;
}

extern "C" void
rwm_cb_handlers_destroy(struct rwm_cb_handlers *h)
{
	if (h == nullptr || !h->initialized) {
		return;
	}
	pthread_mutex_lock(&h->lock);
	if (h->heap_scheduled != nullptr) {
		free(h->heap_scheduled);
		h->heap_scheduled = nullptr;
	}
	if (h->heap_completed != nullptr) {
		free(h->heap_completed);
		h->heap_completed = nullptr;
	}
	h->scheduled_count = 0;
	h->completed_count = 0;
	h->initialized = false;
	pthread_mutex_unlock(&h->lock);
	pthread_mutex_destroy(&h->lock);
}

extern "C" bool
rwm_cb_handlers_add_scheduled(struct rwm_cb_handlers *h, rwm_cb_handler_fn fn, void *ctx)
{
	if (h == nullptr || !h->initialized || fn == nullptr) {
		return false;
	}
	pthread_mutex_lock(&h->lock);
	if (!h->delivered &&
	    cb_handler_push(h->inline_scheduled, &h->heap_scheduled, &h->scheduled_count, &h->scheduled_cap, fn, ctx)) {
		pthread_mutex_unlock(&h->lock);
		return true;
	}
	pthread_mutex_unlock(&h->lock);
	return false;
}

extern "C" bool
rwm_cb_handlers_add_completed(struct rwm_cb_handlers *h, rwm_cb_handler_fn fn, void *ctx)
{
	if (h == nullptr || !h->initialized || fn == nullptr) {
		return false;
	}
	pthread_mutex_lock(&h->lock);
	if (!h->delivered &&
	    cb_handler_push(h->inline_completed, &h->heap_completed, &h->completed_count, &h->completed_cap, fn, ctx)) {
		pthread_mutex_unlock(&h->lock);
		return true;
	}
	pthread_mutex_unlock(&h->lock);
	return false;
}

extern "C" void
rwm_cb_handlers_drain(struct rwm_cb_handlers *h,
		      struct rwm_cb_handler_item sched_inline_out[4],
		      struct rwm_cb_handler_item **sched_heap_out,
		      unsigned *sched_count_out,
		      struct rwm_cb_handler_item comp_inline_out[4],
		      struct rwm_cb_handler_item **comp_heap_out,
		      unsigned *comp_count_out)
{
	*sched_heap_out = nullptr;
	*sched_count_out = 0;
	*comp_heap_out = nullptr;
	*comp_count_out = 0;
	if (h == nullptr || !h->initialized) {
		return;
	}
	pthread_mutex_lock(&h->lock);
	*sched_count_out = h->scheduled_count;
	if (h->heap_scheduled != nullptr) {
		*sched_heap_out = h->heap_scheduled;
		h->heap_scheduled = nullptr;
	} else if (h->scheduled_count > 0) {
		memcpy(sched_inline_out, h->inline_scheduled, h->scheduled_count * sizeof(sched_inline_out[0]));
	}
	h->scheduled_count = 0;
	h->scheduled_cap = 4u;

	*comp_count_out = h->completed_count;
	if (h->heap_completed != nullptr) {
		*comp_heap_out = h->heap_completed;
		h->heap_completed = nullptr;
	} else if (h->completed_count > 0) {
		memcpy(comp_inline_out, h->inline_completed, h->completed_count * sizeof(comp_inline_out[0]));
	}
	h->completed_count = 0;
	h->completed_cap = 4u;
	h->delivered = true;
	pthread_mutex_unlock(&h->lock);
}

namespace {

struct rwm_slab_entry *
cb_slab_entries(struct rwm_cb_slabs *s)
{
	return s->heap_entries != nullptr ? s->heap_entries : s->inline_entries;
}

bool
cb_slab_push(struct rwm_cb_slabs *s, const struct rwm_slab_entry &entry)
{
	if (s->count == s->capacity) {
		const unsigned next_cap = s->capacity == 0 ? 4u : s->capacity * 2u;

		if (next_cap > 4u) {
			struct rwm_slab_entry *grown = (struct rwm_slab_entry *)malloc(next_cap * sizeof(*grown));
			if (grown == nullptr) {
				return false;
			}
			struct rwm_slab_entry *old = cb_slab_entries(s);
			if (s->count > 0) {
				memcpy(grown, old, s->count * sizeof(*grown));
			}
			if (s->heap_entries != nullptr) {
				free(s->heap_entries);
			}
			s->heap_entries = grown;
		}
		s->capacity = next_cap;
	}
	cb_slab_entries(s)[s->count++] = entry;
	return true;
}

bool
pool_acquire_slab(struct rwm_slab_pool *pool, struct rwm_slab_entry *out)
{
	if (pool == nullptr || !pool->initialized) {
		return false;
	}
	pthread_mutex_lock(&pool->lock);
	if (pool->idle_count > 0) {
		*out = pool->idle[--pool->idle_count];
		pthread_mutex_unlock(&pool->lock);
		return true;
	}
	rwm_slab_alloc_fn alloc_fn = pool->alloc_fn;
	void *ctx = pool->ctx;
	pthread_mutex_unlock(&pool->lock);

	if (alloc_fn == nullptr) {
		return false;
	}
	memset(out, 0, sizeof(*out));
	return alloc_fn(ctx, RWM_SLAB_SIZE, out) && out->object != nullptr && out->contents != nullptr &&
	       out->capacity >= RWM_SLAB_MAX_ALLOC;
}

void
pool_return_slabs(struct rwm_slab_pool *pool, const struct rwm_slab_entry *entries, unsigned count, bool allow_pool)
{
	if (count == 0) {
		return;
	}
	if (pool == nullptr || !pool->initialized) {
		return;
	}
	struct rwm_slab_entry excess[64];
	unsigned excess_count = 0;
	rwm_slab_free_fn free_fn = pool->free_fn;
	void *ctx = pool->ctx;

	if (allow_pool) {
		pthread_mutex_lock(&pool->lock);
		for (unsigned i = 0; i < count; i++) {
			if (pool->idle_count < RWM_SLAB_POOL_MAX) {
				pool->idle[pool->idle_count++] = entries[i];
			} else if (excess_count < sizeof(excess) / sizeof(excess[0])) {
				excess[excess_count++] = entries[i];
			} else if (free_fn != nullptr) {
				/* rare overflow > 64 excess slabs in one CB */
				pthread_mutex_unlock(&pool->lock);
				free_fn(ctx, &entries[i]);
				pthread_mutex_lock(&pool->lock);
			}
		}
		pthread_mutex_unlock(&pool->lock);
		if (free_fn != nullptr) {
			for (unsigned i = 0; i < excess_count; i++) {
				free_fn(ctx, &excess[i]);
			}
		}
	} else if (free_fn != nullptr) {
		for (unsigned i = 0; i < count; i++) {
			free_fn(ctx, &entries[i]);
		}
	}
}

} // namespace

extern "C" void
rwm_slab_pool_init(struct rwm_slab_pool *pool, rwm_slab_alloc_fn alloc_fn, rwm_slab_free_fn free_fn, void *ctx)
{
	memset(pool, 0, sizeof(*pool));
	pthread_mutex_init(&pool->lock, nullptr);
	pool->alloc_fn = alloc_fn;
	pool->free_fn = free_fn;
	pool->ctx = ctx;
	pool->initialized = true;
}

extern "C" void
rwm_slab_pool_destroy(struct rwm_slab_pool *pool)
{
	if (pool == nullptr || !pool->initialized) {
		return;
	}
	struct rwm_slab_entry local[RWM_SLAB_POOL_MAX];
	unsigned n = 0;

	pthread_mutex_lock(&pool->lock);
	n = pool->idle_count;
	if (n > 0) {
		memcpy(local, pool->idle, n * sizeof(local[0]));
	}
	pool->idle_count = 0;
	rwm_slab_free_fn free_fn = pool->free_fn;
	void *ctx = pool->ctx;
	pool->initialized = false;
	pthread_mutex_unlock(&pool->lock);

	if (free_fn != nullptr) {
		for (unsigned i = 0; i < n; i++) {
			free_fn(ctx, &local[i]);
		}
	}
	pthread_mutex_destroy(&pool->lock);
}

extern "C" unsigned
rwm_slab_pool_idle_count(struct rwm_slab_pool *pool)
{
	if (pool == nullptr || !pool->initialized) {
		return 0;
	}
	pthread_mutex_lock(&pool->lock);
	const unsigned n = pool->idle_count;
	pthread_mutex_unlock(&pool->lock);
	return n;
}

extern "C" void
rwm_cb_slabs_init(struct rwm_cb_slabs *slabs)
{
	memset(slabs, 0, sizeof(*slabs));
	pthread_mutex_init(&slabs->lock, nullptr);
	slabs->capacity = 4u;
	slabs->initialized = true;
}

extern "C" bool
rwm_cb_slabs_alloc(struct rwm_cb_slabs *slabs, struct rwm_slab_pool *pool, const void *bytes, size_t length,
		   void **out_object, struct rwa_buffer **out_mesa, size_t *out_offset)
{
	if (slabs == nullptr || !slabs->initialized || pool == nullptr || !pool->initialized ||
	    bytes == nullptr || length > RWM_SLAB_MAX_ALLOC) {
		return false;
	}
	const size_t need = length > 0 ? length : 1u;
	const size_t aligned = (need + RWM_SLAB_ALIGN - 1u) & ~(size_t)(RWM_SLAB_ALIGN - 1u);

	pthread_mutex_lock(&slabs->lock);
	struct rwm_slab_entry *entries = cb_slab_entries(slabs);
	if (slabs->count == 0 || slabs->current_offset + aligned > entries[slabs->count - 1].capacity) {
		struct rwm_slab_entry fresh = {};

		if (!pool_acquire_slab(pool, &fresh)) {
			pthread_mutex_unlock(&slabs->lock);
			return false;
		}
		if (!cb_slab_push(slabs, fresh)) {
			pthread_mutex_unlock(&slabs->lock);
			pool_return_slabs(pool, &fresh, 1, true);
			return false;
		}
		entries = cb_slab_entries(slabs);
		slabs->current_offset = 0;
	}

	struct rwm_slab_entry &cur = entries[slabs->count - 1];
	const size_t off = slabs->current_offset;

	slabs->current_offset += aligned;
	if (length > 0) {
		memcpy(cur.contents + off, bytes, length);
	} else {
		cur.contents[off] = 0;
	}
	if (out_object != nullptr) {
		*out_object = cur.object;
	}
	if (out_mesa != nullptr) {
		*out_mesa = cur.mesa_buffer;
	}
	if (out_offset != nullptr) {
		*out_offset = off;
	}
	pthread_mutex_unlock(&slabs->lock);
	return true;
}

extern "C" bool
rwm_cb_slabs_try_recycle(struct rwm_cb_slabs *slabs, struct rwm_slab_pool *pool, const struct rwm_command *command)
{
	if (slabs == nullptr || !slabs->initialized) {
		return true;
	}
	if (__atomic_load_n(&slabs->count, __ATOMIC_ACQUIRE) == 0u) {
		return true;
	}
	if (command != nullptr) {
		const bool queued = __atomic_load_n(&command->queued, __ATOMIC_ACQUIRE);
		if (queued && !__atomic_load_n(&command->processed, __ATOMIC_ACQUIRE)) {
			return false;
		}
		const unsigned st = __atomic_load_n(&command->status, __ATOMIC_ACQUIRE);
		const bool never_committed = (st == RWM_CB_NOT_ENQUEUED || st == RWM_CB_ENQUEUED) && !queued;
		const bool gpu_completed = (st == RWM_CB_COMPLETED);
		const bool sync_finished = (st == RWM_CB_SCHEDULED && command->seq == 0);

		if (!never_committed && !gpu_completed && !sync_finished) {
			return false;
		}
	}

	pthread_mutex_lock(&slabs->lock);
	const unsigned n = slabs->count;
	if (n == 0) {
		pthread_mutex_unlock(&slabs->lock);
		return true;
	}
	struct rwm_slab_entry inline_copy[4];
	struct rwm_slab_entry *to_return = n <= 4 ? inline_copy
						  : (struct rwm_slab_entry *)malloc(n * sizeof(*to_return));
	if (to_return == nullptr) {
		pthread_mutex_unlock(&slabs->lock);
		return false;
	}
	memcpy(to_return, cb_slab_entries(slabs), n * sizeof(*to_return));
	slabs->count = 0;
	slabs->current_offset = 0;
	pthread_mutex_unlock(&slabs->lock);

	pool_return_slabs(pool, to_return, n, true);
	if (to_return != inline_copy) {
		free(to_return);
	}
	return true;
}

extern "C" void
rwm_cb_slabs_destroy(struct rwm_cb_slabs *slabs, struct rwm_slab_pool *pool, struct rwm_command *command,
		     struct rwa_device *device)
{
	if (slabs == nullptr || !slabs->initialized) {
		return;
	}
	bool can_pool = rwm_cb_slabs_try_recycle(slabs, pool, command);

	if (!can_pool && command != nullptr) {
		char why[128] = {};
		const bool queued = __atomic_load_n(&command->queued, __ATOMIC_ACQUIRE);

		if (queued && !__atomic_load_n(&command->processed, __ATOMIC_ACQUIRE)) {
			rwm_command_wait_processed(command);
		}
		const unsigned st = __atomic_load_n(&command->status, __ATOMIC_ACQUIRE);
		if (st == RWM_CB_COMPLETED || (st <= RWM_CB_ENQUEUED && !queued) ||
		    (st == RWM_CB_SCHEDULED && command->seq == 0)) {
			can_pool = true;
		} else if (command->seq != 0) {
			const struct rwm_air *air = rwm_air();
			can_pool = (air->wait_seq != nullptr && air->wait_seq(command->seq, 5000000000ll) == 0);
		} else {
			can_pool = (rwm_command_wait_completed(command, device, why, sizeof(why)) == 0);
		}
	}

	pthread_mutex_lock(&slabs->lock);
	const unsigned n = slabs->count;
	struct rwm_slab_entry *entries = cb_slab_entries(slabs);
	if (n > 0) {
		pool_return_slabs(pool, entries, n, can_pool);
	}
	slabs->count = 0;
	slabs->current_offset = 0;
	if (slabs->heap_entries != nullptr) {
		free(slabs->heap_entries);
		slabs->heap_entries = nullptr;
	}
	slabs->initialized = false;
	pthread_mutex_unlock(&slabs->lock);
	pthread_mutex_destroy(&slabs->lock);
}
