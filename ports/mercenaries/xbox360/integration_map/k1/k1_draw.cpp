/* K1-RS19: draws NV2A Kelvin work with the Xbox 360 D3D device.
 *
 * k1_nv2a.cpp reads the push buffer and calls k1dr_method() for every Kelvin
 * method. State lives in g_k1nvKelvin[]; this file only keeps the pieces that
 * need order (vertices, vertex programs, constants). Behaviour follows
 * src/nv2a/nv2a_pgraph_d3d11.c, itself based on xemu (LGPL v2+).
 * Not handled yet, and counted in the log: depth textures, point sprites,
 * colour keys and the PVIDEO overlay.
 */
#include "translated_runtime.h"
#include <d3dx9.h>
#include <xgraphics.h>
#include "k1_shaders.h"

extern uint32_t g_k1nvKelvin[0x2000 / 4];
extern D3DDevice *s_phase6bXenosDevice;
int k1nv_dma(uint32_t instance, uint32_t *base, uint32_t *limit);
uint32_t k1nv_scanout(void);
#define K(m) g_k1nvKelvin[(m) >> 2]
#define DEV  s_phase6bXenosDevice
static __forceinline uint32_t rd32(uint32_t a) { return __loadwordbytereverse(0, g_ram + a); }
static __forceinline uint32_t rd16(uint32_t a) { return (uint32_t)(uint16_t)__loadshortbytereverse(0, g_ram + a); }
static __forceinline float asf(uint32_t v) { union { uint32_t u; float f; } x; x.u = v; return x.f; }

/* ---- guest pages ---- */
/* Every guest store marks its page. Looking at a page moves the mark into a
 * stamp, so any number of cached copies can ask "written since I was made?". */
extern BYTE g_k1dirty[];
static uint32_t s_pageStamp[RAM_SIZE >> 12], s_pageClock = 1u;
static uint32_t newest_write(uint32_t at, uint32_t bytes)
{
    uint32_t p = at >> 12, last = (at + (bytes ? bytes - 1u : 0u)) >> 12, newest = 0u;
    for (; p <= last && p < RAM_SIZE >> 12; ++p) {
        if (g_k1dirty[p]) { g_k1dirty[p] = 0u; s_pageStamp[p] = ++s_pageClock; }
        if (s_pageStamp[p] > newest) newest = s_pageStamp[p];
    }
    return newest;
}

/* ---- counters ---- */
uint32_t g_k1drFrames;
static uint32_t s_draws, s_drawn, s_vertices, s_noTarget, s_noShader, s_noVertices, s_badVertex;
static uint32_t s_clears, s_partClears, s_uploads, s_resolves, s_evictions, s_shaders, s_shaderFails, s_restores;
static uint32_t s_badFormat[4], s_depthTex, s_surfaceLog, s_uploadFail;
#ifndef GPU_EDRAM_TILES
#define GPU_EDRAM_TILES 2048u
#endif

/* ---- time spent, in timebase ticks (49.875 MHz) ---- */
enum { T_DRAW, T_TEXTURE, T_SHADER, T_TARGET, T_VERTEX, T_STATE, T_SUBMIT, T_PRESENT, T_COUNT };
static uint64_t s_time[T_COUNT];
static uint32_t s_hashed;
#define TICK(var) const uint64_t var = __mftb()
#define TOOK(slot, from) (s_time[slot] += __mftb() - (from))
/* A few busy frames list their draws. */
static uint32_t s_busy, s_frameDraws, s_dump, s_dumped, s_heavy;
#define LISTING (s_busy == 5u || s_busy == 400u)

/* ---- ordered state ---- */
#define MAX_ELEMENTS 65536u
#define MAX_INLINE   (256u * 1024u)
static uint32_t s_program[136][4], s_programLoad, s_programDirty = 1u;
static float    s_constant[192][4];
static uint32_t s_samplerFor[4][4];       /* what each stage was last set to; [3] 0 = unknown */
static D3DIndexBuffer s_indexBuffer;
static uint32_t s_stateBound, s_wordsFor[19];
static float s_hostFor[4], s_scaleFor[4][4];
static const void *s_declFor, *s_vsFor, *s_psFor;
static uint32_t s_constantLoad, s_stateSet, s_constantLow, s_constantHigh = 192u, s_constantsFixed = 1u;
static float    s_attr[16][4];
static uint32_t s_mode, s_start, s_count, s_elements, s_inlineWords, s_immediate;
static uint32_t s_element[MAX_ELEMENTS];
static uint32_t s_inline[MAX_INLINE];      /* INLINE_ARRAY words, or immediate vertices */

/* ---- vertex ring ---- */
#define RING_HALF (6u * 1024u * 1024u)
static uint8_t *s_ring;
static uint32_t s_ringAt;
static DWORD s_ringFence[2];
static D3DVertexBuffer s_ringBuffer;

/* ---- surfaces ---- */
typedef struct Surface {
    uint32_t offset, w, h, pitch, depth, used, dirty, mark, resident, stamp, hidden;      /* hidden: never a finished picture */
    D3DSurface *rt;
    D3DTexture *tex;
} Surface;
static Surface s_surface[32];
static uint32_t s_edram, s_clock, s_stamp, s_depthReads, s_depthCopies;
static Surface *s_color, *s_zeta, *s_lastColor;
static D3DTexture *s_front[2];
static uint32_t s_frontW, s_frontH, s_frontAt;

/* ---- textures ---- */
typedef struct Texture {
    uint32_t offset, format, rect, pitch, palette, bytes, seen;
    uint64_t hash;
    D3DBaseTexture *tex;
} Texture;
#define TEXTURES 2048u
static Texture s_texture[TEXTURES];
static uint32_t s_textureBytes;
static uint32_t *s_scratch;
#define SCRATCH_BYTES (2048u * 2048u * 4u)

/* ---- shaders ---- */
typedef struct Shader { uint64_t key; uint32_t inputs; void *shader; int used; } Shader;
static Shader s_vs[512], s_ps[1024];
static char s_source[256 * 1024];
static D3DVertexShader *s_blitVs;
static D3DPixelShader *s_blitPs, *s_depthPs, *s_fillPs;
extern volatile uint32_t g_k1GpuWhere;            /* read by the profiler */
static int s_ready;

static uint64_t hash64(const void *p, uint32_t bytes, uint64_t h)
{
    const uint32_t *w = (const uint32_t *)p;
    uint32_t n = bytes / 4u;
    while (n--) { h ^= *w++; h *= 0x100000001B3ui64; h ^= h >> 29; }
    return h;
}

/* ================= shaders ================= */
typedef struct Compile { const char *source; int length; const char *profile; ID3DXBuffer *code; HRESULT hr; char error[240]; } Compile;

static DWORD WINAPI compile_thread(LPVOID arg)
{
    Compile *c = (Compile *)arg;
    ID3DXBuffer *errors = NULL;
    c->hr = D3DXCompileShader(c->source, (UINT)c->length, NULL, NULL, "main", c->profile, 0, &c->code, &errors, NULL);
    if (FAILED(c->hr) && errors) _snprintf(c->error, sizeof(c->error) - 1, "%s", (const char *)errors->GetBufferPointer());
    if (errors) errors->Release();
    return 0;
}

/* The HLSL compiler needs far more stack than the guest thread has. */
static void *compile(const char *source, int length, int pixel, uint64_t key)
{
    Compile c;
    char line[420];
    void *shader = NULL;
    HANDLE thread;
    const DWORD began = GetTickCount();
    memset(&c, 0, sizeof(c));
    c.source = source; c.length = length; c.profile = pixel ? "ps_3_0" : "vs_3_0"; c.hr = E_FAIL;
    thread = CreateThread(NULL, 1024 * 1024, compile_thread, &c, 0, NULL);
    if (thread) { WaitForSingleObject(thread, INFINITE); CloseHandle(thread); }
    ++s_shaders;
    if (SUCCEEDED(c.hr) && c.code)
        shader = pixel ? (void *)D3DDevice_CreatePixelShader((const DWORD *)c.code->GetBufferPointer())
                       : (void *)D3DDevice_CreateVertexShader((const DWORD *)c.code->GetBufferPointer());
    if (c.code) c.code->Release();
    if (!shader) ++s_shaderFails;
    if (!shader || s_shaders <= 24u) {
        char *p;
        for (p = c.error; *p; ++p) if (*p == '\n' || *p == '\r') *p = ' ';
        sprintf(line, "K1-RS19 SHADER: %s key=%08X%08X %s ms=%u hr=%08X %s", c.profile, (unsigned)(key >> 32), (unsigned)key,
                shader ? "ok" : "FAILED", (unsigned)(GetTickCount() - began), (unsigned)c.hr, c.error);
        trace(line);
    }
    return shader;
}

static Shader *find_shader(Shader *table, uint32_t size, uint64_t key)
{
    uint32_t i = (uint32_t)key & (size - 1u), n;
    for (n = 0u; n < size; ++n, i = (i + 1u) & (size - 1u))
        if (!table[i].used || table[i].key == key) return &table[i];
    return NULL;
}

static void dump_source(const char *name, uint64_t key, int length)
{
    char line[400], *p = s_source, *e;
    sprintf(line, "K1-RS19 SOURCE %s %08X", name, (unsigned)key);
    trace(line);
    if (length <= 0) return;
    for (; *p; p = e + 1) {
        e = strchr(p, '\n');
        if (!e) break;
        *e = 0;
        _snprintf(line, 399, "K1-RS19 S: %s", p); line[399] = 0;
        trace(line);
    }
}

static Shader *vertex_shader(void)
{
    static Shader *last;
    static uint32_t lastStart, lastMode;
    const uint32_t start = K(0x1EA0u), mode = K(0x1E94u) & 3u;
    uint32_t n;
    uint64_t key;
    Shader *s;
    if (last && !s_dump && !s_programDirty && lastStart == start && lastMode == mode) return last;
    if (mode != 2u) { n = 0u; key = 0x46495845443031ui64; }
    else {
        if (start >= 136u) return NULL;
        for (n = start; n < 135u && !(s_program[n][3] & 1u); ++n) {}
        n = n + 1u - start;
        key = hash64(s_program[start], n * 16u, 0xCBF29CE484222325ui64);
    }
    s = find_shader(s_vs, 512u, key);
    if (!s) return NULL;
    if (!s->used) {
        int length;
        s->used = 1; s->key = key;
        if (!n) { s->inputs = 0x1E19u; length = k1sh_vertex_fixed(s_source, sizeof(s_source)); }
        else {
            static NV2AVshProgram program;
            d3d8_vsh_parse((const DWORD *)s_program[start], (int)n, &program);
            s->inputs = program.inputs_read;
            if (!s->inputs) { program.inputs_read = 1u; s->inputs = 1u; }
            length = k1sh_vertex(&program, s_source, sizeof(s_source));
        }
        s->shader = length > 0 ? compile(s_source, length, 0, key) : NULL;
    }
    if (s_dump && n) {
        static NV2AVshProgram program;
        d3d8_vsh_parse((const DWORD *)s_program[start], (int)n, &program);
        dump_source("VS", key, k1sh_vertex(&program, s_source, sizeof(s_source)));
    }
    last = s; lastStart = start; lastMode = mode; s_programDirty = 0u;
    return s;
}

static Shader *pixel_shader(uint32_t enabled, uint32_t opaque, uint32_t kill, uint32_t depth)
{
    static NV2ACombinerState state;
    static NV2ACombinerState bare;
    K1PixelExtra x;
    uint32_t i;
    uint64_t key;
    Shader *s;
    static uint32_t have[40];
    static Shader *last;
    uint32_t now[40], n = 0u;
    for (i = 0u; i < 8u; ++i) { now[n++] = K(0xAC0u + i * 4u); now[n++] = K(0x260u + i * 4u); now[n++] = K(0x1E40u + i * 4u); now[n++] = K(0xAA0u + i * 4u); }
    now[n++] = K(0x1E60u) ^ (K(0x2A4u) ? 0x80000000u : 0u); now[n++] = K(0x288u); now[n++] = K(0x28Cu);
    now[n++] = K(0x1E70u); now[n++] = K(0x1E74u); now[n++] = K(0x1E78u); now[n++] = enabled | (opaque << 8) | (kill << 16); now[n++] = depth;
    if (last && !s_dump && !memcmp(now, have, sizeof(have))) return last;
    memcpy(have, now, sizeof(have));
    last = NULL;
    d3d8_combiners_from_nv2a_registers(K(0x1E60u), (const DWORD *)&K(0xAC0u), (const DWORD *)&K(0x260u),
        (const DWORD *)&K(0x1E40u), (const DWORD *)&K(0xAA0u), K(0x288u), K(0x28Cu),
        (const DWORD *)&K(0xA60u), (const DWORD *)&K(0xA80u), K(0x1E20u), K(0x1E24u),
        K(0x1E70u), K(0x1E74u), K(0x1E78u), &state);
    for (i = 0u; i < 4u; ++i)
        if (!(enabled & (1u << i)) && state.tex_mode[i] != NV2A_TEXMODE_PASSTHRU && state.tex_mode[i] != NV2A_TEXMODE_DOTPRODUCT)
            state.tex_mode[i] = NV2A_TEXMODE_NONE;
    x.fog = K(0x2A4u) ? 1u : 0u; x.opaque = opaque; x.alpha_kill = kill; x.depth = depth;
    x.screen = K(0x1E70u) == 0x4021u && (enabled & 7u) == 7u ? 2u : 0u;     /* sky */
    bare = state;
    memset(bare.c0, 0, sizeof(bare.c0)); memset(bare.c1, 0, sizeof(bare.c1));
    bare.final_c0 = bare.final_c1 = 0u;
    key = hash64(&x, sizeof(x), hash64(&bare, sizeof(bare), 0xCBF29CE484222325ui64));
    s = find_shader(s_ps, 1024u, key);
    if (!s) return NULL;
    if (!s->used) {
        const int length = k1sh_pixel(&state, &x, s_source, sizeof(s_source));
        s->used = 1; s->key = key;
        s->shader = length > 0 ? compile(s_source, length, 1, key) : NULL;
    }
    if (s_dump) dump_source("PS", key, k1sh_pixel(&state, &x, s_source, sizeof(s_source)));
    last = s;
    return s;
}

