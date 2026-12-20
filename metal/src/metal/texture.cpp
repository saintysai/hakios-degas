/*
 * A texture: the compiler library's (struct rwa_texture), its shape, and the two roads between it and
 * an IOSurface the Mali cannot hand over as GPU memory -- copied IN from a surface another process
 * draws, copied BACK into a surface the window server shows. Which thread does the copying, and what
 * is said when it fails, is the plug-in's (HakiosMetalTexture in src/hakiosmetal.m).
 */
#include "rwm.h"

#include <IOKit/IOReturn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <memory>
#include <new>

struct rwm_texture {
	struct rwa_texture *texture = nullptr;
	struct rwa_texture_shape shape = {};
	IOSurfaceRef surface = nullptr;   /* the copy-back road's (rwm_texture_sync_surface) */
	IOSurfaceRef source = nullptr;    /* the copy-in road's (rwm_texture_copy_in) */
	uint32_t source_seed = 0;         /* the source's seed when it was last copied in */
	bool source_two_planes = false;   /* ... and it is YCbCr 4:2:0 in two planes, packed into one */
	uint32_t in_place = 0;            /* the surface it lies over, drawn in place (src/metal/import.cpp) */
	unsigned refs = 1;
	struct rwm_texture *parent = nullptr;

	~rwm_texture()
	{
		if (texture != nullptr) {
			rwm_air()->texture_destroy(texture);
		}
		if (surface != nullptr) {
			CFRelease(surface);
		}
		if (source != nullptr) {
			CFRelease(source);
		}
		if (parent != nullptr) {
			rwm_texture_free(parent);
		}
	}
};

static inline struct rwm_texture *
root_texture(struct rwm_texture *t)
{
	while (t != nullptr && t->parent != nullptr) {
		t = t->parent;
	}
	return t;
}

static inline const struct rwm_texture *
root_texture_const(const struct rwm_texture *t)
{
	while (t != nullptr && t->parent != nullptr) {
		t = t->parent;
	}
	return t;
}

namespace {

struct free_deleter {
	void operator()(void *p) const { free(p); }
};
using block = std::unique_ptr<uint8_t, free_deleter>;

/* a lock held for as long as the copy reads the surface */
class surface_lock {
public:
	surface_lock(IOSurfaceRef surface, IOSurfaceLockOptions options)
		: surface_(surface), options_(options),
		  held_(IOSurfaceLock(surface, options, nullptr) == kIOReturnSuccess) {}
	~surface_lock()
	{
		if (held_) {
			IOSurfaceUnlock(surface_, options_, nullptr);
		}
	}
	bool held() const { return held_; }

private:
	IOSurfaceRef surface_;
	IOSurfaceLockOptions options_;
	bool held_;
};

/*
 * A plane of a surface as a copy reads it. The surface is another process's, and its size is its own:
 * the texture's shape says how much is read, and nothing here reads before it is shown that the plane
 * and the surface's allocation hold that much (the automated review's finding, 31 October: the copy
 * trusted the shape). A surface without planes answers the plane calls with zero, so it is read
 * through the whole-surface calls, as the copy-back does.
 */
struct plane {
	const uint8_t *base = nullptr;
	size_t row = 0, width = 0, height = 0, element = 0;
};

plane
plane_of(IOSurfaceRef surface, size_t index)
{
	const size_t planes = IOSurfaceGetPlaneCount(surface);

	if (planes == 0) {
		if (index != 0) {
			return plane{};
		}
		return plane{ (const uint8_t *)IOSurfaceGetBaseAddress(surface), IOSurfaceGetBytesPerRow(surface),
			      IOSurfaceGetWidth(surface), IOSurfaceGetHeight(surface),
			      IOSurfaceGetBytesPerElement(surface) };
	}
	if (index >= planes) {
		return plane{};
	}
	return plane{ (const uint8_t *)IOSurfaceGetBaseAddressOfPlane(surface, index),
		      IOSurfaceGetBytesPerRowOfPlane(surface, index), IOSurfaceGetWidthOfPlane(surface, index),
		      IOSurfaceGetHeightOfPlane(surface, index), IOSurfaceGetBytesPerElementOfPlane(surface, index) };
}

/* `rows` rows of `bytes` bytes, a row apart from the plane's start: inside the plane and the allocation */
bool
covers(IOSurfaceRef surface, const plane &p, size_t bytes, size_t rows)
{
	const uint8_t *start = (const uint8_t *)IOSurfaceGetBaseAddress(surface);
	const size_t alloc = IOSurfaceGetAllocSize(surface);
	size_t end;

	if (p.base == nullptr || start == nullptr || p.base < start || bytes == 0 || rows == 0 ||
	    bytes > p.row || rows > p.height) {
		return false;
	}
	if (__builtin_mul_overflow(rows - 1, p.row, &end) || __builtin_add_overflow(end, bytes, &end) ||
	    __builtin_add_overflow(end, (size_t)(p.base - start), &end)) {
		return false;
	}
	return end <= alloc;
}

/* the bytes of a texel of the formats the plug-in copies a surface into (HakiosMetalDevice's import:
 * MTLPixelFormatBGRA8Unorm, its sRGB twin, RGBA8Unorm, RG8Unorm, R8Unorm), 0 for any other */
size_t
texel_bytes(unsigned format)
{
	switch (format) {
	case 123: case 124: case 125:
		return 16;
	case 103: case 104: case 105:
	case 110: case 112: case 113: case 114: case 115:
		return 8;
	case 53: case 54: case 55:
	case 60: case 62: case 63: case 64: case 65:
	case 70: case 71: case 72: case 73: case 74:
	case 80: case 81:
	case 90: case 91: case 92: case 93: case 94:
		return 4;
	case 20: case 22: case 23: case 24: case 25:
	case 30: case 31: case 32: case 33: case 34:
	case 40: case 41: case 42: case 43:
		return 2;
	case 1:
	case 10: case 11: case 12: case 13: case 14:
		return 1;
	}
	return 0;
}

} // namespace

