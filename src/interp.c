#include "interp.h"
#include "a2mem.h"
#include "bugs.h"
#include "errs.h"
#include "fac.h"
#include "gfx.h"
#include "host.h"
#include "mbf.h"
#include "pace.h"
#include "printer.h"
#include "sound.h"
#include "dos33.h"
#include "screen.h"
#include "shape.h"
#include "token.h"

#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <math.h>

/* ------------------------------------------------------------------ state */

typedef struct {
    int   is_str;
    double num;
    a2str str;
    int   tmp;                    /* a string no variable owns yet */
} value;

typedef struct {
    int    kind;
    int    bytes;
    /* FOR */
    a2addr var;
    double limit, step;
    /* resume point, for FOR and GOSUB alike */
    a2addr line;
    int    offset;
} frame;

static frame cstack[CSTACK_BYTES / 4];
static int   ncstack;
static int   cstack_bytes;
static int   leaked;              /* ONERR frames the leak has stranded */

static a2addr cur_line;           /* 0 while in immediate mode */
static const unsigned char *ip;
static unsigned char imm[512];    /* tokenised immediate-mode line */

static double kbd_peek(a2addr addr);   /* the keyboard soft switches */

static int   running;
static int   quitting;
static int   tracing;             /* TRACE */
static const unsigned char *stmt_ip;   /* where this statement began */
static long  stopped_line;        /* where STOP left off, for CONT */
static int   stopped_offset;

static a2addr data_line;
static int    data_offset;

static long  onerr_line;
static int   last_error = ERR_NONE;
static long  last_error_line;
static int   last_error_offset;   /* the statement, for RESUME */

static jmp_buf err_jmp;

/* A LOAD or RUN asked for through the DOS command channel, done between
 * statements; see do_pending. */
static int pending_run;
static void do_pending(void);

/* User-defined functions. The body is copied rather than referenced so that
 * DEF FN typed at the prompt does not leave a pointer into a dead buffer. */
#define MAXFN 16
static struct {
    char name[3];
    char param[3];
    unsigned char body[128];
    int  used;
} fns[MAXFN];

static void raise_err(int code)
{
    longjmp(err_jmp, code + 1);       /* +1 so code 0 is distinguishable */
}

/* --------------------------------------------------------- token cursor */

static int eat(unsigned char t)
{
    if (*ip == t) { ip++; return 1; }
    return 0;
}

static void expect(unsigned char t)
{
    if (!eat(t))
        raise_err(ERR_SYNTAX);
}

static void skip_to_eos(void)
{
    /* End of statement: a colon or the end of the line. */
    while (*ip && *ip != ':')
        ip++;
}

static void skip_to_eol(void)
{
    /* REM takes the whole line, colons included. Stopping at the colon would
     * make the rest of a comment run as code, which is a syntax error in any
     * remark that explains itself with a list. */
    while (*ip)
        ip++;
}

/* ------------------------------------------------------------- strings */

static a2str str_make(const char *bytes, int len)
{
    a2str s;
    a2addr a;
    if (len > 255)
        raise_err(ERR_STRINGTOOLONG);
    s.len = (unsigned char)len;
    if (len == 0) { s.addr = a2_word(ZP_FRETOP); return s; }
    a = a2_str_alloc(len);
    if (!a)
        raise_err(ERR_OUTOFMEM);
    memcpy(&a2mem[a], bytes, (size_t)len);
    s.addr = a;
    return s;
}

/* A collection moves every string it knows about, and it knows about
 * variables. A string an expression is still holding is not in one, so it
 * is pinned while anything else is evaluated. */
static void pin(value *v)   { if (v->is_str && a2_npins < A2_MAXPINS) a2_pins[a2_npins++] = &v->str; }
static void unpin(value *v) { if (v->is_str && a2_npins > 0) a2_npins--; }

/* Copy a string out of the memory image into a C buffer. */
static void str_read(const a2str *s, char *buf)
{
    memcpy(buf, &a2mem[s->addr], (size_t)s->len);
    buf[s->len] = '\0';
}

static int str_cmp(const a2str *a, const a2str *b)
{
    int n = a->len < b->len ? a->len : b->len;
    int c = n ? memcmp(&a2mem[a->addr], &a2mem[b->addr], (size_t)n) : 0;
    if (c)
        return c;
    return (int)a->len - (int)b->len;
}

/* --------------------------------------------------------- number store */

/* Arithmetic goes through the ROM's accumulator (fac.c) unless the rounding
 * misfeature has been switched off, when it is the host's. A value too large
 * for the machine is OVERFLOW either way. */
#define ROM_MATH (bug_enabled[BUG_MBF_ROUNDING])

static double checked(double v)
{
    switch (fac_status()) {
    case FAC_OVERFLOW: raise_err(ERR_OVERFLOW); break;
    case FAC_DIVZERO:  raise_err(ERR_DIVBYZERO); break;
    case FAC_ILLEGAL:  raise_err(ERR_ILLEGALQTY); break;
    default: break;
    }
    return v;
}

/* The same check for a result the host worked out. */
static double host_num(double v)
{
    mbf_t m;
    if (!mbf_pack(v, &m))
        raise_err(ERR_OVERFLOW);
    return v;
}

static void store_num(a2addr slot, double v)
{
    mbf_t m;
    if (ROM_MATH)
        v = checked(fac_round(v));
    if (!mbf_pack(v, &m))
        raise_err(ERR_OVERFLOW);
    memcpy(&a2mem[slot], m.b, MBF_SIZE);
}

static double load_num(a2addr slot)
{
    mbf_t m;
    memcpy(m.b, &a2mem[slot], MBF_SIZE);
    return mbf_unpack(&m);
}

/* ------------------------------------------------------------ variables */

/* Read a variable name at ip. Applesoft keeps two significant characters and
 * ignores the rest, so LENGTH and LENIENT are the same variable. */
static int read_name(char *name, int *type)
{
    int n = 0;
    if (!isalpha((unsigned char)*ip))
        return 0;
    while (isalnum((unsigned char)*ip)) {
        if (n < 2)
            name[n++] = (char)toupper((unsigned char)*ip);
        ip++;
    }
    name[n] = '\0';
    if (n == 1)
        name[1] = '\0';
    *type = VT_REAL;
    if (*ip == '$') { *type = VT_STR; ip++; }
    else if (*ip == '%') { *type = VT_INT; ip++; }
    return 1;
}

static void eval(value *out);

/* Non-zero while ip is walking a stored program line, as opposed to the
 * immediate-mode buffer or a copied DEF FN body. Both of those live outside
 * the memory image, so string literals in them have to be copied. */
static int fn_depth;

static int in_image(void)
{
    return cur_line != 0 && fn_depth == 0;
}

/* Locate the slot a variable reference at ip designates, creating it if
 * asked. Handles both scalars and array elements. */
static a2addr lvalue(int *type)
{
    char name[3];
    if (!read_name(name, type))
        raise_err(ERR_SYNTAX);

    if (*ip == '(') {
        int idx[A2_MAXDIMS], nd = 0, err;
        a2addr slot;
        ip++;
        do {
            value v;
            eval(&v);
            if (v.is_str)
                raise_err(ERR_TYPEMISMATCH);
            if (nd >= A2_MAXDIMS)
                raise_err(ERR_BADSUBSCRIPT);
            if (v.num < 0 || v.num > 32767)
                raise_err(ERR_ILLEGALQTY);
            idx[nd++] = (int)v.num;
        } while (eat(','));
        expect(')');
        slot = a2_array(name, *type, idx, nd, 1, &err);
        if (!slot)
            raise_err(err ? err : ERR_BADSUBSCRIPT);
        return slot;
    }

    {
        a2addr slot = a2_var(name, *type, 1);
        if (!slot)
            raise_err(ERR_OUTOFMEM);
        return slot;
    }
}

/* An integer variable is two bytes, high byte first, two's complement:
 * what a PEEK of the variable space finds, and what makes DIM A%(1000)
 * cost a fifth of DIM A(1000). */
static void load_value(a2addr slot, int type, value *out)
{
    out->is_str = (type == VT_STR);
    out->tmp = 0;
    if (out->is_str)
        a2_str_get(slot, &out->str);
    else
        out->num = (type == VT_INT)
                 ? (double)(int)(short)((a2mem[slot] << 8) | a2mem[slot + 1])
                 : load_num(slot);
}

static void store_value(a2addr slot, int type, const value *v)
{
    if ((type == VT_STR) != v->is_str)
        raise_err(ERR_TYPEMISMATCH);
    if (type == VT_STR) {
        a2str c = v->str;
        /* A string that belongs to another variable is copied, so no two
         * ever share one; a fresh one is simply taken, and a literal stays
         * where it is in the program. */
        if (!v->tmp && c.len && c.addr >= a2_word(ZP_FRETOP)) {
            char b[256];
            str_read(&c, b);
            c = str_make(b, c.len);
        }
        a2_str_put(slot, &c);
    } else if (type == VT_INT) {
        long n = (long)floor(v->num);
        if (n < -32767 || n > 32767)
            raise_err(ERR_ILLEGALQTY);
        a2mem[slot] = (unsigned char)((n >> 8) & 0xFF);
        a2mem[slot + 1] = (unsigned char)(n & 0xFF);
    } else {
        store_num(slot, v->num);
    }
}

/* ----------------------------------------------------------- functions */

static void call_builtin(unsigned char t, value *out);
static void call_user_fn(value *out);

static double need_num(void)
{
    value v;
    eval(&v);
    if (v.is_str)
        raise_err(ERR_TYPEMISMATCH);
    return v.num;
}

static double paren_num(void)
{
    double v;
    expect('(');
    v = need_num();
    expect(')');
    return v;
}

