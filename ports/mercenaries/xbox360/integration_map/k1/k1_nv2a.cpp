/* K1-RS18: NV2A register model and push-buffer reader for Xbox 360.
 *
 * Adapted from src/nv2a/nv2a_core.c, itself derived from xemu
 * (Copyright (c) 2012 espes, 2015 Jannik Vogel, 2018-2025 Matt Borgerson),
 * LGPL v2+. Behaviour matches the maintained PC backend. Guest RAM and RAMIN
 * hold little-endian bytes, so every access is byte-reversed on Xenon.
 * This unit parses and counts commands; it does not draw anything yet.
 */
#include "translated_runtime.h"

#define RAMIN_SIZE 0x100000u
#define KELVIN 0x97u
static uint8_t  s_ramin[RAMIN_SIZE];
static uint32_t s_pfifo[0x2000 / 4], s_pvideo[0x400], s_pfb[0x400], s_pgraph[0x2000 / 4];
static uint32_t s_pmcIntr, s_pmcEn, s_pfifoIntr, s_pfifoEn, s_crtcIntr, s_crtcEn;
static volatile uint32_t s_crtcStart;
static uint32_t s_crtcRaster, s_timerIntr, s_timerEn, s_timerNum = 1u, s_timerDen = 1u;
static uint32_t s_dac[0x400], s_pciCommand, s_lutAddr;
static double   s_coreFreq = 16666666.0 * 28.0;
static uint8_t  s_palette[768];
static uint8_t  s_class[8];
static uint32_t s_dmaSemaphore;
uint32_t g_k1nvKelvin[0x2000 / 4];          /* last value of every Kelvin method */
static uint32_t s_methodHits[0x2000 / 4];
uint32_t g_k1nvMethods, g_k1nvDraws, g_k1nvClears, g_k1nvFlips, g_k1nvSubmits;
/* D3D starts the GPU with a jump at physical 0. Guest address 0 holds the FS
 * exception chain here, so the GPU's view of that word is kept apart. */
uint32_t g_k1nvPhysical0;
static uint32_t s_vertexWords, s_blits, s_badCommands, s_otherClass, s_unmapped, s_reported;

static __forceinline uint32_t rd(const uint8_t *p) { return __loadwordbytereverse(0, (void *)p); }
static __forceinline void wr(uint8_t *p, uint32_t v) { __storewordbytereverse(v, 0, p); }

static uint32_t ramht_lookup(uint32_t handle, int *valid)
{
    const uint32_t cfg = s_pfifo[0x210 / 4];
    const uint32_t bits = ((cfg >> 16) & 3u) + 11u;
    const uint32_t base = ((cfg >> 4) & 0x1Fu) << 12;
    uint32_t hash = 0u, h = handle, at, ctx, instance;
    while (h) { hash ^= h & ((1u << bits) - 1u); h >>= bits; }
    hash ^= (s_pfifo[0x1204 / 4] & 0x1Fu) << (bits - 4u);
    at = base + hash * 8u;
    *valid = 0;
    if (hash * 8u >= (2u << bits) || at + 8u > RAMIN_SIZE) return 0u;
    ctx = rd(s_ramin + at + 4u);
    instance = (ctx & 0xFFFFu) << 4;
    *valid = rd(s_ramin + at) == handle && (ctx & 0x80000000u) && instance + 16u <= RAMIN_SIZE;
    return instance;
}

/* Resolve a DMA object to a guest physical base and limit. */
int k1nv_dma(uint32_t instance, uint32_t *base, uint32_t *limit)
{
    uint32_t flags;
    if (instance + 12u > RAMIN_SIZE) return 0;
    flags = rd(s_ramin + instance);
    *limit = rd(s_ramin + instance + 4u);
    *base = ((rd(s_ramin + instance + 8u) & 0xFFFFF000u) | (flags >> 20)) & 0x07FFFFFFu;
    return *base < RAM_SIZE;
}

