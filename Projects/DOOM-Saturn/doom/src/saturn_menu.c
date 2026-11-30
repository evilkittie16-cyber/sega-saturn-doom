/* saturn_menu.c — Full DOOM Title, Main Menu, Episode/Skill Selection,
 * Options & Level Select, Read This! / Credits, and Interactive Pause Menu.
 */
#include "saturn.h"
#include "i_video.h"
#include "saturn_vgl.h"
#include "r_local.h"   /* sprites[] (cheat: super shotgun only if its sprite exists) */

/* saturn_demo.c — attract-demo availability probes */
extern int Saturn_Demo_Available(void);
extern int Saturn_Demo_Exists(int num);

/* i_system.c boot-flight recorder */
extern void Saturn_BootRec(int n);

/* i_wad.c async fill */
extern int  saturn_iwad_background_fill(void);
extern void saturn_iwad_fill_pump(void);

/* saturn_vdp1.c — switch to 2D full-screen NBG0 mode */
extern void Saturn_Vdp1_Enter2D(void);

/* Renderer & HUD options */
extern int  saturn_wall_subdivision;
extern void Saturn_ToggleWallSubdivision(void);
extern int  saturn_quiet_hud;
extern int  saturn_show_fps;
extern volatile int saturn_warp_episode;
extern volatile int saturn_warp_map;
extern int  saturn_quit_to_title;
extern void S_StartSound(void *origin, int sfx_id);

#define MENU_MAIN_X      97
#define MENU_MAIN_Y0     64
#define MENU_ITEM_X      54
#define MENU_ITEM_Y0     63
#define MENU_ITEM_PITCH  16
#define SKULL_FRAMES     8

enum {
    MENU_STATE_TITLE   = 0,
    MENU_STATE_MAIN    = 1,
    MENU_STATE_EPISODE = 2,
    MENU_STATE_SKILL   = 3,
    MENU_STATE_OPTIONS = 4,
    MENU_STATE_READ1   = 5,
    MENU_STATE_READ2   = 6,
    MENU_STATE_CREDIT  = 7,
    MENU_STATE_LOAD    = 8
};

/* saturn_save.c — level-start save slots in internal backup RAM */
extern int  Saturn_Save_Slots(void);
extern void Saturn_Save_Describe(int slot, char *out, int cap);
extern int  Saturn_Save_Valid(int slot);
extern void Saturn_Save_Invalidate(void);
extern int  Saturn_Save_Write(int slot);
extern int  Saturn_Save_Read(int slot);

/* V_DrawPatch: honour the patch's left/top offsets (Saturn_DrawPatchFS
 * places the top-left corner and ignores them). */
static void draw_patch_ofs(int x, int y, const void *patch)
{
    const byte *p = (const byte *)patch;
    if (!p)
        return;
    Saturn_DrawPatchFS(x - (short)(p[4] | (p[5] << 8)),
                       y - (short)(p[6] | (p[7] << 8)), patch);
}

/* Vanilla save/load slot box (M_DrawSaveLoadBorder): text field at (x,y). */
static void draw_slot_border(int x, int y)
{
    const void *c = Saturn_CachePatch("M_LSCNTR");
    int i;

    draw_patch_ofs(x - 8, y + 7, Saturn_CachePatch("M_LSLEFT"));
    for (i = 0; i < 24 && c; i++)
        draw_patch_ofs(x + i * 8, y + 7, c);
    draw_patch_ofs(x + 24 * 8, y + 7, Saturn_CachePatch("M_LSRGHT"));
}

/* The slot list (vanilla LoadDef/SaveDef: x 80, y 54, 16 px rows). */
#define SLOT_X   80
#define SLOT_Y0  54
static void draw_slots(void)
{
    char line[28];
    int  i;

    for (i = 0; i < Saturn_Save_Slots(); i++)
    {
        draw_slot_border(SLOT_X, SLOT_Y0 + i * 16);
        Saturn_Save_Describe(i, line, sizeof(line));
        Saturn_Print(SLOT_X, SLOT_Y0 + i * 16, line);
    }
}

static int menu_frame = 0;
static int menu_start_map = 1;
static void *s_title_patch = 0;
static void *s_help1_patch = 0;
static void *s_help2_patch = 0;
static void *s_credit_patch = 0;

/* patch width straight from the header (byte-wise LE) */
static int patch_width(const void *patch)
{
    const byte *p = (const byte *)patch;
    return p[0] | (p[1] << 8);
}

static void draw_centered(int y, const void *patch)
{
    if (patch)
        Saturn_DrawPatchFS((DOOM_SCREENWIDTH - patch_width(patch)) / 2, y, patch);
}

static void print_centered(int y, const char *s)
{
    Saturn_Print((DOOM_SCREENWIDTH - Saturn_PrintWidth(s)) / 2, y, s);
}

