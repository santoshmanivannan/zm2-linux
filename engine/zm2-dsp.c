/* zm2-dsp: optional DSP engine for the ZM2.
 * Sources play into ALSA Loopback (hw:Loopback,0,0). This engine captures
 * hw:Loopback,1,0 and writes the processed stream to the ZM2 DAC:
 *   output=dev0 : hi-res S-Master input (hw:0,0), optionally upsampled 2/4/8x
 *   output=dev3 : pcmdsd-out (hw:0,3), upsampled to 352.8/384 kHz for the
 *                 FPGA DSD Remastering stage
 * Chain (each stage skipped when neutral):
 *   preamp -> parametric EQ -> crossfeed -> stage widener -> upsampler -> tube
 * With every stage neutral the output is bit-exact (integers carried in double).
 * Clock: the loopback runs on the system timer, the DAC on its own crystal.
 * Instead of resampling, the engine trims the loopback's pace ("PCM Rate
 * Shift") so the source feeds at the DAC's real rate. No samples are changed.
 * Config: /etc/zm2/dsp.conf, reloaded on SIGHUP. Status: /run/zm2/dsp. */
#define _GNU_SOURCE
#include <alsa/asoundlib.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <poll.h>
#include <sys/wait.h>
#include <sys/mman.h>
#include <sched.h>

#define CONF "/etc/zm2/dsp.conf"
#define STATUS "/run/zm2/dsp"
#define LOOP_PLAY "/proc/asound/Loopback/pcm0p/sub0/hw_params"
#define MAXEQ 16
#define PER 1024                 /* input frames per period */
#define TAPS 96                  /* polyphase taps per phase */

static volatile sig_atomic_t reload = 1, quit;
static volatile sig_atomic_t user_reload;
static void on_hup(int s) { (void)s; reload = 1; user_reload = 1; }   /* settings changed */
static void on_term(int s) { (void)s; quit = 1; }
static volatile sig_atomic_t release_req;   /* SIGUSR1 from zm2ctl: a source is moving to the DAC directly */
static void on_usr1(int s) { (void)s; release_req = 1; }

/* ---------------- config ---------------- */
typedef struct { char type[4]; double f, g, q; } eqband_t;
typedef struct {
    int output3, up;             /* up: 1,2,4,8 (dev0); dev3 forces 352.8/384 */
    double preamp_db; int neq; eqband_t eq[MAXEQ];
    int crossfeed;               /* 0 off, 1 light, 2 medium, 3 strong */
    int widen;                   /* 0..100 */
    int tube;                    /* 0 off, 1 warm, 2 triode, 3 pentode */
    int dsee, dsee_mult, dsee_drx;
    int hint[4];                 /* per source (spotify, airplay, upnp, other): 0 lossless, 1 lossy/unknown, 2 AAC, 3 MP3 */
    char dcpl[8]; int dynnorm, vinyl;   /* Sony's DC Phase Linearizer (a_low..b_high or ""), Dynamic Normalizer, Vinyl preset 1..4 */
    double headroom_db;          /* attenuation applied after DSEE so its added peaks never clip (default 3 dB) */         /* Sony DSEE Ultimate through the Android sandbox helper; mult 2 or 4 */
} conf_t;
static conf_t C;
static void conf_load(void) {
    conf_t c = {0}; c.up = 1; c.dsee_mult = 4; c.dsee_drx = 1; c.headroom_db = 3; FILE *f = fopen(CONF, "r");
    if (f) { char l[256]; while (fgets(l, sizeof l, f)) {
        char *v = strchr(l, '='); if (!v || l[0] == '#') continue; *v++ = 0; v[strcspn(v, "\n")] = 0;
        if (!strcmp(l, "output")) c.output3 = !strcmp(v, "dev3");
        else if (!strcmp(l, "upsample")) { int u = atoi(v); c.up = u == 2 || u == 4 || u == 8 ? u : 1; }
        else if (!strcmp(l, "preamp")) c.preamp_db = atof(v);
        else if (!strcmp(l, "eq") && c.neq < MAXEQ) { eqband_t *b = &c.eq[c.neq]; if (sscanf(v, "%3[a-z],%lf,%lf,%lf", b->type, &b->f, &b->g, &b->q) == 4) c.neq++; }
        else if (!strcmp(l, "crossfeed")) c.crossfeed = atoi(v);
        else if (!strcmp(l, "widen")) c.widen = atoi(v);
        else if (!strcmp(l, "dsee")) c.dsee = atoi(v) != 0;
        else if (!strcmp(l, "headroom")) { c.headroom_db = atof(v); if (c.headroom_db < 0) c.headroom_db = 0; if (c.headroom_db > 12) c.headroom_db = 12; }
        else if (!strncmp(l, "hint_", 5)) { int k = !strcmp(l + 5, "spotify") ? 0 : !strcmp(l + 5, "airplay") ? 1 : !strcmp(l + 5, "upnp") ? 2 : 3;
            c.hint[k] = !strcmp(v, "lossy") ? 1 : !strcmp(v, "aac") ? 2 : !strcmp(v, "mp3") ? 3 : !strcmp(v, "fun") ? 4 : 0; }
        else if (!strcmp(l, "dsee_drx")) c.dsee_drx = atoi(v) != 0;
        else if (!strcmp(l, "dcpl")) { static const char *ok[6] = {"a_low", "a_std", "a_high", "b_low", "b_std", "b_high"}; c.dcpl[0] = 0; for (int i = 0; i < 6; i++) if (!strcmp(v, ok[i])) snprintf(c.dcpl, sizeof c.dcpl, "%s", v); }
        else if (!strcmp(l, "dynnorm")) c.dynnorm = atoi(v) != 0;
        else if (!strcmp(l, "vinyl")) c.vinyl = !strcmp(v, "standard") ? 1 : !strcmp(v, "arm") ? 2 : !strcmp(v, "turntable") ? 3 : !strcmp(v, "surface") ? 4 : 0;
        else if (!strcmp(l, "dsee_mult")) c.dsee_mult = atoi(v) == 2 ? 2 : 4;
        else if (!strcmp(l, "tube")) c.tube = !strcmp(v, "warm") ? 1 : !strcmp(v, "triode") ? 2 : !strcmp(v, "pentode") ? 3 : 0;
    } fclose(f); }
    C = c;
}

