// Exercise pool-proof-1 over HTTP. Provisioning synthetic members and restarting
// a disposable host are fixture operations, never part of the pool protocol.
// SPDX-License-Identifier: MIT OR Apache-2.0
import assert from "node:assert/strict";
import { randomBytes } from "node:crypto";
import { setTimeout as delay } from "node:timers/promises";
import { newKey, sha256, sign, verify } from "./omc.mjs";
import { roomsPool } from "./pool-rooms.mjs";

export const POOL_CHECKS = [2, 4].map((n) => [
  "pool.race" + n, "FAIL", "one durable commit for competing " + n + "-seat lineups",
]);

const id = () => randomBytes(16).toString("hex");
// The generated fields are ASCII. Construct each record in Go struct order,
// including false and zero values. Never sign a server's JSON property order.
const message = (path, by, body) => JSON.stringify(["pool-proof-1", path, by, body]);
const vote = (Offer, e, Yes = true) => ({ Offer, Seat: e.ID, Yes });

function baseURL(url) {
  const u = new URL(url);
  if (!["http:", "https:"].includes(u.protocol) || u.username || u.password || u.search || u.hash ||
      /^(?:(?:www\.|rooms\.)?yougame\.co|yougame(?:-rooms)?\.lrosias\.workers\.dev)$/.test(u.hostname.replace(/\.$/, "")))
    throw new Error("use an isolated test host or staging pool URL");
  return u.href.replace(/\/$/, "");
}

