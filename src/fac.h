/* fac.h - the floating point accumulator, bit for bit.
 *
 * mbf.c knows how a number is stored. This knows how one is computed: the
 * forty-bit accumulator (a 32-bit mantissa and an extension byte), add and
 * multiply that truncate where the machine truncated, a divide that stops
 * after two spare bits, and SIN, COS, TAN, ATN, LOG, EXP, SQR and ^ worked
 * out by the same short polynomials in the same order. It is why
 * ATN(1) * 4 is 3.14159266 here, as it was there, and why RND after a given
 * seed is the sequence a 1979 program expected.
 *
 * Values travel as doubles, which hold all forty bits exactly. The rule the
 * evaluator has to keep is the ROM's: a left operand is rounded to 32 bits
 * when it is set aside (fac_round), a right operand is used as it is.
 *
 * The method and the polynomial coefficients are Microsoft's 6502 BASIC,
 * which Microsoft has published under the MIT licence. The code is new.
 */
#ifndef ASOFT_FAC_H
#define ASOFT_FAC_H

#define FAC_OK       0
#define FAC_OVERFLOW 1
#define FAC_DIVZERO  2
#define FAC_ILLEGAL  3

/* What the last call ran into; FAC_OK if nothing. Reading it clears it. */
int fac_status(void);

double fac_round(double v);
double fac_add(double a, double b);
double fac_sub(double a, double b);
double fac_mul(double a, double b);
double fac_div(double a, double b);
double fac_pow(double a, double b);
/* -1, 0 or 1 for b against a. The accumulator's spare bits take part the way
 * they did, which is not quite the same as rounding first. */
int    fac_cmp(double b, double a);

double fac_sqr(double v);
double fac_log(double v);
double fac_exp(double v);
double fac_sin(double v);
double fac_cos(double v);
double fac_tan(double v);
double fac_atn(double v);
/* RND. seed is the five packed bytes at $C9, which programs POKEd. */
double fac_rnd(double v, unsigned char *seed);

/* Decimal in and out by the ROM's own route: digits accumulate by times ten
 * plus the digit, so a long constant picks up the same rounding. text is a
 * number and nothing else; mbf_literal_len says how much of a line is. */
double fac_parse(const char *text, int len);
void   fac_format(double v, char *buf);

#endif
