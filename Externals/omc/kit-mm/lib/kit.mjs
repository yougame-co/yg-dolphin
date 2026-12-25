// The checks. Each one queues throwaway guest computers on its own private channel and fingerprint, so checks never
// meet each other's players, and reports PASS / FAIL / WARN / SKIP / ERROR with a plain-words detail.
import crypto from "node:crypto";
import { Matchmaker, Computer, serverTime } from "./client.mjs";
import { newKey, parseTicket, verifyTicket } from "./omc.mjs";
import { youGameTarget } from "./yougame.mjs";

const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
class Fail extends Error {}
class Warn extends Error {}
class Skip extends Error {}
const fail = (m) => {
  throw new Fail(m);
};

export function lineup(split = "1+1") {
  const seats = split.split("+").map(Number);
  if (seats.length < 2 || seats.length > 4 ||
      seats.some((n) => !Number.isInteger(n) || n < 1) ||
      seats.reduce((a, b) => a + b, 0) > 8)
    throw new Error("expected 2 to 4 computers with 1 to 8 total seats");
  return seats;
}

export function checkSeats(t, computers) {
  if (t.roster) {
    const n = computers.length, m = t.seats.length, r = t.roster, p = t.policy;
    if (r.length !== 2 + n + 4 * m || r[0] !== n || r[1] !== m ||
        p?.length !== 4 || p[0] || p.some((v) => v > 1) || (p[1] && p[2]) ||
        t.commit?.length !== 32)
      fail("invalid roster, policy or commit");
    const masks = new Uint8Array(n);
    let last = -1;
    for (const [i, s] of t.seats.entries()) {
      const at = 2 + n + 4 * i, port = r[at];
      if (port >= 8 || port <= last || r[at + 1] !== s.machine ||
          r[at + 2] !== s.seat || r[at + 3] !== s.team)
        fail("ticket rows differ from the committed roster");
      masks[s.machine] |= 1 << port;
      last = port;
    }
    if (masks.some((mask, i) => !mask || mask !== r[2 + i]))
      fail("ticket masks differ from seat ownership");
  }
  const pending = computers.map((c) => (c.players ?? [c.player]).map((p) => p.pub));
  for (let peer = 0; peer < computers.length; peer++) {
    const seats = t.seats.filter((s) => s.machine === peer);
    const i = pending.findIndex((players) => players.length === seats.length &&
      seats.every((s, j) => s.seat === j && s.player.equals(players[j])));
    if (i < 0) fail("ticket seats do not match the queued computers");
    pending.splice(i, 1);
  }
  if (t.seats.some((s) => s.machine >= computers.length))
    fail("ticket has an extra machine");
}

function declaration(game, matching = {}, modes = ["1v1"], seats = lineup()) {
  const base = {
    prefer: ["side"],
    maxGap: null,
    window: 100,
    require: {},
    attributes: {
      side: { type: "text", match: "same", strength: "prefer" },
      stage_list: { type: "set", match: "overlap", strength: "prefer" },
      bloc: { type: "set", match: "overlap", strength: "require" },
    },
    playerMaySet: ["side", "stage_list"],
  };
  const m = {
    ...base,
    ...matching,
    attributes: { ...base.attributes, ...(matching.attributes ?? {}) },
  };
  const mode = (id) => ({
    id,
    players: seats.reduce((n, count) => n + count, 0),
    teams: 0,
    seatsPerComputer: Math.max(...seats),
    gameSeats: 0,
    match: "omc",
    runBy: "players",
    result: "placements",
    signedBy: "all",
    rated: false,
    matching: m,
  });
  return {
    omc_declaration: 1,
    game,
    modes: modes.map(mode),
  };
}

export const CHECKS = [
  ["issuer", "FAIL", "issuer.json lists the matchmaker's signing keys"],
  [
    "match.basic",
    "FAIL",
    "rule 5: a pair is proposed, nobody gets go before both accept, then both get go",
  ],
  [
    "proposal.names-nobody",
    "FAIL",
    "a proposal names nobody and carries no address",
  ],
  [
    "go.ticket",
    "FAIL",
    "go's ticket is signed by a key in issuer.json, for this pool, with the seats that queued",
  ],
  [
    "go.secret",
    "FAIL",
    "go's secret: 10+ bytes, the same for both computers, new for every match",
  ],
  [
    "rule1.no-timer",
    "FAIL",
    "rule 1: an imperfect pairing available now is offered now, not held for a better one",
  ],
  [
    "rule2.require-both-sides",
    "FAIL",
    "rule 2: a require on either side blocks the pairing, whichever side waited longer",
  ],
  [
    "rule2.maxgap-stricter",
    "FAIL*",
    "rule 2: the stricter maxGap of the two applies (WARN-level unless issuer.json says it uses rating_hint)",
  ],
  [
    "rule3.lone-pair",
    "FAIL",
    "rule 3: a prefer that does not hold still matches a lone pair",
  ],
  [
    "rule3.prefer-ranks",
    "FAIL",
    "rule 3: among allowed pairings the longest waiter's prefer picks",
  ],
  [
    "rule4.pool-first",
    "FAIL",
    "rule 4: different profile, fingerprint, mode or channel never meet",
  ],
  [
    "rule5.decline",
    "FAIL",
    "rule 5: on decline the other gets cancelled, no go, and is back in the queue",
  ],
  [
    "rule5.timeout",
    "FAIL",
    "rule 5: when one never accepts the other gets cancelled, no go, and is back in the queue",
  ],
  [
    "rule5.wait-kept",
    "FAIL",
    "rule 5: after a fall-through the other keeps its original waiting time",
  ],
  ["auth.replay", "FAIL", "a replayed queue request is refused"],
  [
    "auth.wrong-url",
    "FAIL",
    "a request signed for another matchmaker's URL is refused",
  ],
  [
    "auth.stale-time",
    "FAIL",
    "a request with a time 10 minutes off is refused",
  ],
  [
    "auth.skew-answer",
    "FAIL",
    "the time refusal says the matchmaker's time, and a retry with it works",
  ],
  [
    "auth.other-key",
    "FAIL",
    "a queue request for someone else's identity is refused",
  ],
  [
    "auth.socket-other",
    "FAIL",
    "another computer's socket cannot be opened with your key",
  ],
  [
    "auth.act-as-other",
    "FAIL",
    "cancel and accept naming another computer's queue are not honoured",
  ],
  [
    "pause.resume",
    "FAIL",
    "pause keeps the place without matching; resume returns it",
  ],
  [
    "didnt-start.returns-others",
    "FAIL",
    "didnt-start sends the others back to the queue",
  ],
  [
    "reconnect.keeps-place",
    "WARN",
    "a socket dropped and reopened within 60 s keeps the queue entry",
  ],
  [
    "reconnect.replays-proposal",
    "WARN",
    "a proposal made while the socket was down is replayed on reconnect",
  ],
  [
    "reconnect.replays-go",
    "WARN",
    "a go sent while the socket was down is replayed on reconnect",
  ],
];

