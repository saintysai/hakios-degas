/*
 * HakiOS Darwin libdrm shim over IOKit user client.
 * Supports:
 *   - "panthor"  -> IOKit service "HakiosPanthor" (Mali-G615 Valhall v11 CSF)
 *   - "panfrost" -> IOKit service "HakiosMali"    (legacy Mali JM)
 *   - "msm"      -> IOKit service "HakiosGPU"     (Adreno)
 */
#include <errno.h>
#include <stdio.h>
#include <sys/sysctl.h>
#include <time.h>
#include <fcntl.h>
#include <stdlib.h>
#include <pthread.h>
#include <stdbool.h>
#include <string.h>
#include <unistd.h>

#include <IOKit/IOKitLib.h>

#include "xf86drm.h"
#include "drm-uapi/panthor_drm.h"

#define HAKIOS_GPU_SERVICE            "HakiosGPU"
#define MTK_MALI_SERVICE              "HakiosMali"
#define HAKIOS_PANTHOR_SERVICE        "HakiosPanthor"
#define HAKIOS_PANTHOR_FLUSH_ID_TYPE  0xfffffffeU
#define HAKIOS_GPU_SURFACE            0x7e
#define HAKIOS_GPU_DESCRIBE           0xffffffffu
#define HAKIOS_WAIT                   0x7d
#define HAKIOS_SURFACE_SEQ            0x7c

/* BoardPanthor.cpp compact kernel syncobj selectors (mtk_panthor_uapi.h: 0x70..0x78) */
#define PANTHOR_SEL_SYNCOBJ_CREATE        0x70u
#define PANTHOR_SEL_SYNCOBJ_DESTROY       0x71u
#define PANTHOR_SEL_SYNCOBJ_WAIT          0x72u
#define PANTHOR_SEL_SYNCOBJ_TIMELINE_WAIT 0x73u
#define PANTHOR_SEL_SYNCOBJ_RESET         0x74u
#define PANTHOR_SEL_SYNCOBJ_SIGNAL        0x75u
#define PANTHOR_SEL_SYNCOBJ_TIMELINE_SIG  0x76u
#define PANTHOR_SEL_SYNCOBJ_QUERY         0x77u
#define PANTHOR_SEL_SYNCOBJ_TRANSFER      0x78u

enum hakios_drv_kind {
	DRV_NONE = 0,
	DRV_MSM,
	DRV_PANFROST,
	DRV_PANTHOR,
};

static io_connect_t connection;
static int connection_fd = -1;
static enum hakios_drv_kind drv_kind = DRV_NONE;
static uint32_t next_syncobj = 1;

static inline bool
is_mali_drv(void)
{
	return drv_kind == DRV_PANFROST || drv_kind == DRV_PANTHOR;
}

#define FENCES 1024
static uint64_t syncobj_seq[FENCES];
static uint64_t syncobj_point[FENCES];
static uint64_t syncfile_seq[FENCES];
static uint64_t last_seq;

struct hakios_wait {
	uint64_t seq;
	int64_t timeout_ns;
};

int
drmOpenWithType(const char *name, const char *busid, int type)
{
	io_service_t service;
	enum hakios_drv_kind want;
	const char *service_name;

	(void)busid;
	(void)type;
	if (strcmp(name, "panthor") == 0) {
		want = DRV_PANTHOR;
		service_name = HAKIOS_PANTHOR_SERVICE;
	} else if (strcmp(name, "panfrost") == 0) {
		want = DRV_PANFROST;
		service_name = MTK_MALI_SERVICE;
	} else if (strcmp(name, "msm") == 0) {
		want = DRV_MSM;
		service_name = HAKIOS_GPU_SERVICE;
	} else {
		return -1;
	}

	if (connection_fd >= 0) {
		if (drv_kind != want) {
			return -1;
		}
		return dup(connection_fd);
	}

	service = IOServiceGetMatchingService(0, IOServiceMatching(service_name));
	if (service == 0) {
		return -1;
	}
	if (IOServiceOpen(service, mach_task_self(), 0, &connection) != 0) {
		IOObjectRelease(service);
		return -1;
	}
	IOObjectRelease(service);
	drv_kind = want;
	connection_fd = open("/dev/null", O_RDWR);
	return dup(connection_fd);
}

static uint64_t call_count[256], call_ns[256], map_count, map_ns, calls_said, create_sizes[32];

