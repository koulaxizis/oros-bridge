// Files nearby (0.19.0, DESIGN decision 26): LocalSend v2 end to end against
// a fake LocalSend device written here (UDP announcements, the HTTP routes,
// and an HTTPS one with its own self-signed certificate when openssl is
// there). The bridge announces to the fake by unicast (--nearby-peer), so
// the test needs no multicast.
//   OROS_BRIDGE=<oros-bridge> node --test tests/nearby.test.js
"use strict";
const test = require("node:test");
const assert = require("node:assert/strict");
const { spawn, execFileSync } = require("node:child_process");
const crypto = require("node:crypto");
const dgram = require("node:dgram");
const fs = require("node:fs");
const http = require("node:http");
const https = require("node:https");
const net = require("node:net");
const os = require("node:os");
const path = require("node:path");
const { Client } = require("./wsclient");

const BRIDGE = process.env.OROS_BRIDGE;
const ORIGIN = "http://test.local";
let proc, port, out = "", dir, inbox, token, bport;

function freePort() {
  return new Promise((res) => { const s = net.createServer().listen(0, "127.0.0.1", () => { const p = s.address().port; s.close(() => res(p)); }); });
}

// ---------- the fake LocalSend device ----------
class Peer {
  constructor({ secure, fingerprint, answer = "accept" }) {
    this.secure = secure;
    this.fp = fingerprint || "peer-" + crypto.randomBytes(8).toString("hex");
    this.answer = answer;
    this.prepared = [];
    this.uploads = {};
    this.cancelled = 0;
  }
  info(announce) {
    const j = { alias: this.secure ? "Fake Phone (secure)" : "Fake Phone", version: "2.1", deviceModel: "Pixel <b>", deviceType: "mobile",
      fingerprint: this.fp, port: this.port, protocol: this.secure ? "https" : "http", download: false };
    if (announce !== undefined) j.announce = announce;
    return j;
  }
  async start(tls) {
    this.port = await freePort();
    const handler = (req, res) => {
      const chunks = [];
      req.on("data", (d) => chunks.push(d));
      req.on("end", () => {
        const u = new URL(req.url, "http://x");
        const body = Buffer.concat(chunks);
        if (u.pathname === "/api/localsend/v2/info") { res.end(JSON.stringify(this.info())); return; }
        if (u.pathname === "/api/localsend/v2/prepare-upload") {
          const j = JSON.parse(body);
          this.prepared.push({ j, pin: u.searchParams.get("pin") });
          if (this.answer === "decline") { res.statusCode = 403; res.end(); return; }
          if (this.answer === "pin" && u.searchParams.get("pin") !== "1234") { res.statusCode = 401; res.end(); return; }
          const files = {};
          for (const id of Object.keys(j.files)) if (!(this.answer === "partial" && id === "f1")) files[id] = "tok-" + id;
          this.session = "sess-" + crypto.randomBytes(4).toString("hex");
          res.setHeader("Content-Type", "application/json");
          res.end(JSON.stringify({ sessionId: this.session, files }));
          return;
        }
        if (u.pathname === "/api/localsend/v2/upload") {
          const id = u.searchParams.get("fileId");
          if (u.searchParams.get("sessionId") !== this.session || u.searchParams.get("token") !== "tok-" + id) { res.statusCode = 403; res.end(); return; }
          this.uploads[id] = body;
          res.end();
          return;
        }
        if (u.pathname === "/api/localsend/v2/cancel") { this.cancelled++; res.end(); return; }
        res.statusCode = 404;
        res.end();
      });
    };
    this.server = tls ? https.createServer(tls, handler) : http.createServer(handler);
    await new Promise((r) => this.server.listen(this.port, "127.0.0.1", r));
    this.udp = dgram.createSocket("udp4");
    this.heard = [];
    this.udp.on("message", (m, rinfo) => {
      const j = JSON.parse(m);
      this.heard.push(j);
      if (j.announce) this.udp.send(JSON.stringify(this.info(false)), rinfo.port, rinfo.address);
    });
    await new Promise((r) => this.udp.bind(this.port, "127.0.0.1", r));
  }
  announce() { this.udp.send(JSON.stringify(this.info(true)), bport, "127.0.0.1"); }
  stop() { this.server.close(); this.udp.close(); }
}

