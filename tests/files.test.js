// File rules (0.19.0, DESIGN decision 26): moving and copying files between
// watched folders for orOS Automations, never deleting or replacing, the log
// and its undo, the per-minute cap, listing old files and .sha256 checks.
//   OROS_BRIDGE=<oros-bridge> node --test tests/files.test.js
"use strict";
const test = require("node:test");
const assert = require("node:assert/strict");
const { spawn } = require("node:child_process");
const crypto = require("node:crypto");
const fs = require("node:fs");
const os = require("node:os");
const path = require("node:path");
const WsClient = require("./wsclient").Client;

const BRIDGE = process.env.OROS_BRIDGE;
const ORIGIN = "http://test.local";
const IS_WIN = process.platform === "win32";
const CAP = 12;   // OROS_BRIDGE_FILES_PER_MIN
const token = "f".repeat(32) + "0123456789abcdef0123456789abcdef";   // 64 characters, as the bridge gives
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

let proc, port, dir, down, docs, other;

async function startBridge(cfgDir) {
  const p = spawn(BRIDGE, ["--console", "--port", "0", "--config-dir", cfgDir, "--allow-origin", ORIGIN, "--watch", down, "--watch", docs],
    { stdio: ["ignore", "pipe", "inherit"], env: Object.assign({}, process.env, { OROS_BRIDGE_WATCH_MS: "100", OROS_BRIDGE_FILES_PER_MIN: String(CAP) }) });
  const at = await new Promise((res, rej) => {
    let o = "";
    p.on("exit", (code) => rej(new Error("bridge exited " + code)));
    p.stdout.on("data", (d) => { o += d; const m = /ready on 127\.0\.0\.1:(\d+)/.exec(o); if (m) res(+m[1]); });
  });
  return { p, at };
}

test.before(async () => {
  assert.ok(BRIDGE, "set OROS_BRIDGE");
  dir = fs.mkdtempSync(path.join(os.tmpdir(), "oros-bridge-files-"));
  down = path.join(dir, "Downloads"); docs = path.join(dir, "Documents"); other = path.join(dir, "elsewhere");
  for (const d of [down, docs, other]) fs.mkdirSync(d);
  fs.writeFileSync(path.join(dir, "config.json"), JSON.stringify({ tokens: [crypto.createHash("sha1").update("oros-bridge:" + token).digest("hex")] }));
  ({ p: proc, at: port } = await startBridge(dir));
});
test.after(() => { if (proc) proc.kill(); });

async function paired(at = port) {
  const c = await WsClient.open({ origin: ORIGIN, at });
  const hello = await c.next();
  assert.equal(hello.files, true, "hello says the bridge moves files");
  assert.equal((await c.cmd({ op: "auth", token })).ok, true);
  return c;
}
// the next fileNew event, or null after ms
async function fileNew(c, ms = 3000) {
  const end = Date.now() + ms;
  for (;;) {
    const left = end - Date.now();
    if (left <= 0) return null;
    const m = await Promise.race([c.next(), sleep(left).then(() => "timeout")]);
    if (m === "timeout") { c.waiters.pop(); return null; }
    if (m && m.event === "fileNew") return m.file;
  }
}
async function drop(c, folder, name, body) {
  fs.writeFileSync(path.join(folder, name), body);
  let f;
  do f = await fileNew(c); while (f && f.name !== name);   // an earlier test's file reported late is skipped
  assert.ok(f, name + " reported");
  return f;
}
const at = (...p) => path.join(...p);
const has = (p) => fs.existsSync(p);

test("files: nothing before pairing", async () => {
  const c = await WsClient.open({ origin: ORIGIN, at: port });
  await c.next();
  for (const op of ["fileMove", "fileMoves", "fileUndo", "fileList", "fileCheck"]) assert.equal((await c.cmd({ op })).error, "not paired", op);
  c.close();
});

