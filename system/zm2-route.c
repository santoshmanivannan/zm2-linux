/* libasound_module_pcm_zm2route.so: the ALSA device Spotify, AirPlay and UPnP play to ("zm2-spotify" etc.).
 * It passes every sample through unchanged (a copy, no conversion) to one of two real devices:
 *   dac   the DAC itself (bit-perfect direct path, Pure Play)
 *   loop  the loopback that feeds the DSP engine (DSEE, EQ, effects)
 * and can move a playing stream from one to the other at a 20 ms block boundary, so Pure Play and the automatic
 * direct path switch at once instead of at the next track or pause. The route for each source is in
 * /run/zm2/route-<source> ("dac" or "loop"), written by zm2ctl; it is checked on every block (one stat()).
 * No thread and no timer of its own: samples move to the real device inside the player's own write and poll calls.
 *   asound.conf: pcm.zm2-spotify { type zm2route source spotify }
 * Build: gcc -O2 -Wall -shared -fPIC -DPIC -o libasound_module_pcm_zm2route.so zm2-route.c -lasound */
#include <alsa/asoundlib.h>
#include <alsa/pcm_external.h>
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/stat.h>
#include <time.h>
#include <stdint.h>
#include <unistd.h>

#define DEV_DAC "hw:CARD=imxaudiocxd3778,DEV=0"
#define DEV_LOOP "hw:CARD=Loopback,DEV=0"
enum { T_DAC = 0, T_LOOP = 1 };

typedef struct {
    snd_pcm_ioplug_t io;
    char path[64];
    int want, target;                 /* route asked for, route the open device follows */
    struct timespec mt; ino_t ino;    /* route file last seen */
    snd_pcm_t *s;                     /* the real device */
    snd_pcm_uframes_t sper;           /* its block size */
    unsigned char *ring; snd_pcm_uframes_t rsize, rhead, rfill; size_t fb;
    snd_pcm_uframes_t moved;          /* frames taken out of the ring so far (our hardware position) */
    int moving; snd_pcm_uframes_t fade, fo_left, fi_left;   /* a move in progress: fade out, switch, fade in */
    int efd;
} zr_t;

static int route_read(zr_t *z) {
    struct stat st;
    if (stat(z->path, &st) != 0) { z->want = T_LOOP; return z->want; }
    if (st.st_ino == z->ino && st.st_mtim.tv_sec == z->mt.tv_sec && st.st_mtim.tv_nsec == z->mt.tv_nsec) return z->want;
    z->ino = st.st_ino; z->mt = st.st_mtim;
    char b[8] = ""; FILE *f = fopen(z->path, "r");
    if (f) { if (!fgets(b, sizeof b, f)) b[0] = 0; fclose(f); }
    z->want = strncmp(b, "dac", 3) == 0 ? T_DAC : T_LOOP;
    return z->want;
}

static int slave_open(zr_t *z, int t) {
    int err = -EBUSY;
    for (int i = 0; i < 200; i++) {   /* the engine lets go of the DAC within a moment of a switch: wait up to 2 s */
        err = snd_pcm_open(&z->s, t == T_DAC ? DEV_DAC : DEV_LOOP, SND_PCM_STREAM_PLAYBACK, SND_PCM_NONBLOCK);
        if (err != -EBUSY) break;
        struct timespec ts = { 0, 10000000 }; nanosleep(&ts, NULL);
    }
    if (err < 0) { z->s = NULL; return err; }
    snd_pcm_hw_params_t *hw; snd_pcm_hw_params_alloca(&hw);
    snd_pcm_uframes_t per = z->io.rate / 50, buf = per * 8;   /* 20 ms blocks, 8-block buffer */
    unsigned rate = z->io.rate;
    if ((err = snd_pcm_hw_params_any(z->s, hw)) < 0 ||
        (err = snd_pcm_hw_params_set_rate_resample(z->s, hw, 0)) < 0 ||
        (err = snd_pcm_hw_params_set_access(z->s, hw, SND_PCM_ACCESS_RW_INTERLEAVED)) < 0 ||
        (err = snd_pcm_hw_params_set_format(z->s, hw, z->io.format)) < 0 ||
        (err = snd_pcm_hw_params_set_channels(z->s, hw, z->io.channels)) < 0 ||
        (err = snd_pcm_hw_params_set_rate(z->s, hw, rate, 0)) < 0 ||
        (err = snd_pcm_hw_params_set_period_size_near(z->s, hw, &per, 0)) < 0 ||
        (err = snd_pcm_hw_params_set_buffer_size_near(z->s, hw, &buf)) < 0 ||
        (err = snd_pcm_hw_params(z->s, hw)) < 0) { snd_pcm_close(z->s); z->s = NULL; return err; }
    snd_pcm_hw_params_get_period_size(hw, &z->sper, 0);
    snd_pcm_sw_params_t *sw; snd_pcm_sw_params_alloca(&sw); snd_pcm_uframes_t bnd;
    snd_pcm_sw_params_current(z->s, sw); snd_pcm_sw_params_get_boundary(sw, &bnd);
    snd_pcm_sw_params_set_start_threshold(z->s, sw, bnd);   /* started by us, when the player starts */
    snd_pcm_sw_params_set_avail_min(z->s, sw, z->sper);
    snd_pcm_sw_params(z->s, sw);
    snd_pcm_prepare(z->s);
    z->target = t;
    return 0;
}