let peer, secure, impostor, tlsOpts;
function makeCert() {
  try {
    const d = fs.mkdtempSync(path.join(os.tmpdir(), "oros-ls-cert-"));
    execFileSync("openssl", ["req", "-x509", "-newkey", "rsa:2048", "-nodes", "-keyout", path.join(d, "k.pem"), "-out", path.join(d, "c.pem"),
      "-days", "2", "-subj", "/CN=LocalSend User"], { stdio: "ignore", timeout: 20000 });
    const cert = fs.readFileSync(path.join(d, "c.pem")), key = fs.readFileSync(path.join(d, "k.pem"));
    return { cert, key, fp: new crypto.X509Certificate(cert).fingerprint256.replace(/:/g, "") };
  } catch { return null; }
}

test.before(async () => {
  dir = fs.mkdtempSync(path.join(os.tmpdir(), "oros-nearby-"));
  inbox = path.join(dir, "inbox");
  bport = await freePort();
  peer = new Peer({ secure: false });
  await peer.start();
  tlsOpts = makeCert();
  if (tlsOpts) {
    secure = new Peer({ secure: true, fingerprint: tlsOpts.fp });
    await secure.start({ cert: tlsOpts.cert, key: tlsOpts.key });
    impostor = new Peer({ secure: true, fingerprint: "AA".repeat(32) });   // a certificate that is not the announced one
    impostor.secure = true;
    await impostor.start({ cert: tlsOpts.cert, key: tlsOpts.key });
  }
  const args = ["--console", "--port", "0", "--config-dir", dir, "--allow-origin", ORIGIN, "--nearby-port", String(bport),
    "--nearby-dir", inbox, "--nearby-peer", "127.0.0.1:" + peer.port];
  if (secure) args.push("--nearby-peer", "127.0.0.1:" + secure.port, "--nearby-peer", "127.0.0.1:" + impostor.port);
  proc = spawn(BRIDGE, args, { stdio: ["ignore", "pipe", "inherit"] });
  // each step says where it stopped, with what the bridge printed (a CI log is all there is)
  const within = (what, ms, p) => Promise.race([p, new Promise((_, rej) => setTimeout(() => rej(new Error(what + " took over " + ms + " ms; bridge said:\n" + out)), ms).unref())]);
  await within("start", 20000, new Promise((res, rej) => {
    proc.on("exit", (c) => rej(new Error("bridge exited " + c)));
    proc.stdout.on("data", (d) => {
      out += d;
      const m = /ready on 127\.0\.0\.1:(\d+)/.exec(out);
      if (m && !port) { port = +m[1]; res(); }
    });
  }));
  const c = await within("connect", 10000, Client.open({ origin: ORIGIN, at: port }));
  await within("pair request", 10000, c.cmd({ op: "pair" }));
  await within("pairing code", 10000, new Promise((r) => { const t = setInterval(() => { if (/Pairing code: \d{6}/.test(out)) { clearInterval(t); r(); } }, 25); }));
  token = (await within("pair", 10000, c.cmd({ op: "pair", code: /Pairing code: (\d{6})/.exec(out)[1] }))).token;
  c.close();
});
test.after(() => {
  if (proc) proc.kill();
  for (const p of [peer, secure, impostor]) if (p) p.stop();
});

