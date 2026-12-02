/* Stub GPUOS runtime hooks, used ONLY to verify that Quake2 + newlib link into a
 * complete freestanding binary. When linked into GPUOS proper, the real
 * implementations (allocator, file read, framebuffer, input, clock) are used and
 * this file is dropped. */
#include <stddef.h>

static char heap[64 << 20];
static unsigned long hp = 0;
void *gpuos_alloc(unsigned long n)
{
    if (hp + n > sizeof heap)
        return 0;
    void *p = &heap[hp];
    hp += (n + 15) & ~15ul;
    return p;
}
void gpuos_free(void *p) { (void)p; }
int gpuos_read_file(const char *name, void **buf, unsigned long long *size)
{
    (void)name;
    *buf = 0;
    *size = 0;
    return -1;
}
void gpuos_console_puts(const char *s) { (void)s; }
unsigned long long gpuos_time_ns(void) { return 0; }
int gpuos_gfx_get_fb(unsigned long long *phys, unsigned *w, unsigned *h, unsigned *depth,
                     unsigned *pitch_bytes, unsigned long long *size)
{
    (void)phys;
    (void)w;
    (void)h;
    (void)depth;
    (void)pitch_bytes;
    (void)size;
    return 0;
}
int gpuos_poll_key(int *scancode, int *down)
{
    (void)scancode;
    (void)down;
    return 0;
}
void gpuos_poll_mouse(int *dx, int *dy, int *buttons)
{
    *dx = 0;
    *dy = 0;
    *buttons = 0;
}
