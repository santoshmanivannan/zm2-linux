#!/usr/bin/env python3
"""zm2-web: browser control for zm2-linux. Off by default (zm2ctl web on|off|pin).

Runs on the non-audio CPU cores at the lowest priority. Every action goes through a fixed whitelist and
is run with an argument list (never a shell). A browser is paired once with a PIN shown on the player;
it then holds a random token in an HttpOnly cookie. POSTs also need an X-ZM2 header, which a page on
another site cannot send, so other sites can't drive the player through your browser.
"""
import hashlib, hmac, http.server, json, os, re, secrets, subprocess, threading, time, urllib.parse

PORT = int(os.environ.get("ZM2_WEB_PORT", "80"))
CTL = "/usr/local/lib/zm2/zm2ctl"
UI_CMD = "/run/zm2/ui-cmd"
WEB = os.path.dirname(os.path.abspath(__file__))
PIN_FILE, TOKENS = "/etc/zm2/web-pin", "/var/lib/zm2/web-tokens"
COVER = "/tmp/zm2-cover.jpg"
SOURCES = ("spotify", "airplay", "upnp")
SERVICES = ("roon", "spotify", "airplay", "upnp", "hqplayer", "pggb")

def rd(p, d=""):
    try:
        with open(p, encoding="utf-8", errors="replace") as f: return f.read()
    except OSError: return d

def kv(text):
    out = {}
    for l in text.splitlines():
        if "=" in l: k, v = l.split("=", 1); out[k.strip()] = v.strip()
    return out

def run(args, timeout=30):
    try:
        r = subprocess.run(args, capture_output=True, text=True, timeout=timeout)
        return r.returncode, (r.stdout + r.stderr).strip()
    except Exception as e: return 1, str(e)

def ui(cmd):
    try:
        fd = os.open(UI_CMD, os.O_WRONLY | os.O_NONBLOCK); os.write(fd, (cmd + "\n").encode()); os.close(fd); return True
    except OSError: return False

# ---------- auth ----------
def tok_hash(t): return hashlib.sha256(t.encode()).hexdigest()
def tokens(): return set(rd(TOKENS).split())
def add_token():
    t = secrets.token_urlsafe(32); os.makedirs(os.path.dirname(TOKENS), exist_ok=True)
    fd = os.open(TOKENS, os.O_WRONLY | os.O_CREAT | os.O_APPEND, 0o600); os.write(fd, (tok_hash(t) + "\n").encode()); os.close(fd)
    return t
FAILS = {"n": 0, "until": 0.0}; LOCK = threading.Lock()

# ---------- state ----------
_svc = {"t": 0, "v": []}
def services():
    if time.time() - _svc["t"] > 8:
        rc, out = run([CTL, "service", "list"], 15)
        v = []
        for l in out.splitlines():
            p = l.split("\t")
            if len(p) >= 3 and p[0] in SERVICES: v.append({"name": p[0], "enabled": p[1] == "enabled", "active": p[2] == "active"})
        _svc.update(t=time.time(), v=v)
    return _svc["v"]

