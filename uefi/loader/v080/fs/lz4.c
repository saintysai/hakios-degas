/* Part of the loader (included by loader.c, or by tests/fs on a computer): LZ4's block format, decompressed. */
/*
 * EROFS keeps a compressed file as LZ4 blocks ("pclusters"), each its own block with no frame around it. A block is
 * a run of sequences: a token (the high four bits a count of literals, the low four a match's length less 4; 15 in
 * either means more bytes of length follow, each added, until one is not 255), the literals, then the match as a
 * distance back (two bytes) into what was already written. The last sequence has literals only.
 *
 * OUT may hold data already, before START (a stream of linked blocks, Apple's for one): a match may reach back into
 * it. WANT is how much of the output the caller needs: decoding stops there, so a pcluster whose start alone an extent
 * takes ("partial decoding") costs no more than that. Every length is checked against both buffers: a damaged
 * block gives -1, never a write outside OUT.
 */

/* IN (LEN bytes) into OUT from START (ROOM bytes from there), WANT at most: the bytes written, or -1 */
FS_API int64_t
lz4_block_after(const uint8_t *in, uint64_t len, uint8_t *out, uint64_t start, uint64_t room, uint64_t want)
{
	const uint8_t *ip = in, *iend = in + len;
	uint64_t op = start;

	if (want > room)
		want = room;
	want += start;
	while (ip < iend && op < want) {
		unsigned token = *ip++;

		/* the literals */
		uint64_t run = token >> 4;
		if (run == 15) {
			unsigned b;
			do {
				if (ip >= iend)
					return -1;
				b = *ip++;
				run += b;
			} while (b == 255);
		}
		if (run > (uint64_t)(iend - ip))
			return -1;
		uint64_t take = run < want - op ? run : want - op;
		memcpy(out + op, ip, take);
		op += take;
		ip += run;
		if (ip >= iend || op >= want)
			break;          /* the last sequence (literals only), or enough */

		/* the match: a distance back into OUT, then its length */
		if (iend - ip < 2)
			return -1;
		uint64_t back = (uint64_t)ip[0] | (uint64_t)ip[1] << 8;
		ip += 2;
		if (back == 0 || back > op)
			return -1;
		uint64_t match = token & 15;
		if (match == 15) {
			unsigned b;
			do {
				if (ip >= iend)
					return -1;
				b = *ip++;
				match += b;
			} while (b == 255);
		}
		match += 4;
		if (match > want - op)
			match = want - op;
		/* byte by byte: a match may overlap what it writes (a distance of 1 repeats one byte) */
		for (uint64_t i = 0; i < match; i++, op++)
			out[op] = out[op - back];
	}
	return (int64_t)(op - start);
}

/* IN (LEN bytes) into OUT (ROOM bytes), WANT of them at most: the bytes written, or -1 */
FS_API int64_t
lz4_block(const uint8_t *in, uint64_t len, uint8_t *out, uint64_t room, uint64_t want)
{
	return lz4_block_after(in, len, out, 0, room, want);
}
