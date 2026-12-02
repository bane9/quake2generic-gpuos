/* Headless host harness: run real Quake 2 through ref_gl -> the GPUOS GL backend
 * (glrast -> compute rasterizer on the GPU), render N frames, dump a PPM. Proves
 * the whole GL path with the actual engine, no display. */
#include "quake2.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "fps_bench.h" /* FPS-over-time benchmark sampler (shared with the GPUOS port) */

/* glrast backend hooks (GPUOS/gl/glrast.h) */
void glrast_set_cubin(const uint8_t *cubin, unsigned long len);
void glrast_set_present(void (*fn)(const uint32_t *fb, int w, int h));

static unsigned long long now_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (unsigned long long)t.tv_sec * 1000000000ULL + (unsigned long long)t.tv_nsec;
}

static int g_frame, g_dump_at = 150, g_done, g_bench;
static int g_usleep = 4000;

static void present(const uint32_t *fb, int w, int h)
{
    /* measure render FPS once in-game (skip the first 60 presents = loading) */
    static int pc;
    static struct timespec t0;
    if (++pc == 60)
        clock_gettime(CLOCK_MONOTONIC, &t0);
    else if (pc > 60 && (pc % 200) == 0)
    {
        struct timespec t;
        clock_gettime(CLOCK_MONOTONIC, &t);
        double s = (t.tv_sec - t0.tv_sec) + (t.tv_nsec - t0.tv_nsec) / 1e9;
        fprintf(stderr, "[glquake] render FPS = %.1f (%d frames in %.1fs)\n", (pc - 60) / s,
                pc - 60, s);
    }
    if (g_frame < g_dump_at || (g_done && !g_bench))
        return;
    if (g_bench && g_frame != g_dump_at)
        return; /* bench: keep rendering for FPS, dump only the one frame */
    FILE *f = fopen("glquake.tmp.ppm", "wb"); /* atomic: temp then rename */
    fprintf(f, "P6\n%d %d\n255\n", w, h);
    for (int i = 0; i < w * h; i++)
    {
        uint32_t c = fb[i];
        unsigned char rgb[3] = {(c >> 16) & 0xff, (c >> 8) & 0xff, c & 0xff};
        fwrite(rgb, 1, 3, f);
    }
    fclose(f);
    rename("glquake.tmp.ppm", "glquake.ppm");
    g_done = 1;
    printf("[glquake] wrote glquake.ppm (%dx%d) at frame %d\n", w, h, g_frame);
}

/* QuakeGeneric port callbacks */
int QG_Milliseconds(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int)(t.tv_sec * 1000 + t.tv_nsec / 1000000);
}
void QG_GetMouseDiff(int *dx, int *dy) { *dx = *dy = 0; }
void QG_CaptureMouse(void) {}
void QG_ReleaseMouse(void) {}
void QG_Mkdir(const char *p) { mkdir(p, 0755); }

static uint8_t *readfile(const char *p, size_t *n)
{
    FILE *f = fopen(p, "rb");
    if (!f)
        return 0;
    fseek(f, 0, SEEK_END);
    long m = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *b = malloc(m);
    if (fread(b, 1, m, f) != (size_t)m)
    {
        free(b);
        fclose(f);
        return 0;
    }
    fclose(f);
    *n = m;
    return b;
}