test("files: a reported file moves into a folder below, a taken name becomes (2), nothing is replaced", async () => {
  const c = await paired();
  await sleep(300);
  fs.mkdirSync(at(docs, "Invoices", "2026-12"), { recursive: true });
  fs.writeFileSync(at(docs, "Invoices", "2026-12", "receipt.pdf"), "already here");
  const f = await drop(c, down, "receipt.pdf", "%PDF-receipt");
  const r = await c.cmd({ op: "fileMove", key: f.key, to: { folder: docs, sub: "Invoices/2026-12" }, rule: "r1" });
  assert.equal(r.ok, true, JSON.stringify(r));
  assert.equal(r.move.to.name, "receipt (2).pdf");
  assert.equal(r.move.op, "move");
  assert.equal(r.move.rule, "r1");
  assert.equal(fs.readFileSync(at(docs, "Invoices", "2026-12", "receipt.pdf"), "utf8"), "already here", "never replaced");
  assert.equal(fs.readFileSync(at(docs, "Invoices", "2026-12", "receipt (2).pdf"), "utf8"), "%PDF-receipt");
  assert.equal(has(at(down, "receipt.pdf")), false);
  // folders that are not there yet are made; a moved file keeps its time
  const g = await drop(c, down, "photo.jpg", "jpg");
  const before = fs.statSync(at(down, "photo.jpg")).mtimeMs;
  const r2 = await c.cmd({ op: "fileMove", key: g.key, to: { folder: down, sub: "Pictures\\2026" } });
  assert.equal(r2.ok, true, JSON.stringify(r2));
  assert.equal(r2.move.to.sub, "Pictures/2026");
  assert.equal(Math.floor(fs.statSync(at(down, "Pictures", "2026", "photo.jpg")).mtimeMs), Math.floor(before));
  assert.equal(await fileNew(c, 800), null, "a file moved into a folder below a watched one is not news there (SUB-1)");
  // the key is spent: the file is no longer where it was
  assert.equal((await c.cmd({ op: "fileMove", key: g.key, to: { folder: docs } })).code, "notfound");
  c.close();
});

test("files: a copy leaves the original, is whole, keeps the time, and is not news in the folder it lands in", async () => {
  const c = await paired();
  await sleep(300);
  const body = crypto.randomBytes(3 * 1024 * 1024 + 7);
  const f = await drop(c, down, "mix.wav", body);
  const r = await c.cmd({ op: "fileMove", key: f.key, copy: true, to: { folder: docs } });
  assert.equal(r.ok, true, JSON.stringify(r));
  assert.equal(r.move.op, "copy");
  assert.deepEqual(fs.readFileSync(at(docs, "mix.wav")), body);
  assert.deepEqual(fs.readFileSync(at(down, "mix.wav")), body, "the original stays");
  assert.equal(Math.floor(fs.statSync(at(docs, "mix.wav")).mtimeMs), Math.floor(fs.statSync(at(down, "mix.wav")).mtimeMs));
  assert.deepEqual(fs.readdirSync(docs).filter((n) => n.includes("oros.part")), [], "no part file left");
  assert.equal(await fileNew(c, 800), null, "the copy in a watched folder is not reported (no rule runs on its own result)");
  // the same again: a second copy gets the next name
  const r2 = await c.cmd({ op: "fileMove", key: f.key, copy: true, to: { folder: docs } });
  assert.equal(r2.move.to.name, "mix (2).wav");
  // a copy is never undone (that would delete): the original never moved
  assert.equal((await c.cmd({ op: "fileUndo", move: r.move.id })).code, "copy");
  assert.equal(has(at(docs, "mix.wav")), true);
  c.close();
});

test("files: a file reported in a folder below (SUB-1) moves by its key", async () => {
  const c = await paired();
  await sleep(300);
  fs.mkdirSync(at(docs, "Scans", "2027"), { recursive: true });
  await sleep(300);
  const f = await drop(c, at(docs, "Scans", "2027"), "deep.pdf", "%PDF-deep");
  assert.equal(f.sub, "Scans/2027");
  const r = await c.cmd({ op: "fileMove", key: f.key, to: { folder: docs, sub: "Invoices" } });
  assert.equal(r.ok, true, JSON.stringify(r));
  assert.deepEqual(r.move.from, { folder: docs, sub: "Scans/2027", name: "deep.pdf" });
  assert.equal(fs.readFileSync(at(docs, "Invoices", "deep.pdf"), "utf8"), "%PDF-deep");
  const u = await c.cmd({ op: "fileUndo", move: r.move.id });
  assert.equal(u.ok, true);
  assert.equal(has(at(docs, "Scans", "2027", "deep.pdf")), true);
  assert.equal(await fileNew(c, 800), null);
  c.close();
});

