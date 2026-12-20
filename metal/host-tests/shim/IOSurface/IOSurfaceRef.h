#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef struct fake_iosurface {
	uint32_t id;
	uint32_t fourcc;
	size_t width, height, bpr, bpe, alloc_size;
	size_t plane_count;
	uint32_t seed;
	int use_count;
	int ref_count;
	bool in_use;
	uint8_t *base;
} *IOSurfaceRef;
typedef uint32_t IOSurfaceLockOptions;
#define kIOSurfaceLockReadOnly 1u
const void *CFRetain(const void *cf);
void CFRelease(const void *cf);
uint32_t IOSurfaceGetID(IOSurfaceRef s);
uint32_t IOSurfaceGetPixelFormat(IOSurfaceRef s);
size_t IOSurfaceGetPlaneCount(IOSurfaceRef s);
size_t IOSurfaceGetWidth(IOSurfaceRef s);
size_t IOSurfaceGetHeight(IOSurfaceRef s);
size_t IOSurfaceGetBytesPerRow(IOSurfaceRef s);
size_t IOSurfaceGetBytesPerElement(IOSurfaceRef s);
void *IOSurfaceGetBaseAddress(IOSurfaceRef s);
size_t IOSurfaceGetWidthOfPlane(IOSurfaceRef s, size_t plane);
size_t IOSurfaceGetHeightOfPlane(IOSurfaceRef s, size_t plane);
size_t IOSurfaceGetBytesPerRowOfPlane(IOSurfaceRef s, size_t plane);
size_t IOSurfaceGetBytesPerElementOfPlane(IOSurfaceRef s, size_t plane);
void *IOSurfaceGetBaseAddressOfPlane(IOSurfaceRef s, size_t plane);
size_t IOSurfaceGetAllocSize(IOSurfaceRef s);
uint32_t IOSurfaceGetSeed(IOSurfaceRef s);
int IOSurfaceLock(IOSurfaceRef s, IOSurfaceLockOptions opts, uint32_t *seed);
int IOSurfaceUnlock(IOSurfaceRef s, IOSurfaceLockOptions opts, uint32_t *seed);
IOSurfaceRef IOSurfaceLookup(uint32_t id);
void IOSurfaceIncrementUseCount(IOSurfaceRef s);
void IOSurfaceDecrementUseCount(IOSurfaceRef s);
bool IOSurfaceIsInUse(IOSurfaceRef s);
#ifdef __cplusplus
}
#endif
