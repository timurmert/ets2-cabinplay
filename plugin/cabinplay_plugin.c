/* CabinPlay plugin.
 *
 * Loaded by the game from bin\win_x64\plugins through the SCS SDK entry point.
 *
 *  - Finds the Direct3D 11 texture the CabinPlay accessory's screen uses (a flat fill of a
 *    marker colour, shipped in the .scs) and keeps overwriting it with the frames the
 *    companion app publishes in shared memory.
 *  - Finds the texture the game renders the accessory's navigation map into and shows it
 *    through the key-coloured area of the frame while the Maps app is open.
 *  - Reads ignition / pause / navigation state from the telemetry API and passes it on.
 *  - Control mode (Ctrl+Alt+C): draws the screen large over the game and redirects the
 *    game's keyboard and mouse to the companion app.
 *  - Catches the app's Ctrl+Alt shortcuts while the game is in front (the game keeps
 *    Windows from delivering them) and keeps their keys from reaching the game.
 *  - Passes truck, trailer and job details on.
 */
#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#define DIRECTINPUT_VERSION 0x0800
#define _WIN32_WINNT 0x0601
#include <windows.h>
#include <d3d11.h>
#include <d3d11_3.h>
#include <dinput.h>
#include <dxgi1_2.h>
#include <tlhelp32.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "MinHook.h"

typedef unsigned __int64 QWORD; /* used by the NEXTRAWINPUTBLOCK macro, missing from these headers */
#include "frame_protocol.h"

/* app/GameLink.cs and app/FrameWriter.cs read these at fixed offsets. */
_Static_assert(offsetof(cabinplay_frame_header_t, nav_source) == 32, "frame header layout");
_Static_assert(sizeof(cabinplay_frame_header_t) == CABINPLAY_HEADER_SIZE, "frame header size");
_Static_assert(sizeof(cabinplay_state_t) == 4160, "state layout");
_Static_assert(offsetof(cabinplay_vehicle_t, income) == 96, "vehicle layout");
_Static_assert(offsetof(cabinplay_vehicle_t, truck_brand) == 104, "vehicle layout");
_Static_assert(offsetof(cabinplay_vehicle_t, cargo) == 280, "vehicle layout");
_Static_assert(offsetof(cabinplay_vehicle_t, job_market) == 536, "vehicle layout");
_Static_assert(offsetof(cabinplay_vehicle_t, source_city_id) == 568, "vehicle layout");
_Static_assert(offsetof(cabinplay_vehicle_t, position_x) == 632, "vehicle layout");
_Static_assert(sizeof(cabinplay_vehicle_t) == 656, "vehicle size");
/* CreateTexture2D1's description starts with CreateTexture2D's (see hk_CreateTexture2D1). */
_Static_assert(offsetof(D3D11_TEXTURE2D_DESC1, MiscFlags) == offsetof(D3D11_TEXTURE2D_DESC, MiscFlags),
               "texture description layout");

static const IID IID_ID3D11Device3_ = {0xa05c8c37, 0xd2c6, 0x4732, {0xb3, 0xa0, 0x9c, 0xe0, 0xb0, 0xdc, 0x9a, 0xe6}};

/* Where the plugin and the app leave each other their locations. */
#define REGISTRY_KEY L"Software\\CabinPlay"

#define MAX_ENTRIES 48
#define MAX_SCREEN_TARGETS 4
#define MAX_NAV_PENDING 8
#define VIDEO_MIPS 11 /* 1024x512 down to 1x1 */

enum { FAMILY_BGRA = 0, FAMILY_RGBA = 1, FAMILY_COUNT = 2, FAMILY_NONE = -1 };
enum { STATE_FREE = 0, STATE_PENDING, STATE_TARGET };
enum { KIND_SCREEN = 0, KIND_NAV = 1 };
enum { VERDICT_NO = 0, VERDICT_MAYBE, VERDICT_YES };
enum { XF_NONE = 0, XF_DECODE = 1, XF_ENCODE = 2 }; /* sRGB transfer applied by the shader */

typedef struct entry {
    int state;
    int kind;
    ID3D11Texture2D *tex;          /* strong reference */
    ID3D11ShaderResourceView *srv; /* navigation targets only */
    ID3D11Device *dev;             /* the interface it was created through, not referenced */
    void *dev_id;                  /* that device's COM identity (see device_identity) */
    UINT width, height, mips;
    DXGI_FORMAT format;
    int family;
    int mip_offset;                /* video mip that matches this texture's mip 0 */
    int flip_v;                    /* navigation: texture rows run bottom-up */
    unsigned born_frame;
    int attempts;
    unsigned serial;               /* confirmation order, newest is highest */
    uint8_t probe[4];              /* screen: top-left pixel at the last read-back, for the log */
} entry_t;

typedef struct video {
    ID3D11Device *dev;
    ID3D11Texture2D *tex;
    ID3D11ShaderResourceView *srv;
    ID3D11RenderTargetView *rtv;
    int srgb;
    unsigned gen;     /* g_frame_gen of the frame it holds (control-mode copy, see foreign_present), or 0 */
    unsigned map_gen; /* or g_overlay_gen of the screen with the map it holds, or 0 */
    int filled;       /* holds a picture at all */
} video_t;

/* The screen read back from the device that holds it, one frame late (see foreign_capture). */
typedef struct readback {
    ID3D11Device *dev;
    ID3D11Device *failed_dev; /* staging textures could not be made there: plain frame only */
    ID3D11Texture2D *staging[2];
    DXGI_FORMAT format;
    unsigned seq[2]; /* order of the copy waiting in each, 0 when empty */
    unsigned counter;
} readback_t;

/* Everything needed to draw one textured rectangle. */
typedef struct gfx {
    ID3D11Device *dev;
    ID3D11VertexShader *vs;
    ID3D11PixelShader *ps;
    ID3D11Buffer *cb;
    ID3D11SamplerState *sampler;
    ID3D11BlendState *blend;
    ID3D11RasterizerState *raster;
    ID3D11DepthStencilState *depth;
    ID3D11Texture2D *frame_tex; /* the app's frame, bytes untouched */
    ID3D11ShaderResourceView *frame_srv;
    ID3D11Texture2D *notice_tex; /* the app's notice (see draw_notice), made on first use */
    ID3D11ShaderResourceView *notice_srv;
    ID3D11Texture2D *freeze_tex; /* the game's picture as control mode opened (see draw_overlay) */
    ID3D11ShaderResourceView *freeze_srv;
    unsigned frame_gen; /* g_frame_gen of the frame in frame_tex */
    int failed;
} gfx_t;

typedef struct shader_consts {
    float uv_rect[4];  /* texture 0 across the viewport: u0, v0, u1, v1 */
    float nav_rect[4]; /* texture 1 across the viewport */
    float mode[4];     /* 0 draw, 1 composite, 2 dim; transfer for texture 0 and 1; alpha */
    float cursor[4];   /* x, y in viewport pixels, visible, corner radius in pixels */
    float size[4];     /* viewport width, height */
    float key[4];
} shader_consts_t;

typedef HRESULT(STDMETHODCALLTYPE *create_texture2d_fn)(ID3D11Device *, const D3D11_TEXTURE2D_DESC *,
                                                        const D3D11_SUBRESOURCE_DATA *, ID3D11Texture2D **);
typedef HRESULT(STDMETHODCALLTYPE *create_texture2d1_fn)(ID3D11Device3 *, const D3D11_TEXTURE2D_DESC1 *,
                                                         const D3D11_SUBRESOURCE_DATA *, ID3D11Texture2D1 **);
typedef HRESULT(STDMETHODCALLTYPE *present_fn)(IDXGISwapChain *, UINT, UINT);
typedef HRESULT(STDMETHODCALLTYPE *present1_fn)(IDXGISwapChain1 *, UINT, UINT, const DXGI_PRESENT_PARAMETERS *);
typedef HRESULT(STDMETHODCALLTYPE *di_state_fn)(void *, DWORD, LPVOID);
typedef HRESULT(STDMETHODCALLTYPE *di_data_fn)(void *, DWORD, DIDEVICEOBJECTDATA *, DWORD *, DWORD);

static HMODULE g_module;
static CRITICAL_SECTION g_lock;       /* textures, frames, drawing */
static CRITICAL_SECTION g_input_lock; /* control-mode input state and the event ring */
static CRITICAL_SECTION g_chord_lock; /* keys hidden from the game (see "Ctrl+Alt shortcuts") */
static CRITICAL_SECTION g_vehicle_lock; /* the strings in g_vehicle */
static int g_locks_ready;
static int g_hooked;
static FILE *g_log;
static int g_log_lines;

static create_texture2d_fn o_CreateTexture2D;
static create_texture2d1_fn o_CreateTexture2D1; /* Direct3D 11.3; may stay unhooked */
static present_fn o_Present;
static present1_fn o_Present1;
static di_state_fn o_di_state[2];
static di_data_fn o_di_data[2];

static entry_t g_entries[MAX_ENTRIES];
static video_t g_video[FAMILY_COUNT];
static gfx_t g_gfx;   /* on the device that presents the game's picture */
static gfx_t g_gfx_t; /* on the device that holds the screen, when that is another one */
static video_t g_video_p[FAMILY_COUNT]; /* the screen on the presenting device, for control mode */
static readback_t g_readback;
static unsigned g_frame_no;
static unsigned g_serial;
static int g_targets_dirty;
static int g_screen_off_applied;
static int g_map_was_shown;
static __thread int g_in_present;

static HANDLE g_mapping;
static const cabinplay_frame_header_t *g_shared;
static unsigned g_last_map_try;
static int32_t g_last_sequence = -1;
static int g_have_frame;
static int g_blanked;
static int g_app_gone; /* the companion's heartbeat stopped; logged once until it comes back */
static unsigned g_frame_gen = 1; /* bumped for each new frame; 0 never names one */
static uint8_t *g_frame;      /* BGRA, CABINPLAY_FRAME_BYTES */
static uint8_t *g_frame_rgba; /* same frame with R and B swapped, built on demand */
static uint8_t *g_black;      /* what the screen shows with the ignition off */
static int g_frame_rgba_valid;

static HANDLE g_state_mapping;
static cabinplay_state_t *g_state;

/* Size and cursor speed of control mode as chosen in the app (frame header), 0 for cabinplay.ini's. */
static volatile int g_app_overlay_percent, g_app_cursor_speed;
/* When control mode last opened and closed, for its animation (now_ms). */
static volatile double g_overlay_opened_ms, g_overlay_closed_ms;
#define OVERLAY_OPEN_MS 220.0
#define OVERLAY_CLOSE_MS 150.0
/* Closing, the game's picture stays over the game until the game runs again (see cover_left). */
#define COVER_WAIT_MS 2000.0
#define COVER_SETTLE_MS 350.0 /* the game's pause menu takes a moment to fade out after it runs again */
#define COVER_FADE_MS 150.0
static volatile double g_resumed_ms; /* when the game was seen running again after control mode closed */
static volatile int g_freeze_state; /* control mode's frozen picture: 0 not taken yet, 1 taken, -1 not possible */

static HANDLE g_notice_mapping;
static const cabinplay_notice_header_t *g_notice;
static unsigned g_last_notice_try;
static int32_t g_notice_sequence = -1; /* of the picture in notice_tex */
static int g_notice_shown;             /* logged when it changes */

/* telemetry, written by the game's main thread */
static volatile int g_telemetry_ok;
static volatile int g_paused = 1;
static volatile int g_electric = 1;
static volatile float g_speed_ms, g_limit_ms, g_nav_distance, g_nav_time;
static volatile uint32_t g_game_time;

/* truck, trailer and job: numbers straight from the channels, strings from the
 * configuration events; copied to the app in publish_vehicle */
static cabinplay_vehicle_t g_vehicle;
static volatile int g_engine_on, g_parking_brake, g_trailer_coupled, g_low_beam;
static volatile double g_position[3]; /* truck.world.placement, copied to the app in publish_vehicle */
static volatile int g_placed;
static int g_have_truck, g_have_trailer, g_have_job, g_job_loaded, g_job_special;
static int g_is_bus; /* the truck configuration is one of the Coaches DLC buses */
static int g_is_ats;

/* control mode */
static volatile int g_control;
static int g_toggle_was_down;
static float g_cursor_x = CABINPLAY_WIDTH / 2.0f, g_cursor_y = CABINPLAY_HEIGHT / 2.0f;
static int g_control_reported;   /* control mode as the app should see it (see pump) */
static uint8_t g_buttons[3];
static HWND g_game_window;

/* How the mouse is taken over in control mode. The game reads it through DirectInput,
 * through the system cursor or through window messages depending on its settings, so
 * all three are covered. */
typedef BOOL(WINAPI *get_cursor_fn)(LPPOINT);
typedef BOOL(WINAPI *set_cursor_fn)(int, int);
static get_cursor_fn o_GetCursorPos;
static set_cursor_fn o_SetCursorPos;
static POINT g_frozen_cursor;      /* what the game is told the cursor position is */
static POINT g_poll_last;
static int g_poll_valid;
static ULONGLONG g_di_mouse_tick;  /* last time DirectInput reported mouse movement */
static int g_arrow_frames;         /* how long an arrow key has been held (keyboard cursor) */

static int g_cfg_enabled = 1;
static int g_cfg_flip_v = 0;
static int g_cfg_toggle_vk = 'C';
static volatile int g_app_control_key; /* control mode's key as chosen in the app, 0 for cabinplay.ini's */
static int g_cfg_cursor_speed = 100; /* percent */
static int g_cfg_overlay_percent = 60;
static int g_cfg_backdrop = 0; /* behind control mode: 0 the game's picture as it paused, 1 black, 2 the live game, dimmed */
static int g_cfg_control_mouse = 1; /* 1: the mouse moves the CabinPlay cursor, 0: the arrow keys do */
static int g_cfg_autostart = 1;     /* start the companion app together with the game */
static int g_cfg_pause_game = 1;    /* pause the game while control mode is open */
static int g_cfg_pause_vk = VK_PAUSE; /* the key the game's "pause" control is bound to */
static int g_cfg_drive_wheel = CABINPLAY_DRIVE_WHEEL_CTRL_ALT; /* what turns the wheel to CabinPlay while driving */
static wchar_t g_cfg_app_path[MAX_PATH]; /* written by the installer */

/* ------------------------------------------------------------------ logging */

static void logf_(const char *fmt, ...)
{
    if (!g_log || g_log_lines > 4000)
        return;
    /* one write per line: lines come from several threads */
    char line[2048];
    SYSTEMTIME st;
    GetLocalTime(&st);
    int n = snprintf(line, sizeof(line), "%02d:%02d:%02d.%03d ", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    va_list ap;
    va_start(ap, fmt);
    int m = vsnprintf(line + n, sizeof(line) - n - 1, fmt, ap);
    va_end(ap);
    size_t len = m < 0 ? (size_t)n : (size_t)n + (size_t)m;
    if (len > sizeof(line) - 2)
        len = sizeof(line) - 2;
    line[len++] = '\n';
    fwrite(line, 1, len, g_log);
    fflush(g_log);
    g_log_lines++;
}

static void open_log_and_config(void)
{
    wchar_t path[MAX_PATH];
    DWORD n = GetModuleFileNameW(g_module, path, MAX_PATH);
    if (!n || n >= MAX_PATH - 4)
        return;
    wchar_t *dot = wcsrchr(path, L'.');
    if (!dot)
        return;
    wcscpy(dot, L".ini");
    g_cfg_enabled = GetPrivateProfileIntW(L"cabinplay", L"enabled", 1, path);
    g_cfg_flip_v = GetPrivateProfileIntW(L"cabinplay", L"flip_v", 0, path);
    g_cfg_toggle_vk = GetPrivateProfileIntW(L"cabinplay", L"control_key", 'C', path) & 0xFF;
    g_cfg_cursor_speed = GetPrivateProfileIntW(L"cabinplay", L"cursor_speed", 100, path);
    g_cfg_overlay_percent = GetPrivateProfileIntW(L"cabinplay", L"overlay_size", 60, path);
    g_cfg_backdrop = GetPrivateProfileIntW(L"cabinplay", L"control_backdrop", 0, path);
    g_cfg_control_mouse = GetPrivateProfileIntW(L"cabinplay", L"control_mouse", 1, path) != 0;
    g_cfg_autostart = GetPrivateProfileIntW(L"cabinplay", L"autostart", 1, path) != 0;
    g_cfg_pause_game = GetPrivateProfileIntW(L"cabinplay", L"pause_game", 1, path) != 0;
    g_cfg_pause_vk = GetPrivateProfileIntW(L"cabinplay", L"pause_key", VK_PAUSE, path) & 0xFF;
    g_cfg_drive_wheel = GetPrivateProfileIntW(L"cabinplay", L"drive_wheel", CABINPLAY_DRIVE_WHEEL_CTRL_ALT, path);
    if (g_cfg_drive_wheel < CABINPLAY_DRIVE_WHEEL_CTRL_ALT || g_cfg_drive_wheel > CABINPLAY_DRIVE_WHEEL_OFF)
        g_cfg_drive_wheel = CABINPLAY_DRIVE_WHEEL_CTRL_ALT;
    GetPrivateProfileStringW(L"cabinplay", L"app_path", L"", g_cfg_app_path, MAX_PATH, path);
    if (g_cfg_overlay_percent < 20 || g_cfg_overlay_percent > 100)
        g_cfg_overlay_percent = 60;
    wcscpy(dot, L".log");
    if (!g_log)
        g_log = _wfopen(path, L"w");

    /* Tell the app where this plugin lives, so its error report can include the log. */
    wchar_t ns[4];
    wchar_t *slash = wcsrchr(path, L'\\');
    if (slash && !GetEnvironmentVariableW(L"CABINPLAY_TEST_NAMESPACE", ns, 4)) {
        *slash = 0;
        RegSetKeyValueW(HKEY_CURRENT_USER, REGISTRY_KEY, L"PluginDir", REG_SZ, path,
                        (DWORD)((wcslen(path) + 1) * sizeof(wchar_t)));
    }
}

/* The self-test sets CABINPLAY_TEST_NAMESPACE so it never talks to a running game or app. */
static const wchar_t *mapping_name(const wchar_t *base, wchar_t *buffer, size_t capacity)
{
    wchar_t ns[48];
    DWORD n = GetEnvironmentVariableW(L"CABINPLAY_TEST_NAMESPACE", ns, 48);
    if (!n || n >= 48)
        return base;
    _snwprintf(buffer, capacity, L"%ls.%ls", base, ns);
    buffer[capacity - 1] = 0;
    return buffer;
}

/* ------------------------------------------------------------------ texture matching */

static int format_family(DXGI_FORMAT f)
{
    switch (f) {
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8X8_TYPELESS:
    case DXGI_FORMAT_B8G8R8X8_UNORM:
    case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
        return FAMILY_BGRA;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        return FAMILY_RGBA;
    default:
        return FAMILY_NONE;
    }
}

static int format_is_x8(DXGI_FORMAT f)
{
    return f == DXGI_FORMAT_B8G8R8X8_TYPELESS || f == DXGI_FORMAT_B8G8R8X8_UNORM ||
           f == DXGI_FORMAT_B8G8R8X8_UNORM_SRGB;
}

static int format_is_srgb(DXGI_FORMAT f)
{
    return f == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB || f == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
           f == DXGI_FORMAT_B8G8R8X8_UNORM_SRGB;
}

/* A typed format usable for a shader view of a possibly typeless texture. */
static DXGI_FORMAT view_format(DXGI_FORMAT f)
{
    switch (f) {
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_B8G8R8X8_TYPELESS:
        return DXGI_FORMAT_B8G8R8X8_UNORM;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    default:
        return f;
    }
}

/* Returns the video mip matching the texture's top level, or -1. The game may drop
 * the largest mips at lower texture quality settings. */
static int mip_offset_for(UINT w, UINT h)
{
    for (int i = 0; i < 3; i++)
        if (w == (CABINPLAY_WIDTH >> i) && h == (CABINPLAY_HEIGHT >> i))
            return i;
    return -1;
}

static int is_screen_desc(const D3D11_TEXTURE2D_DESC *d)
{
    return d->ArraySize == 1 && d->SampleDesc.Count == 1 && format_family(d->Format) != FAMILY_NONE &&
           !format_is_x8(d->Format) && mip_offset_for(d->Width, d->Height) >= 0 &&
           (d->BindFlags & D3D11_BIND_SHADER_RESOURCE) && !(d->BindFlags & D3D11_BIND_RENDER_TARGET) &&
           d->Usage != D3D11_USAGE_STAGING;
}

/* The accessory asks the game for a UI render target of this size (ui_drawable_size). */
static int is_nav_desc(const D3D11_TEXTURE2D_DESC *d)
{
    return d->ArraySize == 1 && d->SampleDesc.Count == 1 && format_family(d->Format) != FAMILY_NONE &&
           d->Width == CABINPLAY_NAV_WIDTH && d->Height == CABINPLAY_NAV_HEIGHT &&
           (d->BindFlags & D3D11_BIND_SHADER_RESOURCE) && (d->BindFlags & D3D11_BIND_RENDER_TARGET);
}

static int pixels_have_marker(int family, const uint8_t *data, UINT pitch, UINT w, UINT h)
{
    const uint8_t c0 = family == FAMILY_BGRA ? CABINPLAY_MARKER_B : CABINPLAY_MARKER_R;
    const uint8_t c2 = family == FAMILY_BGRA ? CABINPLAY_MARKER_R : CABINPLAY_MARKER_B;
    for (int sy = 0; sy < 5; sy++) {
        for (int sx = 0; sx < 5; sx++) {
            const uint8_t *p = data + (size_t)((h - 1) * sy / 4) * pitch + (size_t)((w - 1) * sx / 4) * 4;
            if (p[0] != c0 || p[1] != CABINPLAY_MARKER_G || p[2] != c2)
                return 0;
        }
    }
    return 1;
}

/* ------------------------------------------------------------------ screen search, for the log */

/* When a player's screen stays black, plugin.log has to say why: the screen's texture never
 * came through CreateTexture2D, came with other pixels, or came at a size or in a format the
 * search does not take. Counted on whatever thread creates textures; detail lines are capped. */
static volatile LONG g_diag_calls;      /* CreateTexture2D calls */
static volatile LONG g_diag_calls1;     /* CreateTexture2D1 calls (Direct3D 11.3) */
static volatile LONG g_diag_candidates; /* screen-sized, in a format the search takes */
static volatile LONG g_diag_marked;     /* of them, with the marker in their initial data */
static volatile LONG g_diag_unmarked;   /* of them, with other initial data */
static volatile LONG g_diag_empty;      /* of them, created empty: read back later */
static volatile LONG g_diag_rejected;   /* read back later, no marker */
static volatile LONG g_diag_found;      /* screen textures taken */
static volatile LONG g_diag_dropped;    /* candidates let go unread: no room to keep them */
static volatile LONG g_diag_odd;        /* the marker in a texture the search does not take */
static volatile LONG g_diag_foreign;    /* screen textures taken on a device that does not present */
static volatile LONG g_diag_dark_lines, g_diag_odd_lines, g_diag_cand_lines;
static void *volatile g_present_dev;    /* identity of the device the game's picture is presented with */
static volatile DWORD g_game_thread;    /* the thread the telemetry's frame end runs on */
static volatile LONG g_game_frames;     /* telemetry frame ends so far */
static LONG g_game_frames_at_control;   /* at control mode on */
static LONG g_diag_shown[5];            /* candidates, found, rejected, odd, unmarked at the last summary */
static ULONGLONG g_diag_last;           /* when the last summary was written */
static volatile ULONGLONG g_diag_due;   /* a summary owed after a vehicle loaded, or 0 */

#define DIAG_LINES_MAX 8
#define DIAG_CANDIDATE_LINES_MAX 24 /* until the first vehicle; each vehicle after it allows a few more */
#define DIAG_CANDIDATE_LINES_PER_VEHICLE 12
#define DIAG_CANDIDATE_LINES_TOTAL 72
#define DIAG_PERIODIC_MAX 20        /* "so far" summaries; the log keeps 4000 lines in all */
static LONG g_diag_cand_allowed = DIAG_CANDIDATE_LINES_MAX;
static int g_diag_periodic;

/* COM identity of a device: one object answers IUnknown with the same pointer whichever of its
 * interfaces is asked, while the interface pointers themselves may differ. */
static void *device_identity(ID3D11Device *dev)
{
    IUnknown *u = NULL;
    if (!dev || FAILED(ID3D11Device_QueryInterface(dev, &IID_IUnknown, (void **)&u)) || !u)
        return dev;
    IUnknown_Release(u);
    return u;
}

/* The same for the devices seen every frame, from the render thread only: no COM call per
 * frame. Two slots: the picture's device and the one holding the screen, if another. */
static void *render_identity(ID3D11Device *dev)
{
    static ID3D11Device *seen[2];
    static void *id[2];
    static int next;
    for (int i = 0; i < 2; i++)
        if (seen[i] == dev && dev)
            return id[i];
    seen[next] = dev;
    id[next] = device_identity(dev);
    void *r = id[next];
    next ^= 1;
    return r;
}

/* Where a texture's device stands to the game's picture, for the log. */
static const char *device_relation(void *id)
{
    void *present = g_present_dev;
    return !present ? "before the first picture" : id == present ? "the picture's device" : "ANOTHER device";
}

/* Near-black but not the marker: what the screen's texture would look like if something
 * changed its colour on the way. Other textures of the screen's size are only counted. */
static int diag_dark(const uint8_t *p)
{
    return p[0] <= 0x30 && p[1] <= 0x30 && p[2] <= 0x30;
}

static void diag_summary(const char *why)
{
    LONG now[5] = {g_diag_candidates, g_diag_found, g_diag_rejected, g_diag_odd, g_diag_unmarked};
    memcpy(g_diag_shown, now, sizeof(now));
    g_diag_last = GetTickCount64();
    /* still waiting to be read back, on the picture's device or another one (a racy read is fine here) */
    int waiting_here = 0, waiting_elsewhere = 0;
    void *present = g_present_dev;
    for (int i = 0; i < MAX_ENTRIES; i++)
        if (g_entries[i].state == STATE_PENDING && g_entries[i].kind == KIND_SCREEN) {
            if (g_entries[i].dev_id == present)
                waiting_here++;
            else
                waiting_elsewhere++;
        }
    logf_("screen search (%s): %ld + %ld texture calls (CreateTexture2D + CreateTexture2D1), %ld screen-sized "
          "(%ld with the marker, %ld with other pixels, %ld filled later, %ld of those without the marker, "
          "%ld let go unread, %d waiting on the picture's device, %d waiting on another), %ld screen texture(s) "
          "taken (%ld on another device), %ld marker-coloured texture(s) not taken",
          why, g_diag_calls, g_diag_calls1, now[0], g_diag_marked, now[4], g_diag_empty, now[2], g_diag_dropped,
          waiting_here, waiting_elsewhere, now[1], g_diag_foreign, now[3]);
}

/* Other code loaded into the game that may stand between it and Direct3D: overlays, recorders,
 * ReShade, a d3d11.dll or dxgi.dll of its own. Such a thing presented the game's picture with a
 * device of its own on a player's PC (2026-12-16), and only asking him could have told. Lists
 * every module from outside Windows and the game's own folder, and proxies inside that folder. */
static int g_modules_logged;
static volatile LONG g_modules_wanted; /* set by diag_tick; on_present starts modules_thread */

static void log_other_modules(void)
{
    g_modules_logged = 1;
    wchar_t windir[MAX_PATH], gamedir[MAX_PATH];
    UINT wn = GetWindowsDirectoryW(windir, MAX_PATH);
    DWORD gn = GetModuleFileNameW(NULL, gamedir, MAX_PATH);
    if (!wn || wn >= MAX_PATH || !gn || gn >= MAX_PATH)
        return;
    wchar_t *slash = wcsrchr(gamedir, L'\\');
    if (slash)
        slash[1] = 0;
    size_t gl = wcslen(gamedir);
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, 0);
    if (snap == INVALID_HANDLE_VALUE)
        return;
    static const wchar_t *const proxies[] = {L"d3d11.dll", L"dxgi.dll", L"d3d9.dll", L"d3d12.dll", L"dinput8.dll",
                                             L"version.dll", L"winmm.dll", L"opengl32.dll"};
    char line[1600];
    size_t used = 0;
    int count = 0;
    MODULEENTRY32W m;
    m.dwSize = sizeof(m);
    for (BOOL ok = Module32FirstW(snap, &m); ok; ok = Module32NextW(snap, &m)) {
        if ((!_wcsnicmp(m.szExePath, windir, wn) && m.szExePath[wn] == L'\\') || m.hModule == g_module)
            continue;
        if (!_wcsnicmp(m.szExePath, gamedir, gl) && !wcschr(m.szExePath + gl, L'\\')) {
            int proxy = 0;
            for (size_t i = 0; i < sizeof(proxies) / sizeof(proxies[0]); i++)
                proxy |= !_wcsicmp(m.szModule, proxies[i]);
            if (!proxy)
                continue; /* the game's own */
        }
        char path[MAX_PATH * 2];
        if (!WideCharToMultiByte(CP_UTF8, 0, m.szExePath, -1, path, sizeof(path), NULL, NULL))
            continue;
        int n = snprintf(line + used, sizeof(line) - used, "%s%s", count ? "; " : "", path);
        if (n < 0 || (size_t)n >= sizeof(line) - used) {
            line[used] = 0; /* without the path that did not fit */
            logf_("other modules in the game: %s", line);
            used = 0;
            count = 0;
            n = snprintf(line, sizeof(line), "%s", path);
            if (n < 0 || (size_t)n >= sizeof(line))
                continue;
        }
        used += (size_t)n;
        count++;
    }
    CloseHandle(snap);
    logf_("other modules in the game: %s", count ? line : "none");
}

