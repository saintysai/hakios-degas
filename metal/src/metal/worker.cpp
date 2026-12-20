/*
 * The driver's own thread, as a GPU driver has one (boot-arg rwm_async=1). -commit hands the buffer over and returns,
 * and the window server builds its next frame while this one's draws are made. A stack of 16 MB, for the library's
 * recursion; the window server's own rendering class, so that the scheduler puts it on a big core. What the thread
 * runs is the plug-in's (a command buffer, inside its autorelease pool) or a synchronous pipe job (rwm_worker_run_sync).
 */
#include "rwm.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/qos.h>
#include <sys/sysctl.h>
#include <unistd.h>

namespace {

pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
pthread_cond_t more = PTHREAD_COND_INITIALIZER, done = PTHREAD_COND_INITIALIZER;

struct job {
	rwm_job_fn run;
	void *context;
};

struct sync_req {
	rwm_job_fn run;
	void *context;
	bool done;
};

constexpr unsigned ring_room = 64;
job ring[ring_room];
unsigned head, queued;
pthread_t thread;
bool started;
bool busy;                              /* a job taken off the queue and not yet done */

void
say(const char *line)
{
	sysctlbyname("kern.hakios.say", NULL, NULL, (void *)line, strlen(line));
}

void
sync_trampoline(void *ctx)
{
	auto *req = (sync_req *)ctx;

	req->run(req->context);
	pthread_mutex_lock(&lock);
	req->done = true;
	pthread_cond_broadcast(&done);
	pthread_mutex_unlock(&lock);
}

void *
main_loop(void *)
{
	pthread_setname_np("rwm worker");       /* (hakios_drm tells its waits apart by this name) */
	pthread_mutex_lock(&lock);
	pthread_mutex_unlock(&lock);
	rwm_bind_big(6);
	for (;;) {
		job j;

		pthread_mutex_lock(&lock);
		while (queued == 0) {
			pthread_cond_wait(&more, &lock);
		}
		j = ring[head];
		head = (head + 1) % ring_room;
		queued--;
		busy = true;
		pthread_mutex_unlock(&lock);

		const uint64_t from = rwm_ns(), from_cpu = rwm_thread_cpu_ns();

		if (rwm_trace()) {
			rwm_trace_line("b", j.context);
		}
		j.run(j.context);
		if (rwm_trace()) {
			rwm_trace_line("e", j.context);
		}
		__atomic_fetch_add(&rwm_perf.worker_cbs, 1, __ATOMIC_RELAXED);
		__atomic_fetch_add(&rwm_perf.worker_ns, rwm_ns() - from, __ATOMIC_RELAXED);
		__atomic_fetch_add(&rwm_perf.worker_cpu, rwm_thread_cpu_ns() - from_cpu, __ATOMIC_RELAXED);
		pthread_mutex_lock(&lock);
		busy = false;
		pthread_cond_broadcast(&done);
		pthread_mutex_unlock(&lock);
	}
	return nullptr;
}

void
start()
{
	pthread_attr_t attr;
	pthread_t t;

	pthread_attr_init(&attr);
	pthread_attr_setstacksize(&attr, 16 << 20);
	pthread_attr_set_qos_class_np(&attr, QOS_CLASS_USER_INTERACTIVE, 0);
	pthread_mutex_lock(&lock);
	if (pthread_create(&t, &attr, main_loop, nullptr) == 0) {
		thread = t;
		__atomic_store_n(&started, true, __ATOMIC_RELEASE);
	}
	pthread_mutex_unlock(&lock);
	pthread_attr_destroy(&attr);
}

pthread_once_t once = PTHREAD_ONCE_INIT;

} // namespace

extern "C" bool
rwm_worker_on(void)
{
	if (!__atomic_load_n(&started, __ATOMIC_ACQUIRE)) {
		return false;
	}
	return pthread_equal(pthread_self(), thread) != 0;
}

extern "C" void
rwm_bind_big(int cpu)
{
	static int wanted = -1;
	int w = __atomic_load_n(&wanted, __ATOMIC_RELAXED);

	if (w < 0) {
		w = (strcmp(getprogname(), "backboardd") == 0 && rwm_boot_arg("bigcore=1")) ? 1 : 0;
		__atomic_store_n(&wanted, w, __ATOMIC_RELAXED);
	}
	if (w != 0) {
		(void)sysctlbyname("kern.hakios.bind_cpu", NULL, NULL, &cpu, sizeof(cpu));
	}
}

