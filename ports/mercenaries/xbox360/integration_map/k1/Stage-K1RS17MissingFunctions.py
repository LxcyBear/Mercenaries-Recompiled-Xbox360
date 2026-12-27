#!/usr/bin/env python3
"""K1-RS17: add every translated-but-missing retail function in one batch.

Earlier packs skipped functions whose generated body carried PC-port hooks, MMX
or uncommon CRT math, leaving 239 called targets as DIRECT_FRONTIER stops. This
re-lifts them from the retail XBE with the maintained lifter, so no PC hook is
included, applies the same runtime conventions as the existing 64 TrueTUs, and
emits them as extra TrueTUs. Existing call sites reach them through the pack
lookup. Source only: no XDK, no Xbox. Output contains lifted game code and must
stay in the git-ignored build folder.
"""
from __future__ import annotations
import argparse, hashlib, json, re, shutil, sys
from pathlib import Path

REPO = Path(__file__).resolve().parents[5]
sys.path.insert(0, str(REPO))
ROOT = REPO / "build/phase6_integration_map"
BASE = REPO / "build/phase3n_final_abi_scale"
PARENT = ROOT / "k1_rs16_readfileex_semantics"
SHARDS = ROOT / "k1_rs15_bounded_apc_ceiling_repair/translated_shards"
OUT = ROOT / "k1_rs17_missing_functions"
XBE_SHA = "aa08ea21d952ac35f49c02c7e2ed08aa25ad7535fbbbccc95636775f37be99d7"
MARK = "K1-RS17-MISSING-FUNCTIONS-20261226"
# Functions in this range talk to the audio hardware through the APU router.
APU_LO, APU_HI = 0x0029CB80, 0x002DA923
# Mid-function x87 fragments of the CRT pow path; no standalone entry ABI.
SKIP = {"0023DA9C", "0023DAA8"}
PER_SHARD = 12000
DEF = re.compile(r"^(?:static )?void (?:__cdecl )?sub_([0-9A-F]{8})\(void\)\s*\{", re.M)
# The opening brace must end its line: one-line bodies are placeholder stubs.
BODY = re.compile(r"^void sub_([0-9A-F]{8})\(void\)\s*\{[ \t]*\n.*?^\}", re.M | re.S)

HELPERS = r'''#pragma once
/* K1-RS17 helpers missing from translated_runtime.h. MMX values are uint64_t
   with lane 0 in the low bits, so shifts are correct on big-endian Xenon. */
#include "translated_runtime.h"
#ifndef UINT32_MAX
#define UINT32_MAX 0xFFFFFFFFu
#endif
static __forceinline double k1rs17_trunc(double v) { return v < 0.0 ? ceil(v) : floor(v); }
#define trunc(v) k1rs17_trunc((double)(v))
#define log2(v)  (log((double)(v)) * 1.4426950408889634074)
#define exp2(v)  pow(2.0, (double)(v))
#define ROL8(v, n) ((uint8_t)(((uint8_t)(v) << (n)) | ((uint8_t)(v) >> (8 - (n)))))
static __forceinline uint32_t recomp_xmm_float_to_i32(float value, unsigned truncate)
{
    double v = (double)value, r;
    if (!(v >= -2147483648.0 && v < 2147483648.0)) return 0x80000000u;
    r = floor(v);
    if (truncate) { if (v < 0.0) r = ceil(v); }
    else {
        const double d = v - r;
        if (d > 0.5 || (d == 0.5 && fmod(r, 2.0) != 0.0)) r += 1.0;
        if (r >= 2147483648.0) return 0x80000000u;
    }
    return (uint32_t)(int32_t)r;
}
'''


def need(ok, msg):
    if not ok:
        raise ValueError(msg)


def sha(data):
    return hashlib.sha256(data).hexdigest()


def lift(xbe, wanted):
    """Lift `wanted`, reusing a cache keyed by every input that affects it."""
    a = BASE / "analysis"
    h = hashlib.sha256((XBE_SHA + ",".join(wanted)).encode())
    for f in sorted((REPO / "tools/recomp").glob("*.py")) + [
            a / "disasm/functions.json", a / "disasm/labels.json",
            a / "func_id/identified_functions.json"]:
        h.update(f.name.encode() + f.read_bytes())
    cache = ROOT / "k1_lift_cache" / (h.hexdigest()[:32] + ".json")
    if cache.exists():
        return json.loads(cache.read_text("utf-8"))
    out = lift_uncached(xbe, wanted)
    cache.parent.mkdir(exist_ok=True)
    tmp = cache.with_suffix(".tmp")
    tmp.write_text(json.dumps(out), "utf-8")
    tmp.replace(cache)
    return out


