# Third-party material

| Path | What | License |
|---|---|---|
| kernel/patches/0001 | Upstream Linux netfilter files missing from Sony's tarball | GPL-2.0 |
| kernel/patches/0002 | Sony's GPL display, backlight and hold-switch drivers (from Sony's NW-WM1ZM2 GPL package) | GPL-2.0 |
| kernel/patches/0003-0006, modules/ | Changes to the Linux kernel and kernel modules | GPL-2.0 |
| modules/aloop2/aloop.c | Linux v5.10 sound/drivers/aloop.c, backported to 5.4 and modified | GPL-2.0 |
| ui/stb_image.h | stb_image by Sean Barrett | MIT or public domain |
| ui/fonts/zm2_font_*.c | Generated with lv_font_conv from Montserrat (Julieta Ulanovsky et al.) and Font Awesome 5 Free, as shipped in LVGL's built-in font scripts | SIL Open Font License 1.1 (Montserrat, Font Awesome fonts) |
| ui/lv_conf.h | LVGL configuration template, modified | MIT |
| endpoints/soloist-shim/zm2.patch | Changes to the Pulse shim from foonerd/alsa_soloist_connect (the shim itself is fetched and built by release/build-shim.sh and ships in the card image as /opt/soloist/shim/libpulse.so.0) | MIT |

Not included and fetched at build or install time, under their own licenses: LVGL 9.2.2 (MIT),
Debian packages, shairport-sync and nqptp (MIT-style), MPD and upmpdcli (GPL), DejaVu fonts,
WenQuanYi Zen Hei. Proprietary components (Sony's DSEE library, models, DAC tables, firmware and
Android images; RoonBridge; HQPlayer networkaudiod; PGGB-Audio-Link; Spotify Soloist) are never
part of this repository.
