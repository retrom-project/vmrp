#include "retrom_accel.h"

#ifdef RETROM_WEB_HOST
#include <emscripten.h>
#endif

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "../../header/fileLib.h"
#include "../../header/memory.h"
#include "../../header/vmrp.h"

/*
 * Native WASM accelerators for hot pure-CPU routines inside the bundled
 * cfunction.ext (Mythroad ARM32 runtime). Attached only when the loaded
 * cfunction.ext matches its exact length and CRC-32 fingerprint so any
 * other binary falls back transparently to ARM emulation.
 */

#define CFUNC_EXPECTED_LEN   332116u
#define CFUNC_EXPECTED_CRC32 0xf0b26945u

#define VA_DRAW_RECT        0x82c70u
#define VA_DRAW_BITMAP      0x875c4u
#define VA_DRAW_BITMAP_EX   0x87d24u
#define VA_DRAW_POINT       0x882f4u
#define VA_EFF_SET_CON      0x88710u
#define VA_MEMCMP2          0x94e60u
#define VA_MEMCPY2          0x94e94u
#define VA_MEMMOVE2         0x94eb4u
#define VA_MEMSET2          0x94f04u
#define VA_MR_GETSCREEN     0xa0758u
#define VA_MR_GETUSER       0xa07a8u
#define VA_MR_INFLATE       0xa0cf8u
#define VA_MR_MALLOC        0xa17d0u
#define VA_MR_MENU_CREATE   0xa1b28u
#define VA_MR_MENU_REFRESH  0xa1b30u
#define VA_MR_MENU_RELEASE  0xa1b38u
#define VA_MR_MENU_SETITEM  0xa1b40u
#define VA_MR_MENU_SHOW     0xa1b48u
#define VA_MR_PLAT          0xa1cd8u
#define VA_MR_PLATEX        0xa1ea0u
#define VA_TRANSBITMAP_DRAW 0xa3c34u
#define VA_MR_UPDCRC        0xa408cu

/* MTK on-chip internal SRAM (ISRAM/TCM) windows used by Sky-Mobi graphics.ext on MT6225/6228/6235. */
#define MTK_ISRAM_A_ADDR 0xa000d000u
#define MTK_ISRAM_B_ADDR 0x40017000u
#define MTK_ISRAM_SIZE   (64u * 1024u)
#define MTK_PLAT_VER_MT6225 101030182u

#define EXRAM_MAX_SLOTS 32
static uint32_t g_exram_addrs[EXRAM_MAX_SLOTS];
static uint32_t g_exram_count = 0;
static uint8_t g_mtk_isram_a[MTK_ISRAM_SIZE];
static uint8_t g_mtk_isram_b[MTK_ISRAM_SIZE];

/* RW segment (R9 / SB) offsets inside the verified cfunction.ext binary. */
#define R9_OFF_CRC_STATE   0x114u
#define R9_OFF_SCREEN_BUF  0x23cu
#define R9_OFF_SCREEN_W    0x240u
#define R9_OFF_SCREEN_H    0x244u
#define R9_OFF_MR_GZINBUF  0x254u
#define R9_OFF_MR_GZOUTBUF 0x258u
#define R9_OFF_LG_GZINPTR  0x25cu
#define R9_OFF_LG_GZOUTCNT 0x260u
#define R9_OFF_MR_BITMAP30 (0x34cu + 30u * 16u)

static uint32_t g_crc32_tab[256];
static bool g_crc32_ready = false;

static void crc32_init_table(void) {
    if (g_crc32_ready) {
        return;
    }
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++) {
            c = (c & 1u) ? (0xedb88320u ^ (c >> 1)) : (c >> 1);
        }
        g_crc32_tab[i] = c;
    }
    g_crc32_ready = true;
}

static uint32_t retrom_crc32_update(uint32_t c, const uint8_t *buf, size_t len) {
    crc32_init_table();
    for (size_t i = 0; i < len; i++) {
        c = g_crc32_tab[(c ^ buf[i]) & 0xffu] ^ (c >> 8);
    }
    return c;
}

static inline bool mrp_range_valid(uint32_t addr, uint32_t len) {
    return addr >= START_ADDRESS && addr < END_ADDRESS && len <= (uint32_t)(END_ADDRESS - addr);
}

static inline void arm_return_void(uc_engine *uc) {
    uint32_t lr = 0;
    uint32_t cpsr = 0;
    uc_reg_read(uc, UC_ARM_REG_LR, &lr);
    uc_reg_read(uc, UC_ARM_REG_CPSR, &cpsr);
    if (lr & 1u) {
        cpsr |= (1u << 5);
    } else {
        cpsr &= ~(1u << 5);
    }
    uc_reg_write(uc, UC_ARM_REG_CPSR, &cpsr);
    uc_reg_write(uc, UC_ARM_REG_PC, &lr);
}

static inline void arm_return_with_r0(uc_engine *uc, uint32_t ret_val) {
    uc_reg_write(uc, UC_ARM_REG_R0, &ret_val);
    arm_return_void(uc);
}

/* ==================== Raw DEFLATE (RFC 1951) native inflater ==================== */

#define HUFT_POOL_CAP 2048
#define BMAX 16
#define N_MAX 288

typedef struct huft {
    uint8_t e;
    uint8_t b;
    uint16_t n;
    uint32_t next; /* index in pool for subtable when e > 16 */
} huft_t;

typedef struct {
    const uint8_t *in_buf;
    size_t in_max;
    size_t in_pos;
    uint8_t *out_buf;
    size_t out_max;
    size_t out_pos;
    uint32_t bb;
    unsigned bk;
    huft_t pool[HUFT_POOL_CAP];
    size_t pool_used;
} inflate_ctx_t;

static const uint8_t k_border[19] = {
    16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15
};
static const uint16_t k_cplens[31] = {
    3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
    35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258, 0, 0
};
static const uint16_t k_cplext[31] = {
    0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
    3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0, 99, 99
};
static const uint16_t k_cpdist[30] = {
    1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
    257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145,
    8193, 12289, 16385, 24577
};
static const uint16_t k_cpdext[30] = {
    0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
    7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13
};
static const uint16_t k_mask_bits[17] = {
    0x0000, 0x0001, 0x0003, 0x0007, 0x000f, 0x001f, 0x003f, 0x007f, 0x00ff,
    0x01ff, 0x03ff, 0x07ff, 0x0fff, 0x1fff, 0x3fff, 0x7fff, 0xffff
};

static int huft_build(
    inflate_ctx_t *ctx,
    const unsigned *b,
    unsigned n,
    unsigned s,
    const uint16_t *d,
    const uint16_t *e,
    uint32_t *t_out,
    int *m
) {
    unsigned a;
    unsigned c[BMAX + 1];
    unsigned f;
    int g;
    int h;
    unsigned i;
    unsigned j;
    int k;
    int l;
    const unsigned *p;
    huft_t *q = NULL;
    huft_t r;
    uint32_t u[BMAX];
    unsigned v[N_MAX];
    int w;
    unsigned x[BMAX + 1];
    unsigned *xp;
    int y;
    unsigned z = 0;

    memset(c, 0, sizeof(c));
    p = b;
    i = n;
    do {
        if (*p > BMAX) {
            return 2;
        }
        c[*p]++;
        p++;
    } while (--i);

    if (c[0] == n) {
        *t_out = UINT32_MAX;
        *m = 0;
        return 0;
    }

    l = *m;
    for (j = 1; j <= BMAX; j++) {
        if (c[j]) break;
    }
    k = (int)j;
    if ((unsigned)l < j) l = (int)j;
    for (i = BMAX; i; i--) {
        if (c[i]) break;
    }
    g = (int)i;
    if ((unsigned)l > i) l = (int)i;
    *m = l;

    for (y = 1 << j; j < i; j++, y <<= 1) {
        if ((y -= (int)c[j]) < 0) return 2;
    }
    if ((y -= (int)c[i]) < 0) return 2;
    c[i] += (unsigned)y;

    x[1] = j = 0;
    p = c + 1;
    xp = x + 2;
    while (--i) {
        *xp++ = (j += *p++);
    }

    p = b;
    i = 0;
    do {
        if ((j = *p++) != 0) {
            v[x[j]++] = i;
        }
    } while (++i < n);

    x[0] = i = 0;
    p = v;
    h = -1;
    w = -l;
    u[0] = UINT32_MAX;
    *t_out = UINT32_MAX;

    for (; k <= g; k++) {
        a = c[k];
        while (a--) {
            while (k > w + l) {
                h++;
                if (h >= BMAX) return 2;
                w += l;
                z = (unsigned)(g - w);
                if (z > (unsigned)l) z = (unsigned)l;
                if ((f = 1u << (j = (unsigned)(k - w))) > a + 1) {
                    f -= a + 1;
                    xp = c + k;
                    while (++j < z) {
                        if ((f <<= 1) <= *++xp) break;
                        f -= *xp;
                    }
                }
                z = 1u << j;
                if (ctx->pool_used + z > HUFT_POOL_CAP) {
                    return 3;
                }
                uint32_t base = (uint32_t)ctx->pool_used;
                ctx->pool_used += z;
                q = &ctx->pool[base];
                if (h == 0) {
                    *t_out = base;
                }
                u[h] = base;
                if (h) {
                    x[h] = i;
                    r.b = (uint8_t)l;
                    r.e = (uint8_t)(16 + j);
                    r.n = 0;
                    r.next = base;
                    j = i >> (w - l);
                    ctx->pool[u[h - 1] + j] = r;
                }
            }

            r.b = (uint8_t)(k - w);
            r.next = 0;
            if (p >= v + n) {
                r.e = 99;
                r.n = 0;
            } else if (*p < s) {
                r.e = (uint8_t)(*p < 256 ? 16 : 15);
                r.n = (uint16_t)(*p);
                p++;
            } else {
                r.e = (uint8_t)e[*p - s];
                r.n = d[*p - s];
                p++;
            }

            f = 1u << (k - w);
            for (j = i >> w; j < z; j += f) {
                q[j] = r;
            }

            for (j = 1u << (k - 1); i & j; j >>= 1) {
                i ^= j;
            }
            i ^= j;

            while ((i & ((1u << w) - 1u)) != x[h]) {
                h--;
                w -= l;
            }
        }
    }

    return (y != 0 && g != 1) ? 1 : 0;
}

