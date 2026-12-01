/* zm2-batd: battery metrics for the ZM2 UI.
 * The LC709204 gauge has no current sensor, so drain is measured from the
 * fall of its 0.1% "indicator to empty" register (ITE, reg 0x0F) over time.
 * Writes /run/zm2/bat (key=value) and keeps per-source averages in
 * /var/lib/zm2/batstats (saved every 30 min and on exit). */
#include <ctype.h>
#include <glob.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define CAP_MAH 3000.0
#define PERIOD 20
#define RING 360            /* 2 h of samples */
#define STATS "/var/lib/zm2/batstats"
#define OUT "/run/zm2/bat"

static char regs_path[256];
static volatile sig_atomic_t stop;
static void on_sig(int s) { (void)s; stop = 1; }

static int rd(const char *p, char *b, size_t n) { FILE *f = fopen(p, "r"); if (!f) return -1; size_t r = fread(b, 1, n - 1, f); b[r] = 0; fclose(f); return (int)r; }
static int rd_int(const char *p, int def) { char b[64]; return rd(p, b, sizeof b) > 0 ? atoi(b) : def; }
static void rd_str(const char *p, char *o, size_t n, const char *def) { char b[128]; if (rd(p, b, sizeof b) > 0) { b[strcspn(b, "\n")] = 0; snprintf(o, n, "%s", b); } else snprintf(o, n, "%s", def); }

static int reg(const char *dump, int addr) {
    char key[8]; snprintf(key, sizeof key, "%.2x: ", addr);
    const char *p = strstr(dump, key); unsigned lo, hi;
    if (!p || sscanf(p + 4, "%x %x", &lo, &hi) != 2) return -1;
    return (int)(lo | hi << 8);
}

/* what is playing: owner of an open playback pcm + its format */
static void source(char *src, size_t sn, char *fmt, size_t fn) {
    snprintf(src, sn, "Idle"); fmt[0] = 0;
    for (int d = 0; d < 4; d++) {
        char p[96], b[1024]; snprintf(p, sizeof p, "/proc/asound/card0/pcm%dp/sub0/status", d);
        if (rd(p, b, sizeof b) <= 0 || !strncmp(b, "closed", 6)) continue;
        int running = strstr(b, "RUNNING") != NULL;
        char *o = strstr(b, "owner_pid"); int pid = 0; if (o) { o = strchr(o, ':'); if (o) pid = atoi(o + 1); }
        { char st[1024]; snprintf(p, sizeof p, "/proc/%d/status", pid); if (rd(p, st, sizeof st) > 0) { char *t = strstr(st, "Tgid:"); if (t) pid = atoi(t + 5); } }
        char comm[64] = ""; snprintf(p, sizeof p, "/proc/%d/comm", pid); rd_str(p, comm, sizeof comm, "");
        if (!strncmp(comm, "ld-linux", 8)) { char c[512] = ""; snprintf(p, sizeof p, "/proc/%d/cmdline", pid); int r = rd(p, c, sizeof c); for (int i = 0; i < r; i++) if (!c[i]) c[i] = ' '; if (strstr(c, "soloist")) snprintf(comm, sizeof comm, "soloist"); }
        if (!strncmp(comm, "zm2-dsp", 7)) { char lb[1024]; if (rd("/proc/asound/Loopback/pcm0p/sub0/status", lb, sizeof lb) > 0) { char *q = strstr(lb, "owner_pid"); if (q && (q = strchr(q, ':'))) { int lp = atoi(q + 1); char st[1024]; snprintf(p, sizeof p, "/proc/%d/status", lp); if (rd(p, st, sizeof st) > 0) { char *t = strstr(st, "Tgid:"); if (t) lp = atoi(t + 5); }
            snprintf(p, sizeof p, "/proc/%d/comm", lp); rd_str(p, comm, sizeof comm, "zm2-dsp");
            if (!strncmp(comm, "ld-linux", 8)) snprintf(comm, sizeof comm, "soloist"); } } }
        const char *s = "Other";
        if (strstr(comm, "RAAT") || strstr(comm, "Roon")) s = "Roon"; else if (strstr(comm, "soloist")) s = "Spotify";
        else if (strstr(comm, "shairport")) s = "AirPlay"; else if (!strcmp(comm, "mpd")) s = "UPnP";
        else if (strstr(comm, "networkaudio")) s = "HQPlayer"; else if (strstr(comm, "pggb")) s = "PGGB";
        snprintf(p, sizeof p, "/proc/asound/card0/pcm%dp/sub0/hw_params", d);
        char h[512] = "", f[32] = ""; unsigned rate = 0; rd(p, h, sizeof h);
        char *fp = strstr(h, "format: "), *rp = strstr(h, "rate: ");
        if (fp) sscanf(fp + 8, "%31s", f); if (rp) sscanf(rp + 6, "%u", &rate);
        if (!strncmp(f, "DSD", 3)) { unsigned m = rate * (strstr(f, "U32") ? 32 : strstr(f, "U16") ? 16 : 8) / 44100; snprintf(fmt, fn, "DSD%u", m); }
        else if (rate) snprintf(fmt, fn, "PCM %g", rate / 1000.0);
        char dev[8]; snprintf(dev, sizeof dev, " D%d", d); strncat(fmt, dev, fn - strlen(fmt) - 1);
        snprintf(src, sn, "%s%s", s, running ? "" : " (paused)");
        return;
    }
}

