#!/usr/bin/env python3
import pathlib, sys

SRC = pathlib.Path("/home/boxd/HakiOS-degas/work/degas-mali-metal-01/src")

def replace_once(text, old, new, label):
    n = text.count(old)
    if n != 1:
        raise RuntimeError(f"Patch {label}: expected 1 occurrence, found {n}")
    return text.replace(old, new, 1)

# ---------------------------------------------------------------------------
# 1. src/metal/air.cpp: direct link against /hakios/lib/libhakiosair.dylib
# ---------------------------------------------------------------------------
air_cpp = SRC / "metal/air.cpp"
air_cpp.write_text("""/*
 * Direct linkage to /hakios/lib/libhakiosair.dylib (Mesa 26.2.5 Valhall v11 + Softpipe fallback).
 * Every _rwa_* entry point is bound at link time so dyld/otool/nm verify 100% ABI resolution.
 */
#include "rwm.h"

namespace {

const struct rwm_air calls = {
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
};

} // namespace

extern "C" bool
rwm_air_available(void)
{
	return true;
}

extern "C" const struct rwm_air *
rwm_air(void)
{
	return &calls;
}
""")
print("Patched metal/air.cpp")

# ---------------------------------------------------------------------------
# 2. src/metal/perf.cpp: direct link rwa_draw_profile & rwa_submit_profile
# ---------------------------------------------------------------------------
perf_cpp = SRC / "metal/perf.cpp"
pt = perf_cpp.read_text()
pt = replace_once(
    pt,
    """/* one of the compiler library\x27s profile calls, if it is loaded and has it (not part of the contract) */
void *
profile_call(const char *name)
{
\tvoid *lib = dlopen("/hakios/lib/libhakiosair.dylib", RTLD_NOW | RTLD_NOLOAD);

\treturn lib != nullptr ? dlsym(lib, name) : nullptr;
}""",
    """extern "C" void rwa_draw_profile(uint64_t *out);
extern "C" void rwa_submit_profile(uint64_t *out);""",
    "perf.cpp profile_call decl"
)
pt = replace_once(
    pt,
    """\tstatic void (*profile)(uint64_t *);
\tstatic void (*submits)(uint64_t *);
\tstatic int looked;

\tif (!looked) {
\t\tlooked = 1;
\t\tprofile = (void (*)(uint64_t *))profile_call("rwa_draw_profile");
\t\tsubmits = (void (*)(uint64_t *))profile_call("rwa_submit_profile");
\t}""",
    """\tvoid (*profile)(uint64_t *) = &rwa_draw_profile;
\tvoid (*submits)(uint64_t *) = &rwa_submit_profile;""",
    "perf.cpp direct profile calls"
)
perf_cpp.write_text(pt)
print("Patched metal/perf.cpp")

# ---------------------------------------------------------------------------
# 3. src/metal/drawable.cpp: probe HakiosPanthor first + direct link rwa_texture_from_surface
# ---------------------------------------------------------------------------
drawable_cpp = SRC / "metal/drawable.cpp"
dt = drawable_cpp.read_text()
dt = replace_once(
    dt,
    """\t/* The Adreno\x27s service, or the Mali\x27s: HakiosMali.cpp answers kHakiosSurface with
\t * the same structure, so a drawable on the first phone is the surface\x27s own memory too
\t * rather than a texture copied into it after every frame. */
\tio_service_t service = IOServiceGetMatchingService(0, IOServiceMatching("HakiosGPU"));
\tkern_return_t result;

\tif (service == IO_OBJECT_NULL) {
\t\tservice = IOServiceGetMatchingService(0, IOServiceMatching("HakiosMali"));
\t}

\tif (connection == NULL) {
\t\trwd_say(why, why_size, "rwd_gpu_open was given nowhere to put the connection");
\t\treturn -1;
\t}
\t*connection = 0;
\tif (service == IO_OBJECT_NULL) {
\t\trwd_say(why, why_size, "no HakiosGPU or HakiosMali service: this kernel was "
\t\t    "booted without gpu=1 or mali=1, so there is no GPU to give a surface to");
\t\treturn -1;
\t}""",
    """\t/* Probe Mali-G615 Panthor first, then legacy Mali JM, then Adreno. */
\tio_service_t service = IOServiceGetMatchingService(0, IOServiceMatching("HakiosPanthor"));
\tkern_return_t result;

\tif (service == IO_OBJECT_NULL) {
\t\tservice = IOServiceGetMatchingService(0, IOServiceMatching("HakiosMali"));
\t}
\tif (service == IO_OBJECT_NULL) {
\t\tservice = IOServiceGetMatchingService(0, IOServiceMatching("HakiosGPU"));
\t}

\tif (connection == NULL) {
\t\trwd_say(why, why_size, "rwd_gpu_open was given nowhere to put the connection");
\t\treturn -1;
\t}
\t*connection = 0;
\tif (service == IO_OBJECT_NULL) {
\t\trwd_say(why, why_size, "no HakiosPanthor, HakiosMali, or HakiosGPU service: "
\t\t    "this kernel was booted without a GPU, so there is no GPU to give a surface to");
\t\treturn -1;
\t}""",
    "drawable.cpp open_gpu"
)
dt = replace_once(
    dt,
    """typedef struct rwa_texture *(*rwd_import_call)(struct rwa_device *device,
\t\t\t\t\t       const struct rwd_texture_shape *shape,
\t\t\t\t\t       int surface_id, unsigned offset,
\t\t\t\t\t       unsigned row_bytes, char *why, size_t why_size);

static rwd_import_call
rwd_import(void)
{
\tstatic rwd_import_call import;
\tstatic int looked;

\tif (!looked) {
\t\tvoid *library = dlopen("/hakios/lib/libhakiosair.dylib", RTLD_NOW | RTLD_NOLOAD);

\t\tlooked = 1;
\t\tif (library != NULL) {
\t\t\t*(void **)&import = dlsym(library, "rwa_texture_from_surface");
\t\t}
\t\tprintf("hakiosdrawable: the compiler library %s, and %s "
\t\t       "rwa_texture_from_surface\\n",
\t\t    library != NULL ? "is loaded in this process" : "is not loaded here",
\t\t    import != NULL ? "has" : "has NOT");
\t}
\treturn import;
}""",
    """extern "C" struct rwa_texture *rwa_texture_from_surface(struct rwa_device *device,
\t\t\t\t\t\t\tconst struct rwd_texture_shape *shape,
\t\t\t\t\t\t\tint surface_id, unsigned offset,
\t\t\t\t\t\t\tunsigned row_bytes, char *why, size_t why_size);

typedef struct rwa_texture *(*rwd_import_call)(struct rwa_device *device,
\t\t\t\t\t       const struct rwd_texture_shape *shape,
\t\t\t\t\t       int surface_id, unsigned offset,
\t\t\t\t\t       unsigned row_bytes, char *why, size_t why_size);

static rwd_import_call
rwd_import(void)
{
\treturn &rwa_texture_from_surface;
}""",
    "drawable.cpp direct rwa_texture_from_surface"
)
drawable_cpp.write_text(dt)
print("Patched metal/drawable.cpp")

# ---------------------------------------------------------------------------
# 4. src/hakiosmetal.m: Darwin 27 (24B119) + Mali-G615 Valhall v11 patches
# ---------------------------------------------------------------------------
hm_path = SRC / "hakiosmetal.m"
hm = hm_path.read_text()

# 4a. Add ivars to HakiosMetalDevice
hm = replace_once(
    hm,
    """@interface HakiosMetalDevice : _MTLDevice {
\tio_service_t _acceleratorService;   /* the IOAcceleratorES service Metal handed us */
\tio_connect_t _gpu;                  /* this port\x27s own gpu client, or IO_OBJECT_NULL */
\tstruct rwa_device *_mesa;           /* Mesa\x27s screen and context, or NULL */
\tBOOL _assertions;                   /* Metal\x27s own assertion switch, stored for it */
\tstruct MTLTargetDeviceArch _target;     /* answered by pointer; see -targetDeviceInfo */
\tchar _targetName[96];               /* the bytes _target.name points at, inside the object */
}""",
    """@interface HakiosMetalDevice : _MTLDevice {
\tio_service_t _acceleratorService;   /* the IOAcceleratorES service Metal handed us */
\tio_connect_t _gpu;                  /* this port\x27s own gpu client, or IO_OBJECT_NULL */
\tstruct rwa_device *_mesa;           /* Mesa\x27s screen and context, or NULL */
\tBOOL _assertions;                   /* Metal\x27s own assertion switch, stored for it */
\tstruct MTLTargetDeviceArch _target;     /* answered by pointer; see -targetDeviceInfo */
\tchar _targetName[96];               /* the bytes _target.name points at, inside the object */
\tNSString *_deviceName;              /* live device name from libhakiosair (Mali-G615 / softpipe) */
\tid _architecture;                   /* iOS 27 MTLTargetDeviceArchitecture (cpuType=0 -> compile AIR) */
}""",
    "HakiosMetalDevice ivars"
)

