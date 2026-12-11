/* zm2-ui 1.0: on-screen UI for the WM1ZM2 Linux build (LVGL 9, fbdev + evdev).
 * Tabs: Now playing, Sound, Sources, Settings. Art first; the format pill opens the signal path; Pure Play.
 * Screen: power key toggles, double-tap the album cover to turn off, auto-off timer.
 * When off: backlight off, display blanked (panel + video output down), touch closed (controller idles).
 */
#define _GNU_SOURCE
#include "lvgl/lvgl.h"
#include "lvgl/src/draw/lv_image_decoder_private.h"
#include "lvgl/src/draw/lv_draw_buf_private.h"
#include "lvgl/src/indev/lv_indev_private.h"
#include <alsa/asoundlib.h>
#include <arpa/inet.h>
#include <dirent.h>
#include <fcntl.h>
#include <glob.h>
#include <linux/fb.h>
#include <linux/input.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define VERSION "1.0.0"

/* Fonts: Montserrat (built with Latin-1, Latin Extended, Cyrillic and typographic punctuation), falling back to
 * DejaVu Sans for the rest (Greek, symbols); Chinese/Japanese/Korean from WenQuanYi Zen Hei if installed). */
LV_FONT_DECLARE(zm2_font_16) LV_FONT_DECLARE(zm2_font_20) LV_FONT_DECLARE(zm2_font_24) LV_FONT_DECLARE(zm2_font_28) LV_FONT_DECLARE(zm2_font_36) LV_FONT_DECLARE(zm2_font_48)
static lv_font_t FM16, FM20, FM24, FM28, FM36, FM48;
static void fonts_init(void) {
    static const struct { lv_font_t *dst; const lv_font_t *src; int px; } F[] = {
        {&FM16, &zm2_font_16, 16}, {&FM20, &zm2_font_20, 20}, {&FM24, &zm2_font_24, 24},
        {&FM28, &zm2_font_28, 28}, {&FM36, &zm2_font_36, 36}, {&FM48, &zm2_font_48, 48} };
    for (unsigned i = 0; i < sizeof F / sizeof F[0]; i++) {
        *F[i].dst = *F[i].src;
        lv_font_t *dj = access("/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf", R_OK) ? NULL : lv_tiny_ttf_create_file("A:/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf", F[i].px);
        lv_font_t *cjk = access("/usr/share/fonts/truetype/wqy/wqy-zenhei.ttc", R_OK) ? NULL : lv_tiny_ttf_create_file("A:/usr/share/fonts/truetype/wqy/wqy-zenhei.ttc", F[i].px);
        if (dj) { dj->fallback = cjk; F[i].dst->fallback = dj; } else F[i].dst->fallback = cjk;
    }
}
#define BL "/sys/devices/platform/pwm_backlight/backlight/pwm_backlight"
#define SOLOIST "/opt/soloist/glibc/ld-linux-aarch64.so.1 --library-path /opt/soloist/glibc /opt/soloist/soloist ctl -D /var/lib/soloist"
#define CTL "/usr/local/lib/zm2/zm2ctl"
#define COVER "/tmp/zm2-cover.jpg"
#define W 720
#define H 1280
#define SB_H 56
#define TAB_H 108
#define MINI_H 112

/* ===================== shared state ===================== */
typedef struct {
    char source[24];
    char title[256], artist[256], album[256], cover_url[512];
    int cover_seq, playing;
    char fmt[24]; unsigned rate; int open;
    char ip[32], ssid[64];
    char jack[8], power[16], batst[24]; int battery, online;
    char services[7][3][16];      /* name, enabled, active; [6] = Direct Wi-Fi */
    int services_seq;
} state_t;
static state_t S; static pthread_mutex_t SM = PTHREAD_MUTEX_INITIALIZER;

static int run(const char *cmd, char *out, size_t n) {
    FILE *f = popen(cmd, "r"); if (!f) return -1;
    if (out) { size_t r = fread(out, 1, n - 1, f); out[r] = 0; } else { char b[256]; while (fread(b, 1, sizeof b, f) > 0); }
    return pclose(f);
}
static int read_file(const char *p, char *b, size_t n) { FILE *f = fopen(p, "r"); if (!f) return -1; size_t r = fread(b, 1, n - 1, f); b[r] = 0; fclose(f); return (int)r; }
static void write_file(const char *p, const char *v) { FILE *f = fopen(p, "w"); if (f) { fputs(v, f); fclose(f); } }
static void save_setting(const char *k, const char *v) { char p[128]; mkdir("/etc/zm2", 0755); snprintf(p, sizeof p, "/etc/zm2/%s", k); write_file(p, v); }
static int load_setting_int(const char *k, int def) { char p[128], b[32]; snprintf(p, sizeof p, "/etc/zm2/%s", k); return read_file(p, b, sizeof b) > 0 ? atoi(b) : def; }

/* ---------- async jobs (Wi-Fi scan/connect, service toggles) ---------- */
typedef struct { char cmd[600]; int tag; int done; char out[4096]; int rc; } job_t;
static job_t jobs[8]; static int job_head, job_tail; static pthread_mutex_t JM = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t JC = PTHREAD_COND_INITIALIZER;
static job_t result; static int result_ready; /* last finished job, picked up by the UI */
static void job_post(int tag, const char *cmd) {
    pthread_mutex_lock(&JM);
    if ((job_tail + 1) % 8 != job_head) { snprintf(jobs[job_tail].cmd, sizeof jobs[0].cmd, "%s", cmd); jobs[job_tail].tag = tag; job_tail = (job_tail + 1) % 8; pthread_cond_signal(&JC); }
    pthread_mutex_unlock(&JM);
}
static void *job_thread(void *a) {
    (void)a;
    for (;;) {
        pthread_mutex_lock(&JM); while (job_head == job_tail) pthread_cond_wait(&JC, &JM);
        job_t j = jobs[job_head]; job_head = (job_head + 1) % 8; pthread_mutex_unlock(&JM);
        j.rc = run(j.cmd, j.out, sizeof j.out);
        pthread_mutex_lock(&JM); while (result_ready) { pthread_mutex_unlock(&JM); usleep(20000); pthread_mutex_lock(&JM); } result = j; result_ready = 1; pthread_mutex_unlock(&JM);
    }
    return NULL;
}
enum { JOB_SCAN = 1, JOB_CONNECT, JOB_FORGET, JOB_SAVED, JOB_SERVICE, JOB_POWER, JOB_LED, JOB_NONE, JOB_DSP, JOB_DSPSET, JOB_PURE };

/* ---------- data collection ---------- */
static int g_dsp_active;
static void comm_of(int pid, char *out, size_t n) {   /* Soloist runs under the glibc loader, so its comm is "ld-linux-..." */
    char p[64], st[1024];   /* the pcm reports the opening thread: go to its process */
    snprintf(p, sizeof p, "/proc/%d/status", pid);
    if (read_file(p, st, sizeof st) > 0) { char *t = strstr(st, "Tgid:"); if (t) pid = atoi(t + 5); }
    snprintf(p, sizeof p, "/proc/%d/comm", pid); out[0] = 0; read_file(p, out, n); out[strcspn(out, "\n")] = 0;
    if (!strncmp(out, "ld-linux", 8)) {
        char c[512] = ""; snprintf(p, sizeof p, "/proc/%d/cmdline", pid); FILE *f = fopen(p, "r");
        if (f) { size_t r = fread(c, 1, sizeof c - 1, f); fclose(f); for (size_t i = 0; i < r; i++) if (!c[i]) c[i] = ' '; c[r] = 0; }
        if (strstr(c, "soloist")) snprintf(out, n, "soloist");
    }
}
static void detect_source(char *src, size_t n) {
    /* owner of an open playback pcm (no /proc scan: one small read per device) */
    src[0] = 0; g_dsp_active = 0;
    for (int d = 0; d < 4; d++) {
        char p[64], b[1024]; snprintf(p, sizeof p, "/proc/asound/card0/pcm%dp/sub0/status", d);
        if (read_file(p, b, sizeof b) <= 0 || !strncmp(b, "closed", 6)) continue;
        char *o = strstr(b, "owner_pid"); int pid = 0; if (o && (o = strchr(o, ':'))) pid = atoi(o + 1);
        char comm[64] = ""; comm_of(pid, comm, sizeof comm);
        if (!strncmp(comm, "zm2-dsp", 7)) {   /* engine: the real source is whoever feeds the loopback */
            if (read_file("/proc/asound/Loopback/pcm0p/sub0/status", b, sizeof b) > 0 && (o = strstr(b, "owner_pid")) && (o = strchr(o, ':'))) {
                comm_of(atoi(o + 1), comm, sizeof comm); g_dsp_active = 1; }
            else continue;   /* engine lingering between tracks: keep showing the last source */
        } else g_dsp_active = 0;
        const char *s = "Other";
        if (strstr(comm, "RAAT") || strstr(comm, "Roon")) s = "Roon"; else if (strstr(comm, "soloist")) s = "Spotify";
        else if (strstr(comm, "shairport")) s = "AirPlay"; else if (!strncmp(comm, "mpd", 3)) s = "UPnP";
        else if (strstr(comm, "networkaudio")) s = "HQPlayer"; else if (strstr(comm, "pggb")) s = "PGGB";
        snprintf(src, n, "%s", s); return;
    }
}
static void read_hw_params(state_t *t) {
    const char *p[2] = {"/proc/asound/card0/pcm0p/sub0/hw_params", "/proc/asound/card0/pcm3p/sub0/hw_params"};
    t->open = 0; t->fmt[0] = 0; t->rate = 0;
    for (int i = 0; i < 2; i++) {
        char b[512]; if (read_file(p[i], b, sizeof b) <= 0 || !strncmp(b, "closed", 6)) continue;
        char *f = strstr(b, "format: "), *r = strstr(b, "rate: ");
        if (f) sscanf(f + 8, "%23s", t->fmt); if (r) sscanf(r + 6, "%u", &t->rate);
        t->open = i + 1; return;
    }
}
static void spotify_meta(state_t *t) {
    char buf[2048];
    if (run(SOLOIST " now --json 2>/dev/null | jq -r '[(.status//\"\"), (.item.decorations.identity.name//\"\"),"
            " (([(.item.decorations.creators // [])[] | .entity.decorations.identity.name // empty] | join(\", \")) as $c | if $c != \"\" then $c else ([paths(scalars) as $p | select(($p|map(tostring)|join(\".\")|test(\"artist\")) and ($p[-1]==\"name\")) | getpath($p)] | first // \"\") end),"
            " (.item.decorations.parent.entity.decorations.identity.name//\"\"),"
            " (((.item.decorations.visual_identity.cover // []) | map(select(.size==\"large\")) | .[0].url) // \"\")] | .[]' 2>/dev/null", buf, sizeof buf) != 0) return;
    char *l[5] = {0}; int i = 0; char *p = buf;
    while (i < 5 && p) { l[i++] = p; p = strchr(p, '\n'); if (p) *p++ = 0; }
    if (!l[0]) return;
    t->playing = !strcmp(l[0], "playing");
    if (l[1]) snprintf(t->title, sizeof t->title, "%s", l[1]); if (l[2]) snprintf(t->artist, sizeof t->artist, "%s", l[2]);
    if (l[3]) snprintf(t->album, sizeof t->album, "%s", l[3]); if (l[4]) snprintf(t->cover_url, sizeof t->cover_url, "%s", l[4]);
}
static void file_meta(state_t *t, const char *path) {   /* key=value files from zm2-roonmeta / zm2-airmeta */
    char b[2048]; if (read_file(path, b, sizeof b) <= 0) return;
    for (char *sv, *l = strtok_r(b, "\n", &sv); l; l = strtok_r(NULL, "\n", &sv)) {
        char *v = strchr(l, '='); if (!v) continue; *v++ = 0;
        if (!strcmp(l, "title")) snprintf(t->title, sizeof t->title, "%s", v); else if (!strcmp(l, "artist")) snprintf(t->artist, sizeof t->artist, "%s", v);
        else if (!strcmp(l, "album")) snprintf(t->album, sizeof t->album, "%s", v); else if (!strcmp(l, "cover")) snprintf(t->cover_url, sizeof t->cover_url, "%s", v);
        else if (!strcmp(l, "playing")) t->playing = atoi(v);
    }
}
static int mpd_cmd(const char *cmd, char *out, size_t n) {
    int s = socket(AF_INET, SOCK_STREAM, 0); if (s < 0) return -1;
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(6600)}; inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    struct timeval tv = {1, 0}; setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    if (connect(s, (void *)&a, sizeof a) < 0) { close(s); return -1; }
    char hello[128]; if (read(s, hello, sizeof hello) <= 0) { close(s); return -1; }
    char c[256]; snprintf(c, sizeof c, "%s\nclose\n", cmd); if (write(s, c, strlen(c)) < 0) { close(s); return -1; }
    if (out) { size_t got = 0; ssize_t r; while (got < n - 1 && (r = read(s, out + got, n - 1 - got)) > 0) got += r; out[got] = 0; }
    close(s); return 0;
}
static void mpd_meta(state_t *t) {
    char b[4096]; if (mpd_cmd("command_list_begin\ncurrentsong\nstatus\ncommand_list_end", b, sizeof b)) return;
    char *line = strtok(b, "\n"); t->playing = 0; t->title[0] = t->artist[0] = t->album[0] = 0;
    while (line) {
        if (!strncmp(line, "Title: ", 7)) snprintf(t->title, sizeof t->title, "%s", line + 7);
        else if (!strncmp(line, "Artist: ", 8)) snprintf(t->artist, sizeof t->artist, "%s", line + 8);
        else if (!strncmp(line, "Album: ", 7)) snprintf(t->album, sizeof t->album, "%s", line + 7);
        else if (!strcmp(line, "state: play")) t->playing = 1;
        line = strtok(NULL, "\n");
    }
}
static volatile int screen_off; static char g_last_src[24];
static int vol = 40; static int vol_limit(void);
/* web control (zm2-web): it touches /run/zm2/web-active while a page is open; keep reading metadata then, even with the screen off */
static int web_active(void) { struct stat st; return !stat("/run/zm2/web-active", &st) && time(NULL) - st.st_mtime < 15; }
static void publish_now(const state_t *t) {   /* /run/zm2/now for zm2-web: written only when something changed */
    static char last[2400]; char b[2400];
    snprintf(b, sizeof b, "source=%s\nplaying=%d\ntitle=%s\nartist=%s\nalbum=%s\ncover_seq=%d\nfmt=%s\nrate=%u\nopen=%d\ndsp=%d\nvol=%d\nlimit=%d\n"
             "jack=%s\npower=%s\nbattery=%d\nonline=%d\nbatst=%s\nip=%s\nssid=%s\nscreen=%d\n",
             t->source, t->playing, t->title, t->artist, t->album, t->cover_seq, t->fmt, t->rate, t->open, g_dsp_active, vol, vol_limit(),
             t->jack, t->power, t->battery, t->online, t->batst, t->ip, t->ssid, !screen_off);
    if (!strcmp(b, last)) return; snprintf(last, sizeof last, "%s", b);
    FILE *f = fopen("/run/zm2/now.tmp", "w"); if (!f) return; fputs(b, f); fclose(f); rename("/run/zm2/now.tmp", "/run/zm2/now");
}
static void *data_thread(void *arg) {
    (void)arg; unsigned tick = 0; char last_cover[512] = "";
    for (;;) {
        int web = web_active();
        if (screen_off && !web) { usleep(1000000); continue; }   /* quiet: no polling while the screen is off (unless a web page is open) */
        int live = !screen_off || web;
        state_t t; pthread_mutex_lock(&SM); t = S; pthread_mutex_unlock(&SM);
        char src[24]; detect_source(src, sizeof src);
        if (src[0]) snprintf(g_last_src, sizeof g_last_src, "%s", src);
        else if (g_last_src[0] && strcmp(g_last_src, "Other")) snprintf(src, sizeof src, "%s", g_last_src);   /* paused: keep its title and cover */
        if (strcmp(src, t.source)) { snprintf(t.source, sizeof t.source, "%s", src); t.title[0] = t.artist[0] = t.album[0] = 0; t.cover_url[0] = 0; }
        read_hw_params(&t);
        if (live && tick % 3 == 0) {
            if (!strcmp(t.source, "Spotify")) spotify_meta(&t); else if (!strcmp(t.source, "UPnP")) mpd_meta(&t);
            else if (!strcmp(t.source, "Roon")) file_meta(&t, "/run/zm2/meta-roon"); else if (!strcmp(t.source, "AirPlay")) file_meta(&t, "/run/zm2/meta-airplay");
            if (t.cover_url[0] && strcmp(t.cover_url, last_cover)) {
                char cmd[700]; snprintf(cmd, sizeof cmd, "curl -sf -m 8 -o " COVER ".tmp '%s' && mv " COVER ".tmp " COVER, t.cover_url);
                if (run(cmd, NULL, 0) == 0) { snprintf(last_cover, sizeof last_cover, "%s", t.cover_url); t.cover_seq++; }
            }
            if (!t.cover_url[0] && last_cover[0]) { last_cover[0] = 0; unlink(COVER); t.cover_seq++; }
        }
        if (live && tick % 6 == 0) {
            char ip[64] = "", ssid[96] = "", st[128] = "";
            run("ip -4 -o addr show wlan0 | awk '{print $4}' | cut -d/ -f1", ip, sizeof ip);
            run("iw dev wlan0 link | sed -n 's/^\\s*SSID: //p'", ssid, sizeof ssid);
            run(CTL " status", st, sizeof st);
            ip[strcspn(ip, "\n")] = 0; ssid[strcspn(ssid, "\n")] = 0;
            snprintf(t.ip, sizeof t.ip, "%s", ip); snprintf(t.ssid, sizeof t.ssid, "%s", ssid);
            char *a = strtok(st, "|\n"), *b = strtok(NULL, "|\n"), *c = strtok(NULL, "|\n"), *d = strtok(NULL, "|\n"), *e5 = strtok(NULL, "|\n");
            if (e5) snprintf(t.batst, sizeof t.batst, "%s", e5);
            if (a) snprintf(t.jack, sizeof t.jack, "%s", a); if (b) snprintf(t.power, sizeof t.power, "%s", b);
            if (c) t.battery = atoi(c); if (d) t.online = atoi(d);
        }
        if (live && tick % 20 == 0) {
            char b[512]; if (run(CTL " service list", b, sizeof b) == 0) {
                int i = 0; char *save, *line = strtok_r(b, "\n", &save);
                while (line && i < 7) { char *n = strtok(line, "\t"), *e = strtok(NULL, "\t"), *s = strtok(NULL, "\t");
                    snprintf(t.services[i][0], 16, "%s", n ? n : ""); snprintf(t.services[i][1], 16, "%s", e ? e : ""); snprintf(t.services[i][2], 16, "%s", s ? s : "");
                    i++; line = strtok_r(NULL, "\n", &save); }
                t.services_seq++;
            }
        }
        pthread_mutex_lock(&SM); S = t; pthread_mutex_unlock(&SM);
        publish_now(&t);
        tick++; usleep(web && screen_off ? 1000000 : 500000);
    }
    return NULL;
}

