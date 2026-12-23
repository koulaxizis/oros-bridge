// Cameras (0.19.0, TETHER-1) end to end through a stand-in libgphoto2.so.6
// (tests/fake_gphoto2.c, found by LD_LIBRARY_PATH), so no camera is needed
// and the real dlopen path runs.
//   OROS_BRIDGE=<oros-bridge> OROS_FAKE_GPHOTO2=<dir of libgphoto2.so.6> node --test tests/camera.test.js
"use strict";
const test = require("node:test");
const assert = require("node:assert/strict");
const { spawn } = require("node:child_process");
const fs = require("node:fs");
const os = require("node:os");
const path = require("node:path");
const { Client } = require("./wsclient");

const BRIDGE = process.env.OROS_BRIDGE, FAKE = process.env.OROS_FAKE_GPHOTO2;
const ORIGIN = "http://test.local";
const SKIP = process.platform === "win32" ? "libgphoto2 is Linux only" : (!BRIDGE || !FAKE ? "OROS_BRIDGE and OROS_FAKE_GPHOTO2 are needed" : false);

let dir, keepDir;
const bridges = [];

async function start(env) {
  const cfg = fs.mkdtempSync(path.join(dir, "cfg-"));
  const p = spawn(BRIDGE, ["--console", "--port", "0", "--config-dir", cfg, "--allow-origin", ORIGIN, "--camera-dir", keepDir],
    { stdio: ["ignore", "pipe", "inherit"], env: Object.assign({}, process.env, { LD_LIBRARY_PATH: FAKE }, env || {}) });
  bridges.push(p);
  let out = "", port = 0;
  await new Promise((res, rej) => {
    p.on("exit", (c) => rej(new Error("bridge exited " + c)));
    p.stdout.on("data", (d) => {
      out += d;
      const m = /ready on 127\.0\.0\.1:(\d+)/.exec(out);
      if (m && !port) { port = +m[1]; res(); }
    });
  });
  const c = await Client.open({ origin: ORIGIN, at: port });
  await c.cmd({ op: "pair" });
  await new Promise((r) => { const t = setInterval(() => { if (/Pairing code: \d{6}/.test(out)) { clearInterval(t); r(); } }, 25); });
  const code = /Pairing code: (\d{6})/.exec(out)[1];
  await c.cmd({ op: "pair", code });
  c.port = port;
  return c;
}
// A photo: the reply, the ORC1 frames and the event, in whatever order they come.
async function shoot(c, o) {
  const id = (c.id = (c.id || 0) + 1);
  c.send(JSON.stringify(Object.assign({ id, op: "cameraShoot" }, o)), 1);
  let reply = null, ev = null;
  const parts = [];
  while (!reply || (reply.ok && !ev)) {
    const m = await c.next();
    if (Buffer.isBuffer(m)) {
      assert.equal(m.subarray(0, 4).toString(), "ORC1");
      parts.push({ shot: m.readUInt32LE(4), off: m.readUInt32LE(8), total: m.readUInt32LE(12), data: m.subarray(16) });
    } else if (m && m.id === id) reply = m;
    else if (m && (m.event === "cameraShot" || m.event === "cameraError")) ev = m;
  }
  return { reply, ev, parts };
}

test.before(() => {
  if (SKIP) return;
  dir = fs.mkdtempSync(path.join(os.tmpdir(), "oros-camera-"));
  keepDir = path.join(dir, "orOS Tether");
});
test.after(() => { bridges.forEach((p) => p.kill()); });

test("hello says camera; the cameras on USB are listed, not before pairing", { skip: SKIP }, async () => {
  const c = await start();
  const r = await c.cmd({ op: "cameras" });
  assert.equal(r.ok, true);
  assert.deepEqual(r.cameras.map((x) => x.id), ["Test Camera A@usb:001,004", "Test Camera B@usb:001,005"], "a disk is not a camera port");
  assert.deepEqual(r.missing, []);
  const u = await Client.open({ origin: ORIGIN, at: c.port });
  const hello = await u.next();
  assert.equal(hello.event, "hello");
  assert.equal(hello.camera, true);
  assert.equal((await u.cmd({ op: "cameras" })).ok, false, "not before pairing");
  assert.equal((await u.cmd({ op: "cameraShoot", camera: "Test Camera A@usb:001,004" })).ok, false);
  u.close();
  c.close();
});