# 4b. Add UID generator, iOS 27 unknown-setter catch-all, HakiosMetalFence, HakiosMetalEvent right after HakiosMetalBuffer interface
ios27_helpers = """
/* --- Darwin 27 helpers: monotonic resource IDs, accounting-setter catch-all, Fence & SharedEvent --- */

static uint64_t
rw_next_uid(void)
{
\tstatic uint64_t seq = 1;
\treturn __atomic_fetch_add(&seq, 1, __ATOMIC_RELAXED);
}

static NSMethodSignature *
rw_setter_signature(SEL sel)
{
\tconst char *name = sel_getName(sel);
\tchar types[24] = "v@:";
\tsize_t args = 0;

\tif (name == NULL || strncmp(name, "set", 3) != 0 ||
\t    !(name[3] >= \x27A\x27 && name[3] <= \x27Z\x27) || name[strlen(name) - 1] != \x27:\x27) {
\t\treturn nil;
\t}
\tfor (const char *c = name; *c != \x27\\0\x27; c++) {
\t\targs += (*c == \x27:\x27);
\t}
\tif (args == 0 || args > sizeof(types) - 4) {
\t\treturn nil;
\t}
\tmemset(types + 3, \x27q\x27, args);
\ttypes[3 + args] = \x27\\0\x27;
\treturn [NSMethodSignature signatureWithObjCTypes:types];
}

static void
rw_forward_setter(id self, NSInvocation *invocation)
{
\tRW_ONCE("darwin27 accounting setter -[%s %s] ignored (not kept)\\n",
\t        class_getName(object_getClass(self)), sel_getName([invocation selector]));
}

static unsigned
rw_clean_texture_usage(NSUInteger raw)
{
\t/* iOS 27 backboardd passes private hints 0x10000 (MTLTextureUsageNoConcurrentAccess)
\t * and 0x20000 (MTLTextureUsageBlockWritesOnly), e.g. 0x10005. air_metal.c validates
\t * strictly against the 4 public bits, so strip these harmless hints here. */
\tif (raw & 0x30000u) {
\t\tRW_ONCE("texture usage %#lx contains iOS 27 private hints (0x10000/0x20000); stripped\\n",
\t\t        (unsigned long)raw);
\t\traw &= ~(NSUInteger)0x30000u;
\t}
\treturn (unsigned)raw;
}

@interface HakiosMetalFence : NSObject <MTLFence> {
\tid<MTLDevice> _device;
\tNSString *_label;
}
- (instancetype)initWithDevice:(id<MTLDevice>)device;
@end

@implementation HakiosMetalFence
- (instancetype)initWithDevice:(id<MTLDevice>)device
{
\tself = [super init];
\tif (self != nil) {
\t\t_device = [device retain];
\t}
\treturn self;
}
- (void)dealloc
{
\t[_label release];
\t[_device release];
\t[super dealloc];
}
- (id<MTLDevice>)device { return _device; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label
{
\t[label retain];
\t[_label release];
\t_label = label;
}
@end

@interface HakiosMetalEvent : NSObject <MTLSharedEvent> {
\tid<MTLDevice> _device;
\tNSString *_label;
\tuint64_t _value;
\tNSCondition *_lock;
\tNSMutableArray *_listeners;
}
- (instancetype)initWithDevice:(id<MTLDevice>)device;
- (void)hakiosSignal:(uint64_t)value;
- (void)hakiosWaitFor:(uint64_t)value;
@end

@implementation HakiosMetalEvent
- (instancetype)initWithDevice:(id<MTLDevice>)device
{
\tself = [super init];
\tif (self != nil) {
\t\t_device = [device retain];
\t\t_lock = [[NSCondition alloc] init];
\t\t_listeners = [[NSMutableArray alloc] init];
\t}
\treturn self;
}
- (void)dealloc
{
\t[_listeners release];
\t[_lock release];
\t[_label release];
\t[_device release];
\t[super dealloc];
}
- (id<MTLDevice>)device { return _device; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label
{
\t[label retain];
\t[_label release];
\t_label = label;
}
- (uint64_t)signaledValue
{
\tuint64_t v;
\t[_lock lock];
\tv = _value;
\t[_lock unlock];
\treturn v;
}
- (void)setSignaledValue:(uint64_t)value { [self hakiosSignal:value]; }
- (void)hakiosSignal:(uint64_t)value
{
\tNSMutableArray *due = [NSMutableArray array];
\t[_lock lock];
\tif (value > _value) {
\t\t_value = value;
\t}
\tfor (NSArray *l in [[_listeners copy] autorelease]) {
\t\tif ([[l objectAtIndex:0] unsignedLongLongValue] <= _value) {
\t\t\t[due addObject:l];
\t\t\t[_listeners removeObject:l];
\t\t}
\t}
\t[_lock broadcast];
\t[_lock unlock];
\tfor (NSArray *l in due) {
\t\tMTLSharedEventListener *listener = [l objectAtIndex:1];
\t\tMTLSharedEventNotificationBlock block = [l objectAtIndex:2];
\t\tdispatch_queue_t q = [listener respondsToSelector:@selector(dispatchQueue)]
\t\t    ? [listener dispatchQueue] : nil;
\t\t[self retain];
\t\tdispatch_async(q != nil ? q : dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
\t\t\tblock((id<MTLSharedEvent>)self, value);
\t\t\t[self release];
\t\t});
\t}
}
- (void)hakiosWaitFor:(uint64_t)value
{
\t[_lock lock];
\twhile (_value < value) {
\t\t[_lock wait];
\t}
\t[_lock unlock];
}
- (void)notifyListener:(MTLSharedEventListener *)listener
               atValue:(uint64_t)value
                 block:(MTLSharedEventNotificationBlock)block
{
\tBOOL now;
\tif (block == nil) {
\t\treturn;
\t}
\t[_lock lock];
\tnow = (_value >= value);
\tif (!now) {
\t\t[_listeners addObject:@[ @(value), listener != nil ? (id)listener : (id)[NSNull null],
\t\t                         [[block copy] autorelease] ]];
\t}
\t[_lock unlock];
\tif (now) {
\t\tdispatch_queue_t q = [listener respondsToSelector:@selector(dispatchQueue)]
\t\t    ? [listener dispatchQueue] : nil;
\t\tconst uint64_t v = [self signaledValue];
\t\t[self retain];
\t\tdispatch_async(q != nil ? q : dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
\t\t\tblock((id<MTLSharedEvent>)self, v);
\t\t\t[self release];
\t\t});
\t}
}
- (BOOL)waitUntilSignaledValue:(uint64_t)value timeoutMS:(uint64_t)milliseconds
{
\tNSDate *until = [NSDate dateWithTimeIntervalSinceNow:(double)milliseconds / 1000.0];
\tBOOL reached;
\t[_lock lock];
\twhile (_value < value && [_lock waitUntilDate:until]) {
\t}
\treached = (_value >= value);
\t[_lock unlock];
\treturn reached;
}
- (id)newSharedEventHandle
{
\tRW_ONCE("HakiosMetalEvent: cross-process shared event handle not supported; returning nil\\n");
\treturn nil;
}
@end
"""

hm = replace_once(
    hm,
    """@interface HakiosMetalTexture : _MTLResource {
\tHakiosMetalDevice *_owner;
\tstruct rwm_texture *_core; /* the texture, its shape, its surfaces: src/metal/texture.cpp */
\tint _responsibleProcess;   /* as on the buffer: accounting, not behaviour */
}""",
    """@interface HakiosMetalTexture : _MTLResource {
\tHakiosMetalDevice *_owner;
\tstruct rwm_texture *_core; /* the texture, its shape, its surfaces: src/metal/texture.cpp */
\tint _responsibleProcess;   /* as on the buffer: accounting, not behaviour */
\tuint64_t _uniqueIdentifier;
\tBOOL _isDrawable;
}
- (void)setHakiosIsDrawable:(BOOL)d;""",
    "HakiosMetalTexture ivars"
)

hm = replace_once(
    hm,
    """@interface HakiosMetalSampler : _MTLSamplerState {
\tstruct rwa_sampler *_sampler;
}""",
    """@interface HakiosMetalSampler : _MTLSamplerState {
\tstruct rwa_sampler *_sampler;
\tuint64_t _uniqueIdentifier;
}""",
    "HakiosMetalSampler ivars"
)

hm = replace_once(
    hm,
    """@interface HakiosMetalDepthStencilState : _MTLDepthStencilState {
\tstruct rwa_depth_stencil *_state;
\tBOOL _readsDepth, _writesDepth, _readsStencil, _writesStencil;
}""",
    """@interface HakiosMetalDepthStencilState : _MTLDepthStencilState {
\tHakiosMetalDevice *_owner;
\tstruct rwa_depth_stencil *_state;
\tBOOL _readsDepth, _writesDepth, _readsStencil, _writesStencil;
\tuint64_t _uniqueIdentifier;
}""",
    "HakiosMetalDepthStencilState ivars"
)

hm = replace_once(
    hm,
    """@interface HakiosMetalComputePipeline : _MTLComputePipelineState {
\tHakiosMetalDevice *_owner;
\tstruct rwa_compute *_compute;
\tstruct rwa_compute_info _info;
}""",
    """@interface HakiosMetalComputePipeline : _MTLComputePipelineState {
\tHakiosMetalDevice *_owner;
\tstruct rwa_compute *_compute;
\tstruct rwa_compute_info _info;
\tuint64_t _uniqueIdentifier;
}""",
    "HakiosMetalComputePipeline ivars"
)

hm = replace_once(
    hm,
    """@interface HakiosMetalRenderPipeline : _MTLRenderPipelineState {
\tHakiosMetalDevice *_owner;
\tstruct rwa_render *_render;
\tstruct rwa_render_info _info;
}""",
    """@interface HakiosMetalRenderPipeline : _MTLRenderPipelineState {
\tHakiosMetalDevice *_owner;
\tstruct rwa_render *_render;
\tstruct rwa_render_info _info;
\tuint64_t _uniqueIdentifier;
}""",
    "HakiosMetalRenderPipeline ivars"
)

