// ACE-Step on this computer (0.15.0, DESIGN decision 24), end to end: a real
// bridge runs tests/fake_ace_worker.py (the worker's protocol without ACE)
// for the job, progress, source and result blocks, cancel, failures, a
// worker that dies, other pages and the limits; then the real built-in
// worker's approval gate, which runs without ACE installed.
//   OROS_BRIDGE=<oros-bridge> OROS_PYTHON=<python> node --test tests/ace.test.js
"use strict";
const test = require("node:test");
const assert = require("node:assert/strict");
const { spawn } = require("node:child_process");
const crypto = require("node:crypto");
const fs = require("node:fs");
const os = require("node:os");
const path = require("node:path");
const { Client } = require("./wsclient.js");

const BRIDGE = process.env.OROS_BRIDGE;
const PYTHON = process.env.OROS_PYTHON || (process.platform === "win32" ? "python" : "python3");
const ORIGIN = "http://test.local";
const FAKE = path.join(__dirname, "fake_ace_worker.py");
const REAL = path.join(__dirname, "..", "res", "ace_worker.py");

async function startBridge(extra) {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "oros-ace-"));
  const aceDir = path.join(dir, "ace");
  fs.mkdirSync(aceDir);
  const p = spawn(BRIDGE, ["--console", "--port", "0", "--config-dir", dir, "--allow-origin", ORIGIN, "--ace-dir", aceDir,
    "--ace-python", PYTHON].concat(extra), { stdio: ["ignore", "pipe", "inherit"] });
  let out = "";
  const port = await new Promise((res, rej) => {
    p.on("exit", (c) => rej(new Error("bridge exited " + c)));
    p.stdout.on("data", (d) => { out += d; const m = /ready on 127\.0\.0\.1:(\d+)/.exec(out); if (m) res(+m[1]); });
  });
  const b = { p, dir, aceDir, port, out: () => out };
  b.page = async () => {
    const c = await Client.open({ origin: ORIGIN, at: port });
    assert.equal((await c.cmd({ op: "pair" })).shown, true);
    let code;
    for (let i = 0; i < 80 && !code; i++) { await new Promise((r) => setTimeout(r, 25)); const all = out.match(/Pairing code: (\d{6})/g); code = all && all[all.length - 1].slice(-6); }
    const r = await c.cmd({ op: "pair", code });
    assert.equal(r.ok, true);
    out = out.replace(/Pairing code: \d{6}/g, "");
    return keep(c);
  };
  return b;
}

// Client.cmd skips the events that come before its answer; here they are
// kept for c.next, since a job's events may come before the answer that made them.
function keep(c) {
  const raw = c.next.bind(c), kept = [];
  c.next = () => (kept.length ? Promise.resolve(kept.shift()) : raw());
  c.cmd = async (o) => {
    const id = (c.id = (c.id || 0) + 1);
    c.send(JSON.stringify(Object.assign({ id }, o)), 1);
    for (;;) {
      const m = await raw();
      if (m && m.id === id) return m;
      if (m && m.event) kept.push(m);
    }
  };
  return c;
}

// events for a job until it is done or fails
async function until(c, job) {
  const seen = [];
  for (;;) {
    const m = await c.next();
    if (Buffer.isBuffer(m) || !m.event || m.job !== job) continue;
    seen.push(m);
    if (m.event === "aceDone" || m.event === "aceError") return seen;
  }
}
function srcBlock(job, offset, chans) {
  const n = chans[0].length, b = Buffer.alloc(20 + chans.length * n * 4);
  b.write("ORA1", 0); b.writeUInt32LE(job, 4); b.writeUInt32LE(offset, 8); b.writeUInt32LE(n, 12); b.writeUInt16LE(chans.length, 16);
  chans.forEach((ch, c) => ch.forEach((v, i) => b.writeFloatLE(v, 20 + (c * n + i) * 4)));
  return b;
}
async function readBack(c, job, offset, frames) {
  const id = (c.id = (c.id || 0) + 1);
  c.send(JSON.stringify({ id, op: "aceRead", job, offset, frames }), 1);
  let bin = null;
  for (;;) {
    const m = await c.next();
    if (Buffer.isBuffer(m)) bin = m;
    else if (m && m.id === id) return { r: m, bin };
  }
}
const lego = (o) => Object.assign({ task_type: "lego", model: "base", instruction: "Generate the bass track based on the audio context:",
  caption: "bass", duration: 1, seed: 5, audio_format: "wav" }, o);

