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

static inline size_t invfs_lznt1_encode_std(const uint8_t *src, size_t len,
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

static inline uint32_t invfs_lznt1_ntfs3g_hash(const uint8_t *p)
{
    uint32_t v = (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16);
    return (v * 0x1e35a7bdu) >> (32u - 14u);
}

static inline void invfs_lznt1_ntfs3g_ins(const uint8_t *raw, size_t n, size_t pos,
                                          size_t *ins_up_to,
                                          int16_t head[16384], int16_t prev[4096])
{
    if ((ptrdiff_t)pos > (ptrdiff_t)*ins_up_to && pos + 3u <= n) {
        size_t q = (*ins_up_to == (size_t)-1) ? 0u : (*ins_up_to + 1u);
        for (; q <= pos; q++) {
            uint32_t hq = invfs_lznt1_ntfs3g_hash(raw + q);
            prev[q] = head[hq];
            head[hq] = (int16_t)q;
        }
        *ins_up_to = pos;
    }
}

static inline size_t invfs_lznt1_ntfs3g_match(const uint8_t *raw, size_t n, size_t pos,
                                              const int16_t head[16384],
                                              const int16_t prev[4096],
                                              size_t *out_bd)
{
    if (pos + 3u >= n) return 0;
    unsigned shift = invfs_lznt1_token_shift(pos);
    size_t max_dist = (size_t)1u << (16u - shift);
    size_t max_len = ((size_t)1u << shift) + 2u;
    if (max_len > n - pos) max_len = n - pos;

    int idx = head[invfs_lznt1_ntfs3g_hash(raw + pos)];
    while (idx >= (int)pos) idx = prev[idx];
    size_t bl = 0, bd = 0;
    int steps = 0;
    while (idx >= 0 && steps < 24) {
        size_t dist = pos - (size_t)idx;
        if (dist > max_dist) break;
        if (raw[idx] == raw[pos] && raw[(size_t)idx + (1u % dist)] == raw[pos + 1] &&
            raw[(size_t)idx + (2u % dist)] == raw[pos + 2]) {
            size_t ml = 3;
            while (ml < max_len && raw[(size_t)idx + (ml % dist)] == raw[pos + ml]) ml++;
            if (ml > bl) {
                bl = ml;
                bd = dist;
                if (ml >= 18u || ml == max_len) break;
            }
        }
        idx = prev[idx];
        steps++;
    }
    *out_bd = bd;
    return bl;
}

static inline size_t invfs_lznt1_encode_ntfs3g(const uint8_t *src, size_t len,
                                              uint8_t *out, size_t cap)
{
    int16_t head[16384], prev[4096];
    size_t off = 0, total = 0;

    if (!len || len > INVFS_LZNT1_UNIT) return 0;
    while (off < len) {
        uint8_t payload[INVFS_LZNT1_CHUNK];
        size_t n = len - off, pos = 0, used = 0;
        size_t ins_up_to = (size_t)-1;
        const uint8_t *chunk = src + off;
        unsigned hdr;

        if (n > INVFS_LZNT1_CHUNK) n = INVFS_LZNT1_CHUNK;
        memset(head, -1, sizeof head);
        while (pos < n && used < sizeof payload) {
            size_t flag = used++;
            unsigned bit;
            payload[flag] = 0;
            for (bit = 0; bit < 8 && pos < n && used < sizeof payload; bit++) {
                size_t bd = 0, bl = 0;
                int use_lazy = 0;
                if (pos + 3u < n) {
                    invfs_lznt1_ntfs3g_ins(chunk, n, pos, &ins_up_to, head, prev);
                    bl = invfs_lznt1_ntfs3g_match(chunk, n, pos, head, prev, &bd);
                    if (bl >= 3u && bl <= 16u && pos + 4u < n) {
                        size_t bd2 = 0;
                        size_t bl2;
                        invfs_lznt1_ntfs3g_ins(chunk, n, pos + 1u, &ins_up_to, head, prev);
                        bl2 = invfs_lznt1_ntfs3g_match(chunk, n, pos + 1u, head, prev, &bd2);
                        if (bl2 >= bl + 1u) use_lazy = 1;
                    }
                }
                if (bl >= 3u && !use_lazy) {
                    unsigned shift = invfs_lznt1_token_shift(pos);
                    unsigned token = (unsigned)((bd - 1u) << shift) | (unsigned)(bl - 3u);
                    if (sizeof payload - used < 2) { used = sizeof payload; break; }
                    payload[flag] |= (uint8_t)(1u << bit);
                    payload[used++] = (uint8_t)token;
                    payload[used++] = (uint8_t)(token >> 8);
                    pos += bl;
                    if (n >= 3u) {
                        size_t cap_ins = (pos > 0) ? (pos - 1u) : 0u;
                        if (cap_ins > n - 3u) cap_ins = n - 3u;
                        invfs_lznt1_ntfs3g_ins(chunk, n, cap_ins, &ins_up_to, head, prev);
                    }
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

static inline size_t invfs_lznt1_encode_ex(const uint8_t *src, size_t len,
                                          uint8_t *out, size_t cap,
                                          unsigned engine)
{
    if (engine == 0) return invfs_lznt1_encode_std(src, len, out, cap);
    if (engine == 1) return invfs_lznt1_encode_ntfs3g(src, len, out, cap);
    return 0;
}

static inline size_t invfs_lznt1_encode(const uint8_t *src, size_t len,
                                       uint8_t *out, size_t cap)
{
    return invfs_lznt1_encode_std(src, len, out, cap);
}

static inline int invfs_lznt1_decode(const uint8_t *src, size_t len,
                                    uint8_t *out, size_t want)
{
    size_t used = 0, off = 0;
    if (!want || want > INVFS_LZNT1_UNIT) return -1;
    while (off < want) {
        size_t end, pos = 0, n = want - off;
        size_t cap;
        uint8_t tmp[INVFS_LZNT1_CHUNK];
        uint8_t *dst;
        unsigned hdr;
        if (n > INVFS_LZNT1_CHUNK) n = INVFS_LZNT1_CHUNK;
        cap = n < INVFS_LZNT1_CHUNK ? INVFS_LZNT1_CHUNK : n;
        dst = n < INVFS_LZNT1_CHUNK ? tmp : out + off;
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
            if (end - used > cap) return -1;
            pos = end - used;
            memcpy(dst, src + used, pos);
            used = end;
        } else {
            while (used < end && pos < cap) {
                unsigned flags = src[used++], bit;
                for (bit = 0; bit < 8 && used < end && pos < cap; bit++) {
                    if (flags & (1u << bit)) {
                        unsigned token, shift;
                        size_t dist, count;
                        if (end - used < 2 || !pos) return -1;
                        token = src[used] | ((unsigned)src[used + 1] << 8);
                        used += 2;
                        shift = invfs_lznt1_token_shift(pos);
                        dist = (token >> shift) + 1;
                        count = (token & ((1u << shift) - 1)) + 3;
                        if (dist > pos || count > cap - pos) return -1;
                        while (count--) {
                            dst[pos] = dst[pos - dist];
                            pos++;
                        }
                    } else {
                        dst[pos++] = src[used++];
                    }
                }
            }
            if (used != end || !pos) return -1;
        }
        if (n < INVFS_LZNT1_CHUNK) {
            size_t take = pos < n ? pos : n;
            memcpy(out + off, tmp, take);
            if (take < n) memset(out + off + take, 0, n - take);
        } else if (pos < n) {
            memset(out + off + pos, 0, n - pos);
        }
        off += n;
    }
    return 0;
}

#endif
