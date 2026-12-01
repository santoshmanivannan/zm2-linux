> Raw engineering log kept while building the player (Nov-Dec 2026), kept as written: measurements, bugs found, fixes, and what was tried and dropped. "The owner" is the person whose player this was built on. Version numbers refer to internal builds.

# ZM2 Linux: sound-quality audit and next steps (Nov 30 2026, after v27 engine)

Read with dsee-interop-notes.md. Live counters: /run/zm2/dsp-stats.
Rule for all work below: change one thing, check /run/zm2/dsp-stats (gaps, out_xruns, clipped must stay 0), then ask the owner to listen.
Do not restart zm2-dsp while he is listening without saying so. Never play test tones above volume 0.

## 1. State as measured
- Paths: Roon/HQPlayer/PGGB/DSD/UPnP -> hw:0,0 direct. Spotify/AirPlay -> Loopback -> zm2-dsp -> dsee-helper (DRX + DSX, 4x) -> hw:0,0 at 176.4/192k S32.
- 6 min Spotify log after the pacing fix: gaps 0, DAC underruns 0, clipped 0, buffer 14.1k..20.9k of 35.3k, rate shift 100000..100002, DSEE worst block 7.8 ms of 23 ms.
- Cores (quiet mode): 3 = zm2-dsp + dsee-helper + SAI/SDMA interrupts; 2 = sources; 0-1 = everything else. All audio is SCHED_OTHER nice -15 (only nqptp is FIFO).
- CPU fixed at 1.2 GHz, governor performance. Idle states WFI and cpu-pd-wait both enabled on every core.
- Kernel: HZ=250, PREEMPT, NO_HZ_FULL not set, no isolcpus/rcu_nocbs on the command line. Core 3 took 1.1M timer ticks; kworkers and ksoftirqd still run on 2 and 3.
- Wi-Fi power save off, -43 dBm, its interrupts on core 0. Journal in RAM. Timers left: tmpfiles-clean, soloist-update.
- Soft start/fades: removed everywhere (kernel zm2_soft_ms=0 set at boot by zm2-audio-init; code still in kernel).
- Volume: 20 at boot / new source / source toggled. PGGB's own volume calls blocked by zm2-novol.so.

