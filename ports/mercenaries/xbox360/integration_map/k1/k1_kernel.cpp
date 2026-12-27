/* K1-RS20: Xbox kernel services the title imports that had no handler yet.
 * Returns 0 for anything it does not implement, so the caller keeps its fence.
 */
#include "translated_runtime.h"

HANDLE phase5c_read_native_handle(uint32_t token);
int phase5b_translate_storage_path(const char *xbox, char *native, uint32_t room, int *root);
uint32_t phase5b_open_status_from_error(DWORD error);
const char *phase5b_read_handle_path(uint32_t token);

static uint32_t arg(uint32_t i) { return recomp_guest_read32(g_esp + 4u + i * 4u); }
static int inside(uint32_t a, uint32_t n) { return a >= 0x10000u && n < RAM_SIZE && a <= RAM_SIZE - n; }
static void put32(uint32_t a, uint32_t v) { recomp_guest_write32(a, v); }
static void put64(uint32_t a, uint32_t lo, uint32_t hi) { put32(a, lo); put32(a + 4u, hi); }

/* SHA-1 (FIPS 180-1). The state lives in the title's own 116-byte context. */
struct Sha { uint32_t state[5]; uint32_t bytes; uint8_t block[64]; };

static void sha_block(Sha *s)
{
    uint32_t w[80], a = s->state[0], b = s->state[1], c = s->state[2], d = s->state[3], e = s->state[4], t;
    int i;
    for (i = 0; i < 16; ++i)
        w[i] = (uint32_t)s->block[i * 4] << 24 | (uint32_t)s->block[i * 4 + 1] << 16 |
               (uint32_t)s->block[i * 4 + 2] << 8 | s->block[i * 4 + 3];
    for (; i < 80; ++i) w[i] = _rotl(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    for (i = 0; i < 80; ++i)
    {
        if (i < 20) t = ((b & c) | (~b & d)) + 0x5A827999u;
        else if (i < 40) t = (b ^ c ^ d) + 0x6ED9EBA1u;
        else if (i < 60) t = ((b & c) | (b & d) | (c & d)) + 0x8F1BBCDCu;
        else t = (b ^ c ^ d) + 0xCA62C1D6u;
        t += _rotl(a, 5) + e + w[i];
        e = d; d = c; c = _rotl(b, 30); b = a; a = t;
    }
    s->state[0] += a; s->state[1] += b; s->state[2] += c; s->state[3] += d; s->state[4] += e;
}

static void sha_init(Sha *s)
{
    memset(s, 0, sizeof(*s));
    s->state[0] = 0x67452301u; s->state[1] = 0xEFCDAB89u; s->state[2] = 0x98BADCFEu;
    s->state[3] = 0x10325476u; s->state[4] = 0xC3D2E1F0u;
}

static void sha_add(Sha *s, const uint8_t *p, uint32_t n)
{
    while (n)
    {
        const uint32_t at = s->bytes & 63u, take = n < 64u - at ? n : 64u - at;
        memcpy(s->block + at, p, take);
        s->bytes += take; p += take; n -= take;
        if (!(s->bytes & 63u)) sha_block(s);
    }
}

static void sha_end(Sha *s, uint8_t *out)
{
    static const uint8_t pad[64] = { 0x80 };
    const uint32_t bytes = s->bytes;
    uint8_t size[8];
    int i;
    sha_add(s, pad, ((55u - bytes) & 63u) + 1u);
    memset(size, 0, 8);
    size[3] = (uint8_t)(bytes >> 29); size[4] = (uint8_t)(bytes >> 21); size[5] = (uint8_t)(bytes >> 13);
    size[6] = (uint8_t)(bytes >> 5); size[7] = (uint8_t)(bytes << 3);
    sha_add(s, size, 8u);
    for (i = 0; i < 20; ++i) out[i] = (uint8_t)(s->state[i >> 2] >> (24 - (i & 3) * 8));
}

static int file_information(void)
{
    const uint32_t handle = arg(0), iosb = arg(1), info = arg(2), length = arg(3), cls = arg(4);
    HANDLE file = phase5c_read_native_handle(handle);
    char line[160];
    if (!file || !inside(iosb, 8u) || !inside(info, 24u)) return 0;
    if (cls == 14u && length >= 8u)                        /* current position */
    {
        LONG high = 0;
        const DWORD low = SetFilePointer(file, 0, &high, FILE_CURRENT);
        if (low == 0xFFFFFFFFu && GetLastError() != ERROR_SUCCESS) return 0;
        put64(info, low, (uint32_t)high);
        put32(iosb, 0u); put32(iosb + 4u, 8u);
        sprintf(line, "K1-RS20 FILE POSITION: handle=%08X at=%08X", handle, low);
    }
    else if (cls == 5u && length >= 24u)                   /* size */
    {
        DWORD high = 0u;
        const DWORD low = GetFileSize(file, &high);
        if (low == 0xFFFFFFFFu && GetLastError() != ERROR_SUCCESS) return 0;
        put64(info, (low + 0x3FFFu) & ~0x3FFFu, high + (low > 0xFFFFC000u ? 1u : 0u));
        put64(info + 8u, low, high);
        put32(info + 16u, 1u); put32(info + 20u, 0u);
        put32(iosb, 0u); put32(iosb + 4u, 24u);
        sprintf(line, "K1-RS20 FILE SIZE: handle=%08X size=%08X", handle, low);
    }
    else return 0;
    {
        static uint32_t shown;
        if (++shown <= 20u) trace(line);
    }
    g_eax = 0u;
    return 1;
}

static uint32_t s_deleteHandle;                           /* one file marked delete-on-close */
static char s_deletePath[260];

static int resize(HANDLE file, uint32_t low, uint32_t high)
{
    LONG at = 0, to = (LONG)high;
    const DWORD here = SetFilePointer(file, 0, &at, FILE_CURRENT);
    int ok;
    SetLastError(ERROR_SUCCESS);
    if (SetFilePointer(file, (LONG)low, &to, FILE_BEGIN) == 0xFFFFFFFFu && GetLastError() != ERROR_SUCCESS) return 0;
    ok = SetEndOfFile(file);
    SetFilePointer(file, (LONG)here, &at, FILE_BEGIN);
    return ok;
}

static int set_information(void)                          /* NtSetInformationFile; class 14 stays with its own handler */
{
    const uint32_t handle = arg(0), iosb = arg(1), info = arg(2), length = arg(3), cls = arg(4);
    HANDLE file = phase5c_read_native_handle(handle);
    const char *path = phase5b_read_handle_path(handle);
    char line[400];
    int ok = 1;
    if (!file || !path || !inside(iosb, 8u) || !inside(info, length ? length : 1u)) return 0;
    if (cls == 4u && length >= 40u)                        /* dates and attributes; 0 and -1 mean "leave" */
    {
        FILETIME t[3];
        const FILETIME *use[3];
        const uint32_t attributes = recomp_guest_read32(info + 32u);
        int i, any = 0;
        for (i = 0; i < 3; ++i)
        {
            t[i].dwLowDateTime = recomp_guest_read32(info + i * 8u);
            t[i].dwHighDateTime = recomp_guest_read32(info + i * 8u + 4u);
            use[i] = (t[i].dwLowDateTime | t[i].dwHighDateTime) == 0u ||
                     (t[i].dwLowDateTime & t[i].dwHighDateTime) == 0xFFFFFFFFu ? NULL : &t[i];
            any |= use[i] != NULL;
        }
        if (any) ok = SetFileTime(file, use[0], use[1], use[2]);
        if (ok && attributes) ok = SetFileAttributesA(path, attributes);
        if (!ok)
        {
            /* The cache drive has no use for dates; say so instead of hiding it. */
            sprintf(line, "K1-RS20 FILE DATES not stored: error=%u", GetLastError());
            trace(line);
            ok = 1;
        }
    }
    else if (cls == 13u)
    {
        if (recomp_guest_read8(info))
        {
            if (s_deleteHandle && s_deleteHandle != handle) return 0;
            s_deleteHandle = handle;
            _snprintf(s_deletePath, sizeof(s_deletePath) - 1u, "%s", path);
        }
        else if (s_deleteHandle == handle) s_deleteHandle = 0u;
    }
    else if (cls == 20u && length >= 8u)
        ok = resize(file, recomp_guest_read32(info), recomp_guest_read32(info + 4u));
    else if (cls == 19u && length >= 8u)                   /* room on disk: only shrinks the file, never grows it */
    {
        DWORD high = 0u;
        const DWORD low = GetFileSize(file, &high);
        const uint32_t l = recomp_guest_read32(info), h = recomp_guest_read32(info + 4u);
        if (h < high || (h == high && l < low)) ok = resize(file, l, h);
    }
    else return 0;
    g_eax = ok ? 0u : phase5b_open_status_from_error(GetLastError());
    put32(iosb, g_eax); put32(iosb + 4u, 0u);
    _snprintf(line, sizeof(line) - 1u, "K1-RS20 FILE SET: class=%u %s status=%08X", cls, path, g_eax);
    line[sizeof(line) - 1u] = 0;
    trace(line);
    return 1;
}

/* After NtClose: carry out a pending delete. */
void k1k_closed(uint32_t handle)
{
    char line[340];
    if (!s_deleteHandle || s_deleteHandle != handle) return;
    s_deleteHandle = 0u;
    sprintf(line, "K1-RS20 FILE DELETE: %s ok=%d", s_deletePath, DeleteFileA(s_deletePath));
    trace(line);
}

static int full_attributes(void)                          /* NtQueryFullAttributesFile */
{
    const uint32_t object = arg(0), info = arg(1);
    const uint32_t name = inside(object, 12u) ? recomp_guest_read32(object + 4u) : 0u;
    WIN32_FILE_ATTRIBUTE_DATA d;
    char xbox[260], native[260], line[420];
    uint32_t n, at, i;
    if (!inside(name, 8u) || !inside(info, 56u)) return 0;
    n = recomp_guest_read16(name); at = recomp_guest_read32(name + 4u);
    /* Names relative to an open directory (-3 is the \\?? directory) are not supported. */
    i = recomp_guest_read32(object);
    if (n >= sizeof(xbox) || !inside(at, n) || (i != 0u && i != 0xFFFFFFFDu)) return 0;
    memcpy(xbox, g_ram + at, n); xbox[n] = 0;
    if (!phase5b_translate_storage_path(xbox, native, sizeof(native), NULL)) return 0;
    for (i = 0u; native[i]; ++i) if (native[i] == '/') native[i] = '\\';
    if (i > 6u && native[i - 1u] == '\\') native[i - 1u] = 0;
    memset(&d, 0, sizeof(d));
    if (!GetFileAttributesExA(native, GetFileExInfoStandard, &d))
        g_eax = phase5b_open_status_from_error(GetLastError());
    else
    {
        const uint32_t low = d.nFileSizeLow, high = d.nFileSizeHigh;
        put64(info, d.ftCreationTime.dwLowDateTime, d.ftCreationTime.dwHighDateTime);
        put64(info + 8u, d.ftLastAccessTime.dwLowDateTime, d.ftLastAccessTime.dwHighDateTime);
        put64(info + 16u, d.ftLastWriteTime.dwLowDateTime, d.ftLastWriteTime.dwHighDateTime);
        put64(info + 24u, d.ftLastWriteTime.dwLowDateTime, d.ftLastWriteTime.dwHighDateTime);
        put64(info + 32u, (low + 0x3FFFu) & ~0x3FFFu, high + (low > 0xFFFFC000u ? 1u : 0u));
        put64(info + 40u, low, high);
        put32(info + 48u, d.dwFileAttributes ? d.dwFileAttributes : FILE_ATTRIBUTE_NORMAL);
        put32(info + 52u, 0u);
        g_eax = 0u;
    }
    _snprintf(line, sizeof(line) - 1u, "K1-RS20 FILE ATTRIBUTES: %s -> %s status=%08X", xbox, native, g_eax);
    line[sizeof(line) - 1u] = 0;
    trace(line);
    return 1;
}

/* Interrupts, deferred calls and timers. Everything runs on the one guest
 * thread, between two translated blocks, with the CPU state put back after. */
void k1apu_lock(void);
void k1apu_unlock(void);
int k1apu_irq(void);
recomp_func_t phase4c_lookup_pack_func(uint32_t xbox_va);

struct Cpu { uint32_t r[10]; double fp[8]; uint64_t mm[8]; float xmm[8][4]; uint16_t cw, sw; };
static void cpu_save(Cpu *c)
{
    c->r[0] = g_eax; c->r[1] = g_ebx; c->r[2] = g_ecx; c->r[3] = g_edx; c->r[4] = g_esi; c->r[5] = g_edi;
    c->r[6] = g_esp; c->r[7] = g_seh_ebp; c->r[8] = g_fp_top;
    memcpy(c->fp, g_fp_stack, sizeof(c->fp));
    c->mm[0] = g_mm0; c->mm[1] = g_mm1; c->mm[2] = g_mm2; c->mm[3] = g_mm3;
    c->mm[4] = g_mm4; c->mm[5] = g_mm5; c->mm[6] = g_mm6; c->mm[7] = g_mm7;
    memcpy(c->xmm[0], g_xmm0, 16); memcpy(c->xmm[1], g_xmm1, 16); memcpy(c->xmm[2], g_xmm2, 16); memcpy(c->xmm[3], g_xmm3, 16);
    memcpy(c->xmm[4], g_xmm4, 16); memcpy(c->xmm[5], g_xmm5, 16); memcpy(c->xmm[6], g_xmm6, 16); memcpy(c->xmm[7], g_xmm7, 16);
    c->cw = g_x87_control_word; c->sw = g_x87_status_word;
}
static void cpu_load(const Cpu *c)
{
    g_eax = c->r[0]; g_ebx = c->r[1]; g_ecx = c->r[2]; g_edx = c->r[3]; g_esi = c->r[4]; g_edi = c->r[5];
    g_esp = c->r[6]; g_seh_ebp = c->r[7]; g_fp_top = c->r[8];
    memcpy(g_fp_stack, c->fp, sizeof(c->fp));
    g_mm0 = c->mm[0]; g_mm1 = c->mm[1]; g_mm2 = c->mm[2]; g_mm3 = c->mm[3];
    g_mm4 = c->mm[4]; g_mm5 = c->mm[5]; g_mm6 = c->mm[6]; g_mm7 = c->mm[7];
    memcpy(g_xmm0, c->xmm[0], 16); memcpy(g_xmm1, c->xmm[1], 16); memcpy(g_xmm2, c->xmm[2], 16); memcpy(g_xmm3, c->xmm[3], 16);
    memcpy(g_xmm4, c->xmm[4], 16); memcpy(g_xmm5, c->xmm[5], 16); memcpy(g_xmm6, c->xmm[6], 16); memcpy(g_xmm7, c->xmm[7], 16);
    g_x87_control_word = c->cw; g_x87_status_word = c->sw;
}

struct Dpc { uint32_t object, a1, a2; };
struct Timer { uint32_t object, dpc; ULONGLONG due; };
static uint32_t s_interrupt[8], s_interrupts;
static Dpc s_dpc[64];
static Timer s_timer[64];
static uint32_t s_dpcs, s_timers;
static int s_inIsr, s_inDpc;
static uint32_t s_isrRuns, s_dpcRuns, s_timerRuns, s_missing;

static ULONGLONG now100(void)
{
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    return (ULONGLONG)ft.dwHighDateTime << 32 | ft.dwLowDateTime;
}
static void push(uint32_t v) { g_esp -= 4u; recomp_guest_write32(g_esp, v); }

/* 002A16A1, the sound driver's timer callback, is a stub the translator missed:
 * mov ecx,[esp+8]; call 002A12E3; ret 10h */
static void dsound_timer(void)
{
    g_ecx = recomp_guest_read32(g_esp + 8u);
    push(0u);
    phase4c_lookup_pack_func(0x002A12E3u)();
    g_esp += 20u;
}
static recomp_func_t routine(uint32_t va)
{
    recomp_func_t fn = va == 0x002A16A1u ? dsound_timer : phase4c_lookup_pack_func(va);
    if (!fn && ++s_missing <= 16u)
    {
        char line[96];
        sprintf(line, "K1-RS20 CALLBACK MISSING: %08X", va);
        trace(line);
    }
    return fn;
}
static int dpc_queue(uint32_t object, uint32_t a1, uint32_t a2)
{
    uint32_t i;
    if (!object || s_dpcs == 64u) return 0;
    for (i = 0u; i < s_dpcs; ++i) if (s_dpc[i].object == object) return 0;
    s_dpc[s_dpcs].object = object; s_dpc[s_dpcs].a1 = a1; s_dpc[s_dpcs++].a2 = a2;
    put32(object + 20u, a1); put32(object + 24u, a2);
    return 1;
}
static int dpc_remove(uint32_t object)
{
    uint32_t i;
    for (i = 0u; i < s_dpcs; ++i)
        if (s_dpc[i].object == object)
        {
            memmove(&s_dpc[i], &s_dpc[i + 1u], (--s_dpcs - i) * sizeof(Dpc));
            return 1;
        }
    return 0;
}
static int timer_remove(uint32_t object)
{
    uint32_t i;
    for (i = 0u; i < s_timers; ++i)
        if (s_timer[i].object == object) { s_timer[i] = s_timer[--s_timers]; recomp_guest_write8(object + 3u, 0u); return 1; }
    return 0;
}
static int timer_set(void)
{
    const uint32_t object = arg(0), low = arg(1), high = arg(2), dpc = arg(3);
    LONGLONG due = (LONGLONG)((ULONGLONG)high << 32 | low);
    const int was = timer_remove(object);
    if (s_timers == 64u) return -1;
    if (due < 0) due = (LONGLONG)now100() - due;
    recomp_guest_write8(object + 3u, 1u);
    put32(object + 4u, 0u); put64(object + 16u, (uint32_t)due, (uint32_t)((ULONGLONG)due >> 32));
    put32(object + 32u, dpc); put32(object + 36u, 0u);
    s_timer[s_timers].object = object; s_timer[s_timers].dpc = dpc; s_timer[s_timers++].due = (ULONGLONG)due;
    return was;
}

void k1k_deliver(uint32_t *irql)
{
    uint32_t i, n;
    Cpu cpu;
    if (s_inIsr) return;
    if (k1apu_irq())
        for (i = 0u; i < s_interrupts; ++i)
        {
            const uint32_t o = s_interrupt[i];
            recomp_func_t fn;
            if (recomp_guest_read32(o + 8u) != 5u || !recomp_guest_read8(o + 0x10u)) continue;
            fn = routine(recomp_guest_read32(o));
            if (!fn) continue;
            cpu_save(&cpu);
            s_inIsr = 1; k1apu_lock();
            push(recomp_guest_read32(o + 4u)); push(o); push(0u);
            fn();
            k1apu_unlock(); s_inIsr = 0;
            cpu_load(&cpu);
            ++s_isrRuns;
        }
    if (s_timers)
    {
        const ULONGLONG now = now100();
        for (i = 0u; i < s_timers;)
        {
            if (s_timer[i].due > now) { ++i; continue; }
            {
                const Timer t = s_timer[i];
                s_timer[i] = s_timer[--s_timers];
                recomp_guest_write8(t.object + 3u, 0u);
                put32(t.object + 4u, 1u);
                if (t.dpc) dpc_queue(t.dpc, (uint32_t)now, (uint32_t)(now >> 32));
                ++s_timerRuns;
            }
        }
    }
    if (s_inDpc || *irql >= 2u) return;
    for (n = 0u; s_dpcs && n < 64u; ++n)
    {
        const Dpc d = s_dpc[0];
        const uint32_t old = *irql;
        recomp_func_t fn;
        dpc_remove(d.object);                              /* a running call may queue itself again */
        fn = routine(recomp_guest_read32(d.object + 12u));
        if (!fn) continue;
        cpu_save(&cpu);
        s_inDpc = 1; *irql = 2u;
        push(d.a2); push(d.a1); push(recomp_guest_read32(d.object + 16u)); push(d.object); push(0u);
        fn();
        s_inDpc = 0; *irql = old;
        cpu_load(&cpu);
        ++s_dpcRuns;
    }
}
void k1k_report(void)
{
    char line[160];
    sprintf(line, "K1-RS20 CALLBACKS: interrupts=%u deferred=%u timers=%u waiting=%u/%u missing=%u",
        s_isrRuns, s_dpcRuns, s_timerRuns, s_dpcs, s_timers, s_missing);
    trace(line);
}

int k1k_call(uint32_t ordinal)
{
    const uint32_t a0 = arg(0), a1 = arg(1);
    FILETIME ft;
    SYSTEMTIME st;
    int i;
    switch (ordinal)
    {
    case 98u:                                              /* KeConnectInterrupt: note it for delivery */
        for (i = 0; i < (int)s_interrupts && s_interrupt[i] != a0; ++i) {}
        if (i == (int)s_interrupts && i < 8) s_interrupt[s_interrupts++] = a0;
        return 0;
    case 97u: g_eax = (uint32_t)timer_remove(a0); break;   /* KeCancelTimer */
    case 119u: g_eax = (uint32_t)dpc_queue(a0, a1, arg(2)); break;
    case 137u: g_eax = (uint32_t)dpc_remove(a0); break;
    case 149u:                                             /* KeSetTimer */
        if (a0 == 0x00869580u) return 0;                   /* the start-up screen saver timer keeps its handler */
        i = timer_set();
        if (i < 0) return 0;
        g_eax = (uint32_t)i; break;
    case 153u:                                             /* KeSynchronizeExecution */
    {
        const uint32_t before = g_esp, context = arg(2);
        recomp_func_t fn = routine(a1);
        if (!fn) return 0;
        ++s_inIsr; k1apu_lock();
        push(context); push(0u);
        fn();
        k1apu_unlock(); --s_inIsr;
        g_esp = before; break;
    }
    case 210u: return full_attributes();
    case 211u: return file_information();                  /* NtQueryInformationFile */
    case 226u: return set_information();
    case 128u:                                             /* KeQuerySystemTime */
        GetSystemTimeAsFileTime(&ft);
        put64(a0, ft.dwLowDateTime, ft.dwHighDateTime);
        break;
    case 139u: case 142u:                                  /* Ke{Restore,Save}FloatingPointState */
        g_eax = 0u; break;                                 /* one guest thread: nothing else touches it */
    case 151u:                                             /* KeStallExecutionProcessor */
    {
        LARGE_INTEGER rate, from, now;
        QueryPerformanceFrequency(&rate); QueryPerformanceCounter(&from);
        do QueryPerformanceCounter(&now);
        while ((now.QuadPart - from.QuadPart) * 1000000 < (LONGLONG)a0 * rate.QuadPart);
        break;
    }
    case 198u:                                             /* NtFlushBuffersFile */
    {
        HANDLE file = phase5c_read_native_handle(a0);
        if (!file || !FlushFileBuffers(file)) return 0;
        put32(a1, 0u); put32(a1 + 4u, 0u);
        g_eax = 0u; break;
    }
    case 304u:                                             /* RtlTimeFieldsToTime */
        st.wYear = recomp_guest_read16(a0); st.wMonth = recomp_guest_read16(a0 + 2u);
        st.wDay = recomp_guest_read16(a0 + 4u); st.wHour = recomp_guest_read16(a0 + 6u);
        st.wMinute = recomp_guest_read16(a0 + 8u); st.wSecond = recomp_guest_read16(a0 + 10u);
        st.wMilliseconds = recomp_guest_read16(a0 + 12u); st.wDayOfWeek = 0;
        g_eax = SystemTimeToFileTime(&st, &ft) ? 1u : 0u;
        if (g_eax) put64(a1, ft.dwLowDateTime, ft.dwHighDateTime);
        break;
    case 305u:                                             /* RtlTimeToTimeFields */
        ft.dwLowDateTime = recomp_guest_read32(a0); ft.dwHighDateTime = recomp_guest_read32(a0 + 4u);
        if (!FileTimeToSystemTime(&ft, &st)) return 0;
        recomp_guest_write16(a1, st.wYear); recomp_guest_write16(a1 + 2u, st.wMonth);
        recomp_guest_write16(a1 + 4u, st.wDay); recomp_guest_write16(a1 + 6u, st.wHour);
        recomp_guest_write16(a1 + 8u, st.wMinute); recomp_guest_write16(a1 + 10u, st.wSecond);
        recomp_guest_write16(a1 + 12u, st.wMilliseconds); recomp_guest_write16(a1 + 14u, st.wDayOfWeek);
        break;
    case 335u: case 336u: case 337u:                       /* XcSHAInit / Update / Final */
    {
        Sha s;
        if (!inside(a0, sizeof(s))) return 0;
        memcpy(&s, g_ram + a0, sizeof(s));
        if (ordinal == 335u) sha_init(&s);
        else if (ordinal == 336u)
        {
            if (!inside(a1, arg(2))) return 0;
            sha_add(&s, g_ram + a1, arg(2));
        }
        else
        {
            if (!inside(a1, 20u)) return 0;
            sha_end(&s, g_ram + a1);
        }
        memcpy(g_ram + a0, &s, sizeof(s));
        break;
    }
    case 340u:                                             /* XcHMAC */
    {
        const uint32_t d1 = arg(2), n1 = arg(3), d2 = arg(4), n2 = arg(5), out = arg(6);
        uint8_t key[64], pad[64], inner[20];
        Sha s;
        memset(key, 0, sizeof(key));
        if (!inside(a0, a1) || !inside(out, 20u) || (n1 && !inside(d1, n1)) || (n2 && !inside(d2, n2))) return 0;
        if (a1 > 64u) { sha_init(&s); sha_add(&s, g_ram + a0, a1); sha_end(&s, key); }
        else memcpy(key, g_ram + a0, a1);
        for (i = 0; i < 64; ++i) pad[i] = key[i] ^ 0x36u;
        sha_init(&s); sha_add(&s, pad, 64u);
        if (n1) sha_add(&s, g_ram + d1, n1);
        if (n2) sha_add(&s, g_ram + d2, n2);
        sha_end(&s, inner);
        for (i = 0; i < 64; ++i) pad[i] = key[i] ^ 0x5Cu;
        sha_init(&s); sha_add(&s, pad, 64u); sha_add(&s, inner, 20u); sha_end(&s, g_ram + out);
        break;
    }
    default: return 0;
    }
    return 1;
}
