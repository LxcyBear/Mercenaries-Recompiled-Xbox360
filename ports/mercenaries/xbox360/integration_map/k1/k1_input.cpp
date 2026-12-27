/* K1-RS20: the title's controller calls answered by the Xbox 360 pad.
 *
 * Replaces the eight statically linked XAPI entry points the PC port also
 * bridges (XInitDevices, XGetDevices, XGetDeviceChanges, XInputOpen/Close,
 * XInputGetCapabilities/GetState/SetState). Handle = port + 1.
 * For automated tests, game:\k1-pad.txt can press buttons while the title
 * runs: "seq milliseconds buttons a b x y black white lt rt lx ly rx ry".
 */
#include "translated_runtime.h"
#include <xinputdefs.h>

static uint32_t s_known, s_packet[4], s_padFile = 1u, s_padSeq, s_padUntil;
static uint8_t s_last[4][18], s_padState[18];

static void put16(uint8_t *p, int v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static int inside(uint32_t a, uint32_t n) { return a >= 0x10000u && a <= RAM_SIZE - n; }
static void put32(uint32_t a, uint32_t v) { if (inside(a, 4u)) __storewordbytereverse(v, 0, g_ram + a); }

static void test_pad(void)
{
    static DWORD next;
    const DWORD now = GetTickCount();
    char text[200];
    DWORD got = 0u;
    HANDLE f;
    int v[15];
    if (!s_padFile || (int)(now - next) < 0) return;
    next = now + 100u;
    f = CreateFileA("game:\\k1-pad.txt", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) { if (!s_padSeq) s_padFile = 0u; return; }
    ReadFile(f, text, sizeof(text) - 1u, &got, NULL);
    CloseHandle(f);
    text[got] = 0;
    if (sscanf(text, "%d %d %d %d %d %d %d %d %d %d %d %d %d %d %d", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6],
               &v[7], &v[8], &v[9], &v[10], &v[11], &v[12], &v[13], &v[14]) != 15) return;
    if ((uint32_t)v[0] == s_padSeq) return;
    {
        char line[160];
        int i;
        s_padSeq = (uint32_t)v[0];
        s_padUntil = now + (DWORD)v[1];
        put16(s_padState, v[2]);
        for (i = 0; i < 8; ++i) s_padState[2 + i] = (uint8_t)v[3 + i];
        for (i = 0; i < 4; ++i) put16(s_padState + 10 + i * 2, v[11 + i]);
        sprintf(line, "K1-RS20 PAD: seq=%u ms=%d buttons=%04X a=%d stick=%d,%d", s_padSeq, v[1], v[2], v[3], v[11], v[12]);
        trace(line);
    }
}

static int read_pad(uint32_t port, uint8_t *pad)
{
    XINPUT_STATE s;
    int found = 0, i;
    memset(pad, 0, 18);
    memset(&s, 0, sizeof(s));
    if (port < 4u && XInputGetState(port, &s) == ERROR_SUCCESS) {
        const WORD b = s.Gamepad.wButtons;
        found = 1;
        put16(pad, b & 0xFF);
        pad[2] = b & XINPUT_GAMEPAD_A ? 255 : 0; pad[3] = b & XINPUT_GAMEPAD_B ? 255 : 0;
        pad[4] = b & XINPUT_GAMEPAD_X ? 255 : 0; pad[5] = b & XINPUT_GAMEPAD_Y ? 255 : 0;
        pad[6] = b & XINPUT_GAMEPAD_RIGHT_SHOULDER ? 255 : 0;      /* Black */
        pad[7] = b & XINPUT_GAMEPAD_LEFT_SHOULDER ? 255 : 0;       /* White */
        pad[8] = s.Gamepad.bLeftTrigger; pad[9] = s.Gamepad.bRightTrigger;
        put16(pad + 10, s.Gamepad.sThumbLX); put16(pad + 12, s.Gamepad.sThumbLY);
        put16(pad + 14, s.Gamepad.sThumbRX); put16(pad + 16, s.Gamepad.sThumbRY);
    }
    if (port == 0u) {
        test_pad();
        if (s_padFile) {
            found = 1;
            if ((int)(s_padUntil - GetTickCount()) > 0) for (i = 0; i < 18; ++i) pad[i] |= s_padState[i];
        }
    }
    return found;
}

static uint32_t present_mask(void)
{
    uint8_t pad[18];
    uint32_t i, mask = 0u;
    for (i = 0u; i < 4u; ++i) if (read_pad(i, pad)) mask |= 1u << i;
    return mask;
}

void k1in_init(void) { trace("K1-RS20 INPUT: XInitDevices"); }

uint32_t k1in_devices(void) { return s_known = present_mask(); }

uint32_t k1in_changes(uint32_t in, uint32_t out)
{
    static DWORD next;
    const DWORD now = GetTickCount();
    uint32_t mask, i, o;
    if ((int)(now - next) < 0) { put32(in, 0u); put32(out, 0u); return 0u; }
    next = now + 250u;                                    /* asking for absent pads is slow */
    mask = present_mask();
    i = mask & ~s_known; o = s_known & ~mask;
    put32(in, i); put32(out, o);
    s_known = mask;
    return (i | o) != 0u;
}

uint32_t k1in_open(uint32_t port)
{
    uint8_t pad[18];
    char line[80];
    const uint32_t handle = port < 4u && read_pad(port, pad) ? port + 1u : 0u;
    sprintf(line, "K1-RS20 INPUT: XInputOpen port=%u handle=%u", port, handle);
    trace(line);
    return handle;
}

uint32_t k1in_caps(uint32_t handle, uint32_t at)
{
    uint8_t pad[18];
    if (!read_pad(handle - 1u, pad)) return ERROR_DEVICE_NOT_CONNECTED;
    if (inside(at, 28u)) { memset(g_ram + at, 0, 28u); g_ram[at] = 1; g_ram[at + 1u] = 1; }
    return ERROR_SUCCESS;
}

uint32_t k1in_state(uint32_t handle, uint32_t at)
{
    uint8_t pad[18];
    const uint32_t port = handle - 1u;
    if (!read_pad(port, pad)) return ERROR_DEVICE_NOT_CONNECTED;
    if (memcmp(pad, s_last[port], 18)) { memcpy(s_last[port], pad, 18); ++s_packet[port]; }
    if (inside(at, 22u)) { put32(at, s_packet[port]); memcpy(g_ram + at + 4u, pad, 18u); }
    return ERROR_SUCCESS;
}

uint32_t k1in_rumble(uint32_t handle, uint32_t at)
{
    XINPUT_VIBRATION v;
    if (handle - 1u >= 4u || !inside(at, 0x46u)) return ERROR_DEVICE_NOT_CONNECTED;
    v.wLeftMotorSpeed = (WORD)(g_ram[at + 0x42u] | g_ram[at + 0x43u] << 8);
    v.wRightMotorSpeed = (WORD)(g_ram[at + 0x44u] | g_ram[at + 0x45u] << 8);
    XInputSetState(handle - 1u, &v);
    return ERROR_SUCCESS;
}