extern "C" struct rwm_texture *
rwm_texture_new(struct rwa_texture *texture, const struct rwa_texture_shape *shape)
{
	rwm_texture *made = new (std::nothrow) rwm_texture;

	if (made == nullptr) {
		rwm_air()->texture_destroy(texture);
		return nullptr;
	}
	made->texture = texture;
	made->shape = *shape;
	return made;
}

extern "C" struct rwm_texture *
rwm_texture_view(struct rwm_texture *parent, unsigned pixel_format, unsigned type, unsigned first_level,
		 unsigned level_count, unsigned first_layer, unsigned layer_count, char *why, size_t why_size)
{
	const struct rwm_air *air = rwm_air();

	if (parent == nullptr || parent->texture == nullptr) {
		snprintf(why, why_size, "texture view has no parent texture");
		return nullptr;
	}
	if (air->texture_view == nullptr) {
		snprintf(why, why_size, "compiler library has no rwa_texture_view");
		return nullptr;
	}

	const unsigned parent_mips = parent->shape.mip_levels > 0 ? parent->shape.mip_levels : 1;
	const unsigned parent_faces = (parent->shape.type == 5 || parent->shape.type == 6) ? 6u : 1u;
	const unsigned parent_arr = parent->shape.array_length > 0 ? parent->shape.array_length : 1;
	const unsigned parent_layers = parent_arr * parent_faces;

	if (level_count == 0 || first_level >= parent_mips || level_count > parent_mips - first_level) {
		snprintf(why, why_size, "texture view mip range (%u..+%u) exceeds parent mip levels (%u)",
			 first_level, level_count, parent_mips);
		return nullptr;
	}
	if (layer_count == 0 || first_layer >= parent_layers || layer_count > parent_layers - first_layer) {
		snprintf(why, why_size, "texture view slice range (%u..+%u) exceeds parent layers (%u)",
			 first_layer, layer_count, parent_layers);
		return nullptr;
	}

	const unsigned mapped_format = rwm_known_format(pixel_format);
	struct rwa_texture *vt = air->texture_view(parent->texture, mapped_format, type, first_level, level_count,
						   first_layer, layer_count, why, why_size);

	if (vt == nullptr) {
		return nullptr;
	}

	struct rwa_texture_shape shape = parent->shape;
	const unsigned shift = first_level < 31 ? first_level : 31;

	shape.pixel_format = mapped_format;
	shape.type = type;
	shape.width = parent->shape.width >> shift;
	if (shape.width == 0) {
		shape.width = 1;
	}
	shape.height = parent->shape.height >> shift;
	if (shape.height == 0) {
		shape.height = 1;
	}
	if (parent->shape.type == 7) {
		shape.depth = parent->shape.depth >> shift;
		if (shape.depth == 0) {
			shape.depth = 1;
		}
	} else {
		shape.depth = 1;
	}
	shape.mip_levels = level_count;
	if (type == 5 || type == 6) {
		shape.array_length = layer_count >= 6 ? layer_count / 6 : 1;
	} else {
		shape.array_length = layer_count;
	}

	struct rwm_texture *made = rwm_texture_new(vt, &shape);

	if (made != nullptr) {
		struct rwm_texture *root = root_texture(parent);
		__atomic_fetch_add(&root->refs, 1u, __ATOMIC_RELAXED);
		made->parent = root;
		made->in_place = root->in_place;
	}
	return made;
}

