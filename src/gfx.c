#include "gfx.h"
#include "bugs.h"

#include <string.h>

/* The four switches, kept as the bits the hardware kept. mode is what they
 * add up to, recomputed whenever one changes. */
static int sw_text = 1, sw_mixed, sw_page2, sw_hires;
static int mode = GFX_TEXT;

/* The ROM's byte for each HCOLOR: which of seven columns it lights, and
 * bit 7 for the palette. */
static const unsigned char hcolor_byte[8] = {
    0x00, 0x2A, 0x55, 0x7F, 0x80, 0xAA, 0xD5, 0xFF
};

/* HCOLOR does not pick a colour so much as a bit pattern. The ROM keeps a
 * byte per colour and plots the bit that lands under x, which is why green
 * only lights odd columns and violet only even ones: a single dot of either
 * is invisible half the time, and that is the hardware being honest rather
 * than a bug. Bit 7 selects the palette pair (green/violet or orange/blue).
 *
 *   0 black1 $00   1 green  $2A   2 violet $55   3 white1 $7F
 *   4 black2 $80   5 orange $AA   6 blue   $D5   7 white2 $FF
 */
/* The hi-res cursor, where the ROM kept it: the address of the row's first
 * byte, which byte of the row, which bit of the byte (with bit 7 always
 * along for the ride), and the colour byte as it applies to that byte. All
 * of hi-res -- HPLOT, HPLOT TO, DRAW, XDRAW -- moves this one cursor, so
 * they carry on from each other the way they did, and machine code that
 * reads or sets it sees what it would have seen. */
#define ZP_GBAS   0x26
#define ZP_HMASK  0x30
#define ZP_HX     0xE0            /* and $E1: where HPLOT last said */
#define ZP_HY     0xE2
#define ZP_HNDX   0xE5

/* Seven pixels to a byte puts the parity of a column out of step with the
 * parity of its bit on every other byte, so a colour that is alternate dots
 * has to be flipped from one byte to the next. The solid ones do not. */
static void color_shift(void)
{
    unsigned char c = a2mem[ZP_HCOLOR1];
    if ((unsigned char)((c << 1) - 0xC0) & 0x80)
        a2mem[ZP_HCOLOR1] = (unsigned char)(c ^ 0x7F);
}

/* Apple's palette, near enough. 0..15 lo-res, 16..21 hi-res. */
const unsigned char gfx_palette[PAL_SIZE][3] = {
    {   0,   0,   0 }, { 227,  30,  96 }, {  96,  78, 189 }, { 255,  68, 253 },
    {   0, 163,  96 }, { 156, 156, 156 }, {  20, 207, 253 }, { 208, 195, 255 },
    {  96, 114,   3 }, { 255, 106,  60 }, { 156, 156, 156 }, { 255, 160, 208 },
    {  20, 245,  60 }, { 208, 221, 141 }, { 114, 255, 208 }, { 255, 255, 255 },
    /* hi-res: black, green, violet, white, orange, blue */
    {   0,   0,   0 }, {  20, 245,  60 }, { 255,  68, 253 }, { 255, 255, 255 },
    { 255, 106,  60 }, {  20, 207, 253 }
};

static gfx_hook change_hook;

void gfx_on_change(gfx_hook h) { change_hook = h; }

/* Tell the display one byte of page memory moved. Plotting a pixel is one
 * call; clearing a screen reports itself as a mode change instead. */
static void gfx_touch(a2addr a)
{
    if (change_hook)
        change_hook(a);
}

/* What the four switches add up to. Text wins over everything; otherwise
 * the hi-res switch picks the page kind. */
static void settle(void)
{
    mode = sw_text ? GFX_TEXT : (sw_hires ? GFX_HIRES : GFX_LORES);
}

void gfx_reset(void)
{
    sw_text = 1;
    sw_mixed = 0;
    sw_page2 = 0;
    sw_hires = 0;
    settle();
    a2mem[ZP_COLOR] = 0;
    a2mem[ZP_HCOLOR] = hcolor_byte[3];
    a2mem[ZP_HPAG] = HIRES_PAGE1 >> 8;
}

int gfx_mode(void) { return mode; }
int gfx_mixed(void) { return sw_mixed; }
int gfx_get_color(void) { return a2mem[ZP_COLOR] & 15; }

