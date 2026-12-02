/* Quake 2 ref_gl port for GPUOS (ring 0, post-RM): renders through the GPUOS GL
 * backend (glrast -> compute rasterizer on the GPU) and presents to the GPU
 * console framebuffer. Mirrors port_gl_host.c (the headless host harness) but
 * drives the real framebuffer + the GPUOS input HAL instead of dumping a PPM,
 * and loads raster.cubin from the boot volume.
 *
 * Linked only into the GL image (GPUOS: make APP=quake-gl). The nv runtime
 * (nvrm/nvchan/nvmem/nvcompute) and the gpuos_* hooks resolve against GPUOS at
 * the final link, exactly as the software quake2.o's hooks do.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "quake2.h"      /* pulls game/q_shared.h (qboolean) + Quake2_* */
#include "client/keys.h" /* K_* keycodes (needs qboolean + FILE above) */
#include "fps_bench.h"   /* FPS-over-time benchmark sampler */

/* Flush the captured console log to \gpuos.log on the boot ESP (for retrieving the
 * benchmark CSV after a bare-metal run). */
extern void gpuos_flush_log(void);
/* CPU boost (AMD CPPC/CPB) + effective-clock readout (APERF/MPERF). */
extern void gpuos_cpu_boost(void);
extern void gpuos_freq_mark(void);
extern unsigned gpuos_freq_mhz(void);

/* ---- GPUOS runtime hooks -------------------------------------------------- */
extern int gpuos_gfx_get_fb(unsigned long long *phys, unsigned *w, unsigned *h, unsigned *depth,
                            unsigned *pitch_bytes, unsigned long long *size);
extern unsigned long long gpuos_time_ns(void);
extern void gpuos_console_puts(const char *s);
extern int gpuos_poll_key(int *unicode, int *scan, int *down);
extern void gpuos_poll_mouse(int *dx, int *dy, int *buttons);
extern int gpuos_read_file(const char *name, void **buf, unsigned long long *size);
/* Scanout's FB-relative VRAM offset (+pitch/dims), for GPU-side present. */
extern int gpuos_gfx_scanout_offset(unsigned long long *fb_offset, unsigned *pitch_bytes,
                                    unsigned *w, unsigned *h);

/* ---- glrast backend hooks (GPUOS/gl/glrast.h) ----------------------------- */
extern void glrast_set_cubin(const uint8_t *cubin, unsigned long len);
extern void glrast_set_present(void (*fn)(const uint32_t *fb, int w, int h));
extern void glrast_force_size(int w, int h);
extern void glrast_set_scanout(int pitch_px, unsigned long long size_bytes);

/* ---- video: present glrast's framebuffer to the console FB ----------------- */
/* Both are 0xAARRGGBB per pixel (glrast's resolve format matches the GPUOS
 * console FB, as the software port's palette packing confirms), so the present
 * is a straight copy. We render at the native FB size (glrast_force_size), so it
 * is 1:1; the centering math also handles a FB whose pitch exceeds its width. */
static volatile uint32_t *FrameBuffer = 0;
static unsigned fb_w = 0, fb_h = 0, fb_pitch_px = 0;

/* CPU-present fallback: only used when the GPU can't write the scanout directly
 * (console surface unavailable). Straight per-row memcpy; the source is already
 * opaque (present_blit set alpha=0xFF). The fast path presents on the GPU and this
 * is never called. */
static void present(const uint32_t *fb, int w, int h)
{
    if (!FrameBuffer || !fb)
        return;
    const int ox = ((int)fb_w - w) / 2; /* centered if FB != render size */
    const int oy = ((int)fb_h - h) / 2;
    for (int y = 0; y < h; y++)
    {
        int dy = oy + y;
        if (dy < 0 || (unsigned)dy >= fb_h)
            continue;
        int sx = 0, dx = ox, cnt = w;
        if (dx < 0) { sx = -dx; cnt += dx; dx = 0; }
        if (dx + cnt > (int)fb_w) cnt = (int)fb_w - dx;
        if (cnt <= 0) continue;
        memcpy((void *)(FrameBuffer + (uint64_t)dy * fb_pitch_px + dx), fb + (uint64_t)y * w + sx,
               (size_t)cnt * 4);
    }
}

/* ---- input: PS/2 i8042 (QEMU: true up/down) OR UEFI ConIn+SimplePointer (bare-
 * metal USB). gpuos_input_is_ps2() picks the mode; the HAL polls the right source. */
