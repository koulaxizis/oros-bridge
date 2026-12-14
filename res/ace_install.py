#!/usr/bin/env python3
# orOS Bridge ACE installer (0.16.0, orOS Studio «Sound with AI», DESIGN
# decision 25). Bridge runs it with uv's own Python 3.12 (uv itself was
# downloaded by Bridge and checked by its SHA-256):
#
#   uv run --no-project --python 3.12 ace_install.py --dir <ace> --manifest <ace>/ace_manifest.json
#
# It downloads only what ace_manifest.json names, from the official places
# (GitHub for ACE-Step's code at one commit, PyPI and download.pytorch.org
# through uv and ACE-Step's own uv.lock, Hugging Face for the models at fixed
# revisions), checks every file against its SHA-256 and writes, last of all,
# approved-hashes.txt (the worker's gate) and installed.json. Standard
# library only. One JSON object per line on stdout:
#   {"event": "progress", "step": "source|packages|models|check", "pct": 0-100 or null, "done": bytes, "total": bytes}
#   {"event": "done"}
#   {"event": "error", "code": "download|checksum|space|packages|failed", "msg": "..."}
# A file that is already there with the right hash is kept, so a second run
# (after a cancel or a broken connection) goes on where it stopped.
import argparse
import hashlib
import json
import os
import shutil
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request
import zipfile

UA = {"User-Agent": "orOS-Bridge-ACE-installer"}
CHUNK = 1 << 20
HF = os.environ.get("OROS_ACE_HF") or "https://huggingface.co"   # tests: a local server


class Fail(Exception):
    def __init__(self, code, msg):
        Exception.__init__(self, msg)
        self.code = code


def say(obj):
    sys.stdout.write(json.dumps(obj) + "\n")
    sys.stdout.flush()


class Progress:
    def __init__(self, step, total):
        self.step, self.total, self.done, self.last = step, max(1, total), 0, 0.0

    def add(self, n, force=False):
        self.done += n
        now = time.time()
        if force or now - self.last > 0.5:
            self.last = now
            say({"event": "progress", "step": self.step, "pct": min(100, round(100.0 * self.done / self.total, 1)),
                 "done": self.done, "total": self.total})


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for b in iter(lambda: f.read(CHUNK), b""):
            h.update(b)
    return h.hexdigest()


def fetch(url, dest, size, sha, prog):
    """Downloads url to dest (resuming a .part), checks size and hash."""
    part = dest + ".part"
    os.makedirs(os.path.dirname(dest), exist_ok=True)
    counted = 0   # bytes of this file the progress already holds
    for attempt in range(4):
        have = os.path.getsize(part) if os.path.exists(part) else 0
        if size and have > size:
            os.remove(part)
            have = 0
        if size and have == size:   # all there already (stopped before the check)
            prog.add(have - counted)
            counted = have
            break
        hdr = dict(UA)
        if have:
            hdr["Range"] = "bytes=%d-" % have
        try:
            with urllib.request.urlopen(urllib.request.Request(url, headers=hdr), timeout=60) as r:
                if have and r.status != 206:   # the server sent it all again
                    have = 0
                prog.add(have - counted)
                counted = have
                with open(part, "ab" if have else "wb") as f:
                    while True:
                        b = r.read(CHUNK)
                        if not b:
                            break
                        f.write(b)
                        prog.add(len(b))
                        counted += len(b)
            break
        except (urllib.error.URLError, OSError) as e:
            if isinstance(e, OSError) and getattr(e, "errno", 0) == 28:
                raise Fail("space", "the disk is full")
            if attempt == 3:
                raise Fail("download", "could not download %s (%s)" % (url, str(e)[:160]))
            time.sleep(3 * (attempt + 1))
    prog.add(size - counted if size else 0)
    if size and os.path.getsize(part) != size:
        os.remove(part)
        raise Fail("download", "%s came with the wrong size" % url)
    if sha256_file(part) != sha:
        os.remove(part)
        raise Fail("checksum", "%s is not the file that was reviewed (SHA-256)" % url)
    os.replace(part, dest)


def ok_file(path, size, sha):
    try:
        return os.path.getsize(path) == size and sha256_file(path) == sha
    except OSError:
        return False


# ---------- 1. ACE-Step's code, at the reviewed commit ----------
def source(root, man):
    ace = man["ace"]
    files = ace["files"]
    src = os.path.join(root, "ACE-Step-1.5")
    if all(os.path.isfile(os.path.join(src, p)) and sha256_file(os.path.join(src, p)) == h for p, h in files.items()):
        say({"event": "progress", "step": "source", "pct": 100, "done": 1, "total": 1})
        return
    tmp = os.path.join(root, "tmp-install")
    os.makedirs(tmp, exist_ok=True)
    zpath = os.path.join(tmp, "ace-step.zip")
    prog = Progress("source", 30_000_000)
    part = zpath + ".part"
    try:
        with urllib.request.urlopen(urllib.request.Request(ace["url"], headers=UA), timeout=60) as r, open(part, "wb") as f:
            while True:
                b = r.read(CHUNK)
                if not b:
                    break
                f.write(b)
                prog.add(len(b))
    except (urllib.error.URLError, OSError) as e:
        raise Fail("download", "could not download ACE-Step (%s)" % str(e)[:160])
    os.replace(part, zpath)
    new = src + ".new"
    shutil.rmtree(new, ignore_errors=True)
    seen = set()
    with zipfile.ZipFile(zpath) as z:
        names = [n for n in z.namelist() if not n.endswith("/")]
        top = {n.split("/", 1)[0] for n in z.namelist()}
        if len(top) != 1:
            raise Fail("checksum", "the ACE-Step download is not one folder")
        for n in names:
            rel = n.split("/", 1)[1] if "/" in n else ""
            if not rel or rel not in files:
                continue   # nothing that was not reviewed is written
            if rel.startswith("/") or ".." in rel.split("/"):
                raise Fail("checksum", "a bad name in the ACE-Step download")
            data = z.read(n)
            if hashlib.sha256(data).hexdigest() != files[rel]:
                raise Fail("checksum", "ACE-Step's %s is not the reviewed file" % rel)
            dest = os.path.join(new, *rel.split("/"))
            os.makedirs(os.path.dirname(dest), exist_ok=True)
            with open(dest, "wb") as f:
                f.write(data)
            seen.add(rel)
    missing = set(files) - seen
    if missing:
        raise Fail("checksum", "the ACE-Step download lacks %d reviewed files, e.g. %s" % (len(missing), sorted(missing)[0]))
    # the models stay when the code is put there again
    old_ck = os.path.join(src, "checkpoints")
    if os.path.isdir(old_ck):
        os.replace(old_ck, os.path.join(new, "checkpoints"))
    shutil.rmtree(src, ignore_errors=True)
    os.replace(new, src)
    os.remove(zpath)
    say({"event": "progress", "step": "source", "pct": 100, "done": 1, "total": 1})


