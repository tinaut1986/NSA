"""NSA's web API on a console with the questions answered Yes, on test data only; everything made is deleted again.

usage: python console_yes.py HOST [path/to/NSA.cia]   (the CIA: install it from the SD card through the page, last)
"""
import io, json, math, struct, sys, time, urllib.request, urllib.parse, zipfile

HOST = sys.argv[1]
CIA = sys.argv[2] if len(sys.argv) > 2 else None
PIN = urllib.request.urlopen(f"ftp://{HOST}:5021/nsa/web-pin.txt", timeout=10).read().decode().strip()
BASE = f"http://{HOST}:8080/api/"
results = []


def call(method, path, params=None, body=None, timeout=60, raw=False):
    url = BASE + path + ("?" + urllib.parse.urlencode(params) if params else "")
    req = urllib.request.Request(url, data=body.encode() if isinstance(body, str) else body, method=method, headers={"X-Pin": PIN})
    try:
        with urllib.request.urlopen(req, timeout=timeout) as r:
            data = r.read()
            return r.status, data if raw else json.loads(data or b"{}")
    except urllib.error.HTTPError as e:
        data = e.read()
        try:
            return e.code, data if raw else json.loads(data or b"{}")
        except Exception:
            return e.code, {}


def check(name, ok, detail=""):
    results.append((name, ok))
    print(("ok   " if ok else "FAIL ") + name + ("" if ok else f"  {detail}"), flush=True)


def prompt(wait=10):
    end = time.time() + wait
    while time.time() < end:
        _, j = call("GET", "prompt")
        if j.get("prompt"):
            return j["prompt"]
        time.sleep(0.5)
    return None


def answer(p, option):
    return call("POST", "prompt/answer", {"id": p["id"], "option": option})


def dismiss(wait=2):
    """Questions or notices left on screen (Success, an error): the last button."""
    p = prompt(wait)
    shown = []
    while p:
        shown.append(p["title"] + ": " + p["text"][:120].replace("\n", " "))
        answer(p, len(p["options"]) - 1)
        time.sleep(1)
        p = prompt(1.5)
    return shown


def yes(name, method, path, params=None, body=None, wait_after=3):
    """Asks on the console; the first button (Yes / Delete / OK) is pressed. Returns what showed after."""
    st, j = call(method, path, params, body)
    p = prompt()
    if st != 200 or p is None:
        check(name + ": asks", False, (st, j, p))
        return None
    print("      asked:", p["title"], "|", p["text"][:110].replace("\n", " "), "|", p["options"])
    answer(p, 0)
    time.sleep(wait_after)
    return p


def listing(path):
    st, j = call("GET", "list", {"path": path})
    return {f["name"]: f for f in j.get("files", [])} if st == 200 else {}


def delete(path):
    return call("DELETE", "file", {"path": path})[0] == 200


def wait_for(fn, seconds):
    end = time.time() + seconds
    while time.time() < end:
        v = fn()
        if v:
            return v
        time.sleep(1)
    return None


dismiss(1)
st, t = call("GET", "titles")
sd_games = [x for x in t["titles"] if x["media"] == "sd" and x["kind"] == "game" and x["id"] != "000400000FB1A000"]
small = min(sd_games, key=lambda x: x["size"])
print("      the smallest SD game:", small["id"], small["size"], "bytes")

# ---- Wi-Fi: a copy of connection 1 written into an empty one, that one deleted, the copy deleted ----
st, w0 = call("GET", "wifi")
empty = [s["index"] for s in w0["slots"] if s["empty"]]
first = [s for s in w0["slots"] if not s["empty"]]
if empty and first:
    slot, src = empty[-1], first[0]
    before = {b["file"] for b in w0["backups"]}
    st, w1 = call("POST", "wifi/backup", {"slot": src["index"]})
    new = [b for b in w1.get("backups", []) if b["file"] not in before]
    check("wifi: copy made", len(new) == 1, w1)
    if new:
        yes("wifi: write the copy into an empty connection", "POST", "wifi/restore", {"file": new[0]["file"], "slot": slot})
        print("      then:", dismiss())
        st, w2 = call("GET", "wifi")
        s2 = w2["slots"][slot]
        check("wifi: the connection is there (Yes)", not s2["empty"] and s2["name"] == src["name"], s2)
        yes("wifi: delete that connection (new on the page)", "POST", "wifi/remove", {"slot": slot})
        print("      then:", dismiss())
        st, w3 = call("GET", "wifi")
        check("wifi: deleted (Yes)", w3["slots"][slot]["empty"], w3["slots"][slot])
        check("wifi: the first connection untouched", w3["slots"][src["index"]] == src, (w3["slots"][src["index"]], src))
        yes("wifi: delete the copy", "POST", "wifi/delete-backup", {"file": new[0]["file"]})
        print("      then:", dismiss())
        st, w4 = call("GET", "wifi")
        check("wifi: copy gone", {b["file"] for b in w4["backups"]} == before, w4["backups"])
