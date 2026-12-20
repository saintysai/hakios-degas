#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <objc/message.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "air_metal.h"

#define DEFAULT_QC_METALLIB "/System/Library/Frameworks/QuartzCore.framework/default.metallib"

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | ((uint16_t)p[1] << 8)); }
static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t rd64(const uint8_t *p) {
    uint64_t v = 0;
    for (int i = 7; i >= 0; i--) v = (v << 8) | p[i];
    return v;
}
static int inside(uint64_t off, uint64_t len, uint64_t size) {
    return off <= size && len <= size - off;
}

static int find_metallib_function(const uint8_t *data, size_t size, const char *want,
                                  const uint8_t **out_bc, size_t *out_len) {
    const uint8_t *b = data;
    if (size >= 8 && b[0] == 0xca && b[1] == 0xfe && b[2] == 0xba && b[3] == 0xbe) {
        uint32_t nfat = ((uint32_t)b[4] << 24) | ((uint32_t)b[5] << 16) |
                        ((uint32_t)b[6] << 8) | b[7];
        if (8 + (uint64_t)nfat * 20 <= size) {
            int found_air = 0;
            for (uint32_t i = 0; i < nfat; i++) {
                const uint8_t *e = b + 8 + (size_t)i * 20;
                uint32_t cpu = ((uint32_t)e[0] << 24) | ((uint32_t)e[1] << 16) |
                               ((uint32_t)e[2] << 8) | e[3];
                uint32_t off = ((uint32_t)e[8] << 24) | ((uint32_t)e[9] << 16) |
                               ((uint32_t)e[10] << 8) | e[11];
                uint32_t sz  = ((uint32_t)e[12] << 24) | ((uint32_t)e[13] << 16) |
                               ((uint32_t)e[14] << 8) | e[15];
                if (cpu == 0x01000017u && inside(off, sz, size)) {
                    b = b + off;
                    size = sz;
                    found_air = 1;
                    break;
                }
            }
            if (!found_air) return -1;
        }
    }
    if (size < 0x58 || memcmp(b, "MTLB", 4) != 0) return -1;
    uint64_t funcs = rd64(b + 0x18);
    uint64_t bc_off = rd64(b + 0x48);
    uint64_t bc_len = rd64(b + 0x50);
    if (!inside(funcs, 4, size) || !inside(bc_off, bc_len, size)) return -1;

    uint64_t p = funcs;
    uint32_t count = rd32(b + p);
    p += 4;
    for (uint32_t i = 0; i < count && inside(p, 4, size); i++) {
        uint32_t len = rd32(b + p);
        if (len < 4 || !inside(p, len, size)) break;
        uint64_t q = p + 4, end = p + len;
        const char *name = NULL;
        uint16_t name_len = 0;
        uint64_t mod_off = 0, mod_sz = 0;
        int have_off = 0;
        while (inside(q, 6, end) && memcmp(b + q, "ENDT", 4) != 0) {
            uint16_t vlen = rd16(b + q + 4);
            const uint8_t *v = b + q + 6;
            if (!inside(q + 6, vlen, end)) break;
            if (memcmp(b + q, "NAME", 4) == 0) {
                name = (const char *)v;
                name_len = vlen;
            } else if (memcmp(b + q, "OFFT", 4) == 0 && vlen >= 24) {
                mod_off = rd64(v + 16);
                have_off = 1;
            } else if (memcmp(b + q, "MDSZ", 4) == 0 && vlen >= 8) {
                mod_sz = rd64(v);
            }
            q += 6 + vlen;
        }
        if (name != NULL && have_off && mod_sz > 0 && inside(mod_off, mod_sz, bc_len)) {
            size_t cmp_len = name_len;
            while (cmp_len > 0 && name[cmp_len - 1] == '\0') cmp_len--;
            if (strlen(want) == cmp_len && memcmp(name, want, cmp_len) == 0) {
                *out_bc = b + bc_off + mod_off;
                *out_len = (size_t)mod_sz;
                return 0;
            }
        }
        p = end;
    }
    return -1;
}