static uint64_t
call_clock(void)
{
	return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

static void
calls_say(uint64_t now)
{
	char line[600];
	int length;

	if (calls_said == 0) {
		calls_said = now;
		return;
	}
	if (now - calls_said < 5000000000ull) {
		return;
	}
	length = snprintf(line, sizeof(line), "rwm kernel calls %llus:", (unsigned long long)((now - calls_said) / 1000000000ull));
	for (int top = 0; top < 6; top++) {
		int best = -1;

		for (int i = 0; i < 256; i++) {
			if (call_count[i] != 0 && (best < 0 || call_ns[i] > call_ns[best])) {
				best = i;
			}
		}
		if (best < 0) {
			break;
		}
		length += snprintf(line + length, sizeof(line) - (size_t)length, " %#x x%llu %llu ms (%llu us);", best,
		    (unsigned long long)call_count[best], (unsigned long long)(call_ns[best] / 1000000),
		    (unsigned long long)(call_ns[best] / 1000 / call_count[best]));
		call_count[best] = 0;
		call_ns[best] = 0;
	}
	length += snprintf(line + length, sizeof(line) - (size_t)length, " maps x%llu %llu ms; made by size:",
	    (unsigned long long)map_count, (unsigned long long)(map_ns / 1000000));
	for (int i = 0; i < 32 && length < (int)sizeof(line) - 24; i++) {
		if (create_sizes[i] != 0) {
			length += snprintf(line + length, sizeof(line) - (size_t)length, " %uK x%llu", (1u << i) >> 10,
			    (unsigned long long)create_sizes[i]);
		}
	}
	memset(create_sizes, 0, sizeof(create_sizes));
	sysctlbyname("kern.hakios.say", NULL, NULL, line, strlen(line));
	memset(call_count, 0, sizeof(call_count));
	memset(call_ns, 0, sizeof(call_ns));
	map_count = map_ns = 0;
	calls_said = now;
}

static int
call(unsigned number, void *data, size_t size)
{
	size_t returned = size;
	uint64_t began = call_clock();
	kern_return_t result = IOConnectCallStructMethod(connection, number, data, size, data, &returned);
	uint64_t ended = call_clock();

	call_count[number & 0xff]++;
	if (drv_kind == DRV_PANFROST && (number & 0xff) == 0x42 && size >= 8) {
		uint32_t asked = *(uint32_t *)data;
		create_sizes[asked ? 31 - __builtin_clz(asked) : 0]++;
	} else if (drv_kind == DRV_PANTHOR && (number & 0xff) == (DRM_COMMAND_BASE + DRM_PANTHOR_BO_CREATE) &&
	           size >= sizeof(struct drm_panthor_bo_create)) {
		const struct drm_panthor_bo_create *bo = data;
		uint32_t asked = bo->size > UINT32_MAX ? UINT32_MAX : (uint32_t)bo->size;
		create_sizes[asked ? 31 - __builtin_clz(asked) : 0]++;
	}
	call_ns[number & 0xff] += ended - began;
	calls_say(ended);

	switch (result) {
	case 0:
		return 0;
	case kIOReturnNoMemory:
		return ENOMEM;
	case kIOReturnBadArgument:
		return EINVAL;
	case kIOReturnTimeout:
		return ETIMEDOUT;
	case kIOReturnBusy:
		return EBUSY;
	case kIOReturnNotFound:
		return ENOENT;
	case kIOReturnUnsupported:
		return ENOSYS;
	default:
		return EIO;
	}
}

struct hakios_submit {
	uint64_t jc;
	uint64_t in_syncs;
	uint32_t in_sync_count;
	uint32_t out_sync;
	uint64_t bo_handles;
	uint32_t bo_handle_count;
	uint32_t requirements;
};

static uint64_t
monotonic_ns(void)
{
	struct timespec now;

	clock_gettime(CLOCK_MONOTONIC, &now);
	return (uint64_t)now.tv_sec * 1000000000ull + (uint64_t)now.tv_nsec;
}

static int
wait_seq(uint64_t seq, int64_t absolute_ns)
{
	struct hakios_wait w = { seq, 0 };
	uint64_t now = monotonic_ns();

	if (seq == 0) {
		return 0;
	}
	w.timeout_ns = absolute_ns <= 0 || (uint64_t)absolute_ns <= now ? 0 : absolute_ns - (int64_t)now;
	return call(HAKIOS_WAIT, &w, sizeof(w));
}

uint64_t
hakios_drm_last_seq(void)
{
	return last_seq;
}

int
hakios_drm_surface_seq(uint32_t surface, uint64_t seq)
{
	struct { uint32_t surface, pad; uint64_t seq; } r = { surface, 0, seq };

	return call(HAKIOS_SURFACE_SEQ, &r, sizeof(r));
}

int
hakios_drm_wait_seq(uint64_t seq, int64_t relative_ns)
{
	struct hakios_wait w = { seq, relative_ns };

	return seq == 0 ? 0 : call(HAKIOS_WAIT, &w, sizeof(w));
}

struct panfrost_create { uint32_t size, flags, handle, pad; uint64_t offset; };
#define MAPS 8192
static void maps_forget(uint32_t handle);
#define PARKED 256
#define PARKED_BYTES (32ull << 20)
#define PARKED_NS 2000000000ull
static struct { uint32_t handle, size, flags; uint64_t offset, since; } parked[PARKED];
static unsigned parked_count;
static uint64_t parked_bytes;
static uint8_t made_here[MAPS];
static uint32_t made_size[MAPS], made_flags[MAPS];
static uint64_t made_offset[MAPS];

static void
made_note(const struct panfrost_create *create)
{
	if (create->handle < MAPS) {
		made_here[create->handle] = 1;
		made_size[create->handle] = (create->size + 4095) & ~4095u;
		made_flags[create->handle] = create->flags;
		made_offset[create->handle] = create->offset;
	}
}

static void
made_forget(uint32_t handle)
{
	made_here[handle] = 0;
}
static pthread_mutex_t parked_lock = PTHREAD_MUTEX_INITIALIZER;

static void
really_close(uint32_t handle)
{
	uint32_t request[2] = { handle, 0 };

	made_forget(handle);
	maps_forget(handle);
	(void)call(0x09, request, sizeof(request));
}

static void
parked_drop(unsigned i)
{
	really_close(parked[i].handle);
	parked_bytes -= parked[i].size;
	parked[i] = parked[--parked_count];
}

static void
parked_trim(uint64_t now)
{
	for (unsigned i = 0; i < parked_count;) {
		if (now - parked[i].since > PARKED_NS) {
			parked_drop(i);
		} else {
			i++;
		}
	}
	while (parked_bytes > PARKED_BYTES && parked_count > 0) {
		unsigned oldest = 0;

		for (unsigned i = 1; i < parked_count; i++) {
			if (parked[i].since < parked[oldest].since) {
				oldest = i;
			}
		}
		parked_drop(oldest);
	}
}

static bool
pool_wanted(void)
{
	static int wanted = -1;

	if (wanted < 0) {
		char arguments[1024] = "";
		size_t size = sizeof(arguments) - 1;

		wanted = !(sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) == 0 &&
		           strstr(arguments, "drm_pool=0") != NULL);
	}
	return wanted;
}