int main(int argc, char **argv)
{
    size_t clen;
    const char *cubin_path = getenv("RASTER_CUBIN");
    uint8_t *cubin = readfile(cubin_path ? cubin_path : "raster.cubin", &clen);
    if (!cubin)
    {
        fprintf(stderr, "need raster.cubin (RASTER_CUBIN=path)\n");
        return 1;
    }
    glrast_set_cubin(cubin, clen);
    glrast_set_present(present);
    extern void glrast_force_size(int w, int h);
    if (getenv("QG_W") && getenv("QG_H"))
        glrast_force_size(atoi(getenv("QG_W")), atoi(getenv("QG_H")));
    if (getenv("QG_DUMP"))
        g_dump_at = atoi(getenv("QG_DUMP"));
    if (getenv("QG_USLEEP"))
        g_usleep = atoi(getenv("QG_USLEEP"));
    if (getenv("QG_BENCH"))
        g_bench = 1;
    /* FPS-over-time benchmark: sample avg fps per 50ms window for 10s, write a CSV,
     * exit. Runs uncapped (no usleep) to mirror the GPUOS loop; the game still
     * advances in real time because Quake2_Milliseconds is the real clock. */
    int fpsbench = getenv("QG_FPSBENCH") != 0;
    const char *csv_path = getenv("QG_CSV");
    if (!csv_path)
        csv_path = "fps_host.csv";
    if (fpsbench)
        g_usleep = 0;

    /* default args: load a map so we render the 3D world. cl_maxfps 1000 matches the
     * GPUOS build so neither side is gated below the GPU/present ceiling. */
    static char *defargv[] = {"quake2",    "+set", "nocdaudio", "1",     "+set",
                              "cl_maxfps", "1000", "+map",      "train", 0};
    if (argc < 2)
    {
        argc = 9;
        argv = defargv;
    }

    extern void glrast_gpu_busy_reset(void);
    extern unsigned glrast_gpu_busy_us(void);
    extern unsigned glrast_gpu_busy_min_us(void);
    unsigned long long ingame_ns = 0;
    int bench_triggered = 0;

    Quake2_Init(argc, argv);
    int oldtime = Quake2_Milliseconds();
    int total = 100000;
    for (g_frame = 0; g_frame < total; g_frame++)
    {
        int newtime, dt;
        do
        {
            newtime = Quake2_Milliseconds();
            dt = newtime - oldtime;
        } while (dt < 1);
        Quake2_Frame(dt);
        oldtime = newtime;

        /* Align with the GPUOS runs: start sampling 5s after the player is in-game. */
        if (fpsbench && !bench_triggered)
        {
            unsigned long long tn = now_ns();
            if (ingame_ns == 0 && Quake2_InGame())
                ingame_ns = tn;
            if (ingame_ns && tn - ingame_ns >= 5000000000ull)
            {
                printf("[glquake] MARKER in-game+5s; sampling 120s\n");
                fflush(stdout);
                glrast_gpu_busy_reset();
                fps_bench_start(tn);
                bench_triggered = 1;
            }
            if (g_usleep)
                usleep(g_usleep);
            continue;
        }
        if (fpsbench && fps_bench_frame(now_ns()))
        {
            FILE *cf = fopen(csv_path, "w");
            if (cf)
            {
                const float *d = fps_bench_data();
                int n = fps_bench_num();
                fprintf(cf, "ms,fps\n");
                for (int i = 0; i < n; i++)
                    fprintf(cf, "%d,%.1f\n", i * FPS_BENCH_WINDOW_MS, d[i]);
                fclose(cf);
                int favg = 0;
                for (int i = 0; i < n; i++)
                    favg += (int)(d[i] + 0.5f);
                favg = n ? favg / n : 0;
                unsigned frame_us = favg ? 1000000u / (unsigned)favg : 0;
                unsigned gbus = glrast_gpu_busy_us(), gmin = glrast_gpu_busy_min_us();
                printf("[glquake] wrote %s (%d samples) | avg_fps=%d gpu_busy_us=%u floor_us=%u "
                       "frame_us=%u cpu_us=%d\n",
                       csv_path, n, favg, gbus, gmin, frame_us, (int)frame_us - (int)gbus);
            }
            break;
        }
        if (!fpsbench && g_done && !g_bench)
            break; /* dumped one clean in-game frame */
        if (g_usleep)
            usleep(g_usleep); /* real wall time so the 10 Hz server ticks -> in-game */
    }
    printf("[glquake] ran %d frames OK\n", g_frame);
    return 0;
}
