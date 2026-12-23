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