static void primary(value *out)
{
    if (*ip == '(') {
        ip++;
        eval(out);
        expect(')');
        return;
    }

    if (*ip == '"') {
        /* A literal in program text is not copied: the descriptor points at
         * the program itself, which is why A$ = "HELLO" costs no string
         * space. The reference build does the same, and it is why assigning a
         * literal shows up as 0 bytes of string space.
         *
         * The address is worked out from the line's own address rather than
         * by subtracting pointers into a2mem. The image is exactly 64K, so on
         * a 16-bit host that subtraction would overflow ptrdiff_t for
         * anything above 32K. */
        const unsigned char *start = ++ip;
        int len = 0;
        while (ip[len] && ip[len] != '"')
            len++;
        out->is_str = 1;
        out->tmp = !in_image();
        out->str.len = (unsigned char)len;
        if (in_image()) {
            out->str.addr = (a2addr)(cur_line + 4 +
                                     (a2addr)(start - a2_prog_tokens(cur_line)));
        } else {
            /* An immediate-mode line or a DEF FN body lives outside the
             * image, so the text has to be copied somewhere a descriptor can
             * point at. */
            out->str = str_make((const char *)start, len);
        }
        ip += len;
        if (*ip == '"')
            ip++;
        return;
    }

    if (isdigit((unsigned char)*ip) || *ip == '.') {
        double v;
        int n = mbf_parse((const char *)ip, &v);
        if (!n) {
            v = 0;                       /* a point by itself is zero */
            n = 1;
        }
        ip += n;
        /* An E with no digits after it still belongs to the number. */
        if (*ip == 'E') {
            ip++;
            if (*ip == T_MINUS || *ip == T_PLUS)
                ip++;
        }
        out->is_str = 0;
        out->num = checked(v);
        return;
    }

    if (*ip == T_FN) {
        ip++;
        call_user_fn(out);
        return;
    }

    if (*ip >= T_SGN && *ip <= T_MID) {
        unsigned char t = *ip++;
        call_builtin(t, out);
        return;
    }

    if (isalpha((unsigned char)*ip)) {
        int type;
        a2addr slot;
        const unsigned char *save = ip;
        char name[3];
        read_name(name, &type);
        if (*ip == '(') {
            ip = save;
            slot = lvalue(&type);
        } else {
            /* Reading a variable that does not exist yet does not make one.
             * It matters: a new scalar pushes every array up by seven bytes,
             * and A(1) = X has already worked out where A(1) is. */
            slot = a2_var(name, type, 0);
        }
        if (!slot) {
            out->is_str = (type == VT_STR);
            out->tmp = 0;
            out->num = 0;
            out->str.len = 0;
            out->str.addr = a2_word(ZP_FRETOP);
            return;
        }
        load_value(slot, type, out);
        return;
    }

    raise_err(ERR_SYNTAX);
}

static void unary_expr(value *out)
{
    if (eat(T_MINUS)) {
        unary_expr(out);
        if (out->is_str)
            raise_err(ERR_TYPEMISMATCH);
        out->num = -out->num;
        return;
    }
    if (eat(T_PLUS)) {
        unary_expr(out);
        return;
    }
    /* NOT is a unary operator that binds as tightly as a minus sign: the
     * ROM gives both the top precedence, so NOT A = B is (NOT A) = B. */
    if (eat(T_NOT)) {
        unary_expr(out);
        if (out->is_str)
            raise_err(ERR_TYPEMISMATCH);
        out->num = (out->num == 0.0) ? 1.0 : 0.0;
        return;
    }
    primary(out);
}

/* Left to right, as everything else is: 2^3^2 is 64. */
static void pow_expr(value *out)
{
    unary_expr(out);
    while (eat(T_CARET)) {
        value rhs;
        unary_expr(&rhs);
        if (out->is_str || rhs.is_str)
            raise_err(ERR_TYPEMISMATCH);
        if (ROM_MATH) {
            out->num = checked(fac_pow(out->num, rhs.num));
            continue;
        }
        if (out->num < 0 && rhs.num != floor(rhs.num))
            raise_err(ERR_ILLEGALQTY);
        out->num = host_num(pow(out->num, rhs.num));
    }
}

static void mul_expr(value *out)
{
    pow_expr(out);
    for (;;) {
        int div = 0;
        if (eat(T_STAR)) div = 0;
        else if (eat(T_SLASH)) div = 1;
        else return;
        {
            value rhs;
            pow_expr(&rhs);
            if (out->is_str || rhs.is_str)
                raise_err(ERR_TYPEMISMATCH);
            if (div) {
                if (rhs.num == 0.0)
                    raise_err(ERR_DIVBYZERO);
                out->num = ROM_MATH ? checked(fac_div(out->num, rhs.num))
                                    : host_num(out->num / rhs.num);
            } else {
                out->num = ROM_MATH ? checked(fac_mul(out->num, rhs.num))
                                    : host_num(out->num * rhs.num);
            }
        }
    }
}

static void add_expr(value *out)
{
    mul_expr(out);
    for (;;) {
        int sub;
        if (eat(T_PLUS)) sub = 0;
        else if (eat(T_MINUS)) sub = 1;
        else return;
        {
            value rhs;
            pin(out);
            mul_expr(&rhs);
            unpin(out);
            if (out->is_str || rhs.is_str) {
                static char a[256];      /* static: this recurses */
                if (sub || !out->is_str || !rhs.is_str)
                    raise_err(ERR_TYPEMISMATCH);
                if ((int)out->str.len + (int)rhs.str.len > 255)
                    raise_err(ERR_STRINGTOOLONG);
                /* By length, not by terminator: CHR$(0) is a character. */
                memcpy(a, &a2mem[out->str.addr], (size_t)out->str.len);
                memcpy(a + out->str.len, &a2mem[rhs.str.addr], (size_t)rhs.str.len);
                out->str = str_make(a, (int)out->str.len + (int)rhs.str.len);
                out->tmp = 1;
                continue;
            }
            if (ROM_MATH)
                out->num = checked(sub ? fac_sub(out->num, rhs.num)
                                       : fac_add(out->num, rhs.num));
            else
                out->num = host_num(sub ? out->num - rhs.num : out->num + rhs.num);
        }
    }
}

static void rel_expr(value *out)
{
    add_expr(out);
    for (;;) {
        int gt = 0, eq = 0, lt = 0, any = 0;
        /* Applesoft stores <= as two tokens, in whatever order they were
         * typed, so accept any run of <, = and >. */
        for (;;) {
            if (eat(T_GT)) { gt = 1; any = 1; continue; }
            if (eat(T_EQ)) { eq = 1; any = 1; continue; }
            if (eat(T_LT)) { lt = 1; any = 1; continue; }
            break;
        }
        if (!any)
            return;
        {
            value rhs;
            int c;
            pin(out);
            add_expr(&rhs);
            unpin(out);
            if (out->is_str != rhs.is_str)
                raise_err(ERR_TYPEMISMATCH);
            if (out->is_str)
                c = str_cmp(&out->str, &rhs.str);
            else
                c = ROM_MATH ? -fac_cmp(rhs.num, out->num)
                  : (out->num < rhs.num) ? -1 : (out->num > rhs.num) ? 1 : 0;
            out->is_str = 0;
            out->num = ((c < 0 && lt) || (c == 0 && eq) || (c > 0 && gt)) ? 1.0 : 0.0;
        }
    }
}

static void and_expr(value *out)
{
    rel_expr(out);
    while (eat(T_AND)) {
        value rhs;
        rel_expr(&rhs);
        if (out->is_str || rhs.is_str)
            raise_err(ERR_TYPEMISMATCH);
        out->num = (out->num != 0.0 && rhs.num != 0.0) ? 1.0 : 0.0;
    }
}

/* The machine evaluated on its 6502 stack, which is a page long; nest deeply
 * enough and it ran out. So does a DEF FN that calls itself. */
#define MAX_DEPTH 20
static int eval_depth;

static void eval(value *out)
{
    if (++eval_depth > MAX_DEPTH)
        raise_err(ERR_OUTOFMEM);
    and_expr(out);
    while (eat(T_OR)) {
        value rhs;
        and_expr(&rhs);
        if (out->is_str || rhs.is_str)
            raise_err(ERR_TYPEMISMATCH);
        out->num = (out->num != 0.0 || rhs.num != 0.0) ? 1.0 : 0.0;
    }
    eval_depth--;
}

/* ------------------------------------------------------------- builtins */

