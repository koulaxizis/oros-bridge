// Windows plugins through yabridge and Wine (orOS Live USB, 0.14.0): the
// test CLAP (tests/test_plugins.c) built for Windows, bridged by yabridgectl,
// must be found by a scan and sound exactly like the Linux build.
//   OROS_BRIDGE=<oros-bridge> OROS_YABRIDGE_PLUGINS=<yabridge's ~/.clap> node --test tests/yabridge.test.js
// scripts/yabridge-ci.sh prepares Wine, yabridge and the folder (CI job
// "yabridge" in build.yml).
"use strict";
const test = require("node:test");
const assert = require("node:assert/strict");
const { spawn } = require("node:child_process");
const fs = require("node:fs");
const os = require("node:os");
const path = require("node:path");
const { Client } = require("./wsclient");

const BRIDGE = process.env.OROS_BRIDGE;
const PLUGINS = process.env.OROS_YABRIDGE_PLUGINS;
const ORIGIN = "http://test.local";
let proc, port, codeFile, token;

test.before(async () => {
  assert.ok(BRIDGE && PLUGINS, "set OROS_BRIDGE and OROS_YABRIDGE_PLUGINS");
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "oros-bridge-yab-"));
  fs.writeFileSync(path.join(dir, "config.json"), JSON.stringify({ folders: [PLUGINS] }));
  codeFile = path.join(dir, "code.txt");
  proc = spawn(BRIDGE, ["--console", "--port", "0", "--config-dir", dir, "--allow-origin", ORIGIN, "--code-file", codeFile],
    { stdio: ["ignore", "pipe", "inherit"] });
  let out = "";
  await new Promise((res, rej) => {
    proc.on("exit", (c) => rej(new Error("bridge exited " + c)));
    proc.stdout.on("data", (d) => {
      out += d;
      const m = /ready on 127\.0\.0\.1:(\d+)/.exec(out);
      if (m && !port) { port = +m[1]; res(); }
    });
  });
  const c = await Client.open({ origin: ORIGIN, at: port });
  await c.cmd({ op: "pair" });
  const end = Date.now() + 5000;
  while (!fs.existsSync(codeFile) && Date.now() < end) await new Promise((r) => setTimeout(r, 50));
  const r = await c.cmd({ op: "pair", code: fs.readFileSync(codeFile, "utf8").trim() });
  assert.equal(r.ok, true, r.error);
  token = r.token;
  c.close();
});
test.after(() => { if (proc) proc.kill(); });

async function paired() {
  const c = await Client.open({ origin: ORIGIN, at: port });
  assert.equal((await c.cmd({ op: "auth", token })).ok, true);
  return c;
}
const ramp = (n, k = 1) => Array.from({ length: n }, (_, i) => Math.fround(((i % 50) - 25) / 50 * k));
const close = (a, b, tol = 1e-6) => Math.abs(a - b) <= tol;

test("a scan finds the Windows CLAP through yabridge", { timeout: 300000 }, async () => {
  const c = await paired();
  const r = await c.cmd({ op: "scan", full: true });
  assert.equal(r.ok, true, r.error);
  const ids = r.plugins.map((p) => p.id).sort();
  assert.deepEqual(ids, ["clap:oros.test.gain", "clap:oros.test.sine"], "found: " + JSON.stringify(r.plugins));
  assert.ok(r.plugins.every((p) => p.path.includes("yabridge")), "from yabridge's folder");
  c.close();
});

test("the bridged effect sounds like the Linux build", { timeout: 300000 }, async () => {
  const c = await paired();
  const o = await c.cmd({ op: "open", plugin: "clap:oros.test.gain", sr: 48000, block: 256 });
  assert.equal(o.ok, true, o.error);
  assert.equal(o.latency, 32);
  const L = ramp(256), R = ramp(256, -1);
  const out = await c.render(o.h, [L, R], 256);
  assert.ok(Array.isArray(out), JSON.stringify(out));
  for (let i = 0; i < 256; i++) {
    assert.ok(close(out[0][i], i < 32 ? 0 : L[i - 32] * 0.5), "L " + i + ": " + out[0][i]);
    assert.ok(close(out[1][i], i < 32 ? 0 : R[i - 32] * 0.5), "R " + i + ": " + out[1][i]);
  }
  // state crosses the bridge both ways
  const quarter = Buffer.alloc(4); quarter.writeFloatLE(0.25);
  assert.equal((await c.cmd({ op: "setState", h: o.h, data: quarter.toString("base64") })).ok, true);
  const st = await c.cmd({ op: "getState", h: o.h });
  assert.equal(Buffer.from(st.data, "base64").readFloatLE(0), 0.25);
  assert.equal((await c.cmd({ op: "close", h: o.h })).ok, true);
  c.close();
});

test("the bridged instrument plays a note at its frame", { timeout: 300000 }, async () => {
  const c = await paired();
  const o = await c.cmd({ op: "open", plugin: "clap:oros.test.sine", sr: 48000, block: 1024 });
  assert.equal(o.ok, true, o.error);
  const out = await c.render(o.h, [], 1024, [[100, 0x90, 69, 127], [900, 0x80, 69, 0]]);
  assert.ok(Array.isArray(out), JSON.stringify(out));
  for (let i = 0; i < 100; i++) assert.equal(out[0][i], 0, "silent before the note " + i);
  assert.ok(out[0].slice(100, 900).some((v) => Math.abs(v) > 0.1), "the note sounds");
  assert.equal((await c.cmd({ op: "close", h: o.h })).ok, true);
  c.close();
});
