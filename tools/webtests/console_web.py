"""Drives NSA's web API on a console and answers its questions: the reversible checks of the web catch-up."""
import json, sys, time, urllib.request, urllib.parse

HOST = sys.argv[1]
PIN = urllib.request.urlopen(f"ftp://{HOST}:5021/nsa/web-pin.txt", timeout=10).read().decode().strip()
BASE = f"http://{HOST}:8080/api/"
results = []

def call(method, path, params=None, body=None, timeout=60):
    url = BASE + path + ("?" + urllib.parse.urlencode(params) if params else "")
    req = urllib.request.Request(url, data=body.encode() if isinstance(body, str) else body, method=method, headers={"X-Pin": PIN})
    try:
        with urllib.request.urlopen(req, timeout=timeout) as r:
            return r.status, json.loads(r.read() or b"{}")
    except urllib.error.HTTPError as e:
        try:
            return e.code, json.loads(e.read() or b"{}")
        except Exception:
            return e.code, {}

def prompt(wait=8):
    end = time.time() + wait
    while time.time() < end:
        _, j = call("GET", "prompt")
        if j.get("prompt"):
            return j["prompt"]
        time.sleep(0.5)
    return None

def answer(p, option):
    return call("POST", "prompt/answer", {"id": p["id"], "option": option})

def check(name, ok, detail=""):
    results.append((name, ok))
    print(("ok   " if ok else "FAIL ") + name + ("" if ok else f"  {detail}"), flush=True)

def asks_and_no(name, method, path, params=None, body=None):
    """The console asks: the last option (No) is pressed. Anything that follows (an error) is dismissed."""
    st, j = call(method, path, params, body)
    p = prompt()
    ok = st == 200 and p is not None
    check(name + ": asks on the console", ok, (st, j, p))
    if p:
        print("      question:", p["title"], "|", p["text"][:110].replace("\n", " "), "|", p["options"])
        answer(p, len(p["options"]) - 1)
        time.sleep(1)
        q = prompt(2)
        if q and q["id"] != p["id"]:
            print("      then:", q["title"], "|", q["text"][:100].replace("\n", " "))
            answer(q, len(q["options"]) - 1)
    return p

def clear():
    p = prompt(1)
    while p:
        print("      (dismissing a question left on screen:", p["title"], "|", p["text"][:60].replace("\n", " "), ")")
        answer(p, len(p["options"]) - 1)
        time.sleep(1)
        p = prompt(1)

clear()

# Remapping: a game's own (a title that does not exist), saved, read back, deleted. The global one is not touched.
FAKE = "000400000FFFFE00"
cfg = {"keys": [{"press": 1, "get": 2, "turbo": 10}, {"press": 0x4000, "get": 1, "turbo": 0}], "touch": [{"press": 4, "x": 160, "y": 120}],
       "boxes": [{"get": 8, "x": 0, "y": 0, "w": 50, "h": 50}], "sticks": [{"press": 0x200, "x": -78, "y": 0}], "deadzone": 31, "cdeadzone": 16, "stick": 3}
st, j = call("POST", "remap/save", {"id": FAKE}, json.dumps(cfg))
check("remap: game saved", st == 200 and j.get("ok"), (st, j))
st, j = call("GET", "remap")
g = [x for x in j.get("games", []) if x["id"] == FAKE]
check("remap: read back the same", bool(g) and g[0]["config"] == cfg, g)
st, j = call("POST", "remap/save", {"id": FAKE}, json.dumps({"sticks": [{"press": 0x4000, "x": 0, "y": 0}]}))
check("remap: ZL moving the stick refused", st == 400, (st, j))
st, j = call("POST", "remap/delete", {"id": FAKE})
check("remap: game deleted", st == 200 and not [x for x in call("GET", "remap")[1].get("games", []) if x["id"] == FAKE], (st, j))

# Settings: the animated background changed and put back.
st, s0 = call("GET", "settings")
other = 0 if s0["backdrop"] != 0 else 1
st, s1 = call("POST", "settings", {"backdrop": other})
st, s2 = call("POST", "settings", {"backdrop": s0["backdrop"]})
check("settings: backdrop changed and back", s1.get("backdrop") == other and s2.get("backdrop") == s0["backdrop"], (s0.get("backdrop"), s1.get("backdrop"), s2.get("backdrop")))
st, j = call("POST", "settings", {"ftpPort": 1234})
check("settings: bad FTP port refused", st == 400, (st, j))

