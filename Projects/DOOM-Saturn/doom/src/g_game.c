/* g_game.c — Saturn stand-ins for d32xr's G_InitNew / G_Ticker and
 * Saturn-specific init helpers. d32xr's real g_game.c is not part of
 * the Saturn build, so the game-state essentials of G_InitNew are
 * reproduced here (ported from d32xr/d_main.c:497-520). */
#include <stdbool.h>
#include <stdio.h>
#include "doomdef.h"
#include "p_local.h"
#include "saturn.h"
#include "i_system.h"   /* Saturn_Format */

#ifndef SAT_FRT
#ifdef SATURN_WIN32
extern unsigned short Win32_GetFRT(void);
#define SAT_FRT() Win32_GetFRT()
#else
static inline unsigned short Saturn_Game_ReadFRT(void)
{
    volatile unsigned char *frt = (volatile unsigned char *)0xFFFFFE12u;
    unsigned char h1 = frt[0];
    unsigned char l  = frt[1];
    unsigned char h2 = frt[0];
    if (__builtin_expect(h1 != h2, 0))
        l = frt[1];
    return (unsigned short)(((unsigned int)h2 << 8) | (unsigned int)l);
}
#define SAT_FRT() Saturn_Game_ReadFRT()
#endif
#endif

/* Not declared extern in doomdef.h — defined in d32xr_stubs.c. */
extern VINT gameepisode;
extern VINT gamemap;

/* d_main.c — quit-to-title flag (the pause plaque's "TO QUIT") and the
 * level-completion latches (saturn_inter.c chain). */
extern volatile int saturn_quit_to_title;
extern volatile int saturn_level_done;
extern volatile int saturn_secret_exit;

/* d32xr_stubs.c — real bodies (ported from d32xr/g_game.c). */
extern void G_PlayerFinishLevel(int player);

/* Pick the lump name. For DOOM2: "MAPnn". For DOOM1: "EXMyy".
 * Hand-built character by character — NO number formatter in the path.
 * The lookup compares this name against the WAD directory byte for
 * byte, and the 2026-08-30 MAP-NOT-FOUND screen showed no digits at
 * all: if Saturn_Format's %d emitted nothing, the search name became
 * "E-M-" and E1M1 (directory entry 7) was missed even though the
 * directory itself was fine. p_setup.c's diagnostic now prints a
 * FMT=OK/FMT=NO verdict so the formatter's health is readable on the
 * same screen. */
static void pick_lump_name(int episode, int map, char *out, int outsz)
{
    if (outsz < 9)
        return;
    if (saturn_gamemission == 1)
    {
        out[0] = 'M';
        out[1] = 'A';
        out[2] = 'P';
        out[3] = (char)('0' + (map / 10) % 10);
        out[4] = (char)('0' + map % 10);
        out[5] = 0;
    }
    else
    {
        out[0] = 'E';
        out[1] = (char)('0' + episode % 10);
        out[2] = 'M';
        out[3] = (char)('0' + map % 10);
        out[4] = 0;
    }
}

/* r67: level-init breadcrumb. The r66 real-HW photo showed the boot
 * fill COMPLETING (F and R both 4-digit, G/C small = healthy CD speed)
 * and then wedging BEFORE the DARK YELLOW "map found" marker — i.e.
 * inside Saturn_G_InitNew/P_SetupLevel but outside every stamped GFS
 * call. The ISR paints I=<this> pre-loop (in the census H row's slot);
 * the last site reached names the wedged step:
 *   1 = Saturn_G_InitNew entry     5 = after R_ClearTextures
 *   2 = before Saturn_P_SetupLevel 6 = after W_LoadPWAD(PWAD_CD)
 *   3 = P_SetupLevel entry         7 = after W_CheckNumForName
 *   4 = after P_InitThinkers       (next paint would be DARK YELLOW)
 *   9 = Saturn_P_SetupLevel RETURNED (never reached while wedged)
 * NOTE on ordering: the ISR paints these rows; the main thread only
 * stores, so a photo can lag the true site by < 1 window — but the
 * wedge freezes it at the true value. */
