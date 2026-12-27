#!/usr/bin/env python3
"""K1-RS18: optimised translated code, live clocks, and the NV2A command reader.

Changes on top of RS17 (no retail function body is altered):
* the shared shard header disabled the optimiser for every TrueTU; enable it,
  keeping precise floating point;
* guest RAM access, block ticks and packed calls get inline fast paths. Every
  fault, reserved page, MMIO address and unknown target still takes the
  original checked path;
* KeTickCount advances, and the D3D vblank counters advance at 60 Hz exactly
  as the PC port does it (ports/mercenaries/src/main.c);
* 0xFDxxxxxx goes to k1_nv2a.cpp instead of per-register fences;
* the block budget becomes a wall-clock limit.
Source only. Output contains lifted game code: keep it in the ignored build folder.
"""
from __future__ import annotations
import hashlib, json, re, shutil, sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[4] / "build/phase6_integration_map"
PARENT = ROOT / "k1_rs17_missing_functions"
OUT = ROOT / "k1_rs18_speed_clock_gpu"
MARK = "K1-RS18-SPEED-CLOCK-GPU-20261226"
TIME_LIMIT_MS = 20 * 60 * 1000

HEADER = r'''
/* ---- K1-RS18 fast paths. Anything unusual falls back to the checked path. */
extern BYTE* g_ram;
extern BYTE s_phase4cVmPageState[];
extern DWORD s_phase6cpCurrentVa;
extern int g_k1TickLeft;
extern DWORD s_traceCount;
typedef void (*k1f_fn)(void);
extern uint32_t g_k1fKey[0x8000];
extern k1f_fn g_k1fFn[0x8000];
void k1rs18_tick_slow(void);
k1f_fn k1rs18_resolve(uint32_t va);
#undef PHASE4C_BUDGET_TICK
#define PHASE4C_BUDGET_TICK(va) do { \
    s_phase6cpCurrentVa = (DWORD)(va); \
    if (--g_k1TickLeft <= 0) k1rs18_tick_slow(); } while (0)
#undef RECOMP_TRACE_FUNC
#define RECOMP_TRACE_FUNC(va) do { \
    if (s_traceCount < TRACE_CAPACITY) trace_func((DWORD)(va)); else ++s_traceCount; } while (0)
static __forceinline BYTE* k1f_ptr(uint32_t a, uint32_t w)
{
    if (a < RAM_SIZE && (a & 0xFFFu) <= 0x1000u - w &&
        s_phase4cVmPageState[a >> PHASE4C_VM_PAGE_SHIFT] != PHASE4C_VM_PAGE_RESERVED)
        return g_ram + a;
    return 0;
}
static __forceinline uint8_t k1f_r8(uint32_t a)
{ BYTE* p = k1f_ptr(a, 1u); return p ? *p : recomp_guest_read8(a); }
static __forceinline uint16_t k1f_r16(uint32_t a)
{ BYTE* p = k1f_ptr(a, 2u); return p ? (uint16_t)__loadshortbytereverse(0, p) : recomp_guest_read16(a); }
static __forceinline uint32_t k1f_r32(uint32_t a)
{ BYTE* p = k1f_ptr(a, 4u); return p ? (uint32_t)__loadwordbytereverse(0, p) : recomp_guest_read32(a); }
static __forceinline void k1f_w8(uint32_t a, uint8_t v)
{ BYTE* p = k1f_ptr(a, 1u); if (p) *p = v; else recomp_guest_write8(a, v); }
static __forceinline void k1f_w16(uint32_t a, uint16_t v)
{ BYTE* p = k1f_ptr(a, 2u); if (p) __storeshortbytereverse(v, 0, p); else recomp_guest_write16(a, v); }
static __forceinline void k1f_w32(uint32_t a, uint32_t v)
{ BYTE* p = k1f_ptr(a, 4u); if (p) __storewordbytereverse(v, 0, p); else recomp_guest_write32(a, v); }
static __forceinline float k1f_rf32(uint32_t a)
{ union { uint32_t u; float f; } x; x.u = k1f_r32(a); return x.f; }
static __forceinline void k1f_wf32(uint32_t a, float v)
{ union { uint32_t u; float f; } x; x.f = v; k1f_w32(a, x.u); }
#undef GUEST_READ8
#undef GUEST_READ16
#undef GUEST_READ32
#undef GUEST_WRITE8
#undef GUEST_WRITE16
#undef GUEST_WRITE32
#undef GUEST_READF32
#undef GUEST_WRITEF32
#define GUEST_READ8(addr)   k1f_r8((uint32_t)(addr))
#define GUEST_READ16(addr)  k1f_r16((uint32_t)(addr))
#define GUEST_READ32(addr)  k1f_r32((uint32_t)(addr))
#define GUEST_WRITE8(addr, value)   k1f_w8((uint32_t)(addr), (uint8_t)(value))
#define GUEST_WRITE16(addr, value)  k1f_w16((uint32_t)(addr), (uint16_t)(value))
#define GUEST_WRITE32(addr, value)  k1f_w32((uint32_t)(addr), (uint32_t)(value))
#define GUEST_READF32(addr) k1f_rf32((uint32_t)(addr))
#define GUEST_WRITEF32(addr, value) k1f_wf32((uint32_t)(addr), (float)(value))
static __forceinline k1f_fn k1f_find(uint32_t va)
{
    const uint32_t i = (va ^ (va >> 15)) & 0x7FFFu;
    return g_k1fKey[i] == va ? g_k1fFn[i] : k1rs18_resolve(va);
}
static __forceinline void k1f_direct(uint32_t va)
{ k1f_fn fn = k1f_find(va); if (fn) fn(); else (phase4c_direct_frontier)(va); }
#define phase4c_direct_frontier(va) k1f_direct(va)
void k1rs18_icall_slow(DWORD caller, uint32_t target, uint32_t savedEsp);
#undef PHASE6DJ_ICALL_SAFE
#define PHASE6DJ_ICALL_SAFE(caller, target_expr, saved_esp_expr) do { \
    const uint32_t k1f_t = (uint32_t)(target_expr); \
    k1f_fn k1f_f = k1f_t < RAM_SIZE ? k1f_find(k1f_t) : 0; \
    if (k1f_f) k1f_f(); \
    else k1rs18_icall_slow((DWORD)(caller), k1f_t, (uint32_t)(saved_esp_expr)); } while (0)
#define phase6bh_pgraph_scoped_read32(a)     GUEST_READ32(a)
#define phase6bh_pgraph_scoped_write32(a, v) GUEST_WRITE32((a), (v))
#define phase6be_pfifo_idle_read32(a)        GUEST_READ32(a)
#define phase6be_pfifo_idle_read8(a)         GUEST_READ8(a)
#define phase6be_pfifo_idle_write32(a, v)    GUEST_WRITE32((a), (v))
#define phase6bf_pgraph_idle700_read32(a)    GUEST_READ32(a)

'''

