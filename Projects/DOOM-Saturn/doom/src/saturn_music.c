/* saturn_music.c - DOOM MUS music on the SCSP's built-in FM synthesis.
 *
 * 2026-11-29. Recreates the AdLib/OPL2 ("DMX OPL") music: every MIDI note
 * is a two-operator FM voice (modulator slot -> carrier slot) built from
 * the WAD's own GENMIDI instrument bank, played on SCSP slots 8..31
 * (12 voices; slots 0..7 stay the sound effects of s_sound.c).
 *
 * SCSP FM (ST-077 Saturn SCSP User's Manual, ch.4 "FM Modulation Control
 * Register"): a slot's output goes to the sound stack; another slot reads
 * it through MDXSL/MDYSL (relative slot number, two's complement, MSB
 * selects the sample generation) and adds it, scaled by MDL, to its
 * waveform read address. With a 1024-sample sine cycle MDL=9 is +-pi,
 * MDL=A +-2pi ... MDL=C +-8pi. The shift wraps at 1K words, so 3 cycles
 * of waveform (SA on the middle one) cover any depth.
 *
 * OPL -> SCSP mapping (both Yamaha, same 64-step EG rate scale):
 *   OPL TL (0.75 dB)  -> SCSP TL x2 (0.375 dB)
 *   OPL AR/DR/RR (4b) -> SCSP AR/D1R/RR (5b) x2, 15 -> 31
 *   OPL SL (3 dB)     -> SCSP DL (3 dB), 15 -> 31
 *   OPL EGT=0         -> D2R = RR (decays on at the release rate)
 *   OPL feedback FB   -> modulator self-modulation, MDL = FB + 4
 *   OPL FM connection -> carrier MDL = C (OPL modulator full scale = +-4
 *                        cycles); additive connection -> both slots audible
 *   OPL waveforms 0-3 -> four 8-bit tables in sound RAM
 *
 * Timing: the MUS score runs at 140 Hz; Saturn_Music_VBlank() is called
 * from the VBlank-IN callback and runs 140/60 ticks per call, so the
 * music keeps time whatever the frame rate is.
 *
 * Memory: waveform tables (12 KB) and the current song live in SCSP sound
 * RAM above the sound effects (S_SoundRamTop()). Shareware DOOM1.WAD
 * leaves ~110 KB there; a song that does not fit is skipped.
 */

#include "doomdef.h"

#ifndef SATURN_WIN32
#include <jo/jo.h>

#define SCSP_RAM_BASE      0x25A00000u
#define SCSP_RAM_LIMIT     0x00080000u
#define SCSP_SLOT_BASE     0x25B00000u

/* Direct send level of the audible operators (7 = 0 dB, each step -6 dB).
 * 6 clipped the E1M1 mix in 5thPlanet (peaks at 32767), so 5 (-12 dB). */
#ifndef MUS_DISDL
#define MUS_DISDL          5u
#endif

#define MUS_FIRST_SLOT     8
#define MUS_VOICES         12

#define WAVE_CYCLE         1024u          /* samples per cycle */
#define WAVE_BYTES         (3u * WAVE_CYCLE)  /* 8-bit, 3 cycles */
#define NUM_WAVES          4

#define GENMIDI_INSTRS     175
#define MUS_CHANNELS       16
#define MUS_PERC_CHANNEL   15

/* pitch index = 1/384 octave (1/32 semitone). Index 0 = MIDI note 0
 * (8.1758 Hz); SCSP OCT=0/FNS=0 with a 1024-sample cycle is
 * 44100/1024 = 43.066 Hz = index 920.5 */
#define PITCH_BASE         920

int  S_SoundRamTop(void);   /* s_sound.c: first free byte above the sfx */
extern volatile unsigned int saturn_vbl_count;

/* ----------------------------------------------------------------------- */

typedef struct
{
    uint16_t r08;          /* D2R/D1R/AR */
    uint16_t r0A;          /* KRS/DL/RR */
    uint8_t  tl;           /* SCSP TL (OPL level x2) */
    uint8_t  wave;         /* 0..3 */
    int16_t  mult_off;     /* pitch index offset of the OPL multiplier */
} mus_op_t;

