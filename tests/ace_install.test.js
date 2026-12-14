// The ACE-Step installer (0.16.0, DESIGN decision 25), end to end against a
// local server: a real bridge with a test list (OROS_ACE_MANIFEST) downloads
// a stand-in uv wheel, checks it, runs the built-in ace_install.py, which
// fetches the code zip (only reviewed files written), "syncs" the packages
// and downloads the models; then the files, a second run that downloads
// nothing, a model that is not the reviewed one, Cancel, and Uninstall that
// leaves other files alone. POSIX only (the stand-in uv is a shell script).
//   OROS_BRIDGE=<oros-bridge> OROS_PYTHON=<python> node --test tests/ace_install.test.js
"use strict";
const test = require("node:test");
const assert = require("node:assert/strict");
const { spawn, execFileSync } = require("node:child_process");
const crypto = require("node:crypto");
const fs = require("node:fs");
const http = require("node:http");
const os = require("node:os");
const path = require("node:path");
const { Client } = require("./wsclient.js");

const BRIDGE = process.env.OROS_BRIDGE;
const PYTHON = process.env.OROS_PYTHON || "python3";
const PYEXE = () => execFileSync(PYTHON, ["-c", "import sys; print(sys.executable)"]).toString().trim();
const ORIGIN = "http://test.local";
const sha = (b) => crypto.createHash("sha256").update(b).digest("hex");
const skip = process.platform === "win32" ? "the stand-in uv is a shell script" : false;

function zip(file, entries) {   // [[name, text, mode]] with Python's zipfile
  const py = "import sys,json,zipfile\nz=zipfile.ZipFile(sys.argv[1],'w')\nfor e in json.load(sys.stdin):\n  n,t,m=(e+[0])[:3]\n" +
    "  i=zipfile.ZipInfo(n); i.external_attr=(m or 0o644)<<16; z.writestr(i,t)\nz.close()\n";
  execFileSync(PYTHON, ["-c", py, file], { input: JSON.stringify(entries) });
}

function fixture() {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "oros-acei-"));
  const files = {};   // served path -> Buffer
  const py = PYEXE();
  // a stand-in uv: "run --no-project --python X script args" runs the script, "sync" makes a venv
  const uv = "#!/bin/sh\nif [ \"$1\" = run ]; then shift 4; exec \"" + py + "\" \"$@\"; fi\n" +
    "if [ \"$1\" = sync ]; then mkdir -p \"$UV_PROJECT_ENVIRONMENT/bin\" && ln -sf \"" + py + "\" \"$UV_PROJECT_ENVIRONMENT/bin/python3\"; echo synced >&2; exit 0; fi\nexit 3\n";
  zip(path.join(dir, "uv.whl"), [["uv-9.9.9.data/scripts/uv", uv, 0o755], ["uv-9.9.9.dist-info/METADATA", "Name: uv\n"]]);
  files["/uv.whl"] = fs.readFileSync(path.join(dir, "uv.whl"));
  const src = { "acestep/handler.py": "print('ace')\n", "pyproject.toml": "[project]\nname='ace'\n", "uv.lock": "version = 1\n" };
  zip(path.join(dir, "ace.zip"), Object.entries(src).map(([n, t]) => ["ACE-Step-1.5-abc/" + n, t])
    .concat([["ACE-Step-1.5-abc/evil.py", "import os  # nobody reviewed this\n"]]));
  files["/ace.zip"] = fs.readFileSync(path.join(dir, "ace.zip"));
  const weights = Buffer.alloc(300000, 7), code = Buffer.from("# model code\n");
  files["/t/turbo/resolve/r1/model.safetensors"] = weights;
  files["/t/turbo/resolve/r1/modeling.py"] = code;
  const base = "http://127.0.0.1:PORT";
  const man = {
    v: 1, python: "3.12",
    uv: { version: "9.9.9", wheels: {} },
    ace: { commit: "abc", url: base + "/ace.zip", files: Object.fromEntries(Object.entries(src).map(([n, t]) => [n, sha(Buffer.from(t))])) },
    models: [{ repo: "t/turbo", revision: "r1", dest: "acestep-v15-turbo",
      files: [{ path: "model.safetensors", size: weights.length, sha256: sha(weights) }, { path: "modeling.py", size: code.length, sha256: sha(code) }] }],
    approved: { "ACE-Step-1.5/acestep/handler.py": sha(Buffer.from(src["acestep/handler.py"])),
      "ACE-Step-1.5/checkpoints/acestep-v15-turbo/modeling.py": sha(code) },
    sizes: { modelsBytes: weights.length + code.length, packagesBytes: 1000, diskNeedBytes: 400000 },
  };
  for (const k of ["linux-x64", "linux-arm64", "macos-arm64", "windows-x64"])
    man.uv.wheels[k] = { url: base + "/uv.whl", sha256: sha(files["/uv.whl"]), size: files["/uv.whl"].length, bin: "uv-9.9.9.data/scripts/uv", binSha256: sha(Buffer.from(uv)) };
  return { dir, files, man };
}

