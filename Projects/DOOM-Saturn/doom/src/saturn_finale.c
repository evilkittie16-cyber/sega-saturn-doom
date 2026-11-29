/* saturn_finale.c - end-of-episode text screen (vanilla f_finale.c, Doom 1).
 *
 * 2026-11-29. After the E1M8 intermission: the episode text types out in
 * the red HU font over the tiled FLOOR4_8 flat while D_VICTOR plays
 * (vanilla F_StartFinale / F_TextWrite: TEXTSPEED 3 tics per character,
 * text origin (10,10), 11-pixel lines, TEXTWAIT 250 tics after the last
 * character). Then the end picture: HELP2 (order info) in the shareware
 * WAD, CREDIT in a registered/Ultimate WAD - vanilla F_Drawer stage 1.
 *
 * Saturn controls: START/A/B during the text shows the rest of it at once
 * (vanilla has no skip; a convenience), a press after the text - or the
 * vanilla TEXTWAIT timeout - goes to the picture, and a press on the
 * picture returns to the title.
 *
 * Only episode 1 has its text here so far; Saturn_Finale_Has() tells the
 * intermission whether to hand over to this screen.
 */
#include "doomdef.h"
#include "i_video.h"
#include "saturn.h"
#include "saturn_vgl.h"

extern void  saturn_iwad_fill_pump(void);
extern void *Saturn_CachePatchBig(const char *name);
extern int   Saturn_Music_PlayByName(const char *name, int looping);
extern volatile unsigned int saturn_vbl_count;

#define TEXTSPEED   3
#define TEXTWAIT    250

static const char e1text[] =
    "Once you beat the big badasses and\n"
    "clean out the moon base you're supposed\n"
    "to win, aren't you? Aren't you? Where's\n"
    "your fat reward and ticket home? What\n"
    "the hell is this? It's not supposed to\n"
    "end this way!\n"
    "\n"
    "It stinks like rotten meat, but looks\n"
    "like the lost Deimos base.  Looks like\n"
    "you're stuck on The Shores of Hell.\n"
    "The only way out is through.\n"
    "\n"
    "To continue the DOOM experience, play\n"
    "The Shores of Hell and its amazing\n"
    "sequel, Inferno!\n";

int Saturn_Finale_Has(int episode)
{
    return episode == 1;
}

/* tile a 64x64 flat over the 320x200 view (vanilla F_TextWrite) */
static void draw_flat_bg(const byte *flat)
{
    int y, x;
    for (y = 0; y < DOOM_SCREENHEIGHT; y++)
    {
        byte       *d   = I_VideoBuffer + y * DOOM_SCREENWIDTH;
        const byte *row = flat + ((y & 63) << 6);
        for (x = 0; x < DOOM_SCREENWIDTH; x++)
            d[x] = row[x & 63];
    }
}

static const void *glyph_for(unsigned char c)
{
    static const void *cache[64];
    static int         tried[64];
    char nm[9];
    int  i;

    if (c >= 'a' && c <= 'z')
        c -= 32;
    if (c < 33 || c > 95)
        return 0;
    i = c - 33;
    if (!tried[i])
    {
        nm[0] = 'S'; nm[1] = 'T'; nm[2] = 'C'; nm[3] = 'F'; nm[4] = 'N';
        nm[5] = (char)('0' + c / 100);
        nm[6] = (char)('0' + (c / 10) % 10);
        nm[7] = (char)('0' + c % 10);
        nm[8] = 0;
        cache[i] = Saturn_CachePatch(nm);
        tried[i] = 1;
    }
    return cache[i];
}