async function paired() {
  const c = await Client.open({ origin: ORIGIN, at: port });
  assert.equal((await c.cmd({ op: "auth", token })).ok, true);
  return c;
}
async function event(c, name, pred = () => true) {
  for (;;) {
    const m = await c.next();
    if (m && !Buffer.isBuffer(m) && m.event === name && pred(m)) return m;
  }
}
// a request to the bridge as a LocalSend device does it
function ls(method, p, body) {
  return new Promise((res, rej) => {
    const data = body === undefined ? null : Buffer.isBuffer(body) ? body : Buffer.from(JSON.stringify(body));
    const r = http.request({ host: "127.0.0.1", port: bport, method, path: p, headers: data ? { "Content-Length": data.length } : {} }, (a) => {
      const ch = [];
      a.on("data", (d) => ch.push(d));
      a.on("end", () => res({ status: a.statusCode, body: Buffer.concat(ch).toString() }));
    });
    r.on("error", rej);
    if (data) r.write(data);
    r.end();
  });
}
const sender = { alias: "Anna's phone", version: "2.1", deviceModel: "Samsung", deviceType: "mobile", fingerprint: "sender-fp", port: 1, protocol: "https", download: false };

test("nearby: off at first, a page turns it on, the setting is kept", async () => {
  const c = await paired();
  const s = await c.cmd({ op: "nearby" });
  assert.equal(s.ok, true);
  assert.equal(s.state, "off");
  assert.equal(s.folder, inbox);
  assert.match(s.alias, /^orOS · /);
  assert.equal((await ls("GET", "/api/localsend/v2/info").catch(() => ({ status: 0 }))).status, 0);   // nothing listens yet
  assert.equal((await c.cmd({ op: "nearbySet", on: "yes" })).ok, false);
  assert.equal((await c.cmd({ op: "nearbySet", on: true })).state, "on");
  assert.equal(JSON.parse(fs.readFileSync(path.join(dir, "config.json"))).nearby.on, true);
  const i = await ls("GET", "/api/localsend/v2/info");
  assert.equal(i.status, 200);
  const j = JSON.parse(i.body);
  assert.equal(j.protocol, "http");
  assert.equal(j.port, bport);
  assert.equal(j.deviceModel, "orOS");
  assert.equal((await ls("GET", "/other")).status, 404);
  c.close();
});

test("nearby: devices are heard, answered, and listed without addresses", async () => {
  const c = await paired();
  peer.announce();
  await new Promise((r) => setTimeout(r, 300));
  assert.ok(peer.heard.some((h) => h.announce === false && h.fingerprint), "the bridge answered the announcement");
  const d = await c.cmd({ op: "nearbyDevices", full: true });
  assert.ok(peer.heard.some((h) => h.announce === true), "the bridge announced itself");
  const f = d.devices.find((x) => x.alias === "Fake Phone");
  assert.ok(f, JSON.stringify(d.devices));
  assert.equal(f.type, "mobile");
  assert.equal(f.model, "Pixel <b>");
  assert.equal(f.secure, false);
  assert.equal(f.ip, undefined);
  assert.equal(f.fingerprint, undefined);
  assert.match(f.id, /^[0-9a-f]{16}$/);
  // register (the HTTP way to answer) also adds a device, and its own fingerprint never
  const r = await ls("POST", "/api/localsend/v2/register", Object.assign({}, sender, { alias: "Registered" }));
  assert.equal(r.status, 200);
  assert.equal(JSON.parse(r.body).protocol, "http");
  const me = JSON.parse((await ls("GET", "/api/localsend/v2/info")).body);
  await ls("POST", "/api/localsend/v2/register", Object.assign({}, sender, { alias: "Myself", fingerprint: me.fingerprint }));
  const list = (await c.cmd({ op: "nearbyDevices" })).devices;
  assert.ok(list.some((x) => x.alias === "Registered"));
  assert.ok(!list.some((x) => x.alias === "Myself"));
  assert.equal((await ls("POST", "/api/localsend/v2/register", { alias: "x" })).status, 200);   // not a device: ignored
  c.close();
});

