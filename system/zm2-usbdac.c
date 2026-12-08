/* zm2-usbdac: the ZM2 as a USB DAC for a computer.
 *
 * Sony's USB audio gadget (f_audio_sink, built into the kernel as usb_f_uac2) receives the stream from the
 * computer into an ALSA capture device ("UAC2_Gadget"). This bridge copies it unchanged to the DAC's main
 * output (hw:0,0), and does the jobs Sony's own app did:
 *   - follows the stream: the gadget sends a uevent (STATE=PLAY/STOP, FREQ=, BIT=, SUBSLOT=) when the computer
 *     starts, stops or changes rate; the bridge opens or closes both sides to match
 *   - clock matching: the gadget tells the computer how fast to send (asynchronous feedback). The bridge watches
 *     how much audio is queued and nudges that rate by 0.01% steps (f_plus / f_minus) so the queue never runs
 *     dry or overflows. Nothing is resampled
 *   - acknowledges sample-rate changes (f_allow) so the computer doesn't wait out the gadget's 350 ms timeout
 *   - DoP (DSD over PCM, what macOS players send) is unpacked into native DSD for the DAC
 *   - wakes the DAC from idle standby before opening it, and releases it when the computer stops, so the
 *     other sources (Roon, PGGB, Spotify...) can use it again
 * PCM is passed bit-perfect: 16-bit as S16, 24-bit in 3 bytes widened to S32 by padding zeros, 32-bit as S32.
 *
 * Linux 6.18 has the mainline f_uac2 instead of Sony's driver (no uevents, no f_plus/f_minus). There the
 * bridge follows the gadget's "Capture Rate" control (0 = computer stopped, otherwise the rate it sends) and
 * does the same 0.01% clock steps through "Capture Pitch 1000000". The gadget takes one sample size, set to
 * 32 bits by zm2-usbdac-gadget, so every stream arrives as S32 and goes out unchanged.
 *
 * Build on the player: gcc -O2 -Wall -o zm2-usbdac zm2-usbdac.c -lasound
 */
#define _GNU_SOURCE
#include <alsa/asoundlib.h>
#include <errno.h>
#include <linux/netlink.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define SYSDIR   "/sys/class/uac2_audio/UAC2_Gadget 0"
#define DAC      "hw:0,0"
#define STATUS   "/run/zm2/usbdac"
#define STANDBY  "/run/zm2/dac-standby"
#define ZM2CTL   "/usr/local/lib/zm2/zm2ctl"

static volatile sig_atomic_t quit;
static void on_sig(int s) { (void)s; quit = 1; }

static void logm(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt); vfprintf(stderr, fmt, ap); va_end(ap); fputc('\n', stderr);
}

static void sysw(const char *attr, int v) {
    char p[128]; snprintf(p, sizeof p, SYSDIR "/%s", attr);
    FILE *f = fopen(p, "w"); if (!f) return;
    fprintf(f, "%d\n", v); fclose(f);
}

static void status(const char *s) {
    FILE *f = fopen(STATUS ".t", "w"); if (!f) return;
    fputs(s, f); fclose(f); rename(STATUS ".t", STATUS);
}