#ifdef K1_DRAW                              /* RS19: k1_draw.cpp */
void k1dr_method(uint32_t m, uint32_t v);
void k1dr_bulk(uint32_t m, const uint8_t *p, uint32_t n);
void k1dr_report(void);
uint32_t k1nv_scanout(void) { return s_crtcStart; }
#endif

static uint32_t s_wakes, s_traps;
static void kelvin(uint32_t m, uint32_t v)
{
    uint32_t base, limit;
    g_k1nvKelvin[m >> 2] = v;
    switch (m) {
    case 0x0100u:                                                 /* NO_OPERATION with a value traps to D3D's interrupt */
        if (v == 5u) {                                            /* BlockOnFence asked to be woken here */
            const uint32_t d = rd(g_ram + 0x299378u);
            if (d < RAM_SIZE - 0x2000u) { __lwsync(); wr(g_ram + d + 0x1DD0u, 1u); ++s_wakes; }
        } else if (v && s_traps++ < 16u) {
            char line[100];
            sprintf(line, "K1-RS21 GPU TRAP: value=%08X not handled", v);
            trace(line);
        }
        break;
    case 0x01A4u: s_dmaSemaphore = v; break;                      /* CONTEXT_DMA_SEMAPHORE */
    case 0x1D6Cu: s_pgraph[0x19A0 / 4] = v; break;                /* SEMAPHORE_OFFSET */
    case 0x1D70u:                                                 /* SEMAPHORE_RELEASE */
        if (k1nv_dma(s_dmaSemaphore, &base, &limit)) {
            const uint32_t at = base + s_pgraph[0x19A0 / 4];
            if (s_pgraph[0x19A0 / 4] + 4u <= limit && at + 4u <= RAM_SIZE) { __lwsync(); wr(g_ram + at, v); }
        }
        break;
    case 0x1D94u: ++g_k1nvClears; break;
    case 0x17FCu: if (v) ++g_k1nvDraws; break;
    case 0x0130u: ++g_k1nvFlips; break;                           /* FLIP_STALL */
    case 0x1800u: case 0x1808u: case 0x1810u: case 0x1818u: ++s_vertexWords; break;
    }
#ifdef K1_DRAW
    k1dr_method(m, v);
#endif
}

static uint32_t s_lastSub = 8u;                  /* 8: copy again */
static void method(uint32_t sub, uint32_t m, uint32_t v)
{
    int valid;
    ++g_k1nvMethods;
    if (m == 0u) {
        const uint32_t inst = ramht_lookup(v, &valid);
        if (valid) {
            uint32_t i;
            for (i = 0u; i < 4u; ++i)
                s_pgraph[(0x160u + i * 0x20u + sub * 4u) / 4u] = rd(s_ramin + inst + i * 4u);
            s_pgraph[(0x1E0u + sub * 4u) / 4u] = inst;
            s_class[sub] = (uint8_t)rd(s_ramin + inst);
            v = inst;
        }
    } else if (m >= 0x180u && m < 0x200u) {
        const uint32_t inst = ramht_lookup(v, &valid);
        if (valid) v = inst;
    }
    if (s_lastSub != sub || !m) {               /* the engine's view of the bound object */
        uint32_t i;
        for (i = 0u; i < 5u; ++i)
            s_pgraph[(0x14Cu + i * 4u) / 4u] = s_pgraph[(0x160u + i * 0x20u + sub * 4u) / 4u];
        s_lastSub = sub;
    }
    if (s_class[sub] == KELVIN) {
        ++s_methodHits[m >> 2];
        kelvin(m, v);
    } else {
        ++s_otherClass;
        if (s_class[sub] == 0x9Fu && m == 0x308u) ++s_blits;
        if (s_class[sub] == 0x44u && m == 0x310u) s_pgraph[0xB10 / 4] = v;
    }
}

/* The real GPU ran beside the CPU. Once the title is up, commands are read and drawn
 * by a thread on the second core; the title sees GET, the busy bits and the semaphores
 * move just as on the console, and its own Direct3D does the waiting. */