static void call_builtin(unsigned char t, value *out)
{
    out->is_str = 0;
    out->tmp = 1;                    /* whatever string comes back is new */

    switch (t) {
    case T_SGN: { double v = paren_num(); out->num = (v > 0) - (v < 0); return; }
    case T_INT: out->num = floor(paren_num()); return;
    case T_ABS: out->num = fabs(paren_num()); return;
    case T_USR:
        /* There is no 6502 to run the routine. Until a program has POKEd
         * its address at $0A the ROM's own answer is an error; after that
         * the best that can be done is 0. */
        (void)paren_num();
        if (!a2mem[0x0B] && !a2mem[0x0C])
            raise_err(ERR_ILLEGALQTY);
        out->num = 0;
        return;
    case T_FRE: (void)paren_num(); {
        /* A signed 16-bit number, as every address was: a nearly empty
         * machine has a negative amount of memory free. */
        long n = a2_fre();
        out->num = (double)(n > 32767L ? n - 65536L : n);
        return;
    }
    case T_PDL: {
        double v = paren_num();
        if (v < 0 || v > 255) raise_err(ERR_ILLEGALQTY);
        pace_engage();
        out->num = 0;
        return;
    }
    case T_POS: (void)paren_num(); out->num = scr_col(); return;

    case T_SCRNPAREN: {              /* the "(" is part of the token */
        double x = need_num(), y;
        expect(',');
        y = need_num();
        expect(')');
        if (x < 0 || x > 47 || y < 0 || y > 47)
            raise_err(ERR_ILLEGALQTY);
        out->num = gfx_scrn((int)x, (int)y);
        return;
    }

    case T_SQR: {
        double v = paren_num();
        if (v < 0) raise_err(ERR_ILLEGALQTY);
        out->num = ROM_MATH ? checked(fac_sqr(v)) : host_num(sqrt(v));
        return;
    }
    case T_LOG: {
        double v = paren_num();
        if (v <= 0) raise_err(ERR_ILLEGALQTY);
        out->num = ROM_MATH ? checked(fac_log(v)) : host_num(log(v));
        return;
    }
    case T_EXP: { double v = paren_num(); out->num = ROM_MATH ? checked(fac_exp(v)) : host_num(exp(v)); return; }
    case T_COS: { double v = paren_num(); out->num = ROM_MATH ? checked(fac_cos(v)) : host_num(cos(v)); return; }
    case T_SIN: { double v = paren_num(); out->num = ROM_MATH ? checked(fac_sin(v)) : host_num(sin(v)); return; }
    case T_TAN: { double v = paren_num(); out->num = ROM_MATH ? checked(fac_tan(v)) : host_num(tan(v)); return; }
    case T_ATN: { double v = paren_num(); out->num = ROM_MATH ? checked(fac_atn(v)) : host_num(atan(v)); return; }

    case T_RND: {
        double v = paren_num();
        /* The generator's state is five bytes at $C9, where programs
         * POKEd it to get the same game twice. */
        out->num = fac_rnd(v, &a2mem[ZP_RNDSEED]);
        return;
    }

    case T_PEEK: {
        double v = paren_num();
        a2addr addr;
        if (v <= -65536.0 || v >= 65536.0) raise_err(ERR_ILLEGALQTY);
        addr = (a2addr)((long)floor(v) & 0xFFFF);
        out->num = kbd_peek(addr);
        return;
    }

    case T_LEN: {
        value s;
        expect('(');
        eval(&s);
        expect(')');
        if (!s.is_str) raise_err(ERR_TYPEMISMATCH);
        out->num = s.str.len;
        return;
    }

    case T_ASC: {
        value s;
        expect('(');
        eval(&s);
        expect(')');
        if (!s.is_str) raise_err(ERR_TYPEMISMATCH);
        if (s.str.len == 0) raise_err(ERR_ILLEGALQTY);
        out->num = a2mem[s.str.addr];
        return;
    }

    case T_VAL: {
        value s;
        char buf[256];
        double v = 0;
        expect('(');
        eval(&s);
        expect(')');
        if (!s.is_str) raise_err(ERR_TYPEMISMATCH);
        str_read(&s.str, buf);
        v = checked(fac_parse(buf, (int)s.str.len));
        out->num = v;
        return;
    }

    case T_STR: {
        char buf[MBF_STRLEN];
        double v = paren_num();
        mbf_format(v, buf);
        out->is_str = 1;
        out->str = str_make(buf, (int)strlen(buf));
        return;
    }

    case T_CHR: {
        char c;
        double v = paren_num();
        if (v < 0 || v > 255) raise_err(ERR_ILLEGALQTY);
        c = (char)(int)v;
        out->is_str = 1;
        out->str = str_make(&c, 1);
        return;
    }

    case T_LEFT: case T_RIGHT: case T_MID: {
        value s;
        char buf[256];
        int n, start;
        expect('(');
        eval(&s);
        if (!s.is_str) raise_err(ERR_TYPEMISMATCH);
        expect(',');
        {
            double d;
            pin(&s);
            d = need_num();
            unpin(&s);
            /* The ROM takes no 0 here, not even in LEFT$(A$,0). Only
             * MID$'s length can be nothing. */
            if (d < 1 || d >= 256) raise_err(ERR_ILLEGALQTY);
            n = (int)d;
        }
        str_read(&s.str, buf);
        out->is_str = 1;

        if (t == T_LEFT) {
            expect(')');
            if (n > s.str.len) n = s.str.len;
            out->str = str_make(buf, n);
        } else if (t == T_RIGHT) {
            expect(')');
            if (n > s.str.len) n = s.str.len;
            out->str = str_make(buf + s.str.len - n, n);
        } else {
            int len;
            /* MID$(s, start) or MID$(s, start, len); start is 1-based. */
            start = n - 1;
            if (eat(',')) {
                double d = need_num();
                if (d < 0 || d > 255) raise_err(ERR_ILLEGALQTY);
                len = (int)d;
            } else {
                len = 255;
            }
            expect(')');
            if (start >= s.str.len) {
                out->str = str_make("", 0);
            } else {
                if (start + len > s.str.len)
                    len = s.str.len - start;
                out->str = str_make(buf + start, len);
            }
        }
        return;
    }
    }

    raise_err(ERR_SYNTAX);
}

static void call_user_fn(value *out)
{
    char name[3];
    int type, i;
    value arg;
    a2addr slot;
    mbf_t saved;
    const unsigned char *saved_ip;

    if (!read_name(name, &type))
        raise_err(ERR_SYNTAX);
    for (i = 0; i < MAXFN; i++)
        if (fns[i].used && strcmp(fns[i].name, name) == 0)
            break;
    if (i == MAXFN)
        raise_err(ERR_UNDEFFUNC);

    expect('(');
    eval(&arg);
    expect(')');
    if (arg.is_str)
        raise_err(ERR_TYPEMISMATCH);

    /* Applesoft evaluates the body with the parameter temporarily bound to
     * the argument, then puts the old value back. */
    slot = a2_var(fns[i].param, VT_REAL, 1);
    if (!slot)
        raise_err(ERR_OUTOFMEM);
    memcpy(saved.b, &a2mem[slot], MBF_SIZE);
    store_num(slot, arg.num);

    saved_ip = ip;
    ip = fns[i].body;
    fn_depth++;
    eval(out);
    fn_depth--;
    ip = saved_ip;

    memcpy(&a2mem[slot], saved.b, MBF_SIZE);
    if (out->is_str)
        raise_err(ERR_TYPEMISMATCH);
}

/* --------------------------------------------------------- control stack */

static int jumped;
static int ended;                 /* END, or an exit with the same effect */

/* THEN may be followed directly by a statement with no colon between, so a
 * true IF has to tell the statement loop that the next statement is allowed
 * to butt straight up against it. */
static int if_fallthrough;

static void push_frame(int kind, int bytes)
{
    if (cstack_bytes + bytes > CSTACK_BYTES ||
        ncstack >= (int)(sizeof(cstack) / sizeof(cstack[0])))
        raise_err(ERR_OUTOFMEM);
    memset(&cstack[ncstack], 0, sizeof(cstack[0]));
    cstack[ncstack].kind = kind;
    cstack[ncstack].bytes = bytes;
    ncstack++;
    cstack_bytes += bytes;
}

static void pop_frame(void)
{
    if (ncstack <= 0)
        return;
    ncstack--;
    cstack_bytes -= cstack[ncstack].bytes;
    if (cstack[ncstack].kind == FRAME_ONERR && leaked > 0)
        leaked--;
}

/* Frame sizes follow the ROM's page-1 stack, so the Machine pane's
 * "52/240" means the same thing it would on an Apple. */
#define SZ_FOR   18
#define SZ_GOSUB  6
#define SZ_ONERR  4

static int cur_offset(const unsigned char *base)
{
    return (int)(ip - base);
}

/* ---------------------------------------------------------------- output */

static void print_number(double v)
{
    char buf[MBF_STRLEN];
    mbf_format(v, buf);
    scr_puts(buf);
}

static void print_value(const value *v)
{
    if (v->is_str) {
        int i;
        for (i = 0; i < v->str.len; i++)
            scr_putc((char)a2mem[v->str.addr + i]);
    } else {
        print_number(v->num);
    }
}

/* ------------------------------------------------------------------ DATA */

static int data_active;

static void data_restore(void)
{
    data_line = a2_prog_first();
    data_offset = 0;
    data_active = 0;
}

/* Copy the next DATA item into buf. Returns 0 when the program runs out. */
static int next_data(char *buf, int *quoted)
{
    for (;;) {
        const unsigned char *t;
        int n = 0;

        if (!data_line)
            return 0;
        t = a2_prog_tokens(data_line);

        if (!data_active) {
            while (t[data_offset] && t[data_offset] != T_DATA)
                data_offset++;
            if (!t[data_offset]) {
                data_line = a2_prog_next(data_line);
                data_offset = 0;
                continue;
            }
            data_offset++;
            data_active = 1;
        }

        /* data_active is 1 just after DATA and 2 after an item, when a
         * comma means another one follows, even an empty one. */
        if (data_active == 2 && t[data_offset] != ',') {
            data_active = 0;
            if (!t[data_offset]) {
                data_line = a2_prog_next(data_line);
                data_offset = 0;
            }
            continue;
        }
        if (data_active == 2)
            data_offset++;
        data_active = 2;
        while (t[data_offset] == ' ')
            data_offset++;

        *quoted = 0;
        if (t[data_offset] == '"') {
            *quoted = 1;
            data_offset++;
            while (t[data_offset] && t[data_offset] != '"')
                buf[n++] = (char)t[data_offset++];
            if (t[data_offset] == '"')
                data_offset++;
            while (t[data_offset] == ' ')
                data_offset++;
        } else {
            while (t[data_offset] && t[data_offset] != ',' && t[data_offset] != ':')
                buf[n++] = (char)t[data_offset++];
        }
        buf[n] = '\0';
        return 1;
    }
}