def lift_uncached(xbe, wanted):
    from tools.recomp import config
    from tools.recomp.lifter import configure_guest_memory_abi
    from tools.recomp.translator import BatchTranslator
    a = BASE / "analysis"
    configure_guest_memory_abi(True)
    config.configure_from_xbe(str(xbe))
    t = BatchTranslator(
        xbe_path=str(xbe), func_json_path=str(a / "disasm/functions.json"),
        labels_json_path=str(a / "disasm/labels.json"),
        identified_json_path=str(a / "func_id/identified_functions.json"),
        abi_json_path=None, output_dir=None, discover_entry_splits=True)
    return {x: t.translate_single(int(x, 16)) for x in wanted}


def mmx_helpers(have):
    """Copy the maintained MMX helpers verbatim, skipping existing ones."""
    text = (BASE / "runtime/recomp_types.h").read_text("utf-8", "replace")
    out = []
    for m in re.finditer(r"^static __forceinline \w+ (recomp_(?:mmx_\w+|xmm_cvtpi2ps|"
                         r"xmm_cvtps2pi))\(.*?^\}", text, re.M | re.S):
        if not re.search(r"\b%s\s*\(" % m[1], have):
            out.append(m[0])
    need(len(out) > 20, "MMX helper source changed")
    return "\n".join(out) + "\n"