/* ===================== Sony codec controls ===================== */
static snd_ctl_t *ctl;
static int ctl_get(const char *name, int is_enum) {
    snd_ctl_elem_value_t *v; snd_ctl_elem_value_alloca(&v);
    snd_ctl_elem_value_set_interface(v, SND_CTL_ELEM_IFACE_MIXER); snd_ctl_elem_value_set_name(v, name);
    if (!ctl || snd_ctl_elem_read(ctl, v) < 0) return -1;
    return is_enum ? (int)snd_ctl_elem_value_get_enumerated(v, 0) : (int)snd_ctl_elem_value_get_integer(v, 0);
}
static void ctl_set(const char *name, int val, int is_enum) {
    snd_ctl_elem_value_t *v; snd_ctl_elem_value_alloca(&v);
    snd_ctl_elem_value_set_interface(v, SND_CTL_ELEM_IFACE_MIXER); snd_ctl_elem_value_set_name(v, name);
    if (is_enum) snd_ctl_elem_value_set_enumerated(v, 0, val); else snd_ctl_elem_value_set_integer(v, 0, val);
    if (ctl) snd_ctl_elem_write(ctl, v);
}
static char limit_path[256];
static int vol_limit(void) { char b[16]; if (limit_path[0] && read_file(limit_path, b, sizeof b) > 0) { int v = atoi(b); if (v >= 1 && v <= 120) return v; } return 120; }

/* ===================== theme ===================== */
typedef struct { lv_color_t bg, panel, line, fg, dim, accent, accent_fg, good, warn; const char *name; } theme_t;
static theme_t T; static int theme_id;
static void set_theme(int id) {
    theme_id = id;
    if (id == 1) T = (theme_t){lv_color_hex(0x0C1B33), lv_color_hex(0x142848), lv_color_hex(0x2B4470), lv_color_hex(0xF1E6C8), lv_color_hex(0x9AA6BD),
                               lv_color_hex(0xE8B730), lv_color_hex(0x0C1B33), lv_color_hex(0x7FC8A9), lv_color_hex(0xE8A15A), "Midnight"};
    else T = (theme_t){lv_color_hex(0x0B0B0C), lv_color_hex(0x18171A), lv_color_hex(0x2C2A2E), lv_color_hex(0xEDE6D6), lv_color_hex(0x8C8577),
                       lv_color_hex(0xC9A25E), lv_color_hex(0x0B0B0C), lv_color_hex(0x8FBF8A), lv_color_hex(0xD99A5B), "Dark gold"};
}

/* ===================== UI objects ===================== */
static lv_obj_t *scr_root, *sb_time, *sb_right, *pages[4], *tabs[4], *mini, *mini_img, *mini_title, *mini_sub, *mini_btn, *overlay, *lbl_overlay;
static lv_obj_t *pl_bg, *pl_cover, *pl_cover_ph, *pl_title, *pl_artist, *pl_vol_lbl, *pl_play;
static lv_obj_t *src_rows[6], *src_sw[6], *src_state[6];
static lv_obj_t *set_wifi_lbl, *set_limit_lbl, *pw_btns[3], *wifi_scr, *wifi_list, *wifi_saved, *wifi_msg, *pw_dialog, *pw_ta, *kb;
static int cur_tab, bright = 5, sleep_after = 60, last_cover_seq = -1, last_services_seq = -1, cur_power;
static uint32_t overlay_until; static char pw_ssid[96];
static const char *SRC_NAMES[6] = {"roon", "spotify", "airplay", "upnp", "hqplayer", "pggb"};
static const char *SRC_LABEL[6] = {"Roon Bridge", "Spotify", "AirPlay", "UPnP / DLNA", "HQPlayer NAA", "PGGB Audio Link"};

static uint32_t now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000 + t.tv_nsec / 1000000; }
static lv_obj_t *label(lv_obj_t *p, const lv_font_t *f, lv_color_t c, const char *txt) { lv_obj_t *l = lv_label_create(p); lv_obj_set_style_text_font(l, f, 0); lv_obj_set_style_text_color(l, c, 0); lv_label_set_text(l, txt ? txt : ""); return l; }
static lv_obj_t *box(lv_obj_t *p, int w, int h, lv_color_t bg, int border) {
    lv_obj_t *o = lv_obj_create(p); lv_obj_set_size(o, w, h); lv_obj_set_style_bg_color(o, bg, 0); lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(o, border, 0); lv_obj_set_style_border_color(o, T.line, 0); lv_obj_set_style_radius(o, 14, 0); lv_obj_set_style_pad_all(o, 0, 0);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE); return o;
}
static lv_obj_t *clear_box(lv_obj_t *p, int w, int h) { lv_obj_t *o = box(p, w, h, T.bg, 0); lv_obj_set_style_bg_opa(o, 0, 0); return o; }
static lv_obj_t *button(lv_obj_t *p, const char *txt, int w, int h, lv_event_cb_t cb, void *ud, int primary) {
    lv_obj_t *b = lv_button_create(p); lv_obj_set_size(b, w, h); lv_obj_set_style_radius(b, 14, 0); lv_obj_set_style_shadow_width(b, 0, 0);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0); lv_obj_set_style_bg_color(b, primary ? T.accent : T.panel, 0); lv_obj_set_style_border_width(b, primary ? 0 : 2, 0); lv_obj_set_style_border_color(b, T.line, 0);
    lv_obj_t *l = label(b, &FM28, primary ? T.accent_fg : T.fg, txt); lv_obj_center(l);
    if (cb) lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, ud); return b;
}
static void show_overlay(const char *txt) { lv_label_set_text(lbl_overlay, txt); lv_obj_remove_flag(overlay, LV_OBJ_FLAG_HIDDEN); lv_obj_move_foreground(overlay); overlay_until = now_ms() + 1200; }

/* ===================== screen power ===================== */
static lv_indev_t *touch; static char touch_path[64];
static int fbfd = -1; static lv_display_t *disp;
static void screen_set(int on) {
    if (on == !screen_off) return;
    if (!on) {
        write_file(BL "/bl_power", "4");
        if (fbfd >= 0) ioctl(fbfd, FBIOBLANK, FB_BLANK_POWERDOWN);              /* panel + video output off */
        if (touch) { lv_indev_delete(touch); touch = NULL; }                   /* closes evdev: controller idles */
        screen_off = 1;
    } else {
        if (fbfd >= 0) ioctl(fbfd, FBIOBLANK, FB_BLANK_UNBLANK);
        if (!touch && touch_path[0]) { touch = lv_evdev_create(LV_INDEV_TYPE_POINTER, touch_path); if (touch) { lv_indev_set_long_press_time(touch, 350); touch->long_press_repeat_time = 70; } }
        char b[8]; snprintf(b, sizeof b, "%d", bright); write_file(BL "/brightness", b);
        screen_off = 0; lv_obj_invalidate(lv_screen_active()); lv_refr_now(disp);
        write_file(BL "/bl_power", "0"); lv_display_trigger_activity(NULL);
    }
}

/* ===================== actions ===================== */
static lv_obj_t *pl_vol_sl;
static void show_vol(void) { if (!pl_vol_sl) return; if (!lv_obj_has_state(pl_vol_sl, LV_STATE_PRESSED)) { lv_slider_set_range(pl_vol_sl, 0, vol_limit()); lv_slider_set_value(pl_vol_sl, vol, LV_ANIM_OFF); } lv_label_set_text_fmt(pl_vol_lbl, "%d", vol); }
static void set_volume(int v) {
    int lim = vol_limit(); if (v < 0) v = 0; if (v > lim) v = lim; vol = v; ctl_set("master volume", v, 0); show_vol();
    if (!screen_off) { char t[32]; snprintf(t, sizeof t, LV_SYMBOL_VOLUME_MAX "  %d", v); show_overlay(t); }
}
/* soft transport: fade the hardware volume down, act, then bring it back up. Runs on its own
 * thread so the screen stays responsive. Samples are never touched, only the volume. */
typedef struct { int key, playing; char src[24]; } tx_t;
/* HQPlayer: the NAA link carries no controls, but HQPlayer's own control port (4321) on the
 * machine feeding this NAA does. Find that machine from networkaudiod's connection. */
static void hqp_cmd(const char *c) {
    char out[512] = "", ip[64] = "";
    run("ss -tnH state established '( sport = :43210 )' 2>/dev/null | awk '{print $4}' | head -1", out, sizeof out);
    char *colon = strrchr(out, ':'); if (!colon) return; *colon = 0; snprintf(ip, sizeof ip, "%s", out[0] == '[' ? out + 1 : out);
    char *br = strchr(ip, ']'); if (br) *br = 0; if (!strncmp(ip, "::ffff:", 7)) memmove(ip, ip + 7, strlen(ip + 7) + 1);
    int fd = socket(AF_INET, SOCK_STREAM, 0); if (fd < 0) return;
    struct sockaddr_in a = {0}; a.sin_family = AF_INET; a.sin_port = htons(4321); inet_pton(AF_INET, ip, &a.sin_addr);
    struct timeval tv = {1, 0}; setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv); setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    if (connect(fd, (struct sockaddr *)&a, sizeof a) == 0) {
        char msg[128]; int n = snprintf(msg, sizeof msg, "<?xml version=\"1.0\" encoding=\"UTF-8\"?><%s/>\n", c); write(fd, msg, n);
        char r[256]; read(fd, r, sizeof r);
    }
    close(fd);
}
static void tx_act(const tx_t *t) {
    int key = t->key, playing = t->playing; const char *src = t->src;
    if (!strcmp(src, "Spotify") || src[0] == 0) {
        const char *c = key == KEY_NEXTSONG ? "next" : key == KEY_PREVIOUSSONG ? "prev" : (playing ? "pause" : "play");
        char cmd[256]; snprintf(cmd, sizeof cmd, SOLOIST " %s >/dev/null 2>&1", c); system(cmd);
    } else if (!strcmp(src, "Roon")) {
        int fd = open("/run/zm2/roon-cmd", O_WRONLY | O_NONBLOCK); if (fd < 0) return;
        const char *c = key == KEY_NEXTSONG ? "next\n" : key == KEY_PREVIOUSSONG ? "previous\n" : "playpause\n"; write(fd, c, strlen(c)); close(fd);
    } else if (!strcmp(src, "UPnP")) mpd_cmd(key == KEY_NEXTSONG ? "next" : key == KEY_PREVIOUSSONG ? "previous" : "pause", NULL, 0);
    else if (!strcmp(src, "AirPlay")) {   /* shairport-sync asks the sender (DACP) over its D-Bus remote control */
        char cmd[300]; snprintf(cmd, sizeof cmd, "dbus-send --system --print-reply --dest=org.gnome.ShairportSync /org/gnome/ShairportSync org.gnome.ShairportSync.RemoteControl.%s >/dev/null 2>&1",
                                key == KEY_NEXTSONG ? "Next" : key == KEY_PREVIOUSSONG ? "Previous" : "PlayPause"); system(cmd);
    } else if (!strcmp(src, "HQPlayer")) hqp_cmd(key == KEY_NEXTSONG ? "Next" : key == KEY_PREVIOUSSONG ? "Previous" : playing ? "Pause" : "Play");
}
static void *tx_thread(void *arg) { tx_t *t = arg; tx_act(t); free(t); return NULL; }   /* off the UI thread; no volume fades */
static void transport(int key) {
    char src[24]; pthread_mutex_lock(&SM); snprintf(src, sizeof src, "%s", S.source); int playing = S.playing; pthread_mutex_unlock(&SM);
    if (screen_off) detect_source(src, sizeof src);
    if (src[0]) snprintf(g_last_src, sizeof g_last_src, "%s", src); else snprintf(src, sizeof src, "%s", g_last_src);
    if (src[0] && strcmp(src, "Spotify") && strcmp(src, "Roon") && strcmp(src, "UPnP") && strcmp(src, "AirPlay") && strcmp(src, "HQPlayer")) { if (!screen_off) show_overlay("Use PGGB's app"); return; }
    if (!strcmp(src, "Roon") && access("/run/zm2/roon-cmd", F_OK)) { if (!screen_off) show_overlay("Approve ZM2 in Roon"); return; }
    tx_t *t = malloc(sizeof *t); t->key = key; t->playing = playing; snprintf(t->src, sizeof t->src, "%s", src);
    pthread_t th; if (pthread_create(&th, NULL, tx_thread, t) == 0) pthread_detach(th); else { tx_act(t); free(t); }
    if (!screen_off) show_overlay(key == KEY_NEXTSONG ? LV_SYMBOL_NEXT : key == KEY_PREVIOUSSONG ? LV_SYMBOL_PREV : (playing ? LV_SYMBOL_PAUSE : LV_SYMBOL_PLAY));
}
static int keyfd = -1, pwrfd = -1;
static void poll_keys(void) {
    struct input_event ev;
    for (int fi = 0; fi < 2; fi++) { int fd = fi ? pwrfd : keyfd;
        while (fd >= 0 && read(fd, &ev, sizeof ev) == sizeof ev) {
            if (ev.type != EV_KEY || ev.value == 0) continue; int k = ev.code;
            if (k == KEY_VOLUMEUP) set_volume(vol + 1); else if (k == KEY_VOLUMEDOWN) set_volume(vol - 1);
            else if (ev.value == 1 && (k == KEY_PLAYPAUSE || k == KEY_NEXTSONG || k == KEY_PREVIOUSSONG)) transport(k);
            else if (ev.value == 1 && k == KEY_POWER) screen_set(screen_off);
        }
    }
}

/* ===================== cover: full decode (JPEG baseline/progressive, PNG) ===================== */
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_JPEG
#define STBI_ONLY_PNG
#include "stb_image.h"
static lv_draw_buf_t *cov_big, *cov_mini;
static lv_draw_buf_t *scaled(const uint8_t *src, int sw, int sh, int dw, int dh) {   /* box filter, RGB in -> LVGL RGB888 (BGR order) */
    lv_draw_buf_t *d = lv_draw_buf_create(dw, dh, LV_COLOR_FORMAT_RGB888, 0); if (!d) return NULL;
    for (int y = 0; y < dh; y++) {
        int y0 = y * sh / dh, y1 = (y + 1) * sh / dh; if (y1 <= y0) y1 = y0 + 1;
        uint8_t *row = d->data + y * d->header.stride;
        for (int x = 0; x < dw; x++) {
            int x0 = x * sw / dw, x1 = (x + 1) * sw / dw; if (x1 <= x0) x1 = x0 + 1;
            unsigned r = 0, g = 0, b = 0, n = 0;
            for (int yy = y0; yy < y1; yy++) for (int xx = x0; xx < x1; xx++) { const uint8_t *q = src + (yy * sw + xx) * 3; r += q[0]; g += q[1]; b += q[2]; n++; }
            row[x * 3] = b / n; row[x * 3 + 1] = g / n; row[x * 3 + 2] = r / n;
        }
    }
    return d;
}
/* returns 1 if a cover is shown; *avg gets its mean colour */
static int load_cover(lv_color_t *avg) {
    int w, h, n; uint8_t *px = stbi_load(COVER, &w, &h, &n, 3); if (!px) return 0;
    int side = w < h ? w : h;   /* centre-crop to square */
    if (side != w || side != h) { uint8_t *sq = malloc((size_t)side * side * 3); int ox = (w - side) / 2, oy = (h - side) / 2;
        for (int y = 0; y < side; y++) memcpy(sq + (size_t)y * side * 3, px + ((size_t)(y + oy) * w + ox) * 3, (size_t)side * 3); stbi_image_free(px); px = sq; w = h = side; }
    lv_draw_buf_t *big = scaled(px, w, h, 600, 600), *mini = scaled(px, w, h, 80, 80);
    uint64_t sr = 0, sg = 0, sb = 0, k = 0; for (int i = 0; i < w * h; i += 97) { sr += px[i * 3]; sg += px[i * 3 + 1]; sb += px[i * 3 + 2]; k++; }
    if (k) *avg = lv_color_make(sr / k, sg / k, sb / k);
    if (side != 0) free(px);
    if (!big || !mini) { if (big) lv_draw_buf_destroy(big); if (mini) lv_draw_buf_destroy(mini); return 0; }
    lv_image_set_src(pl_cover, big); lv_image_set_src(mini_img, mini); lv_image_set_scale(pl_cover, 256); lv_image_set_scale(mini_img, 256);
    if (cov_big) { lv_image_cache_drop(cov_big); lv_draw_buf_destroy(cov_big); } if (cov_mini) { lv_image_cache_drop(cov_mini); lv_draw_buf_destroy(cov_mini); }
    cov_big = big; cov_mini = mini; return 1;
}
static void apply_cover_tint(int has_cover, lv_color_t c) {
    if (has_cover) c = lv_color_mix(c, lv_color_black(), 90); else c = T.bg;   /* dark, so text stays readable */
    lv_obj_set_style_bg_color(pl_bg, c, 0); lv_obj_set_style_bg_grad_color(pl_bg, T.bg, 0); lv_obj_set_style_bg_grad_dir(pl_bg, LV_GRAD_DIR_VER, 0);
}

