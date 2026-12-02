/* zm2-ui 0.3: on-screen UI for the WM1ZM2 Linux build (LVGL 9, fbdev + evdev).
 * Tabs: Player, Sound, Sources, Settings. Status bar, mini player, honest signal-path status.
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

#define VERSION "0.9.0"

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
    char services[6][3][16];      /* name, enabled, active */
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
enum { JOB_SCAN = 1, JOB_CONNECT, JOB_FORGET, JOB_SAVED, JOB_SERVICE, JOB_POWER, JOB_LED, JOB_NONE, JOB_DSP, JOB_DSPSET };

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
            " ([paths(scalars) as $p | select(($p|map(tostring)|join(\".\")|test(\"artist\")) and ($p[-1]==\"name\")) | getpath($p)] | first // \"\"),"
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
                while (line && i < 6) { char *n = strtok(line, "\t"), *e = strtok(NULL, "\t"), *s = strtok(NULL, "\t");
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
static lv_obj_t *pl_bg, *pl_fmt, *pl_chip, *pl_cover, *pl_cover_ph, *pl_title, *pl_artist, *pl_album, *pl_vol_bar, *pl_vol_lbl, *pl_play;
static lv_obj_t *snd_status, *snd_detail, *src_list, *src_rows[6], *src_sw[6], *src_state[6];
static lv_obj_t *set_wifi_lbl, *set_info, *set_limit_lbl, *pw_btns[3], *wifi_scr, *wifi_list, *wifi_saved, *wifi_msg, *pw_dialog, *pw_ta, *kb;
static int cur_tab, bright = 5, sleep_after = 60, last_cover_seq = -1, last_services_seq = -1, cur_power;
static uint32_t overlay_until; static char pw_ssid[96];
static const char *SRC_NAMES[6] = {"roon", "spotify", "airplay", "upnp", "hqplayer", "pggb"};
static const char *SRC_LABEL[6] = {"Roon Bridge", "Spotify Connect", "AirPlay 2", "UPnP / OpenHome", "HQPlayer NAA", "PGGB Audio Link"};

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
static void show_vol(void) { if (!pl_vol_bar) return; lv_bar_set_range(pl_vol_bar, 0, vol_limit()); lv_bar_set_value(pl_vol_bar, vol, LV_ANIM_OFF); lv_label_set_text_fmt(pl_vol_lbl, "%d", vol); }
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

/* ===================== signal path status (honest) ===================== */
static void path_status(const state_t *t, char *chip, size_t cn, char *detail, size_t dn, int *good) {
    *good = 0;
    if (!t->open) { snprintf(chip, cn, "IDLE"); snprintf(detail, dn, "Nothing is playing. The ZM2 applies no processing: no DSP, no resampling, and volume happens inside the S-Master."); return; }
    int dsd = !strncmp(t->fmt, "DSD", 3);
    if (g_dsp_active) { char st[256] = ""; read_file("/run/zm2/dsp", st, sizeof st); int ds = strstr(st, "dsee_active=1") != NULL;
        snprintf(chip, cn, ds ? (t->open == 2 ? "DSEE + REMASTER" : "DSEE ULTIMATE") : t->open == 2 ? "DSP + REMASTER" : "DSP"); snprintf(detail, dn, "%s plays through the ZM2 DSP engine (EQ, crossfeed, tube, upsampling as set on this tab)%s.", t->source[0] ? t->source : "The source", t->open == 2 ? ", then Sony's DSD Remastering chip" : ""); return; }
    if (t->open == 2) { snprintf(chip, cn, "DSD REMASTER"); snprintf(detail, dn, "PCM is sent to Sony's DSD Remastering chip."); return; }
    if (!strcmp(t->source, "AirPlay")) { snprintf(chip, cn, "DIRECT"); snprintf(detail, dn, "AirPlay keeps time with the sender by adding or dropping a single frame now and then. No resampling, no software volume."); *good = 1; return; }
    if (!strcmp(t->source, "Spotify")) { snprintf(chip, cn, "BIT-PERFECT"); snprintf(detail, dn, "Spotify's slider drives the hardware volume; samples are not scaled. Turn off Volume normalization in Spotify to keep it that way."); *good = 1; return; }
    if (!strcmp(t->source, "Roon")) { snprintf(chip, cn, "BIT-PERFECT"); snprintf(detail, dn, "Untouched on the ZM2. In Roon, keep Volume Control on Device Volume and DSP off for the full path to be bit-perfect."); *good = 1; return; }
    snprintf(chip, cn, dsd ? "NATIVE DSD" : "BIT-PERFECT");
    snprintf(detail, dn, "The stream reaches the S-Master exactly as sent: no DSP, no resampling, hardware volume.");
    *good = 1;
}
static void fmt_text(char *b, size_t n, const state_t *t) {
    if (!t->open || !t->rate) { snprintf(b, n, "%s", t->source[0] ? t->source : "Ready"); return; }
    const char *f = t->fmt; unsigned r = t->rate; char q[48];
    if (!strncmp(f, "DSD_U8", 6)) snprintf(q, sizeof q, "DSD%u", r * 8 / 44100);
    else if (!strncmp(f, "DSD_U16", 7)) snprintf(q, sizeof q, "DSD%u", r * 16 / 44100);
    else if (!strncmp(f, "DSD_U32", 7)) snprintf(q, sizeof q, "DSD%u", r * 32 / 44100);
    else { const char *bits = !strncmp(f, "S16", 3) ? "16" : !strncmp(f, "S24", 3) ? "24" : "32";
           if (r % 1000) snprintf(q, sizeof q, "%.1f kHz / %s bit", r / 1000.0, bits); else snprintf(q, sizeof q, "%u kHz / %s bit", r / 1000, bits); }
    snprintf(b, n, "%s  |  %s", t->source[0] ? t->source : "ZM2", q);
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
    if (!strcmp(w, "vol+")) set_volume(vol + 1); else if (!strcmp(w, "vol-")) set_volume(vol - 1);
    else if (!strcmp(w, "play")) transport(KEY_PLAYPAUSE); else if (!strcmp(w, "next")) transport(KEY_NEXTSONG); else if (!strcmp(w, "prev")) transport(KEY_PREVIOUSSONG);
    else if (!strcmp(w, "player")) select_tab(0);
}
static uint32_t last_tap;
static void dbl_tap_cb(lv_event_t *e) { (void)e; uint32_t n = now_ms(); if (n - last_tap < 450) { last_tap = 0; screen_set(0); } else last_tap = n; }

static lv_obj_t *page(void) {
    lv_obj_t *p = clear_box(scr_root, W, H - SB_H - TAB_H); lv_obj_set_y(p, SB_H); lv_obj_set_style_radius(p, 0, 0);
    lv_obj_add_flag(p, LV_OBJ_FLAG_SCROLLABLE); lv_obj_set_scroll_dir(p, LV_DIR_VER); lv_obj_set_style_pad_all(p, 0, 0); return p;
}
static void build_player(lv_obj_t *p) {
    pl_bg = p; lv_obj_set_style_bg_opa(p, LV_OPA_COVER, 0); lv_obj_remove_flag(p, LV_OBJ_FLAG_SCROLLABLE);
    pl_fmt = label(p, &FM24, T.accent, ""); lv_obj_align(pl_fmt, LV_ALIGN_TOP_MID, 0, 18);
    pl_chip = label(p, &FM16, T.good, ""); lv_obj_align(pl_chip, LV_ALIGN_TOP_MID, 0, 52);
    lv_obj_set_style_border_width(pl_chip, 1, 0); lv_obj_set_style_border_color(pl_chip, T.good, 0); lv_obj_set_style_radius(pl_chip, 6, 0); lv_obj_set_style_pad_hor(pl_chip, 10, 0); lv_obj_set_style_pad_ver(pl_chip, 3, 0);
    pl_cover_ph = box(p, 600, 600, T.panel, 0); lv_obj_align(pl_cover_ph, LV_ALIGN_TOP_MID, 0, 92); lv_obj_add_event_cb(pl_cover_ph, dbl_tap_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_add_flag(pl_cover_ph, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_t *note = label(pl_cover_ph, &FM48, T.dim, LV_SYMBOL_AUDIO); lv_obj_center(note);
    pl_cover = lv_image_create(p); lv_obj_align(pl_cover, LV_ALIGN_TOP_MID, 0, 92); lv_obj_set_size(pl_cover, 600, 600); lv_image_set_inner_align(pl_cover, LV_IMAGE_ALIGN_CENTER);
    lv_image_set_scale(pl_cover, 240); lv_obj_add_flag(pl_cover, LV_OBJ_FLAG_HIDDEN | LV_OBJ_FLAG_CLICKABLE); lv_obj_add_event_cb(pl_cover, dbl_tap_cb, LV_EVENT_CLICKED, NULL);
    pl_title = label(p, &FM36, T.fg, ""); lv_obj_set_width(pl_title, 640); lv_label_set_long_mode(pl_title, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_style_text_align(pl_title, LV_TEXT_ALIGN_CENTER, 0); lv_obj_align(pl_title, LV_ALIGN_TOP_MID, 0, 716);
    pl_artist = label(p, &FM28, T.fg, ""); lv_obj_set_width(pl_artist, 640); lv_label_set_long_mode(pl_artist, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_style_text_align(pl_artist, LV_TEXT_ALIGN_CENTER, 0); lv_obj_align(pl_artist, LV_ALIGN_TOP_MID, 0, 768);
    pl_album = label(p, &FM20, T.dim, ""); lv_obj_set_width(pl_album, 640); lv_label_set_long_mode(pl_album, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_style_text_align(pl_album, LV_TEXT_ALIGN_CENTER, 0); lv_obj_align(pl_album, LV_ALIGN_TOP_MID, 0, 812);
    lv_obj_t *row = clear_box(p, 620, 150); lv_obj_align(row, LV_ALIGN_TOP_MID, 0, 846);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW); lv_obj_set_flex_align(row, LV_FLEX_ALIGN_SPACE_EVENLY, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    button(row, LV_SYMBOL_PREV, 120, 96, btn_cb, "prev", 0);
    pl_play = button(row, LV_SYMBOL_PLAY, 130, 130, btn_cb, "play", 1); lv_obj_set_style_radius(pl_play, LV_RADIUS_CIRCLE, 0);
    button(row, LV_SYMBOL_NEXT, 120, 96, btn_cb, "next", 0);
    lv_obj_t *vrow = clear_box(p, 640, 100); lv_obj_align(vrow, LV_ALIGN_TOP_MID, 0, 1004);
    lv_obj_set_flex_flow(vrow, LV_FLEX_FLOW_ROW); lv_obj_set_flex_align(vrow, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE); lv_obj_add_flag(vrow, LV_OBJ_FLAG_CLICKABLE);   /* near-misses land here, not on the page */
    lv_obj_t *vm = button(vrow, LV_SYMBOL_MINUS, 110, 90, NULL, NULL, 0); lv_obj_add_event_cb(vm, btn_cb, LV_EVENT_SHORT_CLICKED, "vol-"); lv_obj_add_event_cb(vm, btn_cb, LV_EVENT_LONG_PRESSED_REPEAT, "vol-");
    pl_vol_bar = lv_bar_create(vrow); lv_obj_set_size(pl_vol_bar, 300, 14); lv_obj_set_style_bg_color(pl_vol_bar, T.line, 0); lv_obj_set_style_bg_color(pl_vol_bar, T.accent, LV_PART_INDICATOR);
    pl_vol_lbl = label(vrow, &FM28, T.fg, "");
    lv_obj_t *vp = button(vrow, LV_SYMBOL_PLUS, 110, 90, NULL, NULL, 0); lv_obj_add_event_cb(vp, btn_cb, LV_EVENT_SHORT_CLICKED, "vol+"); lv_obj_add_event_cb(vp, btn_cb, LV_EVENT_LONG_PRESSED_REPEAT, "vol+");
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
/* ---- DSP (zm2-dsp) ---- */
static void shell_quote(char *dst, size_t n, const char *s);
static lv_obj_t *row_with_switch(lv_obj_t *p, const char *txt, int on, lv_event_cb_t cb);
static lv_obj_t *dsp_stats, *dsp_sw, *dsp_state, *dsp_out, *dsp_up, *dsp_eq, *dsp_xf, *dsp_tube, *dsp_box, *aq_dialog, *aq_ta;
static int dsp_syncing;
static void dsp_post(const char *args) { char c[400]; snprintf(c, sizeof c, CTL " dsp %s", args); job_post(JOB_DSPSET, c); }
static const char *ROUTE_LABEL[3] = {"Spotify through DSP", "AirPlay through DSP", "UPnP through DSP"}, *ROUTE_KEY[3] = {"spotify", "airplay", "upnp"};
static lv_obj_t *route_sw[3];
static void route_cb(lv_event_t *e) {
    if (dsp_syncing) return; lv_obj_t *sw = lv_event_get_target(e); int i = (int)(intptr_t)lv_obj_get_user_data(sw);
    char c[200]; snprintf(c, sizeof c, CTL " route set %s %s", ROUTE_KEY[i], lv_obj_has_state(sw, LV_STATE_CHECKED) ? "dsp" : "pure"); job_post(JOB_DSPSET, c);
}
static void dsp_dd_cb(lv_event_t *e) {
    if (dsp_syncing) return; lv_obj_t *d = lv_event_get_target(e); int i = lv_dropdown_get_selected(d); char a[300];
    intptr_t hk = (intptr_t)lv_obj_get_user_data(d);
    if (hk >= 1 && hk <= 3) { static const char *hs[3] = {"spotify", "airplay", "upnp"}, *hv[5] = {"lossless", "lossy", "aac", "mp3", "fun"}; snprintf(a, sizeof a, "set hint_%s %s", hs[hk - 1], hv[i > 4 ? 0 : i]); }
    else if (d == dsp_out) snprintf(a, sizeof a, "set output %s", i ? "dev3" : "dev0");
    else if (d == dsp_up) snprintf(a, sizeof a, "set upsample %d", i == 0 ? 1 : 1 << i);
    else if (d == dsp_xf) snprintf(a, sizeof a, "set crossfeed %d", i);
    else if (d == dsp_tube) snprintf(a, sizeof a, "set tube %s", i == 1 ? "warm" : i == 2 ? "triode" : i == 3 ? "pentode" : "off");
    else if (d == dsp_eq) { char o[128]; lv_dropdown_get_selected_str(d, o, sizeof o); if (i == 0) snprintf(a, sizeof a, "eq off"); else { char q[160]; shell_quote(q, sizeof q, o); snprintf(a, sizeof a, "eq %s", q); } }
    else return;
    dsp_post(a);
}
static lv_obj_t *dsee_sw, *hint_dd[3]; static int g_dsee_active;
static void dsee_cb(lv_event_t *e) { if (dsp_syncing) return; dsp_post(lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED) ? "set dsee 1" : "set dsee 0"); }
static void aq_close(void) { if (aq_dialog) { lv_obj_delete(aq_dialog); aq_dialog = aq_ta = NULL; } }
static void aq_kb_cb(lv_event_t *e) {
    lv_event_code_t c = lv_event_get_code(e);
    if (c == LV_EVENT_READY) { char n[100], q[220], a[260]; snprintf(n, sizeof n, "%s", lv_textarea_get_text(aq_ta)); aq_close(); if (!n[0]) return;
        shell_quote(q, sizeof q, n); snprintf(a, sizeof a, "autoeq %s", q); dsp_post(a); lv_label_set_text(dsp_state, "Looking up AutoEQ..."); }
    else if (c == LV_EVENT_CANCEL) aq_close();
}
static void aq_open_cb(lv_event_t *e) {
    (void)e; aq_dialog = box(lv_layer_top(), W, H, T.bg, 0); lv_obj_set_style_radius(aq_dialog, 0, 0);
    lv_obj_t *t = label(aq_dialog, &FM28, T.fg, "Headphone name (AutoEQ)"); lv_obj_align(t, LV_ALIGN_TOP_LEFT, 30, 120);
    aq_ta = lv_textarea_create(aq_dialog); lv_textarea_set_one_line(aq_ta, true); lv_obj_set_width(aq_ta, 660); lv_obj_align(aq_ta, LV_ALIGN_TOP_MID, 0, 180);
    lv_textarea_set_placeholder_text(aq_ta, "e.g. Sony IER-Z1R");
    lv_obj_t *k = lv_keyboard_create(aq_dialog); lv_keyboard_set_textarea(k, aq_ta); big_keyboard(k, aq_ta);
    lv_obj_add_event_cb(k, aq_kb_cb, LV_EVENT_ALL, NULL);
}
static lv_obj_t *dd_row(lv_obj_t *p, const char *txt, const char *opts, int w) {
    lv_obj_t *r = card(p, 100); lv_obj_t *l = label(r, &FM28, T.fg, txt); lv_obj_align(l, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_t *d = lv_dropdown_create(r); lv_dropdown_set_options(d, opts); lv_obj_set_width(d, w); lv_obj_align(d, LV_ALIGN_RIGHT_MID, 0, 0);
    lv_obj_set_style_text_font(lv_dropdown_get_list(d), &FM28, 0); lv_obj_set_style_pad_ver(lv_dropdown_get_list(d), 10, 0);
    lv_obj_add_event_cb(d, dsp_dd_cb, LV_EVENT_VALUE_CHANGED, NULL); return d;
}
static void dsp_apply_state(const char *out) {   /* parse "zm2ctl dsp get" */
    if (!dsp_sw) return; dsp_syncing = 1;
    char b[4096]; snprintf(b, sizeof b, "%s", out); char eqname[96] = "", presets[2048] = "Off", st[32] = "", in[48] = "", outp[48] = ""; int en = 0;
    for (char *sv, *l = strtok_r(b, "\n", &sv); l; l = strtok_r(NULL, "\n", &sv)) {
        char *v = strchr(l, '='); if (!v) continue; *v++ = 0;
        if (!strcmp(l, "enabled")) en = !strcmp(v, "enabled");
        else if (!strncmp(l, "route_", 6)) { for (int i = 0; i < 3; i++) if (!strcmp(l + 6, ROUTE_KEY[i])) { if (!strcmp(v, "dsp")) lv_obj_add_state(route_sw[i], LV_STATE_CHECKED); else lv_obj_remove_state(route_sw[i], LV_STATE_CHECKED); } }
        else if (!strcmp(l, "output")) { if (!strncmp(v, "dev", 3) && !strchr(v, ' ')) lv_dropdown_set_selected(dsp_out, !strcmp(v, "dev3")); else snprintf(outp, sizeof outp, "%s", v); }
        else if (!strcmp(l, "upsample")) { int u = atoi(v); lv_dropdown_set_selected(dsp_up, u == 2 ? 1 : u == 4 ? 2 : u == 8 ? 3 : 0); }
        else if (!strcmp(l, "crossfeed")) lv_dropdown_set_selected(dsp_xf, atoi(v));
        else if (!strcmp(l, "dsee")) { if (atoi(v)) lv_obj_add_state(dsee_sw, LV_STATE_CHECKED); else lv_obj_remove_state(dsee_sw, LV_STATE_CHECKED); }
        else if (!strcmp(l, "dsee_active")) g_dsee_active = atoi(v);
        else if (!strncmp(l, "hint_", 5)) { int k = !strcmp(l + 5, "spotify") ? 0 : !strcmp(l + 5, "airplay") ? 1 : !strcmp(l + 5, "upnp") ? 2 : -1;
            if (k >= 0) lv_dropdown_set_selected(hint_dd[k], !strcmp(v, "lossy") ? 1 : !strcmp(v, "aac") ? 2 : !strcmp(v, "mp3") ? 3 : !strcmp(v, "fun") ? 4 : 0); }
        else if (!strcmp(l, "tube")) lv_dropdown_set_selected(dsp_tube, !strcmp(v, "warm") ? 1 : !strcmp(v, "triode") ? 2 : !strcmp(v, "pentode") ? 3 : 0);
        else if (!strcmp(l, "eqname")) snprintf(eqname, sizeof eqname, "%s", v);
        else if (!strcmp(l, "preset")) { char *x = strstr(v, ".txt"); if (x) *x = 0; strncat(presets, "\n", sizeof presets - strlen(presets) - 1); strncat(presets, v, sizeof presets - strlen(presets) - 1); }
        else if (!strcmp(l, "state")) snprintf(st, sizeof st, "%s", v); else if (!strcmp(l, "input")) snprintf(in, sizeof in, "%s", v);
    }
    (void)en;
    lv_dropdown_set_options(dsp_eq, presets); int idx = eqname[0] ? lv_dropdown_get_option_index(dsp_eq, eqname) : 0; lv_dropdown_set_selected(dsp_eq, idx > 0 ? idx : 0);
    if (!strcmp(st, "running")) lv_label_set_text_fmt(dsp_state, "Running: %s in, %s out", in, outp);
    else lv_label_set_text(dsp_state, "Engine idle, waiting for a source");
    dsp_syncing = 0;
}
static void dsp_stats_update(void) {   /* engine health since it started, from /run/zm2/dsp-stats */
    if (!dsp_stats) return; FILE *f = fopen("/run/zm2/dsp-stats", "r"); if (!f) { lv_label_set_text(dsp_stats, "Engine health: no data yet"); return; }
    char b[512] = ""; size_t n = fread(b, 1, sizeof b - 1, f); b[n] = 0; fclose(f);
    long xr = 0, ce = 0, cl = 0, blocks = 0; double dmax = 0, peak = 0; long fa = 0, fb = 0, ft = 0; char *x;
    if ((x = strstr(b, "out_xruns="))) xr = atol(x + 10); if ((x = strstr(b, "cap_errs="))) ce = atol(x + 9); if ((x = strstr(b, "clipped="))) cl = atol(x + 8);
    if ((x = strstr(b, "dsee_max_ms="))) dmax = atof(x + 12); if ((x = strstr(b, "peak="))) peak = atof(x + 5); if ((x = strstr(b, "blocks="))) blocks = atol(x + 7);
    if ((x = strstr(b, "fill="))) sscanf(x + 5, "%ld..%ld/%ld", &fa, &fb, &ft);
    int ok = xr == 0 && ce == 0 && cl == 0;
    char t[300]; int dm = (int)(dmax * 10 + 0.5), pk = (int)(peak * 100 + 0.5);
    snprintf(t, sizeof t, "Engine health since start: %s\nDropouts %ld   Clipped %ld   Input errors %ld\nDSEE slowest block %d.%d ms (limit 23)   Peak %d%%\nBuffer %ld..%ld%%   Blocks %ld",
             ok ? "clean" : "problems seen", xr, cl, ce, dm / 10, dm % 10, pk, ft ? fa * 100 / ft : 0, ft ? fb * 100 / ft : 0, blocks);
    lv_label_set_text(dsp_stats, t); lv_obj_set_style_text_color(dsp_stats, ok ? T.good : T.warn, 0);
}
static void build_sound(lv_obj_t *p) {
    lv_obj_set_flex_flow(p, LV_FLEX_FLOW_COLUMN); lv_obj_set_flex_align(p, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(p, 16, 0); lv_obj_set_style_pad_top(p, 20, 0); lv_obj_set_style_pad_bottom(p, MINI_H + 30, 0);
    lv_obj_t *c = card(p, LV_SIZE_CONTENT);
    lv_obj_t *h = label(c, &FM24, T.dim, "Signal path"); lv_obj_align(h, LV_ALIGN_TOP_LEFT, 0, 0);
    snd_status = label(c, &FM28, T.good, "IDLE"); lv_obj_align(snd_status, LV_ALIGN_TOP_RIGHT, 0, -2);
    snd_detail = label(c, &FM20, T.fg, ""); lv_obj_set_width(snd_detail, 616); lv_label_set_long_mode(snd_detail, LV_LABEL_LONG_WRAP); lv_obj_set_style_pad_top(snd_detail, 48, 0); lv_obj_set_style_text_line_space(snd_detail, 4, 0);
    section(p, "Processing");
    for (int i = 0; i < 3; i++) { lv_obj_t *r = row_with_switch(p, ROUTE_LABEL[i], 0, route_cb); route_sw[i] = lv_obj_get_child(r, 1); lv_obj_set_user_data(route_sw[i], (void *)(intptr_t)i); }
    dsp_sw = route_sw[0];
    dsp_state = label(p, &FM20, T.accent, ""); lv_obj_set_width(dsp_state, 640); lv_label_set_long_mode(dsp_state, LV_LABEL_LONG_WRAP);
    dsp_stats = label(p, &FM20, T.good, "Engine health: no data yet"); lv_obj_set_width(dsp_stats, 640); lv_label_set_long_mode(dsp_stats, LV_LABEL_LONG_WRAP);
    lv_obj_t *n = label(p, &FM20, T.dim, "Switched on: that source plays through the DSP engine (DSEE when ready, EQ, crossfeed, tube, remaster). Off: pure, bit-perfect. Roon: pick the \"Loopback\" output in Roon for DSP. HQPlayer, PGGB and native DSD always play pure. A change applies from the next play or track.");
    lv_obj_set_width(n, 640); lv_label_set_long_mode(n, LV_LABEL_LONG_WRAP);
    section(p, "Engine settings");
    dsp_box = clear_box(p, 660, LV_SIZE_CONTENT); lv_obj_set_flex_flow(dsp_box, LV_FLEX_FLOW_COLUMN); lv_obj_set_style_pad_row(dsp_box, 14, 0);
    { lv_obj_t *r = row_with_switch(dsp_box, "DSEE Ultimate", 0, dsee_cb); dsee_sw = lv_obj_get_child(r, 1); }
    lv_obj_t *dn = label(dsp_box, &FM20, T.dim, "Sony's own DSEE Ultimate, restoring detail above the source's cut-off and upscaling 44.1/48 kHz to 176.4/192 kHz. Applies to sources routed through the engine.");
    lv_obj_set_width(dn, 640); lv_label_set_long_mode(dn, LV_LABEL_LONG_WRAP);
    { static const char *hl[3] = {"Spotify is", "AirPlay is", "UPnP is"};
      for (int i = 0; i < 3; i++) { hint_dd[i] = dd_row(dsp_box, hl[i], "Lossless\nLossy\nAAC 256\nMP3\nFun", 260); lv_obj_set_user_data(hint_dd[i], (void *)(intptr_t)(i + 1)); } }
    lv_obj_t *hn = label(dsp_box, &FM20, T.dim, "Tells DSEE what it is restoring, using Sony's own tunings. Lossless: gentle, adds only above 20 kHz. Lossy: strong rebuild from 15 kHz up (what Sony's Android applies to streaming apps). Fun: the Lossy tuning on everything, hi-res included.");
    lv_obj_set_width(hn, 640); lv_label_set_long_mode(hn, LV_LABEL_LONG_WRAP);
    dsp_out = dd_row(dsp_box, "Output", "Direct (DEV0)\nDSD Remaster", 300);
    dsp_up = dd_row(dsp_box, "Upsample", "Off\n2x\n4x\n8x", 200);
    lv_obj_t *un = label(dsp_box, &FM20, T.dim, "DSD Remaster upsamples to 352.8/384 kHz and the ZM2's FPGA turns it into DSD. Upsample applies to the Direct output only.");
    lv_obj_set_width(un, 640); lv_label_set_long_mode(un, LV_LABEL_LONG_WRAP);
    dsp_eq = dd_row(dsp_box, "EQ", "Off", 380);
    button(dsp_box, LV_SYMBOL_DOWNLOAD "  Find AutoEQ profile", 660, 76, aq_open_cb, NULL, 0);
    dsp_xf = dd_row(dsp_box, "Crossfeed", "Off\nLight\nMedium\nStrong", 240);
    dsp_tube = dd_row(dsp_box, "Tube", "Off\nWarm\nTriode\nPentode", 240);
    job_post(JOB_DSP, CTL " dsp get");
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
    if (!on) {
        pending_off = i; char q[96]; snprintf(q, sizeof q, "Turn off %s?", SRC_LABEL[i]);
        big_confirm(q, "Turn off", "Cancel", off_confirm_cb, NULL); return;
    }
    char cmd[128]; snprintf(cmd, sizeof cmd, CTL " service %s %s", on ? "on" : "off", SRC_NAMES[i]); job_post(JOB_SERVICE, cmd);
    lv_label_set_text(src_state[i], on ? "Starting..." : "Stopping...");
}
static void build_sources(lv_obj_t *p) {
    lv_obj_set_flex_flow(p, LV_FLEX_FLOW_COLUMN); lv_obj_set_flex_align(p, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(p, 14, 0); lv_obj_set_style_pad_top(p, 20, 0); lv_obj_set_style_pad_bottom(p, MINI_H + 20, 0);
    section(p, "Streaming services");
    for (int i = 0; i < 6; i++) {
        lv_obj_t *c = card(p, 112); src_rows[i] = c;
        lv_obj_t *n = label(c, &FM28, T.fg, SRC_LABEL[i]); lv_obj_align(n, LV_ALIGN_TOP_LEFT, 0, -4);
        src_state[i] = label(c, &FM20, T.dim, ""); lv_obj_align(src_state[i], LV_ALIGN_BOTTOM_LEFT, 0, 4);
        src_sw[i] = lv_switch_create(c); lv_obj_set_size(src_sw[i], 100, 52); lv_obj_align(src_sw[i], LV_ALIGN_RIGHT_MID, 0, 0);
        lv_obj_set_style_bg_color(src_sw[i], T.accent, LV_PART_INDICATOR | LV_STATE_CHECKED);
        lv_obj_add_event_cb(src_sw[i], src_sw_cb, LV_EVENT_VALUE_CHANGED, (void *)(intptr_t)i);
    }
    lv_obj_t *n = label(p, &FM20, T.dim, "Only one service can play at a time. Spotify hands the output back 3 s after it stops.");
    lv_obj_set_width(n, 640); lv_label_set_long_mode(n, LV_LABEL_LONG_WRAP);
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

/* ---- settings ---- */
static void wifi_open_cb(lv_event_t *e) { lv_obj_remove_flag(wifi_scr, LV_OBJ_FLAG_HIDDEN); lv_obj_move_foreground(wifi_scr); wifi_scan_cb(e); }
static void power_cb(lv_event_t *e) {
    int i = (int)(intptr_t)lv_event_get_user_data(e); static const char *m[3] = {"battery", "care", "directdc"};
    char cmd[96]; snprintf(cmd, sizeof cmd, CTL " power set %s", m[i]); job_post(JOB_POWER, cmd); cur_power = i;
    for (int k = 0; k < 3; k++) { lv_obj_set_style_bg_color(pw_btns[k], k == i ? T.accent : T.panel, 0); lv_obj_set_style_text_color(lv_obj_get_child(pw_btns[k], 0), k == i ? T.accent_fg : T.fg, 0); }
}
static void led_cb(lv_event_t *e) { int on = lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED); job_post(JOB_LED, on ? CTL " led set auto" : CTL " led set off"); }
static void bl_cb(lv_event_t *e) { bright = lv_slider_get_value(lv_event_get_target(e)); char b[8]; snprintf(b, sizeof b, "%d", bright); write_file(BL "/brightness", b); save_setting("brightness", b); }
static lv_obj_t *limit_slider;
static void apply_limit(int v) { if (v < 20) v = 20; if (v > 120) v = 120; char b[8]; snprintf(b, sizeof b, "%d", v);
    if (limit_path[0]) write_file(limit_path, b); save_setting("volume_limit", b); lv_label_set_text_fmt(set_limit_lbl, "Volume limit: %d of 120 (apps at 100%% reach this)", v);
    if (limit_slider && lv_slider_get_value(limit_slider) != v) lv_slider_set_value(limit_slider, v, LV_ANIM_OFF); if (vol > v) set_volume(v); else show_vol(); }
static void limit_cb(lv_event_t *e) { apply_limit(lv_slider_get_value(lv_event_get_target(e))); }
static void gain_cb(lv_event_t *e) { int hi = lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED);
    ctl_set("headphone smaster btl gain mode", hi, 1); ctl_set("headphone smaster se gain mode", hi, 1); char b[4]; snprintf(b, sizeof b, "%d", hi); save_setting("high_gain", b); show_overlay(hi ? "High gain" : "Normal gain"); }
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
static lv_obj_t *row_with_switch(lv_obj_t *p, const char *txt, int on, lv_event_cb_t cb) {
    lv_obj_t *r = card(p, 100); lv_obj_t *l = label(r, &FM28, T.fg, txt); lv_obj_align(l, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_t *s = lv_switch_create(r); lv_obj_set_size(s, 100, 52); lv_obj_align(s, LV_ALIGN_RIGHT_MID, 0, 0); lv_obj_set_style_bg_color(s, T.accent, LV_PART_INDICATOR | LV_STATE_CHECKED);
    if (on) lv_obj_add_state(s, LV_STATE_CHECKED); lv_obj_add_event_cb(s, cb, LV_EVENT_VALUE_CHANGED, NULL); return r;
}
/* ---- battery metrics + quiet mode ---- */
static lv_obj_t *bat_big, *bat_left, *bat_detail, *bat_tbl, *bat_note, *quiet_sw, *quiet_lbl;
static int quiet_on = 1;
static void quiet_cb(lv_event_t *e) {
    quiet_on = lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED);
    job_post(JOB_NONE, quiet_on ? CTL " quiet set on" : CTL " quiet set off");
}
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
    if (atoi(onl)) lv_label_set_text(bat_left, !strcmp(mode, "directdc") ? "On USB power (Direct DC): the battery is not being used" : "On USB power: charging");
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
    if (web_on() && pin[0]) lv_label_set_text_fmt(web_lbl, "On. In a browser on the same Wi-Fi open http://zm2.local (or http://%s) and enter PIN %s.", ip[0] ? ip : "-", pin);
    else lv_label_set_text(web_lbl, "Off. When on, a phone or computer on your Wi-Fi can see what's playing, control playback and volume, and change settings in a browser, after entering a PIN shown here.");
}
static void web_cb(lv_event_t *e) {
    int on = lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED);
    job_post(JOB_NONE, on ? CTL " web on" : CTL " web off"); if (web_lbl) lv_label_set_text(web_lbl, on ? "Starting..." : "Off.");
}
static void build_settings(lv_obj_t *p) {
    lv_obj_set_flex_flow(p, LV_FLEX_FLOW_COLUMN); lv_obj_set_flex_align(p, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(p, 14, 0); lv_obj_set_style_pad_top(p, 20, 0); lv_obj_set_style_pad_bottom(p, MINI_H + 30, 0);
    section(p, "Wi-Fi");
    lv_obj_t *wc = card(p, 110); set_wifi_lbl = label(wc, &FM24, T.fg, ""); lv_obj_align(set_wifi_lbl, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_t *wb = button(wc, "Change", 170, 70, wifi_open_cb, NULL, 1); lv_obj_align(wb, LV_ALIGN_RIGHT_MID, 0, 0);
    section(p, "Power");
    lv_obj_t *pc = card(p, LV_SIZE_CONTENT);
    static const char *pn[3] = {"Battery", "Care", "Direct DC"};
    for (int i = 0; i < 3; i++) { pw_btns[i] = button(pc, pn[i], 196, 80, power_cb, (void *)(intptr_t)i, i == cur_power); lv_obj_align(pw_btns[i], LV_ALIGN_TOP_LEFT, i * 210, 0); }
    set_power_lbl = label(p, &FM24, T.fg, ""); lv_obj_set_width(set_power_lbl, 640); lv_label_set_long_mode(set_power_lbl, LV_LABEL_LONG_WRAP);
    lv_obj_t *pd = label(pc, &FM20, T.dim, "Battery: normal charging.  Care: Sony's gentler charge limit.  Direct DC: with USB power connected, charging stops and USB runs the player; the battery stays connected as a backup.");
    lv_obj_set_width(pd, 616); lv_label_set_long_mode(pd, LV_LABEL_LONG_WRAP); lv_obj_set_style_pad_top(pd, 100, 0);
    lv_obj_t *ln = label(p, &FM20, T.dim, "The light on the ZM2 is the charger's own indicator: on while charging, off in Direct DC and on battery.");
    lv_obj_set_width(ln, 640); lv_label_set_long_mode(ln, LV_LABEL_LONG_WRAP);
    section(p, "Battery");
    lv_obj_t *bc0 = card(p, LV_SIZE_CONTENT);
    bat_big = label(bc0, &FM48, T.fg, "-"); lv_obj_align(bat_big, LV_ALIGN_TOP_LEFT, 0, 0);
    bat_left = label(bc0, &FM24, T.accent, ""); lv_obj_set_width(bat_left, 440); lv_label_set_long_mode(bat_left, LV_LABEL_LONG_WRAP); lv_obj_align(bat_left, LV_ALIGN_TOP_LEFT, 170, 10);
    bat_detail = label(bc0, &FM20, T.dim, ""); lv_obj_set_width(bat_detail, 616); lv_obj_align(bat_detail, LV_ALIGN_TOP_LEFT, 0, 90);
    bat_tbl = lv_table_create(p); lv_obj_set_width(bat_tbl, 660); lv_table_set_column_count(bat_tbl, 3);
    lv_table_set_column_width(bat_tbl, 0, 380); lv_table_set_column_width(bat_tbl, 1, 100); lv_table_set_column_width(bat_tbl, 2, 178);
    lv_obj_set_style_bg_color(bat_tbl, T.panel, 0); lv_obj_set_style_bg_color(bat_tbl, T.panel, LV_PART_ITEMS); lv_obj_set_style_bg_opa(bat_tbl, LV_OPA_COVER, LV_PART_ITEMS);
    lv_obj_set_style_text_color(bat_tbl, T.fg, LV_PART_ITEMS); lv_obj_set_style_text_font(bat_tbl, &FM20, LV_PART_ITEMS);
    lv_obj_set_style_border_color(bat_tbl, T.line, LV_PART_ITEMS); lv_obj_set_style_border_width(bat_tbl, 1, LV_PART_ITEMS); lv_obj_set_style_border_side(bat_tbl, LV_BORDER_SIDE_BOTTOM, LV_PART_ITEMS);
    lv_obj_set_style_pad_ver(bat_tbl, 12, LV_PART_ITEMS); lv_obj_set_style_pad_hor(bat_tbl, 12, LV_PART_ITEMS); lv_obj_set_style_radius(bat_tbl, 14, 0); lv_obj_set_style_border_width(bat_tbl, 0, 0);
    lv_obj_remove_flag(bat_tbl, LV_OBJ_FLAG_CLICKABLE);
    bat_note = label(p, &FM20, T.dim, "Averages per source and format, learned while on battery. Full charge = how long a full battery lasts doing only that. The gauge has no current sensor, so drain is worked out from its 0.1% steps.");
    lv_obj_set_width(bat_note, 640); lv_label_set_long_mode(bat_note, LV_LABEL_LONG_WRAP);
    button(p, "Clear battery averages", 660, 76, bat_reset_cb, NULL, 0);
    section(p, "Quiet mode");
    lv_obj_t *qr = row_with_switch(p, "Quiet mode", quiet_on, quiet_cb); quiet_sw = lv_obj_get_child(qr, 1);
    quiet_lbl = label(p, &FM20, T.dim, "Audio gets its own CPU core at top priority. The CPU runs at one fixed clock (no speed changes), background work is kept off the audio core, and the screen and its helpers stop all activity when off. Takes effect at once.");
    lv_obj_set_width(quiet_lbl, 640); lv_label_set_long_mode(quiet_lbl, LV_LABEL_LONG_WRAP);
    section(p, "Sound");
    lv_obj_t *lc = card(p, 140); set_limit_lbl = label(lc, &FM24, T.fg, ""); lv_obj_align(set_limit_lbl, LV_ALIGN_TOP_LEFT, 0, 0);
    lv_label_set_text_fmt(set_limit_lbl, "Volume limit: %d of 120 (apps at 100%% reach this)", vol_limit());
    lv_obj_t *sl = lv_slider_create(lc); limit_slider = sl; lv_obj_set_width(sl, 600); lv_slider_set_range(sl, 20, 120); lv_slider_set_value(sl, vol_limit(), LV_ANIM_OFF);
    lv_obj_align(sl, LV_ALIGN_BOTTOM_MID, 0, -10); lv_obj_set_style_bg_color(sl, T.accent, LV_PART_INDICATOR); lv_obj_set_style_bg_color(sl, T.accent, LV_PART_KNOB);
    lv_obj_add_event_cb(sl, limit_cb, LV_EVENT_RELEASED, NULL);
    row_with_switch(p, "High gain", ctl_get("headphone smaster btl gain mode", 1) == 1, gain_cb);
    section(p, "Display");
    lv_obj_t *bc = card(p, 140); lv_obj_t *bt = label(bc, &FM24, T.fg, "Brightness"); lv_obj_align(bt, LV_ALIGN_TOP_LEFT, 0, 0);
    lv_obj_t *bs = lv_slider_create(bc); lv_obj_set_width(bs, 600); lv_slider_set_range(bs, 1, 120); lv_slider_set_value(bs, bright, LV_ANIM_OFF);
    lv_obj_align(bs, LV_ALIGN_BOTTOM_MID, 0, -10); lv_obj_set_style_bg_color(bs, T.accent, LV_PART_INDICATOR); lv_obj_set_style_bg_color(bs, T.accent, LV_PART_KNOB);
    lv_obj_add_event_cb(bs, bl_cb, LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_t *dc = card(p, 100); lv_obj_t *dl = label(dc, &FM28, T.fg, "Screen off after"); lv_obj_align(dl, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_t *dd = lv_dropdown_create(dc); lv_dropdown_set_options(dd, "30 s\n1 min\n5 min\nNever"); lv_obj_set_width(dd, 200); lv_obj_align(dd, LV_ALIGN_RIGHT_MID, 0, 0);
    lv_dropdown_set_selected(dd, sleep_after == 30 ? 0 : sleep_after == 300 ? 2 : sleep_after == 0 ? 3 : 1); lv_obj_add_event_cb(dd, sleep_cb, LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_t *tc = card(p, 100); lv_obj_t *tl = label(tc, &FM28, T.fg, "Theme"); lv_obj_align(tl, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_t *td = lv_dropdown_create(tc); lv_dropdown_set_options(td, "Dark gold\nMidnight"); lv_obj_set_width(td, 260); lv_obj_align(td, LV_ALIGN_RIGHT_MID, 0, 0);
    lv_dropdown_set_selected(td, theme_id); lv_obj_add_event_cb(td, theme_cb, LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_t *zc = card(p, 100); lv_obj_t *zl = label(zc, &FM28, T.fg, "Time zone"); lv_obj_align(zl, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_t *zd = lv_dropdown_create(zc); lv_dropdown_set_options(zd, TZ_LABELS); lv_obj_set_width(zd, 400); lv_obj_align(zd, LV_ALIGN_RIGHT_MID, 0, 0);
    lv_dropdown_set_selected(zd, tz_current()); lv_obj_add_event_cb(zd, tz_cb, LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_t *hint = label(p, &FM20, T.dim, "Power button or a double-tap on the album cover turns the screen off. When off, the display, its video output and the touch controller all stop.");
    lv_obj_set_width(hint, 640); lv_label_set_long_mode(hint, LV_LABEL_LONG_WRAP);
    section(p, "Web control");
    lv_obj_t *wr = row_with_switch(p, "Web control", web_on(), web_cb); web_sw = lv_obj_get_child(wr, 1);
    web_lbl = label(p, &FM20, T.dim, ""); lv_obj_set_width(web_lbl, 640); lv_label_set_long_mode(web_lbl, LV_LABEL_LONG_WRAP); web_label_update();
    section(p, "System");
    set_info = label(p, &FM20, T.dim, ""); lv_obj_set_width(set_info, 640);
    button(p, "Switch to Android", 660, 84, ask_cb, "android", 0); button(p, "Restart", 660, 84, ask_cb, "reboot", 0); button(p, "Power off", 660, 84, ask_cb, "off", 0);
}

static void build_all(void) {
    lv_display_set_theme(disp, lv_theme_default_init(disp, T.accent, T.line, true, &FM24));
    lv_obj_t *scr = lv_screen_active(); lv_obj_clean(scr); lv_obj_clean(lv_layer_top()); sheet_obj = NULL; pw_dialog = NULL; pl_vol_bar = NULL; bat_big = NULL; dsp_sw = NULL; aq_dialog = NULL; web_sw = NULL; web_lbl = NULL; limit_slider = NULL;
    last_cover_seq = -1; last_services_seq = -1;
    lv_obj_set_style_bg_color(scr, T.bg, 0); lv_obj_set_style_text_color(scr, T.fg, 0);
    scr_root = clear_box(scr, W, H); lv_obj_set_style_radius(scr_root, 0, 0);
    /* status bar */
    lv_obj_t *sb = box(scr_root, W, SB_H, T.bg, 0); lv_obj_set_style_radius(sb, 0, 0); lv_obj_set_style_pad_hor(sb, 22, 0);
    lv_obj_set_style_border_side(sb, LV_BORDER_SIDE_BOTTOM, 0); lv_obj_set_style_border_width(sb, 1, 0);
    sb_time = label(sb, &FM24, T.fg, ""); lv_obj_align(sb_time, LV_ALIGN_LEFT_MID, 0, 0);
    sb_right = label(sb, &FM24, T.fg, ""); lv_obj_align(sb_right, LV_ALIGN_RIGHT_MID, 0, 0);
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
    static const char *ic[4] = {LV_SYMBOL_AUDIO, LV_SYMBOL_VOLUME_MAX, LV_SYMBOL_WIFI, LV_SYMBOL_SETTINGS}, *tx[4] = {"player", "sound", "sources", "settings"};
    for (int i = 0; i < 4; i++) {
        tabs[i] = clear_box(tb, 170, TAB_H); lv_obj_add_flag(tabs[i], LV_OBJ_FLAG_CLICKABLE); lv_obj_add_event_cb(tabs[i], tab_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);
        lv_obj_t *a = label(tabs[i], &FM36, T.dim, ic[i]); lv_obj_align(a, LV_ALIGN_TOP_MID, 0, 16);
        lv_obj_t *b = label(tabs[i], &FM20, T.dim, tx[i]); lv_obj_align(b, LV_ALIGN_BOTTOM_MID, 0, -14);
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
    if (!screen_off && sleep_after > 0 && lv_display_get_inactive_time(NULL) > (uint32_t)sleep_after * 1000 && !pw_dialog) screen_set(0);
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
        else if (r.tag == JOB_DSPSET) { if (strstr(r.out, "not found") || strstr(r.out, "failed")) lv_label_set_text(dsp_state, "AutoEQ: headphone not found"); job_post(JOB_DSP, CTL " dsp get"); }
    }
    static uint32_t slow; if (now - slow < 400) return; slow = now;
    state_t t; pthread_mutex_lock(&SM); t = S; pthread_mutex_unlock(&SM);
    time_t tt = time(NULL); struct tm lt; localtime_r(&tt, &lt); char clk[16]; strftime(clk, sizeof clk, "%H:%M", &lt); lv_label_set_text(sb_time, clk);
    char ps[64], pl[200]; lv_color_t pc; power_text(&t, ps, sizeof ps, pl, sizeof pl, &pc);
    lv_label_set_text_fmt(sb_right, "%s%s   " LV_SYMBOL_VOLUME_MID " %d   %s", t.jack[0] && strcmp(t.jack, "none") ? t.jack : "", t.jack[0] && strcmp(t.jack, "none") ? " mm" : "", vol, ps);
    lv_label_set_text(set_power_lbl, pl); lv_obj_set_style_text_color(set_power_lbl, pc, 0);
    char f[96], chip[32], detail[300]; int good; fmt_text(f, sizeof f, &t); path_status(&t, chip, sizeof chip, detail, sizeof detail, &good);
    lv_label_set_text(pl_fmt, f); lv_label_set_text(pl_chip, chip);
    lv_obj_set_style_text_color(pl_chip, good ? T.good : T.dim, 0); lv_obj_set_style_border_color(pl_chip, good ? T.good : T.dim, 0);
    lv_label_set_text(snd_status, chip); lv_obj_set_style_text_color(snd_status, good ? T.good : T.warn, 0); lv_label_set_text(snd_detail, detail);
    const char *title = t.title[0] ? t.title : (t.source[0] ? t.source : "Nothing playing");
    if (strcmp(lv_label_get_text(pl_title), title)) { lv_label_set_text(pl_title, title); lv_label_set_text(mini_title, title); }
    if (strcmp(lv_label_get_text(pl_artist), t.artist)) lv_label_set_text(pl_artist, t.artist);
    if (strcmp(lv_label_get_text(pl_album), t.album)) lv_label_set_text(pl_album, t.album);
    lv_label_set_text(mini_sub, t.artist[0] ? t.artist : f);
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
            const char *st = !act ? "Off" : (t.source[0] && !strcasecmp(t.source, i == 0 ? "Roon" : i == 1 ? "Spotify" : i == 2 ? "AirPlay" : i == 3 ? "UPnP" : i == 4 ? "HQPlayer" : "PGGB")) ? "Playing" : "Ready";
            lv_label_set_text(src_state[i], st); lv_obj_set_style_text_color(src_state[i], !strcmp(st, "Playing") ? T.good : T.dim, 0);
        }
    }
    static uint32_t vslow; if (now - vslow > 1000) { vslow = now; int v = ctl_get("master volume", 0); if (v >= 0 && v != vol) { vol = v; show_vol(); } }
    static uint32_t dslow; if (cur_tab == 1 && now - dslow > 4000) { dslow = now; job_post(JOB_DSP, CTL " dsp get"); dsp_stats_update(); }
    static uint32_t bslow; if (cur_tab == 3 && now - bslow > 3000) { bslow = now; bat_update(); web_label_update();
        if (web_sw) { if (web_on()) lv_obj_add_state(web_sw, LV_STATE_CHECKED); else lv_obj_remove_state(web_sw, LV_STATE_CHECKED); } }
    lv_label_set_text_fmt(set_wifi_lbl, "%s %s", LV_SYMBOL_WIFI, t.ssid[0] ? t.ssid : "Not connected");
    lv_label_set_text_fmt(set_info, "Address %s  |  zm2-ui " VERSION, t.ip[0] ? t.ip : "-");
}

static uint32_t tick_cb(void) { return now_ms(); }
int main(void) {
    bright = load_setting_int("brightness", 5); if (bright < 1) bright = 5;
    sleep_after = load_setting_int("screen_off", 60);
    { char q[8] = "on"; read_file("/etc/zm2/quiet", q, sizeof q); quiet_on = strncmp(q, "off", 3) != 0; } set_theme(load_setting_int("theme", 0));
    char pm[32] = ""; read_file("/etc/zm2/power_mode", pm, sizeof pm); cur_power = !strncmp(pm, "care", 4) ? 1 : !strncmp(pm, "directdc", 8) ? 2 : 0;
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
