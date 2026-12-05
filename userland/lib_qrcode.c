#include "lib_qrcode.h"
#include "libc/libc.h"

/*
 * Simple QR encoder: byte mode only, versions 1-40, auto mask selection.
 *
 * Module buffer layout: modules[y * size + x]
 *   bit 0 = dark
 *   bit 1 = function module (finder/timing/format/...; never masked, never data)
 * The function bit is cleared before returning.
 */

#define M_DARK 1
#define M_FUNC 2

/* ---- tables (index = version, [0] unused) ---------------------------- */

static const int8_t ECC_PER_BLOCK[4][41] = {
    /* L */ {-1, 7,10,15,20,26,18,20,24,30,18,20,24,26,30,22,24,28,30,28,28,28,28,30,30,26,28,30,30,30,30,30,30,30,30,30,30,30,30,30,30},
    /* M */ {-1,10,16,26,18,24,16,18,22,22,26,30,22,22,24,24,28,28,26,26,26,26,28,28,28,28,28,28,28,28,28,28,28,28,28,28,28,28,28,28,28},
    /* Q */ {-1,13,22,18,26,18,24,18,22,20,24,28,26,24,20,30,24,28,28,26,30,28,30,30,30,30,28,30,30,30,30,30,30,30,30,30,30,30,30,30,30},
    /* H */ {-1,17,28,22,16,22,28,26,26,24,28,24,28,22,24,24,30,28,28,26,28,30,24,30,30,30,30,30,30,30,30,30,30,30,30,30,30,30,30,30,30},
};

static const int8_t NUM_BLOCKS[4][41] = {
    /* L */ {-1, 1, 1, 1, 1, 1, 2, 2, 2, 2, 4, 4, 4, 4, 4, 6, 6, 6, 6, 7, 8, 8, 9, 9,10,12,12,12,13,14,15,16,17,18,19,19,20,21,22,24,25},
    /* M */ {-1, 1, 1, 1, 2, 2, 4, 4, 4, 5, 5, 5, 8, 9, 9,10,10,11,13,14,16,17,17,18,20,21,23,25,26,28,29,31,33,35,37,38,40,43,45,47,49},
    /* Q */ {-1, 1, 1, 2, 2, 4, 4, 6, 6, 8, 8, 8,10,12,16,12,17,16,18,21,20,23,23,25,27,29,34,34,35,38,40,43,45,48,51,53,56,59,62,65,68},
    /* H */ {-1, 1, 1, 2, 4, 4, 4, 5, 6, 8, 8,11,11,16,16,18,16,19,21,25,25,25,34,30,32,35,37,40,42,45,48,51,54,57,60,63,66,70,74,77,81},
};

static const int FORMAT_ECC_BITS[4] = {1, 0, 3, 2}; /* L, M, Q, H */

/* ---- helpers --------------------------------------------------------- */

static int raw_data_modules(int ver) {
    int r = (16 * ver + 128) * ver + 64;
    if (ver >= 2) {
        int na = ver / 7 + 2;
        r -= (25 * na - 10) * na - 55;
        if (ver >= 7) r -= 36;
    }
    return r;
}

/* data codewords available (after ECC) */
static int data_codewords(int ver, int ecc) {
    return raw_data_modules(ver) / 8 - ECC_PER_BLOCK[ecc][ver] * NUM_BLOCKS[ecc][ver];
}

static int get_bit(int x, int i) { return (x >> i) & 1; }

/* ---- Reed-Solomon over GF(256), poly 0x11D --------------------------- */

static uint8_t gf_mul(uint8_t x, uint8_t y) {
    int z = 0;
    for (int i = 7; i >= 0; i--) {
        z = (z << 1) ^ ((z >> 7) * 0x11D);
        z ^= ((y >> i) & 1) * x;
    }
    return (uint8_t)z;
}

static void rs_divisor(int degree, uint8_t *out) {
    memset(out, 0, (size_t)degree);
    out[degree - 1] = 1;
    uint8_t root = 1;
    for (int i = 0; i < degree; i++) {
        for (int j = 0; j < degree; j++) {
            out[j] = gf_mul(out[j], root);
            if (j + 1 < degree) out[j] ^= out[j + 1];
        }
        root = gf_mul(root, 0x02);
    }
}

