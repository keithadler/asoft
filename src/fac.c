#include "fac.h"

#include <stdio.h>
#include <string.h>

typedef unsigned long u32;              /* at least 32 bits; masked where wider */
#define M32(x) ((x) & 0xFFFFFFFFUL)

/* e is the exponent, excess 128, 0 for zero. m is the mantissa with its top
 * bit explicit. x is the extension byte below it. s is non-zero for minus. */
typedef struct {
    int e;
    u32 m;
    int x;
    int s;
} fac;

static int status;
int fac_status(void) { int s = status; status = FAC_OK; return s; }

static void set_zero(fac *f) { f->e = 0; f->m = 0; f->x = 0; f->s = 0; }

/* --- doubles in and out ---------------------------------------------------
 * Every host this runs on has little-endian IEEE doubles, so the bits are
 * moved directly: on an 8086 with no coprocessor that is a few shifts where
 * frexp and ldexp would be a trip through the emulator. */

static void get(double v, fac *f)
{
    unsigned char b[8];
    int e;
    memcpy(b, &v, 8);
    e = (((int)(b[7] & 0x7F) << 4) | (b[6] >> 4)) - 894;
    if (e < 1) { set_zero(f); return; }
    f->s = b[7] >> 7;
    if (e > 255) {
        f->e = 255; f->m = 0xFFFFFFFFUL; f->x = 0;
        status = FAC_OVERFLOW;
        return;
    }
    f->e = e;
    /* Bytes, not longs: the 8086 has no long shifts, only loops. */
    f->m = ((u32)(((unsigned)(0x80 | ((b[6] & 15) << 3) | (b[5] >> 5)) << 8) |
                  (unsigned)(((b[5] << 3) & 0xFF) | (b[4] >> 5))) << 16) |
           (((unsigned)(((b[4] << 3) & 0xFF) | (b[3] >> 5)) << 8) |
            (unsigned)(((b[3] << 3) & 0xFF) | (b[2] >> 5)));
    f->x = ((b[2] << 3) & 0xFF) | (b[1] >> 5);
}

static double put(const fac *f)
{
    unsigned char b[8];
    unsigned hi, lo;
    int e;
    double v;
    if (f->e == 0) return 0.0;
    hi = (unsigned)(f->m >> 16);
    lo = (unsigned)(f->m & 0xFFFF);
    e = f->e + 894;
    b[7] = (unsigned char)((f->s ? 0x80 : 0) | (e >> 4));
    b[6] = (unsigned char)(((e & 15) << 4) | ((hi >> 11) & 15));
    b[5] = (unsigned char)(hi >> 3);
    b[4] = (unsigned char)((hi << 5) | (lo >> 11));
    b[3] = (unsigned char)(lo >> 3);
    b[2] = (unsigned char)((lo << 5) | (unsigned)(f->x >> 3));
    b[1] = (unsigned char)(f->x << 5);
    b[0] = 0;
    memcpy(&v, b, 8);
    return v;
}

/* A whole number under 65536, either sign? Counting, comparing and indexing
 * are nearly all of what a program does, and on numbers like these the
 * accumulator was exact, so the plain machine operation gives its answer. */
static int small(double v)
{
    unsigned short w[4];
    int e;
    memcpy(w, &v, 8);
    if (w[0] | w[1]) return 0;
    e = (w[3] >> 4) & 0x7FF;
    if (e == 0) return w[2] == 0 && (w[3] & 15) == 0;
    e -= 1023;
    if (e < 0 || e > 15) return 0;
    if (e <= 4) return w[2] == 0 && (w[3] & (0x0F >> e)) == 0;
    return (w[2] & (0xFFFFU >> (e - 4))) == 0;
}

static void unpack(const unsigned char *p, fac *f)
{
    if (!p[0]) { set_zero(f); return; }
    f->e = p[0];
    f->s = p[1] >> 7;
    f->m = ((u32)(p[1] | 0x80) << 24) | ((u32)p[2] << 16) | ((u32)p[3] << 8) | p[4];
    f->x = 0;
}

/* --- the primitives ------------------------------------------------------ */