static inline bool ensure_bits(inflate_ctx_t *ctx, uint32_t *b, unsigned *k, unsigned n) {
    while (*k < n) {
        if (ctx->in_pos >= ctx->in_max) {
            return false;
        }
        *b |= ((uint32_t)ctx->in_buf[ctx->in_pos++]) << *k;
        *k += 8;
    }
    return true;
}

static inline void fill_bits_soft(inflate_ctx_t *ctx, uint32_t *b, unsigned *k, unsigned n) {
    while (*k < n && ctx->in_pos < ctx->in_max) {
        *b |= ((uint32_t)ctx->in_buf[ctx->in_pos++]) << *k;
        *k += 8;
    }
}

static int inflate_codes(inflate_ctx_t *ctx, uint32_t tl_idx, uint32_t td_idx, int bl, int bd) {
    if (tl_idx == UINT32_MAX) {
        return 1;
    }
    const huft_t *pool = ctx->pool;
    const huft_t *tl = &pool[tl_idx];
    const huft_t *td = (td_idx != UINT32_MAX) ? &pool[td_idx] : NULL;
    uint32_t b = ctx->bb;
    unsigned k = ctx->bk;
    unsigned ml = k_mask_bits[bl];
    unsigned md = k_mask_bits[bd];

    for (;;) {
        fill_bits_soft(ctx, &b, &k, (unsigned)bl);
        const huft_t *t = &tl[b & ml];
        unsigned e = t->e;
        if (e > 16) {
            do {
                if (e == 99 || t->b > k) return 1;
                b >>= t->b;
                k -= t->b;
                e -= 16;
                fill_bits_soft(ctx, &b, &k, e);
                t = &pool[t->next + (b & k_mask_bits[e])];
                e = t->e;
            } while (e > 16);
        }
        if (t->b > k) return 1;
        b >>= t->b;
        k -= t->b;

        if (e == 16) {
            if (ctx->out_pos >= ctx->out_max) return 1;
            ctx->out_buf[ctx->out_pos++] = (uint8_t)t->n;
        } else if (e == 15) {
            break;
        } else {
            if (!ensure_bits(ctx, &b, &k, e)) return 1;
            unsigned len = (unsigned)t->n + (b & k_mask_bits[e]);
            b >>= e;
            k -= e;

            if (!td) return 1;
            fill_bits_soft(ctx, &b, &k, (unsigned)bd);
            t = &td[b & md];
            e = t->e;
            if (e > 16) {
                do {
                    if (e == 99 || t->b > k) return 1;
                    b >>= t->b;
                    k -= t->b;
                    e -= 16;
                    fill_bits_soft(ctx, &b, &k, e);
                    t = &pool[t->next + (b & k_mask_bits[e])];
                    e = t->e;
                } while (e > 16);
            }
            if (t->b > k) return 1;
            b >>= t->b;
            k -= t->b;

            if (!ensure_bits(ctx, &b, &k, e)) return 1;
            unsigned dist = (unsigned)t->n + (b & k_mask_bits[e]);
            b >>= e;
            k -= e;

            if (dist == 0 || dist > ctx->out_pos || ctx->out_pos + len > ctx->out_max) {
                return 1;
            }
            uint8_t *dst = ctx->out_buf + ctx->out_pos;
            const uint8_t *src = dst - dist;
            if (dist >= len) {
                memcpy(dst, src, len);
            } else {
                for (unsigned i = 0; i < len; i++) {
                    dst[i] = src[i];
                }
            }
            ctx->out_pos += len;
        }
    }

    ctx->bb = b;
    ctx->bk = k;
    return 0;
}

static int inflate_stored(inflate_ctx_t *ctx) {
    uint32_t b = ctx->bb;
    unsigned k = ctx->bk;

    unsigned skip = k & 7u;
    b >>= skip;
    k -= skip;

    if (!ensure_bits(ctx, &b, &k, 16)) return 1;
    unsigned n = b & 0xffffu;
    b >>= 16;
    k -= 16;

    if (!ensure_bits(ctx, &b, &k, 16)) return 1;
    if (n != ((~b) & 0xffffu)) return 1;
    b >>= 16;
    k -= 16;

    if (ctx->out_pos + n > ctx->out_max) return 1;
    while (n > 0 && k >= 8) {
        ctx->out_buf[ctx->out_pos++] = (uint8_t)(b & 0xffu);
        b >>= 8;
        k -= 8;
        n--;
    }
    if (n > 0) {
        if (ctx->in_pos + n > ctx->in_max) return 1;
        memcpy(ctx->out_buf + ctx->out_pos, ctx->in_buf + ctx->in_pos, n);
        ctx->in_pos += n;
        ctx->out_pos += n;
    }

    ctx->bb = b;
    ctx->bk = k;
    return 0;
}

static int inflate_fixed(inflate_ctx_t *ctx) {
    unsigned l[288];
    int i;
    for (i = 0; i < 144; i++) l[i] = 8;
    for (; i < 256; i++) l[i] = 9;
    for (; i < 280; i++) l[i] = 7;
    for (; i < 288; i++) l[i] = 8;

    ctx->pool_used = 0;
    uint32_t tl = UINT32_MAX, td = UINT32_MAX;
    int bl = 7, bd = 5;
    if ((i = huft_build(ctx, l, 288, 257, k_cplens, k_cplext, &tl, &bl)) != 0) {
        return i;
    }
    for (i = 0; i < 30; i++) l[i] = 5;
    if ((i = huft_build(ctx, l, 30, 0, k_cpdist, k_cpdext, &td, &bd)) > 1) {
        return i;
    }
    return inflate_codes(ctx, tl, td, bl, bd);
}

static int inflate_dynamic(inflate_ctx_t *ctx) {
    uint32_t b = ctx->bb;
    unsigned k = ctx->bk;

    if (!ensure_bits(ctx, &b, &k, 5)) return 1;
    unsigned nl = 257u + (b & 0x1fu);
    b >>= 5; k -= 5;

    if (!ensure_bits(ctx, &b, &k, 5)) return 1;
    unsigned nd = 1u + (b & 0x1fu);
    b >>= 5; k -= 5;

    if (!ensure_bits(ctx, &b, &k, 4)) return 1;
    unsigned nb = 4u + (b & 0xfu);
    b >>= 4; k -= 4;

    if (nl > 288 || nd > 32) return 1;

    unsigned ll[288 + 32];
    unsigned j;
    for (j = 0; j < nb; j++) {
        if (!ensure_bits(ctx, &b, &k, 3)) return 1;
        ll[k_border[j]] = b & 7u;
        b >>= 3; k -= 3;
    }
    for (; j < 19; j++) {
        ll[k_border[j]] = 0;
    }

    ctx->pool_used = 0;
    uint32_t tl = UINT32_MAX, td = UINT32_MAX;
    int bl = 7;
    int rc = huft_build(ctx, ll, 19, 19, NULL, NULL, &tl, &bl);
    if (rc != 0 || tl == UINT32_MAX) {
        return rc ? rc : 1;
    }

    unsigned n = nl + nd;
    unsigned m = k_mask_bits[bl];
    unsigned i = 0;
    unsigned last = 0;
    while (i < n) {
        fill_bits_soft(ctx, &b, &k, (unsigned)bl);
        const huft_t *t = &ctx->pool[tl + (b & m)];
        if (t->b > k) return 1;
        b >>= t->b;
        k -= t->b;
        unsigned sym = t->n;
        if (sym < 16) {
            ll[i++] = last = sym;
        } else if (sym == 16) {
            if (i == 0 || !ensure_bits(ctx, &b, &k, 2)) return 1;
            unsigned rep = 3u + (b & 3u);
            b >>= 2; k -= 2;
            if (i + rep > n) return 1;
            while (rep--) ll[i++] = last;
        } else if (sym == 17) {
            if (!ensure_bits(ctx, &b, &k, 3)) return 1;
            unsigned rep = 3u + (b & 7u);
            b >>= 3; k -= 3;
            if (i + rep > n) return 1;
            while (rep--) ll[i++] = 0;
            last = 0;
        } else {
            if (!ensure_bits(ctx, &b, &k, 7)) return 1;
            unsigned rep = 11u + (b & 0x7fu);
            b >>= 7; k -= 7;
            if (i + rep > n) return 1;
            while (rep--) ll[i++] = 0;
            last = 0;
        }
    }

    ctx->bb = b;
    ctx->bk = k;

    ctx->pool_used = 0;
    bl = 9;
    rc = huft_build(ctx, ll, nl, 257, k_cplens, k_cplext, &tl, &bl);
    if (rc != 0) {
        return rc;
    }
    int bd = 6;
    rc = huft_build(ctx, ll + nl, nd, 0, k_cpdist, k_cpdext, &td, &bd);
    if (rc > 1) {
        return rc;
    }
    return inflate_codes(ctx, tl, td, bl, bd);
}

