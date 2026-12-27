#!/usr/bin/env python3
"""K1-RS20: run the game's own D3D device startup, and lift undiscovered code.

An early stage replaced CreateDevice (0028CAA0) with a shortcut that never set up
the push buffer, so no command ever reached the NV2A model. RS18 models those
registers, so the retail body now runs. The stage also lifts functions that
discovery missed, and re-lifts functions that were cut at their switch tables.
Source only. Output contains lifted game code: keep it in the ignored build folder.
"""
from __future__ import annotations
import argparse, hashlib, importlib.util, json, re, shutil, sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location("rs17", HERE / "Stage-K1RS17MissingFunctions.py")
rs17 = importlib.util.module_from_spec(spec)
spec.loader.exec_module(rs17)
need, sha, ROOT, BASE = rs17.need, rs17.sha, rs17.ROOT, rs17.BASE
PARENT = ROOT / "k1_rs19_draw"
OUT = ROOT / "k1_rs20_real_device"
MARK = "K1-RS20-REAL-DEVICE-20261226"
# Bounds found by following control flow from pointers in the retail image.
NEW = {0x0016D280: 0x0016D28B, 0x00196DF0: 0x00196E2E, 0x001DB0F0: 0x001DB1C0,
       0x001DC460: 0x001DC47E, 0x001DD580: 0x001DD599, 0x00201540: 0x0020154B,
       0x0022AC2F: 0x0022AC56, 0x00239E3B: 0x00239E93, 0x00239E93: 0x00239EDE,
       0x00239EDE: 0x00239EF8, 0x0023F1E5: 0x0023F22B,
       # Reached only through tables of function pointers (two were merged into the stub in front of them).
       0x001AFC40: 0x001AFC4F, 0x001AFCC0: 0x001AFD42, 0x001AFE40: 0x001AFE4F, 0x001C2520: 0x001C2548,
       0x001CF250: 0x001CF278, 0x001D22A0: 0x001D22AE, 0x001D7C10: 0x001D7C1F, 0x001D8770: 0x001D877F,
       0x001DF130: 0x001DF1B5, 0x0022F1B8: 0x0022F20E}
# Cut at a switch table or interior split; full extents from the same walk.
WHOLE = {0x000869E0: 0x00086B04, 0x001E0E10: 0x001E1F0A, 0x0001FBB0: 0x000208D0, 0x001B9EB0: 0x001BAC1A,
         0x0023E664: 0x0023E70C, 0x00256B50: 0x00256D3B, 0x00256F17: 0x00257116}
CREATE = 0x0028CAA0
PROFILE = r'''/* K1-RS20: once a millisecond, note what the title is doing. */
volatile uint32_t g_k1Where;             /* 0 title, 1 command reader, 2 drawing, 3 present, 0x100+n kernel call n */
extern volatile uint32_t g_k1GpuWhere;
static volatile DWORD s_k1profGpu[4];
static volatile DWORD s_k1profVa[4096], s_k1profHits[4096], s_k1profWhere[8], s_k1profKernel[400];
static DWORD WINAPI k1prof_thread(LPVOID unused)
{
    (void)unused;
    for (;;)
    {
        uint32_t w;
        Sleep(1);
        ++s_k1profGpu[g_k1GpuWhere & 3u];
        w = g_k1Where;
        if (w >= 0x100u) { ++s_k1profWhere[4]; if (w - 0x100u < 400u) ++s_k1profKernel[w - 0x100u]; continue; }
        ++s_k1profWhere[w & 3u];
        if (!w)
        {
            const DWORD va = s_phase6cpCurrentVa;
            DWORD i = (va * 2654435761u) >> 20, n;
            for (n = 0u; n < 32u && s_k1profVa[i] && s_k1profVa[i] != va; ++n) i = (i + 1u) & 4095u;
            if (n < 32u) { s_k1profVa[i] = va; ++s_k1profHits[i]; }
        }
    }
}
static void k1prof_report(void)
{
    static HANDLE thread;
    char line[420];
    DWORD n, i, len;
    if (!thread)
    {
        thread = CreateThread(NULL, 16384, k1prof_thread, NULL, CREATE_SUSPENDED, NULL);
        if (thread) { XSetThreadProcessor(thread, 4); SetThreadPriority(thread, THREAD_PRIORITY_TIME_CRITICAL); ResumeThread(thread); }
        return;
    }
    len = (DWORD)sprintf(line, "K1-RS20 PROFILE: title=%u kernel=%u gpu_idle=%u commands=%u drawing=%u present=%u |",
        (unsigned)s_k1profWhere[0], (unsigned)s_k1profWhere[4], (unsigned)s_k1profGpu[0], (unsigned)s_k1profGpu[1],
        (unsigned)s_k1profGpu[2], (unsigned)s_k1profGpu[3]);
    for (i = 0u; i < 400u; ++i)
        if (s_k1profKernel[i] > 20u && len < 380u) len += (DWORD)sprintf(line + len, " k%u=%u", (unsigned)i, (unsigned)s_k1profKernel[i]);
    trace(line);
    len = (DWORD)sprintf(line, "K1-RS20 PROFILE VA:");
    for (n = 0u; n < 24u; ++n)
    {
        DWORD best = 0u;
        for (i = 1u; i < 4096u; ++i) if (s_k1profHits[i] > s_k1profHits[best]) best = i;
        if (!s_k1profHits[best]) break;
        len += (DWORD)sprintf(line + len, " %08X=%u", (unsigned)s_k1profVa[best], (unsigned)s_k1profHits[best]);
        s_k1profHits[best] = 0u;
    }
    trace(line);
    memset((void*)s_k1profVa, 0, sizeof(s_k1profVa)); memset((void*)s_k1profHits, 0, sizeof(s_k1profHits));
    memset((void*)s_k1profGpu, 0, sizeof(s_k1profGpu)); memset((void*)s_k1profWhere, 0, sizeof(s_k1profWhere)); memset((void*)s_k1profKernel, 0, sizeof(s_k1profKernel));
}

'''
LOADS = r'''/* K1-RS20: list the title's unfinished loads. */
#define K1L(a) recomp_guest_read32(a)
static int k1rs20_ok(uint32_t a) { return a >= 0x10000u && a < RAM_SIZE - 0x100u && !(a & 3u); }
static void k1rs20_words(const char* what, uint32_t a, uint32_t n)
{
    char line[420];
    uint32_t i, len = (uint32_t)sprintf(line, "K1-RS20 LOAD %s %08X:", what, a);
    for (i = 0u; i < n; ++i) len += (uint32_t)sprintf(line + len, " %08X", K1L(a + i * 4u));
    trace(line);
}
static void k1rs20_loads(void)
{
    static const uint32_t queues[2] = { 0x643860u, 0x7934C8u };
    const uint32_t m = K1L(0x85BF18u);
    uint32_t q, i, k;
    for (q = 0u; q < 2u; ++q)
    {
        uint32_t n = K1L(queues[q] + 0x24u);
        if ((int32_t)K1L(queues[q] + 0x30u) <= 0) continue;
        k1rs20_words("QUEUE", queues[q], 13u);
        for (i = 0u; i < 6u && k1rs20_ok(n) && k1rs20_ok(K1L(n + 8u)); ++i, n = K1L(n))
            k1rs20_words("ITEM", K1L(n + 8u), 24u);
    }
    if (!k1rs20_ok(m)) return;
    if (!K1L(m + 0x218u) && (int32_t)K1L(0x643890u) <= 0 && (int32_t)K1L(0x7934F8u) <= 0) return;
    k1rs20_words("STREAMER", m + 0x10Cu, 4u);
    k1rs20_words("STREAMER", m + 0x210u, 16u);
    for (i = 0u; i < 6u && i < K1L(m + 0x244u); ++i)
    {
        const uint32_t f = K1L(K1L(m + 0x23Cu) + i * 4u);
        if (!k1rs20_ok(f) || (!K1L(f + 0x1Cu) && !K1L(f + 0x2Cu))) continue;
        k1rs20_words("FILE", f, 13u);
        for (q = 0u; q < 2u; ++q)
        {
            uint32_t n = K1L(f + (q ? 0x20u : 0x10u));
            for (k = 0u; k < 4u && k1rs20_ok(n) && k1rs20_ok(K1L(n + 8u)); ++k, n = K1L(n))
                k1rs20_words(q ? "BLOCK" : "REQUEST", K1L(n + 8u), 20u);
        }
    }
}

'''
PAGES = r'''
/* K1-RS20: one page allocator for virtual and contiguous requests. Top-down
 * first fit over free pages, so released ranges are reused. Below the title
 * heap's end it takes only the heap's free tail. */
static uint32_t k1rs20_pages(uint32_t requested, uint32_t alignment, uint32_t protect,
                             int commitNow, uint32_t* actualSize)
{
    const uint32_t size = phase4c_page_round(requested);
    uint32_t base, page, slot, floorAt;
    Phase4CHeapBlock* tail;
    char line[224];
    if (actualSize) *actualSize = 0u;
    if (alignment < 0x1000u || (alignment & (alignment - 1u)) != 0u) alignment = 0x1000u;
    phase4c_heap_init();
    tail = &s_phase4cHeap[k1rs20_heap_tail()];         /* the table is address-sorted */
    floorAt = tail->inUse ? tail->address + tail->capacity : tail->address;
    floorAt = (floorAt + 0xFFFu) & ~0xFFFu;
    for (slot = 0u; slot < s_phase4cVmReservationCount; ++slot)
        if (!s_phase4cVmReservations[slot].inUse) break;
    if (size == 0u || size > RAM_SIZE || slot >= PHASE4C_VM_RESERVATION_CAP) return 0u;
    base = (RAM_SIZE - size) & ~(alignment - 1u);
    for (;;)
    {
        if (base < floorAt)
        {
            sprintf(line, "K1-RS20 PAGES EXHAUSTED: size=%08X align=%08X protect=%08X floor=%08X",
                    size, alignment, protect, floorAt);
            trace(line);
            return 0u;
        }
        for (page = (base + size) >> 12; page > base >> 12; --page)
            if (s_phase4cVmPageState[page - 1u] != PHASE4C_VM_PAGE_UNMANAGED) break;
        if (page == base >> 12) break;
        if (((page - 1u) << 12) < size) { base = 0u; continue; }
        base = (((page - 1u) << 12) - size) & ~(alignment - 1u);
    }
    if (s_k1HeapEnd > base)
    {
        s_k1HeapEnd = base;
        tail->capacity = base - tail->address;
        if (tail->capacity == 0u) phase4c_heap_remove((DWORD)(tail - s_phase4cHeap));
    }
    s_phase4cVmReservations[slot].base = base;
    s_phase4cVmReservations[slot].size = size;
    s_phase4cVmReservations[slot].protect = protect;
    s_phase4cVmReservations[slot].inUse = 1u;
    if (slot == s_phase4cVmReservationCount) ++s_phase4cVmReservationCount;
    for (page = base >> 12; page < (base + size) >> 12; ++page)
    {
        s_phase4cVmPageState[page] = commitNow ? PHASE4C_VM_PAGE_COMMITTED : PHASE4C_VM_PAGE_RESERVED;
        s_phase4cVmPageProtect[page] = commitNow ? protect : 0u;
    }
    if (commitNow) memset(g_ram + base, 0, size);
    if (base < s_phase4cVmPageNext) s_phase4cVmPageNext = base;
    if (actualSize) *actualSize = size;
    return base;
}

'''