/* ---------------- biquads (RBJ cookbook) ---------------- */
typedef struct { double b0, b1, b2, a1, a2, z1[2], z2[2]; } bq_t;
static void bq_set(bq_t *q, const char *t, double fs, double f, double g, double Q) {
    double A = pow(10, g / 40), w = 2 * M_PI * f / fs, cw = cos(w), sw = sin(w), al = sw / (2 * Q), b0, b1, b2, a0, a1, a2;
    if (!strcmp(t, "ls") || !strcmp(t, "hs")) {
        double sa = 2 * sqrt(A) * al, s = !strcmp(t, "ls") ? 1 : -1;
        b0 = A * ((A + 1) - s * (A - 1) * cw + sa); b1 = s * 2 * A * ((A - 1) - s * (A + 1) * cw); b2 = A * ((A + 1) - s * (A - 1) * cw - sa);
        a0 = (A + 1) + s * (A - 1) * cw + sa; a1 = -s * 2 * ((A - 1) + s * (A + 1) * cw); a2 = (A + 1) + s * (A - 1) * cw - sa;
    } else if (!strcmp(t, "lp")) { b1 = 1 - cw; b0 = b2 = b1 / 2; a0 = 1 + al; a1 = -2 * cw; a2 = 1 - al; }
    else if (!strcmp(t, "hp")) { b1 = -(1 + cw); b0 = b2 = (1 + cw) / 2; a0 = 1 + al; a1 = -2 * cw; a2 = 1 - al; }
    else { b0 = 1 + al * A; b1 = -2 * cw; b2 = 1 - al * A; a0 = 1 + al / A; a1 = -2 * cw; a2 = 1 - al / A; }   /* pk */
    q->b0 = b0 / a0; q->b1 = b1 / a0; q->b2 = b2 / a0; q->a1 = a1 / a0; q->a2 = a2 / a0; memset(q->z1, 0, sizeof q->z1); memset(q->z2, 0, sizeof q->z2);
}
static inline double bq_run(bq_t *q, int ch, double x) {   /* transposed direct form II */
    double y = q->b0 * x + q->z1[ch]; q->z1[ch] = q->b1 * x - q->a1 * y + q->z2[ch]; q->z2[ch] = q->b2 * x - q->a2 * y; return y;
}

/* ---------------- processing state ---------------- */
static bq_t eq[MAXEQ]; static double pre_gain;
static bq_t xf_lp, xf_hp; static double xf_level, xf_buf[2][64]; static int xf_d, xf_pos;   /* crossfeed */
static bq_t wd_hp; static double wd_amt;                                                   /* widener */
static double *phase; static int L; static double hist[2][2 * TAPS]; static int hpos;     /* upsampler: history stored twice so every window is contiguous */
static double tb_a2, tb_a3, tb_dc[2], tb_pole;                                             /* tube */

