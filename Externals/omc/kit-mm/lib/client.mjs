// The game's side of the open matchmaker protocol (MATCHMAKER-PROTOCOL.md draft 4, section 3), as the kit reads it.
// Every wire choice the draft leaves open is in this file and listed in kit-mm/README.md "Wire the kit speaks".
import crypto from "node:crypto";
import { HeaderWebSocket } from "./wsclient.mjs";
import { sha256, sign, u64, newKey, makeIdentity } from "./omc.mjs";

export const REQ_PURPOSE = "omc request1";

// Signature over: "omc request1" ‖ URL (UTF-8) ‖ 0 ‖ time u64 ‖ nonce (16) ‖ SHA-256(body).
export function signedHeaders(session, url, body, { time, nonce } = {}) {
  const t = time ?? Math.floor(Date.now() / 1000);
  const n = nonce ?? crypto.randomBytes(16);
  const sig = sign(
    session,
    REQ_PURPOSE,
    url,
    Buffer.from([0]),
    u64(t),
    n,
    sha256(body ?? ""),
  );
  return {
    "OMC-Key": session.pub.toString("base64"),
    "OMC-Time": String(t),
    "OMC-Nonce": n.toString("base64"),
    "OMC-Signature": sig.toString("base64"),
  };
}

// The socket's first frame: the same signature over the socket URL with an empty body (no headers: browsers and
// YouGame's rooms can't set them on a WebSocket upgrade). The matchmaker closes 4003 if it isn't a good auth.
export function authFrame(session, url, { time, nonce } = {}) {
  const h = signedHeaders(session, url, "", { time, nonce });
  return {
    type: "auth",
    key: h["OMC-Key"],
    time: Number(h["OMC-Time"]),
    nonce: h["OMC-Nonce"],
    sig: h["OMC-Signature"],
  };
}

// The matchmaker's time from a time refusal: the body's `time`, else an OMC-Time header, else the Date header.
export function serverTime(r) {
  const t = Number(r.json?.time ?? r.headers?.get?.("omc-time"));
  if (Number.isFinite(t) && t > 0) return { time: t, from: "time" };
  const d = Date.parse(r.headers?.get?.("date") ?? "");
  if (Number.isFinite(d)) return { time: Math.floor(d / 1000), from: "Date" };
  return null;
}

export class Matchmaker {
  constructor(base, { issuer, clockOffset = 0, log = () => {} } = {}) {
    this.base = base.replace(/\/+$/, "");
    this.issuerUrl =
      issuer ?? new URL("/.well-known/omc/issuer.json", this.base).href;
    this.clockOffset = clockOffset; // seconds to add to our clock, learned from a time refusal
    this.log = log;
  }

  now() {
    return Math.floor(Date.now() / 1000) + this.clockOffset;
  }

  async issuer() {
    const r = await fetch(this.issuerUrl);
    if (!r.ok) throw new Error(`issuer.json: HTTP ${r.status}`);
    return r.json();
  }

  // A signed POST. opts: { time, nonce, signUrl, headers (raw override) }. Returns { status, json, headers, sent }.
  async post(path, obj, session, opts = {}) {
    const url = this.base + path;
    const body = JSON.stringify(obj);
    const headers =
      opts.headers ??
      signedHeaders(session, opts.signUrl ?? url, body, {
        time: opts.time ?? this.now(),
        nonce: opts.nonce,
      });
    const r = await fetch(url, {
      method: "POST",
      headers: { "content-type": "application/json", ...headers },
      body,
    });
    let json = null;
    const text = await r.text();
    try {
      json = JSON.parse(text);
    } catch {
      json = { raw: text.slice(0, 200) };
    }
    this.log(`POST ${path} -> ${r.status}`);
    return {
      status: r.status,
      json,
      headers: r.headers,
      sent: { url, body, headers },
    };
  }

  // Resend exactly what was sent before (for the replay check).
  async resend(sent) {
    const r = await fetch(sent.url, {
      method: "POST",
      headers: { "content-type": "application/json", ...sent.headers },
      body: sent.body,
    });
    let json = null;
    try {
      json = await r.json();
    } catch {}
    return { status: r.status, json, headers: r.headers };
  }

  async register(declaration, devKey) {
    const r = await this.post("/declarations", declaration, devKey);
    if (r.status >= 300)
      throw new Error(
        `register declaration: HTTP ${r.status} ${JSON.stringify(r.json)}`,
      );
    return r.json.declaration;
  }
}

// One simulated computer: a guest player key, a session key, a queue entry and its socket.
export class Computer {
  constructor(mm, { profile, name, seats = 1, wire }) {
    this.wire = wire;
    this.mm = mm;
    this.name = name;
    this.profile = profile;
    this.players = Array.from({ length: seats }, () => newKey());
    this.player = this.players[0];
    this.session = newKey();
    this.notAfter = mm.now() + 12 * 3600;
    this.identity = makeIdentity({
      profile,
      players: this.players,
      session: this.session,
      notAfter: this.notAfter,
    });
    this.msgs = [];
    this.waiters = [];
    this.ws = null;
  }

