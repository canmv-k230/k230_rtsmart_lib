/* Copyright (c) 2026, Canaan Bright Sight Co., Ltd
 *
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Self-contained streaming RFC 1952 (gzip) / RFC 1951 (DEFLATE) decoder for
 * KFS1 compressed overlay entries. Zero external library dependencies; safe
 * to link alongside MicroPython's uzlib or any other zlib implementation.
 */
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define GZ_WIN_SIZE     32768u
#define GZ_WIN_MASK     (GZ_WIN_SIZE - 1u)
#define GZ_OUT_BUF_SIZE 4096u
#define GZ_MAX_BITS     15

typedef int (*ota_gunzip_out_fn)(void *ctx, const uint8_t *data, size_t len);

struct gz_huff {
    int16_t count[GZ_MAX_BITS + 1];
    int16_t sym[288];
};

enum gz_state {
    GZ_HDR_FIXED = 0,
    GZ_HDR_EXTRA_LEN,
    GZ_HDR_EXTRA,
    GZ_HDR_NAME,
    GZ_HDR_COMMENT,
    GZ_HDR_HCRC,
    GZ_BLK_HDR,
    GZ_STORED_HDR,
    GZ_STORED_DATA,
    GZ_DYN_HDR,
    GZ_DYN_CLENS,
    GZ_DYN_LENS,
    GZ_DYN_LENS_EXTRA,
    GZ_SYM,
    GZ_LEN_EXTRA,
    GZ_DIST_SYM,
    GZ_DIST_EXTRA,
    GZ_TRAILER,
    GZ_DONE,
    GZ_ERROR,
};

struct ota_gunzip {
    enum gz_state     st;
    ota_gunzip_out_fn out_cb;
    void             *out_ctx;
    uint64_t          max_out;
    uint64_t          total_out;

    /* Bitstream accumulator (bitcnt invariant: < 8 between states) */
    uint64_t bitbuf;
    int      bitcnt;

    /* Resumable canonical Huffman decode state */
    uint32_t h_code;
    uint32_t h_first;
    int      h_idx;
    int      h_len;

    /* Header / trailer / stored block scratch */
    uint8_t  hdr[10];
    uint32_t hdr_pos;
    uint8_t  flg;
    uint32_t hdr_crc;
    uint32_t skip_left;

    /* Current DEFLATE block */
    int      bfinal;
    uint32_t stored_left;

    /* Dynamic Huffman table construction */
    uint32_t hlit;
    uint32_t hdist;
    uint32_t hclen;
    uint32_t dyn_idx;
    uint8_t  clen_lens[19];
    uint8_t  lens[288 + 32];
    int      dyn_rep_sym;

    struct gz_huff litlen;
    struct gz_huff dist;
    struct gz_huff codelen;

    /* Active LZ77 match */
    uint32_t match_len;
    uint32_t match_dist;
    int      extra_bits;

    /* Running IEEE CRC-32 */
    uint32_t crc;

    /* 32 KiB sliding window + output batch buffer */
    uint32_t win_pos;
    size_t   out_pos;
    uint8_t  win[GZ_WIN_SIZE];
    uint8_t  out[GZ_OUT_BUF_SIZE];
};

static const uint8_t gz_clen_order[19] = {
    16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15
};

static const uint16_t gz_len_base[29] = {
    3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
    35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258
};

static const uint8_t gz_len_extra[29] = {
    0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
    3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0
};

static const uint16_t gz_dist_base[30] = {
    1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
    257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145,
    8193, 12289, 16385, 24577
};

static const uint8_t gz_dist_extra[30] = {
    0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
    7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13
};

/* Table-driven IEEE CRC-32 (the bitwise loop cost ~8 shifts per output byte) */
static uint32_t gz_crc_table[256];
static pthread_once_t gz_crc_once = PTHREAD_ONCE_INIT;

static void gz_crc_table_init(void)
{
    for (uint32_t n = 0; n < 256; n++) {
        uint32_t c = n;
        for (int b = 0; b < 8; b++)
            c = (c >> 1) ^ (0xedb88320u & (uint32_t)-(int32_t)(c & 1u));
        gz_crc_table[n] = c;
    }
}

static uint32_t gz_crc32_update(uint32_t crc, const uint8_t *data, size_t len)
{
    crc = ~crc;
    for (size_t i = 0; i < len; i++)
        crc = gz_crc_table[(crc ^ data[i]) & 0xffu] ^ (crc >> 8);
    return ~crc;
}