SUPPORT = r'''
/* ---- K1-RS18 runtime support ---- */
int g_k1TickLeft = 4096;
uint32_t g_k1fKey[0x8000];
recomp_func_t g_k1fFn[0x8000];
extern uint32_t g_k1nvDraws, g_k1nvFlips;
void k1nv_report(void);
static DWORD s_k1StartMs, s_k1LastMs, s_k1ReportMs, s_k1VblankRest, s_k1TickBase;
static int s_k1Live;
#define K1_SAMPLES 64u
static DWORD s_k1SampleVa[K1_SAMPLES], s_k1SampleHits[K1_SAMPLES];

/* Targets whose original dispatch path has behaviour beyond a plain call. */
recomp_func_t k1rs18_resolve(uint32_t va)
{
    recomp_func_t fn;
    const uint32_t i = (va ^ (va >> 15)) & 0x7FFFu;
    if (!s_phase4cCallbackEntered || va == 0x002295D6u || va == 0x0023D550u ||
        va == 0x0010D1A0u || va == 0x0027F2C2u)
        return NULL;
    fn = phase4c_lookup_pack_func(va);
    if (fn) { g_k1fKey[i] = va; g_k1fFn[i] = fn; }
    return fn;
}

void k1rs18_icall_slow(DWORD caller, uint32_t target, uint32_t savedEsp)
{
    PHASE6DJ_ICALL_SAFE(caller, target, savedEsp);
}

/* Runs on the single guest thread, so guest state is only touched here. */
static void k1rs18_clocks(void)
{
    const DWORD now = GetTickCount();
    DWORD elapsed;
    if (!s_k1Live)
    {
        s_k1Live = 1;
        s_k1StartMs = s_k1LastMs = s_k1ReportMs = now;
        s_k1TickBase = recomp_guest_read32(0x0087E020u);
    }
    elapsed = now - s_k1LastMs;
    if (elapsed)
    {
        s_k1LastMs = now;
        recomp_guest_write32(0x0087E020u, s_k1TickBase + (now - s_k1StartMs));
        s_k1VblankRest += elapsed * 60u;
        if (s_k1VblankRest >= 1000u)
        {
            const DWORD steps = s_k1VblankRest / 1000u;
            const DWORD count = recomp_guest_read32(0x00793564u) + steps;
            const DWORD device = recomp_guest_read32(0x00299378u);
            s_k1VblankRest %= 1000u;
            recomp_guest_write32(0x00793564u, count);
            if (device >= 0x00010000u && device <= 0x03FFE214u &&
                (int)(count - recomp_guest_read32(device + 0x1DE8u)) > 0)
                recomp_guest_write32(device + 0x1DE8u, count);
        }
    }
}

static void k1rs18_report(void)
{
    char line[320];
    DWORD i, n, len;
    sprintf(line, "K1-RS18 PROGRESS: seconds=%u ticks=%u va=%08X esp=%08X calls=%u",
        (unsigned)((s_k1LastMs - s_k1StartMs) / 1000u), (unsigned)s_phase4cBlockTicks,
        (unsigned)s_phase6cpCurrentVa, (unsigned)g_esp, (unsigned)s_traceCount);
    trace(line);
    len = (DWORD)sprintf(line, "K1-RS18 HOT:");
    for (n = 0u; n < 8u; ++n)
    {
        DWORD best = 0u;
        for (i = 1u; i < K1_SAMPLES; ++i)
            if (s_k1SampleHits[i] > s_k1SampleHits[best]) best = i;
        if (!s_k1SampleHits[best]) break;
        len += (DWORD)sprintf(line + len, " %08X=%u", (unsigned)s_k1SampleVa[best],
            (unsigned)s_k1SampleHits[best]);
        s_k1SampleHits[best] = 0u;
    }
    trace(line);
    memset(s_k1SampleHits, 0, sizeof(s_k1SampleHits));
    k1nv_report();
}

void k1rs18_tick_slow(void)
{
    const DWORD va = s_phase6cpCurrentVa;
    DWORD i, low = 0u;
    s_phase4cBlockTicks += (DWORD)(4096 - g_k1TickLeft);
    g_k1TickLeft = 4096;
    s_phase6cnCurrentVa = va;
    if (s_accessFault)
        phase4c_escape(PHASE4C_BOUNDARY_GUEST_FAULT, va, g_esp);
    for (i = 0u; i < K1_SAMPLES; ++i)
    {
        if (s_k1SampleVa[i] == va) break;
        if (s_k1SampleHits[i] < s_k1SampleHits[low]) low = i;
    }
    if (i == K1_SAMPLES) { i = low; s_k1SampleVa[i] = va; s_k1SampleHits[i] = 0u; }
    ++s_k1SampleHits[i];
    k1rs18_clocks();
    if (s_k1LastMs - s_k1ReportMs >= 10000u) { s_k1ReportMs = s_k1LastMs; k1rs18_report(); }
    if (s_k1LastMs - s_k1StartMs > @LIMIT@u)
        phase4c_escape(PHASE4C_BOUNDARY_BUDGET, va, g_esp);
}

void phase4c_budget_tick(DWORD va)
{
    s_phase6cpCurrentVa = va;
    if (--g_k1TickLeft <= 0) k1rs18_tick_slow();
}
'''.replace("@LIMIT@", str(TIME_LIMIT_MS))