static bool
parked_take(struct panfrost_create *create)
{
	uint32_t size = (create->size + 4095) & ~4095u;
	bool found = false;

	pthread_mutex_lock(&parked_lock);
	parked_trim(call_clock());
	for (unsigned i = 0; i < parked_count; i++) {
		struct { uint32_t handle, pad; int64_t timeout; } wait = { parked[i].handle, 0, 0 };

		if (parked[i].size != size || parked[i].flags != create->flags || call(0x41, &wait, sizeof(wait)) != 0) {
			continue;
		}
		create->handle = parked[i].handle;
		create->offset = parked[i].offset;
		parked_bytes -= parked[i].size;
		parked[i] = parked[--parked_count];
		found = true;
		break;
	}
	pthread_mutex_unlock(&parked_lock);
	return found;
}

static bool
parked_put(uint32_t handle)
{
	bool kept = false;

	if (drv_kind != DRV_PANFROST || handle >= MAPS || !made_here[handle] || !pool_wanted()) {
		return false;
	}
	pthread_mutex_lock(&parked_lock);
	parked_trim(call_clock());
	if (parked_count == PARKED) {
		parked_drop(0);
	}
	parked[parked_count].handle = handle;
	parked[parked_count].size = made_size[handle];
	parked[parked_count].flags = made_flags[handle];
	parked[parked_count].offset = made_offset[handle];
	parked[parked_count].since = call_clock();
	parked_bytes += made_size[handle];
	parked_count++;
	kept = true;
	pthread_mutex_unlock(&parked_lock);
	return kept;
}