/* From the render thread: a summary once a vehicle has had time to load, then whenever
 * something changed, at most once a minute and DIAG_PERIODIC_MAX times. */
static void diag_tick(void)
{
    ULONGLONG now = GetTickCount64();
    ULONGLONG due = g_diag_due;
    if (due && now >= due) {
        g_diag_due = 0;
        diag_summary("vehicle loaded");
        if (!g_modules_logged)
            g_modules_wanted = 1;
        return;
    }
    LONG cur[5] = {g_diag_candidates, g_diag_found, g_diag_rejected, g_diag_odd, g_diag_unmarked};
    if (g_diag_periodic < DIAG_PERIODIC_MAX && now - g_diag_last >= 60000 && memcmp(cur, g_diag_shown, sizeof(cur))) {
        g_diag_periodic++;
        diag_summary("so far");
    }
}

/* The navigation UI (ui/dashboard/cabinplay_nav.sii in the .scs) paints a strip down its
 * right edge: green in the upper half, magenta in the lower half. Both colours read the
 * same in BGRA and RGBA, and the comparison survives gamma conversion.
 * Returns 0 if absent, 1 if the rows run top-down, 2 if bottom-up. */
static int nav_marker_orientation(const uint8_t *data, UINT pitch)
{
    int upper_green = 1, upper_magenta = 1, lower_green = 1, lower_magenta = 1;
    for (int sx = 0; sx < 3; sx++) {
        UINT x = CABINPLAY_NAV_WIDTH - CABINPLAY_DOCK_WIDTH + 20 + sx * 24;
        for (int half = 0; half < 2; half++) {
            for (int sy = 0; sy < 3; sy++) {
                UINT y = half * (CABINPLAY_NAV_HEIGHT / 2) + 96 + sy * (CABINPLAY_NAV_HEIGHT / 6);
                const uint8_t *p = data + (size_t)y * pitch + (size_t)x * 4;
                int green = p[1] > p[0] + 60 && p[1] > p[2] + 60;
                int magenta = p[0] > p[1] + 60 && p[2] > p[1] + 60;
                if (half == 0) {
                    upper_green &= green;
                    upper_magenta &= magenta;
                } else {
                    lower_green &= green;
                    lower_magenta &= magenta;
                }
            }
        }
    }
    if (upper_green && lower_magenta)
        return 1;
    if (upper_magenta && lower_green)
        return 2;
    return 0;
}

static void release_entry(entry_t *e)
{
    if (e->srv)
        ID3D11ShaderResourceView_Release(e->srv);
    if (e->tex)
        ID3D11Texture2D_Release(e->tex);
    memset(e, 0, sizeof(*e));
}

/* Caller holds g_lock. Keeps only the newest `keep` confirmed textures of a kind;
 * older ones belong to trucks that are no longer loaded. */
static void confirm_entry(entry_t *e, int keep)
{
    e->state = STATE_TARGET;
    e->serial = ++g_serial;
    g_targets_dirty = 1;
    int elsewhere = g_present_dev && e->dev_id != g_present_dev;
    if (e->kind == KIND_SCREEN) {
        InterlockedIncrement(&g_diag_found);
        if (elsewhere)
            InterlockedIncrement(&g_diag_foreign);
    }
    logf_("%s texture found: %ux%u, %u mips, format %d%s%s", e->kind == KIND_NAV ? "navigation" : "screen", e->width,
          e->height, e->mips, (int)e->format, e->flip_v ? ", bottom-up" : "",
          elsewhere ? ", on another device than the picture's" : "");
    for (;;) {
        int count = 0;
        entry_t *oldest = NULL;
        for (int i = 0; i < MAX_ENTRIES; i++) {
            entry_t *x = &g_entries[i];
            if (x->state != STATE_TARGET || x->kind != e->kind)
                continue;
            count++;
            if (!oldest || x->serial < oldest->serial)
                oldest = x;
        }
        if (count <= keep)
            break;
        release_entry(oldest);
    }
}

static void track_texture(ID3D11Device *dev, ID3D11Texture2D *tex, int kind, int verdict)
{
    D3D11_TEXTURE2D_DESC d;
    ID3D11Texture2D_GetDesc(tex, &d); /* resolves MipLevels == 0 */
    void *dev_id = device_identity(dev);

    EnterCriticalSection(&g_lock);
    entry_t *slot = NULL, *oldest = NULL;
    int same_kind_pending = 0;
    for (int i = 0; i < MAX_ENTRIES; i++) {
        entry_t *e = &g_entries[i];
        if (e->state != STATE_FREE && e->tex == tex) {
            /* already kept: CreateTexture2D and CreateTexture2D1 may call each other */
            LeaveCriticalSection(&g_lock);
            return;
        }
        if (e->state == STATE_FREE) {
            if (!slot)
                slot = e;
            continue;
        }
        if (e->state == STATE_PENDING && e->kind == kind) {
            same_kind_pending++;
            if (!oldest || e->born_frame < oldest->born_frame)
                oldest = e;
        }
    }
    /* Unrelated render targets of the same size must not pile up. */
    if (oldest && (!slot || (kind == KIND_NAV && same_kind_pending >= MAX_NAV_PENDING))) {
        if (kind == KIND_SCREEN)
            InterlockedIncrement(&g_diag_dropped); /* the older one was never read back */
        release_entry(oldest);
        slot = oldest;
    }
    if (!slot && kind == KIND_SCREEN)
        InterlockedIncrement(&g_diag_dropped);
    if (slot) {
        ID3D11Texture2D_AddRef(tex);
        slot->tex = tex;
        slot->kind = kind;
        slot->dev = dev;
        slot->dev_id = dev_id;
        slot->width = d.Width;
        slot->height = d.Height;
        slot->mips = d.MipLevels;
        slot->format = d.Format;
        slot->family = format_family(d.Format);
        slot->mip_offset = mip_offset_for(d.Width, d.Height);
        slot->born_frame = g_frame_no;
        slot->attempts = 0;
        slot->state = STATE_PENDING;
        if (verdict == VERDICT_YES)
            confirm_entry(slot, MAX_SCREEN_TARGETS);
    }
    LeaveCriticalSection(&g_lock);
}

/* Reads the texture's top mip back and looks for its marker. */
static int scan_texture(ID3D11Device *dev, ID3D11DeviceContext *ctx, entry_t *e)
{
    D3D11_TEXTURE2D_DESC d;
    memset(&d, 0, sizeof(d));
    d.Width = e->width;
    d.Height = e->height;
    d.MipLevels = 1;
    d.ArraySize = 1;
    d.Format = e->format;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_STAGING;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

    ID3D11Texture2D *staging = NULL;
    if (FAILED(o_CreateTexture2D(dev, &d, NULL, &staging)) || !staging)
        return 0;
    int found = 0;
    ID3D11DeviceContext_CopySubresourceRegion(ctx, (ID3D11Resource *)staging, 0, 0, 0, 0,
                                              (ID3D11Resource *)e->tex, 0, NULL);
    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)staging, 0, D3D11_MAP_READ, 0, &m))) {
        if (e->kind == KIND_SCREEN) {
            found = pixels_have_marker(e->family, (const uint8_t *)m.pData, m.RowPitch, e->width, e->height);
            memcpy(e->probe, m.pData, 4);
        } else {
            int orientation = nav_marker_orientation((const uint8_t *)m.pData, m.RowPitch);
            found = orientation != 0;
            e->flip_v = orientation == 2;
        }
        ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)staging, 0);
    }
    ID3D11Texture2D_Release(staging);
    return found;
}

/* ------------------------------------------------------------------ frames */

static void try_open_mapping(void)
{
    if (g_shared || (g_last_map_try && g_frame_no - g_last_map_try < 120))
        return;
    g_last_map_try = g_frame_no ? g_frame_no : 1;
    wchar_t name[128];
    HANDLE h = OpenFileMappingW(FILE_MAP_READ, FALSE, mapping_name(CABINPLAY_MAPPING_NAME, name, 128));
    if (!h)
        return;
    const cabinplay_frame_header_t *p = (const cabinplay_frame_header_t *)MapViewOfFile(h, FILE_MAP_READ, 0, 0,
                                                                                   CABINPLAY_MAPPING_SIZE);
    if (!p) {
        CloseHandle(h);
        return;
    }
    g_mapping = h;
    g_shared = p;
    logf_("connected to the companion app");
}

static int shared_valid(void)
{
    return g_shared && g_shared->magic == CABINPLAY_MAGIC && g_shared->version == CABINPLAY_VERSION &&
           g_shared->width == CABINPLAY_WIDTH && g_shared->height == CABINPLAY_HEIGHT;
}

/* Pulls the newest frame into g_frame. Returns 1 when g_frame changed. */
static int fetch_frame(void)
{
    try_open_mapping();
    if (!shared_valid())
        return 0;

    if (GetTickCount64() - g_shared->heartbeat_ms > 3000) {
        /* The app zeroes the heartbeat when it closes normally; a stale one means it was
         * ended, crashed or hangs. Only the change is logged: this runs every frame. */
        if (!g_app_gone) {
            g_app_gone = 1;
            logf_(g_shared->heartbeat_ms ? "the companion app stopped responding (crashed, hung or was ended)"
                                         : "the companion app closed");
        }
        /* Companion closed or hung: switch the screen off rather than freeze a frame. */
        if (g_have_frame && !g_blanked) {
            memcpy(g_frame, g_black, CABINPLAY_FRAME_BYTES);
            g_blanked = 1;
            g_frame_rgba_valid = 0;
            g_frame_gen++;
            g_last_sequence = -1;
            return 1;
        }
        return 0;
    }
    if (g_app_gone) {
        g_app_gone = 0;
        logf_("the companion app is running again");
    }

    int32_t seq = g_shared->sequence;
    if ((seq & 1) || seq == g_last_sequence || seq == 0)
        return 0;
    const uint8_t *src = (const uint8_t *)g_shared + CABINPLAY_HEADER_SIZE;
    const size_t row = CABINPLAY_WIDTH * 4;
    if (g_cfg_flip_v) {
        for (UINT y = 0; y < CABINPLAY_HEIGHT; y++)
            memcpy(g_frame + y * row, src + (CABINPLAY_HEIGHT - 1 - y) * row, row);
    } else {
        memcpy(g_frame, src, CABINPLAY_FRAME_BYTES);
    }
    if (g_shared->sequence != seq)
        return 0; /* writer overtook us; the next Present picks up a clean frame */
    g_last_sequence = seq;
    g_have_frame = 1;
    g_blanked = 0;
    g_frame_rgba_valid = 0;
    g_frame_gen++;
    return 1;
}

static void release_video(video_t *v)
{
    if (v->rtv)
        ID3D11RenderTargetView_Release(v->rtv);
    if (v->srv)
        ID3D11ShaderResourceView_Release(v->srv);
    if (v->tex)
        ID3D11Texture2D_Release(v->tex);
    memset(v, 0, sizeof(*v));
}

/* The video texture of a family in `set` (g_video, or g_video_p for control mode), on dev. */
static int ensure_video_in(video_t *set, ID3D11Device *dev, int family)
{
    video_t *v = &set[family];
    if (v->tex && v->dev == dev)
        return 1;
    release_video(v);

    static const DXGI_FORMAT choices[FAMILY_COUNT][2] = {
        {DXGI_FORMAT_B8G8R8A8_UNORM_SRGB, DXGI_FORMAT_B8G8R8A8_UNORM},
        {DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, DXGI_FORMAT_R8G8B8A8_UNORM},
    };
    for (int i = 0; i < 2 && !v->tex; i++) {
        UINT support = 0;
        if (FAILED(ID3D11Device_CheckFormatSupport(dev, choices[family][i], &support)) ||
            !(support & D3D11_FORMAT_SUPPORT_MIP_AUTOGEN))
            continue;
        D3D11_TEXTURE2D_DESC d;
        memset(&d, 0, sizeof(d));
        d.Width = CABINPLAY_WIDTH;
        d.Height = CABINPLAY_HEIGHT;
        d.MipLevels = 0;
        d.ArraySize = 1;
        d.Format = choices[family][i];
        d.SampleDesc.Count = 1;
        d.Usage = D3D11_USAGE_DEFAULT;
        d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        d.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;
        if (FAILED(o_CreateTexture2D(dev, &d, NULL, &v->tex)))
            v->tex = NULL;
        else
            v->srgb = i == 0;
    }
    if (!v->tex) {
        logf_("could not create the video texture (family %d)", family);
        return 0;
    }
    if (FAILED(ID3D11Device_CreateShaderResourceView(dev, (ID3D11Resource *)v->tex, NULL, &v->srv)) ||
        FAILED(ID3D11Device_CreateRenderTargetView(dev, (ID3D11Resource *)v->tex, NULL, &v->rtv))) {
        release_video(v);
        return 0;
    }
    v->dev = dev;
    return 1;
}

static int ensure_video(ID3D11Device *dev, int family)
{
    return ensure_video_in(g_video, dev, family);
}

static void release_readback(void)
{
    readback_t *r = &g_readback;
    for (int i = 0; i < 2; i++)
        if (r->staging[i])
            ID3D11Texture2D_Release(r->staging[i]);
    memset(r, 0, sizeof(*r));
}

static const uint8_t *frame_for_family(int family)
{
    if (family == FAMILY_BGRA)
        return g_frame;
    if (!g_frame_rgba_valid) {
        for (size_t i = 0; i < CABINPLAY_FRAME_BYTES; i += 4) {
            g_frame_rgba[i] = g_frame[i + 2];
            g_frame_rgba[i + 1] = g_frame[i + 1];
            g_frame_rgba[i + 2] = g_frame[i];
            g_frame_rgba[i + 3] = g_frame[i + 3];
        }
        g_frame_rgba_valid = 1;
    }
    return g_frame_rgba;
}

/* ------------------------------------------------------------------ drawing */

static const char SHADER_SOURCE[] =
    "cbuffer C : register(b0) { float4 uvRect; float4 navRect; float4 mode; float4 cursor; float4 size; float4 key; };\n"
    "Texture2D t0 : register(t0);\n"
    "Texture2D t1 : register(t1);\n"
    "SamplerState s0 : register(s0);\n"
    "struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
    "VSOut vs(uint id : SV_VertexID) {\n"
    "  VSOut o; float2 p = float2((id << 1) & 2, id & 2);\n"
    "  o.uv = p; o.pos = float4(p * float2(2, -2) + float2(-1, 1), 0, 1); return o; }\n"
    "float3 dec(float3 c) { return c <= 0.04045 ? c / 12.92 : pow(abs((c + 0.055) / 1.055), 2.4); }\n"
    "float3 enc(float3 c) { return c <= 0.0031308 ? c * 12.92 : 1.055 * pow(abs(c), 1 / 2.4) - 0.055; }\n"
    "float3 xf(float3 c, float m) { return m > 1.5 ? enc(c) : (m > 0.5 ? dec(c) : c); }\n"
    "float4 ps(VSOut i) : SV_Target {\n"
    /* mode 2: plain black at the given opacity, to dim the game behind control mode */
    "  if (mode.x > 1.5) return float4(0, 0, 0, mode.w);\n"
    "  float3 c;\n"
    "  if (mode.x > 0.5) {\n"
    /* composite: texture 0 holds the app's frame byte for byte, texture 1 the game's map */
    "    float3 f = t0.Load(int3(i.pos.xy, 0)).rgb;\n"
    "    float3 d = abs(f - key.rgb);\n"
    "    if (max(d.r, max(d.g, d.b)) < 0.0059) {\n"
    "      float2 nuv = lerp(navRect.xy, navRect.zw, i.uv);\n"
    "      c = xf(t1.SampleLevel(s0, nuv, 0).rgb, mode.z);\n"
    "    } else c = xf(f, mode.y);\n"
    "  } else {\n"
    "    c = xf(t0.SampleLevel(s0, lerp(uvRect.xy, uvRect.zw, i.uv), 0).rgb, mode.y);\n"
    "  }\n"
    "  float a = mode.w;\n"
    "  float2 p = i.uv * size.xy;\n"
    "  if (cursor.w > 0) {\n"
    "    float2 q = abs(p - size.xy * 0.5) - (size.xy * 0.5 - cursor.w);\n"
    "    a *= saturate(0.5 - (length(max(q, 0)) - cursor.w));\n"
    "  }\n"
    "  if (cursor.z > 0.5) {\n"
    "    float dc = distance(p, cursor.xy);\n"
    "    c = lerp(c, float3(0, 0, 0), saturate(9.5 - dc) * 0.85);\n"
    "    c = lerp(c, float3(1, 1, 1), saturate(7.0 - dc));\n"
    "  }\n"
    "  return float4(c, a);\n"
    "}\n";

static void release_gfx_of(gfx_t *g)
{
    if (g->freeze_srv) ID3D11ShaderResourceView_Release(g->freeze_srv);
    if (g->freeze_tex) ID3D11Texture2D_Release(g->freeze_tex);
    if (g->notice_srv) ID3D11ShaderResourceView_Release(g->notice_srv);
    if (g->notice_tex) ID3D11Texture2D_Release(g->notice_tex);
    if (g == &g_gfx)
        g_notice_sequence = -1;
    if (g->frame_srv) ID3D11ShaderResourceView_Release(g->frame_srv);
    if (g->frame_tex) ID3D11Texture2D_Release(g->frame_tex);
    if (g->depth) ID3D11DepthStencilState_Release(g->depth);
    if (g->raster) ID3D11RasterizerState_Release(g->raster);
    if (g->blend) ID3D11BlendState_Release(g->blend);
    if (g->sampler) ID3D11SamplerState_Release(g->sampler);
    if (g->cb) ID3D11Buffer_Release(g->cb);
    if (g->ps) ID3D11PixelShader_Release(g->ps);
    if (g->vs) ID3D11VertexShader_Release(g->vs);
    memset(g, 0, sizeof(*g)); /* frame_gen 0: the frame is uploaded again */
}

static void release_gfx(void)
{
    release_gfx_of(&g_gfx);
}

typedef HRESULT(WINAPI *d3dcompile_fn)(LPCVOID, SIZE_T, LPCSTR, const void *, void *, LPCSTR, LPCSTR, UINT, UINT,
                                       ID3D10Blob **, ID3D10Blob **);

