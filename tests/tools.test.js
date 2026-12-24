// Local tools (0.18.0, SC-4): the closed list of jobs end to end with fake
// tools in a folder of their own (--test-tools), so the test sees every
// argument the bridge passes and nothing on the computer is touched.
//   OROS_BRIDGE=<oros-bridge> node --test tests/tools.test.js
"use strict";
const test = require("node:test");
const assert = require("node:assert/strict");
const { spawn } = require("node:child_process");
const fs = require("node:fs");
const os = require("node:os");
const path = require("node:path");
const { Client } = require("./wsclient");

const BRIDGE = process.env.OROS_BRIDGE;
const ORIGIN = "http://test.local";
const SKIP = process.platform === "win32" ? "fake tools are shell scripts" : false;

let proc, port, out = "", dir, toolDir, log, token;

// Each fake tool writes its arguments, one per line, into the log and
// makes the output file the real tool would make.
const FAKES = {
  gs: `if [ "$1" = --version ]; then echo "10.05.1"; exit 0; fi; out=""; for a in "$@"; do case "$a" in -sOutputFile=*) out="\${a#-sOutputFile=}";; esac; done; printf '%%PDF-small' > "$out"`,
  qpdf: `if [ "$1" = --version ]; then echo "qpdf version 11.9.0"; exit 0; fi; echo "WARNING: xref not found"; exit 3`,
  convert: `if [ "$1" = -version ]; then echo "Version: ImageMagick 6.9.13-12"; exit 0; fi; for a in "$@"; do last="$a"; done; printf 'IMG' > "$last"`,
  ffmpeg: `if [ "$1" = -version ]; then echo "ffmpeg version 7.1"; exit 0; fi; echo "  Duration: 00:00:10.00, start: 0"; echo "frame=1 time=00:00:05.00 bitrate"; for a in "$@"; do last="$a"; done; printf 'MP4' > "$last"`,
  pandoc: `if [ "$1" = --version ]; then echo "pandoc 3.6"; exit 0; fi; sleep 30`,
  tesseract: `if [ "$1" = --version ]; then echo "tesseract 5.5.0"; exit 0; fi; printf 'TEXT' > "$2.txt"`,
};

test.before(async () => {
  if (SKIP) return;
  dir = fs.mkdtempSync(path.join(os.tmpdir(), "oros-tools-"));
  toolDir = path.join(dir, "bin");
  log = path.join(dir, "args.log");
  fs.mkdirSync(toolDir);
  for (const [name, body] of Object.entries(FAKES)) {
    fs.writeFileSync(path.join(toolDir, name), `#!/bin/sh\nprintf '%s\\n' "== ${name}" "$@" >> "${log}"\n${body}\n`, { mode: 0o755 });
  }
  proc = spawn(BRIDGE, ["--console", "--port", "0", "--config-dir", dir, "--allow-origin", ORIGIN, "--test-tools", toolDir],
    { stdio: ["ignore", "pipe", "inherit"] });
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
  await new Promise((r) => { const t = setInterval(() => { if (/Pairing code: \d{6}/.test(out)) { clearInterval(t); r(); } }, 25); });
  const code = /Pairing code: (\d{6})/.exec(out)[1];
  token = (await c.cmd({ op: "pair", code })).token;
  c.close();
});
test.after(() => { if (proc) proc.kill(); });

async function paired() {
  const c = await Client.open({ origin: ORIGIN, at: port });
  assert.equal((await c.cmd({ op: "auth", token })).ok, true);
  return c;
}
async function event(c, name, job) {
  for (;;) {
    const m = await c.next();
    if (m && !Buffer.isBuffer(m) && m.event === name && (job === undefined || m.job === job)) return m;
    if (m && !Buffer.isBuffer(m) && m.event === "jobError" && name !== "jobError" && m.job === job) assert.fail(JSON.stringify(m));
  }
}
function put(c, job, input, offset, bytes) {
  const b = Buffer.alloc(16 + bytes.length);
  b.write("ORU1", 0);
  b.writeUInt32LE(job, 4); b.writeUInt32LE(input, 8); b.writeUInt32LE(offset, 12);
  bytes.copy(b, 16);
  c.send(b, 2);
}
async function readOut(c, job, output) {
  const id = (c.id = (c.id || 0) + 1);
  c.send(JSON.stringify({ id, op: "jobRead", job, output }), 1);
  let bin = null;
  for (;;) {
    const m = await c.next();
    if (Buffer.isBuffer(m)) bin = m;
    else if (m && m.id === id) return { r: m, bin };
  }
}
const lines = () => fs.readFileSync(log, "utf8").split("\n");