/* ===================== power indicator ===================== */
static lv_obj_t *set_power_lbl;
static const char *bat_icon(int pct) { return pct > 85 ? LV_SYMBOL_BATTERY_FULL : pct > 60 ? LV_SYMBOL_BATTERY_3 : pct > 35 ? LV_SYMBOL_BATTERY_2 : pct > 12 ? LV_SYMBOL_BATTERY_1 : LV_SYMBOL_BATTERY_EMPTY; }
/* short form for the status bar, long form for Settings */
static void power_text(const state_t *t, char *s, size_t sn, char *l, size_t ln, lv_color_t *col) {
    int dc = !strcmp(t->power, "directdc"), care = !strcmp(t->power, "care"), chg = !strncmp(t->batst, "Charging", 8), full = !strncmp(t->batst, "Full", 4);
    *col = T.fg;
    if (t->online && dc) { snprintf(s, sn, LV_SYMBOL_USB " DC  %s %d%%", bat_icon(t->battery), t->battery); *col = T.good;
        snprintf(l, ln, "Direct DC: running on USB power. Battery idle at %d%%, not charging.", t->battery); }
    else if (t->online && (chg || full)) { snprintf(s, sn, "%s" LV_SYMBOL_CHARGE " %d%%", care ? "Care " : "", t->battery); *col = T.accent;
        snprintf(l, ln, "%s: %s, %d%%.", care ? "Battery care" : "Charging", full ? "full" : "charging", t->battery); }
    else if (t->online) { snprintf(s, sn, LV_SYMBOL_USB " %s %d%%", bat_icon(t->battery), t->battery);
        snprintf(l, ln, "USB connected, not charging (%s). Battery %d%%.", care ? "care limit reached" : "charger idle", t->battery); }
    else { snprintf(s, sn, "%s %d%%", bat_icon(t->battery), t->battery); if (t->battery <= 15) *col = T.warn;
        snprintf(l, ln, "On battery, %d%%. %s mode applies when USB power is connected.", t->battery, dc ? "Direct DC" : care ? "Care" : "Normal charging"); }
}

