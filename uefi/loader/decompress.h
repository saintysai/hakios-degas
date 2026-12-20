/*
 * Freestanding strict-align decompressors for degas_xnu_loader:
 *   1. XNUZ (LZ4 raw block + 16-byte header + IEEE CRC32)
 *   2. Gzip (RFC 1952 + RFC 1951 DEFLATE: stored, fixed, dynamic Huffman)
 */
#ifndef DEGAS_DECOMPRESS_H
#define DEGAS_DECOMPRESS_H

#include <stdint.h>
#include <stddef.h>

#define XNUZ_MAGIC 0x5A554E58u /* "XNUZ" */

static uint32_t
rd_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint16_t
rd_le16(const uint8_t *p)
{
	return (uint16_t)((uint32_t)p[0] | ((uint32_t)p[1] << 8));
}

static uint32_t
crc32_ieee(const uint8_t *data, size_t len)
{
	static uint32_t table[256];
	static int table_ready = 0;

	if (!table_ready) {
		for (uint32_t i = 0; i < 256; i++) {
			uint32_t c = i;
			for (int k = 0; k < 8; k++) {
				c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
			}
			table[i] = c;
		}
		table_ready = 1;
	}
	uint32_t c = 0xFFFFFFFFu;
	for (size_t i = 0; i < len; i++) {
		c = table[(c ^ data[i]) & 0xFFu] ^ (c >> 8);
	}
	return c ^ 0xFFFFFFFFu;
}

/* Raw LZ4 block decoder (strict-align byte-safe). Returns decoded length, or 0 on error. */
static size_t
lz4_decompress_block(const uint8_t *src, size_t src_len, uint8_t *dst, size_t dst_cap)
{
	size_t ip = 0, op = 0;

	while (ip < src_len) {
		uint8_t token = src[ip++];
		size_t lit_len = token >> 4;
		if (lit_len == 15) {
			uint8_t s;
			do {
				if (ip >= src_len) {
					return 0;
				}
				s = src[ip++];
				lit_len += s;
			} while (s == 255);
		}
		if (ip + lit_len > src_len || op + lit_len > dst_cap) {
			return 0;
		}
		for (size_t i = 0; i < lit_len; i++) {
			dst[op++] = src[ip++];
		}
		if (ip == src_len) {
			break;
		}
		if (ip + 2 > src_len) {
			return 0;
		}
		size_t offset = (size_t)rd_le16(src + ip);
		ip += 2;
		if (offset == 0 || offset > op) {
			return 0;
		}
		size_t match_len = (token & 0x0Fu) + 4u;
		if ((token & 0x0Fu) == 15u) {
			uint8_t s;
			do {
				if (ip >= src_len) {
					return 0;
				}
				s = src[ip++];
				match_len += s;
			} while (s == 255);
		}
		if (op + match_len > dst_cap) {
			return 0;
		}
		for (size_t i = 0; i < match_len; i++) {
			dst[op] = dst[op - offset];
			op++;
		}
	}
	return op;
}

/* ---- RFC 1951 DEFLATE + RFC 1952 Gzip decompressor ---- */

struct inf_tree {
	uint16_t count[16];
	uint16_t symbol[288];
};

struct inf_state {
	const uint8_t *src;
	size_t src_len;
	size_t src_pos;
	uint32_t bitbuf;
	int bitcnt;
	uint8_t *dst;
	size_t dst_cap;
	size_t dst_pos;
	struct inf_tree lit_tree;
	struct inf_tree dist_tree;
	struct inf_tree clen_tree;
};

static int
inf_bits(struct inf_state *s, int n)
{
	while (s->bitcnt < n) {
		if (s->src_pos >= s->src_len) {
			return -1;
		}
		s->bitbuf |= (uint32_t)s->src[s->src_pos++] << s->bitcnt;
		s->bitcnt += 8;
	}
	int v = (int)(s->bitbuf & ((1u << n) - 1u));
	s->bitbuf >>= n;
	s->bitcnt -= n;
	return v;
}

static int
inf_build_tree(struct inf_tree *t, const uint8_t *lengths, int num)
{
	uint16_t offs[16];
	int i;

	for (i = 0; i < 16; i++) {
		t->count[i] = 0;
	}
	for (i = 0; i < num; i++) {
		if (lengths[i] > 15) {
			return -1;
		}
		t->count[lengths[i]]++;
	}
	t->count[0] = 0;
	uint16_t sum = 0;
	for (i = 1; i < 16; i++) {
		offs[i] = sum;
		sum = (uint16_t)(sum + t->count[i]);
	}
	for (i = 0; i < num; i++) {
		if (lengths[i] != 0) {
			t->symbol[offs[lengths[i]]++] = (uint16_t)i;
		}
	}
	return 0;
}