typedef struct
{
    mus_op_t op[2];        /* 0 = modulator, 1 = carrier */
    uint8_t  fb_mdl;       /* modulator self-feedback MDL (0 = none) */
    uint8_t  additive;     /* OPL connection bit: both operators audible */
    int16_t  note_off;     /* GENMIDI base note offset (semitones) */
} mus_patch_t;

typedef struct
{
    uint16_t    flags;     /* 1 fixed pitch, 4 double voice */
    uint8_t     fixed_note;
    uint8_t     fine_tune; /* voice 2 detune, 128 = none */
    mus_patch_t v[2];
} mus_instr_t;

typedef struct
{
    uint8_t  in_use;
    uint8_t  channel;
    uint8_t  key;          /* MUS note number that started it */
    uint8_t  voice2;       /* plays GENMIDI voice 2 of the instrument */
    uint8_t  note;         /* final note after offsets */
    uint8_t  vel;
    uint16_t base0[2];     /* slot reg 0x00 without KB/KYONEX */
    uint32_t age;
    const mus_instr_t *ins;
} mus_voice_t;

typedef struct
{
    uint8_t instr;
    uint8_t volume;
    int8_t  bend;          /* -64..+64 = -2..+2 semitones */
    uint8_t vel;           /* last note velocity */
} mus_chan_t;

static mus_instr_t *mus_bank;          /* GENMIDI, converted */
static int          mus_ok;            /* driver initialised */
static uint32_t     mus_wave_base;     /* sound RAM offset of the tables */
static uint32_t     mus_song_base;     /* sound RAM offset of the song */
static uint32_t     mus_song_cap;      /* bytes available for songs */
static uint16_t     mus_fns[384];      /* FNS per 1/384 octave */

static mus_voice_t  mus_voice[MUS_VOICES];
static mus_chan_t   mus_chan[MUS_CHANNELS];
static uint32_t     mus_age;

/* sequencer state (touched by the VBlank ISR while mus_playing) */
static volatile int mus_playing;
static volatile int mus_paused;
static int          mus_looping;
static uint32_t     mus_score_start;   /* offsets inside the song */
static uint32_t     mus_score_end;
static uint32_t     mus_pos;
static int32_t      mus_wait;          /* ticks until the next event group */
static uint32_t     mus_tick_acc;
static int          mus_master_atten;  /* extra SCSP TL on every carrier */
static char         mus_cur_name[9];

/* HUD/profiling */
unsigned int saturn_music_notes;       /* note-ons since boot */
unsigned int saturn_music_active;      /* voices keyed right now */

/* Chocolate Doom i_oplmusic.c volume curve (DMX) */
static const uint8_t mus_vol_map[128] =
{
      0,   1,   3,   5,   6,   8,  10,  11,  13,  14,  16,  17,  19,  20,  22,  23,
     25,  26,  27,  29,  30,  32,  33,  34,  36,  37,  39,  41,  43,  45,  47,  49,
     50,  52,  54,  55,  57,  59,  60,  61,  63,  64,  66,  67,  68,  69,  71,  72,
     73,  74,  75,  76,  77,  79,  80,  81,  82,  83,  84,  84,  85,  86,  87,  88,
     89,  90,  91,  92,  92,  93,  94,  95,  96,  96,  97,  98,  99,  99, 100, 101,
    101, 102, 103, 103, 104, 105, 105, 106, 107, 107, 108, 109, 109, 110, 110, 111,
    112, 112, 113, 113, 114, 114, 115, 115, 116, 117, 117, 118, 118, 119, 119, 120,
    120, 121, 121, 122, 122, 123, 123, 123, 124, 124, 125, 125, 126, 126, 127, 127
};

/* round(384 * log2(OPL multiplier)), multiplier 0 = 0.5 */
static const int16_t mus_mult_off[16] =
{
    -384, 0, 384, 609, 768, 892, 993, 1078, 1152, 1217, 1276, 1276, 1377, 1377, 1500, 1500
};

/* ----------------------------------------------------------------------- */

static inline volatile uint16_t *slot_regs(int slot)
{
    return (volatile uint16_t *)(SCSP_SLOT_BASE + (unsigned)slot * 0x20u);
}

static inline uint8_t song_byte(uint32_t off)
{
    volatile const uint16_t *w =
        (volatile const uint16_t *)(SCSP_RAM_BASE + ((mus_song_base + off) & ~1u));
    uint16_t v = *w;
    return (off & 1u) ? (uint8_t)v : (uint8_t)(v >> 8);
}