# ---------- 2. the Python packages ACE-Step's uv.lock names ----------
def packages(root, man):
    uv = os.environ.get("OROS_UV")
    if not uv or not os.path.isfile(uv):
        raise Fail("packages", "uv is missing")
    say({"event": "progress", "step": "packages", "pct": None, "done": 0, "total": man["sizes"]["packagesBytes"]})
    env = dict(os.environ)
    env["UV_PROJECT_ENVIRONMENT"] = os.path.join(root, "venv")
    log = open(os.path.join(root, "install.log"), "ab")
    try:
        # --frozen: exactly the lock (every wheel is checked against its hash there)
        rc = subprocess.call([uv, "sync", "--frozen", "--no-dev", "--python", man["python"], "--directory",
                              os.path.join(root, "ACE-Step-1.5")], env=env, stdout=log, stderr=log, stdin=subprocess.DEVNULL)
    finally:
        log.close()
    if rc != 0:
        raise Fail("packages", "the Python packages could not be installed (see install.log)")
    say({"event": "progress", "step": "packages", "pct": 100, "done": 1, "total": 1})


# ---------- 3. the models ----------
def models(root, man):
    ck = os.path.join(root, "ACE-Step-1.5", "checkpoints")
    todo, total = [], 0
    for m in man["models"]:
        for f in m["files"]:
            dest = os.path.join(ck, *(([m["dest"]] if m["dest"] else []) + f["path"].split("/")))
            todo.append((m, f, dest))
            total += f["size"]
    free = shutil.disk_usage(root).free
    need = sum(f["size"] for _, f, d in todo if not os.path.exists(d))
    if free < need + 500_000_000:
        raise Fail("space", "the models need %.1f GB and the disk has %.1f GB free" % (need / 1e9, free / 1e9))
    prog = Progress("models", total)
    prog.add(0, True)
    for m, f, dest in todo:
        if os.path.exists(dest) and ok_file(dest, f["size"], f["sha256"]):
            prog.add(f["size"])
            continue
        url = "%s/%s/resolve/%s/%s" % (HF, m["repo"], m["revision"], f["path"])
        fetch(url, dest, f["size"], f["sha256"], prog)
    prog.add(0, True)


# ---------- 4. the gate, and done ----------
def check(root, man):
    approved = man["approved"]
    for rel, h in approved.items():
        p = os.path.join(root, *rel.split("/"))
        if not os.path.isfile(p) or sha256_file(p) != h:
            raise Fail("checksum", "not the reviewed file: " + rel)
    with open(os.path.join(root, "approved-hashes.txt"), "w", encoding="utf-8", newline="\n") as f:
        f.write("# Reviewed for orOS Bridge (ACE-Step %s); the worker refuses anything else.\n" % man["ace"]["commit"][:12])
        for rel, h in approved.items():
            f.write("%s  %s\n" % (h, rel))
    with open(os.path.join(root, "installed.json"), "w", encoding="utf-8") as f:
        json.dump({"v": 1, "ace": man["ace"]["commit"], "uv": man["uv"]["version"], "python": man["python"],
                   "models": [{"repo": m["repo"], "revision": m["revision"]} for m in man["models"]], "at": int(time.time())}, f)
    shutil.rmtree(os.path.join(root, "cache"), ignore_errors=True)        # uv's downloads: several GB
    shutil.rmtree(os.path.join(root, "tmp-install"), ignore_errors=True)
    say({"event": "progress", "step": "check", "pct": 100, "done": 1, "total": 1})


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--dir", required=True)
    ap.add_argument("--manifest", required=True)
    a = ap.parse_args()
    root = os.path.abspath(a.dir)
    try:
        with open(a.manifest, encoding="utf-8") as f:
            man = json.load(f)
        if man.get("v") != 1:
            raise Fail("failed", "unknown manifest")
        try:
            os.remove(os.path.join(root, "installed.json"))   # not installed until the end
        except OSError:
            pass
        source(root, man)
        packages(root, man)
        models(root, man)
        check(root, man)
        say({"event": "done"})
        return 0
    except Fail as e:
        say({"event": "error", "code": e.code, "msg": str(e)})
    except OSError as e:
        say({"event": "error", "code": "space" if getattr(e, "errno", 0) == 28 else "failed", "msg": str(e)[:300]})
    except Exception as e:   # noqa: BLE001 - the page hears it
        say({"event": "error", "code": "failed", "msg": (type(e).__name__ + ": " + str(e))[:300]})
    return 1


if __name__ == "__main__":
    sys.exit(main())
