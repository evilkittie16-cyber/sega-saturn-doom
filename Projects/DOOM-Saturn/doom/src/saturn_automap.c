/* saturn_automap.c — the automap (Z button).
 *
 * d32xr's am_main.c draws into the 32X framebuffer and relies on the
 * software renderer marking lines ML_MAPPED; neither exists here. This is
 * a small vanilla-style replacement:
 *  - the HW renderer stamps every subsector it draws into saturn_am_seen[]
 *    (HW_RenderSubsector_Body, both CPUs, one uncached byte store each);
 *  - when the map is drawn, newly seen subsectors turn their segs'
 *    linedefs ML_MAPPED, and every ML_MAPPED line is drawn in vanilla's
 *    colours (one-sided red, floor step brown, ceiling step yellow,
 *    secret doors as walls, ML_DONTDRAW hidden); the computer map power
 *    (pw_allmap) adds the unseen lines in grey;
 *  - north-up, centred on the player, white player arrow; X / Y zoom out
 *    / in while the map is up (the weapon-change buttons are masked).
 * While the map is up the 3D view is not rendered at all: the frame is a
 * 2D NBG0 page (Saturn_Vdp1_Enter2D, like the pause menu) and the game
 * keeps running underneath, as in vanilla.
 */
#include "saturn.h"
#include "saturn_vgl.h"
#include "r_local.h"

#define AM_MAXSUB    2048
#define AM_W         320

#define AM_WALL      176        /* REDS    */
#define AM_FDIFF     64         /* BROWNS  */
#define AM_CDIFF     231        /* YELLOWS */
#define AM_ALLMAP    99         /* GRAYS+3 */
#define AM_PLAYER    4          /* white   */

int saturn_automap = 0;                     /* 1 = map up */
int saturn_am_reveal = 0;                   /* pause-menu cheat: draw every line */
uint8_t saturn_am_seen[AM_MAXSUB];          /* 1 = drawn by the renderer (saturn_hw_render.c) */
static int     am_scale_sh = 3;             /* map units >> sh = pixels... see am_px */
static int     am_zoom = 2;                 /* 0..5: scale = 1/(2^(zoom+1)) */

#define AM_SEEN_UNCACHED ((volatile uint8_t *)((uintptr_t)saturn_am_seen | 0x20000000u))

/* New level: nothing seen, map down. */
void Saturn_AM_LevelStart(void)
{
    int i;
    for (i = 0; i < AM_MAXSUB; i++)
        AM_SEEN_UNCACHED[i] = 0;
    saturn_automap = 0;
}

static void am_restore_view(void)
{
    extern int  saturn_view_latch;
    extern void Saturn_HW_ForceSkyRepaint(void);
    Saturn_ClearRect(0, 0, AM_W, 168, 0xF7);
    saturn_view_latch = 2;                  /* recopy the view rows twice */
    Saturn_HW_ForceSkyRepaint();
}

/* Z pressed (Saturn_G_Ticker, not paused). */
void Saturn_AM_Toggle(void)
{
    saturn_automap = !saturn_automap;
    if (!saturn_automap)
        am_restore_view();
}

/* X / Y zoom; returns the buttons the game must not see this tic. */
int Saturn_AM_Ticker(int edges)
{
    if (!saturn_automap)
        return 0;
    if ((edges & BT_PWEAPN) && am_zoom < 5)
        am_zoom++;
    if ((edges & BT_NWEAPN) && am_zoom > 0)
        am_zoom--;
    return BT_PWEAPN | BT_NWEAPN;
}

/* ---- drawing ---- */
static byte *am_fb;
static int   am_h;                          /* view rows the map owns */

static void am_line(int x0, int y0, int x1, int y1, byte c)
{
    int dx, dy, sx, sy, err, e2;
    int code0, code1;

    /* Cohen-Sutherland against [0,AM_W) x [0,am_h) */
    for (;;)
    {
        code0 = (x0 < 0) | ((x0 >= AM_W) << 1) | ((y0 < 0) << 2) | ((y0 >= am_h) << 3);
        code1 = (x1 < 0) | ((x1 >= AM_W) << 1) | ((y1 < 0) << 2) | ((y1 >= am_h) << 3);
        if (!(code0 | code1))
            break;
        if (code0 & code1)
            return;
        {
            int  code = code0 ? code0 : code1;
            int  x = 0, y = 0;
            if (code & 8)      { y = am_h - 1; x = x0 + (int)((long long)(x1 - x0) * (y - y0) / (y1 - y0)); }
            else if (code & 4) { y = 0;        x = x0 + (int)((long long)(x1 - x0) * (y - y0) / (y1 - y0)); }
            else if (code & 2) { x = AM_W - 1; y = y0 + (int)((long long)(y1 - y0) * (x - x0) / (x1 - x0)); }
            else               { x = 0;        y = y0 + (int)((long long)(y1 - y0) * (x - x0) / (x1 - x0)); }
            if (code == code0) { x0 = x; y0 = y; }
            else               { x1 = x; y1 = y; }
        }
    }

    dx = x1 > x0 ? x1 - x0 : x0 - x1;
    dy = y1 > y0 ? y0 - y1 : y1 - y0;       /* -|dy| */
    sx = x0 < x1 ? 1 : -1;
    sy = y0 < y1 ? AM_W : -AM_W;
    err = dx + dy;
    {
        /* both ends are inside after clipping; this Bresenham form may step
         * x and y in one iteration, so max(dx, |dy|) iterations reach
         * (x1,y1) exactly - and the count bounds the loop regardless */
        byte *p = am_fb + y0 * AM_W + x0;
        int   n = dx > -dy ? dx : -dy;
        for (;;)
        {
            *p = c;
            if (n-- <= 0)
                break;
            e2 = 2 * err;
            if (e2 >= dy) { err += dy; p += sx; }
            if (e2 <= dx) { err += dx; p += sy; }
        }
    }
}