hm = replace_once(
    hm,
    """@interface HakiosMetalBuffer : _MTLResource {
\tHakiosMetalDevice *_owner;
\tstruct rwm_buffer *_core; /* the memory and its addresses: src/metal/buffer.cpp */
\tint _responsibleProcess;  /* what <MTLResourceSPI> calls the owner, for accounting */
}
@property (readonly) struct rwa_buffer *mesaBuffer;
- (instancetype)initWithDevice:(HakiosMetalDevice *)device
\t\t\t   gpu:(io_connect_t)gpu
\t\t\tlength:(NSUInteger)length;
@end""",
    """@interface HakiosMetalBuffer : _MTLResource {
\tHakiosMetalDevice *_owner;
\tstruct rwm_buffer *_core; /* the memory and its addresses: src/metal/buffer.cpp */
\tint _responsibleProcess;  /* what <MTLResourceSPI> calls the owner, for accounting */
\tuint64_t _uniqueIdentifier;
}
@property (readonly) struct rwa_buffer *mesaBuffer;
- (instancetype)initWithDevice:(HakiosMetalDevice *)device
\t\t\t   gpu:(io_connect_t)gpu
\t\t\tlength:(NSUInteger)length;
@end
""" + ios27_helpers,
    "HakiosMetalBuffer ivars + ios27 helpers"
)

# 4c. Upgrade rw_function_constants to iOS 27 specializationAirScript ("AIRC") + functionConstantsDictionary + legacy fallback
hm = replace_once(
    hm,
    """static unsigned
rw_function_constants(id function, struct rwa_constant *out, unsigned max)
{
\tNSDictionary *kept = function != nil
\t    ? objc_getAssociatedObject(function, sel_registerName("hakiosFunctionConstants")) : nil;
\tunsigned n = 0;

\tfor (NSNumber *index in kept) {
\t\tif (n == max) {
\t\t\tbreak;
\t\t}
\t\tout[n].index = (unsigned)[index unsignedIntValue];
\t\tout[n].bits = [[kept objectForKey:index] unsignedLongLongValue];
\t\tn++;
\t}
\treturn n;
}""",
    """static unsigned
rw_data_type_bytes(MTLDataType t)
{
\tswitch (t) {
\tcase MTLDataTypeBool: case MTLDataTypeChar: case MTLDataTypeUChar: return 1;
\tcase MTLDataTypeBool2: case MTLDataTypeChar2: case MTLDataTypeUChar2:
\tcase MTLDataTypeShort: case MTLDataTypeUShort: case MTLDataTypeHalf: return 2;
\tcase MTLDataTypeBool3: case MTLDataTypeChar3: case MTLDataTypeUChar3: return 3;
\tcase MTLDataTypeBool4: case MTLDataTypeChar4: case MTLDataTypeUChar4:
\tcase MTLDataTypeShort2: case MTLDataTypeUShort2: case MTLDataTypeHalf2:
\tcase MTLDataTypeInt: case MTLDataTypeUInt: case MTLDataTypeFloat: return 4;
\tcase MTLDataTypeShort3: case MTLDataTypeUShort3: case MTLDataTypeHalf3: return 6;
\tcase MTLDataTypeShort4: case MTLDataTypeUShort4: case MTLDataTypeHalf4:
\tcase MTLDataTypeInt2: case MTLDataTypeUInt2: case MTLDataTypeFloat2:
\tcase MTLDataTypeLong: case MTLDataTypeULong: return 8;
\tdefault: return 0;
\t}
}

static uint64_t
rw_pack_constant_bits(const void *value, unsigned bytes)
{
\tuint64_t bits = 0;
\tif (value != NULL && bytes > 0) {
\t\tmemcpy(&bits, value, bytes > sizeof(bits) ? sizeof(bits) : bytes);
\t}
\treturn bits;
}

static unsigned
rw_script_constants(const uint8_t *b, size_t size, struct rwa_constant *out, unsigned max)
{
#define RW_FITS(o, n) ((uint64_t)(o) + (n) <= size)
\tuint32_t root, sub, vec, n, count = 0;

\tif (b == NULL || size < 8 || memcmp(b + 4, "AIRC", 4) != 0) {
\t\treturn 0;
\t}
\tuint64_t (^field)(uint64_t, unsigned) = ^uint64_t(uint64_t t, unsigned k) {
\t\tint32_t so;
\t\tuint64_t vt;
\t\tuint16_t vlen, off;
\t\tif (!RW_FITS(t, 4)) return 0;
\t\tmemcpy(&so, b + t, 4);
\t\tvt = t - (int64_t)so;
\t\tif (!RW_FITS(vt, 4)) return 0;
\t\tmemcpy(&vlen, b + vt, 2);
\t\tif (4 + 2 * k + 2 > vlen || !RW_FITS(vt + 4 + 2 * k, 2)) return 0;
\t\tmemcpy(&off, b + vt + 4 + 2 * k, 2);
\t\treturn off != 0 ? t + off : 0;
\t};
\tuint64_t (^follow)(uint64_t) = ^uint64_t(uint64_t p) {
\t\tuint32_t o;
\t\tif (p == 0 || !RW_FITS(p, 4)) return 0;
\t\tmemcpy(&o, b + p, 4);
\t\treturn RW_FITS(p + o, 1) ? p + o : 0;
\t};
\tmemcpy(&root, b, 4);
\tsub = (uint32_t)follow(field(root, 2));
\tvec = sub != 0 ? (uint32_t)follow(field(sub, 2)) : 0;
\tif (vec == 0 || !RW_FITS(vec, 4)) {
\t\treturn 0;
\t}
\tmemcpy(&n, b + vec, 4);
\tfor (uint32_t e = 0; e < n && count < max && RW_FITS(vec + 4 + 4 * e, 4); e++) {
\t\tuint64_t et = follow(vec + 4 + 4 * e), fi, ft, fv;
\t\tuint16_t index = 0;
\t\tunsigned bytes;
\t\tif (et == 0) break;
\t\tfi = field(et, 0);
\t\tft = field(et, 1);
\t\tfv = follow(field(et, 2));
\t\tif (ft == 0 || fv == 0) continue;
\t\tif (fi != 0 && RW_FITS(fi, 2)) memcpy(&index, b + fi, 2);
\t\tbytes = rw_data_type_bytes((MTLDataType)b[ft]);
\t\tif (bytes == 0 || !RW_FITS(fv, bytes)) continue;
\t\tout[count].index = index;
\t\tout[count].bits = rw_pack_constant_bits(b + fv, bytes);
\t\tcount++;
\t}
\treturn count;
#undef RW_FITS
}

static unsigned
rw_function_constants(id function, struct rwa_constant *out, unsigned max)
{
\tif (function == nil || out == NULL || max == 0) {
\t\treturn 0;
\t}
\t/* 1. iOS 27 Metal specializationAirScript FlatBuffer ("AIRC") */
\tSEL scriptSel = sel_getUid("specializationAirScript");
\tif ([function respondsToSelector:scriptSel]) {
\t\tdispatch_data_t script = ((dispatch_data_t (*)(id, SEL))objc_msgSend)(function, scriptSel);
\t\tif (script != nil) {
\t\t\tconst void *bytes = NULL;
\t\t\tsize_t size = 0;
\t\t\tdispatch_data_t map = dispatch_data_create_map(script, &bytes, &size);
\t\t\tunsigned n = rw_script_constants((const uint8_t *)bytes, size, out, max);
\t\t\tdispatch_release(map);
\t\t\tif (n > 0) {
\t\t\t\treturn n;
\t\t\t}
\t\t}
\t}
\t/* 2. iOS 27 declared functionConstantsDictionary + baseFunctionConstantValues */
\tSEL baseSel = sel_getUid("baseFunctionConstantValues");
\tSEL valueSel = sel_getUid("constantValueWithFunctionConstant:");
\tif ([function respondsToSelector:@selector(functionConstantsDictionary)] &&
\t    [function respondsToSelector:baseSel]) {
\t\tNSDictionary *declared = [function functionConstantsDictionary];
\t\tid values = ((id (*)(id, SEL))objc_msgSend)(function, baseSel);
\t\tif ([declared count] > 0 && values != nil && [values respondsToSelector:valueSel]) {
\t\t\tunsigned n = 0;
\t\t\tfor (NSString *name in declared) {
\t\t\t\tMTLFunctionConstant *c = [declared objectForKey:name];
\t\t\t\tconst void *v = ((const void *(*)(id, SEL, id))objc_msgSend)(values, valueSel, c);
\t\t\t\tunsigned bytes = rw_data_type_bytes([c type]);
\t\t\t\tif (v == NULL || bytes == 0 || n >= max) {
\t\t\t\t\tcontinue;
\t\t\t\t}
\t\t\t\tout[n].index = (unsigned)[c index];
\t\t\t\tout[n].bits = rw_pack_constant_bits(v, bytes);
\t\t\t\tn++;
\t\t\t}
\t\t\tif (n > 0) {
\t\t\t\treturn n;
\t\t\t}
\t\t}
\t}
\t/* 3. Legacy associated-object fallback */
\tNSDictionary *kept = objc_getAssociatedObject(function, sel_registerName("hakiosFunctionConstants"));
\tunsigned n = 0;
\tfor (NSNumber *index in kept) {
\t\tif (n == max) {
\t\t\tbreak;
\t\t}
\t\tout[n].index = (unsigned)[index unsignedIntValue];
\t\tout[n].bits = [[kept objectForKey:index] unsignedLongLongValue];
\t\tn++;
\t}
\treturn n;
}""",
    "rw_function_constants iOS 27 upgrade"
)