static uint16_t pitch_word(int index)
{
    int rel = index - PITCH_BASE;
    int oct, i;
    if (rel < -8 * 384) rel = -8 * 384;
    if (rel > 8 * 384 - 1) rel = 8 * 384 - 1;
    oct = (rel >= 0) ? (rel / 384) : -((-rel + 383) / 384);
    i   = rel - oct * 384;
    return (uint16_t)((((unsigned)oct & 0xFu) << 11) | mus_fns[i]);
}

static void build_fns_table(void)
{
    /* 2^(i/384) in 2.30 fixed point by repeated multiplication */
    const uint64_t step = 1075681754ull;   /* round(2^30 * 2^(1/384)) */
    uint64_t r = 1ull << 30;
    int i;
    for (i = 0; i < 384; i++)
    {
        uint32_t f = (uint32_t)(((r - (1ull << 30)) * 1024ull + (1ull << 29)) >> 30);
        mus_fns[i] = (uint16_t)(f > 1023 ? 1023 : f);
        r = (r * step) >> 30;
    }
}

static void build_waves(void)
{
    int w, c, i;
    for (w = 0; w < NUM_WAVES; w++)
    {
        volatile uint16_t *dst =
            (volatile uint16_t *)(SCSP_RAM_BASE + mus_wave_base + (uint32_t)w * WAVE_BYTES);
        for (c = 0; c < 3; c++)
        {
            for (i = 0; i < (int)WAVE_CYCLE; i += 2)
            {
                int k, s[2];
                for (k = 0; k < 2; k++)
                {
                    int ii = i + k;
                    int v = (int)((finesine(ii << 3) * 127) >> FRACBITS); /* sin(2pi ii/1024) */
                    int q = ii >> 8;                                      /* quarter 0..3 */
                    switch (w)
                    {
                    case 1: if (v < 0) v = 0; break;                     /* half sine */
                    case 2: if (v < 0) v = -v; break;                    /* abs sine */
                    case 3: if (q & 1) v = 0; else if (v < 0) v = -v; break; /* quarter sine */
                    default: break;
                    }
                    s[k] = v & 0xFF;
                }
                dst[(c * WAVE_CYCLE + (unsigned)i) >> 1] = (uint16_t)((s[0] << 8) | s[1]);
            }
        }
    }
}

static void convert_op(mus_op_t *o, const byte *p)
{
    /* GENMIDI op: [0]=reg20 [1]=reg60 [2]=reg80 [3]=wave [4]=ksl [5]=level */
    int r20 = p[0], r60 = p[1], r80 = p[2];
    int ar = r60 >> 4, dr = r60 & 15, sl = r80 >> 4, rr = r80 & 15;
    int AR  = ar ? (ar == 15 ? 31 : ar * 2) : 0;
    int D1R = dr ? (dr == 15 ? 31 : dr * 2) : 0;
    int RR  = rr ? (rr == 15 ? 31 : rr * 2) : 0;
    int D2R = (r20 & 0x20) ? 0 : RR;
    int DL  = (sl == 15) ? 31 : sl;
    int lvl = p[5] & 0x3F;

    o->r08      = (uint16_t)((D2R << 11) | (D1R << 6) | AR);
    o->r0A      = (uint16_t)((0xF << 10) | (DL << 5) | RR);      /* KRS off */
    o->tl       = (uint8_t)(lvl * 2);
    o->wave     = (uint8_t)(p[3] & 3);
    o->mult_off = mus_mult_off[r20 & 15];
}