test("settings: ISO, aperture and shutter with their choices", { skip: SKIP }, async () => {
  const c = await start();
  const r = await c.cmd({ op: "cameraSettings", camera: "Test Camera B@usb:001,005" });
  assert.equal(r.ok, true);
  const by = Object.fromEntries(r.settings.map((s) => [s.key, s]));
  assert.deepEqual(by.iso.choices, ["100", "200", "400", "800"]);
  assert.equal(by.aperture.name, "f-number");
  assert.equal(by.shutter.value, "1/125");
  c.close();
});

test("a photo comes whole in frames, with the settings asked, and a copy is kept", { skip: SKIP }, async () => {
  const c = await start();
  const { reply, ev, parts } = await shoot(c, { camera: "Test Camera A@usb:001,004", set: { iso: "400", aperture: "f/5.6", shutter: "1/9999" } });
  assert.equal(reply.ok, true);
  assert.equal(ev.event, "cameraShot", JSON.stringify(ev));
  assert.equal(ev.shot, reply.shot);
  assert.equal(ev.name, "IMG_0001.JPG", "only the base name of the camera's file");
  assert.equal(ev.size, 3000000);
  assert.ok(parts.length >= 3, "more than one frame");
  const all = Buffer.concat(parts.sort((a, b) => a.off - b.off).map((p) => p.data));
  assert.equal(all.length, 3000000);
  // a value the camera does not offer (1/9999) is left as it was
  assert.match(all.subarray(0, 64).toString("latin1"), /^FAKE \.\.\/IMG_0001\.JPG 400 f\/5\.6 1\/125\|/);
  assert.equal(ev.kept, true);
  assert.equal(ev.folder, "orOS Tether");
  assert.ok(fs.readFileSync(path.join(keepDir, "IMG_0001.JPG")).equals(all));
  c.close();
});

test("the same name again is kept beside the first, never over it", { skip: SKIP }, async () => {
  fs.mkdirSync(keepDir, { recursive: true });
  fs.writeFileSync(path.join(keepDir, "IMG_0001.JPG.keep"), "x");
  const c = await start({ FAKE_GP_SIZE: "100" });
  // a new bridge process starts counting the fake camera's shots again
  const a = await shoot(c, { camera: "Test Camera A@usb:001,004" });
  assert.equal(a.ev.name, "IMG_0001.JPG");
  assert.ok(fs.existsSync(path.join(keepDir, "IMG_0001 (2).JPG")));
  assert.equal(fs.readFileSync(path.join(keepDir, "IMG_0001 (2).JPG")).length, 100);
  c.close();
});

test("a camera another program holds: the error says claimed; bad requests are refused", { skip: SKIP }, async () => {
  const c = await start({ FAKE_GP_CLAIM: "1" });
  const s = await shoot(c, { camera: "Test Camera A@usb:001,004" });
  assert.equal(s.ev.event, "cameraError");
  assert.equal(s.ev.code, "claimed");
  const st = await c.cmd({ op: "cameraSettings", camera: "Test Camera A@usb:001,004" });
  assert.equal(st.ok, false);
  assert.equal(st.code, "claimed");
  assert.equal((await c.cmd({ op: "cameraShoot", camera: "" })).ok, false);
  assert.equal((await c.cmd({ op: "cameraShoot", camera: "x@usb:1", set: { flash: "on" } })).ok, false);
  assert.equal((await c.cmd({ op: "cameraShoot", camera: "x@usb:1", set: { iso: 400 } })).ok, false);
  c.close();
});

test("without libgphoto2 the list says nogphoto2 and nothing breaks", { skip: SKIP }, async () => {
  const c = await start({ LD_LIBRARY_PATH: path.join(dir, "nothing-here") });
  const r = await c.cmd({ op: "cameras" });
  if (r.missing.length) {
    assert.equal(r.missing[0].code, "nogphoto2");
    assert.deepEqual(r.cameras, []);
  } else {
    // a real libgphoto2 is installed on this computer: its list is whatever it finds
    assert.ok(Array.isArray(r.cameras));
  }
  c.close();
});