/* ---- one menu frame: pump the CD fill, read the pad ---- */
static int menu_pump(int *prev_buttons)
{
    int buttons, edges;

    menu_frame++;
    saturn_iwad_fill_pump();

    buttons = I_ReadControls();
    edges = (buttons ^ *prev_buttons) & buttons;
    *prev_buttons = buttons;

    return edges;
}

static void menu_wait_release(void)
{
    int prev = 0;
    int timeout = 20;

    while (I_ReadControls() != 0 && --timeout > 0)
    {
        menu_pump(&prev);
        I_WaitVBL(1);
    }
}

static void draw_skull(int x, int y)
{
    const char *sk = ((menu_frame / SKULL_FRAMES) & 1) ? "M_SKULL2" : "M_SKULL1";
    const void *p = Saturn_CachePatch(sk);
    if (p)
        Saturn_DrawPatchFS(x, y, p);
}

static void draw_title_bg(void)
{
    Saturn_ClearRect(0, 0, DOOM_SCREENWIDTH, DOOM_FBHEIGHT, 0);
    if (!s_title_patch)
        s_title_patch = Saturn_CachePatchBig("TITLEPIC");
    if (s_title_patch)
        Saturn_DrawPatchFS(0, 0, s_title_patch);
}

static void menu_free_big_patches(void)
{
    extern int saturn_view_latch;
    extern void Saturn_HW_ForceSkyRepaint(void);
    if (s_title_patch)  { Z_Free(s_title_patch);  s_title_patch  = 0; }
    if (s_help1_patch)  { Z_Free(s_help1_patch);  s_help1_patch  = 0; }
    if (s_help2_patch)  { Z_Free(s_help2_patch);  s_help2_patch  = 0; }
    if (s_credit_patch) { Z_Free(s_credit_patch); s_credit_patch = 0; }
    Saturn_ClearRect(0, 0, DOOM_SCREENWIDTH, 168, 0xF7);
    saturn_view_latch = 2;
    Saturn_HW_ForceSkyRepaint();
}

/* Episode `ep` (1..4) present in the loaded IWAD? (shareware: E1 only) */
static int menu_ep_avail(int ep)
{
    char n[5];
    if (ep < 1 || ep > 4)
        return 0;
    n[0] = 'E'; n[1] = (char)('0' + ep); n[2] = 'M'; n[3] = '1'; n[4] = 0;
    return W_CheckNumForName(n) >= 0;
}

/* Step a map selector across E1M1..E4M9, skipping absent episodes. */
static void menu_step_map(int *ep, int *map, int dir)
{
    int tries;
    for (tries = 0; tries < 40; tries++)
    {
        *map += dir;
        if (*map > 9)      { *map = 1; if (++*ep > 4) *ep = 1; }
        else if (*map < 1) { *map = 9; if (--*ep < 1) *ep = 4; }
        if (menu_ep_avail(*ep))
            return;
    }
    *ep = 1;
}

static int menu_start_ep = 1;
int        saturn_music_volume = 15;    /* 0..15, Options menu */
extern void Saturn_Music_SetVolume(int vol);

