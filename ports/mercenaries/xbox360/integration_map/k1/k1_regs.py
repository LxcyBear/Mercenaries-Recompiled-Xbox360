"""K1-RS21: speed pass over translated functions.

Guest registers are globals. Inside a function they are kept in locals instead,
written back before anything that can see them (calls, returns, the slow side of
the tick) and read again after calls. A function that uses a helper not listed
here is left exactly as it was, so an unknown helper can never see stale values.
Ticks stay at function entry and at every loop head; the others go.
"""
import re

REGS = ("eax", "ecx", "edx", "ebx", "esi", "edi", "esp")
PURE = set("""if while for switch return sizeof do PUSH32 POP32 PHASE4C_BUDGET_TICK RECOMP_TRACE_FUNC RECOMP_TRACE_BACKEDGE
GUEST_READ8 GUEST_READ16 GUEST_READ32 GUEST_READ64 GUEST_READF32 GUEST_READF64 GUEST_WRITE8 GUEST_WRITE16 GUEST_WRITE32
GUEST_WRITE64 GUEST_WRITEF32 GUEST_WRITEF64 GUEST_SREAD8 GUEST_SREAD16 GUEST_SREAD32 GUEST_SREAD64
LO8 HI8 LO16 SET_LO8 SET_HI8 SET_LO16 SX8 SX16 ZX8 ZX16 CMP_EQ CMP_NE CMP_B CMP_AE CMP_BE CMP_A CMP_L CMP_GE CMP_LE CMP_G
TEST_Z TEST_NZ TEST_S EVEN_PARITY8 X87_FIST32 X87_FIST64 x87_round_integral recomp_isnan isnan
fp_top fp_pop fp_popp fp_push fp_st fp_st1 RECOMP_XMM_BINARY_RR RECOMP_XMM_BINARY_RM XBOX_REP_MOVS
fabs fabsf sqrt sqrtf sin cos tan atan2 log log2 exp2 pow floor ceil trunc fmod abs ROL8 ROL32 ROR32
phase6ch_apu_read8 phase6ch_apu_read16 phase6ch_apu_read32 phase6ch_apu_write8 phase6ch_apu_write16 phase6ch_apu_write32
recomp_x87_load_f80 memcpy memset""".split())
CALL = re.compile(r"\b(sub_[0-9A-F]{8}\(\)|phase4c_direct_frontier\(0x[0-9A-Fa-f]+u?\));([ \t]*return;)?")
FUNC = re.compile(r"^((?:static )?void (?:__cdecl )?sub_([0-9A-F]{8})\(void\))\s*\{[ \t\r]*\n(.*?)^\}", re.M | re.S)
COMMENT = re.compile(r"/\*.*?\*/|//[^\n]*", re.S)


def args_at(s, at):
    """Split the argument list whose '(' is at s[at]; returns (args, index after ')')."""
    depth, start, out = 0, at + 1, []
    for i in range(at, len(s)):
        c = s[i]
        if c == "(":
            depth += 1
        elif c == ")":
            depth -= 1
            if not depth:
                out.append(s[start:i].strip())
                return out, i + 1
        elif c == "," and depth == 1:
            out.append(s[start:i].strip())
            start = i + 1
    raise ValueError("unbalanced")


def macro(s, name, make):
    out, at = [], 0
    for m in re.finditer(r"\b%s\(" % name, s):
        if m.start() < at:
            raise ValueError("nested " + name)
        a, end = args_at(s, m.end() - 1)
        t = re.match(r"\s*;([ \t]*return;)?", s[end:])
        if not t:
            raise ValueError("shape " + name)
        out += [s[at:m.start()], make(a, bool(t[1]))]
        at = end + t.end()
    return "".join(out) + s[at:]


def shifts(s):
    """Shifts were done one bit at a time to find the carry. Same results in one step."""
    n = 0
    for width in (32, 16, 8):
        full = {32: "0xFFFFFFFFu", 16: "0xFFFFu", 8: "0xFFu"}[width]
        top = "%du" % (width - 1)
        for body, new in (
                (r"uint32_t _shift_next_cf = _shift_value & 1u;\s*_shift_value >>= 1u;",
                 "_cf = (int)((_shift_value >> (_shift_count - 1u)) & 1u); _shift_value >>= _shift_count;"),
                (r"uint32_t _shift_next_cf = \(_shift_value >> %s\) & 1u;\s*_shift_value = \(_shift_value << 1u\) & %s;" % (top, full),
                 "_shift_value <<= _shift_count - 1u; _cf = (int)((_shift_value >> %s) & 1u); _shift_value = (_shift_value << 1u) & %s;" % (top, full))):
            s, k = re.subn(r"while \(_shift_count-- != 0u\) \{\s*%s\s*_cf = \(int\)_shift_next_cf;\s*\}" % body,
                           lambda m: "if (_shift_count != 0u) { %s }" % new, s)
            n += k
    s, k = re.subn(r"while \(_shift_count-- != 0u\) \{\s*uint32_t _shift_next_cf = _shift_value & 1u;\s*const uint32_t _shift_sign = "
                   r"_shift_value & \(1u << 31u\);\s*_shift_value = \(_shift_value >> 1u\) \| _shift_sign;\s*_cf = \(int\)_shift_next_cf;\s*\}",
                   "if (_shift_count != 0u) { _cf = (int)((_shift_value >> (_shift_count - 1u)) & 1u); "
                   "_shift_value = (uint32_t)((int32_t)_shift_value >> _shift_count); }", s)
    return s, n + k