static int
inf_decode(struct inf_state *s, const struct inf_tree *t)
{
	int code = 0, first = 0, index = 0;

	for (int len = 1; len <= 15; len++) {
		int bit = inf_bits(s, 1);
		if (bit < 0) {
			return -1;
		}
		code |= bit;
		int count = t->count[len];
		if (code - count < first) {
			return (int)t->symbol[index + (code - first)];
		}
		index += count;
		first = (first + count) << 1;
		code <<= 1;
	}
	return -1;
}

static int
inf_inflate_codes(struct inf_state *s, const struct inf_tree *lt, const struct inf_tree *dt)
{
	static const uint16_t len_base[29] = {
		3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
		35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258
	};
	static const uint8_t len_extra[29] = {
		0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
		3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0
	};
	static const uint16_t dist_base[30] = {
		1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
		257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577
	};
	static const uint8_t dist_extra[30] = {
		0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
		7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13
	};

	for (;;) {
		int sym = inf_decode(s, lt);
		if (sym < 0) {
			return -1;
		}
		if (sym < 256) {
			if (s->dst_pos >= s->dst_cap) {
				return -1;
			}
			s->dst[s->dst_pos++] = (uint8_t)sym;
		} else if (sym == 256) {
			return 0;
		} else {
			int lidx = sym - 257;
			if (lidx < 0 || lidx >= 29) {
				return -1;
			}
			int extra = len_extra[lidx] ? inf_bits(s, len_extra[lidx]) : 0;
			if (extra < 0) {
				return -1;
			}
			size_t length = (size_t)len_base[lidx] + (size_t)extra;

			int dsym = inf_decode(s, dt);
			if (dsym < 0 || dsym >= 30) {
				return -1;
			}
			int dextra = dist_extra[dsym] ? inf_bits(s, dist_extra[dsym]) : 0;
			if (dextra < 0) {
				return -1;
			}
			size_t dist = (size_t)dist_base[dsym] + (size_t)dextra;
			if (dist == 0 || dist > s->dst_pos || s->dst_pos + length > s->dst_cap) {
				return -1;
			}
			for (size_t i = 0; i < length; i++) {
				s->dst[s->dst_pos] = s->dst[s->dst_pos - dist];
				s->dst_pos++;
			}
		}
	}
}

static int
inf_fixed_block(struct inf_state *s)
{
	uint8_t llit[288], ldist[32];
	int i;

	for (i = 0; i < 144; i++) llit[i] = 8;
	for (; i < 256; i++) llit[i] = 9;
	for (; i < 280; i++) llit[i] = 7;
	for (; i < 288; i++) llit[i] = 8;
	for (i = 0; i < 32; i++) ldist[i] = 5;

	if (inf_build_tree(&s->lit_tree, llit, 288) != 0 ||
	    inf_build_tree(&s->dist_tree, ldist, 32) != 0) {
		return -1;
	}
	return inf_inflate_codes(s, &s->lit_tree, &s->dist_tree);
}

static int
inf_dynamic_block(struct inf_state *s)
{
	static const uint8_t order[19] = {
		16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15
	};
	uint8_t clen[19], lengths[288 + 32];
	int hlit = inf_bits(s, 5);
	int hdist = inf_bits(s, 5);
	int hclen = inf_bits(s, 4);

	if (hlit < 0 || hdist < 0 || hclen < 0) {
		return -1;
	}
	hlit += 257;
	hdist += 1;
	hclen += 4;
	if (hlit > 286 || hdist > 30) {
		return -1;
	}
	for (int i = 0; i < 19; i++) {
		clen[i] = 0;
	}
	for (int i = 0; i < hclen; i++) {
		int v = inf_bits(s, 3);
		if (v < 0) {
			return -1;
		}
		clen[order[i]] = (uint8_t)v;
	}
	if (inf_build_tree(&s->clen_tree, clen, 19) != 0) {
		return -1;
	}
	int total = hlit + hdist;
	int idx = 0;
	while (idx < total) {
		int sym = inf_decode(s, &s->clen_tree);
		if (sym < 0) {
			return -1;
		}
		if (sym < 16) {
			lengths[idx++] = (uint8_t)sym;
		} else {
			uint8_t rep_val = 0;
			int rep_cnt = 0;
			if (sym == 16) {
				if (idx == 0) {
					return -1;
				}
				int e = inf_bits(s, 2);
				if (e < 0) return -1;
				rep_val = lengths[idx - 1];
				rep_cnt = 3 + e;
			} else if (sym == 17) {
				int e = inf_bits(s, 3);
				if (e < 0) return -1;
				rep_cnt = 3 + e;
			} else if (sym == 18) {
				int e = inf_bits(s, 7);
				if (e < 0) return -1;
				rep_cnt = 11 + e;
			} else {
				return -1;
			}
			if (idx + rep_cnt > total) {
				return -1;
			}
			while (rep_cnt-- > 0) {
				lengths[idx++] = rep_val;
			}
		}
	}
	if (inf_build_tree(&s->lit_tree, lengths, hlit) != 0 ||
	    inf_build_tree(&s->dist_tree, lengths + hlit, hdist) != 0) {
		return -1;
	}
	return inf_inflate_codes(s, &s->lit_tree, &s->dist_tree);
}