#include <ppcintrinsics.h>
volatile uint32_t g_k1GpuWhere;                  /* 0 idle, 1 command reader, 2 drawing, 3 present */
extern D3DDevice *s_phase6bXenosDevice;
extern uint32_t g_k1drFrames;
static volatile uint32_t s_put, s_sent, s_done, s_asleep;
static HANDLE s_gpuThread, s_gpuWake;
uint32_t g_k1gpuFull;                            /* times the title waited for the GPU to go idle */
static void push_now(uint32_t put);
static __forceinline int gpu_busy(void) { return s_done != s_sent; }

static DWORD WINAPI gpu_thread(LPVOID unused)
{
    uint32_t idle = 0u;
    (void)unused;
    D3DDevice_AcquireThreadOwnership(s_phase6bXenosDevice);
    for (;;) {
        const uint32_t sent = s_sent;
        if (sent != s_done) {
            __lwsync();
            g_k1GpuWhere = 1u;
            push_now(s_put);
            g_k1GpuWhere = 0u;
            __lwsync();
            s_done = sent;
            idle = 0u;
        } else if (++idle < 4000u) {
            YieldProcessor();
        } else {
            s_asleep = 1u;
            __sync();
            if (s_sent == s_done) WaitForSingleObject(s_gpuWake, 1);
            s_asleep = 0u;
        }
    }
}

static void gpu_wait(void)
{
    if (!gpu_busy()) return;
    ++g_k1gpuFull;
    while (gpu_busy()) YieldProcessor();
    __lwsync();
}

static void push(uint32_t put)
{
    if (!s_gpuThread) {
        if (g_k1drFrames < 60u) { g_k1GpuWhere = 1u; push_now(put); g_k1GpuWhere = 0u; return; }
        s_gpuWake = CreateEvent(NULL, FALSE, FALSE, NULL);
        s_gpuThread = CreateThread(NULL, 1024 * 1024, gpu_thread, NULL, CREATE_SUSPENDED, NULL);
        if (!s_gpuThread) { trace("K1-RS21 GPU: thread creation FAILED"); push_now(put); return; }
        XSetThreadProcessor(s_gpuThread, 2);
        D3DDevice_ReleaseThreadOwnership(s_phase6bXenosDevice);
        ResumeThread(s_gpuThread);
        trace("K1-RS21 GPU: running on its own thread");
    }
    __lwsync();
    s_put = put;
    __lwsync();
    ++s_sent;
    __sync();
    if (s_asleep) SetEvent(s_gpuWake);
}