test("files: undo puts a moved file back, once, and it is not news again", async () => {
  const c = await paired();
  await sleep(300);
  const f = await drop(c, down, "notes.txt", "hello");
  const r = await c.cmd({ op: "fileMove", key: f.key, to: { folder: down, sub: "Documents" } });
  assert.equal(r.ok, true);
  const list = (await c.cmd({ op: "fileMoves" })).moves;
  assert.equal(list[list.length - 1].id, r.move.id, "the log has it last");
  const u = await c.cmd({ op: "fileUndo", move: r.move.id });
  assert.equal(u.ok, true, JSON.stringify(u));
  assert.equal(u.name, "notes.txt");
  assert.equal(fs.readFileSync(at(down, "notes.txt"), "utf8"), "hello");
  assert.equal(has(at(down, "Documents", "notes.txt")), false);
  assert.equal(await fileNew(c, 800), null, "neither in Documents nor back home is it a new file");
  assert.equal((await c.cmd({ op: "fileUndo", move: r.move.id })).code, "done");
  // undo of a file changed where it was put: refused, nothing moves
  const g = await drop(c, down, "draft.txt", "one");
  const r2 = await c.cmd({ op: "fileMove", key: g.key, to: { folder: docs } });
  await sleep(20);
  fs.writeFileSync(at(docs, "draft.txt"), "two, edited after the move");
  assert.equal((await c.cmd({ op: "fileUndo", move: r2.move.id })).code, "changed");
  assert.equal(fs.readFileSync(at(docs, "draft.txt"), "utf8"), "two, edited after the move");
  // undo back to a taken name: the next free name, the other file stays
  const h = await drop(c, down, "plan.md", "mine");
  const r3 = await c.cmd({ op: "fileMove", key: h.key, to: { folder: docs } });
  fs.writeFileSync(at(down, "plan.md"), "a new one with the same name");
  await fileNew(c);
  const u3 = await c.cmd({ op: "fileUndo", move: r3.move.id });
  assert.equal(u3.name, "plan (2).md");
  assert.equal(fs.readFileSync(at(down, "plan.md"), "utf8"), "a new one with the same name");
  assert.equal((await c.cmd({ op: "fileUndo", move: "nope" })).code, "notfound");
  c.close();
});

test("files: only watched folders, no way out by .. or a link, a changed file is refused", async () => {
  const c = await paired();
  await sleep(300);
  const f = await drop(c, down, "keep.pdf", "%PDF");
  for (const to of [{ folder: other }, { folder: down + "/" }, { folder: docs, sub: "../elsewhere" }, { folder: docs, sub: "a/../../x" },
                    { folder: docs, sub: ".hidden" }, { folder: docs, sub: "a:b" }, { folder: docs, sub: "1/2/3/4/5" }, { folder: 7 }])
    assert.equal((await c.cmd({ op: "fileMove", key: f.key, to })).code, "badfolder", JSON.stringify(to));
  if (!IS_WIN) {
    fs.symlinkSync(other, at(docs, "out"));
    assert.equal((await c.cmd({ op: "fileMove", key: f.key, to: { folder: docs, sub: "out" } })).code, "badfolder", "a link out is refused");
    assert.equal((await c.cmd({ op: "fileMove", key: f.key, to: { folder: docs, sub: "out/new" } })).code, "badfolder");
    assert.deepEqual(fs.readdirSync(other), [], "nothing landed outside");
  }
  assert.equal((await c.cmd({ op: "fileMove", key: f.key, to: { folder: down } })).code, "same");
  // a file named by folder and name must still have the size and time it was listed with
  const st = fs.statSync(at(down, "keep.pdf"));
  assert.equal((await c.cmd({ op: "fileMove", folder: down, name: "keep.pdf", size: st.size + 1, mtime: Math.floor(st.mtimeMs), to: { folder: docs } })).code, "changed");
  for (const name of ["../x", "a/b", "", "..", "x\u0001"])
    assert.equal((await c.cmd({ op: "fileMove", folder: down, name, size: 1, mtime: 1, to: { folder: docs } })).ok, false, name);
  assert.equal((await c.cmd({ op: "fileMove", folder: other, name: "x", size: 1, mtime: 1, to: { folder: docs } })).code, "badfolder");
  await sleep(20);
  fs.writeFileSync(at(down, "keep.pdf"), "%PDF changed");
  assert.equal((await c.cmd({ op: "fileMove", key: f.key, to: { folder: docs } })).ok, false, "changed since it was reported");
  assert.equal(has(at(down, "keep.pdf")), true);
  c.close();
});