static void color4(uint32_t c, float *f)
{
    f[0] = ((c >> 16) & 255u) / 255.0f; f[1] = ((c >> 8) & 255u) / 255.0f;
    f[2] = (c & 255u) / 255.0f; f[3] = (c >> 24) / 255.0f;
}

/* ================= setup ================= */
static const char BLIT_VS[] =
    "void main(float4 p : TEXCOORD0, out float4 o : POSITION, out float2 t : TEXCOORD0) {"
    " o = float4(p.xy, 0, 1); t = p.zw; }";
static const char BLIT_PS[] =
    "sampler2D s : register(s0); float4 main(float2 t : TEXCOORD0) : COLOR0 { return tex2D(s, t); }";

static const char FILL_PS[] = "float4 c : register(c0); float4 main() : COLOR0 { return c; }";

static const char DEPTH_PS[] =
    "sampler2D s : register(s0); float4 main(float2 t : TEXCOORD0, out float d : DEPTH) : COLOR0 { d = tex2D(s, t).x; return 0; }";

static int setup(void)
{
    uint32_t i;
    if (s_ready) return s_ready > 0;
    if (!DEV) return 0;
    s_ready = -1;
    s_ring = (uint8_t *)XPhysicalAlloc(RING_HALF * 2u, MAXULONG_PTR, 4096, PAGE_READWRITE | PAGE_WRITECOMBINE);
    s_scratch = (uint32_t *)malloc(SCRATCH_BYTES);
    if (!s_ring || !s_scratch) { trace("K1-RS19 DRAW: out of memory at setup"); return 0; }
    XGSetVertexBufferHeader(RING_HALF * 2u, 0, D3DPOOL_DEFAULT, 0, &s_ringBuffer);
    XGOffsetResourceAddress(&s_ringBuffer, s_ring);
    XGSetIndexBufferHeader(RING_HALF * 2u, 0, D3DFMT_INDEX32, D3DPOOL_DEFAULT, 0, &s_indexBuffer);
    XGOffsetResourceAddress(&s_indexBuffer, s_ring);
    s_blitVs = (D3DVertexShader *)compile(BLIT_VS, sizeof(BLIT_VS) - 1, 0, 1u);
    s_blitPs = (D3DPixelShader *)compile(BLIT_PS, sizeof(BLIT_PS) - 1, 1, 2u);
    s_depthPs = (D3DPixelShader *)compile(DEPTH_PS, sizeof(DEPTH_PS) - 1, 1, 3u);
    s_fillPs = (D3DPixelShader *)compile(FILL_PS, sizeof(FILL_PS) - 1, 1, 4u);
    if (!s_blitVs || !s_blitPs || !s_depthPs || !s_fillPs) return 0;
    for (i = 0u; i < 16u; ++i) s_attr[i][3] = 1.0f;
    s_ready = 1;
    trace("K1-RS19 DRAW: ready");
    return 1;
}

static D3DVertexDeclaration *declaration(uint32_t inputs)
{
    static uint32_t masks[64];
    static D3DVertexDeclaration *decls[64];
    static uint32_t count;
    D3DVERTEXELEMENT9 e[17];
    static const D3DVERTEXELEMENT9 end = D3DDECL_END();
    uint32_t i, n = 0u;
    for (i = 0u; i < count; ++i) if (masks[i] == inputs) return decls[i];
    if (count == 64u) return NULL;
    for (i = 0u; i < 16u; ++i)
        if (inputs & (1u << i)) {
            memset(&e[n], 0, sizeof(e[n]));
            e[n].Offset = (WORD)(n * 16u);
            e[n].Type = D3DDECLTYPE_FLOAT4;
            e[n].Usage = D3DDECLUSAGE_TEXCOORD;
            e[n].UsageIndex = (BYTE)i;
            ++n;
        }
    e[n] = end;
    masks[count] = inputs;
    return decls[count++] = D3DDevice_CreateVertexDeclaration(e);
}

/* ---- vertices in the title's own layout ---- */
/* Xenos fetches the same packed formats. Swapping each word is all the data needs. */
#define DECL2(f, n, x, y, z, w) MAKED3DDECLTYPE2(GPUVERTEXFORMAT_##f, GPUENDIAN_8IN32, GPUVERTEXSIGN_SIGNED, GPUNUMFORMAT_##n, GPUSWIZZLE_##x, GPUSWIZZLE_##y, GPUSWIZZLE_##z, GPUSWIZZLE_##w)
typedef struct Raw { uint32_t inputs, fixed, stride, base, layout[16]; D3DVertexDeclaration *decl; } Raw;
static uint32_t raw_type(uint32_t type, uint32_t size)
{
    switch (type << 4 | size) {
    case 0x21u: return D3DDECLTYPE_FLOAT1;
    case 0x22u: return D3DDECLTYPE_FLOAT2;
    case 0x23u: return D3DDECLTYPE_FLOAT3;
    case 0x24u: return D3DDECLTYPE_FLOAT4;
    case 0x04u: return D3DDECLTYPE_D3DCOLOR;
    case 0x44u: return D3DDECLTYPE_UBYTE4N;
    case 0x11u: return DECL2(16_16, FRACTION, X, 0, 0, 1);
    case 0x12u: return DECL2(16_16, FRACTION, X, Y, 0, 1);
    case 0x13u: return DECL2(16_16_16_16, FRACTION, X, Y, Z, 1);
    case 0x14u: return DECL2(16_16_16_16, FRACTION, X, Y, Z, W);
    case 0x51u: return DECL2(16_16, INTEGER, X, 0, 0, 1);
    case 0x52u: return DECL2(16_16, INTEGER, X, Y, 0, 1);
    case 0x53u: return DECL2(16_16_16_16, INTEGER, X, Y, Z, 1);
    case 0x54u: return DECL2(16_16_16_16, INTEGER, X, Y, Z, W);
    case 0x61u: case 0x62u: case 0x63u: case 0x64u: return D3DDECLTYPE_HEND3N;
    }
    return 0u;
}
static uint32_t s_rawNo[4], s_rawDraws, s_rawVertices;
/* Describe the bound arrays as one interleaved run; 0 when they are not one. */
static int raw_layout(Raw *r, uint32_t inputs, const uint32_t *offsets, uint32_t stride)
{
    static Raw cache[128];
    static uint32_t count, last;
    uint32_t i, lo = 0xFFFFFFFFu, at[16], n = 0u, slot = 0u;
    D3DVERTEXELEMENT9 e[17];
    static const D3DVERTEXELEMENT9 end = D3DDECL_END();
    memset(r, 0, sizeof(*r));
    r->inputs = inputs;
    for (i = 0u; i < 16u; ++i) {
        const uint32_t f = K(0x1760u + i * 4u), size = (f >> 4) & 15u, step = offsets ? stride : f >> 8;
        if (!(inputs & (1u << i))) continue;
        if (!size) { r->fixed |= 1u << i; continue; }
        if (offsets) at[i] = offsets[i];
        else {
            uint32_t base = 0u, limit = 0u;
            const uint32_t o = K(0x1720u + i * 4u);
            k1nv_dma(K(o >> 31 ? 0x1A0u : 0x19Cu), &base, &limit);
            at[i] = (base + (o & 0x7FFFFFFFu)) & 0x07FFFFFFu;
            if (at[i] >= RAM_SIZE) { ++s_rawNo[0]; return 0; }
        }
        if (!step || step > 252u || (step & 3u) || (r->stride && r->stride != step)) { ++s_rawNo[1]; return 0; }
        r->stride = step;
        r->layout[i] = raw_type(f & 15u, size);
        if (!r->layout[i]) { ++s_rawNo[2]; return 0; }
        if (at[i] < lo) lo = at[i];
    }
    if (!r->stride || (lo & 3u)) { ++s_rawNo[3]; return 0; }
    r->base = lo;
    for (i = 0u; i < 16u; ++i)
        if (r->layout[i]) {
            const uint32_t o = at[i] - lo;
            if (o >= r->stride || (o & 3u)) { ++s_rawNo[3]; return 0; }
            r->layout[i] = (r->layout[i] & 0x00FFFFFFu) | o << 24;          /* a type is 22 bits */
        }
    for (n = 0u; n < count; ++n) {
        const Raw *c = &cache[(last + n) % count];
        if (c->inputs == r->inputs && c->fixed == r->fixed && !memcmp(c->layout, r->layout, sizeof(r->layout))) {
            last = (last + n) % count; r->decl = c->decl; return 1;
        }
    }
    if (count == 128u) return 0;
    for (n = 0u, i = 0u; i < 16u; ++i) {
        if (!(inputs & (1u << i))) continue;
        memset(&e[n], 0, sizeof(e[n]));
        if (r->fixed & (1u << i)) { e[n].Stream = 1; e[n].Offset = (WORD)(slot++ * 16u); e[n].Type = D3DDECLTYPE_FLOAT4; }
        else { e[n].Offset = (WORD)(r->layout[i] >> 24); e[n].Type = r->layout[i] & 0x00FFFFFFu; }
        e[n].Usage = D3DDECLUSAGE_TEXCOORD;
        e[n].UsageIndex = (BYTE)i;
        ++n;
    }
    e[n] = end;
    r->decl = D3DDevice_CreateVertexDeclaration(e);
    if (!r->decl) return 0;
    cache[count] = *r; last = count++;
    return 1;
}

/* Copy words from little-endian guest memory, turning each round. `to` is 16-byte aligned. */
static void copy_words(void *to, const uint8_t *from, uint32_t bytes)
{
    static const __declspec(align(16)) uint8_t turn[16] = { 3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12 };
    const __vector4 t = __lvx(turn, 0);
    uint8_t *d = (uint8_t *)to;
    uint32_t n = (bytes + 15u) >> 4;
    while (n >= 4u) {
        __vector4 a, b, c, e;
        __dcbt(256, from);
        a = __vor(__lvlx(from, 0), __lvrx(from, 16)); b = __vor(__lvlx(from, 16), __lvrx(from, 32));
        c = __vor(__lvlx(from, 32), __lvrx(from, 48)); e = __vor(__lvlx(from, 48), __lvrx(from, 64));
        __stvx(__vperm(a, a, t), d, 0); __stvx(__vperm(b, b, t), d, 16);
        __stvx(__vperm(c, c, t), d, 32); __stvx(__vperm(e, e, t), d, 48);
        from += 64; d += 64; n -= 4u;
    }
    for (; n; --n, from += 16, d += 16) {
        const __vector4 a = __vor(__lvlx(from, 0), __lvrx(from, 16));
        __stvx(__vperm(a, a, t), d, 0);
    }
}

static float *ring(uint32_t bytes, uint32_t *offset)
{
    uint32_t half = s_ringAt >= RING_HALF;
    if (bytes > RING_HALF) return NULL;
    if (s_ringAt + bytes > (half + 1u) * RING_HALF) {
        s_ringFence[half] = D3DDevice_InsertFence(DEV);
        half ^= 1u;
        s_ringAt = half * RING_HALF;
        if (s_ringFence[half]) D3DDevice_BlockOnFence(s_ringFence[half]);
        D3DDevice_InvalidateGpuCache(DEV, s_ring + s_ringAt, RING_HALF, 0);
    }
    *offset = s_ringAt;
    s_ringAt += (bytes + 31u) & ~31u;
    return (float *)(s_ring + *offset);
}

/* ================= surfaces ================= */
static uint32_t surface_mark(uint32_t offset, uint32_t bytes)
{
    uint32_t i, h = 2166136261u, step = (bytes / 256u) & ~3u;
    if (offset + bytes > RAM_SIZE) return 0u;
    for (i = 0u; i < 256u; ++i) h = (h ^ rd32(offset + i * step)) * 16777619u;
    return h;
}

static D3DSurface *s_boundColor, *s_boundZeta;       /* NULL colour: unknown */
static void bind_raw(Surface *c, Surface *z)
{
    D3DVIEWPORT9 vp;
    s_boundColor = c->rt; s_boundZeta = z ? z->rt : NULL;
    D3DDevice_SetRenderTarget(DEV, 0, c->rt);
    D3DDevice_SetDepthStencilSurface(DEV, z ? z->rt : NULL);
    vp.X = vp.Y = 0; vp.Width = c->w; vp.Height = c->h; vp.MinZ = 0.0f; vp.MaxZ = 1.0f;
    D3DDevice_SetViewport(DEV, &vp);
}

static int ensure_texture(Surface *s)
{
    if (!s->tex) s->tex = (D3DTexture *)D3DDevice_CreateTexture(s->w, s->h, 1, 1, 0,
        s->depth ? D3DFMT_D24S8 : D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, D3DRTYPE_TEXTURE);
    return s->tex != NULL;
}