int Saturn_Menu_Run(int *out_episode, int *out_skill, int *out_demo)
{
    static const char *const main_items[5] = {
        "M_NGAME", "M_OPTION", "M_LOADG", "M_RDTHIS", "M_QUITG"
    };
    static const char *const epi_names[4] = {
        "M_EPI1", "M_EPI2", "M_EPI3", "M_EPI4"
    };
    static const char *const epi_maps[4] = {
        "E1M1", "E2M1", "E3M1", "E4M1"
    };
    static const char *const skill_names[5] = {
        "M_JKILL", "M_ROUGH", "M_HURT", "M_ULTRA", "M_NMARE"
    };
    const char *epi_show[4];
    int         epi_num[4] = { 1, 1, 1, 1 };   /* episode behind each row */
    int         n_epi = 0;
    int         state = MENU_STATE_TITLE;
    int         main_cursor = 0;
    int         epi_cursor = 0;
    int         skill_cursor = 2; /* Default: Hurt Me Plenty */
    int         opt_cursor = 0;
    int         load_cursor = 0;
    int         episode = 1;
    int         prev = ~0;
    int         cooldown = 8;
    int         i;

    (void)out_demo;
    Saturn_Vdp1_Enter2D();

    for (i = 0; i < 4; i++)
    {
        if (W_CheckNumForName(epi_maps[i]) >= 0)
        {
            epi_num[n_epi]    = i + 1;
            epi_show[n_epi++] = epi_names[i];
        }
    }
    if (n_epi == 0)
    {
        /* Show all 3 classic episodes in the Episode Menu even on Shareware */
        epi_show[0] = "M_EPI1";
        epi_show[1] = "M_EPI2";
        epi_show[2] = "M_EPI3";
        n_epi = 3;
    }
    else if (n_epi == 1)
    {
        epi_show[1] = "M_EPI2";
        epi_show[2] = "M_EPI3";
        n_epi = 3;
    }

    {
        /* settings file (saturn_save.c), once per power-on */
        extern void Saturn_Config_Load(void);
        static int cfg_loaded = 0;
        if (!cfg_loaded)
        {
            cfg_loaded = 1;
            Saturn_Config_Load();
        }
    }

    Saturn_BootRec(4);
    if (!s_title_patch)
        s_title_patch = Saturn_CachePatchBig("TITLEPIC");
    Saturn_BootRec(5);


    menu_wait_release();

    for (;;)
    {
        int edges = menu_pump(&prev);

        if (cooldown > 0)
        {
            cooldown--;
            edges = 0;
        }

        /* Allow external level warp (e.g. Win32 menu bar or agent_cmd.txt) */
        if (saturn_warp_map > 0)
        {
            *out_episode = (saturn_warp_episode > 0) ? saturn_warp_episode : 1;
            *out_skill   = skill_cursor;
            saturn_map   = saturn_warp_map;
            saturn_warp_episode = 0;
            saturn_warp_map     = 0;
            menu_free_big_patches();
            return 0;
        }

        if (state == MENU_STATE_TITLE)
        {
            draw_title_bg();
            if (((menu_frame >> 4) & 1) == 0)
                print_centered(184, "PRESS START");

            if (edges & (BT_START | BT_ATTACK | BT_USE | BT_SPEED))
            {
                S_StartSound(0, sfx_swtchn);
                state = MENU_STATE_MAIN;
                menu_wait_release();
            }
        }
        else if (state == MENU_STATE_MAIN)
        {
            const void *logo = Saturn_CachePatch("M_DOOM");

            draw_title_bg();
            if (logo)
                Saturn_DrawPatchFS(94, 2, logo);

            for (i = 0; i < 5; i++)
            {
                const void *p = Saturn_CachePatch(main_items[i]);
                if (p)
                    Saturn_DrawPatchFS(MENU_MAIN_X, MENU_MAIN_Y0 + MENU_ITEM_PITCH * i, p);
            }
            draw_skull(MENU_MAIN_X - 32, MENU_MAIN_Y0 + MENU_ITEM_PITCH * main_cursor - 5);

            if (edges & BT_MOVEUP)
            {
                main_cursor = (main_cursor + 4) % 5;
                S_StartSound(0, sfx_pstop);
            }
            if (edges & BT_MOVEDOWN)
            {
                main_cursor = (main_cursor + 1) % 5;
                S_StartSound(0, sfx_pstop);
            }

            if (edges & (BT_START | BT_ATTACK | BT_SPEED))
            {
                S_StartSound(0, sfx_pistol);
                if (main_cursor == 0)
                    state = MENU_STATE_EPISODE;
                else if (main_cursor == 1)
                    state = MENU_STATE_OPTIONS;
                else if (main_cursor == 2)
                {
                    Saturn_Save_Invalidate();   /* re-read the slots */
                    state = MENU_STATE_LOAD;
                }
                else if (main_cursor == 3)
                    state = MENU_STATE_READ1;
                else if (main_cursor == 4)
                    state = MENU_STATE_TITLE;
                menu_wait_release();
            }
            else if (edges & BT_USE)
            {
                S_StartSound(0, sfx_swtchx);
                state = MENU_STATE_TITLE;
                menu_wait_release();
            }
        }
        else if (state == MENU_STATE_EPISODE)
        {
            const void *newg = Saturn_CachePatch("M_NEWG");
            const void *ep_hdr = Saturn_CachePatch("M_EPISOD");

            draw_title_bg();
            if (newg)
                Saturn_DrawPatchFS(96, 14, newg);
            if (ep_hdr)
                Saturn_DrawPatchFS(54, 38, ep_hdr);

            for (i = 0; i < n_epi; i++)
            {
                const void *p = Saturn_CachePatch(epi_show[i]);
                if (p)
                    Saturn_DrawPatchFS(MENU_ITEM_X, MENU_ITEM_Y0 + MENU_ITEM_PITCH * i, p);
            }
            draw_skull(MENU_ITEM_X - 32, MENU_ITEM_Y0 + MENU_ITEM_PITCH * epi_cursor - 5);

            if (edges & BT_MOVEUP)
            {
                if (--epi_cursor < 0)
                    epi_cursor = n_epi - 1;
                S_StartSound(0, sfx_pstop);
            }
            if (edges & BT_MOVEDOWN)
            {
                if (++epi_cursor >= n_epi)
                    epi_cursor = 0;
                S_StartSound(0, sfx_pstop);
            }

            if (edges & (BT_START | BT_ATTACK | BT_SPEED))
            {
                int chosen_ep = epi_num[epi_cursor];
                S_StartSound(0, sfx_pistol);
                if (!menu_ep_avail(chosen_ep))
                    chosen_ep = 1; /* Shareware WAD fallback to Episode 1 */
                if (chosen_ep != menu_start_ep)
                    menu_start_map = 1;   /* Options map belonged to another episode */
                menu_start_ep = chosen_ep;
                episode = chosen_ep;
                state = MENU_STATE_SKILL;
                menu_wait_release();
            }
            else if (edges & BT_USE)
            {
                S_StartSound(0, sfx_swtchx);
                state = MENU_STATE_MAIN;
                menu_wait_release();
            }
        }
        else if (state == MENU_STATE_SKILL)
        {
            const void *newg = Saturn_CachePatch("M_NEWG");
            const void *sk_hdr = Saturn_CachePatch("M_SKILL");

            draw_title_bg();
            if (newg)
                Saturn_DrawPatchFS(96, 14, newg);
            if (sk_hdr)
                Saturn_DrawPatchFS(54, 38, sk_hdr);

            for (i = 0; i < 5; i++)
            {
                const void *p = Saturn_CachePatch(skill_names[i]);
                if (p)
                    Saturn_DrawPatchFS(MENU_ITEM_X, MENU_ITEM_Y0 + MENU_ITEM_PITCH * i, p);
            }
            draw_skull(MENU_ITEM_X - 32, MENU_ITEM_Y0 + MENU_ITEM_PITCH * skill_cursor - 5);

            if (edges & BT_MOVEUP)
            {
                if (--skill_cursor < 0)
                    skill_cursor = 4;
                S_StartSound(0, sfx_pstop);
            }
            if (edges & BT_MOVEDOWN)
            {
                if (++skill_cursor >= 5)
                    skill_cursor = 0;
                S_StartSound(0, sfx_pstop);
            }

            if (edges & (BT_START | BT_ATTACK | BT_SPEED))
            {
                S_StartSound(0, sfx_pistol);
                *out_episode = episode;
                *out_skill   = skill_cursor;
                saturn_map   = menu_start_map;
                print_centered(190, "LOADING...");
                I_FinishUpdate();
                menu_wait_release();
                menu_free_big_patches();
                return 0;
            }
            else if (edges & BT_USE)
            {
                S_StartSound(0, sfx_swtchx);
                state = MENU_STATE_EPISODE;
                menu_wait_release();
            }
        }
        else if (state == MENU_STATE_OPTIONS)
        {
            const void *opt_hdr = Saturn_CachePatch("M_OPTTTL");
            char line[32];

            draw_title_bg();
            Saturn_ClearRect(36, 10, 248, 176, 0);
            if (opt_hdr)
                draw_centered(16, opt_hdr);
            else
                print_centered(18, "OPTIONS");

            /* Item 0: Start Map E1M1..E4M9 (episodes present in the IWAD) */
            line[0] = 'S'; line[1] = 'T'; line[2] = 'A'; line[3] = 'R'; line[4] = 'T';
            line[5] = ' '; line[6] = 'M'; line[7] = 'A'; line[8] = 'P'; line[9] = ':';
            line[10] = ' '; line[11] = 'E'; line[12] = (char)('0' + menu_start_ep); line[13] = 'M';
            line[14] = (char)('0' + menu_start_map);
            line[15] = 0;
            Saturn_Print(68, 56, line);

            /* Item 1: Launch Selected Map Immediately */
            line[0] = 'W'; line[1] = 'A'; line[2] = 'R'; line[3] = 'P'; line[4] = ' ';
            line[5] = 'T'; line[6] = 'O'; line[7] = ' '; line[8] = 'E'; line[9] = (char)('0' + menu_start_ep);
            line[10] = 'M'; line[11] = (char)('0' + menu_start_map);
            line[12] = ' '; line[13] = 'N'; line[14] = 'O'; line[15] = 'W';
            line[16] = 0;
            Saturn_Print(68, 76, line);

            /* Item 2: Wall Strips */
            Saturn_Print(68, 96, saturn_wall_subdivision ? "WALL STRIPS: ON" : "WALL STRIPS: OFF");

            /* Item 3: Perf HUD */
            Saturn_Print(68, 116, (!saturn_quiet_hud || saturn_show_fps) ? "PERF HUD: ON" : "PERF HUD: OFF");

            /* Items 4/5: volumes 0..15 (vanilla snd_SfxVolume / snd_MusicVolume) */
            {
                extern int saturn_sfx_volume;
                char v[24];
                int  k = 0;
                const char *s1 = "SOUND VOLUME: ";
                while (*s1) v[k++] = *s1++;
                if (saturn_sfx_volume >= 10) v[k++] = '1';
                v[k++] = (char)('0' + saturn_sfx_volume % 10);
                v[k] = 0;
                Saturn_Print(68, 136, v);
                k = 0;
                s1 = "MUSIC VOLUME: ";
                while (*s1) v[k++] = *s1++;
                if (saturn_music_volume >= 10) v[k++] = '1';
                v[k++] = (char)('0' + saturn_music_volume % 10);
                v[k] = 0;
                Saturn_Print(68, 156, v);
            }

            /* Item 6: Back */
            Saturn_Print(68, 176, "BACK TO MAIN MENU");

            draw_skull(38, 50 + opt_cursor * 20);

            if (edges & BT_MOVEUP)
            {
                if (--opt_cursor < 0)
                    opt_cursor = 6;
            }
            if (edges & BT_MOVEDOWN)
            {
                if (++opt_cursor >= 7)
                    opt_cursor = 0;
            }

            if (opt_cursor == 0)
            {
                if (edges & (BT_MOVELEFT | BT_STRAFELEFT))
                    menu_step_map(&menu_start_ep, &menu_start_map, -1);
                if (edges & (BT_MOVERIGHT | BT_STRAFERIGHT | BT_ATTACK | BT_START | BT_SPEED))
                    menu_step_map(&menu_start_ep, &menu_start_map, 1);
            }
            else if (opt_cursor == 1 && (edges & (BT_START | BT_ATTACK | BT_SPEED)))
            {
                *out_episode = menu_start_ep;
                *out_skill   = skill_cursor;
                saturn_map   = menu_start_map;
                print_centered(164, "LOADING...");
                I_FinishUpdate();
                menu_wait_release();
                menu_free_big_patches();
                return 0;
            }
            else if (opt_cursor == 2 && (edges & (BT_MOVELEFT | BT_MOVERIGHT | BT_STRAFELEFT | BT_STRAFERIGHT | BT_START | BT_ATTACK | BT_SPEED)))
            {
                Saturn_ToggleWallSubdivision();
            }
            else if (opt_cursor == 3 && (edges & (BT_MOVELEFT | BT_MOVERIGHT | BT_STRAFELEFT | BT_STRAFERIGHT | BT_START | BT_ATTACK | BT_SPEED)))
            {
                saturn_quiet_hud ^= 1;
                saturn_show_fps  = !saturn_quiet_hud;
            }
            else if (opt_cursor == 4 || opt_cursor == 5)
            {
                extern int saturn_sfx_volume;
                int *vol = (opt_cursor == 4) ? &saturn_sfx_volume : &saturn_music_volume;
                int  old = *vol;
                if ((edges & (BT_MOVELEFT | BT_STRAFELEFT)) && *vol > 0)
                    (*vol)--;
                if ((edges & (BT_MOVERIGHT | BT_STRAFERIGHT)) && *vol < 15)
                    (*vol)++;
                if (*vol != old)
                {
                    if (opt_cursor == 5)
                        Saturn_Music_SetVolume(saturn_music_volume);
                    S_StartSound(0, sfx_stnmov);
                }
            }
            else if (opt_cursor == 6 && (edges & (BT_START | BT_ATTACK | BT_SPEED)))
            {
                state = MENU_STATE_MAIN;
                menu_wait_release();
            }

            if (edges & BT_USE)
            {
                state = MENU_STATE_MAIN;
                menu_wait_release();
            }
            if (state != MENU_STATE_OPTIONS)
            {
                /* leaving Options: keep changed settings in backup RAM */
                extern int  saturn_sfx_volume;
                extern int  Saturn_Config_Save(void);
                static int  saved_sfx = 15, saved_mus = 15, saved_quiet = -1;
                if (saved_quiet < 0)
                    saved_quiet = 0;
                if (saturn_sfx_volume != saved_sfx || saturn_music_volume != saved_mus
                    || (saturn_quiet_hud != 0) != saved_quiet)
                {
                    if (Saturn_Config_Save())
                    {
                        saved_sfx   = saturn_sfx_volume;
                        saved_mus   = saturn_music_volume;
                        saved_quiet = saturn_quiet_hud != 0;
                    }
                }
            }
        }
        else if (state == MENU_STATE_LOAD)
        {
            draw_title_bg();
            draw_patch_ofs(72, 28, Saturn_CachePatch("M_LOADG"));
            draw_slots();
            draw_skull(SLOT_X - 32, SLOT_Y0 + load_cursor * 16 - 5);

            if (edges & BT_MOVEUP)
            {
                if (--load_cursor < 0)
                    load_cursor = Saturn_Save_Slots() - 1;
                S_StartSound(0, sfx_pstop);
            }
            if (edges & BT_MOVEDOWN)
            {
                if (++load_cursor >= Saturn_Save_Slots())
                    load_cursor = 0;
                S_StartSound(0, sfx_pstop);
            }
            if (edges & (BT_START | BT_ATTACK | BT_SPEED))
            {
                if (Saturn_Save_Valid(load_cursor) && Saturn_Save_Read(load_cursor))
                {
                    S_StartSound(0, sfx_pistol);
                    *out_episode = saturn_episode;
                    *out_skill   = saturn_skill;
                    print_centered(160, "LOADING...");
                    I_FinishUpdate();
                    menu_wait_release();
                    menu_free_big_patches();
                    return 2;               /* d_main: start it with the saved loadout */
                }
                S_StartSound(0, sfx_oof);   /* empty slot / other WAD */
            }
            else if (edges & BT_USE)
            {
                S_StartSound(0, sfx_swtchx);
                state = MENU_STATE_MAIN;
                menu_wait_release();
            }
        }
        else if (state == MENU_STATE_READ1)
        {
            Saturn_ClearRect(0, 0, DOOM_SCREENWIDTH, DOOM_FBHEIGHT, 0);
            if (!s_help1_patch)
                s_help1_patch = Saturn_CachePatchBig("HELP1");
            if (s_help1_patch)
                Saturn_DrawPatchFS(0, 0, s_help1_patch);
            if (edges & (BT_START | BT_ATTACK | BT_USE | BT_SPEED))
            {
                state = MENU_STATE_READ2;
                menu_wait_release();
            }
        }
        else if (state == MENU_STATE_READ2)
        {
            Saturn_ClearRect(0, 0, DOOM_SCREENWIDTH, DOOM_FBHEIGHT, 0);
            if (!s_help2_patch)
                s_help2_patch = Saturn_CachePatchBig("HELP2");
            if (s_help2_patch)
                Saturn_DrawPatchFS(0, 0, s_help2_patch);
            if (edges & (BT_START | BT_ATTACK | BT_USE | BT_SPEED))
            {
                state = MENU_STATE_CREDIT;
                menu_wait_release();
            }
        }
        else if (state == MENU_STATE_CREDIT)
        {
            Saturn_ClearRect(0, 0, DOOM_SCREENWIDTH, DOOM_FBHEIGHT, 0);
            if (!s_credit_patch)
                s_credit_patch = Saturn_CachePatchBig("CREDIT");
            if (s_credit_patch)
                Saturn_DrawPatchFS(0, 0, s_credit_patch);
            if (edges & (BT_START | BT_ATTACK | BT_USE | BT_SPEED))
            {
                state = MENU_STATE_MAIN;
                menu_wait_release();
            }
        }

        Saturn_BootRec(8);
        I_FinishUpdate();
        Saturn_BootRec(9);
    }
}