# _ftol2: the CRT's float to integer conversion, called for every packed vertex.
NATIVE = {
    "002375B4": """void sub_002375B4(void)
{
    const double v = g_fp_stack[g_fp_top++ & 7u];
    const int64_t r = v > -9223372036854775808.0 && v < 9223372036854775808.0 ? (int64_t)v : (int64_t)0x8000000000000000ui64;
    g_eax = (uint32_t)r; g_edx = (uint32_t)((uint64_t)r >> 32);
    g_esp += 4u;
}""",
    # D3D's kick: hand the write position to the GPU. The write-cache flush in it is always done here.
    "0028E700": """void sub_0028E700(void)
{
    const uint32_t d = g_ecx, flags = GUEST_READ32(d + 8u);
    uint32_t put = (flags & 4u) ? GUEST_READ32(d + 0x770u) : GUEST_READ32(d);
    PUSH32(g_esp, g_esi);
    g_esi = d;
    if (!(flags & 0x2000u))
    {
        put &= 0x0FFFFFFFu;
        g_ecx = GUEST_READ32(d + 0x1C20u);
        g_edx = put;
        GUEST_WRITE32(g_ecx + 0x40u, put);
        g_eax = GUEST_READ32(0x00298ED0u);
        if (g_eax)
        {
            do { PUSH32(g_esp, 0u); sub_0028A060(); if (--g_k1TickLeft <= 0) k1rs18_tick_slow(); } while (g_eax);
            GUEST_WRITE32(d + 8u, GUEST_READ32(d + 8u) | 0x2000u);
        }
    }
    else
    {
        g_eax = GUEST_READ32(d) & 0x0FFFFFFFu;
        GUEST_WRITE32(d + 0x1C20u, 0x00298E80u);
        GUEST_WRITE32(0x00298EC0u, g_eax);
        GUEST_WRITE32(0x00298EC4u, g_eax);
        g_ecx = GUEST_READ32(d + 0x30u);
        g_eax = GUEST_READ32(d + 0x2Cu) - 2u;
        GUEST_WRITE32(g_ecx, g_eax);
        g_edx = GUEST_READ32(d + 0x2478u);
        GUEST_WRITE32(d + 0x1DE4u, g_edx);
    }
    POP32(g_esp, g_esi);
    g_esp += 4u;
}""",
    # Ground height at a map cell.
    "00146A10": """void sub_00146A10(void)
{
    const uint32_t x = GUEST_READ32(g_esp + 4u), y = GUEST_READ32(g_esp + 8u), m = GUEST_READ32(0x6432C4u), s = GUEST_READ32(0x6432D8u) & 31u;
    const uint32_t cell = ((uint32_t)((int32_t)(m & y) >> s) << (GUEST_READ32(0x6432E0u) & 31u)) + (uint32_t)((int32_t)(m & x) >> s);
    const uint32_t in = GUEST_READ32(0x6432B4u), heights = GUEST_READ32(0x64326Cu), at = GUEST_READ32(0x643274u) + cell * 4u;
    const uint32_t row = (cell << (GUEST_READ32(0x6432C8u) & 31u)) + heights + ((in & y) << s);
    const uint32_t shift = GUEST_READ8(at);
    const uint32_t low = (uint32_t)(int32_t)(int16_t)GUEST_READ16(at + 2u);
    const uint32_t h = ((uint32_t)GUEST_READ8((in & x) + row) << (shift & 31u)) + low;
    GUEST_WRITE32(g_esp + 8u, h);
    g_eax = low; g_ecx = (heights & 0xFFFFFF00u) | shift; g_edx = h;
    g_fp_stack[--g_fp_top & 7u] = (double)(int32_t)h * GUEST_READF32(0x643290u);
    g_esp += 4u;
}""",
    # One corner of a ground tile.
    "0021E390": """void sub_0021E390(void)
{
    const uint32_t e = g_esp, x = GUEST_READ32(e + 4u), y = GUEST_READ32(e + 8u), flags = GUEST_READ32(e + 0x14u), v = GUEST_READ32(0x85BEBCu);
    const uint32_t u = GUEST_READ32(e + 0xCu) << 11, w = GUEST_READ32(e + 0x10u) << 11;
    const double cell = GUEST_READF32(0x643284u), half = GUEST_READF32(0x2FC854u), scale = GUEST_READF32(0x643388u);
    const float z = (float)((double)(int32_t)y * cell - GUEST_READF32(0x643278u));
    double h;
    g_esp = e - 12u;
    GUEST_WRITE32(e - 12u, x); GUEST_WRITE32(e - 8u, y);
    PUSH32(g_esp, 0u);
    sub_00146A10();
    h = g_fp_stack[g_fp_top++ & 7u];
    GUEST_WRITE16(v, (uint16_t)((uint32_t)(int64_t)(((double)(int32_t)x * cell - GUEST_READF32(0x64327Cu) + half) * scale) + 0x8000u));
    GUEST_WRITE16(v + 2u, (uint16_t)((uint32_t)(int64_t)((GUEST_READF32(0x2FC858u) + h) * GUEST_READF32(0x64338Cu)) + 0x8000u));
    GUEST_WRITE16(v + 4u, (uint16_t)((uint32_t)(int64_t)((half + z) * scale) + 0x8000u));
    GUEST_WRITE32(v + 8u, ((flags >> 4) & 1u) * 0xFFu | ((flags & 1u) ? 0xFF000000u : 0u));
    GUEST_WRITE16(v + 0xCu, (uint16_t)u);
    GUEST_WRITE16(v + 0xEu, (uint16_t)w);
    GUEST_WRITE32(0x85BEBCu, v + 0x10u);
    g_eax = v; g_ecx = v; g_edx = w;
    g_esp = e + 4u;
}""",
    # Find a loaded ground tile by its number.
    "001EFFA0": """void sub_001EFFA0(void)
{
    const uint32_t t = g_ecx, key = GUEST_READ16(g_esp + 4u);
    const uint16_t* p = (const uint16_t*)k1f_ptr(t + 8u, 128u);
    const uint16_t raw = (uint16_t)((key << 8) | (key >> 8));
    uint32_t i = 0u;
    K1TICK(0x001EFFA0u, );
    if (p) while (i < 64u && p[i] != raw) ++i;
    else while (i < 64u && GUEST_READ16(t + 8u + i * 2u) != key) ++i;
    g_eax = 0u;
    if (i < 64u) { GUEST_WRITE8(t + 0x88u + i, 0u); g_eax = t + 0x108u + i * 0xB0u; }
    g_esp += 8u;
}""",
    # The two triangles of every cell in a ground tile. Each corner is worked out once; the title does it up to six times.
    "0021E480": """void sub_0021E480(void)
{
    const uint32_t e = g_esp, a = GUEST_READ32(e + 4u), b = GUEST_READ32(e + 8u), out = GUEST_READ32(e + 12u);
    uint32_t tile, s, n, X, Y, half, map, row, i, k, px[129], hz[2][129][2];
    g_ecx = GUEST_READ32(g_ecx + 0x14u);
    g_esp = e - 0x28u;
    PUSH32(g_esp, (a << 8) + b);
    PUSH32(g_esp, 0u);
    sub_001EFFA0();
    K1TICK(0x0021E480u, );
    tile = g_eax; n = GUEST_READ32(0x643304u);
    if (tile && (int32_t)n > 0)
    {
        const double cell = GUEST_READF32(0x643284u), mid = GUEST_READF32(0x2FC854u), scale = GUEST_READF32(0x643388u);
        const double up = GUEST_READF32(0x2FC858u), upscale = GUEST_READF32(0x64338Cu), x0 = GUEST_READF32(0x64327Cu), z0 = GUEST_READF32(0x643278u), hs = GUEST_READF32(0x643290u);
        const uint32_t m = GUEST_READ32(0x6432C4u), ms = GUEST_READ32(0x6432D8u) & 31u, my = GUEST_READ32(0x6432E0u) & 31u;
        const uint32_t in = GUEST_READ32(0x6432B4u), heights = GUEST_READ32(0x64326Cu), info = GUEST_READ32(0x643274u), cs = GUEST_READ32(0x6432C8u) & 31u;
        if (n > 128u) phase4c_escape(6u, 0x0021E480u, g_esp);
        s = GUEST_READ32(0x6432DCu) & 31u; X = a << s; Y = b << s; half = (uint32_t)((int32_t)n >> 1);
        map = GUEST_READ32(tile + 0x94u);
        for (i = 0u; i <= n; ++i)
            px[i] = ((uint32_t)(int64_t)(((double)(int32_t)(X + i) * cell - x0 + mid) * scale) + 0x8000u) & 0xFFFFu;
        for (row = 0u; row <= n; ++row)
        {
            const uint32_t y = Y + row, now = row & 1u;
            const float zf = (float)((double)(int32_t)y * cell - z0);
            const uint32_t z = ((uint32_t)(int64_t)((mid + zf) * scale) + 0x8000u) & 0xFFFFu;
            uint32_t was = 0xFFFFFFFFu, line = 0u, shift = 0u, low = 0u;
            for (i = 0u; i <= n; ++i)
            {
                const uint32_t x = X + i, c = ((uint32_t)((int32_t)(m & y) >> ms) << my) + (uint32_t)((int32_t)(m & x) >> ms);
                uint32_t h;
                if (c != was || !i)
                {
                    was = c; shift = GUEST_READ8(info + c * 4u) & 31u; low = (uint32_t)(int32_t)(int16_t)GUEST_READ16(info + c * 4u + 2u);
                    line = (c << cs) + heights + ((in & y) << ms);
                }
                h = ((uint32_t)GUEST_READ8((in & x) + line) << shift) + low;
                hz[now][i][0] = px[i] | (((uint32_t)(int64_t)((up + (double)(int32_t)h * hs) * upscale) + 0x8000u) << 16);
                hz[now][i][1] = z;
            }
            if (row)
            {
                const uint32_t (*p0)[2] = hz[now ^ 1u], (*p1)[2] = hz[now];
                const uint32_t line0 = map + (n + 1u) * (row - 1u), w1 = 0x0800u << 16;
                uint32_t c0 = GUEST_READ8(GUEST_READ8(line0) + 0x85BC48u), c2 = GUEST_READ8(GUEST_READ8(line0 + n + 1u) + 0x85BC48u);
                for (i = 0u; i < n; ++i)
                {
                    const uint32_t c1 = GUEST_READ8(GUEST_READ8(line0 + i + 1u) + 0x85BC48u), c3 = GUEST_READ8(GUEST_READ8(line0 + n + i + 2u) + 0x85BC48u);
                    const uint32_t both = ((c2 << 2) | c1) << 2, u0 = ((i - half) << 11) & 0xFFFFu, u1 = ((i + 1u - half) << 11) & 0xFFFFu;
                    for (k = 0u; k < 2u; ++k)
                    {
                        const uint32_t idx = both | (k ? c3 : c0), f = GUEST_READ16(idx * 4u + 0x85BB48u), at = GUEST_READ8(idx * 4u + 0x85BB4Au) * 8u + 0x3128F8u;
                        const uint32_t count = GUEST_READ16(at + 2u), v = (GUEST_READ16(at) + count) * 48u + out;
#define K1_CORNER(o, p, uv, fl) GUEST_WRITE32(v + (o), (p)[0]); GUEST_WRITE32(v + (o) + 4u, (p)[1] | (GUEST_READ16(v + (o) + 6u) << 16)); \\
                        GUEST_WRITE32(v + (o) + 8u, (((fl) >> 4) & 1u) * 0xFFu | (((fl) & 1u) ? 0xFF000000u : 0u)); GUEST_WRITE32(v + (o) + 12u, (uv));
                        if (!k)
                        {
                            K1_CORNER(0u, p0[i], u0, f)
                            K1_CORNER(16u, p1[i], u0 | w1, f >> 2)
                            K1_CORNER(32u, p0[i + 1u], u1, f >> 1)
                        }
                        else
                        {
                            K1_CORNER(0u, p0[i + 1u], u1, f >> 1)
                            K1_CORNER(16u, p1[i], u0 | w1, f >> 2)
                            K1_CORNER(32u, p1[i + 1u], u1 | w1, f)
                        }
#undef K1_CORNER
                        GUEST_WRITE16(at + 2u, (uint16_t)(count + 1u));
                        GUEST_WRITE32(0x85BEBCu, v + 48u);
                    }
                    c0 = c1; c2 = c3;
                }
            }
        }
    }
    g_esp = e + 16u;
}""",
    # Two writers of coloured, textured points (sprites and lines).
    "0020BDC0": """void sub_0020BDC0(void)
{
    const uint32_t v = GUEST_READ32(0x7AC7C4u), o = GUEST_READ32(0x7AC7D8u), c = GUEST_READ32(0x7AC7B4u);
    GUEST_WRITE32(v, GUEST_READ32(0x7AC7A8u)); GUEST_WRITE32(v + 4u, GUEST_READ32(0x7AC7ACu)); GUEST_WRITE32(v + 8u, GUEST_READ32(0x7AC7B0u));
    GUEST_WRITE32(v + 0xCu, c);
    GUEST_WRITE32(v + 0x10u, GUEST_READ32(0x7AC7B8u));
    recomp_xmm_loadss(xmm0v, 0x7AC7BCu);
    GUEST_WRITEF32(v + 0x14u, xmm0);
    GUEST_WRITE32(0x7AC7C4u, v + 0x18u);
    GUEST_WRITE16(o + 0x52u, (uint16_t)(GUEST_READ16(o + 0x52u) + 1u));
    g_eax = o; g_ecx = c; g_edx = v + 0x18u;
    g_esp += 4u;
}""",
    "0020D450": """void sub_0020D450(void)
{
    const uint32_t e = g_esp, v = GUEST_READ32(0x7AC7C4u);
    uint32_t c, o;
    g_ecx = v;
    if (v < GUEST_READ32(0x7AC7A4u))
    {
        c = GUEST_READ32(e + 0x10u);
        c = (c & 0xFF00FF00u) | ((c >> 16) & 0xFFu) | ((c & 0xFFu) << 16);
        recomp_xmm_loadss(xmm0v, e + 4u); recomp_xmm_loadss(xmm1v, e + 8u); recomp_xmm_loadss(xmm2v, e + 0xCu);
        GUEST_WRITE32(0x7AC7B4u, c);
        GUEST_WRITEF32(0x7AC7A8u, xmm0); GUEST_WRITEF32(0x7AC7ACu, xmm1); GUEST_WRITEF32(0x7AC7B0u, xmm2);
        GUEST_WRITEF32(v, xmm0); GUEST_WRITEF32(v + 4u, xmm1); GUEST_WRITEF32(v + 8u, xmm2);
        GUEST_WRITE32(v + 0xCu, c);
        o = GUEST_READ32(0x7AC7D8u);
        GUEST_WRITE32(0x7AC7C4u, v + 0x18u);
        GUEST_WRITE16(o + 0x52u, (uint16_t)(GUEST_READ16(o + 0x52u) + 1u));
        g_eax = o & 0xFFFFFF00u; g_edx = v + 0x18u;
        if (GUEST_READ8(0x7AC7A0u))
        {
            PUSH32(g_esp, 0u);
            sub_0020BDC0();
            GUEST_WRITE8(0x7AC7A0u, 0u);
        }
        GUEST_WRITE8(0x7AC7A1u, 1u);
    }
    g_esp = e + 20u;
}""",
    # Copy a 4x4 matrix.
    "00011D80": """void sub_00011D80(void)
{
    const uint32_t to = g_ecx, from = GUEST_READ32(g_esp + 4u);
    uint32_t i;
    if (k1f_ptr(from, 16u) && k1f_ptr(from + 48u, 16u) && k1f_ptr(to, 16u) && k1f_ptr(to + 48u, 16u) && !((to | from) & 3u) && (to >= from + 64u || from >= to + 64u))
    {
        const uint32_t* s = (const uint32_t*)(g_ram + from);
        uint32_t* d = (uint32_t*)(g_ram + to);
        for (i = 0u; i < 16u; i += 4u) { const uint32_t a = s[i], b = s[i + 1u], c = s[i + 2u], e = s[i + 3u]; d[i] = a; d[i + 1u] = b; d[i + 2u] = c; d[i + 3u] = e; }
        g_k1dirty[to >> 12] = 1u; g_k1dirty[(to + 63u) >> 12] = 1u;
    }
    else for (i = 0u; i < 64u; i += 4u) GUEST_WRITE32(to + i, GUEST_READ32(from + i));
    g_eax = to; g_edx = GUEST_READ32(to + 0x38u); g_ecx = GUEST_READ32(to + 0x3Cu);
    g_esp += 8u;
}""",
}