def convert(va, text, known):
    n = int(va, 16)
    m = BODY.search(text)
    need(m and m[1] == va, "Unexpected lifted body " + va)
    s = m[0]
    # Instructions the lifter only commented out.
    s = re.sub(r"/\* TODO: movntps xmmword ptr \[(.+?)\], xmm([0-7]) \*/",
               r"recomp_xmm_store(\1, xmm\2v);", s)
    s = re.sub(r"/\* TODO: xlatb\s*\*/", "SET_LO8(eax, GUEST_READ8(ebx + LO8(eax)));", s)
    s = re.sub(r"/\* TODO: prefetch\w+ .*? \*/\n", "\n", s)
    # int 2Dh debug print: the trailing int3 byte is skipped by the handler.
    s = re.sub(r"/\* TODO: int 0x2d \*/\s*__debugbreak\(\);", "(void)0;", s)
    s = re.sub(r"\bROL32\((LO8|HI8)\((\w+)\), 1\)", r"ROL8(\1(\2), 1)", s)
    need("TODO" not in s and "ROL32" not in s, "Unlifted instruction in " + va)
    s = s.replace("__debugbreak();", "PHASE4C_DEBUGBREAK();")
    s = s.replace("RECOMP_ICALL_SAFE(", "PHASE6DJ_ICALL_SAFE(phase6df_function_va, ")
    s = re.sub(r"^(loc_([0-9A-F]{8}): ;)$", r"\1\n    PHASE4C_BUDGET_TICK(0x\2u);", s, flags=re.M)
    s = re.sub(r"\bsub_([0-9A-F]{8})\(\);",
               lambda c: c[0] if c[1] in known else "phase4c_direct_frontier(0x%su);" % c[1], s)
    if APU_LO <= n <= APU_HI:
        s = re.sub(r"\bGUEST_READ(8|16|32)\(", r"phase6ch_apu_read\1(", s)
        s = re.sub(r"\bGUEST_WRITE(8|16|32)\(", r"phase6ch_apu_write\1(", s)
    return s.replace("(void)\n{\n", "(void)\n{\n    const DWORD phase6df_function_va = 0x%su;\n"
                     "    const DWORD phase6cy_function_va = 0x%su;\n" % (va, va), 1)


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--xbe", type=Path, required=True)
    a = p.parse_args()
    need(sha(a.xbe.read_bytes()) == XBE_SHA, "Retail XBE identity")
    raw = (PARENT / "main.cpp").read_bytes()
    pm = json.loads((PARENT / "rs16-manifest.json").read_text("utf-8"))
    need(sha(raw) == pm["rs16_main_sha256"], "RS16 identity")
    main_text = raw.decode("utf-8").replace("\r\n", "\n")
    shards = {f.name: f.read_text("utf-8", "replace") for f in sorted(SHARDS.glob("translated_*.cpp"))}
    need(len(shards) == 64, "Expected 64 parent TrueTUs")
    texts = [main_text, *shards.values()]
    built = {x for t in texts for x in DEF.findall(t)}
    called = {x for t in texts for x in re.findall(r"phase4c_direct_frontier\(0x([0-9A-F]{8})u\)", t)}
    gen = {}
    for f in sorted((BASE / "runtime/gen").glob("recomp_*.c")):
        for m in BODY.finditer(f.read_text("utf-8", "replace")):
            gen[m[1]] = m[0]
    # Already served by a hand-written port (e.g. the PblMath sin/cos family);
    # calls keep going through the pack lookup so they still reach it.
    ported = set(re.findall(r"case 0x([0-9A-F]{8})u: return (?!sub_)\w+;", main_text))
    want = sorted((set(gen) | called) - built - ported - SKIP)
    src = lift(a.xbe, want)
    hook = re.compile(r"\brecomp_(?!xmm|mmx|x87|guest|isnan)\w+\s*\(")
    for va in want:                      # split entries exist only in the corpus
        if not src[va]:
            need(va in gen and not hook.search(gen[va]) and "not detected" not in gen[va],
                 "No clean source for " + va)
            src[va] = gen[va]
        need(not hook.search(src[va]), "PC hook in " + va)
    # main.cpp keeps some bodies file-local; other TrueTUs must use the lookup.
    local = {x for x in re.findall(r"^static void (?:__cdecl )?sub_([0-9A-F]{8})\(void\)\s*\{",
                                   main_text, re.M)}
    known = (built - local) | set(want)
    bodies = {va: convert(va, src[va], known) for va in want}

    runtime = (SHARDS / "translated_runtime.h").read_text("utf-8", "replace")
    new, chunk, size = {}, [], 0
    def flush():
        nonlocal chunk, size
        if not chunk:
            return
        text = "\n\n".join(bodies[v] for v in chunk)
        decl = sorted(set(re.findall(r"\bsub_[0-9A-F]{8}\b", text)))
        new["translated_%03d.cpp" % (64 + len(new))] = (
            '#include "translated_runtime_k1rs17.h"\n#pragma optimize("", off)\n'
            + "".join("void %s(void);\n" % d for d in decl) + "\n" + text
            + '\n\n#pragma optimize("", on)\n')
        chunk, size = [], 0
    for va in want:
        chunk.append(va); size += bodies[va].count("\n")
        if size >= PER_SHARD:
            flush()
    flush()

    linkable = {x for t in texts for x in re.findall(
        r"^void (?:__cdecl )?sub_([0-9A-F]{8})\(void\)\s*\{", t, re.M)} | set(want)
    used = {x for b in bodies.values() for x in re.findall(r"\bsub_([0-9A-F]{8})\b", b)}
    need(used <= linkable, "Would not link: %s" % sorted(used - linkable)[:20])

    def once(t, old, rep):
        need(t.count(old) == 1, "Anchor: " + old[:60])
        return t.replace(old, rep, 1)
    lookup = "recomp_func_t phase4c_lookup_pack_func(uint32_t xbox_va)\n{"
    anchor = "    case 0x00221F00u: return sub_00221F00;\n"
    missing = [v for v in want if "case 0x%su: return " % v not in main_text]
    need(missing == want, "Function already dispatched")
    t = once(main_text, "\n" + lookup, "\n" + "".join("void sub_%s(void);\n" % v for v in want) + lookup)
    t = once(t, anchor, anchor + "".join("    case 0x%su: return sub_%s;\n" % (v, v) for v in want))
    t = once(t, '    if (strstr(line,"K1-RS16")) return true;\n',
             '    if (strstr(line,"K1-RS17")) return true;\n    if (strstr(line,"K1-RS16")) return true;\n')
    boot = '    trace("K1-RS16-READFILEEX-SEMANTICS-20261226 BOOT");'
    t = once(t, boot, boot + '\n    trace("' + MARK + ' BOOT");')

    dst = OUT / "translated_shards"
    if dst.exists():
        shutil.rmtree(dst)               # own generated output only
    shutil.copytree(SHARDS, dst)
    new["translated_runtime_k1rs17.h"] = HELPERS + mmx_helpers(runtime)
    for name, text in new.items():
        (dst / name).write_text(text, "utf-8", newline="\r\n")
    data = t.replace("\n", "\r\n").encode("utf-8")
    (OUT / "main.cpp").write_bytes(data)
    (OUT / "rs17-manifest.json").write_text(json.dumps({
        "kind": "K1_RS17_MISSING_FUNCTIONS", "runtime_fingerprint": MARK,
        "parent_rs16_sha256": pm["rs16_main_sha256"], "rs17_main_sha256": sha(data),
        "retail_xbe_sha256": XBE_SHA, "functions": want, "skipped": sorted(SKIP),
        "hardware_verified": False,
        "true_tus_sha256": {f.name: sha(f.read_bytes()) for f in sorted(dst.iterdir())},
    }, indent=1) + "\n", "utf-8")
    left = {x for b in bodies.values() for x in re.findall(r"direct_frontier\(0x(\w{8})u", b)}
    print("[K1-RS17] SOURCE PASS functions=%d called=%d new_shards=%d still_missing=%s" % (
        len(want), len(called & set(want)), len(new) - 1, sorted(((called - known) | left) - ported - local)))


if __name__ == "__main__":
    try:
        main()
    except Exception as exc:
        print("[K1-RS17] HARD FENCE " + str(exc), file=sys.stderr)
        sys.exit(1)
