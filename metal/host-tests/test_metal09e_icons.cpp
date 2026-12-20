#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>

#include "metal/rwm.h"

extern "C" {
static int g_swizzle_calls = 0;
static unsigned g_last_swiz[4] = {0, 0, 0, 0};
static unsigned g_last_create_fmt = 0;

struct rwa_device { int dummy; };
struct rwa_texture { unsigned fmt; unsigned w; unsigned h; uint8_t data[4096]; };

struct rwa_texture *rwa_texture_create(struct rwa_device *dev, const struct rwa_texture_shape *shape, char *why, size_t why_size) {
    (void)dev; (void)why; (void)why_size;
    g_last_create_fmt = shape->pixel_format;
    auto *t = (struct rwa_texture *)calloc(1, sizeof(*t));
    t->fmt = shape->pixel_format;
    t->w = shape->width;
    t->h = shape->height;
    return t;
}
void rwa_texture_destroy(struct rwa_texture *t) { free(t); }
int rwa_texture_write(struct rwa_texture *t, unsigned level, unsigned slice, unsigned x, unsigned y, unsigned w, unsigned h, const void *src, unsigned stride, char *why, size_t why_size) {
    (void)level;(void)slice;(void)x;(void)y;(void)w;(void)h;(void)why;(void)why_size;
    if (t && src && stride <= sizeof(t->data)) memcpy(t->data, src, stride);
    return 1;
}
int rwa_texture_read(struct rwa_texture *t, unsigned level, unsigned slice, unsigned x, unsigned y, unsigned w, unsigned h, void *dst, unsigned stride, char *why, size_t why_size) {
    (void)level;(void)slice;(void)x;(void)y;(void)w;(void)h;(void)why;(void)why_size;
    if (t && dst && stride <= sizeof(t->data)) memcpy(dst, t->data, stride);
    return 1;
}
struct rwa_texture *rwa_texture_view(struct rwa_texture *src, unsigned pf, unsigned type, unsigned bl, unsigned nl, unsigned bs, unsigned ns, char *why, size_t why_size) {
    (void)src;(void)type;(void)bl;(void)nl;(void)bs;(void)ns;(void)why;(void)why_size;
    auto *t = (struct rwa_texture *)calloc(1, sizeof(*t));
    t->fmt = pf;
    return t;
}
void rwa_texture_set_swizzle(struct rwa_texture *t, unsigned r, unsigned g, unsigned b, unsigned a) {
    (void)t;
    g_swizzle_calls++;
    g_last_swiz[0] = r; g_last_swiz[1] = g; g_last_swiz[2] = b; g_last_swiz[3] = a;
}
void rwa_device_flush(struct rwa_device *d) { (void)d; }
int rwa_texture_import_fd(struct rwa_device *d, const struct rwa_texture_shape *s, int fd, unsigned offset, unsigned stride, struct rwa_texture **out, char *why, size_t ws) {
    (void)d;(void)s;(void)fd;(void)offset;(void)stride;(void)out;(void)why;(void)ws;
    return 0;
}
int rwa_texture_export_fd(struct rwa_texture *t) { (void)t; return -1; }
uint64_t rwa_texture_export_modifier(struct rwa_texture *t) { (void)t; return 0; }
int rwa_texture_export_stride(struct rwa_texture *t) { (void)t; return 0; }
int rwa_device_has_feature(struct rwa_device *d, unsigned f) { (void)d;(void)f; return 0; }
void rwm_log(const char *fmt, ...) { (void)fmt; }
bool rwm_boot_arg(const char *key) { (void)key; return false; }
int rwm_boot_arg_int(const char *key, int def) { (void)key; return def; }
uint64_t rwm_now_ns(void) { return 123456; }
void rwm_wait_for_seq(struct rwm_device *d, uint64_t seq) { (void)d;(void)seq; }
struct rwm_buffer *rwm_buffer_retain(struct rwm_buffer *b) { return b; }
void rwm_buffer_release(struct rwm_buffer *b) { (void)b; }
void *rwm_buffer_contents(struct rwm_buffer *b) { (void)b; return nullptr; }
size_t rwm_buffer_length(struct rwm_buffer *b) { (void)b; return 0; }
}

int main() {
    struct rwm_device dev{};
    struct rwa_device air_dev{};
    dev.air = &air_dev;
    pthread_mutex_init(&dev.lock, nullptr);

    // 1. A8Unorm create + swizzle
    struct rwm_texture_shape s{};
    s.width = 16; s.height = 16; s.depth = 1; s.mip_levels = 1; s.array_length = 1; s.sample_count = 1;
    s.pixel_format = 1; // A8Unorm
    struct rwm_texture *tex = rwm_texture_create(&dev, &s);
    assert(tex != nullptr && g_last_create_fmt == 1);
    rwm_texture_set_swizzle(tex, 0, 0, 0, 2);
    assert(g_swizzle_calls == 1);
    assert(g_last_swiz[0] == 0 && g_last_swiz[1] == 0 && g_last_swiz[2] == 0 && g_last_swiz[3] == 2);

    uint8_t buf[16 * 16 * 8];
    memset(buf, 0x5A, sizeof(buf));
    rwm_texture_replace_region(tex, 0, 0, 0, 0, 16, 16, buf, 16);
    rwm_texture_release(tex);

    // 2. Expanded format block & texel bytes
    unsigned bw = 0, bh = 0, bpb = 0;
    assert(rwm_format_block(1, &bw, &bh, &bpb) && bw == 1 && bh == 1 && bpb == 1);
    assert(rwm_format_block(25, &bw, &bh, &bpb) && bpb == 2);
    assert(rwm_format_block(30, &bw, &bh, &bpb) && bpb == 2);
    assert(rwm_format_block(94, &bw, &bh, &bpb) && bpb == 4);
    assert(rwm_format_block(115, &bw, &bh, &bpb) && bpb == 8);

    // 3. Expanded IOSurface import formats (A8Unorm, R16Float, RG8Unorm, BGRA8, BGR10A2, RGBA16F)
    unsigned import_fmts[] = {1, 10, 25, 30, 70, 80, 81, 94, 115};
    for (unsigned pf : import_fmts) {
        struct rwm_texture *it = rwm_texture_import_plane(&dev, 0x100 + pf, 0, buf, 16, 16, 16 * 8, pf, 0, false);
        assert(it != nullptr);
        assert(it->pixel_format == pf);
        rwm_texture_release(it);
    }

    pthread_mutex_destroy(&dev.lock);
    printf("[PASS] test_metal09e_icons (A8Unorm/R16Float/BGR10A2 import+upload+swizzle)!\n");
    return 0;
}
