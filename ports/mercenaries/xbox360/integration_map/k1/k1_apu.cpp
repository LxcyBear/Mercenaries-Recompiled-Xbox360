/* K1-RS20: Xbox audio chip (MCPX APU) voice processor for Xbox 360.
 *
 * Adapted from the PC backend's src/apu, itself derived from xemu:
 *   Copyright (c) 2012 espes
 *   Copyright (c) 2018-2019 Jannik Vogel
 *   Copyright (c) 2019-2021 Matt Borgerson
 * LGPL v2 or later.
 *
 * Voices, envelopes, stream lists, notifiers and interrupts follow the
 * hardware model. Not modelled: the effects DSP programs (reverb) and the 3D
 * head filter; 3D voices use the title's own speaker volumes. While an idle
 * voice waits for the title's interrupt routine the other voices keep playing.
 * Guest RAM holds little-endian bytes.
 */
#include "translated_runtime.h"
#include <xaudio2.h>
#include <math.h>
#pragma comment(lib, "xaudio2.lib")

#define SLICE 32
#define R(o) s_reg[(o) >> 2]
enum { ISTS = 0x1000, IEN = 0x1004, FECTL = 0x1100, FECV = 0x1110, FEAV = 0x1118, FENADDR = 0x115C,
       FEDECMETH = 0x1300, FEDECPARAM = 0x1304, FEMEMADDR = 0x1324, FEMEMDATA = 0x1334, FETFORCE1 = 0x1504,
       SECTL = 0x2000, XGSCNT = 0x200C, VPVADDR = 0x202C, VPSGEADDR = 0x2030, VPSSLADDR = 0x2034 };
/* voice structure words */
enum { V_VBIN = 0, V_FMT = 4, V_ENV0 = 8, V_ENVA = 0xC, V_ENV1 = 0x10, V_ENVF = 0x14, V_MISC = 0x18, V_HRTF = 0x1C,
       V_BASE = 0x20, V_LOOP = 0x24, V_COUNT = 0x34, V_STATE = 0x54, V_POS = 0x58, V_END = 0x5C, V_VOLA = 0x60,
       V_VOLB = 0x64, V_VOLC = 0x68, V_LFO = 0x6C, V_FCA = 0x74, V_FCB = 0x78, V_LINK = 0x7C };
#define ACTIVE (1u << 21)
#define PAUSED (1u << 18)
static const uint32_t s_top[3] = { 0x2054, 0x2060, 0x206C };

struct Voice
{
    uint32_t base[2]; uint8_t count[2]; int list, seg;
    float buf[SLICE][2]; int have, at;
    float frac, last[2], cur[2], low[2], band[2];
    int16_t pitch; float step;
    uint32_t fc[2]; float f[2], q[2], gain[2];
};
static uint32_t s_reg[0x20000 / 4];
static Voice s_voice[256];
static uint32_t s_locked[8], s_sslPage, s_inSge, s_outSge;
static uint8_t s_headroom[32], s_headroom3d, s_submix3d[4];
static float s_att[4096];
static float s_mix[32][SLICE];
static CRITICAL_SECTION s_lock;
static volatile LONG s_ready;
static volatile uint32_t s_irq, s_slices;
static uint32_t s_on, s_off, s_traps, s_lists, s_playing, s_submits, s_drops, s_bad, s_peak;
static HANDLE s_thread;

static __forceinline uint8_t *ram(uint32_t a) { return g_ram + (a & 0x03FFFFFFu); }
static __forceinline uint32_t rd(uint32_t a) { return __loadwordbytereverse(0, ram(a & ~3u)); }
static __forceinline void wr(uint32_t a, uint32_t v) { __storewordbytereverse(v, 0, ram(a & ~3u)); }
static __forceinline uint32_t vat(uint32_t v, uint32_t o) { return R(VPVADDR) + v * 0x80u + o; }
static __forceinline uint32_t vget(uint32_t v, uint32_t o) { return rd(vat(v, o)); }
static __forceinline void vset(uint32_t v, uint32_t o, uint32_t mask, uint32_t bits)
{
    const uint32_t a = vat(v, o);
    wr(a, (rd(a) & ~mask) | (bits & mask));
}