# ---- x87 stack slots in local variables, within straight-line code
FPREF = re.compile(r"\bfp_(push|popp|pop|top|st1|st)\(")
FPTEXT = re.compile(r"\bfp_\w+\(|\bg_fp_|\brecomp_x87_|\bk1x_")
BREAK = re.compile(r"\bsub_[0-9A-F]{8}\(|\bk1f_f\(|RECOMP_ICALL|RECOMP_ITAIL|frontier\(|K1TICK|_slow\(|^\w+: ;|^/\* loc_")


def x87(s):
    """Between labels, calls and jumps the stack depth is known: name each slot, and store what is left at the end."""
    out, depth = [], 0
    d, known, dirty, base, moved, used = 0, set(), set(), False, False, set()

    def flush(end):
        nonlocal d, known, dirty, base, moved
        r = []
        if base:
            r = ["g_fp_stack[(k1x_t + %du) & 7u] = k1x_%d;" % (k, k) for k in sorted(dirty)]
            if moved:
                r.append("g_fp_top = k1x_t + %du;" % (d & 7) if d >= 0 else "g_fp_top = k1x_t - %du;" % -d)
        dirty, moved = set(), False
        if end:
            d, known, base = 0, set(), False
        return ["    " + " ".join(r)] if r else []

    lines = s.split("\n")
    if any("g_fp_" in l and not l.lstrip().startswith("#") for l in lines):
        return s, 0
    for l in lines:
        if l.lstrip().startswith("#"):
            out.append(l)
            continue
        code = COMMENT.sub(" ", l)
        fp = FPREF.search(code)
        net = code.count("{") - code.count("}")
        # A label's comment form only marks a block nothing jumps to; the code just runs on.
        stop = BREAK.search(code)
        if stop or net > 0 or re.search(r"\bcase\b|\bdefault:", code):
            if fp and stop:
                return s, 0
            out += flush(bool(stop))
        if fp:
            if depth or re.search(r"\b(if|else|while|for|do|switch|return|goto)\b", code) or net:
                return s, 0
            pre, res, at = [], [], 0
            if not base:
                pre.append("k1x_t = g_fp_top;")
                base = True

            def need(k):
                if k not in known:
                    pre.append("k1x_%d = g_fp_stack[(k1x_t + %du) & 7u];" % (k, k))
                    known.add(k)
                used.add(k)
                return "k1x_%d" % k

            def walk(e):
                nonlocal d, moved
                r, at = [], 0
                while True:
                    m = FPREF.search(e, at)
                    if not m:
                        return "".join(r) + e[at:]
                    a, end = args_at(e, m.end() - 1)
                    r.append(e[at:m.start()])
                    at = end
                    w = m[1]
                    if w == "push":
                        v = walk(e[m.end():end - 1])
                        d -= 1
                        k = d & 7
                        known.add(k); dirty.add(k); used.add(k)
                        moved = True
                        r.append("(k1x_%d = (%s))" % (k, v))
                    elif w in ("pop", "popp"):
                        known.discard(d & 7); dirty.discard(d & 7)
                        d += 1
                        moved = True
                        r.append("(void)0")
                    else:
                        i = 0 if w == "top" else 1 if w == "st1" else int(a[0].rstrip("u"), 0)
                        k = (d + i) & 7
                        n = need(k)
                        if re.match(r"\s*(?:[-+*/]=|=(?!=))", e[at:]):
                            dirty.add(k)
                        r.append(n)
            try:
                new = walk(l)
            except ValueError:
                return s, 0
            if FPTEXT.search(re.sub(r"\bk1x_\w+|\brecomp_x87_\w+", "", COMMENT.sub(" ", new))):
                return s, 0
            # A pushed value whose slot is loaded on the same line would be read too early; loads are only for slots not yet written.
            if pre:
                out.append("    " + " ".join(pre))
            out.append(new)
        else:
            if re.search(r"\b(goto|return)\b", code) and not stop:
                if depth and (dirty or moved):
                    return s, 0
                out += flush(False)
            out.append(l)
        depth += net
        if stop:
            d, known, dirty, base, moved = 0, set(), set(), False, False
    if dirty or moved:
        out[-1:-1] = flush(True)
    if not used:
        return s, 0
    return "    uint32_t k1x_t;\n    double " + ", ".join("k1x_%d" % k for k in sorted(used)) + ";\n" + "\n".join(out), 1