int
drmIoctl(int fd, unsigned long request, void *arg)
{
	unsigned sel = (unsigned)(request & 0xff);
	size_t len = IOCPARM_LEN(request);
	int error;

	/*
	 * Legacy Panfrost JM shortcuts (0x40 SUBMIT, 0x42 CREATE_BO, 0x43 MMAP_BO, 0x48 MADVISE).
	 * Strictly gated on drv_kind == DRV_PANFROST so Panthor CSF ioctls 0x40..0x4c+
	 * (DEV_QUERY, VM_CREATE, VM_DESTROY, VM_BIND, GROUP_DESTROY, GROUP_SUBMIT, etc.)
	 * are NEVER intercepted by JM low-byte shortcuts!
	 */
	if (drv_kind == DRV_PANFROST) {
		if (sel == 0x42 && len >= sizeof(struct panfrost_create) && parked_take(arg)) {
			return 0;
		}
		if (sel == 0x48 && len >= 12) {
			uint32_t *madvise = arg;
			if (madvise[0] < MAPS && made_here[madvise[0]]) {
				madvise[2] = 1;
				return 0;
			}
		}
		if (sel == 0x43 && len >= 16) {
			struct { uint32_t handle, flags; uint64_t offset; } *mmap_bo = arg;
			if (mmap_bo->handle < MAPS && made_here[mmap_bo->handle]) {
				mmap_bo->offset = (uint64_t)mmap_bo->handle << 12;
				return 0;
			}
		}
	}

	/* Route Panthor CSF (0x40..0x50), syncobj (0x70..0x75), GEM_CLOSE (0x09), etc. */
	error = call(sel, arg, len);

	if (drv_kind == DRV_PANFROST && error == 0) {
		if (sel == 0x42 && len >= sizeof(struct panfrost_create)) {
			made_note(arg);
		}
		if (sel == 0x40) {
			struct hakios_submit *submit = arg;
			if (submit->jc > last_seq) {
				last_seq = submit->jc;
			}
			if (submit->out_sync != 0) {
				syncobj_seq[submit->out_sync % FENCES] = submit->jc;
			}
		}
	} else if (drv_kind == DRV_PANTHOR && error == 0) {
		if (sel == (DRM_COMMAND_BASE + DRM_PANTHOR_GROUP_SUBMIT) &&
		    len >= sizeof(struct drm_panthor_group_submit)) {
			const struct drm_panthor_group_submit *gs = arg;
			uint64_t seq = gs->pad ? (uint64_t)gs->pad
			                       : __atomic_add_fetch(&last_seq, 1, __ATOMIC_ACQ_REL);
			if (seq > last_seq) {
				last_seq = seq;
			}
		}
	}

	(void)fd;
	if (error != 0) {
		errno = error;
		return -1;
	}
	return 0;
}

int
drmCommandWrite(int fd, unsigned long index, const void *data, unsigned long size)
{
	(void)fd;
	return -call((unsigned)(DRM_COMMAND_BASE + index), (void *)(uintptr_t)data, size);
}

int
drmCommandWriteRead(int fd, unsigned long index, void *data, unsigned long size)
{
	(void)fd;
	return -call((unsigned)(DRM_COMMAND_BASE + index), data, size);
}

drmVersionPtr
drmGetVersion(int fd)
{
	drmVersionPtr version = calloc(1, sizeof(*version));

	(void)fd;
	if (version != NULL) {
		version->version_major = 1;
		if (drv_kind == DRV_PANTHOR) {
			version->version_minor = 2;
			version->name = strdup("panthor");
			version->desc = strdup("Mali Panthor CSF on Darwin");
		} else if (drv_kind == DRV_PANFROST) {
			version->version_minor = 2;
			version->name = strdup("panfrost");
			version->desc = strdup("Mali on Darwin");
		} else {
			version->version_minor = 7;
			version->name = strdup("msm");
			version->desc = strdup("Adreno on Darwin");
		}
		version->name_len = (int)strlen(version->name);
		version->date = strdup("");
		version->desc_len = (int)strlen(version->desc);
	}
	return version;
}

void
drmFreeVersion(drmVersionPtr version)
{
	if (version != NULL) {
		free(version->name);
		free(version->date);
		free(version->desc);
		free(version);
	}
}

