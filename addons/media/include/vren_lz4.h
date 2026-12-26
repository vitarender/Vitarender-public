/* VitaRenderMedia: Minimal zero-dependency standard LZ4 block decompressor. */
#ifndef VREN_LZ4_H
#define VREN_LZ4_H

#include <stdint.h>
#include <stddef.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

static inline int vrenLz4DecompressBlock(const uint8_t *src, uint32_t src_len,
                                         uint8_t *dst, uint32_t dst_cap)
{
    const uint8_t *ip   = src;
    const uint8_t *iend = src + src_len;
    uint8_t       *op   = dst;
    uint8_t       *oend = dst + dst_cap;

    while (ip < iend) {
        uint32_t token   = *ip++;
        uint32_t lit_len = token >> 4;
        if (lit_len == 15u) {
            uint8_t s;
            do {
                if (ip >= iend) return -1;
                s = *ip++;
                lit_len += s;
            } while (s == 255u);
        }
        if ((size_t)(iend - ip) < lit_len || (size_t)(oend - op) < lit_len) {
            return -1;
        }
        if (lit_len) {
            memcpy(op, ip, lit_len);
            ip += lit_len;
            op += lit_len;
        }
        if (ip >= iend) break;

        if ((size_t)(iend - ip) < 2u) return -1;
        uint32_t offset = (uint32_t)ip[0] | ((uint32_t)ip[1] << 8);
        ip += 2;
        if (offset == 0u || (size_t)(op - dst) < offset) return -1;

        uint32_t match_len = (token & 0x0Fu) + 4u;
        if ((token & 0x0Fu) == 15u) {
            uint8_t s;
            do {
                if (ip >= iend) return -1;
                s = *ip++;
                match_len += s;
            } while (s == 255u);
        }
        if ((size_t)(oend - op) < match_len) return -1;

        const uint8_t *ref = op - offset;
        if (offset >= 8u && match_len <= offset) {
            memcpy(op, ref, match_len);
            op += match_len;
        } else if (offset >= 8u) {
            while (match_len >= 8u) {
                memcpy(op, ref, 8);
                op  += 8;
                ref += 8;
                match_len -= 8u;
            }
            while (match_len--) *op++ = *ref++;
        } else if (offset == 1u) {
            memset(op, *ref, match_len);
            op += match_len;
        } else {
            while (match_len--) *op++ = *ref++;
        }
    }
    return (int)(op - dst);
}

#ifdef __cplusplus
}
#endif

#endif /* VREN_LZ4_H */