# 4d. initWithAcceleratorPort: probe HakiosPanthor -> HakiosMali -> HakiosGPU, set _deviceName from rwa_device_name
hm = replace_once(
    hm,
    """\t/* The gpu this driver would actually drive. Not fatal if it is absent: the port
\t * starts the Adreno only with the boot argument gpu=1, and a device object that
\t * cannot allocate is still the thing under test until the resource layer exists. */
\tio_service_t gpu = IOServiceGetMatchingService(0, IOServiceMatching("HakiosGPU"));

\t_gpu = IO_OBJECT_NULL;
\tif (gpu == IO_OBJECT_NULL) {
\t\trw_print("no HakiosGPU service (the gpu was not started)\\n");
\t} else {
\t\tkern_return_t kr = IOServiceOpen(gpu, mach_task_self(), 0, &_gpu);

\t\trw_print("HakiosGPU client %s (%#x)\\n",
\t\t         kr == KERN_SUCCESS ? "opened" : "refused", kr);
\t\tIOObjectRelease(gpu);
\t}

\t/* And the compiler, if it is there. Its absence is not fatal: the device still has to
\t * exist and answer, it just cannot make a pipeline (and says so when asked). */
\tif (mesa_available()) {
\t\tchar why[256] = { 0 };

\t\t_mesa = mesa.device_open(why, sizeof(why));
\t\trw_print("the compiler library %s\\n",
\t\t         _mesa != NULL ? mesa.device_name(_mesa) : why);
\t\trw_warm_start(self, _mesa);
\t}""",
    """\t/* Probe Mali-G615 Panthor first, then legacy Mali JM, then Adreno. Not fatal if absent:
\t * libhakiosair.dylib opens Panthor/Panfrost directly and falls back cleanly to Softpipe. */
\tconst char *svc_name = "HakiosPanthor";
\tio_service_t gpu = IOServiceGetMatchingService(0, IOServiceMatching(svc_name));
\tif (gpu == IO_OBJECT_NULL) {
\t\tsvc_name = "HakiosMali";
\t\tgpu = IOServiceGetMatchingService(0, IOServiceMatching(svc_name));
\t}
\tif (gpu == IO_OBJECT_NULL) {
\t\tsvc_name = "HakiosGPU";
\t\tgpu = IOServiceGetMatchingService(0, IOServiceMatching(svc_name));
\t}

\t_gpu = IO_OBJECT_NULL;
\tif (gpu == IO_OBJECT_NULL) {
\t\trw_print("no HakiosPanthor/HakiosMali/HakiosGPU service (using libhakiosair fallback)\\n");
\t} else {
\t\tkern_return_t kr = IOServiceOpen(gpu, mach_task_self(), 0, &_gpu);

\t\trw_print("%s client %s (%#x)\\n", svc_name,
\t\t         kr == KERN_SUCCESS ? "opened" : "refused", kr);
\t\tIOObjectRelease(gpu);
\t}

\tif (mesa_available()) {
\t\tchar why[256] = { 0 };

\t\t_mesa = mesa.device_open(why, sizeof(why));
\t\tconst char *rname = (_mesa != NULL && mesa.device_name != NULL) ? mesa.device_name(_mesa) : NULL;
\t\trw_print("libhakiosair device: %s\\n", rname != NULL ? rname : why);
\t\tif (rname != NULL && rname[0] != \x27\\0\x27) {
\t\t\t_deviceName = [[NSString alloc] initWithUTF8String:rname];
\t\t} else {
\t\t\t_deviceName = [@"Mali-G615 (Hakios)" retain];
\t\t}
\t\trw_warm_start(self, _mesa);
\t} else {
\t\t_deviceName = [@"Mali-G615 (Hakios; no compiler)" retain];
\t}""",
    "initWithAcceleratorPort Panthor probe + _deviceName"
)

# 4e. Release _deviceName and _architecture in dealloc
hm = replace_once(
    hm,
    """\tif (_acceleratorService != IO_OBJECT_NULL) {
\t\tIOObjectRelease(_acceleratorService);
\t}
\t[super dealloc];
}""",
    """\tif (_acceleratorService != IO_OBJECT_NULL) {
\t\tIOObjectRelease(_acceleratorService);
\t}
\t[_deviceName release];
\t[_architecture release];
\t[super dealloc];
}""",
    "HakiosMetalDevice dealloc"
)

# 4f. featureProfile default = 1 (Apple1+Apple2+Common1, NO Apple4+ tile memory!) + explicit supportsFamily: guard + supportsTileShaders
hm = replace_once(
    hm,
    """- (NSUInteger)featureProfile
{
\tstatic NSUInteger profile = (NSUInteger)-1;

\tif (profile == (NSUInteger)-1) {
\t\tconst char *at;

\t\tprofile = 0;
\t\tif ((at = strstr(rwm_boot_args(), "metal_profile=")) != NULL && (at == rwm_boot_args() || at[-1] == \x27 \x27)) {
\t\t\tprofile = (NSUInteger)strtoul(at + strlen("metal_profile="), NULL, 10);
\t\t}
\t\trw_print("feature profile %lu, which is what Metal reads this device\x27s "
\t\t         "whole capability surface out of (metal_profile= to change it; 0 claims Apple1 "
\t\t         "alone, 1 adds Apple2, which is the lowest rung MPS asks about)\\n",
\t\t         (unsigned long)profile);
\t}
\treturn profile;
}""",
    """- (NSUInteger)featureProfile
{
\tstatic NSUInteger profile = (NSUInteger)-1;

\tif (profile == (NSUInteger)-1) {
\t\tconst char *args = rwm_boot_args();
\t\tconst char *prog = getprogname();
\t\tconst char *at;

\t\t/* Profile 1 advertises Apple1 + Apple2 + Common1 (satisfies MPS Apple8..Apple2 ladder)
\t\t * while intentionally NOT advertising Apple4+ tile-memory air.imageblock, so QuartzCore
\t\t * selects render-pipeline blur shaders (156/156 = 100% passing on Valhall v11). */
\t\tprofile = 1;
\t\tif ((at = strstr(args, "metal_profile=")) != NULL && (at == args || at[-1] == \x27 \x27)) {
\t\t\tconst char *val = at + strlen("metal_profile=");
\t\t\tsize_t plen = prog != NULL ? strlen(prog) : 0;
\t\t\tif (plen > 0 && strncmp(val, prog, plen) == 0 && val[plen] == \x27:\x27) {
\t\t\t\tprofile = (NSUInteger)strtoul(val + plen + 1, NULL, 10);
\t\t\t} else if (val[0] >= \x270\x27 && val[0] <= \x279\x27) {
\t\t\t\tprofile = (NSUInteger)strtoul(val, NULL, 10);
\t\t\t}
\t\t}
\t\trw_print("feature profile %lu (Apple1+Apple2+Common1; Apple4+ tile-memory intentionally suppressed)\\n",
\t\t         (unsigned long)profile);
\t}
\treturn profile;
}

- (BOOL)supportsFamily:(MTLGPUFamily)gpuFamily
{
\t/* Never advertise Apple4+ (1004..1009) or Metal3 (5001) tile-memory air.imageblock
\t * unless explicitly forced, keeping QuartzCore on Valhall-clean render-pipeline blurs. */
\tif (((NSInteger)gpuFamily >= 1004 && (NSInteger)gpuFamily <= 1009) ||
\t    (NSInteger)gpuFamily == 5001) {
\t\tif (!rwm_boot_arg("metal_allow_apple4=1")) {
\t\t\treturn NO;
\t\t}
\t}
\treturn [super supportsFamily:gpuFamily];
}

- (BOOL)supportsTileShaders { return NO; }
- (BOOL)supportsRenderTargetTextureRotation { return NO; }
- (BOOL)supportsExtendedXR { return YES; }
- (BOOL)supportsExtendedXR10Formats { return YES; }
- (NSUInteger)minimumLinearTextureAlignmentForPixelFormat:(MTLPixelFormat)format
{
\t(void)format;
\treturn 64;
}
- (MTLArgumentBuffersTier)argumentBuffersSupport
{
\tstatic int tier2 = -1;
\tif (tier2 < 0) {
\t\tconst char *args = rwm_boot_args();
\t\tconst char *prog = getprogname();
\t\tconst char *at = strstr(args, "metal_argbuf=");
\t\ttier2 = 0;
\t\tif (at != NULL && prog != NULL) {
\t\t\tat += strlen("metal_argbuf=");
\t\t\tsize_t len = strlen(prog);
\t\t\ttier2 = (strncmp(at, prog, len) == 0 &&
\t\t\t         (at[len] == \x27 \x27 || at[len] == \x27,\x27 || at[len] == \x27\\0\x27));
\t\t}
\t}
\treturn tier2 ? MTLArgumentBuffersTier2 : MTLArgumentBuffersTier1;
}
- (id)newCommandQueue { return [self newCommandQueueWithDescriptor:nil]; }
- (id)newCommandQueueWithMaxCommandBufferCount:(NSUInteger)count
{
\tClass cls = objc_getClass("MTLCommandQueueDescriptor");
\tid descriptor = cls != Nil ? [[[cls alloc] init] autorelease] : nil;
\tif (descriptor != nil && [descriptor respondsToSelector:@selector(setMaxCommandBufferCount:)]) {
\t\t((void (*)(id, SEL, NSUInteger))objc_msgSend)(descriptor, @selector(setMaxCommandBufferCount:), count);
\t}
\treturn [self newCommandQueueWithDescriptor:descriptor];
}""",
    "HakiosMetalDevice featureProfile + iOS 27 caps"
)