static void overflow(fac *f)
{
    status = FAC_OVERFLOW;
    f->e = 255; f->m = 0xFFFFFFFFUL; f->x = 0;
}

/* A carry out of the top: halve and bump the exponent. */
static void carry_in(fac *f)
{
    f->x = (int)((f->x >> 1) | ((f->m & 1) << 7));
    f->m = 0x80000000UL | (f->m >> 1);
    if (++f->e > 255) overflow(f);
}

static void increment(fac *f)
{
    f->m = M32(f->m + 1);
    if (f->m == 0) carry_in(f);
}

/* Rounding looks at the top bit of the extension and shifts it away. */
static void round_(fac *f)
{
    int up;
    if (f->e == 0) return;
    up = f->x & 0x80;
    f->x = (f->x << 1) & 0xFF;
    if (up) increment(f);
}
static void round0(fac *f) { round_(f); f->x = 0; }

static void normalize(fac *f)
{
    int n = 0;
    if (f->m == 0) { set_zero(f); return; }    /* whatever is in x is lost */
    while (!(f->m & 0xFF000000UL)) {
        f->m = M32(f->m << 8) | (u32)f->x;
        f->x = 0;
        n += 8;
    }
    while (!(f->m & 0x80000000UL)) {
        f->m = M32(f->m << 1) | (u32)(f->x >> 7);
        f->x = (f->x << 1) & 0xFF;
        n++;
    }
    if (n >= f->e) { set_zero(f); return; }
    f->e -= n;
}

static void shift_right(u32 *m, int *x, int n)
{
    if (n >= 40) { *m = 0; *x = 0; return; }
    while (n >= 8) {
        *x = (int)(*m & 0xFF);
        *m >>= 8;
        n -= 8;
    }
    if (n) {
        *x = (int)((((*m & 0xFF) << 8 | (u32)*x) >> n) & 0xFF);
        *m >>= n;
    }
}

/* f = a + f. a has no extension: it has always just been rounded. */
static void add(const fac *a, fac *f)
{
    fac big, small;
    int d;

    if (f->e == 0) { *f = *a; f->x = 0; return; }
    if (a->e == 0) return;
    d = a->e - f->e;
    if (d > 0) { big = *a; big.x = 0; small = *f; }
    else       { big = *f; small = *a; small.x = 0; d = -d; }
    shift_right(&small.m, &small.x, d);

    *f = big;
    if (!big.s == !small.s) {
        int x = big.x + small.x;
        u32 m = M32(big.m + small.m);
        int c = m < big.m;
        f->x = x & 0xFF;
        if (x > 0xFF) { m = M32(m + 1); if (m == 0) c = 1; }
        f->m = m;
        if (c) carry_in(f);
    } else {
        int x = big.x - small.x;
        int b = x < 0;
        int neg = big.m < small.m || (b && big.m == small.m);
        f->x = x & 0xFF;
        f->m = M32(big.m - small.m - (b ? 1 : 0));
        if (neg) {
            f->s = !f->s;
            f->m = M32(~f->m);
            f->x = (-f->x) & 0xFF;
            if (f->x == 0) f->m = M32(f->m + 1);
        }
        normalize(f);
    }
}

/* Exponents for a product. Returns 0 when the answer is already settled. */
static int add_exponents(int ea, fac *f)
{
    int sum = ea + f->e;
    if (sum >= 0x180) { overflow(f); return 0; }
    if (sum <= 0x80) { set_zero(f); return 0; }
    f->e = sum - 0x80;
    return 1;
}

/* f = a * f, f being the multiplier, a byte at a time from the bottom. A
 * zero byte is a plain byte shift, except that a second zero byte in a row
 * shifts one place too far: the carry the shifter relied on has gone. That
 * is a real bug in the real ROM, and results differ in the last place
 * because of it. */