static int
inf_stored_block(struct inf_state *s)
{
	/* Discard remaining bits in current byte */
	s->bitbuf = 0;
	s->bitcnt = 0;
	if (s->src_pos + 4 > s->src_len) {
		return -1;
	}
	uint16_t len = rd_le16(s->src + s->src_pos);
	uint16_t nlen = rd_le16(s->src + s->src_pos + 2);
	s->src_pos += 4;
	if ((uint16_t)(len ^ 0xFFFFu) != nlen) {
		return -1;
	}
	if (s->src_pos + len > s->src_len || s->dst_pos + len > s->dst_cap) {
		return -1;
	}
	for (uint16_t i = 0; i < len; i++) {
		s->dst[s->dst_pos++] = s->src[s->src_pos++];
	}
	return 0;
}

static size_t
gzip_parse_header_and_size(const uint8_t *src, size_t src_len, size_t *data_off, uint32_t *out_crc, uint32_t *out_isize)
{
	if (src_len < 18 || src[0] != 0x1Fu || src[1] != 0x8Bu || src[2] != 8u) {
		return 0;
	}
	uint8_t flg = src[3];
	size_t off = 10;
	if (flg & 0x04u) { /* FEXTRA */
		if (off + 2 > src_len - 8) return 0;
		uint16_t xlen = rd_le16(src + off);
		off += 2 + xlen;
	}
	if (flg & 0x08u) { /* FNAME */
		while (off < src_len - 8 && src[off] != 0) off++;
		if (off >= src_len - 8) return 0;
		off++;
	}
	if (flg & 0x10u) { /* FCOMMENT */
		while (off < src_len - 8 && src[off] != 0) off++;
		if (off >= src_len - 8) return 0;
		off++;
	}
	if (flg & 0x02u) { /* FHCRC */
		off += 2;
	}
	if (off >= src_len - 8) {
		return 0;
	}
	*data_off = off;
	*out_crc = rd_le32(src + src_len - 8);
	*out_isize = rd_le32(src + src_len - 4);
	return 1;
}

static size_t
gzip_decompress(const uint8_t *src, size_t src_len, uint8_t *dst, size_t dst_cap)
{
	static struct inf_state st;
	size_t off = 0;
	uint32_t expect_crc = 0, expect_size = 0;

	if (!gzip_parse_header_and_size(src, src_len, &off, &expect_crc, &expect_size)) {
		return 0;
	}
	st.src = src + off;
	st.src_len = src_len - off - 8;
	st.src_pos = 0;
	st.bitbuf = 0;
	st.bitcnt = 0;
	st.dst = dst;
	st.dst_cap = dst_cap;
	st.dst_pos = 0;

	int bfinal = 0;
	do {
		bfinal = inf_bits(&st, 1);
		int btype = inf_bits(&st, 2);
		if (bfinal < 0 || btype < 0) {
			return 0;
		}
		int rc = -1;
		if (btype == 0) {
			rc = inf_stored_block(&st);
		} else if (btype == 1) {
			rc = inf_fixed_block(&st);
		} else if (btype == 2) {
			rc = inf_dynamic_block(&st);
		}
		if (rc != 0) {
			return 0;
		}
	} while (!bfinal);

	if ((uint32_t)st.dst_pos != expect_size) {
		return 0;
	}
	if (crc32_ieee(dst, st.dst_pos) != expect_crc) {
		return 0;
	}
	return st.dst_pos;
}

#endif /* DEGAS_DECOMPRESS_H */