# A one-time log line inside the sound code's filter upload.
PIXEL = re.compile(r"^    \{\n        static uint32_t pixel_\w+_entries=0u;.*?^    \}\n", re.M | re.S)


def loops(s):
    """Labels that something later in the text jumps back to."""
    where = {m[1]: m.start() for m in re.finditer(r"^(\w+): ;", s, re.M)}
    return {m[1] for m in re.finditer(r"\bgoto (\w+);", s) if m[1] in where and where[m[1]] < m.start()}


def ticks(s, out, keep):
    back = loops(s)
    first = [True]

    def label(m):
        entry, first[0] = first[0], False
        head = m[1] in back
        if not (entry or head or int(m[2], 16) in keep):
            return m[0][:m[0].index("    PHASE4C_BUDGET_TICK")]
        return m[0].replace("PHASE4C_BUDGET_TICK(0x%su);" % m[2],
                            "K1TICK(0x%su, %s);" % (m[2], out if head or not entry else ""))
    s = re.sub(r"^(\w+): ;[^\n]*\n    PHASE4C_BUDGET_TICK\(0x([0-9A-Fa-f]{8})u\);\n", label, s, flags=re.M)
    return s


def convert(body, keep):
    body = PIXEL.sub("", body)
    body = body.replace("uint32_t _icall_esp = g_esp;", "uint32_t _icall_esp = esp;")
    bare = re.sub(r'"[^"\n]*"', '""', COMMENT.sub(" ", body))
    bare = re.sub(r"^[ \t]*#[^\n]*", "", bare, flags=re.M)
    if re.search(r"\bg_e(ax|bx|cx|dx|si|di|sp)\b|\b__asm\b|[(,=]\s*&\s*e(ax|bx|cx|dx|si|di|sp)\b", bare):
        return None, "register global"
    if re.search(r"^[ \t]*(static |volatile )", bare, re.M):
        return None, "hand-written"
    for w in set(re.findall(r"\b([A-Za-z_]\w*)\s*\(", bare)):
        if not (w in PURE or w.startswith(("sub_", "recomp_xmm_", "recomp_mmx_")) or w in
                ("phase4c_direct_frontier", "PHASE6DJ_ICALL_SAFE", "RECOMP_ICALL_SAFE", "RECOMP_ITAIL", "RECOMP_RDTSC",
                 "phase6bh_pgraph_scoped_read32", "phase6bh_pgraph_scoped_write32", "recomp_guest_read32", "k1rs3_render_entry")):
            return None, w
    used = [r for r in REGS if re.search(r"\b%s\b" % r, bare)]
    if not used:
        return None, "no registers"
    rdtsc = "RECOMP_RDTSC" in bare
    if rdtsc:
        used = [r for r in REGS if r in used or r in ("eax", "edx")]
    wrote = [r for r in used if re.search(r"\b%s\s*(?:[-+*/%%&|^]|<<|>>)?=(?!=)|SET_\w+\(\s*%s\b|POP32\(\s*\w+\s*,\s*%s\b|(?:PUSH32|POP32)\(\s*%s\b|(?:\+\+|--)\s*%s\b|\b%s\s*(?:\+\+|--)"
                                          % ((r,) * 6), bare) or (rdtsc and r in ("eax", "edx"))]
    out = " ".join("g_%s = r_%s;" % (r, r) for r in wrote)
    back = " ".join("r_%s = g_%s;" % (r, r) for r in used)
    if any(not re.search(r"^\s*;", bare[m.end():]) for m in re.finditer(r"\bsub_[0-9A-F]{8}\(\)", bare)):
        return None, "call in expression"
    s = body
    s = re.sub(r"\b(%s)\b" % "|".join(REGS), r"r_\1", s)
    s = ticks(s, out, keep)
    s = re.sub(r"\)[ \t]*return;", ") { return; }", s)
    # Tail position first: nothing to read back.
    s = re.sub(r"(?<![\w])return;", "{ %s return; }" % out, s)
    ret = "{ %s return; }" % out

    def call(m):
        c = m[1]
        if c.startswith("phase4c"):                   # a function outside this file: the hash finds it without the log
            c = "{ const k1f_fn k1f_f = k1f_find(%s); if (k1f_f) k1f_f(); else %s; }" % (c[c.index("(") + 1:-1], c)
        return "{ %s %s; %s }" % (out, c, back)
    s = CALL.sub(call, s)

    def icall(a, tail):
        if len(a) != 3:
            raise ValueError("icall shape")
        return ("{ const uint32_t k1f_t = (uint32_t)(%s), k1f_s = (uint32_t)(%s); k1f_fn k1f_f = k1f_t < RAM_SIZE ? k1f_find(k1f_t) : 0; "
                "%s if (k1f_f) k1f_f(); else k1rs18_icall_slow((DWORD)(%s), k1f_t, k1f_s); %s }" % (a[1], a[2], out, a[0], back))

    def safe(a, tail):
        return "{ const uint32_t k1r_t = (uint32_t)(%s), k1r_s = (uint32_t)(%s); %s RECOMP_ICALL_SAFE(k1r_t, k1r_s); %s }" % (a[0], a[1], out, back)

    s = macro(s, "PHASE6DJ_ICALL_SAFE", icall)
    s = macro(s, "RECOMP_ICALL_SAFE", safe)
    at = 0
    while True:
        m = re.compile(r"\bRECOMP_ITAIL\(").search(s, at)
        if not m:
            break
        a, end = args_at(s, m.end() - 1)
        t = re.match(r"\s*;\s*" + re.escape(ret), s[end:])
        if not t:
            return None, "tail jump shape"
        new = "{ const uint32_t k1r_t = (uint32_t)(%s); %s RECOMP_ITAIL(k1r_t); return; }" % (a[0], out)
        s = s[:m.start()] + new + s[end + t.end():]
        at = m.start() + len(new)
    s = s.replace("RECOMP_RDTSC();", "{ const uint64_t k1r_c = xbox_ReadTimeStampCounter(); r_eax = (uint32_t)k1r_c; r_edx = (uint32_t)(k1r_c >> 32); }")
    # Leaf block copies: MMX registers never carry anything in or out.
    mm = sorted(set(re.findall(r"\bg_mm([0-7])\b|\bmm([0-7])\b", bare)))
    mm = sorted({a or b for a, b in mm})
    if mm and not re.search(r"\bsub_|ICALL|ITAIL|frontier", bare):
        s = re.sub(r"\b(?:g_)?mm([0-7])\b", r"r_mm\1", s)
        s = "    uint64_t " + ", ".join("r_mm%s = 0u" % k for k in mm) + ";\n" + s
    s = "    uint32_t " + ", ".join("r_%s = g_%s" % (r, r) for r in used) + ";\n" + s
    if not re.search(r"return; \}[^\n]*\n\s*(?:#undef[^\n]*\n\s*)*$", s):
        s += "    " + out + "\n"
    # The 360 compiler can crash on a label nothing jumps to.
    goes = set(re.findall(r"\bgoto (\w+)", s))
    s = re.sub(r"^(\w+): ;", lambda m: m[0] if m[1] in goes else "/* %s */" % m[1], s, flags=re.M)
    s, k = x87(s)
    convert.x87 += k
    return s, None