let B;
test.before(async () => {
  assert.ok(BRIDGE, "set OROS_BRIDGE");
  B = await startBridge(["--ace-worker", FAKE]);
});
test.after(() => { if (B) B.p.kill(); });

test("ACE: hello says so, status before anything runs, nothing without pairing", async () => {
  const c = await Client.open({ origin: ORIGIN, at: B.port });
  const hello = await c.next();
  assert.equal(hello.ace, true);
  assert.equal((await c.cmd({ op: "aceStatus" })).error, "not paired");
  c.close();
  const p = await B.page();
  const st = await p.cmd({ op: "aceStatus" });
  assert.equal(st.ok, true);
  assert.equal(st.installed, true);
  assert.equal(st.running, false, "the worker starts with the first job");
  assert.equal(st.queue, 0);
  p.close();
});

test("ACE: a job with its source in blocks, progress, the sound back, then forgotten", async () => {
  const c = await B.page();
  const frames = 3000, L = [], R = [];
  for (let i = 0; i < frames; i++) { L.push(Math.sin(i / 10) * 0.8); R.push(i / frames); }
  const r = await c.cmd({ op: "aceRun", job: lego(), frames, channels: 2 });
  assert.equal(r.ok, true);
  const job = r.job;
  // out of order is refused, in order is taken
  c.send(srcBlock(job, 1000, [L.slice(1000, 2000), R.slice(1000, 2000)]), 2);
  const bad = await c.next();
  assert.equal(bad.event, "aceError");
  assert.equal(bad.code, "badblock");
  c.send(srcBlock(job, 0, [L.slice(0, 1000), R.slice(0, 1000)]), 2);
  c.send(srcBlock(job, 1000, [L.slice(1000), R.slice(1000)]), 2);
  const ev = await until(c, job);
  const done = ev[ev.length - 1];
  assert.equal(done.event, "aceDone", JSON.stringify(done));
  assert.equal(done.frames, frames);
  assert.equal(done.channels, 2);
  assert.equal(done.meta.seed, 5);
  assert.equal(done.meta.env, "1", "the worker runs offline (HF_HUB_OFFLINE)");
  const prog = ev.filter((e) => e.event === "aceProgress");
  assert.ok(prog.length >= 4);
  assert.equal(prog[0].stage, "start");
  assert.ok(prog.every((e, i) => i === 0 || e.pct >= prog[i - 1].pct), "progress only goes up");
  // read it back in two parts: half level, planar
  const a = await readBack(c, job, 0, 2000), b = await readBack(c, job, 2000, 5000);
  assert.equal(a.r.frames, 2000);
  assert.equal(b.r.frames, 1000, "the rest only");
  assert.equal(a.bin.slice(0, 4).toString(), "ORA1");
  assert.equal(a.bin.readUInt32LE(4), job);
  assert.equal(b.bin.readUInt32LE(8), 2000);
  const at = (blk, ch, i) => blk.readFloatLE(20 + (ch * blk.readUInt32LE(12) + i) * 4);
  for (const i of [0, 7, 1999]) {
    assert.ok(Math.abs(at(a.bin, 0, i) - L[i] * 0.5) < 1e-6);
    assert.ok(Math.abs(at(a.bin, 1, i) - R[i] * 0.5) < 1e-6);
  }
  assert.ok(Math.abs(at(b.bin, 1, 999) - R[2999] * 0.5) < 1e-6);
  const tmp = path.join(B.aceDir, "tmp");
  assert.deepEqual(fs.readdirSync(tmp).filter((n) => !n.startsWith("job-")), [], "no source or result file stays");
  assert.equal((await c.cmd({ op: "aceForget", job })).ok, true);
  assert.equal((await c.cmd({ op: "aceRead", job, offset: 0, frames: 10 })).code, "notfound");
  c.close();
});