static void slave_close(zr_t *z, int keep) {   /* keep: let what is queued play out (DAC), otherwise drop it */
    if (!z->s) return;
    if (keep) { snd_pcm_nonblock(z->s, 0); snd_pcm_drain(z->s); } else snd_pcm_drop(z->s);
    snd_pcm_close(z->s); z->s = NULL;
}

/* fades for a move: frames idx0 .. idx0+n-1 of a len-frame ramp, in place in the ring from position pos.
 * up = fade in from silence, else fade out to silence. Only the 10 ms either side of a move are touched;
 * everything else passes through unchanged. */
static void ramp(zr_t *z, snd_pcm_uframes_t pos, snd_pcm_uframes_t n, snd_pcm_uframes_t idx0, snd_pcm_uframes_t len, int up) {
    unsigned ch = z->io.channels;
    for (snd_pcm_uframes_t i = 0; i < n; i++) {
        snd_pcm_uframes_t k = idx0 + i;
        long long g = up ? (long long)(k + 1) * 65536 / len : (long long)(len - k - 1) * 65536 / len;   /* 16.16 */
        unsigned char *f = z->ring + ((pos + i) % z->rsize) * z->fb;
        for (unsigned c = 0; c < ch; c++) {
            if (z->io.format == SND_PCM_FORMAT_S16_LE) { int16_t *v = (int16_t *)f + c; *v = (int16_t)(*v * g / 65536); }
            else if (z->io.format == SND_PCM_FORMAT_S24_LE) { int32_t *v = (int32_t *)f + c; int32_t x = (int32_t)((uint32_t)*v << 8) >> 8; *v = (int32_t)(x * g / 65536) & 0xffffff; }
            else { int32_t *v = (int32_t *)f + c; *v = (int32_t)((long long)*v * g / 65536); }
        }
    }
}

/* move what is in the ring to the real device, as far as it has room; switch devices when the route changed */
static int push(zr_t *z) {
    if (!z->moving && z->s && z->io.state == SND_PCM_STATE_RUNNING && route_read(z) != z->target) {
        z->moving = 1; z->fade = z->io.rate / 100; z->fo_left = z->fade;   /* fade out the next 10 ms on the old path */
    }
    if (!z->s) return -EBADFD;
    while (z->rfill) {
        snd_pcm_sframes_t av = snd_pcm_avail_update(z->s);
        if (av < 0) { if (av == -EPIPE || av == -ESTRPIPE) { snd_pcm_prepare(z->s); continue; } return av; }
        snd_pcm_uframes_t n = z->rfill; if (n > (snd_pcm_uframes_t)av) n = av;
        if (n > z->rsize - z->rhead) n = z->rsize - z->rhead;
        if (z->moving && n > z->fo_left) n = z->fo_left;
        if (!n) break;
        if (z->moving) ramp(z, z->rhead, n, z->fade - z->fo_left, z->fade, 0);
        else if (z->fi_left) { snd_pcm_uframes_t k = n < z->fi_left ? n : z->fi_left; ramp(z, z->rhead, k, z->fade - z->fi_left, z->fade, 1); }
        snd_pcm_sframes_t w = snd_pcm_writei(z->s, z->ring + z->rhead * z->fb, n);
        if (w == -EAGAIN || w == 0) break;
        if (w < 0) { if (w == -EPIPE || w == -ESTRPIPE) { snd_pcm_prepare(z->s); continue; } return w; }
        z->rhead = (z->rhead + w) % z->rsize; z->rfill -= w; z->moved += w;
        if (z->moving) {
            z->fo_left -= w;
            if (!z->fo_left) {   /* faded out: move. DAC -> engine: play out what is queued; engine -> DAC: it fades itself */
                if (snd_pcm_state(z->s) == SND_PCM_STATE_PREPARED) snd_pcm_start(z->s);
                slave_close(z, z->target == T_DAC);
                int err = slave_open(z, z->want); z->moving = 0;
                if (err < 0) return err;
                z->fi_left = z->fade;   /* and fade in the next 10 ms on the new path */
            }
        } else if (z->fi_left) z->fi_left -= (snd_pcm_uframes_t)w < z->fi_left ? (snd_pcm_uframes_t)w : z->fi_left;
    }
    if (z->io.state == SND_PCM_STATE_RUNNING || z->io.state == SND_PCM_STATE_DRAINING) {
        snd_pcm_sframes_t d = 0;
        if (snd_pcm_state(z->s) == SND_PCM_STATE_PREPARED && (z->rfill == 0 || (snd_pcm_delay(z->s, &d) == 0 && d >= (snd_pcm_sframes_t)(2 * z->sper))))
            snd_pcm_start(z->s);
    }
    return 0;
}