static void setup(void)
{
    int i;
    if (s_ready == 2) return;
    if (InterlockedCompareExchange(&s_ready, 1, 0) != 0) { while (s_ready != 2) Sleep(0); return; }
    InitializeCriticalSectionAndSpinCount(&s_lock, 4000);  /* held for one voice at most: spin, do not sleep */
    for (i = 0; i < 4095; ++i) s_att[i] = powf(10.0f, i / (64.0f * -20.0f));
    s_att[4095] = 0.0f;
    InterlockedExchange(&s_ready, 2);
}
void k1apu_lock(void) { setup(); EnterCriticalSection(&s_lock); }
void k1apu_unlock(void) { LeaveCriticalSection(&s_lock); }
int k1apu_irq(void) { return s_irq != 0u; }

static void update_irq(void)
{
    if ((R(FECTL) & 0xE0u) == 0xE0u) R(ISTS) |= 0x10u;
    if ((R(IEN) & 1u) && (R(ISTS) & ~1u & R(IEN))) { R(ISTS) |= 1u; s_irq = 1u; }
    else { R(ISTS) &= ~1u; s_irq = 0u; }
}

static void notify(uint32_t v, int which)
{
    uint8_t *p = ram(R(FENADDR) + 16u * (2u + v * 4u + which));
    p[15] = 1u; p[14] = 1u;
    R(ISTS) |= 0x60u;
    ++s_lists;
    update_irq();
}

static void voice_off(uint32_t v)
{
    vset(v, V_STATE, ACTIVE, 0u);
    ++s_off;
    notify(v, (vget(v, V_FMT) & (1u << 24)) ? s_voice[v].list : 0);
}

static void trap_idle(uint32_t v)
{
    if (!(R(FETFORCE1) & 0x8000u) || (R(FECTL) & 0xE0u) == 0xE0u) return;
    R(FEDECMETH) = 0x8000u; R(FEDECPARAM) = v;
    R(FECTL) = (R(FECTL) & ~0xFE0u) | 0xFE0u;
    ++s_traps;
    update_irq();
}

static uint32_t envelope_start(uint32_t state, uint32_t delay, uint32_t hold)
{
    return state == 1u ? ((delay >> 12) & 0xFFFu) * 16u : state == 3u ? ((hold >> 12) & 0xFFFu) * 16u : 0u;
}