volatile unsigned int saturn_init_site = 0;

/* Level timer for the intermission's TIME row (saturn_inter.c). Tics
 * at TICRATE (30); frozen while paused, zeroed per level in
 * Saturn_G_InitNew. d32xr's g_game.c (not linked) never tracked one —
 * the Jaguar WI screen was cut. */
int saturn_leveltime = 0;
unsigned int saturn_level_gen = 0;   /* ++ at every level load */

/* 1 = the next Saturn_G_InitNew is a FRESH GAME start (pistol + 50
 * bullets via P_ResetResp); 0 = a level ADVANCE (the loadout saved by
 * G_PlayerFinishLevel at the exit latch comes back through
 * P_RestoreResp in G_PlayerReborn). d_main.c (title start) and
 * saturn_demo.c set it before calling; the first InitNew clears it. */
int saturn_new_game = 1;
int saturn_warp_keep_resp = 0;       /* next Saturn_WarpToLevel keeps playersresp */
int saturn_didsecret = 0;            /* E*M9 reached this episode (intermission splat) */

void Saturn_G_InitNew(int skill, int episode, int map)
{
    extern degenmobj_t emptymobj;
    int  i;
    /* gamemaplump must outlive this frame (d32xr keeps it pointing at
     * the WAD-resident name), so the buffer is static. */
    static char maplump_buf[16];

    saturn_init_site = 1;
    Saturn_GsubStamp(21);
    M_ClearRandom();
    pick_lump_name(episode, map, maplump_buf, sizeof(maplump_buf));
    gamemaplump = maplump_buf;
    gameskill  = skill;
    gameepisode = episode;
    gamemap    = map;
    for (i = 0; i < MAXPLAYERS; i++)
    {
        players[i].playerstate = PST_REBORN;
        players[i].mo = (mobj_t *)&emptymobj;   /* net consistency checks */
        /* Per-level stats (2026-11-21): d32xr zeroes these in its (unlinked)
         * G_DoLoadLevel; G_PlayerReborn carries them over, so without this
         * the intermission showed the running total of all levels. */
        players[i].killcount   = 0;
        players[i].itemcount   = 0;
        players[i].secretcount = 0;
        if (saturn_new_game)
        {
            P_ResetResp(&players[i]);   /* fresh game: 100 hp, pistol, 50 */
            saturn_didsecret = 0;
        }
    }
    saturn_new_game = 0;
    playeringame[0] = true;
    playeringame[1] = false;
    demoplayback  = false;
    demorecording = false;
    gametic       = 0;
    netgame       = 0;
    splitscreen   = false;

    /* A stale ga_completed/ga_secretexit from the previous level would
     * make D_DoomLoop return before the first tic ran. d32xr's
     * G_InitNew clears it (g_game.c:154); this port must too. */
    gameaction    = ga_nothing;
    saturn_level_done = 0;

    /* Intermission totals + level timer. The kill/item counters must
     * zero BEFORE P_SetupLevel — p_mobj.c's spawn path counts the
     * level's population into them. */
    totalkills  = 0;
    totalitems  = 0;
    totalsecret = 0;
    saturn_leveltime = 0;
    saturn_level_gen++;     /* per-level caches (e.g. saturn_hw_walls.c plane punch) rebuild */
    {
        extern void Saturn_AM_LevelStart(void);
        Saturn_AM_LevelStart(); /* automap: nothing seen yet, map down */
    }

    /* Level setup with the correct lump name. */
    {
        /* Round-52: level-load census. If the demo-restart path ever
         * loops here every frame, the verdict's L row climbs while the
         * picture stays identical — the reload storm made visible. */
        extern volatile unsigned int saturn_load_count;

        saturn_load_count++;
    }
    saturn_init_site = 2;
    Saturn_GsubStamp(22);
#if !defined(SATURN_BISECT) || SATURN_BISECT != 2
    Saturn_P_SetupLevel(episode, map, skill);
#endif

    /* Level music (saturn_music.c). Same song already playing (restart,
     * death) keeps running. */
    {
        extern int Saturn_Music_PlayByName(const char *name, int looping);
        char song[9] = "D_E1M1";
        song[3] = (char)('0' + (episode >= 1 && episode <= 9 ? episode : 1));
        song[5] = (char)('0' + (map >= 1 && map <= 9 ? map : 1));
        Saturn_Music_PlayByName(song, 1);
    }

#if defined(SATURN_TEST_SHADOW) && SATURN_TEST_SHADOW
    /* test build: every thing is a spectre (checks the mesh sprite path) */
    {
        mobj_t *mo;
        for (mo = mobjhead.next; mo != (mobj_t *)&mobjhead; mo = mo->next)
            if (mo->type != MT_PLAYER)
                mo->flags |= MF_SHADOW;
    }
#endif
}