def need(ok, msg):
    if not ok:
        raise ValueError(msg)


def sha(b):
    return hashlib.sha256(b).hexdigest()


def once(t, old, new):
    need(t.count(old) == 1, "Anchor x%d: %s" % (t.count(old), old[:70]))
    return t.replace(old, new, 1)


def main():
    pm = json.loads((PARENT / "rs17-manifest.json").read_text("utf-8"))
    raw = (PARENT / "main.cpp").read_bytes()
    need(sha(raw) == pm["rs17_main_sha256"], "RS17 identity")
    src = PARENT / "translated_shards"
    for name, h in pm["true_tus_sha256"].items():
        need(sha((src / name).read_bytes()) == h, "RS17 shard " + name)
    t = raw.decode("utf-8").replace("\r\n", "\n")

    t = once(t, "static BYTE* g_ram = NULL;", "BYTE* g_ram = NULL;")
    t = once(t, "static BYTE s_phase4cVmPageState[PHASE4C_VM_PAGE_COUNT];",
             "BYTE s_phase4cVmPageState[PHASE4C_VM_PAGE_COUNT];")
    t = once(t, "static DWORD s_phase6cpCurrentVa = 0u;", "DWORD s_phase6cpCurrentVa = 0u;")
    route = {"uint8_t recomp_guest_read8(uint32_t address)": "return (uint8_t)k1nv_read(address, 1u);",
             "uint16_t recomp_guest_read16(uint32_t address)": "return (uint16_t)k1nv_read(address, 2u);",
             "uint32_t recomp_guest_read32(uint32_t address)": "return k1nv_read(address, 4u);",
             "void recomp_guest_write8(uint32_t address, uint8_t value)": "{ k1nv_write(address, value, 1u); return; }",
             "void recomp_guest_write16(uint32_t address, uint16_t value)": "{ k1nv_write(address, value, 2u); return; }",
             "void recomp_guest_write32(uint32_t address, uint32_t value)": "{ k1nv_write(address, value, 4u); return; }"}
    for sig, act in route.items():
        t = once(t, "\n" + sig + "\n{\n", "\n" + sig + "\n{\n    if ((address & 0xFF000000u) == 0xFD000000u) " + act + "\n")
    t = once(t, "\nBYTE* guest_ptr(DWORD address, DWORD width)\n{",
             "\nuint32_t k1nv_read(uint32_t address, uint32_t size);\n"
             "void k1nv_write(uint32_t address, uint32_t value, uint32_t size);\n"
             "BYTE* guest_ptr(DWORD address, DWORD width)\n{")
    m = re.search(r"\nvoid phase4c_budget_tick\(DWORD va\)\n\{.*?\n\}\n", t, re.S)
    need(m, "budget tick")
    t = t[:m.start()] + "\nvoid phase4c_budget_tick(DWORD va);\n" + t[m.end():]
    anchor = "\nVOID __cdecl main()\n{"
    t = once(t, anchor, SUPPORT + anchor)
    allow = '    if (strstr(line,"K1-RS17")) return true;\n'
    t = once(t, allow, '    if (strstr(line,"K1-RS18")) return true;\n' + allow)
    boot = '    trace("' + pm["runtime_fingerprint"] + ' BOOT");'
    t = once(t, boot, boot + '\n    trace("' + MARK + ' BOOT");')
    stop = '    trace("PHASE 6DQ REAL TRANSLATED STARTUP BOUNDARY PROOF END");'
    t = once(t, stop, "    k1rs18_report();\n" + stop)

    dst = OUT / "translated_shards"
    if dst.exists():
        shutil.rmtree(dst)               # own generated output only
    dst.mkdir(parents=True)
    off, on = '#pragma optimize("", off)', '#pragma optimize("", on)'
    n = 0
    for f in sorted(src.iterdir()):
        s = f.read_bytes().decode("utf-8", "replace").replace("\r\n", "\n")
        if f.name == "translated_runtime.h":
            s = once(s, off, "#pragma float_control(precise, on)\n#pragma fp_contract(off)")
            s = once(s, "/* shared template/inline support */", HEADER + "/* shared template/inline support */")
        elif f.suffix == ".cpp":
            need(off in s, "optimizer pragma missing in " + f.name)
            s = s.replace(off, "").replace(on, "")
            n += 1
        (dst / f.name).write_bytes(s.replace("\n", "\r\n").encode("utf-8"))
    (dst / ("translated_%03d.cpp" % n)).write_bytes((HERE / "k1_nv2a.cpp").read_bytes())
    data = t.replace("\n", "\r\n").encode("utf-8")
    (OUT / "main.cpp").write_bytes(data)
    (OUT / "rs18-manifest.json").write_text(json.dumps({
        "kind": "K1_RS18_SPEED_CLOCK_GPU", "runtime_fingerprint": MARK,
        "parent_rs17_sha256": pm["rs17_main_sha256"], "rs18_main_sha256": sha(data),
        "hardware_verified": False,
        "true_tus_sha256": {f.name: sha(f.read_bytes()) for f in sorted(dst.iterdir())},
    }, indent=1) + "\n", "utf-8")
    print("[K1-RS18] SOURCE PASS shards=%d" % (n + 1))


if __name__ == "__main__":
    try:
        main()
    except Exception as exc:
        print("[K1-RS18] HARD FENCE " + str(exc), file=sys.stderr)
        sys.exit(1)
