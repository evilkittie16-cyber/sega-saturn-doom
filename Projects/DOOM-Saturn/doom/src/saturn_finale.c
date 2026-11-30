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
 * 2026-11-30: episodes 2-4 (registered / Ultimate WADs): E2TEXT over
 * SFLR6_1 then VICTORY2, E3TEXT over MFLR8_4 then the bunny scroll (PFUB2
 * -> PFUB1, D_BUNNY) and the THE END letters (END0..END6), E4TEXT over
 * MFLR8_3 then ENDPIC. Saturn_Finale_Has() tells the intermission whether
 * to hand over to this screen (the episode must be in the WAD).
 */
#include "doomdef.h"
#include "i_video.h"
#include "saturn.h"
#include "saturn_vgl.h"

extern void  saturn_iwad_fill_pump(void);
extern void *Saturn_CachePatchBig(const char *name);
extern int   Saturn_Music_PlayByName(const char *name, int looping);
extern volatile unsigned int saturn_vbl_count;
extern void  S_StartSound(void *origin, int sfx_id);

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

static const char e2text[] =
    "You've done it! The hideous cyber-\n"
    "demon lord that ruled the lost Deimos\n"
    "moon base has been slain and you\n"
    "are triumphant! But ... where are\n"
    "you? You clamber to the edge of the\n"
    "moon and look down to see the awful\n"
    "truth.\n"
    "\n"
    "Deimos floats above Hell itself!\n"
    "You've never heard of anyone escaping\n"
    "from Hell, but you'll make the bastards\n"
    "sorry they ever heard of you! Quickly,\n"
    "you rappel down to  the surface of\n"
    "Hell.\n"
    "\n"
    "Now, it's on to the final chapter of\n"
    "DOOM! -- Inferno.";

static const char e3text[] =
    "The loathsome spiderdemon that\n"
    "masterminded the invasion of the moon\n"
    "bases and caused so much death has had\n"
    "its ass kicked for all time.\n"
    "\n"
    "A hidden doorway opens and you enter.\n"
    "You've proven too tough for Hell to\n"
    "contain, and now Hell at last plays\n"
    "fair -- for you emerge from the door\n"
    "to see the green fields of Earth!\n"
    "Home at last.\n"
    "\n"
    "You wonder what's been happening on\n"
    "Earth while you were battling evil\n"
    "unleashed. It's good that no Hell-\n"
    "spawn could have come through that\n"
    "door with you ...";

static const char e4text[] =
    "the spider mastermind must have sent forth\n"
    "its legions of hellspawn before your\n"
    "final confrontation with that terrible\n"
    "beast from hell.  but you stepped forward\n"
    "and brought forth eternal damnation and\n"
    "suffering upon the horde as a true hero\n"
    "would in the face of something so evil.\n"
    "\n"
    "besides, someone was gonna pay for what\n"
    "happened to daisy, your pet rabbit.\n"
    "\n"
    "but now, you see spread before you more\n"
    "potential pain and gibbitude as a nation\n"
    "of demons run amok among our cities.\n"
    "\n"
    "next stop, hell on earth!";

/* per episode: text, background flat (vanilla F_StartFinale) */
static const char *const fin_text[4] = { e1text, e2text, e3text, e4text };
static const int fin_len[4] = {
    (int)sizeof(e1text) - 1, (int)sizeof(e2text) - 1,
    (int)sizeof(e3text) - 1, (int)sizeof(e4text) - 1
};
static const char *const fin_flat[4] = { "FLOOR4_8", "SFLR6_1", "MFLR8_4", "MFLR8_3" };