int gfx_get_hcolor(void)
{
    int i;
    for (i = 0; i < 8; i++)
        if (hcolor_byte[i] == a2mem[ZP_HCOLOR])
            return i;
    return -1;                          /* something POKEd, not an HCOLOR */
}

/* HPLOT draws on the page whose high byte is at $E6: $20 or $40 after HGR
 * or HGR2, or whatever POKE 230 put there. */
a2addr gfx_hpage(void) { return (a2addr)a2mem[ZP_HPAG] << 8; }
a2addr gfx_disp_hpage(void) { return sw_page2 ? HIRES_PAGE2 : HIRES_PAGE1; }

void gfx_notify(a2addr changed) { gfx_touch(changed); }

/* Is this one of the video switches at $C050-$C057? PEEK and POKE ask
 * before touching memory, because these are not memory. */
int gfx_is_softswitch(a2addr a)
{
    return a >= SW_TEXTOFF && a <= SW_HIRES;
}

/* Flip one switch, as any access to its address did on the machine. */
void gfx_softswitch(a2addr a)
{
    int was_mode = mode, was_mixed = sw_mixed, was_page = sw_page2;

    switch (a) {
    case SW_TEXTOFF: sw_text = 0;  break;
    case SW_TEXTON:  sw_text = 1;  break;
    case SW_MIXOFF:  sw_mixed = 0; break;
    case SW_MIXON:   sw_mixed = 1; break;
    case SW_PAGE1:   sw_page2 = 0; break;
    case SW_PAGE2:   sw_page2 = 1; break;
    case SW_LORES:   sw_hires = 0; break;
    case SW_HIRES:   sw_hires = 1; break;
    default: return;
    }
    settle();
    /* Anything that changes what is on the display is a full repaint; the
     * display cannot know which of its pixels a switch just moved. */
    if (mode != was_mode || sw_mixed != was_mixed || sw_page2 != was_page)
        gfx_touch(0);
}

int gfx_hscrn(int x, int y)
{
    a2addr a;
    if (x < 0 || x >= 280 || y < 0 || y >= 192)
        return 0;
    a = gfx_hires_row(gfx_hpage(), y) + x / 7;
    return (a2mem[a] >> (x % 7)) & 1;
}

a2addr gfx_text_row(int row)
{
    return (a2addr)(LORES_PAGE1 + (row & 7) * 0x80 + (row >> 3) * 0x28);
}

a2addr gfx_hires_row(a2addr page, int y)
{
    return (a2addr)(page + (y & 7) * 0x400 + ((y >> 3) & 7) * 0x80 + (y >> 6) * 0x28);
}

static void clear_lores(void)
{
    int row;
    /* GR clears the top 40 rows of pixels and leaves the bottom four text
     * lines alone, which is why programs print prompts under the picture. */
    for (row = 0; row < 20; row++)
        memset(&a2mem[gfx_text_row(row)], 0, 40);
}

/* --- the text page -------------------------------------------------------
 * Same memory as lo-res, which is why GR then TEXT shows the picture as
 * inverse letters and why PLOT over a line of text corrupts it. Both are
 * the machine, not us. */

/* Store one character byte in the page and tell the display. */
void gfx_text_put(int row, int col, unsigned char b)
{
    a2addr a;
    if (row < 0 || row >= 24 || col < 0 || col >= 40)
        return;
    a = gfx_text_row(row) + col;
    a2mem[a] = b;
    gfx_touch(a);
}

unsigned char gfx_text_get(int row, int col)
{
    if (row < 0 || row >= 24 || col < 0 || col >= 40)
        return TEXT_BLANK;
    return a2mem[gfx_text_row(row) + col];
}

/* HOME over the text window: rows top..23 to blanks. */
/* Clip a window to the page. */
static void window_clip(int *top, int *bottom, int *left, int *width)
{
    if (*top < 0) *top = 0;
    if (*bottom > 24) *bottom = 24;
    if (*left < 0) *left = 0;
    if (*left > 39) *left = 39;
    if (*left + *width > 40) *width = 40 - *left;
    if (*width < 0) *width = 0;
}

