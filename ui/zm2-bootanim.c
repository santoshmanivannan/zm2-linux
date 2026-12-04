/* zm2-bootanim: plays the Walkman boot animation (pack made from the device's own
 * /oem/media/bootanimation.zip) on /dev/fb0 until the UI reports it has started.
 * Behaves like Android's player: parts play N times (0 = loop); a looping part
 * finishes its current pass once the stop file appears. 60 s safety limit. */
#include <fcntl.h>
#include <linux/fb.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <zlib.h>

#define STOP "/run/zm2-ui-started"
static volatile int stop_sig;
static void on_sig(int s) { (void)s; stop_sig = 1; }
static uint64_t now_us(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000000ULL + t.tv_nsec / 1000; }
static uint64_t t_start;
/* the UI asks us to stop as soon as it starts; play at least MIN_US first so the animation is actually seen */
#define MIN_US 4000000ULL
static int stop_requested(void) { struct stat st; return stop_sig || (now_us() - t_start >= MIN_US && stat(STOP, &st) == 0); }
/* the backlight is still off (or at the user's night level) this early: light it for the animation;
 * the UI sets the user's brightness when it takes over */
static void backlight_on(void) {
    const char *bl = "/sys/class/backlight/pwm_backlight"; char p[96]; int fd;
    snprintf(p, sizeof p, "%s/brightness", bl); if ((fd = open(p, O_WRONLY)) >= 0) { if (write(fd, "90", 2) < 0) {} close(fd); }
    snprintf(p, sizeof p, "%s/bl_power", bl); if ((fd = open(p, O_WRONLY)) >= 0) { if (write(fd, "0", 1) < 0) {} close(fd); }
}

int main(int argc, char **argv) {
    const char *pack = argc > 1 ? argv[1] : "/usr/share/zm2/bootanim.pack";
    t_start = now_us(); signal(SIGTERM, on_sig); signal(SIGINT, on_sig);
    FILE *f = fopen(pack, "rb"); if (!f) return 1;
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *d = malloc(n); if (!d || fread(d, 1, n, f) != (size_t)n) return 1; fclose(f);
    if (memcmp(d, "ZM2A", 4)) return 1;
    uint32_t *h = (uint32_t *)(d + 4); uint32_t X0 = h[2], Y0 = h[3], cw = h[4], ch = h[5], fps = h[6], nparts = h[7];
    uint32_t *pi = h + 8; uint8_t *p = (uint8_t *)(pi + nparts * 3);
    uint32_t total = 0; for (uint32_t i = 0; i < nparts; i++) total += pi[i * 3 + 2];
    uint8_t **fr = calloc(total, sizeof *fr); uint32_t *fl = calloc(total, sizeof *fl);
    for (uint32_t i = 0; i < total; i++) { fl[i] = *(uint32_t *)p; fr[i] = p + 4; p += 4 + fl[i]; }

    int fb = open("/dev/fb0", O_RDWR); if (fb < 0) return 1;
    struct fb_var_screeninfo v; struct fb_fix_screeninfo x;
    ioctl(fb, FBIOGET_VSCREENINFO, &v); ioctl(fb, FBIOGET_FSCREENINFO, &x);
    uint8_t *mem = mmap(NULL, x.smem_len, PROT_READ | PROT_WRITE, MAP_SHARED, fb, 0); if (mem == MAP_FAILED) return 1;
    memset(mem, 0, x.line_length * v.yres);
    backlight_on();
    uint16_t *buf = malloc(cw * ch * 2);
    uint64_t period = 1000000 / (fps ? fps : 30), start = now_us(), t = now_us();

    uint32_t base = 0;
    for (uint32_t part = 0; part < nparts; part++) {
        uint32_t count = pi[part * 3], pause = pi[part * 3 + 1], nf = pi[part * 3 + 2];
        for (uint32_t loop = 0; count == 0 || loop < count; loop++) {
            if (count == 0 && loop > 0 && stop_requested()) break;      /* looping part: finish the pass, then leave */
            if (now_us() - start > 60000000ULL) goto out;
            for (uint32_t k = 0; k < nf; k++) {
                uLongf len = cw * ch * 2;
                if (uncompress((Bytef *)buf, &len, fr[base + k], fl[base + k]) == Z_OK)
                    for (uint32_t y = 0; y < ch; y++) {
                        uint32_t *dst = (uint32_t *)(mem + (Y0 + y) * x.line_length) + X0; uint16_t *src = buf + y * cw;
                        for (uint32_t i = 0; i < cw; i++) { uint16_t c = src[i];
                            dst[i] = 0xff000000u | ((c & 0xf800) << 8) | ((c & 0xe000) << 3) | ((c & 0x07e0) << 5) | ((c & 0x0600) >> 1) | ((c & 0x1f) << 3) | ((c & 0x1c) >> 2); }
                    }
                t += period; uint64_t nw = now_us(); if (t > nw) usleep(t - nw); else t = nw;
            }
            if (pause) usleep(pause * period);
            if (stop_sig && now_us() - t_start >= MIN_US) goto out;
        }
        base += nf;
    }
out:
    return 0;
}