int Saturn_Finale_Has(int episode)
{
    char m[5] = "E1M8";
    if (episode < 1 || episode > 4)
        return 0;
    m[1] = (char)('0' + episode);
    return W_CheckNumForName(m) >= 0;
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

/* vanilla F_BunnyScroll: PFUB2 scrolls in over PFUB1 (finalecount from
 * the start of the art stage, 35 Hz), then THE END letter by letter */
static void draw_bunny(void *p1, void *p2, int finalecount, int *laststage)
{
    int scrolled = 320 - (finalecount - 230) / 2;

    if (scrolled > 320) scrolled = 320;
    if (scrolled < 0)   scrolled = 0;
    Saturn_ClearRect(0, 0, DOOM_SCREENWIDTH, DOOM_FBHEIGHT, 0);
    /* column x shows PFUB2 column x+scrolled, or PFUB1 past its edge */
    if (p1)
        Saturn_DrawPatchFS(-scrolled, 0, p1);
    if (p2)
        Saturn_DrawPatchFS(320 - scrolled, 0, p2);

    if (finalecount >= 1130)
    {
        int  stage = 0;
        char nm[5] = "END0";
        if (finalecount >= 1180)
        {
            stage = (finalecount - 1180) / 5;
            if (stage > 6)
                stage = 6;
            if (stage > *laststage)
            {
                S_StartSound(NULL, sfx_pistol);
                *laststage = stage;
            }
        }
        nm[3] = (char)('0' + stage);
        {
            const byte *e = (const byte *)Saturn_CachePatch(nm);
            if (e)  /* V_DrawPatch with the patch offsets */
                Saturn_DrawPatchFS((320 - 13 * 8) / 2 - (short)(e[4] | (e[5] << 8)),
                                   (200 - 8 * 8) / 2 - (short)(e[6] | (e[7] << 8)), e);
        }
    }
}

void Saturn_Finale_Run(int episode)
{
    extern void Saturn_Vdp1_Enter2D(void);
    const char *text;
    const byte *flat_src;
    byte       *flat = 0;
    void       *pic  = 0, *pic2 = 0;
    int         lump, len, stage = 0, prev = ~0, laststage = 0;
    unsigned    vbl0, vbl_art = 0;

    if (!Saturn_Finale_Has(episode))
        return;
    text = fin_text[episode - 1];
    len  = fin_len[episode - 1];

    Saturn_Vdp1_Enter2D();
    Saturn_Music_PlayByName("D_VICTOR", 1);

    /* the background flat, copied out of the shared CD scratch */
    lump = W_CheckNumForName(fin_flat[episode - 1]);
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
                /* vanilla F_Drawer stage 1, per episode */
                if (flat)
                {
                    Z_Free(flat);       /* room for the big pictures */
                    flat = 0;
                }
                switch (episode)
                {
                case 1:     /* CREDIT in a registered/Ultimate WAD, HELP2 (order info) in shareware */
                    pic = Saturn_CachePatchBig(W_CheckNumForName("E2M1") >= 0 ? "CREDIT" : "HELP2");
                    break;
                case 2:
                    pic = Saturn_CachePatchBig("VICTORY2");
                    break;
                case 3:
                    pic  = Saturn_CachePatchBig("PFUB2");
                    pic2 = Saturn_CachePatchBig("PFUB1");
                    Saturn_Music_PlayByName("D_BUNNY", 1);
                    break;
                default:
                    pic = Saturn_CachePatchBig("ENDPIC");
                    break;
                }
                stage = 1;
                wait_release();
                prev = ~0;
                vbl_art = saturn_vbl_count;
            }
        }
        else
        {
            if (episode == 3)
            {
                int fc = (int)(((saturn_vbl_count - vbl_art) * 35u) / 60u);
                draw_bunny(pic, pic2, fc, &laststage);
            }
            else
            {
                Saturn_ClearRect(0, 0, DOOM_SCREENWIDTH, DOOM_FBHEIGHT, 0);
                if (pic)
                    Saturn_DrawPatchFS(0, 0, pic);
            }
            I_FinishUpdate();
            if (press)
                break;
        }
    }

    wait_release();
    if (pic2)
        Z_Free(pic2);
    if (pic)
        Z_Free(pic);
    if (flat)
        Z_Free(flat);
}