test("files: listing old files, one level down, an archive's own folder left out", async () => {
  const c = await paired();
  const arch = at(dir, "arch");
  fs.mkdirSync(arch);
  // a third watched folder through a second bridge would need the chooser; list inside Downloads instead
  fs.mkdirSync(at(down, "Old", "Docs"), { recursive: true });
  fs.mkdirSync(at(down, "Archive"), { recursive: true });
  const old = new Date(Date.now() - 100 * 86400000);
  for (const p of [at(down, "Old", "a.pdf"), at(down, "Old", "Docs", "b.txt"), at(down, "Archive", "c.zip")]) { fs.writeFileSync(p, "x"); fs.utimesSync(p, old, old); }
  fs.writeFileSync(at(down, "Old", "new.pdf"), "x");
  const r = await c.cmd({ op: "fileList", folder: down, sub: "Old", before: Date.now() - 90 * 86400000 });
  assert.deepEqual(r.files.map((x) => x.name), ["a.pdf"]);
  const r1 = await c.cmd({ op: "fileList", folder: down, depth: 1, before: Date.now() - 90 * 86400000, skip: ["Archive"] });
  assert.deepEqual(r1.files.map((x) => x.sub + "/" + x.name).sort(), ["Old/a.pdf"]);
  // one listed file moves by folder, sub, name, size and time
  const a = r.files[0];
  const m = await c.cmd({ op: "fileMove", folder: down, sub: a.sub, name: a.name, size: a.size, mtime: a.mtime, to: { folder: down, sub: "Archive/2026" } });
  assert.equal(m.ok, true, JSON.stringify(m));
  assert.equal(has(at(down, "Archive", "2026", "a.pdf")), true);
  assert.equal((await c.cmd({ op: "fileList", folder: other })).code, "badfolder");
  c.close();
});

test("files: a .sha256 beside a file is checked: ok, bad, no file", async () => {
  const c = await paired();
  await sleep(300);
  const body = Buffer.from("an installer");
  await drop(c, down, "setup.exe", body);
  const hex = crypto.createHash("sha256").update(body).digest("hex");
  const ok = await drop(c, down, "setup.exe.sha256", hex + "  setup.exe\n");
  const r = await c.cmd({ op: "fileCheck", key: ok.key });
  assert.deepEqual([r.ok, r.result, r.name], [true, "ok", "setup.exe"], JSON.stringify(r));
  await drop(c, down, "other.iso", "not the same");
  const bad = await drop(c, down, "other.iso.sha256", hex.toUpperCase());
  assert.equal((await c.cmd({ op: "fileCheck", key: bad.key })).result, "bad");
  const none = await drop(c, down, "gone.zip.sha256", hex);
  assert.equal((await c.cmd({ op: "fileCheck", key: none.key })).result, "nofile");
  const junk = await drop(c, down, "junk.bin.sha256", "not a hash");
  assert.equal((await c.cmd({ op: "fileCheck", key: junk.key })).result, "nohash");
  const pdf = await drop(c, down, "x.pdf", "%PDF");
  assert.equal((await c.cmd({ op: "fileCheck", key: pdf.key })).code, "notsum");
  c.close();
});

test("files: at most the cap a minute; past it the answer says how long to wait; the log survives a restart", async () => {
  const c = await paired();
  await sleep(300);
  const used = (await c.cmd({ op: "fileMoves" })).moves.filter((m) => Date.now() - m.at < 60000).length;
  let limited = null;
  for (let i = 0; i < CAP + 2 && !limited; i++) {
    const f = await drop(c, down, "burst " + i + ".txt", "x" + i);
    const r = await c.cmd({ op: "fileMove", key: f.key, to: { folder: down, sub: "Burst" } });
    if (!r.ok) limited = { r, i };
  }
  assert.ok(limited, "the cap was reached");
  assert.equal(limited.r.code, "limit");
  assert.ok(limited.r.wait > 0 && limited.r.wait <= 60000);
  assert.ok(used + limited.i <= CAP + 1);
  assert.equal(has(at(down, "burst " + limited.i + ".txt")), true, "the refused file stays where it was");
  const n = (await c.cmd({ op: "fileMoves" })).moves.length;
  c.close();
  // a second bridge on the same config has the same log
  proc.kill();
  await sleep(200);
  ({ p: proc, at: port } = await startBridge(dir));
  const c2 = await paired();
  assert.equal((await c2.cmd({ op: "fileMoves" })).moves.length, n);
  c2.close();
});