/* ------------------------------------------------------------ statements */

static void exec_statement(void);
static void input_prompt(int show);

/* Run from ip to the end of the line or a jump. */
static void exec_line(void)
{
    for (;;) {
        while (*ip == ':')
            ip++;
        if (!*ip)
            return;
        if_fallthrough = 0;
        stmt_ip = ip;
        eval_depth = 0;
        if (tracing && cur_line) {
            char buf[16];
            sprintf(buf, "#%ld ", a2_prog_lineno(cur_line));
            scr_puts(buf);
        }
        /* Hold the machine's speed. A program's own timing loops are the only
         * clock Applesoft has, so this is what makes them mean anything. */
        pace_statement();
        exec_statement();
        if (pending_run)
            do_pending();
        if (jumped || quitting)
            return;
        if (*ip && *ip != ':' && !if_fallthrough)
            raise_err(ERR_SYNTAX);
    }
}

/* A line number, or 0 when there is none: GOTO by itself goes to line 0,
 * which usually is not there. */
static long read_target(void)
{
    long n = 0;
    while (isdigit((unsigned char)*ip)) {
        n = n * 10 + (*ip++ - '0');
        if (n > 63999L)
            raise_err(ERR_SYNTAX);
    }
    return n;
}

static long read_lineno(void)
{
    long n = 0;
    if (!isdigit((unsigned char)*ip))
        raise_err(ERR_SYNTAX);
    while (isdigit((unsigned char)*ip))
        n = n * 10 + (*ip++ - '0');
    return n;
}

static void goto_line(long n)
{
    a2addr l = a2_prog_find(n);
    if (!l)
        raise_err(ERR_UNDEFSTMT);
    cur_line = l;
    ip = a2_prog_tokens(l);
    jumped = 1;
    running = 1;
}

static void do_print(void)
{
    int suppress_nl = 0;

    for (;;) {
        if (!*ip || *ip == ':')
            break;
        if (eat(';')) { suppress_nl = 1; continue; }
        if (eat(',')) { scr_comma(); suppress_nl = 1; continue; }
        if (eat(T_TABPAREN)) {
            double v = need_num();
            expect(')');
            if (v < 0 || v > 255)
                raise_err(ERR_ILLEGALQTY);
            scr_tab(((int)v - 1) & 0xFF);
            suppress_nl = 1;
            continue;
        }
        if (eat(T_SPCPAREN)) {
            double v = need_num();
            expect(')');
            if (v < 0 || v > 255)
                raise_err(ERR_ILLEGALQTY);
            scr_spc((int)v);
            suppress_nl = 1;
            continue;
        }
        {
            value v;
            eval(&v);
            print_value(&v);
            suppress_nl = 0;
        }
    }
    if (!suppress_nl)
        scr_newline();
}

static int in_program(void) { return cur_line != 0; }

/* A number typed at INPUT or found in DATA: all of it has to be one, spaces
 * aside. An empty item is zero. Returns 0 if there is something else in it. */
static int whole_number(const char *s, double *out)
{
    const char *p = s;
    char t[256];
    int n = 0, k = 0;
    for (; *p; p++)
        if (*p != ' ')
            t[n++] = *p;
    t[n] = '\0';
    *out = 0;
    if (!n)
        return 1;
    if (t[0] == '-' || t[0] == '+')
        k = 1;
    if (t[k]) {
        int m = mbf_literal_len(t + k);
        if (!m && t[k] == '.')
            m = 1;
        if (!m)
            return 0;
        if (t[k + m] == 'E' && !t[k + m + 1])
            m++;
        if (t[k + m])
            return 0;
    }
    *out = checked(fac_parse(t, n));
    return 1;
}

static void ask(void) { scr_putc('?'); }

/* One line of answer. Returns 0 when there is no more input at all. */
static int input_line(char *buf, int max)
{
    if (dos_reading()) {
        if (!dos_read_line(buf, max))
            raise_err(ERR_ENDOFDATA);
        return 1;
    }
    if (!host_getline(buf, max)) {
        quitting = 1;
        running = 0;
        return 0;
    }
    /* Put the answer on the screen if nothing else has. Typing at a
     * keyboard echoes by itself; a file being piped in does not. */
    if (!host_echoes()) {
        scr_puts(buf);
        scr_newline();
    }
    return 1;
}

/* The question, printed once however many times the statement is retried
 * while it waits. ip is left just past it. */
static void input_prompt(int show)
{
    if (*ip == '"') {
        value v;
        primary(&v);
        if (show)
            print_value(&v);
        expect(';');
    } else if (show) {
        ask();
    }
}

static void do_input(void)
{
    char buf[256];
    char *p;
    int more;

    if (!in_program())
        raise_err(ERR_ILLEGALDIRECT);
    /* With a READ in effect the answer comes from the file and no prompt
     * shows, as DOS arranged. */
    input_prompt(!dos_reading());
    if (!input_line(buf, (int)sizeof(buf)))
        return;
    p = buf;
    more = 1;

    do {
        int type;
        a2addr slot = lvalue(&type);
        char item[256];
        int n = 0;
        value v;

        /* Ran out of answers with variables still to fill: ask for more. */
        while (!more) {
            if (!dos_reading()) {
                ask();
                ask();
            }
            if (!input_line(buf, (int)sizeof(buf)))
                return;
            p = buf;
            more = 1;
        }
        while (*p == ' ') p++;
        if (type == VT_STR && *p == '"') {
            p++;
            while (*p && *p != '"')
                item[n++] = *p++;
            if (*p == '"')
                p++;
            while (*p == ' ') p++;
        } else {
            while (*p && *p != ',' && *p != ':')
                item[n++] = *p++;
        }
        item[n] = '\0';

        v.tmp = 1;
        v.is_str = (type == VT_STR);
        if (v.is_str)
            v.str = str_make(item, n);
        else if ((!n && !*p && !dos_reading()) || !whole_number(item, &v.num))
            goto reenter;
        if (*p && *p != ',')
            goto reenter;
        store_value(slot, type, &v);
        more = (*p == ',');
        if (more)
            p++;
    } while (eat(','));

    if (more && !dos_reading()) {
        scr_puts("?EXTRA IGNORED");
        scr_newline();
    }
    return;

reenter:
    /* Not a number: start the whole statement again, or tell ONERR. */
    if (a2_peek(ZP_ONERRFLAG) && onerr_line >= 0)
        raise_err(ERR_REENTER);
    scr_puts("?REENTER");
    scr_newline();
    ip = stmt_ip;
    if_fallthrough = 1;
}

static void do_read(void)
{
    do {
        int type;
        a2addr slot = lvalue(&type);
        char item[256];
        int quoted;
        value v;
        a2addr at;

        if (!next_data(item, &quoted))
            raise_err(ERR_OUTOFDATA);
        at = data_line;

        v.tmp = 1;
        v.is_str = (type == VT_STR);
        if (v.is_str) {
            /* READ copies the item into string space; the reference build
             * charges 5 bytes for READING HELLO, and so do we. */
            v.str = str_make(item, (int)strlen(item));
        } else if (quoted || !whole_number(item, &v.num)) {
            /* The ROM blames the DATA, not the READ. */
            cur_line = at;
            raise_err(ERR_SYNTAX);
        }
        store_value(slot, type, &v);
    } while (eat(','));
}

static void do_for(void)
{
    int type;
    a2addr slot;
    double start, limit, step = 1.0;

    {
        /* A plain real variable and nothing else: no A(1), no I%. */
        char name[3];
        if (!read_name(name, &type) || type == VT_INT || *ip == '(')
            raise_err(ERR_SYNTAX);
        if (type == VT_STR)
            raise_err(ERR_TYPEMISMATCH);
        slot = a2_var(name, type, 1);
        if (!slot)
            raise_err(ERR_OUTOFMEM);
    }
    expect(T_EQ);
    start = need_num();
    store_num(slot, start);
    expect(T_TO);
    limit = need_num();
    if (ROM_MATH) limit = checked(fac_round(limit));
    if (eat(T_STEP)) {
        step = need_num();
        if (ROM_MATH) step = checked(fac_round(step));
    }

    /* The ROM's FOR looks back down the stack, through the FOR frames only,
     * for one on the same variable, and if it finds one that frame and
     * everything above it are thrown away: a loop left by a GOTO and then
     * entered again does not nest, which is why a program can do that for
     * ever without running out of memory. The search stops at a GOSUB. */
    {
        int i;
        for (i = ncstack - 1; i >= 0 && cstack[i].kind == FRAME_FOR; i--) {
            if (cstack[i].var == slot) {
                while (ncstack > i)
                    pop_frame();
                break;
            }
        }
    }
    push_frame(FRAME_FOR, SZ_FOR);
    {
        frame *f = &cstack[ncstack - 1];
        f->var = slot;
        f->limit = limit;
        f->step = step;
        f->line = cur_line;
        f->offset = cur_offset(cur_line ? a2_prog_tokens(cur_line) : imm);
    }
}

/* NEXT closes one loop, or several: NEXT J,I closes J and then I, which is
 * how a nested pair is ended on one line. Each variable is dealt with in
 * turn, and the moment one of them still has iterations left the jump is
 * taken and the rest of the list is simply not reached -- which is correct,
 * because those outer loops are not finished either.
 *
 * The reference build takes only a single variable here. Real Applesoft has
 * always taken a list, and programs written for real machines use it, so this
 * follows the hardware rather than the reference. It is the one place that is
 * deliberately not byte-identical; see README. */
