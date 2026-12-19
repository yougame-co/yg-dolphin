// A minimal WebSocket server side (RFC 6455): handshake, text frames, ping, close. Enough for the fake matchmaker.
import crypto from "node:crypto";
import { EventEmitter } from "node:events";

const GUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";

export function refuse(socket, status, body) {
  const text = JSON.stringify(body ?? {});
  socket.end(
    `HTTP/1.1 ${status} Refused\r\ncontent-type: application/json\r\ncontent-length: ${Buffer.byteLength(text)}\r\nconnection: close\r\n\r\n${text}`,
  );
}

export function accept(req, socket) {
  const key = req.headers["sec-websocket-key"];
  const acc = crypto
    .createHash("sha1")
    .update(key + GUID)
    .digest("base64");
  socket.write(
    `HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: ${acc}\r\n\r\n`,
  );
  return new Conn(socket);
}

class Conn extends EventEmitter {
  constructor(socket) {
    super();
    this.socket = socket;
    this.open = true;
    this.pending = Buffer.alloc(0);
    socket.setNoDelay(true);
    socket.on("data", (d) => this.onData(d));
    const gone = () => {
      if (this.open) {
        this.open = false;
        this.emit("close");
      }
    };
    socket.on("close", gone);
    socket.on("error", gone);
  }

  onData(d) {
    this.pending = Buffer.concat([this.pending, d]);
    for (;;) {
      const b = this.pending;
      if (b.length < 2) return;
      const op = b[0] & 0x0f;
      const masked = b[1] & 0x80;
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
      const mask = masked ? b.subarray(off, off + 4) : null;
      if (masked) off += 4;
      if (b.length < off + len) return;
      const payload = Buffer.from(b.subarray(off, off + len));
      if (mask)
        for (let i = 0; i < payload.length; i++) payload[i] ^= mask[i & 3];
      this.pending = b.subarray(off + len);
      if (op === 1) this.emit("message", payload.toString("utf8"));
      else if (op === 8) {
        this.frame(8, Buffer.alloc(0));
        this.socket.end();
      } else if (op === 9) this.frame(10, payload);
    }
  }

  frame(op, payload) {
    if (!this.open) return;
    const n = payload.length;
    const head =
      n < 126
        ? Buffer.from([0x80 | op, n])
        : n < 65536
          ? Buffer.from([0x80 | op, 126, n >> 8, n & 255])
          : null;
    if (!head) throw new Error("frame too large");
    this.socket.write(Buffer.concat([head, payload]));
  }

  send(text) {
    this.frame(1, Buffer.from(text, "utf8"));
  }

  // A close frame with an optional code (e.g. 4003) and reason.
  close(code, reason = "") {
    let payload = Buffer.alloc(0);
    if (code) {
      payload = Buffer.concat([Buffer.alloc(2), Buffer.from(reason, "utf8")]);
      payload.writeUInt16BE(code, 0);
    }
    this.frame(8, payload);
    this.socket.end();
    this.open = false;
  }
}