/* ---------- mainline f_uac2 (Linux 6.x): stream state and clock steps through ALSA controls ---------- */
static int mainline;                       /* set when Sony's sysfs directory is absent */
static snd_ctl_t *gctl;
static snd_ctl_elem_value_t *rate_v, *pitch_v;
static int ml_open(int card) {
    char n[16]; snprintf(n, sizeof n, "hw:%d", card);
    if (snd_ctl_open(&gctl, n, SND_CTL_NONBLOCK) < 0) { gctl = NULL; return -1; }
    snd_ctl_subscribe_events(gctl, 1);
    snd_ctl_elem_value_malloc(&rate_v); snd_ctl_elem_value_set_interface(rate_v, SND_CTL_ELEM_IFACE_PCM);
    snd_ctl_elem_value_set_name(rate_v, "Capture Rate");
    snd_ctl_elem_value_malloc(&pitch_v); snd_ctl_elem_value_set_interface(pitch_v, SND_CTL_ELEM_IFACE_PCM);
    snd_ctl_elem_value_set_name(pitch_v, "Capture Pitch 1000000");
    return 0;
}
static void ml_close(void) {
    if (!gctl) return;
    snd_ctl_close(gctl); gctl = NULL; snd_ctl_elem_value_free(rate_v); snd_ctl_elem_value_free(pitch_v);
}
static int ml_rate(void) { return gctl && snd_ctl_elem_read(gctl, rate_v) >= 0 ? (int)snd_ctl_elem_value_get_integer(rate_v, 0) : -1; }
static int ml_events(void) {                /* how many control events are waiting (read and dropped) */
    if (!gctl) return 0;
    snd_ctl_event_t *e; snd_ctl_event_alloca(&e); int n = 0;
    while (snd_ctl_read(gctl, e) > 0) n++;
    return n;
}
/* clock step: +1 = 0.01% faster, -1 = 0.01% slower, 0 = nominal */
static void clock_step(int want) {
    if (mainline) {
        if (!gctl) return;
        snd_ctl_elem_value_set_integer(pitch_v, 0, 1000000 + 100 * want); snd_ctl_elem_write(gctl, pitch_v);
    } else if (want > 0) { sysw("f_minus", 0); sysw("f_plus", 1); }
    else if (want < 0) { sysw("f_plus", 0); sysw("f_minus", 1); }
    else { sysw("f_plus", 0); sysw("f_minus", 0); }
}

/* ---------- stream description from the gadget's uevents ---------- */
struct stream { int play, dsd, rate, bits, slot; };

static int uevent_open(void) {
    int s = socket(AF_NETLINK, SOCK_DGRAM | SOCK_CLOEXEC, NETLINK_KOBJECT_UEVENT);
    if (s < 0) return -1;
    struct sockaddr_nl a = { .nl_family = AF_NETLINK, .nl_pid = 0, .nl_groups = 1 };
    if (bind(s, (struct sockaddr *)&a, sizeof a) < 0) { close(s); return -1; }
    return s;
}

/* returns 1 if the message was from the gadget and *st was updated */
static int uevent_read(int s, struct stream *st) {
    char buf[2048]; ssize_t n = recv(s, buf, sizeof buf - 1, MSG_DONTWAIT);
    if (n <= 0) return 0;
    buf[n] = 0;
    if (!strstr(buf, "uac2_audio") && !strstr(buf, "UAC2_Gadget")) return 0;
    struct stream t = { 0 }; int seen = 0;
    for (char *p = buf; p < buf + n; p += strlen(p) + 1) {
        if (!strncmp(p, "STATE=", 6)) { t.play = !strcmp(p + 6, "PLAY"); seen = 1; }
        else if (!strncmp(p, "FORMAT=", 7)) t.dsd = !strcmp(p + 7, "DSD");
        else if (!strncmp(p, "FREQ=", 5)) t.rate = atoi(p + 5);
        else if (!strncmp(p, "BITWIDTH=", 9)) t.bits = atoi(p + 9);
        else if (!strncmp(p, "SUBSLOT=", 8)) t.slot = atoi(p + 8);
    }
    if (!seen) return 0;
    *st = t; return 1;
}

static int gadget_card(void) {
    FILE *f = fopen("/proc/asound/cards", "r"); if (!f) return -1;
    char l[256]; int c = -1;
    while (fgets(l, sizeof l, f)) { int i; if (sscanf(l, " %d [", &i) == 1 && strstr(l, "UAC2_Gadget")) { c = i; break; } }
    fclose(f); return c;
}