/* first `count` characters of the text, vanilla F_TextWrite layout */
static void draw_text(const char *text, int count)
{
    int cx = 10, cy = 10;
    const char *ch = text;

    for (; count > 0 && *ch; count--, ch++)
    {
        unsigned char c = (unsigned char)*ch;
        const byte   *g;
        int           w;

        if (c == '\n')
        {
            cx = 10;
            cy += 11;
            continue;
        }
        g = (const byte *)glyph_for(c);
        if (!g)
        {
            cx += 4;
            continue;
        }
        w = g[0] | (g[1] << 8);
        if (cx + w > DOOM_SCREENWIDTH)
            break;
        {
            /* V_DrawPatch applies the patch offsets (the comma and the
             * full stop hang below the line through their topoffset) */
            int lo = (short)(g[4] | (g[5] << 8));
            int to = (short)(g[6] | (g[7] << 8));
            Saturn_DrawPatchFS(cx - lo, cy - to, g);
        }
        cx += w;
    }
}

static int pad_edges(int *prev)
{
    int b, e;
    saturn_iwad_fill_pump();
    b = I_ReadControls();
    e = (b ^ *prev) & b;
    *prev = b;
    return e;
}

static void wait_release(void)
{
    int guard = 0, prev = ~0;
    while (I_ReadControls() != 0 && ++guard < 60)
    {
        pad_edges(&prev);
        I_WaitVBL(1);
    }
}

void Saturn_Finale_Run(int episode)
{
    extern void Saturn_Vdp1_Enter2D(void);
    const char *text;
    const byte *flat_src;
    byte       *flat = 0;
    void       *pic  = 0;
    int         lump, len, stage = 0, prev = ~0;
    unsigned    vbl0;

    if (!Saturn_Finale_Has(episode))
        return;
    text = e1text;
    len  = (int)sizeof(e1text) - 1;

    Saturn_Vdp1_Enter2D();
    Saturn_Music_PlayByName("D_VICTOR", 1);

    /* the background flat, copied out of the shared CD scratch */
    lump = W_CheckNumForName("FLOOR4_8");
    if (lump >= 0 && W_LumpLength(lump) >= 4096)
    {
        flat = (byte *)Z_Malloc(4096, PU_STATIC);
        flat_src = (const byte *)W_POINTLUMPNUM(lump);
        if (flat && flat_src)
            D_memcpy(flat, flat_src, 4096);
    }

    wait_release();
    vbl0 = saturn_vbl_count;

    for (;;)
    {
        int edges = pad_edges(&prev);
        int press = edges & (BT_START | BT_ATTACK | BT_USE);
        int tics  = (int)(((saturn_vbl_count - vbl0) * 35u) / 60u);

        if (stage == 0)
        {
            int count = (tics - 10) / TEXTSPEED;
            int done  = count >= len;

            if (press && !done)
            {
                /* show the whole text now; the wait restarts from here */
                vbl0 = saturn_vbl_count - (unsigned)(((10 + len * TEXTSPEED) * 60) / 35);
                count = len;
                press = 0;
            }
            if (flat)
                draw_flat_bg(flat);
            else
                Saturn_ClearRect(0, 0, DOOM_SCREENWIDTH, DOOM_SCREENHEIGHT, 0);
            Saturn_ClearRect(0, DOOM_SCREENHEIGHT, DOOM_SCREENWIDTH,
                             DOOM_FBHEIGHT - DOOM_SCREENHEIGHT, 0);
            if (count > 0)
                draw_text(text, count);
            I_FinishUpdate();

            if ((done && press) || tics > 10 + len * TEXTSPEED + TEXTWAIT)
            {
                /* vanilla F_Drawer stage 1: CREDIT when the WAD is
                 * registered/Ultimate, HELP2 (order info) in shareware */
                pic = Saturn_CachePatchBig(W_CheckNumForName("E2M1") >= 0 ? "CREDIT" : "HELP2");
                stage = 1;
                wait_release();
                prev = ~0;
            }
        }
        else
        {
            Saturn_ClearRect(0, 0, DOOM_SCREENWIDTH, DOOM_FBHEIGHT, 0);
            if (pic)
                Saturn_DrawPatchFS(0, 0, pic);
            I_FinishUpdate();
            if (press)
                break;
        }
    }

    wait_release();
    if (pic)
        Z_Free(pic);
    if (flat)
        Z_Free(flat);
}