static int ensure_gfx_of(gfx_t *g, ID3D11Device *dev)
{
    if (g->dev == dev)
        return !g->failed;
    release_gfx_of(g);
    g->dev = dev;
    g->failed = 1;

    HMODULE compiler = LoadLibraryW(L"d3dcompiler_47.dll");
    d3dcompile_fn compile = compiler ? (d3dcompile_fn)(void *)GetProcAddress(compiler, "D3DCompile") : NULL;
    if (!compile) {
        logf_("d3dcompiler_47.dll is not available: the map and control mode are disabled");
        return 0;
    }
    ID3D10Blob *vs = NULL, *ps = NULL, *err = NULL;
    HRESULT a = compile(SHADER_SOURCE, sizeof(SHADER_SOURCE) - 1, "cabinplay", NULL, NULL, "vs", "vs_4_0", 0, 0, &vs, &err);
    if (FAILED(a) && err)
        logf_("vertex shader: %s", (const char *)ID3D10Blob_GetBufferPointer(err));
    if (err) {
        ID3D10Blob_Release(err);
        err = NULL;
    }
    HRESULT b = compile(SHADER_SOURCE, sizeof(SHADER_SOURCE) - 1, "cabinplay", NULL, NULL, "ps", "ps_4_0", 0, 0, &ps, &err);
    if (FAILED(b) && err)
        logf_("pixel shader: %s", (const char *)ID3D10Blob_GetBufferPointer(err));
    if (err)
        ID3D10Blob_Release(err);

    int ok = SUCCEEDED(a) && SUCCEEDED(b) && vs && ps;
    if (ok)
        ok = SUCCEEDED(ID3D11Device_CreateVertexShader(dev, ID3D10Blob_GetBufferPointer(vs),
                                                       ID3D10Blob_GetBufferSize(vs), NULL, &g->vs)) &&
             SUCCEEDED(ID3D11Device_CreatePixelShader(dev, ID3D10Blob_GetBufferPointer(ps),
                                                      ID3D10Blob_GetBufferSize(ps), NULL, &g->ps));
    if (vs) ID3D10Blob_Release(vs);
    if (ps) ID3D10Blob_Release(ps);

    if (ok) {
        D3D11_BUFFER_DESC bd;
        memset(&bd, 0, sizeof(bd));
        bd.ByteWidth = sizeof(shader_consts_t);
        bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        ok = SUCCEEDED(ID3D11Device_CreateBuffer(dev, &bd, NULL, &g->cb));
    }
    if (ok) {
        D3D11_SAMPLER_DESC sd;
        memset(&sd, 0, sizeof(sd));
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        ok = SUCCEEDED(ID3D11Device_CreateSamplerState(dev, &sd, &g->sampler));
    }
    if (ok) {
        D3D11_BLEND_DESC bl;
        memset(&bl, 0, sizeof(bl));
        bl.RenderTarget[0].BlendEnable = TRUE;
        bl.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
        bl.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
        bl.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
        bl.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
        bl.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
        bl.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
        bl.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        ok = SUCCEEDED(ID3D11Device_CreateBlendState(dev, &bl, &g->blend));
    }
    if (ok) {
        D3D11_RASTERIZER_DESC rd;
        memset(&rd, 0, sizeof(rd));
        rd.FillMode = D3D11_FILL_SOLID;
        rd.CullMode = D3D11_CULL_NONE;
        rd.DepthClipEnable = TRUE;
        ok = SUCCEEDED(ID3D11Device_CreateRasterizerState(dev, &rd, &g->raster));
    }
    if (ok) {
        D3D11_DEPTH_STENCIL_DESC dd;
        memset(&dd, 0, sizeof(dd));
        dd.DepthFunc = D3D11_COMPARISON_ALWAYS;
        ok = SUCCEEDED(ID3D11Device_CreateDepthStencilState(dev, &dd, &g->depth));
    }
    if (ok) {
        D3D11_TEXTURE2D_DESC td;
        memset(&td, 0, sizeof(td));
        td.Width = CABINPLAY_WIDTH;
        td.Height = CABINPLAY_HEIGHT;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; /* not sRGB: the shader compares raw bytes */
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        ok = SUCCEEDED(o_CreateTexture2D(dev, &td, NULL, &g->frame_tex)) &&
             SUCCEEDED(ID3D11Device_CreateShaderResourceView(dev, (ID3D11Resource *)g->frame_tex, NULL, &g->frame_srv));
    }
    if (!ok)
        logf_("could not create drawing resources: the map and control mode are disabled");
    g->failed = !ok;
    return ok;
}

static int ensure_gfx(ID3D11Device *dev)
{
    return ensure_gfx_of(&g_gfx, dev);
}

/* The game caches pipeline state, so everything touched here is put back afterwards. */
typedef struct saved_state {
    ID3D11RenderTargetView *rtv[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
    ID3D11DepthStencilView *dsv;
    D3D11_VIEWPORT viewports[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
    UINT viewport_count;
    ID3D11RasterizerState *raster;
    ID3D11BlendState *blend;
    FLOAT blend_factor[4];
    UINT sample_mask;
    ID3D11DepthStencilState *depth;
    UINT stencil_ref;
    ID3D11InputLayout *layout;
    D3D11_PRIMITIVE_TOPOLOGY topology;
    ID3D11VertexShader *vs;
    ID3D11PixelShader *ps;
    ID3D11GeometryShader *gs;
    ID3D11HullShader *hs;
    ID3D11DomainShader *ds;
    ID3D11Buffer *ps_cb;
    ID3D11ShaderResourceView *ps_srv[2];
    ID3D11SamplerState *ps_sampler;
} saved_state_t;

static void save_state(ID3D11DeviceContext *ctx, saved_state_t *s)
{
    memset(s, 0, sizeof(*s));
    ID3D11DeviceContext_OMGetRenderTargets(ctx, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, s->rtv, &s->dsv);
    s->viewport_count = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    ID3D11DeviceContext_RSGetViewports(ctx, &s->viewport_count, s->viewports);
    ID3D11DeviceContext_RSGetState(ctx, &s->raster);
    ID3D11DeviceContext_OMGetBlendState(ctx, &s->blend, s->blend_factor, &s->sample_mask);
    ID3D11DeviceContext_OMGetDepthStencilState(ctx, &s->depth, &s->stencil_ref);
    ID3D11DeviceContext_IAGetInputLayout(ctx, &s->layout);
    ID3D11DeviceContext_IAGetPrimitiveTopology(ctx, &s->topology);
    ID3D11DeviceContext_VSGetShader(ctx, &s->vs, NULL, NULL);
    ID3D11DeviceContext_PSGetShader(ctx, &s->ps, NULL, NULL);
    ID3D11DeviceContext_GSGetShader(ctx, &s->gs, NULL, NULL);
    ID3D11DeviceContext_HSGetShader(ctx, &s->hs, NULL, NULL);
    ID3D11DeviceContext_DSGetShader(ctx, &s->ds, NULL, NULL);
    ID3D11DeviceContext_PSGetConstantBuffers(ctx, 0, 1, &s->ps_cb);
    ID3D11DeviceContext_PSGetShaderResources(ctx, 0, 2, s->ps_srv);
    ID3D11DeviceContext_PSGetSamplers(ctx, 0, 1, &s->ps_sampler);
}

static void restore_state(ID3D11DeviceContext *ctx, saved_state_t *s)
{
    ID3D11DeviceContext_PSSetShaderResources(ctx, 0, 2, s->ps_srv);
    ID3D11DeviceContext_OMSetRenderTargets(ctx, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, s->rtv, s->dsv);
    ID3D11DeviceContext_RSSetViewports(ctx, s->viewport_count, s->viewports);
    ID3D11DeviceContext_RSSetState(ctx, s->raster);
    ID3D11DeviceContext_OMSetBlendState(ctx, s->blend, s->blend_factor, s->sample_mask);
    ID3D11DeviceContext_OMSetDepthStencilState(ctx, s->depth, s->stencil_ref);
    ID3D11DeviceContext_IASetInputLayout(ctx, s->layout);
    ID3D11DeviceContext_IASetPrimitiveTopology(ctx, s->topology);
    ID3D11DeviceContext_VSSetShader(ctx, s->vs, NULL, 0);
    ID3D11DeviceContext_PSSetShader(ctx, s->ps, NULL, 0);
    ID3D11DeviceContext_GSSetShader(ctx, s->gs, NULL, 0);
    ID3D11DeviceContext_HSSetShader(ctx, s->hs, NULL, 0);
    ID3D11DeviceContext_DSSetShader(ctx, s->ds, NULL, 0);
    ID3D11DeviceContext_PSSetConstantBuffers(ctx, 0, 1, &s->ps_cb);
    ID3D11DeviceContext_PSSetSamplers(ctx, 0, 1, &s->ps_sampler);

    for (int i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; i++)
        if (s->rtv[i]) ID3D11RenderTargetView_Release(s->rtv[i]);
    if (s->dsv) ID3D11DepthStencilView_Release(s->dsv);
    if (s->raster) ID3D11RasterizerState_Release(s->raster);
    if (s->blend) ID3D11BlendState_Release(s->blend);
    if (s->depth) ID3D11DepthStencilState_Release(s->depth);
    if (s->layout) ID3D11InputLayout_Release(s->layout);
    if (s->vs) ID3D11VertexShader_Release(s->vs);
    if (s->ps) ID3D11PixelShader_Release(s->ps);
    if (s->gs) ID3D11GeometryShader_Release(s->gs);
    if (s->hs) ID3D11HullShader_Release(s->hs);
    if (s->ds) ID3D11DomainShader_Release(s->ds);
    if (s->ps_cb) ID3D11Buffer_Release(s->ps_cb);
    for (int i = 0; i < 2; i++)
        if (s->ps_srv[i]) ID3D11ShaderResourceView_Release(s->ps_srv[i]);
    if (s->ps_sampler) ID3D11SamplerState_Release(s->ps_sampler);
}

/* Draws one rectangle covering the viewport. */
static void draw_rect_with(gfx_t *g, ID3D11DeviceContext *ctx, ID3D11RenderTargetView *rtv, float x, float y,
                           float w, float h, ID3D11ShaderResourceView *t0, ID3D11ShaderResourceView *t1,
                           const shader_consts_t *consts, int blend)
{
    saved_state_t saved;
    save_state(ctx, &saved);

    ID3D11DeviceContext_UpdateSubresource(ctx, (ID3D11Resource *)g->cb, 0, NULL, consts, 0, 0);
    ID3D11DeviceContext_OMSetRenderTargets(ctx, 1, &rtv, NULL);
    D3D11_VIEWPORT vp = {x, y, w, h, 0.0f, 1.0f};
    ID3D11DeviceContext_RSSetViewports(ctx, 1, &vp);
    ID3D11DeviceContext_RSSetState(ctx, g->raster);
    const FLOAT factor[4] = {0, 0, 0, 0};
    ID3D11DeviceContext_OMSetBlendState(ctx, blend ? g->blend : NULL, factor, 0xFFFFFFFF);
    ID3D11DeviceContext_OMSetDepthStencilState(ctx, g->depth, 0);
    ID3D11DeviceContext_IASetInputLayout(ctx, NULL);
    ID3D11DeviceContext_IASetPrimitiveTopology(ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_VSSetShader(ctx, g->vs, NULL, 0);
    ID3D11DeviceContext_PSSetShader(ctx, g->ps, NULL, 0);
    ID3D11DeviceContext_GSSetShader(ctx, NULL, NULL, 0);
    ID3D11DeviceContext_HSSetShader(ctx, NULL, NULL, 0);
    ID3D11DeviceContext_DSSetShader(ctx, NULL, NULL, 0);
    ID3D11DeviceContext_PSSetConstantBuffers(ctx, 0, 1, &g->cb);
    ID3D11ShaderResourceView *views[2] = {t0, t1};
    ID3D11DeviceContext_PSSetShaderResources(ctx, 0, 2, views);
    ID3D11DeviceContext_PSSetSamplers(ctx, 0, 1, &g->sampler);
    ID3D11DeviceContext_Draw(ctx, 3, 0);

    restore_state(ctx, &saved);
}

static void draw_rect(ID3D11DeviceContext *ctx, ID3D11RenderTargetView *rtv, float x, float y, float w, float h,
                      ID3D11ShaderResourceView *t0, ID3D11ShaderResourceView *t1, const shader_consts_t *consts,
                      int blend)
{
    draw_rect_with(&g_gfx, ctx, rtv, x, y, w, h, t0, t1, consts, blend);
}

static int transfer_between(int source_linear, int target_wants_linear)
{
    if (source_linear == target_wants_linear)
        return XF_NONE;
    return source_linear ? XF_ENCODE : XF_DECODE;
}

/* Which part of the UI texture shows through the key colour, and where: the app picks the
 * map or one or all of the mirror views. Pixels, top row first. */
static void nav_rects(float src[4], float dst[4])
{
    static const float map_src[4] = {0, 0, CABINPLAY_WIDTH - CABINPLAY_DOCK_WIDTH, CABINPLAY_HEIGHT};
    static const float map_dst[4] = {CABINPLAY_DOCK_WIDTH, 0, CABINPLAY_WIDTH - CABINPLAY_DOCK_WIDTH, CABINPLAY_HEIGHT};
    memcpy(src, map_src, sizeof(map_src));
    memcpy(dst, map_dst, sizeof(map_dst));
    if (!(g_shared->app_flags & CABINPLAY_APP_NAV_RECTS))
        return;
    const uint16_t *s = g_shared->nav_source, *d = g_shared->nav_target;
    if (!s[2] || !s[3] || !d[2] || !d[3] || s[0] + s[2] > CABINPLAY_NAV_WIDTH || s[1] + s[3] > CABINPLAY_NAV_HEIGHT ||
        d[0] + d[2] > CABINPLAY_WIDTH || d[1] + d[3] > CABINPLAY_HEIGHT)
        return; /* torn or nonsensical: keep the map */
    for (int i = 0; i < 4; i++) {
        src[i] = s[i];
        dst[i] = d[i];
    }
}

/* Rebuilds the video texture from the app's frame with the map showing through. */
/* g: the drawing resources on the device of v and nav; ctx: that device's context. */
static void composite_with_map(gfx_t *g, ID3D11DeviceContext *ctx, video_t *v, const entry_t *nav)
{
    if (g->frame_gen != g_frame_gen) {
        ID3D11DeviceContext_UpdateSubresource(ctx, (ID3D11Resource *)g->frame_tex, 0, NULL, g_frame, CABINPLAY_WIDTH * 4,
                                              0);
        g->frame_gen = g_frame_gen;
    }
    shader_consts_t c;
    memset(&c, 0, sizeof(c));
    /* Texture 1 across the whole screen, so that the source rectangle lands on the target. */
    float src[4], dst[4];
    nav_rects(src, dst);
    float kx = src[2] / dst[2], ky = src[3] / dst[3];
    float u0 = (src[0] - dst[0] * kx) / CABINPLAY_NAV_WIDTH;
    float u1 = (src[0] + (CABINPLAY_WIDTH - dst[0]) * kx) / CABINPLAY_NAV_WIDTH;
    float v0 = (src[1] - dst[1] * ky) / CABINPLAY_NAV_HEIGHT;
    float v1 = (src[1] + (CABINPLAY_HEIGHT - dst[1]) * ky) / CABINPLAY_NAV_HEIGHT;
    c.nav_rect[0] = u0;
    c.nav_rect[2] = u1;
    c.nav_rect[1] = nav->flip_v ? 1.0f - v0 : v0;
    c.nav_rect[3] = nav->flip_v ? 1.0f - v1 : v1;
    c.mode[0] = 1.0f;
    c.mode[1] = (float)transfer_between(0, v->srgb);
    c.mode[2] = (float)transfer_between(format_is_srgb(view_format(nav->format)), v->srgb);
    c.mode[3] = 1.0f;
    c.size[0] = CABINPLAY_WIDTH;
    c.size[1] = CABINPLAY_HEIGHT;
    c.key[0] = CABINPLAY_KEY_R / 255.0f;
    c.key[1] = CABINPLAY_KEY_G / 255.0f;
    c.key[2] = CABINPLAY_KEY_B / 255.0f;
    draw_rect_with(g, ctx, v->rtv, 0, 0, CABINPLAY_WIDTH, CABINPLAY_HEIGHT, g->frame_srv, nav->srv, &c, 0);
}

static double now_ms(void)
{
    static LARGE_INTEGER frequency;
    LARGE_INTEGER count;
    if (!frequency.QuadPart)
        QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&count);
    return count.QuadPart * 1000.0 / frequency.QuadPart;
}

/* How far control mode's screen has come up: 0 not shown, 1 fully there. It grows into place
 * as control mode opens and fades away as it closes. */
static float overlay_shown(void)
{
    double now = now_ms();
    if (g_control) {
        float t = (float)((now - g_overlay_opened_ms) / OVERLAY_OPEN_MS);
        if (t >= 1.0f)
            return 1.0f;
        t = t < 0 ? 0 : t;
        return 1.0f - (1.0f - t) * (1.0f - t) * (1.0f - t); /* eases out */
    }
    float t = (float)((now - g_overlay_closed_ms) / OVERLAY_CLOSE_MS);
    if (g_overlay_closed_ms <= 0 || t >= 1.0f)
        return 0.0f;
    t = t < 0 ? 0 : t;
    return (1.0f - t) * (1.0f - t);
}

/* What is left of what covers the game behind control mode (its frozen picture, or black):
 * 1 all of it, 0 none. It is whole from the first frame: the frozen picture is that frame,
 * and anything less would let the pause menu show through as the game pauses. Closing, it
 * stays whole while the game is still paused and its menu fades out, then goes. */
static float cover_left(void)
{
    if (g_control)
        return 1.0f;
    if (g_overlay_closed_ms <= 0)
        return 0.0f;
    double now = now_ms();
    if (g_resumed_ms <= 0) {
        if (g_telemetry_ok && g_paused && now - g_overlay_closed_ms < COVER_WAIT_MS)
            return 1.0f;
        g_resumed_ms = now;
    }
    float t = (float)((now - g_resumed_ms - COVER_SETTLE_MS) / COVER_FADE_MS);
    if (t <= 0)
        return 1.0f; /* the game's menu is still fading out */
    return t >= 1.0f ? 0.0f : 1.0f - t;
}

/* Keeps a copy of the game's picture in g_gfx.freeze_tex. 1 when it worked. */
static int freeze_frame(ID3D11Device *dev, ID3D11DeviceContext *ctx, ID3D11Texture2D *back, const D3D11_TEXTURE2D_DESC *bd)
{
    gfx_t *g = &g_gfx;
    if (bd->SampleDesc.Count != 1 || bd->ArraySize != 1)
        return 0;
    D3D11_TEXTURE2D_DESC have;
    if (g->freeze_tex) {
        ID3D11Texture2D_GetDesc(g->freeze_tex, &have);
        if (have.Width != bd->Width || have.Height != bd->Height || have.Format != bd->Format) {
            ID3D11ShaderResourceView_Release(g->freeze_srv);
            ID3D11Texture2D_Release(g->freeze_tex);
            g->freeze_srv = NULL;
            g->freeze_tex = NULL;
        }
    }
    if (!g->freeze_tex) {
        D3D11_TEXTURE2D_DESC td = *bd;
        td.MipLevels = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        td.CPUAccessFlags = 0;
        td.MiscFlags = 0;
        D3D11_SHADER_RESOURCE_VIEW_DESC vd;
        memset(&vd, 0, sizeof(vd));
        vd.Format = view_format(bd->Format);
        vd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        vd.Texture2D.MipLevels = 1;
        if (FAILED(o_CreateTexture2D(dev, &td, NULL, &g->freeze_tex)) ||
            FAILED(ID3D11Device_CreateShaderResourceView(dev, (ID3D11Resource *)g->freeze_tex, &vd, &g->freeze_srv))) {
            if (g->freeze_tex) ID3D11Texture2D_Release(g->freeze_tex);
            g->freeze_tex = NULL;
            g->freeze_srv = NULL;
            return 0;
        }
    }
    ID3D11DeviceContext_CopyResource(ctx, (ID3D11Resource *)g->freeze_tex, (ID3D11Resource *)back);
    return 1;
}

/* Control mode: the screen, enlarged, in the middle of the game's picture. Paused, the game
 * shows its menu with the route advisor and other panels there, so behind the screen goes the
 * game's picture as it was the moment control mode opened, dimmed (or black, or the live game
 * when it does not pause: control_backdrop and pause_game in cabinplay.ini). */
static void draw_overlay(IDXGISwapChain *sc, ID3D11Device *dev, ID3D11DeviceContext *ctx, video_t *v)
{
    ID3D11Texture2D *back = NULL;
    if (FAILED(IDXGISwapChain_GetBuffer(sc, 0, &IID_ID3D11Texture2D, (void **)&back)) || !back)
        return;
    D3D11_TEXTURE2D_DESC bd;
    ID3D11Texture2D_GetDesc(back, &bd);
    int backdrop = g_cfg_backdrop == 1 || g_cfg_backdrop == 2 ? g_cfg_backdrop : 0;
    if (backdrop == 0 && !g_cfg_pause_game)
        backdrop = 2; /* the game drives on: keep showing it */
    if (backdrop != 2 && g_freeze_state == 0) { /* black fades in over it, too */
        g_freeze_state = freeze_frame(dev, ctx, back, &bd) ? 1 : -1;
        if (g_freeze_state < 0)
            logf_("could not keep the game's picture for control mode (%ux%u, format %d, %u samples): black instead",
                  bd.Width, bd.Height, (int)bd.Format, bd.SampleDesc.Count);
    }
    int frozen_ok = backdrop != 2 && g_freeze_state > 0;
    ID3D11RenderTargetView *rtv = NULL;
    if (SUCCEEDED(ID3D11Device_CreateRenderTargetView(dev, (ID3D11Resource *)back, NULL, &rtv)) && rtv) {
        int percent = g_app_overlay_percent >= 20 && g_app_overlay_percent <= 100 ? g_app_overlay_percent
                                                                                   : g_cfg_overlay_percent;
        float scale = bd.Width * (percent / 100.0f) / CABINPLAY_WIDTH;
        float fit = bd.Height * 0.9f / CABINPLAY_HEIGHT;
        if (scale > fit)
            scale = fit;
        float shown = overlay_shown(), cover = cover_left();
        scale *= 0.9f + 0.1f * shown;
        float w = CABINPLAY_WIDTH * scale, h = CABINPLAY_HEIGHT * scale;
        float x = (float)(int)((bd.Width - w) / 2), y = (float)(int)((bd.Height - h) / 2);

        if (frozen_ok) {
            shader_consts_t frozen; /* same format both sides: nothing to convert */
            memset(&frozen, 0, sizeof(frozen));
            frozen.uv_rect[2] = frozen.uv_rect[3] = 1.0f;
            frozen.mode[3] = cover;
            frozen.size[0] = (float)bd.Width;
            frozen.size[1] = (float)bd.Height;
            draw_rect(ctx, rtv, 0, 0, (float)bd.Width, (float)bd.Height, g_gfx.freeze_srv, NULL, &frozen, 1);
        }
        shader_consts_t dim;
        memset(&dim, 0, sizeof(dim));
        dim.mode[0] = 2.0f;
        if (backdrop == 2)
            dim.mode[3] = 0.82f * shown;
        else if (frozen_ok) /* dimming, or going black, over the frozen picture */
            dim.mode[3] = (backdrop == 1 ? 1.0f : 0.55f) * shown;
        else /* no frozen picture: black, whole like it would be */
            dim.mode[3] = cover;
        draw_rect(ctx, rtv, 0, 0, (float)bd.Width, (float)bd.Height, v->srv, NULL, &dim, 1);

        shader_consts_t c;
        memset(&c, 0, sizeof(c));
        c.uv_rect[2] = c.uv_rect[3] = 1.0f;
        c.mode[1] = (float)transfer_between(v->srgb, format_is_srgb(bd.Format));
        c.mode[3] = shown;
        c.cursor[0] = g_cursor_x * scale;
        c.cursor[1] = g_cursor_y * scale;
        c.cursor[2] = 1.0f;
        c.cursor[3] = 16.0f * scale;
        c.size[0] = w;
        c.size[1] = h;
        draw_rect(ctx, rtv, x, y, w, h, v->srv, NULL, &c, 1);
        ID3D11RenderTargetView_Release(rtv);
    }
    ID3D11Texture2D_Release(back);
}

/* ------------------------------------------------------------------ notice over the game */

static void try_open_notice(void)
{
    if (g_notice || (g_last_notice_try && g_frame_no - g_last_notice_try < 120))
        return;
    g_last_notice_try = g_frame_no ? g_frame_no : 1;
    wchar_t name[128];
    HANDLE h = OpenFileMappingW(FILE_MAP_READ, FALSE, mapping_name(CABINPLAY_NOTICE_MAPPING_NAME, name, 128));
    if (!h)
        return;
    const cabinplay_notice_header_t *p = (const cabinplay_notice_header_t *)MapViewOfFile(
        h, FILE_MAP_READ, 0, 0, CABINPLAY_NOTICE_MAPPING_SIZE);
    if (!p) {
        CloseHandle(h);
        return;
    }
    g_notice_mapping = h;
    g_notice = p;
}

/* The app's message at the top of the game's picture, for when there is no CabinPlay screen
 * in the cabin to show it on. Only while the app is running: a notice it left behind when it
 * was ended is not drawn. */
static void draw_notice(IDXGISwapChain *sc, ID3D11Device *dev, ID3D11DeviceContext *ctx)
{
    try_open_notice();
    try_open_mapping(); /* with no screen in the cabin, nothing else has opened it */
    const cabinplay_notice_header_t *n = g_notice;
    int app_running = shared_valid() && GetTickCount64() - g_shared->heartbeat_ms < 3000;
    int visible = n && n->magic == CABINPLAY_NOTICE_MAGIC && n->version == CABINPLAY_NOTICE_VERSION && n->visible &&
                  app_running && !g_control && n->width && n->height && n->width <= CABINPLAY_NOTICE_MAX_W &&
                  n->height <= CABINPLAY_NOTICE_MAX_H;
    if (visible != g_notice_shown) {
        g_notice_shown = visible;
        logf_(visible ? "showing the app's notice over the game" : "notice over the game hidden");
    }
    if (!visible || !ensure_gfx(dev))
        return;
    gfx_t *g = &g_gfx;
    if (!g->notice_tex) {
        D3D11_TEXTURE2D_DESC td;
        memset(&td, 0, sizeof(td));
        td.Width = CABINPLAY_NOTICE_MAX_W;
        td.Height = CABINPLAY_NOTICE_MAX_H;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(o_CreateTexture2D(dev, &td, NULL, &g->notice_tex)) ||
            FAILED(ID3D11Device_CreateShaderResourceView(dev, (ID3D11Resource *)g->notice_tex, NULL, &g->notice_srv))) {
            if (g->notice_tex) ID3D11Texture2D_Release(g->notice_tex);
            g->notice_tex = NULL;
            g->notice_srv = NULL;
            return;
        }
        g_notice_sequence = -1;
    }
    int32_t seq = n->sequence;
    if (!(seq & 1) && seq != g_notice_sequence) {
        D3D11_BOX box = {0, 0, 0, n->width, n->height, 1};
        ID3D11DeviceContext_UpdateSubresource(ctx, (ID3D11Resource *)g->notice_tex, 0, &box,
                                              (const uint8_t *)n + CABINPLAY_NOTICE_HEADER_SIZE,
                                              CABINPLAY_NOTICE_MAX_W * 4, 0);
        /* rewritten meanwhile: take it again next frame */
        g_notice_sequence = n->sequence == seq ? seq : -1;
    }
    if (g_notice_sequence < 0)
        return;

    ID3D11Texture2D *back = NULL;
    if (FAILED(IDXGISwapChain_GetBuffer(sc, 0, &IID_ID3D11Texture2D, (void **)&back)) || !back)
        return;
    D3D11_TEXTURE2D_DESC bd;
    ID3D11Texture2D_GetDesc(back, &bd);
    ID3D11RenderTargetView *rtv = NULL;
    if (SUCCEEDED(ID3D11Device_CreateRenderTargetView(dev, (ID3D11Resource *)back, NULL, &rtv)) && rtv) {
        /* the picture is made for a 1440 pixel high game; never wider than most of the window */
        float scale = bd.Height / 1440.0f;
        if (n->width * scale > bd.Width * 0.9f)
            scale = bd.Width * 0.9f / n->width;
        float w = (float)(int)(n->width * scale), h = (float)(int)(n->height * scale);
        float x = (float)(int)((bd.Width - w) / 2), y = (float)(int)(bd.Height * 0.07f);
        shader_consts_t c;
        memset(&c, 0, sizeof(c));
        c.uv_rect[2] = (float)n->width / CABINPLAY_NOTICE_MAX_W;
        c.uv_rect[3] = (float)n->height / CABINPLAY_NOTICE_MAX_H;
        c.mode[1] = (float)transfer_between(0, format_is_srgb(bd.Format));
        c.mode[3] = 0.96f;
        c.cursor[3] = 22.0f * scale; /* rounded corners */
        c.size[0] = w;
        c.size[1] = h;
        draw_rect(ctx, rtv, x, y, w, h, g->notice_srv, NULL, &c, 1);
        ID3D11RenderTargetView_Release(rtv);
    }
    ID3D11Texture2D_Release(back);
}

/* ------------------------------------------------------------------ state for the app */

static void open_state_mapping(void)
{
    if (g_state)
        return;
    wchar_t name[128];
    g_state_mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, CABINPLAY_STATE_MAPPING_SIZE,
                                         mapping_name(CABINPLAY_STATE_MAPPING_NAME, name, 128));
    if (!g_state_mapping)
        return;
    g_state = (cabinplay_state_t *)MapViewOfFile(g_state_mapping, FILE_MAP_ALL_ACCESS, 0, 0, CABINPLAY_STATE_MAPPING_SIZE);
    if (!g_state) {
        CloseHandle(g_state_mapping);
        g_state_mapping = NULL;
        return;
    }
    g_state->magic = CABINPLAY_STATE_MAGIC;
    g_state->version = CABINPLAY_STATE_VERSION;
}

