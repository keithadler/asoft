#include "shape.h"
#include "gfx.h"

/* ROT= turns a shape by an angle, 64 to the circle, and the way it does so
 * is why shapes at odd angles look the way they do. A dot can only move
 * along or down, so each vector is walked as two: one the way it points and
 * one a quarter turn on from that, each taking a step whenever its running
 * total carries. The totals grow by the cosine and the sine of the angle
 * past the last quadrant. At ROT=0 the first carries every time and the
 * second never, and the shape comes out exact. */
static const unsigned char cosine[17] = {
    255, 254, 250, 244, 236, 225, 212, 197, 180,
    161, 141, 120, 97, 73, 49, 24, 255
};

static void move(int v, int turn, int xor_mode)
{
    if (v & 4)
        gfx_hshape_dot(xor_mode);
    gfx_hmove((v + turn) & 3);
}

void shape_draw_at(a2addr p, int rot, int scale, int xor_mode)
{
    int turn = (rot >> 4) & 15;
    int along = cosine[rot & 15] + 1;
    int across = (cosine[16 - (rot & 15)] + 1) & 0xFF;
    long bytes = 0;

    if (scale <= 0)
        scale = 256;
    a2mem[ZP_COLLISION] = 0;

    do {
        /* Three moves to a byte: two that can plot, and what is left of the
         * byte for a third that cannot. A byte is finished when nothing but
         * zeros remains of it, so a move up without plotting cannot be the
         * last thing in one. A zero byte ends the shape, unless it is the
         * first. */
        int v = a2mem[p & 0xFFFF];
        do {
            int a = 0x80, b = 0x80, i;
            for (i = 0; i < scale; i++) {
                a += along;
                if (a > 0xFF) { a &= 0xFF; move(v, turn, xor_mode); }
                b += across;
                if (b > 0xFF) { b &= 0xFF; move(v, turn + 1, xor_mode); }
            }
            v >>= 3;
        } while (v);
        p++;
        /* A table with no end would have drawn for ever. */
    } while (a2mem[p & 0xFFFF] && ++bytes < 0x10000L);
}

int shape_draw(a2addr table, int n, int x, int y, int rot, int scale, int xor_mode)
{
    a2addr at;

    if (n < 1 || n > a2mem[table])
        return 0;
    at = (table + (a2addr)n * 2) & 0xFFFF;
    if (x >= 0)
        gfx_hposn(x, y);
    shape_draw_at((table + a2_word(at)) & 0xFFFF, rot, scale, xor_mode);
    return 1;
}