test("nearby: a transfer is asked in orOS, then the files land and can be read", async () => {
  const c = await paired();
  const a = Buffer.from("hello from the phone\n"), b = crypto.randomBytes(300000);
  const body = { info: sender, files: {
    one: { id: "one", fileName: "note.txt", size: a.length, fileType: "text/plain", sha256: crypto.createHash("sha256").update(a).digest("hex") },
    two: { id: "two", fileName: "../../Photos/CON.jpg", size: b.length, fileType: "image/jpeg" },
  } };
  const prep = ls("POST", "/api/localsend/v2/prepare-upload", body);
  const ask = await event(c, "nearbyAsk");
  assert.equal(ask.from.alias, "Anna's phone");
  assert.equal(ask.count, 2);
  assert.equal(ask.total, a.length + b.length);
  assert.deepEqual(ask.files.map((f) => f.name), ["note.txt", "Photos/_CON.jpg"]);
  // a second sender while the person decides
  assert.equal((await ls("POST", "/api/localsend/v2/prepare-upload", body)).status, 409);
  assert.equal((await c.cmd({ op: "nearbyAnswer", ask: ask.ask, accept: true })).ok, true);
  const p = await prep;
  assert.equal(p.status, 200);
  const j = JSON.parse(p.body);
  assert.equal(Object.keys(j.files).length, 2);
  // wrong token, wrong session
  assert.equal((await ls("POST", `/api/localsend/v2/upload?sessionId=${j.sessionId}&fileId=one&token=nope`, a)).status, 403);
  assert.equal((await ls("POST", `/api/localsend/v2/upload?sessionId=other&fileId=one&token=${j.files.one}`, a)).status, 409);
  assert.equal((await ls("POST", `/api/localsend/v2/upload?sessionId=${j.sessionId}&fileId=one&token=${j.files.one}`, a)).status, 200);
  const f1 = await event(c, "nearbyFile");
  assert.equal(f1.file.name, "note.txt");
  // the same file twice: refused
  assert.equal((await ls("POST", `/api/localsend/v2/upload?sessionId=${j.sessionId}&fileId=one&token=${j.files.one}`, a)).status, 403);
  assert.equal((await ls("POST", `/api/localsend/v2/upload?sessionId=${j.sessionId}&fileId=two&token=${j.files.two}`, b)).status, 200);
  const f2 = await event(c, "nearbyFile");
  assert.equal(f2.file.name, "Photos/_CON.jpg");
  const done = await event(c, "nearbyDone");
  assert.equal(done.received, 2);
  assert.deepEqual(fs.readFileSync(path.join(inbox, "note.txt")), a);
  assert.deepEqual(fs.readFileSync(path.join(inbox, "Photos", "_CON.jpg")), b);
  assert.ok(!fs.readdirSync(inbox).some((n) => n.endsWith(".part")));
  // read back in blocks
  let got = Buffer.alloc(0);
  while (got.length < b.length) {
    const id = (c.id = (c.id || 0) + 1);
    c.send(JSON.stringify({ id, op: "nearbyRead", key: f2.file.key, offset: got.length, length: 100000 }), 1);
    let bin;
    for (;;) { const m = await c.next(); if (Buffer.isBuffer(m)) bin = m; else if (m.id === id) { assert.equal(m.ok, true); break; } }
    assert.equal(bin.slice(0, 4).toString(), "ORF1");
    got = Buffer.concat([got, bin.slice(12)]);
  }
  assert.deepEqual(got, b);
  const list = (await c.cmd({ op: "nearby" })).received;
  assert.equal(list[0].key, f2.file.key);
  assert.equal(list[0].from, "Anna's phone");
  assert.equal(list[0].path, undefined);
  // the same name again gets a new name; a changed file is not read
  fs.writeFileSync(path.join(inbox, "note.txt"), "changed!");
  const r = await c.cmd({ op: "nearbyRead", key: f1.file.key });
  assert.equal(r.code, "changed");
  assert.equal((await c.cmd({ op: "nearbyRead", key: "zz" })).ok, false);
  c.close();
});