static void rs_remainder(const uint8_t *data, int len, const uint8_t *div, int degree, uint8_t *out) {
    memset(out, 0, (size_t)degree);
    for (int i = 0; i < len; i++) {
        uint8_t factor = data[i] ^ out[0];
        memmove(out, out + 1, (size_t)(degree - 1));
        out[degree - 1] = 0;
        for (int j = 0; j < degree; j++) out[j] ^= gf_mul(div[j], factor);
    }
}

/* Split data into blocks, add ECC to each, interleave into 'out'. */
static void add_ecc_and_interleave(const uint8_t *data, int ver, int ecc, uint8_t *out) {
    int nblocks   = NUM_BLOCKS[ecc][ver];
    int eccLen    = ECC_PER_BLOCK[ecc][ver];
    int raw       = raw_data_modules(ver) / 8;
    int nshort    = nblocks - raw % nblocks;
    int shortLen  = raw / nblocks;
    int dataTotal = raw - eccLen * nblocks;

    uint8_t div[30];
    uint8_t rem[30];
    rs_divisor(eccLen, div);

    int k = 0;
    for (int i = 0; i < nblocks; i++) {
        int datLen = shortLen - eccLen + (i < nshort ? 0 : 1);
        rs_remainder(data + k, datLen, div, eccLen, rem);
        for (int j = 0, l = i; j < datLen; j++, k++, l += nblocks) {
            if (j == shortLen - eccLen) l -= nshort;
            out[l] = data[k];
        }
        for (int j = 0, l = dataTotal + i; j < eccLen; j++, l += nblocks)
            out[l] = rem[j];
    }
}

/* ---- drawing --------------------------------------------------------- */

typedef struct {
    uint8_t *m;
    int size;
} qr_t;

static void set_func(qr_t *q, int x, int y, int dark) {
    if (x < 0 || y < 0 || x >= q->size || y >= q->size) return;
    q->m[y * q->size + x] = (uint8_t)(M_FUNC | (dark ? M_DARK : 0));
}

static void draw_finder(qr_t *q, int cx, int cy) {
    for (int dy = -4; dy <= 4; dy++) {
        for (int dx = -4; dx <= 4; dx++) {
            int ax = dx < 0 ? -dx : dx;
            int ay = dy < 0 ? -dy : dy;
            int d = ax > ay ? ax : ay;
            set_func(q, cx + dx, cy + dy, d != 2 && d != 4);
        }
    }
}

static void draw_align(qr_t *q, int cx, int cy) {
    for (int dy = -2; dy <= 2; dy++) {
        for (int dx = -2; dx <= 2; dx++) {
            int ax = dx < 0 ? -dx : dx;
            int ay = dy < 0 ? -dy : dy;
            int d = ax > ay ? ax : ay;
            set_func(q, cx + dx, cy + dy, d != 1);
        }
    }
}

static void draw_format(qr_t *q, int ecc, int mask) {
    int data = FORMAT_ECC_BITS[ecc] << 3 | mask;
    int rem = data;
    for (int i = 0; i < 10; i++) rem = (rem << 1) ^ ((rem >> 9) * 0x537);
    int bits = (data << 10 | rem) ^ 0x5412;
    int size = q->size;

    for (int i = 0; i <= 5; i++) set_func(q, 8, i, get_bit(bits, i));
    set_func(q, 8, 7, get_bit(bits, 6));
    set_func(q, 8, 8, get_bit(bits, 7));
    set_func(q, 7, 8, get_bit(bits, 8));
    for (int i = 9; i < 15; i++) set_func(q, 14 - i, 8, get_bit(bits, i));

    for (int i = 0; i < 8; i++) set_func(q, size - 1 - i, 8, get_bit(bits, i));
    for (int i = 8; i < 15; i++) set_func(q, 8, size - 15 + i, get_bit(bits, i));
    set_func(q, 8, size - 8, 1);
}

