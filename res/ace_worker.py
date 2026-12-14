#!/usr/bin/env python3
# orOS Bridge ACE worker (wave ACE-2, orOS Studio «Sound with AI»).
#
# One long-lived process that runs ACE-Step 1.5 jobs for orOS Bridge on this
# computer. Bridge starts it with the ACE install's own Python, in the
# install folder, offline (HF_HUB_OFFLINE, TRANSFORMERS_OFFLINE, telemetry
# off) and at a low priority. Nothing here uses the network.
#
# Bridge -> worker, one JSON object per line on stdin:
#   {"op": "run", "id": N, "job": {...one job.json entry...},
#    "src": "<file>"|null, "frames": F, "channels": C, "out": "<file>"}
#        src: planar float32 little endian, 48 kHz, C channels of F frames
#   {"op": "cancel", "id": N}     stops the job between diffusion steps
#   {"op": "quit"}
# worker -> Bridge, one JSON object per line on stdout:
#   {"event": "ready", "version", "models": [...], "lm": [...]}
#   {"event": "progress", "id", "stage": "load|lm|dit|decode", "pct", "eta_s"}
#   {"event": "done", "id", "frames", "channels", "meta": {...}}
#        out: planar float32 little endian, 48 kHz
#   {"event": "error", "id", "code", "msg"}
#        code: unapproved, noace, nomodel, badjob, cancelled, failed
#
# Approval gate (design §2.5): before ACE is imported, every file listed in
# <install>/approved-hashes.txt ("<sha256>  <relative path>" per line) must
# have that hash, and no other Python file may sit in ACE-Step-1.5 (its code
# and the checkpoints, 0.16.0): code that nobody reviewed never runs.
import hashlib
import json
import os
import shutil
import struct
import sys
import tempfile
import threading
import time
import traceback

VERSION = "1.0.0"
RATE = 48000
TASKS = ("text2music", "repaint", "lego", "extract", "cover", "complete")
MODELS = {"turbo": "acestep-v15-turbo", "base": "acestep-v15-base"}
LM_NAME = "acestep-5Hz-lm-0.6B"
IDLE_S = 600

ROOT = os.path.abspath(os.environ.get("OROS_ACE_DIR") or os.getcwd())
SRC = os.path.join(ROOT, "ACE-Step-1.5")
CKPT = os.path.join(SRC, "checkpoints")

out_lock = threading.Lock()
cancelled = set()
state = {"dit": None, "dit_model": None, "llm": None, "approved": None}


def say(obj):
    line = json.dumps(obj, ensure_ascii=False)
    with out_lock:
        sys.stdout.write(line + "\n")
        sys.stdout.flush()


class Cancelled(Exception):
    pass


class JobError(Exception):
    def __init__(self, code, msg):
        Exception.__init__(self, msg)
        self.code = code


# ---------- the approval gate ----------
def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def check_approved():
    if state["approved"] is not None:
        return state["approved"]
    listed = {}
    try:
        with open(os.path.join(ROOT, "approved-hashes.txt"), encoding="utf-8") as f:
            for line in f:
                line = line.strip()
                if not line or line.startswith("#"):
                    continue
                parts = line.split(None, 1)
                if len(parts) != 2 or len(parts[0]) != 64:
                    raise JobError("unapproved", "approved-hashes.txt has a line it cannot read")
                listed[os.path.normpath(parts[1].strip().lstrip("*"))] = parts[0].lower()
    except OSError:
        raise JobError("unapproved", "approved-hashes.txt is missing: the model code was not reviewed")
    if not listed:
        raise JobError("unapproved", "approved-hashes.txt lists no file")
    for rel, want in listed.items():
        p = os.path.join(ROOT, rel)
        if not os.path.isfile(p) or sha256(p) != want:
            raise JobError("unapproved", "not the reviewed code: " + rel)
    # every Python file of ACE-Step and its models (0.16.0: not only the checkpoints)
    if os.path.isdir(SRC):
        for d, _, files in os.walk(SRC):
            for n in files:
                if n.endswith(".py"):
                    rel = os.path.normpath(os.path.relpath(os.path.join(d, n), ROOT))
                    if rel not in listed:
                        raise JobError("unapproved", "code nobody reviewed: " + rel)
    state["approved"] = True
    return True


