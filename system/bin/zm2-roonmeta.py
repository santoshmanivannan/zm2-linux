#!/usr/bin/env python3
"""zm2-roonmeta: now-playing title/artist/album/cover from Roon for the ZM2 screen.
Roon Bridge itself carries no metadata, so this is a small Roon extension.
Approve it once in Roon > Settings > Extensions ("ZM2 Now Playing").
Writes /run/zm2/meta-roon (key=value) and /run/zm2/roon-cover-<key>.jpg.
Which zone is ours is learned automatically: the zone that is playing while
RAATServer has the ZM2's DAC open. Saved to /etc/zm2/roon_output."""
import glob, os, threading, time, requests
from roonapi import RoonApi, RoonDiscovery

TOKEN = "/var/lib/zm2/roon_token"
OUTF = "/etc/zm2/roon_output"
META = "/run/zm2/meta-roon"
APP = {"extension_id": "zm2.nowplaying", "display_name": "ZM2 Now Playing",
       "display_version": "1.0", "publisher": "ZM2 Linux", "email": "none@example.invalid"}

def rd(p, d=""):
    try:
        with open(p) as f: return f.read().strip()
    except OSError: return d

def wr(p, s):
    t = p + ".tmp"
    with open(t, "w") as f: f.write(s)
    os.replace(t, p)

def raat_has_dac():
    for st in glob.glob("/proc/asound/card0/pcm*p/sub0/status"):
        s = rd(st)
        if "RUNNING" in s and "owner_pid" in s:
            pid = s.split("owner_pid")[1].split(":")[1].split()[0]
            if "RAAT" in rd(f"/proc/{pid}/comm"): return True
    return False

CMD = "/run/zm2/roon-cmd"
def controls(api):
    """Hardware buttons: the UI writes play/pause/next/previous into a fifo."""
    if not os.path.exists(CMD): os.mkfifo(CMD, 0o600)
    while True:
        with open(CMD) as f:
            for c in f:
                c = c.strip(); oid = rd(OUTF)
                if oid and c in ("playpause", "next", "previous", "play", "pause", "stop"):
                    try: api.playback_control(oid, c)
                    except Exception: pass

def main():
    os.makedirs("/run/zm2", exist_ok=True); os.makedirs("/var/lib/zm2", exist_ok=True)
    while True:
        try:
            host, port = RoonDiscovery(None).first()
            api = RoonApi(APP, rd(TOKEN) or None, host, port, blocking_init=True)
            if api.token: wr(TOKEN, api.token)
            break
        except Exception:
            time.sleep(15)
    out_id = rd(OUTF); last = None
    threading.Thread(target=controls, args=(api,), daemon=True).start()
    while True:
        try:
            zones = api.zones
            if raat_has_dac():   # learn our zone: the only one playing while our DAC is in use by Roon
                playing = [z for z in zones.values() if z.get("state") == "playing"]
                if len(playing) == 1:
                    oid = playing[0]["outputs"][0]["output_id"]
                    if oid != out_id: out_id = oid; wr(OUTF, oid)
            zone = next((z for z in zones.values() if any(o["output_id"] == out_id for o in z.get("outputs", []))), None)
            np = (zone or {}).get("now_playing") or {}
            three = np.get("three_line") or {}
            key = np.get("image_key") or ""
            cover = f"/run/zm2/roon-cover-{key[:24]}.jpg" if key else ""
            if key and not os.path.exists(cover):
                for old in glob.glob("/run/zm2/roon-cover-*.jpg"): os.remove(old)
                url = api.get_image(key, scale="fit", width=600, height=600)
                r = requests.get(url + "&format=image/jpeg", timeout=8)
                if r.ok:
                    with open(cover + ".part", "wb") as f: f.write(r.content)
                    os.replace(cover + ".part", cover)
            state = (zone or {}).get("state", "stopped")
            m = (f"title={three.get('line1','')}\nartist={three.get('line2','')}\nalbum={three.get('line3','')}\n"
                 f"cover={'file://' + cover if key else ''}\nplaying={1 if state == 'playing' else 0}\n")
            if m != last: wr(META, m); last = m
        except Exception:
            pass
        time.sleep(2)

if __name__ == "__main__":
    main()