static void method(uint32_t m, uint32_t x)
{
    const uint32_t cur = R(FECV) & 0xFFu;
    uint32_t v = x & 0xFFFFu, a, b;
    if ((R(FECTL) & 0xE0u) != 0xE0u) { R(FEDECMETH) = m; R(FEDECPARAM) = x; }
    switch (m)
    {
    case 0x2FC: if (x & 1u) s_locked[cur >> 5] |= 1u << (cur & 31u); else s_locked[cur >> 5] &= ~(1u << (cur & 31u)); return;
    case 0x120: R(FEAV) = x; return;
    case 0x124:                                            /* voice on */
    {
        Voice *s;
        if (v > 255u) { ++s_bad; return; }
        s = &s_voice[v];
        a = (R(FEAV) >> 16) & 3u;
        if (a)
        {
            vset(v, V_LINK, 0xFFFFu, R(s_top[a - 1u]));
            R(s_top[a - 1u]) = v;
        }
        else
        {
            b = R(FEAV) & 0xFFFFu;
            if (b > 255u) { ++s_bad; return; }
            vset(v, V_LINK, 0xFFFFu, vget(b, V_LINK));
            vset(b, V_LINK, 0xFFFFu, v);
        }
        vset(v, V_POS, 0xFFFFFFu, 0u);
        s->seg = s->list = 0;
        s->have = s->at = 0; s->frac = 1.0f;
        s->last[0] = s->last[1] = s->cur[0] = s->cur[1] = 0.0f;
        s->low[0] = s->low[1] = s->band[0] = s->band[1] = 0.0f;
        a = x >> 28; b = (x >> 24) & 15u;
        vset(v, V_COUNT, 0xFFFFu, envelope_start(a, vget(v, V_ENV0), vget(v, V_ENVA)));
        vset(v, V_COUNT, 0xFFFF0000u, envelope_start(b, vget(v, V_ENV1), vget(v, V_ENVF)) << 16);
        vset(v, V_STATE, 0xFF000000u | ACTIVE, (a << 28) | (b << 24) | ACTIVE);
        ++s_on;
        return;
    }
    case 0x12C:                                            /* voice release */
        if (v > 255u) { ++s_bad; return; }
        vset(v, V_COUNT, 0xFFFFFFFFu, ((vget(v, V_LFO) & 0xFFFu) * 16u) | ((vget(v, V_MISC) & 0xFFFu) << 20));
        vset(v, V_STATE, 0xFF000000u, 0x66000000u);
        return;
    case 0x128: if (v > 255u) { ++s_bad; return; } voice_off(v); return;
    case 0x140: if (v > 255u) { ++s_bad; return; } vset(v, V_STATE, PAUSED, (x & (1u << 18)) ? PAUSED : 0u); return;
    case 0x160: case 0x180: case 0x18C: return;
    case 0x2F8: R(FECV) = x; return;
    case 0x300: a = V_VBIN; break;
    case 0x304: a = V_FMT; break;
    case 0x308: a = V_ENV0; break;
    case 0x30C: a = V_ENVA; break;
    case 0x310: a = V_ENV1; break;
    case 0x314: a = V_ENVF; break;
    case 0x318: a = V_MISC; break;
    case 0x31C: vset(cur, V_HRTF, 0xFFFFu, x); return;
    case 0x320: s_voice[cur].base[0] = x >> 8; s_voice[cur].count[0] = (uint8_t)x; return;
    case 0x35C: s_voice[cur].base[1] = x >> 8; s_voice[cur].count[1] = (uint8_t)x; return;
    case 0x360: a = V_VOLA; break;
    case 0x364: a = V_VOLB; break;
    case 0x368: a = V_VOLC; break;
    case 0x36C: a = V_LFO; break;
    case 0x374: a = V_FCA; break;
    case 0x378: a = V_FCB; break;
    case 0x37C: vset(cur, V_LINK, 0xFFFF0000u, x); return;
    case 0x3A0: vset(cur, V_BASE, 0xFFFFFFu, x); return;
    case 0x3A4: vset(cur, V_LOOP, 0xFFFFFFu, x); return;
    case 0x3D8: vset(cur, V_POS, 0xFFFFFFu, x); return;
    case 0x3DC: vset(cur, V_END, 0xFFFFFFu, x); return;
    case 0x190: s_sslPage = x; return;
    case 0x2C0: for (a = 0u; a < 4u; ++a) s_submix3d[a] = (uint8_t)((x >> (a * 8u)) & 31u); return;
    case 0x280: s_headroom3d = (uint8_t)(x & 7u); return;
    case 0x804: s_inSge = x; return;
    case 0x808: wr(R(VPSGEADDR) + s_inSge * 8u, x & 0xFFFFF000u); return;
    case 0x1800: s_outSge = x; return;
    case 0x1808: wr(R(VPSGEADDR) + s_outSge * 8u, x & 0xFFFFF000u); return;
    default:
        if (m >= 0x600u && m < 0x804u) wr(R(VPSSLADDR) + s_sslPage * 8u + (m - 0x600u), x);
        else if (m >= 0x200u && m < 0x280u) s_headroom[(m - 0x200u) >> 2] = (uint8_t)(x & 7u);
        return;                                            /* head filter tables, output buffers */
    }
    wr(vat(cur, a), x);
}

/* Settings of the current voice that the mixer only reads: one aligned word each, so they need no lock.
   Active flags, positions and envelope levels are written by both sides and still take it. */
static __forceinline int setting(uint32_t m, uint32_t x)
{
    const uint32_t cur = R(FECV) & 0xFFu;
    uint32_t a;
    switch (m)
    {
    case 0x2F8: R(FECV) = x; return 1;
    case 0x300: a = V_VBIN; break;
    case 0x304: a = V_FMT; break;
    case 0x308: a = V_ENV0; break;
    case 0x30C: a = V_ENVA; break;
    case 0x310: a = V_ENV1; break;
    case 0x314: a = V_ENVF; break;
    case 0x318: a = V_MISC; break;
    case 0x31C: vset(cur, V_HRTF, 0xFFFFu, x); return 1;
    case 0x360: a = V_VOLA; break;
    case 0x364: a = V_VOLB; break;
    case 0x368: a = V_VOLC; break;
    case 0x36C: a = V_LFO; break;
    case 0x374: a = V_FCA; break;
    case 0x378: a = V_FCB; break;
    case 0x160: case 0x180: case 0x18C: return 1;
    default: return 0;
    }
    wr(vat(cur, a), x);
    return 1;
}

