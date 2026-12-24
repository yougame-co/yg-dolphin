// --target yougame: every difference between the OMC wire (lib/client.mjs) and YouGame's queue, in one file.
//
// YouGame's queue (web/src/app/api/omc/queue/route.ts, lib/omc-queue.ts; rooms queue-accept.ts, queue-ticket.ts):
//   - POST <issuer.json matchmaker>/queue, signed by the identity's session key in four headers: omc-time (decimal
//     seconds), omc-nonce (16-64 of A-Z a-z 0-9 + / = _ -), omc-session (base64), omc-sig over
//     "omc queue1" ‖ url ‖ 0 ‖ omc-time ‖ 0 ‖ omc-nonce ‖ 0 ‖ SHA-256(body). A clock refusal is 401 {code: "clock", time}.
//   - body {game, pool: {profile, fingerprint (base64), mode, channel?, name?}, declaration?, identities: [{session,
//     seats: [{player, notAfter, delegation}]}]}; answers {queue, socket, mode, player}.
//   - the declaration comes from the listing (--game, --mode; --declaration is passed along, not read). The pool is the
//     listing's pool for that mode plus the channel; profile and fingerprint are the computers' own word.
//   - the socket (wss://…/match?ticket=…&accept=1) is opened with the same four headers on the upgrade request, signed
//     the same way over the socket URL exactly as returned and an empty body (<example code>). A refusal is HTTP 401
//     before the upgrade: socket_unsigned, socket_signature, or clock (with the server's time; the kit retries once).
//   - frames are keyed `type` (older builds: `t`); a proposal's end is `expires` (older: `until`), epoch ms; in the queue
//     `{waiting, waiting: <count>}`; the pause answer is `{paused, paused}`;
//   - `accept` carries the computer's player keys ({session, profile, fingerprint, mode, seats, sig}, sig over
//     "yougame accept1" ‖ proposal id); go carries `signedTicket` (the OMC ticket) beside the room's own `ticket`;
//   - a decline closes the decliner's socket 4001, a silence 4002; `didnt-start {proposal}` puts the others back with
//     `{cancelled, reason: "didnt-start"}`; the socket stays open 90 s after go.
// Frames go out with both `type` and `t`.
//
// Socket URLs hold a ticket: nothing here logs, prints or reports one.
import crypto from "node:crypto";
import { Computer } from "./client.mjs";
import { sign, sha256, delegationMsg, parseTicket } from "./omc.mjs";

export const QUEUE_PURPOSE = "omc queue1";
const UA = "Mozilla/5.0 (compatible; kit-mm)";

// Known differences reported as WARN without running. None since <example code> (a missed proposal is replayed).
export const WARNS = {};

// rule4 on YouGame: the pool is the listing's pool for the mode plus the channel. Profile and fingerprint are the
// computers' own word, and a listing declares its modes, so the channel is what the kit can vary.
export const POOLS = ["channel"];

// YOUGAME_AGENT_TEST=1: an agent's test seat, which plays on staging only (agents never play online on YouGame's
// production). productionYouGame matches yougame.co, its subdomains other than staging's (staging., rooms-staging.,
// <id>-stg.) and the workers.dev fallback, as engines/native/online/src/agent_test.hpp does in YouGame's repo.
export const agentTestSeat = (env = process.env) => env.YOUGAME_AGENT_TEST === "1";
export function productionYouGame(url) {
  let host;
  try { host = new URL(url).hostname.toLowerCase(); } catch { return false; }
  if (host === "yougame.co" || host === "yougame.lrosias.workers.dev") return true;
  if (!host.endsWith(".yougame.co")) return false;
  const label = host.split(".")[0];
  return !(label.includes("staging") || (label.length > 4 && label.endsWith("-stg")));
}

const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
const b64 = (b) => Buffer.from(b).toString("base64");

export function queueHeaders(session, url, body, { time, nonce } = {}) {
  const t = String(time ?? Math.floor(Date.now() / 1000));
  const n = nonce ?? crypto.randomBytes(18).toString("base64url");
  const z = Buffer.from([0]);
  const sig = sign(session, QUEUE_PURPOSE, url, z, t, z, n, z, sha256(body));
  return {
    "user-agent": UA,
    "omc-time": t,
    "omc-nonce": n,
    "omc-session": b64(session.pub),
    "omc-sig": b64(sig),
  };
}

function looksOmc(s) {
  if (typeof s !== "string") return false;
  try {
    parseTicket(Buffer.from(s, "base64"));
    return true;
  } catch {
    return false;
  }
}

export class YouGameComputer extends Computer {
  constructor(mm, { profile, name, yg }) {
    super(mm, { profile, name });
    this.yg = yg;
  }

  queueBody({ fingerprint, mode, channel, declaration }) {
    const seat = this.identity && {
      player: b64(this.player.pub),
      notAfter: this.notAfter,
      delegation: b64(
        sign(
          this.player,
          delegationMsg(this.profile, this.session.pub, 0, this.notAfter),
        ),
      ),
    };
    return {
      game: this.yg.game,
      pool: {
        profile: this.profile,
        fingerprint: b64(fingerprint),
        mode,
        ...(channel ? { channel } : {}),
        ...(this.yg.poolName ? { name: this.yg.poolName } : {}),
      },
      ...(declaration ? { declaration } : {}),
      identities: [{ session: b64(this.session.pub), seats: [seat] }],
      // An agent test seat says so (YouGame's production queue refuses it, <example code>); real players never do.
      ...(agentTestSeat() ? { omc_agent_test: true } : {}),
    };
  }