async function serve(files) {
  const hits = {}, hold = new Set();
  const srv = http.createServer((req, res) => {
    hits[req.url] = (hits[req.url] || 0) + 1;
    if (hold.has(req.url)) return;   // never answers: Cancel must end it
    const b = files[req.url];
    if (!b) { res.writeHead(404); return res.end(); }
    const m = /^bytes=(\d+)-$/.exec(req.headers.range || "");
    if (m && +m[1] < b.length) { res.writeHead(206, { "Content-Length": b.length - m[1] }); return res.end(b.subarray(+m[1])); }
    res.writeHead(200, { "Content-Length": b.length });
    res.end(b);
  });
  await new Promise((r) => srv.listen(0, "127.0.0.1", r));
  return { srv, hits, hold, port: srv.address().port };
}

async function startBridge(cfg, aceDir, env) {
  const p = spawn(BRIDGE, ["--console", "--port", "0", "--config-dir", cfg, "--allow-origin", ORIGIN, "--ace-dir", aceDir],
    { stdio: ["ignore", "pipe", "inherit"], env: Object.assign({}, process.env, env) });
  let out = "";
  const port = await new Promise((res, rej) => {
    p.on("exit", (c) => rej(new Error("bridge exited " + c)));
    p.stdout.on("data", (d) => { out += d; const m = /ready on 127\.0\.0\.1:(\d+)/.exec(out); if (m) res(+m[1]); });
  });
  const page = async () => {
    const c = await Client.open({ origin: ORIGIN, at: port });
    assert.equal((await c.cmd({ op: "pair" })).shown, true);
    let code;
    for (let i = 0; i < 80 && !code; i++) { await new Promise((r) => setTimeout(r, 25)); const all = out.match(/Pairing code: (\d{6})/g); code = all && all[all.length - 1].slice(-6); }
    assert.equal((await c.cmd({ op: "pair", code })).ok, true);
    // events kept for c.next, also those that come before an answer
    const raw = c.next.bind(c), kept = [];
    c.next = () => (kept.length ? Promise.resolve(kept.shift()) : raw());
    c.cmd = async (o) => {
      const id = (c.id = (c.id || 0) + 1);
      c.send(JSON.stringify(Object.assign({ id }, o)), 1);
      for (;;) { const m = await raw(); if (m && m.id === id) return m; if (m && m.event) kept.push(m); }
    };
    return c;
  };
  return { p, page };
}

async function installEnd(c) {
  const seen = [];
  for (;;) {
    const m = await c.next();
    if (!m || Buffer.isBuffer(m) || !m.event || !m.event.startsWith("aceInstall")) continue;
    seen.push(m);
    if (m.event !== "aceInstallProgress") return seen;
  }
}