/* ---------- ALSA helpers ---------- */
static int setup(snd_pcm_t *h, snd_pcm_format_t fmt, unsigned rate, snd_pcm_uframes_t *period, snd_pcm_uframes_t *buffer) {
    snd_pcm_hw_params_t *hw; snd_pcm_hw_params_alloca(&hw);
    int e;
    if ((e = snd_pcm_hw_params_any(h, hw)) < 0) return e;
    if ((e = snd_pcm_hw_params_set_access(h, hw, SND_PCM_ACCESS_RW_INTERLEAVED)) < 0) return e;
    if ((e = snd_pcm_hw_params_set_format(h, hw, fmt)) < 0) return e;
    if ((e = snd_pcm_hw_params_set_channels(h, hw, 2)) < 0) return e;
    if ((e = snd_pcm_hw_params_set_rate(h, hw, rate, 0)) < 0) return e;
    snd_pcm_hw_params_set_period_size_near(h, hw, period, 0);
    snd_pcm_hw_params_set_buffer_size_near(h, hw, buffer);
    if ((e = snd_pcm_hw_params(h, hw)) < 0) return e;
    snd_pcm_hw_params_get_period_size(hw, period, 0);
    snd_pcm_hw_params_get_buffer_size(hw, buffer);
    /* playback starts by itself once half the buffer is queued (not on the first period) */
    snd_pcm_sw_params_t *sw; snd_pcm_sw_params_alloca(&sw);
    snd_pcm_sw_params_current(h, sw);
    snd_pcm_sw_params_set_start_threshold(h, sw, snd_pcm_stream(h) == SND_PCM_STREAM_PLAYBACK ? *buffer / 2 : 1);
    snd_pcm_sw_params_set_avail_min(h, sw, *period);
    snd_pcm_sw_params(h, sw);
    return 0;
}

static int dac_open(snd_pcm_t **h) {
    if (access(STANDBY, F_OK) == 0) { if (system(ZM2CTL " dac wake >/dev/null 2>&1")) {} }
    return snd_pcm_open(h, DAC, SND_PCM_STREAM_PLAYBACK, 0);
}

/* DoP: in every 32-bit sample the top byte alternates 0x05 / 0xFA (per frame, same in both channels) */
static int dop_check(const int32_t *s, size_t frames, int *last) {
    if (frames < 32) return 0;
    for (size_t i = 0; i < 32; i++) {
        unsigned m = ((uint32_t)s[2 * i] >> 24) & 0xff;
        if ((m != 0x05 && m != 0xFA) || (((uint32_t)s[2 * i + 1] >> 24) & 0xff) != m) return 0;
        if (i && m == (unsigned)*last) return 0;
        *last = m;
    }
    return 1;
}