## 2. Bugs found today (so they are not reintroduced)
- NXP SAI sent DSD LSB-first: fixed in kernel (zm2_dsd_msb_first).
- Engine asked ALSA for period before buffer: DAC buffer came out 23 ms at 176.4k. Now buffer first, 200 ms.
- aloop "PCM Rate Shift": LARGER value = SLOWER source. The control loop had the sign inverted (buffer drained, popped, repeated).
- DAC reports the opening THREAD's pid: always map to Tgid before reading comm. Soloist's comm is ld-linux-aarch6.
- LVGL: use libc malloc and stb_image for covers; lv_label_set_text_fmt has no %f.
- One core for everything overloaded once DSEE was added (Spotify + DSEE + arbiter's jq on core 3).

## 3. Open risks to sound, most important first
1. S-Master register parity with Sony Android is unchecked. Dump codec registers (driver has cxd3778gf_regmon) during playback on Android
   with Direct Source on, then on Linux for the same format (44.1/16, 176.4/32, DSD64/256, BTL and SE), and diff. Also list all 40 mixer
   controls with values on both sides. This affects every path including the pure one.
2. Spotify level: engine sees peaks near 0.55 of full scale on loud music. Check whether Spotify is applying its own volume or
   normalization digitally (shim APULSE_EXTERNAL_VOLUME, arbiter volume mapping, Spotify "normalize" setting). DSEE is level dependent and
   Sony feeds it full-scale audio.
3. Engine clocking is a control loop on a jiffies timer (4 ms steps, shift steps of 10 ppm). Works, but the clean fix is to backport
   aloop's timer_source (mainline 5.8+) so the loopback is clocked by the DAC itself and the loop disappears.
4. No headroom management. DSEE raised a test signal's peak by 20%, EQ boosts add more, engine hard-clips at full scale. Add automatic
   headroom (or a look-ahead limiter that only acts on overs) and show "clipped" in the UI. Counter exists (clipped=).
5. DSEE inputs: codec and bitrate passed as unknown; DRX always uses Sony's lossless tuning. Find out per source whether the stream is
   lossless (Spotify quality setting via soloist ctl now --json; AirPlay ALAC vs AAC from shairport metadata) and pass Sony's codes
   (DRX: 0 lossless, 2 AAC, 3 MP3; skip DRX for codecs Sony has no table for, as Sony does). Only 1295 model tried (1293 file is identical).
6. Upsampler (non-DSEE path, and 176.4->352.8 for DSD Remaster): images only about -84 dB down. Replace with a longer filter (-140 dB
   or better), linear and minimum phase options. CPU budget is fine after the vectorisation.
7. "BIT-PERFECT" chip is inferred, not measured. Add a self test: known file through each pure source into snd-aloop, compare bits.
8. MD6000 FPGA: dmesg shows repeated i2c read/write failures (rv -6) on 2-0041. Check what state Sony leaves the FPGA in when DEV3 is
   not in use, and that we are not leaving it clocked or half configured during DEV0 playback.

## 4. Quietness / timing work (plausible gains, audibility unproven; verify each by counters, then by ear)
1. Kernel command line: isolcpus=2,3 rcu_nocbs=2,3 irqaffinity=0-1, and build with CONFIG_NO_HZ_FULL + nohz_full=2,3 so the audio cores
   stop taking the 250 Hz tick. Needs kernel rebuild and reflash of boot_b (keep boot-v18.img as fallback).
2. Real-time priority (SCHED_FIFO) for: zm2-dsp, dsee-helper, RAATServer's audio thread, networkaudiod, pggb-audio-link, soloist's
   PulseAudioDrive thread, shairport player thread. Keep kernel RT throttling on. Today everything is nice -15 only.
3. Disable the deep idle state (cpu-pd-wait) on cores 2 and 3 only: echo 1 > /sys/devices/system/cpu/cpu{2,3}/cpuidle/state1/disable.
   Removes wake-up latency on the audio cores; costs some battery. Measure with the Battery screen.
4. For pure sources consider running the source's audio thread on core 3 with the SAI/SDMA interrupts when the engine is idle
   (today the source is on core 2 and the interrupts on core 3). Test both layouts for xruns at DSD256.
5. zm2-arbiter polls Spotify once a second by starting two processes (soloist ctl + jq). It is the largest periodic load on the box
   while Spotify plays. Make it event driven or poll far less often when nothing changes.
6. zm2-roonmeta (python, 2 s poll) and zm2-airmeta: stop polling while the screen is off or their source is not playing.
7. Services not needed for playback: polkit, user@0, systemd-logind, zm2-usbnet/usb-watch when no cable. USB gadget off when unplugged.
8. Power: battery is the cleanest supply. Compare battery vs Direct DC vs Care by ear and note which the owner prefers as default.
9. Try one fixed CPU clock step up (1.6 GHz) only if DSEE worst block time gets near 15 ms; otherwise stay at 1.2 GHz.

## 5. Features still open
- The owner's own Stage Widener (engine has a generic one). Needs his algorithm.
- Battery tuning (needs 10+ min on battery, screen off).
- DSD Remaster vs native DSD listening comparison; USB cold-boot check.
- Second UI switch for the DRX stage (today: zm2ctl dsp set dsee_drx 0|1). Show dsp-stats in the Sound tab.
- Web settings page (declined for now).

## 6. What not to do
- No fades or soft start anywhere unless the owner asks again.
- No changes to Sony's library or model files; call them as they are.
- Do not move audio back to a single core without measuring DSEE block time first.

## 7. Progress log
- Routing (the owner's decision): Spotify, AirPlay and UPnP -> engine with DSEE (both stages) by default. Roon, HQPlayer, PGGB, DSD stay
  untouched; he upsamples upstream. Better engine upsampling filter and DSD Remaster: dropped, do not build.
- 3.1 DAC parity: DONE at configuration level, no difference found. Same Sony driver source; ov_1298.tbl, ov_dsd_1298.tbl, tc_1298.tbl
  are byte-identical (md5) to /vendor/usr/share/audio_dac; Sony's loader (vendor/bin/dacdat) loads only ovt, ovt_dsd, tct on this model
  (dgt, tct_nh, tct_sg, tct_snw510 are for other models; no files exist). HAL touches only: mutes, headphone amp, gain modes, jack
  status, balance, master volume, NC, output device, sound effect, ambient gain. Ours match with "sound effect"=off (= Direct Source).
  Not checked: whether his unit ships the *_cew (EU volume-capped) tables on Android; we load the uncapped ones. Sony sets
  "sound effect"=on when DSEE is active (uses the effect column of the volume table, <=192k); we leave it off. Worth one A/B by ear.
- 3.2 Spotify level: not normalised. Over ~28 min peaks reached 1.074 after DSEE and 24 samples clipped. So the real issue was 3.4.
- 3.4 Headroom: DONE. zm2-dsp applies a plain -3 dB gain after DSEE (dsp.conf headroom=<dB>, 0..12; only when DSEE is active). No
  limiter. Watch clipped= in /run/zm2/dsp-stats; raise headroom if it ever counts. Engine sources are 3 dB quieter than pure ones.
- Next in order: 3.5 DSEE codec hints, then 4.1-4.3 core isolation / RT priority / idle state, then 3.3 loopback clocked by the DAC
  (pacing loop is stable now: 28 min, 0 underruns), then 4.5 arbiter polling.
- 3.5 DSEE hints: DONE (UI 0.7.3, helper v3). Finding: with codec "unknown" Sony's DSX behaves exactly like MP3 192 (identical output):
  strong rebuild from 15 kHz (15-20k at -28 dB, >22k at -33 dB rel. to the low band, peak +20%). With Sony's lossless code (16) it is
  gentle: -49 dB above 20 kHz, peak unchanged. Sony's Android gives third-party streaming apps the "unknown" mode.
  Engine now detects the source feeding the loopback (spotify/airplay/upnp) and passes dsp.conf hint_<source>=lossless|lossy|aac|mp3
  (default lossless). Mapping: lossless -> DSX 16 + DRX PCM441/48 code 0; lossy -> DSX -1, DRX off (Sony's rule for unknown codecs);
  aac -> DSX 3/256 + DRX AAC256 code 2; mp3 -> DSX 2/320 + DRX MP3_192 code 3. Sound tab has a dropdown per source.
  Headroom stays 3 dB in every mode (4x oversampling exposes inter-sample peaks on loud masters).
- Lossy mode now keeps the DRX stage ON with DrangeparaMP3_192.bin (code 3, 320000 bps). The owner asked for this; it deviates from Sony, who skip DRX for unknown codecs. No separate DRX switch wanted.
- Fun mode (hint=fun): lossy tuning + DRX MP3_192 at any input rate; 88.2/96k -> 2x, 176.4/192k -> 1x. Helper verified at all rates offline (sane output, no NaN). Not Sony behaviour. UI 0.7.4.
- Direct DC auto top-up: zm2-topup.service, /etc/zm2/topup = LOW HIGH FLOOR (40 60 15). Battery drains ~2.7%/h in Direct DC under heavy use (cause unknown, see battery tuning). Both transitions tested.
- Direct DC auto top-up: zm2-topup.service, /etc/zm2/topup = LOW HIGH FLOOR (40 60 15). Battery drains ~2.7%/h in Direct DC under heavy use (cause unknown, see battery tuning). Tested both transitions.
- 3.3 DAC-clocked loopback: DONE (v33). ext/aloop2 = mainline v5.10 aloop.c backported to 5.4 (snd_timer_open 5.4 API, vmalloc buffers)
  plus one zm2 change: each DAC timer tick advances the loopback by elapsed DAC time (resolution*ticks*rate, remainder carried), so the
  loopback side may use any period size (mainline requires equal periods; that rule is disabled). Loaded with
  timer_source=imxaudiocxd3778.0.0. Engine detects it via /sys/module/snd_aloop/parameters/timer_source ("ext=1" in dsp-stats):
  no rate-shift pacing, DAC period 10 ms x 20, capture started explicitly, and a 300 ms wait guard restarts the DAC if it stops ticking
  (the loopback only moves while hw:0,0 runs). Engine output is forced to hw:0,0 in this mode (DSD Remaster route unusable; not wanted).
  Silent-stream test: fill 14.6k..16.4k of 35.3k, constant, 0 underruns. Real-music long run still to be confirmed by the owner.
  Rollback without reflash: sh /root/v33/aloop-switch.sh jiffies  (old module kept as snd-aloop-jiffies.ko; engine handles both).
- Drops after v33 (found in listen.log): one DSEE block took 312 ms -> DAC underrun. Cause: first-touch page faults in dsee-helper; its
  libraries are mapped from loop-mounted images on the SD card. Fix (v34): helper calls mlockall and runs 24 warm-up blocks (noise, then
  silence) before streaming; engine calls mlockall. Second issue: with DAC-locked clocks the buffer cushion never refills by itself after
  an underrun (fill stepped down 14.6k -> 12.5k -> 11.4k); engine now rewrites the silence lead after any DAC underrun in ext mode.
  Do NOT use "pkill -f listen.sh" over ssh: it kills the ssh command itself (its command line contains the pattern).

## v35 / kernel v19 attempt (Nov 30, late) - FAILED, rolled back
- Kernel v19 (#6: NO_HZ_FULL + cmdline isolcpus=2,3 nohz_full=2,3 rcu_nocbs=2,3 irqaffinity=0,1) did not come up: no USB, no Wi-Fi, black screen.
  Card boot counter reached 2, so the kernel got as far as starting the card system twice, then nothing. Root cause not found.
  Suspects: irqaffinity=0,1 / isolcpus breaking USB+display bring-up, FIFO-40 engine on an isolated core, modules for #6.
- Recovery that works (no buttons needed): power-cycle until slot b tries run out -> Android boots -> `adb reboot bootloader`
  -> `fastboot flash boot_b boot-v18.img` -> `fastboot set_active b` -> `fastboot reboot`.
  If it lands in the RAM rescue system (telnet 172.16.42.1): mount /dev/mmcblk1p1, delete /.zm2-boot-attempt, `reboot -f`.
- Now running: kernel v18 (#5), kmods/5, v35 userspace. Engine real-time priority is OFF via
  /etc/systemd/system/zm2-dsp.service.d/nort.conf (ZM2_NO_RT=1). cpuidle-off on cores 2,3 (zm2ctl quiet) is in.
- Next attempt rules: USB cable connected first; one change per boot; test new kernels with `fastboot boot <img>` (RAM only,
  nothing flashed) before flashing; try FIFO alone on v18 first, then cmdline isolation without irqaffinity, NO_HZ_FULL last.
- FIFO 40 + mlockall engine on kernel v18: ON and verified (3 min Spotify+DSEE: 0 gaps, 0 xruns, dsee_max 5.9 ms,
  dsee-helper involuntary switches 7 vs 41802 before). nort.conf removed.
- `fastboot boot <img>` does NOT RAM-boot on this bootloader: it accepts the image and then boots the flashed slot. So every kernel
  or cmdline test is a real flash of boot_b. boot-v18-iso.img (v18 + isolcpus=2,3 rcu_nocbs=2,3) was built but never actually ran.
- Bootloader glues its cmdline to ours without a space ("buildvariant=userconsole=tty0"): start our cmdline with a throwaway token.
- Recommendation: stop kernel-level isolation here. Remaining gain (tick + RCU on cores 2,3) is small next to the flash risk.
- v36: zm2-arbiter is event driven (soloist `ctl trace` + `amixer events` into a fifo, bash). Old polling script kept on the
  player as /usr/local/lib/zm2/zm2-arbiter.poll. Old one burned ~45% of a core (2 min CPU in 4.5 min). Volume sync tested both ways.
  Not yet tested: card release 3 s after pause. Next poller to fix: zm2-audio-init main loop (1 Hz, ~10 forks/s: jack status + DAC owner).
- v36: zm2-audio-init watch loop is fork-free (bash builtins; amixer only when an extcon state changes, plus every 30 s).
  Init part runs once per boot (/run/zm2/audio-init-done), state in /run/zm2/audio-state so a service restart keeps amp mode and volume.
  Old script kept as zm2-audio-init.poll. System-wide process starts: ~14/s -> ~1/s. Not yet tested: unplug/replug 4.4 and 3.5 jack.
- Metadata polling audited, no change made: zm2-airmeta is already event driven (blocking pipe read); zm2-roonmeta wakes every 2 s
  but costs 0.2% of a core; zm2-ui 1.6%, zm2-usb-watch 0.1%, zm2-batd <0.1%, zm2-topup <0.1% (14 min sample). All on cores 0-1.
  Background load is now dominated by the audio path itself (dsee-helper ~23% of core 3, Soloist ~6% of core 2).
- Direct DC drain investigated (Nov 30 evening). Charger ADC while playing Spotify+DSEE: VBUS 5.1 V, IINLIM 2.6 A not hit (REG13 no DPM),
  VSYS 4.264 V > VBAT 4.204 V, ICHG 0 -> battery is not feeding the system. 43 min log (/root/batlog.csv, unit zm2-batlog, 1 line/min):
  gauge ITE 89.1 -> 88.9 (0.28 %/h), battery voltage flat 4210..4216 mV, same playing (20 min) and idle (24 min).
  The earlier 2.7 %/h did not reproduce. Likely post-charge relaxation read as drain by the voltage-model gauge (LC709204, no current
  sense), or a weak 500 mA port at the time. No fix needed; auto top-up stays as the safety net. Log left running for a longer sample.
- Stage width + depth (v37 engine, BUILT, NOT DEPLOYED): container v16/zm2-dsp.c, binary v37/zm2-dsp. widen= unchanged (side lift >300 Hz);
  new depth=0..100: 4 band-limited (250 Hz-5 kHz) early reflections per ear at 11-32 ms, -14..-21 dB, mostly cross-channel, plus up to
  -1.5 dB at 3 kHz on the mid only; overall gain trim so peaks stay in headroom. Direct sound untouched. Needs zm2ctl key 'depth' + UI slider.
  Only affects DSP-routed sources (Spotify/AirPlay/UPnP); the pure chain stays untouched by design.
- Opus reassessment (17:50): Roon, UPnP, HQPlayer, PGGB services are currently switched off by the owner (not a fault).
  Priority now: (1) bit-perfect self-test of the pure path, (2) FIFO + core 3 for RAAT/networkaudiod/pggb audio threads,
  (3) finish width/depth, (4) listening A/Bs, (5) leftover functional checks. batlog still running (unit zm2-batlog, RAM only).
- 3.7 Bit-perfect, Roon: VERIFIED (v37 zm2-tap.so, LD_PRELOAD read-only probe; needs dlopen fallback because RAAT loads libasound in a
  local scope, first version crash-looped RAATServer). Qobuz FLAC 96/24: RAAT opens hw:CARD=imxaudiocxd3778,DEV=0 (no plugins),
  S32_LE carrying exactly 24 bits (low 8 bits always 0), peak 0.88, no full-scale samples. Roon signal path all purple (lossless).
- 4.2 RT priority for Roon: NOT NEEDED. RAAT's DAC-writer thread already runs SCHED_RR 95 (above our engine's FIFO 40), 0 involuntary
  switches over a track. Note: DAC owner_pid (opening thread) != writer thread; never use owner_pid to pick a thread to boost.
  Tap removed from roonbridge drop-in (unloads at next Roon restart; it only reads). Roon left switched ON.
- Not checked yet: HQPlayer NAA (networkaudiod) and PGGB endpoint, same probe works (also handles mmap for NAA).
- v37 DEPLOYED (18:15): engine with stage depth (dsp.conf depth=0..100), UI 0.7.5 (Stage Width + Stage Depth sliders), zm2ctl accepts
  'dsp set depth'. Offline check at 176.4k: no NaN, peaks never above input at any width/depth, level -0.3..-0.8 dB with depth on.
  Previous binaries kept as zm2-dsp.v36, zm2-ui.v36, zm2ctl.v36. Slider release reloads the chain (short gap), same as widen always did.
- Card backup started 23:44 IST -> zm2-backup-20261130-2344.tgz (includes v36 watchers, v37 engine/UI).
- Stage width + depth REMOVED at the owner's request ("not good enough, won't use it"). Engine back to v36 binary (md5 e3138352...),
  UI 0.7.6 has no width/depth sliders, zm2ctl no longer accepts widen/depth, both keys removed from dsp.conf. Do not re-add unasked.
  The 23:44 card backup caught the v37 engine/UI mid-change; rerun zm2-backup for a backup matching the current state.
- Functional checks PASSED (the owner, Nov 30 late): jack replug, volume 20 on source switch, Spotify releases the DAC after pause
  (event-driven arbiter), cold boot with USB connected -> card system attempt 1, all zm2 services up, USB link up, FIFO engine,
  idle state off on cores 2-3, Direct DC kept. After boot Roon and AirPlay show disabled in the UI (his toggles), Spotify on.
- 3.7 Bit-perfect, PGGB: PASSES at the endpoint. pggb-audio-link opens hw:0,0 raw, S32_LE at 176.4k and 352.8k, all 32 bits used (PGGB's
  processed output), peaks ~0.45, 0 full-scale, no endpoint underruns logged. The owner heard noise for a while at 352.8k; peaks show the
  data reached the DAC as sent, so it came from PGGB-Live on the host (likely not keeping up). Suggest 176.4k if it repeats.
- HQPlayer NAA: not checked (the owner: not needed). Probe zm2-tap.so works for writei, writen, mmap_writei, mmap_begin/commit.
- Engine health panel in Sound tab (UI 0.7.7): reads /run/zm2/dsp-stats every 4 s while the tab is open (dropouts = out_xruns,
  clipped, input errors = cap_errs, DSEE slowest block, peak, buffer fill %). Last 'widener' wording removed.

## FINAL STATE (Dec 1 2026, ~00:30 IST) - start here
- Kernel v18 (#5) on boot_b, card system ZM2ROOT. Fallback boot-v18.img in this folder. Android slot a untouched and healthy.
  Recovery if Linux won't boot: power-cycle until Android -> adb reboot bootloader -> fastboot flash boot_b boot-v18.img ->
  fastboot set_active b -> fastboot reboot. (fastboot boot <img> does NOT RAM-boot on this bootloader.)
- Release: zm2-v38-final.tgz (zm2-ui 0.7.7 with engine health panel, zm2-dsp = v36 engine, zm2ctl, event-driven zm2-arbiter,
  fork-free zm2-audio-init, zm2-usb-nopal.service). Backup: zm2-backup-<date>.tgz, newest one in this folder.
- Sources at backup time: Spotify ON (DSEE), PGGB ON (pure, Wi-Fi only via zm2-usb-nopal), Roon/AirPlay/UPnP/HQPlayer OFF.
- Verified: Roon bit-perfect (24/96 Qobuz), PGGB passes untouched at 176.4/352.8k over Wi-Fi, DSEE path 0 dropouts at FIFO 40,
  jack replug, safe volume 20 on source switch, Spotify DAC hand-back, cold boot with USB.
- Diagnostic leftovers on the player: /root/zm2-old (old poll scripts, v36 copies, zm2-tap.so probe, battery log, pggb conf orig).
- Open, all optional: HQPlayer NAA bit-perfect check; listening A/Bs (Sony sound-effect flag, Lossy/Fun, battery vs Direct DC).
- Closed, do not revisit unasked: kernel isolation/NO_HZ_FULL, upsampler/DSD Remaster, stage width/depth (removed by request),
  metadata polling, Roon RT priority (RAAT already RR 95).
- UI 0.7.8 (Dec 1): text fonts rebuilt from LVGL's Montserrat-Medium with Latin-1, Latin Extended A/B, Cyrillic, general punctuation
  (curly quotes, dashes), euro, arrows (ui/fonts/zm2_font_*.c, lv_font_conv 1.5.2, same FontAwesome symbol set as LVGL's built-ins).
  Fallback chain via tiny_ttf (LV_USE_TINY_TTF + file support): DejaVu Sans (Greek, other symbols) -> WenQuanYi Zen Hei
  (apt fonts-wqy-zenhei, Chinese/Japanese/Korean). Indic scripts (e.g. Kannada) would need shaping (HarfBuzz) - not done.
- Player's DHCP address moved .97 -> .96 on Dec 1 boot. zm2-backup defaults to .97 (ZM2_HOST=<player-ip> ./zm2-backup).
- AirPlay: only one ZM2 is advertised on the LAN (dns-sd: one _airplay, one _raop, one device id). Second entry seen by
  the owner is likely a stale cache from the address change. avahi limited to wlan0.
- UI 0.7.9 (Dec 1): Settings > Display has a Time zone dropdown (20 zones, west to east). Sets /etc/localtime symlink + /etc/timezone,
  then tzset() so the status-bar clock changes at once. The clock was correct UTC but had no NTP: installed and enabled
  systemd-timesyncd (debian pool), now synchronized. Note for testing: after a UI restart, injected zm2-shot taps are ignored until
  one real touch; real touch is unaffected.