convert.x87 = 0


def run(text, keep=(0x0028ED6B,), need_ftol=True):
    """text: name -> source. Returns how many functions changed and why others did not."""
    done, left = 0, {}
    ftol = 0
    for n in text:
        if not n.endswith(".cpp") or "sub_" not in text[n]:
            continue

        text[n] = re.sub(r"^    extern [^\n]*\bphase6ch_apu_\w+\([^\n]*;\r?\n", "", text[n], flags=re.M)
        text[n], k = shifts(text[n].replace("\r\n", "\n"))
        run.shifts += k

        def one(m):
            nonlocal done, ftol
            if m[2] in NATIVE:
                ftol += 1
                calls = set(re.findall(r"\bsub_[0-9A-F]{8}\b", NATIVE[m[2]])) - {"sub_" + m[2]}
                return "".join("void %s(void);\n" % c for c in sorted(calls)) + NATIVE[m[2]]
            try:
                s, why = convert(m[3], set(keep))
            except ValueError as e:
                s, why = None, str(e)
            if s is None:
                left.setdefault(why, []).append(m[2])
                return m[0]
            done += 1
            return m[1] + "\n{\n" + s + "}"
        text[n] = FUNC.sub(one, text[n])
    if need_ftol and ftol != len(NATIVE):
        raise ValueError("Native replacements x%d" % ftol)
    return done, left