static void mul(const fac *a, fac *f)
{
    u32 r = 0;
    int x, i, carry = 0;
    int by[5];

    if (f->e == 0) return;
    if (a->e == 0) { set_zero(f); return; }
    if (!add_exponents(a->e, f)) return;
    f->s = (!a->s != !f->s);
    by[0] = f->x;
    by[1] = (int)(f->m & 0xFF);
    by[2] = (int)((f->m >> 8) & 0xFF);
    by[3] = (int)((f->m >> 16) & 0xFF);
    by[4] = (int)((f->m >> 24) & 0xFF);
    x = f->x;
    for (i = 0; i < 5; i++) {
        int b = by[i], k;
        if (!b) {
            shift_right(&r, &x, carry ? 8 : 9);
            carry = 0;
            continue;
        }
        for (k = 0; k < 8; k++, b >>= 1) {
            u32 top = 0;
            if (b & 1) {
                u32 s = M32(r + a->m);
                if (s < r) top = 0x80000000UL;
                r = s;
            }
            x = (int)((x >> 1) | ((r & 1) << 7));
            r = (r >> 1) | top;
        }
        carry = 1;
    }
    f->m = r;
    f->x = x;
    normalize(f);
}

/* f = a / f: thirty-four bits of quotient, two of them in the extension. */
static void divide(const fac *a, fac *f)
{
    u32 num, q = 0;
    int i, x = 0, over = 0;

    if (f->e == 0) { status = FAC_DIVZERO; return; }
    round_(f);
    if (a->e == 0) { set_zero(f); return; }
    f->e = 256 - f->e;
    if (f->e == 256) f->e = 0;
    if (!add_exponents(a->e, f)) return;
    if (++f->e > 255) { overflow(f); return; }
    f->s = (!a->s != !f->s);
    num = a->m;
    for (i = 0; i < 34; i++) {
        int bit = over || num >= f->m;
        if (bit) num = M32(num - f->m);
        over = (num & 0x80000000UL) != 0;
        num = M32(num << 1);
        if (i < 32) q = M32(q << 1) | (u32)bit;
        else x = (x << 1) | bit;
    }
    f->m = q;
    f->x = x << 6;
    normalize(f);
}

/* times ten: x*4 + x, doubled. */
static void mul10(fac *f)
{
    fac a;
    round0(f);
    if (f->e == 0) return;
    a = *f;
    a.e += 2;
    if (a.e > 255) { overflow(f); return; }
    add(&a, f);
    if (++f->e > 255) overflow(f);
}

static void konst(int e, u32 m, int s, fac *f) { f->e = e; f->m = m; f->x = 0; f->s = s; }

static void div10(fac *f)
{
    fac a;
    round0(f);
    a = *f;
    a.s = 0;
    konst(0x84, 0xA0000000UL, 0, f);
    divide(&a, f);
}

static void from_int(int n, fac *f)
{
    f->s = n < 0;
    f->e = 0x88;
    f->x = 0;
    f->m = (u32)(n < 0 ? -n : n) << 24;
    normalize(f);
}

/* INT: floor, through the forty bits. low gets the integer's low byte. */
static void int_(fac *f, int *low)
{
    u32 m;
    int x;
    if (f->e >= 0xA0) return;
    if (f->e == 0) { if (low) *low = 0; f->x = 0; return; }
    m = f->m;
    x = f->x;
    if (f->s) {
        m = M32(~m); x = (~x & 0xFF) + 1;
        if (x > 0xFF) { x = 0; m = M32(m + 1); }
    }
    {
        int n = 0xA0 - f->e;
        if (f->s) {
            if (n >= 32) m = 0xFFFFFFFFUL;
            else m = (m >> n) | M32(0xFFFFFFFFUL << (32 - n));
        } else {
            m = n >= 32 ? 0 : m >> n;
        }
    }
    if (low) *low = (int)(m & 0xFF);
    if (f->s) m = M32(~m + 1);
    f->e = 0xA0;
    f->m = m;
    f->x = 0;
    normalize(f);
}

/* f against a stored number. Only the last byte allows for rounding. */
static int cmp_(const fac *f, const fac *a)
{
    int r;
    long lf, la;
    int fs = f->e == 0 ? 0 : (f->s ? -1 : 1);
    if (a->e == 0) return fs;
    if (!f->s != !a->s) return fs ? fs : (a->s ? 1 : -1);
    if (f->e != a->e) r = f->e > a->e ? 1 : -1;
    else if ((f->m >> 8) != (a->m >> 8)) r = (f->m >> 8) > (a->m >> 8) ? 1 : -1;
    else {
        lf = (long)(f->m & 0xFF) + (f->x > 0x7F ? 1 : 0);
        la = (long)(a->m & 0xFF);
        if (((la - lf) & 0xFF) == 0) return 0;
        r = lf > la ? 1 : -1;
    }
    return f->s ? -r : r;
}