# ---------- audio files ----------
def read_planar(path, frames, channels):
    import numpy as np
    raw = np.fromfile(path, dtype="<f4")
    if raw.size != frames * channels:
        raise JobError("badjob", "the source audio has the wrong size")
    return raw.reshape(channels, frames)


def write_float_wav(path, data):
    # data: numpy float32 [channels, frames] -> a 32-bit float WAV ACE can read
    import numpy as np
    ch, n = data.shape
    body = np.ascontiguousarray(data.T, dtype="<f4").tobytes()
    with open(path, "wb") as f:
        f.write(b"RIFF" + struct.pack("<I", 36 + len(body)) + b"WAVE")
        f.write(b"fmt " + struct.pack("<IHHIIHH", 16, 3, ch, RATE, RATE * ch * 4, ch * 4, 32))
        f.write(b"data" + struct.pack("<I", len(body)))
        f.write(body)


def to_planar48(tensor, rate):
    import numpy as np
    import torch
    t = tensor.detach().to("cpu", torch.float32)
    if t.dim() == 1:
        t = t.unsqueeze(0)
    if rate != RATE:
        import torchaudio
        t = torchaudio.functional.resample(t, rate, RATE)
    a = t.numpy()
    if a.shape[0] == 1:
        a = np.vstack([a, a])
    return np.ascontiguousarray(a[:2], dtype="<f4")


# ---------- ACE ----------
def device():
    import torch
    if torch.cuda.is_available():
        return "cuda"
    if getattr(torch.backends, "mps", None) and torch.backends.mps.is_available():
        return "mps"
    return "cpu"


def installed_models():
    return [k for k, v in MODELS.items() if os.path.isdir(os.path.join(CKPT, v))]


def installed_lm():
    return [LM_NAME] if os.path.isdir(os.path.join(CKPT, LM_NAME)) else []


def ensure_dit(model, progress):
    if state["dit_model"] == model:
        return state["dit"]
    if model not in installed_models():
        raise JobError("nomodel", "the " + model + " model is not installed")
    progress("load", 0)
    try:
        from acestep.handler import AceStepHandler
    except Exception as e:
        raise JobError("noace", "ACE-Step cannot be loaded: " + str(e)[:200])
    h = AceStepHandler()
    h.initialize_service(project_root=SRC, config_path=MODELS[model], device=device())
    state["dit"], state["dit_model"] = h, model
    return h


def ensure_llm(progress):
    if state["llm"] is not None:
        return state["llm"]
    if not installed_lm():
        return None
    progress("load", 0)
    from acestep.llm_inference import LLMHandler
    h = LLMHandler()
    h.initialize(checkpoint_dir=CKPT, lm_model_path=LM_NAME, backend="pt", device=device())
    state["llm"] = h
    return h


def run(msg):
    jid = msg["id"]
    job = msg.get("job") or {}
    t0 = time.time()
    last = {"pct": -1, "stage": ""}

    def progress(stage, pct, eta=None):
        if jid in cancelled or state.get("gone"):
            raise Cancelled()
        pct = max(0, min(100, int(pct)))
        if pct == last["pct"] and stage == last["stage"]:
            return
        last["pct"], last["stage"] = pct, stage
        say({"event": "progress", "id": jid, "stage": stage, "pct": pct, "eta_s": eta})

    task = job.get("task_type")
    if task not in TASKS:
        raise JobError("badjob", "unknown task")
    model = job.get("model") if job.get("model") in MODELS else ("turbo" if task in ("text2music", "repaint", "cover") else "base")
    dur = float(job.get("duration") or 0)
    if not (1 <= dur <= 600):
        raise JobError("badjob", "the duration must be 1 to 600 seconds")
    check_approved()
    tmp = tempfile.mkdtemp(prefix="job-", dir=os.path.dirname(os.path.abspath(msg["out"])))
    try:
        generate(msg, job, jid, task, model, dur, tmp, progress, t0)
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