static void do_next(void)
{
    for (;;) {
        a2addr want = 0;
        int i;

        if (isalpha((unsigned char)*ip)) {
            int type;
            want = lvalue(&type);
        }

        /* NEXT with no variable matches the innermost loop; with one, it also
         * discards any loops nested inside it. */
        for (i = ncstack - 1; i >= 0; i--)
            if (cstack[i].kind == FRAME_FOR && (!want || cstack[i].var == want))
                break;
        if (i < 0)
            raise_err(ERR_NEXTWITHOUTFOR);
        while (ncstack > i + 1)
            pop_frame();

        {
            frame *f = &cstack[i];
            double v = load_num(f->var);
            int c;
            v = ROM_MATH ? checked(fac_add(v, f->step)) : v + f->step;
            store_num(f->var, v);
            if (ROM_MATH) v = checked(fac_round(v));
            /* Done when it has gone past the limit in the direction of
             * STEP. With STEP 0 that is when it equals the limit, so such
             * a loop runs until something else changes the variable. */
            c = v < f->limit ? -1 : v > f->limit ? 1 : 0;
            if (c != (f->step > 0) - (f->step < 0)) {
                cur_line = f->line;
                ip = (cur_line ? a2_prog_tokens(cur_line) : imm) + f->offset;
                if (!cur_line)
                    running = 0;
                jumped = 1;
                return;
            }
            pop_frame();
        }

        if (!eat(','))
            return;
    }
}

static void do_list(void)
{
    long from = 0, to = 63999;   /* Applesoft's highest line number */
    a2addr p;
    char buf[512];

    if (isdigit((unsigned char)*ip)) {
        from = read_lineno();
        to = from;
    }
    if (eat(T_MINUS) || eat(',')) {
        to = isdigit((unsigned char)*ip) ? read_lineno() : 63999;
        if (!from)
            from = 0;
    }

    for (p = a2_prog_first(); p; p = a2_prog_next(p)) {
        long n = a2_prog_lineno(p);
        if (n < from || n > to)
            continue;
        sprintf(buf, "%ld", n);
        scr_puts(buf);
        scr_putc(' ');
        tok_detokenize(a2_prog_tokens(p), buf, (int)sizeof(buf));
        scr_puts(buf);
        scr_newline();
    }
}

static void do_def(void)
{
    char name[3], param[3];
    int type, i, n = 0;

    if (!in_program())
        raise_err(ERR_ILLEGALDIRECT);
    expect(T_FN);
    if (!read_name(name, &type) || type != VT_REAL)
        raise_err(ERR_SYNTAX);
    expect('(');
    if (!read_name(param, &type) || type != VT_REAL)
        raise_err(ERR_SYNTAX);
    expect(')');
    expect(T_EQ);

    for (i = 0; i < MAXFN; i++)
        if (fns[i].used && strcmp(fns[i].name, name) == 0)
            break;
    if (i == MAXFN)
        for (i = 0; i < MAXFN; i++)
            if (!fns[i].used)
                break;
    if (i == MAXFN)
        raise_err(ERR_OUTOFMEM);

    if (!a2_var(param, VT_REAL, 1))
        raise_err(ERR_OUTOFMEM);
    strcpy(fns[i].name, name);
    strcpy(fns[i].param, param);
    /* The body is copied, so DEF FN typed at the prompt keeps working after
     * the input buffer is reused. */
    while (*ip && *ip != ':' && n < (int)sizeof(fns[i].body) - 1)
        fns[i].body[n++] = *ip++;
    fns[i].body[n] = 0;
    fns[i].used = 1;
}

/* The keyboard, as a pair of soft switches rather than a call that waits.
 * PEEK(-16384) is the key with bit 7 set while it has not been acknowledged;
 * POKE -16368,0 acknowledges it. A program that polls these keeps running
 * between keystrokes, which is what makes a real-time game possible. */
static unsigned char kbd_latch;

static double kbd_peek(a2addr addr)
{
    if (addr == KBD_DATA) {
        /* A program polling the keyboard is running in real time: from
         * here on it runs at the machine's speed, so its delay loops hold. */
        pace_engage();
        if (!(kbd_latch & 0x80)) {
            int k = host_pollkey();
            if (k > 0) {
                if (k >= 'a' && k <= 'z')
                    k -= 32;             /* the Apple had no lower case */
                kbd_latch = (unsigned char)((k & 0x7F) | 0x80);
            }
        }
        return kbd_latch;
    }
    if (addr == KBD_STROBE) {
        unsigned char was = kbd_latch;
        pace_engage();
        kbd_latch &= 0x7F;
        return was;
    }
    /* The video switches flip on a read as readily as on a write; what a
     * read returns is whatever was on the bus, which here is nothing. */
    if (gfx_is_softswitch(addr)) {
        gfx_softswitch(addr);
        return 0;
    }
    /* The speaker, likewise: a read clicks it. A program doing that is
     * making sound in real time, so from here on it runs at the machine's
     * speed, or its tones come out as a buzz. */
    if (addr == SPKR) {
        pace_engage();
        snd_click();
        return 0;
    }
    return a2_peek(addr);
}

/* A key for GET. One a PEEK has seen and nothing has acknowledged is still
 * in the latch, and is the one GET gets. */
static int take_key(void)
{
    if (kbd_latch & 0x80) {
        kbd_latch &= 0x7F;
        return kbd_latch;
    }
    return host_getkey();
}

static void do_poke(void)
{
    double a = need_num();
    long addr;
    expect(',');
    {
        double v = need_num();
        if (v < 0 || v >= 256 || a <= -65536.0 || a >= 65536.0)
            raise_err(ERR_ILLEGALQTY);
        addr = (long)floor(a);
        if ((addr & 0xFFFF) == KBD_STROBE) {
            pace_engage();
            kbd_latch &= 0x7F;
        } else if (gfx_is_softswitch((a2addr)(addr & 0xFFFF))) {
            gfx_softswitch((a2addr)(addr & 0xFFFF));
        } else if ((addr & 0xFFFF) == SPKR) {
            pace_engage();
            snd_click();
        } else {
            a2addr a = (a2addr)(addr & 0xFFFF);
            a2_poke(a, (unsigned char)((long)v & 0xFF));
            /* A byte written into a page is on the display at once, just as
             * one plotted there: POKE 1024,193 puts an A in the corner. */
            if (a >= LORES_PAGE1 && a < HIRES_PAGE2 + 0x2000)
                gfx_notify(a);
            /* The cursor and the window live in zero page; a front end with
             * a real cursor wants to know they moved. */
            if (a >= ZP_WNDLFT && a <= ZP_CV)
                scr_notify_cursor();
        }
    }
}

static void do_call(void)
{
    double v = need_num();
    long addr;

    if (v <= -65536.0 || v >= 65536.0)
        raise_err(ERR_ILLEGALQTY);
    addr = (long)floor(v);

    /* There is no 6502 here to run, so a CALL can only reach the routines
     * the ROM was known for and programs leaned on: the Monitor's screen
     * and bell entries, the hi-res clears, and -3288, which pops the frame
     * ONERR leaked and is the documented workaround ONERRFIX.BAS uses.
     * Everything else is accepted and ignored. */
    switch (addr & 0xFFFF) {
    case 0xFC58: scr_home();   return;           /* CALL -936  HOME */
    case 0xFC9C: scr_clreol(); return;           /* CALL -868  clear to end of line */
    case 0xFC42: scr_clreop(); return;           /* CALL -958  clear to end of window */
    case 0xF832: gfx_clrscr(); return;           /* CALL -1998 clear lo-res, all */
    case 0xF836: gfx_clrtop(); return;           /* CALL -1994 clear lo-res, top */
    case 0xF3F2: gfx_hclr();   return;           /* CALL 62450 hi-res to black */
    case 0xF3F6: gfx_bkgnd();  return;           /* CALL 62454 hi-res to HCOLOR */
    case 0xFF3A: case 0xFBE4:                    /* CALL -198, -1052: the bell */
        pace_engage();
        snd_bell();
        return;
    default: break;
    }
    if ((addr & 0xFFFF) == 0xF328) {
        int i;
        for (i = ncstack - 1; i >= 0; i--) {
            if (cstack[i].kind == FRAME_ONERR) {
                int j;
                cstack_bytes -= cstack[i].bytes;
                for (j = i; j < ncstack - 1; j++)
                    cstack[j] = cstack[j + 1];
                ncstack--;
                if (leaked > 0)
                    leaked--;
                break;
            }
        }
    }
}

/* Graphics coordinates, validated the way the ROM does. */
static int coord(int max)
{
    double v = need_num();
    if (v < 0 || v > max)
        raise_err(ERR_ILLEGALQTY);
    return (int)v;
}

/* A byte, or ILLEGAL QUANTITY. */
static int byte_arg(void)
{
    double v = need_num();
    if (v < 0 || v >= 256)
        raise_err(ERR_ILLEGALQTY);
    return (int)v;
}

