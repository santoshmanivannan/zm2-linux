# System

| Path | What |
|---|---|
| `install.sh` | Copies programs, configuration and services onto the card's Debian system |
| `ssh-setup.sh` | Key-only SSH for your own key |
| `bin/zm2ctl` | Everything the UI asks the system to do: Wi-Fi, sources on/off, routes, DSP settings, power modes, Quiet mode |
| `bin/zm2-audio-init` | Loads the DAC tables, follows the headphone jack, sets volume 20 at boot and when a new source takes the DAC |
| `bin/zm2-arbiter` | Event-driven: Spotify releases the DAC 3 s after it stops; keeps Spotify's slider and the hardware volume in step |
| `bin/zm2-topup` | Direct DC auto top-up (`/etc/zm2/topup`: LOW HIGH FLOOR) |
| `bin/zm2-kmods` | Picks the module set that matches the running kernel |
| `bin/zm2-usb-watch`, `bin/zm2-usbnet` | USB role swap and the USB network link (172.16.42.1) |
| `bin/zm2-roonmeta.py`, `bin/zm2-airmeta.py` | Now-playing metadata and covers for Roon and AirPlay |
| `bin/soloist-run`, `bin/soloist-update` | Spotify Connect launcher and updater |
| `zm2-batd.c` | Battery statistics daemon |
| `zm2-slot.c` | Reads and updates the A/B slot metadata in `misc` |
| `zm2-novol.c` | LD_PRELOAD for PGGB-Audio-Link: blocks it setting the DAC to 0 dB on every open |
| `zm2-dacwake.c` | LD_PRELOAD for the programs that open the DAC themselves: wakes it from idle standby first |
| `systemd/` | All services and drop-ins (`zm2-quiet.conf` drop-ins pin services to cores) |
| `etc/` | ALSA routing, endpoint configs, network, journald in RAM |
| `packages.txt` | Debian packages installed by hand on the reference player |

Build the C helpers:

```sh
aarch64-linux-gnu-gcc -O2 -static -o zm2-batd zm2-batd.c
aarch64-linux-gnu-gcc -O2 -static -o zm2-slot zm2-slot.c
aarch64-linux-gnu-gcc -O2 -shared -fPIC -o zm2-novol.so zm2-novol.c
aarch64-linux-gnu-gcc -O2 -shared -fPIC -o zm2-dacwake.so zm2-dacwake.c -ldl
```