/* --- polynomials ---------------------------------------------------------- */

static void mem_mul(const unsigned char *k, fac *f) { fac a; unpack(k, &a); mul(&a, f); }
static void mem_add(const unsigned char *k, fac *f) { fac a; unpack(k, &a); add(&a, f); }
static void mem_sub(const unsigned char *k, fac *f)          /* k - f */
{
    fac a;
    unpack(k, &a);
    f->s = !f->s;
    add(&a, f);
}
static void mem_div(const unsigned char *k, fac *f) { fac a; unpack(k, &a); divide(&a, f); }

/* n+1 coefficients, highest power first. */
static void poly(const unsigned char (*k)[5], int n, fac *f)
{
    fac x;
    int i;
    round0(f);
    x = *f;
    for (i = 0; i < n; i++) {
        if (i == 0) mem_mul(k[0], f);
        else mul(&x, f);
        mem_add(k[i + 1], f);
    }
}

static fac temp1;                        /* the ROM's, which TAN looks into */
static void poly_odd(const unsigned char (*k)[5], int n, fac *f)
{
    round0(f);
    temp1 = *f;
    mul(&temp1, f);
    poly(k, n, f);
    mul(&temp1, f);
}

static void negate(fac *f) { if (f->e) f->s = !f->s; }

static const unsigned char K_ONE[5]     = { 0x81, 0x00, 0x00, 0x00, 0x00 };
static const unsigned char K_HALF[5]    = { 0x80, 0x00, 0x00, 0x00, 0x00 };
static const unsigned char K_MHALF[5]   = { 0x80, 0x80, 0x00, 0x00, 0x00 };
static const unsigned char K_QUARTER[5] = { 0x7F, 0x00, 0x00, 0x00, 0x00 };
static const unsigned char K_SQRHALF[5] = { 0x80, 0x35, 0x04, 0xF3, 0x34 };
static const unsigned char K_SQRTWO[5]  = { 0x81, 0x35, 0x04, 0xF3, 0x34 };
static const unsigned char K_LN2[5]     = { 0x80, 0x31, 0x72, 0x17, 0xF8 };
static const unsigned char K_LOG2E[5]   = { 0x81, 0x38, 0xAA, 0x3B, 0x29 };
static const unsigned char K_HALFPI[5]  = { 0x81, 0x49, 0x0F, 0xDA, 0xA2 };
static const unsigned char K_TWOPI[5]   = { 0x83, 0x49, 0x0F, 0xDA, 0xA2 };

static const unsigned char P_LOG[4][5] = {
    { 0x7F, 0x5E, 0x56, 0xCB, 0x79 }, { 0x80, 0x13, 0x9B, 0x0B, 0x64 },
    { 0x80, 0x76, 0x38, 0x93, 0x16 }, { 0x82, 0x38, 0xAA, 0x3B, 0x20 }
};
static const unsigned char P_EXP[8][5] = {
    { 0x71, 0x34, 0x58, 0x3E, 0x56 }, { 0x74, 0x16, 0x7E, 0xB3, 0x1B },
    { 0x77, 0x2F, 0xEE, 0xE3, 0x85 }, { 0x7A, 0x1D, 0x84, 0x1C, 0x2A },
    { 0x7C, 0x63, 0x59, 0x58, 0x0A }, { 0x7E, 0x75, 0xFD, 0xE7, 0xC6 },
    { 0x80, 0x31, 0x72, 0x18, 0x10 }, { 0x81, 0x00, 0x00, 0x00, 0x00 }
};
static const unsigned char P_SIN[6][5] = {
    { 0x84, 0xE6, 0x1A, 0x2D, 0x1B }, { 0x86, 0x28, 0x07, 0xFB, 0xF8 },
    { 0x87, 0x99, 0x68, 0x89, 0x01 }, { 0x87, 0x23, 0x35, 0xDF, 0xE1 },
    { 0x86, 0xA5, 0x5D, 0xE7, 0x28 }, { 0x83, 0x49, 0x0F, 0xDA, 0xA2 }
};
static const unsigned char P_ATN[12][5] = {
    { 0x76, 0xB3, 0x83, 0xBD, 0xD3 }, { 0x79, 0x1E, 0xF4, 0xA6, 0xF5 },
    { 0x7B, 0x83, 0xFC, 0xB0, 0x10 }, { 0x7C, 0x0C, 0x1F, 0x67, 0xCA },
    { 0x7C, 0xDE, 0x53, 0xCB, 0xC1 }, { 0x7D, 0x14, 0x64, 0x70, 0x4C },
    { 0x7D, 0xB7, 0xEA, 0x51, 0x7A }, { 0x7D, 0x63, 0x30, 0x88, 0x7E },
    { 0x7E, 0x92, 0x44, 0x99, 0x3A }, { 0x7E, 0x4C, 0xCC, 0x91, 0xC7 },
    { 0x7F, 0xAA, 0xAA, 0xAA, 0x13 }, { 0x81, 0x00, 0x00, 0x00, 0x00 }
};