static int retrom_raw_inflate(
    const uint8_t *in_buf,
    size_t in_max,
    size_t *in_consumed,
    uint8_t *out_buf,
    size_t out_max,
    size_t *out_written
) {
    inflate_ctx_t ctx;
    ctx.in_buf = in_buf;
    ctx.in_max = in_max;
    ctx.in_pos = 0;
    ctx.out_buf = out_buf;
    ctx.out_max = out_max;
    ctx.out_pos = 0;
    ctx.bb = 0;
    ctx.bk = 0;
    ctx.pool_used = 0;

    int last_block = 0;
    do {
        if (!ensure_bits(&ctx, &ctx.bb, &ctx.bk, 3)) {
            return 1;
        }
        last_block = (int)(ctx.bb & 1u);
        unsigned btype = (ctx.bb >> 1) & 3u;
        ctx.bb >>= 3;
        ctx.bk -= 3;

        int rc;
        if (btype == 2) {
            rc = inflate_dynamic(&ctx);
        } else if (btype == 0) {
            rc = inflate_stored(&ctx);
        } else if (btype == 1) {
            rc = inflate_fixed(&ctx);
        } else {
            rc = 2;
        }
        if (rc != 0) {
            return rc;
        }
    } while (!last_block);

    while (ctx.bk >= 8) {
        ctx.bk -= 8;
        ctx.in_pos--;
    }

    *in_consumed = ctx.in_pos;
    *out_written = ctx.out_pos;
    return 0;
}

/* ==================== Unicorn Code Hooks ==================== */

static void hook_mr_inflate(uc_engine *uc, uint64_t address, uint32_t size, void *user_data) {
    (void)address; (void)size; (void)user_data;
    uint32_t r9 = 0;
    uc_reg_read(uc, UC_ARM_REG_R9, &r9);
    if (!mrp_range_valid(r9 + R9_OFF_CRC_STATE, 4) || !mrp_range_valid(r9 + R9_OFF_MR_GZINBUF, 16)) {
        return; /* fallback to ARM */
    }

    uint32_t in_base = *(uint32_t *)getMrpMemPtr(r9 + R9_OFF_MR_GZINBUF);
    uint32_t out_base = *(uint32_t *)getMrpMemPtr(r9 + R9_OFF_MR_GZOUTBUF);
    uint32_t in_ptr = *(uint32_t *)getMrpMemPtr(r9 + R9_OFF_LG_GZINPTR);
    uint32_t in_addr = in_base + in_ptr;

    if (in_addr < in_base || !mrp_range_valid(in_addr, 1) || !mrp_range_valid(out_base, 1)) {
        return; /* fallback to ARM */
    }

    size_t in_max = (size_t)(END_ADDRESS - in_addr);
    size_t out_max = (size_t)(END_ADDRESS - out_base);
    size_t in_consumed = 0;
    size_t out_written = 0;

    int rc = retrom_raw_inflate(
        (const uint8_t *)getMrpMemPtr(in_addr),
        in_max,
        &in_consumed,
        (uint8_t *)getMrpMemPtr(out_base),
        out_max,
        &out_written
    );

    if (rc == 0) {
        *(uint32_t *)getMrpMemPtr(r9 + R9_OFF_LG_GZINPTR) = in_ptr + (uint32_t)in_consumed;
        *(uint32_t *)getMrpMemPtr(r9 + R9_OFF_LG_GZOUTCNT) = (uint32_t)out_written;
        uint32_t *crc_slot = (uint32_t *)getMrpMemPtr(r9 + R9_OFF_CRC_STATE);
        *crc_slot = retrom_crc32_update(*crc_slot, (const uint8_t *)getMrpMemPtr(out_base), out_written);
        if (out_written >= 1024) {
            uc_ctl_remove_cache(uc, (uint64_t)out_base, (uint64_t)out_base + (uint64_t)out_written);
        }
    }

    arm_return_with_r0(uc, (uint32_t)rc);
}

static void hook_mr_updcrc(uc_engine *uc, uint64_t address, uint32_t size, void *user_data) {
    (void)address; (void)size; (void)user_data;
    uint32_t s = 0, n = 0, r9 = 0;
    uc_reg_read(uc, UC_ARM_REG_R0, &s);
    uc_reg_read(uc, UC_ARM_REG_R1, &n);
    uc_reg_read(uc, UC_ARM_REG_R9, &r9);

    if (!mrp_range_valid(r9 + R9_OFF_CRC_STATE, 4)) {
        return; /* fallback to ARM */
    }
    uint32_t *crc_slot = (uint32_t *)getMrpMemPtr(r9 + R9_OFF_CRC_STATE);
    uint32_t c;
    if (s == 0) {
        c = 0xffffffffu;
    } else {
        c = *crc_slot;
        if (n > 0) {
            if (!mrp_range_valid(s, n)) {
                return; /* fallback to ARM */
            }
            c = retrom_crc32_update(c, (const uint8_t *)getMrpMemPtr(s), n);
        }
    }
    *crc_slot = c;
    arm_return_with_r0(uc, c ^ 0xffffffffu);
}

static void hook_memcpy2(uc_engine *uc, uint64_t address, uint32_t size, void *user_data) {
    (void)address; (void)size; (void)user_data;
    uint32_t dst = 0, src = 0, n = 0;
    uc_reg_read(uc, UC_ARM_REG_R0, &dst);
    uc_reg_read(uc, UC_ARM_REG_R1, &src);
    uc_reg_read(uc, UC_ARM_REG_R2, &n);
    if (n > 0) {
        if (!mrp_range_valid(dst, n) || !mrp_range_valid(src, n)) {
            return; /* fallback to ARM */
        }
        memmove(getMrpMemPtr(dst), getMrpMemPtr(src), n);
    }
    arm_return_with_r0(uc, dst);
}

static void hook_memmove2(uc_engine *uc, uint64_t address, uint32_t size, void *user_data) {
    hook_memcpy2(uc, address, size, user_data);
}

static void hook_memset2(uc_engine *uc, uint64_t address, uint32_t size, void *user_data) {
    (void)address; (void)size; (void)user_data;
    uint32_t dst = 0, val = 0, n = 0;
    uc_reg_read(uc, UC_ARM_REG_R0, &dst);
    uc_reg_read(uc, UC_ARM_REG_R1, &val);
    uc_reg_read(uc, UC_ARM_REG_R2, &n);
    if (n > 0) {
        if (!mrp_range_valid(dst, n)) {
            return; /* fallback to ARM */
        }
        memset(getMrpMemPtr(dst), (int)(val & 0xffu), n);
    }
    arm_return_with_r0(uc, dst);
}

static void hook_memcmp2(uc_engine *uc, uint64_t address, uint32_t size, void *user_data) {
    (void)address; (void)size; (void)user_data;
    uint32_t a = 0, b = 0, n = 0;
    uc_reg_read(uc, UC_ARM_REG_R0, &a);
    uc_reg_read(uc, UC_ARM_REG_R1, &b);
    uc_reg_read(uc, UC_ARM_REG_R2, &n);
    int res = 0;
    if (n > 0) {
        if (!mrp_range_valid(a, n) || !mrp_range_valid(b, n)) {
            return; /* fallback to ARM */
        }
        res = memcmp(getMrpMemPtr(a), getMrpMemPtr(b), n);
    }
    arm_return_with_r0(uc, (uint32_t)res);
}