async function race(n, opts, fixture) {
  let base = baseURL(opts.matchmaker);
  const rooms = base === "https://rooms-staging.yougame.co/pool";
  const keys = new Map();
  const entries = Array.from({ length: n + 1 }, (_, i) => {
    const key = newKey();
    const Owner = rooms ? opts.game + ":" + id() : key.pub.toString("base64url");
    keys.set(Owner, key);
    return {
      ID: id(), Owner, Declaration: sha256(JSON.stringify({ game: Owner, players: n })).toString("hex"),
      Region: i === 1 ? "west" : "east", Rating: [1000, 1010, 1200, 1001, 1002][i],
      Seq: 1, Until: 0, Withdraw: false,
    };
  });
  const [a, b, c, ...rest] = entries;
  const registration = {
    owners: Object.fromEntries(entries.map((e) => [e.ID, e.Owner])),
    keys: Object.fromEntries([...keys].map(([m, k]) => [m, k.pub.toString("base64")])),
  };
  const memberProof = (path, by, body) =>
    sign(keys.get(by), message(path, by, body)).toString("base64");
  let restarts = 0;
  const provision = async (operation, point) => {
    const next = await fixture[operation]?.({ url: base, n, ...registration, point });
    if (next) base = baseURL(next);
  };
  const restart = async (point) => {
    if (!fixture.restart) return;
    await provision("restart", point);
    restarts++;
  };
  const extra = rooms ? await roomsPool(opts, fixture, entries, keys, memberProof) : null;
  if (!rooms) await provision("register");
  const request = async (path, by, body, expected = 200, reader = a) => {
    const options = { redirect: "error", signal: AbortSignal.timeout(10000) };
    if (by) {
      options.method = "POST";
      options.body = JSON.stringify(body);
      options.headers = {
        "content-type": "application/json", Member: by,
        Signature: memberProof(path, by, body),
        ...extra?.(path, by, body),
      };
    } else if (rooms) {
      const Until = Date.now() + 10000;
      const query = path === "/entries" ? { Seat: reader.ID, Until } : { Until };
      options.headers = { Member: reader.Owner, ...query, Signature: memberProof(path, reader.Owner, query) };
    }
    const response = await fetch(base + path, options);
    if (expected === "race" && response.status === 409) {
      await response.body?.cancel();
      return null;
    }
    assert.equal(response.status, expected === "race" ? 200 : expected, path + " HTTP " + response.status);
    if (response.status !== 200) {
      await response.body?.cancel();
      return;
    }
    return response.json();
  };
  const recover = (o) => request("/claims/" + o.ID);
  const propose = (o, code) => request("/claims", o.Member, o, code);
  const send = (o, e, yes) => request("/votes", e.Owner, vote(o, e, yes));
  const free = async (want) => {
    const all = await request("/entries", null, null, 200, want[0]);
    for (const e of entries)
      assert.deepEqual(all[e.ID], want.includes(e) ? e : undefined, "partial hold, reused seat or lost wait");
  };
  const offer = (peer, until = Date.now() + 4500) => ({
    ID: id(), Member: peer.Owner, Roster: [a, ...rest, peer], Until: until,
  });

  for (const e of entries) {
    e.Until = Date.now() + 29000;
    assert.deepEqual(await request("/entries", e.Owner, e), e, "entry changed");
  }
  await free(entries);
  // A silent last voter forces expiry. Drop the initial response and
  // duplicate both a claim and a vote before recovering the decision.
  const stale = offer(b, Date.now() + (rooms ? 4500 : 1800));
  await propose(stale);
  const again = await propose(stale);
  assert.equal(again.Status, "held");
  assert.deepEqual(again.Offer, stale);
  await propose(offer(c), 409);
  await free([c]);
  for (const e of stale.Roster.slice(0, -1)) {
    await send(stale, e);
    assert.equal((await send(stale, e)).Status, "held");
  }
  await delay(Math.max(0, stale.Until - Date.now() + 100));
  assert.equal((await recover(stale)).Status, "expired", "stuck or non-unanimous hold");
  assert.equal((await send(stale, b)).Status, "expired");
  await free(entries);

  // A prefers C's region. Both proposers race. If the rating offer gets
  // there first its owner sees a decline, backs off and retries no further.
  const rating = offer(b), region = offer(c);
  const grants = await Promise.all([propose(rating, "race"), propose(region, "race")]);
  assert.equal(grants.filter(Boolean).length, 1, "expected exactly one reservation");
  const first = grants[0] ? rating : region;
  const grant = grants[0] ?? grants[1];
  assert.deepEqual(grant.Offer, first);
  assert.equal(grant.Status, "held");
  await restart("held");
  assert.deepEqual(await recover(first), grant, "lost hold");
  await free([first === rating ? c : b]);
  if (first === rating) {
    assert.equal((await send(first, a, false)).Status, "declined");
    await free(entries);
    assert.equal((await propose(region)).Status, "held");
  }
  await free([b]);
  for (const e of region.Roster.slice(0, -1)) {
    const held = await send(region, e);
    assert.equal(held.Status, "held");
    assert.deepEqual(await send(region, e), held);
  }
  await restart("voting");
  const partial = await recover(region);
  assert.equal(partial.Status, "held");
  assert.equal(Object.keys(partial.Votes).length, n - 1, "lost vote");
  // The observer keeps the final response. The owner loses it and knows
  // nothing until GET by ID, after expiry, on a fresh connection.
  const committed = await send(region, c);
  assert.equal(committed.Status, "committed", "missing commit");
  await restart("committed");
  await delay(Math.max(0, region.Until - Date.now() + 100));
  const saved = await recover(region);
  assert.deepEqual(saved, committed, "lost commit");
  assert.deepEqual(saved.Offer, region);
  assert.equal(Object.keys(saved.Votes).length, n);
  for (const e of region.Roster) {
    const sig = Buffer.from(saved.Votes[e.ID], "base64");
    assert.ok(verify(keys.get(e.Owner).pub, sig, message("/votes", e.Owner, vote(region, e))), "unbound vote");
    assert.deepEqual(await send(region, e), saved, "duplicate changed commit");
  }
  assert.deepEqual(await propose(region), saved);
  assert.equal((await recover(stale)).Status, "expired");
  if (first === rating) assert.equal((await recover(rating)).Status, "declined");
  else await request("/claims/" + rating.ID, null, null, 404);
  await propose(offer(b), 409);
  await free([b]);
  await request("/entries", b.Owner, { ...b, Seq: 2, Withdraw: true, Until: Date.now() + 29000 });
  if (rooms) {
    // Consumed aliases cannot read the listing. End each committed guest
    // independently so even a repeated test has no live seat locks.
    await request("/entries", null, null, 403, b);
    for (const e of region.Roster)
      await request("/exit", e.Owner, { ID: region.ID, Seat: e.ID });
  } else await free([]);
  return "1 commit, 0 double, 0 lost, 0 stuck, " + (restarts ? restarts + " restarts" : "restart not exercised");
}

export async function runPool(opts, fixture = {}) {
  const started = new Date().toISOString();
  const results = [];
  let matchmaker;
  try {
    matchmaker = baseURL(opts.matchmaker);
  } catch {
    matchmaker = "(invalid pool URL)";
  }
  for (const [id, level, title] of POOL_CHECKS) {
    if (opts.only && !opts.only.some((p) => p === "pool" || id === p)) continue;
    const before = Date.now();
    const r = { id, level, title, status: "PASS" };
    try {
      if (matchmaker === "(invalid pool URL)") throw new Error("use an isolated test host or staging pool URL");
      r.detail = await race(Number(id.at(-1)), opts, fixture);
    } catch (err) {
      r.status = "FAIL";
      r.detail = err.message.split("\n")[0];
    } finally {
      await fixture.close?.();
    }
    r.ms = Date.now() - before;
    results.push(r);
    opts.onResult?.(r);
  }
  return {
    kit: "kit-mm 0.2", protocol: "pool-proof-1", target: "pool", matchmaker,
    started, finished: new Date().toISOString(), results,
    ok: results.length > 0 && results.every((r) => r.status === "PASS"),
  };
}