static DWORD WINAPI audio_thread(LPVOID);

int k1apu_owns(uint32_t address) { return address - 0xFE800000u < 0x30000u; }

uint32_t k1apu_read(uint32_t address, uint32_t width)
{
    const uint32_t o = address - 0xFE800000u, w = o & ~3u;
    uint32_t v;
    setup();
    if (o >= 0x20000u) v = w == 0x20010u ? 0x80u : 0u;     /* the command queue is always empty */
    else if (w == XGSCNT) v = s_slices * SLICE;
    else v = R(w);
    v >>= (o & 3u) * 8u;
    return width == 1u ? v & 0xFFu : width == 2u ? v & 0xFFFFu : v;
}

void k1apu_write(uint32_t address, uint32_t value, uint32_t width)
{
    const uint32_t o = address - 0xFE800000u, w = o & ~3u, shift = (o & 3u) * 8u;
    if (o - 0x20400u < 0x200u && width == 4u && (R(FECTL) & 0xE0u) == 0xE0u) return;    /* head filter tables: not modelled, nothing keeps them */
    const uint32_t mask = (width == 1u ? 0xFFu : width == 2u ? 0xFFFFu : 0xFFFFFFFFu) << shift;
    /* while the chip is trapped the last command must stay readable, which only the locked path handles */
    if (o - 0x20000u < 0x400u && width == 4u && s_ready == 2 && setting(o - 0x20000u, value)) return;
    k1apu_lock();
    value = (value << shift) & mask;
    if (o >= 0x20000u) { if (width == 4u) method(o - 0x20000u, value); else ++s_bad; }
    else if (w == ISTS) { R(ISTS) &= ~value; update_irq(); }
    else
    {
        R(w) = (R(w) & ~mask) | value;
        if (w == FEMEMDATA) wr(R(FEMEMADDR), R(w));
        else if (w == IEN || w == FECTL) update_irq();
        else if (w == SECTL && (value & 0x18u) && !s_thread)
        {
            s_thread = CreateThread(NULL, 65536, audio_thread, NULL, CREATE_SUSPENDED, NULL);
            if (s_thread)
            {
                XSetThreadProcessor(s_thread, 5);
                SetThreadPriority(s_thread, THREAD_PRIORITY_HIGHEST);
                ResumeThread(s_thread);
            }
        }
    }
    k1apu_unlock();
}

/* One 32-sample step of an envelope. shift selects its state/count fields. */
static float envelope(uint32_t v, uint32_t delays, uint32_t holds, uint32_t release, uint32_t level, int amplitude)
{
    const uint32_t cs = amplitude ? 0u : 16u, ss = amplitude ? 28u : 24u;
    uint32_t st = (vget(v, V_STATE) >> ss) & 15u, n = (vget(v, V_COUNT) >> cs) & 0xFFFFu, next = st, lvl;
    float value = 0.0f;
    switch (st)
    {
    case 0: n = 0u; lvl = 0xFFu; value = 1.0f; break;
    case 1: lvl = 0u; if (!n) next = 2u; else --n; break;
    case 2:
    {
        const uint32_t rate = (vget(v, delays) & 0xFFFu) * 16u;
        value = !rate || n > rate ? 1.0f : n / (float)rate;
        lvl = (uint32_t)(value * 255.0f);
        if (n == rate) { next = 3u; n = ((vget(v, holds) >> 12) & 0xFFFu) * 16u; }
        else ++n;
        break;
    }
    case 3:
        lvl = 0xFFu; value = 1.0f;
        if (!n) { next = 4u; n = (vget(v, holds) & 0xFFFu) * 16u; }
        else --n;
        break;
    case 4:
    {
        const uint32_t e = vget(v, holds), rate = e & 0xFFFu, sustain = e >> 24;
        value = rate ? 255.0f * powf(0.99988799f, (float)((int)(rate * 16u) - (int)n) * 4096.0f / rate) : 0.0f;
        lvl = (uint32_t)(value > 255.0f ? 255.0f : value);
        if (value <= sustain + 0.2f || value > 255.0f) next = 5u; else --n;
        value /= 255.0f;
        break;
    }
    case 5: n = 0u; lvl = vget(v, holds) >> 24; value = lvl / 255.0f; break;
    case 6:
    {
        const uint32_t rate = vget(v, release) & 0xFFFu;
        lvl = vget(v, level) >> 24;
        if (!rate) n = 0u;
        if (!n) next = 7u;
        else
        {
            float pos = 1.0f - n / (rate * 16.0f);
            if (pos < 0.0f) pos = 0.0f;
            value = expf(-6.91f * pos) * lvl / 255.0f;
            --n;
        }
        break;
    }
    case 7: if (amplitude) voice_off(v); return 0.0f;
    default: ++s_bad; return 0.0f;
    }
    vset(v, V_COUNT, 0xFFFFu << cs, n << cs);
    vset(v, level, 0xFF000000u, lvl << 24);
    if (next != st) vset(v, V_STATE, 15u << ss, next << ss);
    return value < 0.0f ? 0.0f : value > 1.0f ? 1.0f : value;
}

