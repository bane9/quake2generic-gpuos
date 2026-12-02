/* Quake2 software-renderer port for GPUOS (ring 0, post-RM framebuffer).
 *
 * Mirrors port_soft_sosofb.c, but the framebuffer is the GPU console framebuffer
 * GPUOS sets up after RM init (gpuos_gfx), and input comes from the GPUOS input
 * HAL (keyboard + mouse over UEFI). The host resolution is read from the active
 * framebuffer and forwarded to the engine, so it renders at native size.
 */
#include "ref_soft/r_local.h"
#include "client/keys.h"
#include "quake2.h"

#include <stdint.h>
#include <string.h>
#include <stdlib.h>

/* ---- GPUOS runtime hooks -------------------------------------------------- */
/* Active console framebuffer: phys base, dims, depth(bits), pitch(bytes), size. */
extern int gpuos_gfx_get_fb(unsigned long long *phys, unsigned *w, unsigned *h, unsigned *depth,
                            unsigned *pitch_bytes, unsigned long long *size);
extern unsigned long long gpuos_time_ns(void);
extern void gpuos_console_puts(const char *s);
/* Input HAL (GPUOS implements over UEFI). poll_key returns 1 if an event was
 * dequeued (scancode + down flag); poll_mouse returns relative motion+buttons. */
extern int gpuos_poll_key(int *unicode, int *scan, int *down);
extern void gpuos_poll_mouse(int *dx, int *dy, int *buttons);

typedef struct
{
    uint8_t r, g, b, a;
} Color;
static Color colors[256];

static volatile uint32_t *FrameBuffer = 0;
static unsigned fb_w = 0, fb_h = 0, fb_pitch_px = 0;

static int _width = 640, _height = 480;
static int _scale = 1; /* integer upscale factor from render buffer -> framebuffer */
static char *s_ScreenMemory = 0;

/* The software renderer (ref_soft) has compile-time buffer limits (MAXWIDTH 1600,
 * MAXHEIGHT 1200, MAXSPANS 3000); scanline/column-indexed arrays overflow and
 * corrupt adjacent globals above them. Cap the internal render resolution well
 * under those limits and integer-scale the result up to the native framebuffer.
 * Native 4K (3840x2160) -> 1280x720 at 3x. Keeps the renderer in-bounds and is
 * far more playable than scanning 8.3M pixels/frame in software. */
#define RENDER_MAX_W 1360
#define RENDER_MAX_H 1040

static int _old_mouse_buttonstate = 0;

/* ---- video --------------------------------------------------------------- */
static void setupWindow(void)
{
    if (s_ScreenMemory)
        free(s_ScreenMemory);
    s_ScreenMemory = malloc((size_t)_width * _height);
    vid.rowbytes = _width;
    vid.buffer = (pixel_t *)s_ScreenMemory;
}

int SWimp_Init(void *hInstance, void *wndProc)
{
    (void)hInstance;
    (void)wndProc;
    unsigned long long phys = 0, size = 0;
    unsigned depth = 0, pitchb = 0;
    if (gpuos_gfx_get_fb(&phys, &fb_w, &fb_h, &depth, &pitchb, &size) && phys)
    {
        FrameBuffer = (volatile uint32_t *)(uintptr_t)phys;
        fb_pitch_px = pitchb / 4;
        gpuos_console_puts("[quake2] framebuffer acquired\n");
    }
    else
    {
        gpuos_console_puts("[quake2] no framebuffer!\n");
    }
    return true;
}

rserr_t SWimp_SetMode(int *pwidth, int *pheight, int mode, qboolean fullscreen)
{
    (void)mode;
    (void)fullscreen;
    /* Render at a capped resolution that fits ref_soft's buffers, then integer
     * scale up to the native framebuffer. Pick the smallest scale s such that
     * fb/s fits under RENDER_MAX_*; the render buffer is fb/s (integer), centered
     * on the framebuffer (letterboxed if not an exact multiple). */
    if (fb_w && fb_h)
    {
        int s = 1;
        while ((int)fb_w / s > RENDER_MAX_W || (int)fb_h / s > RENDER_MAX_H)
            s++;
        _scale = s;
        _width = (int)fb_w / s;
        _height = (int)fb_h / s;
    }
    ri.Con_Printf(PRINT_ALL, "[quake2] video %dx%d x%d -> %ux%u (fb)\n", _width, _height, _scale,
                  fb_w, fb_h);
    *pwidth = _width;
    *pheight = _height;
    setupWindow();
    ri.Vid_NewWindow(_width, _height);
    return rserr_ok;
}

void SWimp_Shutdown(void)
{
    if (s_ScreenMemory)
    {
        free(s_ScreenMemory);
        s_ScreenMemory = 0;
    }
}

void SWimp_SetPalette(const unsigned char *palette)
{
    for (int i = 0; i < 256; ++i)
    {
        colors[i].b = *palette++;
        colors[i].g = *palette++;
        colors[i].r = *palette++;
        colors[i].a = 255;
        palette++;
    }
}

void SWimp_BeginFrame(float camera_seperation)
{
    (void)camera_seperation;
}

void SWimp_EndFrame(void)
{
    if (FrameBuffer && s_ScreenMemory)
    {
        const int s = _scale;
        const int ox = ((int)fb_w - _width * s) / 2;  /* center (letterbox) */
        const int oy = ((int)fb_h - _height * s) / 2;
        for (int y = 0; y < _height; ++y)
        {
            const uint8_t *src = (const uint8_t *)s_ScreenMemory + (uint64_t)y * _width;
            for (int sy = 0; sy < s; ++sy)
            {
                int dy = oy + y * s + sy;
                if (dy < 0 || (unsigned)dy >= fb_h)
                    continue;
                volatile uint32_t *row = FrameBuffer + (uint64_t)dy * fb_pitch_px + ox;
                for (int x = 0; x < _width; ++x)
                {
                    uint32_t c = *(uint32_t *)&colors[src[x]];
                    volatile uint32_t *p = row + x * s;
                    for (int sx = 0; sx < s; ++sx)
                        p[sx] = c;
                }
            }
        }
    }
}