extern int gpuos_poll_scancode(int *scan, int *down); /* i8042 set-1 make/break, bit8=E0 */
extern int gpuos_poll_key(int *unicode, int *scan, int *down); /* UEFI ConIn (press-only) */
extern int gpuos_input_mode(void);                 /* 1=i8042 PS/2, 2=USB HID, 0=UEFI ConIn */
extern int gpuos_usb_kbd_report(unsigned char o[8]); /* USB HID 8-byte boot report */

/* Map a USB HID usage code to a Quake keycode (0 = unmapped). */
static int hid_to_quake(int u)
{
    if (u >= 0x04 && u <= 0x1D) return 'a' + (u - 0x04);
    if (u >= 0x1E && u <= 0x26) return '1' + (u - 0x1E);
    if (u >= 0x3A && u <= 0x45) return K_F1 + (u - 0x3A);
    switch (u)
    {
    case 0x27: return '0';
    case 0x28: return K_ENTER;
    case 0x29: return K_ESCAPE;
    case 0x2A: return K_BACKSPACE;
    case 0x2B: return K_TAB;
    case 0x2C: return ' ';
    case 0x2D: return '-';
    case 0x2E: return '=';
    case 0x2F: return '[';
    case 0x30: return ']';
    case 0x31: return '\\';
    case 0x33: return ';';
    case 0x34: return '\'';
    case 0x35: return '`';
    case 0x36: return ',';
    case 0x37: return '.';
    case 0x38: return '/';
    case 0x4C: return K_DEL;
    case 0x4F: return K_RIGHTARROW;
    case 0x50: return K_LEFTARROW;
    case 0x51: return K_DOWNARROW;
    case 0x52: return K_UPARROW;
    default: return 0;
    }
}

/* UEFI ConIn keymap (presses only; releases synthesized via typematic timeout). */
static int efi_to_quake(int unicode, int scan)
{
    switch (scan)
    {
    case 0x01: return K_UPARROW;
    case 0x02: return K_DOWNARROW;
    case 0x03: return K_RIGHTARROW;
    case 0x04: return K_LEFTARROW;
    case 0x17: return K_ESCAPE;
    default: break;
    }
    switch (unicode)
    {
    case 0x08: return K_BACKSPACE;
    case 0x09: return K_TAB;
    case 0x0D: return K_ENTER;
    case 0x1B: return K_ESCAPE;
    default: break;
    }
    if (unicode >= 32 && unicode < 127)
        return (unicode >= 'A' && unicode <= 'Z') ? unicode + 32 : unicode;
    return 0;
}

/* Map a PS/2 set-1 scancode to a Quake keycode (0 = unmapped). */
static int ps2_to_quake(int code)
{
    if (code & 0x100) /* E0-extended */
    {
        switch (code & 0xFF)
        {
        case 0x48: return K_UPARROW;
        case 0x50: return K_DOWNARROW;
        case 0x4B: return K_LEFTARROW;
        case 0x4D: return K_RIGHTARROW;
        case 0x1D: return K_CTRL;
        case 0x38: return K_ALT;
        case 0x1C: return K_ENTER; /* keypad enter */
        case 0x47: return K_HOME;
        case 0x4F: return K_END;
        case 0x49: return K_PGUP;
        case 0x51: return K_PGDN;
        case 0x53: return K_DEL;
        default: return 0;
        }
    }
    static const unsigned char base[0x59] = {
        [0x01] = K_ESCAPE, [0x02] = '1', [0x03] = '2', [0x04] = '3', [0x05] = '4', [0x06] = '5',
        [0x07] = '6', [0x08] = '7', [0x09] = '8', [0x0A] = '9', [0x0B] = '0', [0x0C] = '-',
        [0x0D] = '=', [0x0E] = K_BACKSPACE, [0x0F] = K_TAB, [0x10] = 'q', [0x11] = 'w', [0x12] = 'e',
        [0x13] = 'r', [0x14] = 't', [0x15] = 'y', [0x16] = 'u', [0x17] = 'i', [0x18] = 'o',
        [0x19] = 'p', [0x1A] = '[', [0x1B] = ']', [0x1C] = K_ENTER, [0x1D] = K_CTRL, [0x1E] = 'a',
        [0x1F] = 's', [0x20] = 'd', [0x21] = 'f', [0x22] = 'g', [0x23] = 'h', [0x24] = 'j',
        [0x25] = 'k', [0x26] = 'l', [0x27] = ';', [0x28] = '\'', [0x29] = '`', [0x2A] = K_SHIFT,
        [0x2B] = '\\', [0x2C] = 'z', [0x2D] = 'x', [0x2E] = 'c', [0x2F] = 'v', [0x30] = 'b',
        [0x31] = 'n', [0x32] = 'm', [0x33] = ',', [0x34] = '.', [0x35] = '/', [0x36] = K_SHIFT,
        [0x38] = K_ALT, [0x39] = ' ', [0x3B] = K_F1, [0x3C] = K_F2, [0x3D] = K_F3, [0x3E] = K_F4,
        [0x3F] = K_F5, [0x40] = K_F6, [0x41] = K_F7, [0x42] = K_F8, [0x43] = K_F9, [0x44] = K_F10,
        [0x57] = K_F11, [0x58] = K_F12,
    };
    return (code >= 0 && code < 0x59) ? base[code] : 0;
}