extern "C" bool
rwm_texture_set_swizzle(struct rwm_texture *texture, unsigned r, unsigned g, unsigned b, unsigned a)
{
	const struct rwm_air *air = rwm_air();

	if (texture == nullptr || texture->texture == nullptr || air->texture_set_swizzle == nullptr) {
		return false;
	}
	return air->texture_set_swizzle(texture->texture, r, g, b, a) == 0;
}

extern "C" void
rwm_texture_free(struct rwm_texture *texture)
{
	if (texture == nullptr) {
		return;
	}
	if (__atomic_sub_fetch(&texture->refs, 1u, __ATOMIC_ACQ_REL) == 0u) {
		delete texture;
	}
}

extern "C" struct rwa_texture *
rwm_texture_mesa(const struct rwm_texture *texture)
{
	return texture->texture;
}

extern "C" const struct rwa_texture_shape *
rwm_texture_shape(const struct rwm_texture *texture)
{
	return &texture->shape;
}

/*
 * The copy-IN road: a surface another process draws (a widget's, a layer's backing store) that cannot
 * be laid under a texture as it is -- rows not a multiple of 64 bytes, or a format the import does not
 * serve ('LA08') -- is copied into the library's own texture, again before every command buffer that
 * samples it once the surface has changed (its seed). Before, such a texture was made empty and stayed
 * so: the widgets' solid squares (24 October).
 */
extern "C" void
rwm_texture_copy_in_from(struct rwm_texture *texture, IOSurfaceRef surface, bool two_planes)
{
	if (texture->source != nullptr) {
		CFRelease(texture->source);
	}
	texture->source = (IOSurfaceRef)CFRetain(surface);
	texture->source_seed = IOSurfaceGetSeed(surface) - 1;
	texture->source_two_planes = two_planes;
}

extern "C" void
rwm_texture_copy_in_once(struct rwm_texture *texture, IOSurfaceRef surface)
{
	if (texture == nullptr || surface == nullptr || texture->source != nullptr) {
		return;
	}
	texture->source = surface;
	texture->source_seed = IOSurfaceGetSeed(surface) - 1;
	texture->source_two_planes = false;
	size_t bytes = 0;
	char ignored[128] = { 0 };
	(void)rwm_texture_copy_in(texture, &bytes, ignored, sizeof(ignored));
	texture->source = nullptr;
	texture->source_seed = 0;
}