void gfx_text_clear(int top, int bottom, int left, int width)
{
    int row;
    window_clip(&top, &bottom, &left, &width);
    /* Only the window's cells: the eight-byte holes between rows are not
     * on the screen and programs used them for their own storage, and a
     * status line outside the window is exactly what POKE 34 protects. */
    for (row = top; row < bottom; row++)
        memset(&a2mem[gfx_text_row(row) + left], TEXT_BLANK, (size_t)width);
    gfx_touch(0);
}

/* Scroll the text window: rows top..23 move up one, and the bottom row is
 * blanked. The picture scrolls with it when the window covers it, because
 * it is the same memory. */
void gfx_text_scroll(int top, int bottom, int left, int width)
{
    int row;
    window_clip(&top, &bottom, &left, &width);
    for (row = top; row + 1 < bottom; row++)
        memcpy(&a2mem[gfx_text_row(row) + left],
               &a2mem[gfx_text_row(row + 1) + left], (size_t)width);
    if (bottom > top)
        memset(&a2mem[gfx_text_row(bottom - 1) + left], TEXT_BLANK, (size_t)width);
    gfx_touch(0);
}

void gfx_text_fill(int row, int col0, int col1)
{
    if (row < 0 || row >= 24)
        return;
    if (col0 < 0) col0 = 0;
    if (col1 > 39) col1 = 39;
    if (col1 < col0)
        return;
    memset(&a2mem[gfx_text_row(row) + col0], TEXT_BLANK, (size_t)(col1 - col0 + 1));
    gfx_touch(0);
}

/* $F3F6: the colour byte at $1C over the whole 8K, flipping as it goes. The
 * holes between rows go too: programs that hid things there lost them. */
static void fill_hires(void)
{
    a2addr page = gfx_hpage(), i;
    for (i = 0; i < 0x2000; i++) {
        if (page + i < 0xC000)
            a2mem[page + i] = a2mem[ZP_HCOLOR1];
        color_shift();
    }
    gfx_touch(0);
}

/* The statements are the switches the ROM flipped for each, plus a clear.
 * GR and HGR are mixed -- four lines of text stay under the picture -- and
 * HGR2 is the whole screen, on page 2. TEXT flips one switch and nothing
 * else, so a later GR finds mixed mode still set. */
void gfx_gr(void)
{
    sw_text = 0; sw_mixed = 1; sw_page2 = 0; sw_hires = 0;
    settle();
    a2mem[ZP_COLOR] = 0;
    clear_lores();
    gfx_touch(0);
}

/* CALL -1998 ($F832): every lo-res block black, text lines included. */
void gfx_clrscr(void)
{
    int row;
    for (row = 0; row < 24; row++)
        memset(&a2mem[gfx_text_row(row)], 0, 40);
    gfx_touch(0);
}

/* CALL -1994 ($F836): the top forty rows, which GR itself does. */
void gfx_clrtop(void)
{
    clear_lores();
    gfx_touch(0);
}

void gfx_text(void)
{
    sw_text = 1;
    settle();
    gfx_touch(0);
}

void gfx_hgr(void)
{
    sw_text = 0; sw_mixed = 1; sw_page2 = 0; sw_hires = 1;
    settle();
    a2mem[ZP_HPAG] = HIRES_PAGE1 >> 8;
    gfx_hclr();
}

void gfx_hgr2(void)
{
    sw_text = 0; sw_mixed = 0; sw_page2 = 1; sw_hires = 1;
    settle();
    a2mem[ZP_HPAG] = HIRES_PAGE2 >> 8;
    gfx_hclr();
}

/* CALL 62450 ($F3F2): the page HPLOT draws on, to black. */
void gfx_hclr(void)
{
    a2mem[ZP_HCOLOR1] = 0;
    fill_hires();
}

/* CALL 62454 ($F3F6): the same page filled with the colour byte at $1C,
 * which is the colour of the last HPLOT, not of the last HCOLOR= -- the
 * ROM's BKGND read the byte its plotter had aligned, and a program that
 * set HCOLOR and called it without plotting got the previous colour. The
 * genuine ROM says so; see tools/diff/corpus/zp.bas. */
void gfx_bkgnd(void) { fill_hires(); }

/* The ROM stores the colour in both nibbles, so a POKE 48 can give the
 * odd and even rows different colours, which PLOT then honours. */