static double bessel_i0(double x) { double s = 1, t = 1; for (int k = 1; k < 30; k++) { t *= (x / (2 * k)) * (x / (2 * k)); s += t; } return s; }
static void dsp_setup(unsigned in_rate) {
    pre_gain = pow(10, C.preamp_db / 20);
    for (int i = 0; i < C.neq; i++) bq_set(&eq[i], C.eq[i].type, in_rate, C.eq[i].f, C.eq[i].g, C.eq[i].q > 0 ? C.eq[i].q : 0.707);
    /* crossfeed after Bauer: low-passed, slightly delayed opposite channel, direct path shelved to keep tonal balance */
    static const double lvl[4] = {0, -9.5, -6.0, -4.5}, fc[4] = {0, 650, 700, 750};
    if (C.crossfeed > 0 && C.crossfeed < 4) {
        xf_level = pow(10, lvl[C.crossfeed] / 20); bq_set(&xf_lp, "lp", in_rate, fc[C.crossfeed], 0, 0.5);
        bq_set(&xf_hp, "hs", in_rate, fc[C.crossfeed], -20 * log10(1 + xf_level) * 0.5, 0.5);
        xf_d = (int)(in_rate * 0.00028); if (xf_d > 63) xf_d = 63; memset(xf_buf, 0, sizeof xf_buf); xf_pos = 0;
    }
    /* stage widener: lift the side signal above 300 Hz (bass stays centred) */
    wd_amt = C.widen / 100.0 * 0.8; bq_set(&wd_hp, "hp", in_rate, 300, 0, 0.707);
    /* upsampler: Kaiser windowed sinc, TAPS per phase, passband to 0.95 * Nyquist of the input */
    L = C.output3 ? (in_rate % 44100 == 0 ? 352800 : 384000) / in_rate : C.up;
    while (L > 1 && (unsigned long)in_rate * L > 384000) L /= 2;   /* the DAC tops out at 384 kHz */
    if (L < 1) L = 1; if (L > 8) L = 8;
    free(phase); phase = NULL; memset(hist, 0, sizeof hist); hpos = 0;
    if (L > 1) {
        int N = TAPS * L; phase = calloc(N, sizeof(double)); double beta = 14.0, fc2 = 0.5 / L * 0.955, i0b = bessel_i0(beta);
        for (int n = 0; n < N; n++) { double m = n - (N - 1) / 2.0, x = 2 * fc2 * m, s = m == 0 ? 2 * fc2 : sin(M_PI * x) / (M_PI * m);
            double r = 2.0 * n / (N - 1) - 1, w = bessel_i0(beta * sqrt(1 - r * r)) / i0b; phase[(n % L) * TAPS + (TAPS - 1 - n / L)] = s * w * L; }   /* reversed: oldest sample first */
    }
    /* tube: gentle asymmetric curve (2nd harmonic) plus a touch of 3rd, at the output rate */
    static const double h2[4] = {0, 0.010, 0.025, 0.006}, h3[4] = {0, 0.002, 0.004, 0.015};
    tb_a2 = h2[C.tube]; tb_a3 = h3[C.tube]; tb_dc[0] = tb_dc[1] = 0; tb_pole = exp(-2 * M_PI * 5.0 / (in_rate * L));
}
static int g_dsee, g_kind, g_helper, g_fx;   /* g_dsee: DSEE running; g_helper: the Sony helper is in the path (DSEE and/or effects) */
static int fx_wanted(void) { return C.dcpl[0] || C.dynnorm || C.vinyl; }
static void fx_spec(char *b, size_t n) {
    size_t o = 0; b[0] = 0;
    if (C.dcpl[0]) o += snprintf(b + o, n - o, "dcpl=%s,", C.dcpl);
    if (C.dynnorm && o < n) o += snprintf(b + o, n - o, "dyn=1,");
    if (C.vinyl && o < n) o += snprintf(b + o, n - o, "vinyl=%d,", C.vinyl);
    if (o && o < n) b[o - 1] = 0;
}
static int dsp_neutral(void) { return !g_helper && C.preamp_db == 0 && C.neq == 0 && !C.crossfeed && !C.widen && L == 1 && !C.tube; }

/* in: n frames stereo double (full scale +-1). out: n*L frames */
__attribute__((optimize("fast-math")))   /* lets the filter loops vectorise (summation order only) */
static void process(double *in, int n, double *out) {
    for (int i = 0; i < n; i++) {
        double l = in[2 * i] * pre_gain, r = in[2 * i + 1] * pre_gain;
        for (int k = 0; k < C.neq; k++) { l = bq_run(&eq[k], 0, l); r = bq_run(&eq[k], 1, r); }
        if (C.crossfeed) {
            double cl = bq_run(&xf_lp, 0, l), cr = bq_run(&xf_lp, 1, r);
            xf_buf[0][xf_pos] = cl; xf_buf[1][xf_pos] = cr; int d = (xf_pos - xf_d + 64) & 63; xf_pos = (xf_pos + 1) & 63;
            double nl = bq_run(&xf_hp, 0, l) + xf_level * xf_buf[1][d], nr = bq_run(&xf_hp, 1, r) + xf_level * xf_buf[0][d];
            double g = 1 / (1 + xf_level); l = nl * g; r = nr * g;
        }
        if (C.widen) { double s = bq_run(&wd_hp, 0, (l - r) * 0.5) * wd_amt; l += s; r -= s; }
        if (L == 1) { out[2 * i] = l; out[2 * i + 1] = r; continue; }
        hpos = hpos + 1 == TAPS ? 0 : hpos + 1;
        hist[0][hpos] = hist[0][hpos + TAPS] = l; hist[1][hpos] = hist[1][hpos + TAPS] = r;
        const double *wl = hist[0] + hpos + 1, *wr = hist[1] + hpos + 1;   /* TAPS samples, oldest .. newest */
        for (int p = 0; p < L; p++) {
            const double *h = phase + p * TAPS; double al = 0, ar = 0;
            for (int t = 0; t < TAPS; t++) { al += h[t] * wl[t]; ar += h[t] * wr[t]; }
            out[2 * (i * L + p)] = al; out[2 * (i * L + p) + 1] = ar;
        }
    }
    if (C.tube) for (int i = 0; i < n * L * 2; i++) {
        int ch = i & 1; double x = out[i], y = x + tb_a2 * x * x + tb_a3 * x * x * x;
        tb_dc[ch] = tb_pole * tb_dc[ch] + (1 - tb_pole) * y; out[i] = (y - tb_dc[ch]) / (1 + tb_a3);
    }
}