static void draw_version(qr_t *q, int ver) {
    if (ver < 7) return;
    int rem = ver;
    for (int i = 0; i < 12; i++) rem = (rem << 1) ^ ((rem >> 11) * 0x1F25);
    int bits = ver << 12 | rem;
    for (int i = 0; i < 18; i++) {
        int bit = get_bit(bits, i);
        int a = q->size - 11 + i % 3;
        int b = i / 3;
        set_func(q, a, b, bit);
        set_func(q, b, a, bit);
    }
}

static void draw_function_patterns(qr_t *q, int ver, int ecc) {
    int size = q->size;

    for (int i = 0; i < size; i++) {
        set_func(q, 6, i, i % 2 == 0);
        set_func(q, i, 6, i % 2 == 0);
    }

    draw_finder(q, 3, 3);
    draw_finder(q, size - 4, 3);
    draw_finder(q, 3, size - 4);

    if (ver >= 2) {
        int n = ver / 7 + 2;
        int step = (ver == 32) ? 26 : (ver * 4 + n * 2 + 1) / (n * 2 - 2) * 2;
        int pos[8];
        pos[0] = 6;
        for (int i = n - 1, p = size - 7; i >= 1; i--, p -= step) pos[i] = p;
        for (int i = 0; i < n; i++) {
            for (int j = 0; j < n; j++) {
                if ((i == 0 && j == 0) || (i == 0 && j == n - 1) || (i == n - 1 && j == 0))
                    continue;
                draw_align(q, pos[i], pos[j]);
            }
        }
    }

    draw_format(q, ecc, 0); /* reserve; real mask written later */
    draw_version(q, ver);
}

static void draw_data(qr_t *q, const uint8_t *cw, int ncw) {
    int size = q->size;
    int i = 0;
    int total = ncw * 8;
    for (int right = size - 1; right >= 1; right -= 2) {
        if (right == 6) right = 5;
        for (int vert = 0; vert < size; vert++) {
            for (int j = 0; j < 2; j++) {
                int x = right - j;
                int upward = ((right + 1) & 2) == 0;
                int y = upward ? size - 1 - vert : vert;
                uint8_t *p = &q->m[y * size + x];
                if (!(*p & M_FUNC) && i < total) {
                    *p = (uint8_t)(get_bit(cw[i >> 3], 7 - (i & 7)) ? M_DARK : 0);
                    i++;
                }
            }
        }
    }
}

/* ---- masking --------------------------------------------------------- */

static void apply_mask(qr_t *q, int mask) {
    int size = q->size;
    for (int y = 0; y < size; y++) {
        for (int x = 0; x < size; x++) {
            int inv;
            switch (mask) {
                case 0:  inv = (x + y) % 2 == 0; break;
                case 1:  inv = y % 2 == 0; break;
                case 2:  inv = x % 3 == 0; break;
                case 3:  inv = (x + y) % 3 == 0; break;
                case 4:  inv = (x / 3 + y / 2) % 2 == 0; break;
                case 5:  inv = x * y % 2 + x * y % 3 == 0; break;
                case 6:  inv = (x * y % 2 + x * y % 3) % 2 == 0; break;
                default: inv = ((x + y) % 2 + x * y % 3) % 2 == 0; break;
            }
            uint8_t *p = &q->m[y * size + x];
            if (inv && !(*p & M_FUNC)) *p ^= M_DARK;
        }
    }
}

static int dark_at(const qr_t *q, int x, int y) {
    return q->m[y * q->size + x] & M_DARK;
}

/* Simplified version of the spec's penalty rules (runs, 2x2, finder-like, balance). */
static int penalty(const qr_t *q) {
    int size = q->size;
    int score = 0;
    int dark = 0;

    for (int pass = 0; pass < 2; pass++) {
        for (int a = 0; a < size; a++) {
            int run = 1;
            int hist = 0; /* last 11 modules as bits */
            for (int b = 0; b < size; b++) {
                int c = pass ? dark_at(q, a, b) : dark_at(q, b, a);
                if (pass == 0) dark += c;
                if (b > 0) {
                    int prev = pass ? dark_at(q, a, b - 1) : dark_at(q, b - 1, a);
                    if (c == prev) {
                        run++;
                        if (run == 5) score += 3;
                        else if (run > 5) score++;
                    } else {
                        run = 1;
                    }
                }
                hist = ((hist << 1) | c) & 0x7FF;
                if (b >= 10 && (hist == 0x05D || hist == 0x5D0)) score += 40;
            }
        }
    }

    for (int y = 0; y + 1 < size; y++) {
        for (int x = 0; x + 1 < size; x++) {
            int c = dark_at(q, x, y);
            if (c == dark_at(q, x + 1, y) && c == dark_at(q, x, y + 1) && c == dark_at(q, x + 1, y + 1))
                score += 3;
        }
    }

    int total = size * size;
    int diff = dark * 20 - total * 10;
    if (diff < 0) diff = -diff;
    int k = (diff + total - 1) / total - 1;
    if (k > 0) score += k * 10;

    return score;
}

