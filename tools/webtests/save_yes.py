import sys, time
sys.argv = [sys.argv[0], sys.argv[1]]
src = open("console_yes.py", encoding="utf-8").read().split("dismiss(1)\n", 1)[0]
exec(src)
dismiss(1)
st, t = call("GET", "titles")
def all_saves():
    out = {}
    for d, info in listing("/nsa/saves").items():
        if info["dir"]:
            for n in listing("/nsa/saves/" + d):
                out["/nsa/saves/" + d + "/" + n] = True
    return out
for g in [x for x in t["titles"] if x["kind"] == "game" and x["media"] in ("sd", "card") and x["id"] != "000400000FB1A000"]:
    saves0 = all_saves()
    st, j = call("POST", "save/action", {"id": g["id"], "media": g["media"], "kind": "save", "action": "backup"})
    if st != 200:
        print("      no save:", g["id"], j.get("error")); continue
    p = prompt(6)
    if p:
        print("      asked:", p["title"], "|", p["text"][:110].replace("\n", " "), "|", p["options"]); answer(p, 0)
    time.sleep(5)
    print("      then:", dismiss(6))
    new = [k for k in all_saves() if k not in saves0]
    check("save: backed up now (" + g["id"] + ")", len(new) >= 1, new)
    print("      new:", new)
    for k in new:
        delete(k)
    print("      left:", [k for k in all_saves() if k not in saves0])
    break