void gfx_color(int c)  { a2mem[ZP_COLOR] = (unsigned char)((c & 15) * 17); }
void gfx_hcolor(int c) { a2mem[ZP_HCOLOR] = hcolor_byte[c & 7]; }

void gfx_plot(int x, int y)
{
    a2addr a = gfx_text_row(y >> 1) + x;
    unsigned char b = a2mem[a];
    if (y & 1)
        b = (unsigned char)((b & 0x0F) | (a2mem[ZP_COLOR] & 0xF0));
    else
        b = (unsigned char)((b & 0xF0) | (a2mem[ZP_COLOR] & 0x0F));
    a2mem[a] = b;
    gfx_touch(a);
}

void gfx_hlin(int x1, int x2, int y)
{
    int x;
    if (x1 > x2) { int t = x1; x1 = x2; x2 = t; }
    for (x = x1; x <= x2; x++)
        gfx_plot(x, y);
}

void gfx_vlin(int y1, int y2, int x)
{
    int y;
    if (y1 > y2) { int t = y1; y1 = y2; y2 = t; }
    for (y = y1; y <= y2; y++)
        gfx_plot(x, y);
}

int gfx_scrn(int x, int y)
{
    unsigned char b = a2mem[gfx_text_row(y >> 1) + x];
    return (y & 1) ? (b >> 4) : (b & 0x0F);
}

/* Put the cursor at x, y. $F411. */
void gfx_hposn(int x, int y)
{
    a2_setword(ZP_GBAS, gfx_hires_row(gfx_hpage(), y));
    a2mem[ZP_HX] = (unsigned char)(x & 0xFF);
    a2mem[ZP_HX + 1] = (unsigned char)(x >> 8);
    a2mem[ZP_HY] = (unsigned char)y;
    a2mem[ZP_HNDX] = (unsigned char)(x / 7);
    a2mem[ZP_HMASK] = (unsigned char)(0x80 | (1 << (x % 7)));
    a2mem[ZP_HCOLOR1] = a2mem[ZP_HCOLOR];
    if ((x / 7) & 1)
        color_shift();
}

/* The byte the cursor is in. */
static a2addr hbyte(void) { return (a2_word(ZP_GBAS) + a2mem[ZP_HNDX]) & 0xFFFF; }

/* Give the bit under the cursor its colour, and the byte its bit 7, which
 * is why one orange dot recolours the six pixels beside it. A dot of green
 * at an even x lights nothing at all: that is the hardware, not a bug, and
 * it is why hi-res art is full of strokes two pixels wide. */
static void hdot(void)
{
    a2addr a = hbyte();
    unsigned char flip;
    if (a >= 0xC000)
        return;
    flip = (unsigned char)((a2mem[a] ^ a2mem[ZP_HCOLOR1]) & a2mem[ZP_HMASK]);
    if (flip) {
        a2mem[a] ^= flip;
        gfx_touch(a);
    }
}

/* One dot up, right, down or left: 0 to 3, as shapes number them. Off one
 * edge is on at the other. */
void gfx_hmove(int dir)
{
    if (dir & 1) {
        int bit = a2mem[ZP_HMASK] & 0x7F, col = a2mem[ZP_HNDX];
        if (dir == 1) {
            bit = (bit << 1) & 0x7F;
            if (!bit) {
                bit = 1;
                col = col + 1 >= 40 ? 0 : col + 1;
                color_shift();
            }
        } else {
            bit >>= 1;
            if (!bit) {
                bit = 0x40;
                col = col ? col - 1 : 39;
                color_shift();
            }
        }
        a2mem[ZP_HMASK] = (unsigned char)(0x80 | bit);
        a2mem[ZP_HNDX] = (unsigned char)col;
    } else {
        a2addr base = a2_word(ZP_GBAS);
        int y = (int)((base >> 10) & 7) | (int)(((base >> 7) & 7) << 3) |
                (int)(((base >> 5) & 3) << 6);
        if (dir == 0)
            y = y ? y - 1 : 191;
        else
            y = y >= 191 ? 0 : y + 1;
        a2_setword(ZP_GBAS, gfx_hires_row(base & 0xE000, y));
    }
}

/* One dot of a shape. The collision counter goes up when DRAW finds a dot
 * already its colour, and when XDRAW lights one that was dark. */
