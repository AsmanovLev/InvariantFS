/* Deterministic LZNT1 STANDARD for NTFS compression units. */
#ifndef INVFS_LZNT1_H
#define INVFS_LZNT1_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define INVFS_LZNT1_CHUNK 4096u
#define INVFS_LZNT1_UNIT 65536u
#define INVFS_LZNT1_BOUND (INVFS_LZNT1_UNIT + 2u * (INVFS_LZNT1_UNIT / INVFS_LZNT1_CHUNK))

static inline unsigned invfs_lznt1_token_shift(size_t pos)
{
    unsigned shift = 12;
    while (pos > (size_t)1 << (16 - shift)) shift--;
    return shift;
}

static inline size_t invfs_lznt1_encode(const uint8_t *src, size_t len,
                                       uint8_t *out, size_t cap)
{
    size_t off = 0, total = 0;
    if (!len || len > INVFS_LZNT1_UNIT) return 0;
    while (off < len) {
        uint16_t bucket[4096][2] = {{0}};
        uint8_t payload[INVFS_LZNT1_CHUNK];
        size_t n = len - off, pos = 0, used = 0;
        const uint8_t *chunk = src + off;
        unsigned hdr;
        if (n > INVFS_LZNT1_CHUNK) n = INVFS_LZNT1_CHUNK;
        while (pos < n && used < sizeof payload) {
            size_t flag = used++;
            unsigned bit;
            payload[flag] = 0;
            for (bit = 0; bit < 8 && pos < n && used < sizeof payload; bit++) {
                size_t best_len = 2, best_dist = 0;
                unsigned shift = invfs_lznt1_token_shift(pos);
                if (n - pos >= 3) {
                    unsigned h = (40543u * (((chunk[pos] << 4 ^ chunk[pos + 1])
                                            << 4) ^ chunk[pos + 2]) >> 4) & 4095u;
                    size_t max_len = ((size_t)1 << shift) + 2;
                    unsigned k;
                    if (max_len > n - pos) max_len = n - pos;
                    for (k = 0; k < 2 && best_len < max_len; k++) {
                        size_t candidate, match = 0;
                        if (!bucket[h][k]) continue;
                        candidate = bucket[h][k] - 1u;
                        while (match < max_len &&
                               chunk[candidate + match] == chunk[pos + match])
                            match++;
                        if (match > best_len) {
                            best_len = match;
                            best_dist = pos - candidate;
                        }
                    }
                    bucket[h][1] = bucket[h][0];
                    bucket[h][0] = (uint16_t)(pos + 1);
                }
                if (best_dist) {
                    unsigned token = (unsigned)((best_dist - 1) << shift) |
                                     (unsigned)(best_len - 3);
                    if (sizeof payload - used < 2) { used = sizeof payload; break; }
                    payload[flag] |= (uint8_t)(1u << bit);
                    payload[used++] = (uint8_t)token;
                    payload[used++] = (uint8_t)(token >> 8);
                    pos += best_len;
                } else {
                    payload[used++] = chunk[pos++];
                }
            }
        }
        if (used >= INVFS_LZNT1_CHUNK - 2) {
            hdr = 0x3000u | (unsigned)(n - 1);
            used = n;
        } else {
            hdr = 0xb000u | (unsigned)(used - 1);
            chunk = payload;
        }
        if (cap - total < used + 2) return 0;
        out[total] = (uint8_t)hdr;
        out[total + 1] = (uint8_t)(hdr >> 8);
        memcpy(out + total + 2, chunk, used);
        total += used + 2;
        off += n;
    }
    return total;
}

static inline int invfs_lznt1_decode(const uint8_t *src, size_t len,
                                    uint8_t *out, size_t want)
{
    size_t used = 0, off = 0;
    if (!want || want > INVFS_LZNT1_UNIT) return -1;
    while (off < want) {
        size_t end, pos = 0, n = want - off;
        unsigned hdr;
        if (n > INVFS_LZNT1_CHUNK) n = INVFS_LZNT1_CHUNK;
        if (len - used < 2) return -1;
        hdr = src[used] | ((unsigned)src[used + 1] << 8);
        used += 2;
        if (!hdr) {
            memset(out + off, 0, want - off);
            return 0;
        }
        if ((hdr & 0x7000u) != 0x3000u) return -1;
        end = used + (hdr & 0xfffu) + 1;
        if (end > len) return -1;
        if (!(hdr & 0x8000u)) {
            if (end - used > n) return -1;
            pos = end - used;
            memcpy(out + off, src + used, pos);
            used = end;
        } else {
            while (used < end && pos < n) {
                unsigned flags = src[used++], bit;
                for (bit = 0; bit < 8 && used < end && pos < n; bit++) {
                    if (flags & (1u << bit)) {
                        unsigned token, shift;
                        size_t dist, count;
                        if (end - used < 2 || !pos) return -1;
                        token = src[used] | ((unsigned)src[used + 1] << 8);
                        used += 2;
                        shift = invfs_lznt1_token_shift(pos);
                        dist = (token >> shift) + 1;
                        count = (token & ((1u << shift) - 1)) + 3;
                        if (dist > pos || count > n - pos) return -1;
                        while (count--) {
                            out[off + pos] = out[off + pos - dist];
                            pos++;
                        }
                    } else {
                        out[off + pos++] = src[used++];
                    }
                }
            }
            if (used != end || !pos) return -1;
        }
        memset(out + off + pos, 0, n - pos);
        off += n;
    }
    return 0;
}

#endif