/* map units -> screen, centred on (cx, cy) */
static int am_cx, am_cy, am_sh;
#define AM_SX(x) (AM_W / 2 + (((x) - am_cx) >> am_sh))
#define AM_SY(y) (am_h / 2 - (((y) - am_cy) >> am_sh))

static void am_mline(int x0, int y0, int x1, int y1, byte c)
{
    am_line(AM_SX(x0), AM_SY(y0), AM_SX(x1), AM_SY(y1), c);
}

/* vanilla player arrow (8 x 8 units scaled with the map), rotated */
static void am_player(const mobj_t *mo)
{
    static const signed char arrow[7][4] = {
        { -8,  0,  8,  0 }, {  8,  0,  4,  2 }, {  8,  0,  4, -2 },
        { -8,  0, -10, 2 }, { -8,  0, -10, -2 }, { -5,  0, -7,  2 },
        { -5,  0, -7, -2 }
    };
    int     i, px = mo->x >> FRACBITS, py = mo->y >> FRACBITS;
    angle_t a = mo->angle;
    fixed_t c = finecosine(a >> ANGLETOFINESHIFT);
    fixed_t s = finesine(a >> ANGLETOFINESHIFT);
    int     k = 1 << (am_sh > 2 ? am_sh - 2 : 0);   /* arrow grows when zoomed out */

    for (i = 0; i < 7; i++)
    {
        int ax = arrow[i][0] * k, ay = arrow[i][1] * k;
        int bx = arrow[i][2] * k, by = arrow[i][3] * k;
        int x0 = px + ((ax * c - ay * s) >> FRACBITS);
        int y0 = py + ((ax * s + ay * c) >> FRACBITS);
        int x1 = px + ((bx * c - by * s) >> FRACBITS);
        int y1 = py + ((bx * s + by * c) >> FRACBITS);
        am_mline(x0, y0, x1, y1, AM_PLAYER);
    }
}

void Saturn_AM_Drawer(void)
{
    extern byte *I_VideoBuffer;
    extern void  Saturn_HUD_PrintMessage2D(void);
    player_t *p = &players[consoleplayer];
    int       i, allmap;

    am_fb = I_VideoBuffer;
    am_h  = 168;
    Saturn_ClearRect(0, 0, AM_W, am_h, 0);
    if (!p->mo || !lines || !vertexes)
        return;

    /* newly seen subsectors -> their linedefs are mapped */
    {
        int n = numsubsectors < AM_MAXSUB ? numsubsectors : AM_MAXSUB;
        for (i = 0; i < n; i++)
        {
            if (AM_SEEN_UNCACHED[i] == 1)
            {
                subsector_t *ss = &subsectors[i];
                int k, cnt = SSEC_NUMLINES(ss);
                const seg_t *sg = &segs[ss->firstline];
                for (k = 0; k < cnt; k++, sg++)
                {
                    int ld = SEG_UNPACK_LINEDEF(sg);
                    if ((unsigned)ld < (unsigned)numlines)
                        lines[ld].flags |= ML_MAPPED;
                }
                AM_SEEN_UNCACHED[i] = 2;
            }
        }
    }

    am_cx = p->mo->x >> FRACBITS;
    am_cy = p->mo->y >> FRACBITS;
    am_sh = am_zoom + 1;
    (void)am_scale_sh;
    allmap = p->powers[pw_allmap] != 0 || saturn_am_reveal;

    for (i = 0; i < numlines; i++)
    {
        const line_t      *l  = &lines[i];
        const mapvertex_t *v1 = &vertexes[l->v1];
        const mapvertex_t *v2 = &vertexes[l->v2];
        byte               c;

        if (l->flags & ML_DONTDRAW)
            continue;
        if (!(l->flags & ML_MAPPED))
        {
            if (!allmap)
                continue;
            c = AM_ALLMAP;
        }
        else if (l->sidenum[1] < 0 || (l->flags & ML_SECRET))
            c = AM_WALL;
        else
        {
            const sector_t *f = LD_FRONTSECTOR(l);
            const sector_t *b = LD_BACKSECTOR(l);
            if (f->floorheight != b->floorheight)
                c = AM_FDIFF;
            else if (f->ceilingheight != b->ceilingheight)
                c = AM_CDIFF;
            else
                continue;               /* vanilla: same heights not drawn */
        }
        am_mline(v1->x, v1->y, v2->x, v2->y, c);
    }
    am_player(p->mo);

    /* level name, bottom-left (vanilla HU title) */
    {
        char t[6] = "E1M1";
        t[1] = (char)('0' + saturn_episode);
        t[3] = (char)('0' + saturn_map);
        Saturn_Print(2, am_h - 10, t);
    }
    Saturn_HUD_PrintMessage2D();
}
