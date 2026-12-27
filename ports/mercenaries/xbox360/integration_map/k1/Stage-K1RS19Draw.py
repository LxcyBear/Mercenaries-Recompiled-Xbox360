#!/usr/bin/env python3
"""K1-RS19: draw the Kelvin commands that RS18 only counted.

Adds k1_shaders.cpp (vertex programs and combiners to HLSL) and k1_draw.cpp (the
Xbox 360 drawing code) to the RS18 output. Translated code is unchanged.
Source only. Output contains lifted game code: keep it in the ignored build folder.
"""
from __future__ import annotations
import hashlib, json, shutil, sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[4] / "build/phase6_integration_map"
PARENT = ROOT / "k1_rs18_speed_clock_gpu"
OUT = ROOT / "k1_rs19_draw"
MARK = "K1-RS19-DRAW-20261226"


def need(ok, msg):
    if not ok:
        raise ValueError(msg)


def sha(b):
    return hashlib.sha256(b).hexdigest()


def once(t, old, new):
    need(t.count(old) == 1, "Anchor x%d: %s" % (t.count(old), old[:70]))
    return t.replace(old, new, 1)


def main():
    pm = json.loads((PARENT / "rs18-manifest.json").read_text("utf-8"))
    raw = (PARENT / "main.cpp").read_bytes()
    need(sha(raw) == pm["rs18_main_sha256"], "RS18 identity")
    t = raw.decode("utf-8").replace("\r\n", "\n")
    t = once(t, "static D3DDevice* s_phase6bXenosDevice = NULL;", "D3DDevice* s_phase6bXenosDevice = NULL;\nextern uint32_t g_k1drFrames;")
    # Keep the last real frame on screen instead of a solid diagnostic colour.
    t = once(t, "    if (!s_phase6bXenosReady || !s_phase6bXenosDevice)\n        return;\n",
             "    if (!s_phase6bXenosReady || !s_phase6bXenosDevice || g_k1drFrames)\n        return;\n")
    allow = '    if (strstr(line,"K1-RS18")) return true;\n'
    t = once(t, allow, '    if (strstr(line,"K1-RS19")) return true;\n' + allow)
    boot = '    trace("' + pm["runtime_fingerprint"] + ' BOOT");'
    t = once(t, boot, boot + '\n    trace("' + MARK + ' BOOT");')

    src, dst = PARENT / "translated_shards", OUT / "translated_shards"
    if dst.exists():
        shutil.rmtree(dst)               # own generated output only
    dst.mkdir(parents=True)
    n, nv2a = 0, 0
    for f in sorted(src.iterdir()):
        data = f.read_bytes()
        need(sha(data) == pm["true_tus_sha256"][f.name], "RS18 shard " + f.name)
        if f.suffix == ".cpp":
            n += 1
            if data.startswith(b"/* K1-RS18: NV2A register model"):
                data = b"#define K1_DRAW 1\n" + (HERE / "k1_nv2a.cpp").read_bytes()
                nv2a += 1
        (dst / f.name).write_bytes(data)
    need(nv2a == 1, "register model shard")
    header = (HERE / "k1_shaders.h").read_text("utf-8")
    for name in ("k1_shaders.cpp", "k1_draw.cpp"):
        s = once((HERE / name).read_text("utf-8"), '#include "k1_shaders.h"\n', header)
        (dst / ("translated_%03d.cpp" % n)).write_bytes(s.encode("utf-8"))
        n += 1
    data = t.replace("\n", "\r\n").encode("utf-8")
    (OUT / "main.cpp").write_bytes(data)
    (OUT / "rs19-manifest.json").write_text(json.dumps({
        "kind": "K1_RS19_DRAW", "runtime_fingerprint": MARK,
        "parent_rs18_sha256": pm["rs18_main_sha256"], "rs19_main_sha256": sha(data),
        "hardware_verified": False,
        "true_tus_sha256": {f.name: sha(f.read_bytes()) for f in sorted(dst.iterdir())},
    }, indent=1) + "\n", "utf-8")
    print("[K1-RS19] SOURCE PASS shards=%d" % n)


if __name__ == "__main__":
    try:
        main()
    except Exception as exc:
        print("[K1-RS19] HARD FENCE " + str(exc), file=sys.stderr)
        sys.exit(1)