/* ---- public API ------------------------------------------------------ */

int qrcode_get_module(const uint8_t *modules, int size, int x, int y) {
    if (!modules || x < 0 || y < 0 || x >= size || y >= size) return 0;
    return modules[y * size + x] & M_DARK;
}

int qrcode_encode(const char *text, int ecc, uint8_t *modules) {
    if (!text) return QR_E_INVAL;
    return qrcode_encode_data((const uint8_t *)text, strlen(text), ecc, modules);
}

int qrcode_encode_data(const uint8_t *data, size_t len, int ecc, uint8_t *modules) {
    if (!modules || (!data && len) || ecc < 0 || ecc > 3) return QR_E_INVAL;

    /* pick smallest version that fits: 4 mode bits + count bits + 8*len */
    int ver;
    for (ver = QR_VERSION_MIN; ver <= QR_VERSION_MAX; ver++) {
        int countBits = (ver < 10) ? 8 : 16;
        size_t need = 4 + (size_t)countBits + 8 * len;
        if (need <= (size_t)data_codewords(ver, ecc) * 8) break;
        if (ver == QR_VERSION_MAX) return QR_E_TOOLONG;
    }

    int size = ver * 4 + 17;
    int ndata = data_codewords(ver, ecc);
    int nall = raw_data_modules(ver) / 8;

    uint8_t *buf = (uint8_t *)malloc((size_t)(ndata + nall));
    if (!buf) return QR_E_NOMEM;
    uint8_t *dcw = buf;          /* data codewords */
    uint8_t *all = buf + ndata;  /* data + ecc, interleaved */
    memset(dcw, 0, (size_t)ndata);

    /* bit stream: mode(0100) | count | bytes | terminator | pad */
    int bitlen = 0;
#define PUSH_BITS(val, n) do { for (int _i = (n) - 1; _i >= 0; _i--, bitlen++) \
        dcw[bitlen >> 3] |= (uint8_t)((((val) >> _i) & 1) << (7 - (bitlen & 7))); } while (0)

    PUSH_BITS(0x4, 4);
    PUSH_BITS((unsigned)len, (ver < 10) ? 8 : 16);
    for (size_t i = 0; i < len; i++) PUSH_BITS(data[i], 8);
#undef PUSH_BITS

    /* terminator is implicit (zeros), bytes already zero-filled; add pad bytes */
    int used = (bitlen + 7) / 8;
    uint8_t pad = 0xEC;
    for (int i = used; i < ndata; i++) {
        dcw[i] = pad;
        pad ^= 0xEC ^ 0x11;
    }

    add_ecc_and_interleave(dcw, ver, ecc, all);

    qr_t q;
    q.m = modules;
    q.size = size;
    memset(modules, 0, (size_t)size * (size_t)size);

    draw_function_patterns(&q, ver, ecc);
    draw_data(&q, all, nall);
    free(buf);

    /* choose best mask */
    int best = 0, bestScore = 0x7FFFFFFF;
    for (int m = 0; m < 8; m++) {
        apply_mask(&q, m);
        draw_format(&q, ecc, m);
        int s = penalty(&q);
        if (s < bestScore) { bestScore = s; best = m; }
        apply_mask(&q, m); /* undo */
    }
    apply_mask(&q, best);
    draw_format(&q, ecc, best);

    /* strip function flag */
    for (int i = 0; i < size * size; i++) modules[i] &= M_DARK;

    return size;
}