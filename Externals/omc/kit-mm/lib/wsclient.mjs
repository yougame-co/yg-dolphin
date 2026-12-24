// A minimal WebSocket client (RFC 6455) that can send headers on the upgrade request and, when the server refuses it,
// keeps the HTTP answer (status, JSON body, headers) on `refusal`, which the global WebSocket hides. Same surface as
// the global WebSocket where the kit uses it: readyState, send(text), close(code?, reason?), onopen, onmessage
// ({data}), onclose ({code, reason}), onerror.
import crypto from "node:crypto";
import http from "node:http";
import https from "node:https";

const GUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";

export class HeaderWebSocket {
  constructor(url, headers = {}) {
    this.readyState = 0;
    this.refusal = null;
    this.onopen = this.onmessage = this.onclose = this.onerror = null;
    this.pending = Buffer.alloc(0);
    this.fragments = [];
    this.closed = false;
    const u = new URL(url);
    const secure = u.protocol === "wss:";
    const key = crypto.randomBytes(16).toString("base64");
    const req = (secure ? https : http).request({
      hostname: u.hostname,
      port: u.port || (secure ? 443 : 80),
      path: u.pathname + u.search,
      method: "GET",
      headers: {
        ...headers,
        Connection: "Upgrade",
        Upgrade: "websocket",
        "Sec-WebSocket-Version": "13",
        "Sec-WebSocket-Key": key,
      },
    });
    req.on("response", (res) => {
      const chunks = [];
      res.on("data", (c) => chunks.push(c));
      res.on("end", () => {
        const text = Buffer.concat(chunks).toString("utf8");
        let json = null;
        try {
          json = JSON.parse(text);
        } catch {
          json = { raw: text.slice(0, 200) };
        }
        this.refusal = { status: res.statusCode, json, headers: res.headers };
        this.finish(1006, `HTTP ${res.statusCode}`);
      });
    });
    req.on("upgrade", (res, socket, head) => {
      if (this.closed) return socket.destroy();
      const want = crypto
        .createHash("sha1")
        .update(key + GUID)
        .digest("base64");
      if (res.headers["sec-websocket-accept"] !== want) {
        socket.destroy();
        return this.finish(1006, "bad accept");
      }
      this.socket = socket;
      socket.setNoDelay(true);
      socket.on("data", (d) => this.onData(d));
      socket.on("close", () =>
        this.finish(this.closeCode ?? 1006, this.closeReason ?? ""),
      );
      socket.on("error", () => {});
      this.readyState = 1;
      this.onopen?.({});
      if (head?.length) this.onData(head);
    });
    req.on("error", () => {
      this.onerror?.({});
      this.finish(1006, "");
    });
    req.end();
  }

  finish(code, reason) {
    if (this.closed) return;
    this.closed = true;
    this.readyState = 3;
    this.onclose?.({ code, reason });
  }

  onData(d) {
    this.pending = Buffer.concat([this.pending, d]);
    for (;;) {
      const b = this.pending;
      if (b.length < 2) return;
      const fin = b[0] & 0x80;
      const op = b[0] & 0x0f;
      let len = b[1] & 0x7f;
      let off = 2;
      if (len === 126) {
        if (b.length < 4) return;
        len = b.readUInt16BE(2);
        off = 4;
      } else if (len === 127) {
        if (b.length < 10) return;
        len = Number(b.readBigUInt64BE(2));
        off = 10;
      }
      if (b.length < off + len) return;
      const payload = Buffer.from(b.subarray(off, off + len));
      this.pending = b.subarray(off + len);
      if (op === 0 || op === 1) {
        this.fragments.push(payload);
        if (fin) {
          const text = Buffer.concat(this.fragments).toString("utf8");
          this.fragments = [];
          this.onmessage?.({ data: text });
        }
      } else if (op === 8) {
        this.closeCode = payload.length >= 2 ? payload.readUInt16BE(0) : 1005;
        this.closeReason = payload.subarray(2).toString("utf8");
        if (this.readyState === 1) this.frame(8, payload.subarray(0, 2));
        this.readyState = 2;
        this.socket.end();
      } else if (op === 9) this.frame(10, payload);
    }
  }

  frame(op, payload) {
    if (!this.socket || this.socket.destroyed) return;
    const n = payload.length;
    const head =
      n < 126
        ? Buffer.from([0x80 | op, 0x80 | n])
        : n < 65536
          ? Buffer.from([0x80 | op, 0x80 | 126, n >> 8, n & 255])
          : null;
    if (!head) throw new Error("frame too large");
    const mask = crypto.randomBytes(4);
    const body = Buffer.from(payload);
    for (let i = 0; i < body.length; i++) body[i] ^= mask[i & 3];
    this.socket.write(Buffer.concat([head, mask, body]));
  }

  send(text) {
    if (this.readyState !== 1) return;
    this.frame(1, Buffer.from(String(text), "utf8"));
  }

  close(code = 1000, reason = "") {
    if (this.readyState !== 1) {
      if (this.readyState === 0) this.finish(1006, "");
      return;
    }
    const p = Buffer.concat([Buffer.alloc(2), Buffer.from(reason, "utf8")]);
    p.writeUInt16BE(code, 0);
    this.frame(8, p);
    this.readyState = 2;
    this.closeCode = code;
    this.closeReason = reason;
    setTimeout(() => this.socket?.destroy(), 1000).unref();
  }
}