/* ---- Interactive In-Game Pause Menu ---- */
enum {
    PI_RESUME = 0, PI_SAVE, PI_LOAD, PI_WARP, PI_RESTART,
    PI_STRIPS, PI_PERF, PI_DETAIL, PI_QUIT, PI_COUNT
};
#define PAUSE_Y0     34
#define PAUSE_PITCH  14

static int pause_cursor = 0;
static int pause_warp_map = 1;
static int pause_warp_ep  = 1;
static int pause_bg_drawn = 0;   /* TITLEPIC background already in I_VideoBuffer */
static int pause_slots    = 0;   /* 0 = main list, PI_SAVE / PI_LOAD = slot list */
static int pause_slot     = 0;

/* d_main.c / g_game.c: the next warp keeps playersresp (a loaded save) */
extern int saturn_warp_keep_resp;

static void pause_close(void)
{
    extern boolean gamepaused;
    gamepaused  = 0;
    pause_slots = 0;
    menu_free_big_patches();
}

void Saturn_Pause_Init(void)
{
    pause_cursor = 0;
    pause_slots  = 0;
    pause_bg_drawn = 0;
    if (saturn_map >= 1 && saturn_map <= 9)
        pause_warp_map = saturn_map;
    pause_warp_ep = (saturn_episode >= 1 && saturn_episode <= 4) ? saturn_episode : 1;
    S_StartSound(0, sfx_swtchn);
}