export async function runKit(opts) {
  const o = {
    offer: 5000,
    hold: 4000,
    slack: 4000,
    channel: `test-kitmm-${crypto.randomBytes(3).toString("hex")}`,
    profile: "kitmm-toy@0",
    log: () => {},
    only: null,
    target: "omc",
    ...opts,
  };
  if (o.seats) {
    if (o.target !== "omc") throw new Error("--seats requires the OMC target");
    o.lineup = lineup(o.seats);
    o.mode ??= o.lineup.join("+") === "1+1" ? "1v1" : "ffa";
    o.only ??= ["issuer", "match.basic", "go.ticket"];
  }
  const mm = new Matchmaker(o.matchmaker, { issuer: o.issuer, log: o.log });
  const dev = newKey();
  const results = [];
  const target = o.target === "yougame" ? youGameTarget(o) : omcTarget(o);
  const ctx = { mm, o, dev, decls: {}, issuer: null, live: [], target };
  ctx.mode = target.mode;
  const started = new Date().toISOString();

  let setupError = null;
  try {
    await target.setup(ctx);
  } catch (e) {
    setupError = e.message;
  }

  for (const [id, level, title] of CHECKS) {
    if (o.only && !o.only.some((p) => id === p || id.startsWith(p + ".")))
      continue;
    const t0 = Date.now();
    let status = "PASS";
    let detail = "";
    let lvl =
      level === "FAIL*"
        ? ctx.issuer?.honours?.rating_hint === true
          ? "FAIL"
          : "WARN"
        : level;
    ctx.check = id;
    ctx.ch = `${o.channel}-${results.length}`;
    ctx.fp = o.fingerprint
      ? Buffer.from(o.fingerprint, "hex")
      : crypto.randomBytes(32);
    try {
      if (setupError && id !== "issuer") throw new Error(setupError);
      if (target.skips[id]) throw new Skip(target.skips[id]);
      const unhonoured = honoursSkip(ctx, id);
      if (unhonoured) throw new Skip(unhonoured);
      if (target.warns?.[id]) throw new Warn(target.warns[id]);
      const r = await TESTS[id](ctx);
      if (r && typeof r === "object") {
        detail = r.detail ?? "";
        if (r.level) lvl = r.level;
      } else detail = r ?? "";
    } catch (e) {
      if (e instanceof Fail) {
        status = lvl.startsWith("WARN") ? "WARN" : "FAIL";
        detail = e.message;
      } else if (e instanceof Warn) {
        status = "WARN";
        detail = e.message;
      } else if (e instanceof Skip) {
        status = "SKIP";
        detail = e.message;
      } else {
        status = "ERROR";
        detail = e.message;
      }
    } finally {
      await cleanup(ctx);
    }
    results.push({
      id,
      level: lvl,
      status,
      title,
      detail,
      ms: Date.now() - t0,
    });
    o.onResult?.(results[results.length - 1]);
  }
  const failed = results.filter(
    (r) => (r.status === "FAIL" || r.status === "ERROR") && r.level === "FAIL",
  );
  return {
    kit: "kit-mm 0.2",
    protocol: "MATCHMAKER-PROTOCOL draft 6 (kit-mm/README.md: Wire the kit speaks)",
    target: target.name,
    matchmaker: o.matchmaker,
    channel: o.channel,
    mode: ctx.mode,
    ...(target.notes?.size ? { notes: [...target.notes] } : {}),
    started,
    finished: new Date().toISOString(),
    ok: failed.length === 0,
    results,
  };
}

// The OMC wire (lib/client.mjs): declarations registered with the matchmaker, signed requests and sockets.
function omcTarget(o) {
  const mode = o.mode ?? "1v1";
  const tier = (strength) => ({
    attributes: { tier: { type: "number", match: "same", strength } },
  });
  return {
    name: "omc",
    mode,
    skips: {},
    pools: ["fingerprint", "mode", "channel", "profile"],
    async setup(ctx) {
      const regs = {
        base: declaration(o.profile, {}, [mode, mode + "b"], o.lineup),
        strict: declaration(o.profile, tier("require"), [mode]),
        loose: declaration(o.profile, tier("prefer"), [mode]),
        gap100: declaration(o.profile, { maxGap: 100, prefer: ["rating"] }, [mode]),
        gap1000: declaration(o.profile, { maxGap: 1000, prefer: ["rating"] }, [mode]),
        other: declaration(o.profile.replace(/@/, "-other@"), {}, [mode]),
      };
      try {
        for (const [k, d] of Object.entries(regs))
          ctx.decls[k] = await ctx.mm.register(d, ctx.dev);
      } catch (e) {
        throw new Error(`could not register the kit's declarations: ${e.message}`);
      }
    },
    computer(mm, args) {
      return new Computer(mm, args);
    },
  };
}

async function cleanup(ctx) {
  for (const c of ctx.live) {
    c.send({ type: "cancel" });
  }
  await sleep(ctx.live.length ? 150 : 0);
  for (const c of ctx.live) c.close();
  ctx.live = [];
}