else:
    print("      wifi: skipped (no empty connection or none set)", w0["slots"])

# ---- a title's tools: icon, ExeFS, CIA (Yes), each new file checked and deleted ----
smdh0 = listing("/nsa/smdh")
yes("title: extract the icon", "POST", "title/action", {"id": small["id"], "media": "sd", "action": "extract-icon"})
print("      then:", dismiss())
smdh1 = listing("/nsa/smdh")
made = [n for n in smdh1 if n not in smdh0]
check("title: icon extracted (.smdh, 0x36C0 bytes)", len(made) == 1 and smdh1[made[0]]["size"] == 0x36C0, made)
for n in made:
    delete("/nsa/smdh/" + n)
if not smdh0 and made:
    delete("/nsa/smdh")

exefs0 = listing("/nsa/exefs")
yes("title: extract the ExeFS", "POST", "title/action", {"id": small["id"], "media": "sd", "action": "extract-exefs"}, wait_after=2)
done = wait_for(lambda: [n for n in listing("/nsa/exefs") if n not in exefs0], 60)
time.sleep(3)
print("      then:", dismiss(5))
if done:
    inside = listing("/nsa/exefs/" + done[0])
    check("title: ExeFS extracted (code, icon...)", len(inside) >= 2, inside.keys())
    print("      files:", {k: v["size"] for k, v in inside.items()})
    delete("/nsa/exefs/" + done[0])
else:
    check("title: ExeFS extracted", False, "nothing new in /nsa/exefs")

cias0 = listing("/nsa/cias")
yes("title: export as CIA", "POST", "title/action", {"id": small["id"], "media": "sd", "action": "export-cia"}, wait_after=2)
cia = wait_for(lambda: [n for n in listing("/nsa/cias") if n not in cias0], 30)
if cia:
    # Finished when the size stops growing and the console shows the end.
    last = -1
    for _ in range(240):
        size = listing("/nsa/cias").get(cia[0], {}).get("size", 0)
        if size == last:
            break
        last = size
        time.sleep(2)
    print("      then:", dismiss(5))
    st, head = call("GET", "file", {"path": "/nsa/cias/" + cia[0]}, raw=True, timeout=120) if last < 64 * 1024 * 1024 else (0, b"")
    ok = last > 0x2020 and (not head or struct.unpack_from("<I", head, 0)[0] == 0x2020)
    check("title: CIA exported (" + cia[0] + ", " + str(last) + " bytes, header 0x2020)", ok, (last, head[:8]))
    delete("/nsa/cias/" + cia[0])
else:
    check("title: CIA exported", False, "nothing new in /nsa/cias")
    print("      then:", dismiss(3))

# ---- a save backed up now (Yes), the new backup deleted ----
def all_saves():
    out = {}
    for d, info in listing("/nsa/saves").items():
        if info["dir"]:
            for n in listing("/nsa/saves/" + d):
                out["/nsa/saves/" + d + "/" + n] = True
    return out

saves0 = all_saves()
st, j = call("POST", "save/action", {"id": small["id"], "media": "sd", "kind": "save", "action": "backup"})
p = prompt(8)
if p:
    print("      asked:", p["title"], "|", p["text"][:110].replace("\n", " "), "|", p["options"])
    answer(p, 0)
time.sleep(4)
print("      then:", dismiss(5))
new = [k for k in all_saves() if k not in saves0]
check("save: backed up now (" + small["id"] + ")", st == 200 and len(new) >= 1, (st, j, new))
for k in new:
    delete(k)

# ---- an archive extracted here (Yes if it asks) ----
call("POST", "mkdir", {"path": "/nsa/webtest"})
buf = io.BytesIO()
with zipfile.ZipFile(buf, "w") as z:
    z.writestr("hello.txt", "NSA web test\n")
    z.writestr("inner/second.txt", "two\n")
call("PUT", "file", {"path": "/nsa/webtest/t.zip"}, buf.getvalue())
st, j = call("POST", "file/action", {"path": "/nsa/webtest/t.zip", "action": "extract-here"})
p = prompt(4)
if p:
    print("      asked:", p["title"], "|", p["text"][:110].replace("\n", " "), "|", p["options"])
    answer(p, 0)
