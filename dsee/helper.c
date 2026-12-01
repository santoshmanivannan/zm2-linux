/* dsee-helper: stream audio through Sony's DSEE Ultimate (DPF DSX) inside the Android sandbox.
 * Calls Sony's library unmodified through its exported C entry points.
 * usage: dsee-helper <in_fs> <mult 1|2|4> <model.bin> <model.dcfg> [drange.bin|-] [drx_codec 0 lossless,2 aac,3 mp3] [bps] [src_bits] [dsx_codec] [dsx_kbps]
 * With a Drangepara file the dynamic-range stage (DPF DRX) runs first, at the input rate, as on Sony's Android.
 * stdin : float32 interleaved stereo at in_fs (+-1.0)
 * stdout: float32 interleaved stereo at in_fs*mult
 * stderr: one info line, then errors */
typedef unsigned long size_t; typedef long ssize_t;
void *dlopen(const char *, int); void *dlsym(void *, const char *); char *dlerror(void);
ssize_t read(int, void *, size_t); ssize_t write(int, const void *, size_t);
int open(const char *, int, ...); int close(int);
void *calloc(size_t, size_t); void *memset(void *, int, size_t); void *memcpy(void *, const void *, size_t);
int snprintf(char *, size_t, const char *, ...); int mlockall(int); size_t strlen(const char *); int atoi(const char *);
static void err(const char *s) { write(2, s, strlen(s)); }
static int readall(int fd, void *b, size_t n) { size_t g = 0; while (g < n) { ssize_t r = read(fd, (char *)b + g, n - g); if (r <= 0) return (int)g; g += r; } return (int)g; }
static int writeall(int fd, const void *b, size_t n) { size_t g = 0; while (g < n) { ssize_t r = write(fd, (const char *)b + g, n - g); if (r <= 0) return -1; g += r; } return 0; }