void SWimp_AppActivate(qboolean active)
{
    (void)active;
}

/* ---- input --------------------------------------------------------------- */
/* EFI delivers a key as a UnicodeChar (printable/control) plus a ScanCode (for
 * non-printing keys). Map both to Quake keycodes. EFI scan codes: SCAN_UP=0x01,
 * SCAN_DOWN=0x02, SCAN_RIGHT=0x03, SCAN_LEFT=0x04, SCAN_HOME/END=0x05/06,
 * SCAN_DELETE=0x08, SCAN_PAGE_UP/DOWN=0x09/0A, SCAN_F1..F12=0x0B..0x16,
 * SCAN_ESC=0x17. */
static int efi_to_quake(int unicode, int scan)
{
    switch (scan)
    {
    case 0x01: return K_UPARROW;
    case 0x02: return K_DOWNARROW;
    case 0x03: return K_RIGHTARROW;
    case 0x04: return K_LEFTARROW;
    case 0x05: return K_HOME;
    case 0x06: return K_END;
    case 0x08: return K_DEL;
    case 0x09: return K_PGUP;
    case 0x0A: return K_PGDN;
    case 0x17: return K_ESCAPE;
    default: break;
    }
    if (scan >= 0x0B && scan <= 0x16) /* F1..F12 */
        return K_F1 + (scan - 0x0B);

    switch (unicode)
    {
    case 0x08: return K_BACKSPACE;
    case 0x09: return K_TAB;
    case 0x0D: return K_ENTER;
    case 0x1B: return K_ESCAPE;
    default: break;
    }
    if (unicode >= 32 && unicode < 127) /* printable ASCII -> itself (lowercased) */
        return (unicode >= 'A' && unicode <= 'Z') ? unicode + 32 : unicode;
    return 0;
}

/* UEFI Simple Text Input reports key PRESSES only, never releases. For discrete
 * keys (menus, typing) a press is enough, but held movement keys (+forward, etc.)
 * need a sustained "down". We lean on the firmware's typematic auto-repeat: while
 * a key is held it keeps arriving, so we send one key-down on the first arrival,
 * keep it down while repeats keep coming, and synthesize the key-up only once a
 * key has gone silent for longer than the repeat interval (HELD_TIMEOUT_NS). */
#define MAXHELD 24
#define HELD_TIMEOUT_NS 400000000ull /* 400 ms: bridges the initial typematic gap */
static struct
{
    int key;
    unsigned long long last;
} held[MAXHELD];

void HandleInput(void)
{
    unsigned long long now = gpuos_time_ns();
    int unicode, scan, down;
    while (gpuos_poll_key(&unicode, &scan, &down))
    {
        if (!down)
            continue; /* ignore the HAL's synthetic release; timeout handles it */
        int k = efi_to_quake(unicode, scan);
        if (!k)
            continue;
        int slot = -1, freeslot = -1;
        for (int i = 0; i < MAXHELD; i++)
        {
            if (held[i].key == k)
                slot = i;
            if (!held[i].key && freeslot < 0)
                freeslot = i;
        }
        if (slot < 0) /* first press of this key -> key-down */
        {
            slot = (freeslot >= 0) ? freeslot : 0;
            held[slot].key = k;
            Quake2_SendKey(k, true);
        }
        held[slot].last = now; /* refresh on every (repeat) arrival */
    }
    /* Release keys whose auto-repeat has stopped. */
    for (int i = 0; i < MAXHELD; i++)
        if (held[i].key && now - held[i].last > HELD_TIMEOUT_NS)
        {
            Quake2_SendKey(held[i].key, false);
            held[i].key = 0;
        }

    int dx = 0, dy = 0, buttons = 0;
    gpuos_poll_mouse(&dx, &dy, &buttons);
    for (int i = 0; i < 3; i++)
    {
        if ((buttons & (1 << i)) && !(_old_mouse_buttonstate & (1 << i)))
            Quake2_SendKey(K_MOUSE1 + i, true);
        if (!(buttons & (1 << i)) && (_old_mouse_buttonstate & (1 << i)))
            Quake2_SendKey(K_MOUSE1 + i, false);
    }
    _old_mouse_buttonstate = buttons;
}

/* ---- QuakeGeneric callbacks ---------------------------------------------- */
int QG_Milliseconds(void)
{
    return (int)(gpuos_time_ns() / 1000000ull);
}
void QG_GetMouseDiff(int *dx, int *dy)
{
    int b;
    gpuos_poll_mouse(dx, dy, &b);
}
void QG_CaptureMouse(void) {}
void QG_ReleaseMouse(void) {}
void QG_Mkdir(const char *path) { (void)path; }

/* ---- entry: GPUOS calls this after RM init ------------------------------- */
int quake2_main(int argc, char **argv)
{
    int time, oldtime, newtime;

    Quake2_Init(argc, argv);
    oldtime = Quake2_Milliseconds();
    for (;;)
    {
        HandleInput();
        do
        {
            newtime = Quake2_Milliseconds();
            time = newtime - oldtime;
        } while (time < 1);
        Quake2_Frame(time);
        oldtime = newtime;
    }
    return 0;
}
