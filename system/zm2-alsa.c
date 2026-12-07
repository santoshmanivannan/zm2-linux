/* zm2-alsa.so: LD_PRELOAD for the programs that open the DAC themselves.
 *  1. If the DAC is in idle standby, wake it before the device is opened, so the first note isn't lost.
 *  2. With ZM2_ALSA_HIDE=1 (Roon Bridge, HQPlayer NAA, PGGB): show only the one best output, the DAC's
 *     first device (hw:0,0: PCM up to 768 kHz and native DSD). The DAC's other devices (standard,
 *     low-power, PCM-to-DSD), the microphone card and the loopback used by the DSP engine stay hidden.
 *  3. With ZM2_ALSA_PERIOD_MS=<ms>: every stream on the DAC or the loopback runs in blocks of exactly that
 *     length (rate / (1000 / ms) frames) with an 8-block buffer, whatever the program asks for. One even
 *     cadence for every source, and Linux 6.18's DAC-clocked loopback accepts it.
 * Works when libasound is linked or loaded at run time (Roon Bridge loads it with dlopen).
 * Build on the player: gcc -O2 -shared -fPIC -o zm2-alsa.so zm2-alsa.c -ldl */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#include <alsa/asoundlib.h>
#define DAC_CARD "imxaudiocxd3778"
#define LOOP_CARD "Loopback"

static void *real(const char *name) {
    void *f = dlsym(RTLD_NEXT, name);
    if (!f) {   /* libasound was loaded with dlopen (local scope): find it by name */
        void *h = dlopen("libasound.so.2", RTLD_LAZY | RTLD_NOLOAD);
        if (!h) h = dlopen("libasound.so.2", RTLD_LAZY);
        if (h) f = dlsym(h, name);
    }
    return f;
}
static int hiding(void) { const char *e = getenv("ZM2_ALSA_HIDE"); return e && e[0] == '1'; }
static int dac_index(void) {
    static int idx = -2;
    if (idx == -2) { int (*gi)(const char *) = real("snd_card_get_index"); idx = gi ? gi(DAC_CARD) : 0; if (idx < 0) idx = 0; }
    return idx;
}

int snd_pcm_open(snd_pcm_t **pcm, const char *name, snd_pcm_stream_t stream, int mode) {
    static int (*f)(snd_pcm_t **, const char *, snd_pcm_stream_t, int);
    if (!f) f = real("snd_pcm_open");
    if (!f) return -38;   /* -ENOSYS */
    if (stream == 0 && access("/run/zm2/dac-standby", F_OK) == 0) {   /* 0 = playback */
        pid_t c = fork();
        if (c == 0) { execl("/usr/local/lib/zm2/zm2ctl", "zm2ctl", "dac", "wake", (char *)0); _exit(1); }
        if (c > 0) waitpid(c, 0, 0);
    }
    return f(pcm, name, stream, mode);
}

/* card list: only the DAC */
int snd_card_next(int *card) {
    static int (*f)(int *);
    if (!f) f = real("snd_card_next");
    if (!f) return -38;
    int r = f(card);
    if (!hiding()) return r;
    int d = dac_index();
    while (r == 0 && *card >= 0 && *card != d) r = f(card);
    return r;
}

/* the DAC's devices: only the first */
int snd_ctl_pcm_next_device(snd_ctl_t *ctl, int *device) {
    static int (*f)(snd_ctl_t *, int *);
    if (!f) f = real("snd_ctl_pcm_next_device");
    if (!f) return -38;
    int r = f(ctl, device);
    if (r == 0 && hiding() && *device > 0) *device = -1;
    return r;
}

/* name hints (the "hw:CARD=...,DEV=..." list some players show): keep only the DAC's first device */
int snd_device_name_hint(int card, const char *iface, void ***hints) {
    static int (*f)(int, const char *, void ***);
    static char *(*get)(const void *, const char *);
    if (!f) { f = real("snd_device_name_hint"); get = real("snd_device_name_get_hint"); }
    if (!f) return -38;
    int r = f(card, iface, hints);
    if (r < 0 || !hiding() || !get || !*hints || (iface && strcmp(iface, "pcm"))) return r;
    void **h = *hints; int o = 0;
    for (int i = 0; h[i]; i++) {
        char *n = get(h[i], "NAME"); int keep = n && !strncmp(n, "hw:CARD=" DAC_CARD ",DEV=0", 27);
        free(n);
        if (keep) h[o++] = h[i];
    }
    h[o] = NULL;   /* the dropped entries stay allocated until the program exits; they are a few bytes */
    return r;
}