static int load_genmidi(void)
{
    int lump = W_CheckNumForName("GENMIDI");
    const byte *g;
    int i, v;

    if (lump < 0 || W_LumpLength(lump) < 8 + GENMIDI_INSTRS * 36)
        return 0;
    if (!mus_bank)
        mus_bank = (mus_instr_t *)jo_malloc(sizeof(mus_instr_t) * GENMIDI_INSTRS);
    if (!mus_bank)
        return 0;

    g = (const byte *)W_POINTLUMPNUM(lump);
    if (!g || g[0] != '#' || g[1] != 'O' || g[2] != 'P' || g[3] != 'L')
        return 0;
    g += 8;
    for (i = 0; i < GENMIDI_INSTRS; i++, g += 36)
    {
        mus_instr_t *in = &mus_bank[i];
        in->flags      = (uint16_t)(g[0] | (g[1] << 8));
        in->fine_tune  = g[2];
        in->fixed_note = g[3];
        for (v = 0; v < 2; v++)
        {
            const byte *vp = g + 4 + v * 16;
            mus_patch_t *pt = &in->v[v];
            int fb = (vp[6] >> 1) & 7;
            convert_op(&pt->op[0], vp + 0);
            convert_op(&pt->op[1], vp + 7);
            pt->fb_mdl   = (uint8_t)(fb ? fb + 4 : 0);
            pt->additive = (uint8_t)(vp[6] & 1);
            pt->note_off = (int16_t)(vp[14] | (vp[15] << 8));
        }
    }
    return 1;
}

/* ----------------------------------------------------------------------- */
/* voices */

static void kyonex(int slot, uint16_t base0, int keyon)
{
    slot_regs(slot)[0] = (uint16_t)(base0 | (keyon ? 0x0800u : 0u) | 0x1000u);
}

static void voice_off(mus_voice_t *vc, int idx)
{
    int m = MUS_FIRST_SLOT + idx * 2;
    slot_regs(m)[0] = vc->base0[0];                 /* KB=0 */
    kyonex(m + 1, vc->base0[1], 0);                 /* KB=0 + execute */
    if (vc->in_use && saturn_music_active) saturn_music_active--;
    vc->in_use = 0;
    vc->age = ++mus_age;
}

static int carrier_tl(const mus_patch_t *pt, int opi, int vel, int chanvol)
{
    int tl = pt->op[opi].tl;
    if (opi == 1 || pt->additive)
    {
        int v = (vel * chanvol) / 127;
        int opl = tl >> 1;
        if (v > 127) v = 127;
        opl = 0x3F - ((0x3F - opl) * mus_vol_map[v]) / 128;
        tl = opl * 2 + mus_master_atten;
    }
    return tl > 255 ? 255 : tl;
}

static int voice_pitch_index(const mus_voice_t *vc)
{
    int idx = (int)vc->note * 32 + mus_chan[vc->channel].bend;
    if (vc->voice2)
        idx += (int)(vc->ins->fine_tune >> 1) - 64;
    return idx;
}

static void voice_program(mus_voice_t *vc, int idx)
{
    const mus_patch_t *pt = &vc->ins->v[vc->voice2];
    const mus_chan_t  *ch = &mus_chan[vc->channel];
    int pidx = voice_pitch_index(vc);
    int o;

    for (o = 0; o < 2; o++)
    {
        const mus_op_t *op = &pt->op[o];
        int slot = MUS_FIRST_SLOT + idx * 2 + o;
        volatile uint16_t *s = slot_regs(slot);
        uint32_t sa = mus_wave_base + (uint32_t)op->wave * WAVE_BYTES + WAVE_CYCLE;
        uint16_t mdl;
        int audible = (o == 1) || pt->additive;

        vc->base0[o] = (uint16_t)((1u << 5) | (1u << 4) | ((sa >> 16) & 0xFu)); /* normal loop, 8-bit */
        s[0x00 >> 1] = vc->base0[o];                       /* KB=0 while programming */
        s[0x02 >> 1] = (uint16_t)(sa & 0xFFFFu);
        s[0x04 >> 1] = 0;                                  /* LSA */
        s[0x06 >> 1] = (uint16_t)WAVE_CYCLE;               /* LEA */
        s[0x08 >> 1] = op->r08;
        s[0x0A >> 1] = op->r0A;
        s[0x0C >> 1] = (uint16_t)carrier_tl(pt, o, vc->vel, ch->volume);
        if (o == 0)                                        /* modulator: self feedback */
            mdl = pt->fb_mdl ? (uint16_t)((pt->fb_mdl << 12) | (0x20u << 6) | 0x00u) : 0;
        else if (!pt->additive)                            /* carrier <- modulator (slot-1) */
            mdl = (uint16_t)((0xCu << 12) | (0x1Fu << 6) | 0x1Fu);
        else
            mdl = 0;
        s[0x0E >> 1] = mdl;
        s[0x10 >> 1] = pitch_word(pidx + op->mult_off);
        s[0x12 >> 1] = 0;                                  /* LFO off */
        s[0x14 >> 1] = 0;
        s[0x16 >> 1] = audible ? (uint16_t)(MUS_DISDL << 13) : 0; /* direct send, centre */
    }
}