KERNEL = r'''/* K1-RS20: argument bytes of every imported stdcall kernel service. Call sites
 * may push a saved register between the recorded ESP and the arguments, so the
 * resume ESP is derived from the callee's own contract. */
static const uint16_t s_k1rs20Args[][2] = { {1,0}, {2,16}, {3,24}, {4,4}, {15,8}, {17,4}, {23,4}, {44,8}, {46,24}, {47,8}, {49,4}, {65,24}, {67,8}, {69,4}, {74,8}, {81,8}, {83,16}, {97,4}, {98,4}, {99,12}, {100,4}, {107,12}, {109,28}, {113,8}, {119,12}, {128,4}, {137,4}, {139,4}, {142,4}, {145,12}, {149,16}, {151,4}, {153,12}, {159,20}, {165,4}, {166,20}, {167,8}, {168,8}, {171,4}, {172,8}, {173,4}, {175,12}, {176,8}, {178,12}, {179,4}, {180,4}, {182,12}, {184,20}, {187,4}, {190,36}, {196,40}, {198,8}, {199,12}, {200,40}, {202,24}, {203,8}, {207,40}, {210,8}, {211,20}, {215,12}, {217,16}, {218,20}, {219,32}, {225,8}, {226,20}, {233,12}, {234,16}, {236,32}, {246,12}, {269,12}, {277,4}, {279,12}, {289,8}, {291,4}, {294,4}, {301,4}, {302,4}, {304,8}, {305,8}, {327,4}, {328,4}, {335,4}, {336,12}, {337,8}, {340,28}, {359,4} };

static void k1rs18_clocks(void);
int k1k_call(uint32_t ordinal);
void k1k_closed(uint32_t handle);
static int k1rs20_kernel(uint32_t ordinal, uint32_t resume)
{
    const uint32_t a0 = GUEST_READ32(g_esp + 4u), a1 = GUEST_READ32(g_esp + 8u);
    char line[160];
    switch (ordinal)
    {
    case 46u:                                  /* HalReadWritePCISpace */
        if (!GUEST_READ8(g_esp + 24u))
        {
            const uint32_t to = GUEST_READ32(g_esp + 16u), n = GUEST_READ32(g_esp + 20u);
            uint32_t i;
            for (i = 0u; i < n; ++i) GUEST_WRITE8(to + i, 0u);
        }
        g_eax = 0u; break;
    case 47u:                                  /* HalRegisterShutdownNotification */
        if (!s_phase4cShutdownRegistrationHandled) return 0;
        g_eax = 0u; break;
    case 100u:                                 /* KeDisconnectInterrupt */
        g_eax = GUEST_READ8(a0 + 0x10u) != 0u;
        GUEST_WRITE8(a0 + 0x10u, 0u); break;
    case 107u:                                 /* KeInitializeDpc */
    {
        uint32_t i;
        if (!s_phase4cDpcInitialized) return 0;
        for (i = 0u; i < 32u; i += 4u) GUEST_WRITE32(a0 + i, 0u);
        GUEST_WRITE16(a0, 0x13u);
        GUEST_WRITE32(a0 + 12u, a1);
        GUEST_WRITE32(a0 + 16u, GUEST_READ32(g_esp + 12u));
        g_eax = 0u; break;
    }
    case 145u:                                 /* KeSetEvent */
        g_eax = GUEST_READ32(a0 + 4u);
        GUEST_WRITE32(a0 + 4u, 1u); break;
    case 159u:                                 /* KeWaitForSingleObject */
    {
        /* Only the display clock and the GPU thread can signal while this thread waits. */
        const DWORD from = GetTickCount();
        DWORD last = from;
        while (GUEST_READ32(a0 + 4u) == 0u)
        {
            const DWORD now = GetTickCount();
            if (now - from > 10000u) return 0;
            if (now - from > 8u) Sleep(1); else YieldProcessor();
            if (now != last) { last = now; k1rs18_clocks(); }
        }
        if (GUEST_READ8(a0) == 1u) GUEST_WRITE32(a0 + 4u, 0u);
        g_eax = 0u; break;
    }
    case 168u:                                 /* MmClaimGpuInstanceMemory */
        if (a1) GUEST_WRITE32(a1, 0x00010000u);
        g_eax = 0x03FF0000u; break;
    default: return 0;
    }
    sprintf(line, "K1-RS20 KERNEL: ordinal=%u a0=%08X a1=%08X result=%08X", ordinal, a0, a1, g_eax);
    if (ordinal != 145u && ordinal != 159u) trace(line);
    g_esp = resume;
    return 1;
}

'''