/* ---------------- sample formats ---------------- */
static void to_double(const void *b, snd_pcm_format_t f, int n, double *o) {
    const unsigned char *p = b;
    for (int i = 0; i < n; i++) switch (f) {
        case SND_PCM_FORMAT_S16_LE: o[i] = ((const int16_t *)b)[i] / 32768.0; break;
        case SND_PCM_FORMAT_S24_LE: o[i] = ((((const int32_t *)b)[i]) << 8 >> 8) / 8388608.0; break;
        case SND_PCM_FORMAT_S24_3LE: o[i] = ((int32_t)(p[3 * i] << 8 | p[3 * i + 1] << 16 | (uint32_t)p[3 * i + 2] << 24) >> 8) / 8388608.0; break;
        case SND_PCM_FORMAT_FLOAT_LE: o[i] = ((const float *)b)[i]; break;
        default: o[i] = ((const int32_t *)b)[i] / 2147483648.0;
    }
}
static unsigned long st_gaps, st_clip, st_oxrun, st_cerr, st_blocks; static double st_peak, st_dsee_ms, st_fill_min = 1e9, st_fill_max;
static void to_s32(const double *in, int n, int32_t *o) {
    for (int i = 0; i < n; i++) { double a = fabs(in[i]); if (a > st_peak) st_peak = a; double x = in[i] * 2147483648.0; if (a >= 1.0) st_clip++; o[i] = x >= 2147483647.0 ? 2147483647 : x <= -2147483648.0 ? (int32_t)0x80000000 : (int32_t)llrint(x); }
}

/* ---------------- loopback pace control ---------------- */
static snd_ctl_t *lctl;
static void rate_shift(long v) {
    if (!lctl && snd_ctl_open(&lctl, "hw:Loopback", 0) < 0) return;
    for (int dev = 0; dev < 2; dev++) {
        snd_ctl_elem_value_t *val; snd_ctl_elem_value_alloca(&val);
        snd_ctl_elem_value_set_interface(val, SND_CTL_ELEM_IFACE_PCM); snd_ctl_elem_value_set_name(val, "PCM Rate Shift 100000");
        snd_ctl_elem_value_set_device(val, dev); snd_ctl_elem_value_set_subdevice(val, 0); snd_ctl_elem_value_set_integer(val, 0, v);
        snd_ctl_elem_write(lctl, val);
    }
}

static int src_params(snd_pcm_format_t *fmt, unsigned *rate, unsigned *ch) {
    FILE *f = fopen(LOOP_PLAY, "r"); if (!f) return 0; char b[512]; size_t r = fread(b, 1, sizeof b - 1, f); b[r] = 0; fclose(f);
    if (!strncmp(b, "closed", 6)) return 0;
    char fs[32] = ""; char *p;
    if ((p = strstr(b, "format: "))) sscanf(p + 8, "%31s", fs); if ((p = strstr(b, "rate: "))) sscanf(p + 6, "%u", rate); if ((p = strstr(b, "channels: "))) sscanf(p + 10, "%u", ch);
    *fmt = snd_pcm_format_value(fs); return *fmt != SND_PCM_FORMAT_UNKNOWN && *rate && *ch == 2;
}
static snd_pcm_uframes_t g_last_buf;   /* buffer size the last open_pcm really got */
static int open_pcm(snd_pcm_t **h, const char *dev, snd_pcm_stream_t st, snd_pcm_format_t f, unsigned rate, snd_pcm_uframes_t per, int nper) {
    /* DAC in idle standby: wake it first (about 0.4 s), so the first note isn't lost */
    if (st == SND_PCM_STREAM_PLAYBACK && !strncmp(dev, "hw:0", 4) && access("/run/zm2/dac-standby", F_OK) == 0)
        if (system("/usr/local/lib/zm2/zm2ctl dac wake >/dev/null 2>&1")) {}
    if (snd_pcm_open(h, dev, st, 0) < 0) return -1;
    snd_pcm_hw_params_t *hw; snd_pcm_hw_params_alloca(&hw); snd_pcm_hw_params_any(*h, hw);
    snd_pcm_hw_params_set_access(*h, hw, SND_PCM_ACCESS_RW_INTERLEAVED); snd_pcm_hw_params_set_format(*h, hw, f);
    snd_pcm_hw_params_set_channels(*h, hw, 2); snd_pcm_hw_params_set_rate_resample(*h, hw, 0);
    if (snd_pcm_hw_params_set_rate(*h, hw, rate, 0) < 0) { snd_pcm_close(*h); *h = NULL; return -1; }
    /* buffer first: asking for the period first let the driver pick a tiny buffer at high rates */
    snd_pcm_uframes_t buf = per * nper; snd_pcm_hw_params_set_buffer_size_near(*h, hw, &buf);
    snd_pcm_uframes_t p = buf / nper; snd_pcm_hw_params_set_period_size_near(*h, hw, &p, NULL);
    if (snd_pcm_hw_params(*h, hw) < 0) { snd_pcm_close(*h); *h = NULL; return -1; }
    snd_pcm_hw_params_get_buffer_size(hw, &buf); g_last_buf = buf;
    return 0;
}
static void status(const char *state, snd_pcm_format_t f, unsigned in, unsigned out, long shift) {
    FILE *s = fopen(STATUS ".tmp", "w"); if (!s) return;
    char fx[64] = "-"; if (g_fx) fx_spec(fx, sizeof fx);
    fprintf(s, "effects=%s\n", fx);
    fprintf(s, "state=%s\ndsee_active=%d\nkind=%d\ninput=%s %u\noutput=%s %u\nneutral=%d\nshift=%ld\n", state, g_dsee, g_kind, f == SND_PCM_FORMAT_UNKNOWN ? "-" : snd_pcm_format_name(f), in, C.output3 ? "dev3" : "dev0", out, dsp_neutral(), shift);
    fclose(s); rename(STATUS ".tmp", STATUS);
}