static int _old_mouse_buttonstate = 0;
static int g_mdx, g_mdy; /* mouse delta accumulated this frame, drained by QG_GetMouseDiff */

/* UEFI-mode held-key tracking: ConIn gives presses only, so hold a key down and
 * synthesize its release once its typematic repeat goes quiet. */
#define MAXHELD 24
#define HELD_TIMEOUT_NS 400000000ull
static struct
{
    int key;
    unsigned long long last;
} held[MAXHELD];

/* USB HID: send up/down by diffing successive 8-byte boot reports. */
static void usb_kbd_frame(void)
{
    unsigned char cur[8], i, j;
    static unsigned char prev[8];
    if (!gpuos_usb_kbd_report(cur))
        return;
    /* modifiers byte: Ctrl=bit0|bit4, Shift=bit1|bit5, Alt=bit2|bit6 */
    static const struct
    {
        int mask, key;
    } mods[3] = {{0x11, K_CTRL}, {0x22, K_SHIFT}, {0x44, K_ALT}};
    for (i = 0; i < 3; i++)
    {
        int now = (cur[0] & mods[i].mask) != 0, was = (prev[0] & mods[i].mask) != 0;
        if (now != was)
            Quake2_SendKey(mods[i].key, now ? true : false);
    }
    /* keycodes cur[2..7] vs prev[2..7]: appeared = down, disappeared = up */
    for (i = 2; i < 8; i++)
    {
        unsigned char c = cur[i];
        if (c > 0x01)
        {
            int found = 0;
            for (j = 2; j < 8; j++)
                if (prev[j] == c)
                    found = 1;
            if (!found)
            {
                int k = hid_to_quake(c);
                if (k)
                    Quake2_SendKey(k, true);
            }
        }
        unsigned char p = prev[i];
        if (p > 0x01)
        {
            int found = 0;
            for (j = 2; j < 8; j++)
                if (cur[j] == p)
                    found = 1;
            if (!found)
            {
                int k = hid_to_quake(p);
                if (k)
                    Quake2_SendKey(k, false);
            }
        }
    }
    for (i = 0; i < 8; i++)
        prev[i] = cur[i];
}