static int gz_flush(struct ota_gunzip *g)
{
    if (g->out_pos == 0)
        return 0;
    g->crc = gz_crc32_update(g->crc, g->out, g->out_pos);
    if (g->out_cb(g->out_ctx, g->out, g->out_pos) != 0) {
        g->st = GZ_ERROR;
        return -1;
    }
    g->out_pos = 0;
    return 0;
}

static int gz_emit_byte(struct ota_gunzip *g, uint8_t b)
{
    if (g->max_out != UINT64_MAX && g->total_out >= g->max_out) {
        g->st = GZ_ERROR;
        return -1;
    }
    g->win[g->win_pos] = b;
    g->win_pos = (g->win_pos + 1u) & GZ_WIN_MASK;
    g->out[g->out_pos++] = b;
    g->total_out++;
    if (g->out_pos == GZ_OUT_BUF_SIZE)
        return gz_flush(g);
    return 0;
}

/* Pull `n` bits (0..16). Returns 0 on success, 1 if more input is needed. */
static int gz_get_bits(struct ota_gunzip *g, int n, const uint8_t **src,
                       size_t *left, uint32_t *out)
{
    while (g->bitcnt < n) {
        if (*left == 0)
            return 1;
        g->bitbuf |= ((uint64_t)*(*src)++) << g->bitcnt;
        (*left)--;
        g->bitcnt += 8;
    }
    *out = (uint32_t)(g->bitbuf & ((1ULL << n) - 1u));
    g->bitbuf >>= n;
    g->bitcnt -= n;
    return 0;
}

/* Build canonical Huffman table from `lengths[0..nsyms-1]`.
 * Returns 0 on success, -1 if over-subscribed or invalidly incomplete.
 * As in zlib, the only incomplete set accepted is a single code of length 1,
 * and only for literal/length and distance tables (allow_single). */
static int gz_huff_build(struct gz_huff *t, const uint8_t *lengths, uint32_t nsyms,
                         int allow_single)
{
    int16_t offs[GZ_MAX_BITS + 1];
    int left = 1;
    uint32_t non_zero = 0;

    memset(t->count, 0, sizeof(t->count));
    for (uint32_t i = 0; i < nsyms; i++) {
        if (lengths[i] > GZ_MAX_BITS)
            return -1;
        t->count[lengths[i]]++;
        if (lengths[i] != 0)
            non_zero++;
    }
    if (non_zero == 0)
        return 0;

    for (int len = 1; len <= GZ_MAX_BITS; len++) {
        left <<= 1;
        left -= t->count[len];
        if (left < 0)
            return -1; /* over-subscribed */
    }
    if (left > 0 && !(allow_single && non_zero == 1 && t->count[1] == 1))
        return -1; /* incomplete tree */

    offs[1] = 0;
    for (int len = 1; len < GZ_MAX_BITS; len++)
        offs[len + 1] = (int16_t)(offs[len] + t->count[len]);

    for (uint32_t sym = 0; sym < nsyms; sym++) {
        if (lengths[sym] != 0)
            t->sym[offs[lengths[sym]]++] = (int16_t)sym;
    }
    return 0;
}

static void gz_build_fixed(struct ota_gunzip *g)
{
    uint8_t l[288];
    uint32_t i;

    for (i = 0; i < 144; i++) l[i] = 8;
    for (; i < 256; i++)      l[i] = 9;
    for (; i < 280; i++)      l[i] = 7;
    for (; i < 288; i++)      l[i] = 8;
    (void)gz_huff_build(&g->litlen, l, 288, 1);

    for (i = 0; i < 32; i++)  l[i] = 5;
    (void)gz_huff_build(&g->dist, l, 32, 1);
}

/* Resumable canonical Huffman decode.
 * Returns 0 on decoded symbol, 1 if more input is needed, -1 on bad code. */
static int gz_huff_decode(struct ota_gunzip *g, const struct gz_huff *t,
                          const uint8_t **src, size_t *left, int *sym_out)
{
    while (g->h_len < GZ_MAX_BITS) {
        if (g->bitcnt == 0) {
            if (*left == 0)
                return 1;
            g->bitbuf = *(*src)++;
            (*left)--;
            g->bitcnt = 8;
        }
        g->h_code = (g->h_code << 1) | (uint32_t)(g->bitbuf & 1u);
        g->bitbuf >>= 1;
        g->bitcnt--;
        g->h_len++;

        int cnt = t->count[g->h_len];
        if ((int32_t)(g->h_code - g->h_first) < cnt) {
            *sym_out = t->sym[g->h_idx + (int)(g->h_code - g->h_first)];
            g->h_code = 0;
            g->h_first = 0;
            g->h_idx = 0;
            g->h_len = 0;
            return 0;
        }
        g->h_idx += cnt;
        g->h_first = (g->h_first + (uint32_t)cnt) << 1;
    }
    return -1;
}