/* ---- 3. fixed block length on the DAC and the loopback ---- */
static unsigned period_ms(void) {
    const char *e = getenv("ZM2_ALSA_PERIOD_MS"); unsigned v = e ? (unsigned)atoi(e) : 0;
    return v >= 5 && v <= 100 && 1000 % v == 0 ? v : 0;
}
/* is this a plain hw stream on the DAC or the loopback card? */
static int managed(snd_pcm_t *pcm) {
    static snd_pcm_type_t (*ty)(snd_pcm_t *); static int (*info)(snd_pcm_t *, snd_pcm_info_t *);
    static int (*card)(const snd_pcm_info_t *); static size_t (*isz)(void); static int (*gi)(const char *);
    if (!ty) { ty = real("snd_pcm_type"); info = real("snd_pcm_info"); card = real("snd_pcm_info_get_card"); isz = real("snd_pcm_info_sizeof"); gi = real("snd_card_get_index"); }
    if (!period_ms() || !ty || !info || !card || !isz || !gi || ty(pcm) != SND_PCM_TYPE_HW) return 0;
    snd_pcm_info_t *in = alloca(isz()); memset(in, 0, isz());
    if (info(pcm, in) < 0) return 0;
    int c = card(in);
    return c >= 0 && (c == gi(DAC_CARD) || c == gi(LOOP_CARD));
}
/* the program's own block and buffer requests are ignored on managed streams (the real values are set below) */
#define KEEP(name, T) int name(snd_pcm_t *pcm, snd_pcm_hw_params_t *p, T v, int *dir) { \
    static int (*f)(snd_pcm_t *, snd_pcm_hw_params_t *, T, int *); if (!f) f = real(#name); \
    if (managed(pcm)) return 0; return f ? f(pcm, p, v, dir) : -38; }
#define KEEPD(name, T) int name(snd_pcm_t *pcm, snd_pcm_hw_params_t *p, T v, int dir) { \
    static int (*f)(snd_pcm_t *, snd_pcm_hw_params_t *, T, int); if (!f) f = real(#name); \
    if (managed(pcm)) return 0; return f ? f(pcm, p, v, dir) : -38; }
#define KEEPV(name, T) int name(snd_pcm_t *pcm, snd_pcm_hw_params_t *p, T v) { \
    static int (*f)(snd_pcm_t *, snd_pcm_hw_params_t *, T); if (!f) f = real(#name); \
    if (managed(pcm)) return 0; return f ? f(pcm, p, v) : -38; }
KEEP(snd_pcm_hw_params_set_period_size_near, snd_pcm_uframes_t *)
KEEP(snd_pcm_hw_params_set_period_time_near, unsigned int *)
KEEP(snd_pcm_hw_params_set_periods_near, unsigned int *)
KEEP(snd_pcm_hw_params_set_buffer_time_near, unsigned int *)
KEEPD(snd_pcm_hw_params_set_period_size, snd_pcm_uframes_t)
KEEPD(snd_pcm_hw_params_set_period_time, unsigned int)
KEEPD(snd_pcm_hw_params_set_periods, unsigned int)
KEEPD(snd_pcm_hw_params_set_buffer_time, unsigned int)
KEEPV(snd_pcm_hw_params_set_buffer_size_near, snd_pcm_uframes_t *)
KEEPV(snd_pcm_hw_params_set_buffer_size, snd_pcm_uframes_t)

int snd_pcm_hw_params(snd_pcm_t *pcm, snd_pcm_hw_params_t *params) {
    static int (*f)(snd_pcm_t *, snd_pcm_hw_params_t *); static int (*rate)(const snd_pcm_hw_params_t *, unsigned *, int *);
    static int (*sper)(snd_pcm_t *, snd_pcm_hw_params_t *, snd_pcm_uframes_t, int);
    static int (*sbuf)(snd_pcm_t *, snd_pcm_hw_params_t *, snd_pcm_uframes_t);
    if (!f) { f = real("snd_pcm_hw_params"); rate = real("snd_pcm_hw_params_get_rate"); sper = real("snd_pcm_hw_params_set_period_size"); sbuf = real("snd_pcm_hw_params_set_buffer_size"); }
    if (!f) return -38;
    unsigned r = 0; int d = 0;
    if (managed(pcm) && rate && sper && sbuf && rate(params, &r, &d) == 0 && r) {
        snd_pcm_uframes_t per = (snd_pcm_uframes_t)r * period_ms() / 1000;
        if (sper(pcm, params, per, 0) == 0) sbuf(pcm, params, per * 8);
    }
    return f(pcm, params);
}