/* Is the loopback clocked by the DAC (zm2 aloop with timer_source)? Then both ends share one clock:
 * no pacing is needed, but the loopback only moves while the DAC (hw:0,0) is running. */
static int ext_clock(void) {
    char b[64] = ""; FILE *f = fopen("/sys/module/snd_aloop/parameters/timer_source", "r"); if (!f) return 0;
    if (!fgets(b, sizeof b, f)) b[0] = 0; fclose(f);
    return b[0] && b[0] != '\n' && b[0] != ',' && strncmp(b, "(null)", 6);
}

/* wake on loopback events instead of polling: aloop notifies "PCM Slave Active" when a source starts */
static snd_ctl_t *ectl;
static void events_open(void) {
    if (snd_ctl_open(&ectl, "hw:Loopback", SND_CTL_NONBLOCK) < 0) { ectl = NULL; return; }
    for (int dev = 0; dev < 2; dev++) {
        snd_ctl_elem_value_t *v; snd_ctl_elem_value_alloca(&v);
        snd_ctl_elem_value_set_interface(v, SND_CTL_ELEM_IFACE_PCM); snd_ctl_elem_value_set_name(v, "PCM Notify");
        snd_ctl_elem_value_set_device(v, dev); snd_ctl_elem_value_set_subdevice(v, 0); snd_ctl_elem_value_set_boolean(v, 0, 1);
        snd_ctl_elem_write(ectl, v);
    }
    snd_ctl_subscribe_events(ectl, 1);
}
static void events_wait(int ms) {
    if (!ectl) { usleep(ms * 1000); return; }
    struct pollfd pf; snd_ctl_poll_descriptors(ectl, &pf, 1); poll(&pf, 1, ms);
    snd_ctl_event_t *ev; snd_ctl_event_alloca(&ev); while (snd_ctl_read(ectl, ev) > 0) {}
}

/* which program is feeding the loopback: 0 Spotify, 1 AirPlay, 2 UPnP, 3 other (Roon etc.) */
static int src_kind(void) {
    char b[1024], p[64], c[512] = ""; FILE *f = fopen("/proc/asound/Loopback/pcm0p/sub0/status", "r"); if (!f) return 3;
    size_t r = fread(b, 1, sizeof b - 1, f); b[r] = 0; fclose(f);
    char *o = strstr(b, "owner_pid"); if (!o || !(o = strchr(o, ':'))) return 3; int pid = atoi(o + 1);
    snprintf(p, sizeof p, "/proc/%d/status", pid); if ((f = fopen(p, "r"))) { r = fread(b, 1, sizeof b - 1, f); b[r] = 0; fclose(f); char *t = strstr(b, "Tgid:"); if (t) pid = atoi(t + 5); }
    snprintf(p, sizeof p, "/proc/%d/cmdline", pid); if ((f = fopen(p, "r"))) { r = fread(c, 1, sizeof c - 1, f); fclose(f); for (size_t i = 0; i < r; i++) if (!c[i]) c[i] = ' '; c[r] = 0; }
    return strstr(c, "soloist") ? 0 : strstr(c, "shairport") ? 1 : strstr(c, "mpd") ? 2 : 3;
}

/* ---- DSEE Ultimate: Sony's own library, run unmodified in the Android sandbox (dsee-helper) ----
 * float32 stereo in, float32 stereo out at mult x the rate, in lockstep blocks of PER frames. */