static const uint16_t s_steps[89] = {
    7,8,9,10,11,12,13,14,16,17,19,21,23,25,28,31,34,37,41,45,50,55,60,66,73,80,88,97,107,118,130,143,
    157,173,190,209,230,253,279,307,337,371,408,449,494,544,598,658,724,796,876,963,1060,1166,1282,1411,
    1552,1707,1878,2066,2272,2499,2749,3024,3327,3660,4026,4428,4871,5358,5894,6484,7132,7845,8630,9493,
    10442,11487,12635,13899,15289,16818,18500,20350,22385,24623,27086,29794,32767 };
static const int s_moves[8] = { -1, -1, -1, -1, 2, 4, 6, 8 };

static void adpcm(int16_t *out, const uint8_t *in, int channels)
{
    int c, g, i, value[2], index[2];
    memset(out, 0, 65u * 2u * sizeof(*out));
    for (c = 0; c < channels; ++c, in += 4)
    {
        out[c] = (int16_t)(in[0] | (in[1] << 8));
        value[c] = out[c]; index[c] = in[2];
        if (index[c] > 88 || in[3]) return;
    }
    for (g = 0; g < 8; ++g)
        for (c = 0; c < channels; ++c)
            for (i = 0; i < 8; ++i)
            {
                const int code = (i & 1) ? *in >> 4 : *in & 15, step = s_steps[index[c]];
                int d = step >> 3;
                if (i & 1) ++in;
                if (code & 1) d += step >> 2;
                if (code & 2) d += step >> 1;
                if (code & 4) d += step;
                value[c] += (code & 8) ? -d : d;
                index[c] += s_moves[code & 7];
                if (index[c] < 0) index[c] = 0; else if (index[c] > 88) index[c] = 88;
                if (value[c] < -32768) value[c] = -32768; else if (value[c] > 32767) value[c] = 32767;
                out[(1 + g * 8 + i) * channels + c] = (int16_t)value[c];
            }
}

static __forceinline uint32_t paged(uint32_t linear) { return rd(R(VPSGEADDR) + (linear >> 12) * 8u) + (linear & 0xFFFu); }