static void log_(fac *f)
{
    int n;
    fac a;
    if (f->e == 0 || f->s) { status = FAC_ILLEGAL; return; }
    n = f->e - 0x80;
    f->e = 0x80;
    mem_add(K_SQRHALF, f);
    mem_div(K_SQRTWO, f);
    mem_sub(K_ONE, f);
    poly_odd(P_LOG, 3, f);
    mem_add(K_MHALF, f);
    round0(f);
    a = *f;
    from_int(n, f);
    add(&a, f);
    mem_mul(K_LN2, f);
}

static void exp_(fac *f)
{
    fac x;
    int ext, low = 0;

    mem_mul(K_LOG2E, f);
    ext = f->x + 0x50;                   /* leans towards rounding up */
    if (ext > 0xFF) increment(f);
    ext &= 0xFF;
    f->x = 0;
    x = *f;
    if (f->e >= 0x88) {
        if (f->s) set_zero(f); else overflow(f);
        return;
    }
    int_(f, &low);
    low = (low + 0x81) & 0xFF;
    if (low == 0) {
        if (f->s) set_zero(f); else overflow(f);
        return;
    }
    low = (low - 1) & 0xFF;
    {
        fac whole = *f;
        *f = x;
        f->x = ext;
        f->s = !f->s;
        add(&whole, f);
        negate(f);
    }
    poly(P_EXP, 7, f);
    if (low == 0) { set_zero(f); return; }
    add_exponents(low, f);
}

/* The second half of SIN, which TAN enters by the side door for its COS. */
static void sin_tail(fac *f, int neg, int flip)
{
    if (flip) negate(f);
    mem_add(K_QUARTER, f);
    if (neg) negate(f);
    poly_odd(P_SIN, 5, f);
}

static int quad;
static void sin_(fac *f)
{
    fac a;
    int neg;
    round0(f);
    a = *f;
    unpack(K_TWOPI, f);
    divide(&a, f);
    round0(f);
    a = *f;
    int_(f, 0);
    f->s = !f->s;
    add(&a, f);                          /* the fraction of a turn */
    mem_sub(K_QUARTER, f);
    neg = f->s;
    if (!neg) {
        sin_tail(f, 0, 1);
        return;
    }
    mem_add(K_HALF, f);
    if (f->s) { sin_tail(f, 1, 0); return; }
    quad = !quad;
    sin_tail(f, 1, 1);
}

static void atn_(fac *f)
{
    int neg = f->s, e = f->e;
    if (neg) negate(f);
    if (e >= 0x81) mem_div(K_ONE, f);
    poly_odd(P_ATN, 11, f);
    if (e >= 0x81) mem_sub(K_HALFPI, f);
    if (neg) negate(f);
}

/* --- what the evaluator calls -------------------------------------------- */

double fac_round(double v)
{
    fac f;
    if (small(v)) return v == 0 ? 0.0 : v;
    get(v, &f);
    round0(&f);
    return put(&f);
}

