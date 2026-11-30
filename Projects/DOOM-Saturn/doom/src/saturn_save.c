/* saturn_save.c — save games in the Saturn's internal backup RAM.
 *
 * Saves follow d32xr (and the other cartridge-era console DOOMs): a slot
 * remembers the LEVEL you are on, the skill, and the loadout you entered
 * that level with (playersresp[0] — health, armour, weapons, ammo,
 * backpack). Loading restarts that level with that loadout. There is no
 * mid-level snapshot: d32xr never had one and serialising every thinker
 * would not fit this port's memory budget.
 *
 * Storage goes through the BIOS backup library (BUP, Sega ST-162: vector
 * table at 0x06000354, BUP_Init at 0x06000358), so the files show up in
 * the Saturn's memory manager and a SAROO stores them on its SD card.
 * One 1-block file per slot: "DOOMSAT_1".."DOOMSAT_6".
 *
 * BUP_Init wants a 16 KB library area + 8 KB work area. Rather than hold
 * 24 KB of High WRAM forever, every save/load borrows d32xr's transient
 * lump scratch_buf (d32xr_stubs.c: Low WRAM 0x00228000, the upper half of
 * the sky block - the sky texture itself stays in the lower 32 KB, which
 * must NOT be touched: it is the only copy). Save/load only runs from the
 * title or pause menus, after any async CD fill has drained, so nothing
 * else is using scratch_buf. BUP is re-initialised on each call.
 */
#include "saturn.h"

#define SAVE_SLOTS      6
#define SAVE_MAGIC      0x44535631u     /* 'DSV1' */

#define BUP_LIB_ADDR    0x00228000u     /* 16 KB  (scratch_buf) */
#define BUP_WORK_ADDR   0x0022C000u     /*  8 KB */
#define BUP_DATA_ADDR   0x0022E000u     /* 1 KB read/write staging, ends < 0x00230000 */

#define BUP_VEC         (*(volatile unsigned int *)0x06000354u)
#define BUP_FN(off)     (*(volatile unsigned int *)(BUP_VEC + (off)))

typedef struct
{
    unsigned short unit_id;
    unsigned short partition;
} bup_cfg_t;

typedef struct
{
    unsigned int totalsize, totalblock, blocksize;
    unsigned int freesize, freeblock, datanum;
} bup_stat_t;

typedef struct
{
    unsigned char  filename[12];
    unsigned char  comment[11];
    unsigned char  language;
    unsigned int   date;
    unsigned int   datasize;
    unsigned short blocksize;
} bup_dir_t;

typedef struct
{
    unsigned int  magic;
    unsigned char episode, map, skill, pad;
    playerresp_t  resp;
    unsigned int  sum;
} save_rec_t;

/* Slot summary for the menus: valid, episode, map, skill. */
static struct { unsigned char valid, episode, map, skill; } save_info[SAVE_SLOTS];
static int save_info_read = 0;

static unsigned int save_sum(const save_rec_t *r)
{
    const unsigned char *b = (const unsigned char *)r;
    unsigned int s = 0x1234u, i;
    for (i = 0; i < (unsigned)offsetof(save_rec_t, sum); i++)
        s = (s << 5) + s + b[i];
    return s;
}

static void save_name(int slot, unsigned char *out12)
{
    static const char base[] = "DOOMSAT_";
    int i;
    for (i = 0; i < 12; i++)
        out12[i] = 0;
    for (i = 0; base[i]; i++)
        out12[i] = (unsigned char)base[i];
    out12[i] = (unsigned char)('1' + slot);
}

/* BUP is CD-block-free BIOS code, but keep it away from an in-flight
 * async CD fill all the same (round-34 rule, i_video.c). */
static int bup_begin(void)
{
    extern int Saturn_CdFillBusy(void);
    static bup_cfg_t cfg[3];
    bup_stat_t st;
    int r, tries = 0;

#ifdef SATURN_WIN32
    (void)cfg; (void)st; (void)r; (void)tries;
    return 0;                       /* PC harness: no BIOS, no backup RAM */
#endif
    while (Saturn_CdFillBusy() && ++tries < 600)
        I_WaitVBL(1);

    ((void (*)(unsigned int *, unsigned int *, bup_cfg_t *))
        (*(volatile unsigned int *)0x06000358u))
        ((unsigned int *)BUP_LIB_ADDR, (unsigned int *)BUP_WORK_ADDR, cfg);

    r = ((int (*)(unsigned int, unsigned int, bup_stat_t *))BUP_FN(12))(0, 64, &st);
    if (r == 2)                                 /* BUP_UNFORMAT: empty anyway */
    {
        ((int (*)(unsigned int))BUP_FN(8))(0);
        r = ((int (*)(unsigned int, unsigned int, bup_stat_t *))BUP_FN(12))(0, 64, &st);
    }
    return r == 0;
}