static mus_voice_t *voice_alloc(int *out_idx)
{
    int i, best = -1;
    uint32_t best_age = 0xFFFFFFFFu;
    /* free voice released longest ago */
    for (i = 0; i < MUS_VOICES; i++)
        if (!mus_voice[i].in_use && mus_voice[i].age < best_age)
        { best = i; best_age = mus_voice[i].age; }
    if (best < 0)
    {
        /* steal: prefer a voice-2 (detune layer), else the oldest */
        for (i = 0; i < MUS_VOICES; i++)
            if (mus_voice[i].voice2 && mus_voice[i].age < best_age)
            { best = i; best_age = mus_voice[i].age; }
        if (best < 0)
            for (i = 0; i < MUS_VOICES; i++)
                if (mus_voice[i].age < best_age)
                { best = i; best_age = mus_voice[i].age; }
        voice_off(&mus_voice[best], best);
    }
    *out_idx = best;
    return &mus_voice[best];
}

static int free_voices(void)
{
    int i, n = 0;
    for (i = 0; i < MUS_VOICES; i++)
        if (!mus_voice[i].in_use) n++;
    return n;
}

static void note_on(int channel, int key, int vel)
{
    const mus_instr_t *ins;
    int note = key, nv, v;

    if (channel == MUS_PERC_CHANNEL)
    {
        if (key < 35 || key > 81) return;
        ins = &mus_bank[128 + key - 35];
    }
    else
        ins = &mus_bank[mus_chan[channel].instr & 127];

    if (ins->flags & 1)
        note = ins->fixed_note;

    nv = ((ins->flags & 4) && free_voices() >= 2) ? 2 : 1;
    for (v = 0; v < nv; v++)
    {
        int idx, n = note + ins->v[v].note_off;
        mus_voice_t *vc;
        while (n < 0)  n += 12;
        while (n > 95) n -= 12;
        vc = voice_alloc(&idx);
        vc->channel = (uint8_t)channel;
        vc->key     = (uint8_t)key;
        vc->voice2  = (uint8_t)v;
        vc->note    = (uint8_t)n;
        vc->vel     = (uint8_t)vel;
        vc->ins     = ins;
        voice_program(vc, idx);
        slot_regs(MUS_FIRST_SLOT + idx * 2)[0] = (uint16_t)(vc->base0[0] | 0x0800u);
        kyonex(MUS_FIRST_SLOT + idx * 2 + 1, vc->base0[1], 1);
        vc->in_use = 1;
        vc->age = ++mus_age;
        saturn_music_active++;
        saturn_music_notes++;
    }
}

static void note_off(int channel, int key)
{
    int i;
    for (i = 0; i < MUS_VOICES; i++)
        if (mus_voice[i].in_use && mus_voice[i].channel == channel && mus_voice[i].key == key)
            voice_off(&mus_voice[i], i);
}

static void all_notes_off(int channel)  /* channel < 0 = every channel */
{
    int i;
    for (i = 0; i < MUS_VOICES; i++)
        if (mus_voice[i].in_use && (channel < 0 || mus_voice[i].channel == channel))
            voice_off(&mus_voice[i], i);
}

static void update_channel_pitch(int channel)
{
    int i;
    for (i = 0; i < MUS_VOICES; i++)
    {
        mus_voice_t *vc = &mus_voice[i];
        if (vc->in_use && vc->channel == channel)
        {
            const mus_patch_t *pt = &vc->ins->v[vc->voice2];
            int pidx = voice_pitch_index(vc);
            slot_regs(MUS_FIRST_SLOT + i * 2)[0x10 >> 1]     = pitch_word(pidx + pt->op[0].mult_off);
            slot_regs(MUS_FIRST_SLOT + i * 2 + 1)[0x10 >> 1] = pitch_word(pidx + pt->op[1].mult_off);
        }
    }
}