/* Copies truck, trailer and job to the app. The sequence is odd while the copy is under
 * way, so the app can tell a torn read and try again. */
static void publish_vehicle(void)
{
    cabinplay_vehicle_t *out = (cabinplay_vehicle_t *)((uint8_t *)g_state + CABINPLAY_VEHICLE_OFFSET);
    uint32_t seq = out->sequence & ~1u;
    out->sequence = seq + 1;
    MemoryBarrier();
    EnterCriticalSection(&g_vehicle_lock);
    uint32_t flags = 0;
    if (g_have_truck) flags |= CABINPLAY_VEHICLE_TRUCK;
    if (g_engine_on) flags |= CABINPLAY_VEHICLE_ENGINE;
    if (g_parking_brake) flags |= CABINPLAY_VEHICLE_PARKING_BRAKE;
    if (g_have_trailer) flags |= CABINPLAY_VEHICLE_TRAILER;
    if (g_have_trailer && g_trailer_coupled) flags |= CABINPLAY_VEHICLE_TRAILER_COUPLED;
    if (g_have_job) flags |= CABINPLAY_VEHICLE_JOB;
    if (g_have_job && g_job_loaded) flags |= CABINPLAY_VEHICLE_CARGO_LOADED;
    if (g_have_job && g_job_special) flags |= CABINPLAY_VEHICLE_SPECIAL;
    if (g_is_ats) flags |= CABINPLAY_VEHICLE_ATS;
    if (g_low_beam) flags |= CABINPLAY_VEHICLE_LOW_BEAM;
    if (g_placed) flags |= CABINPLAY_VEHICLE_PLACED;
    if (g_have_truck && g_is_bus) flags |= CABINPLAY_VEHICLE_BUS;
    g_vehicle.flags = flags;
    g_vehicle.position_x = g_position[0];
    g_vehicle.position_y = g_position[1];
    g_vehicle.position_z = g_position[2];
    memcpy((uint8_t *)out + sizeof(out->sequence), (const uint8_t *)&g_vehicle + sizeof(g_vehicle.sequence),
           sizeof(g_vehicle) - sizeof(g_vehicle.sequence));
    LeaveCriticalSection(&g_vehicle_lock);
    MemoryBarrier();
    out->sequence = seq + 2;
}

static int game_in_front(void);

static void publish_state(int mounted, int nav_ready)
{
    if (!g_state)
        return;
    uint32_t flags = 0;
    if (g_telemetry_ok) flags |= CABINPLAY_STATE_TELEMETRY;
    if (g_paused) flags |= CABINPLAY_STATE_PAUSED;
    if (g_electric) flags |= CABINPLAY_STATE_ELECTRIC;
    if (mounted) flags |= CABINPLAY_STATE_MOUNTED;
    if (g_control_reported) flags |= CABINPLAY_STATE_CONTROL;
    if (nav_ready) flags |= CABINPLAY_STATE_NAV_READY;
    if (game_in_front()) flags |= CABINPLAY_STATE_FOREGROUND;
    g_state->flags = flags;
    float speed = g_speed_ms * 3.6f;
    g_state->speed_kmh = speed < 0 ? -speed : speed;
    g_state->speed_limit_kmh = g_limit_ms * 3.6f;
    g_state->nav_distance_m = g_nav_distance;
    g_state->nav_time_s = g_nav_time;
    g_state->game_time_min = g_game_time;
    publish_vehicle();
    g_state->heartbeat_ms = GetTickCount64();
}

/* Caller holds g_input_lock. */
static void push_event(uint32_t type, int32_t x, int32_t y, int32_t data)
{
    if (!g_state)
        return;
    uint32_t n = g_state->event_write;
    cabinplay_event_t *e = &g_state->events[n % CABINPLAY_EVENT_CAPACITY];
    e->type = type;
    e->x = x;
    e->y = y;
    e->data = data;
    g_state->event_write = n + 1; /* published last, so the reader never sees a half-written slot */
}

/* ------------------------------------------------------------------ control mode input */

/* Control mode hands the mouse and keyboard to CabinPlay. Games read them in different
 * ways depending on their settings, so every route is covered:
 *
 *   keyboard   window messages (also the source of what is typed: they carry the right
 *              characters for any layout, and key repeat), GetAsyncKeyState / GetKeyState,
 *              DirectInput, raw input
 *   mouse      DirectInput, raw input, the system cursor, window messages
 *
 * The game's own pause key is the one thing let through, because control mode may press
 * it to pause the game while the screen is being used. */

typedef SHORT(WINAPI *key_state_fn)(int);
typedef UINT(WINAPI *raw_data_fn)(HRAWINPUT, UINT, LPVOID, PUINT, UINT);
typedef UINT(WINAPI *raw_buffer_fn)(PRAWINPUT, PUINT, UINT);
typedef BOOL(WINAPI *cursor_info_fn)(PCURSORINFO);
static key_state_fn o_GetAsyncKeyState, o_GetKeyState;
static raw_data_fn o_GetRawInputData;
static raw_buffer_fn o_GetRawInputBuffer;
static get_cursor_fn o_GetPhysicalCursorPos;
static cursor_info_fn o_GetCursorInfo;

/* Windows whose messages are filtered in control mode: the game's own, and the one its
 * raw input is delivered to if that is a different one. */
#define MAX_SUBCLASSED 4
static struct { HWND wnd; WNDPROC original; } g_windows[MAX_SUBCLASSED];
static int g_raw_keyboard_only;       /* the game gets no key messages, only raw keyboard input */

/* How often each route was used during one control session; written to the log when it
 * ends, so a report from someone else's PC shows how their game reads its input. */
static struct {
    LONG di_mouse, di_keyboard, raw_message, raw_buffer, raw_data, cursor_pos, key_state, key_message,
        mouse_message;
} g_routes;

typedef struct scs_input_event {
    uint32_t input_index;
    union {
        uint8_t b;
        float f;
        float sizing[6];
    } value;
} scs_input_event_t; /* 28 bytes, as in scssdk_input_event.h */

/* The game's "pause" control, reached through the input API (see scs_input_init). */
static int g_semantic_registered;
static volatile int g_semantic_active;
static volatile LONG g_semantic_taps; /* presses of "pause" still to deliver */
static int g_semantic_held;

static uint8_t g_vk_down[256];        /* keys held, from window messages */
static UINT g_pending_vk;             /* key whose character has not arrived yet */

static int g_pause_want = -1;         /* 1: pause the game, 0: resume it, -1: nothing to do */
static int g_pause_method;            /* PAUSE_BY_* */
static int g_pause_method_worked;
static int g_pause_stage;             /* frames into the current attempt */
static int g_we_paused;               /* the game is paused because control mode asked for it */
static int g_resume_on_exit;
static volatile LONG g_di_pause_reads; /* keyboard reads left in which the pause key is reported */

enum { PAUSE_BY_INPUT_API = 0, PAUSE_BY_KEY_PRESS, PAUSE_BY_DIRECTINPUT };
static const char *const PAUSE_METHOD_NAME[] = {"input API", "key press", "DirectInput"};

static void on_mouse_move(long dx, long dy, long dz);
static void on_mouse_button(int button, int down);

typedef SHORT(WINAPI *key_source_fn)(int);
static key_source_fn g_key_source; /* test aid: stands in for the physical keyboard */

static SHORT real_async_key(int vk)
{
    if (g_key_source)
        return g_key_source(vk);
    return o_GetAsyncKeyState ? o_GetAsyncKeyState(vk) : GetAsyncKeyState(vk);
}

static SHORT real_key_state(int vk)
{
    if (g_key_source)
        return g_key_source(vk);
    return o_GetKeyState ? o_GetKeyState(vk) : GetKeyState(vk);
}

static BOOL real_get_cursor(POINT *p)
{
    return o_GetCursorPos ? o_GetCursorPos(p) : GetCursorPos(p);
}

static BOOL real_set_cursor(int x, int y)
{
    return o_SetCursorPos ? o_SetCursorPos(x, y) : SetCursorPos(x, y);
}

static int is_pause_dik(DWORD dik)
{
    return dik == DIK_PAUSE || dik == DIK_NUMLOCK; /* the two share a scan code */
}

/* ---- Ctrl+Alt shortcuts
 *
 * The app's shortcuts are Ctrl + left Alt + a key. While the game is in front, Windows
 * does not deliver them to the app (the game asks for raw keyboard input without
 * hotkeys), so the plugin spots them itself and passes them on as shortcut events.
 *
 * The key is usually bound in the game as well: H is the horn, N the air horn, C cruise
 * control, Space the parking brake. A key pressed while Ctrl and left Alt are held is
 * therefore hidden from the game on every route until it is released. So is a Ctrl
 * pressed while left Alt is already held, since Ctrl alone is often bound too (gear
 * down). AltGr, which Windows reports as Ctrl + right Alt, is typing and is left alone. */

static uint8_t g_chord_hidden[256]; /* by virtual key; both Ctrl keys count as VK_CONTROL */
static uint8_t g_chord_prev[256];   /* keys held at the last scan while left Alt was down */
static int g_chord_scanning;        /* g_chord_prev is up to date */
static volatile int g_chord_any;    /* something in g_chord_hidden is set */
static uint8_t g_dik_vk[256];       /* DirectInput key -> virtual key */

/* Whether the player is typing into the game. The test's stand-in keyboard always is. */
static int game_in_front(void)
{
    return g_key_source || (g_game_window && GetForegroundWindow() == g_game_window);
}

static void build_key_table(void)
{
    for (UINT dik = 1; dik < 256; dik++) {
        UINT scan = (dik & 0x80) ? 0xE000 | (dik & 0x7F) : dik;
        g_dik_vk[dik] = (uint8_t)MapVirtualKeyW(scan, MAPVK_VSC_TO_VK_EX);
    }
}

/* The key that goes with Ctrl+Alt for control mode: the app's choice, or cabinplay.ini's. */
static int toggle_vk(void)
{
    int vk = g_app_control_key;
    return vk > 0 && vk < 0xFF ? vk : g_cfg_toggle_vk;
}

static int left_alt_only(void)
{
    return (real_async_key(VK_LMENU) & 0x8000) && !(real_async_key(VK_RMENU) & 0x8000);
}

static UINT chord_key(UINT vk)
{
    vk &= 0xFF;
    return vk == VK_LCONTROL || vk == VK_RCONTROL ? VK_CONTROL : vk;
}

/* Whether a key going down now is part of a shortcut, given the modifiers held. */
static int chord_starts(UINT vk, int left_alt, int ctrl)
{
    switch (vk) {
    case 0: case VK_LBUTTON: case VK_RBUTTON: case VK_CANCEL: case VK_MBUTTON: case VK_XBUTTON1:
    case VK_XBUTTON2: case VK_SHIFT: case VK_LSHIFT: case VK_RSHIFT: case VK_MENU: case VK_LMENU:
    case VK_RMENU: case VK_LWIN: case VK_RWIN: case 0xFF:
        return 0;
    case VK_CONTROL:
        return left_alt;
    default:
        return left_alt && ctrl;
    }
}

/* Caller holds g_chord_lock. */
static void chord_hide(UINT vk)
{
    g_chord_hidden[vk] = 1;
    g_chord_any = 1;
}

/* Keeps a key from the game until it is released, like the Esc that closed control mode. */
static void hide_until_released(UINT vk)
{
    EnterCriticalSection(&g_chord_lock);
    chord_hide(chord_key(vk));
    LeaveCriticalSection(&g_chord_lock);
}

/* A key press or release the game is about to receive. Returns 1 if it must not. */
static int chord_event(UINT vk, int down)
{
    vk = chord_key(vk);
    if (!vk || vk == 0xFF)
        return 0;
    EnterCriticalSection(&g_chord_lock);
    int hide = g_chord_hidden[vk];
    if (!hide && down && chord_starts(vk, left_alt_only(), (real_async_key(VK_CONTROL) & 0x8000) != 0)) {
        chord_hide(vk);
        hide = 1;
    }
    LeaveCriticalSection(&g_chord_lock);
    return hide;
}

/* A key the game polls and finds held. Returns 1 if it must read as up. */
static int chord_polled(UINT vk)
{
    vk = chord_key(vk);
    if (!vk || vk == 0xFF || (!g_chord_any && !g_chord_scanning))
        return 0;
    EnterCriticalSection(&g_chord_lock);
    int hide = g_chord_hidden[vk];
    /* Only a fresh press counts: a key held since before left Alt went down is driving. */
    if (!hide && g_chord_scanning && !g_chord_prev[vk] &&
        chord_starts(vk, left_alt_only(), (real_async_key(VK_CONTROL) & 0x8000) != 0)) {
        chord_hide(vk);
        hide = 1;
    }
    LeaveCriticalSection(&g_chord_lock);
    return hide;
}

/* Once per frame: notes what is held while left Alt is down, so a polled key can tell a
 * fresh press from one held since before, passes each fresh shortcut on to the app, and
 * lets go of hidden keys once released. */
static void chord_scan(void)
{
    int left_alt = left_alt_only();
    if (!left_alt && !g_chord_any && !g_chord_scanning)
        return;
    int ctrl = (real_async_key(VK_CONTROL) & 0x8000) != 0;
    UINT shortcuts[4];
    int shortcut_count = 0;
    EnterCriticalSection(&g_chord_lock);
    if (left_alt) {
        for (UINT vk = 1; vk < 255; vk++) {
            if (chord_key(vk) != vk)
                continue; /* the two Ctrl keys are read as VK_CONTROL */
            int down = (real_async_key((int)vk) & 0x8000) != 0;
            if (down && g_chord_scanning && !g_chord_prev[vk] && chord_starts(vk, 1, ctrl)) {
                chord_hide(vk);
                /* Ctrl+Alt+<control_key> is control mode, handled here in update_control. */
                if (vk != VK_CONTROL && vk != (UINT)toggle_vk() && shortcut_count < 4)
                    shortcuts[shortcut_count++] = vk;
            }
            g_chord_prev[vk] = (uint8_t)down;
        }
    }
    g_chord_scanning = left_alt;
    if (g_chord_any) {
        int any = 0;
        for (UINT vk = 1; vk < 256; vk++) {
            if (!g_chord_hidden[vk])
                continue;
            if (real_async_key((int)vk) & 0x8000)
                any = 1;
            else
                g_chord_hidden[vk] = 0;
        }
        g_chord_any = any;
    }
    LeaveCriticalSection(&g_chord_lock);
    if (shortcut_count && game_in_front()) {
        EnterCriticalSection(&g_input_lock);
        for (int i = 0; i < shortcut_count; i++)
            push_event(CABINPLAY_EVENT_SHORTCUT, (int32_t)shortcuts[i], 0, 0);
        LeaveCriticalSection(&g_input_lock);
    }
}

/* A DirectInput keyboard state about to be handed to the game. */
static void chord_filter_state(BYTE *k)
{
    static uint8_t prev[256]; /* the device's own state at the previous read */
    int left_alt = left_alt_only();
    int active = left_alt || g_chord_any;
    int ctrl = active && (real_async_key(VK_CONTROL) & 0x8000) != 0;
    if (active)
        EnterCriticalSection(&g_chord_lock);
    for (int dik = 1; dik < 256; dik++) {
        int down = (k[dik] & 0x80) != 0, was = prev[dik];
        prev[dik] = (uint8_t)down;
        if (!down || !active)
            continue;
        UINT vk = chord_key(g_dik_vk[dik]);
        if (!vk || vk == 0xFF)
            continue;
        if (!was && chord_starts(vk, left_alt, ctrl))
            chord_hide(vk);
        if (g_chord_hidden[vk])
            k[dik] = 0;
    }
    if (active)
        LeaveCriticalSection(&g_chord_lock);
}

/* A window message about to reach the game. Returns 1 if it must not. */
static int chord_message(UINT msg, WPARAM wp)
{
    switch (msg) {
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN:
        return chord_event((UINT)wp, 1);
    case WM_KEYUP:
    case WM_SYSKEYUP:
        return chord_event((UINT)wp, 0);
    case WM_CHAR:
    case WM_SYSCHAR:
    case WM_DEADCHAR:
    case WM_SYSDEADCHAR:
    case WM_UNICHAR:
        /* Windows turns Ctrl + left Alt into AltGr characters on some layouts. */
        return (g_chord_any || g_chord_scanning) && left_alt_only() && (real_async_key(VK_CONTROL) & 0x8000);
    default:
        return 0;
    }
}

/* ---- scrolling while driving
 *
 * Outside control mode the mouse wheel can scroll what the CabinPlay screen shows (a page,
 * the next short video) while the truck keeps going. Many players have the wheel on the
 * retarder or the camera zoom, so by default only while Ctrl and left Alt are held; the app
 * can make it left Alt, the wheel alone, or nothing (drive_wheel in the frame header). A
 * wheel turn used for this is hidden from the game on every route it reads the mouse by. */

enum { WHEEL_DI_STATE = 1, WHEEL_DI_DATA, WHEEL_RAW, WHEEL_MESSAGE };
static const char *const WHEEL_ROUTE_NAME[] = {"", "DirectInput state", "DirectInput data", "raw input", "window message"};
static volatile int g_app_drive_wheel; /* CABINPLAY_DRIVE_WHEEL_*, 0 for cabinplay.ini's */
static volatile int g_screen_fitted;   /* the truck has a CabinPlay screen */
static int g_wheel_route;              /* the route turns are counted from (see drive_wheel) */
static ULONGLONG g_wheel_tick;
static int g_wheel_logged;             /* routes already named in the log, one bit each */

static int drive_wheel_mode(void)
{
    int mode = g_app_drive_wheel;
    return mode >= CABINPLAY_DRIVE_WHEEL_CTRL_ALT && mode <= CABINPLAY_DRIVE_WHEEL_OFF ? mode : g_cfg_drive_wheel;
}

/* Whether a wheel turn now is for CabinPlay. */
static int drive_wheel_now(void)
{
    if (g_control || !g_screen_fitted || !game_in_front() || !shared_valid() ||
        GetTickCount64() - g_shared->heartbeat_ms > 3000)
        return 0;
    switch (drive_wheel_mode()) {
    case CABINPLAY_DRIVE_WHEEL_CTRL_ALT:
        return left_alt_only() && (real_async_key(VK_CONTROL) & 0x8000);
    case CABINPLAY_DRIVE_WHEEL_ALT:
        return left_alt_only();
    case CABINPLAY_DRIVE_WHEEL_ALONE:
        return 1;
    default:
        return 0;
    }
}

/* A wheel turn the game is about to receive on one of its routes (WHEEL_*). Returns 1 when
 * it is CabinPlay's and must not reach the game. The same turn can arrive on several routes,
 * so it is counted only from the first route that had one, until the wheel rests a while.
 * A peek (count 0) is hidden but not counted: the read that follows counts it. */
static int drive_wheel(int route, long delta, int count)
{
    if (!delta || !drive_wheel_now())
        return 0;
    if (!count)
        return 1;
    ULONGLONG now = GetTickCount64();
    EnterCriticalSection(&g_input_lock);
    if (!g_wheel_route || g_wheel_route == route || now - g_wheel_tick > 1000) {
        g_wheel_route = route;
        g_wheel_tick = now;
        push_event(CABINPLAY_EVENT_SCROLL, 0, 0, (int32_t)delta);
    }
    int first = !(g_wheel_logged & (1 << route));
    g_wheel_logged |= 1 << route;
    LeaveCriticalSection(&g_input_lock);
    if (first)
        logf_("scrolling while driving: the wheel comes through %s", WHEEL_ROUTE_NAME[route]);
    return 1;
}

/* Outside control mode: takes the wheel out of a raw mouse record if it is CabinPlay's. The
 * movement and buttons stay, since the mouse may be steering. */
static void raw_drive_wheel(RAWINPUT *raw)
{
    if (raw->header.dwType != RIM_TYPEMOUSE || !(raw->data.mouse.usButtonFlags & RI_MOUSE_WHEEL))
        return;
    if (drive_wheel(WHEEL_RAW, (short)raw->data.mouse.usButtonData, 1)) {
        raw->data.mouse.usButtonFlags &= (USHORT)~RI_MOUSE_WHEEL;
        raw->data.mouse.usButtonData = 0;
    }
}

static void subclass_window(HWND wnd);

/* Looks at what raw input the game asked Windows for, and makes sure the window it is
 * delivered to is filtered too. */
static void inspect_raw_input(void)
{
    RAWINPUTDEVICE devices[16];
    UINT count = 16;
    g_raw_keyboard_only = 0;
    UINT n = GetRegisteredRawInputDevices(devices, &count, sizeof(RAWINPUTDEVICE));
    if (n == (UINT)-1)
        return;
    for (UINT i = 0; i < n; i++) {
        int mouse = devices[i].usUsagePage == 1 && devices[i].usUsage == 2;
        int keyboard = devices[i].usUsagePage == 1 && devices[i].usUsage == 6;
        if (!mouse && !keyboard)
            continue;
        logf_("raw input registered: %s, flags 0x%lx", mouse ? "mouse" : "keyboard", (unsigned long)devices[i].dwFlags);
        if (keyboard && (devices[i].dwFlags & RIDEV_NOLEGACY))
            g_raw_keyboard_only = 1;
        if (devices[i].hwndTarget)
            subclass_window(devices[i].hwndTarget);
    }
}