int
drmGetCap(int fd, uint64_t capability, uint64_t *value)
{
	(void)fd;
	if (is_mali_drv() && (capability == DRM_CAP_SYNCOBJ || capability == DRM_CAP_SYNCOBJ_TIMELINE)) {
		*value = 1;
		return 0;
	}
	*value = 0;
	return 0;
}

static struct { void *address; uint64_t size; } maps[MAPS];
static pthread_mutex_t maps_lock = PTHREAD_MUTEX_INITIALIZER;

static void *hakios_drm_map_new(uint32_t handle, uint64_t size);

void *
hakios_drm_map(int fd, uint32_t handle, uint64_t size)
{
	void *address;

	(void)fd;
	if (handle >= MAPS) {
		return hakios_drm_map_new(handle, size);
	}
	pthread_mutex_lock(&maps_lock);
	if (maps[handle].address != NULL && maps[handle].size >= size) {
		address = maps[handle].address;
	} else {
		if (maps[handle].address != NULL) {
			IOConnectUnmapMemory64(connection, handle, mach_task_self(), (mach_vm_address_t)(uintptr_t)maps[handle].address);
			maps[handle].address = NULL;
		}
		address = hakios_drm_map_new(handle, size);
		if (address != (void *)-1) {
			maps[handle].address = address;
			maps[handle].size = size;
		}
	}
	pthread_mutex_unlock(&maps_lock);
	return address;
}

static void
maps_forget(uint32_t handle)
{
	if (handle >= MAPS) {
		return;
	}
	pthread_mutex_lock(&maps_lock);
	if (maps[handle].address != NULL) {
		IOConnectUnmapMemory64(connection, handle, mach_task_self(), (mach_vm_address_t)(uintptr_t)maps[handle].address);
		maps[handle].address = NULL;
		maps[handle].size = 0;
	}
	pthread_mutex_unlock(&maps_lock);
}

static void *
hakios_drm_map_new(uint32_t handle, uint64_t size)
{
	mach_vm_address_t address = 0;
	mach_vm_size_t mapped = 0;
	uint64_t began = call_clock();

	if (IOConnectMapMemory64(connection, handle, mach_task_self(), &address, &mapped, kIOMapAnywhere) != 0) {
		return (void *)-1;
	}
	map_count++;
	map_ns += call_clock() - began;
	if (mapped < size) {
		char line[160];
		static int said;

		if (said++ < 8) {
			snprintf(line, sizeof(line), "!rwm map short: handle %u, %llu bytes asked, %llu mapped at %#llx",
			         handle, (unsigned long long)size, (unsigned long long)mapped, (unsigned long long)address);
			sysctlbyname("kern.hakios.say", NULL, NULL, line, strlen(line));
		}
	}
	return (void *)(uintptr_t)address;
}

void
hakios_drm_unmap(int fd, uint32_t handle, void *address)
{
	(void)fd;
	if (handle < MAPS) {
		return;
	}
	IOConnectUnmapMemory64(connection, handle, mach_task_self(), (mach_vm_address_t)(uintptr_t)address);
}

void *
hakios_drm_map_flush_id(int fd)
{
	mach_vm_address_t address = 0;
	mach_vm_size_t mapped = 0;

	(void)fd;
	if (IOConnectMapMemory64(connection, HAKIOS_PANTHOR_FLUSH_ID_TYPE, mach_task_self(),
	                         &address, &mapped, kIOMapAnywhere) != 0) {
		errno = EIO;
		return (void *)-1;
	}
	return (void *)(uintptr_t)address;
}

void
hakios_drm_unmap_flush_id(int fd, void *address)
{
	(void)fd;
	if (address != NULL && address != (void *)-1) {
		IOConnectUnmapMemory64(connection, HAKIOS_PANTHOR_FLUSH_ID_TYPE, mach_task_self(),
		                       (mach_vm_address_t)(uintptr_t)address);
	}
}

int
hakios_drm_surface(int fd, struct hakios_drm_surface *surface)
{
	int error;

	(void)fd;
	surface->handle = HAKIOS_GPU_DESCRIBE;
	error = call(HAKIOS_GPU_SURFACE, surface, sizeof(*surface));
	if (error != 0) {
		errno = error;
		return -1;
	}
	return 0;
}

int
drmPrimeFDToHandle(int fd, int surface, uint32_t *handle)
{
	struct hakios_drm_surface request = { .surface = (uint32_t)surface };
	int error = call(HAKIOS_GPU_SURFACE, &request, sizeof(request));

	(void)fd;
	if (error != 0) {
		errno = error;
		return -1;
	}
	*handle = request.handle;
	return 0;
}