static void hook_mr_platEx(uc_engine *uc, uint64_t address, uint32_t size, void *user_data) {
    (void)address; (void)size; (void)user_data;
    uint32_t code = 0, input = 0, input_len = 0, output_ptr = 0;
    uc_reg_read(uc, UC_ARM_REG_R0, &code);
    if (code >= 2011u && code <= 2167u) {
        uint32_t cmd = code / 10u;
        uint32_t dev = code % 10u;
        if (dev >= 1u && dev <= 7u &&
            (cmd == 201u || cmd == 202u || cmd == 203u || cmd == 204u ||
             cmd == 205u || cmd == 206u || cmd == 207u || cmd == 208u || cmd == 216u)) {
            arm_return_with_r0(uc, (uint32_t)MR_SUCCESS);
            return;
        }
    }
    if (code != 1001u && code != 1002u && code != 1014u && code != 1015u) {
        return; /* let cfunction.ext handle all other mr_platEx codes */
    }
    uc_reg_read(uc, UC_ARM_REG_R1, &input);
    uc_reg_read(uc, UC_ARM_REG_R2, &input_len);
    uc_reg_read(uc, UC_ARM_REG_R3, &output_ptr);

    if (code == 1001u || code == 1014u) {
        /*
         * 1001: MR_SECOND_BUF (dedicated framebuffer outside Mythroad's 4 MiB heap, matching MTK hardware).
         * 1014: MR_MALLOC_SCRRAM (extended scratch/graphics RAM outside Mythroad's 4 MiB heap).
         */
        uint32_t sp = 0, output_len_ptr = 0;
        uc_reg_read(uc, UC_ARM_REG_SP, &sp);
        if (mrp_range_valid(sp, 4)) {
            output_len_ptr = *(uint32_t *)getMrpMemPtr(sp);
        }
        uint32_t alloc_len;
        if (code == 1001u) {
            alloc_len = (uint32_t)(SCREEN_WIDTH * SCREEN_HEIGHT * 2);
        } else {
            int32_t signed_len = (int32_t)input_len;
            if (signed_len < 0) {
                /*
                 * Apps compute exRam_required = target - LG_mem_left; when Mythroad's 4 MiB heap
                 * already exceeds target, signed_len is negative. Return MR_IGNORE so the app
                 * falls back to the ample normal Mythroad heap instead of storing a negative exRam size.
                 */
                arm_return_with_r0(uc, (uint32_t)MR_IGNORE);
                return;
            }
            if (signed_len == 0) {
                alloc_len = (uint32_t)(SCREEN_WIDTH * SCREEN_HEIGHT * 4);
            } else if (signed_len > 2 * 1024 * 1024) {
                arm_return_with_r0(uc, (uint32_t)MR_IGNORE);
                return;
            } else {
                alloc_len = (uint32_t)signed_len;
            }
        }
        void *mem = (g_exram_count < EXRAM_MAX_SLOTS) ? my_mallocExt(alloc_len) : NULL;
        if (!mem) {
            arm_return_with_r0(uc, (uint32_t)MR_FAILED);
            return;
        }
        memset(mem, 0, alloc_len);
        uint32_t mrp_addr = toMrpMemAddr(mem);
        g_exram_addrs[g_exram_count++] = mrp_addr;
        if (mrp_range_valid(output_ptr, 4)) {
            *(uint32_t *)getMrpMemPtr(output_ptr) = mrp_addr;
        }
        if (mrp_range_valid(output_len_ptr, 4)) {
            *(uint32_t *)getMrpMemPtr(output_len_ptr) = alloc_len;
        }
        arm_return_with_r0(uc, (uint32_t)MR_SUCCESS);
        return;
    }

    /* code == 1002 / 1015: free dedicated framebuffer or extended RAM */
    for (uint32_t i = 0; i < g_exram_count; i++) {
        if (g_exram_addrs[i] == input) {
            my_freeExt(getMrpMemPtr(input));
            g_exram_addrs[i] = g_exram_addrs[--g_exram_count];
            break;
        }
    }
    arm_return_with_r0(uc, (uint32_t)MR_SUCCESS);
}

static void hook_mr_plat(uc_engine *uc, uint64_t address, uint32_t size, void *user_data) {
    (void)address; (void)size; (void)user_data;
    uint32_t code = 0, param = 0;
    uc_reg_read(uc, UC_ARM_REG_R0, &code);
    uc_reg_read(uc, UC_ARM_REG_R1, &param);
    if (code == 101u) {
        if (param > 3u) {
            arm_return_with_r0(uc, (uint32_t)MR_IGNORE);
            return;
        }
        int32_t w = (param & 1u) ? SCREEN_HEIGHT : SCREEN_WIDTH;
        int32_t h = (param & 1u) ? SCREEN_WIDTH : SCREEN_HEIGHT;
        retrom_set_screen_size(w, h);
        uint32_t r9 = 0;
        uc_reg_read(uc, UC_ARM_REG_R9, &r9);
        if (mrp_range_valid(r9 + R9_OFF_SCREEN_W, 8)) {
            *(int32_t *)getMrpMemPtr(r9 + R9_OFF_SCREEN_W) = w;
            *(int32_t *)getMrpMemPtr(r9 + R9_OFF_SCREEN_H) = h;
        }
        if (mrp_range_valid(r9 + R9_OFF_MR_BITMAP30, 4)) {
            uint16_t *bm = (uint16_t *)getMrpMemPtr(r9 + R9_OFF_MR_BITMAP30);
            bm[0] = (uint16_t)w;
            bm[1] = (uint16_t)h;
        }
        arm_return_with_r0(uc, (uint32_t)MR_SUCCESS);
        return;
    }
    if (code == 1020u) {
        arm_return_with_r0(uc, 1001u); /* MR_PLAT_VALUE_BASE + 1: backlight on */
        return;
    }
    if (code == 1231u) {
        int32_t pos = my_tell((int32_t)param);
        arm_return_with_r0(uc, pos >= 0 ? (uint32_t)(1000 + pos) : (uint32_t)MR_FAILED);
        return;
    }
    if (code == 1214u || code == 1302u || code == 1328u) {
        arm_return_with_r0(uc, (uint32_t)MR_SUCCESS);
        return;
    }
}

static void hook_mr_getScreenInfo(uc_engine *uc, uint64_t address, uint32_t size, void *user_data) {
    (void)address; (void)size; (void)user_data;
    uint32_t info = 0;
    uc_reg_read(uc, UC_ARM_REG_R0, &info);
    if (!info || !mrp_range_valid(info, 12)) {
        return;
    }
    uint32_t *s = (uint32_t *)getMrpMemPtr(info);
    s[0] = (uint32_t)retrom_get_screen_width();
    s[1] = (uint32_t)retrom_get_screen_height();
    s[2] = 16u;
    arm_return_with_r0(uc, (uint32_t)MR_SUCCESS);
}

static void hook_mr_malloc_screenbuf(uc_engine *uc, uint64_t address, uint32_t size, void *user_data) {
    (void)address; (void)size; (void)user_data;
    uint32_t req = 0, r9 = 0;
    uc_reg_read(uc, UC_ARM_REG_R0, &req);
    if (req != (uint32_t)(SCREEN_WIDTH * SCREEN_HEIGHT * 2)) {
        return; /* normal Mythroad heap allocation */
    }
    uc_reg_read(uc, UC_ARM_REG_R9, &r9);
    if (!mrp_range_valid(r9 + R9_OFF_SCREEN_BUF, 4)) {
        return;
    }
    if (*(uint32_t *)getMrpMemPtr(r9 + R9_OFF_SCREEN_BUF) != 0) {
        return; /* mr_screenBuf already allocated; let normal heap handle app allocations */
    }
    /*
     * Allocate Mythroad's primary mr_screenBuf outside [LG_mem_base, LG_mem_end),
     * matching MTK hardware LCD framebuffer / MR_SECOND_BUF semantics so apps that
     * borrow mr_screenBuf and pass it to mr_free() never corrupt the Mythroad heap.
     */
    void *mem = (g_exram_count < EXRAM_MAX_SLOTS) ? my_mallocExt(req) : NULL;
    if (!mem) {
        return;
    }
    memset(mem, 0, req);
    uint32_t mrp_addr = toMrpMemAddr(mem);
    g_exram_addrs[g_exram_count++] = mrp_addr;
    arm_return_with_r0(uc, mrp_addr);
}

static void hook_mr_getUserInfo(uc_engine *uc, uint64_t address, uint32_t size, void *user_data) {
    (void)address; (void)size; (void)user_data;
    uint32_t info = 0;
    uc_reg_read(uc, UC_ARM_REG_R0, &info);
    if (!info) {
        arm_return_with_r0(uc, (uint32_t)MR_FAILED);
        return;
    }
    if (!mrp_range_valid(info, 64)) {
        return;
    }
    uint8_t *p = (uint8_t *)getMrpMemPtr(info);
    memset(p, 0, 64);
    memcpy(p + 0, "864086040622841", 16);
    memcpy(p + 16, "460019707327302", 16);
    memcpy(p + 32, "vmrp", 5);
    memcpy(p + 40, "vmrp", 5);
    *(uint32_t *)(p + 48) = MTK_PLAT_VER_MT6225;
    arm_return_with_r0(uc, (uint32_t)MR_SUCCESS);
}

#ifdef RETROM_WEB_HOST
EM_JS(int32_t, js_mr_menuCreate, (const char *title, int32_t num), {
    return Module.retromHost && Module.retromHost.menuCreate ? Module.retromHost.menuCreate(title, num) : -1;
});
EM_JS(int32_t, js_mr_menuSetItem, (int32_t menu, const char *text, int32_t index), {
    return Module.retromHost && Module.retromHost.menuSetItem ? Module.retromHost.menuSetItem(menu, text, index) : -1;
});
EM_JS(int32_t, js_mr_menuShow, (int32_t menu), {
    return Module.retromHost && Module.retromHost.menuShow ? Module.retromHost.menuShow(menu) : 1;
});
EM_JS(int32_t, js_mr_menuRelease, (int32_t menu), {
    return Module.retromHost && Module.retromHost.menuRelease ? Module.retromHost.menuRelease(menu) : 1;
});
EM_JS(int32_t, js_mr_menuRefresh, (int32_t menu), {
    return Module.retromHost && Module.retromHost.menuRefresh ? Module.retromHost.menuRefresh(menu) : 1;
});
#else
static int32_t js_mr_menuCreate(const char *title, int32_t num) { (void)title; (void)num; return MR_FAILED; }
static int32_t js_mr_menuSetItem(int32_t menu, const char *text, int32_t index) { (void)menu; (void)text; (void)index; return MR_FAILED; }
static int32_t js_mr_menuShow(int32_t menu) { (void)menu; return MR_IGNORE; }
static int32_t js_mr_menuRelease(int32_t menu) { (void)menu; return MR_IGNORE; }
static int32_t js_mr_menuRefresh(int32_t menu) { (void)menu; return MR_IGNORE; }
#endif

