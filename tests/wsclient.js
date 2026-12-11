// A small WebSocket client for the bridge's tests, written here so a test
// controls every header (protocol.test.js, yabridge.test.js).
"use strict";
const assert = require("node:assert/strict");
const crypto = require("node:crypto");
const net = require("node:net");

function status(text) { return +(/^HTTP\/1\.1 (\d+)/.exec(text) || [])[1]; }

class Client {
  static open({ origin, at, host = "127.0.0.1:" + at }) {
    return new Promise((res, rej) => {
      const c = new Client();
      const key = crypto.randomBytes(16).toString("base64");
      c.s = net.connect(at, "127.0.0.1", () => {
        c.s.write(["GET / HTTP/1.1", "Host: " + host, "Origin: " + origin, "Upgrade: websocket", "Connection: Upgrade",
          "Sec-WebSocket-Key: " + key, "Sec-WebSocket-Version: 13", "", ""].join("\r\n"));
      });
      let head = Buffer.alloc(0), upgraded = false;
      c.buf = Buffer.alloc(0);
      c.queue = [];
      c.waiters = [];
      c.s.on("data", (d) => {
        if (!upgraded) {
          head = Buffer.concat([head, d]);
          const i = head.indexOf("\r\n\r\n");
          if (i < 0) return;
          const text = head.slice(0, i).toString();
          if (status(text) !== 101) { c.s.destroy(); rej(new Error(text.split("\r\n")[0])); return; }
          const accept = /Sec-WebSocket-Accept: (\S+)/i.exec(text)[1];
          assert.equal(accept, crypto.createHash("sha1").update(key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11").digest("base64"));
          upgraded = true;
          d = head.slice(i + 4);
          res(c);
        }
        c.buf = Buffer.concat([c.buf, d]);
        c.parse();
      });
      c.s.on("error", rej);
    });
  }
  parse() {
    for (;;) {
      const b = this.buf;
      if (b.length < 2) return;
      let len = b[1] & 127, at = 2;
      if (len === 126) { if (b.length < 4) return; len = b.readUInt16BE(2); at = 4; }
      else if (len === 127) { if (b.length < 10) return; len = Number(b.readBigUInt64BE(2)); at = 10; }
      if (b.length < at + len) return;
      const op = b[0] & 15, payload = b.slice(at, at + len);
      this.buf = b.slice(at + len);
      const msg = op === 1 ? JSON.parse(payload.toString()) : payload;
      const w = this.waiters.shift();
      if (w) w(msg); else this.queue.push(msg);
    }
  }
  next() { return this.queue.length ? Promise.resolve(this.queue.shift()) : new Promise((r) => this.waiters.push(r)); }
  send(data, op) {
    const p = typeof data === "string" ? Buffer.from(data) : data;
    const mask = crypto.randomBytes(4);
    let h;
    if (p.length < 126) h = Buffer.from([0x80 | op, 0x80 | p.length]);
    else if (p.length < 65536) { h = Buffer.alloc(4); h[0] = 0x80 | op; h[1] = 0x80 | 126; h.writeUInt16BE(p.length, 2); }
    else { h = Buffer.alloc(10); h[0] = 0x80 | op; h[1] = 0x80 | 127; h.writeBigUInt64BE(BigInt(p.length), 2); }
    const m = Buffer.from(p);
    for (let i = 0; i < m.length; i++) m[i] ^= mask[i & 3];
    this.s.write(Buffer.concat([h, mask, m]));
  }
  // a command; events that come first (hello, scanning…) are skipped
  async cmd(o) {
    const id = (this.id = (this.id || 0) + 1);
    this.send(JSON.stringify(Object.assign({ id }, o)), 1);
    for (;;) {
      const m = await this.next();
      if (m && m.id === id) return m;
    }
  }
  async render(h, chans, frames, events = []) {
    const nch = chans.length;
    const b = Buffer.alloc(20 + events.length * 8 + nch * frames * 4);
    b.write("ORB1", 0);
    b.writeUInt32LE(h, 4); b.writeUInt32LE(7, 8); b.writeUInt32LE(frames, 12);
    b.writeUInt16LE(nch, 16); b.writeUInt16LE(events.length, 18);
    events.forEach((e, i) => { const at = 20 + i * 8; b.writeUInt32LE(e[0], at); b[at + 4] = e[1]; b[at + 5] = e[2]; b[at + 6] = e[3]; });
    const a = 20 + events.length * 8;
    chans.forEach((ch, c) => ch.forEach((v, i) => b.writeFloatLE(v, a + (c * frames + i) * 4)));
    this.send(b, 2);
    for (;;) {
      const m = await this.next();
      if (Buffer.isBuffer(m)) {
        assert.equal(m.slice(0, 4).toString(), "ORB1");
        assert.equal(m.readUInt32LE(4), h);
        assert.equal(m.readUInt32LE(8), 7);
        const outs = m[16], n = m.readUInt32LE(12), res = [];
        for (let c = 0; c < outs; c++) { const ch = []; for (let i = 0; i < n; i++) ch.push(m.readFloatLE(20 + (c * n + i) * 4)); res.push(ch); }
        return res;
      }
      if (m.event === "renderError") return m;
    }
  }
  // the next binary message (a take block) and the answer to `o`
  async take(o) {
    const id = (this.id = (this.id || 0) + 1);
    this.send(JSON.stringify(Object.assign({ id, op: "takeRead" }, o)), 1);
    let bin = null;
    for (;;) {
      const m = await this.next();
      if (Buffer.isBuffer(m)) bin = m;
      else if (m && m.id === id) return { r: m, bin };
    }
  }
  close() { this.s.destroy(); }
}

module.exports = { Client, status };