static void gz_advance_hdr_flags(struct ota_gunzip *g, enum gz_state after)
{
    if (after < GZ_HDR_EXTRA_LEN && (g->flg & 0x04u)) {
        g->hdr_pos = 0;
        g->st = GZ_HDR_EXTRA_LEN;
    } else if (after < GZ_HDR_NAME && (g->flg & 0x08u)) {
        g->st = GZ_HDR_NAME;
    } else if (after < GZ_HDR_COMMENT && (g->flg & 0x10u)) {
        g->st = GZ_HDR_COMMENT;
    } else if (after < GZ_HDR_HCRC && (g->flg & 0x02u)) {
        g->hdr_pos = 0;
        g->st = GZ_HDR_HCRC;
    } else {
        g->st = GZ_BLK_HDR;
    }
}

struct ota_gunzip *ota_gunzip_new(ota_gunzip_out_fn out_cb, void *out_ctx, uint64_t max_out)
{
    struct ota_gunzip *g;

    (void)pthread_once(&gz_crc_once, gz_crc_table_init);
    g = calloc(1, sizeof(*g));
    if (!g)
        return NULL;
    g->st = GZ_HDR_FIXED;
    g->out_cb = out_cb;
    g->out_ctx = out_ctx;
    g->max_out = max_out;
    return g;
}

void ota_gunzip_free(struct ota_gunzip *g)
{
    free(g);
}