static inline const char *guest_ucs2_ptr(uint32_t addr) {
    if (!addr || !mrp_range_valid(addr, 2)) {
        return NULL;
    }
    return (const char *)getMrpMemPtr(addr);
}

static void hook_mr_menuCreate(uc_engine *uc, uint64_t address, uint32_t size, void *user_data) {
    (void)address; (void)size; (void)user_data;
    uint32_t title = 0, num = 0;
    uc_reg_read(uc, UC_ARM_REG_R0, &title);
    uc_reg_read(uc, UC_ARM_REG_R1, &num);
    int32_t rc = js_mr_menuCreate(guest_ucs2_ptr(title), (int32_t)(int16_t)(num & 0xffffu));
    arm_return_with_r0(uc, (uint32_t)rc);
}

static void hook_mr_menuSetItem(uc_engine *uc, uint64_t address, uint32_t size, void *user_data) {
    (void)address; (void)size; (void)user_data;
    uint32_t menu = 0, text = 0, index = 0;
    uc_reg_read(uc, UC_ARM_REG_R0, &menu);
    uc_reg_read(uc, UC_ARM_REG_R1, &text);
    uc_reg_read(uc, UC_ARM_REG_R2, &index);
    int32_t rc = js_mr_menuSetItem((int32_t)menu, guest_ucs2_ptr(text), (int32_t)index);
    arm_return_with_r0(uc, (uint32_t)rc);
}

static void hook_mr_menuShow(uc_engine *uc, uint64_t address, uint32_t size, void *user_data) {
    (void)address; (void)size; (void)user_data;
    uint32_t menu = 0;
    uc_reg_read(uc, UC_ARM_REG_R0, &menu);
    int32_t rc = js_mr_menuShow((int32_t)menu);
    arm_return_with_r0(uc, (uint32_t)rc);
}

static void hook_mr_menuRelease(uc_engine *uc, uint64_t address, uint32_t size, void *user_data) {
    (void)address; (void)size; (void)user_data;
    uint32_t menu = 0;
    uc_reg_read(uc, UC_ARM_REG_R0, &menu);
    int32_t rc = js_mr_menuRelease((int32_t)menu);
    arm_return_with_r0(uc, (uint32_t)rc);
}

static void hook_mr_menuRefresh(uc_engine *uc, uint64_t address, uint32_t size, void *user_data) {
    (void)address; (void)size; (void)user_data;
    uint32_t menu = 0;
    uc_reg_read(uc, UC_ARM_REG_R0, &menu);
    int32_t rc = js_mr_menuRefresh((int32_t)menu);
    arm_return_with_r0(uc, (uint32_t)rc);
}

/* ==================== Native Drawing Accelerators ==================== */

#define MR_BM_OR          0u
#define MR_BM_XOR         1u
#define MR_BM_COPY        2u
#define MR_BM_NOT         3u
#define MR_BM_MERGENOT    4u
#define MR_BM_ANDNOT      5u
#define MR_BM_TRANSPARENT 6u
#define MR_BM_AND         7u
#define MR_BM_GRAY        8u
#define MR_BM_REVERSE     9u
#define MR_SPRITE_TRANS   0x0400u
#define MR_SPRITE_MASK    0x03ffu
#define MR_TILE_SHIFT     11u

static inline uint16_t mr_make_rgb565(uint32_t r, uint32_t g, uint32_t b) {
    return (uint16_t)(((r >> 3) << 11) + ((g >> 2) << 5) + (b >> 3));
}

static inline bool read_screen_target(uc_engine *uc, uint16_t **out_buf, int32_t *out_w, int32_t *out_h) {
    uint32_t r9 = 0;
    uc_reg_read(uc, UC_ARM_REG_R9, &r9);
    if (!mrp_range_valid(r9 + R9_OFF_SCREEN_BUF, 12)) {
        return false;
    }
    uint32_t buf_addr = *(uint32_t *)getMrpMemPtr(r9 + R9_OFF_SCREEN_BUF);
    int32_t sw = *(int32_t *)getMrpMemPtr(r9 + R9_OFF_SCREEN_W);
    int32_t sh = *(int32_t *)getMrpMemPtr(r9 + R9_OFF_SCREEN_H);
    if (!buf_addr || (buf_addr & 1u) || sw <= 0 || sh <= 0 || sw > 2048 || sh > 2048) {
        return false;
    }
    uint32_t bytes = (uint32_t)sw * (uint32_t)sh * 2u;
    if (!mrp_range_valid(buf_addr, bytes)) {
        return false;
    }
    *out_buf = (uint16_t *)getMrpMemPtr(buf_addr);
    *out_w = sw;
    *out_h = sh;
    return true;
}

static void hook_draw_point(uc_engine *uc, uint64_t address, uint32_t size, void *user_data) {
    (void)address; (void)size; (void)user_data;
    uint16_t *scr = NULL;
    int32_t sw = 0, sh = 0;
    if (!read_screen_target(uc, &scr, &sw, &sh)) {
        return;
    }
    uint32_t r0 = 0, r1 = 0, r2 = 0;
    uc_reg_read(uc, UC_ARM_REG_R0, &r0);
    uc_reg_read(uc, UC_ARM_REG_R1, &r1);
    uc_reg_read(uc, UC_ARM_REG_R2, &r2);
    int32_t x = (int16_t)(r0 & 0xffffu);
    int32_t y = (int16_t)(r1 & 0xffffu);
    if (x >= 0 && y >= 0 && x < sw && y < sh) {
        scr[y * sw + x] = (uint16_t)(r2 & 0xffffu);
    }
    arm_return_void(uc);
}

static void hook_draw_rect(uc_engine *uc, uint64_t address, uint32_t size, void *user_data) {
    (void)address; (void)size; (void)user_data;
    uint16_t *scr = NULL;
    int32_t sw = 0, sh = 0;
    if (!read_screen_target(uc, &scr, &sw, &sh)) {
        return;
    }
    uint32_t r0 = 0, r1 = 0, r2 = 0, r3 = 0, sp = 0;
    uc_reg_read(uc, UC_ARM_REG_R0, &r0);
    uc_reg_read(uc, UC_ARM_REG_R1, &r1);
    uc_reg_read(uc, UC_ARM_REG_R2, &r2);
    uc_reg_read(uc, UC_ARM_REG_R3, &r3);
    uc_reg_read(uc, UC_ARM_REG_SP, &sp);
    if (!mrp_range_valid(sp, 12)) {
        return;
    }
    const uint32_t *stk = (const uint32_t *)getMrpMemPtr(sp);
    int32_t x = (int16_t)(r0 & 0xffffu);
    int32_t y = (int16_t)(r1 & 0xffffu);
    int32_t w = (int16_t)(r2 & 0xffffu);
    int32_t h = (int16_t)(r3 & 0xffffu);
    uint16_t color = mr_make_rgb565(stk[0] & 0xffu, stk[1] & 0xffu, stk[2] & 0xffu);

    int32_t min_x = x > 0 ? x : 0;
    int32_t min_y = y > 0 ? y : 0;
    int32_t max_x = (x + w) < sw ? (x + w) : sw;
    int32_t max_y = (y + h) < sh ? (y + h) : sh;
    if (max_x > min_x && max_y > min_y) {
        int32_t span = max_x - min_x;
        uint16_t *first_row = scr + min_y * sw + min_x;
        for (int32_t dx = 0; dx < span; dx++) {
            first_row[dx] = color;
        }
        size_t row_bytes = (size_t)span * 2u;
        for (int32_t dy = min_y + 1; dy < max_y; dy++) {
            memcpy(scr + dy * sw + min_x, first_row, row_bytes);
        }
    }
    arm_return_void(uc);
}

static void hook_eff_set_con(uc_engine *uc, uint64_t address, uint32_t size, void *user_data) {
    (void)address; (void)size; (void)user_data;
    uint16_t *scr = NULL;
    int32_t sw = 0, sh = 0;
    if (!read_screen_target(uc, &scr, &sw, &sh)) {
        return;
    }
    uint32_t r0 = 0, r1 = 0, r2 = 0, r3 = 0, sp = 0;
    uc_reg_read(uc, UC_ARM_REG_R0, &r0);
    uc_reg_read(uc, UC_ARM_REG_R1, &r1);
    uc_reg_read(uc, UC_ARM_REG_R2, &r2);
    uc_reg_read(uc, UC_ARM_REG_R3, &r3);
    uc_reg_read(uc, UC_ARM_REG_SP, &sp);
    if (!mrp_range_valid(sp, 12)) {
        return;
    }
    const uint32_t *stk = (const uint32_t *)getMrpMemPtr(sp);
    int32_t x = (int16_t)(r0 & 0xffffu);
    int32_t y = (int16_t)(r1 & 0xffffu);
    int32_t w = (int16_t)(r2 & 0xffffu);
    int32_t h = (int16_t)(r3 & 0xffffu);
    int32_t perr = (int16_t)(stk[0] & 0xffffu);
    int32_t perg = (int16_t)(stk[1] & 0xffffu);
    int32_t perb = (int16_t)(stk[2] & 0xffffu);

    int32_t min_x = x > 0 ? x : 0;
    int32_t min_y = y > 0 ? y : 0;
    int32_t max_x = (x + w) < sw ? (x + w) : sw;
    int32_t max_y = (y + h) < sh ? (y + h) : sh;
    for (int32_t dy = min_y; dy < max_y; dy++) {
        uint16_t *dst = scr + dy * sw + min_x;
        for (int32_t dx = min_x; dx < max_x; dx++) {
            uint32_t c = *dst;
            uint32_t out = ((((c & 0xf800u) * (uint32_t)perr) >> 8) & 0xf800u)
                         | ((((c & 0x07e0u) * (uint32_t)perg) >> 8) & 0x07e0u)
                         | ((((c & 0x001fu) * (uint32_t)perb) >> 8) & 0x001fu);
            *dst++ = (uint16_t)out;
        }
    }
    arm_return_with_r0(uc, 0u);
}