extern "C" int
rwm_texture_copy_in(struct rwm_texture *texture, size_t *bytes, char *why, size_t why_size)
{
	texture = root_texture(texture);
	if (texture == nullptr) {
		if (bytes != nullptr) {
			*bytes = 0;
		}
		return 0;
	}
	const struct rwm_air *air = rwm_air();
	const unsigned width = texture->shape.width, height = texture->shape.height;
	const unsigned origin[3] = { 0, 0, 0 }, size[3] = { width, height, 1 };

	*bytes = 0;
	if (texture->source == nullptr || air->texture_write == nullptr) {
		return 0;
	}

	uint32_t seed = IOSurfaceGetSeed(texture->source);

	if (seed != 0 && seed == texture->source_seed) {
		return 0;               /* (a surface whose seed never moves is copied every time) */
	}

	surface_lock lock(texture->source, kIOSurfaceLockReadOnly);

	if (!lock.held()) {
		return 0;
	}

	const plane first = plane_of(texture->source, 0);
	const void *texels = first.base;
	size_t row = first.row;
	block packed;

	/*
	 * A YCbCr surface in two planes ('420f', '420v': the wallpaper, photographs), which Metal samples
	 * as one texture of format 500 -- (Y, Cb, Cr) out of the sampler, and QuartzCore's shader
	 * converting with its own matrix (fc_has_ycbcr_matrix). Here it is an RGBA8 texture holding
	 * exactly that: Y in red, the chroma of its 2 x 2 block in green and blue.
	 */
	if (texture->source_two_planes) {
		const plane second = plane_of(texture->source, 1);
		/* a byte of Y per texel; a pair (Cb, Cr) per two texels, a row of them per two rows */
		const size_t chroma_bytes = (size_t)((width - 1) / 2) * 2 + 2, chroma_rows = (height - 1) / 2 + 1;

		if (width == 0 || height == 0 || !covers(texture->source, first, width, height) ||
		    !covers(texture->source, second, chroma_bytes, chroma_rows)) {
			snprintf(why, why_size, "the two-plane surface (%zux%zu, %zu and %zu bytes a row) is smaller "
				 "than its %ux%u texture", first.width, first.height, first.row, second.row, width,
				 height);
			return -1;
		}

		const uint8_t *luma = first.base, *chroma = second.base;
		const size_t luma_row = first.row, chroma_row = second.row;

		packed.reset((uint8_t *)malloc((size_t)width * height * 4));
		if (packed == nullptr) {
			return 0;
		}
		for (unsigned y = 0; y < height; y++) {
			const uint8_t *l = luma + y * luma_row, *c = chroma + (y / 2) * chroma_row;
			uint8_t *out = packed.get() + (size_t)y * width * 4;

			for (unsigned x = 0; x < width; x++) {
				out[4 * x + 0] = l[x];
				out[4 * x + 1] = c[(x / 2) * 2];
				out[4 * x + 2] = c[(x / 2) * 2 + 1];
				out[4 * x + 3] = 255;
			}
		}
		texels = packed.get();
		row = (size_t)width * 4;
	} else {
		/* the library reads `width` texels of the texture's format a row, rows `row` apart: that many
		 * bytes of every one of `height` rows inside the plane and the allocation, measured by the
		 * texture's own format and not the surface's element, which need not agree (the automated
		 * review's finding) */
		const size_t texel = texel_bytes(texture->shape.pixel_format);

		if (texel == 0) {
			snprintf(why, why_size, "a surface is copied into formats 115, 90, 80, 81, 70, 71, 30 and 10, not %u",
				 texture->shape.pixel_format);
			return -1;
		}
		if (width == 0 || height == 0 || width > first.width ||
		    !covers(texture->source, first, (size_t)width * texel, height)) {
			snprintf(why, why_size, "the surface (%zux%zu, %zu bytes a row) is smaller than its %ux%u "
				 "texture of format %u", first.width, first.height, first.row, width, height,
				 texture->shape.pixel_format);
			return -1;
		}
	}
	*bytes = row * height;
	if (air->texture_write(texture->texture, 0, 0, origin, size, texels, row, why, why_size) != 0) {
		return -1;
	}
	texture->source_seed = seed;
	return 0;
}

/*
 * The copy-BACK road, for a GPU whose kernel driver cannot hand an IOSurface over as GPU memory (the
 * Mali's: there is no HakiosGPU service, which is what kHakiosSurface lives on). The texture is then
 * the library's own, and what was drawn into it goes into the surface's memory at the end of each
 * command buffer that drew into it -- the one copy the drawable path exists to save, paid so that the
 * window server's frames reach the display at all.
 */
extern "C" void
rwm_texture_copy_back_to(struct rwm_texture *texture, IOSurfaceRef surface)
{
	if (texture->surface != nullptr) {
		CFRelease(texture->surface);
	}
	texture->surface = (IOSurfaceRef)CFRetain(surface);
}

extern "C" bool
rwm_texture_has_surface(const struct rwm_texture *texture)
{
	return texture != nullptr && texture->surface != nullptr;
}

extern "C" bool
rwm_texture_has_copy_in(const struct rwm_texture *texture)
{
	const struct rwm_texture *root = root_texture_const(texture);
	return root != nullptr && root->source != nullptr;
}