  queueBody({
    fingerprint,
    mode,
    channel,
    declaration,
    settings = {},
    attributes = {},
    rating,
  }) {
    return {
      pool: {
        profile: this.profile,
        ...(this.wire ? { wire: this.wire } : {}),
        fingerprint: fingerprint.toString("hex"),
        mode,
        ...(channel ? { channel } : {}),
      },
      declaration,
      computers: [{ identity: this.identity.toString("base64") }],
      party: [{ computer: 0, seats: this.players.map((_, i) => i) }],
      settings: { ...settings, attributes },
      connect: { direct: false, relay: true, link: true },
      ...(rating != null ? { rating_hint: [{ by: "kit-mm", rating }] } : {}),
    };
  }

  async queue(q, opts = {}) {
    const body = this.queueBody(q);
    const r = await this.mm.post(
      "/queue",
      body,
      opts.signer ?? this.session,
      opts,
    );
    if (r.status < 300 && r.json?.queue) {
      this.queueId = r.json.queue;
      this.socketUrl = r.json.socket;
    }
    return r;
  }

  // Opens the socket and sends the auth frame signed by `signer` (default: our own session key). Resolves true once
  // the matchmaker has said something, or the socket is still open after `settle` ms; false when it closes first.
  connect({
    signer = this.session,
    url = this.socketUrl,
    timeout = 4000,
    settle = 1000,
  } = {}) {
    return this.openSocket(url, {
      timeout,
      settle,
      first: () => authFrame(signer, url, { time: this.mm.now() }),
    });
  }

  // `headers`: sent on the upgrade request (lib/wsclient.mjs); a refused upgrade's HTTP answer is kept on
  // this.refusal ({status, json, headers}).
  openSocket(url, { timeout = 4000, settle = 1000, first, headers } = {}) {
    return new Promise((resolve) => {
      let opened = false;
      let decided = false;
      let ws;
      const decide = (v) => {
        if (decided) return;
        decided = true;
        clearTimeout(timer);
        clearTimeout(settleTimer);
        if (v) this.ws = ws;
        resolve(v);
      };
      let settleTimer;
      try {
        this.refusal = null;
        ws = headers ? new HeaderWebSocket(url, headers) : new WebSocket(url);
      } catch {
        resolve(false);
        return;
      }
      const timer = setTimeout(() => {
        if (!opened) {
          try {
            ws.close();
          } catch {}
          decide(false);
        }
      }, timeout);
      ws.onopen = () => {
        opened = true;
        this.ws = ws;
        if (first) ws.send(JSON.stringify(first()));
        settleTimer = setTimeout(() => decide(true), settle);
      };
      ws.onerror = () => {};
      ws.onclose = (ev) => {
        this.closedAt = Date.now();
        this.closeCode = ev.code;
        this.closeReason = ev.reason;
        if (this.ws === ws) this.ws = null;
        if (ws.refusal) this.refusal = ws.refusal;
        if (opened) this.push({ type: "closed", code: ev.code, reason: ev.reason });
        decide(false);
      };
      ws.onmessage = (ev) => {
        let m;
        try {
          m = JSON.parse(
            typeof ev.data === "string"
              ? ev.data
              : Buffer.from(ev.data).toString(),
          );
        } catch {
          return;
        }
        this.push(m);
        decide(true);
      };
    });
  }

  // Normalizes and records one message from the matchmaker. A target adapter may override normalize().
  push(m) {
    m = this.normalize(m);
    m._at = Date.now();
    this.msgs.push(m);
    this.mm.log(`${this.name} <- ${m.type}${m.code ? " " + m.code : ""}`);
    for (const w of [...this.waiters]) w();
  }

  normalize(m) {
    return m;
  }

  send(obj) {
    if (!this.ws || this.ws.readyState !== 1) return false;
    this.ws.send(JSON.stringify(obj));
    this.mm.log(`${this.name} -> ${obj.type}`);
    return true;
  }

  close() {
    try {
      this.ws?.close();
    } catch {}
    this.ws = null;
  }

  // Waits for the first message (from index `from`) matching pred. Returns it or null after ms.
  waitFor(pred, ms, from = 0) {
    const find = () => this.msgs.slice(from).find(pred) ?? null;
    const hit = find();
    if (hit || ms <= 0) return Promise.resolve(hit);
    return new Promise((resolve) => {
      const w = () => {
        const h = find();
        if (h) done(h);
      };
      const done = (v) => {
        clearTimeout(t);
        this.waiters = this.waiters.filter((x) => x !== w);
        resolve(v);
      };
      const t = setTimeout(() => done(null), ms);
      this.waiters.push(w);
    });
  }

  seen(type, from = 0) {
    return this.msgs.slice(from).filter((m) => m.type === type);
  }

  proposalId(m) {
    return m?.proposal ?? m?.id;
  }
}
