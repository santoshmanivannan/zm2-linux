# zm2-dsp

The DSP engine for Spotify, AirPlay and UPnP (and Roon via its "Loopback" output). Reads the ALSA loopback, runs
DSEE Ultimate through `dsee-helper`, then preamp / EQ / crossfeed / tube / upsampler, 3 dB headroom after DSEE,
and writes S32 to `hw:0,0`. Settings in `/etc/zm2/dsp.conf` (reloaded on SIGHUP), live stats in `/run/zm2/dsp-stats`.
Runs at SCHED_FIFO 40 with memory locked (`ZM2_NO_RT=1` disables both).

```sh
aarch64-linux-gnu-gcc -O3 -mcpu=cortex-a53 -static -o zm2-dsp zm2-dsp.c -lasound -lm -lpthread -ldl
```

(Static alsa-lib for arm64 needed. These flags reproduce the deployed binary bit for bit.)