extern "C" bool
rwm_trace(void)
{
	static int on = -1;
	int v = __atomic_load_n(&on, __ATOMIC_RELAXED);

	if (v < 0) {
		v = ((rwm_boot_arg("mali_trace=1") || rwm_boot_arg("rwm_trace=1")) &&
		     strcmp(getprogname(), "backboardd") == 0) ? 1 : 0;
		__atomic_store_n(&on, v, __ATOMIC_RELAXED);
	}
	return v != 0;
}

extern "C" void
rwm_trace_line(const char *what, void *object)
{
	char line[96];

	snprintf(line, sizeof(line), "tl: w %s %lx at %llu", what, (unsigned long)((uintptr_t)object >> 4 & 0xffffff),
		 (unsigned long long)(rwm_ns() / 1000));
	say(line);
}

extern "C" unsigned
rwm_queue_depth(void)
{
	static int depth = -1;
	int d = __atomic_load_n(&depth, __ATOMIC_RELAXED);

	if (d < 0) {
		const char *at = strstr(rwm_boot_args(), "rwm_queue=");
		const int parsed = at != nullptr ? atoi(at + 10) : 0;

		d = (parsed >= 1 && parsed <= 32) ? parsed : 3;
		__atomic_store_n(&depth, d, __ATOMIC_RELAXED);
	}
	return (unsigned)d;
}

extern "C" void
rwm_worker_submit(rwm_job_fn run, void *context)
{
	pthread_once(&once, start);
	pthread_mutex_lock(&lock);
	const unsigned limit = rwm_queue_depth();
	if (queued >= limit) {
		const uint64_t from = rwm_ns();

		while (queued >= limit) {
			pthread_cond_wait(&done, &lock);
		}
		__atomic_fetch_add(&rwm_perf.queue_waits, 1, __ATOMIC_RELAXED);
		__atomic_fetch_add(&rwm_perf.queue_ns, rwm_ns() - from, __ATOMIC_RELAXED);
	}
	if (rwm_trace()) {
		rwm_trace_line("c", context);
	}
	ring[(head + queued) % ring_room] = job{ run, context };
	queued++;
	pthread_cond_signal(&more);
	pthread_mutex_unlock(&lock);
}

extern "C" void
rwm_worker_run_sync(rwm_job_fn run, void *context)
{
	if (rwm_worker_on()) {
		run(context);
		return;
	}
	if (!__atomic_load_n(&started, __ATOMIC_ACQUIRE)) {
		if (!rwm_async_wanted()) {
			run(context);
			return;
		}
		pthread_once(&once, start);
		if (!__atomic_load_n(&started, __ATOMIC_ACQUIRE)) {
			run(context);
			return;
		}
	}

	sync_req req = { run, context, false };
	const uint64_t from = rwm_ns();

	pthread_mutex_lock(&lock);
	while (queued >= ring_room) {
		pthread_cond_wait(&done, &lock);
	}
	ring[(head + queued) % ring_room] = job{ sync_trampoline, &req };
	queued++;
	pthread_cond_signal(&more);
	while (!req.done) {
		pthread_cond_wait(&done, &lock);
	}
	__atomic_fetch_add(&rwm_perf.drains, 1, __ATOMIC_RELAXED);
	__atomic_fetch_add(&rwm_perf.drain_ns, rwm_ns() - from, __ATOMIC_RELAXED);
	pthread_mutex_unlock(&lock);
}

extern "C" void
rwm_worker_drain(const char *what)
{
	static unsigned told;

	if (rwm_boot_arg("rwm_drain=0") || !__atomic_load_n(&started, __ATOMIC_ACQUIRE) || rwm_worker_on()) {
		return;
	}
	pthread_mutex_lock(&lock);
	if (queued != 0 || busy) {
		const uint64_t from = rwm_ns();
		const unsigned waiting = queued;

		while (queued != 0 || busy) {
			pthread_cond_wait(&done, &lock);
		}
		const uint64_t elapsed = rwm_ns() - from;
		__atomic_fetch_add(&rwm_perf.drains, 1, __ATOMIC_RELAXED);
		__atomic_fetch_add(&rwm_perf.drain_ns, elapsed, __ATOMIC_RELAXED);
		if (__atomic_add_fetch(&told, 1, __ATOMIC_RELAXED) <= 6) {
			char line[160];

			snprintf(line, sizeof(line), "!rwm %s: %s waited %llu us for the worker (%u buffers queued)", getprogname(),
				 what, (unsigned long long)(elapsed / 1000), waiting);
			say(line);
		}
	}
	pthread_mutex_unlock(&lock);
}