static void exec_statement(void)
{
    unsigned char t = *ip;

    /* An assignment may appear with or without LET. */
    if (isalpha((unsigned char)t) || t == T_LET) {
        int type;
        a2addr slot;
        value v;
        (void)eat(T_LET);
        slot = lvalue(&type);
        expect(T_EQ);
        eval(&v);
        store_value(slot, type, &v);
        return;
    }

    ip++;
    switch (t) {
    case T_PRINT:   do_print(); return;
    case T_INPUT:   do_input(); return;
    case T_READ:    do_read(); return;
    case T_FOR:     do_for(); return;
    case T_NEXT:    do_next(); return;
    case T_LIST:    do_list(); return;
    case T_DEF:     do_def(); return;
    case T_POKE:    do_poke(); return;
    case T_CALL:    do_call(); return;
    case T_REM:     skip_to_eol(); return;
    case T_DATA:    skip_to_eos(); return;

    case T_END:
        /* CONT carries on past an END as it does past a STOP. */
        if (cur_line) {
            stopped_line = a2_prog_lineno(cur_line);
            stopped_offset = cur_offset(a2_prog_tokens(cur_line));
        }
        running = 0;
        ended = 1;
        jumped = 1;
        return;
    case T_STOP: {
        char buf[32];
        scr_newline();
        sprintf(buf, "BREAK IN %ld", cur_line ? a2_prog_lineno(cur_line) : 0L);
        scr_puts(buf);
        scr_newline();
        stopped_line = cur_line ? a2_prog_lineno(cur_line) : 0;
        stopped_offset = cur_offset(cur_line ? a2_prog_tokens(cur_line) : imm);
        running = 0;
        ended = 1;
        jumped = 1;
        return;
    }

    case T_GOTO:    goto_line(read_target()); return;

    case T_GOSUB: {
        long target = read_target();
        push_frame(FRAME_GOSUB, SZ_GOSUB);
        cstack[ncstack - 1].line = cur_line;
        cstack[ncstack - 1].offset =
            cur_offset(cur_line ? a2_prog_tokens(cur_line) : imm);
        goto_line(target);
        return;
    }

    case T_RETURN: {
        int i;
        for (i = ncstack - 1; i >= 0; i--)
            if (cstack[i].kind == FRAME_GOSUB)
                break;
        if (i < 0)
            raise_err(ERR_RETWITHOUTGOSUB);
        while (ncstack > i + 1)
            pop_frame();
        cur_line = cstack[i].line;
        ip = (cur_line ? a2_prog_tokens(cur_line) : imm) + cstack[i].offset;
        pop_frame();
        jumped = 1;
        running = cur_line != 0;
        return;
    }

    case T_POP: {
        int i;
        for (i = ncstack - 1; i >= 0; i--)
            if (cstack[i].kind == FRAME_GOSUB)
                break;
        if (i < 0)
            raise_err(ERR_RETWITHOUTGOSUB);
        while (ncstack > i)
            pop_frame();
        return;
    }

    case T_IF: {
        value c;
        eval(&c);
        /* A string is true if there is anything in it. */
        if (c.is_str)
            c.num = c.str.len;
        /* THEN is optional before GOTO and nowhere else, and a bare line
         * number after THEN means GOTO that line. */
        if (!eat(T_THEN) && *ip != T_GOTO)
            raise_err(ERR_SYNTAX);
        if (c.num == 0.0) {
            /* A false IF abandons the whole rest of the line, not just the
             * next statement. */
            while (*ip)
                ip++;
            return;
        }
        if (isdigit((unsigned char)*ip)) {
            goto_line(read_target());
            return;
        }
        if (eat(T_GOTO)) {
            goto_line(read_target());
            return;
        }
        if_fallthrough = 1;
        return;                      /* run the rest of the line */
    }

    case T_ON: {
        double sel = need_num();
        int n = (int)sel;
        int gosub = 0;
        long target = 0;
        int i = 1, hit = 0;
        if (sel < 0 || sel >= 256)
            raise_err(ERR_ILLEGALQTY);
        if (eat(T_GOSUB)) gosub = 1;
        else expect(T_GOTO);
        for (;;) {
            long l = read_target();
            if (i == n) {
                target = l;
                hit = 1;
            }
            i++;
            if (!eat(','))
                break;
        }
        if (!hit)
            return;                  /* out of range simply falls through */
        if (gosub) {
            push_frame(FRAME_GOSUB, SZ_GOSUB);
            cstack[ncstack - 1].line = cur_line;
            cstack[ncstack - 1].offset =
                cur_offset(cur_line ? a2_prog_tokens(cur_line) : imm);
        }
        goto_line(target);
        return;
    }

    case T_ONERR:
        expect(T_GOTO);
        onerr_line = read_lineno();
        a2_poke(ZP_ONERRFLAG, 0xA0);      /* the ROM's "handler armed" value */
        return;

    case T_RESUME:
        if (!last_error_line)
            raise_err(ERR_SYNTAX);
        /* Back to the statement that failed, not the start of its line. */
        goto_line(last_error_line);
        ip += last_error_offset;
        return;

    case T_RUN: {
        a2addr start;

        /* Start the clock fresh, so a program's timing is measured from when
         * it started rather than from whenever the session did. */
        pace_reset();
        if (isdigit((unsigned char)*ip)) {
            start = a2_prog_find(read_lineno());
            if (!start)
                raise_err(ERR_UNDEFSTMT);
        } else if (isalpha((unsigned char)*ip)) {
            /* RUN NAME: DOS's, loading the program first. Inside a running
             * program this is how one chained to the next. */
            char path[160];
            dos_path((const char *)ip, ".BAS", path, (int)sizeof(path));
            while (*ip)
                ip++;
            if (!it_load(path))
                raise_err(ERR_FILENOTFOUND);
            start = a2_prog_first();
        } else {
            start = a2_prog_first();
        }
        a2_clear_vars();
        ncstack = cstack_bytes = leaked = 0;
        onerr_line = 0;
        a2_poke(ZP_ONERRFLAG, 0);
        data_restore();
        gfx_reset();
        if (!start) { running = 0; return; }
        cur_line = start;
        ip = a2_prog_tokens(start);
        running = 1;
        jumped = 1;
        return;
    }

    case T_CONT:
        if (!stopped_line)
            raise_err(ERR_CANTCONT);
        cur_line = a2_prog_find(stopped_line);
        if (!cur_line)
            raise_err(ERR_UNDEFSTMT);
        ip = a2_prog_tokens(cur_line) + stopped_offset;
        running = 1;
        jumped = 1;
        return;

    case T_NEW:
        stopped_line = 0;
        a2_new();
        ncstack = cstack_bytes = leaked = 0;
        memset(fns, 0, sizeof(fns));
        data_restore();
        return;

    case T_CLEAR:
        a2_clear_vars();
        ncstack = cstack_bytes = leaked = 0;
        data_restore();
        return;

    case T_RESTORE: data_restore(); return;

    case T_DIM: {
        do {
            char name[3];
            int type, idx[A2_MAXDIMS], nd = 0, err;
            if (!read_name(name, &type))
                raise_err(ERR_SYNTAX);
            if (*ip != '(') {
                /* DIM X just makes X. */
                if (!a2_var(name, type, 1))
                    raise_err(ERR_OUTOFMEM);
                continue;
            }
            expect('(');
            do {
                double v = need_num();
                if (v < 0 || v > 32767)
                    raise_err(ERR_ILLEGALQTY);
                if (nd >= A2_MAXDIMS)
                    raise_err(ERR_BADSUBSCRIPT);
                idx[nd++] = (int)v;
            } while (eat(','));
            expect(')');
            /* Dimensioning an array that already exists -- whether by an
             * earlier DIM or by having been used, which creates it with
             * eleven elements -- is an error, not a resize. */
            if (a2_array_exists(name, type))
                raise_err(ERR_REDIMD);
            if (!a2_array_dim(name, type, idx, nd, &err))
                raise_err(err ? err : ERR_OUTOFMEM);
        } while (eat(','));
        return;
    }

    case T_GET: {
        int type;
        a2addr slot = lvalue(&type);
        int c;
        value v;
        if (!in_program())
            raise_err(ERR_ILLEGALDIRECT);
        v.tmp = 1;
        if (dos_reading()) {
            c = dos_read_char();
            if (c < 0)
                raise_err(ERR_ENDOFDATA);
        } else {
            c = take_key();
            if (c <= 0) { quitting = 1; running = 0; return; }
        }
        if (type == VT_STR) {
            char ch = (char)c;
            v.is_str = 1;
            v.str = str_make(&ch, 1);
        } else {
            v.is_str = 0;
            /* A digit is its number; the characters that could start one
             * are zero; anything else is an error, as it was. */
            if (c >= '0' && c <= '9')
                v.num = c - '0';
            else if (c == '+' || c == '-' || c == '.' || c == 'E' || c == ' ' ||
                     c == ',' || c == ':')
                v.num = 0;
            else
                raise_err(ERR_SYNTAX);
        }
        store_value(slot, type, &v);
        return;
    }

    case T_HTAB: {
        int n = byte_arg();
        /* HTAB counts from 1, and its 0 is the far side of a byte. */
        scr_htab(n ? n : 256);
        return;
    }
    case T_VTAB: {
        int n = byte_arg();
        if (n < 1 || n > 24)
            raise_err(ERR_ILLEGALQTY);
        scr_vtab(n);
        return;
    }
    case T_HOME: scr_home(); return;
    case T_TEXT:
        /* The ROM's SETTXT: flip the switch, open the window back up to the
         * whole screen, and put the cursor on the bottom line. */
        gfx_text();
        scr_window_reset();
        scr_cursor_bottom();
        return;

    /* How the next characters are stored in the text page. */
    case T_NORMAL:  scr_text_mode(SCR_NORMAL);  return;
    case T_INVERSE: scr_text_mode(SCR_INVERSE); return;
    case T_FLASH:   scr_text_mode(SCR_FLASH);   return;

    case T_TRACE:   tracing = 1; return;
    case T_NOTRACE: tracing = 0; return;
    /* The cassette, which there is not one of. */
    case T_SHLOAD:  return;
    /* SPEED=, ROT= and SCALE= carry the "=" inside the keyword itself, so
     * there is no separate T_EQ token to consume. ROT and SCALE live in zero
     * page, where DRAW reads them -- so POKE 232 and SCALE= are the same
     * thing, and a program that does the former still works. */
    case T_ROT:
        a2mem[ZP_ROT] = (unsigned char)byte_arg();
        return;
    case T_SCALE:
        a2mem[ZP_SCALE] = (unsigned char)byte_arg();
        return;
    case T_SPEED:
        /* Kept as the ROM kept it, a delay counted down from 256. */
        a2mem[ZP_SPEED] = (unsigned char)(256 - byte_arg());
        return;
    case T_PRNUM: {
        /* PR#3 is the eighty-column card in slot 3, and PR#0 is the screen
         * again. Everything else is a printer or a serial card that is not
         * here, and is accepted and ignored as it always was. */
        long slot = (long)need_num();
        if (slot == 3) {
            printer_off();
            scr_set_cols(80);
        } else if (slot == 1) {
            printer_on();
        } else if (slot == 0) {
            printer_off();
            scr_set_cols(40);
        }
        return;
    }
    case T_INNUM:
        (void)need_num();
        return;
    case T_WAIT: {
        /* WAIT addr, mask [, xor]: spin until (PEEK(addr) XOR xor) AND mask
         * is non-zero. The keyboard is the only thing here that changes by
         * itself, so in practice this is "wait for a key" -- WAIT -16384,128
         * -- and Ctrl-C still gets out of it, as BREAK. */
        a2addr addr = (a2addr)((long)need_num() & 0xFFFF);
        int mask, xr = 0;
        expect(',');
        mask = (int)((long)need_num() & 0xFF);
        if (eat(','))
            xr = (int)((long)need_num() & 0xFF);
        for (;;) {
            int v = (int)kbd_peek(addr);
            if (((v ^ xr) & mask) != 0)
                break;
            if (host_break()) {
                char buf[32];
                scr_newline();
                sprintf(buf, "BREAK IN %ld", cur_line ? a2_prog_lineno(cur_line) : 0L);
                scr_puts(buf);
                scr_newline();
                stopped_line = cur_line ? a2_prog_lineno(cur_line) : 0;
                running = 0;
                jumped = 1;
                return;
            }
        }
        return;
    }

    case T_HIMEM: {
        /* HIMEM: has to leave room for what is already there. */
        a2addr v = (a2addr)((long)need_num() & 0xFFFF);
        if (v < a2_word(ZP_STREND))
            raise_err(ERR_OUTOFMEM);
        a2_setword(ZP_MEMSIZ, v);
        a2_clear_vars();
        return;
    }
    case T_LOMEM: {
        /* LOMEM: moves the bottom of variable space, not the program: it
         * has to land above the program and below the strings, and it
         * clears the variables, as CLEAR does. */
        a2addr v = (a2addr)((long)need_num() & 0xFFFF);
        if (v < a2_prog_end() || v >= a2_word(ZP_FRETOP))
            raise_err(ERR_OUTOFMEM);
        a2_setword(ZP_VARTAB, v);
        a2_clear_vars();
        return;
    }

    /* --- graphics: real pixels in real page memory --- */
    case T_GR:
        /* SETGR: lo-res, mixed, cleared; the text window becomes the four
         * lines under the picture, and the cursor goes to the bottom one. */
        gfx_gr();
        scr_window(20);
        scr_cursor_bottom();
        return;
    /* HGR and HGR2 leave the text window and cursor alone: under HGR the
     * bottom four lines of the text page stay on show, and a program that
     * wants to print there does VTAB 21 itself. HGR2 is the whole screen. */
    case T_HGR:  gfx_hgr(); return;
    case T_HGR2: gfx_hgr2(); return;
    case T_COLOR:                    /* the "=" is part of the token */
        gfx_color(byte_arg());
        return;
    case T_HCOLOR:
        {
            int c = byte_arg();
            if (c > 7)
                raise_err(ERR_ILLEGALQTY);
            gfx_hcolor(c);
        }
        return;
    case T_PLOT: {
        int x = coord(39);
        expect(',');
        gfx_plot(x, coord(47));
        return;
    }
    case T_HLIN: {
        int x1 = coord(39), x2;
        expect(',');
        x2 = coord(39);
        expect(T_AT);
        gfx_hlin(x1, x2, coord(47));
        return;
    }
    case T_VLIN: {
        int y1 = coord(47), y2;
        expect(',');
        y2 = coord(47);
        expect(T_AT);
        gfx_vlin(y1, y2, coord(39));
        return;
    }
    case T_HPLOT: {
        if (eat(T_TO)) {
            int x = coord(279);
            expect(',');
            gfx_hplot_to(x, coord(191));
        } else {
            int x = coord(279);
            expect(',');
            gfx_hplot(x, coord(191));
        }
        while (eat(T_TO)) {
            int x = coord(279);
            expect(',');
            gfx_hplot_to(x, coord(191));
        }
        return;
    }
    case T_DRAW: case T_XDRAW: {
        /* Without AT, the shape starts wherever the last plot left the pen,
         * which is how a program walks a shape across the screen. */
        int n = (int)need_num();
        int x, y, scale;
        a2addr table = a2_word(ZP_SHAPE);

        if (eat(T_AT)) {
            x = coord(279);
            expect(',');
            y = coord(191);
        } else {
            x = y = -1;
        }
        scale = a2mem[ZP_SCALE];
        if (!shape_draw(table, n, x, y, a2mem[ZP_ROT], scale, t == T_XDRAW))
            raise_err(ERR_ILLEGALQTY);
        return;
    }

    case T_LOAD: case T_SAVE: {
        char path[128];
        int n = 0;
        while (*ip == ' ')
            ip++;
        /* The tokenizer kept this tail verbatim, so take all of it: a DOS
         * path may contain a colon, and none of it is tokenised. */
        while (*ip && n < (int)sizeof(path) - 1)
            path[n++] = (char)*ip++;
        while (n > 0 && path[n - 1] == ' ')
            n--;
        path[n] = '\0';
        if (!n)
            raise_err(ERR_SYNTAX);
        if (!(t == T_LOAD ? it_load(path) : it_save(path)))
            raise_err(ERR_FILENOTFOUND);
        return;
    }

    case T_DEL: {
        long from = read_lineno(), to = from;
        if (eat(T_MINUS) || eat(','))
            to = read_lineno();
        {
            a2addr p = a2_prog_first();
            while (p) {
                long n = a2_prog_lineno(p);
                a2addr nxt = a2_prog_next(p);
                if (n >= from && n <= to)
                    a2_prog_delete(n);
                p = (n >= from && n <= to) ? a2_prog_first() : nxt;
            }
        }
        return;
    }

    case T_AMP:
        /* A program's own machine code, which there is nothing to run. */
        skip_to_eos();
        return;
    }

    raise_err(ERR_SYNTAX);
}