got = wait_for(lambda: "hello.txt" in listing("/nsa/webtest") and "inner" in listing("/nsa/webtest"), 20)
print("      then:", dismiss(3))
st2, body = call("GET", "file", {"path": "/nsa/webtest/hello.txt"}, raw=True)
check("file: a zip extracted here", bool(got) and body == b"NSA web test\n", (st, j, listing("/nsa/webtest").keys()))
delete("/nsa/webtest")

# ---- songs: one sent to /nsa/music/, chosen, the music put back, the song and folder deleted ----
had_music = "music" in listing("/nsa")
rate = 22050
pcm = b"".join(struct.pack("<h", int(6000 * math.sin(2 * math.pi * 440 * i / rate))) for i in range(rate))
wav = b"RIFF" + struct.pack("<I", 36 + len(pcm)) + b"WAVEfmt " + struct.pack("<IHHIIHH", 16, 1, 1, rate, rate * 2, 2, 16) + b"data" + struct.pack("<I", len(pcm)) + pcm
st, s0 = call("GET", "settings")
call("POST", "mkdir", {"path": "/nsa/music"})
st, j = call("PUT", "file", {"path": "/nsa/music/nsa-web-test.wav"}, wav)
st, s1 = call("GET", "settings")
check("music: the song is offered", "nsa-web-test.wav" in s1.get("songs", []), s1.get("songs"))
st, s2 = call("POST", "settings", {"music": 4, "musicSong": "nsa-web-test.wav"})
check("music: the song chosen", s2.get("music") == 4 and s2.get("musicSong") == "nsa-web-test.wav", (st, s2.get("music"), s2.get("musicSong")))
time.sleep(4)
st, s3 = call("POST", "settings", {"music": s0["music"], "musicSong": s0.get("musicSong", "")})
check("music: put back", s3.get("music") == s0["music"] and s3.get("musicSong", "") == s0.get("musicSong", ""), (s3.get("music"), s3.get("musicSong")))
time.sleep(2)
delete("/nsa/music/nsa-web-test.wav")
if not had_music:
    delete("/nsa/music")

# ---- a damaged game file of the remapping, seen as such and deleted ----
FAKE = "000400000FFFFD00"
call("PUT", "file", {"path": "/nsa/remap/" + FAKE + ".bin"}, b"\x55" * 100)
st, r = call("GET", "remap")
g = [x for x in r.get("games", []) if x["id"] == FAKE]
check("remap: a damaged game file shows as damaged", bool(g) and g[0].get("damaged") is True, g)
st, j = call("POST", "remap/delete", {"id": FAKE})
check("remap: the damaged one deleted", not [x for x in call("GET", "remap")[1].get("games", []) if x["id"] == FAKE], (st, j))

# ---- the global remapping saved again from the page, as it is: the HID patch must come out the same ----
st, ips0 = call("GET", "file", {"path": "/luma/sysmodules/0004013000001D02.ips"}, raw=True)
st, r = call("GET", "remap")
g0 = r.get("global")
if g0 is not None and r.get("mode") == "nsa":
    st, j = call("POST", "remap/save", {"id": "0"}, json.dumps(g0))
    st2, ips1 = call("GET", "file", {"path": "/luma/sysmodules/0004013000001D02.ips"}, raw=True)
    st3, r1 = call("GET", "remap")
    check("remap: global saved from the page, the same patch", st == 200 and ips1 == ips0 and r1.get("global") == g0, (st, j, len(ips0), len(ips1)))
    print("      then:", dismiss(2))
else:
    print("      remap global: skipped", r.get("mode"))

# ---- a CIA installed from the SD card through the page: NSA itself, the same build ----
if CIA:
    data = open(CIA, "rb").read()
    call("POST", "mkdir", {"path": "/nsa/webtest"})
    st, j = call("PUT", "file", {"path": "/nsa/webtest/NSA.cia"}, data, timeout=300)
    st, j = call("POST", "install", {"path": "/nsa/webtest/NSA.cia"}, timeout=300)
    check("install: NSA's CIA from the SD card (restarts)", st == 200 and j.get("restarting"), (st, j))
    time.sleep(15)
    def up():
        try:
            return urllib.request.urlopen(f"http://{HOST}:8080/", timeout=5).status == 200
        except Exception:
            return False
    back = wait_for(up, 90)
    check("install: NSA answers again", bool(back))
    if back:
        time.sleep(3)
        PIN = urllib.request.urlopen(f"ftp://{HOST}:5021/nsa/web-pin.txt", timeout=10).read().decode().strip()
        delete("/nsa/webtest")
        check("install: the test folder deleted", "webtest" not in listing("/nsa"))

print()
print(sum(1 for _, ok in results if ok), "of", len(results), "passed")
