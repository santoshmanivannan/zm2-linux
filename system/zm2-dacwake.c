/* LD_PRELOAD for the programs that open the DAC themselves (Roon Bridge, HQPlayer NAA, PGGB, AirPlay, MPD):
 * if the DAC is in idle standby, wake it before the device is opened, so the first note isn't lost.
 * Build on the player: gcc -O2 -shared -fPIC -o zm2-dacwake.so zm2-dacwake.c -ldl */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <sys/wait.h>
#include <unistd.h>
typedef struct _snd_pcm snd_pcm_t;
int snd_pcm_open(snd_pcm_t **pcm, const char *name, int stream, int mode) {
    static int (*real)(snd_pcm_t **, const char *, int, int);
    if (!real) real = (int (*)(snd_pcm_t **, const char *, int, int))dlsym(RTLD_NEXT, "snd_pcm_open");
    if (stream == 0 && access("/run/zm2/dac-standby", F_OK) == 0) {   /* 0 = SND_PCM_STREAM_PLAYBACK */
        pid_t c = fork();
        if (c == 0) { execl("/usr/local/lib/zm2/zm2ctl", "zm2ctl", "dac", "wake", (char *)0); _exit(1); }
        if (c > 0) waitpid(c, 0, 0);
    }
    return real ? real(pcm, name, stream, mode) : -1;
}