/* Nothing to give back: scratch_buf is transient. Kept as the one place
 * to add cleanup if the scratch ever moves. */
static void bup_end(void)
{
}

static int bup_read(int slot, save_rec_t *out)
{
    unsigned char name[12];
    unsigned char *data = (unsigned char *)BUP_DATA_ADDR;
    bup_dir_t dir;
    int n;

    save_name(slot, name);
    n = ((int (*)(unsigned int, unsigned char *, unsigned short, bup_dir_t *))BUP_FN(28))
        (0, name, 1, &dir);
    if (n <= 0 || dir.datasize < sizeof(save_rec_t) || dir.datasize > 1024)
        return 0;
    if (((int (*)(unsigned int, unsigned char *, volatile unsigned char *))BUP_FN(20))
            (0, name, data) != 0)
        return 0;
    D_memcpy(out, data, sizeof(*out));
    return out->magic == SAVE_MAGIC && out->sum == save_sum(out);
}

static void save_refresh(void)
{
    int i;
    save_rec_t r;

    D_memset(save_info, 0, sizeof(save_info));
    save_info_read = 1;
    if (bup_begin())
        for (i = 0; i < SAVE_SLOTS; i++)
            if (bup_read(i, &r))
            {
                save_info[i].valid   = 1;
                save_info[i].episode = r.episode;
                save_info[i].map     = r.map;
                save_info[i].skill   = r.skill;
            }
    bup_end();
}

int Saturn_Save_Slots(void)
{
    return SAVE_SLOTS;
}

/* Menu text for a slot: "E1M3  HURT ME PLENTY" / "EMPTY SLOT". */
void Saturn_Save_Describe(int slot, char *out, int cap)
{
    static const char *const sk[5] = {
        "BABY", "EASY", "MEDIUM", "HARD", "NIGHTMARE"
    };
    int n = 0;
    const char *s;

    if (!save_info_read)
        save_refresh();
    if (slot < 0 || slot >= SAVE_SLOTS || !save_info[slot].valid)
        s = "EMPTY SLOT";
    else
    {
        out[n++] = 'E';
        out[n++] = (char)('0' + save_info[slot].episode);
        out[n++] = 'M';
        out[n++] = (char)('0' + save_info[slot].map);
        out[n++] = ' ';
        out[n++] = ' ';
        s = sk[save_info[slot].skill < 5 ? save_info[slot].skill : 2];
    }
    while (*s && n < cap - 1)
        out[n++] = *s++;
    out[n] = 0;
}

int Saturn_Save_Valid(int slot)
{
    if (!save_info_read)
        save_refresh();
    return slot >= 0 && slot < SAVE_SLOTS && save_info[slot].valid;
}

/* Re-read the slot list next time (call when a menu opens). */
void Saturn_Save_Invalidate(void)
{
    save_info_read = 0;
}

/* Save the current level + its starting loadout. 1 = written. */
int Saturn_Save_Write(int slot)
{
    unsigned char *data = (unsigned char *)BUP_DATA_ADDR;
    save_rec_t r;
    bup_dir_t  dir;
    int        i, ok;

    if (slot < 0 || slot >= SAVE_SLOTS || !playersresp)
        return 0;
    D_memset(&r, 0, sizeof(r));
    r.magic   = SAVE_MAGIC;
    r.episode = (unsigned char)saturn_episode;
    r.map     = (unsigned char)saturn_map;
    r.skill   = (unsigned char)saturn_skill;
    r.resp    = playersresp[0];
    r.sum     = save_sum(&r);

    if (!bup_begin())
    {
        bup_end();
        return 0;
    }
    D_memset(&dir, 0, sizeof(dir));
    save_name(slot, dir.filename);
    {
        /* comment shown by the BIOS memory manager: "DOOM E1M3" */
        static const char c[] = "DOOM E1M1";
        for (i = 0; c[i]; i++)
            dir.comment[i] = (unsigned char)c[i];
        dir.comment[6] = (unsigned char)('0' + r.episode);
        dir.comment[8] = (unsigned char)('0' + r.map);
    }
    dir.language = 1;                   /* English */
    dir.date     = 0;
    dir.datasize = sizeof(r);
    D_memcpy(data, &r, sizeof(r));
    ok = ((int (*)(unsigned int, bup_dir_t *, volatile unsigned char *, unsigned char))BUP_FN(16))
         (0, &dir, data, 0) == 0;       /* mode 0 = overwrite */
    if (ok)
        ok = ((int (*)(unsigned int, unsigned char *, volatile unsigned char *))BUP_FN(32))
             (0, dir.filename, data) == 0;      /* BUP_Verify */
    bup_end();
    save_info_read = 0;
    return ok;
}

