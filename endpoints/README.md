# Streaming endpoints

Run on the player as root, only for the services you want. Each one downloads the vendor's own software
under the vendor's license; none of it is in this repository. Untested on a clean install.

| Script | Service | Source |
|---|---|---|
| `roon.sh` | Roon Bridge | Roon Labs installer |
| `spotify.sh` | Spotify Connect (Soloist) | Spotify's Soloist builds; needs your own API key from developer.spotify.com |
| `airplay.sh` | AirPlay 2 | shairport-sync + nqptp, built from source |
| `upnp.sh` | UPnP / OpenHome | Debian mpd + upmpdcli |
| `hqplayer-naa.sh` | HQPlayer NAA | Signalyst networkaudiod package |
| `pggb.sh` | PGGB-Audio-Link | Remastero release package |

Configs that make them play to the right ALSA alias (`zm2-spotify`, `zm2-airplay`, `zm2-upnp`) are in `system/etc`
and are applied by `zm2ctl dsp init`.