static void HandleInput(void)
{
    int mode = gpuos_input_mode();
    if (mode == 1)
    {
        int scan, down;
        while (gpuos_poll_scancode(&scan, &down)) /* real make/break -> true up/down */
        {
            int k = ps2_to_quake(scan);
            if (k)
                Quake2_SendKey(k, down ? true : false);
        }
    }
    else if (mode == 2)
    {
        usb_kbd_frame(); /* USB HID boot report diff -> true up/down */
    }
    else
    {
        /* UEFI ConIn: press-only; emulate hold via typematic repeat + timeout. */
        unsigned long long now = gpuos_time_ns();
        int unicode, scan, down;
        while (gpuos_poll_key(&unicode, &scan, &down))
        {
            if (!down)
                continue;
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
            if (slot < 0)
            {
                slot = (freeslot >= 0) ? freeslot : 0;
                held[slot].key = k;
                Quake2_SendKey(k, true);
            }
            held[slot].last = now;
        }
        for (int i = 0; i < MAXHELD; i++)
            if (held[i].key && now - held[i].last > HELD_TIMEOUT_NS)
            {
                Quake2_SendKey(held[i].key, false);
                held[i].key = 0;
            }
    }
    /* Poll the mouse ONCE here (SimplePointer GetState clears deltas on read);
     * cache the delta for QG_GetMouseDiff so look + buttons both see it. */
    int dx = 0, dy = 0, buttons = 0;
    gpuos_poll_mouse(&dx, &dy, &buttons);
    g_mdx += dx;
    g_mdy += dy;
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
int QG_Milliseconds(void) { return (int)(gpuos_time_ns() / 1000000ull); }
void QG_GetMouseDiff(int *dx, int *dy)
{
    *dx = g_mdx; /* cached in HandleInput (single poll/frame); drain it */
    *dy = g_mdy;
    g_mdx = g_mdy = 0;
}
void QG_CaptureMouse(void) {}
void QG_ReleaseMouse(void) {}
void QG_Mkdir(const char *path) { (void)path; }

/* ---- entry: GPUOS calls this after RM init ------------------------------- */
int quake2_main(int argc, char **argv)
{
    unsigned long long phys = 0, size = 0;
    unsigned depth = 0, pitchb = 0;
    if (gpuos_gfx_get_fb(&phys, &fb_w, &fb_h, &depth, &pitchb, &size) && phys)
    {
        FrameBuffer = (volatile uint32_t *)(uintptr_t)phys;
        fb_pitch_px = pitchb / 4;
        gpuos_console_puts("[glquake] framebuffer acquired\n");
    }
    else
    {
        gpuos_console_puts("[glquake] no framebuffer!\n");
    }

    /* Load the rasterizer cubin from the boot volume (basename-stripped read). */
    void *cubin = 0;
    unsigned long long clen = 0;
    if (gpuos_read_file("raster.cubin", &cubin, &clen) == 0 && cubin && clen)
    {
        glrast_set_cubin((const uint8_t *)cubin, (unsigned long)clen);
        gpuos_console_puts("[glquake] raster.cubin loaded\n");
    }
    else
    {
        gpuos_console_puts("[glquake] FATAL: raster.cubin not found on boot volume\n");
        return 1;
    }
    /* BENCH_MEASURE: match the userspace harness exactly for a GPU-vs-CPU-time
     * comparison - force 3440x1440 and pure rasterization (no present), same as the
     * host run (whose sysmem present fails -> no present). Set 0 for normal play. */
    int bench_measure = 0;
    extern int glrast_no_present;
    unsigned long long sc_off = 0;
    unsigned sc_pitchb = 0, sc_w = 0, sc_h = 0;
    if (bench_measure)
    {
        glrast_force_size(3440, 1440);
        glrast_no_present = 1;
        glrast_set_present(0);
        gpuos_console_puts("[glquake] BENCH: 3440x1440 pure-render (no present)\n");
    }
    else
    {
        /* Render at the native framebuffer resolution and present GPU-direct to the
         * scanout (no CPU VRAM->BAR1 blit). */
        if (fb_w && fb_h)
            glrast_force_size((int)fb_w, (int)fb_h);
        glrast_set_present(present); /* CPU fallback if the GPU scanout can't be mapped */
        if (gpuos_gfx_scanout_offset(&sc_off, &sc_pitchb, &sc_w, &sc_h) && sc_pitchb >= 4 && sc_h)
        {
            glrast_set_scanout((int)(sc_pitchb / 4), (unsigned long long)sc_pitchb * sc_h);
            gpuos_console_puts("[glquake] GPU present: scanout\n");
        }
        else
        {
            gpuos_console_puts("[glquake] GPU present unavailable; using CPU present\n");
        }
    }

    /* Boot straight into a playable map instead of the attract-demo loop (which
     * ignores control input). The GPUOS launcher passes just {"quake2"}. */
    /* Drop into the first level (base1). cl_maxfps 500: the engine advances game time in
     * integer ms, so for SMOOTH motion the frame interval must be an exact integer ms
     * and larger than the GPU frame time (~1.4ms) - the loop then waits to a clean 2ms
     * boundary (dt==real interval). 500 is the highest such rate; truly-uncapped makes
     * game-time advance (1 or 2 ms) mismatch the real interval -> motion speeds up/slows
     * down. bench_measure forces 1000 (and 3440x1440 pure-render) to measure the raw
     * ceiling. */
    static char *defargv[] = {"quake2",    "+set", "nocdaudio", "1",     "+set",
                              "cl_maxfps", "500",  "+map",      "base1", 0};
    if (argc < 2)
    {
        argc = 9;
        argv = defargv;
    }

    gpuos_cpu_boost(); /* request max core clock (CPPC/CPB) before the benchmark */

    int oldtime, newtime, dt;
    Quake2_Init(argc, argv);

    /* WASD movement with A/D strafing (moveleft/right, not turn). Injected via the
     * command buffer because "+bind w +forward" on argv mis-parses the +value as a
     * new command. freelook 1 = mouse controls pitch+yaw. */
    extern void Cbuf_AddText(char *text);
    Cbuf_AddText("bind w +forward; bind s +back; bind a +moveleft; bind d +moveright; "
                 "bind SPACE +moveup; bind CTRL +movedown; set freelook 1\n");
    if (bench_measure)
        Cbuf_AddText("set cl_maxfps 1000\n"); /* benchmark: uncap to measure the ceiling */

    oldtime = Quake2_Milliseconds();
    extern void glrast_gpu_busy_reset(void);
    extern unsigned glrast_gpu_busy_us(void);
    unsigned long long ingame_ns = 0; /* when the client first went in-game */
    int bench_triggered = 0;
    int bench_dumped = 0;
    for (;;)
    {
        HandleInput(); /* poll every frame: throttling it made the camera update in
                        * ~60 Hz steps at high fps -> choppy/jittery view under motion */
        do
        {
            newtime = Quake2_Milliseconds();
            dt = newtime - oldtime;
        } while (dt < 1);
        Quake2_Frame(dt);
        oldtime = newtime;

        unsigned long long tnow = gpuos_time_ns();

        /* Align runs across environments: begin sampling exactly 5s after the player is
         * in-game (map loaded + playing), so every run measures the same scene window
         * (the train ride is deterministic by game time). Then sample for 120s. */
        if (!bench_triggered)
        {
            if (ingame_ns == 0 && Quake2_InGame())
                ingame_ns = tnow;
            if (ingame_ns && tnow - ingame_ns >= 5000000000ull)
            {
                gpuos_console_puts("[fpscsv] MARKER in-game+5s; sampling 120s\n");
                gpuos_freq_mark();       /* snapshot APERF/MPERF for the effective clock */
                glrast_gpu_busy_reset(); /* GPU-busy over the same 120s span as the FPS */
                fps_bench_start(tnow);
                bench_triggered = 1;
            }
            continue; /* not sampling yet */
        }

        /* On completion (120s), emit the CSV to the console (-> COM2 serial under KVM)
         * and flush it to \gpuos.log on the ESP (for retrieval after a bare-metal run). */
        if (!bench_dumped && fps_bench_frame(tnow))
        {
            static char csv[65536]; /* static (not stack): holds up to 2400 sample lines */
            const float *d = fps_bench_data();
            int n = fps_bench_num(), pos = 0;
            pos += snprintf(csv + pos, sizeof csv - pos, "[fpscsv] begin ms,fps\n");
            for (int i = 0; i < n && pos < (int)sizeof csv - 32; i++)
                pos += snprintf(csv + pos, sizeof csv - pos, "[fpscsv] %d,%d\n",
                                i * FPS_BENCH_WINDOW_MS, (int)(d[i] + 0.5f));
            pos += snprintf(csv + pos, sizeof csv - pos, "[fpscsv] eff_mhz %u\n", gpuos_freq_mhz());
            {
                extern int glrast_read_clock(unsigned *gpc, unsigned *dram);
                unsigned gpc = 0, dram = 0;
                int cr = glrast_read_clock(&gpc, &dram);
                pos += snprintf(csv + pos, sizeof csv - pos,
                                "[fpscsv] gpu_gpc_mhz %u gpu_dram_mhz %u (rd=%d)\n", gpc, dram, cr);
            }
            {
                extern unsigned glrast_gpu_busy_min_us(void);
                unsigned gbus = glrast_gpu_busy_us(), gmin = glrast_gpu_busy_min_us();
                int favg = 0;
                for (int i = 0; i < n; i++)
                    favg += (int)(d[i] + 0.5f);
                favg = n ? favg / n : 0;
                unsigned frame_us = favg ? 1000000u / (unsigned)favg : 0;
                pos += snprintf(csv + pos, sizeof csv - pos,
                                "[fpscsv] gpu_busy_us %u floor_us %u | frame_us %u -> cpu_us %d\n",
                                gbus, gmin, frame_us, (int)frame_us - (int)gbus);
            }
            snprintf(csv + pos, sizeof csv - pos, "[fpscsv] end\n");
            gpuos_console_puts(csv);
            gpuos_flush_log();
            bench_dumped = 1;
            /* Auto-reboot when done so a bare-metal run returns control instead of
             * hanging on a blank screen (COM2 + \gpuos.log are already written). */
            extern void gpuos_reboot(void);
            gpuos_reboot();
        }
    }
    return 0;
}
