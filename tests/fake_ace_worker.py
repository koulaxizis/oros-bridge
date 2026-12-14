#!/usr/bin/env python3
# A fake ACE worker for tests/ace.test.js: the protocol of res/ace_worker.py
# without ACE. The result is the source at half level (or one second of a
# 440 Hz sine for text2music); captions steer it: "slow" (cancel tests),
# "fail" (an error line), "crash" (the process dies mid-job).
import array, json, math, os, sys, threading, time

out_lock = threading.Lock()
cancelled = set()
jobs = []
cv = threading.Condition()

def say(o):
    with out_lock:
        sys.stdout.write(json.dumps(o) + "\n")
        sys.stdout.flush()

def reader():
    for line in sys.stdin:
        m = json.loads(line)
        if m.get("op") == "cancel":
            cancelled.add(m["id"])
        with cv:
            if m.get("op") == "run": jobs.append(m)
            elif m.get("op") == "quit": jobs.append(None)
            cv.notify()
    with cv:
        jobs.append(None)
        cv.notify()

def run(m):
    jid, job = m["id"], m["job"]
    cap = job.get("caption", "")
    steps = 40 if cap == "slow" else 4
    for i in range(steps):
        if jid in cancelled:
            say({"event": "error", "id": jid, "code": "cancelled", "msg": "cancelled"}); return
        say({"event": "progress", "id": jid, "stage": "dit", "pct": int(i * 100 / steps), "eta_s": steps - i})
        if cap == "crash" and i == 2: os._exit(3)
        time.sleep(0.1 if cap == "slow" else 0.02)
    if cap == "fail":
        say({"event": "error", "id": jid, "code": "failed", "msg": "the model said no"}); return
    if m.get("src"):
        a = array.array("f"); a.frombytes(open(m["src"], "rb").read())
        if sys.byteorder != "little": a.byteswap()
        frames, ch = m["frames"], m["channels"]
        b = array.array("f", (x * 0.5 for x in a))
    else:
        frames, ch = 48000, 2
        one = [math.sin(2 * math.pi * 440 * i / 48000) for i in range(frames)]
        b = array.array("f", one + one)
    b.tofile(open(m["out"], "wb"))
    say({"event": "done", "id": jid, "frames": frames, "channels": ch,
         "meta": {"seed": job.get("seed", 0), "gen_s": 0.1, "env": os.environ.get("HF_HUB_OFFLINE", "")}})

threading.Thread(target=reader, daemon=True).start()
say({"event": "ready", "version": "fake", "models": ["turbo", "base"], "lm": []})
while True:
    with cv:
        while not jobs: cv.wait()
        m = jobs.pop(0)
    if m is None: break
    run(m)