static int near_u8(uint8_t a, uint8_t b, int tol) {
    int d = (int)a - (int)b;
    return d >= -tol && d <= tol;
}

static int test_metal_bundle(const char *bundle_path) {
    NSBundle *b = [NSBundle bundleWithPath:[NSString stringWithUTF8String:bundle_path]];
    if (b == nil) {
        fprintf(stderr, "[mali_air_smoke] FAIL: NSBundle nil for %s\n", bundle_path);
        return -1;
    }
    NSError *err = nil;
    if (![b loadAndReturnError:&err]) {
        fprintf(stderr, "[mali_air_smoke] FAIL: bundle load failed: %s\n",
                err ? [[err localizedDescription] UTF8String] : "(unknown)");
        return -1;
    }
    NSString *clsName = [[b infoDictionary] objectForKey:@"MetalPluginClassName"];
    Class cls = clsName ? [b classNamed:clsName] : [b principalClass];
    if (cls == Nil) {
        fprintf(stderr, "[mali_air_smoke] FAIL: class %s not found in bundle\n",
                clsName ? [clsName UTF8String] : "(nil)");
        return -1;
    }
    id dev = ((id (*)(id, SEL, unsigned))objc_msgSend)([cls alloc], sel_getUid("initWithAcceleratorPort:"), 0);
    if (dev == nil) {
        fprintf(stderr, "[mali_air_smoke] FAIL: [%s initWithAcceleratorPort:0] returned nil\n",
                class_getName(cls));
        return -1;
    }
    NSString *name = [dev name];
    NSString *prod = [dev respondsToSelector:sel_getUid("productName")]
        ? ((NSString *(*)(id, SEL))objc_msgSend)(dev, sel_getUid("productName")) : @"(none)";
    id arch = [dev respondsToSelector:sel_getUid("targetDeviceArchitecture")]
        ? ((id (*)(id, SEL))objc_msgSend)(dev, sel_getUid("targetDeviceArchitecture")) : nil;
    NSUInteger prof = ((NSUInteger (*)(id, SEL))objc_msgSend)(dev, sel_getUid("featureProfile"));
    BOOL tile = [dev respondsToSelector:sel_getUid("supportsTileShaders")]
        ? ((BOOL (*)(id, SEL))objc_msgSend)(dev, sel_getUid("supportsTileShaders")) : NO;
    BOOL xr = [dev respondsToSelector:sel_getUid("supportsExtendedXR")]
        ? ((BOOL (*)(id, SEL))objc_msgSend)(dev, sel_getUid("supportsExtendedXR")) : NO;
    BOOL fam4 = [(id<MTLDevice>)dev supportsFamily:(MTLGPUFamily)1004];

    printf("[mali_air_smoke] BUNDLE OK: class=%s name=\"%s\" productName=\"%s\" arch=%s profile=%lu Apple4=%d tile=%d XR=%d\n",
           class_getName(cls), [name UTF8String], [prod UTF8String],
           arch ? class_getName(object_getClass(arch)) : "NIL",
           (unsigned long)prof, (int)fam4, (int)tile, (int)xr);

    if (arch == nil || fam4 != NO || tile != NO || !xr) {
        fprintf(stderr, "[mali_air_smoke] FAIL: iOS 27 device capability invariant violated\n");
        return -1;
    }

    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                  width:32 height:32 mipmapped:NO];
    [td setUsage:(MTLTextureUsage)0x10005];
    id<MTLTexture> tex = [(id<MTLDevice>)dev newTextureWithDescriptor:td];
    id<MTLSharedEvent> ev = [(id<MTLDevice>)dev newSharedEvent];
    id<MTLCommandQueue> q = [(id<MTLDevice>)dev newCommandQueue];
    id<MTLCommandBuffer> cb = [q commandBuffer];
    uint32_t tids[1] = { 1 };
    ((void (*)(id, SEL, const uint32_t *, unsigned))objc_msgSend)(cb, sel_getUid("setResponsibleTaskIDs:count:"), tids, 1);
    [cb encodeSignalEvent:ev value:42];
    [cb commit];
    [cb waitUntilCompleted];
    uint64_t evVal = [ev signaledValue];
    printf("[mali_air_smoke] BUNDLE SPI OK: tex(0x10005)=%s event=%llu status=%lu\n",
           tex ? "OK" : "NIL", (unsigned long long)evVal, (unsigned long)[cb status]);
    int ok = (tex != nil && ev != nil && q != nil && cb != nil && evVal == 42);
    [tex release];
    [ev release];
    [q release];
    [dev release];
    return ok ? 0 : -1;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        const char *metallib_path = DEFAULT_QC_METALLIB;
        const char *bundle_path = NULL;
        int probe_mtl = 0;
        for (int i = 1; i < argc; i++) {
            if (strcmp(argv[i], "--mtl") == 0) {
                probe_mtl = 1;
            } else if (strcmp(argv[i], "--bundle") == 0 && i + 1 < argc) {
                bundle_path = argv[++i];
            } else {
                metallib_path = argv[i];
            }
        }

        if (probe_mtl) {
            id<MTLDevice> mtl = MTLCreateSystemDefaultDevice();
            if (mtl != nil) {
                NSString *pname = [mtl respondsToSelector:@selector(productName)]
                    ? ((NSString *(*)(id, SEL))objc_msgSend)(mtl, @selector(productName)) : @"(none)";
                printf("[mali_air_smoke] MTLDevice: name=\"%s\" productName=\"%s\" Apple2=%d Apple4=%d\n",
                       [[mtl name] UTF8String], [pname UTF8String],
                       (int)[mtl supportsFamily:(MTLGPUFamily)1002],
                       (int)[mtl supportsFamily:(MTLGPUFamily)1004]);
            } else {
                printf("[mali_air_smoke] MTLCreateSystemDefaultDevice() returned nil\n");
            }
        }

        if (bundle_path != NULL) {
            if (test_metal_bundle(bundle_path) != 0) {
                return 20;
            }
        }

        char why[512] = { 0 };
        struct rwa_device *dev = rwa_device_open(why, sizeof(why));
        if (dev == NULL) {
            fprintf(stderr, "[mali_air_smoke] FAIL: rwa_device_open: %s\n", why);
            return 1;
        }
        const char *dev_name = rwa_device_name(dev);
        int is_softpipe = (dev_name != NULL && strstr(dev_name, "softpipe") != NULL);
        printf("[mali_air_smoke] rwa_device_open OK: \"%s\" (softpipe=%d)\n",
               dev_name ? dev_name : "(null)", is_softpipe);

        NSData *libData = [NSData dataWithContentsOfFile:[NSString stringWithUTF8String:metallib_path]];
        if (libData == nil || [libData length] == 0) {
            fprintf(stderr, "[mali_air_smoke] FAIL: cannot read metallib %s\n", metallib_path);
            rwa_device_close(dev);
            return 2;
        }
        printf("[mali_air_smoke] loaded %s (%lu bytes)\n", metallib_path, (unsigned long)[libData length]);

        /* Inspect all 4 real iOS 27 QuartzCore shaders via rwa_module_textures + rwa_module_argbufs
         * (full AIR -> NIR translation), and compile render pipelines via rwa_render_create.
         * Note: softpipe's TGSI backend lacks nir_op_ffma, so upsample/glass render CSO compile
         * runs on hardware Valhall v11 while AIR->NIR reflection runs on both softpipe & Mali-G615. */
        const char *shaders[] = {
            "path_clear_frag_lpf",
            "attachment_clear_frag_lpf",
            "upsample_frag_lpf",
            "glass_background_minimal_lpf",
        };
        struct rwa_render *draw_pipe = NULL;

        struct rwa_render_shape shape;
        memset(&shape, 0, sizeof(shape));
        shape.color_format[0] = 80; /* MTLPixelFormatBGRA8Unorm */
        shape.color_count = 1;
        shape.sample_count = 1;

        for (size_t i = 0; i < sizeof(shaders) / sizeof(shaders[0]); i++) {
            const uint8_t *bc = NULL;
            size_t bc_len = 0;
            if (find_metallib_function((const uint8_t *)[libData bytes], [libData length],
                                       shaders[i], &bc, &bc_len) != 0) {
                fprintf(stderr, "[mali_air_smoke] FAIL: shader %s not found in metallib\n", shaders[i]);
                rwa_device_close(dev);
                return 3;
            }
            struct rwa_texture_decl tdecls[16];
            unsigned tcount = 0;
            memset(why, 0, sizeof(why));
            if (rwa_module_textures(dev, bc, bc_len, shaders[i], tdecls, 16, &tcount, why, sizeof(why)) != 0) {
                fprintf(stderr, "[mali_air_smoke] FAIL: rwa_module_textures(%s): %s\n", shaders[i], why);
                rwa_device_close(dev);
                return 4;
            }
            struct rwa_argbuf_layout abufs[8];
            unsigned acount = 0;
            memset(why, 0, sizeof(why));
            if (rwa_module_argbufs(dev, bc, bc_len, shaders[i], abufs, 8, &acount, why, sizeof(why)) != 0) {
                fprintf(stderr, "[mali_air_smoke] FAIL: rwa_module_argbufs(%s): %s\n", shaders[i], why);
                rwa_device_close(dev);
                return 5;
            }
            int do_cso = (!is_softpipe) || (i < 2);
            if (do_cso) {
                struct rwa_render_info info;
                memset(&info, 0, sizeof(info));
                memset(why, 0, sizeof(why));
                struct rwa_render *pipe = rwa_render_create(dev, NULL, 0, NULL, bc, bc_len, shaders[i],
                                                            &shape, &info, why, sizeof(why));
                if (pipe == NULL) {
                    fprintf(stderr, "[mali_air_smoke] FAIL: rwa_render_create(%s): %s\n", shaders[i], why);
                    rwa_device_close(dev);
                    return 6;
                }
                printf("[mali_air_smoke] shader %s: AIR->NIR+CSO OK (bitcode=%zu B bufs=%u tex=%u smp=%u argbufs=%u)\n",
                       shaders[i], bc_len, info.fragment_buffers, info.fragment_textures,
                       info.fragment_samplers, acount);
                if (strcmp(shaders[i], "path_clear_frag_lpf") == 0) {
                    draw_pipe = pipe;
                } else {
                    rwa_render_destroy(pipe);
                }
            } else {
                printf("[mali_air_smoke] shader %s: AIR->NIR OK (bitcode=%zu B tex=%u argbufs=%u; CSO skipped on softpipe TGSI)\n",
                       shaders[i], bc_len, tcount, acount);
            }
        }

        const unsigned W = 64, H = 64;
        struct rwa_texture_shape tshape;
        memset(&tshape, 0, sizeof(tshape));
        tshape.pixel_format = 80; /* MTLPixelFormatBGRA8Unorm */
        tshape.type = 2;          /* MTLTextureType2D */
        tshape.width = W;
        tshape.height = H;
        tshape.depth = 1;
        tshape.array_length = 1;
        tshape.mip_levels = 1;
        tshape.sample_count = 1;
        tshape.usage = (unsigned)(MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget);

        struct rwa_texture *dst = rwa_texture_create(dev, &tshape, why, sizeof(why));
        if (dst == NULL) {
            fprintf(stderr, "[mali_air_smoke] FAIL: rwa_texture_create: %s\n", why);
            return 7;
        }

        /* Step 1: 64x64 Clear + Readback */
        const float clear_rgba[4] = { 0.25f, 0.50f, 0.75f, 1.0f };
        struct rwa_texture *rt_list[1] = { dst };
        if (rwa_render_clear(dev, rt_list, 1, clear_rgba, NULL, NULL, NULL, why, sizeof(why)) != 0) {
            fprintf(stderr, "[mali_air_smoke] FAIL: rwa_render_clear: %s\n", why);
            return 8;
        }
        if (rwa_finish(dev, why, sizeof(why)) != 0) {
            fprintf(stderr, "[mali_air_smoke] FAIL: rwa_finish(clear): %s\n", why);
            return 16;
        }

        uint8_t *buf = (uint8_t *)calloc(W * H * 4, 1);
        const unsigned origin[3] = { 0, 0, 0 };
        const unsigned size[3] = { W, H, 1 };
        if (rwa_texture_read(dst, 0, 0, origin, size, buf, W * 4, why, sizeof(why)) != 0) {
            fprintf(stderr, "[mali_air_smoke] FAIL: rwa_texture_read(clear): %s\n", why);
            return 9;
        }
        const uint8_t *px = buf + (32 * W + 32) * 4;
        printf("[mali_air_smoke] clear 64x64 center BGRA=(%u,%u,%u,%u) expected~(191,128,64,255)\n",
               px[0], px[1], px[2], px[3]);
        if (!near_u8(px[0], 191, 2) || !near_u8(px[1], 128, 2) ||
            !near_u8(px[2], 64, 2)  || !near_u8(px[3], 255, 2)) {
            fprintf(stderr, "[mali_air_smoke] FAIL: clear readback mismatch\n");
            return 10;
        }

        /* Step 2: 64x64 Draw with QuartzCore path_clear_frag_lpf (overwrites cleared target with 0) + Readback */
        struct rwa_draw draw;
        memset(&draw, 0, sizeof(draw));
        draw.color = rt_list;
        draw.color_count = 1;
        draw.primitive = 4; /* MTLPrimitiveTypeTriangleStrip */
        draw.vertex_start = 0;
        draw.vertex_count = 4;
        draw.instance_count = 1;

        if (rwa_render_draw(draw_pipe, &draw, why, sizeof(why)) != 0) {
            fprintf(stderr, "[mali_air_smoke] FAIL: rwa_render_draw(path_clear_frag_lpf): %s\n", why);
            return 13;
        }
        if (rwa_finish(dev, why, sizeof(why)) != 0) {
            fprintf(stderr, "[mali_air_smoke] FAIL: rwa_finish(draw): %s\n", why);
            return 16;
        }

        memset(buf, 0xAA, W * H * 4);
        if (rwa_texture_read(dst, 0, 0, origin, size, buf, W * 4, why, sizeof(why)) != 0) {
            fprintf(stderr, "[mali_air_smoke] FAIL: rwa_texture_read(draw): %s\n", why);
            return 14;
        }
        px = buf + (32 * W + 32) * 4;
        printf("[mali_air_smoke] draw path_clear_frag_lpf 64x64 center BGRA=(%u,%u,%u,%u) expected=(0,0,0,0)\n",
               px[0], px[1], px[2], px[3]);
        int ok = (px[0] == 0 && px[1] == 0 && px[2] == 0 && px[3] == 0);

        free(buf);
        rwa_render_destroy(draw_pipe);
        rwa_texture_destroy(dst);
        rwa_device_close(dev);

        if (!ok) {
            fprintf(stderr, "[mali_air_smoke] FAIL: draw readback mismatch\n");
            return 15;
        }
        printf("[mali_air_smoke] PASS: bundle + device + QuartzCore iOS 27 shaders + 64x64 clear/draw readback OK!\n");
        return 0;
    }
}