static int
none(void)
{
	errno = ENOSYS;
	return -1;
}

#define NONE(name, ...) int name(__VA_ARGS__) { return none(); }
NONE(drmPrimeHandleToFD, __attribute__((unused)) int fd, __attribute__((unused)) uint32_t handle,
    __attribute__((unused)) uint32_t flags, __attribute__((unused)) int *prime_fd)
NONE(drmSyncobjFDToHandle, __attribute__((unused)) int fd, __attribute__((unused)) int obj_fd,
    __attribute__((unused)) uint32_t *handle)
NONE(drmSyncobjHandleToFD, __attribute__((unused)) int fd, __attribute__((unused)) uint32_t handle,
    __attribute__((unused)) int *obj_fd)

/*
 * Mesa passes absolute CLOCK_MONOTONIC nanoseconds to drmSyncobjWait/TimelineWait
 * (via os_time_get_nano() -> clock_gettime(CLOCK_MONOTONIC)), whereas XNU
 * BoardPanthor/mtk_mali_sched compares against clock_get_uptime() (mach_absolute_time(),
 * i.e. CLOCK_UPTIME_RAW). Translate finite positive deadlines into CLOCK_UPTIME_RAW
 * nanoseconds so waits stay exact even after sleep/wake offsets diverge.
 */
static int64_t
panthor_timeout_to_uptime_ns(int64_t timeout_nsec)
{
	if (timeout_nsec <= 0 || timeout_nsec == INT64_MAX) {
		return timeout_nsec;
	}
	uint64_t mono_now = monotonic_ns();
	uint64_t up_now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
	if ((uint64_t)timeout_nsec <= mono_now) {
		return 0;
	}
	uint64_t delta = (uint64_t)timeout_nsec - mono_now;
	if (delta > (uint64_t)INT64_MAX - up_now) {
		return INT64_MAX;
	}
	return (int64_t)(up_now + delta);
}

#ifndef ETIME
#define ETIME ETIMEDOUT
#endif

static int
panthor_syncobj_return(int error)
{
	if (error != 0) {
		errno = error;
		return -1;
	}
	return 0;
}

static int
panthor_syncobj_wait_return(int error)
{
	if (error == 0) {
		return 0;
	}
	if (error == ETIMEDOUT || error == ETIME) {
		errno = ETIME;
		return -ETIME;
	}
	int pos = error > 0 ? error : -error;
	errno = pos;
	return -pos;
}

int
drmSyncobjCreate(int fd, uint32_t flags, uint32_t *handle)
{
	(void)fd;
	if (drv_kind == DRV_PANTHOR) {
		if (handle == NULL) {
			errno = EINVAL;
			return -1;
		}
		struct drm_syncobj_create req = {
			.handle = 0,
			.flags = flags,
		};
		int error = call(PANTHOR_SEL_SYNCOBJ_CREATE, &req, sizeof(req));
		if (error == 0) {
			*handle = req.handle;
		}
		return panthor_syncobj_return(error);
	}
	(void)flags;
	if (!is_mali_drv()) {
		return none();
	}
	uint32_t h = __atomic_fetch_add(&next_syncobj, 1, __ATOMIC_RELAXED);
	if (h == 0) {
		h = __atomic_fetch_add(&next_syncobj, 1, __ATOMIC_RELAXED);
	}
	syncobj_seq[h % FENCES] = 0;
	syncobj_point[h % FENCES] = 0;
	*handle = h;
	return 0;
}

int
drmSyncobjDestroy(int fd, uint32_t handle)
{
	(void)fd;
	if (drv_kind == DRV_PANTHOR) {
		struct drm_syncobj_destroy req = {
			.handle = handle,
			.pad = 0,
		};
		return panthor_syncobj_return(call(PANTHOR_SEL_SYNCOBJ_DESTROY, &req, sizeof(req)));
	}
	if (!is_mali_drv()) {
		return none();
	}
	syncobj_seq[handle % FENCES] = 0;
	syncobj_point[handle % FENCES] = 0;
	return 0;
}