/* ---------- one stream from start to stop ---------- */
static void run(int us, int card, struct stream st) {
    char cap_name[32]; snprintf(cap_name, sizeof cap_name, "hw:%d,0", card);
    snd_pcm_t *cap = NULL, *dac = NULL;
    snd_pcm_format_t cfmt = st.slot == 2 ? SND_PCM_FORMAT_S16_LE : st.slot == 3 ? SND_PCM_FORMAT_S24_3LE : SND_PCM_FORMAT_S32_LE;
    int out_s16 = st.slot == 2;                  /* 16-bit stays 16-bit, everything else goes out as S32 */
    unsigned rate = st.rate;
    /* ~5 ms periods, 16 periods in the DAC buffer; aim to keep about half of it queued */
    snd_pcm_uframes_t per = rate / 200, cper, cbuf, dper, dbuf;
    if (per < 64) per = 64;
    char msg[160];

    if (snd_pcm_open(&cap, cap_name, SND_PCM_STREAM_CAPTURE, SND_PCM_NONBLOCK) < 0) { logm("usbdac: can't open %s", cap_name); return; }
    cper = per; cbuf = per * 16;
    if (setup(cap, cfmt, rate, &cper, &cbuf) < 0) { logm("usbdac: capture setup failed (%u Hz, slot %d)", rate, st.slot); snd_pcm_close(cap); return; }

    int32_t *in = malloc(cper * 8 + 64), *out = malloc(cper * 8 + 64);
    int dop = 0, dop_last = 0, dop_seen = 0, opened_dsd = -1;
    long target = 0, xruns = 0; int fb = 0, prime = 1, silent = 0, mul = 1, half = 0; uint32_t hl = 0, hr = 0;
    struct timespec t0; clock_gettime(CLOCK_MONOTONIC, &t0);
    snd_pcm_start(cap);
    logm("usbdac: start %u Hz, %d-bit in %d-byte slots", rate, st.bits, st.slot);

    while (!quit) {
        if (mainline) {
            if (ml_events() > 0 && ml_rate() != st.rate) break;     /* stopped or changed rate */
        } else {
            struct pollfd p = { .fd = us, .events = POLLIN };
            if (poll(&p, 1, 0) > 0) {
                struct stream nst;
                if (uevent_read(us, &nst) && (!nst.play || nst.rate != st.rate || nst.slot != st.slot)) break;
            }
        }
        int wr = snd_pcm_wait(cap, 100);
        if (wr == 0) { if (++silent >= 15) break; continue; }   /* no data for 1.5 s: the computer stopped */
        silent = 0;
        snd_pcm_sframes_t n = snd_pcm_readi(cap, in, cper);
        if (n == -EAGAIN) continue;
        if (n < 0) { if (snd_pcm_recover(cap, n, 1) < 0) break; snd_pcm_start(cap); continue; }
        if (n == 0) continue;

        /* convert to the DAC's format */
        if (cfmt == SND_PCM_FORMAT_S24_3LE) {
            const uint8_t *b = (const uint8_t *)in;
            for (long i = n * 2 - 1; i >= 0; i--)
                out[i] = (int32_t)((uint32_t)b[3 * i] << 8 | (uint32_t)b[3 * i + 1] << 16 | (uint32_t)b[3 * i + 2] << 24);
        } else if (!out_s16) memcpy(out, in, n * 8);
        else memcpy(out, in, n * 4);

        /* DoP detection on 24/32-bit streams (needs a few periods in a row to switch, to never mistake music) */
        if (!out_s16) {
            int d = dop_check(out, n, &dop_last);
            dop_seen = d ? (dop_seen < 0 ? 1 : dop_seen + 1) : (dop_seen > 0 ? -1 : dop_seen - 1);
            if (dop_seen >= 8) dop = 1; else if (dop_seen <= -8) dop = 0;
        }
        /* DoP -> native DSD in 32-bit words (DSD_U32_LE, oldest byte in the MSB): two DoP frames make one DSD frame.
           The DAC's audio port only plays DSD in 32-bit slots */
        long dn = n;
        if (dop) {
            long o = 0;
            for (long i = 0; i < n; i++) {
                uint32_t l = ((uint32_t)out[2 * i] >> 8) & 0xffff, r = ((uint32_t)out[2 * i + 1] >> 8) & 0xffff;
                if (!half) { hl = l; hr = r; half = 1; }
                else { out[2 * o] = (int32_t)(hl << 16 | l); out[2 * o + 1] = (int32_t)(hr << 16 | r); o++; half = 0; }
            }
            dn = o;
        } else half = 0;

        /* 24/32-bit streams: don't open the DAC until we know whether it's DoP (~40 ms), so DoP never plays as PCM noise */
        if (opened_dsd < 0 && !out_s16 && dop_seen > -8 && dop_seen < 8) continue;
        /* (re)open the DAC when the mode is known or changes */
        if (opened_dsd != dop) {
            if (dac) { snd_pcm_drop(dac); snd_pcm_close(dac); dac = NULL; }
            mul = dop ? 2 : 1;
            int e = dac_open(&dac);
            if (e < 0) {
                snprintf(msg, sizeof msg, "state=waiting\nreason=DAC in use by another source\nrate=%u\n", rate); status(msg);
                usleep(20000); continue;         /* keep draining the gadget so the computer doesn't stall */
            }
            dper = per / mul; dbuf = per * 16 / mul;
            snd_pcm_format_t df = dop ? SND_PCM_FORMAT_DSD_U32_LE : out_s16 ? SND_PCM_FORMAT_S16_LE : SND_PCM_FORMAT_S32_LE;
            if (setup(dac, df, rate / mul, &dper, &dbuf) < 0) { logm("usbdac: DAC refused %s at %u", snd_pcm_format_name(df), rate / mul); snd_pcm_close(dac); dac = NULL; break; }
            opened_dsd = dop; prime = 1; target = 0;
            snprintf(msg, sizeof msg, "state=playing\nformat=%s\nrate=%u\nbits=%d\n", dop ? "DSD (DoP)" : "PCM",
                     dop ? rate * 16 : rate, dop ? 1 : st.bits);
            status(msg);
            logm("usbdac: DAC open as %s, %u Hz, period %lu, buffer %lu", snd_pcm_format_name(df), rate / mul, dper, dbuf);
        }

        if (dn == 0) continue;
        snd_pcm_sframes_t w = snd_pcm_writei(dac, out, dn);
        if (w < 0) {
            if (++xruns <= 3 || xruns % 100 == 0) logm("usbdac: DAC write error %s (%ld so far)", snd_strerror(w), xruns);
            snd_pcm_recover(dac, w, 1); prime = 1; target = 0; continue;
        }
        if (prime) { if (snd_pcm_state(dac) == SND_PCM_STATE_RUNNING) prime = 0; continue; }

        /* clock matching: total queued audio = what the DAC hasn't played + what the gadget hasn't given us */
        snd_pcm_sframes_t dd = 0, ca = snd_pcm_avail(cap);
        snd_pcm_delay(dac, &dd);
        long q = dd * mul + (ca > 0 ? ca : 0);       /* in USB frames */
        if (!target) { target = q; continue; }
        long win = per;                              /* ~5 ms either side before acting */
        int want = q > target + win ? -1 : q < target - win ? 1 : (q > target - win / 2 && q < target + win / 2) ? 0 : fb;
        if (want != fb) {
            clock_step(want);
            fb = want;
            logm("usbdac: clock %s (queue %ld, target %ld frames)", want > 0 ? "+0.01%" : want < 0 ? "-0.01%" : "nominal", q, target);
        }
    }

    clock_step(0);
    if (dac) { snd_pcm_drain(dac); snd_pcm_close(dac); }
    snd_pcm_close(cap);
    sysw("f_allow", 1);                               /* tell the gadget we let go: a rate change can complete */
    free(in); free(out);
    status("state=idle\n");
    logm("usbdac: stop");
}