static void set_control(int on)
{
    EnterCriticalSection(&g_input_lock);
    if (on != g_control) {
        if (on) {
            memset(g_vk_down, 0, sizeof(g_vk_down));
            g_pending_vk = 0;
            real_get_cursor(&g_frozen_cursor);
            g_poll_valid = 0;
            g_arrow_frames = 0;
            g_resume_on_exit = 0;
            memset(&g_routes, 0, sizeof(g_routes));
            inspect_raw_input();
            g_freeze_state = 0; /* taken at the next frame, before the pause shows */
            g_overlay_opened_ms = now_ms();
            /* Pause the game so the truck does not drive on while someone types. */
            if (g_cfg_pause_game && g_telemetry_ok && !g_paused && g_pause_want < 0) {
                g_pause_want = 1;
                g_pause_method = PAUSE_BY_INPUT_API;
                g_pause_stage = 0;
            }
        } else {
            if (g_cfg_control_mouse && g_poll_valid)
                real_set_cursor(g_frozen_cursor.x, g_frozen_cursor.y); /* no jump for the game */
            for (int b = 0; b < 3; b++) /* never leave a button stuck down in the page */
                if (g_buttons[b])
                    push_event(CABINPLAY_EVENT_BUTTON, (int)g_cursor_x, (int)g_cursor_y, b);
            g_resume_on_exit = 1;
            g_overlay_closed_ms = now_ms();
            g_resumed_ms = 0;
            logf_("input routes used: DirectInput mouse %ld keyboard %ld, raw message %ld buffer %ld data %ld, "
                  "cursor %ld, key state %ld, key messages %ld, mouse messages %ld",
                  g_routes.di_mouse, g_routes.di_keyboard, g_routes.raw_message, g_routes.raw_buffer,
                  g_routes.raw_data, g_routes.cursor_pos, g_routes.key_state, g_routes.key_message,
                  g_routes.mouse_message);
        }
        memset(g_buttons, 0, sizeof(g_buttons));
        g_control = on;
        if (on)
            g_game_frames_at_control = g_game_frames;
        logf_("control mode %s", on ? "on" : "off");
        if (!on)
            logf_("game frames meanwhile (telemetry): %ld", g_game_frames - g_game_frames_at_control);
    }
    LeaveCriticalSection(&g_input_lock);
}

/* ---- pausing the game */

static void send_pause_key(int down)
{
    INPUT in;
    memset(&in, 0, sizeof(in));
    in.type = INPUT_KEYBOARD;
    in.ki.wVk = (WORD)g_cfg_pause_vk;
    in.ki.wScan = (WORD)MapVirtualKeyW((UINT)g_cfg_pause_vk, MAPVK_VK_TO_VSC);
    in.ki.dwFlags = down ? 0 : KEYEVENTF_KEYUP;
    SendInput(1, &in, sizeof(in));
}

/* Once per frame. Asks the game to pause (or resume) and watches the telemetry to see
 * whether it did, moving on to the next way of asking if not:
 *   1. the game's own "pause" control through the input API: no key binding involved
 *   2. a synthetic press of the pause key
 *   3. the same press fed in through DirectInput */
static void drive_pause(void)
{
    if (g_pause_want < 0) {
        if (g_resume_on_exit && !g_control) {
            g_resume_on_exit = 0;
            if (g_we_paused && g_paused) {
                g_pause_want = 0;
                g_pause_method = g_pause_method_worked;
                g_pause_stage = 0;
            } else {
                g_we_paused = 0;
            }
        }
        return;
    }
    if ((g_paused != 0) == (g_pause_want == 1)) {
        if (g_pause_want == 1) {
            g_we_paused = 1;
            g_pause_method_worked = g_pause_method;
            logf_("game paused for control mode (%s)", PAUSE_METHOD_NAME[g_pause_method]);
        } else {
            g_we_paused = 0;
        }
        g_pause_want = -1;
        return;
    }

    for (;;) {
        int skip = 0;
        if (g_pause_method == PAUSE_BY_INPUT_API) {
            if (!g_semantic_registered || !g_semantic_active)
                skip = 1;
            else if (g_pause_stage == 0)
                InterlockedExchange(&g_semantic_taps, 1);
        } else if (g_pause_method == PAUSE_BY_KEY_PRESS) {
            /* A synthetic key goes to whichever window has the keyboard: only ever the game. */
            if (!g_cfg_pause_vk || !g_game_window || GetForegroundWindow() != g_game_window)
                skip = 1;
            else if (g_pause_stage == 0)
                send_pause_key(1);
            else if (g_pause_stage == 3)
                send_pause_key(0);
        } else {
            if (g_pause_stage == 0)
                InterlockedExchange(&g_di_pause_reads, 6);
        }
        if (!skip && g_pause_stage <= 45)
            break;
        if (g_pause_method == PAUSE_BY_DIRECTINPUT) {
            logf_("could not %s the game (see pause_key in the ini)", g_pause_want == 1 ? "pause" : "resume");
            g_pause_want = -1;
            return;
        }
        g_pause_method++;
        g_pause_stage = 0;
    }
    g_pause_stage++;
}

/* The input API asks for events once or more per frame until there are none. */
static int32_t __stdcall on_semantic_event(scs_input_event_t *event, uint32_t flags, void *context)
{
    (void)context;
    if (!(flags & 1)) /* only at the start of a frame: one change per frame */
        return -4;    /* SCS_RESULT_not_found */
    memset(event, 0, sizeof(*event));
    if (g_semantic_held) {
        g_semantic_held = 0; /* release what was pressed in the previous frame */
        return 0;
    }
    if (InterlockedCompareExchange(&g_semantic_taps, 0, 1) == 1) {
        event->value.b = 1;
        g_semantic_held = 1;
        return 0;
    }
    return -4;
}

static void __stdcall on_semantic_active(uint8_t active, void *context)
{
    (void)context;
    g_semantic_active = active != 0;
}
/* ---- mouse */

/* Caller holds g_input_lock. */
static void on_mouse_move(long dx, long dy, long dz)
{
    if (dx || dy) {
        int speed = g_app_cursor_speed >= 25 && g_app_cursor_speed <= 400 ? g_app_cursor_speed : g_cfg_cursor_speed;
        float k = speed / 100.0f;
        g_cursor_x += dx * k;
        g_cursor_y += dy * k;
        if (g_cursor_x < 0) g_cursor_x = 0;
        if (g_cursor_y < 0) g_cursor_y = 0;
        if (g_cursor_x > CABINPLAY_WIDTH - 1) g_cursor_x = CABINPLAY_WIDTH - 1;
        if (g_cursor_y > CABINPLAY_HEIGHT - 1) g_cursor_y = CABINPLAY_HEIGHT - 1;
        push_event(CABINPLAY_EVENT_MOVE, (int)g_cursor_x, (int)g_cursor_y, 0);
    }
    if (dz)
        push_event(CABINPLAY_EVENT_WHEEL, (int)g_cursor_x, (int)g_cursor_y, (int)dz);
}

/* Caller holds g_input_lock. */
static void on_mouse_button(int button, int down)
{
    if (button < 0 || button > 2 || down == g_buttons[button])
        return;
    g_buttons[button] = (uint8_t)down;
    push_event(CABINPLAY_EVENT_BUTTON, (int)g_cursor_x, (int)g_cursor_y, button | (down << 8));
}

/* The system cursor, for games that steer or look with it instead of DirectInput:
 * measure how far it moved since the last frame, then put it back in the middle of the
 * window so it never runs into an edge. Caller holds g_input_lock. */
static void poll_cursor(void)
{
    if (!g_game_window || GetForegroundWindow() != g_game_window) {
        g_poll_valid = 0;
        return;
    }
    POINT now, centre;
    RECT rc;
    if (!real_get_cursor(&now) || !GetClientRect(g_game_window, &rc))
        return;
    centre.x = (rc.left + rc.right) / 2;
    centre.y = (rc.top + rc.bottom) / 2;
    ClientToScreen(g_game_window, &centre);
    /* DirectInput already reports this movement when the game uses it; do not count it twice. */
    if (g_poll_valid && GetTickCount64() - g_di_mouse_tick > 500)
        on_mouse_move(now.x - g_poll_last.x, now.y - g_poll_last.y, 0);
    real_set_cursor(centre.x, centre.y);
    g_poll_last = centre;
    g_poll_valid = 1;
}

/* While the mouse belongs to CabinPlay the game is told the cursor has not moved. */
static BOOL WINAPI hk_GetCursorPos(LPPOINT p)
{
    if (g_control && g_cfg_control_mouse && p) {
        InterlockedIncrement(&g_routes.cursor_pos);
        *p = g_frozen_cursor;
        return TRUE;
    }
    return o_GetCursorPos(p);
}

static BOOL WINAPI hk_GetPhysicalCursorPos(LPPOINT p)
{
    if (g_control && g_cfg_control_mouse && p) {
        InterlockedIncrement(&g_routes.cursor_pos);
        *p = g_frozen_cursor;
        return TRUE;
    }
    return o_GetPhysicalCursorPos(p);
}

static BOOL WINAPI hk_GetCursorInfo(PCURSORINFO info)
{
    BOOL ok = o_GetCursorInfo(info);
    if (ok && info && g_control && g_cfg_control_mouse) {
        InterlockedIncrement(&g_routes.cursor_pos);
        info->ptScreenPos = g_frozen_cursor;
    }
    return ok;
}

static BOOL WINAPI hk_SetCursorPos(int x, int y)
{
    if (g_control && g_cfg_control_mouse)
        return TRUE;
    return o_SetCursorPos(x, y);
}

/* ---- keyboard */

/* Polled key state: in control mode nothing is held as far as the game is concerned,
 * otherwise only the keys of a shortcut are hidden. */
static SHORT WINAPI hk_GetAsyncKeyState(int vk)
{
    if (g_control && vk != g_cfg_pause_vk) {
        InterlockedIncrement(&g_routes.key_state);
        return 0;
    }
    SHORT r = real_async_key(vk);
    if ((r & 0x8000) && chord_polled((UINT)vk))
        return 0;
    return r;
}

static SHORT WINAPI hk_GetKeyState(int vk)
{
    if (g_control && vk != g_cfg_pause_vk) {
        InterlockedIncrement(&g_routes.key_state);
        return 0;
    }
    SHORT r = real_key_state(vk);
    if ((r & 0x8000) && chord_polled((UINT)vk))
        return (SHORT)(r & 1); /* up, toggle state kept */
    return r;
}

static uint32_t current_modifiers(void)
{
    uint32_t m = 0;
    if (real_key_state(VK_SHIFT) & 0x8000) m |= CABINPLAY_MOD_SHIFT;
    if (real_key_state(VK_CONTROL) & 0x8000) m |= CABINPLAY_MOD_CTRL;
    if (real_key_state(VK_LMENU) & 0x8000) m |= CABINPLAY_MOD_ALT;
    return m;
}

static int is_modifier_vk(UINT vk)
{
    return vk == VK_SHIFT || vk == VK_CONTROL || vk == VK_MENU || vk == VK_LWIN || vk == VK_RWIN ||
           vk == VK_CAPITAL || vk == VK_NUMLOCK || vk == VK_SCROLL;
}

/* Keys whose key-down is followed by a character message that carries what was typed. */
static int key_makes_character(UINT vk)
{
    if (vk == VK_BACK || vk == VK_TAB || vk == VK_RETURN || vk == VK_ESCAPE)
        return 0;
    return MapVirtualKeyW(vk, MAPVK_VK_TO_CHAR) != 0;
}

/* Keyboard cursor (control_mouse=0): the mouse stays with the game. The arrows move the
 * cursor (see update_control), Enter clicks, Page Up / Down scroll, Shift+Enter still
 * types a real Enter. Returns 1 when the key was used for that. Caller holds g_input_lock. */
static int keyboard_cursor_key(UINT vk, int down)
{
    if (g_cfg_control_mouse)
        return 0;
    if (vk == VK_UP || vk == VK_DOWN || vk == VK_LEFT || vk == VK_RIGHT)
        return 1;
    if (vk == VK_RETURN && !(real_key_state(VK_SHIFT) & 0x8000)) {
        on_mouse_button(0, down);
        return 1;
    }
    if (vk == VK_PRIOR || vk == VK_NEXT) {
        if (down)
            on_mouse_move(0, 0, vk == VK_PRIOR ? 240 : -240);
        return 1;
    }
    return 0;
}

/* Returns 1 when the message was taken for CabinPlay and must not reach the game. */
static int handle_key_message(UINT msg, WPARAM wp)
{
    UINT vk = (UINT)wp & 0xFF;
    int down = msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN;
    int up = msg == WM_KEYUP || msg == WM_SYSKEYUP;
    int character = msg == WM_CHAR || msg == WM_SYSCHAR;
    if ((down || up) && (int)vk == g_cfg_pause_vk)
        return 0; /* the game's pause key stays with the game */
    if (msg == WM_SYSKEYDOWN && vk == VK_F4)
        return 0; /* Alt+F4 still closes the game */

    int taken = 0;
    EnterCriticalSection(&g_input_lock);
    if (g_control) {
        taken = 1;
        /* Ctrl+Alt chords are the companion app's global hotkeys, not typing. AltGr, which
         * Windows reports as Ctrl + right Alt, is typing. */
        int chord = (real_key_state(VK_CONTROL) & 0x8000) && (real_key_state(VK_LMENU) & 0x8000) &&
                    !(real_key_state(VK_RMENU) & 0x8000);
        if (down) {
            g_vk_down[vk] = 1;
            if (vk == VK_ESCAPE) {
                set_control(0); /* Esc always hands the keyboard back to the game */
                hide_until_released(VK_ESCAPE); /* but not this press: it would open the menu */
            }
            else if (chord || is_modifier_vk(vk) || keyboard_cursor_key(vk, 1))
                ;
            else if (key_makes_character(vk))
                g_pending_vk = vk;
            else
                push_event(CABINPLAY_EVENT_KEY, (int32_t)vk, 1 | (int32_t)(current_modifiers() << 8), 0);
        } else if (up) {
            g_vk_down[vk] = 0;
            if (vk != VK_ESCAPE && !is_modifier_vk(vk) && !keyboard_cursor_key(vk, 0))
                push_event(CABINPLAY_EVENT_KEY, (int32_t)vk, (int32_t)(current_modifiers() << 8), 0);
        } else if (character && !chord) {
            WCHAR ch = (WCHAR)wp;
            UINT key = g_pending_vk;
            if (ch >= 0x20 && ch != 0x7F) {
                /* A typed character: Ctrl and Alt were part of producing it (AltGr), so
                 * only Shift is passed on. */
                push_event(CABINPLAY_EVENT_KEY, (int32_t)key,
                           1 | (int32_t)((current_modifiers() & CABINPLAY_MOD_SHIFT) << 8), ch);
            } else if (key) {
                /* Ctrl+letter and the like arrive as control characters: send the key. */
                push_event(CABINPLAY_EVENT_KEY, (int32_t)key, 1 | (int32_t)(current_modifiers() << 8), 0);
            }
        }
    }
    LeaveCriticalSection(&g_input_lock);
    return taken;
}

/* ---- DirectInput */

/* 1 = mouse, 2 = keyboard, 0 = anything else (wheels and pads are never touched). */
static int device_kind(void *dev)
{
    static struct { void *dev; int kind; } cache[16];
    static int next;
    for (int i = 0; i < 16; i++)
        if (cache[i].dev == dev)
            return cache[i].kind;
    DIDEVCAPS caps;
    memset(&caps, 0, sizeof(caps));
    caps.dwSize = sizeof(caps);
    int kind = 0;
    /* The capability call has the same slot and layout in the ANSI and Unicode interfaces. */
    if (SUCCEEDED(IDirectInputDevice8_GetCapabilities((IDirectInputDevice8W *)dev, &caps))) {
        BYTE type = (BYTE)(caps.dwDevType & 0xFF);
        kind = type == DI8DEVTYPE_MOUSE ? 1 : type == DI8DEVTYPE_KEYBOARD ? 2 : 0;
    }
    cache[next].dev = dev;
    cache[next].kind = kind;
    next = (next + 1) % 16;
    return kind;
}

/* Takes one of the keyboard reads in which the pause key is reported. Returns how many
 * were left before this one, 0 if none. */
static LONG take_pause_read(void)
{
    for (;;) {
        LONG left = g_di_pause_reads;
        if (left <= 0)
            return 0;
        if (InterlockedCompareExchange(&g_di_pause_reads, left - 1, left) == left)
            return left;
    }
}

/* In control mode the game's keyboard and mouse reads are blanked, so the truck does not
 * react; the mouse data is used for CabinPlay first. */
static HRESULT di_state_common(di_state_fn original, void *dev, DWORD size, LPVOID data)
{
    HRESULT hr = original(dev, size, data);
    if (FAILED(hr) || !data)
        return hr;
    int kind = device_kind(dev);
    if (kind == 2 && size >= 256) {
        BYTE *k = (BYTE *)data;
        chord_filter_state(k); /* first, so it sees every press even in control mode */
        if (g_control) {
            InterlockedIncrement(&g_routes.di_keyboard);
            BYTE pause = k[DIK_PAUSE], numlock = k[DIK_NUMLOCK];
            memset(data, 0, size);
            k[DIK_PAUSE] = pause;
            k[DIK_NUMLOCK] = numlock;
        }
        if (take_pause_read() > 1)
            k[DIK_PAUSE] = 0x80;
    } else if (kind == 1 && g_control && g_cfg_control_mouse) {
        InterlockedIncrement(&g_routes.di_mouse);
        EnterCriticalSection(&g_input_lock);
        if (g_control && size >= sizeof(DIMOUSESTATE)) {
            const DIMOUSESTATE *m = (const DIMOUSESTATE *)data;
            if (m->lX || m->lY || m->lZ)
                g_di_mouse_tick = GetTickCount64();
            on_mouse_move(m->lX, m->lY, m->lZ);
            for (int b = 0; b < 3; b++)
                on_mouse_button(b, (m->rgbButtons[b] & 0x80) != 0);
        }
        LeaveCriticalSection(&g_input_lock);
        memset(data, 0, size);
    } else if (kind == 1 && size >= sizeof(DIMOUSESTATE)) {
        DIMOUSESTATE *m = (DIMOUSESTATE *)data;
        if (m->lZ && drive_wheel(WHEEL_DI_STATE, m->lZ, 1))
            m->lZ = 0;
    }
    return hr;
}

static HRESULT di_data_common(di_data_fn original, void *dev, DWORD size, DIDEVICEOBJECTDATA *items, DWORD *count,
                              DWORD flags)
{
    DWORD capacity = count ? *count : 0;
    HRESULT hr = original(dev, size, items, count, flags);
    if (FAILED(hr) || !count)
        return hr;
    int chords = !g_control && items && *count && (g_chord_any || left_alt_only());
    int wheel = !g_control && items && *count && drive_wheel_mode() != CABINPLAY_DRIVE_WHEEL_OFF;
    if (!g_control && g_di_pause_reads <= 0 && !chords && !wheel)
        return hr;
    int kind = device_kind(dev);
    if (!kind || size < sizeof(DIDEVICEOBJECTDATA) - sizeof(UINT_PTR))
        return hr;

    DWORD kept = *count;
    if (kind == 1 && g_control && g_cfg_control_mouse) {
        InterlockedIncrement(&g_routes.di_mouse);
        if (items && !(flags & DIGDD_PEEK)) {
            EnterCriticalSection(&g_input_lock);
            if (g_control) {
                for (DWORD i = 0; i < *count; i++) {
                    const DIDEVICEOBJECTDATA *d = (const DIDEVICEOBJECTDATA *)((const BYTE *)items + (size_t)i * size);
                    if (d->dwOfs <= DIMOFS_Z && d->dwData)
                        g_di_mouse_tick = GetTickCount64();
                    if (d->dwOfs == DIMOFS_X) on_mouse_move((long)d->dwData, 0, 0);
                    else if (d->dwOfs == DIMOFS_Y) on_mouse_move(0, (long)d->dwData, 0);
                    else if (d->dwOfs == DIMOFS_Z) on_mouse_move(0, 0, (long)d->dwData);
                    else if (d->dwOfs >= DIMOFS_BUTTON0 && d->dwOfs <= DIMOFS_BUTTON2)
                        on_mouse_button((int)(d->dwOfs - DIMOFS_BUTTON0), (d->dwData & 0x80) != 0);
                }
            }
            LeaveCriticalSection(&g_input_lock);
        }
        kept = 0;
    } else if (kind == 1) {
        if (!wheel)
            return hr;
        /* Drop the wheel turns that scroll CabinPlay. */
        kept = 0;
        for (DWORD i = 0; i < *count; i++) {
            BYTE *d = (BYTE *)items + (size_t)i * size;
            const DIDEVICEOBJECTDATA *o = (const DIDEVICEOBJECTDATA *)d;
            if (o->dwOfs == DIMOFS_Z && drive_wheel(WHEEL_DI_DATA, (long)(int)o->dwData, !(flags & DIGDD_PEEK)))
                continue;
            if (kept != i)
                memmove((BYTE *)items + (size_t)kept * size, d, size);
            kept++;
        }
    } else if (kind == 2) {
        if (g_control) {
            InterlockedIncrement(&g_routes.di_keyboard);
            /* Drop everything but the pause key. */
            kept = 0;
            if (items) {
                for (DWORD i = 0; i < *count; i++) {
                    BYTE *d = (BYTE *)items + (size_t)i * size;
                    if (is_pause_dik(((DIDEVICEOBJECTDATA *)d)->dwOfs)) {
                        if (kept != i)
                            memmove((BYTE *)items + (size_t)kept * size, d, size);
                        kept++;
                    }
                }
            }
        } else if (chords) {
            /* Drop the keys of a shortcut. */
            kept = 0;
            for (DWORD i = 0; i < *count; i++) {
                BYTE *d = (BYTE *)items + (size_t)i * size;
                const DIDEVICEOBJECTDATA *o = (const DIDEVICEOBJECTDATA *)d;
                if (o->dwOfs < 256 && chord_event(g_dik_vk[o->dwOfs], (o->dwData & 0x80) != 0))
                    continue;
                if (kept != i)
                    memmove((BYTE *)items + (size_t)kept * size, d, size);
                kept++;
            }
        }
        LONG left = (items && !(flags & DIGDD_PEEK)) ? take_pause_read() : 0;
        if ((left == 6 || left == 1) && kept < capacity) {
            DIDEVICEOBJECTDATA *d = (DIDEVICEOBJECTDATA *)((BYTE *)items + (size_t)kept * size);
            memset(d, 0, size);
            d->dwOfs = DIK_PAUSE;
            d->dwData = left == 6 ? 0x80 : 0; /* pressed on the first read, released on the last */
            d->dwTimeStamp = GetTickCount();
            kept++;
        }
    } else {
        return hr;
    }
    if (kept == *count)
        return hr;
    *count = kept;
    return hr == DI_BUFFEROVERFLOW ? DI_OK : hr;
}

static HRESULT STDMETHODCALLTYPE hk_di_state0(void *d, DWORD n, LPVOID p) { return di_state_common(o_di_state[0], d, n, p); }
static HRESULT STDMETHODCALLTYPE hk_di_state1(void *d, DWORD n, LPVOID p) { return di_state_common(o_di_state[1], d, n, p); }
static HRESULT STDMETHODCALLTYPE hk_di_data0(void *d, DWORD n, DIDEVICEOBJECTDATA *p, DWORD *c, DWORD f)
{
    return di_data_common(o_di_data[0], d, n, p, c, f);
}
static HRESULT STDMETHODCALLTYPE hk_di_data1(void *d, DWORD n, DIDEVICEOBJECTDATA *p, DWORD *c, DWORD f)
{
    return di_data_common(o_di_data[1], d, n, p, c, f);
}

/* ---- raw input */

static UINT real_raw_data(HRAWINPUT handle, UINT command, LPVOID data, PUINT size, UINT header)
{
    return o_GetRawInputData ? o_GetRawInputData(handle, command, data, size, header)
                             : GetRawInputData(handle, command, data, size, header);
}

/* A key from raw input, for games that get no key messages at all. The character has
 * to be worked out here. Caller holds g_input_lock. */
static void raw_key(UINT vk, UINT scan, int down)
{
    vk &= 0xFF;
    g_vk_down[vk] = (uint8_t)down;
    int shift = g_vk_down[VK_SHIFT], ctrl = g_vk_down[VK_CONTROL], alt = g_vk_down[VK_MENU];
    uint32_t mods = (shift ? CABINPLAY_MOD_SHIFT : 0) | (ctrl ? CABINPLAY_MOD_CTRL : 0) | (alt ? CABINPLAY_MOD_ALT : 0);
    if (!down) {
        if (vk != VK_ESCAPE && !is_modifier_vk(vk) && !keyboard_cursor_key(vk, 0))
            push_event(CABINPLAY_EVENT_KEY, (int32_t)vk, (int32_t)(mods << 8), 0);
        return;
    }
    if (vk == VK_ESCAPE) {
        set_control(0);
        hide_until_released(VK_ESCAPE);
        return;
    }
    if ((ctrl && alt) || is_modifier_vk(vk) || keyboard_cursor_key(vk, 1))
        return;
    WCHAR ch = 0;
    if (key_makes_character(vk) && !ctrl) {
        BYTE state[256];
        memset(state, 0, sizeof(state));
        if (shift) state[VK_SHIFT] = 0x80;
        if (real_key_state(VK_CAPITAL) & 1) state[VK_CAPITAL] = 1;
        WCHAR buf[4];
        HKL layout = GetKeyboardLayout(g_game_window ? GetWindowThreadProcessId(g_game_window, NULL) : 0);
        if (ToUnicodeEx(vk, scan, state, buf, 4, 0, layout) == 1 && buf[0] >= 0x20 && buf[0] != 0x7F)
            ch = buf[0];
    }
    push_event(CABINPLAY_EVENT_KEY, (int32_t)vk, 1 | (int32_t)((ch ? (mods & CABINPLAY_MOD_SHIFT) : mods) << 8), ch);
}

