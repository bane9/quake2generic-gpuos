/* Shared FPS-over-time sampler for the GL-Quake benchmark. Used by both the GPUOS
 * UEFI port and the headless host harness so all environments sample identically.
 *
 * Methodology: the caller triggers fps_bench_start() at a DETERMINISTIC scene point
 * (5s after the player is in-game) so runs are aligned; then one average-FPS value is
 * recorded per 50ms window for 120s. Samples are buffered and dumped once at the end
 * (not streamed) so logging doesn't perturb the measurement. */
#ifndef FPS_BENCH_H
#define FPS_BENCH_H

#define FPS_BENCH_WINDOW_MS 50     /* averaging window per sample */
#define FPS_BENCH_DURATION_MS 120000 /* 2 minutes */
#define FPS_BENCH_SAMPLES (FPS_BENCH_DURATION_MS / FPS_BENCH_WINDOW_MS) /* 2400 */

/* Begin sampling now (call once, at the aligned trigger point). */
void fps_bench_start(unsigned long long now_ns);

/* Call once per rendered frame. Returns 1 exactly once, on the frame that completes
 * the sampling window (duration elapsed or sample buffer full); 0 otherwise. Returns
 * 0 before fps_bench_start(). */
int fps_bench_frame(unsigned long long now_ns);

int fps_bench_started(void);       /* 1 once fps_bench_start() was called */
int fps_bench_num(void);           /* samples collected so far */
const float *fps_bench_data(void); /* the sample array (fps per window) */

#endif