/* ---------------------------------------------------------- error report */

static void report_error(int code)
{
    char buf[64];
    /* The reference always breaks the line before an error, even at column
     * zero, which is why a failed immediate command leaves the "]" on a line
     * of its own and a failure mid-program prints a blank line first. */
    scr_newline();
    /* DOS 3.3's own errors came out bare: "FILE NOT FOUND", no question
     * mark, no ERROR, no line. And an error, DOS's or the ROM's, took the
     * screen and keyboard back from any file they were pointed at. */
    dos_reset_modes();
    if (ERR_IS_DOS(code)) {
        scr_puts(err_message(code));
        scr_newline();
        return;
    }
    /* The ROM gives every message an " ERROR" suffix - "?SYNTAX ERROR",
     * "?OUT OF DATA ERROR IN 250". Only "?REENTER" (and "BREAK IN n",
     * reported elsewhere) go without it. */
    {
        const char *sfx = (code == ERR_REENTER || code == ERR_BREAK)
                              ? "" : " ERROR";
        if (running && cur_line)
            sprintf(buf, "?%s%s IN %ld", err_message(code), sfx,
                    a2_prog_lineno(cur_line));
        else
            sprintf(buf, "?%s%s", err_message(code), sfx);
    }
    scr_puts(buf);
    scr_newline();
}

/* Returns 1 when execution should resume at an ONERR handler. */
static int handle_error(int code)
{
    last_error = code;
    last_error_line = cur_line ? a2_prog_lineno(cur_line) : 0L;
    last_error_offset = 0;
    if (cur_line && stmt_ip) {
        const unsigned char *t = a2_prog_tokens(cur_line);
        if (stmt_ip >= t && stmt_ip < t + 512)
            last_error_offset = (int)(stmt_ip - t);
    }
    fn_depth = 0;
    eval_depth = 0;
    a2_npins = 0;
    a2_poke(ZP_ERRNUM, (unsigned char)code);
    a2_setword(ZP_ERRLIN, (a2addr)last_error_line);

    if (running && onerr_line && a2_peek(ZP_ONERRFLAG)) {
        a2addr handler = a2_prog_find(onerr_line);
        if (!handler) {
            report_error(ERR_UNDEFSTMT);
            running = 0;
            return 0;
        }
        /* The leak: trapping an error pushes a frame the ROM never pops, so
         * a program that traps in a loop eventually dies of OUT OF MEMORY.
         * CALL -3288 is the way out, which is what ONERRFIX.BAS shows. */
        if (bug_enabled[BUG_ONERR_LEAK]) {
            if (cstack_bytes + SZ_ONERR > CSTACK_BYTES) {
                report_error(ERR_OUTOFMEM);
                running = 0;
                return 0;
            }
            memset(&cstack[ncstack], 0, sizeof(cstack[0]));
            cstack[ncstack].kind = FRAME_ONERR;
            cstack[ncstack].bytes = SZ_ONERR;
            ncstack++;
            cstack_bytes += SZ_ONERR;
            leaked++;
        }
        cur_line = handler;
        ip = a2_prog_tokens(handler);
        jumped = 0;
        return 1;
    }

    report_error(code);
    running = 0;
    return 0;
}

/* ----------------------------------------------------------------- entry */

static void dos_raise(int code) { raise_err(code); }

/* A LOAD or RUN that came through the command channel is done between
 * statements, not inside the PRINT that asked for it. */