static void push_now(uint32_t put)
{
    uint32_t get = s_pfifo[0x1244 / 4], state = s_pfifo[0x1228 / 4];
    uint32_t subr = s_pfifo[0x124C / 4], base, limit, budget = 1u << 22;
    ++g_k1nvSubmits;
    if (!k1nv_dma((s_pfifo[0x122C / 4] & 0xFFFFu) << 4, &base, &limit) || put >= limit) {
        char line[200];
        if (s_badCommands++ < 16u) {
            sprintf(line, "K1-RS18 GPU BAD DMA: instance=%08X base=%08X limit=%08X get=%08X put=%08X",
                    s_pfifo[0x122C / 4], base, limit, get, put);
            trace(line);
        }
        s_pfifo[0x1244 / 4] = put;
        return;
    }
    while (get != put && budget) {
        uint32_t w, count = (state >> 18) & 0x7FFu;
        --budget;
        if (get + 4u > limit || base + get + 4u > RAM_SIZE) { ++s_badCommands; get = put; break; }
        if (!count) { __lwsync(); *(volatile uint32_t *)&s_pfifo[0x1244 / 4] = get; }   /* everything before this is used up */
        w = base + get == 0u ? g_k1nvPhysical0 : rd(g_ram + base + get);
        get += 4u;
        if (count) {
            const uint32_t m = state & 0x1FFCu, sub = (state >> 13) & 7u;
#ifdef K1_DRAW
            /* Long runs: vertex data, indices and shader constants, taken in one go. */
            if (count > 1u && sub == s_lastSub && s_class[sub] == KELVIN &&
                ((state & 1u) ? (m == 0x1818u || m == 0x1800u) : (m >= 0xB80u && m + count * 4u <= 0xC00u))) {
                uint32_t n = count;
                const uint32_t from = get - 4u;
                if (put > from && (put - from) / 4u < n) n = (put - from) / 4u;
                if (from + n * 4u <= limit && base + from + n * 4u <= RAM_SIZE) {
                    k1dr_bulk(m, g_ram + base + from, n);
                    g_k1nvMethods += n; s_methodHits[m >> 2] += n;
                    if (state & 1u) s_vertexWords += n;
                    else state = (state & ~0x1FFCu) | ((m + n * 4u) & 0x1FFCu);
                    state = (state & ~0x1FFC0000u) | ((count - n) << 18);
                    get = from + n * 4u;
                    continue;
                }
            }
#endif
            if (sub == s_lastSub && s_class[sub] == KELVIN && m >= 0x200u) { ++g_k1nvMethods; ++s_methodHits[m >> 2]; kelvin(m, w); }
            else method(sub, m, w);
            if (!(state & 1u)) state = (state & ~0x1FFCu) | ((m + 4u) & 0x1FFCu);
            state = (state & ~0x1FFC0000u) | ((count - 1u) << 18);
        } else if ((w & 0xE0000003u) == 0x20000000u) {
            s_pfifo[0x12A4 / 4] = get; get = w & 0x1FFFFFFFu;
        } else if ((w & 3u) == 1u) {
            s_pfifo[0x12A4 / 4] = get; get = w & 0xFFFFFFFCu;
        } else if ((w & 3u) == 2u) {
            if (subr & 1u) { ++s_badCommands; get = put; }
            else { subr = get | 1u; get = w & 0xFFFFFFFCu; }
        } else if (w == 0x00020000u) {
            if (!(subr & 1u)) { ++s_badCommands; get = put; }
            else { get = subr & 0xFFFFFFFCu; subr = 0u; }
        } else if ((w & 0xA0030003u) == 0u) {
            state = (w & 0x1FFCu) | (w & 0xE000u) | (w & 0x1FFC0000u) | ((w >> 30) & 1u);
        } else {
            char line[160];
            if (s_badCommands++ < 16u) {
                sprintf(line, "K1-RS18 GPU RESERVED COMMAND: %08X at=%08X put=%08X", w, get - 4u, put);
                trace(line);
            }
            get = put;
        }
    }
    if (get != put) { ++s_badCommands; get = put; }
    s_pfifo[0x1228 / 4] = state;
    s_pfifo[0x124C / 4] = subr;
    __lwsync();
    s_pfifo[0x1244 / 4] = get;
}

static uint64_t timer_clock(void)
{
    LARGE_INTEGER now, freq;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&freq);
    if (!s_timerNum) return 0u;
    return (uint64_t)((double)now.QuadPart / (double)freq.QuadPart * s_coreFreq
                      * (double)s_timerDen / (double)s_timerNum);
}