static void hook_draw_bitmap(uc_engine *uc, uint64_t address, uint32_t size, void *user_data) {
    (void)address; (void)size; (void)user_data;
    uint16_t *scr = NULL;
    int32_t sw = 0, sh = 0;
    if (!read_screen_target(uc, &scr, &sw, &sh)) {
        return;
    }
    uint32_t p_addr = 0, r1 = 0, r2 = 0, r3 = 0, sp = 0;
    uc_reg_read(uc, UC_ARM_REG_R0, &p_addr);
    uc_reg_read(uc, UC_ARM_REG_R1, &r1);
    uc_reg_read(uc, UC_ARM_REG_R2, &r2);
    uc_reg_read(uc, UC_ARM_REG_R3, &r3);
    uc_reg_read(uc, UC_ARM_REG_SP, &sp);
    if (!p_addr || (p_addr & 1u) || !mrp_range_valid(sp, 24)) {
        return;
    }
    const uint32_t *stk = (const uint32_t *)getMrpMemPtr(sp);
    int32_t x = (int16_t)(r1 & 0xffffu);
    int32_t y = (int16_t)(r2 & 0xffffu);
    uint32_t w = r3 & 0xffffu;
    uint32_t h = stk[0] & 0xffffu;
    uint32_t rop = stk[1] & 0xffffu;
    uint16_t trans = (uint16_t)(stk[2] & 0xffffu);
    int32_t sx = (int16_t)(stk[3] & 0xffffu);
    int32_t sy = (int16_t)(stk[4] & 0xffffu);
    int32_t mw = (int16_t)(stk[5] & 0xffffu);

    int32_t min_x = x > 0 ? x : 0;
    int32_t min_y = y > 0 ? y : 0;
    int32_t max_x = (x + (int32_t)w) < sw ? (x + (int32_t)w) : sw;
    int32_t max_y = (y + (int32_t)h) < sh ? (y + (int32_t)h) : sh;
    if (max_x <= min_x || max_y <= min_y) {
        arm_return_void(uc);
        return;
    }

    int32_t span = max_x - min_x;
    if (rop > MR_SPRITE_TRANS) {
        uint32_t bm_rop = rop & MR_SPRITE_MASK;
        uint32_t bm_mode = (rop >> MR_TILE_SHIFT) & 0x3u;
        uint32_t bm_flip = (rop >> MR_TILE_SHIFT) & 0x4u;
        if (bm_rop != MR_BM_COPY && !(bm_rop == MR_BM_TRANSPARENT && bm_mode == 0u && bm_flip == 0u)) {
            return; /* fallback to ARM for uncommon rotated-transparent sprite flags */
        }
        uint32_t src_bytes = w * h * 2u;
        if (!mrp_range_valid(p_addr, src_bytes)) {
            return;
        }
        const uint16_t *p = (const uint16_t *)getMrpMemPtr(p_addr);
        if (bm_rop == MR_BM_TRANSPARENT) {
            for (int32_t dy = min_y; dy < max_y; dy++) {
                uint16_t *dst = scr + dy * sw + min_x;
                const uint16_t *src = p + (size_t)(dy - y) * w + (size_t)(min_x - x);
                for (int32_t dx = 0; dx < span; dx++) {
                    uint16_t px = src[dx];
                    if (px != trans) {
                        dst[dx] = px;
                    }
                }
            }
            arm_return_void(uc);
            return;
        }
        /* bm_rop == MR_BM_COPY */
        switch (bm_mode) {
            case 0u: /* MR_ROTATE_0 */
                for (int32_t dy = min_y; dy < max_y; dy++) {
                    uint16_t *dst = scr + dy * sw + min_x;
                    size_t row = bm_flip ? (h - 1u - (uint32_t)(dy - y)) : (uint32_t)(dy - y);
                    const uint16_t *src = p + row * w + (size_t)(min_x - x);
                    memcpy(dst, src, (size_t)span * 2u);
                }
                break;
            case 1u: /* MR_ROTATE_90 */
                for (int32_t dy = min_y; dy < max_y; dy++) {
                    uint16_t *dst = scr + dy * sw + min_x;
                    int32_t srow = bm_flip ? ((int32_t)h - 1 - (min_x - x)) : (min_x - x);
                    int32_t scol = (int32_t)w - 1 - (dy - y);
                    int32_t step = bm_flip ? -(int32_t)w : (int32_t)w;
                    const uint16_t *src = p + srow * (int32_t)w + scol;
                    for (int32_t dx = 0; dx < span; dx++) {
                        dst[dx] = *src;
                        src += step;
                    }
                }
                break;
            case 2u: /* MR_ROTATE_180 */
                for (int32_t dy = min_y; dy < max_y; dy++) {
                    uint16_t *dst = scr + dy * sw + min_x;
                    size_t row = bm_flip ? (uint32_t)(dy - y) : (h - 1u - (uint32_t)(dy - y));
                    const uint16_t *src = p + row * w + (w - 1u - (uint32_t)(min_x - x));
                    for (int32_t dx = 0; dx < span; dx++) {
                        dst[dx] = *src--;
                    }
                }
                break;
            case 3u: /* MR_ROTATE_270 */
                for (int32_t dy = min_y; dy < max_y; dy++) {
                    uint16_t *dst = scr + dy * sw + min_x;
                    int32_t srow = bm_flip ? (min_x - x) : ((int32_t)h - 1 - (min_x - x));
                    int32_t scol = dy - y;
                    int32_t step = bm_flip ? (int32_t)w : -(int32_t)w;
                    const uint16_t *src = p + srow * (int32_t)w + scol;
                    for (int32_t dx = 0; dx < span; dx++) {
                        dst[dx] = *src;
                        src += step;
                    }
                }
                break;
        }
        arm_return_void(uc);
        return;
    }

    if (rop > MR_BM_REVERSE || mw <= 0) {
        return;
    }
    int64_t first_off = ((int64_t)(min_y - y + sy) * (int64_t)mw + (int64_t)(min_x - x + sx)) * 2;
    int64_t last_off = ((int64_t)(max_y - 1 - y + sy) * (int64_t)mw + (int64_t)(max_x - 1 - x + sx) + 1) * 2;
    if (first_off < 0 || last_off < first_off || last_off > 0x7fffffff ||
        !mrp_range_valid(p_addr + (uint32_t)first_off, (uint32_t)(last_off - first_off))) {
        return;
    }
    const uint16_t *p = (const uint16_t *)getMrpMemPtr(p_addr);
    switch (rop) {
        case MR_BM_TRANSPARENT:
            for (int32_t dy = min_y; dy < max_y; dy++) {
                uint16_t *dst = scr + dy * sw + min_x;
                const uint16_t *src = p + (size_t)(dy - y + sy) * (size_t)mw + (size_t)(min_x - x + sx);
                for (int32_t dx = 0; dx < span; dx++) {
                    uint16_t px = src[dx];
                    if (px != trans) {
                        dst[dx] = px;
                    }
                }
            }
            break;
        case MR_BM_COPY:
            for (int32_t dy = min_y; dy < max_y; dy++) {
                uint16_t *dst = scr + dy * sw + min_x;
                const uint16_t *src = p + (size_t)(dy - y + sy) * (size_t)mw + (size_t)(min_x - x + sx);
                memcpy(dst, src, (size_t)span * 2u);
            }
            break;
        case MR_BM_GRAY:
            for (int32_t dy = min_y; dy < max_y; dy++) {
                uint16_t *dst = scr + dy * sw + min_x;
                const uint16_t *src = p + (size_t)(dy - y + sy) * (size_t)mw + (size_t)(min_x - x + sx);
                for (int32_t dx = 0; dx < span; dx++) {
                    uint16_t px = src[dx];
                    if (px != trans) {
                        uint32_t r = (px & 0xf800u) >> 11;
                        uint32_t g = (px & 0x07e0u) >> 6;
                        uint32_t b = (px & 0x001fu);
                        uint32_t lum = (r * 60u + g * 118u + b * 22u) / 25u;
                        dst[dx] = mr_make_rgb565(lum, lum, lum);
                    }
                }
            }
            break;
        case MR_BM_REVERSE:
            for (int32_t dy = min_y; dy < max_y; dy++) {
                uint16_t *dst = scr + dy * sw + min_x;
                const uint16_t *src = p + (size_t)(dy - y + sy) * (size_t)mw + (size_t)(min_x - x + sx);
                for (int32_t dx = 0; dx < span; dx++) {
                    uint16_t px = src[dx];
                    if (px != trans) {
                        dst[dx] = (uint16_t)(~px);
                    }
                }
            }
            break;
        case MR_BM_OR:
            for (int32_t dy = min_y; dy < max_y; dy++) {
                uint16_t *dst = scr + dy * sw + min_x;
                const uint16_t *src = p + (size_t)(dy - y + sy) * (size_t)mw + (size_t)(min_x - x + sx);
                for (int32_t dx = 0; dx < span; dx++) dst[dx] |= src[dx];
            }
            break;
        case MR_BM_XOR:
            for (int32_t dy = min_y; dy < max_y; dy++) {
                uint16_t *dst = scr + dy * sw + min_x;
                const uint16_t *src = p + (size_t)(dy - y + sy) * (size_t)mw + (size_t)(min_x - x + sx);
                for (int32_t dx = 0; dx < span; dx++) dst[dx] ^= src[dx];
            }
            break;
        case MR_BM_NOT:
            for (int32_t dy = min_y; dy < max_y; dy++) {
                uint16_t *dst = scr + dy * sw + min_x;
                const uint16_t *src = p + (size_t)(dy - y + sy) * (size_t)mw + (size_t)(min_x - x + sx);
                for (int32_t dx = 0; dx < span; dx++) dst[dx] = (uint16_t)(~src[dx]);
            }
            break;
        case MR_BM_MERGENOT:
            for (int32_t dy = min_y; dy < max_y; dy++) {
                uint16_t *dst = scr + dy * sw + min_x;
                const uint16_t *src = p + (size_t)(dy - y + sy) * (size_t)mw + (size_t)(min_x - x + sx);
                for (int32_t dx = 0; dx < span; dx++) dst[dx] |= (uint16_t)(~src[dx]);
            }
            break;
        case MR_BM_ANDNOT:
            for (int32_t dy = min_y; dy < max_y; dy++) {
                uint16_t *dst = scr + dy * sw + min_x;
                const uint16_t *src = p + (size_t)(dy - y + sy) * (size_t)mw + (size_t)(min_x - x + sx);
                for (int32_t dx = 0; dx < span; dx++) dst[dx] &= (uint16_t)(~src[dx]);
            }
            break;
        case MR_BM_AND:
            for (int32_t dy = min_y; dy < max_y; dy++) {
                uint16_t *dst = scr + dy * sw + min_x;
                const uint16_t *src = p + (size_t)(dy - y + sy) * (size_t)mw + (size_t)(min_x - x + sx);
                for (int32_t dx = 0; dx < span; dx++) dst[dx] &= src[dx];
            }
            break;
        default:
            return;
    }
    arm_return_void(uc);
}