# Brightness: a custom range not saved, then the console's own levels again (as it was: not custom).
st, b0 = call("GET", "brightness")
if b0.get("supported") and not b0.get("custom"):
    st, b1 = call("POST", "brightness/set", {"custom": 1, "lowest": b0["lowest"], "highest": b0["highest"], "save": 0})
    time.sleep(1)
    st, b2 = call("POST", "brightness/set", {"custom": 0})
    check("brightness: custom range, then the console's own", b1.get("custom") is True and b2.get("custom") is False, (b1, b2))
else:
    print("      brightness: skipped (custom on, or not supported):", b0)

# Time zone: Madrid by name, then the country's again; the clock from the Internet.
st, d0 = call("GET", "datetime")
st, d1 = call("POST", "datetime/zone", {"id": d0.get("zoneAuto") or "madrid"})
st, d2 = call("POST", "datetime/zone", {"id": d0.get("zone", "")})
check("datetime: zone set and back", d1.get("zone") == (d0.get("zoneAuto") or "madrid") and d2.get("zone") == d0.get("zone"), (d1.get("zone"), d2.get("zone")))
st, j = call("POST", "datetime/zone", {"id": "atlantis"})
check("datetime: unknown zone refused", st == 400, (st, j))
st, j = call("POST", "datetime/sync", timeout=60)
check("datetime: clock set from the Internet", st == 200 and j.get("ok"), (st, j))
if st == 200:
    print("      the clock moved", j.get("changedBy"), "ms")

# Wi-Fi: a copy of connection 1, then deleted through the console's question (Yes).
st, w0 = call("GET", "wifi")
before = {b["file"] for b in w0.get("backups", [])}
st, w1 = call("POST", "wifi/backup", {"slot": 0})
new = [b for b in w1.get("backups", []) if b["file"] not in before]
check("wifi: copy made", st == 200 and len(new) == 1, (st, w1.get("error")))
if new:
    call("POST", "wifi/delete-backup", {"file": new[0]["file"]})
    p = prompt()
    check("wifi: deleting the copy asks", p is not None, p)
    if p:
        print("      question:", p["title"], "|", p["text"][:90], "|", p["options"])
        answer(p, 0)
        time.sleep(1.5)
        clear()
    st, w2 = call("GET", "wifi")
    check("wifi: copy gone", {b["file"] for b in w2.get("backups", [])} == before, w2.get("backups"))
st, j = call("POST", "wifi/restore", {"file": "nope.bin", "slot": 1})
check("wifi: restoring an unknown copy refused", st == 400, (st, j))

# Questions answered No: nothing changes.
st, t = call("GET", "titles")
game = [x for x in t["titles"] if x["media"] == "sd" and x["kind"] == "game"][0]
asks_and_no("titles: delete two marked", "POST", "titles/delete", None, "\n".join(x["id"] + " " + x["media"] for x in [y for y in t["titles"] if y["media"] == "sd" and y["kind"] == "game"][:2]))
asks_and_no("title: export the secure value", "POST", "title/action", {"id": game["id"], "media": game["media"], "action": "sv-export"})
asks_and_no("ticket: delete", "POST", "ticket/delete", {"id": game["id"]})
asks_and_no("tickets: unused", "POST", "tickets/unused")
asks_and_no("utilities: restart", "POST", "utilities/restart")
asks_and_no("file: run a .3dsx", "POST", "file/action", {"path": "/3ds/NSA/NSA.3dsx", "action": "run"}) if False else None
st, srcs = call("GET", "store/sources")
udb = srcs["stores"][0]
cache = urllib.request.urlopen(urllib.request.Request(BASE + "file?" + urllib.parse.urlencode({"path": udb["cache"]}), headers={"X-Pin": PIN}), timeout=120).read()
apps = json.loads(cache)["apps"]
app = [a for a in apps if a.get("du")][0]
raw = urllib.request.urlopen(urllib.request.Request(BASE + "store/icon?" + urllib.parse.urlencode({"source": "", "slug": app["s"]}), headers={"X-Pin": PIN}), timeout=30).read()
check("store: an icon (48x48x4 bytes)", len(raw) == 9216, len(raw))
asks_and_no("store: download a .3dsx", "POST", "store/install", {"source": "", "slug": app["s"], "what": "3dsx"})
clear()

print()
print(sum(1 for _, ok in results if ok), "of", len(results), "passed")