static uint32_t read_reg(uint32_t a)
{
    if (a < 0x1000u) {
        if (a == 0x000u) return 0x02A000A3u;
        if (a == 0x100u) return s_pmcIntr;
        if (a == 0x140u) return s_pmcEn;
        return 0u;
    }
    if (a < 0x2000u) {
        if (a == 0x1800u) return 0x02A010DEu;
        if (a == 0x1804u) return s_pciCommand;
        if (a == 0x1808u) return 0x030000A1u;
        return 0u;
    }
    if (a < 0x4000u) {
        const uint32_t r = a - 0x2000u;
        if (r == 0x100u) return s_pfifoIntr;
        if (r == 0x140u) return s_pfifoEn;
        if (r == 0x400u || r == 0x1214u) return gpu_busy() ? 0u : 0x10u;            /* queues drained */
        return *(volatile uint32_t *)&s_pfifo[r >> 2];
    }
    if (a >= 0x8000u && a < 0x9000u) return a == 0x8704u ? 0u : s_pvideo[(a - 0x8000u) >> 2];
    if (a >= 0x9000u && a < 0xA000u) {
        switch (a - 0x9000u) {
        case 0x100u: return s_timerIntr;
        case 0x140u: return s_timerEn;
        case 0x200u: return s_timerNum;
        case 0x210u: return s_timerDen;
        case 0x400u: return (uint32_t)(timer_clock() & 0x7FFFFFFu) << 5;
        case 0x410u: return (uint32_t)(timer_clock() >> 27) & 0x1FFFFFFFu;
        }
        return 0u;
    }
    if (a >= 0x100000u && a < 0x101000u) {
        if (a == 0x10020Cu) return RAM_SIZE;
        if (a == 0x100410u) return 0u;
        return s_pfb[(a - 0x100000u) >> 2];
    }
    if (a == 0x400700u) return gpu_busy() ? 1u : 0u;              /* engine status */
    if (a >= 0x400000u && a < 0x402000u) return s_pgraph[(a - 0x400000u) >> 2];
    if (a >= 0x600000u && a < 0x601000u) {
        switch (a - 0x600000u) {
        case 0x100u: return s_crtcIntr;
        case 0x140u: return s_crtcEn;
        case 0x800u: return s_crtcStart;
        case 0x808u: return s_crtcRaster++;
        }
        return 0u;
    }
    if (a >= 0x680000u && a < 0x681000u)
        return a == 0x680514u ? 0xE8000000u : s_dac[(a - 0x680000u) >> 2];
    if (a >= 0x800000u) {
        switch (a & 0xFFFFu) {
        case 0x40u: return s_pfifo[0x1240 / 4];
        case 0x44u: return *(volatile uint32_t *)&s_pfifo[0x1244 / 4];
        case 0x48u: return s_pfifo[0x1248 / 4];
        }
        return 0u;
    }
    ++s_unmapped;
    return 0u;
}

static void write_reg(uint32_t a, uint32_t v)
{
    if (a < 0x1000u) {
        if (a == 0x100u) s_pmcIntr &= ~v;
        else if (a == 0x140u) s_pmcEn = v;
    } else if (a < 0x2000u) {
        if (a == 0x1804u) s_pciCommand = v;
    } else if (a < 0x4000u) {
        const uint32_t r = a - 0x2000u;
        if (r == 0x100u) s_pfifoIntr &= ~v;
        else if (r == 0x140u) s_pfifoEn = v;
        else {
            if (r != 0x1240u) gpu_wait();
            s_pfifo[r >> 2] = v;
            if (r == 0x1240u && (s_pfifo[0x1220 / 4] & 1u)) push(v);  /* DMA_PUT, pusher on */
        }
    } else if (a >= 0x8000u && a < 0x9000u) {
        if (a == 0x8704u) { if (v & 1u) s_pvideo[0x700 / 4] = 0u; }
        else s_pvideo[(a - 0x8000u) >> 2] = v;
    } else if (a >= 0x9000u && a < 0xA000u) {
        switch (a - 0x9000u) {
        case 0x100u: s_timerIntr &= ~v; break;
        case 0x140u: s_timerEn = v; break;
        case 0x200u: s_timerNum = v; break;
        case 0x210u: s_timerDen = v; break;
        }
    } else if (a >= 0x100000u && a < 0x101000u) {
        s_pfb[(a - 0x100000u) >> 2] = v;
    } else if (a >= 0x400000u && a < 0x402000u) {
        if (a == 0x400100u) s_pgraph[0x100 / 4] &= ~v;            /* write one to clear */
        else { gpu_wait(); s_pgraph[(a - 0x400000u) >> 2] = v; s_lastSub = 8u; }
    } else if (a >= 0x600000u && a < 0x601000u) {
        switch (a - 0x600000u) {
        case 0x100u: s_crtcIntr &= ~v; break;
        case 0x140u: s_crtcEn = v; break;
        case 0x800u: s_crtcStart = v & 0x07FFFFFFu; break;
        }
    } else if (a >= 0x680000u && a < 0x681000u) {
        s_dac[(a - 0x680000u) >> 2] = v;
        if (a == 0x680500u)
            s_coreFreq = (v & 0xFFu)
                ? 16666666.0 * (double)((v >> 8) & 0xFFu) / (double)(1u << ((v >> 16) & 7u)) / (double)(v & 0xFFu)
                : 0.0;
    } else if (a >= 0x800000u) {
        switch (a & 0xFFFFu) {
        case 0x40u: s_pfifo[0x1240 / 4] = v; push(v); break;
        case 0x44u: gpu_wait(); s_pfifo[0x1244 / 4] = v; break;
        case 0x48u: s_pfifo[0x1248 / 4] = v; break;
        }
    } else {
        ++s_unmapped;
    }
}