static void unbind_textures(void)
{
    uint32_t i;
    for (i = 0u; i < 4u; ++i) D3DDevice_SetTexture_Inline(DEV, i, NULL);
}

static void resolve(Surface *s)
{
    if (!s->resident || !s->dirty || !ensure_texture(s)) return;
    unbind_textures();
    if (s->depth) {
        s_boundColor = NULL; D3DDevice_SetRenderTarget(DEV, 0, NULL);
        D3DDevice_SetDepthStencilSurface(DEV, s->rt);
    } else bind_raw(s, NULL);
    D3DDevice_Resolve(DEV, s->depth ? D3DRESOLVE_DEPTHSTENCIL : D3DRESOLVE_RENDERTARGET0, NULL, s->tex, NULL, 0, 0, NULL, 1.0f, 0, NULL);
    s->dirty = 0u;
    ++s_resolves;
}

static void blit(D3DBaseTexture *tex, uint32_t w, uint32_t h, int depth)
{
    static const float quad[4][4] = { { -1, 1, 0, 0 }, { 1, 1, 1, 0 }, { 1, -1, 1, 1 }, { -1, -1, 0, 1 } };
    RECT rc;
    uint32_t at;
    float *v = ring(sizeof(quad), &at);
    s_stateSet = s_stateBound = 0u; s_samplerFor[0][3] = 0u;
    memcpy(v, quad, sizeof(quad));
    rc.left = rc.top = 0; rc.right = w; rc.bottom = h;
    D3DDevice_SetScissorRect(DEV, &rc);
    D3DDevice_SetRenderState(DEV, D3DRS_HALFPIXELOFFSET, TRUE);
    D3DDevice_SetRenderState(DEV, D3DRS_ZENABLE, depth ? TRUE : FALSE);
    D3DDevice_SetRenderState(DEV, D3DRS_ZWRITEENABLE, depth ? TRUE : FALSE);
    D3DDevice_SetRenderState(DEV, D3DRS_ZFUNC, D3DCMP_ALWAYS);
    D3DDevice_SetRenderState(DEV, D3DRS_STENCILENABLE, FALSE);
    D3DDevice_SetRenderState(DEV, D3DRS_ALPHABLENDENABLE, FALSE);
    D3DDevice_SetRenderState(DEV, D3DRS_ALPHATESTENABLE, FALSE);
    D3DDevice_SetRenderState(DEV, D3DRS_CULLMODE, D3DCULL_NONE);
    D3DDevice_SetRenderState(DEV, D3DRS_COLORWRITEENABLE, depth ? 0 : 15);
    D3DDevice_SetTexture_Inline(DEV, 0, tex);
    D3DDevice_SetSamplerState(DEV, 0, D3DSAMP_MINFILTER, depth ? D3DTEXF_POINT : D3DTEXF_LINEAR);
    D3DDevice_SetSamplerState(DEV, 0, D3DSAMP_MAGFILTER, depth ? D3DTEXF_POINT : D3DTEXF_LINEAR);
    D3DDevice_SetSamplerState(DEV, 0, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
    D3DDevice_SetSamplerState(DEV, 0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
    D3DDevice_SetSamplerState(DEV, 0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
    D3DDevice_SetVertexDeclaration(DEV, declaration(1u));
    D3DDevice_SetVertexShader(DEV, s_blitVs);
    D3DDevice_SetPixelShader(DEV, depth ? s_depthPs : s_blitPs);
    D3DDevice_SetStreamSource_Inline(DEV, 0, &s_ringBuffer, at, 16);
    D3DDevice_DrawVertices(DEV, D3DPT_QUADLIST, 0, 4);
}

/* Give a surface its own EDRAM. When EDRAM is full, save everything and restart. */
static int reside(Surface *s, Surface *keep)
{
    D3DSURFACE_PARAMETERS p;
    const D3DFORMAT format = s->depth ? D3DFMT_D24S8 : D3DFMT_A8R8G8B8;
    const uint32_t tiles = XGSurfaceSize(s->w, s->h, format, D3DMULTISAMPLE_NONE);
    uint32_t i;
    if (s->resident) return 1;
    if (tiles > GPU_EDRAM_TILES) return 0;
    if (s_edram + tiles > GPU_EDRAM_TILES) {
        for (i = 0u; i < 32u; ++i) if (s_surface[i].resident) resolve(&s_surface[i]);
        s_boundColor = NULL; D3DDevice_SetRenderTarget(DEV, 0, NULL);
        D3DDevice_SetDepthStencilSurface(DEV, NULL);
        for (i = 0u; i < 32u; ++i) {
            if (s_surface[i].rt) { s_surface[i].rt->Release(); s_surface[i].rt = NULL; }
            s_surface[i].resident = 0u;
        }
        s_edram = 0u;
        ++s_evictions;
        if (keep && !reside(keep, NULL)) return 0;
        if (s_edram + tiles > GPU_EDRAM_TILES) return 0;
    }
    memset(&p, 0, sizeof(p));
    p.Base = s_edram;
    p.HierarchicalZBase = 0xFFFFFFFFu;            /* no hierarchical Z */
    s->rt = D3DDevice_CreateSurface(s->w, s->h, format, D3DMULTISAMPLE_NONE, &p);
    if (!s->rt) return 0;
    s_edram += tiles;
    s->resident = 1u;
    if (s->depth && s->tex && s->stamp && keep) {
        unbind_textures();
        bind_raw(keep, s);
        blit(s->tex, s->w, s->h, 1);
        unbind_textures();
        ++s_restores;
    }
    if (!s->depth && s->tex) {
        unbind_textures();
        bind_raw(s, NULL);
        blit(s->tex, s->w, s->h, 0);
        unbind_textures();
        ++s_restores;
    }
    return 1;
}

static Surface *surface(uint32_t offset, uint32_t w, uint32_t h, uint32_t pitch, uint32_t depth)
{
    uint32_t i, pick = 0u;
    Surface *s;
    for (i = 0u; i < 32u; ++i) {
        s = &s_surface[i];
        if (s->w && s->offset == offset && s->depth == depth && s->pitch == pitch && s->w >= w && s->h >= h &&
            (!depth || (s->w == w && s->h == h))) { s->used = ++s_clock; return s; }
    }
    for (i = 0u; i < 32u; ++i) {
        if (!s_surface[i].w) { pick = i; break; }
        if (&s_surface[i] != s_color && s_surface[i].used < s_surface[pick].used) pick = i;
    }
    s = &s_surface[pick];
    if (s->rt) { s_boundColor = NULL; D3DDevice_SetRenderTarget(DEV, 0, NULL); D3DDevice_SetDepthStencilSurface(DEV, NULL); s->rt->Release(); }
    if (s->tex) { D3DDevice_BlockUntilIdle(DEV); s->tex->Release(); }
    if (s_lastColor == s) s_lastColor = NULL;
    memset(s, 0, sizeof(*s));
    s->offset = offset; s->w = w; s->h = h; s->pitch = pitch; s->depth = depth; s->used = ++s_clock;
    if (s_surfaceLog < 24u) {
        char line[160];
        ++s_surfaceLog;
        sprintf(line, "K1-RS19 SURFACE: %s offset=%08X %ux%u pitch=%u format=%08X", depth ? "depth" : "color", offset, w, h, pitch, K(0x208u));
        trace(line);
    }
    return s;
}

static int bind_targets(int needDepth)
{
    const uint32_t format = K(0x208u), color = format & 15u, aa = (format >> 12) & 15u;
    const uint32_t bpp = color == 9u ? 1u : (color <= 3u || color == 10u) ? 2u : 4u;
    const uint32_t clipH = K(0x200u), clipV = K(0x204u);
    uint32_t w = (clipH & 0xFFFFu) + (clipH >> 16), h = (clipV & 0xFFFFu) + (clipV >> 16);
    uint32_t base = 0u, limit = 0u, colorAt, zetaAt;
    const uint32_t pitch = K(0x20Cu) & 0xFFFFu;
    if (!setup() || !w || !h) return 0;
    if (((format >> 8) & 15u) == 2u) { w = 1u << ((format >> 16) & 15u); h = 1u << ((format >> 24) & 15u); }
    else {
        const uint32_t pw = pitch / bpp / (aa ? 2u : 1u);
        if (pw >= w && pw <= 1280u) w = pw;
        if (w == 640u && h < 480u) h = 480u;
    }
    if (w > 1280u || h > 1024u) return 0;
    k1nv_dma(K(0x194u), &base, &limit); colorAt = (base + K(0x210u)) & 0x03FFFFFFu;
    base = 0u; k1nv_dma(K(0x198u), &base, &limit); zetaAt = (base + K(0x214u)) & 0x03FFFFFFu;
    s_color = surface(colorAt, w, h, pitch, 0u);
    s_zeta = needDepth ? surface(zetaAt, s_color->w, s_color->h, K(0x20Cu) >> 16, 1u) : NULL;
    if (!reside(s_color, NULL)) return 0;
    if (s_zeta && !reside(s_zeta, s_color)) s_zeta = NULL;
    if (!s_color->resident && !reside(s_color, s_zeta)) return 0;
    if (s_boundColor != s_color->rt || s_boundZeta != (s_zeta ? s_zeta->rt : NULL)) bind_raw(s_color, s_zeta);
    return 1;
}

static void depth_touched(void)
{
    s_zeta->dirty = 1u;
    s_zeta->stamp = ++s_stamp;
}

static void touched(void)
{
    if (!s_color->dirty) s_color->mark = surface_mark(s_color->offset, s_color->pitch * s_color->h);
    s_color->dirty = 1u;
    s_color->stamp = ++s_stamp;
    s_color->hidden = ((K(0x208u) >> 12) & 15u) != 0u || s_color->w < 640u;
    s_lastColor = s_color;
}

static void scissor(void)
{
    const uint32_t h = K(0x200u), v = K(0x204u);
    uint32_t x0 = h & 0xFFFFu, x1 = x0 + (h >> 16), y0 = v & 0xFFFFu, y1 = y0 + (v >> 16);
    RECT rc;
    if (!K(0x2B4u) && K(0x2C0u) && K(0x2E0u)) {
        const uint32_t wh = K(0x2C0u), wv = K(0x2E0u);
        if ((wh & 0xFFFu) > x0) x0 = wh & 0xFFFu;
        if (((wh >> 16) & 0xFFFu) + 1u < x1) x1 = ((wh >> 16) & 0xFFFu) + 1u;
        if ((wv & 0xFFFu) > y0) y0 = wv & 0xFFFu;
        if (((wv >> 16) & 0xFFFu) + 1u < y1) y1 = ((wv >> 16) & 0xFFFu) + 1u;
    }
    if (x1 > s_color->w) x1 = s_color->w;
    if (y1 > s_color->h) y1 = s_color->h;
    if (x1 < x0) x1 = x0;
    if (y1 < y0) y1 = y0;
    rc.left = x0; rc.top = y0; rc.right = x1; rc.bottom = y1;
    D3DDevice_SetScissorRect(DEV, &rc);
    D3DDevice_SetRenderState(DEV, D3DRS_SCISSORTESTENABLE, TRUE);
}

/* Clear only some colour channels (the title resets alpha alone to mask its map). */
static void fill(const D3DRECT *rc, uint32_t v, uint32_t argb)
{
    static const float quad[4][4] = { { -1, 1, 0, 0 }, { 1, 1, 1, 0 }, { 1, -1, 1, 1 }, { -1, -1, 0, 1 } };
    float c[4], *q;
    uint32_t at;
    RECT s;
    q = ring(sizeof(quad), &at);
    memcpy(q, quad, sizeof(quad));
    s.left = rc->x1; s.top = rc->y1; s.right = rc->x2; s.bottom = rc->y2;
    color4(argb, c);
    s_stateSet = s_stateBound = 0u;
    D3DDevice_SetScissorRect(DEV, &s);
    D3DDevice_SetRenderState(DEV, D3DRS_SCISSORTESTENABLE, TRUE);
    D3DDevice_SetRenderState(DEV, D3DRS_ZENABLE, FALSE);
    D3DDevice_SetRenderState(DEV, D3DRS_ZWRITEENABLE, FALSE);
    D3DDevice_SetRenderState(DEV, D3DRS_STENCILENABLE, FALSE);
    D3DDevice_SetRenderState(DEV, D3DRS_ALPHABLENDENABLE, FALSE);
    D3DDevice_SetRenderState(DEV, D3DRS_ALPHATESTENABLE, FALSE);
    D3DDevice_SetRenderState(DEV, D3DRS_CULLMODE, D3DCULL_NONE);
    D3DDevice_SetRenderState(DEV, D3DRS_COLORWRITEENABLE, ((v >> 4) & 15u));      /* same order: R G B A */
    D3DDevice_SetVertexDeclaration(DEV, declaration(1u));
    D3DDevice_SetVertexShader(DEV, s_blitVs);
    D3DDevice_SetPixelShader(DEV, s_fillPs);
    D3DDevice_SetPixelShaderConstantF(DEV, 0, c, 1);
    D3DDevice_SetStreamSource_Inline(DEV, 0, &s_ringBuffer, at, 16);
    D3DDevice_DrawVertices(DEV, D3DPT_QUADLIST, 0, 4);
}

static void clear(uint32_t v)
{
    const uint32_t h = K(0x1D98u), r = K(0x1D9Cu), zs = K(0x1D8Cu);
    D3DRECT rc;
    DWORD flags = 0u;
    int part = 0;
    float z;
    ++s_clears;
    if (LISTING) {
        char line[200];
        sprintf(line, "K1-RS19 LIST: f=%u CLEAR %08X color=%08X zs=%08X rect=%08X/%08X rt=%08X", g_k1drFrames, v, K(0x1D90u), zs, h, r, K(0x210u));
        trace(line);
    }
    if ((v & 0xF0u) == 0xF0u) flags |= D3DCLEAR_TARGET;
    else if (v & 0xF0u) { ++s_partClears; part = 1; }
    if (v & 1u) flags |= D3DCLEAR_ZBUFFER;
    if (v & 2u) flags |= D3DCLEAR_STENCIL;
    if ((!flags && !part) || !bind_targets((v & 3u) != 0u)) return;
    if (!s_zeta) flags &= ~(D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL);
    rc.x1 = h & 0xFFFu; rc.x2 = ((h >> 16) & 0xFFFu) + 1u; rc.y1 = r & 0xFFFu; rc.y2 = ((r >> 16) & 0xFFFu) + 1u;
    if (rc.x1 >= rc.x2 || rc.y1 >= rc.y2) { rc.x1 = rc.y1 = 0; rc.x2 = s_color->w; rc.y2 = s_color->h; }
    if (rc.x2 > (LONG)s_color->w) rc.x2 = s_color->w;
    if (rc.y2 > (LONG)s_color->h) rc.y2 = s_color->h;
    if (rc.x1 >= rc.x2 || rc.y1 >= rc.y2) return;
    if (part) { fill(&rc, v, K(0x1D90u)); touched(); }
    if (!flags) return;
    z = ((K(0x208u) >> 4) & 15u) == 1u ? (float)(zs & 0xFFFFu) / 65535.0f : (float)(zs >> 8) / 16777215.0f;
    D3DDevice_SetRenderState(DEV, D3DRS_SCISSORTESTENABLE, FALSE);
    D3DDevice_Clear(DEV, 1, &rc, flags, K(0x1D90u), z, zs & 0xFFu, FALSE);
    if (flags & D3DCLEAR_TARGET) touched();
    if (flags & D3DCLEAR_ZBUFFER) depth_touched();
}

/* ================= textures ================= */
static uint32_t swizzle_masks(uint32_t w, uint32_t h, uint32_t *my)
{
    uint32_t mx = 0u, bit = 1u, i;
    *my = 0u;
    for (i = 1u; i < w || i < h; i <<= 1) {
        if (i < w) { mx |= bit; bit <<= 1; }
        if (i < h) { *my |= bit; bit <<= 1; }
    }
    return mx;
}

static __forceinline uint32_t clamp8(int v) { return v < 0 ? 0u : v > 255 ? 255u : (uint32_t)v; }
static __forceinline uint32_t x5(uint32_t v) { return (v << 3) | (v >> 2); }
static __forceinline uint32_t x6(uint32_t v) { return (v << 2) | (v >> 4); }

typedef struct Format { uint8_t bytes, linear, dxt, kind; } Format;
/* kind: 1 ARGB8, 2 XRGB8, 3 ABGR8, 4 RGB565, 5 ARGB1555, 6 XRGB1555, 7 ARGB4444, 8 Y8, 9 A8, 10 A8Y8,
 *       11 G8B8, 12 palette, 13 AY8, 14 RGBA8, 15 BGRA8, 16 YUY2, 17 UYVY, 18 R8B8 */
static int texture_format(uint32_t f, Format *o)
{
    memset(o, 0, sizeof(*o));
    switch (f) {
    case 0x00: o->bytes = 1; o->kind = 8; break;   case 0x13: o->bytes = 1; o->kind = 8; o->linear = 1; break;
    case 0x01: o->bytes = 1; o->kind = 13; break;  case 0x1B: o->bytes = 1; o->kind = 13; o->linear = 1; break;
    case 0x02: o->bytes = 2; o->kind = 5; break;   case 0x10: o->bytes = 2; o->kind = 5; o->linear = 1; break;
    case 0x03: o->bytes = 2; o->kind = 6; break;   case 0x1C: o->bytes = 2; o->kind = 6; o->linear = 1; break;
    case 0x04: o->bytes = 2; o->kind = 7; break;   case 0x1D: o->bytes = 2; o->kind = 7; o->linear = 1; break;
    case 0x05: o->bytes = 2; o->kind = 4; break;   case 0x11: o->bytes = 2; o->kind = 4; o->linear = 1; break;
    case 0x06: o->bytes = 4; o->kind = 1; break;   case 0x12: o->bytes = 4; o->kind = 1; o->linear = 1; break;
    case 0x07: o->bytes = 4; o->kind = 2; break;   case 0x1E: o->bytes = 4; o->kind = 2; o->linear = 1; break;
    case 0x0B: o->bytes = 1; o->kind = 12; break;
    case 0x0C: o->bytes = 8; o->dxt = 1; break;
    case 0x0E: o->bytes = 16; o->dxt = 3; break;
    case 0x0F: o->bytes = 16; o->dxt = 5; break;
    case 0x19: o->bytes = 1; o->kind = 9; break;   case 0x1F: o->bytes = 1; o->kind = 9; o->linear = 1; break;
    case 0x1A: o->bytes = 2; o->kind = 10; break;  case 0x20: o->bytes = 2; o->kind = 10; o->linear = 1; break;
    case 0x28: o->bytes = 2; o->kind = 11; break;  case 0x17: o->bytes = 2; o->kind = 11; o->linear = 1; break;
    case 0x29: o->bytes = 2; o->kind = 18; break;
    case 0x3A: o->bytes = 4; o->kind = 3; break;   case 0x3F: o->bytes = 4; o->kind = 3; o->linear = 1; break;
    case 0x3B: o->bytes = 4; o->kind = 15; break;  case 0x40: o->bytes = 4; o->kind = 15; o->linear = 1; break;
    case 0x3C: o->bytes = 4; o->kind = 14; break;  case 0x41: o->bytes = 4; o->kind = 14; o->linear = 1; break;
    case 0x24: o->bytes = 2; o->kind = 16; o->linear = 1; break;
    case 0x25: o->bytes = 2; o->kind = 17; o->linear = 1; break;
    default: return 0;
    }
    return 1;
}

static uint32_t texel(uint32_t kind, uint32_t a, uint32_t palette)
{
    uint32_t v;
    switch (kind) {
    case 1: return rd32(a);
    case 2: return rd32(a) | 0xFF000000u;
    case 3: v = rd32(a); return (v & 0xFF00FF00u) | ((v & 255u) << 16) | ((v >> 16) & 255u);
    case 4: v = rd16(a); return 0xFF000000u | (x5(v >> 11) << 16) | (x6((v >> 5) & 63u) << 8) | x5(v & 31u);
    case 5: v = rd16(a); return ((v >> 15) * 0xFF000000u) | (x5((v >> 10) & 31u) << 16) | (x5((v >> 5) & 31u) << 8) | x5(v & 31u);
    case 6: v = rd16(a); return 0xFF000000u | (x5((v >> 10) & 31u) << 16) | (x5((v >> 5) & 31u) << 8) | x5(v & 31u);
    case 7: v = rd16(a); return ((v >> 12) * 0x11000000u) | (((v >> 8) & 15u) * 0x110000u) | (((v >> 4) & 15u) * 0x1100u) | ((v & 15u) * 0x11u);
    case 8: return 0xFF000000u | (g_ram[a] * 0x010101u);
    case 9: return ((uint32_t)g_ram[a] << 24) | 0x00FFFFFFu;
    case 10: return ((uint32_t)g_ram[a + 1u] << 24) | (g_ram[a] * 0x010101u);
    case 11: v = rd16(a); return ((v & 255u) * 0x00010001u) | ((v >> 8) * 0x01000100u);
    case 12: return rd32(palette + g_ram[a] * 4u);
    case 13: return g_ram[a] * 0x01010101u;
    case 14: v = rd32(a); return (v >> 8) | (v << 24);
    case 15: v = rd32(a); return ((v & 0xFFu) << 24) | ((v & 0xFF00u) << 8) | ((v >> 8) & 0xFF00u) | (v >> 24);
    case 18: v = rd16(a); return ((v >> 8) * 0x01010000u) | ((v & 255u) * 0x0101u);
    }
    return 0xFFFF00FFu;
}

/* Decode one level into s_scratch. Returns the row pitch, or 0. */
static uint32_t decode(const Format *f, uint32_t at, uint32_t w, uint32_t h, uint32_t pitch, uint32_t palette)
{
    uint32_t x, y;
    if (f->dxt) {
        const uint32_t row = ((w + 3u) / 4u) * f->bytes, words = row * ((h + 3u) / 4u) / 2u;
        uint16_t *d = (uint16_t *)s_scratch;
        for (x = 0u; x < words; ++x) d[x] = (uint16_t)rd16(at + x * 2u);
        return row;
    }
    if (f->kind == 16 || f->kind == 17) {
        for (y = 0u; y < h; ++y)
            for (x = 0u; x < w; ++x) {
                const uint8_t *p = g_ram + at + y * pitch + (x & ~1u) * 2u;
                const int uy = f->kind == 17;
                const int c = 298 * ((int)p[(x & 1u) * 2u + uy] - 16) + 128;
                const int u = (int)p[uy ? 0 : 1] - 128, v = (int)p[uy ? 2 : 3] - 128;
                s_scratch[y * w + x] = 0xFF000000u | (clamp8((c + 409 * v) >> 8) << 16) |
                    (clamp8((c - 100 * u - 208 * v) >> 8) << 8) | clamp8((c + 516 * u) >> 8);
            }
        return w * 4u;
    }
    if (f->linear) {
        for (y = 0u; y < h; ++y)
            for (x = 0u; x < w; ++x) s_scratch[y * w + x] = texel(f->kind, at + y * pitch + x * f->bytes, palette);
    } else {
        uint32_t my, sy = 0u;
        const uint32_t mx = swizzle_masks(w, h, &my);
        for (y = 0u; y < h; ++y) {
            uint32_t sx = 0u;
            for (x = 0u; x < w; ++x) {
                s_scratch[y * w + x] = texel(f->kind, at + (sx | sy) * f->bytes, palette);
                sx = (sx - mx) & mx;
            }
            sy = (sy - my) & my;
        }
    }
    return w * 4u;
}

static void drop_textures(void)
{
    uint32_t i;
    unbind_textures();
    D3DDevice_BlockUntilIdle(DEV);
    for (i = 0u; i < TEXTURES; ++i) if (s_texture[i].tex) s_texture[i].tex->Release();
    memset(s_texture, 0, sizeof(s_texture));
    s_textureBytes = 0u;
}

static uint32_t level_bytes(const Format *f, uint32_t w, uint32_t h)
{
    return f->dxt ? ((w + 3u) / 4u) * ((h + 3u) / 4u) * f->bytes : w * h * f->bytes;
}

/* Returns the texture for a stage. scale receives the coordinate scale. */
static D3DBaseTexture *stage_texture(uint32_t stage, float *scale, uint32_t *opaque, uint32_t *depth)
{
    const uint32_t r = stage * 0x40u, format = K(0x1B04u + r), control = K(0x1B0Cu + r), rect = K(0x1B1Cu + r);
    const uint32_t code = (format >> 8) & 0x7Fu, cube = (format >> 2) & 1u;
    uint32_t base = 0u, limit = 0u, at, w, h, levels, pitch, bytes = 0u, i, l, face, stride, palette = 0u, seen;
    uint64_t hash;
    Format f;
    Texture *t;
    scale[0] = scale[1] = 1.0f;
    k1nv_dma(K((format & 3u) == 2u ? 0x188u : 0x184u), &base, &limit);
    at = (base + K(0x1B00u + r)) & 0x03FFFFFFu;
    if (code >= 0x2Cu && code <= 0x31u) { ++s_depthTex; return NULL; }
    if (!texture_format(code, &f)) { s_badFormat[(code >> 5) & 3u] |= 1u << (code & 31u); return NULL; }
    if (f.linear) { w = rect >> 16; h = rect & 0xFFFFu; }
    else { w = 1u << ((format >> 20) & 15u); h = 1u << ((format >> 24) & 15u); }
    if (!w || !h || w > 2048u || h > 2048u) return NULL;
    if (f.linear) { scale[0] = 1.0f / (float)w; scale[1] = 1.0f / (float)h; }
    if (f.kind == 2 || f.kind == 6) *opaque |= 1u << stage;
    pitch = f.linear ? K(0x1B10u + r) >> 16 : w * f.bytes;
    if (pitch < w * f.bytes && !f.dxt) pitch = w * f.bytes;

    /* A texture that was drawn by the GPU. */
    if (!cube && f.linear && f.bytes == 4u) {
        Surface *z = NULL, *c = NULL;
        for (i = 0u; i < 32u; ++i) {
            Surface *s = &s_surface[i];
            if (!s->w || s->offset != at || s->pitch != pitch || !s->stamp) continue;
            if (s->depth) { if (!z || s->stamp > z->stamp) z = s; }
            else if (!c || s->stamp > c->stamp) c = s;
        }
        if (z && (!c || z->stamp > c->stamp)) {      /* the depth buffer read as a colour picture */
            resolve(z);
            if (z->tex) { *depth |= (f.kind == 3 ? 0x10u : 1u) << stage; ++s_depthReads; return z->tex; }
        }
    }
    if (!cube) for (i = 0u; i < 32u; ++i) {
        Surface *s = &s_surface[i];
        if (!s->w || s->depth || s->offset != at || f.dxt || (!s->dirty && !s->tex)) continue;
        if (s->mark != surface_mark(s->offset, s->pitch * s->h)) continue;    /* the CPU wrote over it */
        if (f.linear && pitch != s->pitch) continue;
        resolve(s);
        if (s->tex) { if (f.kind == 3) *depth |= 0x100u << stage; return s->tex; }
    }

    levels = f.linear ? 1u : (format >> 16) & 15u;
    l = (w > h ? w : h);
    for (i = 1u; l > 1u; l >>= 1) ++i;
    if (!levels) levels = 1u;
    if (levels > i) levels = i;
    if (f.linear) bytes = pitch * h;
    else for (l = 0u; l < levels; ++l) bytes += level_bytes(&f, w >> l ? w >> l : 1u, h >> l ? h >> l : 1u);
    stride = (bytes + 127u) & ~127u;
    if (at + (cube ? stride * 6u : bytes) > RAM_SIZE) return NULL;
    if (f.kind == 12) { palette = (K(0x1B20u + r) & ~63u) & 0x03FFFFFFu; if (palette + 1024u > RAM_SIZE) return NULL; }

    i = ((at >> 7) ^ (format >> 8) ^ (rect * 7u)) & (TEXTURES - 1u);
    for (l = 0u; ; ++l, i = (i + 1u) & (TEXTURES - 1u)) {
        t = &s_texture[i];
        if (!t->tex) break;
        if (t->offset == at && t->format == format && t->rect == rect && t->pitch == pitch && t->palette == palette) break;
        if (l == 64u) { drop_textures(); l = 0u; }
    }
    seen = newest_write(at, cube ? stride * 6u : bytes);
    if (palette) { const uint32_t p = newest_write(palette, 1024u); if (p > seen) seen = p; }
    if (t->tex && t->seen >= seen) return t->tex;
    seen = s_pageClock;
    hash = hash64(g_ram + at, cube ? stride * 6u : bytes, 0xCBF29CE484222325ui64);
    s_hashed += (cube ? stride * 6u : bytes) / 1024u;
    if (palette) hash = hash64(g_ram + palette, 1024u, hash);
    if (t->tex && t->hash == hash) { t->seen = seen; return t->tex; }
    if (!t->tex) {
        const D3DFORMAT host = f.dxt == 1 ? D3DFMT_DXT1 : f.dxt == 3 ? D3DFMT_DXT3 : f.dxt == 5 ? D3DFMT_DXT5 : D3DFMT_A8R8G8B8;
        const uint32_t cost = (f.dxt ? bytes : bytes / f.bytes * 4u) * (cube ? 6u : 1u) + 8192u;
        if (s_textureBytes + cost > 128u * 1024u * 1024u) { drop_textures(); t = &s_texture[i]; }
        t->tex = D3DDevice_CreateTexture(w, h, 1, levels, 0, host, D3DPOOL_DEFAULT, cube ? D3DRTYPE_CUBETEXTURE : D3DRTYPE_TEXTURE);
        if (!t->tex) { memset(t, 0, sizeof(*t)); return NULL; }
        t->offset = at; t->format = format; t->rect = rect; t->pitch = pitch; t->palette = palette;
        t->bytes = cost;
        s_textureBytes += cost;
    }
    unbind_textures();
    for (face = 0u; face < (cube ? 6u : 1u); ++face) {
        uint32_t from = at + face * stride;
        for (l = 0u; l < levels; ++l) {
            const uint32_t lw = w >> l ? w >> l : 1u, lh = h >> l ? h >> l : 1u;
            const uint32_t row = decode(&f, from, lw, lh, f.linear ? pitch : lw * f.bytes, palette);
            const D3DFORMAT source = f.dxt == 1 ? D3DFMT_LIN_DXT1 : f.dxt == 3 ? D3DFMT_LIN_DXT3 : f.dxt == 5 ? D3DFMT_LIN_DXT5 : D3DFMT_LIN_A8R8G8B8;
            D3DSurface *to = NULL;
            RECT rc;
            rc.left = rc.top = 0; rc.right = lw; rc.bottom = lh;
            if (cube) ((D3DCubeTexture *)t->tex)->GetCubeMapSurface((D3DCUBEMAP_FACES)face, l, &to);
            else ((D3DTexture *)t->tex)->GetSurfaceLevel(l, &to);
            if (to) {
                const HRESULT hr = D3DXLoadSurfaceFromMemory(to, NULL, NULL, s_scratch, source, row, NULL, &rc,
                                                             FALSE, 0, 0, D3DX_FILTER_NONE, 0);
                if (FAILED(hr) && !s_uploadFail++) { char line[120]; sprintf(line, "K1-RS19 UPLOAD FAILED: hr=%08X code=%02X %ux%u level=%u", (unsigned)hr, code, w, h, l); trace(line); }
                to->Release();
            }
            from += level_bytes(&f, lw, lh);
        }
    }
    ++s_uploads;
    t->hash = hash;
    t->seen = seen;
    return t->tex;
}

/* ================= state ================= */
static DWORD blend(uint32_t v)
{
    switch (v) {
    case 0x0000: return D3DBLEND_ZERO;          case 0x0001: return D3DBLEND_ONE;
    case 0x0300: return D3DBLEND_SRCCOLOR;      case 0x0301: return D3DBLEND_INVSRCCOLOR;
    case 0x0302: return D3DBLEND_SRCALPHA;      case 0x0303: return D3DBLEND_INVSRCALPHA;
    case 0x0304: return D3DBLEND_DESTALPHA;     case 0x0305: return D3DBLEND_INVDESTALPHA;
    case 0x0306: return D3DBLEND_DESTCOLOR;     case 0x0307: return D3DBLEND_INVDESTCOLOR;
    case 0x0308: return D3DBLEND_SRCALPHASAT;   case 0x8001: return D3DBLEND_BLENDFACTOR;
    case 0x8002: return D3DBLEND_INVBLENDFACTOR; case 0x8003: return D3DBLEND_CONSTANTALPHA;
    case 0x8004: return D3DBLEND_INVCONSTANTALPHA;
    }
    return D3DBLEND_ONE;
}

static DWORD stencil_op(uint32_t v)
{
    switch (v) {
    case 0x0000: return D3DSTENCILOP_ZERO;    case 0x1E01: return D3DSTENCILOP_REPLACE;
    case 0x1E02: return D3DSTENCILOP_INCRSAT; case 0x1E03: return D3DSTENCILOP_DECRSAT;
    case 0x150A: return D3DSTENCILOP_INVERT;  case 0x8507: return D3DSTENCILOP_INCR;
    case 0x8508: return D3DSTENCILOP_DECR;
    }
    return D3DSTENCILOP_KEEP;
}

static DWORD address(uint32_t v)
{
    return v == 2u ? D3DTADDRESS_MIRROR : v == 4u ? D3DTADDRESS_BORDER : (v == 3u || v == 5u) ? D3DTADDRESS_CLAMP : D3DTADDRESS_WRAP;
}

static void sampler(uint32_t i, int linear, int point)
{
    const uint32_t r = i * 0x40u, a = K(0x1B08u + r), f = K(0x1B14u + r), min = (f >> 16) & 63u;
    int bias = (int)(f & 0x1FFFu);
    float lod;
    DWORD bits;
    const uint32_t border = K(0x1B24u + r), how = 1u | (linear ? 2u : 0u) | (point ? 4u : 0u);
    uint32_t *have = s_samplerFor[i];
    if (have[0] == a && have[1] == f && have[2] == border && have[3] == how) return;
    have[0] = a; have[1] = f; have[2] = border; have[3] = how;
    if (bias & 0x1000) bias |= ~0x1FFF;
    lod = (float)bias / 256.0f;
    memcpy(&bits, &lod, 4);
    D3DDevice_SetSamplerState(DEV, i, D3DSAMP_ADDRESSU, address(a & 15u));
    D3DDevice_SetSamplerState(DEV, i, D3DSAMP_ADDRESSV, address((a >> 8) & 15u));
    D3DDevice_SetSamplerState(DEV, i, D3DSAMP_ADDRESSW, address((a >> 16) & 15u));
    D3DDevice_SetSamplerState(DEV, i, D3DSAMP_BORDERCOLOR, K(0x1B24u + r));
    D3DDevice_SetSamplerState(DEV, i, D3DSAMP_MAGFILTER, ((f >> 24) & 15u) == 1u ? D3DTEXF_POINT : D3DTEXF_LINEAR);
    D3DDevice_SetSamplerState(DEV, i, D3DSAMP_MINFILTER, (min == 1u || min == 3u || min == 5u) ? D3DTEXF_POINT : D3DTEXF_LINEAR);
    D3DDevice_SetSamplerState(DEV, i, D3DSAMP_MIPFILTER, linear || min == 1u || min == 2u || min == 7u ? D3DTEXF_NONE :
                              (min == 3u || min == 4u) ? D3DTEXF_POINT : D3DTEXF_LINEAR);
    D3DDevice_SetSamplerState(DEV, i, D3DSAMP_MIPMAPLODBIAS, bits);
    if (point) {
        D3DDevice_SetSamplerState(DEV, i, D3DSAMP_MINFILTER, D3DTEXF_POINT);
        D3DDevice_SetSamplerState(DEV, i, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
    }
}

static uint32_t s_stateFor[40];
static int state_same(void)
{
    static const uint16_t reads[] = { 0x358, 0x350, 0x39C, 0x208, 0x308, 0x3A0, 0x304, 0x344, 0x348, 0x34C, 0x300, 0x33C, 0x340,
        0x30C, 0x35C, 0x354, 0x32C, 0x364, 0x368, 0x36C, 0x290, 0x360, 0x370, 0x374, 0x378, 0x338, 0x388, 0x384 };
    const uint32_t n = sizeof(reads) / sizeof(reads[0]), extra = (s_zeta ? 1u : 0u) | (s_mode >= 5u ? 2u : 0u);
    uint32_t i, diff = s_stateFor[n] ^ extra;
    s_stateFor[n] = extra;
    for (i = 0u; i < n; ++i) { const uint32_t v = K(reads[i]); diff |= s_stateFor[i] ^ v; s_stateFor[i] = v; }
    if (s_stateSet && !diff) return 1;
    s_stateSet = 1u;
    return 0;
}

static void render_state(void)
{
    const uint32_t mask = K(0x358u), eq = K(0x350u), cull = K(0x39Cu), zfmt = (K(0x208u) >> 4) & 15u;
    DWORD write = 0u, op = D3DBLENDOP_ADD, face = D3DCULL_NONE, bits;
    float bias = 0.0f, slope = 0.0f;
    if (mask & 0x00010000u) write |= D3DCOLORWRITEENABLE_RED;
    if (mask & 0x00000100u) write |= D3DCOLORWRITEENABLE_GREEN;
    if (mask & 0x00000001u) write |= D3DCOLORWRITEENABLE_BLUE;
    if (mask & 0x01000000u) write |= D3DCOLORWRITEENABLE_ALPHA;
    if (eq == 0x800Au) op = D3DBLENDOP_SUBTRACT;
    else if (eq == 0x800Bu || eq == 0xF005u) op = D3DBLENDOP_REVSUBTRACT;
    else if (eq == 0x8007u) op = D3DBLENDOP_MIN;
    else if (eq == 0x8008u) op = D3DBLENDOP_MAX;
    if (K(0x308u) && cull != 0x0408u) {
        int ccw = K(0x3A0u) == 0x0901u;
        if (cull == 0x0405u) ccw = !ccw;
        face = ccw ? D3DCULL_CCW : D3DCULL_CW;
    }
    D3DDevice_SetRenderState(DEV, D3DRS_HALFPIXELOFFSET, TRUE);
    D3DDevice_SetRenderState(DEV, D3DRS_COLORWRITEENABLE, write);
    D3DDevice_SetRenderState(DEV, D3DRS_ALPHABLENDENABLE, K(0x304u) ? TRUE : FALSE);
    D3DDevice_SetRenderState(DEV, D3DRS_SRCBLEND, blend(K(0x344u)));
    D3DDevice_SetRenderState(DEV, D3DRS_DESTBLEND, blend(K(0x348u)));
    D3DDevice_SetRenderState(DEV, D3DRS_BLENDOP, op);
    D3DDevice_SetRenderState(DEV, D3DRS_BLENDFACTOR, K(0x34Cu));
    D3DDevice_SetRenderState(DEV, D3DRS_ALPHATESTENABLE, K(0x300u) ? TRUE : FALSE);
    D3DDevice_SetRenderState(DEV, D3DRS_ALPHAFUNC, K(0x33Cu) & 7u);
    D3DDevice_SetRenderState(DEV, D3DRS_ALPHAREF, K(0x340u) & 255u);
    D3DDevice_SetRenderState(DEV, D3DRS_ZENABLE, s_zeta && K(0x30Cu) ? TRUE : FALSE);
    D3DDevice_SetRenderState(DEV, D3DRS_ZWRITEENABLE, s_zeta && K(0x30Cu) && K(0x35Cu) ? TRUE : FALSE);
    D3DDevice_SetRenderState(DEV, D3DRS_ZFUNC, K(0x354u) & 7u);
    D3DDevice_SetRenderState(DEV, D3DRS_CULLMODE, face);
    D3DDevice_SetRenderState(DEV, D3DRS_STENCILENABLE, s_zeta && K(0x32Cu) ? TRUE : FALSE);
    D3DDevice_SetRenderState(DEV, D3DRS_STENCILFUNC, K(0x364u) & 7u);
    D3DDevice_SetRenderState(DEV, D3DRS_STENCILREF, K(0x368u) & 255u);
    D3DDevice_SetRenderState(DEV, D3DRS_STENCILMASK, K(0x36Cu) & 255u);
    D3DDevice_SetRenderState(DEV, D3DRS_STENCILWRITEMASK, (K(0x290u) & 1u) ? K(0x360u) & 255u : 0u);
    D3DDevice_SetRenderState(DEV, D3DRS_STENCILFAIL, stencil_op(K(0x370u)));
    D3DDevice_SetRenderState(DEV, D3DRS_STENCILZFAIL, stencil_op(K(0x374u)));
    D3DDevice_SetRenderState(DEV, D3DRS_STENCILPASS, stencil_op(K(0x378u)));
    if (K(0x338u) && s_mode >= 5u) { bias = asf(K(0x388u)) / (zfmt == 1u ? 65535.0f : 16777215.0f); slope = asf(K(0x384u)); }
    memcpy(&bits, &bias, 4); D3DDevice_SetRenderState(DEV, D3DRS_DEPTHBIAS, bits);
    memcpy(&bits, &slope, 4); D3DDevice_SetRenderState(DEV, D3DRS_SLOPESCALEDEPTHBIAS, bits);
}

/* ================= vertices ================= */
/* Expand one guest attribute into a float4 stream. src already points at guest RAM or inline data. */
static uint32_t s_unit[256];                              /* n / 255 as float bits */
static __forceinline uint32_t bitsof(float f) { union { float f; uint32_t u; } x; x.f = f; return x.u; }
static void expand(float *out, uint32_t stride, uint32_t n, const uint8_t *base, uint32_t span, uint32_t format,
                   const uint32_t *index, uint32_t first, uint32_t step)
{
    const uint32_t type = format & 15u, size = (format >> 4) & 15u;
    uint32_t i, *o = (uint32_t *)out;
    const uint32_t need = type == 6u ? 4u : size * (type == 2u ? 4u : (type == 1u || type == 5u) ? 2u : 1u);
    if (!s_unit[255]) for (i = 0u; i < 256u; ++i) s_unit[i] = bitsof((float)i * (1.0f / 255.0f));
    /* Every word is written once and in order: the target is write-combined. */
#define EACH(x, y, z, w) \
    for (i = 0u; i < n; ++i, o += stride) { \
        const uint32_t at = (index ? index[i] : first + i) * step; \
        const uint8_t *p = base + at; \
        if (at > span || span - at < need) { ++s_badVertex; o[0] = o[1] = o[2] = 0u; o[3] = 0x3F800000u; continue; } \
        o[0] = (x); o[1] = (y); o[2] = (z); o[3] = (w); \
    }
#define F(k) ((uint32_t)__loadwordbytereverse((k) * 4, (void *)p))
#define S(k) bitsof((float)(int16_t)__loadshortbytereverse((k) * 2, (void *)p) * scale)
#define B(k) s_unit[p[k]]
#define ONE 0x3F800000u
    if (type == 2u) {
        if (size == 3u) EACH(F(0), F(1), F(2), ONE)
        else if (size == 2u) EACH(F(0), F(1), 0u, ONE)
        else if (size >= 4u) EACH(F(0), F(1), F(2), F(3))
        else EACH(F(0), 0u, 0u, ONE)
    } else if (type == 0u) {
        if (size == 4u) EACH(B(2), B(1), B(0), B(3))
        else EACH(B(2), B(1), B(0), ONE)
    } else if (type == 4u) {
        if (size >= 4u) EACH(B(0), B(1), B(2), B(3))
        else if (size == 3u) EACH(B(0), B(1), B(2), ONE)
        else if (size == 2u) EACH(B(0), B(1), 0u, ONE)
        else EACH(B(0), 0u, 0u, ONE)
    } else if (type == 1u || type == 5u) {
        const float scale = type == 1u ? 1.0f / 32767.0f : 1.0f;
        if (size >= 4u) EACH(S(0), S(1), S(2), S(3))
        else if (size == 3u) EACH(S(0), S(1), S(2), ONE)
        else if (size == 2u) EACH(S(0), S(1), 0u, ONE)
        else EACH(S(0), 0u, 0u, ONE)
    } else if (type == 6u) {
#define V ((int)__loadwordbytereverse(0, (void *)p))
        EACH(bitsof((float)((V << 21) >> 21) * (1.0f / 1023.0f)), bitsof((float)((V << 10) >> 21) * (1.0f / 1023.0f)),
             bitsof((float)(V >> 22) * (1.0f / 511.0f)), ONE)
#undef V
    } else EACH(0u, 0u, 0u, ONE)
#undef EACH
#undef F
#undef S
#undef B
#undef ONE
}

static uint32_t inline_layout(uint32_t *offsets)
{
    uint32_t i, at = 0u;
    for (i = 0u; i < 16u; ++i) {
        const uint32_t f = K(0x1760u + i * 4u), type = f & 15u, size = (f >> 4) & 15u;
        const uint32_t unit = (type == 2u || type == 6u) ? 4u : (type == 1u || type == 5u) ? 2u : 1u;
        if (!size) continue;
        at = (at + unit - 1u) & ~(unit - 1u);
        offsets[i] = at;
        at += unit * (type == 6u ? 1u : size);
    }
    return (at + 3u) & ~3u;
}

/* ---- converted vertices that stay ---- */
/* Most meshes never change. Their converted vertices are kept, together with the
 * index range they cover, until the guest writes to a page they came from. */
#define KEEP_BYTES (56u * 1024u * 1024u)
#define KEEPS 8192u
typedef struct Keep { uint32_t key, inputs, low, count, seen, at, changes, tried; uint64_t hash; uint32_t from[16], format[16]; } Keep;
static Keep s_keep[KEEPS];
static uint8_t *s_kept;
static uint32_t s_why[8];          /* vertices converted: 0 inline, 1 sparse, 2 table full, 3 first sight, 4 changed, 5 often changed, 6 other */
static uint32_t s_keptAt, s_keepHits, s_keepBuilds, s_keepResets, s_keepOff;
static D3DVertexBuffer s_keptBuffer;

static void keep_reset(void)
{
    D3DDevice_BlockUntilIdle(DEV);
    memset(s_keep, 0, sizeof(s_keep));
    s_keptAt = 0u;
    D3DDevice_InvalidateGpuCache(DEV, s_kept, KEEP_BYTES, 0);
    ++s_keepResets;
}

static uint32_t s_keepSame;
static uint64_t keep_hash(const uint32_t *from, const uint32_t *format, uint32_t inputs, uint32_t low, uint32_t count)
{
    uint32_t i, lo = 0xFFFFFFFFu, hi = 0u, step = 0u;
    for (i = 0u; i < 16u; ++i)
        if ((inputs & (1u << i)) && !(format[i] >> 31)) {
            const uint32_t s = format[i] >> 8, at = from[i] + low * s, end = at + count * s;
            if (at < lo) lo = at;
            if (end > hi) hi = end;
            if (s > step) step = s;
        }
    hi += 16u;
    if (!step || hi > RAM_SIZE || hi - lo > (count + 2u) * step + 16u) return 0u;      /* not one interleaved run */
    lo &= ~7u; hi = (hi + 7u) & ~7u;
    if (hi > RAM_SIZE) hi = RAM_SIZE;
    return hash64(g_ram + lo, hi - lo, 0xCBF29CE484222325ui64) | 1u;
}

/* Returns the kept copy of vertices low..low+count-1, or NULL to convert as usual. */
static Keep *keep_vertices(uint32_t inputs, uint32_t slots, uint32_t low, uint32_t count, const Raw *raw)
{
    uint32_t from[16], format[16], i, n, slot = 0u, key = inputs * 31u + low * 2654435761u + count, seen = 0u;
    const uint32_t bytes = count * (raw ? raw->stride : slots * 16u);
    Keep *k, *spare;
    if (raw) inputs &= ~raw->fixed;                         /* those come from their own stream */
    if (s_keepOff) return NULL;
    if (!s_kept) {
        s_kept = (uint8_t *)XPhysicalAlloc(KEEP_BYTES, MAXULONG_PTR, 4096, PAGE_READWRITE | PAGE_WRITECOMBINE);
        if (!s_kept) { s_keepOff = 1u; trace("K1-RS21 DRAW: no memory for kept vertices"); return NULL; }
        XGSetVertexBufferHeader(KEEP_BYTES, 0, D3DPOOL_DEFAULT, 0, &s_keptBuffer);
        XGOffsetResourceAddress(&s_keptBuffer, s_kept);
    }
    if (bytes > KEEP_BYTES / 16u) return NULL;
    for (i = 0u; i < 16u; ++i) {
        const uint32_t f = K(0x1760u + i * 4u), o = K(0x1720u + i * 4u);
        uint32_t base = 0u, limit = 0u, at, end;
        from[i] = format[i] = 0u;
        if (!(inputs & (1u << i))) continue;
        if (!((f >> 4) & 15u)) {                           /* the same value for every vertex */
            const uint32_t *c = (const uint32_t *)s_attr[i];
            from[i] = ((c[0] * 16777619u ^ c[1]) * 16777619u ^ c[2]) * 16777619u ^ c[3];
            format[i] = 0x80000000u | ((c[0] + c[1] * 31u + c[2] * 961u + c[3] * 29791u) & 0x7FFFFFFFu);
            key = (key ^ from[i]) * 16777619u;
            continue;
        }
        k1nv_dma(K(o >> 31 ? 0x1A0u : 0x19Cu), &base, &limit);
        base = (base + (o & 0x7FFFFFFFu)) & 0x07FFFFFFu;
        at = base + low * (f >> 8); end = at + count * (f >> 8) + 16u;
        if (base >= RAM_SIZE || end > RAM_SIZE || end < at) return NULL;
        n = newest_write(at, end - at);
        if (n > seen) seen = n;
        from[i] = base; format[i] = f;
        key = (key ^ base) * 16777619u; key = (key ^ f) * 16777619u;
    }
    if (raw) key ^= 0x5A5A0000u;
    if (!key) key = 1u;
    k = spare = NULL;
    for (n = 0u, i = (key ^ (key >> 15)) & (KEEPS - 1u); n < 16u; ++n, i = (i + 1u) & (KEEPS - 1u)) {
        if (!s_keep[i].key) { k = &s_keep[i]; break; }
        if (s_keep[i].key == key && s_keep[i].inputs == inputs && s_keep[i].low == low && s_keep[i].count == count &&
            !memcmp(s_keep[i].from, from, sizeof(from)) && !memcmp(s_keep[i].format, format, sizeof(format))) { k = &s_keep[i]; break; }
        if (s_keep[i].at == 0xFFFFFFFFu) spare = &s_keep[i];
    }
    if (!k && spare) { memset(spare, 0, sizeof(*spare)); k = spare; }     /* never kept: reuse it */
    if (!k) { s_why[2] += count; return NULL; }
    if (!k->key) {
        s_why[3] += count;                                         /* first sight: remember it, keep it from the second on */
        k->key = key; k->inputs = inputs; k->low = low; k->count = count;
        memcpy(k->from, from, sizeof(from)); memcpy(k->format, format, sizeof(format));
        k->seen = s_pageClock; k->at = 0xFFFFFFFFu;
        return NULL;
    }
    if (k->seen < seen && k->at != 0xFFFFFFFFu && k->hash) {
        const uint32_t now = s_pageClock;                  /* the page was written, perhaps not these bytes */
        if (keep_hash(from, format, inputs, low, count) == k->hash) { k->seen = now; ++s_keepSame; }
    }
    if (k->seen < seen) {                                  /* changed: only worth keeping if that is rare */
        k->seen = s_pageClock; k->at = 0xFFFFFFFFu; ++k->changes; k->tried = 0u;
        s_why[4] += count;
        return NULL;
    }
    if (k->at != 0xFFFFFFFFu) { ++s_keepHits; return k; }
    if (k->changes > 8u && ++k->tried < 30u) { s_why[5] += count; return NULL; }
    if (s_keptAt + bytes > KEEP_BYTES) { keep_reset(); return NULL; }
    k->at = s_keptAt;
    s_keptAt += (bytes + 31u) & ~31u;
    if (raw) {
        if (raw->base + (low + count) * raw->stride + 16u > RAM_SIZE) { k->at = 0xFFFFFFFFu; return NULL; }
        copy_words(s_kept + k->at, g_ram + raw->base + low * raw->stride, bytes);
    } else
    for (i = 0u; i < 16u; ++i)
        if ((inputs & (1u << i)) && (format[i] >> 31)) {
            float *to = (float *)(s_kept + k->at) + slot++ * 4u;
            for (n = 0u; n < count; ++n, to += slots * 4u) memcpy(to, s_attr[i], 16u);
        } else if (inputs & (1u << i))
            expand((float *)(s_kept + k->at) + slot++ * 4u, slots * 4u, count, g_ram + from[i], RAM_SIZE - from[i], format[i], NULL, low, format[i] >> 8);
    k->hash = keep_hash(from, format, inputs, low, count);
    ++s_keepBuilds;
    return k;
}

static void draw_now(void);
static void draw(void)
{
    const uint32_t was = g_k1GpuWhere;
    g_k1GpuWhere = 2u;
    draw_now();
    g_k1GpuWhere = was;
}

static void draw_now(void)
{
    static const uint8_t prims[11] = { 0, D3DPT_POINTLIST, D3DPT_LINELIST, D3DPT_LINESTRIP, D3DPT_LINESTRIP, D3DPT_TRIANGLELIST,
        D3DPT_TRIANGLESTRIP, D3DPT_TRIANGLEFAN, D3DPT_QUADLIST, D3DPT_TRIANGLESTRIP, D3DPT_TRIANGLEFAN };
    static const uint8_t least[11] = { 0, 1, 2, 2, 2, 3, 3, 3, 4, 4, 3 };
    uint32_t offsets[16], n, i, slot = 0u, inputs, slots = 0u, at, stride = 0u, enabled = 0u, opaque = 0u, kill = 0u, depth = 0u;
    uint32_t low = 0u, high = 0u;
    Keep *kept = NULL;
    Raw raw;
    int isRaw = 0;
    uint32_t fixedAt = 0u, indexAt = 0u, step0 = 0u;
    float *out, host[4], pc[23][4];
    D3DBaseTexture *tex[4];
    Shader *vs, *ps;
    if (!s_mode || s_mode > 10u) return;
    if (s_immediate) n = s_immediate;
    else if (s_inlineWords) { stride = inline_layout(offsets); n = stride ? s_inlineWords * 4u / stride : 0u; }
    else n = s_elements ? s_elements : s_count;
    if (s_mode == 2u) n &= ~1u; else if (s_mode == 5u) n -= n % 3u; else if (s_mode == 8u) n &= ~3u; else if (s_mode == 9u) n &= ~1u;
    if (n < least[s_mode]) { ++s_noVertices; return; }
    ++s_draws;
    if (!setup()) { ++s_noTarget; return; }
    TICK(t0);
    s_dump = s_busy >= 5u && s_dumped < 1u && K(0x210u) == 0x02880000u && (K(0x1B00u) & 0x03FFFFFFu) == 0x01DF4000u;
    if (s_dump) {
        const uint32_t t = K(0x1B80u) & 0x03FFFFFFu;
        for (i = 0u; i < 4096u; i += 128u) {
            char line[200];
            sprintf(line, "K1-RS19 TEX2 +%04X: %08X %08X %08X %08X", i, rd32(t + i), rd32(t + i + 4u), rd32(t + i + 8u), rd32(t + i + 12u));
            trace(line);
        }
    }
    if (s_dump) {
        ++s_dumped;
        for (i = 0u; i < 192u; ++i) {
            char line[200];
            if (s_constant[i][0] == 0.0f && s_constant[i][1] == 0.0f && s_constant[i][2] == 0.0f && s_constant[i][3] == 0.0f) continue;
            sprintf(line, "K1-RS19 C%u: %g %g %g %g", i, s_constant[i][0], s_constant[i][1], s_constant[i][2], s_constant[i][3]);
            trace(line);
        }
        for (i = 0u; i < 4u; ++i) {
            char line[200];
            const uint32_t r = i * 0x40u;
            sprintf(line, "K1-RS19 TEX%u: at=%08X fmt=%08X addr=%08X ctl=%08X filter=%08X rect=%08X f0=%08X f1=%08X", i, K(0x1B00u + r), K(0x1B04u + r),
                K(0x1B08u + r), K(0x1B0Cu + r), K(0x1B14u + r), K(0x1B1Cu + r), K(0xA60u + i * 4u), K(0xA80u + i * 4u));
            trace(line);
        }
    }
    vs = vertex_shader();
    if (!vs || !vs->shader) { ++s_noShader; return; }
    TICK(t1); s_time[T_SHADER] += t1 - t0;
    /* Textures first: this can resolve surfaces and move EDRAM around. */
    memset(pc, 0, sizeof(pc));
    for (i = 0u; i < 4u; ++i) {
        const uint32_t mode = (K(0x1E70u) >> (i * 5u)) & 31u, control = K(0x1B0Cu + i * 0x40u);
        tex[i] = NULL;
        pc[19u + i][0] = pc[19u + i][1] = 1.0f;
        if (!(control & 0x40000000u) || !mode || mode == 4u || mode == 0x11u) continue;
        tex[i] = stage_texture(i, pc[19u + i], &opaque, &depth);
        if (tex[i]) enabled |= 1u << i;
        if (control & 4u) kill |= 1u << i;
    }
    TICK(t2); s_time[T_TEXTURE] += t2 - t1;
    ps = pixel_shader(enabled, opaque, kill, depth);
    TICK(t3); s_time[T_SHADER] += t3 - t2;
    if (!ps || !ps->shader) { ++s_noShader; return; }
    if (!bind_targets(K(0x30Cu) || K(0x32Cu))) { ++s_noTarget; return; }

    TICK(t4); s_time[T_TARGET] += t4 - t3;
    inputs = vs->inputs;
    for (i = 0u; i < 16u; ++i) if (inputs & (1u << i)) ++slots;
    if (!s_immediate) isRaw = raw_layout(&raw, inputs, s_inlineWords ? offsets : NULL, stride);
    if (!s_immediate && !s_inlineWords) {
        low = s_start; high = s_start + n - 1u;
        if (s_elements)
            for (low = 0xFFFFFFFFu, high = 0u, i = 0u; i < n; ++i) {
                const uint32_t e = s_element[i];
                if (e < low) low = e;
                if (e > high) high = e;
            }
        if (high < 0x100000u && high - low < n * 4u + 64u) kept = keep_vertices(inputs, slots, low, high - low + 1u, isRaw ? &raw : NULL);
        else { s_why[1] += n; isRaw = 0; }
        if (isRaw && raw.base + (high + 1u) * raw.stride + 16u > RAM_SIZE) isRaw = 0;
    } else s_why[0] += n;
    if (isRaw) {
        step0 = raw.stride;
        if (raw.fixed) {
            float *c = ring(256u, &fixedAt);
            if (!c) { ++s_noVertices; return; }
            for (i = 0u; i < 16u; ++i) if (raw.fixed & (1u << i)) { memcpy(c, s_attr[i], 16u); c += 4; }
        }
        if (s_elements) {
            uint32_t *index = (uint32_t *)ring(n * 4u, &indexAt);
            if (!index) { ++s_noVertices; return; }
            for (i = 0u; i < n; ++i) index[i] = s_element[i] - low;
        }
        if (!kept) {
            const uint32_t bytes = (s_inlineWords ? n : high - low + 1u) * step0;
            out = ring(bytes, &at);
            if (!out) { ++s_noVertices; return; }
            copy_words(out, s_inlineWords ? (const uint8_t *)s_inline + raw.base : g_ram + raw.base + low * step0, bytes);
            ++s_rawDraws; s_rawVertices += bytes / step0;
        } else out = (float *)s_ring;
    } else if (kept && s_elements) {
        uint32_t *index = (uint32_t *)ring(n * 4u, &at);
        if (!index) { ++s_noVertices; return; }
        for (i = 0u; i < n; ++i) index[i] = s_element[i] - low;
        out = (float *)index;
    } else if (kept) out = (float *)s_ring;                /* only listed, never written */
    else out = ring(n * slots * 16u, &at);
    if (!out) { ++s_noVertices; return; }
    if (!kept && !isRaw) for (i = 0u; i < 16u; ++i) {
        float *to = out + slot * 4u;
        const uint32_t f = K(0x1760u + i * 4u), step = slots * 4u;
        uint32_t k;
        if (!(inputs & (1u << i))) continue;
        ++slot;
        if (s_immediate) {
            const float *from = (const float *)s_inline + i * 4u;
            for (k = 0u; k < n; ++k, to += step, from += 64u) memcpy(to, from, 16u);
        } else if (!((f >> 4) & 15u)) {
            for (k = 0u; k < n; ++k, to += step) memcpy(to, s_attr[i], 16u);
        } else if (s_inlineWords) {
            expand(to, step, n, (const uint8_t *)s_inline + offsets[i], s_inlineWords * 4u - offsets[i], f, NULL, 0u, stride);
        } else {
            uint32_t base = 0u, limit = 0u;
            const uint32_t o = K(0x1720u + i * 4u);
            k1nv_dma(K(o >> 31 ? 0x1A0u : 0x19Cu), &base, &limit);
            base = (base + (o & 0x7FFFFFFFu)) & 0x07FFFFFFu;
            if (base >= RAM_SIZE) { ++s_badVertex; for (k = 0u; k < n; ++k, to += step) memset(to, 0, 16u); continue; }
            expand(to, step, n, g_ram + base, RAM_SIZE - base, f, s_elements ? s_element : NULL, s_start, f >> 8);
        }
    }
    s_vertices += n;

    TICK(t5); s_time[T_VERTEX] += t5 - t4;
    if (!state_same()) render_state();
    scissor();
    TICK(t6); s_time[T_STATE] += t6 - t5;
    for (i = 0u; i < 4u; ++i) {
        D3DDevice_SetTexture_Inline(DEV, i, tex[i]);
        if (tex[i]) sampler(i, pc[19u + i][0] != 1.0f, (depth & (0x11u << i)) != 0u);
    }
    for (i = 0u; i < 4u; ++i) { pc[19u + i][2] = 1.0f / (float)s_color->w; pc[19u + i][3] = 1.0f / (float)s_color->h; }
    host[0] = (float)s_color->w; host[1] = (float)s_color->h; host[3] = 0.0f;
    host[2] = ((K(0x208u) >> 4) & 15u) == 1u ? 65535.0f : 16777215.0f;
    if ((K(0x1E94u) & 3u) == 2u) {
        if (s_constantsFixed) { s_constantLow = 0u; s_constantHigh = 192u; s_constantsFixed = 0u; }
        s_constantLow &= ~3u; s_constantHigh = (s_constantHigh + 3u) & ~3u;      /* the device sends them in fours */
        if (s_constantLow < s_constantHigh)
            D3DDevice_SetVertexShaderConstantF(DEV, s_constantLow, &s_constant[s_constantLow][0], s_constantHigh - s_constantLow);
        s_constantLow = 192u; s_constantHigh = 0u;
    } else { D3DDevice_SetVertexShaderConstantF(DEV, 0, (const float *)&K(0x680u), 4); s_constantsFixed = 1u; }
    if (!s_stateBound || memcmp(s_hostFor, host, sizeof(host))) { memcpy(s_hostFor, host, sizeof(host)); D3DDevice_SetVertexShaderConstantF(DEV, 192, host, 1); }
    {
    uint32_t words[19];
    for (i = 0u; i < 16u; ++i) words[i] = K(0xA60u + i * 4u);
    words[16] = K(0x1E20u); words[17] = K(0x1E24u); words[18] = K(0x2A8u);
    if (!s_stateBound || memcmp(s_wordsFor, words, sizeof(words)) || memcmp(s_scaleFor, pc[19], sizeof(s_scaleFor))) {
    memcpy(s_wordsFor, words, sizeof(words)); memcpy(s_scaleFor, pc[19], sizeof(s_scaleFor));
    for (i = 0u; i < 8u; ++i) { color4(K(0xA60u + i * 4u), pc[i]); color4(K(0xA80u + i * 4u), pc[8u + i]); }
    color4(K(0x1E20u), pc[16]); color4(K(0x1E24u), pc[17]);
    { const uint32_t c = K(0x2A8u); color4((c & 0xFF00FF00u) | ((c & 255u) << 16) | ((c >> 16) & 255u), pc[18]); }
    D3DDevice_SetPixelShaderConstantF(DEV, 0, &pc[0][0], 23);
    }
    }
    {
        D3DVertexDeclaration *d = isRaw ? raw.decl : declaration(inputs);
        if (!s_stateBound || s_declFor != d) D3DDevice_SetVertexDeclaration(DEV, d);
        if (!s_stateBound || s_vsFor != vs->shader) D3DDevice_SetVertexShader(DEV, (D3DVertexShader *)vs->shader);
        if (!s_stateBound || s_psFor != ps->shader) D3DDevice_SetPixelShader(DEV, (D3DPixelShader *)ps->shader);
        s_declFor = d; s_vsFor = vs->shader; s_psFor = ps->shader; s_stateBound = 1u;
    }
    if (isRaw) {
        D3DDevice_SetStreamSource_Inline(DEV, 0, kept ? &s_keptBuffer : &s_ringBuffer, kept ? kept->at : at, step0);
        if (raw.fixed) D3DDevice_SetStreamSource_Inline(DEV, 1, &s_ringBuffer, fixedAt, 0);
        if (s_elements) {
            D3DDevice_SetIndices(DEV, &s_indexBuffer);
            D3DDevice_DrawIndexedVertices(DEV, (D3DPRIMITIVETYPE)prims[s_mode], 0, indexAt / 4u, n);
        } else D3DDevice_DrawVertices(DEV, (D3DPRIMITIVETYPE)prims[s_mode], 0, n);
    } else if (kept) {
        D3DDevice_SetStreamSource_Inline(DEV, 0, &s_keptBuffer, kept->at, slots * 16u);
        if (s_elements) {
            D3DDevice_SetIndices(DEV, &s_indexBuffer);
            D3DDevice_DrawIndexedVertices(DEV, (D3DPRIMITIVETYPE)prims[s_mode], 0, at / 4u, n);
        } else D3DDevice_DrawVertices(DEV, (D3DPRIMITIVETYPE)prims[s_mode], 0, n);
    } else {
        D3DDevice_SetStreamSource_Inline(DEV, 0, &s_ringBuffer, at, slots * 16u);
        D3DDevice_DrawVertices(DEV, (D3DPRIMITIVETYPE)prims[s_mode], 0, n);
    }
    ++s_drawn;
    touched();
    if (s_zeta && K(0x30Cu) && K(0x35Cu)) depth_touched();
    /* The title copies its depth buffer by drawing it as a picture onto memory it
     * then uses for depth. Copy the real depth as well. */
    if ((depth & 0x11u) && !s_zeta && !K(0x304u)) {
        Surface *z = surface(s_color->offset, s_color->w, s_color->h, s_color->pitch, 1u);
        if (reside(z, s_color)) {
            s_zeta = z;
            bind_raw(s_color, z);
            blit(tex[0], z->w, z->h, 1);
            unbind_textures();
            depth_touched();
            s_color->stamp = ++s_stamp;               /* same content: prefer the colour copy */
            s_color->hidden = 1u;
            ++s_depthCopies;
        }
    }
    TOOK(T_SUBMIT, t6);
    TOOK(T_DRAW, t0);
    if (LISTING) {
        char line[420];
        const float *v = out;
        sprintf(line, "K1-RS19 LIST: f=%u d=%u mode=%u n=%u rt=%08X %ux%u z=%08X vs=%u:%08X ps=%08X tex=%X en=%X fmt=%08X/%08X at=%08X/%08X blend=%u:%X:%X:%X at=%u:%X:%X z=%u%u:%X clip=%08X/%08X zc=%08X mask=%08X cull=%u:%X:%X v0=%.2f,%.2f,%.2f,%.2f",
            g_k1drFrames, s_draws, s_mode, n, s_color->offset, s_color->w, s_color->h, s_zeta ? s_zeta->offset : 0u,
            K(0x1E94u) & 3u, (unsigned)vs->key, (unsigned)ps->key, K(0x1E70u), enabled, K(0x1B04u), K(0x1B44u), K(0x1B00u), K(0x1B40u),
            K(0x304u), K(0x344u), K(0x348u), K(0x350u), K(0x300u), K(0x33Cu), K(0x340u), K(0x30Cu), K(0x35Cu), K(0x354u),
            K(0x394u), K(0x398u), K(0x1D78u), K(0x358u), K(0x308u), K(0x39Cu), K(0x3A0u), v[0], v[1], v[2], v[3]);
        trace(line);
    }
}

/* ================= frame end ================= */
static void present(void)
{
    Surface *s = NULL;
    uint32_t i;
    const uint32_t scan = k1nv_scanout() & 0x03FFFFFFu;
    if (!setup()) return;
    for (i = 0u; i < 32u; ++i)
        if (s_surface[i].w && !s_surface[i].depth && s_surface[i].offset == scan && scan && s_surface[i].dirty) s = &s_surface[i];
    if (!s || !s->resident) {
        /* D3D programs the scan-out address in its vertical-blank interrupt, which
         * does not run here. The finished picture is the newest plain full-size one. */
        s = NULL;
        for (i = 0u; i < 32u; ++i) {
            Surface *c = &s_surface[i];
            if (c->w && !c->depth && c->resident && c->stamp && !c->hidden && (!s || c->stamp > s->stamp)) s = c;
        }
        if (!s) s = s_lastColor;
    }
    ++g_k1drFrames;
    s_heavy = s_draws - s_frameDraws > 100u;
    if (s_heavy) ++s_busy;
    s_frameDraws = s_draws;
    if (!s || !s->resident) return;
    if (!s_front[0] || s_frontW != s->w || s_frontH != s->h) {
        D3DTexture *old[2] = { s_front[0], s_front[1] };
        for (i = 0u; i < 2u; ++i)
            s_front[i] = (D3DTexture *)D3DDevice_CreateTexture(s->w, s->h, 1, 1, 0, D3DFMT_LE_X8R8G8B8, D3DPOOL_DEFAULT, D3DRTYPE_TEXTURE);
        s_frontW = s->w; s_frontH = s->h;
        if (!s_front[0] || !s_front[1]) { s_front[0] = NULL; trace("K1-RS19 DRAW: front buffer allocation failed"); return; }
        (void)old;                               /* the display may still be reading them; sizes change rarely */
    }
    unbind_textures();
    bind_raw(s, NULL);
    D3DDevice_Resolve(DEV, D3DRESOLVE_RENDERTARGET0, NULL, s_front[s_frontAt], NULL, 0, 0, NULL, 1.0f, 0, NULL);
    if (s_heavy) D3DDevice_SynchronizeToPresentationInterval(DEV);     /* not for loading screens */
    D3DDevice_Swap(DEV, s_front[s_frontAt], NULL);
    s_frontAt ^= 1u;
    if (g_k1drFrames == 1u) trace("K1-RS19 DRAW: first frame shown");
}

/* ================= methods ================= */
static void immediate_vertex(void)
{
    if ((s_immediate + 1u) * 64u > MAX_INLINE || !s_mode) return;
    memcpy(s_inline + s_immediate * 64u, s_attr, sizeof(s_attr));
    ++s_immediate;
}

static void add_element(uint32_t v) { if (s_elements < MAX_ELEMENTS) s_element[s_elements++] = v; }

static void flatten(void)
{
    uint32_t i;
    for (i = 0u; i < s_count; ++i) add_element(s_start + i);
    s_count = 0u;
}

/* n words of one kind, straight from the push buffer. */
void k1dr_bulk(uint32_t m, const uint8_t *p, uint32_t n)
{
    uint32_t i;
    if (m == 0x1818u) {
        if (!s_mode) return;
        if (n > MAX_INLINE - s_inlineWords) n = MAX_INLINE - s_inlineWords;
        memcpy(&s_inline[s_inlineWords], p, n * 4u);
        s_inlineWords += n;
    } else if (m == 0x1800u) {
        if (!s_mode) return;
        if (s_count) flatten();
        if (n * 2u > MAX_ELEMENTS - s_elements) n = (MAX_ELEMENTS - s_elements) / 2u;
        for (i = 0u; i < n; ++i) {
            const uint32_t v = (uint32_t)__loadwordbytereverse(i * 4, (void *)p);
            s_element[s_elements + i * 2u] = v & 0xFFFFu; s_element[s_elements + i * 2u + 1u] = v >> 16;
        }
        s_elements += n * 2u;
    } else {
        for (i = 0u; i < n; ++i) {
            const uint32_t c = ((m >> 2) + i) & 3u;
            if (s_constantLoad >= 192u) return;
            ((uint32_t *)s_constant[s_constantLoad])[c] = (uint32_t)__loadwordbytereverse(i * 4, (void *)p);
            if (s_constantLoad < s_constantLow) s_constantLow = s_constantLoad;
            if (s_constantLoad >= s_constantHigh) s_constantHigh = s_constantLoad + 1u;
            if (c == 3u) ++s_constantLoad;
        }
    }
}

void k1dr_method(uint32_t m, uint32_t v)
{
    if (m >= 0xB00u && m < 0xB80u) {
        const uint32_t c = (m >> 2) & 3u;
        if (s_programLoad < 136u) {
            if (s_program[s_programLoad][c] != v) { s_program[s_programLoad][c] = v; s_programDirty = 1u; }
            if (c == 3u) ++s_programLoad;
        }
        return;
    }
    if (m >= 0xB80u && m < 0xC00u) {
        const uint32_t c = (m >> 2) & 3u;
        if (s_constantLoad < 192u) {
            s_constant[s_constantLoad][c] = asf(v);
            if (s_constantLoad < s_constantLow) s_constantLow = s_constantLoad;
            if (s_constantLoad >= s_constantHigh) s_constantHigh = s_constantLoad + 1u;
            if (c == 3u) ++s_constantLoad;
        }
        return;
    }
    if (m >= 0x1880u && m < 0x1900u) {
        const uint32_t i = (m - 0x1880u) >> 3, c = (m >> 2) & 1u;
        s_attr[i][c] = asf(v); s_attr[i][2] = 0.0f; s_attr[i][3] = 1.0f;
        if (!i && c) immediate_vertex();
        return;
    }
    if (m >= 0x1900u && m < 0x1940u) {
        const uint32_t i = (m - 0x1900u) >> 2;
        s_attr[i][0] = (float)(int16_t)v; s_attr[i][1] = (float)(int16_t)(v >> 16); s_attr[i][2] = 0.0f; s_attr[i][3] = 1.0f;
        if (!i) immediate_vertex();
        return;
    }
    if (m >= 0x1940u && m < 0x1980u) {
        const uint32_t i = (m - 0x1940u) >> 2;
        s_attr[i][0] = (v & 255u) / 255.0f; s_attr[i][1] = ((v >> 8) & 255u) / 255.0f;
        s_attr[i][2] = ((v >> 16) & 255u) / 255.0f; s_attr[i][3] = (v >> 24) / 255.0f;
        if (!i) immediate_vertex();
        return;
    }
    if (m >= 0x1980u && m < 0x1A00u) {
        const uint32_t i = (m - 0x1980u) >> 3, c = ((m >> 2) & 1u) * 2u;
        s_attr[i][c] = (float)(int16_t)v; s_attr[i][c + 1u] = (float)(int16_t)(v >> 16);
        if (!i && c) immediate_vertex();
        return;
    }
    if (m >= 0x1A00u && m < 0x1B00u) {
        const uint32_t i = (m - 0x1A00u) >> 4, c = (m >> 2) & 3u;
        s_attr[i][c] = asf(v);
        if (!i && c == 3u) immediate_vertex();
        return;
    }
    if (m >= 0x1500u && m < 0x150Cu) {
        s_attr[0][(m - 0x1500u) >> 2] = asf(v);
        if (m == 0x1508u) { s_attr[0][3] = 1.0f; immediate_vertex(); }
        return;
    }
    if (m >= 0x1518u && m < 0x1528u) {
        s_attr[0][(m - 0x1518u) >> 2] = asf(v);
        if (m == 0x1524u) immediate_vertex();
        return;
    }
    switch (m) {
    case 0x1E9Cu: s_programLoad = v; break;
    case 0x1EA4u: s_constantLoad = v; break;
    case 0x17FCu:
        if (!v) { if (s_mode) draw(); s_mode = 0u; }
        else { s_mode = v; s_count = s_elements = s_inlineWords = s_immediate = 0u; }
        break;
    case 0x1800u: if (s_mode) { if (s_count) flatten(); add_element(v & 0xFFFFu); add_element(v >> 16); } break;
    case 0x1808u: if (s_mode) { if (s_count) flatten(); add_element(v); } break;
    case 0x1810u:
        if (s_mode) {
            const uint32_t first = v & 0xFFFFFFu, n = (v >> 24) + 1u;
            uint32_t i;
            if (s_elements) for (i = 0u; i < n; ++i) add_element(first + i);
            else if (!s_count) { s_start = first; s_count = n; }
            else if (first == s_start + s_count) s_count += n;
            else { draw(); s_start = first; s_count = n; }
        }
        break;
    case 0x1818u: if (s_mode && s_inlineWords < MAX_INLINE) __storewordbytereverse(v, 0, &s_inline[s_inlineWords++]); break;
    case 0x1D94u: clear(v); break;
    case 0x0130u: { const uint32_t was = g_k1GpuWhere; TICK(t); g_k1GpuWhere = 3u; present(); g_k1GpuWhere = was; TOOK(T_PRESENT, t); } break;
    }
}

void k1dr_report(void)
{
    char line[420];
    sprintf(line, "K1-RS19 DRAW: frames=%u draws=%u drawn=%u vertices=%u clears=%u part_clears=%u uploads=%u texture_kb=%u resolves=%u evictions=%u restores=%u",
        g_k1drFrames, s_draws, s_drawn, s_vertices, s_clears, s_partClears, s_uploads, s_textureBytes / 1024u, s_resolves, s_evictions, s_restores);
    trace(line);
    sprintf(line, "K1-RS19 SKIPPED: no_target=%u no_shader=%u no_vertices=%u bad_vertex=%u shaders=%u shader_fails=%u depth_textures=%u bad_formats=%08X/%08X/%08X/%08X",
        s_noTarget, s_noShader, s_noVertices, s_badVertex, s_shaders, s_shaderFails, s_depthTex,
        s_badFormat[0], s_badFormat[1], s_badFormat[2], s_badFormat[3]);
    trace(line);
#define MS(i) ((unsigned)(s_time[i] / 49875u))
    sprintf(line, "K1-RS19 TIME: draw_ms=%u texture=%u shader=%u target=%u vertex=%u state=%u submit=%u present=%u hashed_kb=%u depth_reads=%u depth_copies=%u",
        MS(T_DRAW), MS(T_TEXTURE), MS(T_SHADER), MS(T_TARGET), MS(T_VERTEX), MS(T_STATE), MS(T_SUBMIT), MS(T_PRESENT), s_hashed, s_depthReads, s_depthCopies);
    trace(line);
    sprintf(line, "K1-RS21 KEPT: raw=%u/%u no=%u,%u,%u,%u same=%u hits=%u builds=%u resets=%u kb=%u converted: inline=%u sparse=%u full=%u first=%u changed=%u often=%u", s_rawDraws, s_rawVertices, s_rawNo[0], s_rawNo[1], s_rawNo[2], s_rawNo[3], s_keepSame, s_keepHits, s_keepBuilds, s_keepResets, s_keptAt / 1024u,
        s_why[0], s_why[1], s_why[2], s_why[3], s_why[4], s_why[5]);
    trace(line);
}
