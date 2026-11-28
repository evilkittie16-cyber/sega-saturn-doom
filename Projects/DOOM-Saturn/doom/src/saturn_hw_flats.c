/* saturn_hw_flats.c — Dual-CPU Master/Slave SH-2 Floor & Ceiling Flat Quad
 * Pipeline, Near-Plane Sutherland-Hodgman Clipper, and Distance Band Splitter.
 */

/* =========================================================================
 * Slave SH-2 Flat Quad Worker Pipeline
 * Offloads floor and ceiling quadrilateral transformation, clipping, and
 * projection to the Slave SH-2 CPU in parallel with Master seg rendering.
 * IPC ring location (2026-11-15): HIGH Work RAM by default. It used to sit
 * in Low Work RAM (0x00210000) "for zero CPU-bus contention", but both RAMs
 * are on the same SH-2 bus, and Low WRAM is a 16-bit DRAM with 7 waits per
 * transfer: every uncached 32-bit job word cost the master ~24 cycles, and
 * HW_SubmitSlaveFlatJob averaged ~1300 cycles a call (~1 ms per heavy
 * frame). The slave also reads each job in place, uncached.
 * MEASURED (5thPlanet, E1M1 turning): submit 1317 -> 1163 cycles/call, heavy
 * master 20.61 -> 20.44 ms - most of the call is I-cache misses, not the
 * Low WRAM bus. Too small to justify the layout change unverified on
 * hardware, so the default stays Low WRAM; -DHW_IPC_IN_WRAM_L=0 for HWRAM.
 * ========================================================================= */
#ifndef HW_IPC_IN_WRAM_L
#define HW_IPC_IN_WRAM_L 1
#endif
#if defined(SATURN_WIN32) || HW_IPC_IN_WRAM_L
#define HW_SLAVE_BASE_UNCACHED   SATURN_WRAM_L_IPC_UNCACHED
#else
#define HW_SLAVE_BASE_UNCACHED   ((uintptr_t)&hw_slave_ipc_hwram | SATURN_WRAM_H_UNCACHED)
#endif

#define HW_JOB_WORDS_BEFORE_PAD (11 + HW_SOLID_WORDS)
#define HW_JOB_PAD_WORDS (((HW_JOB_WORDS_BEFORE_PAD + 3) & ~3) - HW_JOB_WORDS_BEFORE_PAD)

typedef struct {
    const saturn_flat_vert_t     *verts;
    const saturn_flat_quad_idx_t *quads;
    uint16_t v_count;
    uint16_t q_count;
    uint8_t  emit_floor;
    uint8_t  emit_ceil;
    uint8_t  fully_inside;
    uint8_t  has_sky;
    uint16_t floor_srca;
    uint16_t ceil_srca;
    fixed_t  y_floor_w;     /* floor - viewz (HW_DZQ) */
    const uint8_t *vfrac;   /* per-vertex 1/16-unit fractions (seam fix) */
    fixed_t  y_ceil_w;      /* ceiling - viewz (HW_DZQ) */
    uint8_t  ap_ytop;
    uint8_t  ap_ybot;
    uint16_t light_and_sub;
    uint32_t solid_summary; /* Summary of fully occluded words (0xFFFFFFFFu) */
    int16_t  solid_count;   /* hw_solid_count at submit time */
    int16_t  pad;
    uint32_t solid[HW_SOLID_WORDS]; /* hw_solid_mask snapshot at submit time */
#if HW_JOB_PAD_WORDS > 0
    uint32_t align_pad[HW_JOB_PAD_WORDS]; /* Pad to 16-byte SH-2 burst alignment */
#endif
} hw_flat_job_t;

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(hw_flat_job_t) == ((HW_JOB_WORDS_BEFORE_PAD + 3) & ~3) * 4, "hw_flat_job_t must be 16-byte aligned for IPC burst copy");
_Static_assert(sizeof(hw_flat_job_t) == 96, "hw_flat_job_t must be 96 bytes ((ring_idx << 6) + (ring_idx << 5))");
#elif defined(_MSC_VER)
static_assert(sizeof(hw_flat_job_t) == ((HW_JOB_WORDS_BEFORE_PAD + 3) & ~3) * 4, "hw_flat_job_t must be 16-byte aligned for IPC burst copy");
static_assert(sizeof(hw_flat_job_t) == 96, "hw_flat_job_t must be 96 bytes ((ring_idx << 6) + (ring_idx << 5))");
#endif

#define HW_JOB_RING      256            /* power of two ring buffer */

/* Deferred walls shared by both CPUs (HW_SLAVE_WALLS, saturn_hw_walls.c).
 * The slave takes queued subsectors from the front (s_claim counts up),
 * the master from the back after the walk (m_claim counts down). Each side
 * publishes its claim, reads it back, then reads the other's: whoever sees
 * the other at or past its index gives up the item; any item both gave up
 * lies in [s_done, master's lowest) and the master emits it at the end. */
typedef struct {
    /* Protocol words are 16-bit: Low WRAM is a 16-bit bus, so a 32-bit
     * store is two bus writes the other CPU could read half-done. */
    volatile int16_t gen;        /* master: bumped at frame start, after the reset below */
    volatile int16_t ready;      /* master: closed subsectors published (hw_defer_sub[0..ready)) */
    volatile int16_t walk_done;  /* master: 1 once ready is final */
    volatile int16_t m_claim;    /* master: item it is about to take; 0x7FFF before pass 2 */
    volatile int16_t s_claim;    /* slave: item it is about to take; -1 before */
    volatile int16_t s_done;     /* slave: it emitted [0, s_done) */
    volatile int16_t s_stopped;  /* slave: finished for this gen */
    volatile int16_t pad16;
    volatile int s_cmds;     /* slave: quads used in its cmd_m region (read once stopped) */
    volatile int s_quads;    /* slave stats: wall quads, strips, texture misses */
    volatile int s_strips;
    volatile int s_miss;
    volatile int s_subs;
    uint32_t subs, recs, snaps, ranges, cmd_m;   /* master addresses */
    uint32_t pad[3];
} hw_wall_ipc_t;

typedef struct {
    /* Camera parameters latched per-frame (32 bytes) */
    fixed_t viewx;
    fixed_t viewy;
    fixed_t viewz;
    fixed_t viewcos;
    fixed_t viewsin;
    fixed_t cam_cz_origin;
    fixed_t cam_cx_origin;
    int16_t psec_ceilingpic;
    int16_t view_w;

    /* SPSC synchronization flags (24 bytes). job_tail / job_head are free-running
     * counters; slot = counter & (HW_JOB_RING - 1). */
    volatile unsigned int job_tail;
    volatile int job_done;  /* Level generation: master bumps after a level load so the
                             * slave purges its L1 (flat geometry is reloaded in place) */
    volatile int quad_count;
    volatile int sky_visible;
    volatile unsigned int job_head;
    volatile unsigned int job_active;
    int16_t view_cx;
    int16_t view_cy;
    int16_t view_h;
    int16_t align_pad;      /* Pad header to 64 bytes for 16-byte burst alignment */

    /* Job queue (ring) */
    hw_flat_job_t jobs[HW_JOB_RING];

    hw_wall_ipc_t walls;    /* HW_SLAVE_WALLS */

    /* HW_FLAT_STEAL (2026-11-17): after its walk the master takes flat jobs
     * from the back of the ring instead of spinning. 16-bit words (Low WRAM
     * is a 16-bit bus: one store, never torn), low 16 bits of the free-
     * running job counters, compared with int16 differences. */
    volatile uint16_t m_limit16;  /* master: jobs >= this are the master's ("far" = none) */
    volatile uint16_t s_claim16;  /* slave: job it is about to take */
    volatile uint16_t s_stop16;   /* slave: first job it left (it saw m_limit16 <= it) */
    volatile uint16_t steal_pad;
} hw_slave_ipc_t;

#ifndef HW_FLAT_STEAL
#define HW_FLAT_STEAL 1
#endif
/* With HW_SLAVE_WALLS the slave may not have emitted a deferred visit's
 * walls yet when the master steals: HW_DeferCloseSub marks such m ranges
 * with this (2026-11-18; before, SLAVE_WALLS forced HW_FLAT_STEAL off,
 * which cost E1M8 its steal/split balance). */
#define HW_RANGE_PENDING 0xFFFFu
#define HW_STEAL_FAR   0x4000u   /* "no limit": far beyond any frame's job count */
#define HW_STEAL_SNAPS 64        /* master keeps solid-mask snapshots of the last N jobs */

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(hw_slave_ipc_t) <= 0x8000u, "hw_slave_ipc_t must fit below SATURN_WRAM_L_SLAVE_STACK_OFF");
#elif defined(_MSC_VER)
static_assert(sizeof(hw_slave_ipc_t) <= 0x8000u, "hw_slave_ipc_t must fit below SATURN_WRAM_L_SLAVE_STACK_OFF");
#endif

#if !defined(SATURN_WIN32) && !HW_IPC_IN_WRAM_L
/* Accessed only through the uncached alias (HW_SLAVE_BASE_UNCACHED), so
 * neither CPU's cache holds ring lines. 16-byte aligned for burst copies. */
static hw_slave_ipc_t hw_slave_ipc_hwram __attribute__((aligned(16)));
#endif

/* HW_Slave_IsSpanOccluded defined below hw_flat_emit_ctx_t */

static int saturn_master_flat_q = HW_SLAVE_FLAT_Q_CAP;
/* slave only (HW_WALK2): cmd_s quads the split walk used this frame; the
 * frame's first ring job starts after them */
static int hw_w2_s_base = 0;
#if HW_FLAT_STEAL
typedef struct {
    uint32_t summary;      /* hw_solid_summary */
    uint32_t count_any;    /* hw_solid_count << 16 | hw_solid_any */
    uint32_t solid[HW_SOLID_WORDS];
} hw_steal_snap_t;
static hw_steal_snap_t hw_steal_snap[HW_STEAL_SNAPS];
static unsigned int hw_steal_first;   /* this frame's first job index (never stolen) */
static int hw_steal_to_m = 0;         /* the master job running now writes into cmd_m */
static unsigned int hw_steal_k;       /* master owns [hw_steal_k, tail) */
unsigned int saturn_hw_steal_jobs = 0; /* stats: jobs the master took this frame */
#endif
#define HW_MAX_DEF_FLAT_JOBS 4
static HW_ALIGN16 hw_flat_job_t hw_def_flat_jobs[HW_MAX_DEF_FLAT_JOBS];
static int hw_def_flat_count = 0;
static int hw_frame_flat_jobs = 0;
static unsigned int hw_master_job_tail = 0;

HW_ALWAYS_INLINE int HW_FlatQuadDy_PreClamped(int x0, int y0, int x1, int y1,
                                              int x2, int y2, int x3, int y3,
                                              int cy0, int cy1, int cy2, int cy3,
                                              int d03, int d12)
{
    int d01 = cy1 - cy0; if (d01 < 0) d01 = -d01;
    int d32 = cy2 - cy3; if (d32 < 0) d32 = -d32;
    int dy = (d03 > d12) ? d03 : d12;
    if (d01 > dy) dy = d01;
    if (d32 > dy) dy = d32;
    if (__builtin_expect(dy > 24, 1))
    {
        if (((x0 == x1 && y0 == y1) | (x1 == x2 && y1 == y2) |
             (x2 == x3 && y2 == y3) | (x3 == x0 && y3 == y0)))
            dy = 24;
    }
    return dy;
}

HW_ALWAYS_INLINE int HW_FlatQuadDy(int x0, int y0, int x1, int y1,
                                   int x2, int y2, int x3, int y3)
{
    const int y_min = -64;
    const int y_max = HW_VIEW_H + 64;
    int cy0 = (y0 < y_min) ? y_min : ((y0 > y_max) ? y_max : y0);
    int cy1 = (y1 < y_min) ? y_min : ((y1 > y_max) ? y_max : y1);
    int cy2 = (y2 < y_min) ? y_min : ((y2 > y_max) ? y_max : y2);
    int cy3 = (y3 < y_min) ? y_min : ((y3 > y_max) ? y_max : y3);
    int d03 = cy3 - cy0; if (d03 < 0) d03 = -d03;
    int d12 = cy2 - cy1; if (d12 < 0) d12 = -d12;
    return HW_FlatQuadDy_PreClamped(x0, y0, x1, y1, x2, y2, x3, y3,
                                    cy0, cy1, cy2, cy3, d03, d12);
}

static HW_NOINLINE HW_COLD_OS uint32_t HW_SliceFlatQuadV(
    int y0, int y1, int y2, int y3, uint32_t quad_size);

HW_ALWAYS_INLINE int HW_FlatTriDy(int y0, int y1, int y2)
{
    int d02 = y2 - y0; if (d02 < 0) d02 = -d02;
    int d12 = y2 - y1; if (d12 < 0) d12 = -d12;
    int d01 = y1 - y0; if (d01 < 0) d01 = -d01;
    int dy = (d02 > d12) ? d02 : d12;
    if (d01 > dy) dy = d01;
    if (dy > 24) dy = 24;
    return dy;
}

/* quad_size bits 15-8: 0x08 (64-wide flat pyramid) or HW_WARP_SIZE_FLAG |
 * (w / 8) for a warped per-piece texture (fctx->size_wbits). */
#define HW_WARP_SIZE_FLAG 0x4000u
#define HW_FLAT_SIZE_W64  0x0800u

/* Takes 3 register arguments (r4=base_srca, r5=quad_size, r6=dy), 0 stack arguments, 0 callee-saved reg pushes */
static HW_NOINLINE uint32_t HW_FlatSizeLOD(uint16_t base_srca, uint32_t quad_size, int dy)
{
    int v0   = (int)(quad_size >> 16);
    int rows = (int)(quad_size & 0xFFu);
    if (__builtin_expect(quad_size & HW_WARP_SIZE_FLAG, 0))
    {
        /* warped per-piece texture: w/8 in bits 13-8, one level, no mips */
        uint32_t w8 = (quad_size >> 8) & 0x3Fu;
        uint32_t srca = (uint32_t)base_srca + (uint32_t)v0 * w8;
        return (srca << 16) | (w8 << 8) | (uint32_t)rows;
    }
    if (__builtin_expect(rows <= 32, 0))
        dy <<= (rows <= 16) ? 2 : 1;

    if (dy > 20)
    {
        uint32_t srca = (uint32_t)base_srca + (uint32_t)(v0 << 3);
        return (srca << 16) | 0x0800u | (uint32_t)rows;
    }
    if (dy > 8)
    {
        int v0_32   = v0 >> 1;
        int rows_32 = (rows + 1) >> 1;
        if (rows_32 < 1) rows_32 = 1;
        if (v0_32 + rows_32 > 32) rows_32 = 32 - v0_32;
        uint32_t srca = (uint32_t)base_srca + 512u + (uint32_t)(v0_32 << 2);
        return (srca << 16) | 0x0400u | (uint32_t)rows_32;
    }
    if (dy > 3)
    {
        int v0_16   = v0 >> 2;
        int rows_16 = (rows + 3) >> 2;
        if (rows_16 < 1) rows_16 = 1;
        if (v0_16 + rows_16 > 16) rows_16 = 16 - v0_16;
        uint32_t srca = (uint32_t)base_srca + 640u + (uint32_t)(v0_16 << 1);
        return (srca << 16) | 0x0200u | (uint32_t)rows_16;
    }
    {
        int v0_8   = v0 >> 3;
        int rows_8 = (rows + 7) >> 3;
        if (rows_8 < 1) rows_8 = 1;
        if (v0_8 + rows_8 > 8) rows_8 = 8 - v0_8;
        uint32_t srca = (uint32_t)base_srca + 672u + (uint32_t)v0_8;
        return (srca << 16) | 0x0100u | (uint32_t)rows_8;
    }
}

static HW_NOINLINE void HW_Worker_EmitFlatQuadDirect(vdp1_cmd_t *cmd_s_out, int *qcount_ptr, int qcap,
                                                int x0, int y0, int x1, int y1,
                                                int x2, int y2, int x3, int y3,
                                                int srca, int shade)
{
    /* Fast zero-stall dual-MAC cross product without destructive shifts */
    int cw = HW_MulsW_PairAdd(x2 - x0, y3 - y1, x1 - x3, y2 - y0, 0);
    if (cw == 0) return;

    int qcount = *qcount_ptr;
    if (qcount < qcap)
    {
        aliased_uint32_t *out32 = (aliased_uint32_t *)&cmd_s_out[qcount];
        uint32_t pmod = (PMOD_WALL | PMOD_CLIP_IN) & 0xFFFFu;
        uint32_t colr = (uint32_t)shade & 0xFF00u;
        uint32_t w0, w3, w4, w5, w6;

        if (cw < 0)
        {
            w0 = 0x00320000u; /* Distorted sprite + VDP1 H-FLIP + V-FLIP */
            w3 = ((uint32_t)x1 << 16) | (uint16_t)y1;
            w4 = ((uint32_t)x0 << 16) | (uint16_t)y0;
            w5 = ((uint32_t)x3 << 16) | (uint16_t)y3;
            w6 = ((uint32_t)x2 << 16) | (uint16_t)y2;
        }
        else
        {
            w0 = 0x00220000u; /* Distorted sprite + VDP1 V-FLIP */
            w3 = ((uint32_t)x0 << 16) | (uint16_t)y0;
            w4 = ((uint32_t)x1 << 16) | (uint16_t)y1;
            w5 = ((uint32_t)x2 << 16) | (uint16_t)y2;
            w6 = ((uint32_t)x3 << 16) | (uint16_t)y3;
        }

        uint32_t w1 = (pmod << 16) | colr;
        int is_tri = (x0 == x1 && y0 == y1) | (x1 == x2 && y1 == y2) |
                     (x2 == x3 && y2 == y3) | (x3 == x0 && y3 == y0);
        int dy = is_tri ? 24 : 32;
        uint32_t qsize = ((uint32_t)shade & 0x007F00FFu) | 0x0800u;
        uint32_t w2 = HW_FlatSizeLOD((uint16_t)srca, qsize, dy);
        *qcount_ptr = qcount + 1;

        /* Sequential burst writes coalesced by SH-2 uncached write-through buffer */
        out32[0] = w0;
        out32[1] = w1;
        out32[2] = w2;
        out32[3] = w3;
        out32[4] = w4;
        out32[5] = w5;
        out32[6] = w6;
        out32[7] = 0;
    }
}

HW_ALWAYS_INLINE int HW_ClampProjWide(int v)
{
    if (__builtin_expect((unsigned int)v + 8192u <= 16384u, 1))
        return v;
    return (v >> 31) ^ 8191;
}
#define HW_CLAMP_PROJ_WIDE(v) HW_ClampProjWide(v)

static HW_NOINLINE HW_COLD_OS int HW_ClipCoord(int a_c, int a_p, int b_c, int b_p, int clip_p)
{
    if (a_c == b_c) return a_c;
    int dp = b_p - a_p;
    int num = clip_p - a_p;
    if (dp < 0)
    {
        dp = -dp;
        num = -num;
    }
    if (dp <= 0 || num <= 0) return a_c;
    if (num >= dp) return b_c;
    int frac = HW_ClampedFrac((unsigned int)num, (unsigned int)dp);
    return a_c + FixedMul(b_c - a_c, frac);
}

static HW_NOINLINE HW_COLD_OS void HW_AddClipTri(
    int *ntris, int tx[][3], int ty[][3],
    int x0, int y0, int x1, int y1, int x2, int y2,
    int vw, int vh)
{
    if (!ntris || *ntris >= 6) return;
    if ((x0 <= 0 && x1 <= 0 && x2 <= 0) || (x0 >= vw && x1 >= vw && x2 >= vw) ||
        (y0 <= 0 && y1 <= 0 && y2 <= 0) || (y0 >= vh && y1 >= vh && y2 >= vh))
        return;
    x0 = HW_CLAMP_PROJ(x0); y0 = HW_CLAMP_PROJ(y0);
    x1 = HW_CLAMP_PROJ(x1); y1 = HW_CLAMP_PROJ(y1);
    x2 = HW_CLAMP_PROJ(x2); y2 = HW_CLAMP_PROJ(y2);
    if ((x0 == x1 && y0 == y1) || (x1 == x2 && y1 == y2) || (x2 == x0 && y2 == y0))
        return;
    int idx = *ntris;
    tx[idx][0] = x0; ty[idx][0] = y0;
    tx[idx][1] = x1; ty[idx][1] = y1;
    tx[idx][2] = x2; ty[idx][2] = y2;
    *ntris = idx + 1;
}

static HW_NOINLINE HW_COLD_OS void HW_AddClipTriSwap(
    int *ntris, int tx[][3], int ty[][3],
    int c0, int p0, int c1, int p1, int c2, int p2,
    int swap_xy, int vw, int vh)
{
    if (swap_xy)
        HW_AddClipTri(ntris, tx, ty, p0, c0, p1, c1, p2, c2, vw, vh);
    else
        HW_AddClipTri(ntris, tx, ty, c0, p0, c1, p1, c2, p2, vw, vh);
}