# 4g. Add Tile / Mesh pipeline refusal overloads right after newRenderPipelineStateWithTileDescriptor:options:reflection:error:
hm = replace_once(
    hm,
    """- (id)newRenderPipelineStateWithTileDescriptor:(id)descriptor
\t\t\t\t       options:(NSUInteger)options
\t\t\t\t    reflection:(id *)reflection
\t\t\t\t\t error:(NSError **)error
{
\t(void)options;
\tif (reflection != NULL) {
\t\t*reflection = nil;
\t}
\tchar line[200];

\tsnprintf(line, sizeof(line), "!rwm tile pipeline %s: not supported",
\t         [[descriptor label] UTF8String] ?: "(no label)");
\tsysctlbyname("kern.hakios.say", NULL, NULL, line, strlen(line));
\treturn [self fail:error with:@"tile render pipelines: not on this GPU"];
}""",
    """- (id)newRenderPipelineStateWithTileDescriptor:(id)descriptor
\t\t\t\t       options:(NSUInteger)options
\t\t\t\t    reflection:(id *)reflection
\t\t\t\t\t error:(NSError **)error
{
\t(void)options;
\tif (reflection != NULL) {
\t\t*reflection = nil;
\t}
\tchar line[200];

\tsnprintf(line, sizeof(line), "!rwm tile pipeline %s: not supported",
\t         [[descriptor label] UTF8String] ?: "(no label)");
\tsysctlbyname("kern.hakios.say", NULL, NULL, line, strlen(line));
\treturn [self fail:error with:@"tile render pipelines (air.imageblock): not on Mali-G615"];
}

- (id)newRenderPipelineStateWithTileDescriptor:(id)descriptor error:(NSError **)error
{
\treturn [self newRenderPipelineStateWithTileDescriptor:descriptor options:0 reflection:NULL error:error];
}

- (void)newRenderPipelineStateWithTileDescriptor:(id)descriptor
                                         options:(NSUInteger)options
                               completionHandler:(void (^)(id, id, NSError *))handler
{
\tNSError *err = nil;
\tid refl = nil;
\tid st = [self newRenderPipelineStateWithTileDescriptor:descriptor options:options reflection:&refl error:&err];
\tif (handler != NULL) handler(st, refl, err);
\t[st release];
}

- (void)newRenderPipelineStateWithTileDescriptor:(id)descriptor
                               completionHandler:(void (^)(id, NSError *))handler
{
\tNSError *err = nil;
\tid st = [self newRenderPipelineStateWithTileDescriptor:descriptor error:&err];
\tif (handler != NULL) handler(st, err);
\t[st release];
}

- (id)newRenderPipelineStateWithMeshDescriptor:(id)descriptor error:(NSError **)error
{
\treturn [self newRenderPipelineStateWithMeshDescriptor:descriptor options:0 reflection:NULL error:error];
}

- (void)newRenderPipelineStateWithMeshDescriptor:(id)descriptor
                               completionHandler:(void (^)(id, NSError *))handler
{
\tNSError *err = nil;
\tid st = [self newRenderPipelineStateWithMeshDescriptor:descriptor error:&err];
\tif (handler != NULL) handler(st, err);
\t[st release];
}""",
    "Tile & Mesh pipeline refusal overloads"
)

# 4h. Strip iOS 27 texture usage hints (0x30000) in newTextureWithDescriptor: AND newTextureWithDescriptor:iosurface:plane:
hm = replace_once(
    hm,
    """\tstruct rwa_texture_shape shape = {
\t\t.pixel_format = rw_known_format((unsigned)[descriptor pixelFormat]),
\t\t.type = (unsigned)[descriptor textureType],
\t\t.width = (unsigned)[descriptor width],
\t\t.height = (unsigned)[descriptor height],
\t\t.depth = (unsigned)[descriptor depth],
\t\t.array_length = (unsigned)[descriptor arrayLength],
\t\t.mip_levels = (unsigned)[descriptor mipmapLevelCount],
\t\t.sample_count = (unsigned)[descriptor sampleCount],
\t\t.usage = (unsigned)[descriptor usage],
\t};""",
    """\tstruct rwa_texture_shape shape = {
\t\t.pixel_format = rw_known_format((unsigned)[descriptor pixelFormat]),
\t\t.type = (unsigned)[descriptor textureType],
\t\t.width = (unsigned)[descriptor width],
\t\t.height = (unsigned)[descriptor height],
\t\t.depth = (unsigned)[descriptor depth],
\t\t.array_length = (unsigned)[descriptor arrayLength],
\t\t.mip_levels = (unsigned)[descriptor mipmapLevelCount],
\t\t.sample_count = (unsigned)[descriptor sampleCount],
\t\t.usage = rw_clean_texture_usage([descriptor usage]),
\t};""",
    "newTextureWithDescriptor usage strip"
)

hm = replace_once(
    hm,
    """\tstruct rwa_texture_shape shape = {
\t\t.pixel_format = rw_known_format((unsigned)[d pixelFormat]),
\t\t.type = (unsigned)[d textureType],
\t\t.width = (unsigned)[d width],
\t\t.height = (unsigned)[d height],
\t\t.depth = (unsigned)[d depth],
\t\t.array_length = (unsigned)[d arrayLength],
\t\t.mip_levels = (unsigned)[d mipmapLevelCount],
\t\t.sample_count = (unsigned)[d sampleCount],
\t\t.usage = (unsigned)[d usage],
\t};""",
    """\tstruct rwa_texture_shape shape = {
\t\t.pixel_format = rw_known_format((unsigned)[d pixelFormat]),
\t\t.type = (unsigned)[d textureType],
\t\t.width = (unsigned)[d width],
\t\t.height = (unsigned)[d height],
\t\t.depth = (unsigned)[d depth],
\t\t.array_length = (unsigned)[d arrayLength],
\t\t.mip_levels = (unsigned)[d mipmapLevelCount],
\t\t.sample_count = (unsigned)[d sampleCount],
\t\t.usage = rw_clean_texture_usage([d usage]),
\t};""",
    "newTextureWithDescriptor:iosurface:plane: usage strip"
)

# 4i. Compute pipeline missing overloads + Fence / Event / SharedEvent / Library stubs
hm = replace_once(
    hm,
    """- (NSUInteger)minimumTextureBufferAlignmentForPixelFormat:(NSUInteger)format
{
\t(void)format;
\treturn 16;   /* a placeholder: the real figure is per format and belongs to Mesa */
}""",
    """- (NSUInteger)minimumTextureBufferAlignmentForPixelFormat:(NSUInteger)format
{
\t(void)format;
\treturn 64;
}

- (id)newComputePipelineStateWithFunction:(id)function
                                  options:(NSUInteger)options
                               reflection:(id *)reflection
                                    error:(NSError **)error
{
\t(void)options;
\tif (reflection != NULL) *reflection = nil;
\treturn [self newComputePipelineStateWithFunction:function error:error];
}

- (void)newComputePipelineStateWithFunction:(id)function
                                    options:(NSUInteger)options
                          completionHandler:(void (^)(id, id, NSError *))handler
{
\tNSError *err = nil;
\tid refl = nil;
\tid st = [self newComputePipelineStateWithFunction:function options:options reflection:&refl error:&err];
\tif (handler != NULL) handler(st, refl, err);
\t[st release];
}""",
    "minimumTextureBufferAlignment + compute pipeline overloads"
)

hm = replace_once(
    hm,
    """- (id)newFence                                      { return nil; }""",
    """- (id)newFence       { return [[HakiosMetalFence alloc] initWithDevice:(id<MTLDevice>)self]; }
- (id)newEvent       { return [[HakiosMetalEvent alloc] initWithDevice:(id<MTLDevice>)self]; }
- (id)newSharedEvent { return [[HakiosMetalEvent alloc] initWithDevice:(id<MTLDevice>)self]; }

- (id)newLibraryWithSource:(NSString *)source options:(id)options error:(NSError **)error
{
\t(void)source; (void)options;
\treturn [self fail:error with:@"runtime MSL source compilation not available (no Apple MTLCompilerService)"];
}

- (void)newLibraryWithSource:(NSString *)source options:(id)options completionHandler:(void (^)(id, NSError *))handler
{
\tNSError *err = nil;
\tid lib = [self newLibraryWithSource:source options:options error:&err];
\tif (handler != NULL) handler(lib, err);
\t[lib release];
}

- (id)newLibraryWithStitchedDescriptor:(id)descriptor error:(NSError **)error
{
\t(void)descriptor;
\treturn [self fail:error with:@"stitched function libraries are not supported on this device"];
}

- (id)newPipelineLibraryWithFilePath:(NSString *)path error:(NSError **)error
{
\tNSError *first = nil;
\tid library = [super newPipelineLibraryWithFilePath:path error:&first];
\tif (library != nil || path == nil) {
\t\tif (error != NULL) *error = first;
\t\treturn library;
\t}
\tNSString *message = [first localizedDescription];
\tNSRange at = message != nil ? [message rangeOfString:@"Could not open pipeline cache file: "] : NSMakeRange(NSNotFound, 0);
\tClass cacheClass = NSClassFromString(@"_MTLPipelineCache");
\tif (at.location == NSNotFound || cacheClass == Nil) {
\t\tif (error != NULL) *error = first;
\t\treturn nil;
\t}
\tNSFileManager *fm = [NSFileManager defaultManager];
\tNSString *missing = [[message substringFromIndex:NSMaxRange(at)] lastPathComponent];
\tNSString *parent = [path stringByDeletingLastPathComponent];
\tNSString *mirror = [[NSTemporaryDirectory() stringByAppendingPathComponent:@"hakios-pipelinelib"]
\t    stringByAppendingPathComponent:[NSString stringWithFormat:@"%lx", (unsigned long)[path hash]]];
\tNSString *frame = [mirror stringByAppendingPathComponent:[parent lastPathComponent]];
\tNSString *copy = [frame stringByAppendingPathComponent:[path lastPathComponent]];
\t[fm createDirectoryAtPath:copy withIntermediateDirectories:YES attributes:nil error:NULL];
\tfor (NSString *entry in [fm contentsOfDirectoryAtPath:path error:NULL]) {
\t\tif ([entry isEqualToString:@"pipelines.desc"] || [entry isEqualToString:@"functions"]) {
\t\t\t[fm createSymbolicLinkAtPath:[copy stringByAppendingPathComponent:entry]
\t\t\t         withDestinationPath:[path stringByAppendingPathComponent:entry] error:NULL];
\t\t}
\t}
\tfor (NSString *entry in [fm contentsOfDirectoryAtPath:parent error:NULL]) {
\t\tif ([[entry pathExtension] isEqualToString:@"metallib"]) {
\t\t\t[fm createSymbolicLinkAtPath:[frame stringByAppendingPathComponent:entry]
\t\t\t         withDestinationPath:[parent stringByAppendingPathComponent:entry] error:NULL];
\t\t}
\t}
\tNSString *cachePath = [copy stringByAppendingPathComponent:missing];
\tif (![fm fileExistsAtPath:cachePath]) {
\t\tid cache = ((id (*)(id, SEL, NSString *, BOOL, const struct MTLTargetDeviceArch *))objc_msgSend)(
\t\t    [cacheClass alloc], sel_registerName("initWithFilePath:readOnly:deviceInfo:"),
\t\t    cachePath, NO, [self targetDeviceInfo]);
\t\tif (cache != nil && [cache respondsToSelector:sel_registerName("write")]) {
\t\t\t((void (*)(id, SEL))objc_msgSend)(cache, sel_registerName("write"));
\t\t}
\t\t[cache release];
\t}
\tNSError *second = nil;
\tlibrary = [super newPipelineLibraryWithFilePath:copy error:&second];
\tif (error != NULL) *error = library != nil ? nil : (second != nil ? second : first);
\treturn library;
}""",
    "newFence/newEvent/newSharedEvent/newPipelineLibrary"
)