/* Slot list (save or load) inside the pause box. */
static void pause_slots_tick(int edges)
{
    int n = Saturn_Save_Slots();

    if (edges & BT_MOVEUP)
    {
        if (--pause_slot < 0)
            pause_slot = n - 1;
        S_StartSound(0, sfx_pstop);
    }
    if (edges & BT_MOVEDOWN)
    {
        if (++pause_slot >= n)
            pause_slot = 0;
        S_StartSound(0, sfx_pstop);
    }
    if (edges & (BT_ATTACK | BT_SPEED | BT_START))
    {
        player_t *p = &players[consoleplayer];

        if (pause_slots == PI_SAVE)
        {
            int ok = Saturn_Save_Write(pause_slot);
            S_StartSound(0, ok ? sfx_pistol : sfx_oof);
            p->message = ok ? "game saved." : "save failed";
            pause_close();
        }
        else if (Saturn_Save_Valid(pause_slot) && Saturn_Save_Read(pause_slot))
        {
            S_StartSound(0, sfx_pistol);
            saturn_warp_episode   = saturn_episode;
            saturn_warp_map       = saturn_map;
            saturn_warp_keep_resp = 1;
            pause_close();
        }
        else
            S_StartSound(0, sfx_oof);   /* empty slot / episode not in this WAD */
    }
    else if (edges & BT_USE)
    {
        S_StartSound(0, sfx_swtchx);
        pause_slots = 0;
    }
}