uint32_t k1nv_read(uint32_t address, uint32_t size)
{
    const uint32_t a = address & 0x00FFFFFFu;
    if (a >= 0x700000u && a < 0x800000u && a - 0x700000u + size <= RAMIN_SIZE) {
        uint32_t v = 0u, i;
        for (i = 0u; i < size; ++i) v |= (uint32_t)s_ramin[a - 0x700000u + i] << (i * 8u);
        return v;
    }
    if (a >= 0x681000u && a < 0x682000u) return a == 0x6813C8u ? s_lutAddr / 3u : 0u;
    {
        const uint32_t v = read_reg(a & ~3u) >> ((a & 3u) * 8u);
        return size == 1u ? v & 0xFFu : size == 2u ? v & 0xFFFFu : v;
    }
}

void k1nv_write(uint32_t address, uint32_t v, uint32_t size)
{
    const uint32_t a = address & 0x00FFFFFFu;
    if (a >= 0x700000u && a < 0x800000u && a - 0x700000u + size <= RAMIN_SIZE) {
        uint32_t i;
        gpu_wait();
        for (i = 0u; i < size; ++i) s_ramin[a - 0x700000u + i] = (uint8_t)(v >> (i * 8u));
        return;
    }
    if (a >= 0x681000u && a < 0x682000u) {
        if (a == 0x6813C8u) s_lutAddr = (v & 0xFFu) * 3u;
        else if (a == 0x6813C9u) s_palette[s_lutAddr++ % 768u] = (uint8_t)v;
        return;
    }
    if (size != 4u) {
        const uint32_t shift = (a & 3u) * 8u, mask = (size == 1u ? 0xFFu : 0xFFFFu) << shift;
        v = (read_reg(a & ~3u) & ~mask) | ((v << shift) & mask);
    }
    write_reg(a & ~3u, v);
}

void k1nv_report(void)
{
    char line[320];
    uint32_t i, n = 0u, len;
    sprintf(line, "K1-RS18 GPU: submits=%u methods=%u draws=%u clears=%u flips=%u blits=%u vertex_words=%u other=%u bad=%u unmapped=%u scanout=%08X color=%08X",
            g_k1nvSubmits, g_k1nvMethods, g_k1nvDraws, g_k1nvClears, g_k1nvFlips, s_blits,
            s_vertexWords, s_otherClass, s_badCommands, s_unmapped, s_crtcStart, g_k1nvKelvin[0x210 / 4]);
    trace(line);
    sprintf(line, "K1-RS21 GPU THREAD: sent=%u waited_idle=%u wakes=%u behind=%u", s_sent, g_k1gpuFull, s_wakes, s_sent - s_done);
    trace(line);
#ifdef K1_DRAW
    k1dr_report();
#endif
    if (g_k1nvMethods == s_reported) return;
    s_reported = g_k1nvMethods;
    len = (uint32_t)sprintf(line, "K1-RS18 GPU METHODS:");
    for (i = 0u; i < 0x800u; ++i) {
        if (!s_methodHits[i]) continue;
        len += (uint32_t)sprintf(line + len, " %04X=%u", i * 4u, s_methodHits[i]);
        if (++n % 14u == 0u) { trace(line); len = (uint32_t)sprintf(line, "K1-RS18 GPU METHODS:"); }
    }
    if (n % 14u) trace(line);
}