int ota_gunzip_feed(struct ota_gunzip *g, const uint8_t *data, size_t len)
{
    const uint8_t *p = data;
    size_t left = len;

    if (!g || g->st == GZ_ERROR)
        return -1;

    while (left > 0 || g->st == GZ_STORED_DATA) {
        uint32_t bits = 0;
        int sym = 0, rc;

        switch (g->st) {
        case GZ_HDR_FIXED:
            while (left > 0 && g->hdr_pos < 10) {
                g->hdr[g->hdr_pos++] = *p++;
                left--;
            }
            if (g->hdr_pos < 10)
                return 0;
            if (g->hdr[0] != 0x1fu || g->hdr[1] != 0x8bu ||
                g->hdr[2] != 8u || (g->hdr[3] & 0xe0u) != 0)
                goto fail;
            g->flg = g->hdr[3];
            if (g->flg & 0x02u)
                g->hdr_crc = gz_crc32_update(0, g->hdr, 10);
            gz_advance_hdr_flags(g, GZ_HDR_FIXED);
            break;

        case GZ_HDR_EXTRA_LEN:
            while (left > 0 && g->hdr_pos < 2) {
                g->hdr[g->hdr_pos++] = *p++;
                left--;
            }
            if (g->hdr_pos < 2)
                return 0;
            g->skip_left = (uint32_t)g->hdr[0] | ((uint32_t)g->hdr[1] << 8);
            if (g->flg & 0x02u)
                g->hdr_crc = gz_crc32_update(g->hdr_crc, g->hdr, 2);
            if (g->skip_left > 0)
                g->st = GZ_HDR_EXTRA;
            else
                gz_advance_hdr_flags(g, GZ_HDR_EXTRA);
            break;

        case GZ_HDR_EXTRA: {
            size_t take = (left < g->skip_left) ? left : g->skip_left;
            if (g->flg & 0x02u)
                g->hdr_crc = gz_crc32_update(g->hdr_crc, p, take);
            p += take;
            left -= take;
            g->skip_left -= (uint32_t)take;
            if (g->skip_left == 0)
                gz_advance_hdr_flags(g, g->st);
            break;
        }

        case GZ_HDR_NAME:
        case GZ_HDR_COMMENT: {
            const uint8_t *nul = memchr(p, 0, left);
            size_t take = nul ? (size_t)(nul - p) + 1 : left;
            if (g->flg & 0x02u)
                g->hdr_crc = gz_crc32_update(g->hdr_crc, p, take);
            left -= take;
            p += take;
            if (nul)
                gz_advance_hdr_flags(g, g->st);
            break;
        }

        case GZ_HDR_HCRC:
            while (left > 0 && g->hdr_pos < 2) {
                g->hdr[g->hdr_pos++] = *p++;
                left--;
            }
            if (g->hdr_pos < 2)
                return 0;
            if ((g->hdr_crc & 0xffffu) != ((uint32_t)g->hdr[0] | ((uint32_t)g->hdr[1] << 8)))
                goto fail;
            gz_advance_hdr_flags(g, GZ_HDR_HCRC);
            break;

        case GZ_BLK_HDR:
            if (gz_get_bits(g, 3, &p, &left, &bits) != 0)
                return 0;
            g->bfinal = (int)(bits & 1u);
            switch (bits >> 1) {
            case 0:
                g->bitbuf = 0;
                g->bitcnt = 0;
                g->hdr_pos = 0;
                g->st = GZ_STORED_HDR;
                break;
            case 1:
                gz_build_fixed(g);
                g->st = GZ_SYM;
                break;
            case 2:
                g->st = GZ_DYN_HDR;
                break;
            default:
                goto fail;
            }
            break;

        case GZ_STORED_HDR:
            while (left > 0 && g->hdr_pos < 4) {
                g->hdr[g->hdr_pos++] = *p++;
                left--;
            }
            if (g->hdr_pos < 4)
                return 0;
            {
                uint16_t slen = (uint16_t)((uint16_t)g->hdr[0] | ((uint16_t)g->hdr[1] << 8));
                uint16_t nlen = (uint16_t)((uint16_t)g->hdr[2] | ((uint16_t)g->hdr[3] << 8));
                if ((uint16_t)(slen ^ nlen) != 0xffffu)
                    goto fail;
                g->stored_left = slen;
                g->st = GZ_STORED_DATA;
            }
            break;

        case GZ_STORED_DATA:
            if (g->stored_left == 0) {
                g->st = g->bfinal ? GZ_TRAILER : GZ_BLK_HDR;
                if (g->st == GZ_TRAILER)
                    g->hdr_pos = 0;
                if (left == 0)
                    return 0;
                break;
            }
            if (left == 0)
                return 0;
            while (left > 0 && g->stored_left > 0) {
                if (gz_emit_byte(g, *p++) != 0)
                    goto fail;
                left--;
                g->stored_left--;
            }
            if (g->stored_left == 0) {
                g->st = g->bfinal ? GZ_TRAILER : GZ_BLK_HDR;
                if (g->st == GZ_TRAILER)
                    g->hdr_pos = 0;
            }
            break;

        case GZ_DYN_HDR:
            if (gz_get_bits(g, 14, &p, &left, &bits) != 0)
                return 0;
            g->hlit = (bits & 0x1fu) + 257u;
            g->hdist = ((bits >> 5) & 0x1fu) + 1u;
            g->hclen = ((bits >> 10) & 0x0fu) + 4u;
            if (g->hlit > 286u || g->hdist > 30u)
                goto fail;
            memset(g->clen_lens, 0, sizeof(g->clen_lens));
            g->dyn_idx = 0;
            g->st = GZ_DYN_CLENS;
            break;

        case GZ_DYN_CLENS:
            while (g->dyn_idx < g->hclen) {
                if (gz_get_bits(g, 3, &p, &left, &bits) != 0)
                    return 0;
                g->clen_lens[gz_clen_order[g->dyn_idx++]] = (uint8_t)bits;
            }
            if (gz_huff_build(&g->codelen, g->clen_lens, 19, 0) != 0)
                goto fail;
            g->dyn_idx = 0;
            g->st = GZ_DYN_LENS;
            break;

        case GZ_DYN_LENS:
            while (g->dyn_idx < g->hlit + g->hdist) {
                rc = gz_huff_decode(g, &g->codelen, &p, &left, &sym);
                if (rc > 0)
                    return 0;
                if (rc < 0)
                    goto fail;
                if (sym < 16) {
                    g->lens[g->dyn_idx++] = (uint8_t)sym;
                } else {
                    g->dyn_rep_sym = sym;
                    g->st = GZ_DYN_LENS_EXTRA;
                    break;
                }
            }
            if (g->st == GZ_DYN_LENS_EXTRA)
                break;
            if (g->lens[256] == 0)
                goto fail; /* end-of-block symbol must be present */
            if (gz_huff_build(&g->litlen, g->lens, g->hlit, 1) != 0 ||
                gz_huff_build(&g->dist, g->lens + g->hlit, g->hdist, 1) != 0)
                goto fail;
            g->st = GZ_SYM;
            break;

        case GZ_DYN_LENS_EXTRA: {
            uint8_t val = 0;
            uint32_t rep = 0;
            int nb = (g->dyn_rep_sym == 16) ? 2 : (g->dyn_rep_sym == 17) ? 3 : 7;
            if (gz_get_bits(g, nb, &p, &left, &bits) != 0)
                return 0;
            if (g->dyn_rep_sym == 16) {
                if (g->dyn_idx == 0)
                    goto fail;
                val = g->lens[g->dyn_idx - 1];
                rep = bits + 3u;
            } else if (g->dyn_rep_sym == 17) {
                rep = bits + 3u;
            } else {
                rep = bits + 11u;
            }
            if (g->dyn_idx + rep > g->hlit + g->hdist)
                goto fail;
            while (rep--)
                g->lens[g->dyn_idx++] = val;
            g->st = GZ_DYN_LENS;
            break;
        }

        case GZ_SYM:
            rc = gz_huff_decode(g, &g->litlen, &p, &left, &sym);
            if (rc > 0)
                return 0;
            if (rc < 0)
                goto fail;
            if (sym < 256) {
                if (gz_emit_byte(g, (uint8_t)sym) != 0)
                    goto fail;
            } else if (sym == 256) {
                if (g->bfinal) {
                    g->bitbuf = 0;
                    g->bitcnt = 0;
                    g->hdr_pos = 0;
                    g->st = GZ_TRAILER;
                } else {
                    g->st = GZ_BLK_HDR;
                }
            } else if (sym <= 285) {
                g->match_len = gz_len_base[sym - 257];
                g->extra_bits = gz_len_extra[sym - 257];
                g->st = g->extra_bits ? GZ_LEN_EXTRA : GZ_DIST_SYM;
            } else {
                goto fail;
            }
            break;

        case GZ_LEN_EXTRA:
            if (gz_get_bits(g, g->extra_bits, &p, &left, &bits) != 0)
                return 0;
            g->match_len += bits;
            g->st = GZ_DIST_SYM;
            break;

        case GZ_DIST_SYM:
            rc = gz_huff_decode(g, &g->dist, &p, &left, &sym);
            if (rc > 0)
                return 0;
            if (rc < 0 || sym >= 30)
                goto fail;
            g->match_dist = gz_dist_base[sym];
            g->extra_bits = gz_dist_extra[sym];
            g->st = GZ_DIST_EXTRA;
            break;

        case GZ_DIST_EXTRA:
            if (g->extra_bits > 0) {
                if (gz_get_bits(g, g->extra_bits, &p, &left, &bits) != 0)
                    return 0;
                g->match_dist += bits;
            }
            if (g->match_dist == 0 || g->match_dist > GZ_WIN_SIZE ||
                g->match_dist > g->total_out)
                goto fail;
            while (g->match_len-- > 0) {
                uint8_t b = g->win[(g->win_pos - g->match_dist) & GZ_WIN_MASK];
                if (gz_emit_byte(g, b) != 0)
                    goto fail;
            }
            g->st = GZ_SYM;
            break;

        case GZ_TRAILER:
            if (gz_flush(g) != 0)
                goto fail;
            while (left > 0 && g->hdr_pos < 8) {
                g->hdr[g->hdr_pos++] = *p++;
                left--;
            }
            if (g->hdr_pos < 8)
                return 0;
            {
                uint32_t exp_crc = (uint32_t)g->hdr[0] |
                                   ((uint32_t)g->hdr[1] << 8) |
                                   ((uint32_t)g->hdr[2] << 16) |
                                   ((uint32_t)g->hdr[3] << 24);
                uint32_t exp_sz = (uint32_t)g->hdr[4] |
                                  ((uint32_t)g->hdr[5] << 8) |
                                  ((uint32_t)g->hdr[6] << 16) |
                                  ((uint32_t)g->hdr[7] << 24);
                if (exp_crc != g->crc || exp_sz != (uint32_t)(g->total_out & 0xffffffffu))
                    goto fail;
                g->st = GZ_DONE;
            }
            break;

        case GZ_DONE:
            /* Trailing bytes after a complete gzip member are rejected */
            goto fail;

        case GZ_ERROR:
        default:
            goto fail;
        }
    }
    return 0;

fail:
    g->st = GZ_ERROR;
    return -1;
}

int ota_gunzip_finish(struct ota_gunzip *g, uint64_t *total_out)
{
    if (!g || g->st != GZ_DONE)
        return -1;
    if (gz_flush(g) != 0)
        return -1;
    if (total_out)
        *total_out = g->total_out;
    return 0;
}
