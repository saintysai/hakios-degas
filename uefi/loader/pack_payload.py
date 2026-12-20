#!/usr/bin/env python3
"""Pack XNUP payload, plus optional gzip (.gz) and XNUZ (LZ4 raw block + CRC32)."""
import argparse, gzip, struct, zlib


def lz4_compress_block(src: bytes) -> bytes:
    """Simple, 100% spec-compliant LZ4 block compressor in pure Python."""
    n = len(src)
    if n < 13:
        return _emit_literals(src)
    out = bytearray()
    ht = {}
    anchor = 0
    ip = 0
    mflimit = n - 12
    matchlimit = n - 5
    while ip < mflimit:
        h = struct.unpack_from('<I', src, ip)[0]
        key = ((h * 2654435761) & 0xFFFFFFFF) >> 16
        ref = ht.get(key, -1)
        ht[key] = ip
        if ref >= 0 and (ip - ref) <= 65535 and src[ref:ref + 4] == src[ip:ip + 4]:
            # Found a match!
            lit_len = ip - anchor
            mlen = 4
            while ip + mlen < matchlimit and src[ref + mlen] == src[ip + mlen]:
                mlen += 1
            offset = ip - ref
            tok_lit = lit_len if lit_len < 15 else 15
            tok_mat = (mlen - 4) if (mlen - 4) < 15 else 15
            out.append((tok_lit << 4) | tok_mat)
            if lit_len >= 15:
                rem = lit_len - 15
                while rem >= 255:
                    out.append(255)
                    rem -= 255
                out.append(rem)
            out.extend(src[anchor:ip])
            out.extend(struct.pack('<H', offset))
            if (mlen - 4) >= 15:
                rem = (mlen - 4) - 15
                while rem >= 255:
                    out.append(255)
                    rem -= 255
                out.append(rem)
            ip += mlen
            anchor = ip
        else:
            ip += 1
    # Final literals
    out.extend(_emit_literals(src[anchor:]))
    return bytes(out)


def _emit_literals(lit: bytes) -> bytes:
    ll = len(lit)
    out = bytearray()
    tok_lit = ll if ll < 15 else 15
    out.append(tok_lit << 4)
    if ll >= 15:
        rem = ll - 15
        while rem >= 255:
            out.append(255)
            rem -= 255
        out.append(rem)
    out.extend(lit)
    return bytes(out)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--in-xnup', required=True)
    ap.add_argument('--out-gz', default='')
    ap.add_argument('--out-xnuz', default='')
    args = ap.parse_args()

    raw = open(args.in_xnup, 'rb').read()
    assert raw[:4] == b'XNUP', 'input must be XNUP'

    if args.out_gz:
        gz = gzip.compress(raw, compresslevel=6, mtime=0)
        open(args.out_gz, 'wb').write(gz)
        print(f'wrote {args.out_gz}: {len(gz)} bytes (from {len(raw)} bytes)')

    if args.out_xnuz:
        comp = lz4_compress_block(raw)
        crc = zlib.crc32(raw) & 0xFFFFFFFF
        hdr = struct.pack('<4sIII', b'XNUZ', len(raw), len(comp), crc)
        open(args.out_xnuz, 'wb').write(hdr + comp)
        print(f'wrote {args.out_xnuz}: {len(hdr) + len(comp)} bytes (from {len(raw)} bytes)')


if __name__ == '__main__':
    main()