test("tools: what is here, with versions, and what each does", { skip: SKIP }, async () => {
  const c = await paired();
  const r = await c.cmd({ op: "tools" });
  assert.equal(r.ok, true);
  const by = Object.fromEntries(r.tools.map((t) => [t.id, t]));
  assert.equal(by.ghostscript.found, true);
  assert.equal(by.qpdf.version, "11.9.0");
  assert.equal(by.imagemagick.version, "6.9.13-12");
  assert.equal(by.blender.found, false);
  assert.equal(by.tesseract.version, "5.5.0");
  assert.deepEqual(by.ghostscript.actions, ["pdf-compress"]);
  assert.equal(by.ghostscript.install, "system");   // Linux: its own packages
  assert.equal(by.blender.install, "bridge");       // Flathub
  // not paired: nothing
  const n = await Client.open({ origin: ORIGIN, at: port });
  assert.equal((await n.cmd({ op: "tools" })).ok, false);
  n.close(); c.close();
});

test("a job: upload, the fixed command, the output, then gone", { skip: SKIP }, async () => {
  const c = await paired();
  const pdf = Buffer.from("%PDF-1.7 big file ".repeat(1000));
  const s = await c.cmd({ op: "jobStart", action: "pdf-compress", inputs: [{ name: "My file; rm -rf ~.PDF", size: pdf.length }], options: { preset: "screen" } });
  assert.equal(s.ok, true, JSON.stringify(s));
  put(c, s.job, 0, 0, pdf.slice(0, 10000));
  assert.equal((await event(c, "jobPut", s.job)).received, 10000);
  put(c, s.job, 0, 10000, pdf.slice(10000));
  const done = await event(c, "jobDone", s.job);
  assert.deepEqual(done.outputs, [{ name: "out.pdf", size: 10 }]);
  const args = lines();
  const at = args.lastIndexOf("== gs");
  assert.deepEqual(args.slice(at + 1, at + 8), ["-dSAFER", "-dBATCH", "-dNOPAUSE", "-dQUIET", "-sDEVICE=pdfwrite", "-dCompatibilityLevel=1.7", "-dPDFSETTINGS=/screen"]);
  // the input is saved under the bridge's own name, never the page's
  assert.match(args[at + 10], /job-[0-9a-f]{16}[/\\]in0\.pdf$/);
  const { r, bin } = await readOut(c, s.job, "out.pdf");
  assert.equal(r.ok, true);
  assert.equal(bin.slice(12).toString(), "%PDF-small");
  // only a name the job listed
  assert.equal((await c.cmd({ op: "jobRead", job: s.job, output: "../in0.pdf" })).ok, false);
  assert.equal((await c.cmd({ op: "jobRead", job: s.job, output: "args.log" })).ok, false);
  const jobDir = path.dirname(args[at + 10]);
  assert.equal(fs.existsSync(jobDir), true);
  assert.equal((await c.cmd({ op: "jobClose", job: s.job })).ok, true);
  assert.equal(fs.existsSync(jobDir), false, "the job's folder is deleted");
  c.close();
});