double fac_add(double a, double b)
{
    fac x, f;
    if (small(a) && small(b)) {
        double r = a + b;
        return r == 0 ? 0.0 : r;         /* there was no minus zero */
    }
    get(a, &x); round0(&x); get(b, &f);
    add(&x, &f);
    return put(&f);
}
double fac_sub(double a, double b)
{
    fac x, f;
    if (small(a) && small(b)) {
        double r = a - b;
        return r == 0 ? 0.0 : r;         /* there was no minus zero */
    }
    get(a, &x); round0(&x); get(b, &f);
    f.s = !f.s;
    add(&x, &f);
    return put(&f);
}
double fac_mul(double a, double b)
{
    fac x, f;
    if (small(a) && small(b)) {
        double r = a * b;
        return r == 0 ? 0.0 : r;         /* there was no minus zero */
    }
    get(a, &x); round0(&x); get(b, &f);
    mul(&x, &f);
    return put(&f);
}
double fac_div(double a, double b)
{
    fac x, f;
    get(a, &x); round0(&x); get(b, &f);
    divide(&x, &f);
    return put(&f);
}
int fac_cmp(double b, double a)
{
    fac x, f;
    if (small(a) && small(b))
        return b < a ? -1 : b > a;
    get(a, &x); round0(&x); get(b, &f);
    return cmp_(&f, &x);
}

static double power(fac *a, fac *f)
{
    fac y;
    int odd = 0;
    if (f->e == 0) { exp_(f); return put(f); }
    if (a->e == 0) return 0.0;
    round0(f);
    y = *f;
    if (a->s) {
        int low = 0;
        int_(f, &low);
        if (cmp_(f, &y) != 0) { status = FAC_ILLEGAL; return 0.0; }
        odd = low & 1;
        a->s = 0;
    }
    *f = *a;
    log_(f);
    mul(&y, f);
    exp_(f);
    if (odd) negate(f);
    return put(f);
}
double fac_pow(double a, double b)
{
    fac x, f;
    get(a, &x); round0(&x); get(b, &f);
    return power(&x, &f);
}
double fac_sqr(double v)
{
    fac x, f;
    get(v, &x); round0(&x);
    unpack(K_HALF, &f);
    return power(&x, &f);
}

double fac_log(double v) { fac f; get(v, &f); log_(&f); return put(&f); }
double fac_exp(double v) { fac f; get(v, &f); exp_(&f); return put(&f); }
double fac_sin(double v) { fac f; get(v, &f); sin_(&f); return put(&f); }
double fac_atn(double v) { fac f; get(v, &f); atn_(&f); return put(&f); }
double fac_cos(double v)
{
    fac f;
    get(v, &f);
    mem_add(K_HALFPI, &f);
    sin_(&f);
    return put(&f);
}
double fac_tan(double v)
{
    fac f, s;
    get(v, &f);
    quad = 0;
    sin_(&f);
    round0(&f);
    s = f;
    f = temp1;
    f.s = 0;
    sin_tail(&f, quad, 1);
    divide(&s, &f);
    return put(&f);
}

double fac_rnd(double v, unsigned char *seed)
{
    static const unsigned char ka[5] = { 0x98, 0x35, 0x44, 0x7A, 0x68 };
    static const unsigned char kb[5] = { 0x68, 0x28, 0xB1, 0x46, 0x20 };
    fac f;
    u32 t;

    get(v, &f);
    if (f.e == 0 || !f.s) {
        int again = (f.e == 0);
        unpack(seed, &f);
        if (again) return put(&f);
        mem_mul(ka, &f);
        mem_add(kb, &f);
    }
    /* The top and bottom bytes of the mantissa change places and the old
     * exponent goes in underneath. That is the whole of the shuffling. */
    t = f.m;
    f.m = M32((t & 0x00FFFF00UL) | (t << 24) | (t >> 24));
    f.s = 0;
    f.x = f.e;
    f.e = 0x80;
    normalize(&f);
    round0(&f);
    seed[0] = (unsigned char)f.e;
    seed[1] = (unsigned char)((f.m >> 24) & 0x7F);
    seed[2] = (unsigned char)(f.m >> 16);
    seed[3] = (unsigned char)(f.m >> 8);
    seed[4] = (unsigned char)f.m;
    return put(&f);
}