def fmt_text(n):
    try: r = int(n.get("rate", "0"))
    except ValueError: r = 0
    if n.get("open", "0") == "0" or not r: return ""
    f = n.get("fmt", "")
    m = re.match(r"DSD_U(8|16|32)", f)
    if m: return "DSD%d" % (r * int(m.group(1)) // 44100)
    bits = "16" if f.startswith("S16") else "24" if f.startswith("S24") else "32"
    return ("%g kHz" % (r / 1000)) + " / " + bits + " bit"

def path_chip(n, dspst):
    if n.get("open", "0") == "0": return "IDLE"
    if n.get("dsp") == "1":
        ds = dspst.get("dsee_active") == "1"
        return ("DSEE + REMASTER" if ds else "DSP + REMASTER") if n.get("open") == "2" else ("DSEE ULTIMATE" if ds else "DSP")
    if n.get("open") == "2": return "DSD REMASTER"
    if n.get("source") == "AirPlay": return "DIRECT"
    return "NATIVE DSD" if n.get("fmt", "").startswith("DSD") else "BIT-PERFECT"

PS = "/var/lib/zm2/pure"
def sony(conf, dspst):
    pure = os.path.isdir(PS)
    if pure:   # Pure Play is on: show the settings it will put back
        for k in ("dsee", "output", "dcpl", "dynnorm", "vinyl"):
            v = rd(os.path.join(PS, k)).strip()
            if v and v != "-": conf[k] = v
            elif v == "-": conf.pop(k, None)
    return {"pure": pure, "dsee": conf.get("dsee", "1") == "1", "dcpl": conf.get("dcpl", "off"), "dynnorm": conf.get("dynnorm", "0") == "1",
            "vinyl": conf.get("vinyl", "off"), "dsd": conf.get("output", "dev0") == "dev3",
            "running": dspst.get("state") == "running", "dsee_active": dspst.get("dsee_active") == "1",
            "effects": "" if dspst.get("effects", "-") == "-" else dspst.get("effects", ""),
            "input": dspst.get("input", ""), "outdev": dspst.get("output", ""), "stats": kv(rd("/run/zm2/dsp-stats").replace(" ", "\n"))}

def state():
    try: os.utime("/run/zm2/web-active", None)
    except OSError: open("/run/zm2/web-active", "w").close()
    n = kv(rd("/run/zm2/now")); conf = kv(rd("/etc/zm2/dsp.conf")); dspst = kv(rd("/run/zm2/dsp")); routes = kv(rd("/etc/zm2/routes"))
    def num(k, d=0):
        try: return int(n.get(k, d))
        except ValueError: return d
    return {
        "now": {"source": n.get("source", ""), "playing": n.get("playing") == "1", "title": n.get("title", ""), "artist": n.get("artist", ""),
                "album": n.get("album", ""), "cover": num("cover_seq") if os.path.exists(COVER) else None, "format": fmt_text(n),
                "chip": path_chip(n, dspst), "vol": num("vol"), "limit": num("limit", 120)},
        "device": {"jack": n.get("jack", ""), "battery": num("battery"), "online": n.get("online") == "1", "batst": n.get("batst", "").replace("_", " "),
                   "ip": n.get("ip", ""), "ssid": n.get("ssid", ""), "power": (rd("/etc/zm2/power_mode").strip() or "care"),
                   "led": (rd("/etc/zm2/led").strip() or "auto"), "gain": rd("/etc/zm2/high_gain").strip() == "1",
                   "usbdac": rd("/etc/zm2/usb_dac").strip() == "on"},
        "services": services(),
        "dsp": sony(conf, dspst),
        "spotify_key": bool(re.search(r"^SOLOIST_API_KEY=.+", rd("/etc/soloist/env"), re.M)),
        "hotspot": hotspot(),
    }

_hs = {"t": 0, "v": {}}
def hotspot():
    if time.time() - _hs["t"] > 4:
        c = kv(rd("/etc/zm2/hotspot.conf"))
        _hs.update(t=time.time(), v={"mode": rd("/etc/zm2/hotspot").strip() or "off", "active": run(["systemctl", "is-active", "-q", "zm2-hostapd"], 5)[0] == 0,
                                     "ssid": c.get("ssid", ""), "psk": c.get("psk", "")})
    return _hs["v"]

# ---------- actions (whitelist) ----------
JOBS = {}
def bg(name, args, timeout=900):
    def w():
        JOBS[name] = {"running": True, "out": ""}; rc, out = run(args, timeout); JOBS[name] = {"running": False, "rc": rc, "out": out[-400:]}; _svc["t"] = 0; _hs["t"] = 0
    threading.Thread(target=w, daemon=True).start(); return {"ok": True, "job": name}

def act(a, v):
    v = v if isinstance(v, dict) else {"v": v}
    x = v.get("v")
    if a in ("toggle", "next", "prev"): return {"ok": ui(a)}
    if a in ("vol", "limit"):
        try: n = int(x)
        except (TypeError, ValueError): return {"ok": False, "err": "bad value"}
        lo = 0 if a == "vol" else 20
        if not lo <= n <= 120: return {"ok": False, "err": "out of range"}
        return {"ok": ui("%s %d" % (a, n))}
    if a == "service":
        name, on = v.get("name"), v.get("on")
        if name not in SERVICES or not isinstance(on, bool): return {"ok": False, "err": "bad service"}
        return bg("service-" + name, [CTL, "service", "on" if on else "off", name])
    if a == "power" and x in ("battery", "care", "directdc"): rc, o = run([CTL, "power", "set", x]); return {"ok": rc == 0}
    if a == "led" and x in ("auto", "off"): rc, o = run([CTL, "led", "set", x]); return {"ok": rc == 0}
    if a == "dsp":
        k = v.get("key"); ok = {"dsee": ("0", "1"), "output": ("dev0", "dev3"), "dynnorm": ("0", "1"),
            "dcpl": ("off", "a_low", "a_std", "a_high", "b_low", "b_std", "b_high"), "vinyl": ("off", "standard", "arm", "turntable", "surface")}
        if os.path.isdir(PS): return {"ok": False, "err": "Pure Play is on"}
        if k in ok and str(x) in ok[k]: rc, o = run([CTL, "dsp", "set", k, str(x)]); return {"ok": rc == 0}
        return {"ok": False, "err": "bad setting"}
    if a == "pure" and x in ("on", "off"):
        if x == "off": return bg("pure", [CTL, "pure", "off"], 60)
        keep = {"Roon": "roon", "Spotify": "spotify", "AirPlay": "airplay", "UPnP": "upnp", "HQPlayer": "hqplayer", "PGGB": "pggb"}
        n = kv(rd("/run/zm2/now")); src = keep.get(n.get("source", ""), "") if n.get("open", "0") != "0" else ""
        return bg("pure", [CTL, "pure", "on"] + ([src] if src else []), 60)
    if a == "gain" and x in ("on", "off"): rc, o = run([CTL, "gain", "set", x]); return {"ok": rc == 0}
    if a == "usbdac" and x in ("on", "off"): return bg("usbdac", [CTL, "usbdac", x], 30)
    if a == "hotspot" and x in ("on", "off"): return bg("hotspot", [CTL, "hotspot", "set", x], 60)
    if a == "hotspot_password" and isinstance(x, str) and 8 <= len(x) <= 63 and x.isprintable():
        rc, o = run([CTL, "hotspot", "password", x], 60); return {"ok": rc == 0, "err": o.strip()[-120:] if rc else ""}
    if a == "wifi_scan": return bg("wifi_scan", [CTL, "wifi", "scan"], 30)
    if a == "wifi_connect" and isinstance(v.get("ssid"), str) and 0 < len(v["ssid"]) <= 32:
        pw = v.get("password") or ""
        if not isinstance(pw, str) or (pw and not 8 <= len(pw) <= 63): return {"ok": False, "err": "password must be 8 to 63 characters"}
        return bg("wifi_connect", [CTL, "wifi", "connect", v["ssid"]] + ([pw] if pw else []), 60)
    if a == "spotify_key" and isinstance(x, str) and re.fullmatch(r"[A-Za-z0-9_\-]{8,128}", x):
        env = rd("/etc/soloist/env", 'SOLOIST_API_KEY=\nSOLOIST_NAME="ZM2"\n')
        env = re.sub(r"^SOLOIST_API_KEY=.*$", "SOLOIST_API_KEY=" + x, env, flags=re.M) if re.search(r"^SOLOIST_API_KEY=", env, re.M) else "SOLOIST_API_KEY=%s\n%s" % (x, env)
        os.makedirs("/etc/soloist", exist_ok=True); fd = os.open("/etc/soloist/env.t", os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
        os.write(fd, env.encode()); os.close(fd); os.replace("/etc/soloist/env.t", "/etc/soloist/env")
        if run(["systemctl", "is-enabled", "soloist"])[0] == 0: run(["systemctl", "restart", "soloist"])
        return {"ok": True}
    if a == "system" and x in ("reboot", "android", "poweroff"):
        cmd = {"reboot": "systemctl reboot", "poweroff": "systemctl poweroff",
               "android": "/usr/local/lib/zm2/zm2-slot $(/usr/local/lib/zm2/zm2-part misc) active a && systemctl reboot"}[x]
        subprocess.Popen(["/bin/sh", "-c", "sleep 1; " + cmd]); return {"ok": True}
    return {"ok": False, "err": "not allowed"}

# ---------- http ----------
class H(http.server.BaseHTTPRequestHandler):
    server_version = "zm2-web"; sys_version = ""
    def log_message(self, *a): pass
    def send(self, code, body=b"", ctype="application/json", extra=()):
        if isinstance(body, (dict, list)): body = json.dumps(body).encode()
        elif isinstance(body, str): body = body.encode()
        self.send_response(code); self.send_header("Content-Type", ctype); self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store"); self.send_header("X-Frame-Options", "DENY"); self.send_header("Referrer-Policy", "no-referrer")
        self.send_header("Content-Security-Policy", "default-src 'self'; img-src 'self' data:; style-src 'self' 'unsafe-inline'; script-src 'self' 'unsafe-inline'; frame-ancestors 'none'")
        for k, v in extra: self.send_header(k, v)
        self.end_headers(); self.wfile.write(body)
    def authed(self):
        c = self.headers.get("Cookie", ""); m = re.search(r"(?:^|;\s*)zm2=([\w\-]+)", c)
        return bool(m) and tok_hash(m.group(1)) in tokens()
    def body(self):
        n = int(self.headers.get("Content-Length", "0") or 0)
        if n > 4096: return None
        try: return json.loads(self.rfile.read(n) or b"{}")
        except ValueError: return None
    def do_GET(self):
        p = urllib.parse.urlparse(self.path).path
        if p in ("/", "/index.html"): return self.send(200, rd(os.path.join(WEB, "index.html")), "text/html; charset=utf-8")
        if p == "/api/auth": return self.send(200, {"authed": self.authed()})
        if not self.authed(): return self.send(401, {"err": "login"})
        if p == "/api/state": return self.send(200, state())
        if p == "/api/jobs": return self.send(200, JOBS)
        if p == "/api/wifi":
            rc, out = run([CTL, "wifi", "scan"], 20)
            nets = [{"signal": int(a), "secure": b == "1", "ssid": c} for a, b, c in (l.split("\t", 2) for l in out.splitlines() if l.count("\t") >= 2)]
            return self.send(200, nets[:30])
        if p == "/api/cover":
            try:
                with open(COVER, "rb") as f: return self.send(200, f.read(), "image/jpeg")
            except OSError: return self.send(404, {"err": "no cover"})
        self.send(404, {"err": "not found"})
    def do_POST(self):
        p = urllib.parse.urlparse(self.path).path
        if self.headers.get("X-ZM2") != "1": return self.send(403, {"err": "forbidden"})
        b = self.body()
        if b is None: return self.send(400, {"err": "bad request"})
        if p == "/api/login":
            with LOCK:
                if time.time() < FAILS["until"]: return self.send(429, {"err": "too many tries, wait a minute"})
                pin = rd(PIN_FILE).strip()
                if pin and isinstance(b.get("pin"), str) and hmac.compare_digest(b["pin"].strip(), pin):
                    FAILS.update(n=0, until=0); t = add_token()
                    return self.send(200, {"ok": True}, extra=[("Set-Cookie", "zm2=%s; Max-Age=31536000; Path=/; HttpOnly; SameSite=Strict" % t)])
                FAILS["n"] += 1
                if FAILS["n"] >= 5: FAILS.update(n=0, until=time.time() + 60)
                time.sleep(1); return self.send(401, {"err": "wrong PIN"})
        if not self.authed(): return self.send(401, {"err": "login"})
        if p == "/api/do": return self.send(200, act(b.get("a"), b.get("v")))
        self.send(404, {"err": "not found"})

class S(http.server.ThreadingHTTPServer):
    daemon_threads = True; allow_reuse_address = True

if __name__ == "__main__":
    S(("0.0.0.0", PORT), H).serve_forever()