/*
 * What touches a texture's memory at once (-replaceRegion:, -getBytes:, a depth read) waits first for the buffers
 * committed before it: in Metal's order they come first, and on the driver's worker they are drawn later.
 */
namespace {

struct tex_io_ctx {
	struct rwm_texture *texture;
	unsigned level;
	unsigned slice;
	const unsigned *origin;
	const unsigned *size;
	const void *write_bytes;
	void *read_bytes;
	size_t stride;
	float *depth;
	uint8_t *stencil;
	bool ok;
};

void
tex_write_job(void *arg)
{
	auto *c = (tex_io_ctx *)arg;
	char why[256] = { 0 };

	if (rwm_air()->texture_write(c->texture->texture, c->level, c->slice, c->origin, c->size,
				     c->write_bytes, c->stride, why, sizeof(why)) != 0) {
		rwm_print("writing texels: %s\n", why);
		c->ok = false;
		return;
	}
	c->ok = true;
}

void
tex_read_job(void *arg)
{
	auto *c = (tex_io_ctx *)arg;
	char why[256] = { 0 };

	if (rwm_texture_has_copy_in(c->texture)) {
		size_t copied = 0;
		char cwhy[256] = { 0 };
		(void)rwm_texture_copy_in(c->texture, &copied, cwhy, sizeof(cwhy));
	}
	if (rwm_air()->texture_read(c->texture->texture, c->level, c->slice, c->origin, c->size,
				    c->read_bytes, c->stride, why, sizeof(why)) != 0) {
		rwm_print("reading texels: %s\n", why);
		c->ok = false;
		return;
	}
	c->ok = true;
}

void
tex_read_depth_job(void *arg)
{
	auto *c = (tex_io_ctx *)arg;
	char why[256] = { 0 };

	if (rwm_air()->depth_read(c->texture->texture, 0, 0, c->origin, c->size,
				  c->depth, c->stencil, why, sizeof(why)) != 0) {
		rwm_print("reading the depth of a texture: %s\n", why);
		c->ok = false;
		return;
	}
	c->ok = true;
}

} // namespace

extern "C" bool
rwm_texture_write(struct rwm_texture *texture, unsigned level, unsigned slice, const unsigned origin[3],
		  const unsigned size[3], const void *bytes, size_t stride)
{
	tex_io_ctx ctx = { texture, level, slice, origin, size, bytes, nullptr, stride, nullptr, nullptr, false };

	rwm_worker_run_sync(tex_write_job, &ctx);
	return ctx.ok;
}

extern "C" bool
rwm_texture_read(struct rwm_texture *texture, unsigned level, unsigned slice, const unsigned origin[3],
		 const unsigned size[3], void *bytes, size_t stride)
{
	tex_io_ctx ctx = { texture, level, slice, origin, size, nullptr, bytes, stride, nullptr, nullptr, false };

	rwm_worker_run_sync(tex_read_job, &ctx);
	return ctx.ok;
}

/* a depth/stencil texture by aspect, which Metal's -getBytes: has no way to name and the library's texture read
 * refuses by name */
extern "C" bool
rwm_texture_read_depth(struct rwm_texture *texture, const unsigned origin[3], const unsigned size[3], float *depth,
		       uint8_t *stencil)
{
	const struct rwm_air *air = rwm_air();

	if (air->depth_read == nullptr) {
		rwm_print("this compiler library has no rwa_depth_read, so it is "
			  "older than this driver and cannot say what a depth buffer holds\n");
		return false;
	}
	tex_io_ctx ctx = { texture, 0, 0, origin, size, nullptr, nullptr, 0, depth, stencil, false };

	rwm_worker_run_sync(tex_read_depth_job, &ctx);
	return ctx.ok;
}

extern "C" uint32_t
rwm_texture_in_place(const struct rwm_texture *texture)
{
	return texture->in_place;
}

extern "C" void
rwm_texture_set_in_place(struct rwm_texture *texture, uint32_t surface)
{
	texture->in_place = surface;
}

