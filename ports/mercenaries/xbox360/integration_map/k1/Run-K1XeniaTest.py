#!/usr/bin/env python3
"""Automated Xenia run of one Mercenaries XEX. Closes only the Xenia it starts.

usage: Run-K1XeniaTest.py XEX OUTDIR [--lane a|b] [--timeout SEC]
Results: startup.log, xenia.log, screen.png and a printed summary.
"""
import argparse, ctypes, re, shutil, subprocess, sys, time
from ctypes import wintypes
from pathlib import Path

RIG = Path(r"D:\Xbox\Xbox 360\Mercenaries Xenia Rig")
END = "PHASE 6DQ REAL TRANSLATED STARTUP BOUNDARY PROOF END"
u, g = ctypes.windll.user32, ctypes.windll.gdi32
for f in (u.GetWindowDC, g.CreateCompatibleDC, g.CreateCompatibleBitmap, g.SelectObject):
    f.restype = ctypes.c_void_p
u.SetThreadDpiAwarenessContext.argtypes = [ctypes.c_void_p]
VIEW = (1280, 720)      # the game picture; saved pictures are always 1296x779 with it at (8, 51)


def window(pid):
    found = []
    def cb(h, _):
        p = wintypes.DWORD()
        u.GetWindowThreadProcessId(h, ctypes.byref(p))
        if p.value == pid and u.IsWindowVisible(h):
            found.append(h)
        return True
    u.EnumWindows(ctypes.WINFUNCTYPE(ctypes.c_bool, wintypes.HWND, wintypes.LPARAM)(cb), 0)
    return found[0] if found else None


def shot(pid, path):
    from PIL import Image
    h = window(pid)
    if not h:
        return False
    u.SetThreadDpiAwarenessContext(ctypes.c_void_p(-4))      # real pixels, or a scaled display cuts the picture
    r = wintypes.RECT(); u.GetWindowRect(h, ctypes.byref(r))
    c = wintypes.RECT(); u.GetClientRect(h, ctypes.byref(c))
    if (c.right, c.bottom) != VIEW:
        u.SetWindowPos(h, None, 0, 0, r.right - r.left - c.right + VIEW[0], r.bottom - r.top - c.bottom + VIEW[1], 0x16)
        time.sleep(.5); u.GetWindowRect(h, ctypes.byref(r)); u.GetClientRect(h, ctypes.byref(c))
    o = wintypes.POINT(0, 0); u.ClientToScreen(h, ctypes.byref(o)); left, top = o.x - r.left, o.y - r.top
    w, t = r.right - r.left, r.bottom - r.top
    dc = ctypes.c_void_p(u.GetWindowDC(h)); mem = ctypes.c_void_p(g.CreateCompatibleDC(dc))
    bmp = ctypes.c_void_p(g.CreateCompatibleBitmap(dc, w, t)); g.SelectObject(mem, bmp)
    u.PrintWindow(h, mem, 2)
    hdr = (ctypes.c_uint32 * 10)(40, w, (-t) & 0xFFFFFFFF, 1 | 32 << 16)
    buf = ctypes.create_string_buffer(w * t * 4)
    g.GetDIBits(mem, bmp, 0, t, buf, hdr, 0)
    g.DeleteObject(bmp); g.DeleteDC(mem); u.ReleaseDC(h, dc)
    whole = Image.frombuffer("RGB", (w, t), buf, "raw", "BGRX", 0, 1)
    out = Image.new("RGB", (1296, 779))
    out.paste(whole.crop((left, top, left + c.right, top + c.bottom)), (8, 51)); out.save(path)
    return True


def main():
    p = argparse.ArgumentParser()
    p.add_argument("xex", type=Path); p.add_argument("out", type=Path)
    p.add_argument("--lane", choices="ab", default="a")
    p.add_argument("--timeout", type=float, default=75)
    p.add_argument("--pad", action="store_true", help="let k1-pad.txt press buttons (see k1_input.cpp)")
    a = p.parse_args()
    suffix = "" if a.lane == "a" else "-b"
    game, xen = RIG / ("game" + suffix), RIG / ("xenia" + suffix)
    log, xlog = game / "merc360-phase4c-startup.log", xen / "xenia.log"
    a.out.mkdir(parents=True, exist_ok=True)
    for old in (log, xlog):
        old.unlink(missing_ok=True)
    (game / "k1-pad.txt").unlink(missing_ok=True)
    if a.pad:
        (game / "k1-pad.txt").write_text("1 0" + " 0" * 13)
    target = game / "merc-test.xex"
    shutil.copyfile(a.xex, target)
    proc = subprocess.Popen([str(xen / "xenia_canary.exe"), str(target)], cwd=xen,
                            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    (a.out / "pid.txt").write_text(str(proc.pid)); (a.out / "handover").unlink(missing_ok=True)
    shots = a.out / "shots"
    shutil.rmtree(shots, ignore_errors=True); shots.mkdir()
    last, due = None, 10.0
    t0, why, text = time.time(), "timeout", ""
    try:
        while time.time() - t0 < a.timeout:
            time.sleep(1)
            text = log.read_text("utf-8", "replace") if log.exists() else ""
            if time.time() - t0 >= due and proc.poll() is None and not (a.out / "handover").exists():   # a person is playing
                due += 10.0
                now = shots / ("%04d.png" % (time.time() - t0))
                if shot(proc.pid, now):           # keep a picture only when it changed
                    data = now.read_bytes()
                    if data == last:
                        now.unlink()
                    last = data
            if END in text:
                why = "finished"; time.sleep(3); break
            if proc.poll() is not None:
                why = "xenia exited %s" % proc.returncode; break
        took = time.time() - t0
        shown = proc.poll() is None and shot(proc.pid, a.out / "screen.png")
    finally:
        if proc.poll() is None:
            proc.kill(); proc.wait(15)
    for src, name in ((log, "startup.log"), (xlog, "xenia.log")):
        if src.exists():
            shutil.copyfile(src, a.out / name)
    text = log.read_text("utf-8", "replace") if log.exists() else ""
    print("RESULT %s after %.0fs, log lines=%d, screenshot=%s" % (why, took, text.count("\n"), shown))
    keep = re.compile(r"BOUNDARY:|HARD STOP|FENCE|TICK COUNT|PIXEL CHASE|PRESENT PROX|FAULT|REJECT|RS1[56].*BOOT|UNSUPPORTED|K1PERF")
    for line in [x for x in text.splitlines() if keep.search(x)][-30:]:
        print("  " + line[:400])
    print("  reads queued=%d delivered=%d" % (len(re.findall(r"RS16 QUEUE|RS2 APC QUEUE", text)),
                                             len(re.findall(r"RS16 DELIVERED|RS2 APC SUCCESS", text))))


if __name__ == "__main__":
    main()
