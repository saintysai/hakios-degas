/* SPDX-License-Identifier: MIT */
/*
 * HakiOS-degas BoardPanthor IOKit Service & UserClient Interface
 *
 * Exposes IOService "HakiosPanthor" / IOUserClient "HakiosPanthorUserClient"
 * implementing the Panthor CSF DRM UAPI over Darwin 27 (XNU 12377) IOKit,
 * ABI-locked to Mesa hakios-drm (src/hakios-drm/{xf86drm.h,hakios_drm.c}).
 */
#ifndef _IOKIT_BOARDPANTHOR_H_
#define _IOKIT_BOARDPANTHOR_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "mtk_panthor_uapi.h"
#include "mtk_panthor_ops.h"

#if defined(__cplusplus)
extern "C" {
#endif

/*
 * Kernel entrypoints invoked by mtk_mali_csf once CSF MCU bring-up succeeds.
 */
void HakiosPanthorStart(const struct mtk_panthor_backend_ops *ops);
void HakiosPanthorStop(void);
bool HakiosPanthorReady(void);
bool HakiosPanthorWaitSeq(uint64_t seq, uint64_t milliseconds);
void HakiosPanthorOnSeqComplete(uint64_t seq, int status);
void HakiosPanthorGetWaitStats(uint64_t *out_waits, uint64_t *out_total_ns);

#if defined(__cplusplus)
}
#endif

#if defined(__cplusplus) && defined(KERNEL) && !defined(BOARD_PANTHOR_HOST_TEST)

#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOMemoryDescriptor.h>

struct panthor_client_state;

class HakiosPanthor : public IOService
{
	OSDeclareDefaultStructors(HakiosPanthor);

public:
	virtual bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	virtual void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
};

class HakiosPanthorUserClient : public IOUserClient
{
	OSDeclareDefaultStructors(HakiosPanthorUserClient);

	IOLock                      *fStateLock;
	struct panthor_client_state *fState;

	struct panthor_client_state *retainState(void);

public:
	virtual bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	virtual void free(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options,
	    IOMemoryDescriptor **memory) APPLE_KEXT_OVERRIDE;
	virtual IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
	    IOExternalMethodDispatch *dispatch, OSObject *target, void *reference) APPLE_KEXT_OVERRIDE;
};

#endif /* KERNEL && !BOARD_PANTHOR_HOST_TEST */

#if defined(BOARD_PANTHOR_HOST_TEST)

#if defined(__cplusplus)
extern "C" {
#endif

/* Exact Darwin IOKit IOReturn codes matching hakios_drm.c:259-276 */
enum {
	kIOReturnSuccess      = 0,
	kIOReturnError        = (int)0xe00002bcU,
	kIOReturnNoMemory     = (int)0xe00002bdU,
	kIOReturnNoResources  = (int)0xe00002beU,
	kIOReturnBadArgument  = (int)0xe00002c2U,
	kIOReturnUnsupported  = (int)0xe00002c7U,
	kIOReturnVMError      = (int)0xe00002c8U,
	kIOReturnBusy         = (int)0xe00002d5U,
	kIOReturnTimeout      = (int)0xe00002d6U,
	kIOReturnNotReady     = (int)0xe00002d8U,
	kIOReturnNotOpen      = (int)0xe00002cdU,
	kIOReturnAborted      = (int)0xe00002ebU,
	kIOReturnNotFound     = (int)0xe00002f0U,
	kIOReturnNotPermitted = (int)0xe00002e2U,
};

/* Exact Darwin IOMapTypes.h option bits */
enum {
	kIOMapAnywhere          = 0x00000001U,
	kIOMapInhibitCache      = 0x00000100U,
	kIOMapCopybackCache     = 0x00000300U,
	kIOMapWriteCombineCache = 0x00000400U,
	kIOMapReadOnly          = 0x00001000U,
};

/* Exact Darwin IODirection bits */
enum {
	kIODirectionNone  = 0x0U,
	kIODirectionIn    = 0x1U,
	kIODirectionOut   = 0x2U,
	kIODirectionInOut = 0x3U,
};

struct panthor_host_mem_desc {
	uint32_t  refcnt;
	bool      is_physical;
	bool      is_subrange;
	uint64_t  phys_addr;
	uint64_t  length;
	uint32_t  direction;
	uint32_t  cache_options;
	void     *backing_mem;
	bool      owns_backing;
};

struct panthor_host_surface_desc {
	uint32_t  sid;
	uint64_t  alloc_size;
	uint32_t  offset;
	uint32_t  bytes_per_row;
	uint32_t  width;
	uint32_t  height;
	uint32_t  pixel_format;
	uint32_t  plane_count;
	bool      client_backed;
	bool      client_read_only;
	uint64_t  phys_base;
	void     *pixels;
	uint32_t  drawn;
	uint64_t  last_seq;
	uint32_t  active_holds;
	uint32_t  seed;
	uint32_t  cpu_write_gen;
};

struct panthor_host_client_stats {
	uint32_t live_bos;
	uint32_t live_vms;
	uint32_t live_groups;
	uint32_t live_heaps;
	uint32_t live_syncobjs;
	uint32_t live_mem_descs;
	uint32_t live_surface_holds;
	bool     closed;
	bool     flush_id_cached;
};

struct panthor_host_client;

const char *panthor_host_service_name(void);
const char *panthor_host_userclient_class(void);

void panthor_host_reset_globals(void);
int  panthor_host_surface_register(const struct panthor_host_surface_desc *desc);
void panthor_host_surface_unregister(uint32_t sid);
bool panthor_host_surface_query(uint32_t sid, struct panthor_host_surface_desc *out);
bool panthor_host_surface_set_gens(uint32_t sid, uint32_t seed, uint32_t cpu_write_gen);
void panthor_host_dcache_flush_stats(uint64_t *out_calls, uint64_t *out_bytes);
void panthor_host_dcache_flush_reset(void);
void panthor_host_set_fault_copyin(bool fail);
void panthor_host_set_fault_copyout(bool fail);
void panthor_host_set_fail_alloc_mem(bool fail);

struct panthor_host_client *panthor_host_client_create(const struct mtk_panthor_backend_ops *ops);
int  panthor_host_client_call(struct panthor_host_client *client, uint32_t selector,
                              void *in_out_buf, size_t size);
int  panthor_host_client_call_split(struct panthor_host_client *client, uint32_t selector,
                                    const void *in_buf, size_t in_size,
                                    void *out_buf, size_t *in_out_size);
int  panthor_host_client_map_memory(struct panthor_host_client *client, uint32_t type,
                                    uint32_t *out_options, struct panthor_host_mem_desc **out_mem);
void panthor_host_mem_release(struct panthor_host_mem_desc *mem);
int  panthor_host_client_close(struct panthor_host_client *client);
void panthor_host_client_destroy(struct panthor_host_client *client);
void panthor_host_client_stats(const struct panthor_host_client *client,
                               struct panthor_host_client_stats *out);

#if defined(__cplusplus)
}
#endif

#endif /* BOARD_PANTHOR_HOST_TEST */

#endif /* _IOKIT_BOARDPANTHOR_H_ */