#ifndef _MSC_VER
static __attribute__((noinline, optimize("Os"))) void HW_ClipQuadPlane(
#else
static __declspec(noinline) void HW_ClipQuadPlane(
#endif
    int *c0_p, int *p0_p, int *c1_p, int *p1_p,
    int *c2_p, int *p2_p, int *c3_p, int *p3_p,
    int clip_p, int mask, int dir, int swap_xy,
    int *ntris, int tx[][3], int ty[][3], int vw, int vh)
{
    int c0 = *c0_p, p0 = *p0_p;
    int c1 = *c1_p, p1 = *p1_p;
    int c2 = *c2_p, p2 = *p2_p;
    int c3 = *c3_p, p3 = *p3_p;
    int clip_far = clip_p - dir * 24;

    switch (mask)
    {
        case 9:
        {
            int cp = (!swap_xy && dir < 0 && (p1 < vh - 6 || p2 < vh - 6)) ? clip_far : clip_p;
            if ((p0 - cp) * dir < 0) { c0 = HW_ClipCoord(c1, p1, c0, p0, cp); p0 = cp; }
            if ((p3 - cp) * dir < 0) { c3 = HW_ClipCoord(c2, p2, c3, p3, cp); p3 = cp; }
            break;
        }
        case 3:
            c0 = HW_ClipCoord(c3, p3, c0, p0, clip_p); p0 = clip_p;
            c1 = HW_ClipCoord(c2, p2, c1, p1, clip_p); p1 = clip_p;
            break;
        case 6:
        {
            int cp = (!swap_xy && dir < 0 && (p0 < vh - 6 || p3 < vh - 6)) ? clip_far : clip_p;
            if ((p1 - cp) * dir < 0) { c1 = HW_ClipCoord(c0, p0, c1, p1, cp); p1 = cp; }
            if ((p2 - cp) * dir < 0) { c2 = HW_ClipCoord(c3, p3, c2, p2, cp); p2 = cp; }
            break;
        }
        case 12:
            c2 = HW_ClipCoord(c1, p1, c2, p2, clip_p); p2 = clip_p;
            c3 = HW_ClipCoord(c0, p0, c3, p3, clip_p); p3 = clip_p;
            break;
        case 14:
            c1 = HW_ClipCoord(c0, p0, c1, p1, clip_p); p1 = clip_p;
            c3 = HW_ClipCoord(c0, p0, c3, p3, clip_p); p3 = clip_p;
            c2 = c3; p2 = clip_p;
            break;
        case 13:
            c0 = HW_ClipCoord(c1, p1, c0, p0, clip_p); p0 = clip_p;
            c2 = HW_ClipCoord(c1, p1, c2, p2, clip_p); p2 = clip_p;
            c3 = c0; p3 = clip_p;
            break;
        case 11:
            c1 = HW_ClipCoord(c2, p2, c1, p1, clip_p); p1 = clip_p;
            c3 = HW_ClipCoord(c2, p2, c3, p3, clip_p); p3 = clip_p;
            c0 = c3; p0 = clip_p;
            break;
        case 7:
            c0 = HW_ClipCoord(c3, p3, c0, p0, clip_p); p0 = clip_p;
            c2 = HW_ClipCoord(c3, p3, c2, p2, clip_p); p2 = clip_p;
            c1 = c2; p1 = clip_p;
            break;
        case 1:
        {
            if ((p0 - clip_far) * dir >= 0) break;
            int ca = HW_ClipCoord(c1, p1, c0, p0, clip_far);
            int cb = HW_ClipCoord(c3, p3, c0, p0, clip_far);
            if ((p3 - p1) * dir <= 0) {
                HW_AddClipTriSwap(ntris, tx, ty, ca, clip_far, c3, p3, cb, clip_far, swap_xy, vw, vh);
                c0 = ca; p0 = clip_far;
            } else {
                HW_AddClipTriSwap(ntris, tx, ty, ca, clip_far, c1, p1, cb, clip_far, swap_xy, vw, vh);
                c0 = cb; p0 = clip_far;
            }
            break;
        }
        case 2:
        {
            if ((p1 - clip_far) * dir >= 0) break;
            int ca = HW_ClipCoord(c0, p0, c1, p1, clip_far);
            int cb = HW_ClipCoord(c2, p2, c1, p1, clip_far);
            if ((p2 - p0) * dir <= 0) {
                HW_AddClipTriSwap(ntris, tx, ty, ca, clip_far, cb, clip_far, c2, p2, swap_xy, vw, vh);
                c1 = ca; p1 = clip_far;
            } else {
                HW_AddClipTriSwap(ntris, tx, ty, c0, p0, ca, clip_far, cb, clip_far, swap_xy, vw, vh);
                c1 = cb; p1 = clip_far;
            }
            break;
        }
        case 4:
        {
            if ((p2 - clip_far) * dir >= 0) break;
            int ca = HW_ClipCoord(c1, p1, c2, p2, clip_far);
            int cb = HW_ClipCoord(c3, p3, c2, p2, clip_far);
            if ((p3 - p1) * dir <= 0) {
                HW_AddClipTriSwap(ntris, tx, ty, ca, clip_far, cb, clip_far, c3, p3, swap_xy, vw, vh);
                c2 = ca; p2 = clip_far;
            } else {
                HW_AddClipTriSwap(ntris, tx, ty, c1, p1, ca, clip_far, cb, clip_far, swap_xy, vw, vh);
                c2 = cb; p2 = clip_far;
            }
            break;
        }
        case 8:
        {
            if ((p3 - clip_far) * dir >= 0) break;
            int ca = HW_ClipCoord(c0, p0, c3, p3, clip_far);
            int cb = HW_ClipCoord(c2, p2, c3, p3, clip_far);
            if ((p2 - p0) * dir <= 0) {
                HW_AddClipTriSwap(ntris, tx, ty, ca, clip_far, c2, p2, cb, clip_far, swap_xy, vw, vh);
                c3 = ca; p3 = clip_far;
            } else {
                HW_AddClipTriSwap(ntris, tx, ty, c0, p0, cb, clip_far, ca, clip_far, swap_xy, vw, vh);
                c3 = cb; p3 = clip_far;
            }
            break;
        }
        default:
            break;
    }

    *c0_p = c0; *p0_p = p0;
    *c1_p = c1; *p1_p = p1;
    *c2_p = c2; *p2_p = p2;
    *c3_p = c3; *p3_p = p3;
}

#ifndef _MSC_VER
static __attribute__((noinline, optimize("Os"))) int HW_ClipFlatQuadOffscreen(
#else
static __declspec(noinline) int HW_ClipFlatQuadOffscreen(
#endif
    int *p_x0, int *p_y0, int *p_x1, int *p_y1,
    int *p_x2, int *p_y2, int *p_x3, int *p_y3,
    int vw, int vh,
    int *out_ntris, int tx[][3], int ty[][3])
{
    int x0 = *p_x0, y0 = *p_y0;
    int x1 = *p_x1, y1 = *p_y1;
    int x2 = *p_x2, y2 = *p_y2;
    int x3 = *p_x3, y3 = *p_y3;
    int ntris = 0;

    const int y_top = -2;
    int m_top = (y0 < y_top) | ((y1 < y_top) << 1) | ((y2 < y_top) << 2) | ((y3 < y_top) << 3);
    if (m_top == 15) return 0;
    if (m_top != 0)
        HW_ClipQuadPlane(&x0, &y0, &x1, &y1, &x2, &y2, &x3, &y3, y_top, m_top, 1, 0, &ntris, tx, ty, vw, vh);

    const int y_bot = vh + 8;
    int m_bot = (y0 > y_bot) | ((y1 > y_bot) << 1) | ((y2 > y_bot) << 2) | ((y3 > y_bot) << 3);
    if (m_bot == 15) return 0;
    if (m_bot != 0)
        HW_ClipQuadPlane(&x0, &y0, &x1, &y1, &x2, &y2, &x3, &y3, y_bot, m_bot, -1, 0, &ntris, tx, ty, vw, vh);

    if (ntris == 0)
    {
        if ((x0 <= 0 && x1 <= 0 && x2 <= 0 && x3 <= 0) ||
            (x0 >= vw && x1 >= vw && x2 >= vw && x3 >= vw))
            return 0;
    }

    const int x_left = -24;
    int m_left = (x0 < x_left) | ((x1 < x_left) << 1) | ((x2 < x_left) << 2) | ((x3 < x_left) << 3);
    if (m_left == 15 && ntris == 0) return 0;
    if (m_left != 0 && m_left != 15)
        HW_ClipQuadPlane(&y0, &x0, &y1, &x1, &y2, &x2, &y3, &x3, x_left, m_left, 1, 1, &ntris, tx, ty, vw, vh);

    const int x_right = vw + 24;
    int m_right = (x0 > x_right) | ((x1 > x_right) << 1) | ((x2 > x_right) << 2) | ((x3 > x_right) << 3);
    if (m_right == 15 && ntris == 0) return 0;
    if (m_right != 0 && m_right != 15)
        HW_ClipQuadPlane(&y0, &x0, &y1, &x1, &y2, &x2, &y3, &x3, x_right, m_right, -1, 1, &ntris, tx, ty, vw, vh);

    if (m_left != 0 || m_right != 0)
    {
        int mt2 = (y0 < y_top) | ((y1 < y_top) << 1) | ((y2 < y_top) << 2) | ((y3 < y_top) << 3);
        if (mt2 == 15 && ntris == 0) return 0;
        if (mt2 != 0 && mt2 != 15)
            HW_ClipQuadPlane(&x0, &y0, &x1, &y1, &x2, &y2, &x3, &y3, y_top, mt2, 1, 0, &ntris, tx, ty, vw, vh);

        int mb2 = (y0 > y_bot) | ((y1 > y_bot) << 1) | ((y2 > y_bot) << 2) | ((y3 > y_bot) << 3);
        if (mb2 == 15 && ntris == 0) return 0;
        if (mb2 != 0 && mb2 != 15)
            HW_ClipQuadPlane(&x0, &y0, &x1, &y1, &x2, &y2, &x3, &y3, y_bot, mb2, -1, 0, &ntris, tx, ty, vw, vh);
    }

    x0 = HW_CLAMP_PROJ(x0); y0 = HW_CLAMP_PROJ(y0);
    x1 = HW_CLAMP_PROJ(x1); y1 = HW_CLAMP_PROJ(y1);
    x2 = HW_CLAMP_PROJ(x2); y2 = HW_CLAMP_PROJ(y2);
    x3 = HW_CLAMP_PROJ(x3); y3 = HW_CLAMP_PROJ(y3);

    *p_x0 = x0; *p_y0 = y0;
    *p_x1 = x1; *p_y1 = y1;
    *p_x2 = x2; *p_y2 = y2;
    *p_x3 = x3; *p_y3 = y3;
    if (out_ntris)
        *out_ntris = ntris;
    return 1;
}

HW_ALWAYS_INLINE void HW_Worker_EmitNormalizedQuad(vdp1_cmd_t *cmd_s_out, int *qcount_ptr, int qcap,
                                                int x0, int y0, int x1, int y1,
                                                int x2, int y2, int x3, int y3,
                                                int srca, int shade, int vw, int vh)
{
    int m_neg = (x0 & x1 & x2 & x3) | (y0 & y1 & y2 & y3);
    int pos_x = (x0 - vw) | (x1 - vw) | (x2 - vw) | (x3 - vw);
    int pos_y = (y0 - vh) | (y1 - vh) | (y2 - vh) | (y3 - vh);
    if ((m_neg | ~(pos_x & pos_y)) < 0)
        return;
    if (srca <= 0) return;

    int ntris = 0, tx[6][3], ty[6][3];
    int r_lim = vw + 24;
    int b_lim = vh + 8;
    if (((x0 + 24) | (x1 + 24) | (x2 + 24) | (x3 + 24) |
         (r_lim - x0) | (r_lim - x1) | (r_lim - x2) | (r_lim - x3) |
         (y0 + 2) | (y1 + 2) | (y2 + 2) | (y3 + 2) |
         (b_lim - y0) | (b_lim - y1) | (b_lim - y2) | (b_lim - y3)) < 0)
    {
        if (!HW_ClipFlatQuadOffscreen(&x0, &y0, &x1, &y1, &x2, &y2, &x3, &y3, vw, vh,
                                      &ntris, tx, ty))
            return;
    }

    HW_Worker_EmitFlatQuadDirect(cmd_s_out, qcount_ptr, qcap, x0, y0, x1, y1, x2, y2, x3, y3, srca, shade);
    for (int t = 0; t < ntris; t++)
        HW_Worker_EmitFlatQuadDirect(cmd_s_out, qcount_ptr, qcap,
                                     tx[t][0], ty[t][0], tx[t][1], ty[t][1], tx[t][2], ty[t][2], tx[t][2], ty[t][2],
                                     srca, shade);
}

HW_ALWAYS_INLINE void HW_Worker_EmitTriAsQuads(vdp1_cmd_t *cmd_s_out, int *qcount_ptr, int qcap,
                                            int x0, int y0, int x1, int y1, int x2, int y2,
                                            int srca, int shade, int vw, int vh)
{
    /* VDP1 flawlessly draws triangles if you feed it a degenerate quad */
    HW_Worker_EmitNormalizedQuad(cmd_s_out, qcount_ptr, qcap, x0, y0, x1, y1, x2, y2, x2, y2, srca, shade, vw, vh);
}

static HW_NOINLINE HW_HOT_O2 void HW_Worker_EmitPolyQuads(vdp1_cmd_t *cmd_s_out, int *qcount_ptr, int qcap,
                                                              const int *px, const int *py, int n, int srca, int shade, int vw, int vh)
{
    int k = 1;
    if (n < 3) return;
    while (n - k >= 3)
    {
        HW_Worker_EmitNormalizedQuad(cmd_s_out, qcount_ptr, qcap, px[0], py[0], px[k], py[k], px[k+1], py[k+1], px[k+2], py[k+2], srca, shade, vw, vh);
        k += 2;
    }
    if (n - k == 2)
    {
        HW_Worker_EmitTriAsQuads(cmd_s_out, qcount_ptr, qcap, px[0], py[0], px[k], py[k], px[k+1], py[k+1], srca, shade, vw, vh);
    }
}

#ifndef HW_SCD_MEMO
#define HW_SCD_MEMO 16      /* HW_ScreenClipDepth memo entries per CPU (power of 2; 0 = off) */
#endif
#define HW_SCD_SLOTS (HW_SCD_MEMO ? HW_SCD_MEMO : 1)
typedef struct {
    vdp1_cmd_t             *cmd_s_out;
    saturn_proj_v_t        *proj_v;
    const uint16_t         *flat_cmdcolr_lut;
    fixed_t                 y_floor_w;
    fixed_t                 y_ceil_w;
    fixed_t                 vcos;
    fixed_t                 vsin;
    fixed_t                 cz_origin;
    fixed_t                 cx_origin;
    int                     cam_x16;
    int                     cam_y16;
    int                     local_q;
    int                     cache_gen;
    int                     qcap;
    int                     vw;
    int                     vh;
    int                     vcx;
    int                     vcy;
    uint32_t                solid_summary;
    uint32_t                solid[HW_SOLID_WORDS];
    uint16_t                solid_any;
    uint16_t                floor_srca;
    uint16_t                ceil_srca;
    uint8_t                 emit_floor;
    uint8_t                 emit_ceil;
    uint8_t                 fully_inside;
    uint8_t                 solid_count;
    uint8_t                 ap_ytop;
    uint8_t                 ap_ybot;
    int                     clip_xy[8];
    /* Baked QUV mapping (saturn_baked_flats.h). base_* = normal pyramid,
     * alt_* = transposed (LOD0 jobs) or 2x2-tile (LOD1 jobs) pyramid, 0 if
     * not resident. floor_srca/ceil_srca above are switched per quad. */
    const uint16_t         *quv;
    uint16_t                base_floor_srca;
    uint16_t                base_ceil_srca;
    uint16_t                alt_floor_srca;
    uint16_t                alt_ceil_srca;
    int32_t                 near_size;      /* (base_v0 << 16) | rows for ClipNearQuad, -1 = derive */
    /* Banded emitter (HW_EmitFlatQuadBanded): camera depth below which a
     * floor / ceiling point projects past the screen's bottom / top guard
     * band (never less than HW_NEAR_Z). Clipping against it slices texture
     * rows instead of fanning polygons that each repeat the texture. */
    fixed_t                 z_eff_floor;
    fixed_t                 z_eff_ceil;
    uint8_t                 avg_floor;      /* raster-hole backing colours (palette idx) */
    uint8_t                 avg_ceil;
    uint8_t                 hole_on;        /* per job: backing enabled && ceiling emitted */
    /* Warped per-piece textures (SATURN_QUV_WARP quads, HW_WarpApply):
     * the job's translated floor / ceiling flats (0xFF = none), its first
     * quad / vertex index, the frame stamp. size_wbits = the SIZE width bits
     * of the quad being emitted (HW_FLAT_SIZE_W64 or warp). */
    uint32_t                warp_gq0;
    uint32_t                warp_v0;
    uint16_t                warp_frame;
    uint8_t                 warp_ff;
    uint8_t                 warp_cf;
    uint8_t                 warp_room;      /* saturn_warp_room: placeholders allowed */
    uint32_t                size_wbits;
    /* HW_ScreenClipDepth memo (2026-11-27): a pure function of (y_w,
     * limit), so a per-CPU direct-mapped table needs no invalidation.
     * lim 0 = empty (the function clamps limit to >= 8). */
    fixed_t                 scd_y[HW_SCD_SLOTS];
    int32_t                 scd_lim[HW_SCD_SLOTS];
    fixed_t                 scd_z[HW_SCD_SLOTS];
} hw_flat_emit_ctx_t;

/* Inline gate (2026-11-15): HW_FlatHoleBacking ran 182x per heavy frame at
 * ~240 cycles a call, nearly all early-outs (uncached flag read + call
 * overhead). Only ceilings of jobs with the backing on can need it. */
#define HW_FLAT_HOLE_BACKING_GATE(fctx, local_q) \
    do { if ((fctx)->hole_on) (local_q) = HW_FlatHoleBacking((fctx), (local_q)); } while (0)

#if HW_JOB_PAD_WORDS < 2
#error "hw_flat_job_t needs 2 spare words (alternate flat SRCA pack, backing colours)"
#endif
#if HW_JOB_PAD_WORDS < 1
#error "hw_flat_job_t needs a spare word for the alternate flat SRCA pack"
#endif
#define HW_JOB_ALT_SRCA_WORD HW_JOB_WORDS_BEFORE_PAD   /* align_pad[0] */
/* align_pad[1]: average palette index of the floor (bits 15-8) and ceiling
 * (bits 7-0) flat, the raster-hole backing colour (HW_FlatHoleBacking). */
#define HW_JOB_AVG_WORD      (HW_JOB_WORDS_BEFORE_PAD + 1)

/* Job word 3 = emit_floor << 24 | emit_ceil << 16 | flags << 8 | sky; the
 * emit bytes use bit 0 only, so bits 31-25 / 23-17 carry the 14-bit CHK1
 * chunk index of a LOD0 job (0 = whole subsector, see saturn_flat_chunk_t). */
#ifndef HW_FLAT_CHUNKS
#define HW_FLAT_CHUNKS 1
#endif
/* HW_FLAT_SPLIT (2026-11-17): big chunked subsectors become one job per
 * chunk (job word 3 bit 2 = HW_JOB_ONE_CHUNK: process only that chunk). */
#ifndef HW_FLAT_SPLIT
#define HW_FLAT_SPLIT 1
#endif
#ifndef HW_SPLIT_MIN_Q
#define HW_SPLIT_MIN_Q 96
#endif
#define HW_JOB_ONE_CHUNK 4u
unsigned int saturn_hw_split_jobs = 0;
#define HW_JOB_CHUNK_PACK(c)  ((((uint32_t)(c) & 0x7Fu) << 25) | ((((uint32_t)(c) >> 7) & 0x7Fu) << 17))
#define HW_JOB_CHUNK_OF(w3)   ((((w3) >> 25) & 0x7Fu) | ((((w3) >> 17) & 0x7Fu) << 7))

/* Warped per-piece textures (SATURN_QUV_WARP quads). The flat worker that
 * draws a piece looks its texture up in saturn_warp_tab (HW_WarpFind) and,
 * if it is missing, queues a request; the master makes the requested
 * textures at the start of the next frame (HW_WarpService), within the
 * per-frame budget. One queue per CPU (master jobs: deferred / no slave).
 * A job carries its translated floor / ceiling flat numbers in bits 31-24 /
 * 23-16 of HW_JOB_AVG_WORD (0xFF = no warp for that surface). */
typedef struct {
    uint32_t gq;        /* global baked quad index */
    uint32_t v_first;   /* the job's first vertex (quad indices are relative) */
    uint16_t flat;      /* translated flat number */
    uint8_t  is_ceil;
    uint8_t  lv;
} hw_warp_req_t;
#define HW_WARP_REQ_MAX 128
#ifdef SATURN_WIN32
unsigned int saturn_warp_hits = 0, saturn_warp_fallbacks = 0;   /* emulator diagnostics */
#endif
/* (HW_WALK2: shared; the slave renderer copy queues into [0], free while
 * the slave walks instead of taking flat jobs) */
HW_W2_SHARED(HW_ALIGN16 hw_warp_req_t hw_warp_req[2][HW_WARP_REQ_MAX], );   /* [0] slave, [1] master */
HW_W2_SHARED(volatile int hw_warp_req_n[2], );

static HW_ALIGN16 hw_flat_emit_ctx_t hw_fctx_master;
static uint32_t HW_WarpApply(hw_flat_emit_ctx_t *fctx, int q_local, fixed_t cz_min, int emit_floor, int emit_ceil, int prefetch);

/* Nearest corner's distance from the camera (max + min/2 of |cx|, |cz|),
 * the warp texture level input: unlike depth it doesn't change when the
 * player turns on the spot (changing level re-made textures mid-turn). */
/* Warp pieces farther than this (map units, nearest corner) skip their own
 * texture and use the baked row mapping: the mapping error there is a pixel
 * or two on screen, and it keeps texture builds / VRAM to the few near
 * pieces (turning made textures for every warp piece in view). */
#ifndef HW_WARP_FAR_DIST
#define HW_WARP_FAR_DIST 256
#endif

HW_ALWAYS_INLINE fixed_t HW_WarpDist(const saturn_proj_v_t *a, const saturn_proj_v_t *b,
                                     const saturn_proj_v_t *c, const saturn_proj_v_t *d)
{
    const saturn_proj_v_t *pvs[4] = { a, b, c, d };
    fixed_t m = 0x7FFFFFFF;
    for (int k = 0; k < 4; k++)
    {
        fixed_t ax = pvs[k]->cx < 0 ? -pvs[k]->cx : pvs[k]->cx;
        fixed_t az = pvs[k]->cz < 0 ? -pvs[k]->cz : pvs[k]->cz;
        fixed_t dk = (ax > az) ? ax + (az >> 1) : az + (ax >> 1);
        if (dk < m) m = dk;
    }
    return m;
}
#ifndef SATURN_WIN32
static HW_ALIGN16 hw_flat_emit_ctx_t hw_fctx_slave;
#endif

static HW_NOINLINE HW_HOT_O2 int HW_Slave_IsSpanOccluded(const hw_flat_emit_ctx_t *fctx, int x0, int x1, int vw)
{
    if (fctx->solid_count <= 0)
        return 0;
    if (fctx->solid_count >= vw)
        return 1;

    if (x0 < 0) x0 = 0;
    if (x1 > vw) x1 = vw;
    if (x0 >= x1)
        return 0;

    int w0 = x0 >> 5;
    uint32_t s_any = fctx->solid_any;
    if (!(s_any & hw_bit_lut[w0]))
        return 0;

    int w1 = (x1 - 1) >> 5;
    int b0 = x0 & 31;
    int b1 = (x1 - 1) & 31;

    if (w0 == w1)
    {
        uint32_t mask = hw_mask_left[b0] & hw_mask_right[b1];
        return ((fctx->solid[w0] & mask) == mask);
    }

    if (!(s_any & hw_bit_lut[w1]))
        return 0;

    uint32_t mask0 = hw_mask_left[b0];
    if ((fctx->solid[w0] & mask0) != mask0)
        return 0;

    /* O(1) Occlusion Check: Static mask table XOR eliminates SH-2 barrel shifter emulation */
    if (w1 > w0 + 1)
    {
        uint32_t req_bits = hw_span_mask_lut[w1] ^ hw_span_mask_lut[w0 + 1];
        if ((fctx->solid_summary & req_bits) != req_bits)
            return 0;
    }

    uint32_t mask1 = hw_mask_right[b1];
    return ((fctx->solid[w1] & mask1) == mask1);
}

/* =========================================================================
 * VDP1 RASTER-HOLE BACKING (2026-11-15)
 *
 * VDP1 draws a distorted sprite as spans between its stepped edges A->D and
 * B->C (VDP1.sv edge + span Bresenham with anti-alias fill-in). When a span
 * is tilted and BOTH edge points step a row at the same time, the next
 * span's row change lands one column over and a single pixel between them
 * is never drawn. Through those holes the VDP2 sky picture behind the 3D
 * view showed as moving white dots (hardware photos, E1M1 ceilings).
 *
 * Measured on 5thPlanet's VDP1 plotter (VDP1.sv model) with 72k realistic
 * ceiling/floor quads: flipping orientation is unreliable (the other
 * orientation often holes too) and shape-only rules flag most of the floor
 * area. This walks the two edge steppers exactly as VDP1 does (O(dmax)
 * integer steps, no pixels) and flags the quad when a tilted span is
 * followed by a step where both edges move across it; a flagged quad gets an
 * untextured polygon in the quad's own colour drawn just before it in the
 * OTHER orientation, so a hole only survives where both miss the same pixel.
 * Python model + emulator plotter: ~90% of visible hole pixels removed.
 * Runs on the slave (it has the idle time). HW_FLAT_HOLE_BACKING=0 disables.
 * ========================================================================= */
#ifndef HW_FLAT_HOLE_BACKING
#define HW_FLAT_HOLE_BACKING 1
#endif
#ifndef HW_HOLE_ALWAYS
#define HW_HOLE_ALWAYS 0        /* 1: back every ceiling quad, no per-quad hole walk */
#endif
#define HW_HOLE_DMIN   8        /* smaller quads: holes too rare/small to matter */
#define HW_HOLE_DMAX   400      /* bigger: not worth the walk (off-screen giants) */
#ifndef HW_HOLE_DMIN_LOD1
#define HW_HOLE_DMIN_LOD1 4     /* LOD1 ceilings are backed unconditionally from this size */
#endif
unsigned int saturn_hw_flat_backings = 0;   /* backing polygons this frame (stats) */
/* Only needed when the sky is visible: without sky the clear polygon is
 * opaque black (saturn_cmdbuf.c) and holes are dark dots. Set by the master
 * at frame start from the previous frame's sky visibility (measured cost
 * when on, 5thPlanet E1M1 start: VDP1 draw 13.2 -> 15.6 ms, slave +2.4 ms
 * per field). Read by the slave through the uncached alias. */
HW_W2_SHARED(int hw_hole_backing_on, = 0);

typedef struct {
    int de, de_inc, de_adj, de_cmp;
    int x, xi, xe, xe_inc, xe_adj, xe_cmp;
    int y, yi, ye, ye_inc, ye_adj, ye_cmp;
} hw_v1edge_t;

HW_ALWAYS_INLINE void HW_V1EdgeInit(hw_v1edge_t *e, int x0, int y0, int x1, int y1, int dmax)
{
    int dx = x1 - x0, dy = y1 - y0;
    int adx = dx < 0 ? -dx : dx, ady = dy < 0 ? -dy : dy;
    int m = adx > ady ? adx : ady;
    e->x = x0; e->xi = dx >= 0 ? 1 : -1;
    e->xe_inc = 2 * adx; e->xe_adj = -2 * m; e->xe = -m - 1; e->xe_cmp = dy < 0 ? -1 : 0;
    e->y = y0; e->yi = dy >= 0 ? 1 : -1;
    e->ye_inc = 2 * ady; e->ye_adj = -2 * m; e->ye = -m - 1; e->ye_cmp = dx < 0 ? -1 : 0;
    e->de = -dmax - 1; e->de_inc = 2 * m; e->de_adj = -2 * dmax;
    e->de_cmp = ((ady > adx ? dy : dx) < 0) ? -1 : 0;
}

HW_ALWAYS_INLINE void HW_V1EdgeStep(hw_v1edge_t *e)
{
    e->de += e->de_inc;
    if (e->de >= e->de_cmp)
    {
        e->de += e->de_adj;
        e->xe += e->xe_inc;
        if (e->xe >= e->xe_cmp) { e->x += e->xi; e->xe += e->xe_adj; }
        e->ye += e->ye_inc;
        if (e->ye >= e->ye_cmp) { e->y += e->yi; e->ye += e->ye_adj; }
    }
}

/* 1 if VDP1 would (likely) leave interior holes in quad A,B,C,D. */
static HW_NOINLINE HW_HOT_O2 int HW_V1QuadHoleRisk(int ax, int ay, int bx, int by,
                                                   int cx, int cy, int dx, int dy)
{
    int l = dx - ax, t;
    int dmax = l < 0 ? -l : l;
    t = dy - ay; if (t < 0) t = -t; if (t > dmax) dmax = t;
    t = cx - bx; if (t < 0) t = -t; if (t > dmax) dmax = t;
    t = cy - by; if (t < 0) t = -t; if (t > dmax) dmax = t;
    if (dmax < HW_HOLE_DMIN || dmax > HW_HOLE_DMAX)
        return 0;

    /* Fast path, nearly every flat: both span-end edges A-B and D-C are
     * x-major, so every span in between is too, and only the two edges'
     * Y stepping matters. Track just the D (step) and Y accumulators. */
    {
        int abx = bx - ax, aby = by - ay, dcx = cx - dx, dcy = cy - dy;
        if (abx < 0) abx = -abx;
        if (aby < 0) aby = -aby;
        if (dcx < 0) dcx = -dcx;
        if (dcy < 0) dcy = -dcy;
        if (abx > aby + 1 && dcx > dcy + 1)
        {
            int ldx = dx - ax, ldy = dy - ay, rdx = cx - bx, rdy = cy - by;
            int aldx = ldx < 0 ? -ldx : ldx, aldy = ldy < 0 ? -ldy : ldy;
            int ardx = rdx < 0 ? -rdx : rdx, ardy = rdy < 0 ? -rdy : rdy;
            if (aldy == 0 || ardy == 0)
                return 0;                   /* an edge never changes row */
            int lm = aldx > aldy ? aldx : aldy, rm = ardx > ardy ? ardx : ardy;
            int lde = -dmax - 1, lde_inc = 2 * lm, de_adj = -2 * dmax;
            int lde_cmp = ((aldy > aldx ? ldy : ldx) < 0) ? -1 : 0;
            int lye = -lm - 1, lye_inc = 2 * aldy, lye_adj = -2 * lm, lye_cmp = ldx < 0 ? -1 : 0;
            int rde = -dmax - 1, rde_inc = 2 * rm;
            int rde_cmp = ((ardy > ardx ? rdy : rdx) < 0) ? -1 : 0;
            int rye = -rm - 1, rye_inc = 2 * ardy, rye_adj = -2 * rm, rye_cmp = rdx < 0 ? -1 : 0;
            int lyi = ldy >= 0 ? 1 : -1, ryi = rdy >= 0 ? 1 : -1;
            int tilt = ay - by;             /* yL - yR of the current span */
            for (int i = 0; i < dmax; i++)
            {
                int sl = 0, sr = 0;
                lde += lde_inc;
                if (lde >= lde_cmp)
                {
                    lde += de_adj;
                    lye += lye_inc;
                    if (lye >= lye_cmp) { lye += lye_adj; sl = lyi; }
                }
                rde += rde_inc;
                if (rde >= rde_cmp)
                {
                    rde += de_adj;
                    rye += rye_inc;
                    if (rye >= rye_cmp) { rye += rye_adj; sr = ryi; }
                }
                if (sl != 0 && sl == sr && tilt != 0)
                    return 1;
                tilt += sl - sr;
            }
            return 0;
        }
    }

    hw_v1edge_t L, R;
    HW_V1EdgeInit(&L, ax, ay, dx, dy, dmax);
    HW_V1EdgeInit(&R, bx, by, cx, cy, dmax);
    for (int i = 0; i < dmax; i++)
    {
        int lx = L.x, ly = L.y, rx = R.x, ry = R.y;
        HW_V1EdgeStep(&L);
        HW_V1EdgeStep(&R);
        int sdx = rx - lx, sdy = ry - ly;
        int asx = sdx < 0 ? -sdx : sdx, asy = sdy < 0 ? -sdy : sdy;
        if (asx >= asy)
        {
            int d = L.y - ly;
            if (sdy != 0 && d != 0 && d == R.y - ry)
                return 1;
        }
        else
        {
            int d = L.x - lx;
            if (sdx != 0 && d != 0 && d == R.x - rx)
                return 1;
        }
    }
    return 0;
}

/* After a textured flat command was written at local_q - 1: if VDP1 would
 * leave holes in it, move it up one slot and put the backing polygon in
 * front. Returns the new local_q. */
static HW_NOINLINE HW_HOT_O2 int HW_FlatHoleBacking(hw_flat_emit_ctx_t *fctx, int local_q)
{
#if HW_FLAT_HOLE_BACKING
    if (local_q >= fctx->qcap)
        return local_q;
    /* (hw_hole_backing_on is sampled once per job into fctx->hole_on) */
    aliased_uint32_t *c = (aliased_uint32_t *)&fctx->cmd_s_out[local_q - 1];
    /* Ceilings only: their holes show the bright sky (the top half of the
     * NBG0 picture); floor holes show its dark lower half and are barely
     * visible, so they are not worth the walk + VDP1 time. The quad is a
     * ceiling if its SRCA lies in the ceiling's pyramid (5440 B = 680 units). */
    if ((uint32_t)((c[2] >> 16) - fctx->ceil_srca) >= 680u)
        return local_q;
    uint32_t pa = c[3], pb = c[4], pc = c[5], pd = c[6];
#if HW_HOLE_ALWAYS
    /* Back every ceiling quad big enough to hole (HW_HOLE_DMIN..DMAX) instead
     * of replaying VDP1's edge stepping per quad: trades the slave walk
     * (5-9 ms/frame in the E1M1 courtyard) for VDP1 fill. */
    {
        int t, dmax = (int16_t)(pd >> 16) - (int16_t)(pa >> 16);
        if (dmax < 0) dmax = -dmax;
        t = (int16_t)pd - (int16_t)pa;                 if (t < 0) t = -t; if (t > dmax) dmax = t;
        t = (int16_t)(pc >> 16) - (int16_t)(pb >> 16); if (t < 0) t = -t; if (t > dmax) dmax = t;
        t = (int16_t)pc - (int16_t)pb;                 if (t < 0) t = -t; if (t > dmax) dmax = t;
        if (dmax < HW_HOLE_DMIN || dmax > HW_HOLE_DMAX)
            return local_q;
    }
#else
    if (fctx->fully_inside & HW_FLAT_USE_LOD1)
    {
        /* LOD1 (coarse, distant) ceilings: back every quad big enough to
         * hole instead of running the predictor, which misses more of these
         * shapes (the 2026-11-17 LOD sweep showed extra sky dots); they are
         * small on screen, so the backing fill is cheap. */
        int t, dmax = (int16_t)(pd >> 16) - (int16_t)(pa >> 16);
        if (dmax < 0) dmax = -dmax;
        t = (int16_t)pd - (int16_t)pa;                 if (t < 0) t = -t; if (t > dmax) dmax = t;
        t = (int16_t)(pc >> 16) - (int16_t)(pb >> 16); if (t < 0) t = -t; if (t > dmax) dmax = t;
        t = (int16_t)pc - (int16_t)pb;                 if (t < 0) t = -t; if (t > dmax) dmax = t;
        if (dmax < HW_HOLE_DMIN_LOD1 || dmax > HW_HOLE_DMAX)
            return local_q;
    }
    else if (!HW_V1QuadHoleRisk((int16_t)(pa >> 16), (int16_t)pa, (int16_t)(pb >> 16), (int16_t)pb,
                                (int16_t)(pc >> 16), (int16_t)pc, (int16_t)(pd >> 16), (int16_t)pd))
        return local_q;
#endif
    aliased_uint32_t *n = (aliased_uint32_t *)&fctx->cmd_s_out[local_q];
    for (int k = 0; k < 8; k++)
        n[k] = c[k];
    /* colour: the flat's most common texel (Saturn_Vdp1_FlatAvgColor). The
     * quad belongs to the ceiling if its SRCA lies inside the ceiling's
     * pyramid (5440 bytes = 680 SRCA units). */
    uint32_t tex  = fctx->avg_ceil;
    c[0] = 0x00040000u;                                     /* polygon */
    c[1] = ((0x00C0u | (((n[1] >> 16)) & 0x0600u)) << 16)   /* keep the user-clip mode */
         | ((n[1] & 0xFF00u) | tex);                        /* shade bank | texel */
    c[2] = 0;
    /* Other orientation, and inset by one pixel towards the centre: drawn
     * the other way round the polygon's edge pixels differ from the
     * textured quad's, and anything poking out would paint a solid line over
     * the farther neighbour (seen in 5thPlanet). Holes are interior. */
    {
        int vx[4] = { (int16_t)(pa >> 16), (int16_t)(pd >> 16), (int16_t)(pc >> 16), (int16_t)(pb >> 16) };
        int vy[4] = { (int16_t)pa, (int16_t)pd, (int16_t)pc, (int16_t)pb };
        int mx2 = vx[0] + vx[1] + vx[2] + vx[3];   /* 4 x centroid */
        int my2 = vy[0] + vy[1] + vy[2] + vy[3];
        for (int k = 0; k < 4; k++)
        {
            int ex = mx2 - 4 * vx[k], ey = my2 - 4 * vy[k];
            if (ex >= 4) vx[k]++; else if (ex <= -4) vx[k]--;
            if (ey >= 4) vy[k]++; else if (ey <= -4) vy[k]--;
            c[3 + k] = ((uint32_t)vx[k] << 16) | (uint16_t)vy[k];
        }
    }
    c[7] = 0;
    saturn_hw_flat_backings++;
    return local_q + 1;
#else
    (void)fctx;
    return local_q;
#endif
}

/* Cold helper for offscreen-clipped flat quads & generated clip triangles.
 * Takes 4 register arguments (r4=fctx, r5=local_q, r6=w1, r7=size_and_ceil), 0 stack arguments! */
static HW_NOINLINE HW_COLD_OS int HW_EmitFlatQuad_Clipped(
    hw_flat_emit_ctx_t *fctx, int local_q, uint32_t w1, uint32_t size_and_ceil)
{
    int x0 = fctx->clip_xy[0], y0 = fctx->clip_xy[1];
    int x1 = fctx->clip_xy[2], y1 = fctx->clip_xy[3];
    int x2 = fctx->clip_xy[4], y2 = fctx->clip_xy[5];
    int x3 = fctx->clip_xy[6], y3 = fctx->clip_xy[7];
    int vw = fctx->vw, vh = fctx->vh;
    int qcap = fctx->qcap;
    vdp1_cmd_t *cmd_s_out = fctx->cmd_s_out;
    uint16_t base_srca = (size_and_ceil & 0x80000000u) ? fctx->ceil_srca : fctx->floor_srca;
    int dy = HW_FlatQuadDy(x0, y0, x1, y1, x2, y2, x3, y3);
    uint32_t quad_size = HW_SliceFlatQuadV(y0, y1, y2, y3, size_and_ceil & 0x7FFFFFFFu);
    int ntris = 0, tx[6][3], ty[6][3];

    if (!HW_ClipFlatQuadOffscreen(&x0, &y0, &x1, &y1, &x2, &y2, &x3, &y3, vw, vh,
                                  &ntris, tx, ty))
        return local_q;

    int cw = HW_MulsW_PairAdd(x2 - x0, y3 - y1, x1 - x3, y2 - y0, 0);
    if (cw != 0 && local_q < qcap)
    {
        uint32_t p0 = ((uint32_t)x0 << 16) | (uint16_t)y0;
        uint32_t p1 = ((uint32_t)x1 << 16) | (uint16_t)y1;
        uint32_t p2 = ((uint32_t)x2 << 16) | (uint16_t)y2;
        uint32_t p3 = ((uint32_t)x3 << 16) | (uint16_t)y3;
        if (((p0 == p1) | (p1 == p2) | (p2 == p3) | (p3 == p0)) && dy > 24)
            dy = 24;

        vdp1_cmd_t *cmd = &cmd_s_out[local_q++];
        aliased_uint32_t *c32 = (aliased_uint32_t *)cmd;
        uint32_t w2 = HW_FlatSizeLOD(base_srca, quad_size, dy);
        c32[0] = (cw < 0) ? 0x00320000u : 0x00220000u;
        c32[1] = w1;
        c32[2] = w2;
        if (cw < 0)
        {
            c32[3] = p1; c32[4] = p0; c32[5] = p3; c32[6] = p2;
        }
        else
        {
            c32[3] = p0; c32[4] = p1; c32[5] = p2; c32[6] = p3;
        }
        c32[7] = 0;
        HW_FLAT_HOLE_BACKING_GATE(fctx, local_q);
    }

    const int *ptx = tx[0], *pty = ty[0];
    for (int t = 0; t < ntris && local_q < qcap; t++, ptx += 3, pty += 3)
    {
        int tx0 = ptx[0], ty0 = pty[0];
        int tx1 = ptx[1], ty1 = pty[1];
        int tx2 = ptx[2], ty2 = pty[2];
        int cw_t = HW_MulsW_PairAdd(tx2 - tx0, ty2 - ty1, tx1 - tx2, ty2 - ty0, 0);
        if (cw_t != 0)
        {
            uint32_t p0 = ((uint32_t)tx0 << 16) | (uint16_t)ty0;
            uint32_t p1 = ((uint32_t)tx1 << 16) | (uint16_t)ty1;
            uint32_t p2 = ((uint32_t)tx2 << 16) | (uint16_t)ty2;
            int dy = HW_FlatTriDy(ty0, ty1, ty2);
            vdp1_cmd_t *cmd = &cmd_s_out[local_q++];
            aliased_uint32_t *c32 = (aliased_uint32_t *)cmd;
            c32[0] = (cw_t < 0) ? 0x00320000u : 0x00220000u;
            c32[1] = w1;
            c32[2] = HW_FlatSizeLOD(base_srca, quad_size, dy);
            if (cw_t < 0)
            {
                c32[3] = p1; c32[4] = p0; c32[5] = p2; c32[6] = p2;
            }
            else
            {
                c32[3] = p0; c32[4] = p1; c32[5] = p2; c32[6] = p2;
            }
            c32[7] = 0;
        }
    }
    return local_q;
}

/* Takes 4 register arguments (r4=fctx, r5=q_ptr, r6=cw, r7=qpack), 0 stack arguments! */
static HW_NOINLINE HW_HOT_O2 int HW_EmitFlatBands_Multi(
    hw_flat_emit_ctx_t *fctx, const saturn_flat_quad_idx_t *q_ptr, int cw, uint32_t qpack)
{
    const uint32_t pmod = (PMOD_WALL | PMOD_CLIP_IN) & 0xFFFFu;
    const saturn_proj_v_t *proj_v = fctx->proj_v;
    const saturn_proj_v_t *pv0 = &proj_v[q_ptr->v[0]];
    const saturn_proj_v_t *pv1 = &proj_v[q_ptr->v[1]];
    const saturn_proj_v_t *pv2 = &proj_v[q_ptr->v[2]];
    const saturn_proj_v_t *pv3 = &proj_v[q_ptr->v[3]];

    int local_q     = (int)(qpack & 0x3FFFu);
    int n_L         = 1 + (int)((qpack >> 14) & 1u);
    int n_R         = 1 + (int)((qpack >> 15) & 1u);
    int quad_rows   = (int)((qpack >> 16) & 0xFFu);
    int base_v0     = (int)((qpack >> 24) & 0x7Fu);
    uint32_t is_ceil_bit = qpack & 0x80000000u;

    int py0, py1, py2, py3;
    fixed_t y_world;
    uint16_t base_srca;
    if (is_ceil_bit)
    {
        py0 = pv0->py_c; py1 = pv1->py_c; py2 = pv2->py_c; py3 = pv3->py_c;
        y_world   = fctx->y_ceil_w;
        base_srca = fctx->ceil_srca;
    }
    else
    {
        py0 = pv0->py_f; py1 = pv1->py_f; py2 = pv2->py_f; py3 = pv3->py_f;
        y_world   = fctx->y_floor_w;
        base_srca = fctx->floor_srca;
    }

    int vw = fctx->vw, vh = fctx->vh;
    int qcap = fctx->qcap;
    vdp1_cmd_t *cmd_s_out = fctx->cmd_s_out;
    const uint16_t *flat_cmdcolr_lut = fctx->flat_cmdcolr_lut;

    int px_L[3], py_L[3], px_R[3], py_R[3];
    fixed_t cz_L[3], cz_R[3];

    px_L[0] = pv0->px; py_L[0] = py0; cz_L[0] = pv0->cz;
    px_R[0] = pv1->px; py_R[0] = py1; cz_R[0] = pv1->cz;
    px_L[2] = pv3->px; py_L[2] = py3; cz_L[2] = pv3->cz;
    px_R[2] = pv2->px; py_R[2] = py2; cz_R[2] = pv2->cz;

    fixed_t cz_L1 = (pv0->cz >> 1) + (pv3->cz >> 1);
    fixed_t cx_L1 = (pv0->cx >> 1) + (pv3->cx >> 1);
    fixed_t cz_R1 = (pv1->cz >> 1) + (pv2->cz >> 1);
    fixed_t cx_R1 = (pv1->cx >> 1) + (pv2->cx >> 1);

    cz_L[1] = cz_L1;
    cz_R[1] = cz_R1;

    int s_L = HW_SlaveFastDiv(cz_L1);
    int s_R = HW_SlaveFastDiv(cz_R1);
    int pxL, pxR;
    HW_ProjXPair(cx_L1, s_L, cx_R1, s_R, fctx->vcx, &pxL, &pxR);
    pxL = HW_CLAMP_PROJ_WIDE(pxL);
    pxR = HW_CLAMP_PROJ_WIDE(pxR);

    int pyL, pyR;
    HW_ProjYPair(fctx->vcy, y_world, s_L, y_world, s_R, &pyL, &pyR);
    pyL = HW_CLAMP_PROJ_WIDE(pyL);
    pyR = HW_CLAMP_PROJ_WIDE(pyR);

    px_L[1] = pxL; py_L[1] = pyL;
    px_R[1] = pxR; py_R[1] = pyR;

    if (n_L < 2 && py_L[0] >= -4 && py_L[2] >= -4 && py_L[0] <= vh + 4 && py_L[2] <= vh + 4)
    {
        px_L[1] = (px_L[0] + px_L[2]) >> 1;
        py_L[1] = (py_L[0] + py_L[2]) >> 1;
    }
    if (n_R < 2 && py_R[0] >= -4 && py_R[2] >= -4 && py_R[0] <= vh + 4 && py_R[2] <= vh + 4)
    {
        px_R[1] = (px_R[0] + px_R[2]) >> 1;
        py_R[1] = (py_R[0] + py_R[2]) >> 1;
    }

    int r_lim = vw + 24;
    int b_lim = vh + 8;

    for (int s = 0; s < 2; s++)
    {
        int x0 = px_L[s],   y0 = py_L[s];
        int x1 = px_R[s],   y1 = py_R[s];
        int x2 = px_R[s+1], y2 = py_R[s+1];
        int x3 = px_L[s+1], y3 = py_L[s+1];
        int m_neg = (x0 & x1 & x2 & x3) | (y0 & y1 & y2 & y3);
        int pos_x = (x0 - vw) | (x1 - vw) | (x2 - vw) | (x3 - vw);
        int pos_y = (y0 - vh) | (y1 - vh) | (y2 - vh) | (y3 - vh);
        if ((m_neg | ~(pos_x & pos_y)) < 0)
            continue;

        int s_clipped = ((y0 | y1 | y2 | y3 | (vh - y0) | (vh - y1) | (vh - y2) | (vh - y3)) < 0);
        int r_start = (s * quad_rows) >> 1;
        int r_end   = ((s + 1) * quad_rows) >> 1;
        int s_rows  = r_end - r_start;
        if (s_rows < 1) s_rows = 1;
        int v0 = base_v0 + (quad_rows - r_end);
        uint32_t strip_size = ((uint32_t)v0 << 16) | fctx->size_wbits | (uint32_t)s_rows;

        unsigned int cz_s_avg = ((unsigned int)cz_L[s] >> 2) + ((unsigned int)cz_R[s] >> 2) +
                                ((unsigned int)cz_L[s+1] >> 2) + ((unsigned int)cz_R[s+1] >> 2);
        unsigned int cz_s_beg = ((unsigned int)cz_L[s] >> 1) + ((unsigned int)cz_R[s] >> 1);
        unsigned int cz_s_end = ((unsigned int)cz_L[s+1] >> 1) + ((unsigned int)cz_R[s+1] >> 1);
        unsigned int cz_s_min = (cz_s_beg < cz_s_end) ? cz_s_beg : cz_s_end;
        unsigned int cz_s_max = (cz_s_beg > cz_s_end) ? cz_s_beg : cz_s_end;
        unsigned int cz_strip = s_clipped ? ((cz_s_avg >> 1) + (cz_s_max >> 1))
                                          : ((cz_s_min >> 1) + (cz_s_avg >> 1));
        unsigned int zb = cz_strip >> 20;
        if (__builtin_expect(zb > 127u, 0)) zb = 127u;
        uint32_t w1 = (pmod << 16) | ((uint32_t)flat_cmdcolr_lut[zb] & 0xFF00u);

        if (__builtin_expect(((x0 + 24) | (x1 + 24) | (x2 + 24) | (x3 + 24) |
                              (r_lim - x0) | (r_lim - x1) | (r_lim - x2) | (r_lim - x3) |
                              (y0 + 2) | (y1 + 2) | (y2 + 2) | (y3 + 2) |
                              (b_lim - y0) | (b_lim - y1) | (b_lim - y2) | (b_lim - y3)) < 0, 0))
        {
            fctx->clip_xy[0] = x0; fctx->clip_xy[1] = y0;
            fctx->clip_xy[2] = x1; fctx->clip_xy[3] = y1;
            fctx->clip_xy[4] = x2; fctx->clip_xy[5] = y2;
            fctx->clip_xy[6] = x3; fctx->clip_xy[7] = y3;
            local_q = HW_EmitFlatQuad_Clipped(fctx, local_q, w1, strip_size | is_ceil_bit);
            continue;
        }

        if (cw != 0 && local_q < qcap)
        {
            uint32_t p0 = ((uint32_t)x0 << 16) | (uint16_t)y0;
            uint32_t p1 = ((uint32_t)x1 << 16) | (uint16_t)y1;
            uint32_t p2 = ((uint32_t)x2 << 16) | (uint16_t)y2;
            uint32_t p3 = ((uint32_t)x3 << 16) | (uint16_t)y3;

            vdp1_cmd_t *cmd = &cmd_s_out[local_q++];
            aliased_uint32_t *c32 = (aliased_uint32_t *)cmd;
            uint32_t w2 = __builtin_expect(fctx->size_wbits == HW_FLAT_SIZE_W64, 1)
                ? ((((uint32_t)base_srca + (uint32_t)(v0 << 3)) << 16) | 0x0800u | (uint32_t)s_rows)
                : HW_FlatSizeLOD(base_srca, strip_size, 32);
            c32[0] = (cw < 0) ? 0x00320000u : 0x00220000u;
            c32[1] = w1;
            c32[2] = w2;
            if (cw < 0)
            {
                c32[3] = p1; c32[4] = p0; c32[5] = p3; c32[6] = p2;
            }
            else
            {
                c32[3] = p0; c32[4] = p1; c32[5] = p2; c32[6] = p3;
            }
            c32[7] = 0;
            HW_FLAT_HOLE_BACKING_GATE(fctx, local_q);
        }
    }
    return local_q;
}

/* Takes 4 register arguments (r4=fctx, r5=q_ptr, r6=cw, r7=qpack), 0 stack arguments! */
static HW_NOINLINE HW_HOT_O2 int HW_EmitFlatBands(
    hw_flat_emit_ctx_t *fctx, const saturn_flat_quad_idx_t *q_ptr, int cw, uint32_t qpack)
{
    const saturn_proj_v_t *proj_v = fctx->proj_v;
    const saturn_proj_v_t *pv0 = &proj_v[q_ptr->v[0]];
    const saturn_proj_v_t *pv1 = &proj_v[q_ptr->v[1]];
    const saturn_proj_v_t *pv2 = &proj_v[q_ptr->v[2]];
    const saturn_proj_v_t *pv3 = &proj_v[q_ptr->v[3]];

    int local_q = (int)(qpack & 0x3FFFu);
    int qcap    = fctx->qcap;
    int vh      = fctx->vh;
    int py0, py1, py2, py3;
    if (qpack & 0x80000000u)
    {
        py0 = pv0->py_c; py1 = pv1->py_c; py2 = pv2->py_c; py3 = pv3->py_c;
    }
    else
    {
        py0 = pv0->py_f; py1 = pv1->py_f; py2 = pv2->py_f; py3 = pv3->py_f;
    }

    int cy0 = (py0 < 0) ? 0 : ((py0 > vh) ? vh : py0);
    int cy1 = (py1 < 0) ? 0 : ((py1 > vh) ? vh : py1);
    int cy2 = (py2 < 0) ? 0 : ((py2 > vh) ? vh : py2);
    int cy3 = (py3 < 0) ? 0 : ((py3 > vh) ? vh : py3);
    int d03 = cy3 - cy0; if (d03 < 0) d03 = -d03;
    int d12 = cy2 - cy1; if (d12 < 0) d12 = -d12;
    fixed_t cz_L_min = (pv0->cz < pv3->cz) ? pv0->cz : pv3->cz;
    fixed_t cz_R_min = (pv1->cz < pv2->cz) ? pv1->cz : pv2->cz;
    uint32_t multi_bits = 0;
    if (__builtin_expect(!(fctx->fully_inside & HW_FLAT_USE_LOD1), 1))
    {
        if (__builtin_expect(cz_L_min < (128 << FRACBITS) && d03 > 36, 0))
            multi_bits |= 0x4000u;
        if (__builtin_expect(cz_R_min < (128 << FRACBITS) && d12 > 36, 0))
            multi_bits |= 0x8000u;
    }

    if (__builtin_expect(multi_bits != 0 && local_q + 2 <= qcap, 0))
    {
        return HW_EmitFlatBands_Multi(fctx, q_ptr, cw, qpack | multi_bits);
    }

    if (local_q < qcap)
    {
        const uint32_t pmod = (PMOD_WALL | PMOD_CLIP_IN) & 0xFFFFu;
        fixed_t cz_near = (cz_L_min < cz_R_min) ? cz_L_min : cz_R_min;
        fixed_t cz_L_max = (pv0->cz > pv3->cz) ? pv0->cz : pv3->cz;
        fixed_t cz_R_max = (pv1->cz > pv2->cz) ? pv1->cz : pv2->cz;
        fixed_t cz_far = (cz_L_max > cz_R_max) ? cz_L_max : cz_R_max;
        unsigned int cz_avg = ((unsigned int)pv0->cz >> 2) + ((unsigned int)pv1->cz >> 2) + ((unsigned int)pv2->cz >> 2) + ((unsigned int)pv3->cz >> 2);
        int v_clipped = ((py0 | py1 | py2 | py3 | (vh - py0) | (vh - py1) | (vh - py2) | (vh - py3)) < 0);
        unsigned int cz = v_clipped ? ((cz_avg >> 1) + ((unsigned int)cz_far >> 1))
                                    : (((unsigned int)cz_near >> 1) + (cz_avg >> 1));
        unsigned int zb = cz >> 20;
        if (__builtin_expect(zb > 127u, 0)) zb = 127u;
        uint32_t w1 = (pmod << 16) | ((uint32_t)fctx->flat_cmdcolr_lut[zb] & 0xFF00u);

        uint32_t quad_size = ((qpack >> 8) & 0x007F0000u) | fctx->size_wbits | ((qpack >> 16) & 0xFFu);
        int x0 = pv0->px, y0 = py0;
        int x1 = pv1->px, y1 = py1;
        int x2 = pv2->px, y2 = py2;
        int x3 = pv3->px, y3 = py3;

        int r_lim = fctx->vw + 24;
        int b_lim = vh + 8;
        if (__builtin_expect(((x0 + 24) | (x1 + 24) | (x2 + 24) | (x3 + 24) |
                              (r_lim - x0) | (r_lim - x1) | (r_lim - x2) | (r_lim - x3) |
                              (y0 + 2) | (y1 + 2) | (y2 + 2) | (y3 + 2) |
                              (b_lim - y0) | (b_lim - y1) | (b_lim - y2) | (b_lim - y3)) < 0, 0))
        {
            fctx->clip_xy[0] = x0; fctx->clip_xy[1] = y0;
            fctx->clip_xy[2] = x1; fctx->clip_xy[3] = y1;
            fctx->clip_xy[4] = x2; fctx->clip_xy[5] = y2;
            fctx->clip_xy[6] = x3; fctx->clip_xy[7] = y3;
            return HW_EmitFlatQuad_Clipped(fctx, local_q, w1, quad_size | (qpack & 0x80000000u));
        }

        uint16_t base_srca = (qpack & 0x80000000u) ? fctx->ceil_srca : fctx->floor_srca;
        int dy = HW_FlatQuadDy_PreClamped(x0, y0, x1, y1, x2, y2, x3, y3,
                                          cy0, cy1, cy2, cy3, d03, d12);
        if (cz_near < (448 << FRACBITS) && dy >= 5 && dy < 10)
            dy = 10;
        uint32_t w2 = HW_FlatSizeLOD(base_srca, quad_size, dy);

        uint32_t w0, w3, w4, w5, w6;
        uint32_t x0_hi = (uint32_t)x0 << 16;
        uint32_t x1_hi = (uint32_t)x1 << 16;
        uint32_t x2_hi = (uint32_t)x2 << 16;
        uint32_t x3_hi = (uint32_t)x3 << 16;

        if (cw < 0)
        {
            w0 = 0x00320000u;
            w3 = x1_hi | (uint16_t)y1;
            w4 = x0_hi | (uint16_t)y0;
            w5 = x3_hi | (uint16_t)y3;
            w6 = x2_hi | (uint16_t)y2;
        }
        else
        {
            w0 = 0x00220000u;
            w3 = x0_hi | (uint16_t)y0;
            w4 = x1_hi | (uint16_t)y1;
            w5 = x2_hi | (uint16_t)y2;
            w6 = x3_hi | (uint16_t)y3;
        }

        vdp1_cmd_t *cmd = &fctx->cmd_s_out[local_q++];
        aliased_uint32_t *c32 = (aliased_uint32_t *)cmd;
        c32[0] = w0;
        c32[1] = w1;
        c32[2] = w2;
        c32[3] = w3;
        c32[4] = w4;
        c32[5] = w5;
        c32[6] = w6;
        c32[7] = 0;
        HW_FLAT_HOLE_BACKING_GATE(fctx, local_q);
    }
    return local_q;
}

/* Takes 3 register arguments (r4=fctx, r5=q_ptr, r6=local_q), 0 stack arguments! */
static HW_NOINLINE HW_COLD_OS int HW_Worker_ClipNearQuad(
    const hw_flat_emit_ctx_t *fctx, const saturn_flat_quad_idx_t *q_ptr, int local_q)
{
    fixed_t raw_cx[4]  __attribute__((aligned(16)));
    fixed_t raw_cz[4]  __attribute__((aligned(16)));
    fixed_t clip_cx[8] __attribute__((aligned(16)));
    fixed_t clip_cz[8] __attribute__((aligned(16)));
    int sx[8], sy_f[8], sy_c[8];
    int s_cache[8];

    const saturn_proj_v_t *proj_v = fctx->proj_v;
    int i0 = q_ptr->v[0], i1 = q_ptr->v[1], i2 = q_ptr->v[2], i3 = q_ptr->v[3];
    const saturn_proj_v_t *pv0 = &proj_v[i0];
    const saturn_proj_v_t *pv1 = &proj_v[i1];
    const saturn_proj_v_t *pv2 = &proj_v[i2];
    const saturn_proj_v_t *pv3 = &proj_v[i3];

    raw_cx[0] = pv0->cx; raw_cz[0] = pv0->cz;
    raw_cx[1] = pv1->cx; raw_cz[1] = pv1->cz;
    raw_cx[2] = pv2->cx; raw_cz[2] = pv2->cz;
    raw_cx[3] = pv3->cx; raw_cz[3] = pv3->cz;

    if (!(fctx->fully_inside & 3) && HW_OutsideFrustum(raw_cx, raw_cz, 4))
        return local_q;

    int base_v0 = 0;
    int quad_rows = 64;
    if (fctx->near_size >= 0)
    {
        base_v0   = (int)((uint32_t)fctx->near_size >> 16);
        quad_rows = (int)(fctx->near_size & 0xFFFF);
    }
    else if (!(fctx->fully_inside & HW_FLAT_USE_LOD1))
    {
        int wy0 = pv0->wy, wy1 = pv1->wy;
        int wy2 = pv2->wy, wy3 = pv3->wy;
        int y_bot = (wy0 + wy1) >> 1;
        int y_top = (wy2 + wy3) >> 1;
        int dy = y_top - y_bot;
        if (wy2 >= wy1 && wy3 >= wy0 && (unsigned int)(dy - 1) < 64u)
        {
            int vn = (-y_top) & 63;
            if (vn + dy <= 64)
            {
                base_v0 = vn;
                quad_rows = dy;
            }
        }
    }

    fixed_t cz_near = HW_NEAR_Z;
    int n_clip = 0;
    int behind_mask = 0;
    fixed_t t_out = 0, t_in = 0;
    for (int k = 0; k < 4; k++)
    {
        int next = (k + 1 == 4) ? 0 : k + 1;
        fixed_t cza = raw_cz[k],     czb = raw_cz[next];
        fixed_t cxa = raw_cx[k],     cxb = raw_cx[next];

        if (cza >= cz_near)
        {
            clip_cx[n_clip] = cxa;
            clip_cz[n_clip] = cza;
            n_clip++;
            if (czb < cz_near)
            {
                fixed_t t = HW_ClampedFrac((unsigned int)(cza - cz_near), (unsigned int)(cza - czb));
                if (t > FRACUNIT) t = FRACUNIT;
                t_out = t;

                clip_cx[n_clip] = (int32_t)((uint32_t)cxa + ((uint32_t)FixedMul(t, (cxb >> 1) - (cxa >> 1)) << 1));
                clip_cz[n_clip] = cz_near;
                n_clip++;
            }
        }
        else
        {
            behind_mask |= (1 << k);
            if (czb >= cz_near)
            {
                fixed_t t = HW_ClampedFrac((unsigned int)(cz_near - cza), (unsigned int)(czb - cza));
                if (t > FRACUNIT) t = FRACUNIT;
                t_in = t;

                clip_cx[n_clip] = (int32_t)((uint32_t)cxa + ((uint32_t)FixedMul(t, (cxb >> 1) - (cxa >> 1)) << 1));
                clip_cz[n_clip] = cz_near;
                n_clip++;
            }
        }
    }

    if (n_clip < 3 || n_clip > 8)
        return local_q;

    if (n_clip == 4)
    {
        if (behind_mask == 3)
        {
            /* South edge (v0, v1) clipped by near plane: loop emitted (v1', v2, v3, v0').
             * Rotate right by 1 slot to restore canonical (v0', v1', v2, v3) UV orientation,
             * and slice quad_rows to the kept fraction so 64 rows aren't squished! */
            fixed_t tx = clip_cx[3], tz = clip_cz[3];
            clip_cx[3] = clip_cx[2]; clip_cz[3] = clip_cz[2];
            clip_cx[2] = clip_cx[1]; clip_cz[2] = clip_cz[1];
            clip_cx[1] = clip_cx[0]; clip_cz[1] = clip_cz[0];
            clip_cx[0] = tx;         clip_cz[0] = tz;

            fixed_t t_keep = (t_out + (FRACUNIT - t_in)) >> 1;
            int new_rows = ((quad_rows * (t_keep >> 8)) + 128) >> 8;
            if (new_rows < 1) new_rows = 1;
            else if (new_rows > quad_rows) new_rows = quad_rows;
            quad_rows = new_rows;
        }
        else if (behind_mask == 12)
        {
            /* North edge (v3, v2) clipped by near plane: loop emitted (v0, v1, v2', v3').
             * Advance base_v0 and slice quad_rows to the kept South fraction! */
            fixed_t t_keep = (t_out + (FRACUNIT - t_in)) >> 1;
            int new_rows = ((quad_rows * (t_keep >> 8)) + 128) >> 8;
            if (new_rows < 1) new_rows = 1;
            else if (new_rows > quad_rows) new_rows = quad_rows;
            base_v0 += (quad_rows - new_rows);
            quad_rows = new_rows;
        }
    }

    int size_pack = (base_v0 << 16) | quad_rows;

    int vw = fctx->vw, vh = fctx->vh;
    int vcx = fctx->vcx, vcy = fctx->vcy;
    int min_x = 9999, max_x = -9999;
    int min_yf = 9999, max_yf = -9999;
    int min_yc = 9999, max_yc = -9999;
    fixed_t min_cz = 0x7FFFFFFF, max_cz = 0;
    for (int k = 0; k < n_clip; k++)
    {
        int s = HW_SlaveFastDiv(clip_cz[k]);
        int px = HW_CLAMP_PROJ_WIDE(HW_ProjX(clip_cx[k], s, vcx));
        sx[k] = px;
        s_cache[k] = s;

        if (px < min_x) min_x = px;
        if (px > max_x) max_x = px;
        if (clip_cz[k] < min_cz) min_cz = clip_cz[k];
        if (clip_cz[k] > max_cz) max_cz = clip_cz[k];
    }

    if (max_x <= 0 || min_x >= vw || min_x >= max_x)
        return local_q;

    if (fctx->solid_count > 0 && HW_Slave_IsSpanOccluded(fctx, min_x < 0 ? 0 : min_x, max_x > vw ? vw : max_x, vw))
        return local_q;

    if (fctx->emit_floor)
    {
        fixed_t y_floor_w = fctx->y_floor_w;
        for (int k = 0; k < n_clip; k++)
        {
            int py = HW_CLAMP_PROJ_WIDE(HW_ProjY(y_floor_w, s_cache[k], vcy));
            sy_f[k] = py;
            if (py < min_yf) min_yf = py;
            if (py > max_yf) max_yf = py;
        }
    }
    if (fctx->emit_ceil)
    {
        fixed_t y_ceil_w = fctx->y_ceil_w;
        for (int k = 0; k < n_clip; k++)
        {
            int py = HW_CLAMP_PROJ_WIDE(HW_ProjY(y_ceil_w, s_cache[k], vcy));
            sy_c[k] = py;
            if (py < min_yc) min_yc = py;
            if (py > max_yc) max_yc = py;
        }
    }

    vdp1_cmd_t *cmd_s_out = fctx->cmd_s_out;
    int qcap = fctx->qcap;
    const uint16_t *flat_cmdcolr_lut = fctx->flat_cmdcolr_lut;

    if (fctx->emit_ceil && max_yc > (int)fctx->ap_ytop && min_yc < (int)fctx->ap_ybot)
    {
        unsigned int zb = ((unsigned int)min_cz + (unsigned int)max_cz) >> 21;
        if (__builtin_expect(zb > 127u, 0)) zb = 127u;
        int qcount = local_q;
        HW_Worker_EmitPolyQuads(cmd_s_out, &qcount, qcap, sx, sy_c, n_clip, fctx->ceil_srca, ((int)flat_cmdcolr_lut[zb] & 0xFF00) | size_pack, vw, vh);
        local_q = qcount;
    }

    if (fctx->emit_floor && max_yf > (int)fctx->ap_ytop && min_yf < (int)fctx->ap_ybot)
    {
        unsigned int zb = ((unsigned int)min_cz + (unsigned int)max_cz) >> 21;
        if (__builtin_expect(zb > 127u, 0)) zb = 127u;
        int qcount = local_q;
        HW_Worker_EmitPolyQuads(cmd_s_out, &qcount, qcap, sx, sy_f, n_clip, fctx->floor_srca, ((int)flat_cmdcolr_lut[zb] & 0xFF00) | size_pack, vw, vh);
        local_q = qcount;
    }
    return local_q;
}

/* =========================================================================
 * Texture-correct banded emitter for flat quads near the camera.
 *
 * The old paths fan-split near-plane / off-screen clipped quads into
 * polygons and gave EVERY piece the quad's whole texture slice, so the
 * pattern repeated close to the viewer. Here the quad is cut into row bands
 * in camera space (each band keeps an exact texture row range), and each
 * band is clipped against z_eff = max(near plane, the depth at which the
 * plane leaves the screen's top/bottom guard band). Clipped corners slide
 * along the band's side edges, which trims texture rows exactly. A full
 * 64x64 cell whose clip line runs across its columns is redrawn transposed
 * so the cut still falls on rows. More bands near the camera also tame
 * VDP1's affine (non-perspective) warp.
 * ========================================================================= */

/* Smallest camera depth whose projected offset |y_w * s| stays within
 * limit_px (s = SATURN_OCLUT, decreasing with depth). */
static HW_NOINLINE HW_COLD_OS fixed_t HW_ScreenClipDepth(fixed_t y_w, int limit_px)
{
    unsigned int lo = HW_NEAR_Z_UNITS, hi = 4096;
    if (y_w < 0) y_w = -y_w;
    if (limit_px < 8) limit_px = 8;
    if (HW_MulHigh(y_w, HW_SlaveFastDiv((fixed_t)(lo << FRACBITS))) <= limit_px)
        return HW_NEAR_Z;
    while (lo + 1 < hi)
    {
        unsigned int mid = (lo + hi) >> 1;
        if (HW_MulHigh(y_w, HW_SlaveFastDiv((fixed_t)(mid << FRACBITS))) <= limit_px)
            hi = mid;
        else
            lo = mid;
    }
    return (fixed_t)(hi << FRACBITS);
}

/* Memoised HW_ScreenClipDepth (same result; one table per CPU's fctx). */
HW_ALWAYS_INLINE fixed_t HW_ScreenClipDepthMemo(hw_flat_emit_ctx_t *fctx, fixed_t y_w, int limit_px)
{
#if HW_SCD_MEMO
    unsigned k = ((unsigned)y_w >> 14 ^ (unsigned)y_w >> 18 ^ (unsigned)limit_px) & (HW_SCD_MEMO - 1);
    if (fctx->scd_y[k] == y_w && fctx->scd_lim[k] == limit_px)
        return fctx->scd_z[k];
    fixed_t z = HW_ScreenClipDepth(y_w, limit_px);
    fctx->scd_y[k] = y_w;
    fctx->scd_lim[k] = limit_px;
    fctx->scd_z[k] = z;
    return z;
#else
    (void)fctx;
    return HW_ScreenClipDepth(y_w, limit_px);
#endif
}

/* Point where segment in->out (camera space) reaches depth z (in is in front). */
HW_ALWAYS_INLINE void HW_SlideToDepth(fixed_t in_cx, fixed_t in_cz, fixed_t out_cx, fixed_t out_cz,
                                      fixed_t z, fixed_t *rcx, fixed_t *rcz, fixed_t *rf)
{
    fixed_t f = HW_ClampedFrac((unsigned int)(in_cz - z), (unsigned int)(in_cz - out_cz));
    if (f > FRACUNIT) f = FRACUNIT;
    *rcx = in_cx + FixedMul(out_cx - in_cx, f);
    *rcz = z;
    *rf  = f;
}

#define HW_FLAT_BANDS_MAX 4

/* x / n for n in 1..HW_FLAT_BANDS_MAX and x >= 0 (2026-11-15): constant
 * divisors compile to shifts / a multiply instead of ~480 __sdivsi3 calls
 * (~1.4 ms of slave time) per heavy frame. Same results as x / n. */
HW_ALWAYS_INLINE int HW_DivBands(unsigned int x, int n)
{
    switch (n)
    {
    case 1:  return (int)x;
    case 2:  return (int)(x >> 1);
    case 3:  return (int)(x / 3u);
    default: return (int)(x >> 2);
    }
}

/* Emits one surface (floor or ceiling) of quad qp with texture rows
 * [start, start + count). Returns the new local_q. */
static HW_NOINLINE HW_COLD_OS int HW_EmitFlatQuadBanded(
    hw_flat_emit_ctx_t *fctx, const saturn_flat_quad_idx_t *qp,
    int start, int count, int is_ceil, uint16_t srca, uint16_t alt_srca, int local_q)
{
    const saturn_proj_v_t *proj_v = fctx->proj_v;
    fixed_t cx[4], cz[4];
    int i, k, n_bands;
    int order[4] = { 0, 1, 2, 3 };
    const fixed_t z_eff = is_ceil ? fctx->z_eff_ceil : fctx->z_eff_floor;
    const fixed_t y_w   = is_ceil ? fctx->y_ceil_w : fctx->y_floor_w;
    const int vw = fctx->vw, vh = fctx->vh, vcx = fctx->vcx, vcy = fctx->vcy;
    const int qcap = fctx->qcap;
    const uint32_t pmod = (PMOD_WALL | PMOD_CLIP_IN) & 0xFFFFu;

    if (count <= 0 || srca == 0)
        return local_q;

    for (i = 0; i < 4; i++)
    {
        const saturn_proj_v_t *pv = &proj_v[qp->v[i]];
        cx[i] = pv->cx;
        cz[i] = pv->cz;
    }

    /* Depth changes mostly along the columns (p0->p1)? A full cell can be
     * drawn transposed (v2, v1, v0, v3) so the clip slices rows instead. */
    if (alt_srca && start == 0 && count == 64)
    {
        fixed_t d_row = (cz[0] >> 1) + (cz[1] >> 1) - (cz[3] >> 1) - (cz[2] >> 1);
        fixed_t d_col = (cz[1] >> 1) + (cz[2] >> 1) - (cz[0] >> 1) - (cz[3] >> 1);
        if (d_row < 0) d_row = -d_row;
        if (d_col < 0) d_col = -d_col;
        if (d_col > d_row)
        {
            order[0] = 2; order[2] = 0;
            srca = alt_srca;
        }
    }
    {
        fixed_t tx[4], tz[4];
        for (i = 0; i < 4; i++) { tx[i] = cx[order[i]]; tz[i] = cz[order[i]]; }
        for (i = 0; i < 4; i++) { cx[i] = tx[i]; cz[i] = tz[i]; }
    }

    /* Band count from the depth ratio between the row-start and row-end
     * edges (clamped to z_eff): bands only fix perspective along the rows,
     * and each one is an extra VDP1 command. */
    {
        fixed_t z_s = (cz[3] >> 1) + (cz[2] >> 1);
        fixed_t z_e = (cz[0] >> 1) + (cz[1] >> 1);
        if (z_s < z_eff) z_s = z_eff;
        if (z_e < z_eff) z_e = z_eff;
        fixed_t z_lo = (z_s < z_e) ? z_s : z_e;
        fixed_t z_hi = (z_s < z_e) ? z_e : z_s;
        int needs_clip = (cz[0] < z_eff) | (cz[1] < z_eff) | (cz[2] < z_eff) | (cz[3] < z_eff);
        if (needs_clip || z_hi >= z_lo * 3)
            n_bands = HW_FLAT_BANDS_MAX;
        else if (z_hi * 2 >= z_lo * 3)
            n_bands = 2;
        else
            n_bands = 1;
        if (n_bands > count)
            n_bands = count;
    }
    for (k = 0; k < n_bands; k++)
    {
        /* Band corners: rows run p3p2 (start) -> p0p1 (start + count). */
        fixed_t t0 = (fixed_t)HW_DivBands((unsigned int)(k * FRACUNIT), n_bands);
        fixed_t t1 = (fixed_t)HW_DivBands((unsigned int)((k + 1) * FRACUNIT), n_bands);
        int r0 = start + HW_DivBands((unsigned int)(count * k), n_bands);
        int r1 = start + HW_DivBands((unsigned int)(count * (k + 1)), n_bands);
        fixed_t bx[4], bz[4];
        if (r1 <= r0)
            continue;
        /* q0 = row-end left, q1 = row-end right, q2 = row-start right, q3 = row-start left */
        bx[3] = cx[3] + FixedMul(cx[0] - cx[3], t0); bz[3] = cz[3] + FixedMul(cz[0] - cz[3], t0);
        bx[2] = cx[2] + FixedMul(cx[1] - cx[2], t0); bz[2] = cz[2] + FixedMul(cz[1] - cz[2], t0);
        bx[0] = cx[3] + FixedMul(cx[0] - cx[3], t1); bz[0] = cz[3] + FixedMul(cz[0] - cz[3], t1);
        bx[1] = cx[2] + FixedMul(cx[1] - cx[2], t1); bz[1] = cz[2] + FixedMul(cz[1] - cz[2], t1);

        int out = 0;
        for (i = 0; i < 4; i++)
            if (bz[i] < z_eff) out |= 1 << i;
        if (out == 15)
            continue;
        /* One corner out: the slide below covers the pentagon minus one
         * triangle (the kept neighbour, both clip points); drawn separately
         * as a flat-colour polygon, see after the band's colour. */
        int tri_on = 0;
        fixed_t tri_x[3], tri_z[3];
        if (out)
        {
            fixed_t f0, f1;
            switch (out)
            {
            case 3:   /* row-end edge out: slide along the sides, trim rows at the end */
                HW_SlideToDepth(bx[3], bz[3], bx[0], bz[0], z_eff, &bx[0], &bz[0], &f0);
                HW_SlideToDepth(bx[2], bz[2], bx[1], bz[1], z_eff, &bx[1], &bz[1], &f1);
                r1 = r0 + (((r1 - r0) * ((f0 + f1) >> 1)) + (FRACUNIT >> 1)) / FRACUNIT;
                if (r1 <= r0) r1 = r0 + 1;
                break;
            case 12:  /* row-start edge out: trim rows at the start */
                HW_SlideToDepth(bx[0], bz[0], bx[3], bz[3], z_eff, &bx[3], &bz[3], &f0);
                HW_SlideToDepth(bx[1], bz[1], bx[2], bz[2], z_eff, &bx[2], &bz[2], &f1);
                r0 = r1 - (((r1 - r0) * ((f0 + f1) >> 1)) + (FRACUNIT >> 1)) / FRACUNIT;
                if (r0 >= r1) r0 = r1 - 1;
                break;
            case 9:   /* left side out (q0, q3): slide along the row edges */
                HW_SlideToDepth(bx[1], bz[1], bx[0], bz[0], z_eff, &bx[0], &bz[0], &f0);
                HW_SlideToDepth(bx[2], bz[2], bx[3], bz[3], z_eff, &bx[3], &bz[3], &f1);
                break;
            case 6:   /* right side out (q1, q2) */
                HW_SlideToDepth(bx[0], bz[0], bx[1], bz[1], z_eff, &bx[1], &bz[1], &f0);
                HW_SlideToDepth(bx[3], bz[3], bx[2], bz[2], z_eff, &bx[2], &bz[2], &f1);
                break;
            default:
            {
                /* One or three corners out: slide each out corner towards an
                 * in-front neighbour (row partner first, then side partner);
                 * a corner with no in-front neighbour collapses onto the
                 * midpoint of the two slid neighbours (triangle). */
                static const int8_t row_p[4]  = { 1, 0, 3, 2 };
                static const int8_t side_p[4] = { 3, 2, 1, 0 };
                fixed_t ox[4], oz[4];
                int lone = -1;
                for (i = 0; i < 4; i++) { ox[i] = bx[i]; oz[i] = bz[i]; }
                for (i = 0; i < 4; i++)
                {
                    if (!(out & (1 << i)))
                        continue;
                    /* Both neighbours in front (one corner out): the exact
                     * clip is a pentagon, and sliding along one edge drops
                     * the triangle next to the OTHER neighbour. Slide towards
                     * the deeper neighbour, so the dropped triangle hugs the
                     * shallower one, nearest the clip line, i.e. off screen.
                     * (Always taking the row partner dropped a visible
                     * triangle down to the top rows: the white mark at the
                     * top edge of the view, hardware video 18:30, E1M1
                     * X738 Y-3147 A353.) */
                    int pr = row_p[i], ps = side_p[i];
                    int p;
                    if (!(out & (1 << pr)) && !(out & (1 << ps)))
                        p = (oz[ps] > oz[pr]) ? ps : pr;
                    else
                        p = (out & (1 << pr)) ? ps : pr;
                    if (out & (1 << p)) { lone = i; continue; }
                    HW_SlideToDepth(ox[p], oz[p], ox[i], oz[i], z_eff, &bx[i], &bz[i], &f0);
                    if (!(out & (1 << pr)) && !(out & (1 << ps)))
                    {
                        /* the triangle this slide drops: other neighbour q,
                         * its clip point on q-i, and the slid point */
                        int q = (p == pr) ? ps : pr;
                        fixed_t qx, qz;
                        HW_SlideToDepth(ox[q], oz[q], ox[i], oz[i], z_eff, &qx, &qz, &f1);
                        tri_x[0] = ox[q]; tri_z[0] = oz[q];
                        tri_x[1] = qx;    tri_z[1] = qz;
                        tri_x[2] = bx[i]; tri_z[2] = bz[i];
                        tri_on = 1;
                    }
                }
                if (lone >= 0)
                {
                    int a = row_p[lone], b = side_p[lone];
                    bx[lone] = (bx[a] >> 1) + (bx[b] >> 1);
                    bz[lone] = (bz[a] >> 1) + (bz[b] >> 1);
                    if (bz[lone] < z_eff) bz[lone] = z_eff;
                }
                break;
            }
            }
        }

        /* Project the band */
        int px[4], py[4];
        fixed_t cz_min = bz[0], cz_max = bz[0];
        for (i = 0; i < 4; i++)
        {
            int s = HW_SlaveFastDiv(bz[i]);
            px[i] = HW_ProjX(bx[i], s, vcx);
            py[i] = HW_ProjY(y_w, s, vcy);
            if (bz[i] < cz_min) cz_min = bz[i];
            if (bz[i] > cz_max) cz_max = bz[i];
        }
        if ((px[0] < 0 && px[1] < 0 && px[2] < 0 && px[3] < 0) ||
            (px[0] > vw && px[1] > vw && px[2] > vw && px[3] > vw) ||
            (py[0] < 0 && py[1] < 0 && py[2] < 0 && py[3] < 0) ||
            (py[0] > vh && py[1] > vh && py[2] > vh && py[3] > vh))
            continue;
        if (is_ceil)
        {
            if (py[0] < (int)fctx->ap_ytop && py[1] < (int)fctx->ap_ytop &&
                py[2] < (int)fctx->ap_ytop && py[3] < (int)fctx->ap_ytop)
                continue;
        }
        else if (py[0] > (int)fctx->ap_ybot && py[1] > (int)fctx->ap_ybot &&
                 py[2] > (int)fctx->ap_ybot && py[3] > (int)fctx->ap_ybot)
            continue;

        int cw = HW_MulsW_PairAdd(px[2] - px[0], py[3] - py[1], px[1] - px[3], py[2] - py[0], 0);
        if (cw == 0)
            continue;

        unsigned int zb = (((unsigned int)cz_min >> 1) + ((unsigned int)cz_max >> 1)) >> 20;
        if (zb > 127u) zb = 127u;
        uint32_t w1 = (pmod << 16) | ((uint32_t)fctx->flat_cmdcolr_lut[zb] & 0xFF00u);
        uint32_t quad_size = ((uint32_t)r0 << 16) | fctx->size_wbits | (uint32_t)(r1 - r0);

        /* The triangle the one-corner slide dropped (see tri_on): a small
         * piece at the clip line, i.e. the screen's top / bottom edge. Drawn
         * untextured in the flat's most common colour; leaving it out let the
         * sky behind the view show through (white marks on hardware). */
        if (tri_on && local_q < qcap)
        {
            int tx[3], ty[3], on = 0;
            for (i = 0; i < 3; i++)
            {
                int s = HW_SlaveFastDiv(tri_z[i]);
                tx[i] = HW_ProjX(tri_x[i], s, vcx);
                ty[i] = HW_ProjY(y_w, s, vcy);
                if ((unsigned int)(tx[i] + 1000) > 2000u || (unsigned int)(ty[i] + 1000) > 2000u)
                    on = -1;
                else if (on >= 0 && ty[i] >= 0 && ty[i] <= vh)
                    on = 1;
            }
            if (on > 0)
            {
                aliased_uint32_t *t32 = (aliased_uint32_t *)&fctx->cmd_s_out[local_q++];
                uint32_t col = (uint32_t)(is_ceil ? fctx->avg_ceil : fctx->avg_floor);
                t32[0] = 0x00040000u;                                   /* polygon */
                t32[1] = ((0x00C0u | (pmod & 0x0600u)) << 16) | (w1 & 0xFF00u) | col;
                t32[2] = 0;
                t32[3] = ((uint32_t)tx[0] << 16) | (uint16_t)ty[0];
                t32[4] = ((uint32_t)tx[1] << 16) | (uint16_t)ty[1];
                t32[5] = ((uint32_t)tx[2] << 16) | (uint16_t)ty[2];
                t32[6] = t32[5];
                t32[7] = 0;
            }
        }

        int big = 0;
        for (i = 0; i < 4; i++)
            if ((unsigned int)(px[i] + 1000) > 2000u || (unsigned int)(py[i] + 1000) > 2000u)
                big = 1;
        if (big)
        {
            /* Still beyond VDP1's coordinate range: old clipper (rare). */
            fctx->clip_xy[0] = px[0]; fctx->clip_xy[1] = py[0];
            fctx->clip_xy[2] = px[1]; fctx->clip_xy[3] = py[1];
            fctx->clip_xy[4] = px[2]; fctx->clip_xy[5] = py[2];
            fctx->clip_xy[6] = px[3]; fctx->clip_xy[7] = py[3];
            uint16_t saved = is_ceil ? fctx->ceil_srca : fctx->floor_srca;
            if (is_ceil) fctx->ceil_srca = srca; else fctx->floor_srca = srca;
            local_q = HW_EmitFlatQuad_Clipped(fctx, local_q, w1,
                                              quad_size | (is_ceil ? 0x80000000u : 0u));
            if (is_ceil) fctx->ceil_srca = saved; else fctx->floor_srca = saved;
            continue;
        }
        if (local_q >= qcap)
            break;

        int dy = HW_FlatQuadDy(px[0], py[0], px[1], py[1], px[2], py[2], px[3], py[3]);
        uint32_t w2 = HW_FlatSizeLOD(srca, quad_size, dy);
        uint32_t p0 = ((uint32_t)px[0] << 16) | (uint16_t)py[0];
        uint32_t p1 = ((uint32_t)px[1] << 16) | (uint16_t)py[1];
        uint32_t p2 = ((uint32_t)px[2] << 16) | (uint16_t)py[2];
        uint32_t p3 = ((uint32_t)px[3] << 16) | (uint16_t)py[3];
        aliased_uint32_t *c32 = (aliased_uint32_t *)&fctx->cmd_s_out[local_q++];
        c32[0] = (cw < 0) ? 0x00320000u : 0x00220000u;
        c32[1] = w1;
        c32[2] = w2;
        if (cw < 0) { c32[3] = p1; c32[4] = p0; c32[5] = p3; c32[6] = p2; }
        else        { c32[3] = p0; c32[4] = p1; c32[5] = p2; c32[6] = p3; }
        c32[7] = 0;
        HW_FLAT_HOLE_BACKING_GATE(fctx, local_q);
    }
    return local_q;
}

/* A warped per-piece texture (Saturn_Vdp1_GetWarpSrca) is stored as
 * column strips (saturn_warp_strip_w: 32, 16 or 8 texels wide), each a
 * texture of its own, so a piece can be cut along its columns as well as its
 * rows: one sub-quad per strip, its corners interpolated in camera space
 * along p0-p1 / p3-p2, each drawn by the banded emitter (which slices rows
 * for perspective and clips the near plane). With rows only, a piece whose
 * depth changes across its columns skewed as the player turned (hardware
 * 2026-11-16: "ceiling textures distort as the player rotates"). */
static HW_NOINLINE HW_HOT_O2 int HW_EmitWarpStrips(hw_flat_emit_ctx_t *fctx,
                                                   const saturn_flat_quad_idx_t *qp,
                                                   uint32_t wh, int is_ceil, uint16_t srca,
                                                   int local_q)
{
    saturn_proj_v_t sub[4];
    static const saturn_flat_quad_idx_t sub_q = { { 0, 1, 2, 3 } };
    saturn_proj_v_t *const saved_pv = fctx->proj_v;
    const saturn_proj_v_t *p0 = &saved_pv[qp->v[0]], *p1 = &saved_pv[qp->v[1]];
    const saturn_proj_v_t *p2 = &saved_pv[qp->v[2]], *p3 = &saved_pv[qp->v[3]];
    const int w = (int)(wh >> 8), h = (int)(wh & 0xFFu);
    const int sw = saturn_warp_strip_w(w);      /* strip width */
    const int ns = w / sw;
    const uint32_t saved_wbits = fctx->size_wbits;
    int s;

    const fixed_t z_eff = is_ceil ? fctx->z_eff_ceil : fctx->z_eff_floor;
    const fixed_t y_w   = is_ceil ? fctx->y_ceil_w : fctx->y_floor_w;
    const uint32_t pmod = (PMOD_WALL | PMOD_CLIP_IN) & 0xFFFFu;
    const fixed_t du = (fixed_t)(FRACUNIT / ns);

    if (ns <= 0 || h <= 0 || !srca)
        return local_q;
    fctx->size_wbits = HW_WARP_SIZE_FLAG | ((uint32_t)(sw >> 3) << 8);
    fctx->proj_v = sub;
    for (s = 0; s < ns; s++)
    {
        /* strip s covers columns [s*sw, (s+1)*sw): u from s/ns to (s+1)/ns */
        fixed_t u0 = du * s, u1 = (s + 1 == ns) ? FRACUNIT : du * (s + 1);
        const uint16_t ssrca = (uint16_t)(srca + (uint32_t)((s * sw * h) >> 3));
        sub[0].cx = p0->cx + FixedMul(p1->cx - p0->cx, u0); sub[0].cz = p0->cz + FixedMul(p1->cz - p0->cz, u0);
        sub[1].cx = p0->cx + FixedMul(p1->cx - p0->cx, u1); sub[1].cz = p0->cz + FixedMul(p1->cz - p0->cz, u1);
        sub[2].cx = p3->cx + FixedMul(p2->cx - p3->cx, u1); sub[2].cz = p3->cz + FixedMul(p2->cz - p3->cz, u1);
        sub[3].cx = p3->cx + FixedMul(p2->cx - p3->cx, u0); sub[3].cz = p3->cz + FixedMul(p2->cz - p3->cz, u0);
        {
            /* Fast path: in front of the clip depth and shallow along the rows
             * (the banded emitter would draw one band): project and write one
             * command. Anything else goes through the banded emitter. */
            fixed_t zmin = sub[0].cz, zmax = sub[0].cz;
            int i, px[4], py[4], fits = 1;
            for (i = 1; i < 4; i++)
            {
                if (sub[i].cz < zmin) zmin = sub[i].cz;
                if (sub[i].cz > zmax) zmax = sub[i].cz;
            }
            if (zmin >= z_eff && zmax - zmin < (zmin >> 1))
            {
                for (i = 0; i < 4; i++)
                {
                    int sd = HW_SlaveFastDiv(sub[i].cz);
                    px[i] = HW_ProjX(sub[i].cx, sd, fctx->vcx);
                    py[i] = HW_ProjY(y_w, sd, fctx->vcy);
                    if ((unsigned int)(px[i] + 1000) > 2000u || (unsigned int)(py[i] + 1000) > 2000u)
                        fits = 0;
                }
                if (fits)
                {
                    int cw;
                    if ((px[0] < 0 && px[1] < 0 && px[2] < 0 && px[3] < 0) ||
                        (px[0] > fctx->vw && px[1] > fctx->vw && px[2] > fctx->vw && px[3] > fctx->vw) ||
                        (py[0] < 0 && py[1] < 0 && py[2] < 0 && py[3] < 0) ||
                        (py[0] > fctx->vh && py[1] > fctx->vh && py[2] > fctx->vh && py[3] > fctx->vh))
                        continue;
                    cw = HW_MulsW_PairAdd(px[2] - px[0], py[3] - py[1], px[1] - px[3], py[2] - py[0], 0);
                    if (cw == 0)
                        continue;
                    if (local_q >= fctx->qcap)
                        break;
                    {
                        unsigned int zb = (((unsigned int)zmin >> 1) + ((unsigned int)zmax >> 1)) >> 20;
                        uint32_t p0w = ((uint32_t)px[0] << 16) | (uint16_t)py[0];
                        uint32_t p1w = ((uint32_t)px[1] << 16) | (uint16_t)py[1];
                        uint32_t p2w = ((uint32_t)px[2] << 16) | (uint16_t)py[2];
                        uint32_t p3w = ((uint32_t)px[3] << 16) | (uint16_t)py[3];
                        aliased_uint32_t *c32 = (aliased_uint32_t *)&fctx->cmd_s_out[local_q++];
                        if (zb > 127u) zb = 127u;
                        c32[0] = (cw < 0) ? 0x00320000u : 0x00220000u;
                        c32[1] = (pmod << 16) | ((uint32_t)fctx->flat_cmdcolr_lut[zb] & 0xFF00u);
                        c32[2] = ((uint32_t)ssrca << 16) | ((uint32_t)(sw >> 3) << 8) | (uint32_t)h;
                        if (cw < 0) { c32[3] = p1w; c32[4] = p0w; c32[5] = p3w; c32[6] = p2w; }
                        else        { c32[3] = p0w; c32[4] = p1w; c32[5] = p2w; c32[6] = p3w; }
                        c32[7] = 0;
                        HW_FLAT_HOLE_BACKING_GATE(fctx, local_q);
                    }
                    continue;
                }
            }
        }
        local_q = HW_EmitFlatQuadBanded(fctx, &sub_q, 0, h, is_ceil, ssrca, 0, local_q);
        if (local_q >= fctx->qcap)
            break;
    }
    fctx->proj_v = saved_pv;
    fctx->size_wbits = saved_wbits;
    return local_q;
}

/* A warp piece seen for the first time has no texture until the next frame
 * (HW_WarpService). The row mapping shows a squashed, high-contrast wrong
 * pattern for that frame (flicker while turning); draw an untextured
 * polygon in the flat's most common colour and the sector's light instead.
 * Returns -1 if the quad is outside VDP1's coordinate range (caller keeps
 * the row mapping). */
static HW_NOINLINE HW_COLD_OS int HW_EmitWarpPlaceholder(hw_flat_emit_ctx_t *fctx,
                                                        const saturn_proj_v_t *pv0, const saturn_proj_v_t *pv1,
                                                        const saturn_proj_v_t *pv2, const saturn_proj_v_t *pv3,
                                                        int is_ceil, int local_q)
{
    const saturn_proj_v_t *pv[4] = { pv0, pv1, pv2, pv3 };
    const uint32_t pmod = (PMOD_WALL | PMOD_CLIP_IN) & 0xFFFFu;
    int x[4], y[4], i;
    unsigned int cz = 0, zb;
    aliased_uint32_t *t32;
    for (i = 0; i < 4; i++)
    {
        x[i] = pv[i]->px;
        y[i] = is_ceil ? pv[i]->py_c : pv[i]->py_f;
        if ((unsigned int)(x[i] + 1000) > 2000u || (unsigned int)(y[i] + 1000) > 2000u)
            return -1;
        cz += (unsigned int)pv[i]->cz >> 2;
    }
    if (local_q >= fctx->qcap)
        return local_q;
    zb = cz >> 20;
    if (zb > 127u) zb = 127u;
    t32 = (aliased_uint32_t *)&fctx->cmd_s_out[local_q++];
    t32[0] = 0x00040000u;                                   /* polygon */
    t32[1] = ((0x00C0u | (pmod & 0x0600u)) << 16) | ((uint32_t)fctx->flat_cmdcolr_lut[zb] & 0xFF00u)
           | (uint32_t)(is_ceil ? fctx->avg_ceil : fctx->avg_floor);
    t32[2] = 0;
    t32[3] = ((uint32_t)x[0] << 16) | (uint16_t)y[0];
    t32[4] = ((uint32_t)x[1] << 16) | (uint16_t)y[1];
    t32[5] = ((uint32_t)x[2] << 16) | (uint16_t)y[2];
    t32[6] = ((uint32_t)x[3] << 16) | (uint16_t)y[3];
    t32[7] = 0;
    return local_q;
}

/* Cold helper for extreme-distance (>16384 map units) flat vertex transform.
 * Takes 4 register arguments (r4=dx, r5=dy, r6=fctx, r7=p_ptr), 0 stack arguments! */
static HW_NOINLINE HW_COLD_OS void HW_TransformFlatVert_Shifted(
    int dx, int dy, const hw_flat_emit_ctx_t *fctx, saturn_proj_v_t *p_ptr)
{
    fixed_t cz, cx;
    ProjectPillar_2D_Shifted(dx, dy, fctx->vcos, fctx->vsin, fctx->cz_origin, fctx->cx_origin, &cz, &cx);
    p_ptr->cx = cx;
    p_ptr->cz = cz;
}

/* HW_FQ_STATS (measurement only): flat-quad fate counters, read with sdbg `m`.
 * [0] frames [1] jobs [2] verts [3] quads [4] near-clip [5] off-screen x
 * [6] span occluded [7] aperture/backface [8] reached emit
 * [9] verts in jobs where no quad reached emit */
#ifndef HW_FQ_STATS
#define HW_FQ_STATS 0
#endif
#if HW_FQ_STATS && !defined(HW_SLAVE_TU)
volatile uint32_t hw_fq_stats[12];
#define HW_FQ(i) (hw_fq_stats[i]++)
#elif HW_FQ_STATS
extern volatile uint32_t hw_fq_stats[12];
#define HW_FQ(i) (hw_fq_stats[i]++)
#else
#define HW_FQ(i) ((void)0)
#endif

#if HW_FLAT_CHUNKS && !defined(SATURN_WIN32)
#ifndef HW_CHUNK_MARGIN_PX
#define HW_CHUNK_MARGIN_PX 8
#endif
/* Chunk bbox vs the view frustum (2D: near plane, left / right edge planes
 * through the eye). Screen x = vcx + f * cx / cz (f = ch_f per 256 units), so
 * a point is inside the left plane iff cx * f + (vcx + margin) * cz >= 0.
 * Culled only when all four corners are outside the same plane. Coordinates
 * are taken in 1/256 units so the products stay in 32 bits. */
static HW_NOINLINE HW_HOT_O2 int HW_ChunkVisible(const saturn_flat_chunk_t *c,
    int cam_x16, int cam_y16, fixed_t vcos, fixed_t vsin, fixed_t cz_origin, fixed_t cx_origin,
    int ch_f, int ch_ml, int ch_mr)
{
    int x0 = ((int)c->min_x << 4) - cam_x16, x1 = ((int)c->max_x << 4) - cam_x16;
    int y0 = ((int)c->min_y << 4) - cam_y16, y1 = ((int)c->max_y << 4) - cam_y16;
    if ((unsigned)(x0 + 131072) > 262144u || (unsigned)(x1 + 131072) > 262144u ||
        (unsigned)(y0 + 131072) > 262144u || (unsigned)(y1 + 131072) > 262144u)
        return 1;   /* > 8192 units away on an axis: don't bother */
    int out_near = 0, out_l = 0, out_r = 0;
    for (int k = 0; k < 4; k++)
    {
        fixed_t cz, cx;
        ProjectPillar_2D((k & 1) ? x1 : x0, (k & 2) ? y1 : y0, vcos, vsin, cz_origin, cx_origin, &cz, &cx);
        int a = (cx >> 8) * ch_f;
        int z = cz >> 8;
        out_near += (cz < HW_NEAR_Z);
        out_l += (a + ch_ml * z < 0);
        out_r += (ch_mr * z - a < 0);
    }
    return out_near < 4 && out_l < 4 && out_r < 4;
}
#endif

/* Takes 4 register arguments (r4=is_master, r5=ipc, r6=job, r7=fctx), 0 stack arguments! */
/* Asm stage S1 (saturn_hw_asm.s hw_asm_flatproj): ProcessJob's phase 1,
 * transform + project every vertex of the pass once. Both CPUs run it (the
 * master steals jobs), so all inputs travel in this per-call block. */
/* Measured 2026-11-21 (5thPlanet, slave ms/frame, C -> asm incl. the
 * kernel): m8 8.21 -> 8.37, p2 11.62 -> 11.78, m1a 12.51 -> 12.79,
 * w 5.90 -> 6.02. Identical output, slightly slower: GCC keeps the per-job
 * constants in registers, the asm reloads them per vertex. Default OFF. */
#ifndef HW_ASM_FLATPROJ
#define HW_ASM_FLATPROJ 0
#endif
typedef struct {
    const saturn_flat_vert_t *v_ptr;    /*  0 */
    const uint8_t *fr_ptr;              /*  4 */
    int fr_step;                        /*  8 */
    saturn_proj_v_t *p_ptr;             /* 12 */
    int v_n;                            /* 16 */
    int cam_x16, cam_y16;               /* 20 24 */
    fixed_t vcos, vsin;                 /* 28 32 */
    fixed_t cz_origin, cx_origin;       /* 36 40 */
    int vcx, vcy;                       /* 44 48 */
    fixed_t y_ceil_w, y_floor_w;        /* 52 56 */
    const unsigned int *oclut;          /* 60 */
    int mode;                           /* 64: 0 floor+ceiling, 1 ceiling, 2 floor */
    hw_flat_emit_ctx_t *fctx;           /* 68 */
    int (*slow)(int, int, hw_flat_emit_ctx_t *, saturn_proj_v_t *);   /* 72 */
} hw_flatproj_args_t;
/* the out-of-range vertex (C phase 1's else branch): writes cx/cz, returns
 * the scale, or 0 when the vertex is behind the near plane */
static HW_NOINLINE HW_COLD_OS int HW_FlatVertSlow(int dx, int dy, hw_flat_emit_ctx_t *fctx, saturn_proj_v_t *p_ptr)
{
    fixed_t cz, cx;
    if (__builtin_expect((((unsigned int)dx + 262144u) | ((unsigned int)dy + 262144u)) > 524287u, 0))
    {
        HW_TransformFlatVert_Shifted(dx, dy, fctx, p_ptr);
        cx = p_ptr->cx;
        cz = p_ptr->cz;
    }
    else
    {
        ProjectPillar_2D(dx, dy, fctx->vcos, fctx->vsin, fctx->cz_origin, fctx->cx_origin, &cz, &cx);
        p_ptr->cx = cx;
        p_ptr->cz = cz;
    }
    if (cz < HW_NEAR_Z)
        return 0;
    return HW_SlaveFastDiv(cz);
}
#if HW_ASM_FLATPROJ && !defined(SATURN_WIN32)
extern void hw_asm_flatproj(const hw_flatproj_args_t *a);
_Static_assert(offsetof(hw_flatproj_args_t, oclut) == 60 && offsetof(hw_flatproj_args_t, mode) == 64 &&
               offsetof(hw_flatproj_args_t, fctx) == 68 && offsetof(hw_flatproj_args_t, slow) == 72 &&
               sizeof(saturn_flat_vert_t) == 4 && sizeof(saturn_proj_v_t) == 16 &&
               offsetof(saturn_proj_v_t, cz) == 4 && offsetof(saturn_proj_v_t, px) == 8 &&
               HW_NEAR_Z == 0x40000, "hw_asm_flatproj: layout");
#endif

static HW_NOINLINE HW_HOT_O2 void HW_Worker_ProcessJob(
    int is_master, volatile hw_slave_ipc_t *ipc,
    const volatile hw_flat_job_t *job, hw_flat_emit_ctx_t *fctx)
{
#ifndef SATURN_WIN32
    const volatile aliased_uint32_t *jw = (const volatile aliased_uint32_t *)job;
    const saturn_flat_vert_t * __restrict verts = (const saturn_flat_vert_t *)jw[0];
    const saturn_flat_quad_idx_t * __restrict quads = (const saturn_flat_quad_idx_t *)jw[1];
    uint32_t w2 = jw[2];
    int v_count = (int)(w2 >> 16);
    int q_count = (int)(w2 & 0xFFFFu);
    uint32_t w3 = jw[3];
    int emit_floor   = (int)((w3 >> 24) & 1u);
    int emit_ceil    = (int)((w3 >> 16) & 1u);
    int fully_inside = (int)((w3 >> 8) & 0xFFu);
    uint32_t sky_flags = w3 & 0xFFu;
    uint32_t w4 = jw[4];
    uint16_t floor_srca = (uint16_t)(w4 >> 16);
    uint16_t ceil_srca  = (uint16_t)(w4 & 0xFFFFu);
    uint32_t w8 = jw[8];
    int ap_ytop   = (int)(w8 >> 24);
    int ap_ybot   = (int)((w8 >> 16) & 0xFFu);
    int sec_light = (int)((w8 >> 12) & 0x0Fu);
    int sub_idx   = (int)(w8 & 0x0FFFu);
#else
    const saturn_flat_vert_t * __restrict verts = job->verts;
    const saturn_flat_quad_idx_t * __restrict quads = job->quads;
    int v_count = (int)job->v_count;
    int q_count = (int)job->q_count;
    int emit_floor   = job->emit_floor;
    int emit_ceil    = job->emit_ceil;
    int fully_inside = job->fully_inside;
    uint32_t sky_flags = job->has_sky;
    uint16_t floor_srca = job->floor_srca;
    uint16_t ceil_srca  = job->ceil_srca;
    int ap_ytop   = (int)job->ap_ytop;
    int ap_ybot   = (int)job->ap_ybot;
    int sec_light = (int)((job->light_and_sub >> 12) & 0x0Fu);
    int sub_idx   = (int)(job->light_and_sub & 0x0FFFu);
#endif

#ifndef SATURN_WIN32
    if (!is_master)
    {
        /* Latch frame-constant camera & viewport state ONCE per frame on the first job (bit 1 of sky_flags) */
        if (__builtin_expect((sky_flags & 2u) != 0, 0))
        {
            HW_FQ(0);
            int gen = ipc->job_done;
            if (__builtin_expect(gen != fctx->cache_gen, 0))
            {
                fctx->cache_gen = gen;
                HW_PURGE_L1_CACHE();
            }
            const fixed_t vx = ipc->viewx;
            const fixed_t vy = ipc->viewy;
            fctx->cam_x16   = (vx >> FRACBITS) * 16;
            fctx->cam_y16   = (vy >> FRACBITS) * 16;
            fctx->vcos      = ipc->viewcos >> 4;
            fctx->vsin      = ipc->viewsin >> 4;
            fctx->cz_origin = ipc->cam_cz_origin;
            fctx->cx_origin = ipc->cam_cx_origin;
            fctx->vw        = (int)ipc->view_w;
            fctx->vh        = (int)ipc->view_h;
            fctx->vcx       = (int)ipc->view_cx;
            fctx->vcy       = (int)ipc->view_cy;
            fctx->cmd_s_out = saturn_cmd_s;
            fctx->qcap      = HW_SLAVE_FLAT_Q_CAP;
            fctx->local_q   = hw_w2_s_base;     /* 0, or after a split walk's floors */
            hw_w2_s_base    = 0;
            fctx->solid_any     = 0;
            fctx->solid_summary = 0;
            fctx->proj_v        = hw_proj_verts_slave;
        }
    }
    else
#endif
    {
        fctx->cam_x16   = hw_cam_x * 16;
        fctx->cam_y16   = hw_cam_y * 16;
        fctx->vcos      = hw_viewcos >> 4;
        fctx->vsin      = hw_viewsin >> 4;
        fctx->cz_origin = hw_frust.cz_origin;
        fctx->cx_origin = hw_frust.cx_origin;
        fctx->vw        = saturn_view_w;
        fctx->vh        = HW_VIEW_H;
        fctx->vcx       = HW_VIEW_CX;
        fctx->vcy       = HW_VIEW_CY;
        fctx->cmd_s_out = saturn_cmd_s;
        fctx->proj_v    = hw_proj_verts_master;
        fctx->qcap      = CMDBUF_S_CAP;
        fctx->local_q   = hw_frame_slave_enabled ? saturn_master_flat_q : saturn_cmd_s_count;
#if HW_FLAT_STEAL
        if (hw_steal_to_m)
        {
            /* A stolen job whose visit has no walls/sprites: after the walk
             * the wall buffer is free past saturn_cmd_m_count, so the job's
             * quads become that visit's m range (see HW_StealFlatJobs). */
            fctx->cmd_s_out = saturn_cmd_m;
            fctx->qcap      = CMDBUF_M_CAP;
            fctx->local_q   = saturn_cmd_m_count;
        }
#endif
    }

    int start_q = fctx->local_q;
    int local_q = start_q;

    if (sky_flags & 1u)
    {
        if (is_master)
            saturn_hw_sky_visible = 1;
        else
            ipc->sky_visible = 1;
    }

    if (floor_srca == 0 || floor_srca == 0xFFFFu) emit_floor = 0;
    if (ceil_srca == 0 || ceil_srca == 0xFFFFu)   emit_ceil = 0;

    if (!emit_floor && !emit_ceil)
    {
        if ((unsigned)sub_idx < CMDBUF_MAX_VISIT)
        {
            sub_range_t *actual_ranges = saturn_sub_ranges;
            sub_range_t *ranges = (is_master && !hw_frame_slave_enabled)
                ? actual_ranges
                : (sub_range_t *)((uint32_t)actual_ranges | SATURN_WRAM_H_UNCACHED);
#if HW_FLAT_STEAL
            if (is_master && hw_steal_to_m)
            {
                ranges[sub_idx].m_start = (uint16_t)start_q;
                ranges[sub_idx].m_count = 0;
                ranges[sub_idx].s_count = 0;
                return;
            }
#endif
            ranges[sub_idx].s_start = (uint16_t)start_q;
            ranges[sub_idx].s_count = 0;
        }
        return;
    }

#ifndef SATURN_WIN32
    fixed_t y_floor_w      = (fixed_t)jw[5];
    const uint8_t *raw_vf  = (const uint8_t *)jw[6];
    fixed_t y_ceil_w       = (fixed_t)jw[7];
    uint32_t w10           = jw[10];
    int solid_count        = (int)(int16_t)(w10 >> 16);
    uint16_t solid_dirty   = (uint16_t)(w10 & 0xFFFFu);
    uint32_t alt_pack      = jw[HW_JOB_ALT_SRCA_WORD];
    uint32_t avg_pack      = jw[HW_JOB_AVG_WORD];
#else
    fixed_t y_floor_w      = job->y_floor_w;
    const uint8_t *raw_vf  = job->vfrac;
    fixed_t y_ceil_w       = job->y_ceil_w;
    int solid_count        = (int)job->solid_count;
    uint16_t solid_dirty   = (uint16_t)job->pad;
    uint32_t alt_pack      = job->align_pad[0];
    uint32_t avg_pack      = job->align_pad[1];
#endif
    fctx->avg_floor = (uint8_t)(avg_pack >> 8);
    fctx->avg_ceil  = (uint8_t)avg_pack;
    fctx->size_wbits = HW_FLAT_SIZE_W64;
    fctx->warp_ff = (uint8_t)(avg_pack >> 24);
    fctx->warp_cf = (uint8_t)(avg_pack >> 16);
    if ((avg_pack >> 16) != 0xFFFFu && quads && verts)
    {
        fctx->warp_gq0 = (uint32_t)(quads - saturn_baked_flat_quads);
        fctx->warp_v0  = (uint32_t)(verts - saturn_baked_flat_verts);
#ifndef SATURN_WIN32
        fctx->warp_frame = *(volatile uint16_t *)((uintptr_t)&saturn_warp_frame | SATURN_WRAM_H_UNCACHED);
        fctx->warp_room  = *(volatile uint8_t *)((uintptr_t)&saturn_warp_room | SATURN_WRAM_H_UNCACHED);
#else
        fctx->warp_frame = saturn_warp_frame;
        fctx->warp_room  = saturn_warp_room;
#endif
    }
    else
        fctx->warp_ff = fctx->warp_cf = 0xFF;
#if HW_FLAT_HOLE_BACKING
#ifndef SATURN_WIN32
    fctx->hole_on = (uint8_t)(emit_ceil &&
        *(volatile int *)((uintptr_t)&hw_hole_backing_on | SATURN_WRAM_H_UNCACHED));
#else
    fctx->hole_on = (uint8_t)(emit_ceil && hw_hole_backing_on);
#endif
#else
    fctx->hole_on = 0;
#endif
    /* Per-quad QUV words parallel to the quad array (same index). */
    fctx->quv = (saturn_baked_flat_quv && saturn_baked_flat_quads)
        ? saturn_baked_flat_quv + (quads - saturn_baked_flat_quads)
        : NULL;
    fctx->base_floor_srca = floor_srca;
    fctx->base_ceil_srca  = ceil_srca;
    fctx->alt_floor_srca  = (uint16_t)(alt_pack >> 16);
    fctx->alt_ceil_srca   = (uint16_t)alt_pack;
    fctx->near_size       = -1;

    static const uint8_t hw_zero_vfrac_byte = 0;
    const uint8_t * __restrict vfrac = raw_vf ? raw_vf : &hw_zero_vfrac_byte;
    const int fr_step = raw_vf ? 1 : 0;
    if (sec_light < 0) sec_light = 0; else if (sec_light > 15) sec_light = 15;
    const uint16_t *flat_cmdcolr_lut = flat_zlight_cmdcolr_LUT[sec_light];

    if (v_count > HW_MAX_FLAT_VERTS) v_count = HW_MAX_FLAT_VERTS;

    fctx->flat_cmdcolr_lut = flat_cmdcolr_lut;
    fctx->y_floor_w        = y_floor_w;
    fctx->y_ceil_w         = y_ceil_w;
    fctx->floor_srca       = floor_srca;
    fctx->ceil_srca        = ceil_srca;
    fctx->emit_floor       = (uint8_t)emit_floor;
    fctx->emit_ceil        = (uint8_t)emit_ceil;
    fctx->fully_inside     = (uint8_t)fully_inside;
    fctx->solid_count      = (uint8_t)(solid_count > 255 ? 255 : (solid_count < 0 ? 0 : solid_count));
    fctx->ap_ytop          = (uint8_t)ap_ytop;
    fctx->ap_ybot          = (uint8_t)ap_ybot;
    /* Screen guard band of 16 px below / above the view for the banded emitter. */
    fctx->z_eff_floor = (emit_floor && quads && fctx->quv)
        ? HW_ScreenClipDepthMemo(fctx, y_floor_w, fctx->vh + 16 - fctx->vcy) : HW_NEAR_Z;
    fctx->z_eff_ceil  = (emit_ceil && quads && fctx->quv)
        ? HW_ScreenClipDepthMemo(fctx, y_ceil_w, fctx->vcy + 16) : HW_NEAR_Z;

#ifndef SATURN_WIN32
    if (solid_count <= 0)
    {
        fctx->solid_any     = 0;
        fctx->solid_summary = 0;
    }
    else
    {
        if (is_master)
        {
            fctx->solid_any     = solid_dirty;
            fctx->solid_summary = jw[9];
        }
        else if (__builtin_expect(solid_dirty != 0, 0))
        {
            fctx->solid_summary = jw[9];
            fctx->solid_any |= solid_dirty;
        }
        if (solid_dirty != 0)
        {
            const volatile aliased_uint32_t *js = &jw[11];
            for (int w = 0; w < HW_SOLID_WORDS; w++)
            {
                if (solid_dirty & hw_bit_lut[w])
                    fctx->solid[w] = js[w];
            }
        }
    }
#else
    fctx->solid_any     = (solid_count <= 0) ? 0 : solid_dirty;
    fctx->solid_summary = (solid_count <= 0) ? 0 : job->solid_summary;
    if (solid_count > 0 && solid_dirty != 0)
    {
        const uint32_t *js = (const uint32_t *)job->solid;
        for (int w = 0; w < HW_SOLID_WORDS; w++)
        {
            if (solid_dirty & hw_bit_lut[w])
                fctx->solid[w] = js[w];
        }
    }
#endif

#if HW_WALK2 && !defined(SATURN_WIN32) && !defined(HW_WALK2_TU) && !defined(HW_SLAVE_TU)
    if (solid_count > 0 && sub_idx >= HW_W2_VISIT_CAP)
    {
        const int xw = HW_W2_SHARE[1];
        if (xw < (320 >> 5) && HW_W2_SHARE[0] != 0)
        {
            unsigned sn = ((volatile sub_range_t *)((uint32_t)saturn_sub_ranges | SATURN_WRAM_H_UNCACHED))[sub_idx].subnum;
            int shared = q_count < HW_SPLIT_MIN_Q && sn < 2048u && (HW_W2_U8(hw_w2_pred)[sn >> 3] & (1u << (sn & 7)));
            for (int w = xw; w < (320 >> 5); w++)
            {
                fctx->solid[w] = shared ? 0u : 0xFFFFFFFFu;
                if (shared) { fctx->solid_any &= ~hw_bit_lut[w]; fctx->solid_summary &= ~hw_bit_lut[w]; }
                else        { fctx->solid_any |=  hw_bit_lut[w]; fctx->solid_summary |=  hw_bit_lut[w]; }
            }
            if (shared)
            {
                fctx->ap_ytop = 0;
                fctx->ap_ybot = (uint8_t)fctx->vh;
                ap_ytop = 0;
                ap_ybot = fctx->vh;
            }
            /* 0x80 a floor job ran, 4 it covers the slave's columns, 1 floor, 2 ceiling */
            HW_W2_U8(hw_w2_mflag)[sub_idx] = (uint8_t)(0x80 | (shared ? 4 : 0) | (emit_floor ? 1 : 0) | (emit_ceil ? 2 : 0));
        }
    }
#endif
    const int cam_x16      = fctx->cam_x16;
    const int cam_y16      = fctx->cam_y16;
    const fixed_t vcos     = fctx->vcos;
    const fixed_t vsin     = fctx->vsin;
    const fixed_t cz_origin = fctx->cz_origin;
    const fixed_t cx_origin = fctx->cx_origin;
    const int vw           = fctx->vw;
    const int vh           = fctx->vh;
    const int vcx          = fctx->vcx;
    const int vcy          = fctx->vcy;
#ifndef SATURN_WIN32
    extern uint32_t hw_wram_h_proj_verts_slave[960 * 4];
#if HW_FLAT_CHUNKS
    /* a chunked job projects one chunk (<= 960 verts, chunk-local) at a time */
    const uint32_t job_chunk = saturn_baked_flat_chunks ? HW_JOB_CHUNK_OF(w3) : 0u;
#else
    const uint32_t job_chunk = 0u;
#endif
    saturn_proj_v_t * __restrict proj_v = is_master
        ? hw_proj_verts_master
        : (__builtin_expect(v_count <= 960 || job_chunk != 0, 1) ? (saturn_proj_v_t *)hw_wram_h_proj_verts_slave : hw_proj_verts_slave);
    fctx->proj_v = proj_v;
#else
    saturn_proj_v_t * __restrict proj_v = fctx->proj_v;
#endif

#if HW_FQ_STATS
    HW_FQ(1);
    int fq_any = 0;
    if (HW_JOB_CHUNK_OF(w3) == 0)
        hw_fq_stats[(fully_inside & HW_FLAT_USE_LOD1) ? 10 : 11] += (uint32_t)q_count;
#endif

    /* CHK1 chunks: project + loop only the chunks whose bbox meets the view
     * frustum (near plane, left / right screen edges with a margin). Without
     * chunks the single pass covers the whole subsector. */
    int v_lo = 0, v_hi = v_count, q_lo = 0, q_hi = q_count;
    int v_n = v_count;          /* vertices addressable by this pass's quad indices */
#if HW_FLAT_CHUNKS && !defined(SATURN_WIN32)
    const saturn_flat_chunk_t *chk = NULL;
    const uint32_t warp_v0_sub = fctx->warp_v0;
    int ch_f = 0, ch_ml = 0, ch_mr = 0;
    {
        if (job_chunk != 0)
        {
            chk = &saturn_baked_flat_chunks[job_chunk];
            /* focal scale: screen offset of cx = cz = 256 units */
            ch_f  = HW_MulHigh(256 << FRACBITS, HW_SlaveFastDiv(256 << FRACBITS));
            ch_ml = vcx + HW_CHUNK_MARGIN_PX;
            ch_mr = vw - vcx + HW_CHUNK_MARGIN_PX;
        }
    }
chunk_next:
    if (chk)
    {
        if (!HW_ChunkVisible(chk, cam_x16, cam_y16, vcos, vsin, cz_origin, cx_origin, ch_f, ch_ml, ch_mr))
            goto chunk_done;
        v_lo = chk->v_off;
        v_hi = v_lo + (chk->v_cnt & 0x7FFFu);
        q_lo = chk->q_off;
        q_hi = q_lo + chk->q_cnt;
        if (v_hi > v_count) v_hi = v_count;
        if (q_hi > q_count) q_hi = q_count;
        v_n = v_hi - v_lo;      /* chunk-local indices: proj_v[0 .. v_n) */
        fctx->warp_v0 = warp_v0_sub + (uint32_t)v_lo;
    }
#endif
#if HW_FQ_STATS
    hw_fq_stats[2] += (uint32_t)(v_hi - v_lo);
#endif

#if HW_ASM_FLATPROJ && !defined(SATURN_WIN32)
    {
        hw_flatproj_args_t fa;
        fa.v_ptr = verts + v_lo;
        fa.fr_ptr = vfrac + v_lo * fr_step;
        fa.fr_step = fr_step;
        fa.p_ptr = proj_v;
        fa.v_n = v_n;
        fa.cam_x16 = cam_x16; fa.cam_y16 = cam_y16;
        fa.vcos = vcos; fa.vsin = vsin;
        fa.cz_origin = cz_origin; fa.cx_origin = cx_origin;
        fa.vcx = vcx; fa.vcy = vcy;
        fa.y_ceil_w = y_ceil_w; fa.y_floor_w = y_floor_w;
        fa.oclut = SATURN_OCLUT;
        fa.mode = (emit_ceil && emit_floor) ? 0 : (emit_ceil ? 1 : 2);
        fa.fctx = fctx;
        fa.slow = HW_FlatVertSlow;
        hw_asm_flatproj(&fa);
    }
#else
    const saturn_flat_vert_t * __restrict v_ptr = verts + v_lo;
    const uint8_t * __restrict fr_ptr = vfrac + v_lo * fr_step;
    saturn_proj_v_t * __restrict p_ptr = proj_v;

    /* Phase 1: Transform & perspective project unique subsector vertices ONCE */
    for (int i = 0; i < v_n; i++, v_ptr++, fr_ptr += fr_step, p_ptr++)
    {
        int qx = (int)v_ptr->x;
        int qy = (int)v_ptr->y;
        int fr = *fr_ptr;
        int dx = (qx * 16) - cam_x16 + ((unsigned)fr >> 4);
        int dy = (qy * 16) - cam_y16 + (fr & 15);

        fixed_t cz, cx;
        int s;
        if (__builtin_expect((((unsigned int)dx + 22400u) | ((unsigned int)dy + 22400u)) <= 44800u, 1))
        {
            ProjectPillar_2D_16(dx, dy, vcos, vsin, cz_origin, cx_origin, &cz, &cx);
            p_ptr->cx = cx;
            p_ptr->cz = cz;
            if (cz < HW_NEAR_Z)
                goto vert_behind;
            s = (int)SATURN_OCLUT[(unsigned int)cz >> FRACBITS];
        }
        else
        {
            if (__builtin_expect((((unsigned int)dx + 262144u) | ((unsigned int)dy + 262144u)) > 524287u, 0))
            {
                HW_TransformFlatVert_Shifted(dx, dy, fctx, p_ptr);
                cx = p_ptr->cx;
                cz = p_ptr->cz;
            }
            else
            {
                ProjectPillar_2D(dx, dy, vcos, vsin, cz_origin, cx_origin, &cz, &cx);
                p_ptr->cx = cx;
                p_ptr->cz = cz;
            }
            if (cz < HW_NEAR_Z)
                goto vert_behind;
            s = HW_SlaveFastDiv(cz);
        }

        {

            if (emit_ceil && emit_floor)
            {
                int px, pyc, pyf;
#ifndef SATURN_WIN32
                int tmp;
                __asm__ volatile(
                    "dmuls.l %4, %5 \n\t"   /* Start M1: cx * s */
                    "mov     %8, %0 \n\t"   /* HIDE STALL 1: px = vcx */
                    "mov     %9, %1 \n\t"   /* HIDE STALL 2: pyc = vcy */
                    "sts     mach, %3 \n\t" /* tmp = M1_hi (0 STALLS) */

                    "dmuls.l %6, %5 \n\t"   /* Start M2: y_ceil_w * s */
                    "add     %3, %0 \n\t"   /* HIDE STALL 1: px = vcx + tmp */
                    "mov     %9, %2 \n\t"   /* HIDE STALL 2: pyf = vcy */
                    "sts     mach, %3 \n\t" /* tmp = M2_hi (0 STALLS) */

                    "dmuls.l %7, %5 \n\t"   /* Start M3: y_floor_w * s */
                    "sub     %3, %1 \n\t"   /* HIDE STALL 1: pyc = vcy - tmp */
                    "sts     mach, %3 \n\t" /* tmp = M3_hi */
                    "sub     %3, %2 \n\t"   /* pyf = vcy - tmp */
                    : "=&r"(px), "=&r"(pyc), "=&r"(pyf), "=&r"(tmp)
                    : "r"(cx), "r"(s), "r"(y_ceil_w), "r"(y_floor_w), "r"(vcx), "r"(vcy)
                    : "mach", "macl"
                );
                if (__builtin_expect((((unsigned int)(px + 8192) | (unsigned int)(pyc + 8192) | (unsigned int)(pyf + 8192)) > 16383u), 0))
                {
                    px  = HW_CLAMP_PROJ_WIDE(px);
                    pyc = HW_CLAMP_PROJ_WIDE(pyc);
                    pyf = HW_CLAMP_PROJ_WIDE(pyf);
                }
                aliased_uint32_t *pw = (aliased_uint32_t *)p_ptr;
                pw[2] = ((uint32_t)(uint16_t)px << 16) | (uint16_t)pyc;
                pw[3] = ((uint32_t)(uint16_t)pyf << 16) | (uint16_t)qy;
#else
                px  = vcx + HW_MulHigh(cx, s);
                pyc = vcy - HW_MulHigh(y_ceil_w, s);
                pyf = vcy - HW_MulHigh(y_floor_w, s);
                p_ptr->px   = (int16_t)HW_CLAMP_PROJ_WIDE(px);
                p_ptr->py_c = (int16_t)HW_CLAMP_PROJ_WIDE(pyc);
                p_ptr->py_f = (int16_t)HW_CLAMP_PROJ_WIDE(pyf);
                p_ptr->wy   = (int16_t)qy;
#endif
            }
            else
            {
                int y_w = emit_ceil ? y_ceil_w : y_floor_w;
                int px, py;
#ifndef SATURN_WIN32
                int tmp;
                __asm__ volatile(
                    "dmuls.l %3, %4 \n\t"   /* Start M1: cx * s */
                    "mov     %6, %0 \n\t"   /* HIDE STALL 1: px = vcx */
                    "mov     %7, %1 \n\t"   /* HIDE STALL 2: py = vcy */
                    "sts     mach, %2 \n\t" /* tmp = M1_hi (0 STALLS) */

                    "dmuls.l %5, %4 \n\t"   /* Start M2: y_w * s */
                    "add     %2, %0 \n\t"   /* HIDE STALL 1: px = vcx + tmp */
                    "sts     mach, %2 \n\t" /* tmp = M2_hi */
                    "sub     %2, %1 \n\t"   /* py = vcy - tmp */
                    : "=&r"(px), "=&r"(py), "=&r"(tmp)
                    : "r"(cx), "r"(s), "r"(y_w), "r"(vcx), "r"(vcy)
                    : "mach", "macl"
                );
                if (__builtin_expect((((unsigned int)(px + 8192) | (unsigned int)(py + 8192)) > 16383u), 0))
                {
                    px = HW_CLAMP_PROJ_WIDE(px);
                    py = HW_CLAMP_PROJ_WIDE(py);
                }
                aliased_uint32_t *pw = (aliased_uint32_t *)p_ptr;
                pw[2] = ((uint32_t)(uint16_t)px << 16) | (uint16_t)py;
                pw[3] = ((uint32_t)(uint16_t)py << 16) | (uint16_t)qy;
#else
                px = vcx + HW_MulHigh(cx, s);
                py = vcy - HW_MulHigh(y_w, s);
                p_ptr->px = (int16_t)HW_CLAMP_PROJ_WIDE(px);
                if (emit_ceil)
                    p_ptr->py_c = (int16_t)HW_CLAMP_PROJ_WIDE(py);
                if (emit_floor)
                    p_ptr->py_f = (int16_t)HW_CLAMP_PROJ_WIDE(py);
                p_ptr->wy = (int16_t)qy;
#endif
            }
            continue;
        }
vert_behind:
        {
#ifndef SATURN_WIN32
            aliased_uint32_t *pw = (aliased_uint32_t *)p_ptr;
            pw[2] = 0x80000000u;
            pw[3] = (uint16_t)qy;
#else
            p_ptr->px   = -32768;
            p_ptr->py_c = 0;
            p_ptr->py_f = 0;
            p_ptr->wy   = (int16_t)qy;
#endif
        }
    }
#endif /* HW_ASM_FLATPROJ */

    const saturn_flat_quad_idx_t * __restrict q_ptr = quads + q_lo;
    const uint16_t *quv_ptr = fctx->quv;
    const uint16_t base_floor_srca = fctx->base_floor_srca;
    const uint16_t base_ceil_srca  = fctx->base_ceil_srca;
    const uint16_t alt_floor_srca  = fctx->alt_floor_srca;
    const uint16_t alt_ceil_srca   = fctx->alt_ceil_srca;
    const int alt_ok = (!emit_floor || alt_floor_srca != 0) && (!emit_ceil || alt_ceil_srca != 0);

    /* Phase 2: Assemble & emit quads using cached projected vertices */
    const int warp_on = (fctx->warp_ff != 0xFF || fctx->warp_cf != 0xFF) && quv_ptr != NULL;
    for (int q = q_lo; q < q_hi; q++, q_ptr++)
    {
        int qv0 = q_ptr->v[0];
        int qv1 = q_ptr->v[1];
        int qv2 = q_ptr->v[2];
        int qv3 = q_ptr->v[3];
        if (__builtin_expect((unsigned)qv0 >= (unsigned)v_n ||
                             (unsigned)qv1 >= (unsigned)v_n ||
                             (unsigned)qv2 >= (unsigned)v_n ||
                             (unsigned)qv3 >= (unsigned)v_n, 0))
            continue;
        HW_FQ(3);

        /* Baked texture mapping: pick the pyramid and the texture rows. */
        const saturn_flat_quad_idx_t *qp = q_ptr;
        saturn_flat_quad_idx_t q_perm;
        uint32_t qpack_quv = 0;
        uint32_t q_mode = 0;
        if (quv_ptr)
        {
            uint32_t w    = quv_ptr[q];
            uint32_t mode = w >> 14;
            q_mode = mode;
            if (__builtin_expect(mode == SATURN_QUV_NORMAL || mode == 0, 1))
            {
                fctx->floor_srca = base_floor_srca;
                fctx->ceil_srca  = base_ceil_srca;
                if (mode)
                    qpack_quv = (((w >> 8) & 63u) << 24) | ((w & 127u) << 16);
            }
            else if (alt_ok)
            {
                fctx->floor_srca = alt_floor_srca;
                fctx->ceil_srca  = alt_ceil_srca;
                qpack_quv = (((w >> 8) & 63u) << 24) | ((w & 127u) << 16);
            }
            else
            {
                /* Variant not resident (VRAM page full): draw with the normal
                 * pyramid and the pre-QUV row derivation (qpack_quv = 0). A
                 * transposed quad's corners are re-ordered back to the normal
                 * orientation (v2, v1, v0, v3). */
                fctx->floor_srca = base_floor_srca;
                fctx->ceil_srca  = base_ceil_srca;
                if (mode == SATURN_QUV_TRANSPOSED)
                {
                    q_perm.v[0] = (uint16_t)qv2; q_perm.v[1] = (uint16_t)qv1;
                    q_perm.v[2] = (uint16_t)qv0; q_perm.v[3] = (uint16_t)qv3;
                    qp = &q_perm;
                    int t = qv0; qv0 = qv2; qv2 = t;
                }
            }
        }
        fctx->size_wbits = HW_FLAT_SIZE_W64;
        const int q_is_warp = warp_on && (quv_ptr[q] & SATURN_QUV_WARP);
        const saturn_proj_v_t *pv0 = &proj_v[qv0];
        const saturn_proj_v_t *pv1 = &proj_v[qv1];
        const saturn_proj_v_t *pv2 = &proj_v[qv2];
        const saturn_proj_v_t *pv3 = &proj_v[qv3];

        int px0 = pv0->px, px1 = pv1->px, px2 = pv2->px, px3 = pv3->px;

        int min_x = px0; if (px1 < min_x) min_x = px1; if (px2 < min_x) min_x = px2; if (px3 < min_x) min_x = px3;
        int max_x = px0; if (px1 > max_x) max_x = px1; if (px2 > max_x) max_x = px2; if (px3 > max_x) max_x = px3;

        /* Transposed pyramid a full NORMAL cell may switch to in the banded
         * emitter (LOD0 jobs carry the transposed pack as their alt SRCAs). */
        const int can_flip = (q_mode == SATURN_QUV_NORMAL) && !(fully_inside & HW_FLAT_USE_LOD1);
        uint16_t flip_c = can_flip ? alt_ceil_srca : 0;
        uint16_t flip_f = can_flip ? alt_floor_srca : 0;

        if (__builtin_expect(min_x == -32768, 0))
        {
            HW_FQ(4);
#if HW_FQ_STATS
            if (max_x > -32768) fq_any = 1;
#endif
            if (max_x > -32768)
            {
                if (__builtin_expect(q_is_warp, 0))
                {
                    /* own texture, drawn in column strips */
                    uint32_t wq = HW_WarpApply(fctx, q, HW_NEAR_Z, emit_floor, emit_ceil, 0);
                    if (wq)
                    {
                        if (emit_ceil)
                            local_q = HW_EmitWarpStrips(fctx, qp, wq, 1, fctx->ceil_srca, local_q);
                        if (emit_floor)
                            local_q = HW_EmitWarpStrips(fctx, qp, wq, 0, fctx->floor_srca, local_q);
                        continue;
                    }
                }
                if (qpack_quv)
                {
                    int st = (int)(qpack_quv >> 24), cnt = (int)((qpack_quv >> 16) & 0xFFu);
                    if (emit_ceil)
                        local_q = HW_EmitFlatQuadBanded(fctx, qp, st, cnt, 1, fctx->ceil_srca, flip_c, local_q);
                    if (emit_floor)
                        local_q = HW_EmitFlatQuadBanded(fctx, qp, st, cnt, 0, fctx->floor_srca, flip_f, local_q);
                }
                else
                {
                    fctx->near_size = -1;
                    local_q = HW_Worker_ClipNearQuad(fctx, qp, local_q);
                }
            }
            continue;
        }

        if (max_x <= 0 || min_x >= vw || min_x >= max_x)
        {
            HW_FQ(5);
            /* Warp quad just off the side (half a screen): ask for its
             * texture now, so turning brings it in already made. */
            if (__builtin_expect(q_is_warp, 0) && min_x < max_x &&
                max_x > -(vw >> 1) && min_x < vw + (vw >> 1))
            {
                const fixed_t wd = HW_WarpDist(pv0, pv1, pv2, pv3);
                if (wd < (HW_WARP_FAR_DIST << FRACBITS))
                    HW_WarpApply(fctx, q, wd, emit_floor, emit_ceil, 1);
            }
            continue;
        }

        int cl_min_x = (min_x < 0) ? 0 : min_x;
        int cl_max_x = (max_x > vw) ? vw : max_x;
        if ((fctx->solid_any & hw_bit_lut[cl_min_x >> 5]) &&
            HW_Slave_IsSpanOccluded(fctx, cl_min_x, cl_max_x, vw))
        {
            HW_FQ(6);
            continue;
        }

        int dx20 = px2 - px0;
        int dx13 = px1 - px3;

        if (dx20 == 0 && dx13 == 0)
            continue;

        int cw_c = 0, cw_f = 0;
        if (emit_ceil)
        {
            int py0_c = pv0->py_c, py1_c = pv1->py_c, py2_c = pv2->py_c, py3_c = pv3->py_c;
            if ((((ap_ytop - py0_c) | (ap_ytop - py1_c) | (ap_ytop - py2_c) | (ap_ytop - py3_c)) &
                 ((py0_c - ap_ybot) | (py1_c - ap_ybot) | (py2_c - ap_ybot) | (py3_c - ap_ybot))) < 0)
            {
                cw_c = HW_MulsW_PairAdd(dx20, py3_c - py1_c, dx13, py2_c - py0_c, 0);
            }
        }
        if (emit_floor)
        {
            int py0_f = pv0->py_f, py1_f = pv1->py_f, py2_f = pv2->py_f, py3_f = pv3->py_f;
            if ((((ap_ytop - py0_f) | (ap_ytop - py1_f) | (ap_ytop - py2_f) | (ap_ytop - py3_f)) &
                 ((py0_f - ap_ybot) | (py1_f - ap_ybot) | (py2_f - ap_ybot) | (py3_f - ap_ybot))) < 0)
            {
                cw_f = HW_MulsW_PairAdd(dx20, py3_f - py1_f, dx13, py2_f - py0_f, 0);
            }
        }

        if ((cw_c | cw_f) == 0)
        {
            HW_FQ(7);
            continue;
        }
        HW_FQ(8);
#if HW_FQ_STATS
        fq_any = 1;
#endif

        fixed_t wdist = 0;
        if (__builtin_expect(q_is_warp, 0) &&
            (wdist = HW_WarpDist(pv0, pv1, pv2, pv3)) < (HW_WARP_FAR_DIST << FRACBITS))
        {
            uint32_t wq = HW_WarpApply(fctx, q, wdist, emit_floor, emit_ceil, 0);
            if (wq)
            {
                if (cw_c != 0)
                    local_q = HW_EmitWarpStrips(fctx, qp, wq, 1, fctx->ceil_srca, local_q);
                if (cw_f != 0)
                    local_q = HW_EmitWarpStrips(fctx, qp, wq, 0, fctx->floor_srca, local_q);
                continue;
            }
            else if (fctx->warp_room)
            {
                /* texture arrives next frame: flat-colour placeholder */
                int lc = local_q, ph_ok = 1;
                if (cw_c != 0) { lc = HW_EmitWarpPlaceholder(fctx, pv0, pv1, pv2, pv3, 1, lc); ph_ok = lc >= 0; }
                if (ph_ok && cw_f != 0) { lc = HW_EmitWarpPlaceholder(fctx, pv0, pv1, pv2, pv3, 0, lc); ph_ok = lc >= 0; }
                if (ph_ok)
                {
                    local_q = lc;
                    continue;
                }
                /* (a ceiling placeholder already written is overwritten
                 * by the row-mapped quads below: local_q unchanged) */
            }
        }

        uint32_t qpack_base = 64u << 16;
        if (qpack_quv)
            qpack_base = qpack_quv;
        else if (__builtin_expect(!(fully_inside & HW_FLAT_USE_LOD1), 1))
        {
            int wy0 = pv0->wy, wy1 = pv1->wy;
            int wy2 = pv2->wy, wy3 = pv3->wy;
            int y_bot = (wy0 + wy1) >> 1;
            int y_top = (wy2 + wy3) >> 1;
            if (wy2 >= wy1 && wy3 >= wy0 && y_top > y_bot)
            {
                int dy = y_top - y_bot;
                if (dy <= 64)
                {
                    int vn = (-y_top) & 63;
                    if (vn + dy <= 64)
                        qpack_base = ((uint32_t)vn << 24) | ((uint32_t)dy << 16);
                }
            }
        }

        /* Near the camera (or crossing the screen-edge depth): banded emitter. */
        fixed_t q_cz_min = pv0->cz;
        if (pv1->cz < q_cz_min) q_cz_min = pv1->cz;
        if (pv2->cz < q_cz_min) q_cz_min = pv2->cz;
        if (pv3->cz < q_cz_min) q_cz_min = pv3->cz;
        const int near_q = qpack_quv && q_cz_min < (128 << FRACBITS);
        const int st = (int)(qpack_base >> 24) & 0x7F, cnt = (int)((qpack_base >> 16) & 0xFFu);

        if (cw_c != 0)
        {
            if (near_q || (qpack_quv && q_cz_min < fctx->z_eff_ceil))
                local_q = HW_EmitFlatQuadBanded(fctx, qp, st, cnt, 1, fctx->ceil_srca, flip_c, local_q);
            else
                local_q = HW_EmitFlatBands(fctx, qp, cw_c, qpack_base | 0x80000000u | (uint32_t)local_q);
        }
        if (cw_f != 0)
        {
            if (near_q || (qpack_quv && q_cz_min < fctx->z_eff_floor))
                local_q = HW_EmitFlatQuadBanded(fctx, qp, st, cnt, 0, fctx->floor_srca, flip_f, local_q);
            else
                local_q = HW_EmitFlatBands(fctx, qp, cw_f, qpack_base | (uint32_t)local_q);
        }
    }
#if HW_FLAT_CHUNKS && !defined(SATURN_WIN32)
chunk_done:
    if (chk && !(sky_flags & HW_JOB_ONE_CHUNK) && !(chk->v_cnt & SATURN_FLAT_CHUNK_LAST))
    {
        chk++;
        goto chunk_next;
    }
#endif
#if HW_FQ_STATS
    if (!fq_any)
        hw_fq_stats[9] += (uint32_t)v_count;
#endif

    fctx->local_q = local_q;
#if HW_FLAT_STEAL
    if (is_master && hw_steal_to_m)
    {
        saturn_cmd_m_count = (uint16_t)local_q;
        if ((unsigned)sub_idx < CMDBUF_MAX_VISIT)
        {
            sub_range_t *ranges = (sub_range_t *)((uint32_t)saturn_sub_ranges | SATURN_WRAM_H_UNCACHED);
            ranges[sub_idx].m_start = (uint16_t)start_q;
            ranges[sub_idx].m_count = (uint16_t)(local_q - start_q);
            ranges[sub_idx].s_count = 0;
        }
        return;
    }
#endif
    if (is_master)
    {
        if (hw_frame_slave_enabled)
            saturn_master_flat_q = local_q;
        else
            saturn_cmd_s_count = local_q;
    }

    int f_cnt = local_q - start_q;
    if ((unsigned)sub_idx < CMDBUF_MAX_VISIT)
    {
        sub_range_t *actual_ranges = saturn_sub_ranges;
        sub_range_t *ranges = (is_master && !hw_frame_slave_enabled)
            ? actual_ranges
            : (sub_range_t *)((uint32_t)actual_ranges | SATURN_WRAM_H_UNCACHED);
        ranges[sub_idx].s_start = (uint16_t)start_q;
        ranges[sub_idx].s_count = (uint16_t)f_cnt;
#ifndef SATURN_WIN32
        if (!is_master)
        {
            uint16_t dummy_sdram = *(volatile uint16_t *)&ranges[sub_idx].s_count;
            (void)dummy_sdram;
            __asm__ volatile("" : : "r"(dummy_sdram) : "memory");
        }
#endif
    }
}

HW_ALWAYS_INLINE void HW_Master_ProcessJob(volatile hw_slave_ipc_t *ipc, const hw_flat_job_t *job)
{
    HW_Worker_ProcessJob(1, ipc, job, &hw_fctx_master);
}

#ifndef SATURN_WIN32
#if defined(SATURN_BENCH) && !defined(HW_SLAVE_TU)
/* Bench only: slave FRT ticks (phi/32, its own on-chip FRT) spent in jobs.
 * Written by the slave through the cache-through alias, read by the master. */
volatile uint32_t saturn_slave_busy_ticks = 0;
#endif
static HW_NOINLINE HW_HOT_O2 void HW_Slave_FlatWorker_Loop(void)
{
    extern volatile unsigned int saturn_slave_execs;
    saturn_slave_execs++;
#ifdef SATURN_BENCH
    extern volatile uint32_t saturn_slave_busy_ticks;
    volatile uint32_t *busy_u = (volatile uint32_t *)((uint32_t)&saturn_slave_busy_ticks | 0x20000000u);
    uint32_t busy_acc = 0;
    (*(volatile unsigned char *)0xFFFFFE16u) = 0x01u;   /* slave TCR: phi/32, same rate as master */
#endif

    /* Ensure Slave SH-2 L1 Cache is purged & enabled via uncached Area 1 trampoline (0x11 = 0x10 CP | 0x01 CE) */
    HW_PURGE_L1_CACHE();

    volatile hw_slave_ipc_t *ipc = (volatile hw_slave_ipc_t *)HW_SLAVE_BASE_UNCACHED;
    unsigned int head = 0;

    hw_fctx_slave.cache_gen = ipc->job_done;
    hw_fctx_slave.local_q   = 0;
#if HW_WALK2 && !defined(HW_WALK2_TU)
    /* split frames: the slave renders its columns with its renderer copy
     * (saturn_hw_walk2.c); its walk time is compared with the master's FRT,
     * so its own FRT runs at the same rate (phi/32) */
    uint32_t w2_seen = HW_W2_MAIL->seq;
    (*(volatile unsigned char *)0xFFFFFE16u) = 0x01u;
#endif

#if HW_WALK2 && !defined(HW_WALK2_TU)
    /* A split walk starts before any of the frame's ring jobs (the master
     * kicks it before submitting one): its floors fill cmd_s [0, n), and the
     * frame's first ring job then starts the worker at n (hw_w2_s_base). */
#define HW_W2_POLL()                                                       \
    {                                                                      \
        volatile hw_w2_mail_t *m_ = HW_W2_MAIL;                            \
        uint32_t s_ = m_->seq;                                             \
        if (s_ != w2_seen)                                                 \
        {                                                                  \
            w2_seen = s_;                                                  \
            hw_w2_entry();          /* purges, renders, publishes */       \
            hw_w2_s_base = m_->s_count;                                    \
            m_->done = s_;                                                 \
        }                                                                  \
    }
#else
#define HW_W2_POLL() ((void)0)
#endif
    while (1)
    {
        HW_W2_POLL();
        /* Pure lockless SPSC spin-wait with 64-cycle in-register bus yield */
        while ((int)(head - ipc->job_tail) >= 0)
        {
            HW_W2_POLL();
#if HW_SLAVE_WALLS
            /* no flat job: emit a deferred wall subsector if one is queued */
            extern int HW_SlaveWallsService(void);
            if (HW_SlaveWallsService())
                continue;
#endif
            HW_BUS_YIELD();
        }
        __asm__ volatile("" ::: "memory");

#if HW_FLAT_STEAL
        /* Claim the job, then check the master hasn't taken it (it takes jobs
         * from the back once its walk is done). If it has, this frame's
         * remaining jobs are all the master's: publish where we stopped and
         * skip to the (final) tail. */
        ipc->s_claim16 = (uint16_t)head;
        if ((int16_t)((uint16_t)head - ipc->m_limit16) >= 0)
        {
            ipc->s_stop16 = (uint16_t)head;
            ipc->quad_count = hw_fctx_slave.local_q;
            head = ipc->job_tail;
            __asm__ volatile("" ::: "memory");
            ipc->job_head = head;
            continue;
        }
#endif
        const volatile hw_flat_job_t *uncached_job = &ipc->jobs[head & (HW_JOB_RING - 1)];
#ifdef SATURN_BENCH
        unsigned short bt0 = SAT_FRT();
#endif
        HW_Worker_ProcessJob(0, ipc, uncached_job, &hw_fctx_slave);
#ifdef SATURN_BENCH
        busy_acc += (unsigned short)(SAT_FRT() - bt0);
        *busy_u = busy_acc;
#endif
        head++;
        __asm__ volatile("" ::: "memory");
        if ((int)(head - ipc->job_tail) >= 0)
            ipc->quad_count = hw_fctx_slave.local_q;
        ipc->job_head = head;
        uint32_t dummy_done = ipc->job_head;
        (void)dummy_done;
        __asm__ volatile("" : : "r"(dummy_done) : "memory");
    }
}
#endif

#if !defined(HW_SLAVE_TU) && !defined(HW_WALK2_TU)     /* the slave-wall object needs only the types above */
void HW_Slave_FlatWorker(void)
{
#ifndef SATURN_WIN32
#if HW_WALK2 && !defined(SATURN_WIN32)
#define HW_SLAVE_STACK_WORDS 1024     /* split frames run the whole walk here */
#elif HW_SLAVE_WALLS
#define HW_SLAVE_STACK_WORDS 640
#else
#define HW_SLAVE_STACK_WORDS 224
#endif
    extern uint32_t hw_wram_h_slave_stack[HW_SLAVE_STACK_WORDS];
    /* Switch Slave SH-2 stack pointer (r15) from SGL's tiny default 0x06000FF0 stack
     * to our dedicated 896-byte Slave Stack in 32-bit High Work RAM before creating
     * any C stack frame, eliminating 16-bit WRAM-L write-through bus stalls! */
    __asm__ volatile(
        "mov   %0, r15 \n\t"
        "jmp   @%1     \n\t"
        "nop           \n\t"
        :
        : "r"((uintptr_t)&hw_wram_h_slave_stack[HW_SLAVE_STACK_WORDS]), "r"(HW_Slave_FlatWorker_Loop)
        : "memory"
    );
    __builtin_unreachable();
#endif
}
#endif /* !HW_SLAVE_TU */

typedef struct
{
    const sector_t *sec;
    uint32_t        srca_pack;
    uint16_t        floor_srca;
    uint16_t        ceil_srca;
    uint16_t        light_bits;
    uint8_t         emit_floor;
    uint8_t         emit_ceil;
    uint8_t         is_sky;
    uint8_t         pad;
    fixed_t         y_floor_w;
    fixed_t         y_ceil_w;
    uint32_t        trans_pack;   /* transposed pyramids (floor << 16 | ceil) */
    uint32_t        tile_pack;    /* LOD1 tile pyramids  (floor << 16 | ceil) */
    uint8_t         alt_have;     /* bit0 trans_pack valid, bit1 tile_pack valid */
    uint32_t        avg_pack;     /* backing colours: floor << 8 | ceil (HW_JOB_AVG_WORD) */
} hw_flat_sec_cache_t;

/* Alternate flat pyramids for the baked QUV mapping (variant 1 transposed,
 * 2 LOD1 tile). Master only: may upload to VDP1 VRAM. */
static HW_NOINLINE HW_COLD_OS uint32_t HW_FlatAltPack(const sector_t *sec, int variant,
                                                     int emit_floor, int emit_ceil)
{
    uint32_t f = emit_floor ? (uint32_t)Saturn_Vdp1_GetFlatSrcaVariant(sec->floorpic, variant) : 0u;
    uint32_t c = emit_ceil  ? (uint32_t)Saturn_Vdp1_GetFlatSrcaVariant(sec->ceilingpic, variant) : 0u;
    return ((f & 0xFFFFu) << 16) | (c & 0xFFFFu);
}

/* Which alternate pyramid a job needs: LOD1 jobs use the tile, LOD0 jobs the
 * transposed copy only if the subsector has transposed quads. */
HW_ALWAYS_INLINE int HW_FlatAltVariant(int use_lod1, int subnum)
{
    if (!saturn_baked_flat_quv)
        return 0;
    if (use_lod1)
        return 2;
    if (saturn_baked_flat_subflags && (saturn_baked_flat_subflags[subnum] & SATURN_SUBFLAG_TRANSPOSED))
        return 1;
    /* Near the camera the banded emitter may draw full cells transposed. */
    if (saturn_baked_flat_bboxes)
    {
        const saturn_flat_bbox_t *bb = &saturn_baked_flat_bboxes[subnum];
        if (hw_cam_x > bb->min_x - 160 && hw_cam_x < bb->max_x + 160 &&
            hw_cam_y > bb->min_y - 160 && hw_cam_y < bb->max_y + 160)
            return 1;
    }
    return 0;
}

#ifndef SATURN_WIN32
static uint32_t hw_def_alt_pack = 0;    /* alt pack for HW_DeferMasterFlatJob */
#endif
static uint32_t hw_def_warp_bits = 0xFFFF0000u;   /* warp bits for HW_DeferMasterFlatJob */
#ifndef HW_WARP_LOD0_DIST
#define HW_WARP_LOD0_DIST 64    /* map units: full-res warp textures nearer than this */
#endif

HW_ALWAYS_INLINE int HW_WarpLen16(int dx, int dy)
{
    /* edge length in 1/16 units, max + min/2 (over-estimates <= 12%) */
    if (dx < 0) dx = -dx;
    if (dy < 0) dy = -dy;
    return (dx > dy) ? dx + (dy >> 1) : dy + (dx >> 1);
}

/* Master, start of each 3D frame (slave idle): make the textures the flat
 * workers asked for last frame (HW_WarpApply), budgeted. */
static HW_NOINLINE HW_COLD_OS void HW_WarpService(void)
{
    /* Pass 0: pieces with no texture at all get a coarse one first (level 3,
     * at most 8 x 8 texels): cheap, so every newly visible piece is drawn
     * with a world-aligned texture next frame instead of the row mapping
     * (that flickered while turning: the budget couldn't make them all
     * full size at once). Pass 1: the requested levels, with what budget
     * remains; until then the coarse texture is drawn. */
    int pass, r;
    for (pass = 0; pass < 2; pass++)
    for (r = 0; r < 2; r++)
    {
#ifndef SATURN_WIN32
        volatile int *np = (volatile int *)((uintptr_t)&hw_warp_req_n[r] | SATURN_WRAM_H_UNCACHED);
        const hw_warp_req_t *rq = (const hw_warp_req_t *)((uintptr_t)hw_warp_req[r] | SATURN_WRAM_H_UNCACHED);
#else
        volatile int *np = &hw_warp_req_n[r];
        const hw_warp_req_t *rq = hw_warp_req[r];
#endif
        int n = *np, k;
        if (n > HW_WARP_REQ_MAX) n = HW_WARP_REQ_MAX;
        for (k = 0; k < n; k++)
        {
            const uint32_t gq = rq[k].gq, v_first = rq[k].v_first;
            int lv = rq[k].lv;
            const saturn_flat_quad_idx_t *qi;
            int32_t wx[4], wy[4];
            int i, w, h, l01, l32, l03, l12;
            if (!saturn_baked_flat_quads || !saturn_baked_flat_verts)
                continue;
            if (!Saturn_Vdp1_WarpRoom(pass == 0 ? 64 : 256))
                break;                              /* no VRAM / budget left */
            if (pass == 0)
            {
                const uint32_t k1 = (gq << 1) | rq[k].is_ceil;
                const saturn_warp_slot_t *e0 = &saturn_warp_tab[saturn_warp_slot(k1, 0)];
                const saturn_warp_slot_t *e1 = &saturn_warp_tab[saturn_warp_slot(k1, 1)];
                if ((e0->srca && e0->key == k1 + 1u) || (e1->srca && e1->key == k1 + 1u))
                    continue;                       /* has a texture: refine in pass 1 */
                lv = 3;
            }
            qi = &saturn_baked_flat_quads[gq];
            for (i = 0; i < 4; i++)
            {
                uint32_t vi = v_first + qi->v[i];
                const saturn_flat_vert_t *v = &saturn_baked_flat_verts[vi];
                int fr = saturn_baked_flat_vfrac ? saturn_baked_flat_vfrac[vi] : 0;
                wx[i] = (int32_t)v->x * 16 + (fr >> 4);
                wy[i] = (int32_t)v->y * 16 + (fr & 15);
            }
            l01 = HW_WarpLen16(wx[1] - wx[0], wy[1] - wy[0]) >> lv;
            l32 = HW_WarpLen16(wx[2] - wx[3], wy[2] - wy[3]) >> lv;
            l03 = HW_WarpLen16(wx[3] - wx[0], wy[3] - wy[0]) >> lv;
            l12 = HW_WarpLen16(wx[2] - wx[1], wy[2] - wy[1]) >> lv;
            w = (((l01 > l32 ? l01 : l32) + 15) >> 4);
            h = (((l03 > l12 ? l03 : l12) + 15) >> 4);
            w = (w <= 8) ? 8 : (w + 15) & ~15;      /* 8, or 16-wide strips */
            if (w > 64) w = 64;
            if (h < 1) h = 1; else if (h > 64) h = 64;
            Saturn_Vdp1_GetWarpSrca((int)gq, rq[k].is_ceil, rq[k].flat, lv, wx, wy, w, h);
        }
        if (pass == 1)
            *np = 0;
    }
}

/* Flat worker: the warped texture of visible warp quad `gq` (local quad
 * index q_local) for the surfaces it draws. All found: switch the quad to
 * them (fctx floor/ceil SRCA, size_wbits) and return its rows (qpack, h
 * rows from 0). Any missing: queue a request, return 0 (row mapping this
 * frame). Resolution level from the nearest corner depth. */
static HW_NOINLINE HW_HOT_O2 uint32_t HW_WarpApply(hw_flat_emit_ctx_t *fctx, int q_local,
                                                   fixed_t cz_min, int emit_floor, int emit_ceil,
                                                   int prefetch)
{
    const uint32_t gq = fctx->warp_gq0 + (uint32_t)q_local;
    const int d = cz_min >> FRACBITS;
    const int lv = (d < HW_WARP_LOD0_DIST) ? 0 : (d < HW_WARP_LOD0_DIST * 2) ? 1
                 : (d < HW_WARP_LOD0_DIST * 4) ? 2 : 3;
    uint16_t srca[2] = { 0, 0 };
    uint32_t wh = 0;
    int c, missing = 0;
    for (c = 0; c < 2; c++)
    {
        const int flat = c ? fctx->warp_cf : fctx->warp_ff;
        const uint32_t k1 = (gq << 1) | (uint32_t)c;
        volatile saturn_warp_slot_t *e;
        if (!(c ? emit_ceil : emit_floor))
            continue;
        if (flat == 0xFF)
            return 0;
#ifndef SATURN_WIN32
        e = (volatile saturn_warp_slot_t *)((uintptr_t)&saturn_warp_tab[saturn_warp_slot(k1, 0)] | SATURN_WRAM_H_UNCACHED);
        if (e->key != k1 + 1u)
            e = (volatile saturn_warp_slot_t *)((uintptr_t)&saturn_warp_tab[saturn_warp_slot(k1, 1)] | SATURN_WRAM_H_UNCACHED);
#else
        e = &saturn_warp_tab[saturn_warp_slot(k1, 0)];
        if (e->key != k1 + 1u)
            e = &saturn_warp_tab[saturn_warp_slot(k1, 1)];
#endif
        if (e->srca && e->key == k1 + 1u)
        {
            /* This piece's texture is resident: always draw with it (other
             * level or previous animation frame included; falling back to
             * the row mapping for a frame flickered on hardware while
             * turning) and ask for the right one if it differs. Both
             * surfaces must share one size, else the row mapping. */
            uint32_t ewh = e->wh;
            srca[c] = e->srca;
            if (wh && wh != ewh)
                missing = 1;
            wh = ewh;
            e->used = fctx->warp_frame;
            if (e->lv == (uint8_t)lv && e->flat == (uint16_t)flat)
                continue;
        }
        else
            missing = 1;
        {
#ifdef HW_WALK2_TU
            const int r = 0;    /* the slave copy: the slave's queue */
#else
            const int r = (fctx == &hw_fctx_master) ? 1 : 0;
#endif
#ifndef SATURN_WIN32
            volatile int *np = (volatile int *)((uintptr_t)&hw_warp_req_n[r] | (r ? 0u : SATURN_WRAM_H_UNCACHED));
            hw_warp_req_t *rq = (hw_warp_req_t *)((uintptr_t)hw_warp_req[r] | (r ? 0u : SATURN_WRAM_H_UNCACHED));
#else
            volatile int *np = &hw_warp_req_n[r];
            hw_warp_req_t *rq = hw_warp_req[r];
#endif
            int n = *np;
            if (n < HW_WARP_REQ_MAX && fctx->warp_room)
            {
                rq[n].gq      = gq;
                rq[n].v_first = fctx->warp_v0;
                rq[n].flat    = (uint16_t)flat;
                rq[n].is_ceil = (uint8_t)c;
                rq[n].lv      = (uint8_t)lv;
                *np = n + 1;
            }
        }
    }
    if (prefetch)
        return 0;           /* just off screen: requests only, nothing drawn */
#ifdef SATURN_WIN32
    if (missing || !wh || (emit_floor && !srca[0]) || (emit_ceil && !srca[1]))
    {
        static int log_on = -1;
        if (log_on < 0) log_on = getenv("WARP_LOG") != NULL;
        if (log_on)
        {
            printf("[WFB] q%u lv%d f%d c%d srca%u/%u wh%x req:%d/%d\n", gq, lv,
                   emit_floor, emit_ceil, srca[0], srca[1], wh, hw_warp_req_n[0], hw_warp_req_n[1]);
        }
        saturn_warp_fallbacks++;
    }
    else
        saturn_warp_hits++;
#endif
    if (missing || !wh || (emit_floor && !srca[0]) || (emit_ceil && !srca[1]))
        return 0;
    if (emit_floor) fctx->floor_srca = srca[0];
    if (emit_ceil)  fctx->ceil_srca  = srca[1];
    return wh;              /* w << 8 | h: draw with HW_EmitWarpStrips */
}

/* Master, at job submit: the job's HW_JOB_AVG_WORD warp bits (translated
 * floor / ceiling flat in bits 31-24 / 23-16, 0xFF = none). */
HW_ALWAYS_INLINE uint32_t HW_WarpJobBits(int subnum, int use_lod1, const sector_t *sec,
                                         int emit_floor, int emit_ceil)
{
    uint32_t ff = 0xFF, cf = 0xFF;
    if (saturn_baked_flat_subflags &&
        (saturn_baked_flat_subflags[subnum] & (use_lod1 ? SATURN_SUBFLAG_WARP_LOD1 : SATURN_SUBFLAG_WARP)))
    {
        if (emit_floor)
        {
            int f = flattranslation ? flattranslation[sec->floorpic] : sec->floorpic;
            if ((unsigned)f < 0xFFu && f < numflats) ff = (uint32_t)f;
        }
        if (emit_ceil)
        {
            int f = flattranslation ? flattranslation[sec->ceilingpic] : sec->ceilingpic;
            if ((unsigned)f < 0xFFu && f < numflats) cf = (uint32_t)f;
        }
    }
    return (ff << 24) | (cf << 16);
}

static void HW_RenderSubsectorBakedFlats(int sub_idx, int subnum, sector_t *sec, int fully_inside);

/* Per-frame sector cache (2026-11-20). Walk order alternates sectors (p2:
 * 37 flat jobs, 25 refills per frame with a one-entry cache), so a refill
 * used to recompute a sector already seen this frame - including its
 * alternate-pyramid packs (HW_FlatAltPack). Now a 32-way direct-mapped
 * store; hw_fc points at the active entry (the asm reads it through
 * hw_asm_flatsub_ctx[2] = &hw_fc). A miss repoints hw_fc at a slot this
 * frame already built, else fills the slot. Frame start points hw_fc at an
 * empty entry and bumps hw_fsc_gen, which invalidates every slot. */
#define HW_FSC_WAYS 32
/* The store comes from the Jo heap on first use (High WRAM BSS is at its
 * 0x060C0000 ceiling); if that fails, one built-in entry (= the old
 * one-entry cache). */
typedef struct { hw_flat_sec_cache_t e[HW_FSC_WAYS]; uint32_t frame[HW_FSC_WAYS]; } hw_fsc_store_t;
static hw_fsc_store_t     *hw_fsc = NULL;
static hw_flat_sec_cache_t hw_fsc_one;
static uint32_t            hw_fsc_one_frame;
static unsigned int        hw_fsc_mask = 0;
static uint32_t            hw_fsc_gen = 1;   /* ++ at each frame start (saturn_hw_render.c); never 0 */
static hw_flat_sec_cache_t hw_fsc_none;      /* sec NULL: matches nothing */
static hw_flat_sec_cache_t *hw_fc = &hw_fsc_none;
#define hw_flat_sec_cache (*hw_fc)

static HW_NOINLINE HW_HOT_O2 void HW_CacheFlatSectorInfo(const sector_t *sec)
{
    {
        static int tried = 0;
        if (__builtin_expect(!tried, 0))
        {
            extern byte *I_AllocHigh(int length);
            tried = 1;
            hw_fsc = (hw_fsc_store_t *)I_AllocHigh((int)sizeof(hw_fsc_store_t));
            if (hw_fsc)
            {
                for (int i = 0; i < HW_FSC_WAYS; i++)
                    hw_fsc->frame[i] = 0;
                hw_fsc_mask = HW_FSC_WAYS - 1;
            }
        }
        unsigned k = (unsigned)(sec - sectors) & hw_fsc_mask;
        uint32_t *fr = hw_fsc ? &hw_fsc->frame[k] : &hw_fsc_one_frame;
        hw_fc = hw_fsc ? &hw_fsc->e[k] : &hw_fsc_one;
        if (*fr == hw_fsc_gen && hw_fc->sec == sec)
            return;                 /* built earlier this frame */
        *fr = hw_fsc_gen;
    }
    const fixed_t vz = hw_viewz;
    int is_sky     = ((int16_t)sec->ceilingpic == -1);
    int emit_ceil  = (vz < sec->ceilingheight && !is_sky);
    int emit_floor = (vz > sec->floorheight && ((int16_t)sec->floorpic != -1));
    if (SATURN_V2P_SKIP_FLOOR(sec))
        emit_floor = 0;             /* the RBG0 plane draws this floor */

    int floor_srca = 0;
    int ceil_srca  = 0;
    if (emit_floor)
    {
        floor_srca = HW_FastFlatSrca(sec->floorpic);
        if (!floor_srca) emit_floor = 0;
    }
    if (emit_ceil)
    {
        ceil_srca = HW_FastFlatSrca(sec->ceilingpic);
        if (!ceil_srca) emit_ceil = 0;
    }

    hw_flat_sec_cache_t *fc = &hw_flat_sec_cache;
    fc->sec        = sec;
    fc->srca_pack  = ((uint32_t)(uint16_t)floor_srca << 16) | (uint16_t)ceil_srca;
    fc->floor_srca = (uint16_t)floor_srca;
    fc->ceil_srca  = (uint16_t)ceil_srca;
    fc->light_bits = (uint16_t)(((sec->lightlevel >> 4) & 15) << 12);
    fc->emit_floor = (uint8_t)emit_floor;
    fc->emit_ceil  = (uint8_t)emit_ceil;
    fc->is_sky     = (uint8_t)is_sky;
    fc->y_floor_w  = HW_DZQ(sec->floorheight, vz);
    fc->y_ceil_w   = HW_DZQ(sec->ceilingheight, vz);
    fc->alt_have   = 0;
    fc->avg_pack   = ((emit_floor ? (uint32_t)Saturn_Vdp1_FlatAvgColor(sec->floorpic) : 0u) << 8)
                   | (emit_ceil ? (uint32_t)Saturn_Vdp1_FlatAvgColor(sec->ceilingpic) : 0u);
}

#ifndef SATURN_WIN32
static HW_NOINLINE HW_COLD_OS void HW_DeferMasterFlatJob(
    uint32_t v_first, uint32_t q_first, uint32_t vq_pack, uint32_t w3_pack, uint32_t sub_idx)
{
    const hw_flat_sec_cache_t *fc = &hw_flat_sec_cache;
    aliased_uint32_t *mw = (aliased_uint32_t *)&hw_def_flat_jobs[hw_def_flat_count++];
    uint32_t s_any = hw_solid_any;
    mw[0]  = (uint32_t)&saturn_baked_flat_verts[v_first];
    mw[1]  = (uint32_t)&saturn_baked_flat_quads[q_first];
    mw[2]  = vq_pack;
    mw[3]  = w3_pack;
    mw[4]  = fc->srca_pack;
    mw[5]  = (uint32_t)fc->y_floor_w;
    mw[6]  = (uint32_t)(saturn_baked_flat_vfrac ? (saturn_baked_flat_vfrac + v_first) : NULL);
    mw[7]  = (uint32_t)fc->y_ceil_w;
    mw[8]  = ((uint32_t)HW_APERTURE->cur_sub_ytop << 24) |
             ((uint32_t)HW_APERTURE->cur_sub_ybot << 16) |
             (uint32_t)fc->light_bits | (sub_idx & 0x0FFFu);
    mw[9]  = hw_solid_summary;
    mw[10] = ((uint32_t)(uint16_t)(int16_t)hw_solid_count << 16) | (uint16_t)s_any;
    mw[HW_JOB_ALT_SRCA_WORD] = hw_def_alt_pack;
    mw[HW_JOB_AVG_WORD] = fc->avg_pack | hw_def_warp_bits;
    if (s_any != 0)
    {
        const uint32_t *sm = hw_solid_mask;
        aliased_uint32_t *ms = &mw[11];
        for (int w = 0; w < HW_SOLID_WORDS; w++)
        {
            if (s_any & hw_bit_lut[w])
                ms[w] = sm[w];
        }
    }
}
#endif

/* Stage G: HW_SubmitSlaveFlatJob + HW_RingFlatJob in assembly
 * (saturn_hw_asm.s hw_asm_flatsub). The asm takes the common path and
 * hands the rare ones (sector-cache refill, first alt-pyramid pack, a job
 * deferred to the master, a split candidate) to the C function whole,
 * deciding before any side effect. */
#ifndef HW_ASM_FLATSUB
#if HW_ASM && !defined(SATURN_WIN32) && !defined(HW_SLAVE_TU) && HW_FLAT_STEAL && HW_FLAT_SPLIT && HW_FLAT_CHUNKS
#define HW_ASM_FLATSUB 1
#else
#define HW_ASM_FLATSUB 0
#endif
#endif
#if HW_ASM_FLATSUB && HW_ASM_CHECK
/* check builds: the C reference writes its ring job into a scratch ring */
static volatile hw_slave_ipc_t *hw_ring_ipc_c = NULL;      /* header (job_head/job_tail) */
static volatile aliased_uint32_t *hw_ring_job_c = NULL;    /* the one job slot */
#define HW_RING_IPC() (hw_ring_ipc_c ? hw_ring_ipc_c : (volatile hw_slave_ipc_t *)HW_SLAVE_BASE_UNCACHED)
#define HW_RING_JOB(ipc, idx) (hw_ring_job_c ? hw_ring_job_c : \
    (volatile aliased_uint32_t *)((uintptr_t)(ipc)->jobs + ((idx) << 6) + ((idx) << 5)))
#else
#define HW_RING_IPC() ((volatile hw_slave_ipc_t *)HW_SLAVE_BASE_UNCACHED)
#define HW_RING_JOB(ipc, idx) ((volatile aliased_uint32_t *)((uintptr_t)(ipc)->jobs + ((idx) << 6) + ((idx) << 5)))
#endif

#ifndef SATURN_WIN32
/* Write one flat job into the slave ring (waits if the ring is full).
 * Factored out of HW_SubmitSlaveFlatJob so a big subsector can be
 * submitted as one job per chunk (HW_FLAT_SPLIT). */
static HW_NOINLINE void HW_RingFlatJob(uint32_t v_first, uint32_t q_first, uint32_t vq_pack,
                                      uint32_t w3_pack, int sub_idx, uint32_t alt_pack, uint32_t warp_bits)
{
    const hw_flat_sec_cache_t *fc = &hw_flat_sec_cache;
    unsigned int tail = hw_master_job_tail;
    hw_master_job_tail = tail + 1;
    unsigned int ring_idx = tail & (HW_JOB_RING - 1);
    volatile hw_slave_ipc_t *ipc = HW_RING_IPC();

    /* Ring-full guard: the slave reads each job IN PLACE while it draws it
     * and only advances job_head when done, so a master more than
     * HW_JOB_RING jobs ahead would overwrite a job mid-draw (garbage flat
     * geometry / texture addresses). Wait for a free slot instead. */
    {
        unsigned int depth = tail - ipc->job_head;
        if (depth > saturn_hw_ring_maxdepth)
            saturn_hw_ring_maxdepth = depth;
        if (__builtin_expect(depth >= HW_JOB_RING - 1u, 0))
        {
            saturn_hw_ring_waits++;
            while ((unsigned int)(tail - ipc->job_head) >= HW_JOB_RING - 1u)
                HW_BUS_YIELD();
        }
    }

    /* Write directly to uncached IPC ring so Master L1 cache is never polluted by write-only IPC jobs */
    volatile aliased_uint32_t *jw = HW_RING_JOB(ipc, ring_idx);
    jw[0] = (uint32_t)&saturn_baked_flat_verts[v_first];
    jw[1] = (uint32_t)&saturn_baked_flat_quads[q_first];
    jw[2] = vq_pack;
    uint32_t dirty = hw_slave_dirty_words;
    if (__builtin_expect(hw_first_flat_job, 0))
    {
        hw_first_flat_job = 0;
        w3_pack |= 2u;
        dirty = hw_solid_any;
    }
    hw_slave_dirty_words = 0;
    jw[3] = w3_pack;
    jw[4] = fc->srca_pack;
    jw[5] = (uint32_t)fc->y_floor_w;
    jw[6] = (uint32_t)(saturn_baked_flat_vfrac ? (saturn_baked_flat_vfrac + v_first) : NULL);
    jw[7] = (uint32_t)fc->y_ceil_w;
    jw[8] = ((uint32_t)(*(const uint16_t *)&HW_APERTURE->cur_sub_ytop) << 16) |
            (uint32_t)fc->light_bits | ((uint32_t)sub_idx & 0x0FFFu);
    jw[10] = ((uint32_t)(uint16_t)(int16_t)hw_solid_count << 16) | (uint16_t)dirty;
    jw[HW_JOB_ALT_SRCA_WORD] = alt_pack;
    jw[HW_JOB_AVG_WORD] = fc->avg_pack | warp_bits;

    if (__builtin_expect(dirty != 0, 0))
    {
        jw[9] = hw_solid_summary;
        const uint32_t *sm = hw_solid_mask;
        volatile aliased_uint32_t *js = &jw[11];
        for (uint32_t d = dirty; d != 0; d >>= 1, js++, sm++)
        {
            if (d & 1u)
                *js = *sm;
        }
    }

#if HW_FLAT_STEAL
    {
        /* Full solid-mask state at submit (the ring job only carries the
         * words that changed since the previous job, which suits the slave
         * working in order, not the master taking jobs from the back). */
        hw_steal_snap_t *sn = &hw_steal_snap[tail & (HW_STEAL_SNAPS - 1)];
        sn->summary = hw_solid_summary;
        sn->count_any = ((uint32_t)(uint16_t)(int16_t)hw_solid_count << 16) | (uint16_t)hw_solid_any;
        for (int w = 0; w < HW_SOLID_WORDS; w++)
            sn->solid[w] = hw_solid_mask[w];
    }
#endif
    /* Uncached stores issue strictly in FIFO program order on the SH-2 external bus controller */
    __asm__ volatile("" ::: "memory");
    ipc->job_tail = tail + 1;
}

#endif
#if HW_FLAT_SPLIT && HW_FLAT_CHUNKS && !defined(SATURN_WIN32)
/* HW_BATCH (saturn_hw_render.c): floor jobs are submitted after the batch's
 * walls, so the chunk visit slots must be reserved right after their
 * subsector's slot when the slot is assigned; these name the reserved run
 * for the job being submitted (left = 0: allocate at the end as before). */
static int hw_split_res_next = 0, hw_split_res_left = 0;
/* chunk count HW_SplitFlatJob would use for this subsector, 0 = no split */
static inline int HW_SplitChunkCount(int subnum)
{
    if (!saturn_baked_flat_chunks || !saturn_baked_flat_sub_chunk ||
        (int)HW_SUB_FLAT_INFO[subnum].q_count < HW_SPLIT_MIN_Q)
        return 0;
    uint32_t c0 = saturn_baked_flat_sub_chunk[subnum];
    if (c0 == 0)
        return 0;
    const saturn_flat_chunk_t *ck = &saturn_baked_flat_chunks[c0];
    int n = 1;
    while (!(ck[n - 1].v_cnt & SATURN_FLAT_CHUNK_LAST) && n < 64)
        n++;
    return ((ck[n - 1].v_cnt & SATURN_FLAT_CHUNK_LAST) && n >= 2) ? n : 0;
}
/* A big chunked subsector goes out as one job per chunk, so the slave and
 * the stealing master (HW_FLAT_STEAL) can share it. Each extra chunk job
 * gets its own visit slot right after the subsector's (floor range only):
 * chunks of one subsector are coplanar and disjoint, so their order among
 * themselves is free, and slots after the subsector's are delivered before
 * it in the back-to-front loop, so its walls still land on top. */
static int HW_SplitFlatJob(int sub_idx, int subnum, int q_count, uint32_t v_first, uint32_t q_first,
                           uint32_t vq_pack, uint32_t w3_pack, uint32_t alt_pack, uint32_t warp_bits)
{
    if (q_count < HW_SPLIT_MIN_Q || !saturn_baked_flat_chunks || !saturn_baked_flat_sub_chunk)
        return 0;
    uint32_t c0 = saturn_baked_flat_sub_chunk[subnum];
    if (c0 == 0)
        return 0;
    const saturn_flat_chunk_t *ck = &saturn_baked_flat_chunks[c0];
    int n = 1;
    while (!(ck[n - 1].v_cnt & SATURN_FLAT_CHUNK_LAST) && n < 64)
        n++;
    /* More than 64 chunks (2026-11-21): the chunks past the 64th were never
     * submitted (one-chunk jobs) = a missing floor region. Send the
     * subsector as one whole job instead. */
    if (!(ck[n - 1].v_cnt & SATURN_FLAT_CHUNK_LAST))
        return 0;
    if (n < 2 || saturn_visit_count + n >= CMDBUF_MAX_VISIT - 32)
        return 0;
    if (hw_split_res_left < 0 || (hw_split_res_left > 0 && hw_split_res_left < n - 1))
        return 0;               /* no / too small a reservation: one whole job */
    uint32_t w3_base = (w3_pack & ~((0x7Fu << 25) | (0x7Fu << 17))) | HW_JOB_ONE_CHUNK;
    for (int k = 0; k < n; k++)
    {
        int vis = sub_idx;
        if (k > 0)
        {
            if (hw_split_res_left > 0)
            {
                vis = hw_split_res_next++;
                hw_split_res_left--;
            }
            else
                vis = saturn_visit_count++;
            sub_range_t *ranges = hw_cur_sub_ranges;
            aliased_uint32_t *r32 = (aliased_uint32_t *)&ranges[vis];
            r32[0] = (uint32_t)saturn_cmd_m_count << 16;   /* no walls/sprites */
            r32[1] = 0;
            ranges[vis].subnum = (uint16_t)subnum;
        }
        HW_RingFlatJob(v_first, q_first, vq_pack, w3_base | HW_JOB_CHUNK_PACK(c0 + (uint32_t)k),
                       vis, alt_pack, warp_bits);
    }
    saturn_hw_split_jobs += (unsigned int)n;
    return 1;
}
#endif

/* Takes 4 register arguments (r4=sub_idx, r5=subnum, r6=sec, r7=fully_inside), 0 stack arguments! */
static HW_NOINLINE HW_HOT_O2 void HW_SubmitSlaveFlatJob(int sub_idx, int subnum, sector_t *sec, int fully_inside)
{
#ifndef SATURN_WIN32
    if (!saturn_baked_flat_q_count)
        return;
    const hw_sub_flat_info_t *fi = &HW_SUB_FLAT_INFO[subnum];
    int q_count = (int)fi->q_count;
    int v_count = (int)fi->v_count;
    if (q_count <= 0 || v_count <= 0)
        return;

    if (__builtin_expect(sec != hw_fc->sec, 0))
        HW_CacheFlatSectorInfo(sec);        /* repoints hw_fc */
    hw_flat_sec_cache_t *fc = hw_fc;

    uint32_t u_flags = (uint32_t)fully_inside;
    uint32_t allow_sky  = (u_flags >> 3) & 1u;
    uint32_t emit_floor = (uint32_t)fc->emit_floor & ((u_flags >> 2) & 1u);
    uint32_t emit_ceil  = (uint32_t)fc->emit_ceil  & allow_sky;
    if (!(emit_ceil | emit_floor))
        return;

    uint32_t v_first, q_first;
    int l_qcount = (int)fi->lod1_q_count;
    int l_vcount = (int)fi->lod1_v_count;
    int use_lod1 = 0;
    if ((u_flags & 16u) && l_qcount > 0 && l_vcount > 0)
    {
        if (q_count > l_qcount)
            saturn_hw_flat_lod_saved_quads += (unsigned int)(q_count - l_qcount);
        q_first = fi->lod1_q_first;
        q_count = l_qcount;
        v_first = fi->lod1_v_first;
        v_count = l_vcount;
        saturn_hw_flat_lod1_subs++;
        use_lod1 = 1;
    }
    else
    {
        v_first = fi->v_first;
        q_first = fi->q_first;
        saturn_hw_flat_lod0_subs++;
    }

    uint32_t alt_pack = 0;
    {
        int variant = HW_FlatAltVariant(use_lod1, subnum);
        if (variant)
        {
            uint8_t bit = (uint8_t)variant;   /* 1 = trans, 2 = tile */
            if (!(fc->alt_have & bit))
            {
                uint32_t p = HW_FlatAltPack(sec, variant, fc->emit_floor, fc->emit_ceil);
                if (variant == 1) fc->trans_pack = p; else fc->tile_pack = p;
                fc->alt_have |= bit;
            }
            alt_pack = (variant == 1) ? fc->trans_pack : fc->tile_pack;
        }
    }
    hw_def_alt_pack = alt_pack;
    uint32_t warp_bits = HW_WarpJobBits(subnum, use_lod1, sec, (int)emit_floor, (int)emit_ceil);
    hw_def_warp_bits = warp_bits;

    uint32_t sky_flags = (uint32_t)fc->is_sky & allow_sky;
    uint32_t w3_pack = (emit_floor << 24) | (emit_ceil << 16) | ((u_flags & 19u) << 8) | sky_flags;
#if HW_FLAT_CHUNKS
    if (!use_lod1 && saturn_baked_flat_sub_chunk)
        w3_pack |= HW_JOB_CHUNK_PACK(saturn_baked_flat_sub_chunk[subnum]);
#endif
    uint32_t vq_pack = ((uint32_t)(uint16_t)v_count << 16) | (uint16_t)q_count;
    int fjob_idx = ++hw_frame_flat_jobs;

    if (__builtin_expect(!saturn_hw_sky_visible && fjob_idx > 36 &&
                         ((fjob_idx & 1) == 0) &&
                         hw_def_flat_count < HW_MAX_DEF_FLAT_JOBS &&
                         saturn_master_flat_q + (q_count << 1) + 8 < CMDBUF_S_CAP, 0))
    {
        HW_DeferMasterFlatJob(v_first, q_first, vq_pack, w3_pack, (uint32_t)sub_idx);
        return;
    }

#if HW_FLAT_SPLIT
    if (!use_lod1 && HW_SplitFlatJob(sub_idx, subnum, q_count, v_first, q_first, vq_pack, w3_pack, alt_pack, warp_bits))
        return;
#endif
    HW_RingFlatJob(v_first, q_first, vq_pack, w3_pack, sub_idx, alt_pack, warp_bits);
#else
    (void)sub_idx; (void)subnum; (void)sec; (void)fully_inside;
#endif
}

#if HW_ASM_FLATSUB
extern void hw_asm_flatsub(int sub_idx, int subnum, sector_t *sec, int flags);
_Static_assert(offsetof(hw_flat_sec_cache_t, srca_pack) == 4 && offsetof(hw_flat_sec_cache_t, light_bits) == 12 &&
               offsetof(hw_flat_sec_cache_t, emit_floor) == 14 && offsetof(hw_flat_sec_cache_t, emit_ceil) == 15 &&
               offsetof(hw_flat_sec_cache_t, is_sky) == 16 && offsetof(hw_flat_sec_cache_t, y_floor_w) == 20 &&
               offsetof(hw_flat_sec_cache_t, y_ceil_w) == 24 && offsetof(hw_flat_sec_cache_t, trans_pack) == 28 &&
               offsetof(hw_flat_sec_cache_t, tile_pack) == 32 && offsetof(hw_flat_sec_cache_t, alt_have) == 36 &&
               offsetof(hw_flat_sec_cache_t, avg_pack) == 40, "hw_asm_flatsub: sec cache layout");
_Static_assert(offsetof(hw_slave_ipc_t, job_tail) == 32 && offsetof(hw_slave_ipc_t, job_head) == 48 &&
               offsetof(hw_slave_ipc_t, jobs) == 64 && sizeof(hw_flat_job_t) == 96 && HW_JOB_RING == 256 &&
               HW_SOLID_WORDS == 11 && HW_JOB_ALT_SRCA_WORD == 22 && HW_JOB_AVG_WORD == 23 &&
               sizeof(hw_steal_snap_t) == 52 && HW_STEAL_SNAPS == 64 && HW_SPLIT_MIN_Q == 96 &&
               HW_MAX_DEF_FLAT_JOBS == 4 && CMDBUF_S_CAP == HW_ASM_S_CAP, "hw_asm_flatsub: ring layout");
_Static_assert(offsetof(hw_sub_flat_info_t, q_count) == 4 && offsetof(hw_sub_flat_info_t, lod1_q_first) == 8 &&
               offsetof(hw_sub_flat_info_t, lod1_v_count) == 14 && sizeof(saturn_flat_vert_t) == 4 &&
               sizeof(saturn_flat_quad_idx_t) == 8 && sizeof(saturn_flat_bbox_t) == 8 &&
               offsetof(sector_t, floorpic) == 8 && offsetof(sector_t, ceilingpic) == 10 &&
               sizeof(numflats) == 2 && sizeof(*flattranslation) == 1, "hw_asm_flatsub: data layout");
static void HW_SubmitFlatJob_Fallback(int sub_idx, int subnum, sector_t *sec, int flags);
/* [0] baked q_count ptr [1] sub flat info [2] sec cache [3] C fallback
 * [4] quv ptr [5] subflags ptr [6] bboxes ptr [7] cam_x [8] cam_y
 * [9] flattranslation ptr [10] numflats [11] sub_chunk ptr [12] frame jobs
 * [13] sky visible [14] def count [15] master flat q [16] chunks ptr
 * [17] def alt pack [18] def warp bits [19] lod saved [20] lod1 subs
 * [21] lod0 subs [22] job tail [23] ring base (asm ORs 0x20000000)
 * [24] ring maxdepth [25] ring waits [26] verts ptr [27] quads ptr
 * [28] vfrac ptr [29] slave dirty [30] first job [31] aperture
 * [32] solid count [33] solid summary [34] solid mask [35] solid any
 * [36] steal snaps [37] HW_CacheFlatSectorInfo [38] HW_FlatAltPack */
const void *const hw_asm_flatsub_ctx[39] = {
    &saturn_baked_flat_q_count, hw_wram_h_sub_flat_info, (const void *)&hw_fc, (const void *)HW_SubmitFlatJob_Fallback,
    &saturn_baked_flat_quv, &saturn_baked_flat_subflags, &saturn_baked_flat_bboxes, &hw_cam_x,
    &hw_cam_y, &flattranslation, &numflats, &saturn_baked_flat_sub_chunk,
    &hw_frame_flat_jobs, &saturn_hw_sky_visible, &hw_def_flat_count, &saturn_master_flat_q,
    &saturn_baked_flat_chunks, &hw_def_alt_pack, &hw_def_warp_bits, &saturn_hw_flat_lod_saved_quads,
    &saturn_hw_flat_lod1_subs, &saturn_hw_flat_lod0_subs, &hw_master_job_tail,
#if HW_IPC_IN_WRAM_L
    (const void *)SATURN_WRAM_L_IPC_UNCACHED,
#else
    &hw_slave_ipc_hwram,
#endif
    &saturn_hw_ring_maxdepth, &saturn_hw_ring_waits, &saturn_baked_flat_verts, &saturn_baked_flat_quads,
    &saturn_baked_flat_vfrac, &hw_slave_dirty_words, &hw_first_flat_job, &hw_aperture_state,
    &hw_solid_count, &hw_solid_summary, hw_solid_mask, &hw_solid_any,
    hw_steal_snap, (const void *)HW_CacheFlatSectorInfo, (const void *)HW_FlatAltPack
};
#if HW_ASM_CHECK
/* [0] calls [1] mismatches [2] first differing byte [3] subnum
 * [4] asm byte [5] C byte [6] fallbacks (C both times, not compared) */
static volatile uint32_t hw_asm_chk_flatsub[8];
static int hw_flatsub_fell_back;
static void HW_SubmitFlatJob_Fallback(int sub_idx, int subnum, sector_t *sec, int flags)
{
    hw_flatsub_fell_back = 1;
    HW_SubmitSlaveFlatJob(sub_idx, subnum, sec, flags);
}
typedef struct {
    hw_flat_sec_cache_t fc;
    hw_flat_sec_cache_t *fcp;
    hw_steal_snap_t snap;
    uint32_t job[24];
    uint32_t lod_saved, lod1, lod0, def_alt, def_warp, tail, dirty, jtail;
    int frame_jobs, first;
} hw_flatsub_snap_t;
static void HW_FlatSubSave(hw_flatsub_snap_t *s, volatile hw_slave_ipc_t *ipc,
                           volatile aliased_uint32_t *job, unsigned int tail)
{
    memset(s, 0, sizeof(*s));
    s->fcp = hw_fc;
    s->fc = *hw_fc;
    s->snap = hw_steal_snap[tail & (HW_STEAL_SNAPS - 1)];
    for (int i = 0; i < 24; i++)
        s->job[i] = job[i];
    s->lod_saved = saturn_hw_flat_lod_saved_quads; s->lod1 = saturn_hw_flat_lod1_subs;
    s->lod0 = saturn_hw_flat_lod0_subs; s->def_alt = hw_def_alt_pack; s->def_warp = hw_def_warp_bits;
    s->tail = hw_master_job_tail; s->dirty = hw_slave_dirty_words; s->jtail = ipc->job_tail;
    s->frame_jobs = hw_frame_flat_jobs; s->first = hw_first_flat_job;
}
static void HW_FlatSubLoad(const hw_flatsub_snap_t *s)
{
    hw_fc = s->fcp;
    *hw_fc = s->fc;
    saturn_hw_flat_lod_saved_quads = s->lod_saved; saturn_hw_flat_lod1_subs = s->lod1;
    saturn_hw_flat_lod0_subs = s->lod0; hw_def_alt_pack = s->def_alt; hw_def_warp_bits = s->def_warp;
    hw_master_job_tail = s->tail; hw_slave_dirty_words = s->dirty;
    hw_frame_flat_jobs = s->frame_jobs; hw_first_flat_job = s->first;
}
static HW_NOINLINE void HW_FlatSubCheck(int sub_idx, int subnum, sector_t *sec, int flags)
{
    static hw_flatsub_snap_t s0, s1, s2;
    static uint32_t scratch_hdr[16] __attribute__((aligned(16)));   /* ring header (job_head @48) */
    static uint32_t scratch_job[24] __attribute__((aligned(16)));
    volatile hw_slave_ipc_t *real = (volatile hw_slave_ipc_t *)HW_SLAVE_BASE_UNCACHED;
    volatile hw_slave_ipc_t *scratch = (volatile hw_slave_ipc_t *)scratch_hdr;
    unsigned int tail0 = hw_master_job_tail;
    volatile aliased_uint32_t *real_job = HW_RING_JOB(real, tail0 & (HW_JOB_RING - 1));
    unsigned int md = saturn_hw_ring_maxdepth, rw = saturn_hw_ring_waits;
    if (hw_sub_flat_big)
    {
        HW_SubmitSlaveFlatJob(sub_idx, subnum, sec, flags);   /* see HW_SubmitFlatJobSel */
        return;
    }
    HW_FlatSubSave(&s0, real, real_job, tail0);
    hw_flatsub_fell_back = 0;
    hw_asm_flatsub(sub_idx, subnum, sec, flags);
    hw_asm_chk_flatsub[0]++;
    if (hw_flatsub_fell_back)
    {
        hw_asm_chk_flatsub[6]++;
        return;
    }
    HW_FlatSubSave(&s1, real, real_job, tail0);
    unsigned int md1 = saturn_hw_ring_maxdepth, rw1 = saturn_hw_ring_waits;
    /* C reference into the scratch ring: same job_head the asm saw is not
     * recoverable (the slave moves it), so give it an empty ring and leave
     * the ring-depth statistics out of the comparison */
    scratch->job_head = tail0;
    scratch->job_tail = s0.jtail;
    HW_FlatSubLoad(&s0);
    saturn_hw_ring_maxdepth = md; saturn_hw_ring_waits = rw;
    for (int i = 0; i < 24; i++)
        scratch_job[i] = s0.job[i];   /* words a job leaves alone keep the slot's old value */
    hw_ring_ipc_c = scratch;
    hw_ring_job_c = (volatile aliased_uint32_t *)scratch_job;
    HW_SubmitSlaveFlatJob(sub_idx, subnum, sec, flags);
    hw_ring_ipc_c = NULL;
    hw_ring_job_c = NULL;
    HW_FlatSubSave(&s2, scratch, (volatile aliased_uint32_t *)scratch_job, tail0);
    s1.jtail -= s0.jtail;       /* compare the job_tail step only */
    s2.jtail -= s0.jtail;
    saturn_hw_ring_maxdepth = md1; saturn_hw_ring_waits = rw1;
    if (s1.tail == tail0)
        return;                 /* no job written (nothing to emit) */
    const uint8_t *a = (const uint8_t *)&s1, *c = (const uint8_t *)&s2;
    for (uint32_t i = 0; i < sizeof(s1); i++)
        if (a[i] != c[i])
        {
            if (hw_asm_chk_flatsub[1]++ == 0)
            {
                hw_asm_chk_flatsub[2] = i;
                hw_asm_chk_flatsub[3] = (uint32_t)subnum;
                hw_asm_chk_flatsub[4] = a[i];
                hw_asm_chk_flatsub[5] = c[i];
            }
            break;
        }
}
#define HW_SUBMIT_FLAT_JOB HW_FlatSubCheck
#else
static void HW_SubmitFlatJob_Fallback(int sub_idx, int subnum, sector_t *sec, int flags)
{
    HW_SubmitSlaveFlatJob(sub_idx, subnum, sec, flags);
}
/* hw_asm_flatsub indexes the static flat-info table; maps with more than
 * HW_MAX_AP_SUBSECTORS subsectors (hw_sub_flat_big) use the C path, which
 * reads HW_SUB_FLAT_INFO (their PU_LEVEL table). 2026-11-21. */
static inline void HW_SubmitFlatJobSel(int sub_idx, int subnum, sector_t *sec, int flags)
{
    if (__builtin_expect(hw_sub_flat_big, 0))
        HW_SubmitSlaveFlatJob(sub_idx, subnum, sec, flags);
    else
        hw_asm_flatsub(sub_idx, subnum, sec, flags);
}
#define HW_SUBMIT_FLAT_JOB HW_SubmitFlatJobSel
#endif
#else
#define HW_SUBMIT_FLAT_JOB HW_SubmitSlaveFlatJob
#if HW_ASM && !defined(SATURN_WIN32) && !defined(HW_SLAVE_TU)
const void *const hw_asm_flatsub_ctx[1] = { 0 };   /* saturn_hw_asm.s references it */
#endif
#endif

#if HW_FLAT_STEAL && !defined(SATURN_WIN32)
/* Frame start (before the first job is submitted): no limit yet. */
static void HW_StealBegin(volatile hw_slave_ipc_t *ipc)
{
    unsigned int first = hw_master_job_tail;
    hw_steal_first = first;
    hw_steal_k = first;
    saturn_hw_steal_jobs = 0;
    ipc->s_stop16  = (uint16_t)(first + HW_STEAL_FAR);
    ipc->m_limit16 = (uint16_t)(first + HW_STEAL_FAR);
}

/* Where the master can put ring job kk's quads: 1 = the wall buffer (its
 * visit has no walls/sprites, so the quads can be the visit's m range),
 * 0 = the master's share of cmd_s, -1 = no room anywhere. */
static int HW_StealPick(volatile hw_slave_ipc_t *ipc, unsigned int kk)
{
    const volatile aliased_uint32_t *jw = (const volatile aliased_uint32_t *)&ipc->jobs[kk & (HW_JOB_RING - 1)];
    int need = (int)((jw[2] & 0xFFFFu) << 1) + 8;
    unsigned int vis = jw[8] & 0x0FFFu;
    if (vis < CMDBUF_MAX_VISIT)
    {
        const volatile sub_range_t *r =
            &((const volatile sub_range_t *)((uint32_t)saturn_sub_ranges | SATURN_WRAM_H_UNCACHED))[vis];
        int w2_shared = 0;
#if HW_WALK2 && !defined(SATURN_WIN32)
        /* a shared floor must be in cmd_s: the slave's visit refers to it */
        if (HW_W2_SHARE[0] != 0 && HW_W2_SHARE[1] < (320 >> 5))
        {
            unsigned sn = r->subnum;
            w2_shared = sn < 2048u && (HW_W2_U8(hw_w2_pred)[sn >> 3] & (1u << (sn & 7)));
        }
#endif
        if (!w2_shared && r->m_count == 0 && (int)saturn_cmd_m_count + need < CMDBUF_M_CAP)
            return 1;
    }
    if (saturn_master_flat_q + need < CMDBUF_S_CAP)
        return 0;
    return -1;
}

/* Master runs ring job kk itself, with the full solid mask it had at submit. */
static HW_NOINLINE void HW_StealRun(volatile hw_slave_ipc_t *ipc, unsigned int kk)
{
    int pick = HW_StealPick(ipc, kk);
    if (pick < 0)
        pick = 0;   /* an orphan from HW_StealFinish must still be drawn: the
                     * job's own qcap checks bound it, as before */
    hw_steal_to_m = pick;
    hw_flat_job_t job __attribute__((aligned(16)));
    const volatile aliased_uint32_t *src =
        (const volatile aliased_uint32_t *)&ipc->jobs[kk & (HW_JOB_RING - 1)];
    aliased_uint32_t *dst = (aliased_uint32_t *)&job;
    for (int i = 0; i < (int)(sizeof(job) / 4); i++)
        dst[i] = src[i];
    const hw_steal_snap_t *sn = &hw_steal_snap[kk & (HW_STEAL_SNAPS - 1)];
    dst[3] &= ~2u;                 /* never the slave's frame-latch flag */
    dst[9]  = sn->summary;
    dst[10] = sn->count_any;       /* master path: words in solid_any are complete */
    for (int w = 0; w < HW_SOLID_WORDS; w++)
        dst[11 + w] = sn->solid[w];
    HW_Master_ProcessJob(ipc, &job);
    hw_steal_to_m = 0;
}

/* After the walk: take jobs from the back until we meet the slave. Each
 * side publishes its claim before reading the other's, so at most one of
 * them takes a job; a job both gave up is run in HW_StealFinish. */
/* stats, cumulative: why the steal loop stopped [first job, no snapshot,
 * slave already done, master queue full, claim conflict], and jobs left
 * to the slave when the master arrived (sum) / frames */
volatile unsigned int saturn_hw_steal_why[8];
volatile unsigned int saturn_hw_steal_refused, saturn_hw_steal_refused_mq;
static HW_NOINLINE void HW_StealFlatJobs(volatile hw_slave_ipc_t *ipc)
{
    unsigned int tail = hw_master_job_tail;
    unsigned int k = tail;
    saturn_hw_steal_why[5] += tail - ipc->job_head;
    saturn_hw_steal_why[6]++;
    for (;;)
    {
        unsigned int kk = k - 1;
        if ((int)(kk - hw_steal_first) <= 0)          /* never the frame's first job */
        { saturn_hw_steal_why[0]++; break; }
        if ((int)(tail - kk) > HW_STEAL_SNAPS)        /* no snapshot that far back */
        { saturn_hw_steal_why[1]++; break; }
        if ((int)(kk - ipc->job_head) < 0)            /* the slave already did it */
        { saturn_hw_steal_why[2]++; break; }
        uint32_t w2 = ((const volatile aliased_uint32_t *)&ipc->jobs[kk & (HW_JOB_RING - 1)])[2];
        if (HW_StealPick(ipc, kk) < 0)
        {
            saturn_hw_steal_why[3]++;
            /* the refused job: q_count | (chunk != 0) << 16 | one-chunk << 17 | lod1 << 18 */
            uint32_t w3r = ((const volatile aliased_uint32_t *)&ipc->jobs[kk & (HW_JOB_RING - 1)])[3];
            saturn_hw_steal_refused = (w2 & 0xFFFFu) | ((HW_JOB_CHUNK_OF(w3r) != 0) << 16) |
                                      (((w3r & HW_JOB_ONE_CHUNK) != 0) << 17) |
                                      ((((w3r >> 8) & HW_FLAT_USE_LOD1) != 0) << 18);
            saturn_hw_steal_refused_mq = (unsigned int)saturn_master_flat_q;
            break;
        }
        ipc->m_limit16 = (uint16_t)kk;
        if ((int16_t)(ipc->s_claim16 - (uint16_t)kk) >= 0)
        {
            ipc->m_limit16 = (uint16_t)k;             /* slave has it: give it back */
            saturn_hw_steal_why[4]++;
            break;
        }
        saturn_hw_steal_why[7]++;
        HW_W2_SERVE();              /* a split walk's request first (HW_WALK2) */
        HW_StealRun(ipc, kk);
        saturn_hw_steal_jobs++;
        k = kk;
    }
    hw_steal_k = k;
}

/* After the slave has drained (job_head == tail): run any job both sides
 * gave up ([s_stop16, hw_steal_k), at most a job or two). */
static HW_NOINLINE void HW_StealFinish(volatile hw_slave_ipc_t *ipc)
{
    unsigned int k = hw_steal_k;
    uint16_t st = ipc->s_stop16;
    int16_t back = (int16_t)(st - (uint16_t)k);
    if (back < 0 && back > -(int)HW_STEAL_SNAPS)
    {
        for (unsigned int j = k + (unsigned int)(int)back; j != k; j++)
        {
            HW_StealRun(ipc, j);
            saturn_hw_steal_jobs++;
        }
    }
}
#endif

static HW_NOINLINE HW_HOT_O2 void HW_RenderSubsectorBakedFlats(int sub_idx, int subnum, sector_t *sec, int fully_inside)
{
    if (!saturn_baked_flat_q_count)
        return;
    const hw_sub_flat_info_t *fi = &HW_SUB_FLAT_INFO[subnum];
    int q_count = (int)fi->q_count;
    int v_count = (int)fi->v_count;
    if (q_count <= 0 || v_count <= 0)
        return;

    const int w2_flags_in = fully_inside;
    (void)w2_flags_in;
    const fixed_t vz = hw_viewz;
    int allow_sky  = (fully_inside >> 3) & 1;
    int use_lod1   = (fully_inside >> 4) & 1;
    int emit_ceil  = (vz < sec->ceilingheight && ((int16_t)sec->ceilingpic != -1));
    int emit_floor = (vz > sec->floorheight && ((int16_t)sec->floorpic != -1));
    if (SATURN_V2P_SKIP_FLOOR(sec)) emit_floor = 0;
    emit_floor &= (fully_inside >> 2) & 1;
    emit_ceil  &= allow_sky;
    fully_inside &= 19;

    if (!emit_ceil && !emit_floor)
        return;

    int floor_srca = 0, ceil_srca = 0;
    if (emit_floor) { floor_srca = HW_FastFlatSrca(sec->floorpic); if (!floor_srca) emit_floor = 0; }
    if (emit_ceil)  { ceil_srca = HW_FastFlatSrca(sec->ceilingpic); if (!ceil_srca) emit_ceil = 0; }
#ifdef SATURN_WIN32
    {
        extern int hw_dbg_trace;   /* harness -sweep SWEEP_DUMP */
        if (hw_dbg_trace)
            printf("[FLATDBG] ss %d sec %d fpic %d cpic %d floor_srca %d ceil_srca %d emit f%d c%d q %d\n",
                   subnum, (int)(sec - sectors), sec->floorpic, sec->ceilingpic,
                   floor_srca, ceil_srca, emit_floor, emit_ceil, q_count);
    }
#endif
    if (!emit_ceil && !emit_floor) return;

    int v_first, q_first;
    int l_qcount = (int)fi->lod1_q_count;
    int l_vcount = (int)fi->lod1_v_count;
    if (use_lod1 && l_qcount > 0 && l_vcount > 0)
    {
        if (q_count > l_qcount)
            saturn_hw_flat_lod_saved_quads += (unsigned int)(q_count - l_qcount);
        q_first = (int)fi->lod1_q_first;
        q_count = l_qcount;
        v_first = (int)fi->lod1_v_first;
        v_count = l_vcount;
        saturn_hw_flat_lod1_subs++;
    }
    else
    {
        v_first = (int)fi->v_first;
        q_first = (int)fi->q_first;
        saturn_hw_flat_lod0_subs++;
    }

#ifdef HW_WALK2_TU
    if (HW_W2_SHARE[0] != 0 && (unsigned)subnum < 2048u && q_count < HW_SPLIT_MIN_Q)
    {
        const uint8_t bit = (uint8_t)(1u << (subnum & 7));
        HW_W2_U8(hw_w2_svis)[subnum >> 3] |= bit;
        if (HW_W2_U8(hw_w2_pred)[subnum >> 3] & bit)
        {
            int n = HW_W2_SHARE[2];
            if (n < HW_W2_REQ_MAX)
            {
                volatile hw_w2_req_t *rq = &HW_W2_REQ[n];
                rq->visit  = (uint16_t)sub_idx;
                rq->subnum = (uint16_t)subnum;
                rq->flags  = (uint16_t)w2_flags_in;
                rq->want   = (uint16_t)((emit_floor ? 1 : 0) | (emit_ceil ? 2 : 0));
                HW_W2_SHARE[2] = n + 1;
                if (((int16_t)sec->ceilingpic == -1) && allow_sky)
                    saturn_hw_sky_visible = 1;      /* as the job would */
                return;
            }
        }
    }
#endif
    hw_flat_job_t job __attribute__((aligned(16)));
    job.verts = &saturn_baked_flat_verts[v_first];
    job.quads = &saturn_baked_flat_quads[q_first];
    job.v_count = (uint16_t)v_count;
    job.q_count = (uint16_t)q_count;
    job.emit_floor = (uint8_t)emit_floor;
    job.emit_ceil = (uint8_t)emit_ceil;
    job.fully_inside = (uint8_t)fully_inside;
    job.has_sky = (uint8_t)(((int16_t)sec->ceilingpic == -1) && allow_sky);
    job.floor_srca = (uint16_t)floor_srca;
    job.ceil_srca = (uint16_t)ceil_srca;
    job.y_floor_w = HW_DZQ(sec->floorheight, vz);
    job.vfrac = saturn_baked_flat_vfrac ? (saturn_baked_flat_vfrac + v_first) : NULL;
    job.y_ceil_w = HW_DZQ(sec->ceilingheight, vz);
    job.ap_ytop = HW_APERTURE->cur_sub_ytop;
    job.ap_ybot = HW_APERTURE->cur_sub_ybot;
    job.light_and_sub = (uint16_t)((((sec->lightlevel >> 4) & 15) << 12) | (sub_idx & 0x0FFFu));
    job.solid_count = (int16_t)hw_solid_count;
    job.solid_summary = hw_solid_summary;
    job.pad = (int16_t)(uint16_t)hw_solid_any;
    for (int w = 0; w < HW_SOLID_WORDS; w++) job.solid[w] = hw_solid_mask[w];
#if HW_JOB_PAD_WORDS > 0
    for (int p = 0; p < HW_JOB_PAD_WORDS; p++) job.align_pad[p] = 0;
#endif
    {
        int variant = HW_FlatAltVariant(use_lod1 && l_qcount > 0 && l_vcount > 0, subnum);
        if (variant)
            job.align_pad[0] = HW_FlatAltPack(sec, variant, emit_floor, emit_ceil);
    }
    job.align_pad[1] = ((emit_floor ? (uint32_t)Saturn_Vdp1_FlatAvgColor(sec->floorpic) : 0u) << 8)
                     | (emit_ceil ? (uint32_t)Saturn_Vdp1_FlatAvgColor(sec->ceilingpic) : 0u);
    job.align_pad[1] |= HW_WarpJobBits(subnum, use_lod1 && l_qcount > 0 && l_vcount > 0,
                                       sec, emit_floor, emit_ceil);

    volatile hw_slave_ipc_t *ipc = (volatile hw_slave_ipc_t *)HW_SLAVE_BASE_UNCACHED;
    HW_Master_ProcessJob(ipc, &job);
}