void gfx_hshape_dot(int xor_mode)
{
    a2addr a = hbyte();
    unsigned char m = a2mem[ZP_HMASK], b = a2mem[a];
    if (xor_mode) {
        if (!(b & m & 0x7F))
            a2mem[ZP_COLLISION]++;
        if (a < 0xC000)
            a2mem[a] = (unsigned char)(b ^ (m & 0x7F));
        gfx_touch(a);
    } else {
        if (!((b ^ a2mem[ZP_HCOLOR1]) & m))
            a2mem[ZP_COLLISION]++;
        hdot();
    }
}

void gfx_hplot(int x, int y)
{
    gfx_hposn(x, y);
    hdot();
}

/* $F53A. Not Bresenham: every step goes along or down, never both, so a
 * diagonal is a staircase with solid corners, dx + dy + 1 dots in all. The
 * colour is the last HPLOT's: an HCOLOR= in between waits for the next one
 * that says where to start. */
void gfx_hplot_to(int x, int y)
{
    int dx = x - (int)a2_word(ZP_HX), dy = y - (int)a2mem[ZP_HY];
    int along = dx < 0 ? 3 : 1, down = dy < 0 ? 0 : 2;
    int n, err;
    a2addr dirty = 0;

    if (dx < 0) dx = -dx;
    if (dy < 0) dy = -dy;
    a2mem[ZP_HX] = (unsigned char)(x & 0xFF);
    a2mem[ZP_HX + 1] = (unsigned char)(x >> 8);
    a2mem[ZP_HY] = (unsigned char)y;

    err = dx - dy;
    for (n = dx + dy; ; n--) {
        /* The display hears about each byte once, when the line is done with
         * it, not about every dot: repainting is most of what a line costs. */
        a2addr a = hbyte();
        unsigned char flip = (unsigned char)((a2mem[a] ^ a2mem[ZP_HCOLOR1]) &
                                             a2mem[ZP_HMASK]);
        if (dirty && dirty != a) {
            gfx_touch(dirty);
            dirty = 0;
        }
        if (flip && a < 0xC000) {
            a2mem[a] ^= flip;
            dirty = a;
        }
        if (n <= 0)
            break;
        if (err >= 0) {
            gfx_hmove(along);
            err -= dy;
        } else {
            gfx_hmove(down);
            err += dx;
        }
    }
    if (dirty)
        gfx_touch(dirty);
}

/* $F5CB: read the cursor back into the coordinates. */
void gfx_hfind(void)
{
    a2addr base = a2_word(ZP_GBAS);
    int m = a2mem[ZP_HMASK] & 0x7F, x = a2mem[ZP_HNDX] * 7;
    while (m > 1) { m >>= 1; x++; }
    a2_setword(ZP_HX, (a2addr)x);
    a2mem[ZP_HY] = (unsigned char)(((base >> 10) & 7) | (((base >> 7) & 7) << 3) |
                                   (((base >> 5) & 3) << 6));
}

int gfx_hires_locate(a2addr a, int *y, int *col)
{
    /* The page on the display, not the one being drawn on: a program that
     * draws on page 1 while showing page 2 is showing you nothing yet. */
    a2addr page = gfx_disp_hpage();
    unsigned int o, low;

    if (a < page || a >= page + 0x2000)
        return 0;
    o = (unsigned int)(a - page);
    low = (o & 0x7F) / 0x28;
    *col = (int)((o & 0x7F) % 0x28);
    if (low > 2 || *col >= 40)
        return 0;                      /* a hole in the layout, not a pixel */
    *y = (int)((o >> 10) | (((o & 0x3FF) >> 7) << 3) | (low << 6));
    return (*y < 192);
}

int gfx_lores_locate(a2addr a, int *row, int *col)
{
    unsigned int o, low;

    if (a < LORES_PAGE1 || a >= LORES_PAGE1 + 0x400)
        return 0;
    o = (unsigned int)(a - LORES_PAGE1);
    low = (o & 0x7F) / 0x28;
    *col = (int)((o & 0x7F) % 0x28);
    if (low > 2 || *col >= 40)
        return 0;
    *row = (int)((o >> 7) | (low << 3));
    return (*row < 24);
}
