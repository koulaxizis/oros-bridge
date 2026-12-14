#!/usr/bin/env python3
"""Writes res/ace_manifest.json: everything the ACE installer downloads,
pinned by version and SHA-256 (DESIGN decision 25).

Run it again only for a reviewed update: a new ACE-Step commit or new model
revisions mean reading the model code again (see DESIGN). It needs the
network (PyPI, Hugging Face) and a git clone of ACE-Step-1.5 that has the
commit:  python3 tools/make_ace_manifest.py <ace-step clone>
"""
import hashlib
import json
import os
import subprocess
import sys
import tempfile
import urllib.request
import zipfile

ACE_COMMIT = "ca1e85fe9430179831e6bc6be790c332190a3866"   # ran in the 2026-12-07 trial
UV_VERSION = "0.13.15"
PYTHON = "3.12"
# Hugging Face: repo, revision, folder under ACE-Step-1.5/checkpoints
MODELS = [
    ("ACE-Music/Ace-Step1.5", "19671f406d603126926c1b7e2adc169acbcade22", ""),
    ("ACE-Music/acestep-v15-base", "e432212fec32b8965a14ffa57ae653438d6abd14", "acestep-v15-base"),
    ("ACE-Music/acestep-5Hz-lm-0.6B", "148d8ea0225bdab342ee1ae3a354275ccd60ca80", "acestep-5Hz-lm-0.6B"),
]
SKIP = {".gitattributes", "README.md"}
UV_WHEELS = {   # platform key -> PyPI wheel tag
    "windows-x64": "win_amd64",
    "linux-x64": "manylinux_2_17_x86_64",
    "linux-arm64": "manylinux_2_17_aarch64",
    "macos-arm64": "macosx_11_0_arm64",
}
UA = {"User-Agent": "orOS-Bridge-manifest"}


def get(url):
    with urllib.request.urlopen(urllib.request.Request(url, headers=UA), timeout=120) as r:
        return r.read()


def sha(b):
    return hashlib.sha256(b).hexdigest()


def main(clone):
    out = {"v": 1, "python": PYTHON}
    # uv: the wheel from PyPI, and the program inside it
    pypi = json.loads(get("https://pypi.org/pypi/uv/%s/json" % UV_VERSION))
    uv = {"version": UV_VERSION, "wheels": {}}
    for key, tag in UV_WHEELS.items():
        f = next(x for x in pypi["urls"] if x["filename"].endswith(".whl") and tag in x["filename"])
        data = get(f["url"])
        assert sha(data) == f["digests"]["sha256"]
        exe = "uv-%s.data/scripts/uv%s" % (UV_VERSION, ".exe" if key.startswith("windows") else "")
        with zipfile.ZipFile(__import__("io").BytesIO(data)) as z:
            bin_sha = sha(z.read(exe))
        uv["wheels"][key] = {"url": f["url"], "sha256": f["digests"]["sha256"], "size": f["size"], "bin": exe, "binSha256": bin_sha}
    out["uv"] = uv
    # ACE-Step: every file of the commit (GitHub's zip of it), with its hash
    files = {}
    ls = subprocess.run(["git", "-C", clone, "ls-tree", "-r", "-z", ACE_COMMIT], check=True, capture_output=True).stdout
    for ent in ls.split(b"\0"):
        if not ent:
            continue
        meta, path = ent.split(b"\t", 1)
        mode, kind, obj = meta.split()
        if kind != b"blob" or mode == b"120000":
            continue
        blob = subprocess.run(["git", "-C", clone, "cat-file", "blob", obj], check=True, capture_output=True).stdout
        files[path.decode()] = sha(blob)
    out["ace"] = {"commit": ACE_COMMIT, "url": "https://codeload.github.com/ace-step/ACE-Step-1.5/zip/" + ACE_COMMIT, "files": files}
    # the models: every file with its size and hash
    models = []
    for repo, rev, dest in MODELS:
        info = json.loads(get("https://huggingface.co/api/models/%s/revision/%s?blobs=true" % (repo, rev)))
        assert info["sha"] == rev, (repo, info["sha"])
        lst = []
        for s in info["siblings"]:
            name = s["rfilename"]
            if name in SKIP:
                continue
            lfs = s.get("lfs") or {}
            h = lfs.get("sha256")
            size = s.get("size")
            if not h:   # a small file kept in git: hash its bytes
                b = get("https://huggingface.co/%s/resolve/%s/%s" % (repo, rev, name))
                h, size = sha(b), len(b)
            lst.append({"path": name, "size": size, "sha256": h})
        models.append({"repo": repo, "revision": rev, "dest": dest, "files": sorted(lst, key=lambda x: x["path"])})
    out["models"] = models
    # what the worker checks before every start: ACE-Step's Python code and
    # build files, and the model code that runs with trust_remote_code
    approved = {}
    for p, h in files.items():
        if p.endswith(".py") or p in ("pyproject.toml", "uv.lock"):
            approved["ACE-Step-1.5/" + p] = h
    for m in models:
        for f in m["files"]:
            if f["path"].endswith(".py"):
                approved["ACE-Step-1.5/checkpoints/" + (m["dest"] + "/" if m["dest"] else "") + f["path"]] = f["sha256"]
    out["approved"] = dict(sorted(approved.items()))
    total = sum(f["size"] for m in models for f in m["files"])
    out["sizes"] = {"modelsBytes": total, "packagesBytes": 4_000_000_000, "diskNeedBytes": total + 9_000_000_000}
    path = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "res", "ace_manifest.json")
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        json.dump(out, f, indent=1, sort_keys=True)
        f.write("\n")
    print("wrote", path, len(files), "source files,", len(approved), "approved,", round(total / 1e9, 2), "GB of models")


if __name__ == "__main__":
    main(sys.argv[1])