#ifndef SATURN_BENCH
#define SATURN_BENCH 0
#endif

/* New presses latched by I_ReadControls (i_system.c / i_win32.c) since the
 * ticker last consumed them. The pad is read once per frame, but a frame can
 * run 0 tics (faster than 35 Hz, e.g. standing still: the press was lost -
 * "pause only works while moving") or 2+ tics (the same press seen twice:
 * pause then instant resume). The pause toggle and menu take the latched set
 * once. (Defined here: the Windows harness compiles g_game.c but not
 * i_system.c.) */
unsigned int saturn_pad_edges = 0;

void Saturn_G_Ticker(void)
{
#if SATURN_BENCH && !defined(BENCH_LIVE)
    return;     /* benchmark tour: frozen world (saturn_bench.c); -DBENCH_LIVE runs it (game-logic profiles) */
#endif
    /* r105 UI: pause + quit-to-title. d32xr's MARS P_CheckCheats only
     * handles cheats once ALREADY paused — the toggle itself is ours.
     * BT_PAUSE rides the Start button (i_system.c); edges come from
     * the ticbuttons pair I_ReadControls maintains. Runs BEFORE
     * P_Ticker so the frozen state is seen this same tic (P_Ticker
     * returns 0 while gamepaused — p_tick.c:359). */
    {
        extern void Saturn_Pause_Init(void);
        extern void Saturn_Pause_Tick(int edges);
        static int resume_mask = 0;     /* buttons held when pause closed */
        player_t *p = &players[consoleplayer];
        /* Latched presses, taken once (2026-11-16, see saturn_pad_edges):
         * fixes both the lost press on 0-tic frames and the double edge on
         * 2-tic frames. */
        /* Drop presses latched before this level (the title / episode menus
         * read the pad too: their Start presses would pause the new level
         * on its first tic). */
        extern volatile unsigned int saturn_load_count;
        static unsigned int pad_level = 0xFFFFFFFFu;
        if (saturn_load_count != pad_level)
        {
            pad_level = saturn_load_count;
            saturn_pad_edges = 0;
        }
        int       edges = (int)saturn_pad_edges;
        saturn_pad_edges = 0;
        (void)p;

        if (!gamepaused)
        {
            extern void Saturn_AM_Toggle(void);
            extern int  Saturn_AM_Ticker(int edges);

            if (edges & BT_PAUSE)
            {
                gamepaused = 1;
                Saturn_Pause_Init();
            }
            else
            {
                /* automap: Z toggles; while up, X/Y zoom instead of
                 * changing weapons (masked out of this tic) */
                int mask;
                if (edges & BT_AUTOMAP)
                    Saturn_AM_Toggle();
                mask = Saturn_AM_Ticker(edges);
                if (mask)
                {
                    p->ticbuttons    &= ~mask;
                    p->oldticbuttons &= ~mask;
                }
            }
        }
        else
        {
            Saturn_Pause_Tick(edges);
            /* Resumed (2026-11-22): the button that closed the menu (A =
             * BT_ATTACK, B = BT_USE) is still held and P_Ticker runs this
             * same tic - it fired the weapon / pressed use (could hit an
             * exit switch). Swallow attack/use until they are released. */
            if (!gamepaused)
            {
                resume_mask = BT_ATTACK | BT_USE;
                p->usedown = p->attackdown = true;
            }
        }
        if (resume_mask)
        {
            resume_mask &= p->ticbuttons;       /* released -> live again */
            p->ticbuttons    &= ~resume_mask;
            p->oldticbuttons &= ~resume_mask;
        }
    }

    /* Level time for the WI screen: count playing tics only (the
     * pause freeze above means P_Ticker is a no-op while paused). */
    if (!gamepaused)
        saturn_leveltime++;

    Saturn_P_Ticker();
    G_Ticker();

    /* d32xr's P_Ticker clears gameaction at the START of every tic
     * (p_tick.c:338 — its MiniLoop consumed the return value, so that
     * clear is the "one-shot consumed" mechanism). A level exit set by
     * the switch mid-tic is therefore lost whenever a catch-up frame
     * runs two tics before D_DoomLoop's loop-top check reads it. Latch
     * the completion the moment the tic returns, before any later tic
     * can clear it; D_DoomLoop returns on saturn_level_done. */
    if (gameaction == ga_completed || gameaction == ga_secretexit)
    {
        /* Level exit: clear powers/cards and save the loadout into
         * playersresp[] (P_UpdateResp) so the next map's G_PlayerReborn
         * restores it. d32xr does this in G_DoLoadLevel's teardown;
         * this port consumes gameaction here instead. */
        G_PlayerFinishLevel(consoleplayer);
        saturn_secret_exit = (gameaction == ga_secretexit);
        saturn_level_done  = 1;
        gameaction         = ga_nothing;
    }
}

