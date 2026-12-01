/* zm2-tap: read-only diagnostic preload for audio endpoints (Roon RAAT, HQPlayer NAA, PGGB).
 * Watches what the endpoint hands to ALSA and writes /run/zm2/tap.<pid> once a second:
 * device name, format, rate, channels, frames, effective bit depth (lowest bit ever set),
 * peak, full-scale samples, and a running hash. Never changes the audio data.
 * Effective bits 16 on a 16-bit track (or 24 on a 24-bit one) means no volume, DSP or dither
 * was applied on the way. */
#define _GNU_SOURCE
#include <alsa/asoundlib.h>
#include <dlfcn.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <pthread.h>
#include <sys/syscall.h>
#include <stdlib.h>

static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static char g_name[96] = "?";
static int g_fmt = -1; static unsigned g_rate, g_ch;
static uint64_t g_or, g_frames, g_clip, g_buffers; static uint32_t g_peak; static uint64_t g_hash;
static const snd_pcm_channel_area_t *g_areas; static time_t g_last; static int g_tid;

/* libasound may sit in a local (dlopen'ed) scope, where RTLD_NEXT cannot see it: fall back to its own handle. */
static void *A(const char *n) {
    void *f = dlsym(RTLD_NEXT, n); if (f) return f;
    static void *h; if (!h) h = dlopen("libasound.so.2", RTLD_NOW | RTLD_NOLOAD); if (!h) h = dlopen("libasound.so.2", RTLD_NOW | RTLD_LOCAL);
    return h ? dlsym(h, n) : NULL;
}
#define REAL(ret, name, args) static ret (*real_##name) args; if (!real_##name) real_##name = A(#name); if (!real_##name) return -1

static void reset(void) { g_or = g_frames = g_clip = g_buffers = 0; g_peak = 0; g_hash = 1469598103934665603ULL; }

static void flush(int force) {
    time_t now = time(NULL); if (!force && now == g_last) return; g_last = now;
    const char *(*fname)(snd_pcm_format_t) = A("snd_pcm_format_name");
    int w = 0; switch (g_fmt) { case SND_PCM_FORMAT_S16_LE: w = 16; break; case SND_PCM_FORMAT_S24_3LE: case SND_PCM_FORMAT_S24_LE: w = 24; break; case SND_PCM_FORMAT_S32_LE: w = 32; break; }
    int eff = 0; if (w && g_or) { int tz = __builtin_ctzll(g_or); eff = w - tz; }
    double peak = w ? g_peak / (double)(1ULL << (w - 1)) : 0;
    const char *dir = getenv("ZM2_TAP_DIR"); if (!dir) dir = "/run/zm2";
    char p[160], t[172]; snprintf(p, sizeof p, "%s/tap.%d", dir, (int)getpid()); snprintf(t, sizeof t, "%s.tmp", p);
    FILE *f = fopen(t, "w"); if (!f) return;
    fprintf(f, "writer_tid=%d\ndevice=%s\nformat=%s\nrate=%u\nchannels=%u\nbuffers=%llu\nframes=%llu\nword_bits=%d\neffective_bits=%d\npeak=%.4f\nfullscale=%llu\nhash=%016llx\n",
            g_tid, g_name, g_fmt >= 0 && fname ? fname(g_fmt) : "?", g_rate, g_ch, (unsigned long long)g_buffers, (unsigned long long)g_frames, w, eff, peak,
            (unsigned long long)g_clip, (unsigned long long)g_hash);
    fclose(f); rename(t, p);
}