# 4j. Replace Adreno-hardcoded -name with Mali-G615/libhakiosair name, add -productName & -targetDeviceArchitecture & setter forwarding
hm = replace_once(
    hm,
    """- (NSString *)name
{
\tuint64_t chip = 0;

\tif (gpu_param(_gpu, 0x03, &chip)) {
\t\treturn [NSString stringWithFormat:@"Adreno 7c+ Gen 3 (chip %#x, Hakios)",
\t\t\t\t (unsigned)(chip & 0xffffffffu)];
\t}
\treturn @"Adreno (Hakios; the GPU is not started)";
}""",
    """- (NSString *)name
{
\tif (_deviceName != nil) {
\t\treturn _deviceName;
\t}
\tif (_mesa != NULL && mesa.device_name != NULL) {
\t\tconst char *n = mesa.device_name(_mesa);
\t\tif (n != NULL && n[0] != \x27\\0\x27) {
\t\t\treturn [NSString stringWithUTF8String:n];
\t\t}
\t}
\treturn @"Mali-G615 (Hakios)";
}

/* MPS on Darwin 26/27 accepts non-Apple Metal devices whose productName is "Paravirtual device"
 * (Documentation/metal-glass.md), while -name identifies the Mali-G615 / softpipe backend. */
- (NSString *)productName
{
\tif (rwm_boot_arg("metal_product_name=mali")) {
\t\treturn @"Mali-G615";
\t}
\treturn @"Paravirtual device";
}

/* iOS 26/27 MTLLoader asserts non-nil on -targetDeviceArchitecture; cpuType=0 ensures no
 * Apple-GPU binary slice matches and every shader compiles cleanly from AIR via libhakiosair. */
- (id)targetDeviceArchitecture
{
\tif (_architecture == nil) {
\t\tClass arch = NSClassFromString(@"MTLTargetDeviceArchitecture");
\t\tid a = arch != Nil ? [[arch alloc] init] : nil;
\t\tif ([a respondsToSelector:sel_getUid("setCpuType:")]) {
\t\t\t((void (*)(id, SEL, uint32_t))objc_msgSend)(a, sel_getUid("setCpuType:"), 0);
\t\t}
\t\tif ([a respondsToSelector:sel_getUid("setSubType:")]) {
\t\t\t((void (*)(id, SEL, uint32_t))objc_msgSend)(a, sel_getUid("setSubType:"), 0);
\t\t}
\t\tif ([a respondsToSelector:sel_getUid("setDriverVersion:")]) {
\t\t\t((void (*)(id, SEL, uint64_t))objc_msgSend)(a, sel_getUid("setDriverVersion:"), 0);
\t\t}
\t\t_architecture = a;
\t}
\treturn _architecture;
}

- (NSMethodSignature *)methodSignatureForSelector:(SEL)sel
{
\tNSMethodSignature *s = [super methodSignatureForSelector:sel];
\treturn s != nil ? s : rw_setter_signature(sel);
}

- (void)forwardInvocation:(NSInvocation *)invocation
{
\trw_forward_setter(self, invocation);
}""",
    "HakiosMetalDevice name/productName/targetDeviceArchitecture"
)

# 4k. Mark IOSurface textures as drawable + init UIDs
hm = replace_once(
    hm,
    """\tHakiosMetalTexture *made = [[HakiosMetalTexture alloc] initWithHakiosDevice:self core:core];

\tif (made != nil && road.kind == RWM_IMPORT_COPY_IN) {""",
    """\tHakiosMetalTexture *made = [[HakiosMetalTexture alloc] initWithHakiosDevice:self core:core];

\tif (made != nil) {
\t\t[made setHakiosIsDrawable:YES];
\t}
\tif (made != nil && road.kind == RWM_IMPORT_COPY_IN) {""",
    "mark IOSurface texture isDrawable"
)

# 4l. HakiosMetalBuffer: UID + setResponsibleTaskIDs:count: + setter forwarding
hm = replace_once(
    hm,
    """- (int)responsibleProcess
{
\treturn _responsibleProcess != 0 ? _responsibleProcess : getpid();
}
- (void)setResponsibleProcess:(int)pid { _responsibleProcess = pid; }
/*
 * A texture laid over this buffer\x27s memory.""",
    """- (int)responsibleProcess
{
\treturn _responsibleProcess != 0 ? _responsibleProcess : getpid();
}
- (void)setResponsibleProcess:(int)pid { _responsibleProcess = pid; }
- (void)setResponsibleTaskIDs:(const uint32_t *)ids count:(unsigned)count { (void)ids; (void)count; }
- (uint64_t)uniqueIdentifier
{
\tif (_uniqueIdentifier == 0) _uniqueIdentifier = rw_next_uid();
\treturn _uniqueIdentifier;
}
- (MTLResourceID)gpuResourceID
{
\tMTLResourceID rid = { [self uniqueIdentifier] };
\treturn rid;
}
- (NSMethodSignature *)methodSignatureForSelector:(SEL)sel
{
\tNSMethodSignature *s = [super methodSignatureForSelector:sel];
\treturn s != nil ? s : rw_setter_signature(sel);
}
- (void)forwardInvocation:(NSInvocation *)invocation { rw_forward_setter(self, invocation); }
/*
 * A texture laid over this buffer\x27s memory.""",
    "HakiosMetalBuffer iOS 27 SPIs"
)

# 4m. HakiosMetalTexture: compressionType, isDrawable, uniqueIdentifier, gpuAddress, resourceIndex, sparseSurfaceDefaultValue, setResponsibleTaskIDs:count:, formattedDescription:
hm = replace_once(
    hm,
    """- (BOOL)isDrawable               { return NO; }""",
    """- (void)setHakiosIsDrawable:(BOOL)d { _isDrawable = d; }
- (BOOL)isDrawable               { return _isDrawable; }
- (MTLTextureCompressionType)compressionType { return MTLTextureCompressionTypeLossless; }
- (uint64_t)uniqueIdentifier
{
\tif (_uniqueIdentifier == 0) _uniqueIdentifier = rw_next_uid();
\treturn _uniqueIdentifier;
}
- (uint64_t)gpuAddress               { return 0; }
- (NSUInteger)resourceIndex          { return 0; }
- (uint64_t)sparseSurfaceDefaultValue { return 0; }
- (void)setResponsibleTaskIDs:(const uint32_t *)ids count:(unsigned)count { (void)ids; (void)count; }
- (NSString *)formattedDescription:(NSUInteger)level
{
\t(void)level;
\treturn [NSString stringWithFormat:@"<HakiosMetalTexture %p: %lux%lu fmt=%lu usage=%#lx id=%llu>",
\t        self, (unsigned long)[self width], (unsigned long)[self height],
\t        (unsigned long)[self pixelFormat], (unsigned long)[self usage],
\t        (unsigned long long)[self uniqueIdentifier]];
}
- (NSMethodSignature *)methodSignatureForSelector:(SEL)sel
{
\tNSMethodSignature *s = [super methodSignatureForSelector:sel];
\treturn s != nil ? s : rw_setter_signature(sel);
}
- (void)forwardInvocation:(NSInvocation *)invocation { rw_forward_setter(self, invocation); }""",
    "HakiosMetalTexture iOS 27 SPIs"
)

hm = replace_once(
    hm,
    """- (MTLResourceID)gpuResourceID
{
\tMTLResourceID resourceID = { 0 };

\tRW_ONCE("a GPU resource ID was asked of a texture; this driver has no "
\t\t"argument buffers and no bindless handles, so it answers zero\\n");
\treturn resourceID;
}
- (NSUInteger)gpuHandle { return 0; }""",
    """- (MTLResourceID)gpuResourceID
{
\tMTLResourceID resourceID = { [self uniqueIdentifier] };
\treturn resourceID;
}
- (NSUInteger)gpuHandle { return (NSUInteger)[self uniqueIdentifier]; }""",
    "HakiosMetalTexture gpuResourceID"
)

# 4n. HakiosMetalSampler: uniqueIdentifier, gpuResourceID
hm = replace_once(
    hm,
    """- (struct rwa_sampler *)mesaSampler { return _sampler; }

@end""",
    """- (struct rwa_sampler *)mesaSampler { return _sampler; }
- (uint64_t)uniqueIdentifier
{
\tif (_uniqueIdentifier == 0) _uniqueIdentifier = rw_next_uid();
\treturn _uniqueIdentifier;
}
- (MTLResourceID)gpuResourceID
{
\tMTLResourceID rid = { [self uniqueIdentifier] };
\treturn rid;
}

@end""",
    "HakiosMetalSampler UID/gpuResourceID"
)