static void update_channel_volume(int channel)
{
    int i;
    for (i = 0; i < MUS_VOICES; i++)
    {
        mus_voice_t *vc = &mus_voice[i];
        if (vc->in_use && vc->channel == channel)
        {
            const mus_patch_t *pt = &vc->ins->v[vc->voice2];
            slot_regs(MUS_FIRST_SLOT + i * 2 + 1)[0x0C >> 1] =
                (uint16_t)carrier_tl(pt, 1, vc->vel, mus_chan[channel].volume);
            if (pt->additive)
                slot_regs(MUS_FIRST_SLOT + i * 2)[0x0C >> 1] =
                    (uint16_t)carrier_tl(pt, 0, vc->vel, mus_chan[channel].volume);
        }
    }
}

static void reset_channels(void)
{
    int c;
    for (c = 0; c < MUS_CHANNELS; c++)
    {
        mus_chan[c].instr  = 0;
        mus_chan[c].volume = 100;
        mus_chan[c].bend   = 0;
        mus_chan[c].vel    = 100;
    }
}

/* ----------------------------------------------------------------------- */
/* MUS sequencer */

static void mus_rewind(void)
{
    mus_pos  = mus_score_start;
    mus_wait = 0;
}

/* run one event group; returns 0 at score end with no loop */
static int mus_step(void)
{
    for (;;)
    {
        uint8_t ev, ch, type;
        if (mus_pos >= mus_score_end)
            goto score_end;
        ev   = song_byte(mus_pos++);
        ch   = ev & 15;
        type = (ev >> 4) & 7;
        switch (type)
        {
        case 0:  /* release note */
            note_off(ch, song_byte(mus_pos++) & 127);
            break;
        case 1:  /* play note */
        {
            uint8_t k = song_byte(mus_pos++);
            if (k & 0x80)
                mus_chan[ch].vel = song_byte(mus_pos++) & 127;
            note_on(ch, k & 127, mus_chan[ch].vel);
            break;
        }
        case 2:  /* pitch bend 0..255, 128 = centre, +-2 semitones */
            mus_chan[ch].bend = (int8_t)(((int)song_byte(mus_pos++) - 128) / 2);
            update_channel_pitch(ch);
            break;
        case 3:  /* system event */
        {
            uint8_t c = song_byte(mus_pos++) & 127;
            if (c == 10 || c == 11) all_notes_off(ch);
            else if (c == 14) { mus_chan[ch].volume = 100; mus_chan[ch].bend = 0; }
            break;
        }
        case 4:  /* controller */
        {
            uint8_t c = song_byte(mus_pos++) & 127;
            uint8_t v = song_byte(mus_pos++) & 127;
            if (c == 0)      mus_chan[ch].instr = v;
            else if (c == 3) { mus_chan[ch].volume = v; update_channel_volume(ch); }
            break;
        }
        case 5:  /* end of measure */
            break;
        case 6:  /* score end */
            goto score_end;
        default:
            break;
        }
        if (ev & 0x80)
        {
            /* delay: variable-length 7-bit groups */
            uint32_t d = 0;
            uint8_t b;
            do {
                b = song_byte(mus_pos++);
                d = (d << 7) | (b & 127);
            } while ((b & 0x80) && mus_pos < mus_score_end);
            mus_wait = (int32_t)d;
            return 1;
        }
    }
score_end:
    if (mus_looping)
    {
        mus_rewind();
        mus_wait = 1;
        return 1;
    }
    all_notes_off(-1);
    return 0;
}

void Saturn_Music_VBlank(void)
{
    static int was_game_paused;

    if (!mus_playing || mus_paused)
        return;
    /* the pause menu pauses the music, like DOOM's I_PauseSong */
    if (gamepaused)
    {
        if (!was_game_paused)
            all_notes_off(-1);
        was_game_paused = 1;
        return;
    }
    was_game_paused = 0;
    mus_tick_acc += 140u;
    while (mus_tick_acc >= 60u)
    {
        mus_tick_acc -= 60u;
        while (mus_wait <= 0)
        {
            if (!mus_step())
            {
                mus_playing = 0;
                return;
            }
        }
        mus_wait--;
    }
}

/* ----------------------------------------------------------------------- */
/* API (main thread) */