static void history(void) {   /* one line per finished stream */
    if (!g_frames) return; int w = 0; switch (g_fmt) { case SND_PCM_FORMAT_S16_LE: w = 16; break; case SND_PCM_FORMAT_S24_3LE: case SND_PCM_FORMAT_S24_LE: w = 24; break; case SND_PCM_FORMAT_S32_LE: w = 32; break; }
    int eff = w && g_or ? w - __builtin_ctzll(g_or) : 0; const char *dir = getenv("ZM2_TAP_DIR"); if (!dir) dir = "/run/zm2"; char lp[160]; snprintf(lp, sizeof lp, "%s/tap.log", dir); FILE *f = fopen(lp, "a"); if (!f) return;
    char ts[32]; time_t t = time(NULL); strftime(ts, sizeof ts, "%H:%M:%S", localtime(&t));
    fprintf(f, "%s pid=%d tid=%d dev=%s fmt=%d rate=%u ch=%u frames=%llu word=%d effective_bits=%d peak=%.4f fullscale=%llu\n", ts, (int)getpid(), g_tid, g_name, g_fmt, g_rate, g_ch,
            (unsigned long long)g_frames, w, eff, w ? g_peak / (double)(1ULL << (w - 1)) : 0, (unsigned long long)g_clip); fclose(f);
}
static void scan(const uint8_t *b, size_t frames) {
    size_t n = frames * g_ch; g_frames += frames; g_buffers++; g_tid = (int)syscall(SYS_gettid);
    uint64_t h = g_hash;
    switch (g_fmt) {
    case SND_PCM_FORMAT_S16_LE: for (size_t i = 0; i < n; i++) { int16_t v; memcpy(&v, b + 2 * i, 2); uint16_t u = (uint16_t)v; g_or |= u;
        uint32_t a = v < 0 ? -(int32_t)v : v; if (a > g_peak) g_peak = a; if (v == 32767 || v == -32768) g_clip++; h = (h ^ u) * 1099511628211ULL; } break;
    case SND_PCM_FORMAT_S24_LE: for (size_t i = 0; i < n; i++) { int32_t v; memcpy(&v, b + 4 * i, 4); v = (int32_t)((uint32_t)v << 8) >> 8; uint32_t u = (uint32_t)v & 0xffffff; g_or |= u;
        uint32_t a = v < 0 ? -v : v; if (a > g_peak) g_peak = a; if (v == 0x7fffff || v == -0x800000) g_clip++; h = (h ^ u) * 1099511628211ULL; } break;
    case SND_PCM_FORMAT_S24_3LE: for (size_t i = 0; i < n; i++) { const uint8_t *s = b + 3 * i; int32_t v = (int32_t)((uint32_t)(s[0] | s[1] << 8 | s[2] << 16) << 8) >> 8; uint32_t u = (uint32_t)v & 0xffffff; g_or |= u;
        uint32_t a = v < 0 ? -v : v; if (a > g_peak) g_peak = a; if (v == 0x7fffff || v == -0x800000) g_clip++; h = (h ^ u) * 1099511628211ULL; } break;
    case SND_PCM_FORMAT_S32_LE: for (size_t i = 0; i < n; i++) { int32_t v; memcpy(&v, b + 4 * i, 4); uint32_t u = (uint32_t)v; g_or |= u;
        uint32_t a = v < 0 ? (uint32_t)(-(int64_t)v) : (uint32_t)v; if (a > g_peak) g_peak = a; if (v == INT32_MAX || v == INT32_MIN) g_clip++; h = (h ^ u) * 1099511628211ULL; } break;
    default: { size_t bytes = frames * g_ch * 4; for (size_t i = 0; i < bytes; i++) h = (h ^ b[i]) * 1099511628211ULL; } break;   /* DSD and others: hash only */
    }
    g_hash = h; flush(0);
}