static snd_pcm_sframes_t zr_transfer(snd_pcm_ioplug_t *io, const snd_pcm_channel_area_t *a, snd_pcm_uframes_t off, snd_pcm_uframes_t size) {
    zr_t *z = io->private_data;
    const unsigned char *src = (const unsigned char *)a[0].addr + (a[0].first + a[0].step * off) / 8;
    snd_pcm_uframes_t room = z->rsize - z->rfill; if (size > room) size = room;
    for (snd_pcm_uframes_t done = 0; done < size;) {
        snd_pcm_uframes_t tail = (z->rhead + z->rfill) % z->rsize, n = size - done;
        if (n > z->rsize - tail) n = z->rsize - tail;
        memcpy(z->ring + tail * z->fb, src + done * z->fb, n * z->fb);
        z->rfill += n; done += n;
    }
    int err = push(z); if (err < 0 && err != -EAGAIN) return err;
    return size;
}

static snd_pcm_sframes_t zr_pointer(snd_pcm_ioplug_t *io) {
    zr_t *z = io->private_data;
    int err = push(z); if (err < 0 && err != -EAGAIN) return err;
    return z->moved % io->buffer_size;
}

static int zr_start(snd_pcm_ioplug_t *io) { zr_t *z = io->private_data; push(z); if (z->s && snd_pcm_state(z->s) == SND_PCM_STATE_PREPARED) snd_pcm_start(z->s); return 0; }
static int zr_stop(snd_pcm_ioplug_t *io) { zr_t *z = io->private_data; if (z->s) snd_pcm_drop(z->s); z->rfill = 0; return 0; }
static int zr_prepare(snd_pcm_ioplug_t *io) {
    zr_t *z = io->private_data;
    z->rhead = z->rfill = 0; z->moved = 0; z->moving = 0; z->fi_left = 0;
    if (z->s && route_read(z) != z->target) slave_close(z, 0);   /* idle: take the current route without waiting */
    if (!z->s) return slave_open(z, route_read(z));
    snd_pcm_drop(z->s); return snd_pcm_prepare(z->s);
}
static int zr_drain(snd_pcm_ioplug_t *io) {
    zr_t *z = io->private_data;
    while (z->rfill && z->s) { push(z); if (z->rfill) snd_pcm_wait(z->s, 100); }
    if (z->s) { if (snd_pcm_state(z->s) == SND_PCM_STATE_PREPARED) snd_pcm_start(z->s); snd_pcm_nonblock(z->s, 0); snd_pcm_drain(z->s); snd_pcm_nonblock(z->s, 1); snd_pcm_prepare(z->s); }
    z->moved += z->rfill; z->rfill = 0;
    return 0;
}
static int zr_hw_params(snd_pcm_ioplug_t *io, snd_pcm_hw_params_t *p) {
    zr_t *z = io->private_data; (void)p;
    slave_close(z, 0);
    z->fb = snd_pcm_format_physical_width(io->format) / 8 * io->channels;
    z->rsize = io->buffer_size; free(z->ring); z->ring = malloc(z->rsize * z->fb);
    if (!z->ring) return -ENOMEM;
    z->rhead = z->rfill = z->moved = 0;
    return slave_open(z, route_read(z));
}
static int zr_hw_free(snd_pcm_ioplug_t *io) { zr_t *z = io->private_data; slave_close(z, 0); free(z->ring); z->ring = NULL; return 0; }
static int zr_delay(snd_pcm_ioplug_t *io, snd_pcm_sframes_t *d) {
    zr_t *z = io->private_data; snd_pcm_sframes_t sd = 0;
    if (z->s && snd_pcm_delay(z->s, &sd) < 0) sd = 0;
    *d = z->rfill + (sd > 0 ? sd : 0); return 0;
}
static int zr_pcount(snd_pcm_ioplug_t *io) { zr_t *z = io->private_data; return z->s ? snd_pcm_poll_descriptors_count(z->s) : 1; }
static int zr_pdesc(snd_pcm_ioplug_t *io, struct pollfd *pfd, unsigned space) {
    zr_t *z = io->private_data;
    if (z->s) return snd_pcm_poll_descriptors(z->s, pfd, space);
    if (!space) return 0;
    pfd->fd = z->efd; pfd->events = POLLOUT; return 1;
}
static int zr_prevents(snd_pcm_ioplug_t *io, struct pollfd *pfd, unsigned n, unsigned short *rev) {
    zr_t *z = io->private_data;
    if (!z->s) { *rev = POLLOUT; return 0; }
    int err = snd_pcm_poll_descriptors_revents(z->s, pfd, n, rev); if (err < 0) return err;
    if (*rev & POLLOUT) push(z);            /* the device has room: refill it before the player looks at our space */
    if (z->rfill < z->rsize) *rev |= POLLOUT;
    return 0;
}
static int zr_close(snd_pcm_ioplug_t *io) { zr_t *z = io->private_data; slave_close(z, 0); free(z->ring); close(z->efd); free(z); return 0; }