void Saturn_G_Display(void)
{
    /* High-performance Sega Saturn Hardware Renderer (saturn_hw_render.c).
     * Replaces CPU software raycasting with VDP1 distorted quads,
     * hardware DIVU pipelining, and VDP2 background planes. */
    extern void Saturn_HW_RenderPlayerView(int displayplayer);
    extern void Saturn_HUD_Draw(void);
    extern int  saturn_game_started;

    if (gamepaused)
    {
        extern void Saturn_Pause_Draw(void);

        Saturn_HUD_Draw();
        Saturn_Pause_Draw();
        return;
    }
    {
        /* automap up: no 3D frame, a 2D NBG0 page like the pause menu */
        extern int  saturn_automap;
        extern void Saturn_AM_Drawer(void);
        extern void Saturn_Vdp1_Enter2D(void);
        if (saturn_automap)
        {
            Saturn_Vdp1_Enter2D();
            Saturn_HUD_Draw();
            Saturn_AM_Drawer();
            return;
        }
    }
    saturn_game_started = 1;
#if SATURN_BENCH
    {
        extern int  Saturn_Bench_Done(void);
        extern void Saturn_Bench_DrawSummary(void);
        extern void Saturn_Bench_AfterRender(unsigned int render_ticks);
        extern unsigned int Saturn_ProfSpan(unsigned short f0, unsigned int v0);
        extern volatile unsigned int saturn_vbl_count;
        unsigned int   vb0;
        unsigned short tb0;
        if (Saturn_Bench_Done())
        {
            Saturn_Bench_DrawSummary();
            return;
        }
        do {
            vb0 = saturn_vbl_count;
            tb0 = SAT_FRT();
        } while (saturn_vbl_count != vb0);
        Saturn_HW_RenderPlayerView(0);
        Saturn_Bench_AfterRender(Saturn_ProfSpan(tb0, vb0));
    }
#else
    Saturn_HW_RenderPlayerView(0);
#endif
    {
        extern volatile unsigned int saturn_hw_prof_hud;
        extern unsigned int Saturn_ProfSpan(unsigned short f0, unsigned int v0);
        extern volatile unsigned int saturn_vbl_count;
        unsigned int vh0;
        unsigned short th0;
        do {
            vh0 = saturn_vbl_count;
            th0 = SAT_FRT();
        } while (__builtin_expect(saturn_vbl_count != vh0, 0));
        Saturn_HUD_Draw();
        saturn_hw_prof_hud = Saturn_ProfSpan(th0, vh0);
    }
}