static pid_t dsee_pid; static int dsee_w = -1, dsee_r = -1;
static void dsee_stop(void) {
    if (dsee_w >= 0) close(dsee_w); if (dsee_r >= 0) close(dsee_r); dsee_w = dsee_r = -1;
    if (dsee_pid > 0) { kill(dsee_pid, SIGTERM); waitpid(dsee_pid, NULL, 0); dsee_pid = 0; }
}
static int dsee_start(unsigned rate, int mult, int hint, int dsx) {   /* dsx 0: no DSEE, mult 1, only the effects */
    int a[2], b[2]; if (pipe(a) < 0) return -1; if (pipe(b) < 0) { close(a[0]); close(a[1]); return -1; }
    pid_t p = fork(); if (p < 0) return -1;
    if (p == 0) {
        dup2(a[0], 0); dup2(b[1], 1); close(a[0]); close(a[1]); close(b[0]); close(b[1]);
        char r[16], m[8]; snprintf(r, sizeof r, "%u", rate); snprintf(m, sizeof m, "%d", mult);
        /* Sony's own codes. hint: 0 lossless, 1 lossy/unknown (what Sony uses for third-party apps), 2 AAC 256, 3 MP3 */
        const char *dr = "-", *dcode = "0", *dbps = "256000", *xc = "-1", *xk = "-1";
        if (hint == 0) { dr = rate == 48000 ? "/vendor/etc/DrangeparaPCM48.bin" : "/vendor/etc/DrangeparaPCM441.bin"; xc = "16"; }
        else if (hint == 1 || hint == 4) { dr = "/vendor/etc/DrangeparaMP3_192.bin"; dcode = "3"; dbps = "320000"; }   /* deliberate: Sony skips this stage for unknown codecs; borrow the MP3 192 tuning */
        else if (hint == 2) { dr = "/vendor/etc/DrangeparaAAC256.bin"; dcode = "2"; xc = "3"; xk = "256"; }
        else if (hint == 3) { dr = "/vendor/etc/DrangeparaMP3_192.bin"; dcode = "3"; dbps = "320000"; xc = "2"; xk = "320"; }
        if (!C.dsee_drx) dr = "-";
        char fx[64]; fx_spec(fx, sizeof fx);
        execl("/root/android/run-android", "run-android", "dsee-helper", r, m, dsx ? "/vendor/etc/DseeAi_ICX1295.bin" : "-", dsx ? "/vendor/etc/DseeAi_ICX1295.dcfg" : "-", dr, dcode, dbps, "16", xc, xk, fx, (char *)NULL);
        _exit(127);
    }
    close(a[0]); close(b[1]); dsee_pid = p; dsee_w = a[1]; dsee_r = b[0];
    /* prove it works before trusting it with music: one block of silence must come back at the right size */
    static float z[PER * 2], back[PER * 2 * 4];
    struct pollfd pf = {dsee_r, POLLIN, 0};
    if (write(dsee_w, z, sizeof z) != (ssize_t)sizeof z || poll(&pf, 1, 4000) <= 0) { dsee_stop(); return -1; }
    size_t need = (size_t)PER * 2 * 4 * mult, got = 0;
    while (got < need) { if (poll(&pf, 1, 2000) <= 0) { dsee_stop(); return -1; } ssize_t k = read(dsee_r, (char *)back + got, need - got); if (k <= 0) { dsee_stop(); return -1; } got += k; }
    return 0;
}
/* one block through DSEE: n frames in d (double, interleaved) -> n*mult frames back in d. 0 on success */
static int dsee_block(double *d, int n, int mult, float *fb) {
    for (int i = 0; i < n * 2; i++) fb[i] = (float)d[i];
    size_t want = (size_t)n * 8, done = 0;
    while (done < want) { ssize_t k = write(dsee_w, (char *)fb + done, want - done); if (k <= 0) return -1; done += k; }
    want = (size_t)n * mult * 8; done = 0; struct pollfd pf = {dsee_r, POLLIN, 0};
    while (done < want) { if (poll(&pf, 1, 1000) <= 0) return -1; ssize_t k = read(dsee_r, (char *)fb + done, want - done); if (k <= 0) return -1; done += k; }
    for (int i = 0; i < n * mult * 2; i++) d[i] = fb[i];
    return 0;
}

/* fades: the output runs DELAY_MS behind the input, so when a source stops (pause in
 * the app, end of stream) the last DELAY_MS of music can be faded out before the gap,
 * and sound that resumes after a pause fades in. Steady state gain is exactly 1. */
#define DELAY_MS 60      /* look-ahead: the output runs this far behind the input */
#define FADE_MS 30       /* fade applied just before a gap and just after one */
#define LINGER_MS 4000   /* keep the DAC (and DSEE) open this long after a source closes: track changes stay seamless */
#define QUIET 1e-5       /* -100 dB: DSEE's tail never reaches exact zero */
static int sum_silent(const double *d, int n) { for (int i = 0; i < n; i++) if (d[i] != 0) return 0; return 1; }
static int quiet(const double *d, int n) { for (int i = 0; i < n; i++) if (fabs(d[i]) > QUIET) return 0; return 1; }
/* Sound stopped abruptly (pause, stream closed): fade the last F frames of real sound still waiting in the
 * look-ahead ring. A track that already ended in silence is left untouched: there is nothing above QUIET to fade. */
__attribute__((unused)) static void ring_fade_tail(double *ring, int RN, int rw, int F, int maxback) {
    int k = 0, pos = (rw - 1 + RN) % RN;
    while (k < maxback && fabs(ring[2 * pos]) <= QUIET && fabs(ring[2 * pos + 1]) <= QUIET) { pos = (pos - 1 + RN) % RN; k++; }
    if (k >= maxback) return;
    if (F > maxback - k) F = maxback - k;
    for (int i = 0; i < F; i++) { double g = (double)i / F; ring[2 * pos] *= g; ring[2 * pos + 1] *= g; pos = (pos - 1 + RN) % RN; }
}