/* Read up to n samples; -1 when the voice has nothing to give. */
static int fetch(uint32_t v, float (*out)[2], int n)
{
    static const uint32_t widths[4] = { 1u, 2u, 0u, 4u };
    Voice *s = &s_voice[v];
    const uint32_t fmt = vget(v, V_FMT);
    const uint32_t stereo = (fmt >> 27) & 1u, channels = stereo + 1u, stream = fmt & (1u << 24);
    uint32_t container = fmt >> 30, size = (fmt >> 28) & 3u, unit, at = vget(v, V_POS) & 0xFFFFFFu;
    uint32_t end = vget(v, V_END) & 0xFFFFFFu, base = vget(v, V_BASE) & 0xFFFFFFu, c;
    int got = 0, block = -1;
    uint32_t packed[18];
    int16_t pcm[65 * 2];

    vset(v, V_STATE, 1u << 20, 0u);
    if (stream)
    {
        const uint32_t keep = fmt & (1u << 23);
        uint32_t entry, length;
        if (!keep && (vget(v, V_STATE) >> 28) < 6u) { voice_off(v); return -1; }
        if (!s->count[s->list])
        {
            vset(v, V_POS, 0xFFFFFFu, 0u);
            s->seg = 0;
            if (!keep) { s->list = 0; voice_off(v); }
            else notify(v, s->list);
            return -1;
        }
        entry = R(VPSSLADDR) + (s->base[s->list] + s->seg) * 8u;
        base = rd(entry); length = rd(entry + 4u);
        if (!base || !(length & 0xFFFFu)) { ++s_bad; return -1; }
        container = (length >> 16) & 3u;
        end = (length & 0xFFFFu) - 1u;
    }
    unit = (container == 2u ? 36u : widths[container]) * (((fmt >> 16) & 31u) + 1u);
    for (; got < n && at <= end; ++got, ++at)
    {
        if (container == 2u)
        {
            const uint32_t in = at & 63u;
            if (block != (int)(at >> 6))
            {
                uint32_t from = base + (at >> 6) * unit, i;
                block = (int)(at >> 6);
                for (i = 0u; i < 9u * channels; ++i, from += 4u)
                    memcpy(&packed[i], ram(stream ? from : paged(from)), 4u);
                adpcm(pcm, (const uint8_t *)packed, (int)channels);
            }
            out[got][0] = pcm[in * channels] / 32768.0f;
            out[got][1] = pcm[in * channels + stereo] / 32768.0f;
            continue;
        }
        {
            uint32_t from = base + at * unit;
            if (!stream) from = paged(from);
            for (c = 0u; c < channels; ++c, from += widths[container])
            {
                const uint8_t *p = ram(from);
                switch (size)
                {
                case 0: out[got][c] = ((int)p[0] - 128) / 128.0f; break;
                case 1: out[got][c] = (int16_t)(p[0] | (p[1] << 8)) / 32768.0f; break;
                case 2: out[got][c] = (float)((int32_t)(__loadwordbytereverse(0, (void *)p) << 8) / 2147483648.0); break;
                default: out[got][c] = (float)((int32_t)__loadwordbytereverse(0, (void *)p) / 2147483648.0); break;
                }
            }
            if (!stereo) out[got][1] = out[got][0];
        }
    }
    if (at >= end)
    {
        if (stream)
        {
            at = 0u;
            if (++s->seg >= (int)s->count[s->list])
            {
                const int done = s->list;
                s->list = done ^ 1; s->seg = 0;
                notify(v, done);
            }
        }
        else if (fmt & (1u << 25)) at = vget(v, V_LOOP) & 0xFFFFFFu;
        else { at = end; voice_off(v); }
    }
    vset(v, V_POS, 0xFFFFFFu, at);
    return got;
}

static void refill(uint32_t v)
{
    Voice *s = &s_voice[v];
    int n = 0, tries = 0;
    while (n < SLICE && ++tries < 64 && (vget(v, V_STATE) & ACTIVE))
    {
        const int got = fetch(v, &s->buf[n], SLICE - n);
        if (got < 0) break;
        n += got;
    }
    if (n < SLICE) memset(s->buf[n], 0, (SLICE - n) * sizeof(s->buf[0]));
    s->have = SLICE; s->at = 0;
}

