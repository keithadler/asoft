#include "mbf.h"
#include "fac.h"

#include <math.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

void mbf_set_zero(mbf_t *m)
{
    memset(m->b, 0, MBF_SIZE);
}

int mbf_is_zero(const mbf_t *m)
{
    return m->b[0] == 0;
}

int mbf_pack(double v, mbf_t *out)
{
    int exp, negative;
    double frac;
    unsigned long mant;

    if (v == 0.0) {
        mbf_set_zero(out);
        return 1;
    }

    negative = (v < 0.0);
    if (negative)
        v = -v;

    /* frexp gives v = frac * 2^exp with frac in [0.5, 1), which is exactly
     * the normalisation MBF wants once frac is scaled by 2^32. */
    frac = frexp(v, &exp);

    /* 4294967296.0 is 2^32; written out so no integer constant has to be
     * wider than the 16-bit int of the DOS build. */
    mant = (unsigned long)(frac * 4294967296.0 + 0.5);

    /* Rounding up can carry out of the top of the mantissa. */
    if (mant < 2147483648UL) {          /* 2^31 - only if frac rounded down */
        mant <<= 1;
        exp--;
    } else if (frac * 4294967296.0 + 0.5 >= 4294967296.0) {
        mant = 2147483648UL;
        exp++;
    }

    exp += 128;
    if (exp > 255) {
        /* Saturate so the caller still has a usable value to print if it
         * chooses to ignore the overflow. */
        out->b[0] = 255;
        out->b[1] = (unsigned char)(negative ? 0xFF : 0x7F);
        out->b[2] = out->b[3] = out->b[4] = 0xFF;
        return 0;
    }
    if (exp < 1) {
        /* Underflow is silent in Applesoft: the value simply becomes zero. */
        mbf_set_zero(out);
        return 1;
    }

    out->b[0] = (unsigned char)exp;
    out->b[1] = (unsigned char)((mant >> 24) & 0xFF);
    out->b[2] = (unsigned char)((mant >> 16) & 0xFF);
    out->b[3] = (unsigned char)((mant >> 8) & 0xFF);
    out->b[4] = (unsigned char)(mant & 0xFF);

    /* The implied top bit is always 1, so bit 7 of m1 is free for the sign. */
    if (negative)
        out->b[1] |= 0x80;
    else
        out->b[1] &= 0x7F;

    return 1;
}

double mbf_unpack(const mbf_t *m)
{
    unsigned long mant;
    double v;
    int exp;

    if (m->b[0] == 0)
        return 0.0;

    exp = (int)m->b[0] - 128;
    mant = ((unsigned long)(m->b[1] | 0x80) << 24) |
           ((unsigned long)m->b[2] << 16) |
           ((unsigned long)m->b[3] << 8) |
           (unsigned long)m->b[4];

    v = ldexp((double)mant / 4294967296.0, exp);
    return (m->b[1] & 0x80) ? -v : v;
}

double mbf_round(double v)
{
    mbf_t m;
    mbf_pack(v, &m);
    return mbf_unpack(&m);
}

void mbf_format(double v, char *buf) { fac_format(v, buf); }

int mbf_literal_len(const char *s)
{
    const char *start = s;
    int seen = 0;

    while (*s >= '0' && *s <= '9') { s++; seen = 1; }
    if (*s == '.') {
        s++;
        while (*s >= '0' && *s <= '9') { s++; seen = 1; }
    }
    if (!seen)
        return 0;

    if (*s == 'E' || *s == 'e') {
        const char *e = s + 1;
        if (*e == '+' || *e == '-')
            e++;
        /* Only commit to the exponent if a digit actually follows, so "1E"
         * on its own stays 1 rather than swallowing the E. */
        if (*e >= '0' && *e <= '9') {
            while (*e >= '0' && *e <= '9')
                e++;
            s = e;
        }
    }
    return (int)(s - start);
}

int mbf_parse(const char *s, double *out)
{
    const char *start = s;
    int n = mbf_literal_len(s);

    if (!n)
        return 0;
    s += n;

    *out = fac_parse(start, n);
    return (int)(s - start);
}
