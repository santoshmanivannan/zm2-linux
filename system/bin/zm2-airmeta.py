#!/usr/bin/env python3
"""zm2-airmeta: AirPlay now-playing (title/artist/album/cover) from shairport-sync's
metadata pipe. Writes /run/zm2/meta-airplay and /run/zm2/air-cover-<n>.jpg."""
import base64, glob, os, re, time

PIPE = "/tmp/shairport-sync-metadata"
META = "/run/zm2/meta-airplay"
ITEM = re.compile(r"<item><type>([0-9a-f]{8})</type><code>([0-9a-f]{8})</code><length>(\d+)</length>(?:\s*<data encoding=\"base64\">\s*([^<]*)</data>)?</item>", re.S)

def wr(p, s):
    with open(p + ".tmp", "w") as f: f.write(s)
    os.replace(p + ".tmp", p)

def main():
    os.makedirs("/run/zm2", exist_ok=True)
    m = {"title": "", "artist": "", "album": "", "cover": "", "playing": "0"}; n = 0
    while True:
        if not os.path.exists(PIPE): time.sleep(3); continue
        buf = ""
        with open(PIPE, "r", errors="replace") as f:
            for line in f:
                buf += line
                while True:
                    g = ITEM.search(buf)
                    if not g: break
                    buf = buf[g.end():]
                    typ, code = bytes.fromhex(g.group(1)).decode(), bytes.fromhex(g.group(2)).decode()
                    data = base64.b64decode(g.group(4)) if g.group(4) else b""
                    if typ == "core" and code in ("minm", "asar", "asal"):
                        m[{"minm": "title", "asar": "artist", "asal": "album"}[code]] = data.decode("utf-8", "replace").replace("\n", " ")
                    elif typ == "ssnc" and code == "PICT" and data[:3] == b"\xff\xd8\xff":
                        for old in glob.glob("/run/zm2/air-cover-*.jpg"): os.remove(old)
                        n += 1; path = f"/run/zm2/air-cover-{n}.jpg"
                        with open(path, "wb") as c: c.write(data)
                        m["cover"] = "file://" + path
                    elif typ == "ssnc" and code in ("pbeg", "prsm"): m["playing"] = "1"
                    elif typ == "ssnc" and code in ("pend", "pfls", "paus"): m["playing"] = "0"
                    elif typ == "ssnc" and code == "mden":   # end of a metadata bundle
                        pass
                    else:
                        continue
                    wr(META, "".join(f"{k}={v}\n" for k, v in m.items()))
                if len(buf) > 4 << 20: buf = ""
        time.sleep(1)

if __name__ == "__main__":
    main()