/* Uses one raw input record for CabinPlay. Caller holds g_input_lock. */
static void consume_raw(const RAWINPUT *raw)
{
    if (raw->header.dwType == RIM_TYPEMOUSE && g_cfg_control_mouse) {
        const RAWMOUSE *m = &raw->data.mouse;
        if (!(m->usFlags & MOUSE_MOVE_ABSOLUTE) && (m->lLastX || m->lLastY)) {
            g_di_mouse_tick = GetTickCount64(); /* relative movement seen: do not also use the cursor */
            on_mouse_move(m->lLastX, m->lLastY, 0);
        }
        USHORT f = m->usButtonFlags;
        if (f & RI_MOUSE_LEFT_BUTTON_DOWN) on_mouse_button(0, 1);
        if (f & RI_MOUSE_LEFT_BUTTON_UP) on_mouse_button(0, 0);
        if (f & RI_MOUSE_RIGHT_BUTTON_DOWN) on_mouse_button(1, 1);
        if (f & RI_MOUSE_RIGHT_BUTTON_UP) on_mouse_button(1, 0);
        if (f & RI_MOUSE_MIDDLE_BUTTON_DOWN) on_mouse_button(2, 1);
        if (f & RI_MOUSE_MIDDLE_BUTTON_UP) on_mouse_button(2, 0);
        if (f & RI_MOUSE_WHEEL) {
            g_di_mouse_tick = GetTickCount64();
            on_mouse_move(0, 0, (short)m->usButtonData);
        }
    } else if (raw->header.dwType == RIM_TYPEKEYBOARD && g_raw_keyboard_only) {
        const RAWKEYBOARD *k = &raw->data.keyboard;
        if (k->VKey && k->VKey < 255)
            raw_key(k->VKey, k->MakeCode, !(k->Flags & RI_KEY_BREAK));
    }
}

static int raw_is_for_game(const RAWINPUT *raw)
{
    if (raw->header.dwType == RIM_TYPEKEYBOARD)
        return (int)raw->data.keyboard.VKey == g_cfg_pause_vk; /* the pause key stays with the game */
    return raw->header.dwType != RIM_TYPEMOUSE || !g_cfg_control_mouse; /* wheels and pads always do */
}

/* Makes a record the game is about to read say that nothing happened. */
static void blank_raw(RAWINPUT *raw)
{
    if (raw->header.dwType == RIM_TYPEMOUSE) {
        raw->data.mouse.lLastX = raw->data.mouse.lLastY = 0;
        raw->data.mouse.usButtonFlags = 0;
        raw->data.mouse.usButtonData = 0;
    } else if (raw->header.dwType == RIM_TYPEKEYBOARD) {
        raw->data.keyboard.VKey = 0xFF;
        raw->data.keyboard.MakeCode = 0;
        raw->data.keyboard.Message = WM_NULL;
    }
}

/* Outside control mode: a raw keyboard record that is part of a shortcut. */
static int raw_chord(const RAWINPUT *raw)
{
    if (raw->header.dwType != RIM_TYPEKEYBOARD)
        return 0;
    const RAWKEYBOARD *k = &raw->data.keyboard;
    if (!k->VKey || k->VKey >= 255)
        return 0;
    return chord_event(k->VKey, !(k->Flags & RI_KEY_BREAK));
}

/* In control mode this is reached only if the game reads raw input somewhere other than a
 * filtered window. */
static UINT WINAPI hk_GetRawInputData(HRAWINPUT handle, UINT command, LPVOID data, PUINT size, UINT header)
{
    UINT result = o_GetRawInputData(handle, command, data, size, header);
    if (!g_control && command == RID_INPUT && data && result != (UINT)-1 &&
        result >= sizeof(RAWINPUTHEADER) + sizeof(RAWKEYBOARD) && raw_chord((RAWINPUT *)data))
        blank_raw((RAWINPUT *)data);
    if (!g_control && command == RID_INPUT && data && result != (UINT)-1 &&
        result >= sizeof(RAWINPUTHEADER) + sizeof(RAWMOUSE))
        raw_drive_wheel((RAWINPUT *)data);
    if (g_control && command == RID_INPUT && data && result != (UINT)-1 && result >= sizeof(RAWINPUTHEADER)) {
        RAWINPUT *raw = (RAWINPUT *)data;
        if (!raw_is_for_game(raw)) {
            InterlockedIncrement(&g_routes.raw_data);
            EnterCriticalSection(&g_input_lock);
            if (g_control)
                consume_raw(raw);
            LeaveCriticalSection(&g_input_lock);
            blank_raw(raw);
        }
    }
    return result;
}

static UINT WINAPI hk_GetRawInputBuffer(PRAWINPUT data, PUINT size, UINT header)
{
    UINT result = o_GetRawInputBuffer(data, size, header);
    if (!g_control && data && result != (UINT)-1 && result > 0) {
        PRAWINPUT raw = data;
        for (UINT i = 0; i < result; i++) {
            if (raw_chord(raw))
                blank_raw(raw);
            raw_drive_wheel(raw);
            raw = NEXTRAWINPUTBLOCK(raw);
        }
    }
    if (g_control && data && result != (UINT)-1 && result > 0) {
        InterlockedIncrement(&g_routes.raw_buffer);
        EnterCriticalSection(&g_input_lock);
        PRAWINPUT raw = data;
        for (UINT i = 0; i < result; i++) {
            if (!raw_is_for_game(raw)) {
                if (g_control)
                    consume_raw(raw);
                blank_raw(raw);
            }
            raw = NEXTRAWINPUTBLOCK(raw);
        }
        LeaveCriticalSection(&g_input_lock);
    }
    return result;
}

/* ---- the game's windows */

static WNDPROC original_proc(HWND wnd)
{
    for (int i = 0; i < MAX_SUBCLASSED; i++)
        if (g_windows[i].wnd == wnd)
            return g_windows[i].original;
    return NULL;
}

static LRESULT CALLBACK hk_wndproc(HWND wnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if (g_control) {
        if (msg == WM_INPUT) {
            RAWINPUT raw;
            UINT size = sizeof(raw);
            if (real_raw_data((HRAWINPUT)lp, RID_INPUT, &raw, &size, sizeof(RAWINPUTHEADER)) != (UINT)-1 &&
                !raw_is_for_game(&raw)) {
                InterlockedIncrement(&g_routes.raw_message);
                EnterCriticalSection(&g_input_lock);
                if (g_control)
                    consume_raw(&raw);
                LeaveCriticalSection(&g_input_lock);
                return DefWindowProcW(wnd, msg, wp, lp); /* Windows still needs to clean up */
            }
        } else if (msg >= WM_KEYFIRST && msg <= WM_KEYLAST) {
            InterlockedIncrement(&g_routes.key_message);
            if (handle_key_message(msg, wp))
                return 0;
        } else if (g_cfg_control_mouse && msg >= WM_MOUSEFIRST && msg <= WM_MOUSELAST) {
            InterlockedIncrement(&g_routes.mouse_message);
            int button = -1, down = 0;
            switch (msg) {
            case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK: button = 0; down = 1; break;
            case WM_LBUTTONUP: button = 0; break;
            case WM_RBUTTONDOWN: case WM_RBUTTONDBLCLK: button = 1; down = 1; break;
            case WM_RBUTTONUP: button = 1; break;
            case WM_MBUTTONDOWN: case WM_MBUTTONDBLCLK: button = 2; down = 1; break;
            case WM_MBUTTONUP: button = 2; break;
            }
            EnterCriticalSection(&g_input_lock);
            if (g_control) {
                if (button >= 0)
                    on_mouse_button(button, down);
                else if (msg == WM_MOUSEWHEEL && GetTickCount64() - g_di_mouse_tick > 500)
                    on_mouse_move(0, 0, GET_WHEEL_DELTA_WPARAM(wp));
            }
            LeaveCriticalSection(&g_input_lock);
            return 0;
        }
    } else if (msg >= WM_KEYFIRST && msg <= WM_KEYLAST && chord_message(msg, wp)) {
        return 0;
    } else if (msg == WM_MOUSEWHEEL && drive_wheel(WHEEL_MESSAGE, GET_WHEEL_DELTA_WPARAM(wp), 1)) {
        return 0;
    }
    WNDPROC original = original_proc(wnd);
    if (!original)
        return DefWindowProcW(wnd, msg, wp, lp);
    return IsWindowUnicode(wnd) ? CallWindowProcW(original, wnd, msg, wp, lp)
                                : CallWindowProcA(original, wnd, msg, wp, lp);
}

static void subclass_window(HWND wnd)
{
    DWORD process = 0;
    if (!wnd || !GetWindowThreadProcessId(wnd, &process) || process != GetCurrentProcessId())
        return;
    int slot = -1;
    for (int i = 0; i < MAX_SUBCLASSED; i++) {
        if (g_windows[i].wnd == wnd)
            return;
        if (!g_windows[i].wnd && slot < 0)
            slot = i;
    }
    if (slot < 0)
        return;
    /* The table entry must exist before the window procedure can be called. */
    g_windows[slot].wnd = wnd;
    g_windows[slot].original = (WNDPROC)(IsWindowUnicode(wnd) ? GetWindowLongPtrW(wnd, GWLP_WNDPROC)
                                                               : GetWindowLongPtrA(wnd, GWLP_WNDPROC));
    LONG_PTR previous = IsWindowUnicode(wnd) ? SetWindowLongPtrW(wnd, GWLP_WNDPROC, (LONG_PTR)hk_wndproc)
                                             : SetWindowLongPtrA(wnd, GWLP_WNDPROC, (LONG_PTR)hk_wndproc);
    if (previous)
        g_windows[slot].original = (WNDPROC)previous;
    else
        g_windows[slot].wnd = NULL;
}

static void subclass_game_window(void)
{
    subclass_window(g_game_window);
}

static void unsubclass_game_window(void)
{
    for (int i = 0; i < MAX_SUBCLASSED; i++) {
        HWND wnd = g_windows[i].wnd;
        if (!wnd)
            continue;
        /* Only undo it if nobody subclassed the window after this plugin did. */
        if (IsWindow(wnd) && (WNDPROC)GetWindowLongPtrW(wnd, GWLP_WNDPROC) == hk_wndproc) {
            if (IsWindowUnicode(wnd))
                SetWindowLongPtrW(wnd, GWLP_WNDPROC, (LONG_PTR)g_windows[i].original);
            else
                SetWindowLongPtrA(wnd, GWLP_WNDPROC, (LONG_PTR)g_windows[i].original);
            g_windows[i].wnd = NULL;
        }
    }
}
static int start_companion(int asked);

/* Whether the app asked for the toggle since the last frame: it does for a controller
 * button the player put control mode on. Requests made before the app was seen do not count. */
static int control_requested(void)
{
    static uint32_t seen;
    static int valid;
    if (!shared_valid()) {
        valid = 0;
        return 0;
    }
    uint32_t requests = g_shared->control_requests;
    int asked = valid && requests != seen;
    seen = requests;
    valid = 1;
    return asked;
}

/* Once per frame: the Ctrl+Alt+<key> toggle, the cursor, and pausing the game. */
static void update_control(int allowed)
{
    chord_scan();
    int down = (real_async_key(VK_CONTROL) & 0x8000) && (real_async_key(VK_MENU) & 0x8000) &&
               (real_async_key(toggle_vk()) & 0x8000);
    int asked = control_requested();
    /* If the player closed the app from its settings, the same key brings it back. */
    if ((down && !g_toggle_was_down && !start_companion(1)) || asked)
        set_control(!g_control && allowed);
    g_toggle_was_down = down;
    if (g_control && !allowed)
        set_control(0);

    if (g_control) {
        EnterCriticalSection(&g_input_lock);
        if (g_cfg_control_mouse) {
            poll_cursor();
        } else {
            int dx = (g_vk_down[VK_RIGHT] ? 1 : 0) - (g_vk_down[VK_LEFT] ? 1 : 0);
            int dy = (g_vk_down[VK_DOWN] ? 1 : 0) - (g_vk_down[VK_UP] ? 1 : 0);
            if (dx || dy) {
                /* starts slow for precision, speeds up while the key is held */
                float step = 1.5f + g_arrow_frames * 0.3f;
                if (step > 14.0f)
                    step = 14.0f;
                g_arrow_frames++;
                on_mouse_move((long)(dx * step), (long)(dy * step), 0);
            } else {
                g_arrow_frames = 0;
            }
        }
        LeaveCriticalSection(&g_input_lock);
    }
    drive_pause();
}

/* With the screen's textures on another device than the one presenting the game's picture,
 * control mode is drawn on the presenting device from a copy in memory: the app's frame as it
 * is, or, with the map in it, the screen read back on the game's thread (foreign_capture) one
 * frame late, so that neither waits for the GPU. Both sides run with g_lock held. */
static int g_overlay_family = -1; /* the screen's family for control mode, or -1: none to draw */
static int g_overlay_map;         /* g_overlay_pixels holds the screen with the map */
static uint8_t *g_overlay_pixels; /* CABINPLAY_WIDTH x CABINPLAY_HEIGHT, 4 bytes each */
static unsigned g_overlay_gen = 1;