extern "C" uint32_t
rwm_texture_source_surface_id(const struct rwm_texture *texture)
{
	const struct rwm_texture *root = root_texture_const(texture);
	if (root == nullptr) {
		return 0;
	}
	if (root->in_place != 0) {
		return root->in_place;
	}
	return root->source != nullptr ? IOSurfaceGetID(root->source) : 0;
}

extern "C" int
rwm_texture_sync_surface(struct rwm_texture *texture, char *why, size_t why_size)
{
	if (texture == nullptr) {
		return 0;
	}
	const struct rwm_air *air = rwm_air();
	const unsigned origin[3] = { 0, 0, 0 };
	const unsigned size[3] = { texture->shape.width, texture->shape.height, 1 };
	const size_t bpp = texel_bytes(texture->shape.pixel_format);
	const size_t rows = texture->shape.height;
	IOSurfaceRef surface = texture->surface;
	char inner[256] = { 0 };

	if (surface == nullptr || air->texture_read == nullptr) {
		return 0;
	}
	if (bpp == 0) {
		snprintf(why, why_size, "copy-back format %u has no known texel size", texture->shape.pixel_format);
		return -1;
	}
	const size_t row = (size_t)texture->shape.width * bpp;
	/* one buffer per call: the window server commits from more than one thread, and a buffer
	   shared between them was freed under a copy (signal 11 in memmove) */
	block scratch((uint8_t *)malloc(row * rows));

	if (scratch == nullptr || air->texture_read(texture->texture, 0, 0, origin, size, scratch.get(),
						     row /* bytes per row */, inner, sizeof(inner)) != 0) {
		snprintf(why, why_size, "the frame could not be read: %s", inner);
		return -1;
	}

	surface_lock lock(surface, 0);

	if (!lock.held()) {
		snprintf(why, why_size, "the surface could not be locked");
		return -1;
	}
	/* a surface without planes answers the plane calls with zero: the whole-surface ones */
	const bool planar = IOSurfaceGetPlaneCount(surface) > 0;
	uint8_t *base = (uint8_t *)(planar ? IOSurfaceGetBaseAddressOfPlane(surface, 0)
					   : IOSurfaceGetBaseAddress(surface));
	const size_t pitch = planar ? IOSurfaceGetBytesPerRowOfPlane(surface, 0) : IOSurfaceGetBytesPerRow(surface);
	const size_t height = planar ? IOSurfaceGetHeightOfPlane(surface, 0) : IOSurfaceGetHeight(surface);
	const size_t alloc = IOSurfaceGetAllocSize(surface), copy = row < pitch ? row : pitch;

	for (size_t y = 0; base != nullptr && pitch != 0 && y < rows && y < height &&
	     y * pitch + copy <= alloc; y++) {
		memcpy(base + y * pitch, scratch.get() + y * row, copy);
	}
	if (texture->source == surface) {
		texture->source_seed = IOSurfaceGetSeed(surface);
	}
	return 0;
}

extern "C" bool
rwm_format_block(unsigned pixel_format, unsigned *block_w, unsigned *block_h, unsigned *bytes_per_block)
{
	const unsigned fmt = rwm_known_format(pixel_format);
	unsigned bw = 1, bh = 1, bpb = 0;

	switch (fmt) {
	case 1:
	case 10: case 11: case 12: case 13: case 14:
		bpb = 1; break;
	case 20: case 22: case 23: case 24: case 25:
	case 30: case 31: case 32: case 33: case 34:
	case 40: case 41: case 42: case 43:
		bpb = 2; break;
	case 53: case 54: case 55:
	case 60: case 62: case 63: case 64: case 65:
	case 70: case 71: case 72: case 73: case 74:
	case 80: case 81:
	case 90: case 91: case 92: case 93: case 94:
		bpb = 4; break;
	case 103: case 104: case 105:
	case 110: case 112: case 113: case 114: case 115:
		bpb = 8; break;
	case 123: case 124: case 125:
		bpb = 16; break;
	/* Run 9A: ETC2 / EAC (4x4 blocks, 8 or 16 bytes) */
	case 170: case 172:
	case 180: case 181: case 182: case 183:
		bw = 4; bh = 4; bpb = 8; break;
	case 174: case 176: case 178: case 179:
		bw = 4; bh = 4; bpb = 16; break;
	/* Run 9A: ASTC 2D sRGB (186..200) & LDR (204..218) */
	case 186: case 204: bw = 4;  bh = 4;  bpb = 16; break;
	case 187: case 205: bw = 5;  bh = 4;  bpb = 16; break;
	case 188: case 206: bw = 5;  bh = 5;  bpb = 16; break;
	case 189: case 207: bw = 6;  bh = 5;  bpb = 16; break;
	case 190: case 208: bw = 6;  bh = 6;  bpb = 16; break;
	case 192: case 210: bw = 8;  bh = 5;  bpb = 16; break;
	case 193: case 211: bw = 8;  bh = 6;  bpb = 16; break;
	case 194: case 212: bw = 8;  bh = 8;  bpb = 16; break;
	case 195: case 213: bw = 10; bh = 5;  bpb = 16; break;
	case 196: case 214: bw = 10; bh = 6;  bpb = 16; break;
	case 197: case 215: bw = 10; bh = 8;  bpb = 16; break;
	case 198: case 216: bw = 10; bh = 10; bpb = 16; break;
	case 199: case 217: bw = 12; bh = 10; bpb = 16; break;
	case 200: case 218: bw = 12; bh = 12; bpb = 16; break;
	default:
		return false;
	}
	if (block_w != nullptr) {
		*block_w = bw;
	}
	if (block_h != nullptr) {
		*block_h = bh;
	}
	if (bytes_per_block != nullptr) {
		*bytes_per_block = bpb;
	}
	return true;
}