int
drmSyncobjReset(int fd, const uint32_t *handles, uint32_t count)
{
	(void)fd;
	if (drv_kind == DRV_PANTHOR) {
		if (count == 0) {
			return 0;
		}
		struct drm_syncobj_array req = {
			.handles = (uint64_t)(uintptr_t)handles,
			.count_handles = count,
			.pad = 0,
		};
		return panthor_syncobj_return(call(PANTHOR_SEL_SYNCOBJ_RESET, &req, sizeof(req)));
	}
	if (!is_mali_drv()) {
		return none();
	}
	for (uint32_t i = 0; i < count; i++) {
		syncobj_seq[handles[i] % FENCES] = 0;
		syncobj_point[handles[i] % FENCES] = 0;
	}
	return 0;
}

int
drmSyncobjWait(int fd, uint32_t *handles, unsigned count, int64_t timeout, unsigned flags, uint32_t *first)
{
	(void)fd;
	if (drv_kind == DRV_PANTHOR) {
		if (count == 0) {
			if (first != NULL) {
				*first = 0;
			}
			return 0;
		}
		struct drm_syncobj_wait req = {
			.handles = (uint64_t)(uintptr_t)handles,
			.timeout_nsec = panthor_timeout_to_uptime_ns(timeout),
			.count_handles = count,
			.flags = flags,
			.first_signaled = 0,
			.pad = 0,
			.deadline_nsec = 0,
		};
		int error = call(PANTHOR_SEL_SYNCOBJ_WAIT, &req, sizeof(req));
		if (error == 0 && first != NULL) {
			*first = req.first_signaled;
		}
		return panthor_syncobj_wait_return(error);
	}
	(void)flags;
	if (!is_mali_drv()) {
		return none();
	}
	if (first != NULL) {
		*first = 0;
	}
	for (unsigned i = 0; i < count; i++) {
		int error = wait_seq(syncobj_seq[handles[i] % FENCES], timeout);
		if (error != 0) {
			return panthor_syncobj_wait_return(error);
		}
	}
	return 0;
}

int
drmSyncobjExportSyncFile(int fd, uint32_t handle, int *sync_file_fd)
{
	(void)fd;
	if (!is_mali_drv()) {
		return none();
	}
	*sync_file_fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
	if (*sync_file_fd >= 0) {
		if (drv_kind == DRV_PANTHOR) {
			/* Stash source kernel syncobj handle so ImportSyncFile can transfer it */
			syncfile_seq[*sync_file_fd % FENCES] = (uint64_t)handle;
		} else {
			syncfile_seq[*sync_file_fd % FENCES] = syncobj_seq[handle % FENCES];
		}
	}
	return *sync_file_fd < 0 ? -1 : 0;
}

int
drmSyncobjImportSyncFile(int fd, uint32_t handle, int sync_file_fd)
{
	(void)fd;
	if (!is_mali_drv()) {
		return none();
	}
	if (drv_kind == DRV_PANTHOR) {
		if (sync_file_fd >= 0) {
			uint32_t src_handle = (uint32_t)syncfile_seq[sync_file_fd % FENCES];
			if (src_handle != 0) {
				struct drm_syncobj_transfer req = {
					.src_handle = src_handle,
					.dst_handle = handle,
					.src_point = 0,
					.dst_point = 0,
					.flags = 0,
					.pad = 0,
				};
				return panthor_syncobj_return(call(PANTHOR_SEL_SYNCOBJ_TRANSFER, &req, sizeof(req)));
			}
		}
		return 0;
	}
	if (sync_file_fd >= 0) {
		syncobj_seq[handle % FENCES] = syncfile_seq[sync_file_fd % FENCES];
	}
	return 0;
}

int
drmSyncobjTimelineWait(int fd, uint32_t *handles, uint64_t *points, unsigned count, int64_t timeout, unsigned flags,
    uint32_t *first)
{
	(void)fd;
	if (drv_kind == DRV_PANTHOR) {
		if (count == 0) {
			if (first != NULL) {
				*first = 0;
			}
			return 0;
		}
		struct drm_syncobj_timeline_wait req = {
			.handles = (uint64_t)(uintptr_t)handles,
			.points = (uint64_t)(uintptr_t)points,
			.timeout_nsec = panthor_timeout_to_uptime_ns(timeout),
			.count_handles = count,
			.flags = flags,
			.first_signaled = 0,
			.pad = 0,
			.deadline_nsec = 0,
		};
		int error = call(PANTHOR_SEL_SYNCOBJ_TIMELINE_WAIT, &req, sizeof(req));
		if (error == 0 && first != NULL) {
			*first = req.first_signaled;
		}
		return panthor_syncobj_wait_return(error);
	}
	(void)flags;
	if (!is_mali_drv()) {
		return none();
	}
	if (first != NULL) {
		*first = 0;
	}
	for (unsigned i = 0; i < count; i++) {
		uint32_t slot = handles[i] % FENCES;
		uint64_t want = points ? points[i] : 0;
		if (want == 0 && syncobj_seq[slot] == 0) {
			continue;
		}
		int error = wait_seq(syncobj_seq[slot], timeout);
		if (error != 0) {
			return panthor_syncobj_wait_return(error);
		}
	}
	return 0;
}