/* --- decimal --------------------------------------------------------------- */

double fac_parse(const char *t, int len)
{
    fac f, a;
    int i, places = 0, dot = 0, ex = 0, exneg = 0, neg = 0, digits = 0;

    /* Up to nine plain digits come out exact however they are added up. */
    if (len <= 9) {
        long n = 0;
        for (i = 0; i < len && t[i] >= '0' && t[i] <= '9'; i++)
            n = n * 10 + (t[i] - '0');
        if (i == len)
            return (double)n;
    }

    set_zero(&f);
    for (i = 0; i < len; i++) {
        char c = t[i];
        if (c == ' ') continue;
        if (c >= '0' && c <= '9') {
            if (dot) places++;
            mul10(&f);
            round0(&f);
            a = f;
            from_int(c - '0', &f);
            add(&a, &f);
            digits = 1;
        } else if (c == '.') {
            if (dot) break;
            dot = 1;
        } else if (!digits && !dot && (c == '-' || c == '+')) {
            neg = (c == '-');
            digits = 1;
        } else {
            break;
        }
    }
    if (i < len && (t[i] == 'E' || t[i] == 'e')) {
        i++;
        while (i < len && t[i] == ' ') i++;
        if (i < len && (t[i] == '-' || t[i] == '+')) exneg = (t[i++] == '-');
        for (; i < len; i++) {
            if (t[i] == ' ') continue;
            if (t[i] < '0' || t[i] > '9') break;
            if (ex >= 10) {
                if (!exneg) { status = FAC_OVERFLOW; return 0.0; }
                ex = 100;
                continue;
            }
            ex = ex * 10 + (t[i] - '0');
        }
        if (exneg) ex = -ex;
    }
    ex -= places;
    while (ex < 0) { div10(&f); ex++; }
    while (ex > 0) { mul10(&f); ex--; }
    if (neg) negate(&f);
    return put(&f);
}

void fac_format(double v, char *buf)
{
    static const unsigned char k99[5] = { 0x9B, 0x3E, 0xBC, 0x1F, 0xFD };  /* 99999999.9 */
    static const unsigned char k999[5] = { 0x9E, 0x6E, 0x6B, 0x27, 0xFD }; /* 999999999 */
    static const unsigned char kbil[5] = { 0x9E, 0x6E, 0x6B, 0x28, 0x00 }; /* 1E9 */
    fac f, lo, hi;
    char d[16], *p = buf;
    int ten = 0, before, ex, i, c;
    u32 n;

    if (small(v)) { sprintf(buf, "%ld", (long)v); return; }
    get(v, &f);
    if (f.e == 0) { strcpy(buf, "0"); return; }
    if (f.s) { *p++ = '-'; f.s = 0; }
    unpack(k99, &lo);
    unpack(k999, &hi);
    if (f.e <= 0x80) { mem_mul(kbil, &f); ten = -9; }
    for (;;) {
        c = cmp_(&f, &hi);
        if (c <= 0) break;
        div10(&f);
        ten++;
    }
    if (c != 0) {
        while (cmp_(&f, &lo) <= 0) { mul10(&f); ten--; }
        mem_add(K_HALF, &f);
    }
    n = f.e >= 0xA0 ? f.m : f.m >> (0xA0 - f.e);
    sprintf(d, "%09lu", (unsigned long)n);

    if (ten + 10 >= 0 && ten + 10 <= 10) { before = ten + 9; ex = 0; }
    else { before = 1; ex = ten + 8; }

    if (before <= 0) {
        *p++ = '.';
        if (before < 0) *p++ = '0';
    }
    for (i = 0; i < 9; i++) {
        *p++ = d[i];
        if (i + 1 == before) *p++ = '.';
    }
    while (p[-1] == '0') p--;
    if (p[-1] == '.') p--;
    if (ex) {
        *p++ = 'E';
        *p++ = ex < 0 ? '-' : '+';
        if (ex < 0) ex = -ex;
        *p++ = (char)('0' + ex / 10);
        *p++ = (char)('0' + ex % 10);
    }
    *p = '\0';
}
