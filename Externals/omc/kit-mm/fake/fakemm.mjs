// A tiny in-process matchmaker for testing the kit: rules 1 to 5, signed requests, signed tickets, pause/resume,
// didnt-start, reconnect. Each entry in BREAKS turns one of those wrong, so the self-test can show the kit catches it.
// It speaks the wire the kit assumes (kit-mm/README.md "Wire the kit speaks"). Not a matchmaker to run for players.
import http from "node:http";
import crypto from "node:crypto";
import { accept as wsAccept, refuse as wsRefuse } from "./ws.mjs";
import {
  sha256,
  verify,
  newKey,
  u64,
  parseIdentity,
  delegationMsg,
  encodeTicket,
} from "../lib/omc.mjs";
import { REQ_PURPOSE } from "../lib/client.mjs";

export const BREAKS = {
  timer:
    "rule 1: holds an imperfect pairing up to 8 s, hoping for a better one",
  "one-side-limits": "rule 2: checks only the longest waiter's require/maxGap",
  "prefer-refuses": "rule 3: treats prefer as require",
  "ignore-channel": "rule 4: leaves the channel out of the pool key",
  "go-alone": "rule 5: sends go to whoever accepts first",
  "reset-wait":
    "rule 5: a fallen-through proposal puts the others back at the end of the queue",
  "proposal-leaks": "proposal names the opponent's key and an address",
  "bad-ticket-key": "go ticket signed by a key that is not in issuer.json",
  "ticket-seats": "go ticket's seats are not the players who queued",
  "reused-secret": "the same connection secret for every match",
  "no-replay-check": "accepts a replayed request (same nonce)",
  "no-url-check": "accepts a request whose signature is not over its own URL",
  "no-time-check": "accepts a stale time",
  "skew-no-time": "a time refusal does not say the server's time",
  "no-key-check":
    "queues an identity whose session key did not sign the request",
  "socket-anyone":
    "opens a queue entry's socket for any signed key (yougame: for any upgrade, signed or not)",
  "act-as-any": "honours accept/cancel naming another computer's queue",
  "pause-drops": "pause drops the queue entry",
  "didnt-start-drops": "didnt-start leaves the others stranded",
  "no-reconnect": "a dropped socket loses the queue entry (no replay)",
};

const b64 = (b) => Buffer.from(b).toString("base64");