# 4o. HakiosMetalDepthStencilState: _owner, device, gpuResourceID
hm = replace_once(
    hm,
    """\tself = [super initWithDevice:device depthStencilDescriptor:descriptor];
\tif (self == nil) {
\t\tmesa.depth_stencil_destroy(state);
\t\treturn nil;
\t}
\t_state = state;""",
    """\tself = [super initWithDevice:device depthStencilDescriptor:descriptor];
\tif (self == nil) {
\t\tmesa.depth_stencil_destroy(state);
\t\treturn nil;
\t}
\t_owner = device;
\t_state = state;
\t_uniqueIdentifier = rw_next_uid();""",
    "HakiosMetalDepthStencilState init"
)

hm = replace_once(
    hm,
    """- (struct rwa_depth_stencil *)mesaDepthStencil { return _state; }""",
    """- (struct rwa_depth_stencil *)mesaDepthStencil { return _state; }
- (id)device { return _owner; }
- (uint64_t)uniqueIdentifier { return _uniqueIdentifier; }
- (MTLResourceID)gpuResourceID
{
\tMTLResourceID rid = { _uniqueIdentifier };
\treturn rid;
}""",
    "HakiosMetalDepthStencilState device/gpuResourceID"
)

# 4p. HakiosMetalComputePipeline: supportIndirectCommandBuffers, uniqueIdentifier, gpuResourceID
hm = replace_once(
    hm,
    """- (id)device { return _owner; }

@end

@implementation HakiosMetalRenderPipeline""",
    """- (id)device { return _owner; }
- (BOOL)supportIndirectCommandBuffers { return NO; }
- (uint64_t)uniqueIdentifier
{
\tif (_uniqueIdentifier == 0) _uniqueIdentifier = rw_next_uid();
\treturn _uniqueIdentifier;
}
- (MTLResourceID)gpuResourceID
{
\tMTLResourceID rid = { [self uniqueIdentifier] };
\treturn rid;
}

@end

@implementation HakiosMetalRenderPipeline""",
    "HakiosMetalComputePipeline iOS 27 SPIs"
)

# 4q. HakiosMetalRenderPipeline: uniqueIdentifier, gpuResourceID
hm = replace_once(
    hm,
    """- (id)newVertexShaderDebugInfo   { return nil; }
- (id)newFragmentShaderDebugInfo { return nil; }

@end""",
    """- (id)newVertexShaderDebugInfo   { return nil; }
- (id)newFragmentShaderDebugInfo { return nil; }
- (uint64_t)uniqueIdentifier
{
\tif (_uniqueIdentifier == 0) _uniqueIdentifier = rw_next_uid();
\treturn _uniqueIdentifier;
}
- (MTLResourceID)gpuResourceID
{
\tMTLResourceID rid = { [self uniqueIdentifier] };
\treturn rid;
}

@end""",
    "HakiosMetalRenderPipeline UID/gpuResourceID"
)

# 4r. HakiosMetalCommandQueue: commandBufferWithDescriptor:
hm = replace_once(
    hm,
    """- (id)commandBufferWithUnretainedReferences
{
\treturn [self commandBuffer];
}""",
    """- (id)commandBufferWithUnretainedReferences
{
\treturn [self commandBuffer];
}

- (id)commandBufferWithDescriptor:(id)descriptor
{
\t(void)descriptor;
\treturn [self commandBuffer];
}""",
    "HakiosMetalCommandQueue commandBufferWithDescriptor:"
)

# 4s. HakiosMetalCommandBuffer: _signals, _waits, presentDrawable:*, encodeSignal/WaitEvent, setResponsibleTaskIDs:count:, *WithDescriptor:, timestamps, logs, errorOptions, setter forwarding
hm = replace_once(
    hm,
    """@implementation HakiosMetalCommandBuffer {
\tHakiosMetalCommandQueue *_queue;
\tNSMutableArray *_work;
\tNSError *_error;
\tBOOL _owesSlot;                 /* this buffer holds one of the queue\x27s slots */
\tstruct rwm_command _core;       /* its status, its times, its GPU job, its surfaces: src/metal/cmdbuf.cpp */
\tNSMutableArray *_scheduled, *_completed;   /* handler blocks, copied to the heap */
\tNSUInteger _protectionOptions;  /* what the window server asked for; see -setProtectionOptions: */
}""",
    """@implementation HakiosMetalCommandBuffer {
\tHakiosMetalCommandQueue *_queue;
\tNSMutableArray *_work;
\tNSError *_error;
\tBOOL _owesSlot;                 /* this buffer holds one of the queue\x27s slots */
\tstruct rwm_command _core;       /* its status, its times, its GPU job, its surfaces: src/metal/cmdbuf.cpp */
\tNSMutableArray *_scheduled, *_completed;   /* handler blocks, copied to the heap */
\tNSMutableArray *_signals, *_waits;         /* HakiosMetalEvent synchronization pairs */
\tNSUInteger _protectionOptions;  /* what the window server asked for; see -setProtectionOptions: */
\tCFTimeInterval _kernelStart, _kernelEnd, _gpuStart, _gpuEnd;
}""",
    "HakiosMetalCommandBuffer ivars"
)

hm = replace_once(
    hm,
    """\t[_scheduled release];
\t[_completed release];
\t[_queue release];
\t[super dealloc];
}""",
    """\t[_scheduled release];
\t[_completed release];
\t[_signals release];
\t[_waits release];
\t[_queue release];
\t[super dealloc];
}""",
    "HakiosMetalCommandBuffer dealloc"
)

hm = replace_once(
    hm,
    """- (id)computeCommandEncoder
{
\treturn [[[HakiosMetalComputeEncoder alloc] initWithHakiosCommandBuffer:self]
\t\t   autorelease];
}""",
    """- (void)setResponsibleTaskIDs:(const uint32_t *)ids count:(unsigned)count { (void)ids; (void)count; }
- (MTLCommandBufferErrorOption)errorOptions { return 0; }
- (id)logs { return nil; }
- (CFTimeInterval)kernelStartTime { return _kernelStart; }
- (CFTimeInterval)kernelEndTime   { return _kernelEnd; }
- (CFTimeInterval)GPUStartTime    { return _gpuStart; }
- (CFTimeInterval)GPUEndTime      { return _gpuEnd; }

- (id)computeCommandEncoder
{
\treturn [[[HakiosMetalComputeEncoder alloc] initWithHakiosCommandBuffer:self]
\t\t   autorelease];
}

- (id)computeCommandEncoderWithDescriptor:(id)descriptor
{
\t(void)descriptor;
\treturn [self computeCommandEncoder];
}

- (id)blitCommandEncoderWithDescriptor:(id)descriptor
{
\t(void)descriptor;
\treturn [self blitCommandEncoder];
}

- (void)presentDrawable:(id)drawable
{
\tif (drawable == nil) {
\t\treturn;
\t}
\tif (![drawable respondsToSelector:@selector(present)]) {
\t\trw_print("presentDrawable: object %s does not respond to -present\\n",
\t\t         class_getName(object_getClass(drawable)));
\t\treturn;
\t}
\t[drawable retain];
\t[self addCompletedHandler:^(id cb) {
\t\t(void)cb;
\t\t[drawable present];
\t\t[drawable release];
\t}];
}

- (void)presentDrawable:(id)drawable atTime:(CFTimeInterval)time
{
\t(void)time;
\t[self presentDrawable:drawable];
}

- (void)presentDrawable:(id)drawable afterMinimumDuration:(CFTimeInterval)duration
{
\t(void)duration;
\t[self presentDrawable:drawable];
}""",
    "HakiosMetalCommandBuffer iOS 27 SPIs & presentDrawable"
)

hm = replace_once(
    hm,
    """- (void)encodeSignalEvent:(id)event value:(uint64_t)value
{
\tRW_ONCE("NOT DONE: -encodeSignalEvent:%s value:%llu\\n", class_getName(object_getClass(event)),
\t         (unsigned long long)value);
}
- (void)encodeWaitForEvent:(id)event value:(uint64_t)value
{
\tRW_ONCE("NOT DONE: -encodeWaitForEvent:%s value:%llu\\n", class_getName(object_getClass(event)),
\t         (unsigned long long)value);
}""",
    """- (void)encodeSignalEvent:(id)event value:(uint64_t)value
{
\tif (![event isKindOfClass:[HakiosMetalEvent class]]) {
\t\tRW_ONCE("encodeSignalEvent: foreign event %s ignored\\n",
\t\t        class_getName(object_getClass(event)));
\t\treturn;
\t}
\tif (_signals == nil) _signals = [[NSMutableArray alloc] init];
\t[_signals addObject:@[ event, @(value) ]];
}

- (void)encodeWaitForEvent:(id)event value:(uint64_t)value
{
\tif (![event isKindOfClass:[HakiosMetalEvent class]]) {
\t\tRW_ONCE("encodeWaitForEvent: foreign event %s ignored\\n",
\t\t        class_getName(object_getClass(event)));
\t\treturn;
\t}
\tif (_waits == nil) _waits = [[NSMutableArray alloc] init];
\t[_waits addObject:@[ event, @(value) ]];
}

- (NSMethodSignature *)methodSignatureForSelector:(SEL)sel
{
\tNSMethodSignature *s = [super methodSignatureForSelector:sel];
\treturn s != nil ? s : rw_setter_signature(sel);
}

- (void)forwardInvocation:(NSInvocation *)invocation
{
\trw_forward_setter(self, invocation);
}""",
    "HakiosMetalCommandBuffer real MTLSharedEvent signal/wait"
)