run.shifts = 0


FAST = r'''
/* ---- K1-RS21 fast paths */
extern BYTE g_k1dirty[RAM_SIZE >> 12];       /* a guest page was written since the drawing code looked */
#define K1TICK(va, out) do { s_phase6cpCurrentVa = (DWORD)(va); \
    if (--g_k1TickLeft <= 0) { out k1rs18_tick_slow(); } } while (0)
#undef RECOMP_TRACE_FUNC
#define RECOMP_TRACE_FUNC(va) do { if (s_traceCount < TRACE_CAPACITY) trace_func((DWORD)(va)); } while (0)
#undef PUSH32
#define PUSH32(sp, val) do { const uint32_t k1p_v = (uint32_t)(val); BYTE* k1p_p; (sp) -= 4u; k1p_p = k1f_ptr((sp), 4u); \
    if (k1p_p) __storewordbytereverse(k1p_v, 0, k1p_p); else recomp_guest_write32((sp), k1p_v); } while (0)
static __forceinline uint64_t k1f_r64(uint32_t a)
{ BYTE* p = k1f_ptr(a, 8u); return p ? (uint64_t)(uint32_t)__loadwordbytereverse(0, p) | ((uint64_t)(uint32_t)__loadwordbytereverse(4, p) << 32) : recomp_guest_read64(a); }
static __forceinline void k1f_w64(uint32_t a, uint64_t v)
{
    BYTE* p = k1f_ptr(a, 8u);
    if (!p) { recomp_guest_write64(a, v); return; }
    __storewordbytereverse((uint32_t)v, 0, p); __storewordbytereverse((uint32_t)(v >> 32), 4, p);
    g_k1dirty[a >> 12] = 1u; g_k1dirty[(a + 7u) >> 12] = 1u;
}
static __forceinline double k1f_rf64(uint32_t a) { union { uint64_t u; double f; } x; x.u = k1f_r64(a); return x.f; }
static __forceinline void k1f_wf64(uint32_t a, double v) { union { uint64_t u; double f; } x; x.f = v; k1f_w64(a, x.u); }
#undef GUEST_READ64
#undef GUEST_WRITE64
#undef GUEST_READF64
#undef GUEST_WRITEF64
#define GUEST_READ64(addr) k1f_r64((uint32_t)(addr))
#define GUEST_WRITE64(addr, value) k1f_w64((uint32_t)(addr), (uint64_t)(value))
#define GUEST_READF64(addr) k1f_rf64((uint32_t)(addr))
#define GUEST_WRITEF64(addr, value) k1f_wf64((uint32_t)(addr), (double)(value))
static __forceinline void k1f_loadss(float* d, uint32_t a)
{ uint32_t* w = (uint32_t*)d; w[0] = k1f_r32(a); w[1] = w[2] = w[3] = 0u; }
static __forceinline void k1f_xcopy(float* d, const float* s)
{ uint32_t* w = (uint32_t*)d; const uint32_t* v = (const uint32_t*)s; const uint32_t a = v[0], b = v[1], c = v[2], e = v[3]; w[0] = a; w[1] = b; w[2] = c; w[3] = e; }
static __forceinline void k1f_xzero(float* d) { uint32_t* w = (uint32_t*)d; w[0] = w[1] = w[2] = w[3] = 0u; }
static __forceinline void k1f_shufps(float* d, const float* s, uint32_t k)
{
    uint32_t* w = (uint32_t*)d; const uint32_t* v = (const uint32_t*)s;
    const uint32_t a = w[k & 3u], b = w[(k >> 2) & 3u], c = v[(k >> 4) & 3u], e = v[(k >> 6) & 3u];
    w[0] = a; w[1] = b; w[2] = c; w[3] = e;
}
static __forceinline void k1f_xload(float* d, uint32_t a)
{
    BYTE* p = k1f_ptr(a, 16u); uint32_t* w = (uint32_t*)d;
    if (!p) { recomp_xmm_load(d, a); return; }
    w[0] = __loadwordbytereverse(0, p); w[1] = __loadwordbytereverse(4, p); w[2] = __loadwordbytereverse(8, p); w[3] = __loadwordbytereverse(12, p);
}
static __forceinline void k1f_xstore(uint32_t a, const float* s)
{
    BYTE* p = k1f_ptr(a, 16u); const uint32_t* w = (const uint32_t*)s;
    if (!p) { recomp_xmm_store(a, s); return; }
    __storewordbytereverse(w[0], 0, p); __storewordbytereverse(w[1], 4, p); __storewordbytereverse(w[2], 8, p); __storewordbytereverse(w[3], 12, p);
    g_k1dirty[a >> 12] = 1u; g_k1dirty[(a + 15u) >> 12] = 1u;
}
/* The sound code's accessors: ordinary memory needs none of the register checks. */
static __forceinline uint8_t k1f_a8(uint32_t a) { return a < RAM_SIZE ? k1f_r8(a) : phase6ch_apu_read8(a); }
static __forceinline uint16_t k1f_a16(uint32_t a) { return a < RAM_SIZE ? k1f_r16(a) : phase6ch_apu_read16(a); }
static __forceinline uint32_t k1f_a32(uint32_t a) { return a < RAM_SIZE ? k1f_r32(a) : phase6ch_apu_read32(a); }
static __forceinline void k1f_aw8(uint32_t a, uint8_t v) { if (a < RAM_SIZE) k1f_w8(a, v); else phase6ch_apu_write8(a, v); }
static __forceinline void k1f_aw16(uint32_t a, uint16_t v) { if (a < RAM_SIZE) k1f_w16(a, v); else phase6ch_apu_write16(a, v); }
static __forceinline void k1f_aw32(uint32_t a, uint32_t v) { if (a < RAM_SIZE) k1f_w32(a, v); else phase6ch_apu_write32(a, v); }
#define phase6ch_apu_read8(a) k1f_a8((uint32_t)(a))
#define phase6ch_apu_read16(a) k1f_a16((uint32_t)(a))
#define phase6ch_apu_read32(a) k1f_a32((uint32_t)(a))
#define phase6ch_apu_write8(a, v) k1f_aw8((uint32_t)(a), (uint8_t)(v))
#define phase6ch_apu_write16(a, v) k1f_aw16((uint32_t)(a), (uint16_t)(v))
#define phase6ch_apu_write32(a, v) k1f_aw32((uint32_t)(a), (uint32_t)(v))
#define recomp_xmm_loadss k1f_loadss
#define recomp_xmm_copy k1f_xcopy
#define recomp_xmm_zero k1f_xzero
#define recomp_xmm_shufps k1f_shufps
#define recomp_xmm_load k1f_xload
#define recomp_xmm_store k1f_xstore
'''