int snd_pcm_open(snd_pcm_t **pcm, const char *name, snd_pcm_stream_t st, int mode) {
    REAL(int, snd_pcm_open, (snd_pcm_t **, const char *, snd_pcm_stream_t, int));
    int r = real_snd_pcm_open(pcm, name, st, mode);
    if (r == 0 && st == SND_PCM_STREAM_PLAYBACK) { pthread_mutex_lock(&mu); snprintf(g_name, sizeof g_name, "%s", name); pthread_mutex_unlock(&mu); }
    return r;
}
int snd_pcm_hw_params(snd_pcm_t *pcm, snd_pcm_hw_params_t *p) {
    REAL(int, snd_pcm_hw_params, (snd_pcm_t *, snd_pcm_hw_params_t *));
    int r = real_snd_pcm_hw_params(pcm, p);
    static snd_pcm_stream_t (*sst)(snd_pcm_t *); if (!sst) sst = A("snd_pcm_stream");
    if (r == 0 && sst && sst(pcm) == SND_PCM_STREAM_PLAYBACK) {
        snd_pcm_format_t f = SND_PCM_FORMAT_UNKNOWN; unsigned rt = 0, ch = 0; int d = 0;
        int (*gf)(const snd_pcm_hw_params_t *, snd_pcm_format_t *) = A("snd_pcm_hw_params_get_format");
        int (*gr)(const snd_pcm_hw_params_t *, unsigned *, int *) = A("snd_pcm_hw_params_get_rate");
        int (*gc)(const snd_pcm_hw_params_t *, unsigned *) = A("snd_pcm_hw_params_get_channels");
        if (gf) gf(p, &f); if (gr) gr(p, &rt, &d); if (gc) gc(p, &ch);
        pthread_mutex_lock(&mu); history(); g_fmt = f; g_rate = rt; g_ch = ch; reset(); flush(1); pthread_mutex_unlock(&mu);
    }
    return r;
}
snd_pcm_sframes_t snd_pcm_writei(snd_pcm_t *pcm, const void *buf, snd_pcm_uframes_t n) {
    REAL(snd_pcm_sframes_t, snd_pcm_writei, (snd_pcm_t *, const void *, snd_pcm_uframes_t));
    snd_pcm_sframes_t r = real_snd_pcm_writei(pcm, buf, n);
    if (r > 0 && g_ch) { pthread_mutex_lock(&mu); scan(buf, (size_t)r); pthread_mutex_unlock(&mu); }
    return r;
}
int snd_pcm_mmap_begin(snd_pcm_t *pcm, const snd_pcm_channel_area_t **areas, snd_pcm_uframes_t *off, snd_pcm_uframes_t *fr) {
    REAL(int, snd_pcm_mmap_begin, (snd_pcm_t *, const snd_pcm_channel_area_t **, snd_pcm_uframes_t *, snd_pcm_uframes_t *));
    int r = real_snd_pcm_mmap_begin(pcm, areas, off, fr); if (r >= 0) g_areas = *areas; return r;
}
snd_pcm_sframes_t snd_pcm_mmap_commit(snd_pcm_t *pcm, snd_pcm_uframes_t off, snd_pcm_uframes_t fr) {
    REAL(snd_pcm_sframes_t, snd_pcm_mmap_commit, (snd_pcm_t *, snd_pcm_uframes_t, snd_pcm_uframes_t));
    if (g_areas && g_ch && fr) {
        const snd_pcm_channel_area_t *a = g_areas; static int (*pw)(snd_pcm_format_t); if (!pw) pw = A("snd_pcm_format_physical_width"); int w = pw ? pw(g_fmt) : 0;
        if (w > 0 && a[0].first == 0 && a[0].step == (unsigned)(w * g_ch)) {   /* interleaved only */
            pthread_mutex_lock(&mu); scan((const uint8_t *)a[0].addr + off * a[0].step / 8, fr); pthread_mutex_unlock(&mu);
        }
    }
    return real_snd_pcm_mmap_commit(pcm, off, fr);
}
int snd_pcm_close(snd_pcm_t *pcm) {
    REAL(int, snd_pcm_close, (snd_pcm_t *));
    pthread_mutex_lock(&mu); if (g_frames) { flush(1); history(); g_frames = 0; } pthread_mutex_unlock(&mu);
    return real_snd_pcm_close(pcm);
}

snd_pcm_sframes_t snd_pcm_mmap_writei(snd_pcm_t *pcm, const void *buf, snd_pcm_uframes_t n) {
    REAL(snd_pcm_sframes_t, snd_pcm_mmap_writei, (snd_pcm_t *, const void *, snd_pcm_uframes_t));
    snd_pcm_sframes_t r = real_snd_pcm_mmap_writei(pcm, buf, n);
    if (r > 0 && g_ch) { pthread_mutex_lock(&mu); scan(buf, (size_t)r); pthread_mutex_unlock(&mu); }
    return r;
}
static void scan_n(void **bufs, size_t frames) {   /* non-interleaved: one buffer per channel */
    unsigned ch = g_ch; uint64_t fr = g_frames, bu = g_buffers; g_ch = 1;
    for (unsigned c = 0; c < ch; c++) if (bufs[c]) scan(bufs[c], frames);
    g_ch = ch; g_frames = fr + frames; g_buffers = bu + 1;
}
snd_pcm_sframes_t snd_pcm_writen(snd_pcm_t *pcm, void **bufs, snd_pcm_uframes_t n) {
    REAL(snd_pcm_sframes_t, snd_pcm_writen, (snd_pcm_t *, void **, snd_pcm_uframes_t));
    snd_pcm_sframes_t r = real_snd_pcm_writen(pcm, bufs, n);
    if (r > 0 && g_ch) { pthread_mutex_lock(&mu); scan_n(bufs, (size_t)r); pthread_mutex_unlock(&mu); }
    return r;
}
snd_pcm_sframes_t snd_pcm_mmap_writen(snd_pcm_t *pcm, void **bufs, snd_pcm_uframes_t n) {
    REAL(snd_pcm_sframes_t, snd_pcm_mmap_writen, (snd_pcm_t *, void **, snd_pcm_uframes_t));
    snd_pcm_sframes_t r = real_snd_pcm_mmap_writen(pcm, bufs, n);
    if (r > 0 && g_ch) { pthread_mutex_lock(&mu); scan_n(bufs, (size_t)r); pthread_mutex_unlock(&mu); }
    return r;
}