/* Load a slot: sets saturn_episode/map/skill and playersresp[0]. The
 * caller starts the level with saturn_new_game = 0 so the loadout is
 * restored. 1 = loaded; 0 = empty/corrupt/episode not in this WAD. */
int Saturn_Save_Read(int slot)
{
    save_rec_t r;
    char       lump[5];

    if (slot < 0 || slot >= SAVE_SLOTS || !playersresp)
        return 0;
    {
        int got = bup_begin() && bup_read(slot, &r);
        bup_end();
        if (!got)
            return 0;
    }
    if (r.episode < 1 || r.episode > 4 || r.map < 1 || r.map > 9 || r.skill > 4)
        return 0;
    lump[0] = 'E'; lump[1] = (char)('0' + r.episode);
    lump[2] = 'M'; lump[3] = (char)('0' + r.map); lump[4] = 0;
    if (W_CheckNumForName(lump) < 0)
        return 0;                       /* e.g. a retail save on shareware */

    saturn_episode  = r.episode;
    saturn_map      = r.map;
    saturn_skill    = r.skill;
    playersresp[0]  = r.resp;
    return 1;
}

/* ---- settings file "DOOMSAT_CF" (2026-11-30) ----
 * Sound / music volume and the perf-HUD switch, so they survive a power
 * cycle. Read once when the title menu first opens, written when the
 * Options screen is left with something changed. */
#define CFG_MAGIC  0x44434631u      /* 'DCF1' */
typedef struct
{
    unsigned int  magic;
    unsigned char sfx, music, quiet_hud, pad;
    unsigned int  sum;
} cfg_rec_t;

static unsigned int cfg_sum(const cfg_rec_t *c)
{
    return c->magic ^ ((unsigned)c->sfx << 4) ^ ((unsigned)c->music << 12)
         ^ ((unsigned)c->quiet_hud << 20) ^ 0x5A5A1234u;
}

static const unsigned char cfg_name[12] = "DOOMSAT_CF";

void Saturn_Config_Load(void)
{
    extern int  saturn_sfx_volume, saturn_music_volume;
    extern int  saturn_quiet_hud, saturn_show_fps;
    extern void Saturn_Music_SetVolume(int vol);
    unsigned char *data = (unsigned char *)BUP_DATA_ADDR;
    unsigned char  name[12];
    bup_dir_t      dir;
    cfg_rec_t      c;
    int            ok = 0;

    D_memcpy(name, cfg_name, 12);
    if (bup_begin()
        && ((int (*)(unsigned int, unsigned char *, unsigned short, bup_dir_t *))BUP_FN(28))
               (0, name, 1, &dir) > 0
        && dir.datasize >= sizeof(c) && dir.datasize <= 1024
        && ((int (*)(unsigned int, unsigned char *, volatile unsigned char *))BUP_FN(20))
               (0, name, data) == 0)
    {
        D_memcpy(&c, data, sizeof(c));
        ok = c.magic == CFG_MAGIC && c.sum == cfg_sum(&c)
          && c.sfx <= 15 && c.music <= 15 && c.quiet_hud <= 1;
    }
    bup_end();
    if (!ok)
        return;
    saturn_sfx_volume   = c.sfx;
    saturn_music_volume = c.music;
    saturn_quiet_hud    = c.quiet_hud;
    saturn_show_fps     = !c.quiet_hud;
    Saturn_Music_SetVolume(saturn_music_volume);
}

int Saturn_Config_Save(void)
{
    extern int saturn_sfx_volume, saturn_music_volume, saturn_quiet_hud;
    unsigned char *data = (unsigned char *)BUP_DATA_ADDR;
    bup_dir_t      dir;
    cfg_rec_t      c;
    int            ok;

    D_memset(&c, 0, sizeof(c));
    c.magic     = CFG_MAGIC;
    c.sfx       = (unsigned char)saturn_sfx_volume;
    c.music     = (unsigned char)saturn_music_volume;
    c.quiet_hud = (unsigned char)(saturn_quiet_hud != 0);
    c.sum       = cfg_sum(&c);

    if (!bup_begin())
    {
        bup_end();
        return 0;
    }
    D_memset(&dir, 0, sizeof(dir));
    D_memcpy(dir.filename, cfg_name, 12);
    {
        static const char cm[] = "DOOM CFG";
        int i;
        for (i = 0; cm[i]; i++)
            dir.comment[i] = (unsigned char)cm[i];
    }
    dir.language = 1;
    dir.datasize = sizeof(c);
    D_memcpy(data, &c, sizeof(c));
    ok = ((int (*)(unsigned int, bup_dir_t *, volatile unsigned char *, unsigned char))BUP_FN(16))
         (0, &dir, data, 0) == 0;
    bup_end();
    return ok;
}