/* Cheats (2026-11-30). d32xr's pad combos read ticrealbuttons, which this
 * port never fills, so they could not fire. Here, in the pause menu: hold
 * X + Y + Z, then press a direction:
 *   UP    god mode on/off              (iddqd)
 *   RIGHT all weapons, keys, ammo, armour  (idkfa)
 *   DOWN  no clipping on/off           (idclip)
 *   LEFT  automap shows the whole level on/off (iddt)
 * While X+Y+Z are held the menu ignores the pad. 1 = chord held. */
static int pause_cheats(void)
{
    static int prev_dir = 0;
    extern int saturn_am_reveal;
    const int  xyz = BT_PWEAPN | BT_NWEAPN | BT_AUTOMAP;
    int        held = I_ReadControls();
    int        dir, hit;
    player_t  *p = &players[consoleplayer];

    if ((held & xyz) != xyz)
    {
        prev_dir = 0;
        return 0;
    }
    dir = held & (BT_MOVEUP | BT_MOVEDOWN | BT_MOVELEFT | BT_MOVERIGHT);
    hit = dir & ~prev_dir;
    prev_dir = dir;
    if (!hit || !p->mo)
        return 1;

    if (hit & BT_MOVEUP)
    {
        p->cheats ^= CF_GODMODE;
        if (p->cheats & CF_GODMODE)
            p->health = p->mo->health = 100;
        p->message = (p->cheats & CF_GODMODE) ? "degreelessness mode on"
                                              : "degreelessness mode off";
    }
    else if (hit & BT_MOVERIGHT)
    {
        int i;
        p->armorpoints = 200;
        p->armortype   = 2;
        for (i = 0; i < NUMCARDS; i++)
            p->cards[i] = true;
        for (i = 0; i < NUMWEAPONS; i++)
            if (i != wp_supershotgun || sprites[SPR_SGN2].numframes > 0)
                p->weaponowned[i] = true;
        if (!p->backpack)
        {
            p->backpack = true;
            for (i = 0; i < NUMAMMO; i++)
                p->maxammo[i] *= 2;
        }
        for (i = 0; i < NUMAMMO; i++)
            p->ammo[i] = p->maxammo[i];
        p->message = "very happy ammo added";
    }
    else if (hit & BT_MOVEDOWN)
    {
        p->cheats   ^= CF_NOCLIP;
        p->mo->flags = (p->cheats & CF_NOCLIP) ? (p->mo->flags | MF_NOCLIP)
                                               : (p->mo->flags & ~MF_NOCLIP);
        p->message = (p->cheats & CF_NOCLIP) ? "no clipping mode on"
                                             : "no clipping mode off";
    }
    else if (hit & BT_MOVELEFT)
    {
        saturn_am_reveal ^= 1;
        p->message = saturn_am_reveal ? "map revealed" : "map reveal off";
    }
    S_StartSound(0, sfx_itemup);
    return 1;
}