static const snd_pcm_ioplug_callback_t cb = {
    .start = zr_start, .stop = zr_stop, .pointer = zr_pointer, .transfer = zr_transfer, .close = zr_close,
    .hw_params = zr_hw_params, .hw_free = zr_hw_free, .prepare = zr_prepare, .drain = zr_drain, .delay = zr_delay,
    .poll_descriptors_count = zr_pcount, .poll_descriptors = zr_pdesc, .poll_revents = zr_prevents,
};

SND_PCM_PLUGIN_DEFINE_FUNC(zm2route) {
    const char *source = "spotify";
    snd_config_iterator_t i, next;
    snd_config_for_each(i, next, conf) {
        snd_config_t *n = snd_config_iterator_entry(i); const char *id;
        if (snd_config_get_id(n, &id) < 0) continue;
        if (!strcmp(id, "comment") || !strcmp(id, "type") || !strcmp(id, "hint")) continue;
        if (!strcmp(id, "source")) { if (snd_config_get_string(n, &source) < 0) return -EINVAL; continue; }
        SNDERR("zm2route: unknown field %s", id); return -EINVAL;
    }
    if (stream != SND_PCM_STREAM_PLAYBACK) return -EINVAL;
    zr_t *z = calloc(1, sizeof *z); if (!z) return -ENOMEM;
    snprintf(z->path, sizeof z->path, "/run/zm2/route-%s", source);
    z->efd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC); z->want = z->target = -1;
    z->io.version = SND_PCM_IOPLUG_VERSION; z->io.name = "ZM2 route"; z->io.callback = &cb; z->io.private_data = z;
    z->io.poll_fd = z->efd; z->io.poll_events = POLLOUT; z->io.mmap_rw = 0;
    int err = snd_pcm_ioplug_create(&z->io, name, stream, mode);
    if (err < 0) { close(z->efd); free(z); return err; }
    static const unsigned acc[] = { SND_PCM_ACCESS_RW_INTERLEAVED, SND_PCM_ACCESS_MMAP_INTERLEAVED };
    static const unsigned fmt[] = { SND_PCM_FORMAT_S16_LE, SND_PCM_FORMAT_S24_LE, SND_PCM_FORMAT_S32_LE };
    if ((err = snd_pcm_ioplug_set_param_list(&z->io, SND_PCM_IOPLUG_HW_ACCESS, 2, acc)) < 0 ||
        (err = snd_pcm_ioplug_set_param_list(&z->io, SND_PCM_IOPLUG_HW_FORMAT, 3, fmt)) < 0 ||
        (err = snd_pcm_ioplug_set_param_minmax(&z->io, SND_PCM_IOPLUG_HW_CHANNELS, 2, 2)) < 0 ||
        (err = snd_pcm_ioplug_set_param_minmax(&z->io, SND_PCM_IOPLUG_HW_RATE, 44100, 384000)) < 0 ||
        (err = snd_pcm_ioplug_set_param_minmax(&z->io, SND_PCM_IOPLUG_HW_PERIODS, 2, 64)) < 0 ||
        (err = snd_pcm_ioplug_set_param_minmax(&z->io, SND_PCM_IOPLUG_HW_BUFFER_BYTES, 4096, 8 * 1024 * 1024)) < 0) {
        snd_pcm_ioplug_delete(&z->io); return err; }
    *pcmp = z->io.pcm;
    return 0;
}
SND_PCM_PLUGIN_SYMBOL(zm2route);