void Saturn_Music_Init(void)
{
    uint32_t top;
    int i;

    mus_ok = 0;
    top = ((uint32_t)S_SoundRamTop() + 3u) & ~3u;
    if (top + NUM_WAVES * WAVE_BYTES + 4096u > SCSP_RAM_LIMIT)
        return;
    mus_wave_base = top;
    mus_song_base = (top + NUM_WAVES * WAVE_BYTES + 3u) & ~3u;
    mus_song_cap  = SCSP_RAM_LIMIT - mus_song_base;

    build_fns_table();
    build_waves();
    if (!load_genmidi())
        return;

    for (i = 0; i < MUS_VOICES; i++)
    {
        mus_voice[i].in_use = 0;
        mus_voice[i].age    = 0;
        mus_voice[i].base0[0] = mus_voice[i].base0[1] = 0x0030u;
    }
    reset_channels();
    mus_master_atten = 0;
    mus_ok = 1;
}

void Saturn_Music_Stop(void)
{
    mus_playing = 0;            /* ISR stops touching the slots first */
    if (mus_ok)
        all_notes_off(-1);
    mus_cur_name[0] = 0;
}

void Saturn_Music_Pause(int pause)
{
    if (!mus_ok) return;
    if (pause && !mus_paused)
    {
        mus_paused = 1;
        all_notes_off(-1);
    }
    else if (!pause)
        mus_paused = 0;
}

/* 0 (silent) .. 15 (full) */
void Saturn_Music_SetVolume(int vol)
{
    if (vol < 0) vol = 0;
    if (vol > 15) vol = 15;
    mus_master_atten = vol ? (15 - vol) * 6 : 255;
}

int Saturn_Music_PlayByName(const char *name, int looping)
{
    char nm[9];
    int lump, len, i;
    const byte *src;
    uint32_t score_len, score_start;

    if (!mus_ok || !name)
        return 0;
    for (i = 0; i < 8 && name[i]; i++)
        nm[i] = (char)((name[i] >= 'a' && name[i] <= 'z') ? name[i] - 32 : name[i]);
    nm[i] = 0;

    /* same song already playing: leave it running (warp/restart) */
    if (mus_playing && !D_strncasecmp(nm, mus_cur_name, 8))
        return 1;

    Saturn_Music_Stop();

    /* the AdLib/OPL title tune */
    lump = -1;
    if (!D_strncasecmp(nm, "D_INTRO", 8))
        lump = W_CheckNumForName("D_INTROA");
    if (lump < 0)
        lump = W_CheckNumForName(nm);
    if (lump < 0)
        return 0;
    len = W_LumpLength(lump);
    if (len < 16 || (uint32_t)len > mus_song_cap)
        return 0;
    src = (const byte *)W_POINTLUMPNUM(lump);
    if (!src || src[0] != 'M' || src[1] != 'U' || src[2] != 'S' || src[3] != 0x1A)
        return 0;

    score_len   = (uint32_t)(src[4] | (src[5] << 8));
    score_start = (uint32_t)(src[6] | (src[7] << 8));
    if (score_start >= (uint32_t)len)
        return 0;
    if (score_start + score_len > (uint32_t)len)
        score_len = (uint32_t)len - score_start;

    {
        volatile uint16_t *dst = (volatile uint16_t *)(SCSP_RAM_BASE + mus_song_base);
        int words = (len + 1) >> 1;
        for (i = 0; i < words; i++)
        {
            int a = src[i * 2];
            int b = (i * 2 + 1 < len) ? src[i * 2 + 1] : 0;
            dst[i] = (uint16_t)((a << 8) | b);
        }
    }

    reset_channels();
    mus_score_start = score_start;
    mus_score_end   = score_start + score_len;
    mus_looping     = looping;
    mus_tick_acc    = 0;
    mus_paused      = 0;
    mus_rewind();
    for (i = 0; i < 8; i++) mus_cur_name[i] = nm[i];
    mus_cur_name[8] = 0;
    mus_playing     = 1;        /* ISR starts on the next VBlank */
    return 1;
}

#else  /* SATURN_WIN32: no FM music in the Windows build */

unsigned int saturn_music_notes;
unsigned int saturn_music_active;
void Saturn_Music_Init(void) { }
void Saturn_Music_VBlank(void) { }
void Saturn_Music_Stop(void) { }
void Saturn_Music_Pause(int pause) { (void)pause; }
void Saturn_Music_SetVolume(int vol) { (void)vol; }
int  Saturn_Music_PlayByName(const char *name, int looping) { (void)name; (void)looping; return 0; }

#endif