void Saturn_Pause_Tick(int edges)
{
    extern volatile int hw_ad_mode;     /* saturn_hw_render.c: 1 = adaptive detail */

    menu_frame++;

    if (pause_cheats())
        return;

    if (pause_slots)
    {
        pause_slots_tick(edges);
        return;
    }

    if (edges & BT_MOVEUP)
    {
        if (--pause_cursor < 0)
            pause_cursor = PI_COUNT - 1;
        S_StartSound(0, sfx_pstop);
    }
    if (edges & BT_MOVEDOWN)
    {
        if (++pause_cursor >= PI_COUNT)
            pause_cursor = 0;
        S_StartSound(0, sfx_pstop);
    }

    if (pause_cursor == PI_WARP)
    {
        if (edges & (BT_MOVELEFT | BT_STRAFELEFT))
        {
            menu_step_map(&pause_warp_ep, &pause_warp_map, -1);
            S_StartSound(0, sfx_pstop);
        }
        if (edges & (BT_MOVERIGHT | BT_STRAFERIGHT))
        {
            menu_step_map(&pause_warp_ep, &pause_warp_map, 1);
            S_StartSound(0, sfx_pstop);
        }
    }
    else if (pause_cursor == PI_STRIPS && (edges & (BT_MOVELEFT | BT_MOVERIGHT | BT_STRAFELEFT | BT_STRAFERIGHT)))
    {
        Saturn_ToggleWallSubdivision();
        S_StartSound(0, sfx_swtchn);
    }
    else if (pause_cursor == PI_PERF && (edges & (BT_MOVELEFT | BT_MOVERIGHT | BT_STRAFELEFT | BT_STRAFERIGHT)))
    {
        saturn_quiet_hud ^= 1;
        saturn_show_fps  = !saturn_quiet_hud;
        S_StartSound(0, sfx_swtchn);
    }
    else if (pause_cursor == PI_DETAIL && (edges & (BT_MOVELEFT | BT_MOVERIGHT | BT_STRAFELEFT | BT_STRAFERIGHT)))
    {
        hw_ad_mode = !hw_ad_mode;
        S_StartSound(0, sfx_swtchn);
    }

    if (edges & (BT_ATTACK | BT_SPEED | BT_START))
    {
        S_StartSound(0, sfx_pistol);
        switch (pause_cursor)
        {
        case PI_RESUME:
            pause_close();
            break;
        case PI_SAVE:
        case PI_LOAD:
            Saturn_Save_Invalidate();       /* re-read the slots */
            pause_slots = pause_cursor;
            pause_slot  = 0;
            break;
        case PI_WARP:
            saturn_warp_episode = pause_warp_ep;
            saturn_warp_map     = pause_warp_map;
            pause_close();
            break;
        case PI_RESTART:
            saturn_warp_episode = (saturn_episode > 0) ? saturn_episode : 1;
            saturn_warp_map     = (saturn_map > 0) ? saturn_map : 1;
            pause_close();
            break;
        case PI_STRIPS:
            Saturn_ToggleWallSubdivision();
            break;
        case PI_PERF:
            saturn_quiet_hud ^= 1;
            saturn_show_fps  = !saturn_quiet_hud;
            break;
        case PI_DETAIL:
            hw_ad_mode = !hw_ad_mode;
            break;
        case PI_QUIT:
            saturn_quit_to_title = 1;
            pause_close();
            break;
        }
    }
    else if (edges & BT_USE)
    {
        S_StartSound(0, sfx_swtchx);
        pause_close();
    }
}