def header(t, once):
    old = t[t.index("static __forceinline BYTE* k1f_ptr("):t.index("static __forceinline uint8_t k1f_r8(")]
    t = once(t, old, """extern BYTE g_k1dirty[];
static __forceinline BYTE* k1f_ptr(uint32_t a, uint32_t w)
{
    return a <= RAM_SIZE - 16u ? (BYTE*)0x60000000u + a : 0;        /* reserved pages are fenced by the memory protection: k1rs21_fence */
}
""")
    for w, op in (("8", "*p = v;"), ("16", "__storeshortbytereverse(v, 0, p);"), ("32", "__storewordbytereverse(v, 0, p);")):
        t = once(t, "if (p) %s else recomp_guest_write%s(a, v); }" % (op, w),
                 "if (p) { %s g_k1dirty[a >> 12] = 1u; } else recomp_guest_write%s(a, v); }" % (op, w))
    t = once(t, "static __forceinline k1f_fn k1f_find(uint32_t va)", FAST.lstrip("\n") + "static __forceinline k1f_fn k1f_find(uint32_t va)")
    return t


MATH = r"""
/* ---- K1-RS21: D3DX matrix routines on the vector unit. Odd addresses use the translated code. */
#include <vectorintrinsics.h>
static const __declspec(align(16)) uint32_t s_k1mSwap[4] = { 0x03020100u, 0x07060504u, 0x0B0A0908u, 0x0F0E0D0Cu };
static __forceinline BYTE* k1m_ptr(uint32_t a, uint32_t w)
{ return !(a & 15u) && k1f_ptr(a, 16u) && k1f_ptr(a + w - 16u, 16u) ? g_ram + a : 0; }
#define K1M_LOAD(p, i) __vperm(__lvx((p), (i)), __lvx((p), (i)), swap)
#define K1M_STORE(v, p, i) __stvx(__vperm((v), (v), swap), (p), (i))
static void sub_0022F5A7(void)                       /* out = a * b */
{
    const uint32_t o = GUEST_READ32(g_esp + 4u), a = GUEST_READ32(g_esp + 8u), b = GUEST_READ32(g_esp + 12u);
    BYTE *po = k1m_ptr(o, 64u), *pa = k1m_ptr(a, 64u), *pb = k1m_ptr(b, 64u);
    __vector4 swap, b0, b1, b2, b3, r[4];
    int i;
    if (!po || !pa || !pb) { k1m_slow_0022F5A7(); return; }
    swap = __lvx(s_k1mSwap, 0);
    b0 = K1M_LOAD(pb, 0); b1 = K1M_LOAD(pb, 16); b2 = K1M_LOAD(pb, 32); b3 = K1M_LOAD(pb, 48);
    for (i = 0; i < 4; ++i)
    {
        const __vector4 v = K1M_LOAD(pa, i * 16);
        r[i] = __vmaddfp(__vspltw(v, 3), b3, __vmaddfp(__vspltw(v, 2), b2, __vmaddfp(__vspltw(v, 1), b1, __vmulfp(__vspltw(v, 0), b0))));
    }
    K1M_STORE(r[0], po, 0); K1M_STORE(r[1], po, 16); K1M_STORE(r[2], po, 32); K1M_STORE(r[3], po, 48);
    k1d_mark(o, 64u);
    s_phase6cpCurrentVa = 0x0022F5A7u;
    g_ecx = g_eax = o; g_esp += 16u;
}
static void sub_0022F49E(void)                       /* point through a matrix; w other than 1 goes the long way */
{
    const uint32_t o = GUEST_READ32(g_esp + 4u), p = GUEST_READ32(g_esp + 8u), m = GUEST_READ32(g_esp + 12u);
    const float x = (float)GUEST_READF32(p), y = (float)GUEST_READF32(p + 4u), z = (float)GUEST_READF32(p + 8u);
    const float w = (x * (float)GUEST_READF32(m + 12u) + (float)GUEST_READF32(m + 60u)) + y * (float)GUEST_READF32(m + 28u) + z * (float)GUEST_READF32(m + 44u);
    float a, b, c;
    if (w != 1.0f) { k1m_slow_0022F49E(); return; }
    a = (x * (float)GUEST_READF32(m) + (float)GUEST_READF32(m + 48u)) + y * (float)GUEST_READF32(m + 16u) + z * (float)GUEST_READF32(m + 32u);
    b = (x * (float)GUEST_READF32(m + 4u) + (float)GUEST_READF32(m + 52u)) + y * (float)GUEST_READF32(m + 20u) + z * (float)GUEST_READF32(m + 36u);
    c = (x * (float)GUEST_READF32(m + 8u) + (float)GUEST_READF32(m + 56u)) + y * (float)GUEST_READF32(m + 24u) + z * (float)GUEST_READF32(m + 40u);
    GUEST_WRITEF32(o, a); GUEST_WRITEF32(o + 4u, b); GUEST_WRITEF32(o + 8u, c);
    s_phase6cpCurrentVa = 0x0022F49Eu;
    g_eax = o; g_esp += 16u;
}
static void sub_0022F6A5(void)                       /* transpose */
{
    const uint32_t o = GUEST_READ32(g_esp + 4u), a = GUEST_READ32(g_esp + 8u);
    BYTE *po = k1m_ptr(o, 64u), *pa = k1m_ptr(a, 64u);
    __vector4 swap, m0, m1, m2, m3, t0, t1, t2, t3;
    if (!po || !pa) { k1m_slow_0022F6A5(); return; }
    swap = __lvx(s_k1mSwap, 0);
    m0 = K1M_LOAD(pa, 0); m1 = K1M_LOAD(pa, 16); m2 = K1M_LOAD(pa, 32); m3 = K1M_LOAD(pa, 48);
    t0 = __vmrghw(m0, m2); t1 = __vmrghw(m1, m3); t2 = __vmrglw(m0, m2); t3 = __vmrglw(m1, m3);
    K1M_STORE(__vmrghw(t0, t1), po, 0); K1M_STORE(__vmrglw(t0, t1), po, 16);
    K1M_STORE(__vmrghw(t2, t3), po, 32); K1M_STORE(__vmrglw(t2, t3), po, 48);
    k1d_mark(o, 64u);
    s_phase6cpCurrentVa = 0x0022F6A5u;
    g_ecx = a; g_eax = o; g_esp += 12u;
}
static void sub_0022F9BC(void)                       /* quaternion to matrix */
{
    const uint32_t o = GUEST_READ32(g_esp + 4u), q = GUEST_READ32(g_esp + 8u);
    BYTE *po = k1m_ptr(o, 64u);
    __declspec(align(16)) float m[16];
    __vector4 swap;
    float x, y, z, w, x2, y2, z2;
    if (!po) { k1m_slow_0022F9BC(); return; }
    x = GUEST_READF32(q); y = GUEST_READF32(q + 4u); z = GUEST_READF32(q + 8u); w = GUEST_READF32(q + 12u);
    x2 = x + x; y2 = y + y; z2 = z + z;
    m[0] = 1.0f - y * y2 - z * z2; m[1] = x * y2 + w * z2; m[2] = x * z2 - w * y2; m[3] = 0.0f;
    m[4] = x * y2 - w * z2; m[5] = 1.0f - x * x2 - z * z2; m[6] = y * z2 + w * x2; m[7] = 0.0f;
    m[8] = x * z2 + w * y2; m[9] = y * z2 - w * x2; m[10] = 1.0f - x * x2 - y * y2; m[11] = 0.0f;
    m[12] = m[13] = m[14] = 0.0f; m[15] = 1.0f;
    swap = __lvx(s_k1mSwap, 0);
    K1M_STORE(__lvx(m, 0), po, 0); K1M_STORE(__lvx(m, 16), po, 16); K1M_STORE(__lvx(m, 32), po, 32); K1M_STORE(__lvx(m, 48), po, 48);
    k1d_mark(o, 64u);
    s_phase6cpCurrentVa = 0x0022F9BCu;
    g_eax = o; g_esp += 12u;
}
"""


def main_tail(t, header_text, once):
    """The translated functions at the end of main.cpp get the shards' fast memory access."""
    at = min(m.start() for m in FUNC.finditer(t) if t.count("\n", 0, m.start()) > 48000)
    a = header_text.index("static __forceinline BYTE* k1f_ptr(")
    b = header_text.index("static __forceinline void k1f_direct(")
    tail = t[at:]
    for va in ("0022F49E", "0022F5A7", "0022F6A5", "0022F9BC"):
        tail = once(tail, "static void sub_%s(void)\n{" % va, "static void k1m_slow_%s(void)\n{" % va)
    gen = {"main.cpp": tail}
    done, left = run(gen, need_ftol=False)
    protos = "".join("static void k1m_slow_%s(void);\n" % v for v in ("0022F49E", "0022F5A7", "0022F6A5", "0022F9BC"))
    fast = re.sub(r"^extern BYTE g_k1dirty\[[^\n]*\n", "", header_text[a:b], flags=re.M).replace("k1f_fn k1f_find", "recomp_func_t k1f_find")
    fast = "typedef recomp_func_t k1f_fn;\n" + fast
    return t[:at] + fast + protos + MATH + "\n" + gen["main.cpp"], done, left