int
drmSyncobjSignal(int fd, const uint32_t *handles, uint32_t count)
{
	(void)fd;
	if (drv_kind == DRV_PANTHOR) {
		if (count == 0) {
			return 0;
		}
		struct drm_syncobj_array req = {
			.handles = (uint64_t)(uintptr_t)handles,
			.count_handles = count,
			.pad = 0,
		};
		return panthor_syncobj_return(call(PANTHOR_SEL_SYNCOBJ_SIGNAL, &req, sizeof(req)));
	}
	if (!is_mali_drv()) {
		return none();
	}
	for (uint32_t i = 0; i < count; i++) {
		syncobj_seq[handles[i] % FENCES] = 0;
	}
	return 0;
}

int
drmSyncobjTimelineSignal(int fd, const uint32_t *handles, uint64_t *points, uint32_t count)
{
	(void)fd;
	if (drv_kind == DRV_PANTHOR) {
		if (count == 0) {
			return 0;
		}
		struct drm_syncobj_timeline_array req = {
			.handles = (uint64_t)(uintptr_t)handles,
			.points = (uint64_t)(uintptr_t)points,
			.count_handles = count,
			.flags = 0,
		};
		return panthor_syncobj_return(call(PANTHOR_SEL_SYNCOBJ_TIMELINE_SIG, &req, sizeof(req)));
	}
	if (!is_mali_drv()) {
		return none();
	}
	for (uint32_t i = 0; i < count; i++) {
		uint32_t slot = handles[i] % FENCES;
		syncobj_seq[slot] = 0;
		if (points && points[i] > syncobj_point[slot]) {
			syncobj_point[slot] = points[i];
		}
	}
	return 0;
}

int
drmSyncobjQuery2(int fd, uint32_t *handles, uint64_t *points, uint32_t count, uint32_t flags)
{
	(void)fd;
	if (drv_kind == DRV_PANTHOR) {
		if (count == 0) {
			return 0;
		}
		struct drm_syncobj_timeline_array req = {
			.handles = (uint64_t)(uintptr_t)handles,
			.points = (uint64_t)(uintptr_t)points,
			.count_handles = count,
			.flags = flags,
		};
		return panthor_syncobj_return(call(PANTHOR_SEL_SYNCOBJ_QUERY, &req, sizeof(req)));
	}
	(void)flags;
	if (!is_mali_drv()) {
		return none();
	}
	for (uint32_t i = 0; i < count; i++) {
		if (points) {
			points[i] = syncobj_point[handles[i] % FENCES];
		}
	}
	return 0;
}

int
drmSyncobjTransfer(int fd, uint32_t dst, uint64_t dst_point, uint32_t src, uint64_t src_point, uint32_t flags)
{
	(void)fd;
	if (drv_kind == DRV_PANTHOR) {
		struct drm_syncobj_transfer req = {
			.src_handle = src,
			.dst_handle = dst,
			.src_point = src_point,
			.dst_point = dst_point,
			.flags = flags,
			.pad = 0,
		};
		return panthor_syncobj_return(call(PANTHOR_SEL_SYNCOBJ_TRANSFER, &req, sizeof(req)));
	}
	(void)src_point;
	(void)flags;
	if (!is_mali_drv()) {
		return none();
	}
	syncobj_seq[dst % FENCES] = syncobj_seq[src % FENCES];
	if (dst_point > syncobj_point[dst % FENCES]) {
		syncobj_point[dst % FENCES] = dst_point;
	}
	return 0;
}

int
drmCloseBufferHandle(int fd, uint32_t handle)
{
	uint32_t request[2] = { handle, 0 };

	(void)fd;
	if (parked_put(handle)) {
		return 0;
	}
	if (drv_kind == DRV_PANFROST && handle < MAPS) {
		made_forget(handle);
	}
	maps_forget(handle);
	return call(0x09, request, sizeof(request)) == 0 ? 0 : -1;
}