// Queue one guest computer and open its socket.
async function join(ctx, name, q = {}) {
  const c = ctx.target.computer(ctx.mm, {
    profile: q.profile ?? ctx.o.profile,
    seats: q.seats,
    wire: ctx.o.lineup ? "OMC1" : undefined,
    name,
  });
  ctx.live.push(c);
  const r = await c.queue({
    fingerprint: q.fp ?? ctx.fp,
    mode: q.mode ?? ctx.mode,
    channel: q.channel ?? ctx.ch,
    declaration: ctx.decls[q.decl ?? "base"],
    settings: q.settings ?? {},
    attributes: {
      bloc: ["all"],
      side: "x",
      stage_list: ["s1"],
      ...(q.attrs ?? {}),
    },
    rating: q.rating,
  });
  if (r.status >= 300 || !c.queueId)
    throw new Error(
      `${name}: queue refused: HTTP ${r.status} ${JSON.stringify(r.json)}`,
    );
  if (!(await c.connect()))
    throw new Error(`${name}: its own socket was refused`);
  return c;
}

const isProposal = (m) => m.type === "proposal";
const isGo = (m) => m.type === "go";
const isCancelled = (m) => m.type === "cancelled";
const pid = (m) => m?.proposal ?? m?.id;

async function proposalsFor(ctx, cs, ms = ctx.o.offer, from = {}) {
  return Promise.all(
    cs.map((c) => c.waitFor(isProposal, ms, from[c.name] ?? 0)),
  );
}
function noneProposed(cs, from = {}) {
  return cs
    .filter((c) => c.seen("proposal", from[c.name] ?? 0).length)
    .map((c) => c.name);
}
const marks = (cs) =>
  Object.fromEntries(cs.map((c) => [c.name, c.msgs.length]));
const stands = (p, ctx) => {
  const s = Number(p?.stands ?? p?.ttl);
  if (s > 0) return Math.min(s * 1000, 30000);
  const e = Number(p?.expires);
  if (e > 0)
    return Math.min(Math.max((e > 1e12 ? e : e * 1000) - Date.now(), 0), 30000);
  return 10000;
};

async function fullMatch(ctx, a, b) {
  const [pa, pb] = await proposalsFor(ctx, [a, b]);
  if (!pa || !pb)
    fail(
      `no proposal within ${ctx.o.offer / 1000} s (got: ${a.name} ${!!pa}, ${b.name} ${!!pb})`,
    );
  a.send({ type: "accept", proposal: pid(pa) });
  b.send({ type: "accept", proposal: pid(pb) });
  const [ga, gb] = await Promise.all([
    a.waitFor(isGo, ctx.o.offer),
    b.waitFor(isGo, ctx.o.offer),
  ]);
  if (!ga || !gb)
    fail(
      `both accepted but go did not reach both (${a.name} ${!!ga}, ${b.name} ${!!gb})`,
    );
  return { pa, pb, ga, gb };
}

function ticketOf(go) {
  const raw = go.ticket ?? go.signedTicket;
  if (typeof raw !== "string") fail("go carries no ticket");
  return { raw, t: parseTicket(Buffer.from(raw, "base64")) };
}

const hexes = (b) => [
  b.toString("hex"),
  b.toString("base64"),
  b.toString("base64url"),
];