test("ACE: text2music without source, one at a time, cancel queued and running", async () => {
  const c = await B.page();
  const slow = (await c.cmd({ op: "aceRun", job: lego({ task_type: "text2music", caption: "slow" }) })).job;
  const next = (await c.cmd({ op: "aceRun", job: lego({ task_type: "text2music", caption: "tune" }) })).job;
  const third = (await c.cmd({ op: "aceRun", job: lego({ task_type: "text2music", caption: "x" }) })).job;
  // wait until the slow one runs
  for (;;) { const m = await c.next(); if (m.event === "aceProgress" && m.job === slow && m.pct > 0) break; }
  const st = await c.cmd({ op: "aceStatus" });
  assert.equal(st.busy, slow);
  assert.equal(st.queue, 2);
  assert.equal(st.version, "fake");
  assert.deepEqual(st.models, ["turbo", "base"]);
  assert.equal((await c.cmd({ op: "aceCancel", job: third })).ok, true);
  assert.equal((await c.cmd({ op: "aceCancel", job: slow })).ok, true);
  const seen = {};
  while (Object.keys(seen).length < 3) {
    const m = await c.next();
    if ((m.event === "aceError" || m.event === "aceDone") && [slow, next, third].includes(m.job)) seen[m.job] = m;
  }
  assert.equal(seen[third].code, "cancelled");
  assert.equal(seen[slow].code, "cancelled");
  assert.equal(seen[next].event, "aceDone");
  assert.equal(seen[next].frames, 48000);
  c.close();
});

test("ACE: a failing job, a worker that dies, the next job starts it again", async () => {
  const c = await B.page();
  const f = (await c.cmd({ op: "aceRun", job: lego({ task_type: "text2music", caption: "fail" }) })).job;
  let ev = await until(c, f);
  assert.equal(ev[ev.length - 1].code, "failed");
  assert.equal(ev[ev.length - 1].error, "the model said no");
  const x = (await c.cmd({ op: "aceRun", job: lego({ task_type: "text2music", caption: "crash" }) })).job;
  ev = await until(c, x);
  assert.equal(ev[ev.length - 1].code, "stopped");
  assert.equal((await c.cmd({ op: "aceStatus" })).running, false);
  const y = (await c.cmd({ op: "aceRun", job: lego({ task_type: "text2music" }) })).job;
  ev = await until(c, y);
  assert.equal(ev[ev.length - 1].event, "aceDone");
  // aceStop: the models leave memory, the next job starts the worker again
  assert.equal((await c.cmd({ op: "aceStop" })).ok, true);
  for (let i = 0; i < 80 && (await c.cmd({ op: "aceStatus" })).running; i++) await new Promise((r) => setTimeout(r, 25));
  assert.equal((await c.cmd({ op: "aceStatus" })).running, false);
  c.close();
});

test("ACE: jobs belong to their page; a page that goes cancels its jobs; limits", async () => {
  const a = await B.page(), b = await B.page();
  const j = (await a.cmd({ op: "aceRun", job: lego({ task_type: "text2music", caption: "slow" }) })).job;
  assert.equal((await b.cmd({ op: "aceCancel", job: j })).code, "notfound");
  assert.equal((await b.cmd({ op: "aceRead", job: j, offset: 0, frames: 1 })).code, "notfound");
  a.close();   // its job stops
  for (let i = 0; i < 200; i++) {
    const st = await b.cmd({ op: "aceStatus" });
    if (!st.busy && !st.queue) break;
    await new Promise((r) => setTimeout(r, 50));
  }
  assert.equal((await b.cmd({ op: "aceStatus" })).busy, null);
  // bad jobs and sizes
  assert.equal((await b.cmd({ op: "aceRun", job: "x" })).ok, false);
  assert.equal((await b.cmd({ op: "aceRun", job: {} })).code, "badjob");
  assert.equal((await b.cmd({ op: "aceRun", job: lego(), frames: 48000 * 301, channels: 2 })).code, "badjob");
  assert.equal((await b.cmd({ op: "aceRun", job: lego(), frames: 10, channels: 3 })).code, "badjob");
  const ids = [];
  for (let i = 0; i < 8; i++) {
    const r = await b.cmd({ op: "aceRun", job: lego(), frames: 100, channels: 1 });   // waiting for sound: they wait
    assert.equal(r.ok, true);
    ids.push(r.job);
  }
  assert.equal((await b.cmd({ op: "aceRun", job: lego(), frames: 100, channels: 1 })).code, "full");
  b.send(srcBlock(ids[0], 0, [new Array(100).fill(0.5), new Array(100).fill(0.5)]), 2);
  const bad = await b.next();
  assert.equal(bad.code, "badblock", "the channels it said");
  for (const id of ids) assert.equal((await b.cmd({ op: "aceCancel", job: id })).ok, true);
  b.close();
});