void Saturn_Pause_Draw(void)
{
    char wline[28];

    Saturn_Vdp1_Enter2D();

    /* Draw background over the 3D viewport rows (0..167) while keeping the
     * status bar (168..223). Only once per pause (2026-11-16): redrawing the
     * full TITLEPIC + clear every frame cost ~100 ms/frame on the SH-2
     * (pause ran at ~6 FPS); I_VideoBuffer keeps it, and only the menu box
     * below changes. */
    if (!pause_bg_drawn)
    {
        Saturn_ClearRect(0, 0, DOOM_SCREENWIDTH, 168, 0);
        if (!s_title_patch)
            s_title_patch = Saturn_CachePatchBig("TITLEPIC");
        if (s_title_patch)
            Saturn_DrawPatch(0, 0, s_title_patch, 0, 168);
        pause_bg_drawn = 1;
    }

    if (pause_slots)
    {
        int i;

        Saturn_ClearRect(28, 6, 264, 156, 0);
        print_centered(14, pause_slots == PI_SAVE ? "SAVE GAME" : "LOAD GAME");
        for (i = 0; i < Saturn_Save_Slots(); i++)
        {
            Saturn_Save_Describe(i, wline, sizeof(wline));
            Saturn_Print(76, 40 + i * 18, wline);
        }
        draw_skull(48, 34 + pause_slot * 18);
        print_centered(148, pause_slots == PI_SAVE ? "SAVES THE LEVEL START" : "B = BACK");
        return;
    }

    Saturn_ClearRect(44, 6, 232, 156, 0);
    draw_centered(10, Saturn_CachePatch("M_PAUSE"));

    Saturn_Print(76, PAUSE_Y0 + PI_RESUME * PAUSE_PITCH, "RESUME GAME");
    Saturn_Print(76, PAUSE_Y0 + PI_SAVE   * PAUSE_PITCH, "SAVE GAME");
    Saturn_Print(76, PAUSE_Y0 + PI_LOAD   * PAUSE_PITCH, "LOAD GAME");

    wline[0] = 'W'; wline[1] = 'A'; wline[2] = 'R'; wline[3] = 'P';
    wline[4] = ' '; wline[5] = 'L'; wline[6] = 'E'; wline[7] = 'V';
    wline[8] = 'E'; wline[9] = 'L'; wline[10] = ':'; wline[11] = ' ';
    wline[12] = 'E'; wline[13] = (char)('0' + pause_warp_ep);
    wline[14] = 'M'; wline[15] = (char)('0' + pause_warp_map);
    wline[16] = 0;
    Saturn_Print(76, PAUSE_Y0 + PI_WARP * PAUSE_PITCH, wline);

    Saturn_Print(76, PAUSE_Y0 + PI_RESTART * PAUSE_PITCH, "RESTART LEVEL");
    Saturn_Print(76, PAUSE_Y0 + PI_STRIPS * PAUSE_PITCH,
                 saturn_wall_subdivision ? "WALL STRIPS: ON" : "WALL STRIPS: OFF");
    Saturn_Print(76, PAUSE_Y0 + PI_PERF * PAUSE_PITCH,
                 (!saturn_quiet_hud || saturn_show_fps) ? "PERF HUD: ON" : "PERF HUD: OFF");
    {
        extern volatile int hw_ad_mode;
        Saturn_Print(76, PAUSE_Y0 + PI_DETAIL * PAUSE_PITCH,
                     hw_ad_mode ? "DETAIL: AUTO" : "DETAIL: FULL");
    }
    Saturn_Print(76, PAUSE_Y0 + PI_QUIT * PAUSE_PITCH, "QUIT TO TITLE");

    draw_skull(48, PAUSE_Y0 - 6 + pause_cursor * PAUSE_PITCH);
}
