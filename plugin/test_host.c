/* Stand-in for the game: loads the plugin, plays the game's part (Direct3D 11 textures,
 * telemetry callbacks, DirectInput reads) and the companion app's part (frames in shared
 * memory), and checks what the plugin does with them.
 *
 * Usage: test_host.exe <path to cabinplay.dll>
 */
#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#define DIRECTINPUT_VERSION 0x0800
#include <windows.h>
#include <d3d11.h>
#include <d3d11_3.h>
#include <d3d11_4.h>
#include <dinput.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "frame_protocol.h"

static ID3D11Device *dev;
static ID3D11DeviceContext *ctx;
static IDXGISwapChain *sc;
static int failures;

static void check(int cond, const char *what)
{
    printf("  %-62s %s\n", what, cond ? "ok" : "FAIL");
    if (!cond)
        failures++;
}

static int near_(int a, int b, int tolerance)
{
    return abs(a - b) <= tolerance;
}

static void read_pixel(ID3D11Texture2D *tex, UINT mip, UINT x, UINT y, uint8_t out[4])
{
    D3D11_TEXTURE2D_DESC d;
    ID3D11Texture2D_GetDesc(tex, &d);
    d.Width = d.Width >> mip ? d.Width >> mip : 1;
    d.Height = d.Height >> mip ? d.Height >> mip : 1;
    d.MipLevels = 1;
    d.Usage = D3D11_USAGE_STAGING;
    d.BindFlags = 0;
    d.MiscFlags = 0;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D *st = NULL;
    ID3D11Device_CreateTexture2D(dev, &d, NULL, &st);
    ID3D11DeviceContext_CopySubresourceRegion(ctx, (ID3D11Resource *)st, 0, 0, 0, 0, (ID3D11Resource *)tex, mip, NULL);
    D3D11_MAPPED_SUBRESOURCE m;
    ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)st, 0, D3D11_MAP_READ, 0, &m);
    memcpy(out, (uint8_t *)m.pData + y * m.RowPitch + x * 4, 4);
    ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)st, 0);
    ID3D11Texture2D_Release(st);
}

static ID3D11Texture2D *make_texture(UINT w, UINT h, DXGI_FORMAT fmt, D3D11_USAGE usage, const uint8_t fill[4],
                                     int with_init)
{
    D3D11_TEXTURE2D_DESC d;
    memset(&d, 0, sizeof(d));
    d.Width = w;
    d.Height = h;
    d.ArraySize = 1;
    d.Format = fmt;
    d.SampleDesc.Count = 1;
    d.Usage = usage;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    UINT mips = 0;
    for (UINT a = w, b = h;; a = a > 1 ? a / 2 : 1, b = b > 1 ? b / 2 : 1) {
        mips++;
        if (a == 1 && b == 1)
            break;
    }
    d.MipLevels = mips;

    uint8_t *px = (uint8_t *)malloc((size_t)w * h * 4);
    for (size_t i = 0; i < (size_t)w * h; i++)
        memcpy(px + i * 4, fill, 4);
    D3D11_SUBRESOURCE_DATA init[16];
    for (UINT m = 0; m < mips; m++) {
        init[m].pSysMem = px;
        init[m].SysMemPitch = (w >> m ? w >> m : 1) * 4;
        init[m].SysMemSlicePitch = 0;
    }
    ID3D11Texture2D *tex = NULL;
    HRESULT hr = ID3D11Device_CreateTexture2D(dev, &d, with_init ? init : NULL, &tex);
    if (FAILED(hr))
        printf("  CreateTexture2D failed 0x%08lx\n", (unsigned long)hr);
    if (tex && !with_init)
        for (UINT m = 0; m < mips; m++)
            ID3D11DeviceContext_UpdateSubresource(ctx, (ID3D11Resource *)tex, m, NULL, px, init[m].SysMemPitch, 0);
    free(px);
    return tex;
}

/* The game's navigation render target, as the UI in the .scs lays it out: map in the upper
 * half, mirror views in the lower half, marker strip down the right edge. Stored bottom-up
 * when `flipped`. The green channel encodes the row within each half so the orientation
 * and the placement can be checked; the halves differ in red and blue. */
static ID3D11Texture2D *make_nav_target(int flipped)
{
    D3D11_TEXTURE2D_DESC d;
    memset(&d, 0, sizeof(d));
    d.Width = CABINPLAY_NAV_WIDTH;
    d.Height = CABINPLAY_NAV_HEIGHT;
    d.MipLevels = 1;
    d.ArraySize = 1;
    d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    ID3D11Texture2D *tex = NULL;
    ID3D11Device_CreateTexture2D(dev, &d, NULL, &tex);
    uint8_t *px = (uint8_t *)malloc((size_t)CABINPLAY_NAV_WIDTH * CABINPLAY_NAV_HEIGHT * 4);
    for (UINT row = 0; row < CABINPLAY_NAV_HEIGHT; row++) {
        UINT y = flipped ? CABINPLAY_NAV_HEIGHT - 1 - row : row; /* y = position in the UI, top = 0 */
        int upper = y < CABINPLAY_NAV_HEIGHT / 2;
        for (UINT x = 0; x < CABINPLAY_NAV_WIDTH; x++) {
            uint8_t *p = px + ((size_t)row * CABINPLAY_NAV_WIDTH + x) * 4;
            if (x >= CABINPLAY_NAV_WIDTH - CABINPLAY_DOCK_WIDTH) {
                p[0] = upper ? 0x10 : 0xC0;
                p[1] = upper ? 0xC0 : 0x10;
                p[2] = upper ? 0x10 : 0xC0;
            } else {
                p[0] = upper ? 200 : 30;                   /* R: map 200, mirrors 30 */
                p[1] = (uint8_t)((y % (CABINPLAY_NAV_HEIGHT / 2)) / 4); /* G */
                p[2] = upper ? 40 : 220;                   /* B */
            }
            p[3] = 0xFF;
        }
    }
    ID3D11DeviceContext_UpdateSubresource(ctx, (ID3D11Resource *)tex, 0, NULL, px, CABINPLAY_NAV_WIDTH * 4, 0);
    free(px);
    return tex;
}

/* ---- the game's telemetry API */

typedef void(__stdcall *event_cb)(uint32_t, const void *, void *);
typedef struct {
    uint32_t type, pad;
    union { uint8_t b; uint32_t u32; uint64_t u64; float f; const char *s; uint8_t raw[40]; } v;
} value_t;
typedef void(__stdcall *channel_cb)(const char *, uint32_t, const value_t *, void *);
typedef struct { const char *name; uint32_t index, pad; value_t value; } named_t;
typedef struct { const char *id; const named_t *attributes; } config_t;

static event_cb g_event_cb[8];
static struct { char name[64]; channel_cb cb; void *context; } g_channels[96];
static int g_channel_count;

static int32_t __stdcall register_event(uint32_t event, event_cb cb, void *context)
{
    (void)context;
    g_event_cb[event & 7] = cb;
    return 0;
}
static int32_t __stdcall unregister_event(uint32_t event) { (void)event; return 0; }
static int32_t __stdcall register_channel(const char *name, uint32_t index, uint32_t type, uint32_t flags, channel_cb cb,
                                          void *context)
{
    (void)index; (void)type; (void)flags;
    if (g_channel_count >= 96)
        return -1;
    strncpy(g_channels[g_channel_count].name, name, 63);
    g_channels[g_channel_count].cb = cb;
    g_channels[g_channel_count].context = context;
    g_channel_count++;
    return 0;
}
static int32_t __stdcall unregister_channel(const char *name, uint32_t index, uint32_t type)
{
    (void)name; (void)index; (void)type;
    return 0;
}
static void __stdcall game_log(int32_t type, const char *message) { (void)type; printf("game log: %s\n", message); }

static void send_bool(const char *name, int value)
{
    value_t v;
    memset(&v, 0, sizeof(v));
    v.type = 1;
    v.v.b = (uint8_t)value;
    for (int i = 0; i < g_channel_count; i++)
        if (!strcmp(g_channels[i].name, name))
            g_channels[i].cb(name, 0xFFFFFFFFu, &v, g_channels[i].context);
}
static void send_float(const char *name, float value)
{
    value_t v;
    memset(&v, 0, sizeof(v));
    v.type = 5;
    v.v.f = value;
    for (int i = 0; i < g_channel_count; i++)
        if (!strcmp(g_channels[i].name, name))
            g_channels[i].cb(name, 0xFFFFFFFFu, &v, g_channels[i].context);
}

