// LZ4 block format (lz4.org's spec) for the pager's 64 KB chunks: a greedy single-probe compressor and a bounds-checked
// decompressor, written for this runtime. Chunks are exactly 64 KB, so every position fits in 16 bits and the hash
// table is 8 KB on the stack. tools/mem/lz4check.py decodes this compressor's output with the reference library.
#include "pager_lz4.h"

#include <string.h>

namespace pager_lz4 {
namespace {
constexpr int kMinMatch = 4, kLastLiterals = 5, kMfLimit = 12, kHashBits = 12;

inline uint32_t read32(const uint8_t* p) {
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}
inline uint32_t hash4(uint32_t v) { return (v * 2654435761u) >> (32 - kHashBits); }

inline uint8_t* put_length(uint8_t* op, size_t n) {
    while (n >= 255) {
        *op++ = 255;
        n -= 255;
    }
    *op++ = (uint8_t)n;
    return op;
}
}  // namespace

size_t compress(const uint8_t* src, size_t n, uint8_t* dst, size_t cap) {
    if (n > kMaxInput) return 0;
    uint16_t table[1 << kHashBits];
    memset(table, 0, sizeof table);
    const uint8_t* ip = src;
    const uint8_t* anchor = src;
    const uint8_t* const end = src + n;
    const uint8_t* const mflimit = n > kMfLimit ? end - kMfLimit : src;
    const uint8_t* const match_end = end - kLastLiterals;
    uint8_t* op = dst;
    uint8_t* const oend = dst + cap;
    if (n > kMfLimit) {
        ip++;  // position 0 is what every empty table slot points at
        while (ip < mflimit) {
            const uint32_t seq = read32(ip);
            const uint32_t h = hash4(seq);
            const uint8_t* ref = src + table[h];
            table[h] = (uint16_t)(ip - src);
            if (ref >= ip || read32(ref) != seq || ip - ref > 65535) {
                ip++;
                continue;
            }
            // extend the match backwards over pending literals, then forwards
            while (ip > anchor && ref > src && ip[-1] == ref[-1]) {
                ip--;
                ref--;
            }
            const uint8_t* m = ip + kMinMatch;
            const uint8_t* r = ref + kMinMatch;
            while (m < match_end && *m == *r) {
                m++;
                r++;
            }
            const size_t lit = (size_t)(ip - anchor), mlen = (size_t)(m - ip) - kMinMatch;
            if (op + 1 + lit / 255 + 1 + lit + 2 + mlen / 255 + 1 > oend) return 0;
            uint8_t* token = op++;
            *token = (uint8_t)((lit >= 15 ? 15 : lit) << 4);
            if (lit >= 15) op = put_length(op, lit - 15);
            memcpy(op, anchor, lit);
            op += lit;
            const uint16_t off = (uint16_t)(ip - ref);
            *op++ = (uint8_t)off;
            *op++ = (uint8_t)(off >> 8);
            *token |= (uint8_t)(mlen >= 15 ? 15 : mlen);
            if (mlen >= 15) op = put_length(op, mlen - 15);
            ip = m;
            anchor = ip;
            if (ip < mflimit) table[hash4(read32(ip - 2))] = (uint16_t)(ip - 2 - src);
        }
    }
    const size_t lit = (size_t)(end - anchor);
    if (op + 1 + lit / 255 + 1 + lit > oend) return 0;
    uint8_t* token = op++;
    *token = (uint8_t)((lit >= 15 ? 15 : lit) << 4);
    if (lit >= 15) op = put_length(op, lit - 15);
    memcpy(op, anchor, lit);
    op += lit;
    return (size_t)(op - dst);
}

bool decompress(const uint8_t* src, size_t n, uint8_t* dst, size_t out_n) {
    const uint8_t* ip = src;
    const uint8_t* const iend = src + n;
    uint8_t* op = dst;
    uint8_t* const oend = dst + out_n;
    while (ip < iend) {
        const uint8_t token = *ip++;
        size_t lit = token >> 4;
        if (lit == 15) {
            uint8_t b;
            do {
                if (ip >= iend) return false;
                b = *ip++;
                lit += b;
            } while (b == 255);
        }
        if (lit > (size_t)(iend - ip) || lit > (size_t)(oend - op)) return false;
        memcpy(op, ip, lit);
        op += lit;
        ip += lit;
        if (ip >= iend) break;  // the last sequence has literals only
        if (iend - ip < 2) return false;
        const size_t off = (size_t)ip[0] | ((size_t)ip[1] << 8);
        ip += 2;
        if (!off || off > (size_t)(op - dst)) return false;
        size_t mlen = token & 15;
        if (mlen == 15) {
            uint8_t b;
            do {
                if (ip >= iend) return false;
                b = *ip++;
                mlen += b;
            } while (b == 255);
        }
        mlen += kMinMatch;
        if (mlen > (size_t)(oend - op)) return false;
        const uint8_t* m = op - off;
        if (off >= mlen) {
            memcpy(op, m, mlen);
            op += mlen;
        } else {
            for (size_t i = 0; i < mlen; i++) *op++ = m[i];  // overlapping copy repeats the pattern
        }
    }
    return op == oend;
}
}  // namespace pager_lz4