static void hook_draw_bitmap_ex(uc_engine *uc, uint64_t address, uint32_t size, void *user_data) {
    (void)address; (void)size; (void)user_data;
    uint32_t src_st_addr = 0, dst_st_addr = 0, r2 = 0, r3 = 0, sp = 0;
    uc_reg_read(uc, UC_ARM_REG_R0, &src_st_addr);
    uc_reg_read(uc, UC_ARM_REG_R1, &dst_st_addr);
    uc_reg_read(uc, UC_ARM_REG_R2, &r2);
    uc_reg_read(uc, UC_ARM_REG_R3, &r3);
    uc_reg_read(uc, UC_ARM_REG_SP, &sp);
    if (!mrp_range_valid(src_st_addr, 12) || !mrp_range_valid(dst_st_addr, 12) || !mrp_range_valid(sp, 8)) {
        return;
    }
    const uint32_t *stk = (const uint32_t *)getMrpMemPtr(sp);
    uint32_t trans_addr = stk[0];
    uint16_t trans = (uint16_t)(stk[1] & 0xffffu);
    if (!mrp_range_valid(trans_addr, 10)) {
        return;
    }

    const uint8_t *ss = (const uint8_t *)getMrpMemPtr(src_st_addr);
    const uint8_t *ds = (const uint8_t *)getMrpMemPtr(dst_st_addr);
    uint32_t sp_addr = *(const uint32_t *)(ss + 0);
    uint16_t sw = *(const uint16_t *)(ss + 4);
    uint16_t sh = *(const uint16_t *)(ss + 6);
    uint16_t sx = *(const uint16_t *)(ss + 8);
    uint16_t sy = *(const uint16_t *)(ss + 10);

    uint32_t dp_addr = *(const uint32_t *)(ds + 0);
    uint16_t dw = *(const uint16_t *)(ds + 4);
    uint16_t dh = *(const uint16_t *)(ds + 6);
    uint16_t dx0 = *(const uint16_t *)(ds + 8);
    uint16_t dy0 = *(const uint16_t *)(ds + 10);

    const int16_t *tr = (const int16_t *)getMrpMemPtr(trans_addr);
    int32_t A = tr[0], B = tr[1], C = tr[2], D = tr[3];
    uint16_t rop = (uint16_t)tr[4];
    int32_t I = A * D - B * C;
    if (I == 0 || (rop != MR_BM_TRANSPARENT && rop != MR_BM_COPY)) {
        return;
    }
    if (!sp_addr || !dp_addr || (sp_addr & 1u) || (dp_addr & 1u) || sw == 0 || sh == 0 || dw == 0 || dh == 0) {
        return;
    }
    uint32_t w = r2 & 0xffffu;
    uint32_t h = r3 & 0xffffu;
    if ((uint32_t)sx + w > sw || (uint32_t)sy + h > sh) {
        return;
    }
    if (!mrp_range_valid(sp_addr, (uint32_t)sw * (uint32_t)sh * 2u) ||
        !mrp_range_valid(dp_addr, (uint32_t)dw * (uint32_t)dh * 2u)) {
        return;
    }

    const uint16_t *src_base = (const uint16_t *)getMrpMemPtr(sp_addr);
    uint16_t *dst_base = (uint16_t *)getMrpMemPtr(dp_addr);
    int32_t center_x = (int32_t)dx0 + (int32_t)(w / 2u);
    int32_t center_y = (int32_t)dy0 + (int32_t)(h / 2u);
    int32_t abs_c = C < 0 ? -C : C;
    int32_t abs_d = D < 0 ? -D : D;
    int32_t max_y = (abs_c * (int32_t)w + abs_d * (int32_t)h) >> 9;
    int32_t min_y = -max_y;
    if (max_y > (int32_t)dh - center_y) max_y = (int32_t)dh - center_y;
    if (min_y < -center_y) min_y = -center_y;

    int32_t wi = ((int32_t)w * I) >> 9;
    int32_t hi = ((int32_t)h * I) >> 9;
    for (int32_t dy = min_y; dy < max_y; dy++) {
        int32_t x1_max = 999, x2_max = 999, x1_min = -999, x2_min = -999;
        if (D != 0) {
            int32_t a1 = (wi + B * dy) / D;
            int32_t a2 = (B * dy - wi) / D;
            x1_max = a1 > a2 ? a1 : a2;
            x1_min = a1 < a2 ? a1 : a2;
        }
        if (C != 0) {
            int32_t b1 = (A * dy + hi) / C;
            int32_t b2 = (A * dy - hi) / C;
            x2_max = b1 > b2 ? b1 : b2;
            x2_min = b1 < b2 ? b1 : b2;
        }
        int32_t max_x = x1_max < x2_max ? x1_max : x2_max;
        int32_t min_x = x1_min > x2_min ? x1_min : x2_min;
        if (max_x > (int32_t)dw - center_x) max_x = (int32_t)dw - center_x;
        if (min_x < -center_x) min_x = -center_x;
        if (max_x <= min_x) continue;

        uint16_t *dstp = dst_base + (dy + center_y) * (int32_t)dw + (min_x + center_x);
        if (rop == MR_BM_TRANSPARENT) {
            for (int32_t dx = min_x; dx < max_x; dx++) {
                int32_t oy = ((A * dy - C * dx) << 8) / I + (int32_t)(h / 2u);
                int32_t ox = ((D * dx - B * dy) << 8) / I + (int32_t)(w / 2u);
                if (oy >= 0 && oy < (int32_t)h && ox >= 0 && ox < (int32_t)w) {
                    uint16_t px = src_base[(oy + (int32_t)sy) * (int32_t)sw + (ox + (int32_t)sx)];
                    if (px != trans) {
                        *dstp = px;
                    }
                }
                dstp++;
            }
        } else {
            for (int32_t dx = min_x; dx < max_x; dx++) {
                int32_t oy = ((A * dy - C * dx) << 8) / I + (int32_t)(h / 2u);
                int32_t ox = ((D * dx - B * dy) << 8) / I + (int32_t)(w / 2u);
                if (oy >= 0 && oy < (int32_t)h && ox >= 0 && ox < (int32_t)w) {
                    *dstp = src_base[(oy + (int32_t)sy) * (int32_t)sw + (ox + (int32_t)sx)];
                }
                dstp++;
            }
        }
    }
    arm_return_void(uc);
}