/* attributes of a configuration event */
static named_t attr(const char *name, uint32_t type)
{
    named_t a;
    memset(&a, 0, sizeof(a));
    a.name = name;
    a.index = 0xFFFFFFFFu;
    a.value.type = type;
    return a;
}
static named_t attr_text(const char *name, const char *text) { named_t a = attr(name, 12); a.value.v.s = text; return a; }
static named_t attr_float(const char *name, float f) { named_t a = attr(name, 5); a.value.v.f = f; return a; }
static named_t attr_u32(const char *name, uint32_t u) { named_t a = attr(name, 3); a.value.v.u32 = u; return a; }
static named_t attr_u64(const char *name, uint64_t u) { named_t a = attr(name, 4); a.value.v.u64 = u; return a; }
static named_t attr_bool(const char *name, int b) { named_t a = attr(name, 1); a.value.v.b = (uint8_t)b; return a; }

static void send_config(const char *id, const named_t *attributes)
{
    config_t c = {id, attributes};
    g_event_cb[5](5, &c, NULL);
}

/* ---- the player's keyboard, as far as the plugin's shortcut handling can tell */

static uint8_t g_fake_keys[256];
static SHORT WINAPI fake_key(int vk) { return g_fake_keys[vk & 0xFF] ? (SHORT)0x8000 : 0; }
static void hold(int vk, int down)
{
    g_fake_keys[vk] = (uint8_t)down;
    if (vk == VK_LCONTROL || vk == VK_RCONTROL)
        g_fake_keys[VK_CONTROL] = g_fake_keys[VK_LCONTROL] | g_fake_keys[VK_RCONTROL];
    if (vk == VK_LMENU || vk == VK_RMENU)
        g_fake_keys[VK_MENU] = g_fake_keys[VK_LMENU] | g_fake_keys[VK_RMENU];
}

/* key presses that reached the "game" window */
static int g_game_keys, g_game_wheels;
static LRESULT CALLBACK game_window_proc(HWND w, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN)
        g_game_keys++;
    if (msg == WM_MOUSEWHEEL)
        g_game_wheels++;
    return DefWindowProcW(w, msg, wp, lp);
}

/* ---- the game's input API */

typedef struct { uint32_t input_index; union { uint8_t b; float f; float sizing[6]; } value; } input_event_t;
typedef int32_t(__stdcall *input_event_cb)(input_event_t *, uint32_t, void *);
typedef void(__stdcall *input_active_cb)(uint8_t, void *);
typedef struct {
    const char *name, *display_name;
    uint32_t type, input_count;
    const void *inputs;
    void *context;
    input_active_cb active;
    input_event_cb event;
} input_device_t;

static input_event_cb g_input_event;
static input_active_cb g_input_active;
static char g_input_names[8][32];
static int g_input_count;

static int32_t __stdcall register_input_device(const input_device_t *device)
{
    typedef struct { const char *name, *display_name; uint32_t value_type, padding; } input_t;
    g_input_event = device->event;
    g_input_active = device->active;
    const input_t *inputs = (const input_t *)device->inputs;
    for (uint32_t i = 0; i < device->input_count && i < 8; i++)
        strncpy(g_input_names[i], inputs[i].name, 31);
    g_input_count = (int)device->input_count;
    return device->type == 2 && device->input_count >= 1 ? 0 : -1;
}

/* One frame of the game asking the plugin's device for events. Returns one bit per input
 * that was pressed ("pause" is bit 0). */
static int poll_input_api(void)
{
    int pressed = 0;
    input_event_t e;
    uint32_t flags = 1; /* first in frame */
    while (g_input_event && g_input_event(&e, flags, NULL) == 0) {
        if (e.value.b && e.input_index < 31)
            pressed |= 1 << e.input_index;
        flags = 0;
    }
    return pressed;
}

static int count_events(const cabinplay_state_t *state, uint32_t from, uint32_t type, int32_t data)
{
    int n = 0;
    for (uint32_t i = from; state && i < state->event_write; i++) {
        const cabinplay_event_t *e = &state->events[i % CABINPLAY_EVENT_CAPACITY];
        n += e->type == type && e->data == data;
    }
    return n;
}