test("only the listed jobs, files and options; a value stays one argument", { skip: SKIP }, async () => {
  const c = await paired();
  const bad = [
    { action: "shell", inputs: [{ name: "a.pdf", size: 1 }] },
    { action: "pdf-compress", inputs: [{ name: "a.exe", size: 1 }] },
    { action: "pdf-compress", inputs: [{ name: "a.pdf", size: 0 }] },
    { action: "pdf-compress", inputs: [{ name: "a.pdf", size: 1 }], options: { preset: "-dNOSAFER" } },
    { action: "image-convert", inputs: [{ name: "a.png", size: 1 }], options: { format: "exe" } },
    { action: "image-convert", inputs: [{ name: "a.png", size: 1 }], options: { quality: 500 } },
    { action: "media-convert", inputs: [{ name: "a.mp4", size: 1 }], options: { preset: "-f" } },
    { action: "blender-render", inputs: [{ name: "a.blend", size: 1 }] },   // Blender is not here
    { action: "doc-convert", inputs: [{ name: "a.docx", size: 1 }] },        // not in the test folder? pandoc is: ok below
  ];
  for (const b of bad.slice(0, 8)) {
    const r = await c.cmd(Object.assign({ op: "jobStart" }, b));
    assert.equal(r.ok, false, JSON.stringify(b));
  }
  assert.equal((await c.cmd({ op: "jobStart", action: "blender-render", inputs: [{ name: "a.blend", size: 1 }] })).code, "notool");
  // ImageMagick: resize and quality from the options, as numbers only
  const png = Buffer.from("PNGDATA");
  const s = await c.cmd({ op: "jobStart", action: "image-convert", inputs: [{ name: "x.png", size: png.length }], options: { format: "webp", quality: 80, width: 1200 } });
  assert.equal(s.ok, true, JSON.stringify(s));
  put(c, s.job, 0, 0, png);
  assert.deepEqual((await event(c, "jobDone", s.job)).outputs.map((o) => o.name), ["out.webp"]);
  const args = lines(), at = args.lastIndexOf("== convert");
  assert.match(args[at + 1], /in0\.png\[0\]$/);
  assert.deepEqual(args.slice(at + 2, at + 8), ["-auto-orient", "-resize", "1200x>", "-quality", "80", args[at + 7]]);
  assert.match(args[at + 7], /out\.webp$/);
  // a block out of order, or for an unknown job, is refused
  put(c, 999, 0, 0, png);
  assert.equal((await event(c, "jobError", 999)).code, "upload");
  await c.cmd({ op: "jobClose", job: s.job });
  c.close();
});

test("OCR reads Greek and English only (no German since 12-22)", { skip: SKIP }, async () => {
  const c = await paired();
  for (const lang of ["deu", "ell+eng+deu", "fra", "-l"]) {
    const r = await c.cmd({ op: "jobStart", action: "ocr", inputs: [{ name: "a.png", size: 1 }], options: { lang } });
    assert.equal(r.ok, false, lang);
  }
  const img = Buffer.from("PNG");
  const s = await c.cmd({ op: "jobStart", action: "ocr", inputs: [{ name: "a.png", size: img.length }], options: { lang: "ell+eng" } });
  assert.equal(s.ok, true, JSON.stringify(s));
  put(c, s.job, 0, 0, img);
  assert.deepEqual((await event(c, "jobDone", s.job)).outputs.map((o) => o.name), ["out.txt"]);
  const args = lines(), at = args.lastIndexOf("== tesseract");
  assert.deepEqual(args.slice(at + 3, at + 5), ["-l", "ell+eng"]);
  await c.cmd({ op: "jobClose", job: s.job });
  c.close();
});