def generate(msg, job, jid, task, model, dur, tmp, progress, t0):
    src_wav = None
    if msg.get("src"):
        src_wav = os.path.join(tmp, "src.wav")
        write_float_wav(src_wav, read_planar(msg["src"], int(msg["frames"]), int(msg["channels"])))
    elif task != "text2music":
        raise JobError("badjob", "this task needs source audio")

    dit = ensure_dit(model, progress)
    thinking = bool(job.get("thinking"))
    llm = ensure_llm(progress) if thinking else None
    if thinking and llm is None:
        thinking = False

    from acestep.inference import GenerationParams, GenerationConfig, generate_music
    names = ("caption", "lyrics", "instrumental", "vocal_language", "bpm", "keyscale", "timesignature",
             "repainting_start", "repainting_end", "instruction")
    kw = {k: job[k] for k in names if k in job and job[k] not in (None, "")}
    kw.update(task_type=task, duration=dur, thinking=thinking)
    if src_wav:
        kw["src_audio"] = src_wav
    seed = int(job.get("seed") or 0)
    params = GenerationParams(**kw)
    config = GenerationConfig(batch_size=1, use_random_seed=False, seeds=[seed], audio_format="wav")

    def ace_progress(value=None, *a, **k):
        try:
            v = float(value[0] / value[1]) if isinstance(value, tuple) else float(value or 0)
        except Exception:
            v = 0.0
        desc = str(k.get("desc") or (a[0] if a else "")).lower()
        stage = "lm" if ("lm" in desc or "think" in desc) else "decode" if "decod" in desc else "dit"
        pct = v * 100 if v <= 1 else v
        el = time.time() - t0
        eta = round(el * (100 - pct) / pct) if pct > 1 else None
        progress(stage, pct, eta)

    progress("dit", 0)
    result = generate_music(dit, llm, params, config, save_dir=tmp, progress=ace_progress)
    if jid in cancelled:
        raise Cancelled()
    if not getattr(result, "success", False) or not result.audios:
        raise JobError("failed", str(getattr(result, "error", "") or "ACE-Step made no sound")[:300])
    audio = result.audios[0]
    data = to_planar48(audio["tensor"], int(audio.get("sample_rate") or RATE))
    data.tofile(msg["out"])
    meta = {"gen_s": round(time.time() - t0, 1), "seed": int((audio.get("params") or {}).get("seed", seed)), "model": model,
            "thinking": thinking, "device": device(), "engine": "ACE-Step 1.5"}
    try:
        import resource
        meta["peak_mem_gb"] = round(resource.getrusage(resource.RUSAGE_SELF).ru_maxrss / (1 << 20), 2)
    except Exception:
        pass
    say({"event": "done", "id": jid, "frames": int(data.shape[1]), "channels": int(data.shape[0]), "meta": meta})


# ---------- the loop ----------
jobs = []
jobs_cv = threading.Condition()


def reader():
    for line in sys.stdin:
        try:
            m = json.loads(line)
        except ValueError:
            continue
        op = m.get("op") if isinstance(m, dict) else None
        if op == "cancel":
            cancelled.add(m.get("id"))
        with jobs_cv:
            if op == "run":
                jobs.append(m)
            elif op == "quit":
                jobs.append(None)
            jobs_cv.notify()
    state["gone"] = True    # Bridge went away: the running job stops at its next step
    with jobs_cv:
        jobs.append(None)
        jobs_cv.notify()


def main():
    try:
        if os.name == "nt":
            import ctypes
            ctypes.windll.kernel32.SetPriorityClass(ctypes.windll.kernel32.GetCurrentProcess(), 0x4000)
        else:
            os.nice(10)
    except Exception:
        pass
    if os.path.isdir(SRC) and SRC not in sys.path:
        sys.path.insert(0, SRC)
    threading.Thread(target=reader, daemon=True).start()
    say({"event": "ready", "version": VERSION, "models": installed_models(), "lm": installed_lm()})
    while True:
        with jobs_cv:
            if not jobs and not jobs_cv.wait(IDLE_S):
                return   # idle: the models leave memory with the process
            m = jobs.pop(0)
        if m is None:
            return
        jid = m.get("id")
        try:
            if jid in cancelled:
                raise Cancelled()
            run(m)
        except Cancelled:
            say({"event": "error", "id": jid, "code": "cancelled", "msg": "cancelled"})
        except JobError as e:
            say({"event": "error", "id": jid, "code": e.code, "msg": str(e)})
        except Exception as e:
            traceback.print_exc(file=sys.stderr)
            say({"event": "error", "id": jid, "code": "failed", "msg": (type(e).__name__ + ": " + str(e))[:300]})
        finally:
            cancelled.discard(jid)


if __name__ == "__main__":
    main()