/* One game frame: the picture presented, then the telemetry's frame end, as the game does them. */
static void present(cabinplay_frame_header_t *hdr, int frames)
{
    for (int i = 0; i < frames; i++) {
        hdr->heartbeat_ms = GetTickCount64();
        IDXGISwapChain_Present(sc, 0, 0);
        if (g_event_cb[2])
            g_event_cb[2](2, NULL, NULL);
    }
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        printf("usage: test_host <plugin dll>\n");
        return 2;
    }
    /* Private mapping names: a game or companion app may be running on this machine. */
    SetEnvironmentVariableW(L"CABINPLAY_TEST_NAMESPACE", L"selftest");
    HMODULE plugin = LoadLibraryA(argv[1]);
    if (!plugin) {
        printf("cannot load %s (%lu)\n", argv[1], GetLastError());
        return 2;
    }
    typedef int32_t (*init_fn)(uint32_t, const void *);
    typedef void (*shutdown_fn)(void);
    typedef void (*control_fn)(int);
    init_fn init = (init_fn)(void *)GetProcAddress(plugin, "scs_telemetry_init");
    shutdown_fn shutdown = (shutdown_fn)(void *)GetProcAddress(plugin, "scs_telemetry_shutdown");
    control_fn control = (control_fn)(void *)GetProcAddress(plugin, "cabinplay_debug_control");
    typedef void (*key_source_fn)(SHORT(WINAPI *)(int));
    key_source_fn key_source = (key_source_fn)(void *)GetProcAddress(plugin, "cabinplay_debug_key_source");
    if (!init || !shutdown || !control || !key_source) {
        printf("plugin exports missing\n");
        return 2;
    }
    struct {
        const char *game_name, *game_id;
        uint32_t game_version, padding;
        void *log, *reg_event, *unreg_event, *reg_channel, *unreg_channel;
    } params = {"Euro Truck Simulator 2", "eut2", 0x00010012, 0, (void *)game_log, (void *)register_event,
                (void *)unregister_event, (void *)register_channel, (void *)unregister_channel};
    typedef int32_t (*input_init_fn)(uint32_t, const void *);
    input_init_fn input_init = (input_init_fn)(void *)GetProcAddress(plugin, "scs_input_init");
    struct {
        const char *game_name, *game_id;
        uint32_t game_version, padding;
        void *log, *register_device;
    } input_params = {"Euro Truck Simulator 2", "eut2", 0x00010012, 0, (void *)game_log, (void *)register_input_device};
    if (input_init)
        input_init(0x00010000, &input_params);
    if (g_input_active)
        g_input_active(1, NULL); /* the game activates the device once it is in use */
    int32_t result = init(0x00010001, &params);
    printf("scs_telemetry_init -> %d (%d channels registered)\n", result, g_channel_count);

    /* companion side: publish one frame whose pixels encode their own coordinates */
    HANDLE map = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, CABINPLAY_MAPPING_SIZE,
                                    CABINPLAY_MAPPING_NAME L".selftest");
    cabinplay_frame_header_t *hdr = (cabinplay_frame_header_t *)MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, 0);
    uint8_t *pixels = (uint8_t *)hdr + CABINPLAY_HEADER_SIZE;
    for (UINT y = 0; y < CABINPLAY_HEIGHT; y++)
        for (UINT x = 0; x < CABINPLAY_WIDTH; x++) {
            uint8_t *p = pixels + (y * CABINPLAY_WIDTH + x) * 4;
            p[0] = (uint8_t)(x / 4);  /* B */
            p[1] = (uint8_t)(y / 2);  /* G */
            p[2] = 0x90;              /* R */
            p[3] = 0xFF;
        }
    hdr->magic = CABINPLAY_MAGIC;
    hdr->version = CABINPLAY_VERSION;
    hdr->width = CABINPLAY_WIDTH;
    hdr->height = CABINPLAY_HEIGHT;
    hdr->app_flags = 0;
    hdr->heartbeat_ms = GetTickCount64();
    hdr->sequence = 2;

    HANDLE state_map = OpenFileMappingW(FILE_MAP_READ, FALSE, CABINPLAY_STATE_MAPPING_NAME L".selftest");
    const cabinplay_state_t *state = state_map ? (const cabinplay_state_t *)MapViewOfFile(state_map, FILE_MAP_READ, 0, 0, 0)
                                             : NULL;

    WNDCLASSEXW wc;
    memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = game_window_proc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.lpszClassName = L"CabinPlayTestHost";
    RegisterClassExW(&wc);
    HWND wnd = CreateWindowExW(0, wc.lpszClassName, L"", WS_OVERLAPPED, 0, 0, 1280, 720, NULL, NULL, wc.hInstance, NULL);
    DXGI_SWAP_CHAIN_DESC scd;
    memset(&scd, 0, sizeof(scd));
    scd.BufferCount = 1;
    scd.BufferDesc.Width = 1280;
    scd.BufferDesc.Height = 720;
    scd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scd.OutputWindow = wnd;
    scd.SampleDesc.Count = 1;
    scd.Windowed = TRUE;
    HRESULT hr = D3D11CreateDeviceAndSwapChain(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0, NULL, 0, D3D11_SDK_VERSION,
                                               &scd, &sc, &dev, NULL, &ctx);
    if (FAILED(hr)) {
        printf("no D3D11 device (0x%08lx)\n", (unsigned long)hr);
        return 2;
    }

    const uint8_t marker_bgra[4] = {CABINPLAY_MARKER_B, CABINPLAY_MARKER_G, CABINPLAY_MARKER_R, 0xFF};
    const uint8_t marker_rgba[4] = {CABINPLAY_MARKER_R, CABINPLAY_MARKER_G, CABINPLAY_MARKER_B, 0xFF};
    const uint8_t other[4] = {0x40, 0x41, 0x42, 0xFF};

    /* Something else presents the game's picture with a device of its own (an RTX 4060 laptop,
     * 2026-12-16): the screen's texture lives on another device than the swap chain's, and is
     * created empty and filled afterwards. Done first, while no other screen is known. */
    printf("G: screen texture on another device than the one presenting, filled after creation\n");
    ID3D11Device *gdev = NULL;
    ID3D11DeviceContext *gctx = NULL;
    ID3D11Texture2D *g = NULL;
    if (SUCCEEDED(D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0, NULL, 0, D3D11_SDK_VERSION, &gdev, NULL,
                                    &gctx))) {
        ID3D11Device *pdev = dev;
        ID3D11DeviceContext *pctx = ctx;
        dev = gdev, ctx = gctx;
        g = make_texture(1024, 512, DXGI_FORMAT_B8G8R8A8_UNORM_SRGB, D3D11_USAGE_DEFAULT, marker_bgra, 0);
        dev = pdev, ctx = pctx;
        g_event_cb[4](4, NULL, NULL);
        send_bool("truck.electric.enabled", 1);
        present(hdr, 40);
        uint8_t gp0[4];
        dev = gdev, ctx = gctx;
        read_pixel(g, 0, 400, 200, gp0);
        dev = pdev, ctx = pctx;
        check(gp0[0] == CABINPLAY_MARKER_B && gp0[1] == CABINPLAY_MARKER_G, "left alone before a vehicle is in (an overlay's?)");
        named_t g_truck[] = {attr_text("brand", "Scania"), attr_text("name", "S"), {0}};
        send_config("truck", g_truck);
        present(hdr, 40);
        uint8_t gp[4];
        dev = gdev, ctx = gctx;
        read_pixel(g, 0, 400, 200, gp);
        dev = pdev, ctx = pctx;
        check(gp[0] == 100 && gp[1] == 100 && gp[2] == 0x90, "read and written on its own device");

        /* the map: the game's navigation render target lives on that device too */
        hdr->sequence |= 1;
        for (UINT y = 0; y < CABINPLAY_HEIGHT; y++)
            for (UINT x = 0; x < CABINPLAY_WIDTH; x++) {
                uint8_t *q = pixels + (y * CABINPLAY_WIDTH + x) * 4;
                int card = x >= 120 && x < 320 && y >= 300 && y < 480;
                if (x >= CABINPLAY_DOCK_WIDTH && !card) {
                    q[0] = CABINPLAY_KEY_B, q[1] = CABINPLAY_KEY_G, q[2] = CABINPLAY_KEY_R;
                } else {
                    q[0] = 30, q[1] = 60, q[2] = 90;
                }
            }
        hdr->sequence++;
        hdr->app_flags = CABINPLAY_APP_NAV_VISIBLE;
        dev = gdev, ctx = gctx;
        ID3D11Texture2D *gnav = make_nav_target(0);
        dev = pdev, ctx = pctx;
        present(hdr, 40);
        dev = gdev, ctx = gctx;
        read_pixel(g, 0, 600, 100, gp); /* BGRA; map is R=200, G=row/4, B=40 */
        dev = pdev, ctx = pctx;
        check(near_(gp[2], 200, 2) && near_(gp[1], 25, 2) && near_(gp[0], 40, 2), "the map shows on it");

        /* control mode: the screen drawn over the game with the presenting device */
        control(1);
        present(hdr, 2);
        Sleep(300);
        present(hdr, 6); /* the map comes over one frame late */
        ID3D11Texture2D *gback = NULL;
        IDXGISwapChain_GetBuffer(sc, 0, &IID_ID3D11Texture2D, (void **)&gback);
        /* 60 % of 1280 x 720: 768 x 384 at (256, 168); frame pixel (600, 100) lands on (706, 243) */
        read_pixel(gback, 0, 706, 243, gp); /* RGBA back buffer */
        check(near_(gp[0], 200, 3) && near_(gp[1], 25, 3) && near_(gp[2], 40, 3), "control mode shows it, map included");
        hdr->app_flags = 0;
        present(hdr, 3);
        read_pixel(gback, 0, 406, 468, gp); /* the card at frame (200, 400) */
        check(near_(gp[0], 90, 2) && near_(gp[1], 60, 2) && near_(gp[2], 30, 2), "and the app's frame without the map");
        ID3D11Texture2D_Release(gback);
        control(0);
        present(hdr, 5);
        Sleep(600);
        present(hdr, 5);
        dev = gdev, ctx = gctx;
        ID3D11Texture2D_Release(gnav);
        dev = pdev, ctx = pctx;

        /* Direct3D's multithread protection makes a context call other functions: hooks other
         * plugins put on the usual ones (WestPlay's) would no longer see the game's calls. */
        static const IID iid_mt = {0x9b7e4e00, 0x342c, 0x4106, {0xa1, 0x9f, 0x4f, 0x27, 0x04, 0xf6, 0x89, 0xf0}};
        ID3D11Multithread *gmt = NULL;
        int protected_ = -1;
        if (SUCCEEDED(ID3D11DeviceContext_QueryInterface(gctx, &iid_mt, (void **)&gmt)) && gmt) {
            protected_ = ID3D11Multithread_GetMultithreadProtected(gmt);
            ID3D11Multithread_Release(gmt);
        }
        check(protected_ == 0, "the game's context is left as it was (no multithread protection)");

        /* back to the frame the checks below expect: its pixels encode their own coordinates */
        hdr->sequence |= 1;
        for (UINT y = 0; y < CABINPLAY_HEIGHT; y++)
            for (UINT x = 0; x < CABINPLAY_WIDTH; x++) {
                uint8_t *q = pixels + (y * CABINPLAY_WIDTH + x) * 4;
                q[0] = (uint8_t)(x / 4), q[1] = (uint8_t)(y / 2), q[2] = 0x90, q[3] = 0xFF;
            }
        hdr->sequence++;
        present(hdr, 2);
    } else {
        check(0, "a second Direct3D device");
    }

    ID3D11Texture2D *a = make_texture(1024, 512, DXGI_FORMAT_B8G8R8A8_UNORM_SRGB, D3D11_USAGE_IMMUTABLE, marker_bgra, 1);
    ID3D11Texture2D *b = make_texture(512, 256, DXGI_FORMAT_B8G8R8A8_UNORM, D3D11_USAGE_DEFAULT, marker_bgra, 0);
    ID3D11Texture2D *c = make_texture(1024, 512, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, D3D11_USAGE_DEFAULT, marker_rgba, 1);
    ID3D11Texture2D *d = make_texture(1024, 512, DXGI_FORMAT_B8G8R8A8_UNORM_SRGB, D3D11_USAGE_DEFAULT, other, 1);

    /* The game is "driving" with the ignition on. */
    g_event_cb[4](4, NULL, NULL);
    send_bool("truck.electric.enabled", 1);
    present(hdr, 40);

    uint8_t px[4];
    printf("A: immutable BGRA sRGB 1024x512 with initial data\n");
    read_pixel(a, 0, 400, 200, px);
    check(px[0] == 100 && px[1] == 100 && px[2] == 0x90, "mip 0 holds the published frame");
    read_pixel(a, 3, 60, 30, px);
    check(px[2] > 0x80 && !(px[0] == CABINPLAY_MARKER_B && px[1] == CABINPLAY_MARKER_G), "mip 3 was regenerated");

    printf("B: BGRA 512x256 filled after creation (reduced texture quality)\n");
    read_pixel(b, 0, 200, 100, px);
    check(near_(px[0], 100, 2) && near_(px[1], 100, 2) && px[2] > 0x80, "mip 0 holds the half-size frame");

    printf("C: RGBA 1024x512\n");
    read_pixel(c, 0, 400, 200, px);
    check(px[2] == 100 && px[1] == 100 && px[0] == 0x90, "mip 0 holds the frame with channels swapped");

    printf("D: unrelated texture of the same size\n");
    read_pixel(d, 0, 400, 200, px);
    check(memcmp(px, other, 4) == 0, "left untouched");

    printf("H: made with CreateTexture2D1 (Direct3D 11.3)\n");
    {
        static const IID iid_dev3 = {0xa05c8c37, 0xd2c6, 0x4732, {0xb3, 0xa0, 0x9c, 0xe0, 0xb0, 0xdc, 0x9a, 0xe6}};
        ID3D11Device3 *dev3 = NULL;
        if (SUCCEEDED(ID3D11Device_QueryInterface(dev, &iid_dev3, (void **)&dev3)) && dev3) {
            D3D11_TEXTURE2D_DESC1 d1;
            memset(&d1, 0, sizeof(d1));
            d1.Width = 1024;
            d1.Height = 512;
            d1.MipLevels = 11;
            d1.ArraySize = 1;
            d1.Format = DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
            d1.SampleDesc.Count = 1;
            d1.Usage = D3D11_USAGE_IMMUTABLE;
            d1.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            uint8_t *mp = (uint8_t *)malloc(1024 * 512 * 4);
            for (size_t i = 0; i < 1024 * 512; i++)
                memcpy(mp + i * 4, marker_bgra, 4);
            D3D11_SUBRESOURCE_DATA in1[11];
            for (UINT m = 0; m < 11; m++) {
                in1[m].pSysMem = mp;
                in1[m].SysMemPitch = ((1024u >> m) ? (1024u >> m) : 1u) * 4;
                in1[m].SysMemSlicePitch = 0;
            }
            ID3D11Texture2D1 *h = NULL;
            HRESULT h_hr = ID3D11Device3_CreateTexture2D1(dev3, &d1, in1, &h);
            free(mp);
            present(hdr, 5);
            uint8_t hp[4] = {0, 0, 0, 0};
            if (SUCCEEDED(h_hr) && h)
                read_pixel((ID3D11Texture2D *)h, 0, 400, 200, hp);
            check(hp[0] == 100 && hp[1] == 100 && hp[2] == 0x90, "mip 0 holds the published frame");
            if (h)
                ID3D11Texture2D1_Release(h);
            ID3D11Device3_Release(dev3);
        } else {
            printf("  (no Direct3D 11.3 on this PC: skipped)\n");
        }
    }

    /* For the log only (checked at the end): the marker at a size the search does not take,
     * and a near-black texture of the screen's size that is not the marker. */
    const uint8_t dark[4] = {0x08, 0x07, 0x06, 0xFF};
    ID3D11Texture2D *e = make_texture(128, 64, DXGI_FORMAT_B8G8R8A8_UNORM_SRGB, D3D11_USAGE_IMMUTABLE, marker_bgra, 1);
    ID3D11Texture2D *f = make_texture(1024, 512, DXGI_FORMAT_B8G8R8A8_UNORM_SRGB, D3D11_USAGE_IMMUTABLE, dark, 1);

    printf("state shared with the app\n");
    send_float("truck.speed", 25.0f);
    send_float("truck.navigation.distance", 12345.0f);
    present(hdr, 1);
    check(state && state->magic == CABINPLAY_STATE_MAGIC, "state mapping exists");
    check(state && (state->flags & CABINPLAY_STATE_TELEMETRY) && (state->flags & CABINPLAY_STATE_ELECTRIC) &&
              !(state->flags & CABINPLAY_STATE_PAUSED) && (state->flags & CABINPLAY_STATE_MOUNTED),
          "flags: telemetry, ignition on, running, screen mounted");
    check(state && near_((int)state->speed_kmh, 90, 1) && near_((int)state->nav_distance_m, 12345, 1),
          "speed and route distance passed on");

    printf("truck, trailer and job\n");
    const cabinplay_vehicle_t *vehicle =
        state ? (const cabinplay_vehicle_t *)((const uint8_t *)state + CABINPLAY_VEHICLE_OFFSET) : NULL;
    named_t truck_cfg[] = {attr_text("brand", "Scania"), attr_text("name", "S"), attr_float("fuel.capacity", 700.0f),
                           attr_text("license.plate", "34 CP 26"), {0}};
    named_t trailer_cfg[] = {attr_text("name", "Curtainsider"), {0}};
    named_t job_cfg[] = {attr_text("cargo", "Elma ve armut"), attr_float("cargo.mass", 18000.0f),
                         attr_text("source.city", "İstanbul"), attr_text("destination.city", "Ankara"),
                         attr_text("source.city.id", "istanbul"), attr_text("destination.city.id", "ankara"),
                         attr_u64("income", 12345), attr_u32("delivery.time", 5000), attr_bool("is.cargo.loaded", 1),
                         {0}};
    send_config("truck", truck_cfg);
    send_config("trailer", trailer_cfg);
    send_config("job", job_cfg);
    send_float("truck.fuel.amount", 350.0f);
    send_float("truck.wear.engine", 0.25f);
    send_float("trailer.0.wear.body", 0.5f);
    send_bool("trailer.connected", 1);
    present(hdr, 1);
    check(state && state->version == CABINPLAY_STATE_VERSION && vehicle && !(vehicle->sequence & 1),
          "vehicle details are published");
    check(vehicle && !strcmp(vehicle->truck_brand, "Scania") && !strcmp(vehicle->truck_name, "S") &&
              !strcmp(vehicle->truck_plate, "34 CP 26") && near_((int)vehicle->fuel_capacity_l, 700, 0),
          "truck configuration passed on");
    uint32_t want = CABINPLAY_VEHICLE_TRUCK | CABINPLAY_VEHICLE_TRAILER | CABINPLAY_VEHICLE_TRAILER_COUPLED |
                    CABINPLAY_VEHICLE_JOB | CABINPLAY_VEHICLE_CARGO_LOADED;
    check(vehicle && (vehicle->flags & want) == want && !(vehicle->flags & CABINPLAY_VEHICLE_ATS),
          "truck, coupled trailer and loaded job are flagged");
    check(vehicle && !strcmp(vehicle->cargo, "Elma ve armut") && !strcmp(vehicle->source_city, "İstanbul") &&
              !strcmp(vehicle->destination_city, "Ankara") && !strcmp(vehicle->source_city_id, "istanbul") &&
              !strcmp(vehicle->destination_city_id, "ankara") && vehicle->income == 12345 &&
              vehicle->delivery_time_min == 5000 && near_((int)vehicle->cargo_mass_kg, 18000, 0),
          "job passed on");
    check(vehicle && near_((int)vehicle->fuel_l, 350, 0) && near_((int)(vehicle->wear_engine * 100), 25, 0) &&
              near_((int)(vehicle->trailer_wear_body * 100), 50, 0) && !strcmp(vehicle->trailer_name, "Curtainsider"),
          "fuel, wear and trailer passed on");
    check(vehicle && !(vehicle->flags & (CABINPLAY_VEHICLE_LOW_BEAM | CABINPLAY_VEHICLE_PLACED)),
          "no low beam and no position until the game says so");
    check(vehicle && !(vehicle->flags & CABINPLAY_VEHICLE_BUS), "a truck is not a bus");
    named_t bus_cfg[] = {attr_text("brand", "MAN"), attr_text("name", "Lion's Coach"),
                         attr_text("id", "vehicle.man.lions_24"), {0}};
    send_config("truck", bus_cfg);
    present(hdr, 1);
    check(vehicle && (vehicle->flags & CABINPLAY_VEHICLE_BUS) && !strcmp(vehicle->truck_name, "Lion's Coach"),
          "a Coaches DLC bus is flagged as a bus");
    named_t truck_again[] = {attr_text("brand", "Scania"), attr_text("name", "S"), attr_text("id", "vehicle.scania.s_2016"),
                             attr_float("fuel.capacity", 700.0f), attr_text("license.plate", "34 CP 26"), {0}};
    send_config("truck", truck_again);
    present(hdr, 1);
    check(vehicle && !(vehicle->flags & CABINPLAY_VEHICLE_BUS), "and back in a truck it is not");
    send_bool("truck.light.beam.low", 1);
    {
        value_t v;
        memset(&v, 0, sizeof(v));
        v.type = 11; /* dplacement: x, y, z as doubles, then the heading */
        const double where[3] = {-31140.5, 52.25, -5505.75};
        memcpy(v.v.raw, where, sizeof(where));
        for (int i = 0; i < g_channel_count; i++)
            if (!strcmp(g_channels[i].name, "truck.world.placement"))
                g_channels[i].cb("truck.world.placement", 0xFFFFFFFFu, &v, g_channels[i].context);
    }
    present(hdr, 1);
    check(vehicle && (vehicle->flags & CABINPLAY_VEHICLE_LOW_BEAM) && (vehicle->flags & CABINPLAY_VEHICLE_PLACED) &&
              vehicle->position_x == -31140.5 && vehicle->position_z == -5505.75,
          "low beam and the truck's position passed on");
    send_bool("truck.light.beam.low", 0);
    present(hdr, 1);
    check(vehicle && !(vehicle->flags & CABINPLAY_VEHICLE_LOW_BEAM), "and the low beam going off");
    char long_name[200] = "";
    for (int i = 0; i < 70; i++)
        strcat(long_name, "ğ"); /* two bytes each */
    named_t long_cfg[] = {attr_text("cargo", long_name), {0}};
    send_config("job", long_cfg);
    present(hdr, 1);
    check(vehicle && strlen(vehicle->cargo) == 62, "a long name is cut between characters");
    named_t none[] = {{0}};
    send_config("job", none);
    send_config("trailer", none);
    present(hdr, 1);
    check(vehicle && !(vehicle->flags & (CABINPLAY_VEHICLE_JOB | CABINPLAY_VEHICLE_TRAILER)) && !vehicle->cargo[0] &&
              !vehicle->income,
          "an ended job and a dropped trailer are cleared");

    printf("ignition\n");
    send_bool("truck.electric.enabled", 0);
    present(hdr, 2);
    read_pixel(a, 0, 400, 200, px);
    check(px[0] == 0 && px[1] == 0 && px[2] == 0, "screen is black with the ignition off");
    check(state && !(state->flags & CABINPLAY_STATE_ELECTRIC), "app is told the ignition is off");
    send_bool("truck.electric.enabled", 1);
    present(hdr, 2);
    read_pixel(a, 0, 400, 200, px);
    check(px[0] == 100 && px[1] == 100 && px[2] == 0x90, "picture returns with the ignition on");

    printf("pause\n");
    g_event_cb[3](3, NULL, NULL);
    present(hdr, 1);
    check(state && (state->flags & CABINPLAY_STATE_PAUSED), "app is told the game is paused");
    g_event_cb[4](4, NULL, NULL);
    present(hdr, 1);
    check(state && !(state->flags & CABINPLAY_STATE_PAUSED), "and that it resumed");

    for (int flipped = 0; flipped < 2; flipped++) {
        printf(flipped ? "navigation map, render target stored bottom-up\n" : "navigation map\n");
        /* frame: key colour right of the dock, except a "card" block that must stay on top */
        hdr->sequence |= 1;
        for (UINT y = 0; y < CABINPLAY_HEIGHT; y++)
            for (UINT x = 0; x < CABINPLAY_WIDTH; x++) {
                uint8_t *p = pixels + (y * CABINPLAY_WIDTH + x) * 4;
                int card = x >= 120 && x < 320 && y >= 300 && y < 480;
                if (x >= CABINPLAY_DOCK_WIDTH && !card) {
                    p[0] = CABINPLAY_KEY_B;
                    p[1] = CABINPLAY_KEY_G;
                    p[2] = CABINPLAY_KEY_R;
                } else {
                    p[0] = 30;
                    p[1] = 60;
                    p[2] = 90;
                }
            }
        hdr->sequence++;
        hdr->app_flags = CABINPLAY_APP_NAV_VISIBLE;
        ID3D11Texture2D *nav = make_nav_target(flipped);
        present(hdr, 40);
        check(state && (state->flags & CABINPLAY_STATE_NAV_READY), "map texture recognised");
        read_pixel(a, 0, 600, 100, px); /* BGRA target; map is R=200, G=row/4, B=40 */
        check(near_(px[2], 200, 2) && near_(px[1], 25, 2) && near_(px[0], 40, 2), "map shows through the key colour");
        read_pixel(a, 0, 600, 400, px);
        check(near_(px[1], 100, 2), "map is the right way up");
        read_pixel(a, 0, 200, 400, px);
        check(near_(px[0], 30, 1) && near_(px[1], 60, 1) && near_(px[2], 90, 1), "card stays on top of the map");
        read_pixel(a, 0, 40, 100, px);
        check(near_(px[0], 30, 1) && near_(px[1], 60, 1) && near_(px[2], 90, 1), "dock is untouched");
        read_pixel(c, 0, 600, 100, px); /* RGBA target */
        check(near_(px[0], 200, 2) && near_(px[1], 25, 2) && near_(px[2], 40, 2), "same on the RGBA texture");

        /* the mirror views instead: the lower half of the UI, in the same place */
        hdr->nav_source[0] = 0; hdr->nav_source[1] = 512; hdr->nav_source[2] = 936; hdr->nav_source[3] = 512;
        hdr->nav_target[0] = 88; hdr->nav_target[1] = 0; hdr->nav_target[2] = 936; hdr->nav_target[3] = 512;
        hdr->app_flags = CABINPLAY_APP_NAV_VISIBLE | CABINPLAY_APP_NAV_RECTS;
        present(hdr, 1);
        read_pixel(a, 0, 600, 100, px); /* BGRA: mirrors are R=30, G=row/4, B=220 */
        check(near_(px[2], 30, 2) && near_(px[1], 25, 2) && near_(px[0], 220, 2), "the mirror half can be shown instead");
        /* one mirror, enlarged 1.5 times: (8, 520, 260, 330) onto (300, 10, 390, 495) */
        hdr->nav_source[0] = 8; hdr->nav_source[1] = 520; hdr->nav_source[2] = 260; hdr->nav_source[3] = 330;
        hdr->nav_target[0] = 300; hdr->nav_target[1] = 10; hdr->nav_target[2] = 390; hdr->nav_target[3] = 495;
        present(hdr, 1);
        read_pixel(a, 0, 495, 257, px); /* lands on UI row 520 + 247 / 1.5 = 684.7 */
        check(near_(px[2], 30, 2) && near_(px[1], 43, 2) && near_(px[0], 220, 2), "and a single one stretched over the screen");
        hdr->nav_target[3] = 600; /* off the screen: ignored */
        present(hdr, 1);
        read_pixel(a, 0, 600, 100, px);
        check(near_(px[2], 200, 2) && near_(px[1], 25, 2), "a rectangle off the screen falls back to the map");
        hdr->app_flags = CABINPLAY_APP_NAV_VISIBLE;
        hdr->app_flags = 0;
        present(hdr, 1);
        read_pixel(a, 0, 600, 100, px);
        check(px[0] == CABINPLAY_KEY_B && px[1] == CABINPLAY_KEY_G && px[2] == CABINPLAY_KEY_R, "map hidden when the app says so");
        ID3D11Texture2D_Release(nav);
    }

    printf("control mode\n");
    hdr->sequence |= 1;
    for (size_t i = 0; i < CABINPLAY_FRAME_BYTES; i += 4) {
        pixels[i] = 0x11;
        pixels[i + 1] = 0x22;
        pixels[i + 2] = 0x33;
    }
    hdr->sequence++;
    present(hdr, 1);
    read_pixel(a, 0, 5, 5, px);
    check(px[0] == 0x11 && px[1] == 0x22 && px[2] == 0x33, "new frame replaces the old one");

    IDirectInput8W *di = NULL;
    IDirectInputDevice8W *kb = NULL, *mouse = NULL;
    DirectInput8Create(GetModuleHandleW(NULL), DIRECTINPUT_VERSION, &IID_IDirectInput8W, (void **)&di, NULL);
    if (di) {
        IDirectInput8_CreateDevice(di, &GUID_SysKeyboard, &kb, NULL);
        IDirectInput8_CreateDevice(di, &GUID_SysMouse, &mouse, NULL);
    }
    if (kb && mouse) {
        IDirectInputDevice8_SetDataFormat(kb, &c_dfDIKeyboard);
        IDirectInputDevice8_SetCooperativeLevel(kb, wnd, DISCL_BACKGROUND | DISCL_NONEXCLUSIVE);
        IDirectInputDevice8_Acquire(kb);
        IDirectInputDevice8_SetDataFormat(mouse, &c_dfDIMouse);
        IDirectInputDevice8_SetCooperativeLevel(mouse, wnd, DISCL_BACKGROUND | DISCL_NONEXCLUSIVE);
        IDirectInputDevice8_Acquire(mouse);
        BYTE keys[256];
        DIMOUSESTATE ms;
        check(SUCCEEDED(IDirectInputDevice8_GetDeviceState(kb, sizeof(keys), keys)), "keyboard read passes through");
        {
            /* the game's picture as control mode opens: blue */
            ID3D11Texture2D *back = NULL;
            IDXGISwapChain_GetBuffer(sc, 0, &IID_ID3D11Texture2D, (void **)&back);
            ID3D11RenderTargetView *rtv = NULL;
            ID3D11Device_CreateRenderTargetView(dev, (ID3D11Resource *)back, NULL, &rtv);
            const FLOAT blue[4] = {0, 0, 1, 1};
            ID3D11DeviceContext_ClearRenderTargetView(ctx, rtv, blue);
            ID3D11RenderTargetView_Release(rtv);
            ID3D11Texture2D_Release(back);
        }
        control(1);
        present(hdr, 2);
        check(state && (state->flags & CABINPLAY_STATE_CONTROL), "control mode switches on");
        memset(keys, 0xEE, sizeof(keys));
        memset(&ms, 0xEE, sizeof(ms));
        HRESULT hk = IDirectInputDevice8_GetDeviceState(kb, sizeof(keys), keys);
        HRESULT hm = IDirectInputDevice8_GetDeviceState(mouse, sizeof(ms), &ms);
        int blank = SUCCEEDED(hk) && SUCCEEDED(hm) && ms.lX == 0 && ms.lY == 0 && ms.rgbButtons[0] == 0;
        for (int i = 0; i < 256; i++)
            if (i != DIK_PAUSE) /* that one the plugin presses itself, to pause the game */
                blank &= keys[i] == 0;
        check(blank, "game sees no keys or mouse movement meanwhile");

        /* overlay: the screen, enlarged, in the middle of the back buffer, once it has grown into place */
        Sleep(300);
        ID3D11Texture2D *back = NULL;
        IDXGISwapChain_GetBuffer(sc, 0, &IID_ID3D11Texture2D, (void **)&back);
        const FLOAT clear[4] = {0, 1, 0, 1};
        ID3D11RenderTargetView *rtv = NULL;
        ID3D11Device_CreateRenderTargetView(dev, (ID3D11Resource *)back, NULL, &rtv);
        ID3D11DeviceContext_ClearRenderTargetView(ctx, rtv, clear);
        /* Present swaps buffers away, so draw the overlay by presenting with the test flag off
         * and read the buffer the plugin drew into right before the swap: use a copy. */
        ID3D11DeviceContext_OMSetRenderTargets(ctx, 1, &rtv, NULL);
        present(hdr, 1);
        read_pixel(back, 0, 640 + 200, 360 + 60, px); /* RGBA back buffer, off the cursor */
        check(near_(px[0], 0x33, 2) && near_(px[1], 0x22, 2) && near_(px[2], 0x11, 2), "screen is drawn over the game");
        read_pixel(back, 0, 20, 20, px);
        check(px[0] == 0 && px[1] == 0 && near_(px[2], 115, 4),
              "behind it, the game's picture from when control mode opened, dimmed (not the pause menu)");
        ID3D11RenderTargetView *bound = NULL;
        ID3D11DeviceContext_OMGetRenderTargets(ctx, 1, &bound, NULL);
        check(bound == rtv, "game's render target is bound again afterwards");
        hdr->overlay_percent = 30; /* chosen in the app: 384 pixels wide here */
        present(hdr, 1);
        read_pixel(back, 0, 640 + 200, 360 + 60, px);
        check(px[0] == 0 && px[1] == 0 && near_(px[2], 115, 4), "the size chosen in the app is used");
        hdr->overlay_percent = 0;
        if (bound)
            ID3D11RenderTargetView_Release(bound);
        ID3D11RenderTargetView_Release(rtv);
        ID3D11Texture2D_Release(back);

        /* typing: key and character messages to the game window go to the app instead */
        uint32_t before = state->event_write;
        SendMessageW(wnd, WM_KEYDOWN, 'A', 0);
        SendMessageW(wnd, WM_CHAR, L'a', 0);
        SendMessageW(wnd, WM_KEYUP, 'A', 0);
        SendMessageW(wnd, WM_KEYDOWN, VK_LEFT, 0);
        int typed = 0, arrow = 0;
        for (uint32_t i = before; i < state->event_write; i++) {
            const cabinplay_event_t *e = &state->events[i % CABINPLAY_EVENT_CAPACITY];
            if (e->type == CABINPLAY_EVENT_KEY && e->x == 'A' && (e->y & 1) && e->data == 'a') typed++;
            if (e->type == CABINPLAY_EVENT_KEY && e->x == VK_LEFT && (e->y & 1) && e->data == 0) arrow++;
        }
        check(typed == 1 && arrow == 1, "typed keys reach the app, each once");

        /* pausing, first choice: the game's "pause" control through the input API */
        check(g_input_event && g_input_count == 1 && !strcmp(g_input_names[0], "pause"),
              "a pause control is registered with the input API");
        int pause_pressed = 0, released = 0;
        for (int i = 0; i < 20 && !pause_pressed; i++) {
            present(hdr, 1);
            pause_pressed = poll_input_api() & 1;
        }
        check(pause_pressed, "pause is pressed through the input API when control mode opens");
        input_event_t ev;
        memset(&ev, 0xEE, sizeof(ev));
        released = g_input_event(&ev, 1, NULL) == 0 && ev.input_index == 0 && ev.value.b == 0;
        check(released, "and released in the next frame");
        g_event_cb[3](3, NULL, NULL); /* the game reports it is paused */
        for (int i = 0; i < 12; i++) {
            present(hdr, 1);
            IDirectInputDevice8_GetDeviceState(kb, sizeof(keys), keys);
        }
        check(state && (state->flags & CABINPLAY_STATE_CONTROL) && (state->flags & CABINPLAY_STATE_PAUSED),
              "control mode stays open while the game is paused for it");

        control(0);
        pause_pressed = 0;
        for (int i = 0; i < 20 && !pause_pressed; i++) {
            present(hdr, 1);
            pause_pressed = poll_input_api() & 1;
        }
        check(pause_pressed, "pause is pressed again when control mode closes");
        check(state && (state->flags & CABINPLAY_STATE_CONTROL), "the app still sees control mode until the game resumes");
        g_event_cb[4](4, NULL, NULL); /* the game reports it is running again */
        for (int i = 0; i < 12; i++) {
            present(hdr, 1);
            IDirectInputDevice8_GetDeviceState(kb, sizeof(keys), keys);
        }
        check(state && !(state->flags & CABINPLAY_STATE_CONTROL) && !(state->flags & CABINPLAY_STATE_PAUSED),
              "control mode is fully closed afterwards");

        /* fallback: with the input API unavailable the pause key is pressed instead (here
         * through DirectInput, since this window is not in front) */
        g_input_active(0, NULL);
        control(1);
        g_event_cb[4](4, NULL, NULL);
        pause_pressed = 0;
        for (int i = 0; i < 120 && !pause_pressed; i++) {
            present(hdr, 1);
            if (SUCCEEDED(IDirectInputDevice8_GetDeviceState(kb, sizeof(keys), keys)) && (keys[DIK_PAUSE] & 0x80))
                pause_pressed = 1;
        }
        check(pause_pressed, "without the input API the pause key is pressed instead");
        for (int i = 0; i < 200; i++) {            /* let the attempt time out unanswered */
            present(hdr, 1);
            IDirectInputDevice8_GetDeviceState(kb, sizeof(keys), keys);
        }
        check(state && (state->flags & CABINPLAY_STATE_CONTROL), "control mode works even if the game cannot be paused");

        /* a pause that did not come from control mode (a menu) closes it */
        g_event_cb[3](3, NULL, NULL);
        present(hdr, 2);
        check(state && !(state->flags & CABINPLAY_STATE_CONTROL), "a pause from elsewhere ends control mode");
        g_event_cb[4](4, NULL, NULL);
        present(hdr, 2);        IDirectInputDevice8_Release(kb);
        IDirectInputDevice8_Release(mouse);
    } else {
        check(0, "DirectInput devices available for the test");
    }
    if (di)
        IDirectInput8_Release(di);

    printf("Ctrl+Alt shortcuts\n");
    key_source(fake_key);
    memset(g_fake_keys, 0, sizeof(g_fake_keys));
    hold('W', 1); /* driving: held since before the shortcut */
    present(hdr, 1);
    hold(VK_LCONTROL, 1);
    present(hdr, 1);
    check((GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0, "a Ctrl pressed first still reaches the game");
    hold(VK_LMENU, 1);
    present(hdr, 1);
    hold('H', 1);
    uint32_t events_before = state->event_write;
    int keys_before = g_game_keys;
    SendMessageW(wnd, WM_KEYDOWN, 'H', 0);
    check(g_game_keys == keys_before, "the shortcut's key press is kept from the game");
    present(hdr, 2);
    int shortcuts = 0, others = 0;
    for (uint32_t i = events_before; i < state->event_write; i++) {
        const cabinplay_event_t *e = &state->events[i % CABINPLAY_EVENT_CAPACITY];
        if (e->type == CABINPLAY_EVENT_SHORTCUT && e->x == 'H')
            shortcuts++;
        else
            others++;
    }
    check(shortcuts == 1 && !others, "the app is told about the shortcut, once");
    check(state && (state->flags & CABINPLAY_STATE_FOREGROUND), "and that the game has the keyboard");
    check(!(GetAsyncKeyState('H') & 0x8000) && !(GetKeyState('H') & 0x8000), "and so is its polled state");
    check((GetAsyncKeyState('W') & 0x8000) != 0, "a key held since before is not");
    hold(VK_LCONTROL, 0);
    hold(VK_LMENU, 0);
    present(hdr, 1);
    check(!(GetAsyncKeyState('H') & 0x8000), "the key stays hidden until it is released");
    hold('H', 0);
    present(hdr, 1);
    hold('H', 1);
    keys_before = g_game_keys;
    SendMessageW(wnd, WM_KEYDOWN, 'H', 0);
    check(g_game_keys == keys_before + 1 && (GetAsyncKeyState('H') & 0x8000), "alone, the key reaches the game again");
    hold('H', 0);
    hold(VK_LMENU, 1);
    present(hdr, 1);
    hold(VK_LCONTROL, 1);
    check(!(GetAsyncKeyState(VK_CONTROL) & 0x8000) && !(GetAsyncKeyState(VK_LCONTROL) & 0x8000),
          "a Ctrl pressed after left Alt is kept from the game");
    hold(VK_LMENU, 0);
    hold(VK_RMENU, 1); /* AltGr */
    present(hdr, 1);
    keys_before = g_game_keys;
    SendMessageW(wnd, WM_KEYDOWN, 'Q', 0);
    check(g_game_keys == keys_before + 1, "AltGr typing is left alone");
    hold(VK_RMENU, 0);
    hold(VK_LCONTROL, 0);
    hold('W', 0);
    present(hdr, 2);

    printf("scrolling while driving\n");
    {
        /* events of one type and delta pushed since `from` */
        #define SCROLLS(from, delta) count_events(state, from, CABINPLAY_EVENT_SCROLL, delta)
        int wheels = g_game_wheels;
        uint32_t from = state->event_write;
        SendMessageW(wnd, WM_MOUSEWHEEL, MAKEWPARAM(0, 120), 0);
        check(g_game_wheels == wheels + 1 && SCROLLS(from, 120) == 0, "the wheel alone stays with the game (retarder, zoom)");
        hold(VK_LMENU, 1);
        hold(VK_LCONTROL, 1);
        present(hdr, 1);
        from = state->event_write;
        SendMessageW(wnd, WM_MOUSEWHEEL, MAKEWPARAM(0, (WORD)-120), 0);
        SendMessageW(wnd, WM_MOUSEWHEEL, MAKEWPARAM(0, (WORD)-120), 0);
        check(g_game_wheels == wheels + 1, "turned with Ctrl+Alt held, the game does not see it");
        check(SCROLLS(from, -120) == 2, "and it scrolls CabinPlay, once per notch");
        hold(VK_LCONTROL, 0);
        hold(VK_LMENU, 0);
        hdr->drive_wheel = CABINPLAY_DRIVE_WHEEL_ALONE;
        present(hdr, 1);
        from = state->event_write;
        SendMessageW(wnd, WM_MOUSEWHEEL, MAKEWPARAM(0, 240), 0);
        check(g_game_wheels == wheels + 1 && SCROLLS(from, 240) == 1, "set to the wheel alone in the app, it needs no keys");
        hdr->drive_wheel = CABINPLAY_DRIVE_WHEEL_OFF;
        hold(VK_LMENU, 1);
        hold(VK_LCONTROL, 1);
        present(hdr, 1);
        from = state->event_write;
        SendMessageW(wnd, WM_MOUSEWHEEL, MAKEWPARAM(0, 120), 0);
        check(g_game_wheels == wheels + 2 && SCROLLS(from, 120) == 0, "switched off, the game always has it");
        hold(VK_LCONTROL, 0);
        hold(VK_LMENU, 0);
        hdr->drive_wheel = 0;
        present(hdr, 2);
        #undef SCROLLS
    }

    printf("control mode on a key chosen in the app\n");
    {
        hdr->control_key = 'V';
        present(hdr, 1);
        hold(VK_LMENU, 1);
        hold(VK_LCONTROL, 1);
        present(hdr, 1);
        uint32_t from = state->event_write;
        hold('C', 1);
        present(hdr, 2);
        check(state && !(state->flags & CABINPLAY_STATE_CONTROL) && count_events(state, from, CABINPLAY_EVENT_SHORTCUT, 0) >= 1,
              "Ctrl+Alt+C is then an ordinary shortcut");
        hold('C', 0);
        present(hdr, 1);
        hold('V', 1);
        present(hdr, 2);
        check(state && (state->flags & CABINPLAY_STATE_CONTROL), "and Ctrl+Alt+V opens control mode");
        hold('V', 0);
        present(hdr, 1);
        hold('V', 1);
        present(hdr, 2);
        hold('V', 0);
        hold(VK_LCONTROL, 0);
        hold(VK_LMENU, 0);
        hdr->control_key = 0;
        present(hdr, 200); /* let the pause attempt of that control session run out */
        check(state && !(state->flags & CABINPLAY_STATE_CONTROL), "the same keys close it");
    }

    printf("leaving control mode with Esc\n");
    control(1);
    present(hdr, 1);
    hold(VK_ESCAPE, 1);
    SendMessageW(wnd, WM_KEYDOWN, VK_ESCAPE, 0);
    check(!(GetAsyncKeyState(VK_ESCAPE) & 0x8000), "the Esc that closed control mode does not reach the game");
    keys_before = g_game_keys;
    SendMessageW(wnd, WM_KEYDOWN, VK_ESCAPE, 0); /* key repeat */
    check(g_game_keys == keys_before, "nor does its key repeat");
    hold(VK_ESCAPE, 0);
    present(hdr, 1);
    hold(VK_ESCAPE, 1);
    keys_before = g_game_keys;
    SendMessageW(wnd, WM_KEYDOWN, VK_ESCAPE, 0);
    check(g_game_keys == keys_before + 1 && (GetAsyncKeyState(VK_ESCAPE) & 0x8000), "the next Esc does");
    hold(VK_ESCAPE, 0);
    key_source(NULL);
    present(hdr, 200); /* let the pause attempt of that control session run out */

    printf("control mode asked for by the app\n");
    hdr->control_requests++;
    present(hdr, 2);
    check(state && (state->flags & CABINPLAY_STATE_CONTROL), "a request from the app opens control mode");
    present(hdr, 5);
    check(state && (state->flags & CABINPLAY_STATE_CONTROL), "one request is one toggle");
    hdr->control_requests++;
    present(hdr, 200);
    check(state && !(state->flags & CABINPLAY_STATE_CONTROL), "the next request closes it");

    printf("closing control mode while the game is still paused\n");
    {
        ID3D11Texture2D *back = NULL;
        IDXGISwapChain_GetBuffer(sc, 0, &IID_ID3D11Texture2D, (void **)&back);
        ID3D11RenderTargetView *rtv = NULL;
        ID3D11Device_CreateRenderTargetView(dev, (ID3D11Resource *)back, NULL, &rtv);
        const FLOAT blue[4] = {0, 0, 1, 1}, green[4] = {0, 1, 0, 1};
        ID3D11DeviceContext_ClearRenderTargetView(ctx, rtv, blue);
        hdr->control_requests++;
        present(hdr, 1); /* opens, keeping the blue picture */
        g_event_cb[3](3, NULL, NULL); /* the game pauses for it */
        ID3D11DeviceContext_ClearRenderTargetView(ctx, rtv, green); /* green: the game's pause menu */
        present(hdr, 1); /* still opening */
        read_pixel(back, 0, 20, 20, px);
        check(px[1] < 10 && px[2] > 150, "opening, the pause menu does not show through");
        Sleep(300);
        present(hdr, 2);
        hdr->control_requests++;
        present(hdr, 1); /* closes while the game is still paused */
        Sleep(250);
        ID3D11DeviceContext_ClearRenderTargetView(ctx, rtv, green); /* green: the game's pause menu */
        present(hdr, 1);
        read_pixel(back, 0, 20, 20, px);
        check(px[2] > 240 && px[1] < 10, "the game's picture stays over the pause menu until the game runs");
        g_event_cb[4](4, NULL, NULL); /* running again */
        present(hdr, 1);
        Sleep(200);
        ID3D11DeviceContext_ClearRenderTargetView(ctx, rtv, green); /* the menu fading out */
        present(hdr, 1);
        read_pixel(back, 0, 20, 20, px);
        check(px[2] > 240 && px[1] < 10, "and a moment longer, while the game's menu fades out");
        Sleep(400);
        ID3D11DeviceContext_ClearRenderTargetView(ctx, rtv, green);
        present(hdr, 1);
        read_pixel(back, 0, 20, 20, px);
        check(px[1] == 255 && px[2] == 0, "then it goes");
        ID3D11RenderTargetView_Release(rtv);
        ID3D11Texture2D_Release(back);
        present(hdr, 200);
    }

    printf("notice over the game\n");
    HANDLE notice_map = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, CABINPLAY_NOTICE_MAPPING_SIZE,
                                           CABINPLAY_NOTICE_MAPPING_NAME L".selftest");
    cabinplay_notice_header_t *notice = (cabinplay_notice_header_t *)MapViewOfFile(notice_map, FILE_MAP_ALL_ACCESS, 0, 0, 0);
    uint8_t *notice_px = (uint8_t *)notice + CABINPLAY_NOTICE_HEADER_SIZE;
    for (UINT y = 0; y < 160; y++)
        for (UINT x = 0; x < 800; x++) {
            uint8_t *p = notice_px + (y * CABINPLAY_NOTICE_MAX_W + x) * 4;
            p[0] = 0x30; /* B */
            p[1] = 0x60; /* G */
            p[2] = 0x90; /* R */
            p[3] = 0xFF;
        }
    notice->magic = CABINPLAY_NOTICE_MAGIC;
    notice->version = CABINPLAY_NOTICE_VERSION;
    notice->width = 800;
    notice->height = 160;
    notice->sequence = 2;
    notice->visible = 1;
    present(hdr, 130); /* the plugin looks for the notice every 120 frames */
    {
        ID3D11Texture2D *back = NULL;
        IDXGISwapChain_GetBuffer(sc, 0, &IID_ID3D11Texture2D, (void **)&back);
        const FLOAT clear[4] = {0, 1, 0, 1};
        ID3D11RenderTargetView *rtv = NULL;
        ID3D11Device_CreateRenderTargetView(dev, (ID3D11Resource *)back, NULL, &rtv);
        ID3D11DeviceContext_ClearRenderTargetView(ctx, rtv, clear);
        present(hdr, 1);
        /* 1280x720: half the size it is made for, centred, 7% from the top */
        read_pixel(back, 0, 640, 90, px);
        check(near_(px[0], 0x8A, 3) && near_(px[1], 0x66, 3) && near_(px[2], 0x2E, 3), "notice is drawn at the top");
        read_pixel(back, 0, 640, 20, px);
        check(px[0] == 0 && px[1] == 255 && px[2] == 0, "game picture around it is untouched");
        read_pixel(back, 0, 441, 51, px);
        check(px[1] > 0x80, "its corners are rounded");
        notice->visible = 0;
        ID3D11DeviceContext_ClearRenderTargetView(ctx, rtv, clear);
        present(hdr, 1);
        read_pixel(back, 0, 640, 90, px);
        check(px[0] == 0 && px[1] == 255 && px[2] == 0, "and gone when the app hides it");
        notice->visible = 1;
        hdr->heartbeat_ms = GetTickCount64() - 10000;
        ID3D11DeviceContext_ClearRenderTargetView(ctx, rtv, clear);
        IDXGISwapChain_Present(sc, 0, 0);
        read_pixel(back, 0, 640, 90, px);
        check(px[0] == 0 && px[1] == 255 && px[2] == 0, "not drawn once the app has stopped");
        ID3D11RenderTargetView_Release(rtv);
        ID3D11Texture2D_Release(back);
    }

    printf("screen blanks when the companion stops\n");
    hdr->heartbeat_ms = GetTickCount64() - 10000;
    IDXGISwapChain_Present(sc, 0, 0);
    read_pixel(a, 0, 5, 5, px);
    check(px[0] == 0 && px[1] == 0 && px[2] == 0, "black after the heartbeat went stale");

    ID3D11Texture2D_Release(a);
    ID3D11Texture2D_Release(b);
    ID3D11Texture2D_Release(c);
    ID3D11Texture2D_Release(d);
    ID3D11Texture2D_Release(e);
    ID3D11Texture2D_Release(f);
    if (g)
        ID3D11Texture2D_Release(g);
    shutdown();
    if (gctx)
        ID3D11DeviceContext_Release(gctx);
    if (gdev)
        ID3D11Device_Release(gdev);

    printf("what the log says about the screen search\n");
    char log_path[MAX_PATH];
    snprintf(log_path, sizeof(log_path), "%s", argv[1]);
    char *ext = strrchr(log_path, '.');
    if (ext)
        strcpy(ext, ".log");
    static char log_text[1 << 20];
    size_t log_len = 0;
    FILE *lf = fopen(log_path, "rb");
    if (lf) {
        log_len = fread(log_text, 1, sizeof(log_text) - 1, lf);
        fclose(lf);
    }
    log_text[log_len] = 0;
    check(strstr(log_text, "marker-coloured texture not taken (via CreateTexture2D): 128x64, format 91") != NULL,
          "marker at a size not taken is logged");
    check(strstr(log_text, "screen-sized texture via CreateTexture2D: 1024x512, format 91, 11 mips, usage 1, bind 0x8, "
                           "cpu 0x0, misc 0x0, other pixels, top-left bytes 08 07 06 ff; device ") != NULL,
          "a screen-sized texture is logged with its pixels and device");
    check(strstr(log_text, "screen-sized texture via CreateTexture2D1: 1024x512") != NULL,
          "one made with CreateTexture2D1 too");
    check(strstr(log_text, "screen textures wait on another device") != NULL &&
              strstr(log_text, "on another device than the picture's") != NULL,
          "a screen on another device is logged");
    check(strstr(log_text, "screen textures are on the picture's device again") != NULL,
          "and the way back when the game makes one on its own device");
    check(strstr(log_text, "screen search (game closing): ") != NULL &&
              strstr(log_text, "1 marker-coloured texture(s) not taken") != NULL,
          "summary written as the game closes");
    IDXGISwapChain_Release(sc);
    ID3D11DeviceContext_Release(ctx);
    ID3D11Device_Release(dev);
    printf(failures ? "\n%d check(s) FAILED\n" : "\nall checks passed\n", failures);
    return failures ? 1 : 0;
}