def lift(xbe):
    from tools.recomp import config
    from tools.recomp.lifter import configure_guest_memory_abi
    from tools.recomp.translator import BatchTranslator
    a = BASE / "analysis"
    funcs = json.loads((a / "disasm/functions.json").read_text("utf-8"))
    ends = {int(f["start"], 16): int(f["end"], 16) for f in funcs}
    for s, e in NEW.items():
        need(s not in ends, "Already discovered %08X" % s)
        need(not any(s < x < e for x in ends), "Overlap %08X" % s)
        funcs.append({"start": "0x%08X" % s, "end": "0x%08X" % e, "size": e - s,
                      "name": "sub_%08X" % s, "section": ".text", "calls_to": [], "called_by": []})
    db = OUT / "functions-rs20.json"
    db.write_text(json.dumps(funcs), "utf-8")
    configure_guest_memory_abi(True)
    config.configure_from_xbe(str(xbe))
    t = BatchTranslator(
        xbe_path=str(xbe), func_json_path=str(db), labels_json_path=str(a / "disasm/labels.json"),
        identified_json_path=str(a / "func_id/identified_functions.json"), abi_json_path=None,
        output_dir=None, discover_entry_splits=True,
        function_ranges=list(WHOLE.items()))
    return {"%08X" % s: t.translate_single(s) for s in [*NEW, *WHOLE, CREATE]}