export async function startFake({
  breaks = [],
  port = 0,
  stands = 3,
  log = () => {},
  // "yougame": also speak YouGame's queue (signed POST /api/omc/queue, /match?ticket=…&accept=1 opened by its URL,
  // `expires`, signedTicket, close 4001/4002; issuer.json honours no prefer, attributes or rating_hint), so the
  // self-test covers kit-mm's --target yougame adapter. The pool is game + mode + channel.
  flavor = "omc",
} = {}) {
  const brk = new Set(breaks);
  for (const b of brk) if (!BREAKS[b]) throw new Error(`unknown break: ${b}`);
  const issuerKey = newKey();
  const wrongKey = newKey();
  const keyId = crypto.randomBytes(8);
  const decls = new Map();
  const entries = new Map();
  const proposals = new Map();
  const matches = new Map();
  const nonces = new Map();
  let base;
  let host;

  const now = () => Math.floor(Date.now() / 1000);

  // A signed request: the OMC-* headers of an HTTP request.
  function auth(req, url, body) {
    const h = req.headers;
    return check(
      {
        key: h["omc-key"],
        time: h["omc-time"],
        nonce: h["omc-nonce"],
        sig: h["omc-signature"],
      },
      url,
      body,
    );
  }

  // The same signature, from headers or from a socket's first frame {type: "auth", key, time, nonce, sig}.
  function check(f, url, body) {
    if (!f.key || !f.time || !f.nonce || !f.sig)
      return { status: 401, json: { error: "unsigned" } };
    const key = Buffer.from(String(f.key), "base64");
    const time = Number(f.time);
    const nonce = Buffer.from(String(f.nonce), "base64");
    const sig = Buffer.from(String(f.sig), "base64");
    if (!brk.has("no-time-check") && !(Math.abs(time - now()) <= 60))
      return {
        status: 401,
        json: brk.has("skew-no-time")
          ? { error: "time" }
          : { error: "time", time: now() },
      };
    const nk = `${b64(key)}:${b64(nonce)}`;
    if (!brk.has("no-replay-check") && nonces.has(nk))
      return { status: 401, json: { error: "replay" } };
    const good = verify(
      key,
      sig,
      REQ_PURPOSE,
      url,
      Buffer.from([0]),
      u64(time),
      nonce,
      sha256(body),
    );
    if (!good && !brk.has("no-url-check"))
      return { status: 401, json: { error: "signature" } };
    nonces.set(nk, Date.now());
    return { ok: true, key };
  }

  setInterval(() => {
    for (const [k, t] of nonces) if (Date.now() - t > 180000) nonces.delete(k);
  }, 30000).unref();

  const send = (e, m) => {
    if (e.yg) m = ygFrame(e, m);
    if (m && e.conn?.open) e.conn.send(JSON.stringify(m));
  };

  // ---- YouGame flavor ----
  const siteTickets = new Map(); // socket ticket -> {entry id, template to start a new search from}
  const YG_MODES = ["unranked"];
  function ygFrame(e, m) {
    switch (m.type) {
      case "waiting":
        return { type: "waiting", waiting: entries.size };
      case "paused":
        return { type: "paused", paused: m.paused };
      case "proposal":
        return { type: "proposal", id: m.proposal, mode: m.mode, expires: Date.now() + m.stands * 1000 };
      case "go":
        return {
          type: "go",
          proposal: m.proposal,
          ...(m.signed ? { signedTicket: m.ticket } : {}),
          room: "KITROOM",
          slot: m.machine,
          ticket: "room-ticket." + crypto.randomBytes(8).toString("hex"),
        };
      case "cancelled":
        return {
          type: "cancelled",
          proposal: m.proposal,
          ...(m.reason === "didnt-start" ? { reason: "didnt-start" } : {}),
        };
      default:
        return m;
    }
  }
  // An accept's identity (rooms/src/queue-ticket.ts checkIdentity): null when absent or wrong.
  function ygIdentity(raw, proposal) {
    try {
      const session = Buffer.from(raw.session, "base64");
      const sig = Buffer.from(raw.sig, "base64");
      if (
        !verify(session, sig, "yougame accept1", Buffer.from(proposal, "hex"))
      )
        return null;
      const players = raw.seats.map((st, i) => {
        const player = Buffer.from(st.player, "base64");
        const ok = verify(
          player,
          Buffer.from(st.delegation, "base64"),
          delegationMsg(raw.profile, session, i, st.notAfter),
        );
        if (!ok || st.notAfter < now()) throw new Error("delegation");
        return player;
      });
      return {
        profile: raw.profile,
        fingerprint: Buffer.from(raw.fingerprint ?? "", "base64").toString("hex"),
        mode: raw.mode,
        players,
      };
    } catch {
      return null;
    }
  }
  const poolKey = (e) =>
    (e.yg ? [e.game, e.pool.mode, brk.has("ignore-channel") ? "" : (e.pool.channel ?? "")] : [
      e.pool.profile,
      e.pool.fingerprint,
      e.pool.mode,
      brk.has("ignore-channel") ? "" : (e.pool.channel ?? ""),
    ]).join("|");

  function attrMatch(def, va, vb) {
    if (va == null || vb == null) return false;
    switch (def.match) {
      case "same":
        return JSON.stringify(va) === JSON.stringify(vb);
      case "different":
        return JSON.stringify(va) !== JSON.stringify(vb);
      case "overlap":
        return [].concat(va).some((x) => [].concat(vb).includes(x));
      case "close":
        return Math.abs(Number(va) - Number(vb)) <= Number(def.within ?? 0);
      default:
        return true;
    }
  }

  function limitsHold(m, a, b) {
    if (m.maxGap != null && Math.abs(a.rating - b.rating) > m.maxGap)
      return false;
    for (const [name, def] of Object.entries(m.attributes ?? {}))
      if (
        def.strength === "require" &&
        !attrMatch(def, a.attrs[name], b.attrs[name])
      )
        return false;
    return true;
  }

  function score(a, b) {
    const m = a.decl;
    const names = [...(m.prefer ?? [])];
    for (const [n, d] of Object.entries(m.attributes ?? {}))
      if (d.strength === "prefer" && !names.includes(n)) names.push(n);
    return names.map((n) => {
      if (n === "rating")
        return Math.floor(
          Math.abs(a.rating - b.rating) / Math.max(1, m.window ?? 1),
        );
      if (n === "region") return a.region === b.region ? 0 : 1;
      const d = m.attributes?.[n];
      return d ? (attrMatch(d, a.attrs[n], b.attrs[n]) ? 0 : 1) : 0;
    });
  }
  const cmp = (x, y) => {
    for (let i = 0; i < Math.max(x.length, y.length); i++)
      if ((x[i] ?? 0) !== (y[i] ?? 0)) return (x[i] ?? 0) - (y[i] ?? 0);
    return 0;
  };

  function allowed(a, b) {
    if (!limitsHold(a.decl, a, b)) return false;
    if (!brk.has("one-side-limits") && !limitsHold(b.decl, a, b)) return false;
    if (brk.has("prefer-refuses") && score(a, b).some((x) => x > 0))
      return false;
    return true;
  }

  function tick() {
    const waiting = [...entries.values()]
      .filter((e) => e.state === "waiting")
      .sort((x, y) => x.since - y.since);
    const used = new Set();
    for (const a of waiting) {
      if (used.has(a)) continue;
      const cands = waiting.filter(
        (b) =>
          b !== a && !used.has(b) && poolKey(a) === poolKey(b) && allowed(a, b),
      );
      if (!cands.length) continue;
      cands.sort((x, y) => cmp(score(a, x), score(a, y)) || x.since - y.since);
      const best = cands[0];
      if (
        brk.has("timer") &&
        score(a, best).some((x) => x > 0) &&
        Date.now() - a.since < 8000
      )
        continue;
      used.add(a);
      used.add(best);
      propose([a, best]);
    }
  }
  setInterval(tick, 250).unref();

  function propose(members) {
    const id = crypto.randomBytes(16).toString("hex");
    const p = {
      id,
      members: members.map((e) => e.id),
      accepted: new Set(),
      mode: members[0].pool.mode,
    };
    proposals.set(id, p);
    p.timer = setTimeout(() => expire(p), stands * 1000);
    members.forEach((e, i) => {
      e.state = "proposed";
      e.proposal = id;
      const msg = { type: "proposal", proposal: id, mode: p.mode, stands };
      if (brk.has("proposal-leaks")) {
        const other = members[1 - i];
        msg.opponent = other.players[0].toString("hex");
        msg.address = "198.51.100.7:7400";
      }
      e.lastProposal = msg;
      send(e, msg);
    });
  }

  function backToQueue(e, reason, pid) {
    e.state = "waiting";
    e.proposal = null;
    e.lastProposal = null;
    e.lastGo = null;
    if (brk.has("reset-wait")) e.since = Date.now();
    send(e, { type: "cancelled", proposal: pid, reason });
    send(e, { type: "waiting", queue: e.id, since: e.since });
  }

  function remove(e, reason) {
    entries.delete(e.id);
    clearTimeout(e.dropTimer);
    if (e.yg) {
      const code = { declined: 4001, timeout: 4002 }[reason] ?? 1000;
      if (e.conn?.open) e.conn.close(code, reason);
      return;
    }
    send(e, { type: "cancelled", reason, queue: e.id });
  }

  function expire(p) {
    if (!proposals.has(p.id)) return;
    proposals.delete(p.id);
    for (const id of p.members) {
      const e = entries.get(id);
      if (!e) continue;
      if (p.accepted.has(id)) backToQueue(e, "timeout", p.id);
      else remove(e, "timeout");
    }
    tick();
  }

  function startMatch(p, only) {
    clearTimeout(p.timer);
    proposals.delete(p.id);
    const ms = p.members.map((id) => entries.get(id)).filter(Boolean);
    const ticketId = crypto.randomBytes(16);
    const yg = ms.some((e) => e.yg);
    if (yg)
      for (const e of ms) e.players = e.ygId?.players ?? [newKey().pub];
    const idOf = (e) => e.ygId ?? { ...e.pool };
    const signed =
      !yg ||
      ms.every(
        (e) =>
          e.ygId &&
          e.ygId.mode === e.pool.mode &&
          e.ygId.profile === ms[0].ygId?.profile &&
          e.ygId.fingerprint === ms[0].ygId?.fingerprint,
      );
    const seats = ms.map((e, i) => ({
      machine: i,
      seat: 0,
      team: 0,
      player: brk.has("ticket-seats") && i === 1 ? newKey().pub : e.players[0],
    }));
    const ticket = encodeTicket({
      host,
      keyId,
      key: brk.has("bad-ticket-key") ? wrongKey : issuerKey,
      id: ticketId,
      fingerprint: Buffer.from(idOf(ms[0]).fingerprint, "hex"),
      profile: idOf(ms[0]).profile,
      mode: ms[0].pool.mode,
      seats,
      notAfter: now() + 3600,
    });
    const secret = brk.has("reused-secret")
      ? Buffer.alloc(16, 7)
      : crypto.randomBytes(16);
    const mt = { members: ms.map((e) => e.id) };
    matches.set(b64(ticketId), mt);
    matches.set(p.id, mt);
    ms.forEach((e, i) => {
      if (only && e !== only) return;
      e.state = "matched";
      e.lastGo = {
        type: "go",
        proposal: p.id,
        ticket: b64(ticket),
        signed,
        host: 0,
        machine: i,
        secret: b64(secret),
        connect: [{ kind: "link" }],
      };
      send(e, e.lastGo);
    });
  }

  function onMessage(e, text) {
    let m;
    try {
      m = JSON.parse(text);
    } catch {
      return;
    }
    let target = e;
    if (brk.has("act-as-any") && m.queue && entries.has(m.queue))
      target = entries.get(m.queue);
    if (!entries.has(target.id)) return;
    if (e.yg) m.type ??= m.t;
    switch (m.type) {
      case "accept": {
        const p = proposals.get(m.proposal);
        if (!p || !p.members.includes(target.id))
          return send(e, { type: "error", error: "not your proposal" });
        if (e.yg) target.ygId = m.identity ? ygIdentity(m.identity, p.id) : null;
        p.accepted.add(target.id);
        if (brk.has("go-alone")) startMatch(p, target);
        else if (p.accepted.size === p.members.length) startMatch(p);
        return;
      }
      case "decline": {
        const p = proposals.get(m.proposal);
        if (!p || !p.members.includes(target.id)) return;
        clearTimeout(p.timer);
        proposals.delete(p.id);
        for (const id of p.members) {
          const o = entries.get(id);
          if (o && o !== target) backToQueue(o, "declined", p.id);
        }
        remove(target, "declined");
        return tick();
      }
      case "pause":
        if (target.state !== "waiting") return;
        if (brk.has("pause-drops")) return remove(target, "paused");
        target.state = "paused";
        if (target.yg) send(target, { type: "paused", paused: true });
        return;
      case "resume":
        if (target.state === "paused") target.state = "waiting";
        if (target.yg) send(target, { type: "paused", paused: false });
        return tick();
      case "cancel": {
        const p = target.proposal && proposals.get(target.proposal);
        if (p) {
          clearTimeout(p.timer);
          proposals.delete(p.id);
          for (const id of p.members) {
            const o = entries.get(id);
            if (o && o !== target) backToQueue(o, "cancelled", p.id);
          }
        }
        remove(target, "cancelled");
        return tick();
      }
      case "didnt-start": {
        const key = m.proposal ?? m.ticket;
        const mt = matches.get(key);
        if (
          !mt ||
          !mt.members.includes(target.id) ||
          brk.has("didnt-start-drops")
        )
          return;
        for (const [k, v] of matches) if (v === mt) matches.delete(k);
        for (const id of mt.members) {
          const o = entries.get(id);
          if (o && o !== target) backToQueue(o, "didnt-start");
        }
        remove(target, "didnt-start");
        return tick();
      }
    }
  }

  async function readBody(req) {
    const chunks = [];
    for await (const c of req) chunks.push(c);
    return Buffer.concat(chunks);
  }

  // YouGame's POST /api/omc/queue (web/src/app/api/omc/queue/route.ts): headers omc-time, omc-nonce, omc-session,
  // omc-sig over "omc queue1" ‖ url ‖ 0 ‖ time ‖ 0 ‖ nonce ‖ 0 ‖ SHA-256(body); the replay check comes last.
  function ygQueue(req, res, body) {
    const h = req.headers;
    const [time, nonce, session, sig] = ["omc-time", "omc-nonce", "omc-session", "omc-sig"].map(
      (k) => h[k],
    );
    if (!time || !nonce || !session || !sig || !/^\d+$/.test(time))
      return reply(res, 401, { code: "unsigned" });
    if (!brk.has("no-time-check") && Math.abs(Number(time) - now()) > 300)
      return reply(
        res,
        401,
        brk.has("skew-no-time") ? { code: "clock" } : { code: "clock", time: now() },
      );
    const z = Buffer.from([0]);
    const sessionPub = Buffer.from(session, "base64");
    const good = verify(
      sessionPub,
      Buffer.from(sig, "base64"),
      "omc queue1",
      base + "/api/omc/queue",
      z,
      time,
      z,
      nonce,
      z,
      sha256(body),
    );
    if (!good && !brk.has("no-url-check")) return reply(res, 401, { code: "bad_signature" });
    let obj;
    try {
      obj = JSON.parse(body.toString("utf8"));
    } catch {
      return reply(res, 400, { code: "bad_request" });
    }
    const idn = obj.identities?.[0];
    const seat = idn?.seats?.[0];
    if (!obj.game || !obj.pool?.profile || !obj.pool?.fingerprint || !seat)
      return reply(res, 400, { code: "bad_request" });
    if (!YG_MODES.includes(obj.pool.mode)) return reply(res, 404, { code: "no_pool" });
    const idSession = Buffer.from(idn.session ?? "", "base64");
    if (!brk.has("no-key-check") && !idSession.equals(sessionPub))
      return reply(res, 401, { code: "bad_signature" });
    const player = Buffer.from(seat.player ?? "", "base64");
    if (
      !verify(
        player,
        Buffer.from(seat.delegation ?? "", "base64"),
        delegationMsg(obj.pool.profile, idSession, 0, seat.notAfter),
      )
    )
      return reply(res, 401, { code: "bad_delegation" });
    if (seat.notAfter < now()) return reply(res, 401, { code: "delegation_expired" });
    const nk = `yg:${session}:${nonce}`;
    if (!brk.has("no-replay-check") && nonces.has(nk)) return reply(res, 401, { code: "replay" });
    nonces.set(nk, Date.now());
    const template = {
      game: obj.game,
      pool: {
        profile: obj.pool.profile,
        fingerprint: Buffer.from(obj.pool.fingerprint, "base64").toString("hex"),
        mode: obj.pool.mode,
        channel: obj.pool.channel ?? null,
      },
      sessionPub: idSession,
      players: [player],
    };
    const e = ygEntry(template);
    const ticket = crypto.randomBytes(24).toString("base64url");
    siteTickets.set(ticket, { id: e.id, template });
    e.dropTimer = setTimeout(
      () => entries.get(e.id) === e && !e.conn && entries.delete(e.id),
      60000,
    );
    return reply(res, 200, {
      queue: e.id,
      socket: base.replace(/^http/, "ws") + "/match?ticket=" + ticket + "&accept=1",
      mode: obj.pool.mode,
      player: { id: "guest-" + e.id.slice(0, 8), name: "Guest" },
    });
  }

  // The socket upgrade's signature: null when good, else the 401 body.
  function ygSocketCheck(req, url, sessionPub) {
    const h = req.headers;
    const [time, nonce, session, sig] = ["omc-time", "omc-nonce", "omc-session", "omc-sig"].map(
      (k) => h[k],
    );
    if (!time || !nonce || !session || !sig || !/^\d+$/.test(time))
      return { code: "socket_unsigned" };
    if (!brk.has("no-time-check") && Math.abs(Number(time) - now()) > 300)
      return { code: "clock", time: now() };
    const z = Buffer.from([0]);
    const key = Buffer.from(session, "base64");
    const good =
      key.equals(sessionPub) &&
      verify(key, Buffer.from(sig, "base64"), "omc queue1", url, z, time, z, nonce, z, sha256(Buffer.alloc(0)));
    return good ? null : { code: "socket_signature" };
  }

  function ygEntry(t) {
    const e = {
      id: crypto.randomBytes(12).toString("hex"),
      yg: true,
      game: t.game,
      sessionPub: t.sessionPub,
      players: t.players,
      pool: { ...t.pool },
      decl: {},
      attrs: {},
      rating: 1500,
      since: Date.now(),
      state: "waiting",
      conn: null,
    };
    entries.set(e.id, e);
    return e;
  }

  const reply = (res, status, json) => {
    // A time refusal without the time must not leak it through the Date header either.
    if (brk.has("skew-no-time")) res.sendDate = false;
    res.writeHead(status, { "content-type": "application/json" });
    res.end(JSON.stringify(json));
  };

  const server = http.createServer(async (req, res) => {
    try {
      const path = req.url;
      if (req.method === "GET" && path === "/.well-known/omc/issuer.json")
        return reply(res, 200, {
          matchmaker: flavor === "yougame" ? base + "/api/omc" : base,
          results: null,
          keys: [
            { id: keyId.toString("hex"), key: issuerKey.pub.toString("hex") },
          ],
          honours:
            flavor === "yougame"
              ? { prefer: [], attributes: false, rating_hint: false }
              : {
                  prefer: ["rating", "region", "attributes"],
                  attributes: true,
                  rating_hint: true,
                },
        });
      if (req.method !== "POST") return reply(res, 404, { error: "not found" });
      const body = await readBody(req);
      if (flavor === "yougame" && path === "/api/omc/queue")
        return ygQueue(req, res, body);
      const a = auth(req, base + path, body);
      if (!a.ok) return reply(res, a.status, a.json);
      let obj;
      try {
        obj = JSON.parse(body.toString("utf8"));
      } catch {
        return reply(res, 400, { error: "json" });
      }
      if (path === "/declarations") {
        const hash = sha256(body).toString("hex");
        decls.set(hash, obj);
        return reply(res, 200, { declaration: hash });
      }
      if (path === "/queue") {
        const decl = decls.get(obj.declaration);
        if (!decl)
          return reply(res, 400, { error: "declaration not registered" });
        const mode = decl.modes?.find((x) => x.id === obj.pool?.mode);
        if (!mode) return reply(res, 400, { error: "mode not in declaration" });
        if (decl.game !== obj.pool.profile)
          return reply(res, 400, { error: "declaration is for another game" });
        let id;
        try {
          id = parseIdentity(
            Buffer.from(obj.computers?.[0]?.identity ?? "", "base64"),
          );
        } catch {
          return reply(res, 400, { error: "identity" });
        }
        if (!brk.has("no-key-check") && !id.sessionPub.equals(a.key))
          return reply(res, 403, { error: "identity is not the signer's" });
        for (const [i, s] of id.seats.entries())
          if (
            s.notAfter < now() ||
            !verify(
              s.player,
              s.delegation,
              delegationMsg(obj.pool.profile, id.sessionPub, i, s.notAfter),
            )
          )
            return reply(res, 403, { error: "delegation" });
        const e = {
          id: crypto.randomBytes(12).toString("hex"),
          sessionPub: id.sessionPub,
          players: id.seats.map((s) => s.player),
          pool: obj.pool,
          decl: mode.matching ?? {},
          attrs: obj.settings?.attributes ?? {},
          region: obj.settings?.region,
          rating: obj.rating_hint?.[0]?.rating ?? 1500,
          since: Date.now(),
          state: "waiting",
          conn: null,
        };
        entries.set(e.id, e);
        e.dropTimer = setTimeout(
          () => entries.get(e.id) === e && !e.conn && remove(e, "no socket"),
          60000,
        );
        return reply(res, 200, {
          queue: e.id,
          socket: base.replace(/^http/, "ws") + "/socket/" + e.id,
        });
      }
      return reply(res, 404, { error: "not found" });
    } catch (err) {
      log(`fake error: ${err.stack}`);
      reply(res, 500, { error: "internal" });
    }
  });

  // The socket: upgraded unauthenticated (browsers can't set headers), then the first frame must be a good
  // {type: "auth"} signed over the socket URL with an empty body, by the entry's own session key; else close 4003.
  server.on("upgrade", (req, socket) => {
    if (flavor === "yougame" && req.url.startsWith("/match?")) {
      const q = new URL(req.url, base).searchParams;
      const st = siteTickets.get(q.get("ticket") ?? "");
      if (!st) return wsRefuse(socket, 401, { error: "Bad ticket" });
      // The upgrade carries omc-time/nonce/session/sig, signed like the queue request over the socket URL and an
      // empty body, by the entry's own session key (<example code>). A ticket whose search ended starts a new one.
      if (!brk.has("socket-anyone")) {
        const no = ygSocketCheck(req, base.replace(/^http/, "ws") + req.url, st.template.sessionPub);
        if (no) return wsRefuse(socket, 401, no);
      }
      let e = entries.get(st.id);
      if (!e) {
        e = ygEntry(st.template);
        st.id = e.id;
      }
      clearTimeout(e.dropTimer);
      const conn = wsAccept(req, socket);
      conn.on("close", () => {
        // A search whose socket drops keeps its place for 60 s and gets a missed proposal (same id) or go when it
        // reopens (<example code>, <example code>). If it never comes back, its proposal lapses as usual.
        if (e.conn !== conn || entries.get(e.id) !== e) return;
        e.conn = null;
        const p = e.proposal && proposals.get(e.proposal);
        if (!brk.has("no-reconnect")) {
          clearTimeout(e.dropTimer);
          e.dropTimer = setTimeout(() => {
            if (e.conn || entries.get(e.id) !== e) return;
            entries.delete(e.id);
            const q = e.proposal && proposals.get(e.proposal);
            if (q) {
              clearTimeout(q.timer);
              proposals.delete(q.id);
              for (const id of q.members) {
                const o = entries.get(id);
                if (o) backToQueue(o, "left", q.id);
              }
            }
          }, 60000);
          return;
        }
        entries.delete(e.id);
        if (p) {
          clearTimeout(p.timer);
          proposals.delete(p.id);
          for (const id of p.members) {
            const o = entries.get(id);
            if (o) backToQueue(o, "left", p.id);
          }
        }
      });
      e.conn = conn;
      conn.on("message", (t) => onMessage(e, t));
      send(e, { type: "waiting" });
      if (e.state === "proposed" && e.lastProposal && proposals.has(e.proposal))
        send(e, e.lastProposal);
      if (e.state === "matched" && e.lastGo) send(e, e.lastGo);
      return;
    }
    const mt = /^\/socket\/([0-9a-f]+)$/.exec(req.url);
    const e = mt && entries.get(mt[1]);
    if (!e) return wsRefuse(socket, 404, { error: "no such queue entry" });
    const conn = wsAccept(req, socket);
    const url = base.replace(/^http/, "ws") + req.url;
    const deny = (why) => conn.close(4003, why);
    const late = setTimeout(() => deny("no auth"), 5000);
    conn.once("close", () => clearTimeout(late));
    conn.once("message", (text) => {
      clearTimeout(late);
      let f;
      try {
        f = JSON.parse(text);
      } catch {
        return deny("not auth");
      }
      if (f?.type !== "auth") return deny("not auth");
      const a = check(f, url, Buffer.alloc(0));
      if (!a.ok) return deny(a.json.error);
      if (!brk.has("socket-anyone") && !a.key.equals(e.sessionPub))
        return deny("not your queue entry");
      if (entries.get(e.id) !== e) return deny("gone");
      opened(e, conn);
    });
  });

  function opened(e, conn) {
    if (e.conn?.open) e.conn.close();
    e.conn = conn;
    clearTimeout(e.dropTimer);
    conn.on("message", (t) => onMessage(e, t));
    conn.on("close", () => {
      if (e.conn !== conn) return;
      e.conn = null;
      if (brk.has("no-reconnect")) {
        entries.delete(e.id);
        const p = e.proposal && proposals.get(e.proposal);
        if (p) {
          clearTimeout(p.timer);
          proposals.delete(p.id);
          for (const id of p.members) {
            const o = entries.get(id);
            if (o) backToQueue(o, "left", p.id);
          }
        }
        return;
      }
      e.dropTimer = setTimeout(() => {
        if (!e.conn && entries.get(e.id) === e) entries.delete(e.id);
      }, 60000);
    });
    send(e, { type: "waiting", queue: e.id, since: e.since });
    if (e.state === "proposed" && e.lastProposal && proposals.has(e.proposal))
      send(e, e.lastProposal);
    if (e.state === "matched" && e.lastGo) send(e, e.lastGo);
  }

  await new Promise((r) => server.listen(port, "127.0.0.1", r));
  base = `http://127.0.0.1:${server.address().port}`;
  host = `127.0.0.1:${server.address().port}`;
  return {
    url: base,
    close: () =>
      new Promise((r) => {
        server.closeAllConnections?.();
        server.close(() => r());
      }),
  };
}

// Run on its own: node fake/fakemm.mjs [--port N] [--break name,...]
if (import.meta.url === `file://${process.argv[1]}`) {
  const args = process.argv.slice(2);
  const get = (k) => {
    const i = args.indexOf(k);
    return i >= 0 ? args[i + 1] : undefined;
  };
  const breaks = (get("--break") ?? "").split(",").filter(Boolean);
  const f = await startFake({ port: Number(get("--port") ?? 0), breaks });
  console.log(
    `fake matchmaker at ${f.url}${breaks.length ? ` (broken: ${breaks.join(", ")})` : ""}`,
  );
}