/* ---- per-state averages ---- */
typedef struct { char key[64]; double secs, mah; } stat_t;
static stat_t st[64]; static int nst;
static stat_t *stat_get(const char *k) {
    for (int i = 0; i < nst; i++) if (!strcmp(st[i].key, k)) return &st[i];
    if (nst == 64) return NULL; snprintf(st[nst].key, sizeof st[nst].key, "%s", k); st[nst].secs = st[nst].mah = 0; return &st[nst++];
}
static void stats_load(void) { FILE *f = fopen(STATS, "r"); if (!f) return; char l[160]; while (fgets(l, sizeof l, f)) { char *a = strtok(l, "\t"), *b = strtok(NULL, "\t"), *c = strtok(NULL, "\t\n"); if (a && b && c) { stat_t *s = stat_get(a); if (s) { s->secs = atof(b); s->mah = atof(c); } } } fclose(f); }
static void stats_save(void) {
    mkdir("/var/lib/zm2", 0755); FILE *f = fopen(STATS ".tmp", "w"); if (!f) return;
    for (int i = 0; i < nst; i++) fprintf(f, "%s\t%.0f\t%.2f\n", st[i].key, st[i].secs, st[i].mah);
    fclose(f); rename(STATS ".tmp", STATS);
}

int main(void) {
    glob_t g; if (!glob("/sys/bus/i2c/devices/*-000b/lc709204/regs", 0, NULL, &g) && g.gl_pathc) snprintf(regs_path, sizeof regs_path, "%s", g.gl_pathv[0]); globfree(&g);
    signal(SIGTERM, on_sig); signal(SIGINT, on_sig); mkdir("/run/zm2", 0755); stats_load();
    double rt[RING]; int ri[RING]; int rn = 0;          /* ring of (time, ITE) while discharging */
    int prev_ite = -1; double prev_t = 0; char prev_key[64] = ""; time_t last_save = time(NULL);
    while (!stop) {
        struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); double now = ts.tv_sec + ts.tv_nsec / 1e9;
        char dump[2048] = ""; if (regs_path[0]) rd(regs_path, dump, sizeof dump);
        int ite = reg(dump, 0x0f), mv = reg(dump, 0x09), tk = reg(dump, 0x08);
        int level = rd_int("/sys/class/power_supply/battery/capacity", -1), online = rd_int("/sys/class/power_supply/bq25898-charger/online", 0);
        char status[32], mode[16]; rd_str("/sys/class/power_supply/battery/status", status, sizeof status, "Unknown"); rd_str("/etc/zm2/power_mode", mode, sizeof mode, "battery");
        int screen = rd_int("/sys/class/backlight/pwm_backlight/bl_power", 0) == 0;
        char src[48], fmt[32]; source(src, sizeof src, fmt, sizeof fmt);
        int discharging = !online && ite > 0;
        if (!discharging) rn = 0;
        else {
            if (rn == RING) { memmove(rt, rt + 1, sizeof(double) * (RING - 1)); memmove(ri, ri + 1, sizeof(int) * (RING - 1)); rn--; }
            rt[rn] = now; ri[rn] = ite; rn++;
        }
        /* drain: least squares over the last 10 min (30 min if the gauge moved too little) */
        double ma = -1;
        for (int win = 600; win <= 1800 && ma < 0; win += 1200) {
            int a = rn; while (a > 0 && now - rt[a - 1] <= win) a--;
            int n = rn - a; if (n < 6 || now - rt[a] < win * 0.5 || ri[a] - ri[rn - 1] < 2) continue;
            double sx = 0, sy = 0, sxx = 0, sxy = 0;
            for (int i = a; i < rn; i++) { double x = rt[i] - rt[a], y = ri[i]; sx += x; sy += y; sxx += x * x; sxy += x * y; }
            double slope = (n * sxy - sx * sy) / (n * sxx - sx * sx);   /* ITE units (0.1%) per second, negative */
            if (slope < 0) ma = -slope * 3600 * CAP_MAH / 1000.0;
        }
        /* per-state accounting, from consecutive samples in the same state */
        char key[64]; snprintf(key, sizeof key, "%s|%s|%s", src, fmt[0] ? fmt : "-", screen ? "on" : "off");
        if (discharging && prev_ite >= 0 && !strcmp(key, prev_key) && now - prev_t < PERIOD * 3) {
            stat_t *s = stat_get(key); if (s) { s->secs += now - prev_t; s->mah += (prev_ite - ite) * CAP_MAH / 1000.0; }
        }
        snprintf(prev_key, sizeof prev_key, "%s", key); prev_ite = discharging ? ite : -1; prev_t = now;
        if (time(NULL) - last_save > 1800) { stats_save(); last_save = time(NULL); }

        FILE *f = fopen(OUT ".tmp", "w");
        if (f) {
            fprintf(f, "level=%d\nite=%.1f\nmv=%d\ntemp=%.1f\nonline=%d\nstatus=%s\nmode=%s\nscreen=%d\nsource=%s\nformat=%s\n",
                    level, ite / 10.0, mv, tk > 0 ? tk / 10.0 - 273.15 : 0, online, status, mode, screen, src, fmt);
            if (ma > 0) fprintf(f, "drain_ma=%.0f\ndrain_mw=%.0f\nhours_left=%.1f\n", ma, ma * mv / 1000.0, (ite / 1000.0 * CAP_MAH) / ma);
            else fprintf(f, "drain_ma=\n");
            for (int i = 0; i < nst; i++) if (st[i].secs >= 600 && st[i].mah > 0) {
                double avg = st[i].mah / (st[i].secs / 3600);
                fprintf(f, "stat=%s|%.0f|%.1f|%.1f\n", st[i].key, avg, CAP_MAH / avg, st[i].secs / 3600);
            }
            fclose(f); rename(OUT ".tmp", OUT);
        }
        if (!stop) sleep(PERIOD);   /* one wakeup per period; SIGTERM cuts it short */
    }
    stats_save(); return 0;
}