static void hook_transbitmap_draw(uc_engine *uc, uint64_t address, uint32_t size, void *user_data) {
    (void)address; (void)size; (void)user_data;
    uint32_t h_addr = 0, dst_addr = 0, r2 = 0, r3 = 0, sp = 0;
    uc_reg_read(uc, UC_ARM_REG_R0, &h_addr);
    uc_reg_read(uc, UC_ARM_REG_R1, &dst_addr);
    uc_reg_read(uc, UC_ARM_REG_R2, &r2);
    uc_reg_read(uc, UC_ARM_REG_R3, &r3);
    uc_reg_read(uc, UC_ARM_REG_SP, &sp);
    if (!h_addr) {
        arm_return_with_r0(uc, (uint32_t)MR_FAILED);
        return;
    }
    if (!mrp_range_valid(h_addr, 32) || !mrp_range_valid(sp, 24)) {
        return;
    }
    const uint8_t *tb = (const uint8_t *)getMrpMemPtr(h_addr);
    uint32_t data_addr = *(const uint32_t *)(tb + 0);
    int32_t tb_h = *(const int32_t *)(tb + 8);
    int32_t max_w = *(const int32_t *)(tb + 12);
    uint16_t trans = *(const uint16_t *)(tb + 16);
    uint32_t mat_addr = *(const uint32_t *)(tb + 20);
    int32_t mark_cnt = *(const int32_t *)(tb + 24);

    int32_t dest_max_w = (int32_t)r2;
    int32_t dest_max_h = (int32_t)r3;
    const int32_t *stk = (const int32_t *)getMrpMemPtr(sp);
    int32_t sx = stk[0], sy = stk[1], width = stk[2], height = stk[3], dx = stk[4], dy = stk[5];

    if (dx < 0) { sx += -dx; width += dx; dx = 0; }
    if (dy < 0) { sy += -dy; height += dy; dy = 0; }
    if (width > dest_max_w - dx) width = dest_max_w - dx;
    if (height > dest_max_h - dy) height = dest_max_h - dy;
    if (width <= 0 || height <= 0) {
        arm_return_with_r0(uc, 0u);
        return;
    }
    if (!dst_addr || (dst_addr & 1u) || !data_addr || (data_addr & 1u) || !mat_addr || (mat_addr & 1u) ||
        dest_max_w <= 0 || dest_max_h <= 0 || max_w <= 0 || tb_h <= 0 || mark_cnt < 0 ||
        sx < 0 || sy < 0 || sy + height > tb_h || sx + width > max_w) {
        return;
    }
    if (!mrp_range_valid(dst_addr, (uint32_t)dest_max_w * (uint32_t)dest_max_h * 2u) ||
        !mrp_range_valid(data_addr, (uint32_t)max_w * (uint32_t)tb_h * 2u) ||
        (mark_cnt > 0 && !mrp_range_valid(mat_addr, (uint32_t)tb_h * (uint32_t)mark_cnt * 4u))) {
        return;
    }

    const uint16_t *src_line = (const uint16_t *)getMrpMemPtr(data_addr) + (size_t)max_w * (size_t)sy;
    uint16_t *dst_line = (uint16_t *)getMrpMemPtr(dst_addr) + (size_t)dest_max_w * (size_t)dy + (size_t)dx;
    const int16_t *mm = (const int16_t *)getMrpMemPtr(mat_addr) + (size_t)sy * 2u * (size_t)mark_cnt;
    int32_t pos1_e = sx + width;

    for (int32_t i = sy; i < sy + height; i++) {
        int32_t has_next = 0, next_pixel = 0;
        for (int32_t j = 0; j < mark_cnt; j++) {
            int32_t start_px = mm[j * 2];
            if (start_px < 0) break;
            int32_t len = mm[j * 2 + 1];
            if (j == mark_cnt - 1) {
                has_next = len & 0x4000;
                len &= 0x3fff;
                if (has_next) next_pixel = start_px + len;
            }
            int32_t pos2_e = start_px + len;
            if (pos2_e < start_px || pos1_e < sx) continue;
            if (start_px < sx) start_px = sx;
            if (pos2_e > pos1_e) pos2_e = pos1_e;
            int32_t actual = pos2_e - start_px;
            if (actual > 0) {
                memcpy(dst_line + (start_px - sx), src_line + start_px, (size_t)actual * 2u);
            }
        }
        if (has_next) {
            int32_t start_px = next_pixel > sx ? next_pixel : sx;
            const uint16_t *sp_px = src_line + start_px;
            uint16_t *dp_px = dst_line + (start_px - sx);
            for (int32_t k = start_px; k < pos1_e; k++) {
                uint16_t px = *sp_px++;
                if (px != trans) *dp_px = px;
                dp_px++;
            }
        }
        src_line += max_w;
        dst_line += dest_max_w;
        mm += (size_t)mark_cnt * 2u;
    }
    arm_return_with_r0(uc, 0u);
}

void retrom_accel_attach(uc_engine *uc, const uint8_t *code_buf, size_t code_len) {
    g_exram_count = 0;
    if (!uc || !code_buf || code_len != CFUNC_EXPECTED_LEN) {
        return;
    }
    uint32_t crc = retrom_crc32_update(0xffffffffu, code_buf, code_len) ^ 0xffffffffu;
    if (crc != CFUNC_EXPECTED_CRC32) {
        return;
    }
    memset(g_mtk_isram_a, 0, sizeof(g_mtk_isram_a));
    memset(g_mtk_isram_b, 0, sizeof(g_mtk_isram_b));
    uc_mem_map_ptr(uc, MTK_ISRAM_A_ADDR, sizeof(g_mtk_isram_a), UC_PROT_ALL, g_mtk_isram_a);
    uc_mem_map_ptr(uc, MTK_ISRAM_B_ADDR, sizeof(g_mtk_isram_b), UC_PROT_ALL, g_mtk_isram_b);

    uc_hook h;
    uc_hook_add(uc, &h, UC_HOOK_CODE, hook_mr_inflate, NULL, VA_MR_INFLATE, VA_MR_INFLATE);
    uc_hook_add(uc, &h, UC_HOOK_CODE, hook_mr_updcrc, NULL, VA_MR_UPDCRC, VA_MR_UPDCRC);
    uc_hook_add(uc, &h, UC_HOOK_CODE, hook_mr_plat, NULL, VA_MR_PLAT, VA_MR_PLAT);
    uc_hook_add(uc, &h, UC_HOOK_CODE, hook_mr_platEx, NULL, VA_MR_PLATEX, VA_MR_PLATEX);
    uc_hook_add(uc, &h, UC_HOOK_CODE, hook_mr_getScreenInfo, NULL, VA_MR_GETSCREEN, VA_MR_GETSCREEN);
    uc_hook_add(uc, &h, UC_HOOK_CODE, hook_mr_getUserInfo, NULL, VA_MR_GETUSER, VA_MR_GETUSER);
    uc_hook_add(uc, &h, UC_HOOK_CODE, hook_mr_malloc_screenbuf, NULL, VA_MR_MALLOC, VA_MR_MALLOC);
    uc_hook_add(uc, &h, UC_HOOK_CODE, hook_mr_menuCreate, NULL, VA_MR_MENU_CREATE, VA_MR_MENU_CREATE);
    uc_hook_add(uc, &h, UC_HOOK_CODE, hook_mr_menuSetItem, NULL, VA_MR_MENU_SETITEM, VA_MR_MENU_SETITEM);
    uc_hook_add(uc, &h, UC_HOOK_CODE, hook_mr_menuShow, NULL, VA_MR_MENU_SHOW, VA_MR_MENU_SHOW);
    uc_hook_add(uc, &h, UC_HOOK_CODE, hook_mr_menuRelease, NULL, VA_MR_MENU_RELEASE, VA_MR_MENU_RELEASE);
    uc_hook_add(uc, &h, UC_HOOK_CODE, hook_mr_menuRefresh, NULL, VA_MR_MENU_REFRESH, VA_MR_MENU_REFRESH);
    uc_hook_add(uc, &h, UC_HOOK_CODE, hook_draw_point, NULL, VA_DRAW_POINT, VA_DRAW_POINT);
    uc_hook_add(uc, &h, UC_HOOK_CODE, hook_draw_rect, NULL, VA_DRAW_RECT, VA_DRAW_RECT);
    uc_hook_add(uc, &h, UC_HOOK_CODE, hook_draw_bitmap, NULL, VA_DRAW_BITMAP, VA_DRAW_BITMAP);
    uc_hook_add(uc, &h, UC_HOOK_CODE, hook_draw_bitmap_ex, NULL, VA_DRAW_BITMAP_EX, VA_DRAW_BITMAP_EX);
    uc_hook_add(uc, &h, UC_HOOK_CODE, hook_eff_set_con, NULL, VA_EFF_SET_CON, VA_EFF_SET_CON);
    uc_hook_add(uc, &h, UC_HOOK_CODE, hook_transbitmap_draw, NULL, VA_TRANSBITMAP_DRAW, VA_TRANSBITMAP_DRAW);
    uc_hook_add(uc, &h, UC_HOOK_CODE, hook_memcpy2, NULL, VA_MEMCPY2, VA_MEMCPY2);
    uc_hook_add(uc, &h, UC_HOOK_CODE, hook_memmove2, NULL, VA_MEMMOVE2, VA_MEMMOVE2);
    uc_hook_add(uc, &h, UC_HOOK_CODE, hook_memset2, NULL, VA_MEMSET2, VA_MEMSET2);
    uc_hook_add(uc, &h, UC_HOOK_CODE, hook_memcmp2, NULL, VA_MEMCMP2, VA_MEMCMP2);
}