test("nearby: no, no answer, a checksum that does not match, and a cancel", async () => {
  const c = await paired();
  const a = Buffer.from("abc");
  const body = (name, sha) => ({ info: sender, files: { x: { id: "x", fileName: name, size: a.length, sha256: sha } } });
  let prep = ls("POST", "/api/localsend/v2/prepare-upload", body("no.txt"));
  let ask = await event(c, "nearbyAsk");
  await c.cmd({ op: "nearbyAnswer", ask: ask.ask, accept: false });
  assert.equal((await prep).status, 403);
  assert.equal((await c.cmd({ op: "nearbyAnswer", ask: ask.ask, accept: true })).code, "gone");
  // a wrong checksum
  prep = ls("POST", "/api/localsend/v2/prepare-upload", body("bad.txt", "0".repeat(64)));
  ask = await event(c, "nearbyAsk");
  await c.cmd({ op: "nearbyAnswer", ask: ask.ask, accept: true });
  let j = JSON.parse((await prep).body);
  assert.equal((await ls("POST", `/api/localsend/v2/upload?sessionId=${j.sessionId}&fileId=x&token=${j.files.x}`, a)).status, 422);
  assert.ok(!fs.existsSync(path.join(inbox, "bad.txt")));
  await event(c, "nearbyDone", (m) => m.ask === ask.ask);
  // the sender cancels
  prep = ls("POST", "/api/localsend/v2/prepare-upload", body("later.txt"));
  ask = await event(c, "nearbyAsk");
  await c.cmd({ op: "nearbyAnswer", ask: ask.ask, accept: true });
  j = JSON.parse((await prep).body);
  assert.equal((await ls("POST", `/api/localsend/v2/cancel?sessionId=${j.sessionId}`)).status, 200);
  assert.equal((await event(c, "nearbyCancelled", (m) => m.ask === ask.ask)).reason, "sender");
  assert.equal((await ls("POST", `/api/localsend/v2/upload?sessionId=${j.sessionId}&fileId=x&token=${j.files.x}`, a)).status, 403);
  // bad bodies
  assert.equal((await ls("POST", "/api/localsend/v2/prepare-upload", { info: sender })).status, 400);
  assert.equal((await ls("POST", "/api/localsend/v2/prepare-upload", { info: sender, files: { x: { fileName: "a", size: -1 } } })).status, 400);
  assert.equal((await ls("POST", "/api/localsend/v2/prepare-upload", Buffer.from("not json"))).status, 400);
  c.close();
  // nobody in orOS: no
  await new Promise((r) => setTimeout(r, 200));
  assert.equal((await ls("POST", "/api/localsend/v2/prepare-upload", body("alone.txt"))).status, 403);
});

async function sendTo(c, dev, files, extra = {}) {
  const s = await c.cmd(Object.assign({ op: "nearbySend", device: dev, files: files.map((f) => ({ name: f.name, size: f.data.length, type: "text/plain" })) }, extra));
  assert.equal(s.ok, true, JSON.stringify(s));
  const st = await event(c, "nearbySendState", (m) => m.send === s.send);
  if (st.state !== "accepted") return { st };
  const sent = [];
  for (const i of st.files) {
    const data = files[i].data;
    for (let off = 0; off < data.length || (off === 0 && data.length === 0); off += 65536) {
      const part = data.slice(off, off + 65536);
      const b = Buffer.alloc(16 + part.length);
      b.write("ORN1", 0); b.writeUInt32LE(s.send, 4); b.writeUInt32LE(i, 8); b.writeUInt32LE(off, 12);
      part.copy(b, 16);
      c.send(b, 2);
      await event(c, "nearbyPut", (m) => m.send === s.send && m.file === i);
      if (data.length === 0) break;
    }
    sent.push(await event(c, "nearbySent", (m) => m.send === s.send && m.file === i));
  }
  const done = await event(c, "nearbySendDone", (m) => m.send === s.send);
  return { st, sent, done };
}