static void play(uint32_t v)
{
    Voice *s = &s_voice[v];
    const uint32_t fmt = vget(v, V_FMT), bins = vget(v, V_VBIN), a = vget(v, V_VOLA), b = vget(v, V_VOLB), c = vget(v, V_VOLC);
    const uint32_t stereo = (fmt >> 27) & 1u, filter = (vget(v, V_MISC) >> 16) & 3u;
    float out[SLICE][2], filtered, loud;
    uint32_t bin[8], vol[8], i, k;
    int16_t pitch;

    if (vget(v, V_STATE) & PAUSED) return;
    filtered = envelope(v, V_ENV1, V_ENVF, V_MISC, V_END, 0);
    pitch = (int16_t)(vget(v, V_LINK) >> 16);
    k = vget(v, V_ENV0);
    if (k >> 24) pitch = (int16_t)(pitch + (int)((int8_t)(k >> 24) * 32 * filtered));
    if (s->step == 0.0f || pitch != s->pitch) { s->pitch = pitch; s->step = powf(2.0f, pitch / 4096.0f); }
    loud = envelope(v, V_ENV0, V_ENVA, V_LFO, V_POS, 1);
    if (!(vget(v, V_STATE) & ACTIVE)) return;

    if (fmt & (1u << 21))                                  /* plays back a mix bin */
    {
        const uint32_t from = (fmt >> 16) & 31u;
        for (i = 0u; i < SLICE; ++i) out[i][0] = out[i][1] = s_mix[from][i];
        if (fmt & (1u << 26)) memset(s_mix[from], 0, sizeof(s_mix[from]));
    }
    else
    {
        for (i = 0u; i < SLICE; ++i)
        {
            while (s->frac >= 1.0f)
            {
                if (s->at >= s->have) refill(v);
                s->last[0] = s->cur[0]; s->last[1] = s->cur[1];
                s->cur[0] = s->buf[s->at][0]; s->cur[1] = s->buf[s->at][1];
                ++s->at; s->frac -= 1.0f;
            }
            out[i][0] = s->last[0] + (s->cur[0] - s->last[0]) * s->frac;
            out[i][1] = s->last[1] + (s->cur[1] - s->last[1]) * s->frac;
            s->frac += s->step;
        }
        if (!(vget(v, V_STATE) & ACTIVE)) return;
    }
    ++s_playing;

    if (v < 64u ? filter == 1u : stereo ? filter == 1u : (filter & 1u) != 0u)
        for (k = 0u; k <= stereo; ++k)
        {
            const uint32_t set = vget(v, V_FCA + k * 4u);
            float low = s->low[k], band = s->band[k];
            if (s->fc[k] != set || s->q[k] == 0.0f)
            {
                float f = powf(2.0f, (int16_t)set / 4096.0f), q = (set >> 16) / 32768.0f;
                s->fc[k] = set;
                s->f[k] = f < 0.003906f ? 0.003906f : f > 1.0f ? 1.0f : f;
                s->q[k] = q < 0.079407f ? 0.079407f : q > 1.0f ? 1.0f : q;
                s->gain[k] = sqrtf(s->q[k] / 2.0f + 0.01f);
            }
            for (i = 0u; i < SLICE; ++i)
            {
                band -= band * band * band * 0.001f;
                band += s->f[k] * (s->gain[k] * out[i][k] - low - s->q[k] * band);
                low += s->f[k] * band;
                out[i][k] = low < -1.0f ? -1.0f : low > 1.0f ? 1.0f : low;
            }
            s->low[k] = low; s->band[k] = band;
        }

    bin[0] = bins & 31u; bin[1] = (bins >> 5) & 31u; bin[2] = (bins >> 10) & 31u; bin[3] = (bins >> 16) & 31u;
    bin[4] = (bins >> 21) & 31u; bin[5] = (bins >> 26) & 31u; bin[6] = fmt & 31u; bin[7] = (fmt >> 5) & 31u;
    if (v < 64u) for (i = 0u; i < 4u; ++i) bin[i] = s_submix3d[i];
    vol[0] = (a >> 4) & 0xFFFu; vol[1] = a >> 20; vol[2] = (b >> 4) & 0xFFFu; vol[3] = b >> 20;
    vol[4] = (c >> 4) & 0xFFFu; vol[5] = c >> 20;
    vol[6] = ((c & 15u) << 8) | ((b & 15u) << 4) | (a & 15u);
    vol[7] = (((c >> 16) & 15u) << 8) | (((b >> 16) & 15u) << 4) | ((a >> 16) & 15u);
    for (k = 0u; k < 8u; ++k)
    {
        const float g = loud * s_att[vol[k]] / (float)(1u << (v < 64u && k < 4u ? s_headroom3d : s_headroom[bin[k]]));
        const uint32_t from = stereo ? k & 1u : 0u;
        float *to = s_mix[bin[k]];
        if (g < 0.00001f) continue;
        for (i = 0u; i < SLICE; ++i) to[i] += g * out[i][from];
    }
}

static void slice(void)
{
    uint32_t l, v, n;
    memset(s_mix, 0, sizeof(s_mix));
    s_playing = 0u;
    for (l = 0u; l < 3u; ++l)
    {
        EnterCriticalSection(&s_lock);
        v = R(s_top[l]) & 0xFFFFu;
        LeaveCriticalSection(&s_lock);
        for (n = 0u; v < 256u && n < 256u; ++n)
        {
            uint32_t next;
            EnterCriticalSection(&s_lock);
            R(s_top[l] + 4u) = v;                          /* current voice */
            next = vget(v, V_LINK) & 0xFFFFu;
            R(s_top[l] + 8u) = next;
            if (!(vget(v, V_STATE) & ACTIVE)) trap_idle(v);
            else if (!(s_locked[v >> 5] & (1u << (v & 31u)))) play(v);
            LeaveCriticalSection(&s_lock);
            v = next;
        }
    }
}