extern "C" bool
rwm_tight_level(size_t width, size_t height, unsigned levels, unsigned bw, unsigned bh, unsigned bytes,
		unsigned level, size_t *offset, size_t *row_bytes, size_t *rows)
{
	size_t at = 0;

	if (bw == 0 || bh == 0 || bytes == 0 || width == 0 || height == 0 || levels == 0) {
		return false;
	}
	for (unsigned l = 0; l < levels; l++) {
		const unsigned shift = l < 31 ? l : 31;
		const size_t w = (width >> shift) > 0 ? (width >> shift) : 1;
		const size_t h = (height >> shift) > 0 ? (height >> shift) : 1;
		size_t blocks_w = 0, blocks_h = 0, row = 0, level_bytes = 0;

		if (__builtin_add_overflow(w, (size_t)(bw - 1), &blocks_w) ||
		    __builtin_add_overflow(h, (size_t)(bh - 1), &blocks_h)) {
			return false;
		}
		blocks_w /= bw;
		blocks_h /= bh;
		if (__builtin_mul_overflow(blocks_w, (size_t)bytes, &row) ||
		    __builtin_mul_overflow(row, blocks_h, &level_bytes)) {
			return false;
		}
		if (l == level) {
			if (offset != nullptr) *offset = at;
			if (row_bytes != nullptr) *row_bytes = row;
			if (rows != nullptr) *rows = blocks_h;
			return true;
		}
		if (__builtin_add_overflow(at, level_bytes, &at)) {
			return false;
		}
	}
	if (offset != nullptr) *offset = at;
	if (row_bytes != nullptr) *row_bytes = 0;
	if (rows != nullptr) *rows = 0;
	return true;
}