def once(t, old, new):
    need(t.count(old) == 1, "Anchor x%d: %s" % (t.count(old), old[:70]))
    return t.replace(old, new, 1)


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--xbe", type=Path, required=True)
    a = p.parse_args()
    need(sha(a.xbe.read_bytes()) == rs17.XBE_SHA, "Retail XBE identity")
    pm = json.loads((PARENT / "rs19-manifest.json").read_text("utf-8"))
    raw = (PARENT / "main.cpp").read_bytes()
    need(sha(raw) == pm["rs19_main_sha256"], "RS19 identity")
    main_text = raw.decode("utf-8").replace("\r\n", "\n")
    shards = {}
    for f in sorted((PARENT / "translated_shards").iterdir()):
        data = f.read_bytes()
        need(sha(data) == pm["true_tus_sha256"][f.name], "RS19 shard " + f.name)
        shards[f.name] = data
    OUT.mkdir(parents=True, exist_ok=True)
    src = lift(a.xbe)
    ext = re.compile(r"^void (?:__cdecl )?sub_([0-9A-F]{8})\(void\)\s*\{", re.M)
    text = {n: d.decode("utf-8", "replace") for n, d in shards.items()}
    linkable = {x for t in [main_text, *text.values()] for x in ext.findall(t)}
    new = ["%08X" % s for s in NEW]
    need(not linkable & set(new), "Function already built")
    linkable |= set(new)
    body = {va: rs17.convert(va, s, linkable) for va, s in src.items()}
    for va in ("%08X" % s for s in WHOLE):
        # The video transform calls local blocks with a return address in EBX.
        b = body[va]
        # That address is always the instruction after the jump.
        local = []
        def mark(m):
            local.append(int(m[2], 16))
            return "%sloc_%s: ;\n" % (m[1], "%08X" % local[-1])
        b = re.sub(r"(    ebx = (0x2[0-9A-F]{5});\n    goto loc_[0-9A-F]{8};\n\n)(?!loc_)", mark, b)
        jump = "g_seh_ebp = ebp; RECOMP_ITAIL(ebx); return;"
        if jump in b:
            need(len(local) > 1, "No return blocks in " + va)
            b = b.replace(jump, " ".join("if (ebx == 0x%08Xu) goto loc_%08X;" % (x, x) for x in local) + " " + jump)
            print("[K1-RS20]", va, "return blocks", ["%X" % x for x in local])
        need("ITAIL" not in b or "_jt ==" in b or jump in b, "Unlowered jump in " + va)
        body[va] = b

    changed = {}
    for va in ["%08X" % s for s in WHOLE] + ["%08X" % CREATE]:
        pat = re.compile(r"^void sub_%s\(void\)\s*\{[ \t\r]*\n.*?^\}" % va, re.M | re.S)
        hits = [(n, m) for n, t in text.items() if n.endswith(".cpp") for m in pat.finditer(t)]
        need(len(hits) == 1, "Definition x%d of %s" % (len(hits), va))
        n, m = hits[0]
        s = body[va]
        if va == "%08X" % CREATE:
            # Same checks on the host side as before, then the retail routine.
            s = s.replace("void sub_%s(void)" % va, "static void k1rs20_retail_create(void)", 1) + r'''

void sub_0028CAA0(void)
{
    const uint32_t frame = g_esp, pp = GUEST_READ32(frame + 20u);
    char line[256];
    sprintf(line, "K1-RS20 CREATE DEVICE: pp=%08X size=%ux%u format=%08X buffers=%u samples=%08X",
            pp, GUEST_READ32(pp), GUEST_READ32(pp + 4u), GUEST_READ32(pp + 8u),
            GUEST_READ32(pp + 12u), GUEST_READ32(pp + 16u));
    trace(line);
    if (!phase6af_native_xenos_ready())
    {
        phase4c_escape(PHASE4C_BOUNDARY_RENDERER_FATAL, 0x80004005u, frame);
        return;
    }
    s_phase6afGuestDevice = 0x00299380u;
    k1rs20_retail_create();
    ++s_phase6afCreateDeviceBridgeCount;
    sprintf(line, "K1-RS20 CREATE DEVICE RESULT: hr=%08X push=%08X control=%08X esp=%08X expected=%08X",
            g_eax, GUEST_READ32(0x00299380u), GUEST_READ32(0x00299380u + 0x1C20u), g_esp, frame + 28u);
    trace(line);
}'''
        protos = "".join("void sub_%s(void);\n" % x for x in sorted(set(re.findall(r"\bsub_([0-9A-F]{8})\b", s))))
        text[n] = text[n][:m.start()] + protos + s + text[n][m.end():]
        changed[n] = 1

    n_cpp = sum(n.endswith(".cpp") for n in shards)
    joined = "\n\n".join(body[v] for v in new)
    used = set(re.findall(r"\bsub_([0-9A-F]{8})\b", "".join(body.values())))
    need(used <= linkable, "Would not link: %s" % sorted(used - linkable)[:20])
    name = "translated_%03d.cpp" % n_cpp
    text[name] = ('#include "translated_runtime_k1rs17.h"\n' + "".join(
        "void sub_%s(void);\n" % x for x in sorted(set(re.findall(r"\bsub_([0-9A-F]{8})\b", joined))))
        + "\n" + joined + "\n")
    changed[name] = 1

    # Controller calls go to the Xbox 360 pad (addresses from the PC port's bridges).
    text["translated_%03d.cpp" % (n_cpp + 1)] = (HERE / "k1_input.cpp").read_text("utf-8")
    changed["translated_%03d.cpp" % (n_cpp + 1)] = 1
    text["translated_%03d.cpp" % (n_cpp + 2)] = (HERE / "k1_kernel.cpp").read_text("utf-8")
    changed["translated_%03d.cpp" % (n_cpp + 2)] = 1
    text["translated_%03d.cpp" % (n_cpp + 3)] = (HERE / "k1_apu.cpp").read_text("utf-8")
    changed["translated_%03d.cpp" % (n_cpp + 3)] = 1
    for va, proto, code in (
            ("002D5574", "void k1in_init(void);", "k1in_init(); g_esp += 12u;"),
            ("002D5579", "uint32_t k1in_devices(void);", "g_eax = k1in_devices(); g_esp += 8u;"),
            ("002D559B", "uint32_t k1in_changes(uint32_t, uint32_t);",
             "g_eax = k1in_changes(recomp_guest_read32(g_esp + 8u), recomp_guest_read32(g_esp + 12u)); g_esp += 16u;"),
            ("002D5272", "uint32_t k1in_open(uint32_t);", "g_eax = k1in_open(recomp_guest_read32(g_esp + 8u)); g_esp += 20u;"),
            ("002D52C8", "", "g_esp += 8u;"),
            ("002D52D4", "uint32_t k1in_caps(uint32_t, uint32_t);",
             "g_eax = k1in_caps(recomp_guest_read32(g_esp + 4u), recomp_guest_read32(g_esp + 8u)); g_esp += 12u;"),
            ("002D54AC", "uint32_t k1in_state(uint32_t, uint32_t);",
             "g_eax = k1in_state(recomp_guest_read32(g_esp + 4u), recomp_guest_read32(g_esp + 8u)); g_esp += 12u;"),
            ("002D551F", "uint32_t k1in_rumble(uint32_t, uint32_t);",
             "g_eax = k1in_rumble(recomp_guest_read32(g_esp + 4u), recomp_guest_read32(g_esp + 8u)); g_esp += 12u;")):
        pat = re.compile(r"^((?:static )?void (?:__cdecl )?sub_%s\(void\))\s*\{[ \t\r]*\n.*?^\}" % va, re.M | re.S)
        hits = [n for n in text if pat.search(text[n])]
        need(len(hits) == 1 and len(pat.findall(text[hits[0]])) == 1, "Input function " + va)
        text[hits[0]] = pat.sub(lambda m: proto + "\n" + m[1] + "\n{\n    " + code + "\n}", text[hits[0]])
        changed[hits[0]] = 1

    # Copying a voice's head filter into the chip: the sound model has no head filter, so nothing would read it.
    label = "loc_002A3B39: ;\n"
    hits = [n for n in text if n.endswith(".cpp") and label in text[n].replace("\r\n", "\n")]
    need(len(hits) == 1, "Head filter copy")
    s = text[hits[0]].replace("\r\n", "\n")
    need(s.count("loc_002A3B6A: ;\n") == 1, "Head filter copy end")
    text[hits[0]] = once(s, label, "    esi = 15u; eax += 30u; phase6ch_apu_write32(ebp + 8, 0xFE82043Cu);\n    goto loc_002A3B6A;\n\n" + label)
    changed[hits[0]] = 1

    # The register model may have changed since RS19 was staged.
    for n, d in shards.items():
        if d.startswith(b"#define K1_DRAW 1\n/* K1-RS18: NV2A register model"):
            text[n] = "#define K1_DRAW 1\n" + (HERE / "k1_nv2a.cpp").read_text("utf-8")
            changed[n] = 1
    for src in ("k1_shaders.cpp", "k1_draw.cpp"):       # also newer than RS19
        head = (HERE / src).read_text("utf-8").splitlines()[0]
        hits = [n for n, d in shards.items() if head.encode() in d[:300]]
        need(len(hits) == 1, "%s shard x%d" % (src, len(hits)))
        text[hits[0]] = once((HERE / src).read_text("utf-8"), '#include "k1_shaders.h"\n',
                             (HERE / "k1_shaders.h").read_text("utf-8"))
        changed[hits[0]] = 1

    lookup = "recomp_func_t phase4c_lookup_pack_func(uint32_t xbox_va)\n{"
    anchor = "    case 0x00221F00u: return sub_00221F00;\n"
    t = once(main_text, "\n" + lookup, "\n" + "".join("void sub_%s(void);\n" % v for v in new) + lookup)
    t = once(t, anchor, anchor + "".join("    case 0x%su: return sub_%s;\n" % (v, v) for v in new))
    def body_of(t, name, new):
        pat = re.compile(r"^uint32_t %s\([^;{]*?\)\n\{\n.*?^\}" % name, re.M | re.S)
        hits = pat.findall(t)
        need(len(hits) == 1, "Allocator %s x%d" % (name, len(hits)))
        return pat.sub(lambda m: m[0][:m[0].index("{\n") + 2] + "    return " + new + ";\n}", t)
    t = once(t, "#define PHASE4C_VM_RESERVATION_CAP 64u", "#define PHASE4C_VM_RESERVATION_CAP 512u")
    t = once(t, "\nuint32_t phase4c_vm_reserve(\n", PAGES + "uint32_t phase4c_vm_reserve(\n")
    t = body_of(t, "phase4c_vm_reserve", "k1rs20_pages(requested, 0x1000u, protect, commitNow, allocationSize)")
    t = body_of(t, "phase5bb_alloc_guest_pages", "k1rs20_pages(requested, alignment, protect, 1, actualSize)")
    t = body_of(t, "phase6z_claim_retail_graphics_pool", "k1rs20_pages(requested, 0x1000u, protect, 1, actualSize)")
    t = body_of(t, "phase6at_claim_post_create_tail", "k1rs20_pages(requested, alignment, protect, 1, actualSize)")
    t = once(t, """    available=(s_phase4cVmPageNext>PHASE4C_TITLE_HEAP_END)?
        ((s_phase4cVmPageNext-PHASE4C_TITLE_HEAP_END)>>12):0u;
""", """    available=0u;
    for(page=(s_phase4cHeap[k1rs20_heap_tail()].address+0xFFFu)>>12;page<RAM_SIZE>>12;++page)
        if(s_phase4cVmPageState[page]==PHASE4C_VM_PAGE_UNMANAGED) ++available;
""")
    slow = "void k1rs18_icall_slow(DWORD caller, uint32_t target, uint32_t savedEsp)\n{\n"
    t = once(t, slow, "extern volatile uint32_t g_k1Where;\nstatic void k1rs20_icall(DWORD caller, uint32_t target, uint32_t savedEsp);\n" + slow + """    if (target > 0x80000000u && target < 0x80000200u)
    {
        /* The four services called thousands of times a frame: same checks, no log text. */
        const uint32_t cl = g_ecx & 0xFFu;
        if ((target == 0x80000115u || target == 0x80000126u) && s_phase4cThreadEntered && savedEsp == g_esp + 8u)
        {
            g_eax = 0u; g_esp = savedEsp;
            return;
        }
        if ((target == 0x800000A0u || target == 0x800000A1u) && savedEsp == g_esp + 4u && cl <= 2u &&
            s_phase6bwGuestIrql <= 2u && !recomp_guest_read32(g_esp) &&
            (target == 0x800000A0u ? cl >= s_phase6bwGuestIrql : cl <= s_phase6bwGuestIrql))
        {
            if (target == 0x800000A0u) g_eax = s_phase6bwGuestIrql;
            s_phase6bwGuestIrql = cl;
            g_esp = savedEsp;
            return;
        }
        g_k1Where = 0x100u + (target & 0x1FFu);
        k1rs20_icall(caller, target, savedEsp);
        g_k1Where = 0u;
        return;
    }
    k1rs20_icall(caller, target, savedEsp);
}

""" + KERNEL + slow.replace("void k1rs18_icall_slow", "static void k1rs20_icall") + """    if (target > 0x80000000u && target < 0x80000200u)
    {
        uint32_t i;
        for (i = 0u; i < sizeof(s_k1rs20Args) / sizeof(s_k1rs20Args[0]); ++i)
            if (s_k1rs20Args[i][0] == (target & 0x1FFu))
            {
                savedEsp = g_esp + 4u + s_k1rs20Args[i][1];
                if (k1k_call(target & 0x1FFu)) { g_esp = savedEsp; return; }
                if (k1rs20_kernel(target & 0x1FFu, savedEsp)) return;
                break;
            }
    }
""")
    t = once(t, "void k1nv_write(uint32_t address, uint32_t value, uint32_t size);\n",
             "void k1nv_write(uint32_t address, uint32_t value, uint32_t size);\nextern uint32_t g_k1nvPhysical0;\n")
    gate = "    if ((address & 0xFF000000u) == 0xFD000000u) { k1nv_write(address, value, 4u); return; }\n"
    t = once(t, gate, gate + "    if (address == 0x80000000u) { g_k1nvPhysical0 = value; return; }\n")
    step = "                recomp_guest_write32(device + 0x1DE8u, count);\n"
    t = once(t, step, step + """            /* D3D's vertical-blank DPC signals this event. */
            if (device >= 0x00010000u && device <= 0x03FFE214u)
                recomp_guest_write32(device + 0x1DC0u, 1u);
""")
    tail = "    recomp_func_t fn = phase4c_lookup_pack_func(target);\n\n    if (!fn)\n    {\n        phase4c_escape(\n            isSafe ?"
    t = once(t, tail, """    recomp_func_t fn = phase4c_lookup_pack_func(target);

    /* A tail jump into the kernel leaves the same frame as a call. */
    if (!fn && target > 0x80000000u && target < 0x80000200u)
    {
        k1rs18_icall_slow(phase4c_current_caller(), target, savedEsp);
        return;
    }
    if (!fn)
    {
        phase4c_escape(
            isSafe ?""")
    head = "void phase6cq_dispatch_packed_itail(\n    uint32_t target,\n    uint32_t savedEsp,\n    uint32_t isSafe)\n{"
    t = once(t, head, "void k1rs18_icall_slow(DWORD caller, uint32_t target, uint32_t savedEsp);\n" + head)
    # Block copies reach audio registers through the plain accessors.
    t = once(t, "extern uint32_t g_k1nvPhysical0;\n", """extern uint32_t g_k1nvPhysical0;
int phase6ch_apu_core_range(uint32_t address, uint32_t width, uint32_t* outOffset);
int phase6ci_dsp_range(uint32_t address, uint32_t width, uint32_t* outProcessor, uint32_t* outOffset);
uint8_t phase6ch_apu_read8(uint32_t address);
uint16_t phase6ch_apu_read16(uint32_t address);
uint32_t phase6ch_apu_read32(uint32_t address);
void phase6ch_apu_write8(uint32_t address, uint8_t value);
void phase6ch_apu_write16(uint32_t address, uint16_t value);
void phase6ch_apu_write32(uint32_t address, uint32_t value);
int k1apu_owns(uint32_t address);
uint32_t k1apu_read(uint32_t address, uint32_t width);
void k1apu_write(uint32_t address, uint32_t value, uint32_t width);
void k1k_deliver(uint32_t *irql);
void k1k_report(void);
void k1apu_report(void);
static int k1rs20_audio(uint32_t a, uint32_t w)
{
    uint32_t p, o;
    return (a >> 20) == 0xFE8u && (k1apu_owns(a) || phase6ci_dsp_range(a, w, &p, &o));
}
""")
    for w in (8, 16, 32):
        ty = "uint%d_t" % w
        g = "%s phase6ch_apu_read%d(uint32_t address)\n{\n" % (ty, w)
        t = once(t, g, "int k1apu_owns(uint32_t address);\nuint32_t k1apu_read(uint32_t address, uint32_t width);\n" + g +
                 "    if (k1apu_owns(address)) return (%s)k1apu_read(address, %du);\n" % (ty, w // 8))
        g = "void phase6ch_apu_write%d(uint32_t address, %s value)\n{\n" % (w, ty)
        t = once(t, g, "void k1apu_write(uint32_t address, uint32_t value, uint32_t width);\n" + g +
                 "    if (k1apu_owns(address)) { k1apu_write(address, value, %du); return; }\n" % (w // 8))
    # counter * 733333333 overflowed 64 bits 503 s after power-on, and every
    # pending game timer then gained those 8 minutes. Scale seconds and rest apart.
    t = once(t, """    return (uint64_t)(
        ((unsigned __int64)counter.QuadPart * 733333333ui64) /
        (unsigned __int64)frequency.QuadPart);
""", """    return (uint64_t)counter.QuadPart / frequency.QuadPart * 733333333ui64 +
        (uint64_t)counter.QuadPart % frequency.QuadPart * 733333333ui64 / frequency.QuadPart;
""")
    # Interrupts, deferred calls and timers run where the guest clock is served.
    g = "                recomp_guest_write32(device + 0x1DC0u, 1u);\n        }\n    }\n"
    t = once(t, g, g + "    k1k_deliver(&s_phase6bwGuestIrql);\n")
    for w, ty in ((1, "uint8_t"), (2, "uint16_t"), (4, "")):
        cast = "(%s)" % ty if ty else ""
        g = "    if ((address & 0xFF000000u) == 0xFD000000u) return %sk1nv_read(address, %du);\n" % (cast, w)
        t = once(t, g, g + "    if (k1rs20_audio(address, %du)) return phase6ch_apu_read%d(address);\n" % (w, w * 8))
        g = "    if ((address & 0xFF000000u) == 0xFD000000u) { k1nv_write(address, value, %du); return; }\n" % w
        t = once(t, g, g + "    if (k1rs20_audio(address, %du)) { phase6ch_apu_write%d(address, value); return; }\n" % (w, w * 8))
    t = once(t, "static void k1rs18_report(void)\n{\n", PROFILE + LOADS + "static void k1rs18_report(void)\n{\n    k1prof_report();\n    k1apu_report();\n    k1k_report();\n    k1rs20_loads();\n")
    # A loading-screen tip picture can wait forever for the 500 KB read budget
    # while a finished 3 MB level block holds it. Let it through after 0.5 s.
    t = once(t, "    if (CMP_GE(ebx, 0x7D000)) goto loc_00222236;", "    if (k1rs20_hold_load(esi, CMP_GE(ebx, 0x7D000))) goto loc_00222236;")
    t = once(t, "static void sub_00222190(void)\n{", """static int k1rs20_hold_load(uint32_t streamer, int over)
{
    static DWORD since;
    static uint32_t passed;
    const DWORD now = GetTickCount();
    if (!over || recomp_guest_read32(streamer + 0x218u)) { since = 0u; return over; }
    if (!since) { since = now | 1u; return 1; }
    if (now - since < 500u) return 1;
    since = 0u;
    if (++passed <= 16u) trace("K1-RS20 LOAD: small read let past the full read budget");
    return 0;
}

static void sub_00222190(void)
{""")
    t = once(t, "\nvoid trace(const char* line)\n{\n", """
extern uint32_t g_k1drFrames;
static void k1rs21_trace(const char* line);
void trace(const char* line)                 /* the title, the GPU thread and audio all write here */
{
    static CRITICAL_SECTION lock;
    static bool ready;
    if (!ready) { InitializeCriticalSection(&lock); ready = true; }
    EnterCriticalSection(&lock);
    k1rs21_trace(line);
    LeaveCriticalSection(&lock);
}
static void k1rs21_trace(const char* line)
{
    /* Muted anyway; skip the 60 text searches once the title is drawing. */
    if (g_k1drFrames && (!strncmp(line, "PASS:", 5u) || !strncmp(line, "Kf", 2u) || !strncmp(line, "P6DQ APU", 8u))) return;
""")
    # WriteFileEx completes through the same queue as RS16's ReadFileEx.
    t = once(t, """    if (eventToken != 0u || apcRoutine != 0u || apcContext != 0u)
    {
        trace("STORAGE IO UNSUPPORTED: asynchronous NtWriteFile event/APC form");
""", """    const bool k1rs20WriteFileEx = eventToken == 0u && apcRoutine == 0x800000E8u && apcContext != 0u &&
        offsetVa != 0u && s_k1rs16Count < K1RS16_APC_CAP && phase4c_lookup_pack_func(apcContext) != NULL;
    if (!k1rs20WriteFileEx && (eventToken != 0u || apcRoutine != 0u || apcContext != 0u))
    {
        sprintf(line, "K1-RS20 WRITE FORM: event=%08X apc=%08X context=%08X offset=%08X queued=%u",
            eventToken, apcRoutine, apcContext, offsetVa, s_k1rs16Count);
        trace(line);
        trace("STORAGE IO UNSUPPORTED: asynchronous NtWriteFile event/APC form");
""")
    t = once(t, """    g_eax = status;
    g_esp = resumeEsp;

    sprintf(
        line,
        "PASS: Phase 6DQ NtWriteFile native continuation""", """    if (k1rs20WriteFileEx && status == 0u)
    {
        K1RS16Apc* apc = &s_k1rs16Queue[(s_k1rs16Head + s_k1rs16Count) % K1RS16_APC_CAP];
        apc->seq = ++s_k1rs16Queued;
        apc->routine = apcContext;
        apc->iosb = ioStatusVa;
        apc->bytes = bytesWritten;
        apc->handle = handleToken;
        apc->offset = offsetLow;
        apc->buffer = bufferVa;
        ++s_k1rs16Count;
        status = 0x00000103u;                    /* STATUS_PENDING */
    }
    g_eax = status;
    g_esp = resumeEsp;

    sprintf(
        line,
        "PASS: Phase 6DQ NtWriteFile native continuation""")
    t = once(t, "    PHASE6DJ_ICALL_SAFE(caller, target, savedEsp);\n}", """    {
        const uint32_t handle = target == 0x800000BBu ? GUEST_READ32(g_esp + 4u) : 0u;   /* NtClose */
        PHASE6DJ_ICALL_SAFE(caller, target, savedEsp);
        if (handle) k1k_closed(handle);
    }
}""")

    # Gameplay holds more than 4,096 heap blocks. The table is address-sorted, so look blocks up by halving.
    t = once(t, "#define PHASE4C_HEAP_BLOCKS 4096u", "#define PHASE4C_HEAP_BLOCKS 65536u")
    t = once(t, "void phase4c_heap_remove(DWORD index)\n{", """static DWORD k1rs20_heap_find(uint32_t address)
{
    DWORD lo = 0u, hi = s_phase4cHeapCount;
    while (lo < hi)
    {
        const DWORD mid = (lo + hi) / 2u;
        if (s_phase4cHeap[mid].address < address) lo = mid + 1u; else hi = mid;
    }
    return lo;
}

uint32_t k1rs20_free_after(uint32_t at);
void k1rs20_page_census(void);

uint32_t k1rs20_claim_gap(uint32_t after, uint32_t need, uint32_t* size);
static uint32_t s_k1HeapEnd = PHASE4C_TITLE_HEAP_END;      /* end of the main heap; blocks above it fill page gaps */

static DWORD k1rs20_heap_tail(void) { return k1rs20_heap_find(s_k1HeapEnd) - 1u; }

static void k1rs20_heap_insert(uint32_t address, uint32_t capacity)
{
    const DWORD at = k1rs20_heap_find(address);
    memmove(&s_phase4cHeap[at + 1u], &s_phase4cHeap[at], (s_phase4cHeapCount - at) * sizeof(s_phase4cHeap[0]));
    s_phase4cHeap[at].address = address; s_phase4cHeap[at].requested = 0u;
    s_phase4cHeap[at].capacity = capacity; s_phase4cHeap[at].inUse = 0u;
    ++s_phase4cHeapCount;
}

/* The heap's top end was cut back for page blocks: take back what they released,
 * then use the holes that aligned page blocks leave between them, as the console's
 * page allocator does. One page is kept between the main heap and the first hole. */
static int k1rs20_heap_grow(uint32_t capacity)
{
    Phase4CHeapBlock* tail = &s_phase4cHeap[k1rs20_heap_tail()];
    uint32_t more = k1rs20_free_after(s_k1HeapEnd), size, at;
    const uint32_t have = tail->inUse ? 0u : tail->capacity;
    if (s_phase4cHeapCount + 1u >= PHASE4C_HEAP_BLOCKS) return 0;
    more = more > 0x1000u ? more - 0x1000u : 0u;
    if (more && have + more >= capacity)
    {
        const uint32_t from = s_k1HeapEnd;
        uint32_t take = (capacity - have + 0x3FFFFu) & ~0xFFFFu;
        if (take > more) take = more;
        s_k1HeapEnd += take;
        if (tail->inUse) k1rs20_heap_insert(from, take);
        else tail->capacity += take;
        return 1;
    }
    at = k1rs20_claim_gap(s_k1HeapEnd + 0x1000u, capacity, &size);
    if (!at) return 0;
    k1rs20_heap_insert(at, size);
    return 1;
}

static void k1rs20_heap_census(const char* why, uint32_t requested)
{
    static struct { uint32_t size, count; } seen[2048];
    uint32_t used = 0u, spare = 0u, largest = 0u, kinds = 0u, k, n;
    DWORD i;
    char line[400];
    for (i = 0u; i < s_phase4cHeapCount; ++i)
    {
        const Phase4CHeapBlock* b = &s_phase4cHeap[i];
        if (!b->inUse)
        {
            spare += b->capacity;
            if (b->capacity > largest) largest = b->capacity;
            continue;
        }
        used += b->capacity;
        for (k = 0u; k < kinds; ++k) if (seen[k].size == b->requested) { ++seen[k].count; break; }
        if (k == kinds && kinds < 2048u) { seen[kinds].size = b->requested; seen[kinds++].count = 1u; }
    }
    sprintf(line, "K1-RS20 HEAP %s: request=%u blocks=%u used=%u free=%u largest=%u",
        why, requested, s_phase4cHeapCount, used, spare, largest);
    trace(line);
    for (n = 0u; n < 24u; n += 8u)
    {
        uint32_t m, at = (uint32_t)sprintf(line, "K1-RS20 HEAP SIZES:");
        for (m = 0u; m < 8u; ++m)
        {
            uint32_t best = 0u;
            for (k = 1u; k < kinds; ++k)
                if (seen[k].size * seen[k].count > seen[best].size * seen[best].count) best = k;
            if (!kinds || !seen[best].count) break;
            at += (uint32_t)sprintf(line + at, " %ux%u", seen[best].count, seen[best].size);
            seen[best].count = 0u;
        }
        trace(line);
    }
    k1rs20_page_census();
}

void phase4c_heap_remove(DWORD index)
{""")
    t = t.replace("""phase4c_escape(
                    PHASE4C_BOUNDARY_HEAP_EXHAUSTED,
                    requested,""", """k1rs20_heap_census("FULL", requested), phase4c_escape(
                    PHASE4C_BOUNDARY_HEAP_EXHAUSTED,
                    requested,""")
    t = t.replace("""    phase4c_escape(
        PHASE4C_BOUNDARY_HEAP_EXHAUSTED,
        requested,""", """    k1rs20_heap_census("FULL", requested);
    phase4c_escape(
        PHASE4C_BOUNDARY_HEAP_EXHAUSTED,
        requested,""")
    t, n = re.subn(r"for \(index = 0u; index < s_phase4cHeapCount; \+\+index\)(\s*\{\s*Phase4CHeapBlock\* block = "
                   r"&s_phase4cHeap\[index\];(?:(?!Phase4CHeapBlock|for \().)*?block->address [!=]= address)",
                   r"for (index = k1rs20_heap_find(address); index < s_phase4cHeapCount; ++index)\1", t, flags=re.S)
    need(n >= 2, "Heap lookups")
    # Try once more after growing before giving up.
    t = once(t, """uint32_t phase4c_heap_allocate(
    uint32_t flags,
    uint32_t requested)
{
    uint32_t capacity = phase4c_heap_align(requested);
    DWORD index;

    phase4c_heap_init();
    if (capacity == 0u)
        return 0u;

    for (index = 0u;""", """uint32_t phase4c_heap_allocate(
    uint32_t flags,
    uint32_t requested)
{
    uint32_t capacity = phase4c_heap_align(requested);
    DWORD index;

    phase4c_heap_init();
    if (capacity == 0u)
        return 0u;

k1rs20_again:
    for (index = 0u;""")
    t = once(t, """    k1rs20_heap_census("FULL", requested);
    phase4c_escape(""", """    if (k1rs20_heap_grow(capacity)) goto k1rs20_again;
    k1rs20_heap_census("FULL", requested);
    phase4c_escape(""")
    t = once(t, "uint32_t phase4c_vm_reserve(", """uint32_t k1rs20_free_after(uint32_t at)
{
    uint32_t page = at >> 12;
    if (at & 0xFFFu) return 0u;
    while (page < RAM_SIZE >> 12 && s_phase4cVmPageState[page] == PHASE4C_VM_PAGE_UNMANAGED) ++page;
    return (page << 12) - at;
}

uint32_t k1rs20_claim_gap(uint32_t after, uint32_t need, uint32_t* size)
{
    const uint32_t pages = (need + 0xFFFu) >> 12;
    uint32_t page = after >> 12, run = 0u, best = 0u, bestRun = ~0u;
    for (; page <= RAM_SIZE >> 12; ++page)
    {
        if (page < RAM_SIZE >> 12 && s_phase4cVmPageState[page] == PHASE4C_VM_PAGE_UNMANAGED) { ++run; continue; }
        if (run >= pages && run < bestRun) { bestRun = run; best = page - run; }
        run = 0u;
    }
    if (bestRun == ~0u) return 0u;
    if (bestRun > pages + 3u) bestRun = pages + 3u;        /* leave most of a big hole for page blocks */
    for (page = best; page < best + bestRun; ++page)
    {
        s_phase4cVmPageState[page] = PHASE4C_VM_PAGE_COMMITTED;
        s_phase4cVmPageProtect[page] = 4u;
    }
    *size = bestRun << 12;
    return best << 12;
}

void k1rs20_page_census(void)
{
    uint32_t i, all = 0u, at = 0u;
    char line[400];
    for (i = 0u; i < s_phase4cVmReservationCount; ++i)
    {
        if (!s_phase4cVmReservations[i].inUse) continue;
        all += s_phase4cVmReservations[i].size;
        if (!at) at = (uint32_t)sprintf(line, "K1-RS20 PAGES:");
        at += (uint32_t)sprintf(line + at, " %08X+%X", s_phase4cVmReservations[i].base, s_phase4cVmReservations[i].size);
        if (at > 340u) { trace(line); at = 0u; }
    }
    if (at) trace(line);
    sprintf(line, "K1-RS20 PAGES TOTAL: %u", all);
    trace(line);
}

uint32_t phase4c_vm_reserve(""")
    t = once(t, "    k1rs20_loads();\n", "    k1rs20_loads();\n    k1rs20_heap_census(\"CENSUS\", 0u);\n") if "    k1rs20_loads();\n" in t else t
    print("[K1-RS20] heap lookups by halving:", n)

    # K1-RS21: registers in locals, fewer ticks, and a mark on every page the guest writes.
    sys.path.insert(0, str(HERE))
    import k1_regs
    t = once(t, "BYTE* g_ram = NULL;\n", """BYTE* g_ram = NULL;
BYTE g_k1dirty[(64u * 1024u * 1024u >> 12) + 16u];
static void k1d_mark(uint32_t at, uint32_t bytes)
{
    /* The same memory also answers at 0x80000000 and other mirrors. */
    uint32_t p, last;
    at &= 0x03FFFFFFu;
    p = at >> 12; last = bytes ? (at + bytes - 1u) >> 12 : 0u;
    for (; p <= last && p < sizeof(g_k1dirty); ++p) g_k1dirty[p] = 1u;
}
""")
    for w in (8, 16, 32, 64):
        g = "void recomp_guest_write%d(uint32_t address, uint%d_t value)\n{\n" % (w, w)
        t = once(t, g, g + "    k1d_mark(address, %du);\n" % (w // 8))
    # GPU buffers are written through the 0x80000000 mirror. Past the kernel page it is plain memory.
    for w, ty, ld, st in ((8, "uint8_t", "*p", "*p = value"), (16, "uint16_t", "(uint16_t)__loadshortbytereverse(0, p)", "__storeshortbytereverse(value, 0, p)"),
                          (32, "uint32_t", "(uint32_t)__loadwordbytereverse(0, p)", "__storewordbytereverse(value, 0, p)")):
        test = """    if (address - 0x80020000u < 0x03FE0000u - 16u && s_phase4cVmPageState[(address & 0x03FFFFFFu) >> 12] != PHASE4C_VM_PAGE_RESERVED)
    {
        BYTE* p = g_ram + (address & 0x03FFFFFFu);
        %s
    }
"""
        g = "%s recomp_guest_read%d(uint32_t address)\n{\n" % (ty, w)
        t = once(t, g, g + test % ("return %s;" % ld))
        g = "    k1d_mark(address, %du);\n" % (w // 8)
        g = "void recomp_guest_write%d(uint32_t address, %s value)\n{\n" % (w, ty) + g
        t = once(t, g, g + test % (st + ";\n        return;"))
    t = once(t, "BYTE g_k1dirty[", "extern BYTE s_phase4cVmPageState[];\nBYTE g_k1dirty[")
    t, n = re.subn(r"(void recomp_guest_write128\(\s*uint32_t (\w+),[^;{]*\)\n\{\n)", r"\1    k1d_mark(\2, 16u);\n", t)
    need(n == 1, "write128")
    t, n = re.subn(r"\bmem(set|move)\(\s*g_ram \+ ([^,;]+),\s*([^,;]+),\s*([^;]+)\);", r"k1d_mark(\2, \4), mem\1(g_ram + \2, \3, \4);", t)
    need(n == 8, "Block writes x%d" % n)
    t = once(t, "        if (!ReadFile(\n                nativeHandle,\n", "        k1d_mark(bufferVa, length);\n        if (!ReadFile(\n                nativeHandle,\n")
    # The CRT's memmove wrote two log lines per call.
    t = once(t, "    const uint32_t length = GUEST_READ32(frameEsp + 12u);\n    BYTE* dst = NULL;\n    BYTE* src = NULL;\n    char line[448];\n", """    const uint32_t length = GUEST_READ32(frameEsp + 12u);
    BYTE* dst = NULL;
    BYTE* src = NULL;
    char line[448];

    k1d_mark(destination, length);
    if (!s_accessFault && length && length < 0x1000000u && destination < RAM_SIZE - length && source < RAM_SIZE - length)
    {
        uint32_t p, ok = 1u;
        for (p = destination >> 12; p <= (destination + length - 1u) >> 12; ++p) ok &= s_phase4cVmPageState[p] != PHASE4C_VM_PAGE_RESERVED;
        for (p = source >> 12; p <= (source + length - 1u) >> 12; ++p) ok &= s_phase4cVmPageState[p] != PHASE4C_VM_PAGE_RESERVED;
        if (ok)
        {
            memmove(g_ram + destination, g_ram + source, length);
            g_eax = destination;
            g_esp = frameEsp + 4u;
            return;
        }
    }
""")
    t = once(t, "int g_k1TickLeft = 4096;", "int g_k1TickLeft = 1024;")
    t = once(t, "(DWORD)(4096 - g_k1TickLeft);\n    g_k1TickLeft = 4096;", "(DWORD)(1024 - g_k1TickLeft);\n    g_k1TickLeft = 1024;")
    t = once(t, "    if (s_k1LastMs - s_k1StartMs > 1200000u)\n        phase4c_escape(PHASE4C_BOUNDARY_BUDGET, va, g_esp);\n", "")
    # Guest memory at a fixed address. Reserved pages used to be looked up on every access; the memory
    # protection does that now, in 64 KB blocks that are wholly reserved. The checked slow paths still look.
    t = once(t, "    g_ram = phase4c_env_guest_base();\n    if (!g_ram)\n", """    g_ram = phase4c_env_guest_base();
    if (g_ram) g_ram = k1rs21_place(g_ram);
    if (!g_ram)
""")
    t = once(t, "int phase4c_vm_range_reserved(\n    uint32_t base,\n    uint32_t size)\n{", """static BYTE s_k1Fenced[RAM_SIZE >> 16];
static LONG WINAPI k1rs21_fault(EXCEPTION_POINTERS* e)
{
    char line[200];
    const DWORD at = e->ExceptionRecord->NumberParameters > 1u ? (DWORD)e->ExceptionRecord->ExceptionInformation[1] : 0u;
    sprintf(line, "K1-RS21 HARD STOP: exception %08X at %08X, address %08X (guest %08X), title at %08X", (unsigned)e->ExceptionRecord->ExceptionCode,
            (unsigned)(DWORD)e->ExceptionRecord->ExceptionAddress, (unsigned)at, (unsigned)(at - 0x60000000u), (unsigned)s_phase6cpCurrentVa);
    trace(line);
    return EXCEPTION_CONTINUE_SEARCH;
}
static BYTE* k1rs21_place(const BYTE* from)
{
    BYTE* p = (BYTE*)VirtualAlloc((void*)0x60000000u, RAM_SIZE, MEM_RESERVE | MEM_COMMIT | MEM_LARGE_PAGES, PAGE_READWRITE);
    char line[120];
    sprintf(line, "K1-RS21 MEMORY: guest RAM at %08X", (unsigned)(DWORD)p);
    trace(line);
    if (p != (BYTE*)0x60000000u) { trace("K1-RS21 FAILED: guest RAM not at its fixed address"); return NULL; }
    memcpy(p, from, RAM_SIZE);
    SetUnhandledExceptionFilter(k1rs21_fault);
    return p;
}
/* Fence the 64 KB blocks that hold nothing but reserved pages; open the others. */
static void k1rs21_fence(uint32_t base, uint32_t size, int open)
{
    uint32_t b, i;
    if (!size || base >= RAM_SIZE || size > RAM_SIZE - base) return;
    for (b = base >> 16; b <= (base + size - 1u) >> 16; ++b)
    {
        BYTE want = open ? 0u : 1u;
        DWORD old;
        for (i = 0u; want && i < 16u; ++i) if (s_phase4cVmPageState[b * 16u + i] != PHASE4C_VM_PAGE_RESERVED) want = 0u;
        if (want == s_k1Fenced[b]) continue;
        if (VirtualProtect(g_ram + (b << 16), 0x10000u, want ? PAGE_NOACCESS : PAGE_READWRITE, &old)) s_k1Fenced[b] = want;
        else { static DWORD bad; if (bad++ < 8u) trace("K1-RS21 FAILED: memory protection change"); }
    }
}

int phase4c_vm_range_reserved(
    uint32_t base,
    uint32_t size)
{""")
    clear = "    if (commitNow) k1d_mark(base, size), memset(g_ram + base, 0, size);\n"
    t = once(t, clear, "    k1rs21_fence(base, size, 0);\n" + clear)
    t = once(t, "    *size = bestRun << 12;\n    return best << 12;", "    k1rs21_fence(best << 12, bestRun << 12, 0);\n    *size = bestRun << 12;\n    return best << 12;")
    g = "    if (phase4c_vm_range_reserved(base, size))\n    {\n        for (page = firstPage; page <= lastPage; ++page)\n"
    t = once(t, g, "    k1rs21_fence(base, size, 1);\n" + g)
    g = "    k1d_mark(base, size), memset(g_ram + base, 0, size);\n    s_phase4cVmReservations[index].inUse = 0u;"
    t = once(t, g, "    k1rs21_fence(base, size, 0);\n" + g)
    g = "                s_phase4cVmPageProtect[page]=0u;\n            }\n            status=0u;"
    t = once(t, g, "                s_phase4cVmPageProtect[page]=0u;\n            }\n            k1rs21_fence(base, size, 0);\n            status=0u;")
    gen = {k: v for k, v in text.items() if k.endswith(".cpp") and "PHASE4C_BUDGET_TICK(" in v}
    done, left = k1_regs.run(gen)
    need(done > 13000, "Register pass reached only %d" % done)
    for k, v in gen.items():
        if v != text[k]:
            text[k], changed[k] = v, 1
    text["translated_runtime.h"] = k1_regs.header(text["translated_runtime.h"].replace("\r\n", "\n"), once)
    changed["translated_runtime.h"] = 1
    t, tail, rest = k1_regs.main_tail(t, text["translated_runtime.h"], once)
    print("[K1-RS21] main.cpp tail: %d functions, left alone: %s" % (tail, {k: v for k, v in rest.items()}))
    need(k1_regs.run.shifts > 1900, "Shift loops x%d" % k1_regs.run.shifts)
    stray = sum(len(re.findall(r"PHASE4C_BUDGET_TICK\(0x\w+\);(?=(?:(?!^\}).)*?\br_e)", m, re.S)) for v in gen.values()
                for m in re.findall(r"^\{\n    uint32_t r_e.*?^\}", v, re.M | re.S))
    need(not stray, "Ticks left inside converted functions x%d" % stray)
    print("[K1-RS21] register pass: %d functions, left alone: %s" % (done, sorted(((len(v), k) for k, v in left.items()), reverse=True)[:8]))

    allow = '    if (strstr(line,"K1-RS19")) return true;\n'
    t = once(t, allow, '    if (strstr(line,"K1-RS20") || strstr(line,"K1-RS21")) return true;\n' + allow)
    boot = '    trace("' + pm["runtime_fingerprint"] + ' BOOT");'
    t = once(t, boot, boot + '\n    trace("' + MARK + ' BOOT");')

    dst = OUT / "translated_shards"
    if dst.exists():
        shutil.rmtree(dst)               # own generated output only
    dst.mkdir()
    for n in text:
        data = text[n].replace("\r\n", "\n").replace("\n", "\r\n").encode("utf-8") if n in changed else shards[n]
        (dst / n).write_bytes(data)
    data = t.replace("\n", "\r\n").encode("utf-8")
    (OUT / "main.cpp").write_bytes(data)
    (OUT / "rs20-manifest.json").write_text(json.dumps({
        "kind": "K1_RS20_REAL_DEVICE", "runtime_fingerprint": MARK,
        "parent_rs19_sha256": pm["rs19_main_sha256"], "rs20_main_sha256": sha(data),
        "functions": new, "whole": ["%08X" % s for s in WHOLE], "hardware_verified": False,
        "true_tus_sha256": {f.name: sha(f.read_bytes()) for f in sorted(dst.iterdir())},
    }, indent=1) + "\n", "utf-8")
    print("[K1-RS20] SOURCE PASS new=%d whole=%d changed=%s frontiers=%s" % (
        len(new), len(WHOLE), sorted(changed),
        sorted(set(re.findall(r"direct_frontier\(0x(\w{8})u", "".join(body.values()))))))


if __name__ == "__main__":
    try:
        main()
    except Exception as exc:
        print("[K1-RS20] HARD FENCE " + str(exc), file=sys.stderr)
        sys.exit(1)