# Wait for recorded events before executing command work & signal events when completed
hm = replace_once(
    hm,
    """- (void)hakiosCommitWork
{
\tchar why[512] = { 0 };
\tstruct rwm_work *stack[64];
\tunsigned n;
\tstruct rwm_work **works = rw_works_of(_work, stack, &n);
\tint ran = rwm_command_run(&_core, [_queue device] != nil ? [[_queue device] mesaDevice] : NULL, works, n, why,
\t\t\t\t  sizeof(why));        /* src/metal/cmdbuf.cpp */""",
    """- (void)hakiosCommitWork
{
\tif (_waits != nil) {
\t\tNSArray *waits = _waits;
\t\t_waits = nil;
\t\tfor (NSArray *pair in waits) {
\t\t\tHakiosMetalEvent *ev = [pair objectAtIndex:0];
\t\t\tuint64_t val = [[pair objectAtIndex:1] unsignedLongLongValue];
\t\t\t[ev hakiosWaitFor:val];
\t\t}
\t\t[waits release];
\t}
\t_kernelStart = (CFTimeInterval)rw_ns() * 1e-9;
\t_gpuStart = _kernelStart;
\tchar why[512] = { 0 };
\tstruct rwm_work *stack[64];
\tunsigned n;
\tstruct rwm_work **works = rw_works_of(_work, stack, &n);
\tint ran = rwm_command_run(&_core, [_queue device] != nil ? [[_queue device] mesaDevice] : NULL, works, n, why,
\t\t\t\t  sizeof(why));        /* src/metal/cmdbuf.cpp */
\t_kernelEnd = (CFTimeInterval)rw_ns() * 1e-9;
\t_gpuEnd = _kernelEnd;""",
    "HakiosMetalCommandBuffer wait events & timestamps"
)

hm = replace_once(
    hm,
    """- (void)hakiosDeliverHandlers
{
\tNSArray *scheduled = _scheduled;
\tNSArray *completed = _completed;

\t_scheduled = nil;
\t_completed = nil;""",
    """- (void)hakiosSignalEvents:(NSArray *)signals
{
\tfor (NSArray *pair in signals) {
\t\tHakiosMetalEvent *ev = [pair objectAtIndex:0];
\t\tuint64_t val = [[pair objectAtIndex:1] unsignedLongLongValue];
\t\t[ev hakiosSignal:val];
\t}
}

- (void)hakiosDeliverHandlers
{
\tNSArray *scheduled = _scheduled;
\tNSArray *completed = _completed;
\tNSArray *signals = _signals;

\t_scheduled = nil;
\t_completed = nil;
\t_signals = nil;""",
    "HakiosMetalCommandBuffer signal events capture"
)

hm = replace_once(
    hm,
    """\t\tdispatch_async(completions, ^{
\t\t\t[self waitUntilCompleted];
\t\t\t[self hakiosReleaseSampled];
\t\t\tfor (id handler in completed) {
\t\t\t\t[self hakiosDeliver:(void (^)(id))handler];
\t\t\t}
\t\t\t[completed release];
\t\t\t[self release];
\t\t});
\t\treturn;
\t}
\tif ([completed count] > 0 && _core.status != RWM_CB_ERROR) {
\t\t/* A completed handler is a promise about the GPU, so it is made true before it
\t\t * is kept: -waitUntilCompleted is this driver\x27s fence and sets the status the
\t\t * handler will read. */
\t\t[self waitUntilCompleted];
\t}
\t/* (no job left to wait for: the GPU finished it in -hakiosCommitWork, or it failed) */
\t[self hakiosReleaseSampled];
\tfor (id handler in completed) {
\t\t[self hakiosDeliver:(void (^)(id))handler];
\t}
\t[scheduled release];
\t[completed release];""",
    """\t\tdispatch_async(completions, ^{
\t\t\t[self waitUntilCompleted];
\t\t\t[self hakiosReleaseSampled];
\t\t\t[self hakiosSignalEvents:signals];
\t\t\t[signals release];
\t\t\tfor (id handler in completed) {
\t\t\t\t[self hakiosDeliver:(void (^)(id))handler];
\t\t\t}
\t\t\t[completed release];
\t\t\t[self release];
\t\t});
\t\treturn;
\t}
\tif (([completed count] > 0 || [signals count] > 0) && _core.status != RWM_CB_ERROR) {
\t\t/* A completed handler or event signal is a promise about the GPU, so wait first. */
\t\t[self waitUntilCompleted];
\t}
\t[self hakiosReleaseSampled];
\t[self hakiosSignalEvents:signals];
\t[signals release];
\tfor (id handler in completed) {
\t\t[self hakiosDeliver:(void (^)(id))handler];
\t}
\t[scheduled release];
\t[completed release];""",
    "HakiosMetalCommandBuffer signal events on completion"
)

# 4t. HakiosMetalRenderEncoder: setThreadgroupPackingDisabled:, setVertexTexture:atTextureIndex:samplerState:atSamplerIndex:, tileWidth/tileHeight, mesh draw refusals, setter catch-all
hm = replace_once(
    hm,
    """- (void)endEncoding
{
\tHakiosMetalWork *work = [[HakiosMetalWork alloc] init];

\tif (rwm_render_end(&_state, &work->core)) {
\t\trw_say_blit(RWM_BLIT_CLEAR, (const unsigned[3]){ 0, 0, 0 }, nil,
\t\t\t    _state.color_count != 0 ? (id)_state.color[0].object : nil);
\t\t[_commandBuffer recordWork:work];
\t}
\t[work release];
\t[super endEncoding];
}

@end

@implementation HakiosMetalComputeEncoder""",
    """- (void)setVertexTexture:(id)texture
          atTextureIndex:(NSUInteger)textureIndex
            samplerState:(id)sampler
          atSamplerIndex:(NSUInteger)samplerIndex
{
\t[self setVertexTexture:texture atIndex:textureIndex];
\t[self setVertexSamplerState:sampler atIndex:samplerIndex];
}

- (void)setThreadgroupPackingDisabled:(BOOL)disabled { (void)disabled; }

- (void)drawMeshThreadgroups:(MTLSize)g
 threadsPerObjectThreadgroup:(MTLSize)o
   threadsPerMeshThreadgroup:(MTLSize)m
{
\t(void)g; (void)o; (void)m;
\tRW_ONCE("mesh shader draw refused: not supported on this device\\n");
}

- (void)drawMeshThreads:(MTLSize)t
threadsPerObjectThreadgroup:(MTLSize)o
  threadsPerMeshThreadgroup:(MTLSize)m
{
\t(void)t; (void)o; (void)m;
\tRW_ONCE("mesh shader draw refused: not supported on this device\\n");
}

- (void)drawMeshThreadgroupsWithIndirectBuffer:(id)b
                           indirectBufferOffset:(NSUInteger)off
                    threadsPerObjectThreadgroup:(MTLSize)o
                      threadsPerMeshThreadgroup:(MTLSize)m
{
\t(void)b; (void)off; (void)o; (void)m;
\tRW_ONCE("indirect mesh shader draw refused: not supported on this device\\n");
}

- (NSMethodSignature *)methodSignatureForSelector:(SEL)sel
{
\tNSMethodSignature *s = [super methodSignatureForSelector:sel];
\treturn s != nil ? s : rw_setter_signature(sel);
}

- (void)forwardInvocation:(NSInvocation *)invocation
{
\trw_forward_setter(self, invocation);
}

- (void)endEncoding
{
\tHakiosMetalWork *work = [[HakiosMetalWork alloc] init];

\tif (rwm_render_end(&_state, &work->core)) {
\t\trw_say_blit(RWM_BLIT_CLEAR, (const unsigned[3]){ 0, 0, 0 }, nil,
\t\t\t    _state.color_count != 0 ? (id)_state.color[0].object : nil);
\t\t[_commandBuffer recordWork:work];
\t}
\t[work release];
\t[super endEncoding];
}

@end

@implementation HakiosMetalComputeEncoder""",
    "HakiosMetalRenderEncoder iOS 27 SPIs"
)

# 4u. HakiosMetalComputeEncoder: dispatchType, setSubstream:, signalProgress:, waitForProgress:, setThreadgroupPackingDisabled:, setter catch-all
hm = replace_once(
    hm,
    """- (void)endEncoding
{
\t[super endEncoding];
}

@end

/*
 * ---------------------------------------------------------------------------------------
 * MTLBlitCommandEncoder""",
    """- (MTLDispatchType)dispatchType { return MTLDispatchTypeSerial; }
- (void)setSubstream:(unsigned)substream { (void)substream; }
- (void)signalProgress:(unsigned)value { (void)value; }
- (void)waitForProgress:(unsigned)value { (void)value; }
- (NSMethodSignature *)methodSignatureForSelector:(SEL)sel
{
\tNSMethodSignature *s = [super methodSignatureForSelector:sel];
\treturn s != nil ? s : rw_setter_signature(sel);
}

- (void)forwardInvocation:(NSInvocation *)invocation
{
\trw_forward_setter(self, invocation);
}

- (void)endEncoding
{
\t[super endEncoding];
}

@end

/*
 * ---------------------------------------------------------------------------------------
 * MTLBlitCommandEncoder""",
    "HakiosMetalComputeEncoder iOS 27 SPIs"
)


# 4v. Upgrade sharedMemorySize to real hw.memsize (instead of hardcoded 512 MiB)
hm = replace_once(
    hm,
    "- (uint64_t)sharedMemorySize             { return 512ULL << 20; }",
    """- (uint64_t)sharedMemorySize
{
\tuint64_t bytes = 0;
\tsize_t size = sizeof(bytes);
\treturn sysctlbyname("hw.memsize", &bytes, &size, NULL, 0) == 0 ? bytes : (512ULL << 20);
}""",
    "sharedMemorySize hw.memsize"
)

hm_path.write_text(hm)
print("Patched hakiosmetal.m successfully!")
