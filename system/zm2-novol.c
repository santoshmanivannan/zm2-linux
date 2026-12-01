/* LD_PRELOAD for pggb-audio-link: it sets the DAC's "Master" to 0 dB (full) every
 * time it opens the device. On the ZM2 that is full volume. Make those calls no-ops
 * so the hardware volume stays where the user (and the 20-on-switch rule) put it. */
typedef struct _snd_mixer_elem snd_mixer_elem_t;
int snd_mixer_selem_set_playback_dB_all(snd_mixer_elem_t *e, long v, int dir) { (void)e; (void)v; (void)dir; return 0; }
int snd_mixer_selem_set_playback_switch_all(snd_mixer_elem_t *e, int v) { (void)e; (void)v; return 0; }