int main(void) {
    signal(SIGTERM, on_sig); signal(SIGINT, on_sig); signal(SIGHUP, SIG_IGN);
    int us = uevent_open();
    if (us < 0) { logm("usbdac: no uevent socket"); return 1; }
    status("state=idle\n");
    mainline = access(SYSDIR, F_OK) != 0;
    if (mainline) {
        logm("usbdac: mainline f_uac2 (Capture Rate / Capture Pitch controls)");
        while (!quit) {
            if (!gctl) {
                int c = gadget_card();
                if (c < 0 || ml_open(c) < 0) { sleep(1); continue; }
                clock_step(0);
            } else {
                struct pollfd p[4]; int np = snd_ctl_poll_descriptors(gctl, p, 4);
                if (poll(p, np, 1000) <= 0) { if (gadget_card() < 0) ml_close(); continue; }   /* gadget removed */
                ml_events();
            }
            int r = ml_rate();
            if (r < 0) { ml_close(); continue; }
            if (r == 0) { status("state=idle\n"); continue; }
            struct stream s = { .play = 1, .dsd = 0, .rate = r, .bits = 32, .slot = 4 };
            run(us, gadget_card(), s);
        }
        ml_close(); status("state=off\n"); return 0;
    }
    sysw("f_plus", 0); sysw("f_minus", 0); sysw("f_valid", 1); sysw("f_allow", 1);
    struct stream st = { 0 };
    while (!quit) {
        struct pollfd p = { .fd = us, .events = POLLIN };
        if (poll(&p, 1, 1000) <= 0) continue;
        if (!uevent_read(us, &st)) continue;
        if (!st.play) { sysw("f_allow", 1); status("state=idle\n"); continue; }
        if (st.dsd) { logm("usbdac: native DSD alt setting isn't supported, use DoP"); status("state=idle\nreason=native DSD not supported, use DoP\n"); continue; }
        int card = gadget_card();
        if (card < 0 || st.rate <= 0) continue;
        run(us, card, st);
    }
    status("state=off\n");
    return 0;
}