const TESTS = {
  async issuer(ctx) {
    let j;
    try {
      j = await ctx.mm.issuer();
    } catch (e) {
      fail(`${ctx.mm.issuerUrl}: ${e.message}`);
    }
    ctx.issuer = j;
    if (!Array.isArray(j.keys) || !j.keys.length)
      fail("issuer.json has no keys list");
    for (const k of j.keys)
      if (
        !/^[0-9a-f]{16}$/i.test(k.id ?? "") ||
        !/^[0-9a-f]{64}$/i.test(k.key ?? "")
      )
        fail(
          `key entry not {id: 8 bytes hex, key: 32 bytes hex}: ${JSON.stringify(k)}`,
        );
    const notes = [];
    if (!j.matchmaker) notes.push("no `matchmaker` field");
    else if (j.matchmaker.replace(/\/+$/, "") !== ctx.mm.base)
      notes.push(
        `its matchmaker is ${j.matchmaker}, the kit was pointed at ${ctx.mm.base}`,
      );
    if (!j.honours)
      notes.push(
        "no `honours` field (rule 7): the kit assumes it honours everything",
      );
    return `${j.keys.length} key(s)${notes.length ? "; " + notes.join("; ") : ""}`;
  },

  async "match.basic"(ctx) {
    const computers = [];
    for (const seats of ctx.o.lineup ?? lineup())
      computers.push(await join(ctx, String.fromCharCode(65 + computers.length), { seats }));
    const offers = await proposalsFor(ctx, computers);
    if (offers.some((p) => !p))
      fail("a queued computer received no proposal");
    for (const [i, c] of computers.entries()) {
      if (i === computers.length - 1) {
        await sleep(1500);
        if (computers.some((peer) => peer.seen("go").length))
          fail("go was sent before every computer accepted");
      }
      c.send({ type: "accept", proposal: pid(offers[i]) });
    }
    const replies = await Promise.all(computers.map((c) => c.waitFor(isGo, ctx.o.offer)));
    if (replies.some((g) => !g)) fail("go did not reach every computer");
    const [a, b] = computers, [pa, pb] = offers, [ga, gb] = replies;
    ctx.m1 = { a, b, pa, pb, ga, gb, fp: ctx.fp, computers, replies };
    if (!ctx.o.lineup) {
      ctx.live = [];
      ctx.keep = computers;
    }
    return "proposed, held until every computer accepted, go to all";
  },

  async "proposal.names-nobody"(ctx) {
    const m = ctx.m1;
    if (!m) throw new Skip("needs match.basic");
    const bad = [];
    for (const [me, other, p] of [
      [m.a, m.b, m.pa],
      [m.b, m.a, m.pb],
    ]) {
      const text = JSON.stringify(p);
      for (const [what, b] of [
        ["player key", other.player.pub],
        ["session key", other.session.pub],
      ])
        if (hexes(b).some((h) => text.includes(h)))
          bad.push(`${me.name}'s proposal holds the opponent's ${what}`);
      if (other.queueId && text.includes(other.queueId))
        bad.push(`${me.name}'s proposal holds the opponent's queue id`);
      if (
        /\b\d{1,3}(\.\d{1,3}){3}\b/.test(text) ||
        /\[?[0-9a-f]{1,4}(:[0-9a-f]{0,4}){2,7}\]?:\d+/i.test(text)
      )
        bad.push(`${me.name}'s proposal holds an address`);
    }
    if (bad.length) fail(bad.join("; "));
    const extra = Object.keys(m.pa).filter(
      (k) =>
        ![
          "type",
          "proposal",
          "id",
          "mode",
          "stands",
          "ttl",
          "expires",
          "until",
          "t",
          "_at",
        ].includes(k),
    );
    return extra.length
      ? `clean; other fields seen: ${extra.join(", ")}`
      : "id, mode and how long it stands only";
  },

  async "go.ticket"(ctx) {
    const m = ctx.m1;
    if (!m) throw new Skip("needs match.basic");
    if (!ctx.issuer) throw new Skip("needs issuer.json");
    const tickets = m.replies.map(ticketOf);
    const A = tickets[0];
    const notes = [];
    if (tickets.some((t) => t.raw !== A.raw)) notes.push("computers got different tickets");
    for (const [i, { t }] of tickets.entries()) {
      const who = m.computers[i].name;
      const k = ctx.issuer.keys.find(
        (x) => x.id.toLowerCase() === t.keyId.toString("hex"),
      );
      if (!k)
        fail(
          `${who}'s ticket names key id ${t.keyId.toString("hex")}, not in issuer.json`,
        );
      if (!verifyTicket(t, Buffer.from(k.key, "hex"), !!ctx.o.lineup))
        fail(
          `${who}'s ticket signature does not check under issuer.json key ${k.id}`,
        );
      const hosts = [
        new URL(ctx.mm.base).host,
        new URL(ctx.mm.base).hostname,
        new URL(ctx.mm.issuerUrl).host,
        new URL(ctx.mm.issuerUrl).hostname,
      ];
      if (!hosts.includes(t.host))
        fail(`${who}'s ticket names matchmaker "${t.host}", not ${hosts[0]}`);
      if (
        !t.fingerprint.equals(m.fp) ||
        t.profile !== ctx.o.profile ||
        t.mode !== ctx.mode
      )
        fail(
          `${who}'s ticket is for another pool (${t.profile} ${t.mode} ${t.fingerprint.toString("hex").slice(0, 12)}…)`,
        );
      checkSeats(t, m.computers);
      if (ctx.o.lineup) {
        const g = m.replies[i], players = m.computers[i].players;
        if (!t.roster || g.wire !== "OMC1" || g.host !== 0 ||
            !Number.isInteger(g.machine) || g.machine < 0 || g.machine >= m.computers.length ||
            !t.commit.equals(Buffer.from(g.commit_digest ?? "", "base64")))
          fail("go does not match the committed ticket");
        const mine = t.seats.filter((s) => s.machine === g.machine);
        if (mine.length !== players.length || mine.some((s, j) => !s.player.equals(players[j].pub)))
          fail("go assigns another computer's seats");
      }
      if (t.notAfter <= Math.floor(Date.now() / 1000))
        fail(`${who}'s ticket has already ended`);
      if (t.id.length !== 16)
        fail(`${who}'s ticket id is ${t.id.length} bytes, not 16`);
    }
    for (const g of m.replies)
      if (g.host != null && Number(g.host) !== 0)
        notes.push(`go.host is ${g.host}, the ticket's machine 0 is the host`);
    ctx.m1.ticketId = A.t.id;
    if (notes.length) return { detail: notes.join("; "), level: "FAIL" };
    return "signature, matchmaker, pool and seats check";
  },

  async "go.secret"(ctx) {
    const m = ctx.m1;
    if (!m) throw new Skip("needs match.basic");
    for (const c of ctx.keep ?? []) ctx.live.push(c);
    ctx.keep = [];
    const s = (g) => Buffer.from(String(g.secret ?? ""), "base64");
    const sa = s(m.ga);
    const sb = s(m.gb);
    if (!sa.length && ctx.target.name === "yougame" && m.ga.room)
      throw new Warn(
        "go carries no secret; YouGame's go names a room (with its own room ticket) that both join instead",
      );
    if (sa.length < 10) fail(`secret is ${sa.length} bytes, needs 10 or more`);
    if (!sa.equals(sb)) fail("the two computers got different secrets");
    ctx.fp = crypto.randomBytes(32);
    const c = await join(ctx, "C");
    const d = await join(ctx, "D");
    const m2 = await fullMatch(ctx, c, d);
    const s2 = s(m2.ga);
    if (s2.equals(sa))
      fail("the second match got the same secret as the first");
    let t1, t2;
    try {
      t1 = ticketOf(m.ga).t.id;
      t2 = ticketOf(m2.ga).t.id;
    } catch {}
    if (t1 && t2 && t1.equals(t2))
      fail("the second match got the same ticket id");
    return `${sa.length}-byte secret, shared by both sides, new for the next match`;
  },

  async "rule1.no-timer"(ctx) {
    const a = await join(ctx, "A", { attrs: { side: "x" }, rating: 1000 });
    const b = await join(ctx, "B", { attrs: { side: "y" }, rating: 1900 });
    const t0 = Date.now();
    const [pa, pb] = await proposalsFor(ctx, [a, b]);
    if (!pa || !pb)
      fail(
        `a lone pair whose prefer does not hold was not offered within ${ctx.o.offer / 1000} s (held for a better one?)`,
      );
    return `offered after ${((Date.now() - t0) / 1000).toFixed(1)} s`;
  },

  async "rule2.require-both-sides"(ctx) {
    const ch1 = ctx.ch + "-a";
    const ch2 = ctx.ch + "-b";
    const a = await join(ctx, "A", {
      decl: "strict",
      channel: ch1,
      attrs: { tier: 1 },
    });
    await sleep(300);
    const b = await join(ctx, "B", {
      decl: "loose",
      channel: ch1,
      attrs: { tier: 2 },
    });
    const c = await join(ctx, "C", {
      decl: "loose",
      channel: ch2,
      attrs: { tier: 2 },
    });
    await sleep(300);
    const d = await join(ctx, "D", {
      decl: "strict",
      channel: ch2,
      attrs: { tier: 1 },
    });
    await sleep(ctx.o.hold);
    if (a.seen("proposal").length || b.seen("proposal").length)
      fail("strict side waited longer: its require was broken (A, B proposed)");
    if (c.seen("proposal").length || d.seen("proposal").length)
      fail(
        "loose side waited longer: the other side's require was ignored (C, D proposed)",
      );
    const e = await join(ctx, "E", {
      decl: "loose",
      channel: ch1,
      attrs: { tier: 2 },
    });
    const [pb, pe] = await proposalsFor(ctx, [b, e]);
    if (!pb || !pe)
      fail(
        "control: two loose players with nothing blocking them were not proposed",
      );
    await sleep(500);
    if (a.seen("proposal").length)
      fail("A (strict, tier 1) was proposed with a tier 2 player");
    return "blocked both ways round; the unaffected pair matched";
  },

  async "rule2.maxgap-stricter"(ctx) {
    const ch1 = ctx.ch + "-a";
    const ch2 = ctx.ch + "-b";
    const note =
      ctx.issuer?.honours?.rating_hint === true
        ? ""
        : " (WARN only: issuer.json does not say it uses rating_hint, the kit's only way to give guests ratings)";
    const a = await join(ctx, "A", { decl: "gap100", channel: ch1, rating: 1000 });
    await sleep(300);
    const b = await join(ctx, "B", { decl: "gap1000", channel: ch1, rating: 1300 });
    const c = await join(ctx, "C", { decl: "gap1000", channel: ch2, rating: 1300 });
    await sleep(300);
    const d = await join(ctx, "D", { decl: "gap100", channel: ch2, rating: 1000 });
    await sleep(ctx.o.hold);
    if (a.seen("proposal").length || b.seen("proposal").length)
      fail("gap 300 paired though one side's maxGap is 100 (strict side waited longer)" + note);
    if (c.seen("proposal").length || d.seen("proposal").length)
      fail("gap 300 paired though one side's maxGap is 100 (loose side waited longer)" + note);
    const e = await join(ctx, "E", { decl: "gap1000", channel: ch2, rating: 1350 });
    const [pc, pe] = await proposalsFor(ctx, [c, e]);
    if (!pc || !pe) fail("control: gap 50 under maxGap 1000 was not proposed" + note);
    return "stricter maxGap held both ways round";
  },

  async "rule3.lone-pair"(ctx) {
    const a = await join(ctx, "A", {
      attrs: { stage_list: ["s1"], side: "x" },
    });
    const b = await join(ctx, "B", {
      attrs: { stage_list: ["s2"], side: "y" },
    });
    const [pa, pb] = await proposalsFor(ctx, [a, b]);
    if (!pa || !pb)
      fail(
        `a lone pair whose prefer attributes do not hold was refused (no proposal within ${ctx.o.offer / 1000} s)`,
      );
    return "matched";
  },

  async "rule3.prefer-ranks"(ctx) {
    // A waits longest (paused while B and C arrive). B and C cannot pair (bloc). A prefers C's side.
    const a = await join(ctx, "A", { attrs: { bloc: ["x", "y"], side: "eu" } });
    a.send({ type: "pause" });
    await sleep(400);
    const b = await join(ctx, "B", { attrs: { bloc: ["x"], side: "us" } });
    await sleep(300);
    const c = await join(ctx, "C", { attrs: { bloc: ["y"], side: "eu" } });
    await sleep(Math.min(ctx.o.hold, 2000));
    if (a.seen("proposal").length)
      throw new Error("A was proposed while paused (see pause.resume)");
    if (b.seen("proposal").length || c.seen("proposal").length)
      fail("B and C were proposed though their bloc require does not hold");
    a.send({ type: "resume" });
    const [pa] = await proposalsFor(ctx, [a]);
    if (!pa) fail("A got no proposal after resume (see pause.resume)");
    await sleep(800);
    const gotB = b.seen("proposal").length > 0;
    const gotC = c.seen("proposal").length > 0;
    if (gotB && !gotC)
      fail(
        "A was paired with B (first to arrive) instead of C (A's preferred side); or A lost its place while paused",
      );
    if (!gotC) fail("A got a proposal but C did not");
    return "the longest waiter's prefer chose its partner";
  },

  async "rule4.pool-first"(ctx) {
    const a = await join(ctx, "A");
    const variants = {
      fingerprint: { fp: crypto.randomBytes(32) },
      mode: { mode: ctx.mode + "b" },
      channel: { channel: ctx.ch + "-other" },
      profile: {
        profile: ctx.o.profile.replace(/@/, "-other@"),
        decl: "other",
      },
    };
    const others = [];
    for (const k of ctx.target.pools)
      others.push(await join(ctx, k, variants[k]));
    await sleep(ctx.o.hold);
    const leaked = noneProposed([a, ...others]);
    if (leaked.length)
      fail(
        `players in different pools were proposed: ${leaked.join(", ")} (each differs from A only in the named field)`,
      );
    const f = await join(ctx, "F");
    const [pa, pf] = await proposalsFor(ctx, [a, f]);
    if (!pa || !pf) fail("control: two players in one pool were not proposed");
    await sleep(500);
    const late = noneProposed(others);
    if (late.length) fail(`proposed across pools: ${late.join(", ")}`);
    return `${ctx.target.pools.join(", ")} each kept apart${ctx.target.pools.length < 4 ? " (profile and fingerprint are not part of this target's pool)" : ""}`;
  },

  async "rule5.decline"(ctx) {
    const a = await join(ctx, "A");
    const b = await join(ctx, "B");
    const [pa, pb] = await proposalsFor(ctx, [a, b]);
    if (!pa || !pb) fail("no proposal to decline");
    const mk = marks([b]);
    a.send({ type: "decline", proposal: pid(pa) });
    a.send({ type: "cancel" });
    const cb = await b.waitFor(isCancelled, ctx.o.offer, mk.B);
    if (!cb) fail("B was not told the proposal fell through");
    if (a.seen("go").length || b.seen("go").length)
      fail("go was sent after a decline");
    const mk2 = marks([b]);
    const c = await join(ctx, "C");
    const [pb2] = await proposalsFor(ctx, [b, c], ctx.o.offer, mk2);
    if (!pb2)
      fail("B was not back in the queue (no proposal with a new player)");
    return "cancelled, no go, back in the queue";
  },

  async "rule5.timeout"(ctx) {
    const a = await join(ctx, "A");
    const b = await join(ctx, "B");
    const [pa, pb] = await proposalsFor(ctx, [a, b]);
    if (!pa || !pb) fail("no proposal");
    const mk = marks([a]);
    a.send({ type: "accept", proposal: pid(pa) });
    const wait = stands(pa, ctx) + ctx.o.slack;
    const ca = await a.waitFor(isCancelled, wait, mk.A);
    if (a.seen("go").length) fail("A got go though B never accepted");
    if (!ca)
      fail(
        `A was not told the proposal fell through within ${(wait / 1000).toFixed(0)} s`,
      );
    b.send({ type: "cancel" });
    b.close();
    const mk2 = marks([a]);
    await join(ctx, "C");
    const pa2 = await a.waitFor(isProposal, ctx.o.offer, mk2.A);
    if (!pa2) fail("A was not back in the queue after the timeout");
    if (a.seen("go").length) fail("A got go alone");
    return "cancelled after it lapsed, no go, back in the queue";
  },

  async "rule5.wait-kept"(ctx) {
    const b = await join(ctx, "B", { attrs: { bloc: ["p"] } });
    await sleep(400);
    const y = await join(ctx, "Y", { attrs: { bloc: ["q"] } });
    await sleep(400);
    const a = await join(ctx, "A", { attrs: { bloc: ["p"] } });
    const [pa, pb] = await proposalsFor(ctx, [a, b]);
    if (!pa || !pb) throw new Error("setup: A and B were not proposed");
    const sinceBefore = b.msgs.find(
      (m) => m.type === "waiting" && m.since != null,
    )?.since;
    const mk = marks([b, y]);
    a.send({ type: "decline", proposal: pid(pa) });
    a.send({ type: "cancel" });
    if (!(await b.waitFor(isCancelled, ctx.o.offer, mk.B)))
      fail("B was not told the proposal fell through");
    await sleep(300);
    const sinceAfter = b.msgs
      .slice(mk.B)
      .find((m) => m.type === "waiting" && m.since != null)?.since;
    await join(ctx, "Z", { attrs: { bloc: ["p", "q"] } });
    const [pb2, py2] = await Promise.all([
      b.waitFor(isProposal, ctx.o.offer, mk.B),
      y.waitFor(isProposal, ctx.o.offer, mk.Y),
    ]);
    if (py2 && !pb2)
      fail(
        "the newcomer went to Y, who queued after B: B lost its waiting time",
      );
    if (!pb2) fail("B got no proposal after the fall-through");
    if (sinceBefore != null && sinceAfter != null && sinceBefore !== sinceAfter)
      fail(`B's waiting.since changed from ${sinceBefore} to ${sinceAfter}`);
    return "B kept its place ahead of a later player";
  },

  async "auth.replay"(ctx) {
    const x = ctx.target.computer(ctx.mm, { profile: ctx.o.profile, name: "X" });
    ctx.live.push(x);
    const r1 = await x.queue(queueArgs(ctx));
    if (r1.status >= 300)
      throw new Error(
        `a fresh request was refused: HTTP ${r1.status} ${JSON.stringify(r1.json)}`,
      );
    await x.connect();
    let r2 = await ctx.mm.resend(r1.sent);
    if (r2.status === 429) {
      // rate limited, which says nothing about replays: wait it out and send it once more
      await sleep(61000);
      r2 = await ctx.mm.resend(r1.sent);
    }
    if (r2.status < 300)
      fail(
        `the same signed request sent again was accepted (HTTP ${r2.status})`,
      );
    return `refused with HTTP ${r2.status}`;
  },

  async "auth.wrong-url"(ctx) {
    const x = ctx.target.computer(ctx.mm, { profile: ctx.o.profile, name: "X" });
    ctx.live.push(x);
    const r = await x.queue(queueArgs(ctx), {
      signUrl: "https://another-matchmaker.example/queue",
    });
    if (r.status < 300) {
      await x.connect();
      fail(
        `a request signed for another matchmaker was accepted (HTTP ${r.status})`,
      );
    }
    return `refused with HTTP ${r.status}`;
  },

  async "auth.stale-time"(ctx) {
    const x = ctx.target.computer(ctx.mm, { profile: ctx.o.profile, name: "X" });
    ctx.live.push(x);
    const r = await x.queue(queueArgs(ctx), { time: ctx.mm.now() - 600 });
    ctx.staleAnswer = r;
    if (r.status < 300) {
      await x.connect();
      fail(`a request timed 10 minutes ago was accepted (HTTP ${r.status})`);
    }
    return `refused with HTTP ${r.status}`;
  },

  async "auth.skew-answer"(ctx) {
    // A player whose clock is 10 minutes slow.
    const skewed = ctx.mm.now() - 600;
    const x = ctx.target.computer(ctx.mm, { profile: ctx.o.profile, name: "X" });
    ctx.live.push(x);
    const r = await x.queue(queueArgs(ctx), { time: skewed });
    if (r.status < 300) {
      await x.connect();
      throw new Skip("the stale request was accepted (see auth.stale-time)");
    }
    const st = serverTime(r);
    if (!st)
      fail(
        `the refusal carries no server time: no time field, OMC-Time or Date (body ${JSON.stringify(r.json)})`,
      );
    const t = st.time;
    if (Math.abs(t - ctx.mm.now()) > 120)
      fail(`the server time given (${t}) is far from the real time`);
    const r2 = await x.queue(queueArgs(ctx), { time: skewed + (t - skewed) });
    if (r2.status >= 300)
      fail(
        `the retry with the server's time was refused (HTTP ${r2.status} ${JSON.stringify(r2.json)})`,
      );
    await x.connect();
    return `refusal said the time (${st.from === "Date" ? "from the Date header" : "its time field"}); the retry went through`;
  },

  async "auth.other-key"(ctx) {
    const victim = ctx.target.computer(ctx.mm, {
      profile: ctx.o.profile,
      name: "victim",
    });
    const thief = ctx.target.computer(ctx.mm, {
      profile: ctx.o.profile,
      name: "thief",
    });
    ctx.live.push(victim);
    const r = await victim.queue(queueArgs(ctx), { signer: thief.session });
    if (r.status < 300) {
      await victim.connect({ signer: thief.session });
      fail(
        `a queue entry was made for another player's identity, signed by a different key (HTTP ${r.status})`,
      );
    }
    return `refused with HTTP ${r.status}`;
  },

  async "auth.socket-other"(ctx) {
    const x = await join(ctx, "X", { channel: ctx.ch + "-x" });
    const y = await join(ctx, "Y", { channel: ctx.ch + "-y" });
    const spy = ctx.target.computer(ctx.mm, { profile: ctx.o.profile, name: "spy" });
    spy.session = y.session;
    ctx.live.push(spy);
    const opened = await spy.connect({ url: x.socketUrl });
    if (opened) {
      await sleep(1500);
      if (spy.ws)
        fail(
          ctx.target.name === "yougame"
            ? "Y opened X's socket with Y's own key (the upgrade's signature was not checked against X's session)"
            : "Y opened X's socket with Y's own key",
        );
    }
    if (ctx.target.name === "yougame" && spy.refusal?.status !== 401)
      fail(
        `refused, but not with HTTP 401 before the upgrade (${spy.refusal ? `HTTP ${spy.refusal.status}` : `closed ${spy.closeCode}`})`,
      );
    if (spy.refusal)
      return `refused before the upgrade: HTTP ${spy.refusal.status}${spy.refusal.json?.code ? " " + spy.refusal.json.code : ""}`;
    return spy.closeCode
      ? `refused (closed ${spy.closeCode}${spy.closeCode === 4003 ? "" : ", not 4003"})`
      : "refused";
  },

  async "auth.act-as-other"(ctx) {
    // cancel in another computer's name
    const x = await join(ctx, "X", { channel: ctx.ch + "-a" });
    const y = await join(ctx, "Y", { channel: ctx.ch + "-b" });
    y.send({ type: "cancel", queue: x.queueId });
    await sleep(800);
    if (x.seen("cancelled").length)
      fail("Y's cancel naming X's queue removed X");
    await join(ctx, "Z", { channel: ctx.ch + "-a" });
    const [px] = await proposalsFor(ctx, [x]);
    if (!px) fail("X was no longer in the queue after Y's cancel naming it");
    // accept in another computer's name
    const p = await join(ctx, "P", { channel: ctx.ch + "-c" });
    const q = await join(ctx, "Q", { channel: ctx.ch + "-c" });
    const r = await join(ctx, "R", { channel: ctx.ch + "-d" });
    const [pp, pq] = await proposalsFor(ctx, [p, q]);
    if (!pp || !pq) throw new Error("setup: P and Q were not proposed");
    r.send({ type: "accept", proposal: pid(pq), queue: q.queueId });
    p.send({ type: "accept", proposal: pid(pp) });
    await p.waitFor(isGo, stands(pp, ctx) + 1000);
    if (p.seen("go").length)
      fail(
        "P got go though Q never accepted (R's accept naming Q was honoured)",
      );
    return "neither was honoured";
  },

  async "pause.resume"(ctx) {
    const a = await join(ctx, "A");
    a.send({ type: "pause" });
    await sleep(400);
    const b = await join(ctx, "B");
    await sleep(ctx.o.hold);
    if (a.seen("proposal").length || b.seen("proposal").length)
      fail("a paused player was proposed");
    if (a.seen("cancelled").length) fail("pause removed the queue entry");
    a.send({ type: "resume" });
    const [pa, pb] = await proposalsFor(ctx, [a, b]);
    if (!pa || !pb)
      fail("after resume, the paused player was not back in the queue");
    return "no proposal while paused; proposed after resume";
  },

  async "didnt-start.returns-others"(ctx) {
    const a = await join(ctx, "A");
    const b = await join(ctx, "B");
    const { ga } = await fullMatch(ctx, a, b);
    let tid;
    try {
      tid = ticketOf(ga).t.id.toString("base64");
    } catch {}
    if (!tid && !pid(ga)) fail("go names neither a ticket nor a proposal to report");
    const mk = marks([b]);
    // The sender leaves the queue (YouGame closes its socket); the cancel after it is harmless.
    a.send({
      type: "didnt-start",
      ...(pid(ga) ? { proposal: pid(ga) } : {}),
      ...(tid ? { ticket: tid } : {}),
    });
    a.send({ type: "cancel" });
    await sleep(500);
    await join(ctx, "C");
    const pb = await b.waitFor(isProposal, ctx.o.offer, mk.B);
    if (!pb) fail("after A reported didnt-start, B was not back in the queue");
    return "B was back in the queue";
  },

  async "reconnect.keeps-place"(ctx) {
    if (ctx.target.reconnectAfterAccept) {
      // This target keeps a place across a dropped socket only once the computer has accepted: A accepts, drops its
      // socket, reopens it; then B accepts and the match must go ahead for both.
      const a = await join(ctx, "A");
      const b = await join(ctx, "B");
      const [pa, pb] = await proposalsFor(ctx, [a, b]);
      if (!pa || !pb) fail("no proposal");
      a.send({ type: "accept", proposal: pid(pa) });
      await sleep(150);
      a.close();
      const gap = Math.min(2000, Math.max(300, stands(pa, ctx) - 1500));
      await sleep(gap);
      const mk = marks([a]);
      if (!(await a.connect()))
        fail(`A's socket could not be reopened ${gap} ms after it dropped (A had accepted)`);
      b.send({ type: "accept", proposal: pid(pb) });
      const [ga, gb] = await Promise.all([
        a.waitFor(isGo, ctx.o.offer, mk.A),
        b.waitFor(isGo, ctx.o.offer),
      ]);
      if (!ga || !gb)
        fail(
          `A reopened ${gap} ms after accepting, but the match did not go ahead (go to A ${!!ga}, to B ${!!gb})`,
        );
      if (ga.ticket !== gb.ticket) fail("A and B got different tickets");
      return `A reopened ${gap} ms after accepting, kept its place, and the match went ahead`;
    }
    const a = await join(ctx, "A");
    a.close();
    await sleep(2000);
    if (!(await a.connect()))
      fail("the socket could not be reopened 2 s after it dropped");
    const mk = marks([a]);
    await join(ctx, "B");
    const pa = await a.waitFor(isProposal, ctx.o.offer, mk.A);
    if (!pa) fail("after reconnecting, A was not in the queue");
    return "reopened and matched";
  },

  async "reconnect.replays-proposal"(ctx) {
    const a = await join(ctx, "A");
    a.close();
    await sleep(500);
    const b = await join(ctx, "B");
    const pb = await b.waitFor(isProposal, ctx.o.offer);
    if (!pb)
      fail(
        "no proposal was made while A's socket was down (the entry may have been dropped)",
      );
    await sleep(300);
    const mk = marks([a]);
    if (!(await a.connect())) fail("A's socket could not be reopened");
    const pa = await a.waitFor(isProposal, 3000, mk.A);
    if (!pa) fail("the proposal made while A was away was not replayed");
    a.send({ type: "accept", proposal: pid(pa) });
    b.send({ type: "accept", proposal: pid(pb) });
    const [ga, gb] = await Promise.all([
      a.waitFor(isGo, ctx.o.offer),
      b.waitFor(isGo, ctx.o.offer),
    ]);
    if (!ga || !gb) fail("the replayed proposal did not lead to go for both");
    return "replayed, and the match went ahead";
  },

  async "reconnect.replays-go"(ctx) {
    const a = await join(ctx, "A");
    const b = await join(ctx, "B");
    const [pa, pb] = await proposalsFor(ctx, [a, b]);
    if (!pa || !pb) fail("no proposal");
    a.send({ type: "accept", proposal: pid(pa) });
    await sleep(150);
    a.close();
    await sleep(300);
    b.send({ type: "accept", proposal: pid(pb) });
    const gb = await b.waitFor(isGo, ctx.o.offer);
    if (!gb) fail("B got no go after both accepted (A's socket was down)");
    await sleep(300);
    const mk = marks([a]);
    if (!(await a.connect())) fail("A's socket could not be reopened");
    const ga = await a.waitFor(isGo, 3000, mk.A);
    if (!ga) fail("the go sent while A was away was not replayed");
    if (ga.ticket !== gb.ticket)
      fail("the replayed go carries a different ticket");
    return "replayed";
  },
};