/* Saturn_W_Init wrapper — loads via i_wad.c's I_WadBase. */
void Saturn_W_Init(const char *filename)
{
    extern byte *I_WadBase(void);
    extern wadfile_t wadfile[MAXWADS];
    (void)filename;
    I_WadBase();
    {
        extern void W_Init(void);
        W_Init();
    }
    /* W_Init does D_memset(wadfile,...) before calling I_WadBase, but
     * re-apply the dispatch flags anyway — cdlength=1 is what routes
     * EVERY W_GetRawLumpData through our I_*CDFile* shims (hot =
     * cart-resident, cold = CD stream; see i_wad.c). If this ever gets
     * wiped, lump reads silently fall back to `fileptr + filepos`,
     * which points into unmapped A-bus space. */
#ifndef SATURN_WIN32
    wadfile[0].cdlength = 1;
#else
    wadfile[0].cdlength = 0;
#endif
    wadfile[0].cdoffset = 0;
}

void Saturn_P_SetupLevel(int episode, int map, int skill)
{
    extern volatile unsigned int saturn_init_site;
    extern void Saturn_SetSkyTexture(const char *name);
    char lump[16];
    pick_lump_name(episode, map, lump, sizeof(lump));
#ifdef SATURN_WIN32
    printf("Saturn_P_SetupLevel: lump=%s, skill=%d. Calling P_SetupLevel\n", lump, skill); fflush(stdout);
#endif
    const char *sky = "SKY1";
    if (episode == 2) sky = "SKY2";
    else if (episode == 3) sky = "SKY3";
    else if (episode == 4) sky = "SKY4";

    Saturn_SetSkyTexture(sky);
    P_SetupLevel(lump, (skill_t)skill, sky);
#ifdef SATURN_WIN32
    printf("Saturn_P_SetupLevel: P_SetupLevel returned. Calling saturn_iwad_fill_drain_all\n"); fflush(stdout);
#endif

    /* Drain all pending cart fills so every queued lump is resident in cart RAM */
    extern void saturn_iwad_fill_drain_all(void);
    saturn_iwad_fill_drain_all();
#ifdef SATURN_WIN32
    printf("Saturn_P_SetupLevel: saturn_iwad_fill_drain_all done. Calling Saturn_HW_RenderInit\n"); fflush(stdout);
#endif

    /* Preload all level flats, textures, weapon sprites, and SKY into RAM */
    extern void Saturn_HW_RenderInit(void);
    Saturn_HW_RenderInit();
#ifdef SATURN_WIN32
    printf("Saturn_P_SetupLevel: Saturn_HW_RenderInit done\n"); fflush(stdout);
#endif

    saturn_init_site = 9;   /* returned — never reached while wedged */
    Saturn_GsubStamp(29);
}

void Saturn_WarpToLevel(int episode, int map)
{
    extern memzone_t *mainzone;
    extern void ST_InitEveryLevel(void);
    extern int saturn_skill;
    extern int saturn_episode;
    extern int saturn_map;
    extern volatile int saturn_level_done;
#ifdef SATURN_WIN32
    extern void Telemetry_StopJourney(void);
    extern void Telemetry_ResetSpike(void);
#endif

#ifdef SATURN_WIN32
    printf("[Engine] Level Warp requested -> Episode %d, Map %d\n", episode, map);
    fflush(stdout);
    Telemetry_StopJourney();
    Telemetry_ResetSpike();
#endif

    /* Free previous level allocations from zone memory */
    Z_FreeTags(mainzone);

    /* Update game episode and map globals */
    saturn_episode = episode;
    saturn_map = map;
    /* a loaded save (pause menu) keeps the loadout saturn_save.c put in
     * playersresp[0]; warp/restart are pistol starts */
    saturn_new_game = saturn_warp_keep_resp ? 0 : 1;
    saturn_warp_keep_resp = 0;

    /* Initialize status bar */
    ST_InitEveryLevel();

    /* Initialize new game and load map */
    Saturn_G_InitNew(saturn_skill, saturn_episode, saturn_map);

    /* Reset state latches */
    saturn_level_done = 0;
    gameaction = ga_nothing;

#ifdef SATURN_WIN32
    printf("[Engine] Level Warp to E%dM%d complete!\n", episode, map);
    fflush(stdout);
#endif
}