test("ACE: no ACE installed answers notinstalled", async () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "oros-noace-"));
  const p = spawn(BRIDGE, ["--console", "--port", "0", "--config-dir", dir, "--allow-origin", ORIGIN], { stdio: ["ignore", "pipe", "inherit"] });
  let out = "";
  const port = await new Promise((res) => p.stdout.on("data", (d) => { out += d; const m = /ready on 127\.0\.0\.1:(\d+)/.exec(out); if (m) res(+m[1]); }));
  const c = keep(await Client.open({ origin: ORIGIN, at: port }));
  await c.cmd({ op: "pair" });
  let code;
  for (let i = 0; i < 80 && !code; i++) { await new Promise((r) => setTimeout(r, 25)); const m = /Pairing code: (\d{6})/.exec(out); code = m && m[1]; }
  assert.equal((await c.cmd({ op: "pair", code })).ok, true);
  const st = await c.cmd({ op: "aceStatus" });
  assert.equal(st.installed, false);
  assert.equal(st.dir, path.join(dir, "ace"));
  assert.equal((await c.cmd({ op: "aceRun", job: lego() })).code, "notinstalled");
  c.close();
  p.kill();
});

test("ACE: the built-in worker runs nothing without reviewed model code", async () => {
  const b = await startBridge(["--ace-worker", REAL]);
  try {
    const root = b.aceDir, ck = path.join(root, "ACE-Step-1.5", "checkpoints", "acestep-v15-turbo");
    fs.mkdirSync(ck, { recursive: true });
    const model = path.join(ck, "modeling.py");
    fs.writeFileSync(model, "# model code\n");
    const c = await b.page();
    const t2m = () => lego({ task_type: "text2music", model: "turbo", duration: 10 });
    let ev = await until(c, (await c.cmd({ op: "aceRun", job: t2m() })).job);
    assert.equal(ev[ev.length - 1].code, "unapproved", JSON.stringify(ev[ev.length - 1]));
    assert.match(ev[ev.length - 1].error, /approved-hashes\.txt is missing/);
    const hash = crypto.createHash("sha256").update(fs.readFileSync(model)).digest("hex");
    fs.writeFileSync(path.join(root, "approved-hashes.txt"), "# reviewed\n" + "0".repeat(64) + "  ACE-Step-1.5/checkpoints/acestep-v15-turbo/modeling.py\n");
    await c.cmd({ op: "aceStop" });   // the worker keeps an approval: start a new one
    for (let i = 0; i < 80 && (await c.cmd({ op: "aceStatus" })).running; i++) await new Promise((r) => setTimeout(r, 25));
    ev = await until(c, (await c.cmd({ op: "aceRun", job: t2m() })).job);
    assert.match(ev[ev.length - 1].error, /not the reviewed code/);
    fs.writeFileSync(path.join(root, "approved-hashes.txt"), hash + "  ACE-Step-1.5/checkpoints/acestep-v15-turbo/modeling.py\n");
    fs.writeFileSync(path.join(ck, "extra.py"), "# nobody read this\n");
    ev = await until(c, (await c.cmd({ op: "aceRun", job: t2m() })).job);
    assert.match(ev[ev.length - 1].error, /nobody reviewed/);
    fs.unlinkSync(path.join(ck, "extra.py"));
    // approved: it goes on to load ACE, which is not installed here
    ev = await until(c, (await c.cmd({ op: "aceRun", job: t2m() })).job);
    assert.ok(["noace", "nomodel"].includes(ev[ev.length - 1].code), JSON.stringify(ev[ev.length - 1]));
    const st = await c.cmd({ op: "aceStatus" });
    assert.ok(st.version, "the real worker said ready");
    c.close();
  } finally {
    b.p.kill();
  }
});
