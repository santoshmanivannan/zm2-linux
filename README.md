# zm2-linux

A streaming-first Linux OS for the Sony NW-WM1ZM2, built to dual boot next to Sony's own Android without touching it.

It turns the ZM2 into a dedicated network endpoint (Roon, Spotify Connect, AirPlay 2, UPnP, HQPlayer NAA, PGGB-Audio-Link) with a bit-perfect path to the DAC, native DSD, Sony's own DSEE Ultimate for lossy streams, a Direct DC power mode and a Direct Wi-Fi mode for playing from a phone with no router. Since v2.0 it runs on Linux 6.18, booted directly by Sony's bootloader.

> **Status: unmaintained.** This is a snapshot of a build that works on my unit, published for tinkerers who want to take it further. There is no support and no update schedule. A ready-made card image is on the Releases page (ZM2 only); you still need an unlocked bootloader and fastboot.

> **Not affiliated with or endorsed by Sony.** Sony, Walkman, DSEE, DSEE Ultimate and S-Master are trademarks of Sony Group Corporation, used here only to describe compatibility. No Sony software is included in this repository.

![Now playing](screenshots/01-now-playing-airplay-dsee.png)

---

## Contents

- [What it does](#what-it-does)
- [How it boots](#how-it-boots)
- [Signal paths](#signal-paths)
- [DSEE Ultimate](#dsee-ultimate)
- [DSD](#dsd)
- [Power](#power)
- [USB DAC](#usb-dac)
- [Web control](#web-control)
- [Optimizations](#optimizations)
- [What is and is not in this repo](#what-is-and-is-not-in-this-repo)
- [Repository layout](#repository-layout)
- [Install from the release image](#install-from-the-release-image)
- [Building and installing](#building-and-installing)
- [Recovery](#recovery)
- [Known limits](#known-limits)
- [Licenses and credits](#licenses-and-credits)
- [Disclaimer](#disclaimer)

---

## What it does

| Area | Details |
|---|---|
| Streaming | Roon Bridge (RAAT), Spotify Connect, AirPlay 2 (shairport-sync), UPnP / OpenHome renderer (MPD + upmpdcli), HQPlayer NAA, PGGB-Audio-Link. Each can be switched on or off on the player |
| Now playing | Album art, track info and transport controls on the player for Spotify, Roon, AirPlay, UPnP and HQPlayer. Track names in most scripts (Latin, Cyrillic, Greek, Chinese, Japanese, Korean) |
| Pure path | Roon, HQPlayer, PGGB and native DSD go straight to the DAC: no resampling, no software volume, no ALSA conversion |
| DSP path | Spotify, AirPlay and UPnP go through a small engine that runs Sony's own sound settings. With every setting off it passes the samples through untouched |
| DSEE Ultimate | Sony's own library, both stages (dynamic range and high-frequency restoration), set up the way Sony's player sets it up |
| DSD | Native DSD (not DoP), plus DSD Remaster through the ZM2's FPGA |
| Sony sound settings | DSEE Ultimate, DC Phase Linearizer, Dynamic Normalizer, Vinyl Processor and DSD Remastering, all through Sony's own library or chip. Vinyl uses Sony's four presets from the player; DC Phase Linearizer and Dynamic Normalizer are set up by testing, not copied from Sony's player, so their levels may differ a little from Android |
| Pure Play | One switch on the Now playing screen: Sony effects off, every source bit-perfect, quiet CPU mode, other sources paused, screen off after 10 s. Power mode and the charge light are left as they are |
| Power | Battery, Care (stops charging at 76%, the default) and Direct DC, with optional automatic top-up and a battery statistics page |
| UI | Touch UI built for the 720x1280 screen. Four tabs: Now playing (art first, on-screen volume, a format pill that opens the signal path and engine health), Sound, Sources, Settings |
| Direct Wi-Fi | The player makes its own Wi-Fi network: a phone joins it and plays over AirPlay or UPnP with no router (hotels, travel). The phone keeps its mobile data for the internet |
| Safety | Volume starts at 20 at boot and whenever a different source takes over; a volume cap (default 45 of Sony's 120 steps) applies to every source |

## How it boots

- The ZM2 has A/B boot slots. Sony's Android stays on **slot A**, untouched. Linux uses **slot B** (`boot_b` for the kernel, `dtbo_b` for its device tree); the whole system lives on a microSD card (ext4, label `ZM2ROOT`).
- If slot B fails to boot several times in a row, the bootloader falls back to Android by itself. The UI also has a **Switch to Android** button.
- The kernel is Linux 6.18: NXP's lf-6.18 tree with [Capstan](https://github.com/z1d0v/capstan)'s patches for this player and ours on top (`kernel618/`). Sony's bootloader starts it directly; the Cortex-M7 co-processor the bootloader starts is left running and handed its clocks (`clk_imx8mp.mcore_booted=1`).
- Releases up to v1.1 used Sony's 5.4 kernel (`kernel/`, branch `linux-5.4`).
- If no card system is found, the kernel starts a small rescue system in RAM with a USB network link (`telnet 172.16.42.1`).

## Signal paths

```
Pure:  Roon / HQPlayer NAA / PGGB / DSD ──────────────────────────────▶ DAC (hw:0,0)

DSP:   Spotify / AirPlay / UPnP ─▶ loopback ─▶ zm2-dsp ─▶ DSEE helper ─▶ DAC (hw:0,0)
                                    (clocked by the DAC)  (Sony library)
```

Bit-perfect behaviour was checked on the player with a read-only ALSA probe (`tools/zm2-tap.c`), not taken on trust:

| Source | Result |
|---|---|
| Roon, Qobuz FLAC 24/96 | Opened as raw `hw:` device, S32 carrying exactly 24 bits, no samples altered |
| PGGB-Audio-Link, 176.4k and 352.8k | Reaches the DAC exactly as sent |
| HQPlayer NAA | Works, not bit-checked |

![Signal path and engine health](screenshots/02-signal-path-engine-health.png)

## DSEE Ultimate

- Runs **Sony's unmodified DSEE Ultimate library** inside a minimal Android 11 sandbox on Linux, driven by a small helper (`dsee/`). It is not a reimplementation.
- The library and its model files come **from your own player** at install time (`dsee/fetch-from-device.sh`). They are not in this repository.
- Both stages: dynamic range restoration (DRX) and high-frequency / bit-depth restoration (DSX), output at 4x (for example 44.1k in, 176.4k out).
- Same as Sony: streaming apps reach DSEE as lossless PCM, so it uses Sony's lossless tuning for every source, and only on 44.1/48 kHz input.
- 3 dB of headroom after DSEE so restored peaks never clip.
- Measured: about 6 ms of processing per 23 ms block on one core, zero dropouts.

![Sound settings](screenshots/03-sound-settings.png)

## DSD

- Native DSD playback. The stock i.MX8 SAI driver sent DSD LSB-first, which plays as hiss; `kernel/patches` fixes the bit order.
- DSD Remaster: PCM is upsampled to 352.8/384k and converted to DSD by the ZM2's FPGA, the same hardware path Sony uses.

## Power

| Mode | Behaviour |
|---|---|
| Battery | Normal charging |
| Care (default) | Charging stops at 76% and USB runs the player from there; it charges again once the battery falls to 50%. Sony's lower charge voltage stays on as a backstop. The levels are in `/etc/zm2/care_limit` and `/etc/zm2/care_resume` |
| DAC standby | With nothing playing for 15 s, the output stage is muted and switched off; it wakes in about 0.3 s before the next note. Never in Direct DC. Set the delay with `zm2ctl dac set N` (0 = never) |
| Direct DC | With USB power connected, charging stops and USB runs the player; the battery stays connected as a backup |

Direct DC auto top-up (default `40 60 15` in `/etc/zm2/topup`): below 40% while idle, charge to 60% and return to Direct DC; below 15%, charge even while playing.

Direct DC and charging work on USB-C chargers, computer ports and docks. Some docks offer USB-C power flagged "USB suspend supported" and then suspend the idle link, which by the letter of the USB-PD spec means the player should stop drawing power; ZM2 Linux keeps drawing what the port offered (never more), so charging and Direct DC keep working there. Ports that only offer default USB power (500 mA) still follow the suspend rule.

![Power](screenshots/06-power-direct-dc.png)

## USB DAC

The ZM2 can also be a wired USB DAC for a computer, using Sony's own USB audio function from its GPL kernel source. It sits next to the USB network link, so both work over the same cable.

- `zm2ctl usbdac on` turns it on (off by default). The computer then shows an output called "ZM2".
- PCM 44.1 to 384 kHz, 16, 24 or 32-bit, passed unchanged to the DAC's main output. DSD as DoP (what macOS players send) is unpacked to native DSD.
- The ZM2 sets the clock: `zm2-usbdac` keeps the queue steady by asking the computer to send up to 0.01% faster or slower. Nothing is resampled.
- The DAC is shared like any other source: if Roon or Spotify is playing, the computer waits until it stops.
- Native DSD over USB (Sony's own Windows driver) isn't supported. Volume is set on the ZM2.
- macOS lists it as "WALKMAN" (the name Sony's USB function gives itself).
- Tested from a Mac: PCM at every rate from 44.1 to 384 kHz (16, 24 and 32-bit) and DoP DSD64 / DSD128, no dropouts, including a 3-minute run.

## Web control

Off by default. Switch it on in Settings > Web control and the player shows a 6-digit PIN. Open `http://zm2.local` (or the player's address) in a browser on the same Wi-Fi and enter the PIN once.

From the browser you can see what's playing (cover, format, signal path), use play/pause, next, previous and volume, turn endpoints on and off, switch Pure Play, change the Sony sound settings, high gain and power mode, paste your Spotify (Soloist) API key, and change Wi-Fi.

- It runs on the two non-audio CPU cores at the lowest priority, and only reads player state while a page is open.
- Every action is on a fixed list and runs without a shell. Other websites can't send commands through your browser.
- It's plain HTTP on your local network, so a Wi-Fi password or API key typed into it travels unencrypted inside your network. Don't switch it on on a network you don't trust.
- Turning it off and on again on the player keeps the PIN but unpairs every browser. `zm2ctl web pin` makes a new PIN.

## Optimizations

None of these change the audio data. The aim is a quiet, steady machine feeding the DAC.

| Optimization | Detail |
|---|---|
| Core split | Core 3: audio engine, DSEE and the DAC's SAI/SDMA interrupts. Core 2: streaming apps. Cores 0-1: everything else |
| Tickless audio core | Core 3 runs without the kernel's periodic timer tick (`nohz_full=3`) and with RCU callbacks moved off it (`rcu_nocbs=3`): while playing it takes 52 interrupts per second, the 50 DAC blocks and almost nothing else (was 126) |
| Fixed clock | CPU fixed at 1.2 GHz, deep idle state disabled on cores 2 and 3 |
| Steady clock while playing | Outside Quiet mode the CPU clock is held at 1.2 GHz while anything plays and scales normally 5 s after it stops: no frequency or PMIC voltage changes under the music (they ran at over 100 per second), half the interrupts |
| Fixed block size | Every source runs in 20 ms blocks with a 160 ms buffer at every rate (`zm2-alsa.so`, `ZM2_ALSA_PERIOD_MS=20`), so the DSP path, the loopback and the DAC all move in the same steps |
| Real-time | Engine and DSEE at SCHED_FIFO with memory locked; forced interruptions of DSEE went from tens of thousands per session to a handful |
| DAC-clocked loopback | The loopback between the streaming apps and the engine runs on the DAC's own clock, so the DSP path needs no rate correction |
| Automatic direct path | When DSEE and every effect are off, Spotify, AirPlay and UPnP go straight to the DAC: no loopback, no engine. Switching anything on puts the engine back in the path (from the next track or restart of that source) |
| Event-driven services | Spotify watcher and jack/volume watcher rewritten without polling; program launches during playback went from ~14/s to ~1/s |
| Unused hardware off | Bluetooth and the accelerometer never load; the kernel powers down the video, NPU, camera, HDMI and PCIe blocks; the GPU idles off |
| Misc | Journal in RAM, Wi-Fi power save off, errors-only kernel console, NTP via systemd-timesyncd |
| Footprint | ~255 MB RAM used with Spotify and PGGB running, of ~3.4 GB |

The core split, fixed clock and idle settings switch on with **Pure Play**.

## What is and is not in this repo

| Included | Not included (you supply it) |
|---|---|
| Kernel patches and config | Sony's DSEE library, model and parameter files |
| UI, audio engine, DSEE helper, system scripts and services | Sony's DAC tables, Wi-Fi firmware and Android images used by the DSEE sandbox |
| Out-of-tree module sources (DAC-clocked loopback) and patches | RoonBridge, HQPlayer NAA (networkaudiod), PGGB-Audio-Link, Spotify Connect binaries |
| Install, fetch and recovery scripts | Your own Spotify developer API key |
| Screenshots and engineering notes | |

All Sony files are copied from **your own unit** by the fetch scripts. Third-party endpoints are downloaded from their vendors by the install scripts, under their own licenses.

## Repository layout

```
kernel/        patches against Sony's 5.4 GPL source, .config, boot command line, mkbootimg (header v3)
initramfs/     init: card boot with fallback counter, RAM rescue system, USB network link
modules/       aloop2 (DAC-clocked loopback), Wi-Fi driver patch, touch driver build notes
engine/        zm2-dsp: capture, DSEE hand-off, headroom, DAC output (older EQ/crossfeed/tube code is still in it, unused)
dsee/          bionic helper (no NDK), sandbox setup, fetch-from-device.sh
ui/            zm2-ui (LVGL 9.2): sources, fonts, lv_conf.h, Makefile
system/        zm2ctl, watchers, battery daemon, Direct DC top-up, systemd units, ALSA config, install.sh
endpoints/     install scripts for each streaming service
tools/         zm2-tap (bit-perfect probe), zm2-shot (UI test driver), listen/measure scripts
mac/           Wi-Fi and Spotify key setup over USB, card backup
docs/          engineering log (measurements, bugs and fixes), DSEE interface notes
screenshots/
```

## Install from the release image

For the **NW-WM1ZM2 only**. It is untested on the NW-WM1AM2: the AM2 has different hardware and the kernel and DAC setup here were only built and checked on a ZM2. Do not flash it on an AM2 unless you know how to recover.

You need:
- An unlocked bootloader and working `fastboot` on your computer.
- A microSD card of 8 GB or more (everything on it is erased).
- A Wi-Fi network for first-time setup. A phone hotspot works. Hidden networks are not supported in the setup picker.

Files on the [Releases](../../releases) page: `zm2-linux-card.img.xz`, `boot.img`, `dtbo.img`, `SHA256SUMS`.

1. Check the downloads: `shasum -a 256 -c SHA256SUMS`.
2. Write `zm2-linux-card.img.xz` to the microSD card with [balenaEtcher](https://etcher.balena.io/) (it reads `.xz` directly).
3. Put the card in the player.
4. Boot the player into fastboot (from Android: `adb reboot bootloader`) and run:
   ```
   fastboot flash boot_b boot.img
   fastboot flash dtbo_b dtbo.img
   fastboot set_active b
   fastboot reboot
   ```
5. First boot shows a setup screen for about two minutes. It grows the card and copies Sony's firmware, DAC tables and DSEE files from **your own player's** Android partitions, then restarts once. Nothing is changed on the Android side.
6. The Wi-Fi picker opens. Join your network.
7. Turn on the services you want in Settings. Roon Bridge, HQPlayer NAA, PGGB-Audio-Link and Spotify (Soloist) download from their makers the first time you turn them on. Spotify needs your own Soloist API key.

Notes:
- Slot A (Sony Android) is left alone. `fastboot set_active a` goes back to Android at any time.
- A Sony firmware update can overwrite `boot_b` and `dtbo_b`. Flash `boot.img` and `dtbo.img` again afterwards.
- Coming from v1.x: write the new card image and flash both files as above.
- There is no password login. Root shell for recovery is on the USB link only (`telnet 172.16.42.1`). Add your own SSH key from that shell: `/usr/local/share/zm2-linux/system/ssh-setup.sh "<your public key>"`.
- Untested on AM2, unmaintained, no support. Use at your own risk.

## Building and installing

This is an outline, not a one-command installer. The scripts were assembled from a working, hand-built player and were checked by building the release image and installing it on a clean card. Read each one before running it.

1. **Unlock and prepare.** The bootloader must be unlocked (fastboot). Back up the whole device first.
2. **Kernel and modules.** Build Linux 6.18 from NXP's lf-6.18 tree with Capstan's patches and `kernel618/patches`, then make `boot.img` and `dtbo.img` with `kernel618/make-direct-boot.py --release` (see `kernel618/README.md`, `initramfs/README.md`).
3. **Programs.** Build `ui/`, `engine/`, `dsee/` and the helpers in `system/` (each directory has a README).
4. **Card.** Make an ext4 partition labelled `ZM2ROOT` on a microSD card and unpack a Debian bookworm arm64 rootfs onto it.
5. **Flash and boot.** `fastboot flash boot_b boot.img`, `fastboot flash dtbo_b dtbo.img`, `fastboot set_active b`, `fastboot reboot`. If the card system is not ready yet, the RAM rescue system comes up on USB.
6. **Install.** On the player: `system/install.sh`, then optionally `system/ssh-setup.sh "<your public key>"`.
7. **Sony files.** `dsee/fetch-from-device.sh` copies the DSEE sandbox images, firmware and DAC tables from your own unit's Android partitions.
8. **Endpoints.** Run the scripts in `endpoints/` for the services you want. Spotify Connect needs your own Soloist API key (`mac/zm2-spotify-setup`).

`fastboot boot <img>` does **not** RAM-boot on this bootloader; it boots the flashed slot. Every kernel test is a real flash, so keep a known-good `boot.img`.

## Recovery

- Linux will not boot: power-cycle until the bootloader falls back to Android (it does after several failed attempts), then `adb reboot bootloader`, `fastboot flash boot_b <good boot.img>`, `fastboot flash dtbo_b <good dtbo.img>`, `fastboot set_active b`, `fastboot reboot`.
- Card system fails: the RAM rescue system comes up on USB (`telnet 172.16.42.1`). Mount the card, fix it, delete `/.zm2-boot-attempt`, reboot.
- Back to Sony only: `fastboot set_active a`.

## Known limits

- No Bluetooth (the drivers are blocked to keep the system quiet).
- PCM up to 384 kHz and DSD256, the player's own limits.
- PGGB-Audio-Link must use Wi-Fi. Over a Mac's USB network link the stream arrived too slowly; the player refuses PAL on the USB link (`system/zm2-usb-nopal.service`).
- Indian scripts in track names are not shaped correctly (no HarfBuzz).
- Kernel isolation (`isolcpus`, `nohz_full`) was tried and hung the board; it is not used.
- HQPlayer NAA has not been bit-checked.
- The USB network link (172.16.42.1) offers a root shell over telnet with no password, for recovery. It is only reachable through the USB cable, not over Wi-Fi.

## Licenses and credits

| Part | License |
|---|---|
| Kernel patches (`kernel618/`, `kernel/`), `modules/` | GPL-2.0 (derived from the Linux kernel, NXP's and Sony's GPL sources) |
| Everything else written for this project | MIT (see `LICENSE`) |
| Included third-party files (stb_image, generated Montserrat / Font Awesome fonts) | See `THIRD-PARTY.md` |
| LVGL, DejaVu, WenQuanYi Zen Hei, shairport-sync, MPD, upmpdcli, Debian packages | Not included; fetched from their projects under their own licenses |

The 6.18 kernel stands on [Capstan](https://github.com/z1d0v/capstan) by z1d0v: its patch set for these players (display, touch, charger, the cold-boot device tree and M7 handling) is what made a direct 6.18 boot possible. Thank you. Also built on NXP's lf-6.18 tree, Sony's published GPL kernel source for the NW-WM1ZM2, and the work of the LVGL, shairport-sync, MPD and Debian projects.

## Disclaimer

This involves unlocking and flashing your player. It can brick it and may affect your warranty. Everything here is provided as is, without warranty of any kind. You are responsible for anything you do with it.