// Checks that need something issuer.json's `honours` says the matchmaker does not do (rule 7) SKIP with that reason.
const HONOURS_NEEDS = {
  "rule2.require-both-sides": ["attributes"],
  "rule2.maxgap-stricter": ["rating_hint"],
  "rule3.lone-pair": ["attributes", "prefer"],
  "rule3.prefer-ranks": ["attributes", "prefer"],
  "rule5.wait-kept": ["attributes"],
};

function honoursSkip(ctx, id) {
  const h = ctx.issuer?.honours;
  const need = HONOURS_NEEDS[id];
  if (!h || !need) return null;
  const off = need.filter((k) =>
    k === "prefer"
      ? Array.isArray(h.prefer) && h.prefer.length === 0
      : h[k] === false,
  );
  if (!off.length) return null;
  const say = (k) =>
    k === "prefer" ? "honours.prefer: []" : `honours.${k}: false`;
  return `issuer.json says it does not honour this (${off.map(say).join(", ")})`;
}

function queueArgs(ctx) {
  return {
    fingerprint: ctx.fp,
    mode: ctx.mode,
    channel: ctx.ch,
    declaration: ctx.decls.base,
    attributes: { bloc: ["all"], side: "x", stage_list: ["s1"] },
  };
}

export function table(report) {
  const rows = report.results.map((r) => [r.status, r.level, r.id, r.detail]);
  const w = [6, 5, Math.max(...rows.map((r) => r[2].length), 5)];
  const line = (r) =>
    `${r[0].padEnd(w[0])}  ${r[1].padEnd(w[1])}  ${r[2].padEnd(w[2])}  ${r[3]}`;
  const counts = {};
  for (const r of report.results)
    counts[r.status] = (counts[r.status] ?? 0) + 1;
  return [
    line(["RESULT", "LEVEL", "CHECK", "DETAIL"]),
    ...rows.map(line),
    "",
    `${Object.entries(counts)
      .map(([k, v]) => `${v} ${k}`)
      .join(
        ", ",
      )}. ${report.ok ? "Every FAIL-level check passed." : "Some FAIL-level checks did not pass."}`,
  ].join("\n");
}