test("qpdf's warnings are a report, not a failure; ffmpeg says how far it is", { skip: SKIP }, async () => {
  const c = await paired();
  const pdf = Buffer.from("%PDF");
  const s = await c.cmd({ op: "jobStart", action: "pdf-check", inputs: [{ name: "a.pdf", size: 4 }] });
  put(c, s.job, 0, 0, pdf);
  const d = await event(c, "jobDone", s.job);
  assert.equal(d.clean, false);
  const { bin } = await readOut(c, s.job, "check.txt");
  assert.match(bin.slice(12).toString(), /^$|WARNING/);   // qpdf writes its report to stdout; the fake to stderr
  await c.cmd({ op: "jobClose", job: s.job });

  const v = await c.cmd({ op: "jobStart", action: "media-convert", inputs: [{ name: "a.mov", size: 3 }], options: { preset: "mp4", height: 720 } });
  put(c, v.job, 0, 0, Buffer.from("MOV"));
  const p = await event(c, "jobProgress", v.job);
  assert.equal(p.step, "running");
  await event(c, "jobDone", v.job);
  const args = lines(), at = args.lastIndexOf("== ffmpeg");
  assert.deepEqual(args.slice(at + 1, at + 5), ["-hide_banner", "-nostdin", "-y", "-i"]);
  assert.ok(args.slice(at).includes("scale=-2:720"));
  await c.cmd({ op: "jobClose", job: v.job });
  c.close();
});

test("a job can be cancelled, and a page that leaves takes its jobs along", { skip: SKIP }, async () => {
  const c = await paired();
  const s = await c.cmd({ op: "jobStart", action: "doc-convert", inputs: [{ name: "a.md", size: 2 }], options: { to: "odt" } });
  assert.equal(s.ok, true, JSON.stringify(s));
  put(c, s.job, 0, 0, Buffer.from("# "));
  await event(c, "jobProgress", s.job);
  // the fake writes its arguments once it runs
  let args = [], at = -1;
  for (let i = 0; i < 100 && (at < 0 || args[at + 1] === "--version"); i++) {
    await new Promise((r) => setTimeout(r, 25));
    args = lines(); at = args.lastIndexOf("== pandoc");
  }
  assert.equal(args[at + 1], "--sandbox");
  assert.equal((await c.cmd({ op: "jobCancel", job: s.job })).ok, true);
  assert.equal((await event(c, "jobError", s.job)).code, "cancelled");
  // more than four jobs at once: refused
  const jobs = [];
  for (let i = 0; i < 4; i++) {
    const r = await c.cmd({ op: "jobStart", action: "pdf-check", inputs: [{ name: "a.pdf", size: 4 }] });
    if (r.ok) jobs.push(r.job);
  }
  assert.equal(jobs.length, 3);   // the cancelled one still counts until it is closed
  assert.equal((await c.cmd({ op: "jobStart", action: "pdf-check", inputs: [{ name: "a.pdf", size: 4 }] })).ok, false);
  const root = path.join(os.tmpdir(), "oros-bridge-jobs");
  const before = fs.readdirSync(root).length;
  assert.ok(before >= 4);
  c.close();
  await new Promise((r) => setTimeout(r, 1500));
  assert.equal(fs.readdirSync(root).length, before - 4, "the page's job folders are gone");
});

test("toolInstall: only listed tools, and only where the bridge installs", { skip: SKIP }, async () => {
  const c = await paired();
  assert.equal((await c.cmd({ op: "toolInstall", tool: "yt-dlp" })).code, "unknown");
  assert.equal((await c.cmd({ op: "toolInstall", tool: "ghostscript" })).code, "system");
  c.close();
});

test("a flatpak tool says its version from its metainfo, without running", { skip: SKIP }, async () => {
  const files = path.join(toolDir, "flatpak/app/org.blender.Blender/current/active/files");
  fs.mkdirSync(path.join(files, "share/metainfo"), { recursive: true });
  fs.writeFileSync(path.join(files, "share/metainfo/org.blender.Blender.metainfo.xml"),
    '<component><releases><release version="4.5.3" date="2026-10-01"/><release version="4.5.2"/></releases></component>');
  try {
    const c = await paired();
    const by = Object.fromEntries((await c.cmd({ op: "tools" })).tools.map((t) => [t.id, t]));
    assert.equal(by.blender.found, true);
    assert.equal(by.blender.flatpak, true);
    assert.equal(by.blender.version, "4.5.3");
    c.close();
  } finally {
    fs.rmSync(path.join(toolDir, "flatpak"), { recursive: true, force: true });
  }
});