#if SATURN_BENCH
/* Bench-only world freeze (strip-LOD tuning harness, 2026-11-19): poked to 1
 * by sdbg after the hold view settles, so every captured setting renders the
 * same world state (monsters, lights, animated textures) and frames differ
 * only by the setting under test. */
int saturn_freeze_world = 0;
#endif

void Saturn_P_Ticker(void)
{
#if SATURN_BENCH
    /* read cache-through: sdbg's poke does not reach the SH-2 cache */
    if (*(const volatile int *)((uintptr_t)&saturn_freeze_world | 0x20000000u))
        return;
#endif
    P_Ticker();
}

typedef struct
{
    int         map;
    int         x;
    int         y;
    angle_t     ang;
    const char *label;
} saturn_tour_stop_t;

static const saturn_tour_stop_t s_tour_stops[] = {
    { 1,  1056, -3616, ANG90,            "E1M1 START"     },
    { 1,  1856, -2912, ANG270,           "E1M1 ARENA"     },
    { 1,  3408, -3504, ANG90 + ANG45,    "E1M1 COURTYARD" },
    { 2,   -32,  -240, ANG90,            "E1M2 START"     },
    { 2,  -224,   512, 0,                "E1M2 ARENA"     },
    { 3, -1472, -3344, ANG90,            "E1M3 START"     },
    { 3, -1088, -1264, ANG90,            "E1M3 ARENA"     },
    { 4,  2032,  1120, ANG180,           "E1M4 START"     },
    { 4,   736,  1824, 0,                "E1M4 ARENA"     },
    { 5,  -224,  -624, ANG90,            "E1M5 START"     },
    { 5,  -160,  1600, ANG90,            "E1M5 ARENA"     },
    { 6,    32, -1376, ANG90,            "E1M6 START"     },
    { 6,   512,  1424, 0,                "E1M6 ARENA"     },
    { 7,    96,   528, ANG270,           "E1M7 START"     },
    { 7,  -896,   -64, ANG90,            "E1M7 ARENA"     },
    { 8,  -128,  -224, 0,                "E1M8 START"     },
    { 8,   416,  4080, ANG270,           "E1M8 ARENA"     },
    { 9,    96,  -272, 0,                "E1M9 START"     },
    { 9,  1504,  -960, 0,                "E1M9 ARENA"     },
};

#define NUM_TOUR_STOPS ((int)(sizeof(s_tour_stops) / sizeof(s_tour_stops[0])))

int Saturn_AutoTour_Step(void)
{
    extern int saturn_map;
    static int tour_idx = 0;
    static int tour_frames = 0;

    if (tour_idx >= NUM_TOUR_STOPS)
        tour_idx = 0;

    const saturn_tour_stop_t *s = &s_tour_stops[tour_idx];
    if (saturn_map != s->map)
    {
        tour_frames = 0;
        Saturn_WarpToLevel(1, s->map);
        return 1;
    }

    if (players[0].mo)
    {
        mobj_t *mo = players[0].mo;
        fixed_t tx = s->x << FRACBITS;
        fixed_t ty = s->y << FRACBITS;
        if (mo->x != tx || mo->y != ty)
        {
            P_UnsetThingPosition(mo);
            mo->x = tx;
            mo->y = ty;
            P_SetThingPosition(mo);
            if (mo->subsector)
            {
                sector_t *sec = SSEC_SECTOR(mo->subsector);
                mo->floorz = sec->floorheight;
                mo->ceilingz = sec->ceilingheight;
                mo->z = mo->floorz;
            }
        }
        mo->angle = s->ang;
        mo->momx = 0;
        mo->momy = 0;
        mo->momz = 0;
        players[0].viewz = mo->z + VIEWHEIGHT;
        players[0].viewheight = VIEWHEIGHT;
        players[0].deltaviewheight = 0;
        players[0].cheats |= CF_GODMODE;
        players[0].health = 100;
        mo->health = 100;
        players[0].message = (char *)s->label;
    }

    tour_frames++;
    if (tour_frames >= 48)
    {
        tour_frames = 0;
        tour_idx++;
    }
    return 0;
}