extern "C" bool
rwm_texture_upload_nocopy(struct rwm_texture *texture, const void *bytes, size_t length)
{
	unsigned bw = 1, bh = 1, bpb = 0;

	if (texture == nullptr || bytes == nullptr) {
		return false;
	}
	const struct rwa_texture_shape *sh = rwm_texture_shape(texture);
	const unsigned levels = sh->mip_levels > 0 ? sh->mip_levels : 1;
	const unsigned arr = sh->array_length > 0 ? sh->array_length : 1;
	const unsigned depth = sh->depth > 0 ? sh->depth : 1;
	const unsigned samples = sh->sample_count > 0 ? sh->sample_count : 1;
	const size_t width = sh->width;
	const size_t height = sh->type == 0 ? 1 : sh->height;

	if (!rwm_format_block(sh->pixel_format, &bw, &bh, &bpb) ||
	    (sh->type != 0 && sh->type != 2) || arr != 1 || depth != 1 || samples != 1 ||
	    width == 0 || height == 0) {
		return false;
	}
	if (levels > 1 || bw > 1 || bh > 1) {
		size_t total = 0, row = 0, rows = 0;

		if (!rwm_tight_level(width, height, levels, bw, bh, bpb, levels, &total, &row, &rows) ||
		    length < total) {
			rwm_print("refused: no-copy mipmapped texture %zux%zu (%u levels) over %zu bytes (needs %zu)\n",
				  width, height, levels, length, total);
			return false;
		}
		for (unsigned l = 0; l < levels; l++) {
			size_t off = 0;
			const unsigned shift = l < 31 ? l : 31;
			const unsigned lw = (unsigned)((width >> shift) > 0 ? (width >> shift) : 1);
			const unsigned lh = sh->type == 0 ? 1u : (unsigned)((height >> shift) > 0 ? (height >> shift) : 1);
			const unsigned origin[3] = { 0, 0, 0 };
			const unsigned size[3] = { lw, lh, 1 };

			if (!rwm_tight_level(width, height, levels, bw, bh, bpb, l, &off, &row, &rows) ||
			    !rwm_texture_write(texture, l, 0, origin, size, (const uint8_t *)bytes + off, row)) {
				return false;
			}
		}
		return true;
	}

	size_t min_row = 0, needed = 0;
	if (__builtin_mul_overflow((width + bw - 1) / bw, (size_t)bpb, &min_row) || min_row == 0) {
		return false;
	}
	size_t tight_total = 0;
	const bool page_rounded = height > 1 && (length & 4095u) == 0 &&
	    !__builtin_mul_overflow(min_row, height, &tight_total) && length > tight_total;
	const size_t pitch = page_rounded ? min_row : (length / height);

	if (pitch < min_row ||
	    __builtin_mul_overflow(height - 1, pitch, &needed) || __builtin_add_overflow(needed, min_row, &needed) ||
	    needed > length) {
		rwm_print("refused: no-copy texture %zux%zu over %zu bytes (pitch %zu < min row %zu)\n",
			  width, height, length, pitch, min_row);
		return false;
	}
	const unsigned origin[3] = { 0, 0, 0 };
	const unsigned size[3] = { (unsigned)width, (unsigned)height, 1 };

	return rwm_texture_write(texture, 0, 0, origin, size, bytes, pitch);
}

extern "C" bool
rwm_texture_upload_buffer(struct rwm_texture *texture, const void *buffer_contents, size_t buffer_length,
			  size_t offset, size_t bytes_per_row)
{
	unsigned bw = 1, bh = 1, bpb = 0;

	if (texture == nullptr || buffer_contents == nullptr || offset > buffer_length) {
		return false;
	}
	const struct rwa_texture_shape *sh = rwm_texture_shape(texture);
	const unsigned levels = sh->mip_levels > 0 ? sh->mip_levels : 1;
	const unsigned arr = sh->array_length > 0 ? sh->array_length : 1;
	const unsigned depth = sh->depth > 0 ? sh->depth : 1;
	const unsigned samples = sh->sample_count > 0 ? sh->sample_count : 1;
	const size_t width = sh->width;
	const size_t height = sh->type == 0 ? 1 : sh->height;

	if (!rwm_format_block(sh->pixel_format, &bw, &bh, &bpb) ||
	    (sh->type != 0 && sh->type != 2) || levels != 1 || arr != 1 || depth != 1 || samples != 1 ||
	    width == 0 || height == 0) {
		return false;
	}

	size_t min_row = 0, span = 0;
	const size_t avail = buffer_length - offset;

	if (__builtin_mul_overflow((width + bw - 1) / bw, (size_t)bpb, &min_row) ||
	    bytes_per_row < min_row ||
	    __builtin_mul_overflow(height - 1, bytes_per_row, &span) ||
	    __builtin_add_overflow(span, min_row, &span) ||
	    span > avail) {
		rwm_print("refused: buffer-backed texture %zux%zu fmt %u row %zu offset %zu exceeds buffer (%zu bytes)\n",
			  width, height, sh->pixel_format, bytes_per_row, offset, buffer_length);
		return false;
	}
	const unsigned origin[3] = { 0, 0, 0 };
	const unsigned size[3] = { (unsigned)width, (unsigned)height, 1 };

	return rwm_texture_write(texture, 0, 0, origin, size, (const uint8_t *)buffer_contents + offset, bytes_per_row);
}