static lv_obj_t *section(lv_obj_t *p, const char *title) { lv_obj_t *l = label(p, &FM24, T.dim, title); lv_obj_set_width(l, 640); lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP); lv_obj_set_style_pad_top(l, 12, 0); return l; }
static lv_obj_t *card(lv_obj_t *p, int h) { lv_obj_t *c = box(p, 660, h, T.panel, 2); lv_obj_set_style_pad_all(c, 20, 0); return c; }
/* ---- small-screen dialogs: bottom sheet with big buttons, big keyboard ---- */
static lv_obj_t *sheet_obj;
static void sheet_close(void) { if (sheet_obj) { lv_obj_delete_async(sheet_obj); sheet_obj = NULL; } }
static void big_confirm(const char *q, const char *yes, const char *no, lv_event_cb_t cb, void *ud) {
    sheet_close();
    sheet_obj = lv_obj_create(lv_layer_top()); lv_obj_set_size(sheet_obj, W, H); lv_obj_set_pos(sheet_obj, 0, 0);
    lv_obj_set_style_bg_color(sheet_obj, lv_color_black(), 0); lv_obj_set_style_bg_opa(sheet_obj, LV_OPA_70, 0);
    lv_obj_set_style_border_width(sheet_obj, 0, 0); lv_obj_set_style_radius(sheet_obj, 0, 0); lv_obj_set_style_pad_all(sheet_obj, 0, 0); lv_obj_remove_flag(sheet_obj, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t *pn = lv_obj_create(sheet_obj); lv_obj_set_size(pn, W, LV_SIZE_CONTENT); lv_obj_align(pn, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_bg_color(pn, T.panel, 0); lv_obj_set_style_border_width(pn, 0, 0); lv_obj_set_style_radius(pn, 32, 0);
    lv_obj_set_style_pad_all(pn, 40, 0); lv_obj_set_style_pad_bottom(pn, 60, 0); lv_obj_set_flex_flow(pn, LV_FLEX_FLOW_COLUMN); lv_obj_set_style_pad_row(pn, 40, 0);
    lv_obj_t *t = label(pn, &FM36, T.fg, q); lv_obj_set_width(t, W - 80); lv_label_set_long_mode(t, LV_LABEL_LONG_WRAP);
    lv_obj_t *row = lv_obj_create(pn); lv_obj_set_size(row, W - 80, 130); lv_obj_set_style_bg_opa(row, 0, 0); lv_obj_set_style_border_width(row, 0, 0); lv_obj_set_style_pad_all(row, 0, 0);
    for (int i = 0; i < 2; i++) {
        lv_obj_t *b = lv_button_create(row); lv_obj_set_size(b, (W - 80 - 24) / 2, 130); lv_obj_align(b, i ? LV_ALIGN_RIGHT_MID : LV_ALIGN_LEFT_MID, 0, 0);
        lv_obj_set_style_radius(b, 24, 0); lv_obj_set_style_shadow_width(b, 0, 0); lv_obj_set_style_bg_color(b, i ? T.accent : T.bg, 0);
        lv_obj_t *l = lv_label_create(b); lv_label_set_text(l, i ? yes : no); lv_obj_set_style_text_font(l, &FM36, 0);
        lv_obj_set_style_text_color(l, i ? T.bg : T.fg, 0); lv_obj_center(l);
        lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, ud);
    }
}
static void big_keyboard(lv_obj_t *k, lv_obj_t *ta) {
    lv_obj_set_size(k, W, 760); lv_obj_align(k, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_text_font(k, &FM36, LV_PART_ITEMS); lv_obj_set_style_pad_gap(k, 8, 0); lv_obj_set_style_pad_all(k, 8, 0);
    lv_obj_set_style_radius(k, 14, LV_PART_ITEMS);
    lv_obj_set_style_text_font(ta, &FM36, 0); lv_obj_set_height(ta, LV_SIZE_CONTENT); lv_obj_set_style_pad_all(ta, 20, 0);
}
/* ===================== pages ===================== */
static void tab_cb(lv_event_t *e);
static void select_tab(int i) {
    cur_tab = i;
    for (int k = 0; k < 4; k++) {
        if (k == i) lv_obj_remove_flag(pages[k], LV_OBJ_FLAG_HIDDEN); else lv_obj_add_flag(pages[k], LV_OBJ_FLAG_HIDDEN);
        lv_obj_t *ic = lv_obj_get_child(tabs[k], 0), *tx = lv_obj_get_child(tabs[k], 1);
        lv_obj_set_style_text_color(ic, k == i ? T.accent : T.dim, 0); lv_obj_set_style_text_color(tx, k == i ? T.accent : T.dim, 0);
    }
    if (i == 0) lv_obj_add_flag(mini, LV_OBJ_FLAG_HIDDEN); else lv_obj_remove_flag(mini, LV_OBJ_FLAG_HIDDEN);
}
static void tab_cb(lv_event_t *e) { select_tab((int)(intptr_t)lv_event_get_user_data(e)); }
static void btn_cb(lv_event_t *e) {
    const char *w = lv_event_get_user_data(e);
    if (!strcmp(w, "play")) transport(KEY_PLAYPAUSE); else if (!strcmp(w, "next")) transport(KEY_NEXTSONG); else if (!strcmp(w, "prev")) transport(KEY_PREVIOUSSONG);
    else if (!strcmp(w, "player")) select_tab(0);
}
static uint32_t last_tap;
static void dbl_tap_cb(lv_event_t *e) { (void)e; uint32_t n = now_ms(); if (n - last_tap < 450) { last_tap = 0; screen_set(0); } else last_tap = n; }

static lv_obj_t *page(void) {
    lv_obj_t *p = clear_box(scr_root, W, H - SB_H - TAB_H); lv_obj_set_y(p, SB_H); lv_obj_set_style_radius(p, 0, 0);
    lv_obj_add_flag(p, LV_OBJ_FLAG_SCROLLABLE); lv_obj_set_scroll_dir(p, LV_DIR_VER); lv_obj_set_style_pad_all(p, 0, 0); return p;
}

/* ---- small building blocks for the list pages ---- */
static lv_obj_t *col_page(lv_obj_t *p) {
    lv_obj_set_flex_flow(p, LV_FLEX_FLOW_COLUMN); lv_obj_set_flex_align(p, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(p, 12, 0); lv_obj_set_style_pad_top(p, 16, 0); lv_obj_set_style_pad_bottom(p, MINI_H + 30, 0); return p;
}
static lv_obj_t *note(lv_obj_t *p, const char *t) { lv_obj_t *l = label(p, &FM20, T.dim, t); lv_obj_set_width(l, 640); lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP); return l; }
/* a row: title (and optional line under it) on the left, a control on the right. Returns the row; *right gets the control's parent */
static lv_obj_t *row2(lv_obj_t *p, const char *title, const char *desc, lv_obj_t **desc_lbl) {
    lv_obj_t *r = card(p, LV_SIZE_CONTENT); lv_obj_set_style_min_height(r, 100, 0);
    lv_obj_set_flex_flow(r, LV_FLEX_FLOW_ROW); lv_obj_set_flex_align(r, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER); lv_obj_set_style_pad_column(r, 16, 0);
    lv_obj_t *c = clear_box(r, 10, LV_SIZE_CONTENT); lv_obj_set_flex_grow(c, 1); lv_obj_set_flex_flow(c, LV_FLEX_FLOW_COLUMN); lv_obj_set_style_pad_row(c, 4, 0);
    lv_obj_t *t = label(c, &FM28, T.fg, title); lv_obj_set_width(t, LV_PCT(100)); lv_label_set_long_mode(t, LV_LABEL_LONG_WRAP);
    lv_obj_t *d = NULL; if (desc) { d = label(c, &FM20, T.dim, desc); lv_obj_set_width(d, LV_PCT(100)); lv_label_set_long_mode(d, LV_LABEL_LONG_WRAP); }
    if (desc_lbl) *desc_lbl = d; return r;
}
static lv_obj_t *sw_make(lv_obj_t *p, int on, lv_event_cb_t cb, void *ud) {
    lv_obj_t *s = lv_switch_create(p); lv_obj_set_size(s, 96, 52); lv_obj_set_style_bg_color(s, T.accent, LV_PART_INDICATOR | LV_STATE_CHECKED);
    if (on) lv_obj_add_state(s, LV_STATE_CHECKED); if (cb) lv_obj_add_event_cb(s, cb, LV_EVENT_VALUE_CHANGED, ud); return s;
}
static void sw_set(lv_obj_t *s, int on) { if (!s) return; if (on) lv_obj_add_state(s, LV_STATE_CHECKED); else lv_obj_remove_state(s, LV_STATE_CHECKED); }
static void val_fit(lv_obj_t *b) {   /* explicit width: a content-sized box next to a growing column gets squeezed */
    lv_point_t a, r; lv_text_get_size(&a, lv_label_get_text(lv_obj_get_child(b, 0)), &FM24, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    lv_text_get_size(&r, LV_SYMBOL_RIGHT, &FM24, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE); lv_obj_set_width(b, a.x + r.x + 12 + 10 + 4);
}
static void val_set(lv_obj_t *b, const char *txt) { if (b) { lv_label_set_text(lv_obj_get_child(b, 0), txt); val_fit(b); } }
/* "value >" on the right of a row, opens something */
static lv_obj_t *val_btn(lv_obj_t *p, const char *txt, lv_event_cb_t cb, void *ud) {
    lv_obj_t *b = clear_box(p, LV_SIZE_CONTENT, 72); lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE); lv_obj_set_flex_flow(b, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(b, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER); lv_obj_set_style_pad_column(b, 10, 0); lv_obj_set_style_pad_left(b, 12, 0);
    label(b, &FM24, T.accent, txt); label(b, &FM24, T.dim, LV_SYMBOL_RIGHT);
    if (cb) lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, ud); val_fit(b); return b;
}
/* segmented control: n buttons in a dark strip; the selected one is lighter */
static void seg_style(lv_obj_t *s, int sel) {
    for (uint32_t i = 0; i < lv_obj_get_child_count(s); i++) { lv_obj_t *b = lv_obj_get_child(s, i);
        lv_obj_set_style_bg_color(b, (int)i == sel ? T.line : T.bg, 0); lv_obj_set_style_text_color(lv_obj_get_child(b, 0), (int)i == sel ? T.fg : T.dim, 0); }
}
static lv_obj_t *seg_make(lv_obj_t *p, int w, const char *const *opts, int n, int sel, lv_event_cb_t cb) {
    lv_obj_t *s = box(p, w, 84, T.bg, 0); lv_obj_set_style_pad_all(s, 6, 0); lv_obj_set_flex_flow(s, LV_FLEX_FLOW_ROW); lv_obj_set_style_pad_column(s, 6, 0);
    for (int i = 0; i < n; i++) {
        lv_obj_t *b = lv_button_create(s); lv_obj_set_height(b, 72); lv_obj_set_flex_grow(b, 1); lv_obj_set_style_radius(b, 12, 0); lv_obj_set_style_shadow_width(b, 0, 0);
        lv_obj_t *l = label(b, &FM24, T.dim, opts[i]); lv_obj_center(l); lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);
    }
    seg_style(s, sel); return s;
}
static int seg_index(lv_event_t *e) { return (int)(intptr_t)lv_event_get_user_data(e); }
/* full-screen screen above everything, with a Back button */
static lv_obj_t *sub_scr;
static void sub_forget(void);
static void sub_close(void) { if (sub_scr) { lv_obj_delete_async(sub_scr); sub_scr = NULL; } sub_forget(); }
static void sub_close_cb(lv_event_t *e) { (void)e; sub_close(); }
static lv_obj_t *sub_open(const char *title) {
    sub_close(); sub_scr = box(lv_layer_top(), W, H, T.bg, 0); lv_obj_set_style_radius(sub_scr, 0, 0);
    lv_obj_add_flag(sub_scr, LV_OBJ_FLAG_SCROLLABLE); lv_obj_set_scroll_dir(sub_scr, LV_DIR_VER);
    lv_obj_set_flex_flow(sub_scr, LV_FLEX_FLOW_COLUMN); lv_obj_set_flex_align(sub_scr, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(sub_scr, 14, 0); lv_obj_set_style_pad_top(sub_scr, 24, 0); lv_obj_set_style_pad_bottom(sub_scr, 60, 0);
    lv_obj_t *top = clear_box(sub_scr, 660, 84); lv_obj_set_flex_flow(top, LV_FLEX_FLOW_ROW); lv_obj_set_flex_align(top, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(top, 12, 0);
    lv_obj_t *bk = clear_box(top, 84, 84); lv_obj_add_flag(bk, LV_OBJ_FLAG_CLICKABLE); lv_obj_add_event_cb(bk, sub_close_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *bl = label(bk, &FM36, T.fg, LV_SYMBOL_LEFT); lv_obj_center(bl);
    label(top, &FM36, T.fg, title);
    return sub_scr;
}

/* ===================== Now playing ===================== */
static lv_obj_t *pl_pill, *pl_dot, *pl_chain, *pl_pure;
static int pure_on;
/* live engine state from /run/zm2/dsp (tmpfs, cheap) */
static int r_dsee; static char r_in_fmt[24], r_out_dev[8], r_fx[64]; static unsigned r_in_rate, r_out_rate;
static void read_dsp_run(void) {
    char b[512]; r_dsee = 0; r_in_fmt[0] = r_out_dev[0] = r_fx[0] = 0; r_in_rate = r_out_rate = 0;
    if (read_file("/run/zm2/dsp", b, sizeof b) <= 0) return;
    char *x;
    if ((x = strstr(b, "dsee_active="))) r_dsee = atoi(x + 12);
    if (!strncmp(b, "effects=", 8) || (x = strstr(b, "\neffects="))) { char *v = !strncmp(b, "effects=", 8) ? b + 8 : x + 9; sscanf(v, "%63s", r_fx); if (!strcmp(r_fx, "-")) r_fx[0] = 0; }
    if ((x = strstr(b, "\ninput="))) sscanf(x + 7, "%23s %u", r_in_fmt, &r_in_rate);
    if ((x = strstr(b, "\noutput="))) sscanf(x + 8, "%7s %u", r_out_dev, &r_out_rate);
}
static void rate_q(char *b, size_t n, unsigned r) { if (r % 1000) snprintf(b, n, "%.1f kHz", r / 1000.0); else snprintf(b, n, "%u kHz", r / 1000); }
static void fmt_q(char *b, size_t n, const char *f, unsigned r) {
    if (!f || !f[0] || !r || f[0] == '-') { snprintf(b, n, "-"); return; }
    if (!strncmp(f, "DSD_U8", 6)) snprintf(b, n, "DSD%u", r * 8 / 44100);
    else if (!strncmp(f, "DSD_U16", 7)) snprintf(b, n, "DSD%u", r * 16 / 44100);
    else if (!strncmp(f, "DSD_U32", 7)) snprintf(b, n, "DSD%u", r * 32 / 44100);
    else if (!strncmp(f, "FLOAT", 5)) rate_q(b, n, r);   /* decoded by the app to float: the bit depth isn't known here */
    else { const char *bits = !strncmp(f, "S16", 3) ? "16" : !strncmp(f, "S24", 3) ? "24" : "32";
           if (r % 1000) snprintf(b, n, "%.1f kHz / %s bit", r / 1000.0, bits); else snprintf(b, n, "%u kHz / %s bit", r / 1000, bits); }
}
static int enhanced(const state_t *t) { return t->open && ((g_dsp_active && (r_dsee || r_fx[0])) || t->open == 2); }
static void source_fmt(const state_t *t, char *b, size_t n) {   /* what the source sends */
    if (g_dsp_active && r_in_rate) fmt_q(b, n, r_in_fmt, r_in_rate); else fmt_q(b, n, t->fmt, t->rate);
}
static void pill_update(const state_t *t) {
    if (!pl_pill) return;
    char f[48]; int en = enhanced(t);
    if (!t->open) { lv_label_set_text(lv_obj_get_child(pl_pill, 1), t->source[0] ? "Paused" : "Nothing playing"); lv_label_set_text(pl_chain, ""); lv_obj_set_style_bg_color(pl_dot, T.dim, 0); return; }
    source_fmt(t, f, sizeof f); lv_label_set_text(lv_obj_get_child(pl_pill, 1), f);
    lv_label_set_text(pl_chain, !en ? "Bit-perfect" : g_dsp_active && r_dsee && r_fx[0] ? "DSEE + Sony effects" : g_dsp_active && r_dsee ? "DSEE Ultimate"
        : g_dsp_active && r_fx[0] ? "Sony effects" : "DSD Remastering");
    lv_color_t c = en ? T.accent : T.good; lv_obj_set_style_text_color(pl_chain, c, 0); lv_obj_set_style_bg_color(pl_dot, c, 0);
}
static void pure_style(void) {
    if (!pl_pure) return;
    lv_obj_set_style_bg_opa(pl_pure, pure_on ? LV_OPA_COVER : LV_OPA_TRANSP, 0); lv_obj_set_style_bg_color(pl_pure, T.accent, 0);
    lv_obj_set_style_border_color(pl_pure, pure_on ? T.accent : T.line, 0);
    lv_obj_set_style_text_color(lv_obj_get_child(pl_pure, 0), pure_on ? T.accent_fg : T.dim, 0);
}
static const char *src_key(const char *s) {
    return !strcmp(s, "Roon") ? "roon" : !strcmp(s, "Spotify") ? "spotify" : !strcmp(s, "AirPlay") ? "airplay" : !strcmp(s, "UPnP") ? "upnp"
         : !strcmp(s, "HQPlayer") ? "hqplayer" : !strcmp(s, "PGGB") ? "pggb" : "";
}
static void sound_pure_update(void);
static void pure_cb(lv_event_t *e) {
    (void)e;
    if (!pure_on) {
        state_t t; pthread_mutex_lock(&SM); t = S; pthread_mutex_unlock(&SM);
        char c[160]; snprintf(c, sizeof c, CTL " pure on %s", t.open ? src_key(t.source) : ""); job_post(JOB_PURE, c);
        pure_on = 1; show_overlay("Pure Play on");
    } else { job_post(JOB_PURE, CTL " pure off"); pure_on = 0; show_overlay("Pure Play off"); }
    pure_style(); sound_pure_update();
}
static void vol_sl_cb(lv_event_t *e) {
    int v = lv_slider_get_value(lv_event_get_target(e)); int lim = vol_limit(); if (v > lim) v = lim;
    vol = v; ctl_set("master volume", v, 0); lv_label_set_text_fmt(pl_vol_lbl, "%d", v);
}

/* ---- signal path sheet ---- */
static lv_obj_t *sp_obj, *sp_body;
static void sp_close(void) { if (sp_obj) { lv_obj_delete_async(sp_obj); sp_obj = sp_body = NULL; } }
static void sp_close_cb(lv_event_t *e) { (void)e; sp_close(); }
static void sp_bg_cb(lv_event_t *e) { if (lv_event_get_target(e) == sp_obj) sp_close(); }
static lv_obj_t *dot(lv_obj_t *p, int d, lv_color_t c) { lv_obj_t *o = box(p, d, d, c, 0); lv_obj_set_style_radius(o, LV_RADIUS_CIRCLE, 0); return o; }
static void sp_stage(lv_obj_t *p, const char *name, const char *fmt, const char *nt, lv_color_t c, int first, int last) {
    const int RH = 108;   /* fixed row: the rail is drawn with plain boxes */
    lv_obj_t *r = clear_box(p, W - 88, RH);
    if (!first) { lv_obj_t *a = box(r, 2, 18, T.line, 0); lv_obj_set_style_radius(a, 0, 0); lv_obj_set_pos(a, 7, 0); }
    lv_obj_t *d = dot(r, 16, c); lv_obj_set_pos(d, 0, 18);
    if (!last) { lv_obj_t *b = box(r, 2, RH - 34, T.line, 0); lv_obj_set_style_radius(b, 0, 0); lv_obj_set_pos(b, 7, 34); }
    lv_obj_t *n = label(r, &FM28, T.fg, name); lv_obj_set_pos(n, 38, 6);
    lv_obj_t *f = label(r, &FM20, T.dim, fmt); lv_obj_align(f, LV_ALIGN_TOP_RIGHT, 0, 12);
    lv_obj_t *dl = label(r, &FM20, T.dim, nt); lv_obj_set_width(dl, W - 88 - 38); lv_label_set_long_mode(dl, LV_LABEL_LONG_DOT); lv_obj_set_pos(dl, 38, 48);
}
static const char *src_note(const char *s) {
    return !strcmp(s, "Spotify") ? "Spotify Connect" : !strcmp(s, "Roon") ? "From Roon" : !strcmp(s, "AirPlay") ? "Kept in time with the sender, no resampling"
         : !strcmp(s, "UPnP") ? "UPnP / DLNA renderer" : !strcmp(s, "HQPlayer") ? "From HQPlayer, always bit-perfect" : !strcmp(s, "PGGB") ? "From PGGB, always bit-perfect" : "";
}
static void sp_fill(void) {
    if (!sp_body) return;
    lv_obj_clean(sp_body);
    state_t t; pthread_mutex_lock(&SM); t = S; pthread_mutex_unlock(&SM); read_dsp_run();
    int en = enhanced(&t); lv_color_t mc = en ? T.accent : T.good;
    /* head */
    lv_obj_t *hd = clear_box(sp_body, W - 88, 90);
    label(hd, &FM36, T.fg, "Signal path");
    lv_obj_t *q = clear_box(hd, 540, 34); lv_obj_align(q, LV_ALIGN_BOTTOM_LEFT, 0, 0); lv_obj_set_flex_flow(q, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(q, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER); lv_obj_set_style_pad_column(q, 10, 0);
    dot(q, 12, t.open ? mc : T.dim);
    label(q, &FM20, t.open ? mc : T.dim, !t.open ? "Idle" : pure_on ? "Pure Play: bit-perfect, quiet" : en ? "Enhanced by Sony DSP" : "Bit-perfect");
    lv_obj_t *x = box(hd, 72, 72, T.line, 0); lv_obj_set_style_radius(x, LV_RADIUS_CIRCLE, 0); lv_obj_align(x, LV_ALIGN_TOP_RIGHT, 0, 0);
    lv_obj_add_flag(x, LV_OBJ_FLAG_CLICKABLE); lv_obj_add_event_cb(x, sp_close_cb, LV_EVENT_CLICKED, NULL); lv_obj_center(label(x, &FM28, T.fg, LV_SYMBOL_CLOSE));
    /* stages */
    lv_obj_t *st = clear_box(sp_body, W - 88, LV_SIZE_CONTENT); lv_obj_set_flex_flow(st, LV_FLEX_FLOW_COLUMN); lv_obj_set_style_pad_top(st, 10, 0);
    if (!t.open) {
        sp_stage(st, "Nothing playing", "", "No processing runs while idle. Volume is set in the amplifier.", T.dim, 1, 1);
    } else {
        const char *name[9], *note_[9]; char fm[9][48]; lv_color_t col[9]; int n = 0;
        source_fmt(&t, fm[n], sizeof fm[0]); name[n] = t.source[0] ? t.source : "Source"; note_[n] = src_note(t.source); col[n++] = T.good;
        if (g_dsp_active && r_dsee) { rate_q(fm[n], sizeof fm[0], r_out_rate ? r_out_rate : t.rate); name[n] = "DSEE Ultimate"; note_[n] = "Sony, set for lossless music"; col[n++] = T.accent; }
        if (g_dsp_active && strstr(r_fx, "dcpl=")) { char *v = strstr(r_fx, "dcpl=") + 5; snprintf(fm[n], sizeof fm[0], "Type %c, %s", v[0] == 'b' ? 'B' : 'A', !strncmp(v + 2, "low", 3) ? "Low" : !strncmp(v + 2, "high", 4) ? "High" : "Standard");
            name[n] = "DC Phase Linearizer"; note_[n] = "Analogue-style bass phase"; col[n++] = T.accent; }
        if (g_dsp_active && strstr(r_fx, "dyn=")) { fm[n][0] = 0; name[n] = "Dynamic Normalizer"; note_[n] = "Evens out loudness"; col[n++] = T.accent; }
        if (g_dsp_active && strstr(r_fx, "vinyl=")) { int v = atoi(strstr(r_fx, "vinyl=") + 6); static const char *vn[5] = {"", "Standard", "Arm resonance", "Turntable resonance", "Surface noise"};
            snprintf(fm[n], sizeof fm[0], "%s", v >= 1 && v <= 4 ? vn[v] : ""); name[n] = "Vinyl Processor"; note_[n] = "Record player character"; col[n++] = T.accent; }
        if (t.open == 2) { snprintf(fm[n], sizeof fm[0], "DSD 11.2 MHz"); name[n] = "DSD Remastering"; note_[n] = "Sony's chip turns PCM into DSD"; col[n++] = T.accent; }
        fmt_q(fm[n], sizeof fm[0], t.fmt, t.rate); name[n] = "S-Master HX"; note_[n] = en ? "Direct, no resampling" : "Bit-perfect, no processing"; col[n++] = T.good;
        snprintf(fm[n], sizeof fm[0], "Volume %d", vol); name[n] = !strcmp(t.jack, "4.4") ? "4.4 mm balanced" : !strcmp(t.jack, "3.5") ? "3.5 mm" : "Headphone out";
        note_[n] = "Volume set in the amplifier"; col[n++] = T.good;
        for (int i = 0; i < n; i++) sp_stage(st, name[i], fm[i], note_[i], col[i], i == 0, i == n - 1);
    }
    /* engine health */
    char b[512] = ""; long xr = 0, cl = 0, ce = 0; double dmax = 0; char *y;
    if (read_file("/run/zm2/dsp-stats", b, sizeof b) > 0) {
        if ((y = strstr(b, "out_xruns="))) xr = atol(y + 10); if ((y = strstr(b, "clipped="))) cl = atol(y + 8);
        if ((y = strstr(b, "cap_errs="))) ce = atol(y + 9); if ((y = strstr(b, "dsee_max_ms="))) dmax = atof(y + 12); }
    lv_obj_t *hl = box(sp_body, W - 88, LV_SIZE_CONTENT, T.panel, 0); lv_obj_set_style_radius(hl, 0, 0); lv_obj_set_style_pad_ver(hl, 18, 0);
    lv_obj_set_style_border_side(hl, LV_BORDER_SIDE_TOP, 0); lv_obj_set_style_border_width(hl, 1, 0); lv_obj_set_style_border_color(hl, T.line, 0);
    char h[200], ex[64]; int dm = (int)(dmax * 10 + 0.5);
    if (pure_on) snprintf(ex, sizeof ex, "Audio core isolated"); else if (r_dsee || r_fx[0]) snprintf(ex, sizeof ex, "Sony DSP %d.%d ms per block", dm / 10, dm % 10); else snprintf(ex, sizeof ex, "Input errors %ld", ce);
    snprintf(h, sizeof h, "Dropouts %ld     Clipping %ld     %s     High gain %s", xr, cl, ex, ctl_get("headphone smaster btl gain mode", 1) == 1 ? "on" : "off");
    lv_obj_t *hlb = label(hl, &FM20, (xr || cl || ce) ? T.warn : T.dim, h); lv_obj_set_width(hlb, LV_PCT(100)); lv_label_set_long_mode(hlb, LV_LABEL_LONG_WRAP);
    lv_obj_t *lg = box(sp_body, W - 88, 50, T.panel, 0); lv_obj_set_style_radius(lg, 0, 0); lv_obj_set_flex_flow(lg, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(lg, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER); lv_obj_set_style_pad_column(lg, 10, 0);
    lv_obj_set_style_border_side(lg, LV_BORDER_SIDE_TOP, 0); lv_obj_set_style_border_width(lg, 1, 0); lv_obj_set_style_border_color(lg, T.line, 0); lv_obj_set_style_pad_top(lg, 14, 0);
    dot(lg, 10, T.good); label(lg, &FM20, T.dim, "Bit-perfect      "); dot(lg, 10, T.accent); label(lg, &FM20, T.dim, "Enhanced by Sony DSP");
}
static void sp_open_cb(lv_event_t *e) {
    (void)e; sp_close();
    sp_obj = lv_obj_create(lv_layer_top()); lv_obj_set_size(sp_obj, W, H); lv_obj_set_pos(sp_obj, 0, 0);
    lv_obj_set_style_bg_color(sp_obj, lv_color_black(), 0); lv_obj_set_style_bg_opa(sp_obj, LV_OPA_60, 0);
    lv_obj_set_style_border_width(sp_obj, 0, 0); lv_obj_set_style_radius(sp_obj, 0, 0); lv_obj_set_style_pad_all(sp_obj, 0, 0); lv_obj_remove_flag(sp_obj, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(sp_obj, LV_OBJ_FLAG_CLICKABLE); lv_obj_add_event_cb(sp_obj, sp_bg_cb, LV_EVENT_CLICKED, NULL);
    sp_body = lv_obj_create(sp_obj); lv_obj_set_size(sp_body, W, LV_SIZE_CONTENT); lv_obj_align(sp_body, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_bg_color(sp_body, T.panel, 0); lv_obj_set_style_border_width(sp_body, 0, 0); lv_obj_set_style_radius(sp_body, 28, 0);
    lv_obj_set_style_pad_hor(sp_body, 44, 0); lv_obj_set_style_pad_top(sp_body, 34, 0); lv_obj_set_style_pad_bottom(sp_body, 44, 0);
    lv_obj_set_flex_flow(sp_body, LV_FLEX_FLOW_COLUMN); lv_obj_remove_flag(sp_body, LV_OBJ_FLAG_SCROLLABLE);
    sp_fill();
}

static void build_player(lv_obj_t *p) {
    pl_bg = p; lv_obj_set_style_bg_opa(p, LV_OPA_COVER, 0); lv_obj_remove_flag(p, LV_OBJ_FLAG_SCROLLABLE);
    const int X = 56, CW = W - 2 * X;   /* content column */
    pl_cover_ph = box(p, CW, 560, T.panel, 0); lv_obj_set_style_radius(pl_cover_ph, 18, 0); lv_obj_align(pl_cover_ph, LV_ALIGN_TOP_LEFT, X, 22);
    lv_obj_add_flag(pl_cover_ph, LV_OBJ_FLAG_CLICKABLE); lv_obj_add_event_cb(pl_cover_ph, dbl_tap_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_center(label(pl_cover_ph, &FM48, T.dim, LV_SYMBOL_AUDIO));
    pl_cover = lv_image_create(p); lv_obj_set_size(pl_cover, CW, 560); lv_obj_align(pl_cover, LV_ALIGN_TOP_LEFT, X, 22); lv_image_set_inner_align(pl_cover, LV_IMAGE_ALIGN_CENTER);
    lv_obj_set_style_radius(pl_cover, 18, 0); lv_obj_set_style_clip_corner(pl_cover, true, 0);
    lv_obj_add_flag(pl_cover, LV_OBJ_FLAG_HIDDEN | LV_OBJ_FLAG_CLICKABLE); lv_obj_add_event_cb(pl_cover, dbl_tap_cb, LV_EVENT_CLICKED, NULL);
    pl_title = label(p, &FM48, T.fg, ""); lv_obj_set_width(pl_title, CW); lv_label_set_long_mode(pl_title, LV_LABEL_LONG_SCROLL_CIRCULAR); lv_obj_align(pl_title, LV_ALIGN_TOP_LEFT, X, 610);
    pl_artist = label(p, &FM28, T.dim, ""); lv_obj_set_width(pl_artist, CW); lv_label_set_long_mode(pl_artist, LV_LABEL_LONG_SCROLL_CIRCULAR); lv_obj_align(pl_artist, LV_ALIGN_TOP_LEFT, X, 672);
    /* format pill (opens the signal path) + Pure Play */
    lv_obj_t *row = clear_box(p, CW + 14, 60); lv_obj_align(row, LV_ALIGN_TOP_LEFT, X - 14, 724);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW); lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER); lv_obj_set_style_pad_column(row, 14, 0);
    pl_pill = box(row, 10, 60, T.panel, 0); lv_obj_set_flex_grow(pl_pill, 1); lv_obj_set_style_radius(pl_pill, 30, 0); lv_obj_set_style_pad_hor(pl_pill, 16, 0);
    lv_obj_set_flex_flow(pl_pill, LV_FLEX_FLOW_ROW); lv_obj_set_flex_align(pl_pill, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER); lv_obj_set_style_pad_column(pl_pill, 12, 0);
    lv_obj_add_flag(pl_pill, LV_OBJ_FLAG_CLICKABLE); lv_obj_add_event_cb(pl_pill, sp_open_cb, LV_EVENT_CLICKED, NULL);
    pl_dot = dot(pl_pill, 12, T.dim); label(pl_pill, &FM20, T.dim, ""); pl_chain = label(pl_pill, &FM20, T.good, "");
    lv_obj_t *sp = clear_box(pl_pill, 1, 1); lv_obj_set_flex_grow(sp, 1); label(pl_pill, &FM20, T.dim, LV_SYMBOL_RIGHT);
    pl_pure = box(row, LV_SIZE_CONTENT, 60, T.accent, 2); lv_obj_set_style_radius(pl_pure, 30, 0); lv_obj_set_style_pad_hor(pl_pure, 22, 0);
    lv_obj_add_flag(pl_pure, LV_OBJ_FLAG_CLICKABLE); lv_obj_add_event_cb(pl_pure, pure_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *pt = label(pl_pure, &FM20, T.dim, LV_SYMBOL_POWER "  Pure Play"); lv_obj_center(pt);
    pure_style();
    /* transport */
    lv_obj_t *tr = clear_box(p, CW, 140); lv_obj_align(tr, LV_ALIGN_TOP_LEFT, X, 820); lv_obj_add_flag(tr, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_flex_flow(tr, LV_FLEX_FLOW_ROW); lv_obj_set_flex_align(tr, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER); lv_obj_set_style_pad_column(tr, 60, 0);
    lv_obj_t *pv = button(tr, LV_SYMBOL_PREV, 100, 100, btn_cb, "prev", 0); lv_obj_set_style_bg_opa(pv, 0, 0); lv_obj_set_style_border_width(pv, 0, 0);
    pl_play = button(tr, LV_SYMBOL_PLAY, 124, 124, btn_cb, "play", 1); lv_obj_set_style_radius(pl_play, LV_RADIUS_CIRCLE, 0); lv_obj_set_style_text_font(lv_obj_get_child(pl_play, 0), &FM36, 0);
    lv_obj_t *nx = button(tr, LV_SYMBOL_NEXT, 100, 100, btn_cb, "next", 0); lv_obj_set_style_bg_opa(nx, 0, 0); lv_obj_set_style_border_width(nx, 0, 0);
    /* volume */
    lv_obj_t *vr = clear_box(p, CW, 70); lv_obj_align(vr, LV_ALIGN_TOP_LEFT, X, 990); lv_obj_add_flag(vr, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_flex_flow(vr, LV_FLEX_FLOW_ROW); lv_obj_set_flex_align(vr, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER); lv_obj_set_style_pad_column(vr, 24, 0);
    label(vr, &FM28, T.dim, LV_SYMBOL_VOLUME_MAX);
    pl_vol_sl = lv_slider_create(vr); lv_obj_set_height(pl_vol_sl, 12); lv_obj_set_flex_grow(pl_vol_sl, 1); lv_obj_set_style_pad_ver(pl_vol_sl, 0, 0);
    lv_obj_set_style_bg_color(pl_vol_sl, T.line, 0); lv_obj_set_style_bg_color(pl_vol_sl, T.accent, LV_PART_INDICATOR); lv_obj_set_style_bg_color(pl_vol_sl, T.fg, LV_PART_KNOB);
    lv_obj_set_style_pad_all(pl_vol_sl, 12, LV_PART_KNOB); lv_obj_set_ext_click_area(pl_vol_sl, 28);
    lv_obj_add_event_cb(pl_vol_sl, vol_sl_cb, LV_EVENT_VALUE_CHANGED, NULL);
    pl_vol_lbl = label(vr, &FM28, T.fg, ""); lv_obj_set_width(pl_vol_lbl, 60); lv_obj_set_style_text_align(pl_vol_lbl, LV_TEXT_ALIGN_RIGHT, 0);
}

/* ===================== Sound ===================== */
static void shell_quote(char *dst, size_t n, const char *s);
static void dsp_post(const char *args) { char c[400]; snprintf(c, sizeof c, CTL " dsp %s", args); job_post(JOB_DSPSET, c); }
static lv_obj_t *dd_make(lv_obj_t *p, const char *opts, int w, int sel, lv_event_cb_t cb) {
    lv_obj_t *d = lv_dropdown_create(p); lv_dropdown_set_options(d, opts); lv_obj_set_width(d, w); lv_dropdown_set_selected(d, sel);
    lv_obj_set_style_text_font(d, &FM24, 0); lv_obj_set_style_text_font(lv_dropdown_get_list(d), &FM28, 0); lv_obj_set_style_pad_ver(lv_dropdown_get_list(d), 10, 0);
    if (cb) lv_obj_add_event_cb(d, cb, LV_EVENT_VALUE_CHANGED, NULL); return d;
}
/* saved Sony settings, from "zm2ctl dsp get" (while Pure Play is on it reports the values Pure Play will put back) */
static int d_dsee = 1, d_dyn, d_dsd, dsp_syncing; static char d_dcpl[12] = "off", d_vinyl[12] = "off";
static lv_obj_t *hg_sw, *dsee_sw, *dcpl_val, *dyn_sw, *vinyl_val, *dsd_sw, *snd_note;
static const char *DCPL_K[6] = {"a_low", "a_std", "a_high", "b_low", "b_std", "b_high"};
static const char *VIN_K[5] = {"off", "standard", "arm", "turntable", "surface"}, *VIN_L[5] = {"Off", "Standard", "Arm resonance", "Turntable resonance", "Surface noise"};
static void dcpl_text(char *b, size_t n) {
    if (strlen(d_dcpl) != 5 && strlen(d_dcpl) != 6) { snprintf(b, n, "Off"); return; }
    const char *s = d_dcpl + 2; snprintf(b, n, "Type %c, %s", d_dcpl[0] == 'b' ? 'B' : 'A', !strcmp(s, "low") ? "Low" : !strcmp(s, "high") ? "High" : "Standard");
}
static int vin_index(void) { for (int i = 0; i < 5; i++) if (!strcmp(d_vinyl, VIN_K[i])) return i; return 0; }
static void sound_show(void) {
    dsp_syncing = 1;
    sw_set(dsee_sw, d_dsee); sw_set(dyn_sw, d_dyn); sw_set(dsd_sw, d_dsd);
    char b[48]; dcpl_text(b, sizeof b); val_set(dcpl_val, b); val_set(vinyl_val, VIN_L[vin_index()]);
    dsp_syncing = 0;
}
static void sound_pure_update(void) {
    lv_obj_t *o[5] = {dsee_sw, dcpl_val, dyn_sw, vinyl_val, dsd_sw};
    for (int i = 0; i < 5; i++) if (o[i]) { if (pure_on) lv_obj_add_state(o[i], LV_STATE_DISABLED); else lv_obj_remove_state(o[i], LV_STATE_DISABLED);
        lv_obj_set_style_opa(lv_obj_get_parent(o[i]), pure_on ? LV_OPA_50 : LV_OPA_COVER, 0); }
    if (snd_note) lv_label_set_text(snd_note, pure_on
        ? "Pure Play is on: Sony settings are paused and everything plays bit-perfect. Turn Pure Play off on the Now playing screen to bring them back."
        : "Sony settings apply to Spotify, AirPlay and UPnP, and are paused while Pure Play is on. Roon, HQPlayer and PGGB always play bit-perfect. High gain and the volume limit apply to everything.");
}
static void dsp_apply_state(const char *out) {   /* parse "zm2ctl dsp get" */
    char b[4096]; snprintf(b, sizeof b, "%s", out); int out3 = 0, pure = 0;
    d_dsee = 0; d_dyn = 0; snprintf(d_dcpl, sizeof d_dcpl, "off"); snprintf(d_vinyl, sizeof d_vinyl, "off");
    for (char *sv, *l = strtok_r(b, "\n", &sv); l; l = strtok_r(NULL, "\n", &sv)) {
        char *v = strchr(l, '='); if (!v) continue; *v++ = 0;
        if (!strcmp(l, "dsee")) d_dsee = atoi(v);
        else if (!strcmp(l, "output") && !strchr(v, ' ')) out3 = !strcmp(v, "dev3");
        else if (!strcmp(l, "dynnorm")) d_dyn = atoi(v);
        else if (!strcmp(l, "dcpl")) snprintf(d_dcpl, sizeof d_dcpl, "%s", v);
        else if (!strcmp(l, "vinyl")) snprintf(d_vinyl, sizeof d_vinyl, "%s", v);
        else if (!strcmp(l, "pure")) pure = !strcmp(v, "on");
    }
    d_dsd = out3;
    if (pure != pure_on) { pure_on = pure; pure_style(); sound_pure_update(); }
    sound_show();
}
static void dsee_cb(lv_event_t *e) { if (dsp_syncing) return; d_dsee = lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED); dsp_post(d_dsee ? "set dsee 1" : "set dsee 0"); }
static void dyn_cb(lv_event_t *e) { if (dsp_syncing) return; d_dyn = lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED); dsp_post(d_dyn ? "set dynnorm 1" : "set dynnorm 0"); }
static void dsd_cb(lv_event_t *e) { if (dsp_syncing) return; d_dsd = lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED); dsp_post(d_dsd ? "set output dev3" : "set output dev0"); }
static void gain_cb(lv_event_t *e) { int hi = lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED);
    ctl_set("headphone smaster btl gain mode", hi, 1); ctl_set("headphone smaster se gain mode", hi, 1); char b[4]; snprintf(b, sizeof b, "%d", hi); save_setting("high_gain", b); show_overlay(hi ? "High gain" : "Normal gain"); }
static lv_obj_t *limit_slider;
static void apply_limit(int v) { if (v < 20) v = 20; if (v > 120) v = 120; char b[8]; snprintf(b, sizeof b, "%d", v);
    if (limit_path[0]) write_file(limit_path, b); save_setting("volume_limit", b);
    if (set_limit_lbl) lv_label_set_text_fmt(set_limit_lbl, "%d of 120. Apps at full volume reach this level", v);
    if (limit_slider && lv_slider_get_value(limit_slider) != v) lv_slider_set_value(limit_slider, v, LV_ANIM_OFF); if (vol > v) set_volume(v); else show_vol(); }
static void limit_cb(lv_event_t *e) { apply_limit(lv_slider_get_value(lv_event_get_target(e))); }
static void limit_drag_cb(lv_event_t *e) { if (set_limit_lbl) lv_label_set_text_fmt(set_limit_lbl, "%d of 120. Apps at full volume reach this level", (int)lv_slider_get_value(lv_event_get_target(e))); }
static lv_obj_t *slider_make(lv_obj_t *p, int w, int lo, int hi, int v) {
    lv_obj_t *s = lv_slider_create(p); lv_obj_set_size(s, w, 12); lv_slider_set_range(s, lo, hi); lv_slider_set_value(s, v, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(s, T.line, 0); lv_obj_set_style_bg_color(s, T.accent, LV_PART_INDICATOR); lv_obj_set_style_bg_color(s, T.fg, LV_PART_KNOB);
    lv_obj_set_style_pad_all(s, 12, LV_PART_KNOB); lv_obj_set_ext_click_area(s, 24); return s;
}

/* DC Phase Linearizer detail */
static lv_obj_t *dc_sw, *dc_type, *dc_str;
static void dc_post(void) {
    char a[64]; snprintf(a, sizeof a, "set dcpl %s", d_dcpl); dsp_post(a);
    char b[48]; dcpl_text(b, sizeof b); val_set(dcpl_val, b);
    int on = strcmp(d_dcpl, "off") != 0; lv_obj_t *g[2] = {dc_type, dc_str};
    for (int i = 0; i < 2; i++) if (g[i]) { lv_obj_set_style_opa(g[i], on ? LV_OPA_COVER : LV_OPA_40, 0); if (on) lv_obj_remove_state(g[i], LV_STATE_DISABLED); else lv_obj_add_state(g[i], LV_STATE_DISABLED); }
}
static int dc_cur_type(void) { return d_dcpl[0] == 'b'; }
static int dc_cur_str(void) { const char *s = strlen(d_dcpl) > 2 ? d_dcpl + 2 : "std"; return !strcmp(s, "low") ? 0 : !strcmp(s, "high") ? 2 : 1; }
static void dc_sw_cb(lv_event_t *e) { int on = lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED);
    snprintf(d_dcpl, sizeof d_dcpl, "%s", on ? DCPL_K[dc_cur_type() * 3 + dc_cur_str()] : "off"); if (on && !strcmp(d_dcpl, "off")) snprintf(d_dcpl, sizeof d_dcpl, "a_std"); dc_post(); }
static void dc_type_cb(lv_event_t *e) { if (!strcmp(d_dcpl, "off")) return; int t = seg_index(e); snprintf(d_dcpl, sizeof d_dcpl, "%s", DCPL_K[t * 3 + dc_cur_str()]); seg_style(dc_type, t); dc_post(); }
static void dc_str_cb(lv_event_t *e) { if (!strcmp(d_dcpl, "off")) return; int s = seg_index(e); snprintf(d_dcpl, sizeof d_dcpl, "%s", DCPL_K[dc_cur_type() * 3 + s]); seg_style(dc_str, s); dc_post(); }
static void sub_forget(void);
static void dcpl_open_cb(lv_event_t *e) {
    (void)e; if (pure_on) return; lv_obj_t *s = sub_open("DC Phase Linearizer");
    note(s, "Shifts low-frequency phase the way an analogue amplifier does, for a fuller, warmer bass.");
    lv_obj_t *r = row2(s, "On", NULL, NULL); dc_sw = sw_make(r, strcmp(d_dcpl, "off") != 0, dc_sw_cb, NULL);
    section(s, "Type"); static const char *ty[2] = {"Type A", "Type B"}; dc_type = seg_make(s, 660, ty, 2, dc_cur_type(), dc_type_cb);
    section(s, "Strength"); static const char *st[3] = {"Low", "Standard", "High"}; dc_str = seg_make(s, 660, st, 3, dc_cur_str(), dc_str_cb);
    int on = strcmp(d_dcpl, "off") != 0; lv_obj_set_style_opa(dc_type, on ? LV_OPA_COVER : LV_OPA_40, 0); lv_obj_set_style_opa(dc_str, on ? LV_OPA_COVER : LV_OPA_40, 0);
}
/* Vinyl Processor detail */
static lv_obj_t *vin_rows[5];
static void vin_mark(void) { int k = vin_index(); for (int i = 0; i < 5; i++) if (vin_rows[i]) lv_label_set_text(lv_obj_get_child(vin_rows[i], 1), i == k ? LV_SYMBOL_OK : ""); }
static void vin_cb(lv_event_t *e) { int i = (int)(intptr_t)lv_event_get_user_data(e); snprintf(d_vinyl, sizeof d_vinyl, "%s", VIN_K[i]);
    char a[48]; snprintf(a, sizeof a, "set vinyl %s", VIN_K[i]); dsp_post(a); val_set(vinyl_val, VIN_L[i]); vin_mark(); }
static void vinyl_open_cb(lv_event_t *e) {
    (void)e; if (pure_on) return; lv_obj_t *s = sub_open("Vinyl Processor");
    note(s, "Adds the character of a record player: the tone arm and turntable resonances and a little surface noise. Pick one, or Off.");
    for (int i = 0; i < 5; i++) {
        lv_obj_t *r = card(s, 100); lv_obj_add_flag(r, LV_OBJ_FLAG_CLICKABLE); lv_obj_add_event_cb(r, vin_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i); vin_rows[i] = r;
        lv_obj_t *l = label(r, &FM28, T.fg, VIN_L[i]); lv_obj_align(l, LV_ALIGN_LEFT_MID, 0, 0);
        lv_obj_t *m = label(r, &FM28, T.accent, ""); lv_obj_align(m, LV_ALIGN_RIGHT_MID, 0, 0);
    }
    vin_mark();
}
static void build_sound(lv_obj_t *p) {
    col_page(p);
    section(p, "Output");
    lv_obj_t *r = row2(p, "High gain", "More drive for hard-to-drive headphones", NULL);
    hg_sw = sw_make(r, ctl_get("headphone smaster btl gain mode", 1) == 1, gain_cb, NULL);
    lv_obj_t *lc = card(p, LV_SIZE_CONTENT); lv_obj_set_flex_flow(lc, LV_FLEX_FLOW_COLUMN); lv_obj_set_style_pad_row(lc, 6, 0);
    label(lc, &FM28, T.fg, "Volume limit");
    set_limit_lbl = label(lc, &FM20, T.dim, ""); lv_label_set_text_fmt(set_limit_lbl, "%d of 120. Apps at full volume reach this level", vol_limit());
    lv_obj_t *gap = clear_box(lc, 10, 14); (void)gap;
    limit_slider = slider_make(lc, 600, 20, 120, vol_limit());
    lv_obj_add_event_cb(limit_slider, limit_cb, LV_EVENT_RELEASED, NULL); lv_obj_add_event_cb(limit_slider, limit_drag_cb, LV_EVENT_VALUE_CHANGED, NULL);
    clear_box(lc, 10, 14);
    section(p, "Sony sound settings");
    r = row2(p, "DSEE Ultimate", "Restores detail lost in compressed and CD-quality music", NULL); dsee_sw = sw_make(r, d_dsee, dsee_cb, NULL);
    r = row2(p, "DC Phase Linearizer", "Low-end feel of an analogue amplifier", NULL); dcpl_val = val_btn(r, "Off", dcpl_open_cb, NULL);
    r = row2(p, "Dynamic Normalizer", "Evens out loudness between tracks", NULL); dyn_sw = sw_make(r, d_dyn, dyn_cb, NULL);
    r = row2(p, "Vinyl Processor", "Sound of a record player", NULL); vinyl_val = val_btn(r, "Off", vinyl_open_cb, NULL);
    r = row2(p, "DSD Remastering", "Converts music to DSD 11.2 MHz before the amplifier", NULL); dsd_sw = sw_make(r, d_dsd, dsd_cb, NULL);
    snd_note = note(p, "");
    sound_show(); sound_pure_update();
    job_post(JOB_DSP, CTL " dsp get");
}

/* ===================== Sources ===================== */
static lv_obj_t *key_dlg, *key_ta, *key_lbl, *key_btn;
static int spotify_key_set(void) { char b[2048]; if (read_file("/etc/soloist/env", b, sizeof b) <= 0) return 0; char *k = strstr(b, "SOLOIST_API_KEY="); return k && k[16] && k[16] != '\n' && k[16] != '"'; }
static void key_show(void) { if (!key_lbl) return; int s = spotify_key_set(); lv_label_set_text(key_lbl, s ? "Saved on the player" : "Not set. Spotify needs your own Soloist API key"); val_set(key_btn, s ? "Change" : "Add"); }
static void key_close(void) { if (key_dlg) { lv_obj_delete_async(key_dlg); key_dlg = key_ta = NULL; } }
static int key_save(const char *k) {
    size_t n = strlen(k); if (n < 8 || n > 128) return -1;
    for (size_t i = 0; i < n; i++) if (!(k[i] == '_' || k[i] == '-' || (k[i] >= '0' && k[i] <= '9') || (k[i] >= 'a' && k[i] <= 'z') || (k[i] >= 'A' && k[i] <= 'Z'))) return -1;
    char old[2048] = "", out[2600]; if (read_file("/etc/soloist/env", old, sizeof old) <= 0) snprintf(old, sizeof old, "SOLOIST_NAME=\"ZM2\"\n");
    size_t o = (size_t)snprintf(out, sizeof out, "SOLOIST_API_KEY=%s\n", k);
    for (char *sv, *l = strtok_r(old, "\n", &sv); l; l = strtok_r(NULL, "\n", &sv)) if (strncmp(l, "SOLOIST_API_KEY=", 16) && o < sizeof out - 2) o += (size_t)snprintf(out + o, sizeof out - o, "%s\n", l);
    mkdir("/etc/soloist", 0755); int fd = open("/etc/soloist/env.t", O_WRONLY | O_CREAT | O_TRUNC, 0600); if (fd < 0) return -1;
    if (write(fd, out, strlen(out)) < 0) { close(fd); return -1; } fsync(fd); close(fd); rename("/etc/soloist/env.t", "/etc/soloist/env");
    job_post(JOB_NONE, "systemctl is-enabled -q soloist && systemctl restart soloist"); return 0;
}
static void key_kb_cb(lv_event_t *e) {
    lv_event_code_t c = lv_event_get_code(e);
    if (c == LV_EVENT_READY) { char k[160]; snprintf(k, sizeof k, "%s", lv_textarea_get_text(key_ta)); key_close();
        if (!k[0]) return; show_overlay(key_save(k) ? "Key not valid" : "Key saved"); key_show(); }
    else if (c == LV_EVENT_CANCEL) key_close();
}
static void key_open_cb(lv_event_t *e) {
    (void)e; key_dlg = box(lv_layer_top(), W, H, T.bg, 0); lv_obj_set_style_radius(key_dlg, 0, 0);
    lv_obj_t *t = label(key_dlg, &FM28, T.fg, "Soloist API key"); lv_obj_align(t, LV_ALIGN_TOP_LEFT, 30, 120);
    key_ta = lv_textarea_create(key_dlg); lv_textarea_set_one_line(key_ta, true); lv_obj_set_width(key_ta, 660); lv_obj_align(key_ta, LV_ALIGN_TOP_MID, 0, 180);
    lv_textarea_set_password_mode(key_ta, true);
    lv_obj_t *k = lv_keyboard_create(key_dlg); lv_keyboard_set_textarea(k, key_ta); big_keyboard(k, key_ta); lv_obj_add_event_cb(k, key_kb_cb, LV_EVENT_ALL, NULL);
    lv_obj_t *h = label(key_dlg, &FM20, T.dim, "Press " LV_SYMBOL_OK " to save, " LV_SYMBOL_KEYBOARD " to cancel. Stored only on the player, readable by root.");
    lv_obj_set_width(h, 660); lv_label_set_long_mode(h, LV_LABEL_LONG_WRAP); lv_obj_align(h, LV_ALIGN_TOP_MID, 0, 270);
}
static int pending_off = -1;
static void off_confirm_cb(lv_event_t *e) {
    lv_obj_t *btn = lv_event_get_target(e); int yes = !strcmp(lv_label_get_text(lv_obj_get_child(btn, 0)), "Turn off");
    if (pending_off >= 0) {
        if (yes) { char cmd[128]; snprintf(cmd, sizeof cmd, CTL " service off %s", SRC_NAMES[pending_off]); job_post(JOB_SERVICE, cmd); lv_label_set_text(src_state[pending_off], "Stopping..."); }
        else lv_obj_add_state(src_sw[pending_off], LV_STATE_CHECKED);
    }
    pending_off = -1; sheet_close();
}
static void src_sw_cb(lv_event_t *e) {
    int i = (int)(intptr_t)lv_event_get_user_data(e); int on = lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED);
    if (!on) { pending_off = i; char q[96]; snprintf(q, sizeof q, "Turn off %s?", SRC_LABEL[i]); big_confirm(q, "Turn off", "Cancel", off_confirm_cb, NULL); return; }
    char cmd[128]; snprintf(cmd, sizeof cmd, CTL " service on %s", SRC_NAMES[i]); job_post(JOB_SERVICE, cmd);
    lv_label_set_text(src_state[i], "Starting...");
}
/* USB DAC: the ZM2 as a wired DAC for a computer (zm2ctl usbdac on|off; the USB network link stays) */
static int usbdac_on(void) { char b[8] = ""; return read_file("/etc/zm2/usb_dac", b, sizeof b) > 0 && !strncmp(b, "on", 2); }
static void usbdac_cb(lv_event_t *e) { int on = lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED);
    job_post(JOB_NONE, on ? CTL " usbdac on" : CTL " usbdac off"); show_overlay(on ? "USB DAC on" : "USB DAC off"); }
/* Direct Wi-Fi: the player's own network (zm2ctl hotspot set on|off, zm2ctl hotspot password) */
static lv_obj_t *hs_sw, *hs_state, *hs_ssid_lbl, *hs_pw_lbl, *hs_dlg, *hs_ta;
static int hs_mode_on(void) { char b[16] = ""; return read_file("/etc/zm2/hotspot", b, sizeof b) > 0 && !strncmp(b, "on", 2); }
static void hs_conf(char *ssid, size_t ns, char *psk, size_t np) {
    char b[512] = ""; *ssid = *psk = 0; if (read_file("/etc/zm2/hotspot.conf", b, sizeof b) <= 0) return;
    for (char *sv, *l = strtok_r(b, "\n", &sv); l; l = strtok_r(NULL, "\n", &sv)) {
        if (!strncmp(l, "ssid=", 5)) snprintf(ssid, ns, "%s", l + 5); else if (!strncmp(l, "psk=", 4)) snprintf(psk, np, "%s", l + 4); }
}
static void hs_show(void) {
    if (!hs_ssid_lbl) return; char ss[64], k[80]; hs_conf(ss, sizeof ss, k, sizeof k);
    lv_label_set_text(hs_ssid_lbl, ss[0] ? ss : "Made the first time you switch it on"); lv_label_set_text(hs_pw_lbl, k[0] ? k : "-");
}
static void hs_sw_cb(lv_event_t *e) {
    int on = lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED);
    job_post(JOB_SERVICE, on ? CTL " hotspot set on" : CTL " hotspot set off"); lv_label_set_text(hs_state, on ? "Starting..." : "Stopping...");
}
static void hs_close(void) { if (hs_dlg) { lv_obj_delete_async(hs_dlg); hs_dlg = hs_ta = NULL; } }
static void hs_kb_cb(lv_event_t *e) {
    lv_event_code_t c = lv_event_get_code(e);
    if (c == LV_EVENT_READY) {
        char k[80], q[200], cmd[280]; snprintf(k, sizeof k, "%s", lv_textarea_get_text(hs_ta)); hs_close();
        size_t n = strlen(k); if (!n) return; if (n < 8 || n > 63) { show_overlay("Use 8 to 63 characters"); return; }
        shell_quote(q, sizeof q, k); snprintf(cmd, sizeof cmd, CTL " hotspot password %s", q); job_post(JOB_SERVICE, cmd);
        lv_label_set_text(hs_pw_lbl, k); show_overlay("Password saved");
    } else if (c == LV_EVENT_CANCEL) hs_close();
}
static void hs_pw_open_cb(lv_event_t *e) {
    (void)e; char ss[64], k[80]; hs_conf(ss, sizeof ss, k, sizeof k);
    hs_dlg = box(lv_layer_top(), W, H, T.bg, 0); lv_obj_set_style_radius(hs_dlg, 0, 0);
    lv_obj_t *t = label(hs_dlg, &FM28, T.fg, "Direct Wi-Fi password"); lv_obj_align(t, LV_ALIGN_TOP_LEFT, 30, 120);
    hs_ta = lv_textarea_create(hs_dlg); lv_textarea_set_one_line(hs_ta, true); lv_obj_set_width(hs_ta, 660); lv_obj_align(hs_ta, LV_ALIGN_TOP_MID, 0, 180);
    lv_textarea_set_max_length(hs_ta, 63); lv_textarea_set_text(hs_ta, k);
    lv_obj_t *kk = lv_keyboard_create(hs_dlg); lv_keyboard_set_textarea(kk, hs_ta); big_keyboard(kk, hs_ta); lv_obj_add_event_cb(kk, hs_kb_cb, LV_EVENT_ALL, NULL);
    lv_obj_t *h = label(hs_dlg, &FM20, T.dim, "8 to 63 characters. Press " LV_SYMBOL_OK " to save, " LV_SYMBOL_KEYBOARD " to cancel. Phones that joined before need the new password.");
    lv_obj_set_width(h, 660); lv_label_set_long_mode(h, LV_LABEL_LONG_WRAP); lv_obj_align(h, LV_ALIGN_TOP_MID, 0, 270);
}
static void build_sources(lv_obj_t *p) {
    col_page(p);
    for (int i = 0; i < 6; i++) {
        lv_obj_t *r = row2(p, SRC_LABEL[i], "", &src_state[i]); src_rows[i] = r;
        src_sw[i] = sw_make(r, 0, src_sw_cb, (void *)(intptr_t)i);
    }
    note(p, "Only one source plays at a time. Roon Bridge, HQPlayer NAA, PGGB and Spotify download from their makers the first time you switch them on.");
    section(p, "Spotify");
    lv_obj_t *r = row2(p, "Soloist API key", "", &key_lbl); key_btn = val_btn(r, "Change", key_open_cb, NULL); key_show();
    section(p, "USB");
    r = row2(p, "USB DAC", "Play from a computer over the USB cable", NULL); sw_make(r, usbdac_on(), usbdac_cb, NULL);
    note(p, "The computer lists the player as WALKMAN. Bit-perfect PCM up to 384 kHz and DSD as DoP. Set the volume on the player.");
    section(p, "Direct Wi-Fi");
    r = row2(p, "Direct Wi-Fi", "", &hs_state); hs_sw = sw_make(r, hs_mode_on(), hs_sw_cb, NULL);
    row2(p, "Network", "", &hs_ssid_lbl);
    r = row2(p, "Password", "", &hs_pw_lbl); val_btn(r, "Change", hs_pw_open_cb, NULL);
    note(p, "The player makes its own Wi-Fi network: join it from your phone and play over AirPlay or UPnP, no router needed. Switching it on turns AirPlay on, and turning AirPlay off ends it. The player leaves your Wi-Fi while it is on.");
    hs_show();
}

/* ---- Wi-Fi screen ---- */
static void wifi_close_cb(lv_event_t *e) { (void)e; lv_obj_add_flag(wifi_scr, LV_OBJ_FLAG_HIDDEN); }
static void wifi_scan_cb(lv_event_t *e) { (void)e; lv_label_set_text(wifi_msg, "Scanning..."); job_post(JOB_SCAN, CTL " wifi scan"); job_post(JOB_SAVED, CTL " wifi saved"); }
static void pw_close(void) { if (pw_dialog) { lv_obj_delete(pw_dialog); pw_dialog = NULL; pw_ta = kb = NULL; } }
static void shell_quote(char *dst, size_t n, const char *s) {
    size_t j = 0; if (j < n - 1) dst[j++] = '\'';
    for (; *s && j < n - 5; s++) { if (*s == '\'') { dst[j++] = '\''; dst[j++] = '\\'; dst[j++] = '\''; dst[j++] = '\''; } else dst[j++] = *s; }
    if (j < n - 1) dst[j++] = '\''; dst[j] = 0;
}
static void connect_now(const char *ssid, const char *pw) {
    char qs[300], qp[300], cmd[640]; shell_quote(qs, sizeof qs, ssid); shell_quote(qp, sizeof qp, pw ? pw : "");
    snprintf(cmd, sizeof cmd, CTL " wifi connect %s %s", qs, qp); job_post(JOB_CONNECT, cmd);
    lv_label_set_text_fmt(wifi_msg, "Connecting to %s...", ssid);
}
static void kb_cb(lv_event_t *e) {
    lv_event_code_t c = lv_event_get_code(e);
    if (c == LV_EVENT_READY) { char pw[128]; snprintf(pw, sizeof pw, "%s", lv_textarea_get_text(pw_ta)); pw_close(); connect_now(pw_ssid, pw); }
    else if (c == LV_EVENT_CANCEL) pw_close();
}
static void net_cb(lv_event_t *e) {
    lv_obj_t *b = lv_event_get_target(e); const char *ud = lv_event_get_user_data(e); /* "1<ssid>" secure, "0<ssid>" open */
    (void)b; snprintf(pw_ssid, sizeof pw_ssid, "%s", ud + 1);
    if (ud[0] == '0') { connect_now(pw_ssid, NULL); return; }
    pw_dialog = box(lv_layer_top(), W, H, T.bg, 0); lv_obj_set_style_radius(pw_dialog, 0, 0);
    lv_obj_t *t = label(pw_dialog, &FM28, T.fg, ""); lv_label_set_text_fmt(t, "Password for %s", pw_ssid); lv_obj_align(t, LV_ALIGN_TOP_LEFT, 30, 120);
    pw_ta = lv_textarea_create(pw_dialog); lv_textarea_set_one_line(pw_ta, true); lv_textarea_set_password_mode(pw_ta, true); lv_obj_set_width(pw_ta, 660);
    lv_obj_set_style_text_font(pw_ta, &FM28, 0); lv_obj_align(pw_ta, LV_ALIGN_TOP_MID, 0, 180);
    kb = lv_keyboard_create(pw_dialog); lv_keyboard_set_textarea(kb, pw_ta); big_keyboard(kb, pw_ta);
    lv_obj_set_style_text_font(kb, &FM24, 0);
    lv_obj_add_event_cb(kb, kb_cb, LV_EVENT_READY, NULL); lv_obj_add_event_cb(kb, kb_cb, LV_EVENT_CANCEL, NULL);
    lv_obj_t *hint = label(pw_dialog, &FM20, T.dim, "Press " LV_SYMBOL_OK " to connect, " LV_SYMBOL_KEYBOARD " to cancel. The password is stored only as an encrypted key.");
    lv_obj_set_width(hint, 660); lv_label_set_long_mode(hint, LV_LABEL_LONG_WRAP); lv_obj_align(hint, LV_ALIGN_TOP_MID, 0, 260);
}
static void forget_cb(lv_event_t *e) { char cmd[96]; snprintf(cmd, sizeof cmd, CTL " wifi forget %s", (const char *)lv_event_get_user_data(e)); job_post(JOB_FORGET, cmd); }
static char net_ud[24][100], saved_ud[16][8];
static void fill_networks(const char *out) {
    lv_obj_clean(wifi_list); int i = 0; char buf[4096]; snprintf(buf, sizeof buf, "%s", out); char *save, *line = strtok_r(buf, "\n", &save);
    while (line && i < 24) {
        char *sig = strtok(line, "\t"), *sec = strtok(NULL, "\t"), *ssid = strtok(NULL, "\t");
        if (sig && sec && ssid) {
            int s = atoi(sig); const char *bars = s > -55 ? "excellent" : s > -67 ? "good" : s > -75 ? "fair" : "weak";
            snprintf(net_ud[i], sizeof net_ud[i], "%c%s", sec[0] == '1' ? '1' : '0', ssid);
            lv_obj_t *b = lv_button_create(wifi_list); lv_obj_set_size(b, 640, 84); lv_obj_set_style_bg_color(b, T.panel, 0); lv_obj_set_style_shadow_width(b, 0, 0);
            lv_obj_t *l = label(b, &FM24, T.fg, ""); lv_label_set_text_fmt(l, "%s %s", sec[0] == '1' ? LV_SYMBOL_EYE_CLOSE : "  ", ssid); lv_obj_align(l, LV_ALIGN_LEFT_MID, 0, 0);
            lv_obj_t *r = label(b, &FM20, T.dim, bars); lv_obj_align(r, LV_ALIGN_RIGHT_MID, 0, 0);
            lv_obj_add_event_cb(b, net_cb, LV_EVENT_CLICKED, net_ud[i]); i++;
        }
        line = strtok_r(NULL, "\n", &save);
    }
    lv_label_set_text_fmt(wifi_msg, "%d networks. Tap one to connect.", i);
}
static void fill_saved(const char *out) {
    lv_obj_clean(wifi_saved); int i = 0; char buf[2048]; snprintf(buf, sizeof buf, "%s", out); char *save, *line = strtok_r(buf, "\n", &save);
    while (line && i < 16) {
        char *id = strtok(line, "\t"), *ssid = strtok(NULL, "\t"), *flags = strtok(NULL, "\t");
        if (id && ssid) {
            snprintf(saved_ud[i], sizeof saved_ud[i], "%s", id);
            lv_obj_t *r = box(wifi_saved, 640, 80, T.panel, 2);
            lv_obj_t *l = label(r, &FM24, T.fg, ""); lv_label_set_text_fmt(l, "%s%s", ssid, flags && strstr(flags, "CURRENT") ? "  (connected)" : ""); lv_obj_align(l, LV_ALIGN_LEFT_MID, 16, 0);
            lv_obj_t *f = button(r, "Forget", 150, 60, forget_cb, saved_ud[i], 0); lv_obj_align(f, LV_ALIGN_RIGHT_MID, -10, 0); i++;
        }
        line = strtok_r(NULL, "\n", &save);
    }
}
static void build_wifi_screen(void) {
    wifi_scr = box(lv_layer_top(), W, H, T.bg, 0); lv_obj_set_style_radius(wifi_scr, 0, 0); lv_obj_add_flag(wifi_scr, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_flex_flow(wifi_scr, LV_FLEX_FLOW_COLUMN); lv_obj_set_flex_align(wifi_scr, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(wifi_scr, 14, 0); lv_obj_set_style_pad_top(wifi_scr, 30, 0); lv_obj_set_style_pad_bottom(wifi_scr, 40, 0);
    lv_obj_t *top = clear_box(wifi_scr, 660, 90);
    button(top, LV_SYMBOL_LEFT " Back", 180, 76, wifi_close_cb, NULL, 0);
    lv_obj_t *sc = button(top, LV_SYMBOL_REFRESH " Scan", 200, 76, wifi_scan_cb, NULL, 1); lv_obj_align(sc, LV_ALIGN_RIGHT_MID, 0, 0);
    wifi_msg = label(wifi_scr, &FM24, T.accent, "");
    section(wifi_scr, "Available networks");
    wifi_list = clear_box(wifi_scr, 660, LV_SIZE_CONTENT); lv_obj_set_flex_flow(wifi_list, LV_FLEX_FLOW_COLUMN); lv_obj_set_style_pad_row(wifi_list, 10, 0);
    section(wifi_scr, "Saved networks");
    wifi_saved = clear_box(wifi_scr, 660, LV_SIZE_CONTENT); lv_obj_set_flex_flow(wifi_saved, LV_FLEX_FLOW_COLUMN); lv_obj_set_style_pad_row(wifi_saved, 10, 0);
}


/* ===================== Settings ===================== */
static void wifi_open_cb(lv_event_t *e) { lv_obj_remove_flag(wifi_scr, LV_OBJ_FLAG_HIDDEN); lv_obj_move_foreground(wifi_scr); wifi_scan_cb(e); }
static lv_obj_t *pw_seg, *pw_desc, *set_wifi_sub, *bat_row_lbl;
static const char *PW_DESC[3] = {
    "Battery: normal charging when USB is connected. The light shows charging.",
    "Care: charging stops at 76% to keep the battery healthy, then USB runs the player. Charging starts again at 50%.",
    "Direct DC: with USB connected, USB runs the player and the battery waits as backup. The light stays off." };
static void power_cb(lv_event_t *e) {
    int i = seg_index(e); static const char *m[3] = {"battery", "care", "directdc"};
    char cmd[96]; snprintf(cmd, sizeof cmd, CTL " power set %s", m[i]); job_post(JOB_POWER, cmd); cur_power = i;
    seg_style(pw_seg, i); lv_label_set_text(pw_desc, PW_DESC[i]);
}
static void bl_cb(lv_event_t *e) { bright = lv_slider_get_value(lv_event_get_target(e)); char b[8]; snprintf(b, sizeof b, "%d", bright); write_file(BL "/brightness", b); save_setting("brightness", b); }
static void sleep_cb(lv_event_t *e) { static const int v[] = {30, 60, 300, 0}; int i = lv_dropdown_get_selected(lv_event_get_target(e)); sleep_after = v[i]; char b[8]; snprintf(b, sizeof b, "%d", v[i]); save_setting("screen_off", b); }
static void build_all(void);
/* Time zone: /etc/localtime points at the zone file (what timedatectl does), then tzset() so the clock follows at once */
static const char *TZ_ZONE[] = {"America/Los_Angeles", "America/Denver", "America/Chicago", "America/New_York", "America/Sao_Paulo", "Etc/UTC",
    "Europe/London", "Africa/Lagos", "Europe/Amsterdam", "Europe/Berlin", "Africa/Johannesburg", "Asia/Dubai", "Asia/Kolkata", "Asia/Jakarta",
    "Asia/Singapore", "Asia/Shanghai", "Asia/Seoul", "Asia/Tokyo", "Australia/Sydney", "Pacific/Auckland"};
static const char *TZ_LABELS = "US Pacific (Los Angeles)\nUS Mountain (Denver)\nUS Central (Chicago)\nUS Eastern (New York)\nBrazil (Sao Paulo)\nUTC\n"
    "UK (London)\nNigeria (Lagos)\nNetherlands (Amsterdam)\nCentral Europe (Berlin)\nSouth Africa\nUAE (Dubai)\nIndia\nIndonesia (Jakarta)\n"
    "Singapore\nChina\nKorea\nJapan\nAustralia (Sydney)\nNew Zealand";
#define TZ_N ((int)(sizeof TZ_ZONE / sizeof TZ_ZONE[0]))
static int tz_current(void) {
    char b[256]; ssize_t n = readlink("/etc/localtime", b, sizeof b - 1); if (n <= 0) return 5; b[n] = 0;
    for (int i = 0; i < TZ_N; i++) { size_t l = strlen(TZ_ZONE[i]), bl = strlen(b); if (bl >= l && !strcmp(b + bl - l, TZ_ZONE[i])) return i; }
    return 5;
}
static void tz_cb(lv_event_t *e) {
    int i = lv_dropdown_get_selected(lv_event_get_target(e)); if (i < 0 || i >= TZ_N) return;
    char path[128]; snprintf(path, sizeof path, "/usr/share/zoneinfo/%s", TZ_ZONE[i]); if (access(path, R_OK)) return;
    unlink("/etc/localtime.zm2"); if (symlink(path, "/etc/localtime.zm2") == 0) rename("/etc/localtime.zm2", "/etc/localtime");
    char z[64]; snprintf(z, sizeof z, "%s\n", TZ_ZONE[i]); write_file("/etc/timezone", z); sync();
    tzset();
}
static void theme_cb(lv_event_t *e) { int i = lv_dropdown_get_selected(lv_event_get_target(e)); char b[4]; snprintf(b, sizeof b, "%d", i); save_setting("theme", b); set_theme(i); lv_async_call((lv_async_cb_t)build_all, NULL); }
static void confirm_cb(lv_event_t *e) {
    const char *what = lv_event_get_user_data(e); lv_obj_t *btn = lv_event_get_target(e);
    if (!strcmp(lv_label_get_text(lv_obj_get_child(btn, 0)), "Yes")) {
        if (!strcmp(what, "android")) system("/usr/local/lib/zm2/zm2-slot $(/usr/local/lib/zm2/zm2-part misc) active a && systemctl reboot");
        else if (!strcmp(what, "reboot")) system("systemctl reboot"); else if (!strcmp(what, "off")) system("systemctl poweroff");
    }
    sheet_close();
}
static void ask_cb(lv_event_t *e) {
    const char *w = lv_event_get_user_data(e);
    const char *q = !strcmp(w, "android") ? "Restart into Sony's Android?" : !strcmp(w, "reboot") ? "Restart?" : "Power off?";
    big_confirm(q, "Yes", "No", confirm_cb, (void *)w);
}
static lv_obj_t *bat_big, *bat_left, *bat_detail, *bat_tbl, *bat_note;
static void bat_reset_do(lv_event_t *e) {
    lv_obj_t *btn = lv_event_get_target(e); if (!strcmp(lv_label_get_text(lv_obj_get_child(btn, 0)), "Clear")) job_post(JOB_NONE, CTL " bat reset"); sheet_close();
}
static void bat_reset_cb(lv_event_t *e) {
    (void)e; big_confirm("Clear the saved battery averages for every source?", "Clear", "Cancel", bat_reset_do, NULL);
}
static const char *kv(const char *buf, const char *k, char *o, size_t n) {
    char key[40]; snprintf(key, sizeof key, "\n%s=", k); const char *p = strstr(buf, key);
    if (!p && !strncmp(buf, key + 1, strlen(key + 1))) p = buf - 1;
    o[0] = 0; if (!p) return o; p += strlen(key); size_t i = 0; while (p[i] && p[i] != '\n' && i < n - 1) { o[i] = p[i]; i++; } o[i] = 0; return o;
}
static void hours_text(char *o, size_t n, double h) { if (h <= 0) snprintf(o, n, "-"); else snprintf(o, n, "%dh %02dm", (int)h, (int)((h - (int)h) * 60)); }
static void bat_update(void) {
    if (!bat_big) return;
    char b[4096]; if (read_file("/run/zm2/bat", b, sizeof b) <= 0) { lv_label_set_text(bat_big, "-"); lv_label_set_text(bat_left, "Battery service not running"); return; }
    char lvl[8], ite[12], mv[12], tmp[12], onl[4], ma[12], mw[12], hl[12], src[48], fmt[32], scr[4], mode[16];
    kv(b, "level", lvl, sizeof lvl); kv(b, "ite", ite, sizeof ite); kv(b, "mv", mv, sizeof mv); kv(b, "temp", tmp, sizeof tmp); kv(b, "online", onl, sizeof onl);
    kv(b, "drain_ma", ma, sizeof ma); kv(b, "drain_mw", mw, sizeof mw); kv(b, "hours_left", hl, sizeof hl); kv(b, "source", src, sizeof src); kv(b, "format", fmt, sizeof fmt);
    kv(b, "screen", scr, sizeof scr); kv(b, "mode", mode, sizeof mode);
    lv_label_set_text_fmt(bat_big, "%s%%", lvl);
    char h[24];
    if (atoi(onl)) { char st[24]; pthread_mutex_lock(&SM); snprintf(st, sizeof st, "%s", S.batst); pthread_mutex_unlock(&SM);
        lv_label_set_text(bat_left, !strcmp(mode, "directdc") ? "On USB power (Direct DC): the battery is not being used"
            : !strncmp(st, "Charging", 8) ? "On USB power: charging" : !strcmp(mode, "care") ? "On USB power: Care limit reached, the battery is resting" : "On USB power: not charging"); }
    else if (ma[0]) { hours_text(h, sizeof h, atof(hl)); lv_label_set_text_fmt(bat_left, "%s left at the current use", h); }
    else lv_label_set_text(bat_left, "Measuring drain (needs a few minutes on battery)");
    { char d[64] = "-", line[300]; if (ma[0]) snprintf(d, sizeof d, "%s mA  (%.2f W)", ma, atof(mw) / 1000); else if (atoi(onl)) snprintf(d, sizeof d, "0 (USB powered)");
      snprintf(line, sizeof line, "Drain  %s  |  %.2f V  |  %s C\nGauge  %s%%  |  Now: %s%s%s", d, atof(mv) / 1000, tmp, ite, src, fmt[0] ? "  " : "", fmt);
      lv_label_set_text(bat_detail, line); }
    /* per-source table */
    int row = 1; const char *p = b;
    lv_table_set_cell_value(bat_tbl, 0, 0, "Use"); lv_table_set_cell_value(bat_tbl, 0, 1, "mA"); lv_table_set_cell_value(bat_tbl, 0, 2, "Full charge");
    while ((p = strstr(p, "stat=")) && row < 16) {
        p += 5; char line[160]; size_t i = 0; while (p[i] && p[i] != '\n' && i < sizeof line - 1) { line[i] = p[i]; i++; } line[i] = 0;
        char *f[6] = {0}; int k = 0; char *sv, *t = strtok_r(line, "|", &sv); while (t && k < 6) { f[k++] = t; t = strtok_r(NULL, "|", &sv); }
        if (k < 6) continue;
        char use[96]; snprintf(use, sizeof use, "%s%s%s, screen %s", f[0], strcmp(f[1], "-") ? "  " : "", strcmp(f[1], "-") ? f[1] : "", f[2]);
        hours_text(h, sizeof h, atof(f[4]));
        lv_table_set_cell_value(bat_tbl, row, 0, use); lv_table_set_cell_value(bat_tbl, row, 1, f[3]); lv_table_set_cell_value(bat_tbl, row, 2, h); row++;
    }
    lv_table_set_row_count(bat_tbl, row);
    if (row == 1) { lv_table_set_row_count(bat_tbl, 2); lv_table_set_cell_value(bat_tbl, 1, 0, "Collecting (10 min per use)"); lv_table_set_cell_value(bat_tbl, 1, 1, ""); lv_table_set_cell_value(bat_tbl, 1, 2, ""); }
}
/* ---- web control (zm2-web): off by default; a PIN shown here pairs a browser ---- */
static lv_obj_t *web_sw, *web_lbl;
static int web_on(void) { return access("/etc/systemd/system/multi-user.target.wants/zm2-web.service", F_OK) == 0; }
static void web_label_update(void) {
    if (!web_lbl) return; char pin[16] = ""; read_file("/etc/zm2/web-pin", pin, sizeof pin); pin[strcspn(pin, "\n")] = 0;
    char ip[32]; pthread_mutex_lock(&SM); snprintf(ip, sizeof ip, "%s", S.ip); pthread_mutex_unlock(&SM);
    if (web_on() && pin[0]) lv_label_set_text_fmt(web_lbl, "Open http://zm2.local (or http://%s) in a browser on this Wi-Fi and enter PIN %s.", ip[0] ? ip : "-", pin);
    else lv_label_set_text(web_lbl, "Control the player from a phone or computer browser on your Wi-Fi. A PIN shown here pairs it.");
}
static void web_cb(lv_event_t *e) {
    int on = lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED);
    job_post(JOB_NONE, on ? CTL " web on" : CTL " web off"); if (web_lbl) lv_label_set_text(web_lbl, on ? "Starting..." : "Off.");
}
static void bat_row_update(void) {
    if (!bat_row_lbl) return; char b[4096], lvl[8], hl[12], onl[4], mode[16], src[48];
    if (read_file("/run/zm2/bat", b, sizeof b) <= 0) { lv_label_set_text(bat_row_lbl, "Battery service not running"); return; }
    kv(b, "level", lvl, sizeof lvl); kv(b, "hours_left", hl, sizeof hl); kv(b, "online", onl, sizeof onl); kv(b, "mode", mode, sizeof mode); kv(b, "source", src, sizeof src);
    if (atoi(onl)) lv_label_set_text_fmt(bat_row_lbl, "%s%%, %s", lvl, !strcmp(mode, "directdc") ? "running on USB power" : "on USB power");
    else if (atof(hl) > 0) { char h[24]; hours_text(h, sizeof h, atof(hl)); lv_label_set_text_fmt(bat_row_lbl, "%s%%, about %s left%s%s", lvl, h, src[0] && strcmp(src, "-") && strcmp(src, "idle") ? " on " : "", src[0] && strcmp(src, "-") && strcmp(src, "idle") ? src : ""); }
    else lv_label_set_text_fmt(bat_row_lbl, "%s%%, measuring use", lvl);
}
static void sub_forget(void) { bat_big = bat_left = bat_detail = bat_tbl = bat_note = NULL; dc_sw = dc_type = dc_str = NULL; for (int i = 0; i < 5; i++) vin_rows[i] = NULL; }
static void bat_open_cb(lv_event_t *e) {
    (void)e; lv_obj_t *s = sub_open("Battery");
    lv_obj_t *bc0 = card(s, LV_SIZE_CONTENT);
    bat_big = label(bc0, &FM48, T.fg, "-"); lv_obj_align(bat_big, LV_ALIGN_TOP_LEFT, 0, 0);
    bat_left = label(bc0, &FM24, T.accent, ""); lv_obj_set_width(bat_left, 440); lv_label_set_long_mode(bat_left, LV_LABEL_LONG_WRAP); lv_obj_align(bat_left, LV_ALIGN_TOP_LEFT, 170, 10);
    bat_detail = label(bc0, &FM20, T.dim, ""); lv_obj_set_width(bat_detail, 616); lv_obj_align(bat_detail, LV_ALIGN_TOP_LEFT, 0, 90);
    section(s, "By source");
    bat_tbl = lv_table_create(s); lv_obj_set_width(bat_tbl, 660); lv_table_set_column_count(bat_tbl, 3);
    lv_table_set_column_width(bat_tbl, 0, 380); lv_table_set_column_width(bat_tbl, 1, 100); lv_table_set_column_width(bat_tbl, 2, 178);
    lv_obj_set_style_bg_color(bat_tbl, T.panel, 0); lv_obj_set_style_bg_color(bat_tbl, T.panel, LV_PART_ITEMS); lv_obj_set_style_bg_opa(bat_tbl, LV_OPA_COVER, LV_PART_ITEMS);
    lv_obj_set_style_text_color(bat_tbl, T.fg, LV_PART_ITEMS); lv_obj_set_style_text_font(bat_tbl, &FM20, LV_PART_ITEMS);
    lv_obj_set_style_border_color(bat_tbl, T.line, LV_PART_ITEMS); lv_obj_set_style_border_width(bat_tbl, 1, LV_PART_ITEMS); lv_obj_set_style_border_side(bat_tbl, LV_BORDER_SIDE_BOTTOM, LV_PART_ITEMS);
    lv_obj_set_style_pad_ver(bat_tbl, 12, LV_PART_ITEMS); lv_obj_set_style_pad_hor(bat_tbl, 12, LV_PART_ITEMS); lv_obj_set_style_radius(bat_tbl, 14, 0); lv_obj_set_style_border_width(bat_tbl, 0, 0);
    lv_obj_remove_flag(bat_tbl, LV_OBJ_FLAG_CLICKABLE);
    bat_note = note(s, "Averages per source and format, learned while on battery. Full charge = how long a full battery lasts doing only that. The gauge has no current sensor, so drain is worked out from its 0.1% steps.");
    button(s, "Clear battery averages", 660, 84, bat_reset_cb, NULL, 0);
    bat_update();
}
static lv_obj_t *set_info;
static void build_settings(lv_obj_t *p) {
    col_page(p);
    section(p, "Wi-Fi");
    lv_obj_t *r = row2(p, "", "", &set_wifi_sub); set_wifi_lbl = lv_obj_get_child(lv_obj_get_child(r, 0), 0);
    lv_obj_t *wb = button(r, "Change", 160, 70, wifi_open_cb, NULL, 0); (void)wb;
    section(p, "Power");
    lv_obj_t *pc = card(p, LV_SIZE_CONTENT); lv_obj_set_flex_flow(pc, LV_FLEX_FLOW_COLUMN); lv_obj_set_style_pad_row(pc, 12, 0);
    label(pc, &FM28, T.fg, "Power mode");
    pw_desc = label(pc, &FM20, T.dim, PW_DESC[cur_power]); lv_obj_set_width(pw_desc, 616); lv_label_set_long_mode(pw_desc, LV_LABEL_LONG_WRAP);
    static const char *pn[3] = {"Battery", "Care", "Direct DC"}; pw_seg = seg_make(pc, 616, pn, 3, cur_power, power_cb);
    r = row2(p, "Battery", "", &bat_row_lbl); val_btn(r, "Details", bat_open_cb, NULL); bat_row_update();
    section(p, "Display");
    lv_obj_t *bc = card(p, LV_SIZE_CONTENT); lv_obj_set_flex_flow(bc, LV_FLEX_FLOW_COLUMN); lv_obj_set_style_pad_row(bc, 22, 0);
    label(bc, &FM28, T.fg, "Brightness");
    lv_obj_t *bs = slider_make(bc, 600, 1, 120, bright); lv_obj_add_event_cb(bs, bl_cb, LV_EVENT_VALUE_CHANGED, NULL); clear_box(bc, 10, 4);
    r = row2(p, "Screen off after", NULL, NULL); dd_make(r, "30 s\n1 min\n5 min\nNever", 200, sleep_after == 30 ? 0 : sleep_after == 300 ? 2 : sleep_after == 0 ? 3 : 1, sleep_cb);
    r = row2(p, "Theme", NULL, NULL); dd_make(r, "Dark gold\nMidnight", 240, theme_id, theme_cb);
    r = row2(p, "Time zone", NULL, NULL); dd_make(r, TZ_LABELS, 340, tz_current(), tz_cb);
    note(p, "The power button or a double-tap on the album art turns the screen off.");
    section(p, "Remote");
    r = row2(p, "Web control", "", &web_lbl); web_sw = sw_make(r, web_on(), web_cb, NULL); web_label_update();
    section(p, "System");
    button(p, "Switch to Android", 660, 84, ask_cb, "android", 0); button(p, "Restart", 660, 84, ask_cb, "reboot", 0); button(p, "Power off", 660, 84, ask_cb, "off", 0);
    set_info = label(p, &FM20, T.dim, ""); lv_obj_set_width(set_info, 640); lv_obj_set_style_text_align(set_info, LV_TEXT_ALIGN_CENTER, 0);
}

static void build_all(void) {
    lv_display_set_theme(disp, lv_theme_default_init(disp, T.accent, T.line, true, &FM24));
    lv_obj_t *scr = lv_screen_active(); lv_obj_clean(scr); lv_obj_clean(lv_layer_top());
    sheet_obj = NULL; pw_dialog = NULL; sub_scr = NULL; sp_obj = sp_body = NULL; key_dlg = key_ta = NULL; sub_forget();
    web_sw = web_lbl = NULL; limit_slider = NULL; set_limit_lbl = NULL;
    last_cover_seq = -1; last_services_seq = -1;
    lv_obj_set_style_bg_color(scr, T.bg, 0); lv_obj_set_style_text_color(scr, T.fg, 0);
    scr_root = clear_box(scr, W, H); lv_obj_set_style_radius(scr_root, 0, 0);
    /* status bar */
    lv_obj_t *sb = box(scr_root, W, SB_H, T.bg, 0); lv_obj_set_style_radius(sb, 0, 0); lv_obj_set_style_pad_hor(sb, 22, 0);
    sb_time = label(sb, &FM24, T.dim, ""); lv_obj_align(sb_time, LV_ALIGN_LEFT_MID, 0, 0);
    sb_right = label(sb, &FM24, T.dim, ""); lv_obj_align(sb_right, LV_ALIGN_RIGHT_MID, 0, 0);
    /* pages */
    for (int i = 0; i < 4; i++) pages[i] = page();
    build_player(pages[0]); build_sound(pages[1]); build_sources(pages[2]); build_settings(pages[3]);
    /* mini player */
    mini = box(scr_root, 680, MINI_H - 10, T.panel, 2); lv_obj_align(mini, LV_ALIGN_BOTTOM_MID, 0, -TAB_H - 6); lv_obj_add_flag(mini, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(mini, btn_cb, LV_EVENT_CLICKED, "player");
    mini_img = lv_image_create(mini); lv_obj_set_size(mini_img, 80, 80); lv_obj_align(mini_img, LV_ALIGN_LEFT_MID, 10, 0); lv_image_set_inner_align(mini_img, LV_IMAGE_ALIGN_CENTER); lv_image_set_scale(mini_img, 32);
    mini_title = label(mini, &FM24, T.fg, ""); lv_obj_set_width(mini_title, 440); lv_label_set_long_mode(mini_title, LV_LABEL_LONG_DOT); lv_obj_align(mini_title, LV_ALIGN_TOP_LEFT, 106, 16);
    mini_sub = label(mini, &FM20, T.dim, ""); lv_obj_set_width(mini_sub, 440); lv_label_set_long_mode(mini_sub, LV_LABEL_LONG_DOT); lv_obj_align(mini_sub, LV_ALIGN_BOTTOM_LEFT, 106, -16);
    mini_btn = button(mini, LV_SYMBOL_PLAY, 84, 76, btn_cb, "play", 0); lv_obj_align(mini_btn, LV_ALIGN_RIGHT_MID, -10, 0);
    /* tab bar */
    lv_obj_t *tb = box(scr_root, W, TAB_H, T.bg, 0); lv_obj_align(tb, LV_ALIGN_BOTTOM_MID, 0, 0); lv_obj_set_style_radius(tb, 0, 0);
    lv_obj_set_style_border_side(tb, LV_BORDER_SIDE_TOP, 0); lv_obj_set_style_border_width(tb, 1, 0);
    lv_obj_set_flex_flow(tb, LV_FLEX_FLOW_ROW); lv_obj_set_flex_align(tb, LV_FLEX_ALIGN_SPACE_EVENLY, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    static const char *ic[4] = {LV_SYMBOL_AUDIO, LV_SYMBOL_VOLUME_MAX, LV_SYMBOL_WIFI, LV_SYMBOL_SETTINGS}, *tx[4] = {"Now playing", "Sound", "Sources", "Settings"};
    for (int i = 0; i < 4; i++) {
        tabs[i] = clear_box(tb, 176, TAB_H); lv_obj_add_flag(tabs[i], LV_OBJ_FLAG_CLICKABLE); lv_obj_add_event_cb(tabs[i], tab_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);
        lv_obj_t *a = label(tabs[i], &FM28, T.dim, ic[i]); lv_obj_align(a, LV_ALIGN_TOP_MID, 0, 22);
        lv_obj_t *b = label(tabs[i], &FM20, T.dim, tx[i]); lv_obj_align(b, LV_ALIGN_BOTTOM_MID, 0, -16);
    }
    overlay = box(lv_layer_top(), 420, 140, T.panel, 2); lv_obj_center(overlay); lv_obj_set_style_border_color(overlay, T.accent, 0); lv_obj_set_style_radius(overlay, 24, 0);
    lbl_overlay = label(overlay, &FM36, T.fg, ""); lv_obj_center(lbl_overlay); lv_obj_add_flag(overlay, LV_OBJ_FLAG_HIDDEN);
    build_wifi_screen();
    select_tab(cur_tab); show_vol(); apply_cover_tint(0, T.bg);
}

/* ===================== commands from zm2-web: /run/zm2/ui-cmd, one per line ===================== */
static int cmdfd = -1;
static void cmd_open(void) { mkdir("/run/zm2", 0755); mkfifo("/run/zm2/ui-cmd", 0600); chmod("/run/zm2/ui-cmd", 0600); cmdfd = open("/run/zm2/ui-cmd", O_RDWR | O_NONBLOCK); }
static void poll_cmds(void) {
    static char buf[256]; static int have; if (cmdfd < 0) return;
    int r; while ((r = read(cmdfd, buf + have, sizeof buf - 1 - have)) > 0) {
        have += r; buf[have] = 0; char *nl;
        while ((nl = strchr(buf, '\n'))) {
            *nl = 0; const char *c = buf;
            if (!strcmp(c, "toggle")) transport(KEY_PLAYPAUSE); else if (!strcmp(c, "next")) transport(KEY_NEXTSONG); else if (!strcmp(c, "prev")) transport(KEY_PREVIOUSSONG);
            else if (!strncmp(c, "vol ", 4)) { int v = atoi(c + 4); if (v >= 0 && v <= 120) set_volume(v); }
            else if (!strncmp(c, "limit ", 6)) { int v = atoi(c + 6); if (v >= 20 && v <= 120) apply_limit(v); }
            else if (!strcmp(c, "wake")) { screen_set(1); lv_display_trigger_activity(NULL); }
            else if (!strncmp(c, "tab ", 4)) { int v = atoi(c + 4); if (v >= 0 && v < 4) { sub_close(); sp_close(); select_tab(v); } }
            else if (!strcmp(c, "path")) sp_open_cb(NULL);
            else if (!strcmp(c, "battery")) bat_open_cb(NULL); else if (!strcmp(c, "dcpl")) dcpl_open_cb(NULL); else if (!strcmp(c, "vinyl")) vinyl_open_cb(NULL);
            else if (!strncmp(c, "scroll ", 7)) { int v = atoi(c + 7); if (cur_tab >= 0 && cur_tab < 4) lv_obj_scroll_to_y(pages[cur_tab], v, LV_ANIM_OFF); }
            have -= (int)(nl + 1 - buf); memmove(buf, nl + 1, have + 1);
        }
        if (have >= (int)sizeof buf - 1) have = 0;   /* overlong line: drop */
    }
}

/* ===================== periodic UI update ===================== */
/* First-time setup (release image): show zm2-firstboot's progress over everything, then offer Wi-Fi once */
static lv_obj_t *setup_box, *setup_lbl; static int wifi_prompted;
static void setup_tick(uint32_t now) {
    static uint32_t last; if (now - last < 1000) return; last = now;
    char b[256]; int n = read_file("/run/zm2/setup", b, sizeof b);
    if (n > 0) {
        while (n > 0 && (b[n - 1] == '\n' || b[n - 1] == ' ')) b[--n] = 0;
        if (!setup_box) {
            setup_box = lv_obj_create(lv_layer_top()); lv_obj_set_size(setup_box, 720, 1280); lv_obj_set_style_bg_color(setup_box, T.bg, 0);
            lv_obj_set_style_bg_opa(setup_box, LV_OPA_COVER, 0); lv_obj_set_style_border_width(setup_box, 0, 0); lv_obj_remove_flag(setup_box, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_t *t = label(setup_box, &FM36, T.accent, "zm2-linux"); lv_obj_align(t, LV_ALIGN_CENTER, 0, -140);
            setup_lbl = label(setup_box, &FM28, T.fg, ""); lv_obj_set_width(setup_lbl, 600); lv_label_set_long_mode(setup_lbl, LV_LABEL_LONG_WRAP);
            lv_obj_set_style_text_align(setup_lbl, LV_TEXT_ALIGN_CENTER, 0); lv_obj_align(setup_lbl, LV_ALIGN_CENTER, 0, 0);
        }
        lv_label_set_text(setup_lbl, b);
        return;
    }
    if (setup_box) { lv_obj_delete(setup_box); setup_box = NULL; }
    /* first boot with no saved network: open the Wi-Fi picker once */
    if (!wifi_prompted && now > 20000 && access("/var/lib/zm2/firstboot-done", F_OK) == 0 && access("/var/lib/zm2/wifi-prompted", F_OK) != 0) {
        char w[4096]; int m = read_file("/etc/wpa_supplicant/wpa_supplicant-wlan0.conf", w, sizeof w);
        wifi_prompted = 1; write_file("/var/lib/zm2/wifi-prompted", "1\n");
        if (m <= 0 || !strstr(w, "network=")) wifi_open_cb(NULL);
    }
}
static void ui_tick(lv_timer_t *tm) {
    (void)tm; poll_keys(); poll_cmds();
    uint32_t now = now_ms();
    int off_after = pure_on ? 10 : sleep_after;   /* Pure Play: screen off after 10 s */
    if (!screen_off && off_after > 0 && lv_display_get_inactive_time(NULL) > (uint32_t)off_after * 1000 && !pw_dialog && !key_dlg) screen_set(0);
    if (screen_off) return;
    setup_tick(now);
    if (!lv_obj_has_flag(overlay, LV_OBJ_FLAG_HIDDEN) && now > overlay_until) lv_obj_add_flag(overlay, LV_OBJ_FLAG_HIDDEN);

    pthread_mutex_lock(&JM); int have = result_ready; job_t r; if (have) { r = result; result_ready = 0; } pthread_mutex_unlock(&JM);
    if (have) {
        if (r.tag == JOB_SCAN) fill_networks(r.out);
        else if (r.tag == JOB_SAVED) fill_saved(r.out);
        else if (r.tag == JOB_CONNECT) { lv_label_set_text(wifi_msg, strstr(r.out, "connected") ? "Connected." : "Could not connect. Check the password."); job_post(JOB_SAVED, CTL " wifi saved"); }
        else if (r.tag == JOB_FORGET) job_post(JOB_SAVED, CTL " wifi saved");
        else if (r.tag == JOB_DSP) dsp_apply_state(r.out);
        else if (r.tag == JOB_DSPSET || r.tag == JOB_PURE) job_post(JOB_DSP, CTL " dsp get");
    }
    static uint32_t slow; if (now - slow < 400) return; slow = now;
    state_t t; pthread_mutex_lock(&SM); t = S; pthread_mutex_unlock(&SM);
    read_dsp_run();
    time_t tt = time(NULL); struct tm lt; localtime_r(&tt, &lt); char clk[16]; strftime(clk, sizeof clk, "%H:%M", &lt); lv_label_set_text(sb_time, clk);
    char ps[64], pl[200]; lv_color_t pc; power_text(&t, ps, sizeof ps, pl, sizeof pl, &pc);
    lv_label_set_text_fmt(sb_right, "%s%s   %s", t.jack[0] && strcmp(t.jack, "none") ? t.jack : "", t.jack[0] && strcmp(t.jack, "none") ? " mm" : "", ps);
    pill_update(&t);
    { int p = access("/var/lib/zm2/pure", F_OK) == 0   /* same test as "zm2ctl dsp get" */; if (p != pure_on) { pure_on = p; pure_style(); sound_pure_update(); job_post(JOB_DSP, CTL " dsp get"); last_services_seq = -1; } }
    const char *title = t.title[0] ? t.title : (t.source[0] ? t.source : "Nothing playing");
    if (strcmp(lv_label_get_text(pl_title), title)) { lv_label_set_text(pl_title, title); lv_label_set_text(mini_title, title); }
    if (strcmp(lv_label_get_text(pl_artist), t.artist)) lv_label_set_text(pl_artist, t.artist);
    { char f[48] = ""; if (t.open) source_fmt(&t, f, sizeof f); lv_label_set_text(mini_sub, t.artist[0] ? t.artist : f); }
    lv_label_set_text(lv_obj_get_child(pl_play, 0), t.playing ? LV_SYMBOL_PAUSE : LV_SYMBOL_PLAY); lv_label_set_text(lv_obj_get_child(mini_btn, 0), t.playing ? LV_SYMBOL_PAUSE : LV_SYMBOL_PLAY);
    if (t.cover_seq != last_cover_seq) {
        last_cover_seq = t.cover_seq; struct stat st; lv_color_t avg = T.bg;
        int has = !stat(COVER, &st) && load_cover(&avg);
        if (has) { lv_obj_remove_flag(pl_cover, LV_OBJ_FLAG_HIDDEN); lv_obj_add_flag(pl_cover_ph, LV_OBJ_FLAG_HIDDEN); lv_obj_remove_flag(mini_img, LV_OBJ_FLAG_HIDDEN); }
        else { lv_obj_add_flag(pl_cover, LV_OBJ_FLAG_HIDDEN); lv_obj_remove_flag(pl_cover_ph, LV_OBJ_FLAG_HIDDEN); lv_obj_add_flag(mini_img, LV_OBJ_FLAG_HIDDEN); }
        apply_cover_tint(has, avg);
    }
    if (t.services_seq != last_services_seq) {
        last_services_seq = t.services_seq;
        for (int i = 0; i < 6; i++) {
            int en = !strcmp(t.services[i][1], "enabled"), act = !strcmp(t.services[i][2], "active");
            if (en) lv_obj_add_state(src_sw[i], LV_STATE_CHECKED); else lv_obj_remove_state(src_sw[i], LV_STATE_CHECKED);
            int playing = act && t.open && t.source[0] && !strcasecmp(t.source, i == 0 ? "Roon" : i == 1 ? "Spotify" : i == 2 ? "AirPlay" : i == 3 ? "UPnP" : i == 4 ? "HQPlayer" : "PGGB");
            const char *st = !act ? (en ? (pure_on ? "Paused by Pure Play" : "Starting") : "Off") : playing ? "Playing now" : "Ready";
            lv_label_set_text(src_state[i], st); lv_obj_set_style_text_color(src_state[i], playing ? T.good : T.dim, 0);
        }
        if (hs_sw) {
            int hen = !strcmp(t.services[6][1], "enabled"), hact = !strcmp(t.services[6][2], "active");
            if (hen) lv_obj_add_state(hs_sw, LV_STATE_CHECKED); else lv_obj_remove_state(hs_sw, LV_STATE_CHECKED);
            lv_label_set_text(hs_state, hact ? "On: join it from your phone" : hen ? "Starting" : !strcmp(t.services[6][1], "auto") ? "Starts when no saved Wi-Fi is in range" : "Off");
            lv_obj_set_style_text_color(hs_state, hact ? T.good : T.dim, 0); hs_show();
        }
    }
    static uint32_t vslow; if (now - vslow > 1000) { vslow = now; int v = ctl_get("master volume", 0); if (v >= 0 && v != vol) { vol = v; show_vol(); } }
    static uint32_t spslow; if (sp_obj && now - spslow > 1500) { spslow = now; sp_fill(); }
    static uint32_t dslow; if (cur_tab == 1 && now - dslow > 4000) { dslow = now; job_post(JOB_DSP, CTL " dsp get");
        if (hg_sw && !lv_obj_has_state(hg_sw, LV_STATE_PRESSED)) sw_set(hg_sw, ctl_get("headphone smaster btl gain mode", 1) == 1); }
    static uint32_t bslow; if (cur_tab == 3 && now - bslow > 3000) { bslow = now; bat_update(); bat_row_update(); web_label_update();
        if (web_sw) { if (web_on()) lv_obj_add_state(web_sw, LV_STATE_CHECKED); else lv_obj_remove_state(web_sw, LV_STATE_CHECKED); } }
    lv_label_set_text(set_wifi_lbl, t.ssid[0] ? t.ssid : "Not connected");
    if (t.ssid[0]) lv_label_set_text_fmt(set_wifi_sub, "Connected, %s", t.ip[0] ? t.ip : "no address yet"); else lv_label_set_text(set_wifi_sub, "Tap Change to pick a network");
    lv_label_set_text(set_info, "zm2-linux 1.0, player app " VERSION);
}

static uint32_t tick_cb(void) { return now_ms(); }
int main(void) {
    bright = load_setting_int("brightness", 5); if (bright < 1) bright = 5;
    sleep_after = load_setting_int("screen_off", 60);
    set_theme(load_setting_int("theme", 0)); pure_on = access("/var/lib/zm2/pure", F_OK) == 0   /* same test as "zm2ctl dsp get" */;
    char pm[32] = ""; read_file("/etc/zm2/power_mode", pm, sizeof pm); cur_power = !pm[0] || !strncmp(pm, "care", 4) ? 1 : !strncmp(pm, "directdc", 8) ? 2 : 0;
    glob_t g; if (!glob("/sys/module/*/parameters/zm2_volume_limit", 0, NULL, &g) && g.gl_pathc) snprintf(limit_path, sizeof limit_path, "%s", g.gl_pathv[0]); globfree(&g);
    snd_ctl_open(&ctl, "hw:0", 0);
    if (load_setting_int("high_gain", 0)) { ctl_set("headphone smaster btl gain mode", 1, 1); ctl_set("headphone smaster se gain mode", 1, 1); }
    int v = ctl_get("master volume", 0); if (v >= 0) vol = v;
    lv_init(); lv_tick_set_cb(tick_cb); fonts_init();
    disp = lv_linux_fbdev_create(); lv_linux_fbdev_set_file(disp, "/dev/fb0"); fbfd = open("/dev/fb0", O_RDWR);
    for (int i = 0; i < 16; i++) {
        char p[64], n[64] = ""; snprintf(p, sizeof p, "/sys/class/input/event%d/device/name", i);
        if (read_file(p, n, sizeof n) <= 0) continue; snprintf(p, sizeof p, "/dev/input/event%d", i);
        if (strstr(n, "cyttsp5")) { snprintf(touch_path, sizeof touch_path, "%s", p); touch = lv_evdev_create(LV_INDEV_TYPE_POINTER, p); lv_indev_set_long_press_time(touch, 350); touch->long_press_repeat_time = 70; }
        else if (strstr(n, "gpio-keys")) keyfd = open(p, O_RDONLY | O_NONBLOCK);
        else if (strstr(n, "powerkey")) pwrfd = open(p, O_RDONLY | O_NONBLOCK);
    }
    cmd_open(); build_all(); write_file("/run/zm2-ui-started", "1");
    char b[8]; snprintf(b, sizeof b, "%d", bright); write_file(BL "/brightness", b); write_file(BL "/bl_power", "0");
    pthread_t th, jt; pthread_create(&th, NULL, data_thread, NULL); pthread_create(&jt, NULL, job_thread, NULL);
    lv_timer_create(ui_tick, 40, NULL);
    for (;;) {
        if (screen_off) {   /* sleep until a key is pressed: no periodic wakeups */
            struct pollfd pf[3] = {{keyfd, POLLIN, 0}, {pwrfd, POLLIN, 0}, {cmdfd, POLLIN, 0}}; poll(pf, 3, 60000); poll_keys(); poll_cmds(); continue;
        }
        uint32_t w = lv_timer_handler(); if (w > 40) w = 40; if (w < 5) w = 5; usleep(w * 1000);
    }
}