/* On the game's thread, with the context of the device that holds the screen. */
static void foreign_capture(ID3D11DeviceContext *tctx, int family, int with_map)
{
    g_overlay_family = family;
    video_t *v = &g_video[family];
    readback_t *r = &g_readback;
    if (!with_map || !v->tex || r->failed_dev == v->dev) {
        g_overlay_map = 0;
        r->seq[0] = r->seq[1] = 0;
        return;
    }
    D3D11_TEXTURE2D_DESC vd;
    ID3D11Texture2D_GetDesc(v->tex, &vd);
    if (r->dev != v->dev || r->format != vd.Format) {
        release_readback();
        D3D11_TEXTURE2D_DESC d;
        memset(&d, 0, sizeof(d));
        d.Width = CABINPLAY_WIDTH;
        d.Height = CABINPLAY_HEIGHT;
        d.MipLevels = 1;
        d.ArraySize = 1;
        d.Format = vd.Format;
        d.SampleDesc.Count = 1;
        d.Usage = D3D11_USAGE_STAGING;
        d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        for (int i = 0; i < 2; i++)
            if (FAILED(o_CreateTexture2D(v->dev, &d, NULL, &r->staging[i]))) {
                release_readback();
                r->failed_dev = v->dev;
                logf_("control mode cannot copy the map from the screen's device: frame only");
                g_overlay_map = 0;
                return;
            }
        r->dev = v->dev;
        r->format = vd.Format;
    }
    if (!g_overlay_pixels && !(g_overlay_pixels = (uint8_t *)malloc(CABINPLAY_FRAME_BYTES))) {
        g_overlay_map = 0;
        return;
    }
    /* the copies the GPU is done with, older first (the newer one wins); then a new copy into a free slot */
    int order[2] = {0, 1};
    if (r->seq[1] && (!r->seq[0] || r->seq[1] < r->seq[0]))
        order[0] = 1, order[1] = 0;
    for (int k = 0; k < 2; k++) {
        int i = order[k];
        D3D11_MAPPED_SUBRESOURCE m;
        if (!r->seq[i])
            continue;
        HRESULT hr = ID3D11DeviceContext_Map(tctx, (ID3D11Resource *)r->staging[i], 0, D3D11_MAP_READ,
                                             D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
        if (FAILED(hr)) {
            if (hr != DXGI_ERROR_WAS_STILL_DRAWING)
                r->seq[i] = 0; /* lost: copy into it again */
            continue;
        }
        for (UINT y = 0; y < CABINPLAY_HEIGHT; y++)
            memcpy(g_overlay_pixels + (size_t)y * CABINPLAY_WIDTH * 4, (const uint8_t *)m.pData + (size_t)y * m.RowPitch,
                   CABINPLAY_WIDTH * 4);
        ID3D11DeviceContext_Unmap(tctx, (ID3D11Resource *)r->staging[i], 0);
        r->seq[i] = 0;
        g_overlay_map = 1;
        if (!++g_overlay_gen)
            g_overlay_gen = 1;
    }
    for (int i = 0; i < 2; i++)
        if (!r->seq[i]) {
            ID3D11DeviceContext_CopySubresourceRegion(tctx, (ID3D11Resource *)r->staging[i], 0, 0, 0, 0,
                                                      (ID3D11Resource *)v->tex, 0, NULL);
            r->seq[i] = ++r->counter ? r->counter : ++r->counter; /* never 0 */
            /* hand the copy to the GPU now: nothing else may submit it before we look */
            ID3D11DeviceContext_Flush(tctx);
            break;
        }
}

/* On the presenting side: control mode, drawn from foreign_capture's copy or the app's frame. */
static void foreign_present(IDXGISwapChain *sc, ID3D11Device *dev, ID3D11DeviceContext *ctx)
{
    int family = g_overlay_family;
    int overlay = g_control || overlay_shown() > 0 || cover_left() > 0;
    if (family < 0 || !overlay) {
        /* the next time control mode opens it starts afresh, not from an old picture */
        for (int i = 0; i < FAMILY_COUNT; i++)
            g_video_p[i].filled = 0, g_video_p[i].gen = 0, g_video_p[i].map_gen = 0;
        g_overlay_map = 0;
        return;
    }
    if (!ensure_gfx(dev) || !ensure_video_in(g_video_p, dev, family))
        return;
    video_t *p = &g_video_p[family];
    int changed = 0;
    if (g_overlay_map && g_overlay_pixels) {
        if (p->map_gen != g_overlay_gen) {
            ID3D11DeviceContext_UpdateSubresource(ctx, (ID3D11Resource *)p->tex, 0, NULL, g_overlay_pixels,
                                                  CABINPLAY_WIDTH * 4, 0);
            p->map_gen = g_overlay_gen;
            p->gen = 0;
            changed = 1;
        }
    } else if (p->gen != g_frame_gen) {
        ID3D11DeviceContext_UpdateSubresource(ctx, (ID3D11Resource *)p->tex, 0, NULL, frame_for_family(family),
                                              CABINPLAY_WIDTH * 4, 0);
        p->gen = g_frame_gen;
        p->map_gen = 0;
        changed = 1;
    }
    if (changed) {
        ID3D11DeviceContext_GenerateMips(ctx, p->srv);
        p->filled = 1;
    }
    if (p->filled)
        draw_overlay(sc, dev, ctx, p);
}

/* ------------------------------------------------------------------ per-frame work */

/* Reads a texture that may be the screen or the map back, when its turn has come.
 * dev and ctx are the device it was created on and that device's immediate context. */
static void scan_pending(ID3D11Device *dev, ID3D11DeviceContext *ctx, entry_t *e)
{
    static const unsigned screen_scan_age[] = {2, 30, 120, 600};
    if (e->state == STATE_PENDING && e->kind == KIND_SCREEN &&
        g_frame_no - e->born_frame >= screen_scan_age[e->attempts]) {
        if (scan_texture(dev, ctx, e))
            confirm_entry(e, MAX_SCREEN_TARGETS);
        else if (++e->attempts == (int)(sizeof(screen_scan_age) / sizeof(screen_scan_age[0]))) {
            InterlockedIncrement(&g_diag_rejected);
            if (diag_dark(e->probe) && InterlockedIncrement(&g_diag_dark_lines) <= DIAG_LINES_MAX)
                logf_("screen-sized texture filled later, dark but not the marker: %ux%u, format %d, "
                      "top-left bytes %02x %02x %02x %02x",
                      e->width, e->height, (int)e->format, e->probe[0], e->probe[1], e->probe[2], e->probe[3]);
            release_entry(e);
        }
    } else if (e->state == STATE_PENDING && e->kind == KIND_NAV) {
        /* The game only draws the map once a truck is on the road, so keep checking. */
        unsigned interval = e->attempts < 4 ? 15u << e->attempts : 300u;
        if (g_frame_no - e->born_frame >= interval) {
            e->born_frame = g_frame_no;
            if (e->attempts < 100)
                e->attempts++;
            if (scan_texture(dev, ctx, e)) {
                D3D11_SHADER_RESOURCE_VIEW_DESC vd;
                memset(&vd, 0, sizeof(vd));
                vd.Format = view_format(e->format);
                vd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
                vd.Texture2D.MipLevels = 1;
                if (SUCCEEDED(ID3D11Device_CreateShaderResourceView(dev, (ID3D11Resource *)e->tex, &vd, &e->srv)))
                    confirm_entry(e, 1);
                else
                    release_entry(e);
            }
        }
    }
}

/* The per-frame work. dev and ctx present the game's picture (overlays are drawn with them);
 * tdev and tctx hold the screen's textures. They are the same device unless `foreign`. */
static void pump_textures(IDXGISwapChain *sc, ID3D11Device *dev, ID3D11DeviceContext *ctx, ID3D11Device *tdev,
                          ID3D11DeviceContext *tctx, int foreign)
{
    entry_t *nav = NULL, *first_screen = NULL;
    void *tdev_id = foreign ? device_identity(tdev) : render_identity(tdev);
    if (foreign)
        g_overlay_family = -1; /* until the end below: nothing for control mode */

    if (shared_valid()) {
        g_app_overlay_percent = g_shared->overlay_percent;
        g_app_cursor_speed = g_shared->cursor_speed;
        g_app_drive_wheel = g_shared->drive_wheel;
        g_app_control_key = g_shared->control_key;
    }

    for (int i = 0; i < MAX_ENTRIES; i++) {
        entry_t *e = &g_entries[i];
        if (e->state == STATE_FREE || e->dev_id != tdev_id)
            continue;
        scan_pending(tdev, tctx, e);
        if (e->state == STATE_TARGET && e->kind == KIND_NAV)
            nav = e;
        if (e->state == STATE_TARGET && e->kind == KIND_SCREEN && !first_screen)
            first_screen = e;
    }

    int screen_on = g_electric || !g_telemetry_ok;
    /* A pause that control mode asked for must not end control mode; any other pause
     * (a menu, the pause key) does, so the game is never left without its keyboard. */
    int our_pause = g_we_paused || g_pause_want == 1;
    int usable = first_screen && screen_on && !(g_telemetry_ok && g_paused && !our_pause);
    g_screen_fitted = first_screen != NULL;
    if (!first_screen) {
        update_control(0);
        g_control_reported = g_control || g_pause_want == 0 || (g_resume_on_exit && g_we_paused);
        publish_state(0, nav != NULL);
        return;
    }

    int fresh = fetch_frame();
    update_control(usable && g_have_frame && !g_blanked);
    /* Still "in control" for the app until the game is running again, so it does not
     * take the last moment of our own pause for a real one and stop the video. */
    g_control_reported = g_control || g_pause_want == 0 || (g_resume_on_exit && g_we_paused);
    publish_state(1, nav != NULL);

    if (!screen_on) {
        if (!g_screen_off_applied || g_targets_dirty) {
            for (int i = 0; i < MAX_ENTRIES; i++) {
                entry_t *e = &g_entries[i];
                if (e->state != STATE_TARGET || e->kind != KIND_SCREEN || e->dev_id != tdev_id || !ensure_video(tdev, e->family))
                    continue;
                video_t *v = &g_video[e->family];
                ID3D11DeviceContext_UpdateSubresource(tctx, (ID3D11Resource *)v->tex, 0, NULL, g_black, CABINPLAY_WIDTH * 4, 0);
                ID3D11DeviceContext_GenerateMips(tctx, v->srv);
                for (UINT m = 0; m < e->mips && m + e->mip_offset < VIDEO_MIPS; m++)
                    ID3D11DeviceContext_CopySubresourceRegion(tctx, (ID3D11Resource *)e->tex, m, 0, 0, 0,
                                                              (ID3D11Resource *)v->tex, m + e->mip_offset, NULL);
            }
            g_screen_off_applied = 1;
            g_targets_dirty = 0;
        }
        return;
    }
    if (g_screen_off_applied) {
        g_screen_off_applied = 0;
        g_targets_dirty = 1;
    }
    if (!g_have_frame)
        return;

    /* The map is put in on the device that holds the screen, with drawing resources of its own there. */
    gfx_t *tg = foreign ? &g_gfx_t : &g_gfx;
    int show_map = nav && !g_blanked && shared_valid() && (g_shared->app_flags & CABINPLAY_APP_NAV_VISIBLE) &&
                   ensure_gfx_of(tg, tdev);
    /* Leaving the map needs one more upload to put the plain frame back. */
    if (fresh || g_targets_dirty || show_map || g_map_was_shown) {
        g_targets_dirty = 0;
        g_map_was_shown = show_map;
        int uploaded[FAMILY_COUNT] = {0, 0};
        for (int i = 0; i < MAX_ENTRIES; i++) {
            entry_t *e = &g_entries[i];
            if (e->state != STATE_TARGET || e->kind != KIND_SCREEN || e->dev_id != tdev_id || !ensure_video(tdev, e->family))
                continue;
            video_t *v = &g_video[e->family];
            if (!uploaded[e->family]) {
                if (show_map)
                    composite_with_map(tg, tctx, v, nav);
                else
                    ID3D11DeviceContext_UpdateSubresource(tctx, (ID3D11Resource *)v->tex, 0, NULL,
                                                          frame_for_family(e->family), CABINPLAY_WIDTH * 4, 0);
                ID3D11DeviceContext_GenerateMips(tctx, v->srv);
                uploaded[e->family] = 1;
            }
            for (UINT m = 0; m < e->mips && m + e->mip_offset < VIDEO_MIPS; m++)
                ID3D11DeviceContext_CopySubresourceRegion(tctx, (ID3D11Resource *)e->tex, m, 0, 0, 0,
                                                          (ID3D11Resource *)v->tex, m + e->mip_offset, NULL);
        }
    }

    int overlay = g_control || overlay_shown() > 0 || cover_left() > 0;
    if (foreign) {
        /* control mode is drawn by the presenting side (foreign_present), from a copy */
        foreign_capture(tctx, first_screen->family, overlay && show_map);
        return;
    }
    if (overlay && g_video[first_screen->family].tex && ensure_gfx(dev))
        draw_overlay(sc, dev, ctx, &g_video[first_screen->family]);
}

static void release_foreign_resources(void)
{
    for (int i = 0; i < FAMILY_COUNT; i++)
        release_video(&g_video_p[i]);
    release_readback();
    release_gfx_of(&g_gfx_t);
    free(g_overlay_pixels);
    g_overlay_pixels = NULL;
    g_overlay_map = 0;
    g_overlay_family = -1;
}

/* Normally the game creates the screen's textures on the device it presents with. On some PCs
 * something else presents the picture with a device of its own (seen on a laptop with an RTX
 * 4060, 2026-12-16: the screen's textures waited on another device and were never read). Then
 * the screen is read and written on the device it belongs to, on the game's own thread, in its
 * telemetry frame end (on_game_frame): Present and the telemetry run on one thread (measured
 * 2026-12-17), and that context is the game's to use there. Never with Direct3D's multithread
 * protection: switching it on makes the context call other functions, and hooks other plugins
 * put on the usual ones (WestPlay finds its screen so) would no longer see the game's calls.
 * Called with g_lock held. Returns that other device, AddRef'd, or NULL for the usual case: a
 * screen found on the picture's device, or nothing found yet before a vehicle is in. Textures
 * waiting elsewhere before then may be an overlay's: they do not switch anything on. */
static ID3D11Device *choose_texture_device(void *dev_id)
{
    entry_t *target = NULL, *waiting = NULL;
    for (int i = 0; i < MAX_ENTRIES; i++) {
        entry_t *e = &g_entries[i];
        if (e->state == STATE_FREE || e->kind != KIND_SCREEN)
            continue;
        if (e->dev_id == dev_id) {
            if (e->state == STATE_TARGET)
                return NULL;
            continue;
        }
        if (e->state == STATE_TARGET && (!target || e->serial > target->serial))
            target = e;
        else if (e->state == STATE_PENDING && (!waiting || e->born_frame > waiting->born_frame))
            waiting = e;
    }
    entry_t *e = target ? target : g_have_truck ? waiting : NULL;
    if (!e)
        return NULL;
    ID3D11Device_AddRef(e->dev);
    return e->dev;
}

static int g_foreign; /* the screen's textures are on another device than the picture's */

/* Runs once per presented frame on the render thread, with g_lock held. */
static void pump(IDXGISwapChain *sc, ID3D11Device *dev, ID3D11DeviceContext *ctx, void *dev_id)
{
    static int foreign_logged;
    if (g_present_dev != dev_id) {
        g_present_dev = dev_id;
        logf_("game picture presented with device %p (feature level 0x%x, creation flags 0x%x)", dev_id,
              (unsigned)ID3D11Device_GetFeatureLevel(dev), ID3D11Device_GetCreationFlags(dev));
    }
    diag_tick();
    ID3D11Device *tdev = choose_texture_device(dev_id);
    if (!tdev) {
        if (g_foreign) {
            g_foreign = 0;
            release_foreign_resources();
            logf_("screen textures are on the picture's device again");
        }
        pump_textures(sc, dev, ctx, dev, ctx, 0);
        return;
    }
    if (!foreign_logged) {
        foreign_logged = 1;
        logf_("screen textures wait on another device (%p) than the picture's (%p): handled on the game's thread",
              device_identity(tdev), dev_id);
    }
    g_foreign = 1;
    /* Textures waiting on the picture's device are still read: should the game make its screen
     * there after all (a new device, say), the usual way takes over again. */
    for (int i = 0; i < MAX_ENTRIES; i++)
        if (g_entries[i].state == STATE_PENDING && g_entries[i].dev_id == dev_id)
            scan_pending(dev, ctx, &g_entries[i]);
    foreign_present(sc, dev, ctx);
    ID3D11Device_Release(tdev);
}

/* The telemetry's frame end, on the game's thread: the screen's work when it is on another
 * device than the picture's (see choose_texture_device). */
static void on_game_frame(void)
{
    if (!g_hooked || !g_locks_ready || !g_foreign || !g_present_dev)
        return;
    EnterCriticalSection(&g_lock);
    ID3D11Device *tdev = g_foreign ? choose_texture_device(g_present_dev) : NULL;
    if (tdev) {
        ID3D11DeviceContext *tctx = NULL;
        ID3D11Device_GetImmediateContext(tdev, &tctx);
        if (tctx) {
            g_frame_no++; /* the scans' clock, also when nothing presents meanwhile */
            pump_textures(NULL, NULL, NULL, tdev, tctx, 1);
            ID3D11DeviceContext_Release(tctx);
        }
        ID3D11Device_Release(tdev);
    }
    LeaveCriticalSection(&g_lock);
}

static HANDLE g_modules_thread;

static DWORD WINAPI modules_thread(LPVOID unused)
{
    log_other_modules();
    return 0;
}

static void on_present(IDXGISwapChain *sc)
{
    ID3D11Device *dev = NULL;
    if (FAILED(IDXGISwapChain_GetDevice(sc, &IID_ID3D11Device, (void **)&dev)) || !dev)
        return;
    if (!g_game_window) {
        DXGI_SWAP_CHAIN_DESC d;
        if (SUCCEEDED(IDXGISwapChain_GetDesc(sc, &d)))
            g_game_window = d.OutputWindow;
    }
    subclass_game_window();
    static int threads_logged;
    if (!threads_logged && g_game_thread) {
        threads_logged = 1;
        DWORD here = GetCurrentThreadId();
        logf_("threads: Present on %lu, the game's telemetry frames on %lu (%s)", here, g_game_thread,
              here == g_game_thread ? "the same" : "DIFFERENT");
    }
    ID3D11DeviceContext *ctx = NULL;
    ID3D11Device_GetImmediateContext(dev, &ctx);
    if (ctx) {
        void *dev_id = render_identity(dev);
        EnterCriticalSection(&g_lock);
        g_frame_no++;
        pump(sc, dev, ctx, dev_id);
        draw_notice(sc, dev, ctx);
        LeaveCriticalSection(&g_lock);
        ID3D11DeviceContext_Release(ctx);
        /* A module snapshot holds the loader lock for a moment: not on the render thread. */
        if (g_modules_wanted && !g_modules_thread && InterlockedExchange(&g_modules_wanted, 0))
            g_modules_thread = CreateThread(NULL, 0, modules_thread, NULL, 0, NULL);
    }
    ID3D11Device_Release(dev);
}

/* ------------------------------------------------------------------ Direct3D hooks */

typedef struct texture_check {
    int verdict, kind;
    int writable; /* create it DEFAULT instead of IMMUTABLE, so frames can be copied in */
} texture_check_t;

/* What CreateTexture2D and CreateTexture2D1 share: may the new texture be the screen or the map? */
static texture_check_t check_new_texture(ID3D11Device *dev, const D3D11_TEXTURE2D_DESC *desc,
                                         const D3D11_SUBRESOURCE_DATA *init, const char *via)
{
    texture_check_t c = {VERDICT_NO, KIND_SCREEN, 0};
    const uint8_t *px = init && init[0].pSysMem ? (const uint8_t *)init[0].pSysMem : NULL;
    if (is_screen_desc(desc)) {
        InterlockedIncrement(&g_diag_candidates);
        if (px) {
            c.verdict = pixels_have_marker(format_family(desc->Format), px, init[0].SysMemPitch, desc->Width,
                                           desc->Height)
                            ? VERDICT_YES
                            : VERDICT_NO;
            InterlockedIncrement(c.verdict == VERDICT_YES ? &g_diag_marked : &g_diag_unmarked);
        } else {
            InterlockedIncrement(&g_diag_empty);
            c.verdict = VERDICT_MAYBE; /* filled in later; checked by reading it back */
        }
        c.writable = c.verdict == VERDICT_YES && desc->Usage == D3D11_USAGE_IMMUTABLE;
        if (g_diag_cand_lines < g_diag_cand_allowed && InterlockedIncrement(&g_diag_cand_lines) <= g_diag_cand_allowed) {
            char data[64];
            if (px)
                snprintf(data, sizeof(data), "%s, top-left bytes %02x %02x %02x %02x",
                         c.verdict == VERDICT_YES ? "the marker" : "other pixels", px[0], px[1], px[2], px[3]);
            else
                snprintf(data, sizeof(data), "empty");
            void *id = device_identity(dev);
            logf_("screen-sized texture via %s: %ux%u, format %d, %u mips, usage %d, bind 0x%x, cpu 0x%x, misc 0x%x, "
                  "%s; device %p (%s, creation flags 0x%x), thread %lu",
                  via, desc->Width, desc->Height, (int)desc->Format, desc->MipLevels, (int)desc->Usage,
                  desc->BindFlags, desc->CPUAccessFlags, desc->MiscFlags, data, id, device_relation(id),
                  ID3D11Device_GetCreationFlags(dev), GetCurrentThreadId());
        }
    } else if (is_nav_desc(desc)) {
        c.verdict = VERDICT_MAYBE;
        c.kind = KIND_NAV;
    } else if (desc->Width == CABINPLAY_NAV_WIDTH && desc->Height == CABINPLAY_NAV_HEIGHT &&
               (desc->BindFlags & D3D11_BIND_RENDER_TARGET)) {
        /* Right size for the map but not a kind this plugin can read: worth knowing about. */
        static int reported;
        if (reported++ < 8)
            logf_("ignored a %ux%u render target: format %d, %u samples, bind flags 0x%x", desc->Width, desc->Height,
                  (int)desc->Format, desc->SampleDesc.Count, desc->BindFlags);
    }
    /* The marker where the search does not look (a smaller mip than it accepts, a format or
     * kind of texture it passes over): the screen did reach the game, but was not taken. */
    if (c.verdict == VERDICT_NO && px && desc->Width && desc->Height && format_family(desc->Format) != FAMILY_NONE &&
        !is_screen_desc(desc) &&
        pixels_have_marker(format_family(desc->Format), px, init[0].SysMemPitch, desc->Width, desc->Height)) {
        InterlockedIncrement(&g_diag_odd);
        if (InterlockedIncrement(&g_diag_odd_lines) <= DIAG_LINES_MAX)
            logf_("marker-coloured texture not taken (via %s): %ux%u, format %d, %u mips, usage %d, bind flags 0x%x, "
                  "array %u, samples %u",
                  via, desc->Width, desc->Height, (int)desc->Format, desc->MipLevels, (int)desc->Usage,
                  desc->BindFlags, desc->ArraySize, desc->SampleDesc.Count);
    }
    return c;
}

static HRESULT STDMETHODCALLTYPE hk_CreateTexture2D(ID3D11Device *dev, const D3D11_TEXTURE2D_DESC *desc,
                                                    const D3D11_SUBRESOURCE_DATA *init, ID3D11Texture2D **out)
{
    InterlockedIncrement(&g_diag_calls);
    texture_check_t c = {VERDICT_NO, KIND_SCREEN, 0};
    D3D11_TEXTURE2D_DESC patched;
    if (desc && out) {
        c = check_new_texture(dev, desc, init, "CreateTexture2D");
        if (c.writable) {
            patched = *desc;
            patched.Usage = D3D11_USAGE_DEFAULT;
            desc = &patched;
        }
    }
    HRESULT hr = o_CreateTexture2D(dev, desc, init, out);
    if (SUCCEEDED(hr) && c.verdict != VERDICT_NO && *out)
        track_texture(dev, *out, c.kind, c.verdict);
    return hr;
}

/* Direct3D 11.3's way to make a texture. Its description starts with the older one. */
static HRESULT STDMETHODCALLTYPE hk_CreateTexture2D1(ID3D11Device3 *dev, const D3D11_TEXTURE2D_DESC1 *desc,
                                                     const D3D11_SUBRESOURCE_DATA *init, ID3D11Texture2D1 **out)
{
    InterlockedIncrement(&g_diag_calls1);
    texture_check_t c = {VERDICT_NO, KIND_SCREEN, 0};
    D3D11_TEXTURE2D_DESC1 patched;
    if (desc && out) {
        D3D11_TEXTURE2D_DESC d;
        memcpy(&d, desc, sizeof(d));
        c = check_new_texture((ID3D11Device *)dev, &d, init, "CreateTexture2D1");
        if (c.writable) {
            patched = *desc;
            patched.Usage = D3D11_USAGE_DEFAULT;
            desc = &patched;
        }
    }
    HRESULT hr = o_CreateTexture2D1(dev, desc, init, out);
    if (SUCCEEDED(hr) && c.verdict != VERDICT_NO && *out)
        track_texture((ID3D11Device *)dev, (ID3D11Texture2D *)*out, c.kind, c.verdict);
    return hr;
}

static HRESULT STDMETHODCALLTYPE hk_Present(IDXGISwapChain *sc, UINT sync, UINT flags)
{
    if (!g_in_present && !(flags & DXGI_PRESENT_TEST)) {
        g_in_present = 1;
        on_present(sc);
        HRESULT hr = o_Present(sc, sync, flags);
        g_in_present = 0;
        return hr;
    }
    return o_Present(sc, sync, flags);
}

static HRESULT STDMETHODCALLTYPE hk_Present1(IDXGISwapChain1 *sc, UINT sync, UINT flags,
                                             const DXGI_PRESENT_PARAMETERS *params)
{
    if (!g_in_present && !(flags & DXGI_PRESENT_TEST)) {
        g_in_present = 1;
        on_present((IDXGISwapChain *)sc);
        HRESULT hr = o_Present1(sc, sync, flags, params);
        g_in_present = 0;
        return hr;
    }
    return o_Present1(sc, sync, flags, params);
}

/* The Direct3D runtime shares its method implementations between all devices and
 * swap chains, so their addresses can be taken from throwaway objects. */
static int install_d3d_hooks(void)
{
    WNDCLASSEXW wc;
    memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = g_module;
    wc.lpszClassName = L"CabinPlayProbe";
    RegisterClassExW(&wc);
    HWND wnd = CreateWindowExW(0, wc.lpszClassName, L"", WS_OVERLAPPED, 0, 0, 64, 64, NULL, NULL, g_module, NULL);

    DXGI_SWAP_CHAIN_DESC scd;
    memset(&scd, 0, sizeof(scd));
    scd.BufferCount = 1;
    scd.BufferDesc.Width = 64;
    scd.BufferDesc.Height = 64;
    scd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scd.OutputWindow = wnd;
    scd.SampleDesc.Count = 1;
    scd.Windowed = TRUE;

    ID3D11Device *dev = NULL;
    IDXGISwapChain *sc = NULL;
    HRESULT hr = E_FAIL;
    const D3D_DRIVER_TYPE drivers[] = {D3D_DRIVER_TYPE_HARDWARE, D3D_DRIVER_TYPE_WARP};
    for (int i = 0; i < 2 && FAILED(hr); i++)
        hr = D3D11CreateDeviceAndSwapChain(NULL, drivers[i], NULL, 0, NULL, 0, D3D11_SDK_VERSION, &scd, &sc, &dev,
                                           NULL, NULL);
    int ok = 0;
    if (SUCCEEDED(hr) && dev && sc) {
        IDXGISwapChain1 *sc1 = NULL;
        IDXGISwapChain_QueryInterface(sc, &IID_IDXGISwapChain1, (void **)&sc1);
        MH_STATUS a = MH_CreateHook((LPVOID)dev->lpVtbl->CreateTexture2D, (LPVOID)hk_CreateTexture2D,
                                    (LPVOID *)&o_CreateTexture2D);
        MH_STATUS b = MH_CreateHook((LPVOID)sc->lpVtbl->Present, (LPVOID)hk_Present, (LPVOID *)&o_Present);
        MH_STATUS c = MH_OK;
        if (sc1)
            c = MH_CreateHook((LPVOID)sc1->lpVtbl->Present1, (LPVOID)hk_Present1, (LPVOID *)&o_Present1);
        /* Not every Windows has Direct3D 11.3; without it the game cannot use it either. */
        ID3D11Device3 *dev3 = NULL;
        int t1 = -1;
        if (SUCCEEDED(ID3D11Device_QueryInterface(dev, &IID_ID3D11Device3_, (void **)&dev3)) && dev3) {
            if ((void *)dev3->lpVtbl->CreateTexture2D1 != (void *)dev->lpVtbl->CreateTexture2D)
                t1 = (int)MH_CreateHook((LPVOID)dev3->lpVtbl->CreateTexture2D1, (LPVOID)hk_CreateTexture2D1,
                                        (LPVOID *)&o_CreateTexture2D1);
            ID3D11Device3_Release(dev3);
        }
        logf_("hooks: CreateTexture2D=%d CreateTexture2D1=%d Present=%d Present1=%d", (int)a, t1, (int)b, (int)c);
        ok = a == MH_OK && b == MH_OK;
        if (sc1)
            IDXGISwapChain1_Release(sc1);
    } else {
        logf_("could not create the probe device (hr=0x%08lx)", (unsigned long)hr);
    }
    if (sc)
        IDXGISwapChain_Release(sc);
    if (dev)
        ID3D11Device_Release(dev);
    if (wnd)
        DestroyWindow(wnd);
    UnregisterClassW(wc.lpszClassName, g_module);
    return ok;
}

/* The game reads keyboard and mouse through DirectInput 8. Its device methods are shared
 * by all devices too; the ANSI and Unicode interfaces may or may not share them. */
static void install_input_hooks(void)
{
    typedef HRESULT(WINAPI *create_fn)(HINSTANCE, DWORD, REFIID, LPVOID *, LPUNKNOWN);
    HMODULE lib = LoadLibraryW(L"dinput8.dll");
    create_fn create = lib ? (create_fn)(void *)GetProcAddress(lib, "DirectInput8Create") : NULL;
    if (!create) {
        logf_("DirectInput is not available: control mode is disabled");
        return;
    }
    void *state_fn[2] = {NULL, NULL}, *data_fn[2] = {NULL, NULL};

    IDirectInput8W *diw = NULL;
    if (SUCCEEDED(create(g_module, DIRECTINPUT_VERSION, &IID_IDirectInput8W, (LPVOID *)&diw, NULL)) && diw) {
        IDirectInputDevice8W *dev = NULL;
        if (SUCCEEDED(IDirectInput8_CreateDevice(diw, &GUID_SysKeyboard, &dev, NULL)) && dev) {
            state_fn[0] = (void *)dev->lpVtbl->GetDeviceState;
            data_fn[0] = (void *)dev->lpVtbl->GetDeviceData;
            IDirectInputDevice8_Release(dev);
        }
        IDirectInput8_Release(diw);
    }
    IDirectInput8A *dia = NULL;
    if (SUCCEEDED(create(g_module, DIRECTINPUT_VERSION, &IID_IDirectInput8A, (LPVOID *)&dia, NULL)) && dia) {
        IDirectInputDevice8A *dev = NULL;
        if (SUCCEEDED(IDirectInput8_CreateDevice(dia, &GUID_SysKeyboard, &dev, NULL)) && dev) {
            state_fn[1] = (void *)dev->lpVtbl->GetDeviceState;
            data_fn[1] = (void *)dev->lpVtbl->GetDeviceData;
            IDirectInputDevice8_Release(dev);
        }
        IDirectInput8_Release(dia);
    }
    if (state_fn[1] == state_fn[0]) state_fn[1] = NULL;
    if (data_fn[1] == data_fn[0]) data_fn[1] = NULL;

    static const LPVOID state_detours[2] = {(LPVOID)hk_di_state0, (LPVOID)hk_di_state1};
    static const LPVOID data_detours[2] = {(LPVOID)hk_di_data0, (LPVOID)hk_di_data1};
    int hooked = 0;
    for (int i = 0; i < 2; i++) {
        if (state_fn[i] && MH_CreateHook(state_fn[i], state_detours[i], (LPVOID *)&o_di_state[i]) == MH_OK)
            hooked++;
        if (data_fn[i] && MH_CreateHook(data_fn[i], data_detours[i], (LPVOID *)&o_di_data[i]) == MH_OK)
            hooked++;
    }
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    if (user32) {
        void *async = (void *)GetProcAddress(user32, "GetAsyncKeyState"), *state = (void *)GetProcAddress(user32, "GetKeyState");
        if (async && MH_CreateHook(async, (LPVOID)hk_GetAsyncKeyState, (LPVOID *)&o_GetAsyncKeyState) == MH_OK)
            hooked++;
        if (state && MH_CreateHook(state, (LPVOID)hk_GetKeyState, (LPVOID *)&o_GetKeyState) == MH_OK)
            hooked++;
        void *raw_data = (void *)GetProcAddress(user32, "GetRawInputData");
        void *raw_buffer = (void *)GetProcAddress(user32, "GetRawInputBuffer");
        void *physical = (void *)GetProcAddress(user32, "GetPhysicalCursorPos");
        void *info = (void *)GetProcAddress(user32, "GetCursorInfo");
        if (raw_data && MH_CreateHook(raw_data, (LPVOID)hk_GetRawInputData, (LPVOID *)&o_GetRawInputData) == MH_OK)
            hooked++;
        if (raw_buffer && MH_CreateHook(raw_buffer, (LPVOID)hk_GetRawInputBuffer, (LPVOID *)&o_GetRawInputBuffer) == MH_OK)
            hooked++;
        if (physical && MH_CreateHook(physical, (LPVOID)hk_GetPhysicalCursorPos, (LPVOID *)&o_GetPhysicalCursorPos) == MH_OK)
            hooked++;
        if (info && MH_CreateHook(info, (LPVOID)hk_GetCursorInfo, (LPVOID *)&o_GetCursorInfo) == MH_OK)
            hooked++;
        void *get = (void *)GetProcAddress(user32, "GetCursorPos"), *set = (void *)GetProcAddress(user32, "SetCursorPos");
        if (get && MH_CreateHook(get, (LPVOID)hk_GetCursorPos, (LPVOID *)&o_GetCursorPos) == MH_OK)
            hooked++;
        if (set && MH_CreateHook(set, (LPVOID)hk_SetCursorPos, (LPVOID *)&o_SetCursorPos) == MH_OK)
            hooked++;
    }
    logf_("input hooks: %d installed, control with the %s", hooked, g_cfg_control_mouse ? "mouse" : "keyboard");

}

/* ------------------------------------------------------------------ SCS telemetry */

typedef struct scs_value {
    uint32_t type;
    uint32_t padding;
    union {
        uint8_t b;
        int32_t s32;
        uint32_t u32;
        uint64_t u64;
        float f;
        double d;
        const char *s;
        uint8_t raw[40];
    } v;
} scs_value_t; /* 48 bytes, as in scssdk_value.h */

typedef struct scs_named_value {
    const char *name;
    uint32_t index;
    uint32_t padding;
    scs_value_t value;
} scs_named_value_t; /* 64 bytes */

typedef struct scs_configuration {
    const char *id;
    const scs_named_value_t *attributes; /* ends with a NULL name */
} scs_configuration_t;

typedef void(__stdcall *scs_event_cb)(uint32_t event, const void *info, void *context);
typedef void(__stdcall *scs_channel_cb)(const char *name, uint32_t index, const scs_value_t *value, void *context);

typedef struct scs_telemetry_init_params {
    const char *game_name;
    const char *game_id;
    uint32_t game_version;
    uint32_t padding;
    void(__stdcall *log)(int32_t type, const char *message);
    int32_t(__stdcall *register_for_event)(uint32_t event, scs_event_cb callback, void *context);
    int32_t(__stdcall *unregister_from_event)(uint32_t event);
    int32_t(__stdcall *register_for_channel)(const char *name, uint32_t index, uint32_t type, uint32_t flags,
                                             scs_channel_cb callback, void *context);
    int32_t(__stdcall *unregister_from_channel)(const char *name, uint32_t index, uint32_t type);
} scs_telemetry_init_params_t; /* 64 bytes: scs_telemetry_init_params_v100_t */

enum { SCS_EVENT_FRAME_END = 2, SCS_EVENT_PAUSED = 3, SCS_EVENT_STARTED = 4, SCS_EVENT_CONFIGURATION = 5 };
enum { SCS_TYPE_BOOL = 1, SCS_TYPE_S32 = 2, SCS_TYPE_U32 = 3, SCS_TYPE_U64 = 4, SCS_TYPE_FLOAT = 5, SCS_TYPE_DOUBLE = 6,
       SCS_TYPE_DPLACEMENT = 11, SCS_TYPE_STRING = 12 };
enum { SCS_CHANNEL_ON_CHANGE = 0, SCS_CHANNEL_EACH_FRAME = 1 };

static void __stdcall on_scs_event(uint32_t event, const void *info, void *context)
{
    (void)info;
    (void)context;
    if (event == SCS_EVENT_FRAME_END) {
        g_game_thread = GetCurrentThreadId();
        InterlockedIncrement(&g_game_frames);
        on_game_frame();
        return;
    }
    if (event == SCS_EVENT_PAUSED)
        g_paused = 1;
    else if (event == SCS_EVENT_STARTED)
        g_paused = 0;
}

static void __stdcall on_scs_bool(const char *name, uint32_t index, const scs_value_t *value, void *context)
{
    (void)name;
    (void)index;
    if (value && value->type == SCS_TYPE_BOOL)
        *(volatile int *)context = value->v.b != 0;
}

static void __stdcall on_scs_float(const char *name, uint32_t index, const scs_value_t *value, void *context)
{
    (void)name;
    (void)index;
    if (value && value->type == SCS_TYPE_FLOAT)
        *(volatile float *)context = value->v.f;
}

/* truck.world.placement: the position comes first, three doubles (x, y, z). */
static void __stdcall on_scs_placement(const char *name, uint32_t index, const scs_value_t *value, void *context)
{
    (void)name;
    (void)index;
    (void)context;
    if (!value || value->type != SCS_TYPE_DPLACEMENT)
        return;
    const double *p = (const double *)value->v.raw;
    g_position[0] = p[0];
    g_position[1] = p[1];
    g_position[2] = p[2];
    g_placed = 1;
}

static void __stdcall on_scs_u32(const char *name, uint32_t index, const scs_value_t *value, void *context)
{
    (void)name;
    (void)index;
    if (value && value->type == SCS_TYPE_U32)
        *(volatile uint32_t *)context = value->v.u32;
}

/* Copies a game string, never cutting a character in half. */
static void copy_text(char *dst, size_t capacity, const scs_value_t *value)
{
    const char *src = value && value->type == SCS_TYPE_STRING ? value->v.s : NULL;
    size_t n = src ? strlen(src) : 0;
    if (n >= capacity) {
        n = capacity - 1;
        while (n > 0 && ((unsigned char)src[n] & 0xC0) == 0x80)
            n--;
    }
    if (n)
        memcpy(dst, src, n);
    dst[n] = 0;
}

static double value_number(const scs_value_t *value)
{
    switch (value->type) {
    case SCS_TYPE_BOOL: return value->v.b;
    case SCS_TYPE_S32: return value->v.s32;
    case SCS_TYPE_U32: return value->v.u32;
    case SCS_TYPE_U64: return (double)value->v.u64;
    case SCS_TYPE_FLOAT: return value->v.f;
    case SCS_TYPE_DOUBLE: return value->v.d;
    default: return 0;
    }
}

/* The truck, the first trailer and the job, each sent whole whenever it changes; an empty
 * one means there is none (no trailer, no job). */
static void __stdcall on_scs_configuration(uint32_t event, const void *info, void *context)
{
    (void)event;
    (void)context;
    const scs_configuration_t *c = (const scs_configuration_t *)info;
    if (!c || !c->id)
        return;
    int truck = !strcmp(c->id, "truck");
    int trailer = !strcmp(c->id, "trailer") || !strcmp(c->id, "trailer.0");
    int job = !strcmp(c->id, "job");
    if (!truck && !trailer && !job)
        return;
    EnterCriticalSection(&g_vehicle_lock);
    cabinplay_vehicle_t *v = &g_vehicle;
    if (truck) {
        v->truck_brand[0] = v->truck_name[0] = v->truck_plate[0] = 0;
        v->fuel_capacity_l = v->adblue_capacity_l = 0;
    } else if (trailer) {
        v->trailer_name[0] = v->trailer_plate[0] = 0;
    } else {
        v->cargo[0] = v->source_city[0] = v->source_company[0] = 0;
        v->destination_city[0] = v->destination_company[0] = v->job_market[0] = 0;
        v->source_city_id[0] = v->destination_city_id[0] = 0;
        v->cargo_mass_kg = 0;
        v->delivery_time_min = v->planned_distance_km = 0;
        v->income = 0;
        g_job_loaded = g_job_special = 0;
    }
    int any = 0;
    char vehicle_id[64] = "";
    for (const scs_named_value_t *a = c->attributes; a && a->name; a++) {
        const char *n = a->name;
        const scs_value_t *x = &a->value;
        any = 1;
        if (truck) {
            if (!strcmp(n, "brand")) copy_text(v->truck_brand, sizeof(v->truck_brand), x);
            else if (!strcmp(n, "name")) copy_text(v->truck_name, sizeof(v->truck_name), x);
            else if (!strcmp(n, "license.plate")) copy_text(v->truck_plate, sizeof(v->truck_plate), x);
            else if (!strcmp(n, "fuel.capacity")) v->fuel_capacity_l = (float)value_number(x);
            else if (!strcmp(n, "adblue.capacity")) v->adblue_capacity_l = (float)value_number(x);
            else if (!strcmp(n, "id")) copy_text(vehicle_id, sizeof(vehicle_id), x);
        } else if (trailer) {
            if (!strcmp(n, "name")) copy_text(v->trailer_name, sizeof(v->trailer_name), x);
            else if (!strcmp(n, "license.plate")) copy_text(v->trailer_plate, sizeof(v->trailer_plate), x);
        } else {
            if (!strcmp(n, "cargo")) copy_text(v->cargo, sizeof(v->cargo), x);
            else if (!strcmp(n, "cargo.mass")) v->cargo_mass_kg = (float)value_number(x);
            else if (!strcmp(n, "source.city")) copy_text(v->source_city, sizeof(v->source_city), x);
            else if (!strcmp(n, "source.city.id")) copy_text(v->source_city_id, sizeof(v->source_city_id), x);
            else if (!strcmp(n, "destination.city.id"))
                copy_text(v->destination_city_id, sizeof(v->destination_city_id), x);
            else if (!strcmp(n, "source.company")) copy_text(v->source_company, sizeof(v->source_company), x);
            else if (!strcmp(n, "destination.city")) copy_text(v->destination_city, sizeof(v->destination_city), x);
            else if (!strcmp(n, "destination.company"))
                copy_text(v->destination_company, sizeof(v->destination_company), x);
            else if (!strcmp(n, "job.market")) copy_text(v->job_market, sizeof(v->job_market), x);
            else if (!strcmp(n, "income")) v->income = (uint64_t)value_number(x);
            else if (!strcmp(n, "delivery.time")) v->delivery_time_min = (uint32_t)value_number(x);
            else if (!strcmp(n, "planned_distance.km")) v->planned_distance_km = (uint32_t)value_number(x);
            else if (!strcmp(n, "is.cargo.loaded")) g_job_loaded = value_number(x) != 0;
            else if (!strcmp(n, "special.transport")) g_job_special = value_number(x) != 0;
        }
    }
    if (truck && any) {
        /* The game reports a bus as a truck; its id names the model (e.g. man.lions_24). */
        static const char *const buses[] = { "lions_24", "touring_23", "9700_23" };
        int bus = 0;
        for (size_t i = 0; i < sizeof(buses) / sizeof(buses[0]); i++)
            if (strstr(vehicle_id, buses[i])) bus = 1;
        if (bus != g_is_bus || !g_have_truck) {
            logf_("vehicle: %s (%s)", vehicle_id[0] ? vehicle_id : "no id", bus ? "bus" : "truck");
            g_diag_due = GetTickCount64() + 30000; /* its cabin's textures load meanwhile */
            /* a few more candidate lines for its cabin, within the cap for the whole run */
            LONG allowed = g_diag_cand_lines + DIAG_CANDIDATE_LINES_PER_VEHICLE;
            if (allowed > g_diag_cand_allowed)
                g_diag_cand_allowed = allowed < DIAG_CANDIDATE_LINES_TOTAL ? allowed : DIAG_CANDIDATE_LINES_TOTAL;
        }
        g_is_bus = bus;
    }
    if (truck)
        g_have_truck = any;
    else if (trailer)
        g_have_trailer = any;
    else
        g_have_job = any;
    LeaveCriticalSection(&g_vehicle_lock);
}

/* Channels of the truck and its first trailer, for the app's truck page. Those that do
 * not exist in this game version are simply not registered. */
static void register_vehicle_channels(const scs_telemetry_init_params_t *p)
{
    const uint32_t none = 0xFFFFFFFFu;
    static const struct { const char *name; size_t offset; } floats[] = {
        {"truck.fuel.amount", offsetof(cabinplay_vehicle_t, fuel_l)},
        {"truck.fuel.range", offsetof(cabinplay_vehicle_t, fuel_range_km)},
        {"truck.fuel.consumption.average", offsetof(cabinplay_vehicle_t, fuel_average_l_per_km)},
        {"truck.adblue", offsetof(cabinplay_vehicle_t, adblue_l)},
        {"truck.odometer", offsetof(cabinplay_vehicle_t, odometer_km)},
        {"truck.oil.temperature", offsetof(cabinplay_vehicle_t, oil_temperature_c)},
        {"truck.water.temperature", offsetof(cabinplay_vehicle_t, water_temperature_c)},
        {"truck.battery.voltage", offsetof(cabinplay_vehicle_t, battery_voltage)},
        {"truck.wear.engine", offsetof(cabinplay_vehicle_t, wear_engine)},
        {"truck.wear.transmission", offsetof(cabinplay_vehicle_t, wear_transmission)},
        {"truck.wear.cabin", offsetof(cabinplay_vehicle_t, wear_cabin)},
        {"truck.wear.chassis", offsetof(cabinplay_vehicle_t, wear_chassis)},
        {"truck.wear.wheels", offsetof(cabinplay_vehicle_t, wear_wheels)},
        /* the first trailer, under its old name and the newer numbered one */
        {"trailer.wear.chassis", offsetof(cabinplay_vehicle_t, trailer_wear_chassis)},
        {"trailer.0.wear.chassis", offsetof(cabinplay_vehicle_t, trailer_wear_chassis)},
        {"trailer.wear.wheels", offsetof(cabinplay_vehicle_t, trailer_wear_wheels)},
        {"trailer.0.wear.wheels", offsetof(cabinplay_vehicle_t, trailer_wear_wheels)},
        {"trailer.wear.body", offsetof(cabinplay_vehicle_t, trailer_wear_body)},
        {"trailer.0.wear.body", offsetof(cabinplay_vehicle_t, trailer_wear_body)},
        {"trailer.cargo.damage", offsetof(cabinplay_vehicle_t, cargo_damage)},
        {"trailer.0.cargo.damage", offsetof(cabinplay_vehicle_t, cargo_damage)},
    };
    for (size_t i = 0; i < sizeof(floats) / sizeof(floats[0]); i++)
        p->register_for_channel(floats[i].name, none, SCS_TYPE_FLOAT, SCS_CHANNEL_ON_CHANGE, on_scs_float,
                                (void *)((uint8_t *)&g_vehicle + floats[i].offset));
    p->register_for_channel("truck.engine.enabled", none, SCS_TYPE_BOOL, SCS_CHANNEL_ON_CHANGE, on_scs_bool,
                            (void *)&g_engine_on);
    p->register_for_channel("truck.brake.parking", none, SCS_TYPE_BOOL, SCS_CHANNEL_ON_CHANGE, on_scs_bool,
                            (void *)&g_parking_brake);
    p->register_for_channel("trailer.connected", none, SCS_TYPE_BOOL, SCS_CHANNEL_ON_CHANGE, on_scs_bool,
                            (void *)&g_trailer_coupled);
    p->register_for_channel("trailer.0.connected", none, SCS_TYPE_BOOL, SCS_CHANNEL_ON_CHANGE, on_scs_bool,
                            (void *)&g_trailer_coupled);
    /* the day / night look of the screen, and the place the weather card is about */
    p->register_for_channel("truck.light.beam.low", none, SCS_TYPE_BOOL, SCS_CHANNEL_ON_CHANGE, on_scs_bool,
                            (void *)&g_low_beam);
    if (p->register_for_channel("truck.world.placement", none, SCS_TYPE_DPLACEMENT, SCS_CHANNEL_ON_CHANGE,
                                on_scs_placement, NULL) != 0)
        logf_("telemetry: no truck position, the weather card shows the job's cities only");
    if (p->register_for_event(SCS_EVENT_CONFIGURATION, on_scs_configuration, NULL) != 0)
        logf_("telemetry: no configuration events, truck and job details are unavailable");
}

static void register_telemetry(const scs_telemetry_init_params_t *p)
{
    if (!p || !p->register_for_event || !p->register_for_channel)
        return;
    const uint32_t none = 0xFFFFFFFFu; /* SCS_U32_NIL: not an array channel */
    /* the game's frames, and on which thread they run (logged once, see on_present) */
    p->register_for_event(SCS_EVENT_FRAME_END, on_scs_event, NULL);
    int ok = p->register_for_event(SCS_EVENT_PAUSED, on_scs_event, NULL) == 0 &&
             p->register_for_event(SCS_EVENT_STARTED, on_scs_event, NULL) == 0 &&
             p->register_for_channel("truck.electric.enabled", none, SCS_TYPE_BOOL, SCS_CHANNEL_EACH_FRAME, on_scs_bool,
                                     (void *)&g_electric) == 0;
    p->register_for_channel("truck.speed", none, SCS_TYPE_FLOAT, SCS_CHANNEL_EACH_FRAME, on_scs_float, (void *)&g_speed_ms);
    p->register_for_channel("truck.navigation.speed.limit", none, SCS_TYPE_FLOAT, SCS_CHANNEL_EACH_FRAME, on_scs_float,
                            (void *)&g_limit_ms);
    p->register_for_channel("truck.navigation.distance", none, SCS_TYPE_FLOAT, SCS_CHANNEL_EACH_FRAME, on_scs_float,
                            (void *)&g_nav_distance);
    p->register_for_channel("truck.navigation.time", none, SCS_TYPE_FLOAT, SCS_CHANNEL_EACH_FRAME, on_scs_float,
                            (void *)&g_nav_time);
    p->register_for_channel("game.time", none, SCS_TYPE_U32, SCS_CHANNEL_EACH_FRAME, on_scs_u32, (void *)&g_game_time);
    register_vehicle_channels(p);
    g_paused = 1; /* the game starts in its menus */
    g_telemetry_ok = ok;
    logf_("telemetry: %s", ok ? "registered" : "not available, ignition and pause are ignored");
}

/* Starts the companion app in the background so the player never has to. The app closes
 * itself when the game goes away. "asked" is the player pressing the control key, which
 * starts the app even with autostart off. Returns nonzero if the app is being started. */
static int start_companion(int asked)
{
    static ULONGLONG started_ms;
    wchar_t ns[4];
    if ((!asked && !g_cfg_autostart) || GetEnvironmentVariableW(L"CABINPLAY_TEST_NAMESPACE", ns, 4))
        return 0;
    HANDLE running = OpenMutexW(SYNCHRONIZE, FALSE, L"Local\\CabinPlayApp");
    if (running) {
        CloseHandle(running);
        if (!asked)
            logf_("companion app is already running");
        return 0;
    }
    /* The app takes a moment to come up: a second press must not start another one. */
    if (started_ms && GetTickCount64() - started_ms < 10000)
        return 1;
    if (!g_cfg_app_path[0]) {
        /* Installed by hand: the app notes where it is every time it runs. */
        DWORD bytes = sizeof(g_cfg_app_path);
        if (RegGetValueW(HKEY_CURRENT_USER, REGISTRY_KEY, L"AppPath", RRF_RT_REG_SZ, NULL, g_cfg_app_path, &bytes) !=
            ERROR_SUCCESS)
            g_cfg_app_path[0] = 0;
    }
    if (!g_cfg_app_path[0]) {
        logf_("the companion app's location is not known yet: start CabinPlay once by hand");
        return 0;
    }
    wchar_t command[MAX_PATH + 32], folder[MAX_PATH];
    _snwprintf(command, MAX_PATH + 32, L"\"%ls\" --background", g_cfg_app_path);
    command[MAX_PATH + 31] = 0;
    wcsncpy(folder, g_cfg_app_path, MAX_PATH);
    folder[MAX_PATH - 1] = 0;
    wchar_t *slash = wcsrchr(folder, L'\\');
    if (slash)
        *slash = 0;

    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof(si));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_SHOWNOACTIVATE; /* must not take focus from the game */
    if (CreateProcessW(NULL, command, NULL, NULL, FALSE, 0, NULL, slash ? folder : NULL, &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        started_ms = GetTickCount64();
        logf_(asked ? "started the companion app again" : "started the companion app");
        return 1;
    }
    logf_("could not start the companion app (error %lu): %ls", GetLastError(), g_cfg_app_path);
    return 0;
}

/* ------------------------------------------------------------------ SCS SDK entry points */

static void init_locks(void)
{
    if (g_locks_ready)
        return;
    InitializeCriticalSection(&g_lock);
    InitializeCriticalSection(&g_input_lock);
    InitializeCriticalSection(&g_chord_lock);
    InitializeCriticalSection(&g_vehicle_lock);
    g_locks_ready = 1;
}

__declspec(dllexport) int32_t scs_telemetry_init(uint32_t version, const scs_telemetry_init_params_t *params)
{
    (void)version;
    if (g_hooked)
        return 0;
    init_locks();
    open_log_and_config();
    logf_("CabinPlay plugin starting (game: %s)", params && params->game_id ? params->game_id : "?");
    g_is_ats = params && params->game_id && !strcmp(params->game_id, "ats");

    const char *status = "[cabinplay] plugin active";
    if (!g_cfg_enabled) {
        status = "[cabinplay] disabled in cabinplay.ini";
    } else {
        if (!g_frame)
            g_frame = (uint8_t *)VirtualAlloc(NULL, CABINPLAY_FRAME_BYTES * 3, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        if (!g_frame) {
            status = "[cabinplay] out of memory, plugin inactive";
        } else {
            g_frame_rgba = g_frame + CABINPLAY_FRAME_BYTES;
            g_black = g_frame_rgba + CABINPLAY_FRAME_BYTES;
            for (size_t i = 3; i < CABINPLAY_FRAME_BYTES; i += 4)
                g_black[i] = 0xFF;
            if (MH_Initialize() == MH_OK && install_d3d_hooks()) {
                build_key_table();
                install_input_hooks();
                open_state_mapping();
                register_telemetry(params);
                start_companion(0);
                logf_("pause control: %s", g_semantic_registered ? "input API" : "pause key only");
                if (MH_EnableHook(MH_ALL_HOOKS) == MH_OK)
                    g_hooked = 1;
            }
            if (!g_hooked)
                status = "[cabinplay] could not hook Direct3D 11, plugin inactive";
        }
    }
    logf_("%s", status);
    if (params && params->log)
        params->log(0, status);
    return 0; /* SCS_RESULT_ok: never block the game from starting */
}

__declspec(dllexport) void scs_telemetry_shutdown(void)
{
    if (g_hooked) {
        diag_summary("game closing");
        if (g_modules_thread) {
            WaitForSingleObject(g_modules_thread, 3000);
            CloseHandle(g_modules_thread);
            g_modules_thread = NULL;
        }
        if (!g_modules_logged)
            log_other_modules();
        set_control(0);
        unsubclass_game_window();
        MH_DisableHook(MH_ALL_HOOKS);
        MH_Uninitialize();
        g_hooked = 0;
        o_GetCursorPos = NULL;
        o_GetAsyncKeyState = NULL;
        o_GetKeyState = NULL;
        o_GetRawInputData = NULL;
        o_GetRawInputBuffer = NULL;
        o_GetPhysicalCursorPos = NULL;
        o_GetCursorInfo = NULL;
        g_pause_want = -1;
        g_we_paused = 0;
        g_resume_on_exit = 0;
        o_SetCursorPos = NULL;
        memset(o_di_state, 0, sizeof(o_di_state));
        memset(o_di_data, 0, sizeof(o_di_data));
        EnterCriticalSection(&g_lock);
        for (int i = 0; i < MAX_ENTRIES; i++)
            if (g_entries[i].state != STATE_FREE)
                release_entry(&g_entries[i]);
        for (int i = 0; i < FAMILY_COUNT; i++)
            release_video(&g_video[i]);
        release_foreign_resources();
        g_foreign = 0;
        release_gfx();
        LeaveCriticalSection(&g_lock);
    }
    if (g_notice) {
        UnmapViewOfFile(g_notice);
        CloseHandle(g_notice_mapping);
        g_notice = NULL;
        g_notice_mapping = NULL;
    }
    g_last_notice_try = 0;
    g_notice_shown = 0;
    if (g_shared) {
        UnmapViewOfFile(g_shared);
        CloseHandle(g_mapping);
        g_shared = NULL;
        g_mapping = NULL;
    }
    if (g_state) {
        g_state->heartbeat_ms = 0; /* tells the app the game is gone */
        UnmapViewOfFile(g_state);
        CloseHandle(g_state_mapping);
        g_state = NULL;
        g_state_mapping = NULL;
    }
    g_telemetry_ok = 0;
    g_last_map_try = 0;
    g_last_sequence = -1;
    g_have_frame = 0;
    g_screen_off_applied = 0;
    logf_("plugin stopped");
    if (g_log) {
        fclose(g_log);
        g_log = NULL;
    }
}

/* The input API. Registers a "semantical" device: its inputs are tied to the game's own
 * controls by name, with nothing for the player to bind. The one input, "pause", is how
 * control mode pauses and resumes the game. */

typedef struct scs_input_device_input {
    const char *name;
    const char *display_name;
    uint32_t value_type;
    uint32_t padding;
} scs_input_device_input_t; /* 24 bytes */

typedef struct scs_input_device {
    const char *name;
    const char *display_name;
    uint32_t type;
    uint32_t input_count;
    const scs_input_device_input_t *inputs;
    void *callback_context;
    void(__stdcall *input_active_callback)(uint8_t active, void *context);
    int32_t(__stdcall *input_event_callback)(scs_input_event_t *event, uint32_t flags, void *context);
} scs_input_device_t; /* 56 bytes */

typedef struct scs_input_init_params {
    const char *game_name;
    const char *game_id;
    uint32_t game_version;
    uint32_t padding;
    void(__stdcall *log)(int32_t type, const char *message);
    int32_t(__stdcall *register_device)(const scs_input_device_t *device);
} scs_input_init_params_t; /* 40 bytes: scs_input_init_params_v100_t */

__declspec(dllexport) int32_t scs_input_init(uint32_t version, const scs_input_init_params_t *params)
{
    (void)version;
    init_locks();
    static const scs_input_device_input_t inputs[] = {{"pause", "Pause", SCS_TYPE_BOOL, 0}};
    scs_input_device_t device;
    memset(&device, 0, sizeof(device));
    device.name = "cabinplay";
    device.display_name = "CabinPlay";
    device.type = 2; /* SCS_INPUT_DEVICE_TYPE_semantical */
    device.input_count = 1;
    device.inputs = inputs;
    device.input_active_callback = on_semantic_active;
    device.input_event_callback = on_semantic_event;
    g_semantic_registered = params && params->register_device && params->register_device(&device) == 0;
    g_semantic_active = 0;
    logf_("input API: pause control %s", g_semantic_registered ? "registered" : "not available");
    return 0; /* SCS_RESULT_ok either way: the key press remains as a fallback */
}

__declspec(dllexport) void scs_input_shutdown(void)
{
    g_semantic_registered = 0;
    g_semantic_active = 0;
}

/* Test aid for plugin/test_host.c: switches control mode without the keyboard. */
__declspec(dllexport) void cabinplay_debug_control(int on)
{
    set_control(on);
}

/* Test aid: reads keys from the test instead of the physical keyboard (NULL: the keyboard). */
__declspec(dllexport) void cabinplay_debug_key_source(key_source_fn source)
{
    g_key_source = source;
}

BOOL WINAPI DllMain(HINSTANCE module, DWORD reason, LPVOID reserved)
{
    (void)reserved;
    if (reason == DLL_PROCESS_ATTACH) {
        g_module = module;
        DisableThreadLibraryCalls(module);
    }
    return TRUE;
}