static char pending_path[160];
static void dos_program(const char *path, int run)
{
    strncpy(pending_path, path, sizeof(pending_path) - 1);
    pending_path[sizeof(pending_path) - 1] = '\0';
    pending_run = run ? 2 : 1;
}

static void do_pending(void)
{
    int kind = pending_run;
    if (!kind)
        return;
    pending_run = 0;
    if (!it_load(pending_path))
        raise_err(ERR_FILENOTFOUND);
    if (kind == 2) {
        a2addr start = a2_prog_first();
        pace_reset();
        a2_clear_vars();
        ncstack = cstack_bytes = leaked = 0;
        onerr_line = 0;
        a2_poke(ZP_ONERRFLAG, 0);
        data_restore();
        if (!start) { running = 0; ended = jumped = 1; return; }
        cur_line = start;
        ip = a2_prog_tokens(start);
        running = 1;
    } else {
        /* LOAD under a running program stops it, as it did. */
        running = 0;
        ended = 1;
    }
    jumped = 1;
}

void it_init(void)
{
    a2_init();
    scr_reset();
    gfx_reset();
    dos_init();
    dos_set_error_hook(dos_raise);
    dos_set_program_hook(dos_program);
    scr_set_filter(dos_filter);
    pending_run = 0;
    memset(fns, 0, sizeof(fns));
    ncstack = cstack_bytes = leaked = 0;
    cur_line = 0;
    running = quitting = 0;
    onerr_line = 0;
    last_error = ERR_NONE;
    last_error_line = 0;
    stopped_line = stopped_offset = 0;
    data_restore();
}

void it_line(const char *src)
{
    int len;

    while (*src == ' ')
        src++;
    if (!*src)
        return;

    /* POKE 214,255: every command typed is RUN. Protection schemes used
     * it, and so did programs that wanted to be unquittable. */
    if (a2mem[ZP_RUNFLAG] & 0x80)
        src = "RUN";

    /* Each line typed starts with the screen and keyboard back; and DOS
     * took its own commands straight off the prompt, no control-D needed. */
    dos_reset_modes();
    if (dos_is_command(src)) {
        int code = setjmp(err_jmp);
        if (code == 0)
            dos_command(src);
        else
            report_error(code);
        return;
    }

    /* A leading line number stores the line instead of running it. */
    if (isdigit((unsigned char)*src)) {
        char *end;
        long n = strtol(src, &end, 10);
        unsigned char toks[512];
        while (*end == ' ')
            end++;
        if (n < 0 || n > 63999) {
            scr_newline();
            scr_puts("?SYNTAX ERROR");
            scr_newline();
            return;
        }
        len = tok_tokenize(end, toks, (int)sizeof(toks),
                           bug_enabled[BUG_GREEDY_TOKENIZER]);
        if (len < 0) {
            scr_newline();
            scr_puts("?STRING TOO LONG");
            scr_newline();
            return;
        }
        stopped_line = 0;              /* nothing to CONT to any more */
        if (!a2_prog_insert(n, toks, len)) {
            scr_newline();
            scr_puts("?OUT OF MEMORY");
            scr_newline();
        }
        data_restore();
        return;
    }

    len = tok_tokenize(src, imm, (int)sizeof(imm),
                       bug_enabled[BUG_GREEDY_TOKENIZER]);
    if (len < 0) {
        scr_newline();
        scr_puts("?STRING TOO LONG");
        scr_newline();
        return;
    }

    cur_line = 0;
    ip = imm;
    jumped = 0;
    ended = 0;
    running = 0;

    for (;;) {
        int code = setjmp(err_jmp);
        if (code == 0) {
            exec_line();

            /* A jump taken inside an immediate line lands back in the same
             * buffer -- NEXT rewinding to just after its FOR -- and there is
             * no program line for the loop below to advance to, so it has to
             * be followed here. Without this, a loop typed at the prompt runs
             * exactly once, which is not what the machine did. */
            while (jumped && !ended && !running && !quitting && cur_line == 0) {
                jumped = 0;
                if (host_break()) {
                    scr_newline();
                    scr_puts("BREAK");
                    scr_newline();
                    break;
                }
                exec_line();
            }

            while (running && !quitting) {
                if (jumped) {
                    jumped = 0;
                } else {
                    cur_line = a2_prog_next(cur_line);
                    if (!cur_line) { running = 0; break; }
                    ip = a2_prog_tokens(cur_line);
                }
                if (host_break()) {
                    char buf[32];
                    scr_newline();
                    sprintf(buf, "BREAK IN %ld", a2_prog_lineno(cur_line));
                    scr_puts(buf);
                    scr_newline();
                    stopped_line = a2_prog_lineno(cur_line);
                    stopped_offset = 0;
                    running = 0;
                    break;
                }
                exec_line();
            }
            break;
        }
        if (!handle_error(code - 1))
            break;
    }
    running = 0;
}

int it_quitting(void) { return quitting; }

/* ------------------------------------------------------------- inspection */

int it_cstack_used(void)  { return cstack_bytes; }
int it_cstack_count(void) { return ncstack; }
int it_leaked_frames(void) { return leaked; }
int it_last_error(void)   { return last_error; }
long it_last_error_line(void) { return last_error_line; }
long it_current_line(void) { return cur_line ? a2_prog_lineno(cur_line) : 0L; }

int it_frame_info(int i, int *kind, char *label, long *value)
{
    if (i < 0 || i >= ncstack)
        return 0;
    *kind = cstack[i].kind;
    switch (cstack[i].kind) {
    case FRAME_FOR: {
        /* Recover the loop variable's name from its slot. */
        int j, n = a2_var_count();
        label[0] = '?'; label[1] = '\0';
        for (j = 0; j < n; j++) {
            char nm[3]; int ty; a2addr slot;
            if (a2_var_info(j, nm, &ty, &slot) && slot == cstack[i].var) {
                strcpy(label, nm);
                break;
            }
        }
        *value = (long)load_num(cstack[i].var);
        return 1;
    }
    case FRAME_GOSUB:
        strcpy(label, "");
        *value = cstack[i].line ? a2_prog_lineno(cstack[i].line) : 0L;
        return 1;
    default:
        strcpy(label, "leaked");
        *value = 0;
        return 1;
    }
}

/* ------------------------------------------------------------ load / save */

/* One line of a text file, ended by LF, CR or CR LF. Apple text files end
 * their lines with a bare CR, and a listing that has been through a modern
 * editor may end them with either, so all three are lines here. */
static int read_text_line(FILE *f, char *buf, int max)
{
    int n = 0, c;
    for (;;) {
        c = fgetc(f);
        if (c == EOF) {
            if (n == 0)
                return 0;
            break;
        }
        if (c == '\r') {
            int d = fgetc(f);
            if (d != '\n' && d != EOF)
                ungetc(d, f);
            break;
        }
        if (c == '\n')
            break;
        if (n < max - 1)
            buf[n++] = (char)c;
    }
    buf[n] = '\0';
    return 1;
}

static int store_line(const char *text)
{
    unsigned char toks[512];
    char *end;
    long n = strtol(text, &end, 10);
    int len;

    while (*end == ' ')
        end++;
    len = tok_tokenize(end, toks, (int)sizeof(toks),
                       bug_enabled[BUG_GREEDY_TOKENIZER]);
    if (len < 0)
        return 1;
    return a2_prog_insert(n, toks, len);
}

int it_load(const char *path)
{
    char line[512];
    char pending[1024];
    int have = 0;
    long last_n = -1;
    int last_end = 0;             /* column the last line number ended in */
    FILE *f = fopen(path, "r");
    if (!f)
        return 0;

    a2_new();
    memset(fns, 0, sizeof(fns));
    while (read_text_line(f, line, (int)sizeof(line))) {
        char *p = line, *end;
        int indent = 0;
        int continues;
        while (*p == ' ' || *p == '\t') {
            indent++;
            p++;
        }
        if (!*p)
            continue;
        /* A listing that went through a printer or a terminal has its long
         * lines wrapped, with the rest indented past where the line numbers
         * end. So an indented line is a continuation of the one before it
         * when it starts to the right of the last line number, or when it
         * has no number at all, or when what looks like one is not larger
         * than the last -- a program lists in ascending order, so "0 AND
         * Y2<9" after line 110 is the tail of 110, not line 0. Unindented
         * text with no number is a command that was in the file, and is
         * not part of the program. */
        if (!isdigit((unsigned char)*p))
            continues = indent > 0;
        else
            continues = have && (indent > last_end ||
                                 strtol(p, &end, 10) <= last_n);
        if (continues) {
            if (have)
                strncat(pending, p, sizeof(pending) - strlen(pending) - 1);
            continue;
        }
        if (!isdigit((unsigned char)*p))
            continue;
        if (have && !store_line(pending)) {
            fclose(f);
            return 0;
        }
        strncpy(pending, p, sizeof(pending) - 1);
        pending[sizeof(pending) - 1] = '\0';
        last_n = strtol(p, &end, 10);
        last_end = indent + (int)(end - p);
        have = 1;
    }
    if (have && !store_line(pending)) {
        fclose(f);
        return 0;
    }
    fclose(f);
    data_restore();
    return 1;
}

int it_save(const char *path)
{
    char buf[512];
    a2addr p;
    FILE *f = fopen(path, "w");
    if (!f)
        return 0;
    for (p = a2_prog_first(); p; p = a2_prog_next(p)) {
        /* Source form, so LOAD reproduces the same tokens byte for byte. */
        tok_detokenize_src(a2_prog_tokens(p), buf, (int)sizeof(buf));
        fprintf(f, "%ld %s\n", a2_prog_lineno(p), buf);
    }
    fclose(f);
    return 1;
}