#define OUT_FRAMES 1024
#define OUT_BUFFERS 8
static int16_t s_out[OUT_BUFFERS][OUT_FRAMES][2];

static DWORD WINAPI audio_thread(LPVOID unused)
{
    IXAudio2 *engine = NULL;
    IXAudio2MasteringVoice *master = NULL;
    IXAudio2SourceVoice *source = NULL;
    WAVEFORMATEX wf;
    LARGE_INTEGER rate, from, now;
    LONGLONG done = 0;
    uint32_t fill = 0u, which = 0u, i;
    char line[128];
    HRESULT hr;
    (void)unused;
    memset(&wf, 0, sizeof(wf));
    wf.wFormatTag = WAVE_FORMAT_PCM; wf.nChannels = 2; wf.nSamplesPerSec = 48000; wf.wBitsPerSample = 16;
    wf.nBlockAlign = 4; wf.nAvgBytesPerSec = 192000;
    hr = XAudio2Create(&engine, 0, XAUDIO2_DEFAULT_PROCESSOR);
    if (SUCCEEDED(hr)) hr = engine->CreateMasteringVoice(&master);
    if (SUCCEEDED(hr)) hr = engine->CreateSourceVoice(&source, &wf, XAUDIO2_VOICE_NOPITCH | XAUDIO2_VOICE_NOSRC);
    if (SUCCEEDED(hr)) hr = source->Start(0);
    if (FAILED(hr)) source = NULL;                         /* the title still needs a running chip */
    sprintf(line, "K1-RS20 SOUND START: output=%08X", (unsigned)hr);
    trace(line);
    QueryPerformanceFrequency(&rate); QueryPerformanceCounter(&from);
    for (;;)
    {
        LONGLONG want;
        QueryPerformanceCounter(&now);
        want = (now.QuadPart - from.QuadPart) * (48000 / SLICE) / rate.QuadPart;
        if (want - done > 150) { from = now; done = 0; want = 1; }     /* fell 0.1 s behind: skip */
        if (want <= done) { Sleep(1); continue; }
        ++done;
        if (!(R(SECTL) & 0x18u) || (R(FECTL) & 0xE0u) == 0x80u) continue;
        slice();
        ++s_slices;
        for (i = 0u; i < SLICE; ++i)
        {
            const float mid = s_mix[2][i] * 0.707f + s_mix[3][i] * 0.5f;
            float l = s_mix[0][i] + s_mix[4][i] + s_mix[6][i] + s_mix[8][i] + mid;
            float r = s_mix[1][i] + s_mix[5][i] + s_mix[7][i] + s_mix[9][i] + mid;
            int a = (int)(l * 32767.0f), b = (int)(r * 32767.0f);
            if (a > 32767) a = 32767; else if (a < -32768) a = -32768;
            if (b > 32767) b = 32767; else if (b < -32768) b = -32768;
            if ((uint32_t)abs(a) > s_peak) s_peak = (uint32_t)abs(a);
            s_out[which][fill][0] = (int16_t)a; s_out[which][fill][1] = (int16_t)b;
            ++fill;
        }
        if (fill < OUT_FRAMES) continue;
        fill = 0u;
        if (source)
        {
            XAUDIO2_VOICE_STATE state;
            source->GetState(&state);
            if (state.BuffersQueued >= OUT_BUFFERS - 2u) { ++s_drops; continue; }
            {
                XAUDIO2_BUFFER buffer;
                memset(&buffer, 0, sizeof(buffer));
                buffer.AudioBytes = sizeof(s_out[0]); buffer.pAudioData = (const BYTE *)s_out[which];
                if (SUCCEEDED(source->SubmitSourceBuffer(&buffer))) ++s_submits;
            }
        }
        which = (which + 1u) % OUT_BUFFERS;
    }
}

void k1apu_report(void)
{
    char line[320];
    sprintf(line, "K1-RS20 SOUND: slices=%u playing=%u on=%u off=%u notices=%u traps=%u buffers=%u drops=%u peak=%u bad=%u ists=%08X ien=%08X fectl=%08X sectl=%08X",
        s_slices, s_playing, s_on, s_off, s_lists, s_traps, s_submits, s_drops, s_peak, s_bad, R(ISTS), R(IEN), R(FECTL), R(SECTL));
    trace(line);
    s_peak = 0u;
}