int main(void) {
    mlockall(MCL_CURRENT | MCL_FUTURE);
    { struct sched_param sp = { .sched_priority = 40 }; if (getenv("ZM2_NO_RT") == NULL) sched_setscheduler(0, SCHED_FIFO, &sp); }   /* real-time; dsee-helper inherits it */   /* never wait on the SD card for a page while audio is running */
    signal(SIGPIPE, SIG_IGN); signal(SIGHUP, on_hup); signal(SIGUSR1, on_usr1); signal(SIGTERM, on_term); signal(SIGINT, on_term); mkdir("/run/zm2", 0755);
    events_open();
    while (!quit) {
        if (reload) { reload = 0; conf_load(); }
        if (release_req) {   /* let go of the DAC and stay off it for 1.5 s, while the source moves over (zm2route) */
            release_req = 0; status("idle", SND_PCM_FORMAT_UNKNOWN, 0, 0, 0);
            for (int i = 0; i < 30 && !quit && !release_req; i++) { struct timespec ts = { 0, 50000000 }; nanosleep(&ts, NULL); }
            continue;
        }
        snd_pcm_format_t f; unsigned rate = 0, ch = 0;
        if (!src_params(&f, &rate, &ch)) { status("idle", SND_PCM_FORMAT_UNKNOWN, 0, 0, 0); events_wait(5000); continue; }
        static int dsee_failed; if (user_reload) { user_reload = 0; dsee_failed = 0; }   /* new settings: give the helper another chance */
        int M = 1; g_dsee = g_helper = g_fx = 0; int kind = src_kind(); g_kind = kind;
        /* Sony's rule: DSEE only on 44.1/48 kHz. "fun" (hint 4): the strong lossy tuning at any rate up to 192 kHz
         * (the library accepts 88.2/96 -> 2x and 176.4/192 -> 1x; Sony's own app never does this). */
        int dm = (rate == 44100 || rate == 48000) ? C.dsee_mult : 0;
        if (C.hint[kind] == 4 && !dm) dm = (rate == 88200 || rate == 96000) ? 2 : (rate == 176400 || rate == 192000) ? 1 : 0;
        if (C.dsee && !dsee_failed && dm) {
            if (dsee_start(rate, dm, C.hint[kind], 1) == 0) { M = dm; g_dsee = g_helper = 1; g_fx = fx_wanted(); } else dsee_failed = 1;   /* fall back to the plain path */
        } else if (fx_wanted() && !dsee_failed) {   /* no DSEE at this rate (or it's off): the helper runs just the effects */
            if (dsee_start(rate, 1, C.hint[kind], 0) == 0) { g_helper = g_fx = 1; } else dsee_failed = 1;
        }
        unsigned erate = rate * M;                 /* rate the rest of the chain runs at */
        dsp_setup(erate); unsigned orate = erate * L;
        snd_pcm_t *cap = NULL, *out = NULL;
        int ext = ext_clock(); if (ext) C.output3 = 0;   /* the clock comes from hw:0,0 */
        /* on the DAC clock both loopback ends must match the DAC's block length (Linux 6.18 enforces it): 20 ms */
        if (open_pcm(&cap, "hw:Loopback,1,0", SND_PCM_STREAM_CAPTURE, f, rate, ext ? rate / 50 : PER, ext ? 8 : 4) < 0) { usleep(100000); continue; }
        if (open_pcm(&out, C.output3 ? "hw:0,3" : "hw:0,0", SND_PCM_STREAM_PLAYBACK, SND_PCM_FORMAT_S32_LE, orate, ext ? orate / 50 : orate / 20, ext ? 8 : 4) < 0) {   /* DAC clock: 20 ms blocks, the same as every source */
            status("output busy", f, rate, orate, 0); snd_pcm_close(cap); dsee_stop(); sleep(1); continue; }
        int fb = snd_pcm_format_physical_width(f) / 8 * 2, OP = PER * M * L;
        long obuf = (long)g_last_buf, target = obuf / 2;          /* keep the DAC buffer half full */
        if (obuf < OP * 2) fprintf(stderr, "zm2-dsp: DAC buffer only %ld frames for %d-frame blocks\n", obuf, OP);
        float *df = malloc((size_t)PER * M * 2 * sizeof(float));
        void *ib = malloc(PER * fb); double *d = malloc((size_t)PER * M * 2 * sizeof(double)), *o = malloc(OP * 2 * sizeof(double)); int32_t *ob = malloc(OP * 2 * 4);
        /* look-ahead ring in output frames */
        int D = (int)((long)orate * DELAY_MS / 1000 / OP + 1) * OP, RN = D + OP; double *ring = calloc((size_t)RN * 2, sizeof(double)); int rw = D, rr = 0;   /* starts D frames of silence ahead */
        int F = orate * FADE_MS / 1000, fadein = -1, prev_quiet = 1, silent_n = 0, gone = 0, rderr = 0;
        double hg = g_helper ? pow(10, -C.headroom_db / 20) : 1;   /* plain gain, no limiter: dynamics untouched */
        long shift = 100000; double integ = 0, fill_avg = -1; int chk = 0; rate_shift(shift);
        memset(ob, 0, OP * 2 * 4); for (long lead = 0; lead + OP <= target; lead += OP) snd_pcm_writei(out, ob, OP);   /* silence lead up to the target fill */
        snd_pcm_start(cap);     /* capture must be running before we wait on it (wait alone never starts it) */
        status("running", f, rate, orate, shift);
        int stopping = 0;
        while (!quit) {
            int n;
            if (!stopping) {
                if (ext && snd_pcm_wait(cap, 300) == 0) {      /* no data: the DAC stopped ticking (underrun). Restart it */
                    if (snd_pcm_state(cap) != SND_PCM_STATE_RUNNING) { snd_pcm_prepare(cap); snd_pcm_start(cap); }
                    if (snd_pcm_state(out) != SND_PCM_STATE_RUNNING) { st_oxrun++; snd_pcm_prepare(out); memset(ob, 0, OP * 2 * 4); for (long lead = 0; lead + OP <= target; lead += OP) snd_pcm_writei(out, ob, OP); }
                    if (!src_params(&f, &rate, &ch) && ++gone > 40) break;
                    continue;
                }
                snd_pcm_sframes_t r = snd_pcm_readi(cap, ib, PER);
                if (r < 0) { st_cerr++; snd_pcm_recover(cap, r, 1); if (++rderr > 100) break; usleep(2000); continue; }
                rderr = 0; n = r; to_double(ib, f, n * 2, d);
            } else { n = PER; memset(d, 0, PER * 2 * sizeof(double)); }
            int silent = sum_silent(d, n * 2);
            if (g_helper) {
                if (stopping) memset(d, 0, (size_t)n * M * 2 * sizeof(double));
                else if (({ struct timespec t0, t1; clock_gettime(CLOCK_MONOTONIC, &t0); int rc = dsee_block(d, n, M, df); clock_gettime(CLOCK_MONOTONIC, &t1); double ms = (t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6; if (ms > st_dsee_ms) st_dsee_ms = ms; rc; }) < 0) { dsee_failed = 1; reload = 1; memset(d, 0, (size_t)n * M * 2 * sizeof(double)); }   /* helper died: reopen without it */
                n *= M;
            }
            if (silent && silent_n == 0 && st_blocks > 0) st_gaps++;   /* sound -> digital silence while the source is open: source-side dropout or a real gap */
            silent_n = silent ? silent_n + 1 : 0;
            process(d, n, o);
            int nq = quiet(o, n * L * 2);
            prev_quiet = nq;
            for (int i = 0; i < n * L; i++) {
                double g = 1;
                if (fadein >= 0 && (fadein > 0 || fabs(o[2 * i]) > QUIET || fabs(o[2 * i + 1]) > QUIET)) { g = (double)fadein / F; if (++fadein >= F) fadein = -1; }
                g *= hg; ring[2 * rw] = o[2 * i] * g; ring[2 * rw + 1] = o[2 * i + 1] * g; rw = (rw + 1) % RN;
            }
            for (int i = 0; i < n * L; i++) { o[2 * i] = ring[2 * rr]; o[2 * i + 1] = ring[2 * rr + 1]; rr = (rr + 1) % RN; }
            to_s32(o, n * L * 2, ob);
            for (snd_pcm_sframes_t done = 0; done < n * L;) {
                snd_pcm_sframes_t w = snd_pcm_writei(out, ob + done * 2, n * L - done);
                if (w < 0) { st_oxrun++; if (snd_pcm_recover(out, w, 1) < 0) break;
                    if (ext) { static int32_t z[2048]; for (long lead = 0; lead + OP <= target; lead += 1024) snd_pcm_writei(out, z, 1024); }   /* locked clocks never refill by themselves: restore the cushion */
                    continue; } done += w;
            }
            if (release_req && !stopping) stopping = D / OP + 1;   /* a source moves to the DAC: soft stop and release */
            if (stopping) { if (--stopping == 0) break; continue; }
            if (reload) { prev_quiet = 1; stopping = D / OP + 1; continue; }   /* settings changed: soft stop, then reopen with the new chain */
            /* pace: keep the DAC buffer half full by nudging the loopback clock (+-0.2%) */
            snd_pcm_sframes_t dl = 0;
            if (snd_pcm_delay(out, &dl) == 0) {
                if (dl < st_fill_min) st_fill_min = dl; if (dl > st_fill_max) st_fill_max = dl;
                if (++st_blocks % 40 == 0) { FILE *sf = fopen("/run/zm2/dsp-stats.tmp", "w"); if (sf) { fprintf(sf, "gaps=%lu clipped=%lu peak=%.3f out_xruns=%lu cap_errs=%lu dsee_max_ms=%.1f fill=%.0f..%.0f/%ld shift=%ld ext=%d blocks=%lu\n", st_gaps, st_clip, st_peak, st_oxrun, st_cerr, st_dsee_ms, st_fill_min, st_fill_max, obuf, shift, ext, st_blocks); fclose(sf); rename("/run/zm2/dsp-stats.tmp", "/run/zm2/dsp-stats"); } st_peak = 0; st_dsee_ms = 0; st_fill_min = 1e9; st_fill_max = 0; }
                /* loopback "rate shift": a LARGER value makes the source side run SLOWER.
                 * Buffer too full -> slow the source; too empty -> speed it up. Uses a smoothed fill level. */
                fill_avg = fill_avg < 0 ? dl : fill_avg * 0.97 + dl * 0.03;
                double err = (fill_avg - target) / OP; integ += err * 0.01; if (integ > 100) integ = 100; if (integ < -100) integ = -100;
                long ns = 100000 + (long)(err * 25 + integ); if (ns < 99800) ns = 99800; if (ns > 100200) ns = 100200;
                if (ext) ns = 100000;                 /* DAC-clocked loopback: nothing to correct */
                if (ns != shift) { shift = ns; rate_shift(shift); }
            }
            /* source closed? linger (track changes reopen within a moment). Changed format, or gone for good: soft stop and release */
            if (++chk % 4 == 0) { snd_pcm_format_t f2; unsigned r2 = 0, c2 = 0;
                if (!src_params(&f2, &r2, &c2)) { gone += 4; if ((long)gone * PER * 1000 / rate > LINGER_MS) { stopping = D / OP + 1; } }
                else if (f2 != f || r2 != rate) { stopping = D / OP + 1; }
                else { gone = 0; if (g_helper && src_kind() != kind) stopping = D / OP + 1;   /* another source took over: restart with its DSEE tuning */
                       else if (silent_n * PER > (int)rate * 60) break; } }   /* a minute of silence: release the DAC */
        }
        snd_pcm_drain(out); snd_pcm_close(out); snd_pcm_close(cap); free(ib); free(d); free(df); free(o); free(ob); free(ring); rate_shift(100000); dsee_stop(); g_dsee = g_helper = g_fx = 0;
    }
    return 0;
}