  // Same contract as Computer.queue (opts: signer, time, nonce, signUrl). Answers {status, json, headers, sent}, with
  // the socket URL kept out of json. Waits out a 429 (30 a minute per address) or a 503 and signs again.
  async queue(q, opts = {}) {
    this.fp = q.fingerprint;
    this.mode = q.mode;
    const body = JSON.stringify(this.queueBody(q));
    const url = this.mm.base + "/queue";
    for (let attempt = 0; ; attempt++) {
      const headers = queueHeaders(
        opts.signer ?? this.session,
        opts.signUrl ?? url,
        body,
        { time: opts.time ?? this.mm.now(), nonce: opts.nonce },
      );
      const r = await this.mm.post("/queue", JSON.parse(body), null, {
        headers,
      });
      if ((r.status === 429 || r.status === 503) && attempt < 4) {
        const wait = r.status === 429 ? 61000 : 10000;
        this.mm.log(
          `queue: ${r.status} ${r.json?.code ?? ""}, waiting ${wait / 1000} s`,
        );
        await sleep(wait);
        continue;
      }
      if (r.status < 300 && r.json?.socket) {
        this.queueId = r.json.queue;
        this.socketUrl = r.json.socket;
        r.json = { queue: r.json.queue, mode: r.json.mode };
      }
      return r;
    }
  }

  // Opens the socket with signed upgrade headers (signer: default our own session key). On a 401 clock refusal it signs
  // once more with the server's time. A refused upgrade leaves its answer on this.refusal.
  async connect({ url = this.socketUrl, timeout = 6000, settle = 1500, signer = this.session } = {}) {
    let time = this.mm.now();
    for (let attempt = 0; ; attempt++) {
      const headers = queueHeaders(signer, url, Buffer.alloc(0), { time });
      const ok = await this.openSocket(url, { timeout, settle, headers });
      const r = this.refusal;
      if (ok || attempt > 0 || r?.status !== 401 || r.json?.code !== "clock" || !Number.isFinite(r.json?.time))
        return ok;
      time = r.json.time;
    }
  }

  normalize(m) {
    if (m.type == null && m.t != null) m.type = m.t;
    if (m.type === "searching") m.type = "waiting";
    if (m.type === "proposal") {
      m.proposal ??= m.id;
      m.expires ??= m.until;
    }
    if (m.type === "go") {
      const omc = [m.signedTicket, m.ticket].find(looksOmc);
      if (m.ticket != null && m.ticket !== omc) m.roomTicket = m.ticket;
      if (omc) m.ticket = omc;
      else delete m.ticket;
    }
    if (m.type === "closed") {
      if (m.code === 4001) m.why = "declined";
      if (m.code === 4002) m.why = "accept_timeout";
    }
    return m;
  }

  // The accept identity (rooms/src/queue-ticket.ts): this computer's one seat, for the proposal it answers.
  identityFor(proposal) {
    const { profile, notAfter } = this;
    return {
      session: b64(this.session.pub),
      profile,
      fingerprint: b64(this.fp),
      mode: this.mode,
      seats: [
        {
          player: b64(this.player.pub),
          notAfter,
          delegation: b64(
            sign(
              this.player,
              delegationMsg(profile, this.session.pub, 0, notAfter),
            ),
          ),
        },
      ],
      sig: b64(
        sign(this.session, "yougame accept1", Buffer.from(proposal, "hex")),
      ),
    };
  }

  send(obj) {
    if (!this.ws || this.ws.readyState !== 1) return false;
    const out = { ...obj, t: obj.type };
    if (obj.type === "accept" && /^[0-9a-f]{32}$/.test(obj.proposal ?? ""))
      out.identity = this.identityFor(obj.proposal);
    this.ws.send(JSON.stringify(out));
    this.mm.log(`${this.name} -> ${obj.type}`);
    return true;
  }
}

// The target as kit.mjs uses it.
export function youGameTarget(o) {
  const yg = {
    game: o.game ?? null,
    poolName: o.poolName ?? null,
    declaration: o.declaration ?? null,
  };
  return {
    name: "yougame",
    mode: o.mode ?? "unranked",
    // <example code>/<example code>: a search whose socket drops keeps its place for 60 s and gets a missed proposal or go on
    // reconnect; keeps-place is checked after accept, the case <example code> added.
    reconnectAfterAccept: true,
    skips: {},
    warns: WARNS,
    pools: POOLS,
    async setup(ctx) {
      if (!yg.game)
        throw new Error("--target yougame needs --game <listing address name>");
      if (agentTestSeat() && productionYouGame(ctx.mm.base))
        throw new Error("agent test seat must use staging");
      // The queue lives at issuer.json's `matchmaker` (…/api/omc on YouGame), on the site the kit was pointed at.
      const j = await ctx.mm.issuer().catch(() => null);
      if (
        j?.matchmaker &&
        new URL(j.matchmaker).origin === new URL(ctx.mm.base).origin
      )
        ctx.mm.base = j.matchmaker.replace(/\/+$/, "");
      // Nothing to register: YouGame takes declarations from the listing.
      for (const k of ["base", "strict", "loose", "gap100", "gap1000", "other"])
        ctx.decls[k] = yg.declaration;
    },
    computer(mm, { profile, name }) {
      return new YouGameComputer(mm, { profile, name, yg });
    },
  };
}