test("nearby: send to a device over http, a no, a pin, and part accepted", async () => {
  const c = await paired();
  const dev = (await c.cmd({ op: "nearbyDevices", full: true })).devices.find((x) => x.alias === "Fake Phone").id;
  const files = [{ name: "a.txt", data: Buffer.from("first") }, { name: "dir/b.bin", data: crypto.randomBytes(200000) }, { name: "empty.txt", data: Buffer.alloc(0) }];
  const r = await sendTo(c, dev, files);
  assert.deepEqual(r.done.sent, [0, 1, 2]);
  const prep = peer.prepared.at(-1).j;
  assert.equal(prep.info.protocol, "http");
  assert.equal(prep.files.f1.fileName, "dir/b.bin");
  assert.equal(prep.files.f1.size, 200000);
  assert.deepEqual(peer.uploads.f0, files[0].data);
  assert.deepEqual(peer.uploads.f1, files[1].data);
  assert.equal(peer.uploads.f2.length, 0);
  peer.answer = "decline";
  assert.equal((await sendTo(c, dev, files.slice(0, 1))).st.state, "declined");
  peer.answer = "pin";
  assert.equal((await sendTo(c, dev, files.slice(0, 1))).st.code, "pin");
  assert.equal((await sendTo(c, dev, files.slice(0, 1), { pin: "1234" })).done.sent.length, 1);
  assert.equal((await c.cmd({ op: "nearbySend", device: dev, files: [{ name: "a", size: 1 }], pin: "12 34" })).ok, false);
  peer.answer = "partial";
  peer.uploads = {};
  const p = await sendTo(c, dev, files.slice(0, 2));
  assert.deepEqual(p.st.files, [0]);
  assert.deepEqual(p.done.sent, [0]);
  assert.equal(peer.uploads.f1, undefined);
  peer.answer = "accept";
  // blocks out of order and for unknown transfers are refused
  const s = await c.cmd({ op: "nearbySend", device: dev, files: [{ name: "o.txt", size: 10 }] });
  await event(c, "nearbySendState", (m) => m.send === s.send);
  const b = Buffer.alloc(16 + 5);
  b.write("ORN1", 0); b.writeUInt32LE(s.send, 4); b.writeUInt32LE(0, 8); b.writeUInt32LE(5, 12);
  c.send(b, 2);
  assert.equal((await event(c, "nearbySent", (m) => m.send === s.send)).code, "block");
  assert.equal((await c.cmd({ op: "nearbyCancel", send: s.send })).ok, true);
  await new Promise((r) => setTimeout(r, 300));
  assert.ok(peer.cancelled >= 1);
  assert.equal((await c.cmd({ op: "nearbySend", device: "0000000000000000", files: [{ name: "a", size: 1 }] })).code, "notfound");
  c.close();
});

test("nearby: send over https only to the certificate the device announced", { skip: !makeCert() && "no openssl" }, async () => {
  const c = await paired();
  secure.announce();
  impostor.announce();
  await new Promise((r) => setTimeout(r, 300));
  const devs = (await c.cmd({ op: "nearbyDevices" })).devices;
  // both announce the same alias: the device id is the start of the SHA-256 of the fingerprint
  const goodId = crypto.createHash("sha256").update(tlsOpts.fp).digest("hex").slice(0, 16);
  const good = devs.find((x) => x.id === goodId && x.secure);
  assert.ok(good);
  const files = [{ name: "s.txt", data: crypto.randomBytes(150000) }];
  const r = await sendTo(c, good.id, files);
  assert.deepEqual(r.done.sent, [0]);
  assert.deepEqual(secure.uploads.f0, files[0].data);
  // same alias, another fingerprint: the device with this certificate is not it
  const badId = crypto.createHash("sha256").update(impostor.fp).digest("hex").slice(0, 16);
  const bad = devs.find((x) => x.secure && x.id === badId);
  assert.ok(bad);
  const before = impostor.prepared.length;
  const r2 = await sendTo(c, bad.id, files);
  assert.equal(r2.st.state, "failed");
  assert.equal(r2.st.code, "fingerprint");
  assert.equal(impostor.prepared.length, before, "no file name reached it");
  c.close();
});

test("nearby: off again closes the port", async () => {
  const c = await paired();
  assert.equal((await c.cmd({ op: "nearbySet", on: false })).state, "off");
  assert.equal((await ls("GET", "/api/localsend/v2/info").catch(() => ({ status: 0 }))).status, 0);
  assert.equal((await c.cmd({ op: "nearbySend", device: "x", files: [] })).code, "off");
  c.close();
});