#define W1 0x180000   /* library asks for >= 0x13d2c8 */
#define W2 0x40000    /* >= 0x30000 */
struct unit { void *w1, *w2; };
struct io {                       /* ST_EFFECT_AUDIO_DATA, 648 bytes */
    int h0, h1;                   /* 1, 24 */
    float *in[24];                /* +8 */
    float *out[24];               /* +200 */
    int ch, frames, bits, vbits, z408, is_float, z416, fs;   /* +392.. */
    int map[24];                  /* +424: 3,4,1,1,... */
    int o_ch, o_frames, o_meta[6], o_map[24];                /* +520.. filled by the library */
};
int main(int argc, char **argv, char **envp) {
    char m[256];
    if (argc < 5) { err("usage: dsee-helper in_fs mult model.bin model.dcfg [codec] [kbps]\n"); return 2; }
    int fs = atoi(argv[1]), mult = atoi(argv[2]), codec = -1, kbps = -1;
    const char *drf = argc > 5 && argv[5][0] != '-' ? argv[5] : 0;
    int dcode = argc > 6 ? atoi(argv[6]) : 0, dbps = argc > 7 ? atoi(argv[7]) : 256000, dbits = argc > 8 ? atoi(argv[8]) : 16;
    if (argc > 9) codec = atoi(argv[9]);      /* Sony's DSX codec code: 16 lossless, 3 AAC, 2 MP3, -1 unknown */
    if (argc > 10) kbps = atoi(argv[10]);     /* average bitrate in kbps for lossy, -1 otherwise */
    void *h = dlopen("libIzmEffectProcessor.so", 2);
    if (!h) { snprintf(m, sizeof m, "dlopen: %s\n", dlerror()); err(m); return 1; }
    int (*Init)(struct unit *, void *, size_t, void *, size_t) = dlsym(h, "EffectInitDPFDSX");
    int (*Set)(struct unit *, void *, size_t, int) = dlsym(h, "EffectSetParamDPFDSX");
    int (*Exec)(struct unit *, struct io *) = dlsym(h, "EffectExecuteDPFDSX");
    int (*Delay)(struct unit *) = dlsym(h, "EffectGetDelaySizeDPFDSX");
    if (!Init || !Set || !Exec || !Delay) { err("missing DSX symbols\n"); return 1; }

    /* ---- dynamic range stage (optional) ---- */
    struct unit du = {0}; int drx = 0;
    int (*DInit)(struct unit *, void *, size_t, void *, size_t) = dlsym(h, "EffectInitDPFDRX");
    int (*DSet)(struct unit *, void *, size_t, int) = dlsym(h, "EffectSetParamDPFDRX");
    int (*DExec)(struct unit *, struct io *) = dlsym(h, "EffectExecuteDPFDRX");
    int (*DDelay)(struct unit *) = dlsym(h, "EffectGetDelaySizeDPFDRX");
    if (drf && DInit && DSet && DExec) {
        void *d1 = calloc(1, 0x120000), *d2 = calloc(1, 0x10000);   /* library asks for >= 0x10c2b0 and >= 0x8bd0 */
        int *dp = calloc(1, 0x68260);                                /* {fs, codec, bps, source bits} + coefficient file */
        int r2 = DInit(&du, d1, 0x120000, d2, 0x10000);
        int dfd = open(drf, 0);
        if (r2 || dfd < 0 || readall(dfd, dp + 4, 0x68250) != 0x68250) { snprintf(m, sizeof m, "drx: init %d or coefficient file unreadable, stage off\n", r2); err(m); }
        else {
            dp[0] = fs; dp[1] = dcode; dp[2] = dbps; dp[3] = dbits;
            r2 = DSet(&du, dp, 0x68260, 1);
            if (r2) { snprintf(m, sizeof m, "drx: setparam %d, stage off\n", r2); err(m); } else drx = 1;
        }
        if (dfd >= 0) close(dfd);
    }
    struct unit u = {0}; void *w1 = calloc(1, W1), *w2 = calloc(1, W2);
    int r = Init(&u, w1, W1, w2, W2); if (r) { snprintf(m, sizeof m, "init: %d\n", r); err(m); return 1; }

    int *p = calloc(1, 0xeaa8);                 /* 18 ints + 15000-int model */
    int dc[5] = {0}; int fd = open(argv[4], 0); if (fd < 0 || readall(fd, dc, 20) != 20) { err("dcfg read failed\n"); return 1; } close(fd);
    fd = open(argv[3], 0); if (fd < 0 || readall(fd, p + 18, 60000) != 60000) { err("model read failed\n"); return 1; } close(fd);
    p[0] = 3; p[1] = 2; p[2] = fs; p[3] = fs * mult;
    p[4] = codec; p[5] = codec < 0 ? -1 : fs; p[6] = -1; p[7] = kbps;
    p[8] = dc[0]; p[9] = dc[1]; p[10] = dc[2]; p[11] = 0; p[12] = dc[3]; p[13] = dc[4];
    r = Set(&u, p, 0xeaa8, 1); if (r) { snprintf(m, sizeof m, "setparam: %d\n", r); err(m); return 1; }

    int *g = (int *)((char *)w1 + 0x1e6a4);    /* geometry the library computed */
    int nch = *(int *)((char *)w1 + 0x1d594), fin = g[80], fout = g[81];
    snprintf(m, sizeof m, "dsee: fs %d -> %d, ch %d, frame %d -> %d, delay %d, drx %d (delay %d)\n", fs, fs * mult, nch, fin, fout, Delay(&u), drx, drx && DDelay ? DDelay(&du) : 0); err(m);
    if (fin <= 0 || fin > 65536) { err("bad frame size\n"); return 1; }

    /* Lock everything into RAM, then run both stages once on noise so every code path and table is paged in
     * before music arrives. The libraries live on loop-mounted images on the SD card: a first-touch page fault
     * there stalled a block for 300 ms. */
    mlockall(3);
    int K = 1; while (fin * K < 1024) K++;      /* ~1024 input frames per call */
    int N = fin * K, cap = N * 16;
    if (drx && N != 1024) { err("drx needs 1024-frame blocks, stage off\n"); drx = 0; }
    float *dl = calloc(N * 4, 4), *dr = calloc(N * 4, 4);
    float *ib = calloc(N * 2, 4), *l = calloc(N, 4), *rr = calloc(N, 4), *ol = calloc(cap, 4), *orr = calloc(cap, 4), *ob = calloc(cap * 2, 4);
    struct io x;
    {   unsigned seed = 12345; float *wl = calloc(N, 4), *wr = calloc(N, 4);
        for (int pass = 0; pass < 24; pass++) {
            for (int i = 0; i < N; i++) { seed = seed * 1664525u + 1013904223u; wl[i] = wr[i] = ((int)(seed >> 8) % 20000 - 10000) / 40000.0f * (pass < 20 ? 1 : 0); }
            float *sl = wl, *sr = wr;
            if (drx) { memset(&x, 0, sizeof x); x.h0 = 1; x.h1 = 24; x.in[0] = wl; x.in[1] = wr; x.out[0] = dl; x.out[1] = dr; x.ch = 2; x.frames = N; x.bits = 32; x.vbits = 32; x.is_float = 1; x.fs = fs;
                x.map[0] = 3; x.map[1] = 4; for (int i = 2; i < 24; i++) x.map[i] = 1; if (DExec(&du, &x) == 0) { sl = dl; sr = dr; } }
            memset(&x, 0, sizeof x); x.h0 = 1; x.h1 = 24; x.in[0] = sl; x.in[1] = sr; x.out[0] = ol; x.out[1] = orr; x.ch = 2; x.frames = N; x.bits = 32; x.vbits = 32; x.is_float = 1; x.fs = fs;
            x.map[0] = 3; x.map[1] = 4; for (int i = 2; i < 24; i++) x.map[i] = 1; Exec(&u, &x);
        }   /* the last passes are silence, so the stages' internal state has decayed again before the stream starts */
    }
    for (;;) {
        int got = readall(0, ib, (size_t)N * 8); if (got <= 0) break;
        if (got < N * 8) memset((char *)ib + got, 0, (size_t)N * 8 - got);
        for (int i = 0; i < N; i++) { l[i] = ib[2 * i]; rr[i] = ib[2 * i + 1]; }
        float *sl = l, *sr = rr;
        if (drx) {
            memset(&x, 0, sizeof x); x.h0 = 1; x.h1 = 24; x.in[0] = l; x.in[1] = rr; x.out[0] = dl; x.out[1] = dr;
            x.ch = 2; x.frames = N; x.bits = 32; x.vbits = 32; x.is_float = 1; x.fs = fs;
            x.map[0] = 3; x.map[1] = 4; for (int i = 2; i < 24; i++) x.map[i] = 1;
            r = DExec(&du, &x); if (r) { snprintf(m, sizeof m, "drx execute: %d, stage off\n", r); err(m); drx = 0; } else { sl = dl; sr = dr; }
        }
        memset(&x, 0, sizeof x); x.h0 = 1; x.h1 = 24; x.in[0] = sl; x.in[1] = sr; x.out[0] = ol; x.out[1] = orr;
        x.ch = 2; x.frames = N; x.bits = 32; x.vbits = 32; x.is_float = 1; x.fs = fs;
        x.map[0] = 3; x.map[1] = 4; for (int i = 2; i < 24; i++) x.map[i] = 1;
        r = Exec(&u, &x); if (r) { snprintf(m, sizeof m, "execute: %d\n", r); err(m); return 1; }
        int on = x.o_frames; if (on <= 0 || on > cap) { snprintf(m, sizeof m, "bad out frames %d\n", on); err(m); return 1; }
        for (int i = 0; i < on; i++) { ob[2 * i] = ol[i]; ob[2 * i + 1] = orr[i]; }
        if (writeall(1, ob, (size_t)on * 8)) break;
        if (got < N * 8) break;
    }
    return 0;
}