extern "C" void
rwm_worker_mark(volatile bool *flag)
{
	pthread_mutex_lock(&lock);
	__atomic_store_n(flag, true, __ATOMIC_RELEASE);
	pthread_cond_broadcast(&done);
	pthread_mutex_unlock(&lock);
}

extern "C" void
rwm_worker_wait(const volatile bool *flag)
{
	const uint64_t from = rwm_ns();

	pthread_mutex_lock(&lock);
	while (!__atomic_load_n(flag, __ATOMIC_ACQUIRE)) {
		pthread_cond_wait(&done, &lock);
	}
	__atomic_fetch_add(&rwm_perf.processed_waits, 1, __ATOMIC_RELAXED);
	__atomic_fetch_add(&rwm_perf.processed_ns, rwm_ns() - from, __ATOMIC_RELAXED);
	pthread_mutex_unlock(&lock);
}

/*
 * The compiler library on a stack of its own. Translating a module (AIR -> NIR -> panfrost) goes deep, and the window
 * server builds its pipelines on dispatch's worker threads, whose 512 KB a shader of CoreAnimation's runs off the end
 * of: a fault on the guard page, where no handler can run, and backboardd gone every twelve seconds without a word. So
 * the call runs on a thread of 16 MB and the caller waits for it (on its own thread when none can be made).
 */
namespace {

pthread_mutex_t big_stack_lock = PTHREAD_MUTEX_INITIALIZER;
pthread_cond_t big_stack_req_cond = PTHREAD_COND_INITIALIZER;
pthread_cond_t big_stack_done_cond = PTHREAD_COND_INITIALIZER;
pthread_once_t big_stack_once = PTHREAD_ONCE_INIT;

pthread_t big_stack_thread;
bool big_stack_started;

struct big_stack_job {
	void (*fn)(void *);
	void *context;
	bool done;
};

big_stack_job *big_stack_pending;
bool big_stack_busy;

void *
big_stack_main(void *)
{
	pthread_setname_np("rwm big-stack");
	pthread_mutex_lock(&big_stack_lock);
	pthread_mutex_unlock(&big_stack_lock);
	for (;;) {
		big_stack_job *job;

		pthread_mutex_lock(&big_stack_lock);
		while (big_stack_pending == nullptr) {
			pthread_cond_wait(&big_stack_req_cond, &big_stack_lock);
		}
		job = big_stack_pending;
		big_stack_pending = nullptr;
		pthread_mutex_unlock(&big_stack_lock);

		job->fn(job->context);

		pthread_mutex_lock(&big_stack_lock);
		job->done = true;
		big_stack_busy = false;
		pthread_cond_broadcast(&big_stack_done_cond);
		pthread_mutex_unlock(&big_stack_lock);
	}
	return nullptr;
}

void
big_stack_start()
{
	pthread_attr_t attr;
	pthread_t t;

	pthread_attr_init(&attr);
	pthread_attr_setstacksize(&attr, 16 << 20);
	pthread_attr_set_qos_class_np(&attr, QOS_CLASS_USER_INTERACTIVE, 0);
	pthread_mutex_lock(&big_stack_lock);
	if (pthread_create(&t, &attr, big_stack_main, nullptr) == 0) {
		big_stack_thread = t;
		__atomic_store_n(&big_stack_started, true, __ATOMIC_RELEASE);
	}
	pthread_mutex_unlock(&big_stack_lock);
	pthread_attr_destroy(&attr);
}

} // namespace

extern "C" void
rwm_on_big_stack(void (*fn)(void *context), void *context)
{
	if (rwm_worker_on()) {
		fn(context);
		return;
	}
	pthread_once(&big_stack_once, big_stack_start);
	if (!__atomic_load_n(&big_stack_started, __ATOMIC_ACQUIRE) || pthread_equal(pthread_self(), big_stack_thread)) {
		fn(context);
		return;
	}

	big_stack_job job = { fn, context, false };

	pthread_mutex_lock(&big_stack_lock);
	while (big_stack_busy) {
		pthread_cond_wait(&big_stack_done_cond, &big_stack_lock);
	}
	big_stack_busy = true;
	big_stack_pending = &job;
	pthread_cond_signal(&big_stack_req_cond);
	while (!job.done) {
		pthread_cond_wait(&big_stack_done_cond, &big_stack_lock);
	}
	pthread_mutex_unlock(&big_stack_lock);
}