test("ACE installer: check, install, again, a wrong model, cancel, uninstall", { skip }, async () => {
  assert.ok(BRIDGE, "set OROS_BRIDGE");
  const fx = fixture();
  const s = await serve(fx.files);
  const manFile = path.join(fx.dir, "manifest.json");
  fs.writeFileSync(manFile, JSON.stringify(fx.man).replaceAll("PORT", String(s.port)));
  const cfg = fs.mkdtempSync(path.join(os.tmpdir(), "oros-acei-cfg-")), ace = path.join(cfg, "ace");
  const b = await startBridge(cfg, ace, { OROS_ACE_MANIFEST: manFile, OROS_ACE_HF: "http://127.0.0.1:" + s.port });
  try {
    const c = await b.page();
    // what this computer has; nothing installed yet
    const chk = await c.cmd({ op: "aceCheck" });
    assert.equal(chk.ok, true);
    assert.equal(chk.supported, true);
    assert.equal(chk.installed, false);
    assert.ok(Array.isArray(chk.warnings));
    assert.ok(["gpu", "apple", "cpu"].includes(chk.speed));
    assert.ok(chk.ramGB > 0 && chk.diskFreeGB > 0);
    assert.deepEqual(chk.models, ["t/turbo"]);
    assert.equal(chk.ace.commit, "abc");
    assert.equal(chk.install.state, "idle");
    assert.equal((await c.cmd({ op: "aceStatus" })).installed, false);
    // install
    assert.equal((await c.cmd({ op: "aceInstall" })).ok, true);
    assert.equal((await c.cmd({ op: "aceInstall" })).code, "busy", "one install at a time");
    let ev = await installEnd(c);
    const end = ev[ev.length - 1];
    assert.equal(end.event, "aceInstallDone", JSON.stringify(end) + "\n" + (fs.existsSync(path.join(ace, "install.log")) ? fs.readFileSync(path.join(ace, "install.log"), "utf8") : ""));
    const steps = [...new Set(ev.filter((e) => e.event === "aceInstallProgress").map((e) => e.step))];
    assert.deepEqual(steps, ["uv", "python", "source", "packages", "models", "check"]);
    const root = path.join(ace, "ACE-Step-1.5");
    assert.equal(fs.readFileSync(path.join(root, "acestep", "handler.py"), "utf8"), "print('ace')\n");
    assert.equal(fs.existsSync(path.join(root, "evil.py")), false, "a file nobody reviewed is never written");
    assert.equal(fs.readFileSync(path.join(root, "checkpoints", "acestep-v15-turbo", "model.safetensors")).length, 300000);
    assert.ok(fs.existsSync(path.join(ace, "venv", "bin", "python3")));
    assert.match(fs.readFileSync(path.join(ace, "approved-hashes.txt"), "utf8"), /[0-9a-f]{64} {2}ACE-Step-1\.5\/checkpoints\/acestep-v15-turbo\/modeling\.py/);
    assert.equal(JSON.parse(fs.readFileSync(path.join(ace, "installed.json"), "utf8")).ace, "abc");
    assert.equal(fs.existsSync(path.join(ace, "tmp-install")), false);
    let st = await c.cmd({ op: "aceStatus" });
    assert.equal(st.installed, true);
    assert.equal(st.install.state, "done");
    // again: everything is there, nothing is downloaded
    const before = JSON.stringify(s.hits);
    assert.equal((await c.cmd({ op: "aceInstall" })).ok, true);
    ev = await installEnd(c);
    assert.equal(ev[ev.length - 1].event, "aceInstallDone");
    assert.equal(JSON.stringify(s.hits), before, "nothing downloaded the second time");
    // a model that is not the reviewed one: refused, and not installed
    fs.unlinkSync(path.join(root, "checkpoints", "acestep-v15-turbo", "model.safetensors"));
    fx.files["/t/turbo/resolve/r1/model.safetensors"] = Buffer.alloc(300000, 8);
    assert.equal((await c.cmd({ op: "aceInstall" })).ok, true);
    ev = await installEnd(c);
    assert.equal(ev[ev.length - 1].event, "aceInstallError");
    assert.equal(ev[ev.length - 1].code, "checksum", JSON.stringify(ev[ev.length - 1]));
    assert.equal((await c.cmd({ op: "aceStatus" })).installed, false, "installed.json goes first");
    // Cancel: a download that never ends
    s.hold.add("/t/turbo/resolve/r1/model.safetensors");
    assert.equal((await c.cmd({ op: "aceInstall" })).ok, true);
    for (;;) { const m = await c.next(); if (m && m.event === "aceInstallProgress" && m.step === "models") break; }
    assert.equal((await c.cmd({ op: "aceInstallCancel" })).ok, true);
    ev = await installEnd(c);
    assert.equal(ev[ev.length - 1].event, "aceInstallError");
    assert.equal(ev[ev.length - 1].code, "cancelled");
    assert.equal((await c.cmd({ op: "aceInstallCancel" })).code, "notrunning");
    // Uninstall: only what the installer put there
    fs.writeFileSync(path.join(ace, "mine.txt"), "keep me");
    assert.equal((await c.cmd({ op: "aceUninstall" })).ok, true);
    assert.deepEqual(fs.readdirSync(ace), ["mine.txt"]);
    st = await c.cmd({ op: "aceStatus" });
    assert.equal(st.installed, false);
    assert.equal(st.install.state, "idle");
    c.close();
  } finally {
    b.p.kill();
    s.srv.closeAllConnections();
    s.srv.close();
  }
});
