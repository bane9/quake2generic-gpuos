#include "fps_bench.h"

#define WINDOW_NS (FPS_BENCH_WINDOW_MS * 1000000ULL)
#define DURATION_NS (FPS_BENCH_DURATION_MS * 1000000ULL)

static float g_samp[FPS_BENCH_SAMPLES];
static int g_n;                     /* samples collected */
static int g_started;               /* fps_bench_start called */
static int g_done;                  /* run complete */
static unsigned long long g_start_ns; /* sampling start */
static unsigned long long g_win_t0; /* current window start */
static int g_win_frames;            /* frames counted in the current window */

void fps_bench_start(unsigned long long now)
{
    if (g_started)
        return;
    g_started = 1;
    g_done = 0;
    g_n = 0;
    g_start_ns = now;
    g_win_t0 = now;
    g_win_frames = 0;
}

int fps_bench_started(void) { return g_started; }

int fps_bench_frame(unsigned long long now)
{
    if (!g_started || g_done)
        return 0;
    g_win_frames++;
    unsigned long long d = now - g_win_t0;
    if (d >= WINDOW_NS)
    {
        /* average fps over the window just closed (use the real elapsed ns) */
        float fps = (float)((double)g_win_frames * 1e9 / (double)d);
        if (g_n < FPS_BENCH_SAMPLES)
            g_samp[g_n++] = fps;
        g_win_t0 = now;
        g_win_frames = 0;
        if (g_n >= FPS_BENCH_SAMPLES || now - g_start_ns >= DURATION_NS)
        {
            g_done = 1;
            return 1;
        }
    }
    return 0;
}

int fps_bench_num(void) { return g_n; }
const float *fps_bench_data(void) { return g_samp; }
