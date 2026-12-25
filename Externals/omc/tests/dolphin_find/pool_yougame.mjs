// Two real native pool clients. The fake app keeps all traffic in process or
// forwards signed requests to kit-mm's disposable loopback Go host.
// SPDX-License-Identifier: MIT OR Apache-2.0
import assert from "node:assert/strict";
import { spawn } from "node:child_process";
import { once } from "node:events";
import { mkdtempSync, readFileSync, rmSync, statSync } from "node:fs";
import { tmpdir } from "node:os";
import path from "node:path";
import { createInterface } from "node:readline";
import { delegationMsg, encodeTicket, keyFromSeed, newKey, sign, verify } from "../../kit-mm/lib/omc.mjs";
import * as fixture from "../../kit-mm/test/pool-fixture.mjs";

const exe = path.resolve(process.argv[2]);
const dir = mkdtempSync(path.join(tmpdir(), "kit-native-"));
const sides = ["a", "b"];
const owner = side => "relay-test:" + side;
const key = n => keyFromSeed(Buffer.alloc(32, n));
const keys = Object.fromEntries(sides.map((s, i) => [owner(s), key(i + 1).pub.toString("base64")]));
const players = { a: newKey(), b: newKey() };
const json = JSON.stringify;
const decode = s => Buffer.from(s, "base64");

async function run(mode) {
  const goHost = mode === "reference";
  const children = new Map(), entries = {}, ready = new Set(), exits = new Set();
  const registered = new Set(), paths = [], journal = s => path.resolve(mode + "-" + s);
  let host, claim, ticket, crashed = false, recovered = false, refused = false, retried = false;
  let sentChoice = false, sentReason = false, renewed = false, cursor = false, lostExit = false;
  const split = new Set();
  let resume, fail;
  const completed = new Promise((resolve, reject) => { resume = resolve; fail = reject; });
  const timer = setTimeout(() => fail(Error(mode + " timed out " + paths.slice(-12).join(","))), 18000);
  const control = (s, line) => children.get(s).stdin.write("embed " + line + "\n");
  const send = (s, request, result) => children.get(s).stdin.write("yg " +
    json({ re: request.id, ok: true, result }) + "\n");

  async function pool(side, msg) {
    const { path: route, headers, body } = msg;
    const data = body && JSON.parse(body);
    paths.push(route.split("/").slice(0, 2).join("/"));
    assert.equal(headers.Member, owner(side));
    const result = (value, status = 200, next = "") => send(side, msg, { status, body: json(value), next });
    if (route === "/entries" && body) {
      assert(registered.has(side));
      assert.equal(data.Owner, owner(side));
      assert.match(data.ID, /^[a-f0-9]{32}$/);
      if (entries[side]) {
        assert.equal(data.ID, entries[side].ID);
        assert.equal(data.Seq, entries[side].Seq + 1);
      }
      entries[side] = data;
      if (goHost && !host) {
        if (Object.keys(entries).length === 1) return;
        const owners = Object.fromEntries(Object.values(entries).map(e => [e.ID, e.Owner]));
        host = await fixture.register({ owners, keys, n: 2 });
        for (const s of sides) {
          const r = await fetch(host + route, { method: "POST", headers: first[s].headers, body: first[s].body });
          assert.equal(r.status, 200);
          send(s, first[s], { status: 200, body: await r.text() });
        }
        return;
      }
      if (mode === "withdraw") {
        result(data);
        if (data.Withdraw) {
          assert(renewed && refused && !claim);
          return resume();
        }
        if (data.Seq === 1) control(side, "refresh");
        else { renewed = true; control(side, "four"); }
        return;
      }
      if (data.Withdraw) {
        if (mode === "cancel") {
          exits.add(side);
          if (exits.size === 2 && paths.includes("/cancel")) resume();
        }
        return result(data);
      }
    }
    if (route === "/entries" && !body) {
      // B accepts incoming offers only. A has to follow an empty first page.
      if ((side === "b" && mode !== "split") || !entries.a || !entries.b) return result({});
      if (!headers.After) return result({}, 200, "0".repeat(32));
      cursor = true;
    }
    if (route === "/claims") {
      assert.equal(data.Roster.length, 2);
      const choices = JSON.parse(decode(headers["Pool-Choices"]));
      for (const e of data.Roster) {
        const vote = { Offer: data, Seat: e.ID, Yes: true };
        assert(verify(decode(keys[e.Owner]), decode(choices[e.ID]),
          json(["pool-proof-1", "/choices", e.Owner, vote])));
      }
    }
    if (route === "/started" || route === "/exit" || route === "/didnt-start") {
      assert.equal(claim.Status, "committed");
      assert.equal(data.ID, claim.Offer.ID);
      assert.equal(data.Seat, entries[side].ID);
      if (route === "/started" && mode === "restart" && !retried) {
        retried = true;
        return result(null, 503);
      }
      if (route !== "/started") {
        assert.equal(route, mode === "split" ? "/didnt-start" : "/exit");
        assert(statSync(journal(side)).size > 4); // retain the reservation until the release is acknowledged
        if (mode === "restart" && !lostExit) {
          lostExit = true;
          return result(null, 503);
        }
        exits.add(side);
        if (exits.size === 2) resume();
      }
      if (route === "/didnt-start")
        return result({ ...claim, Status: "cancelled", Reason: "failed_start" });
      return result({ ...claim, Ticket: ticket });
    }
    let response;
    if (goHost) {
      const r = await fetch(host + route, { method: body ? "POST" : "GET", headers, body });
      response = await r.json();
      if (r.status !== 200) return result(response, r.status);
    } else if (route === "/entries") {
      if (body) return result(data);
      if (mode === "split") return result({ [entries.a.ID]: entries.a, [entries.b.ID]: entries.b });
      const other = { ...entries.b, ID: "d".repeat(32), Region: "west" };
      return result({ [other.ID]: other, [entries.b.ID]: entries.b });
    } else if (route === "/claims") {
      assert.deepEqual(data.Roster, [entries[side], entries[side === "a" ? "b" : "a"]]);
      response = { Offer: data, Status: "held", Votes: {} };
    } else if (route === "/votes") {
      assert(data.Yes);
      assert(statSync(journal(side)).size > 4); // persisted before yes
      claim.Votes[data.Seat] = headers.Signature;
      if (Object.keys(claim.Votes).length === 2) claim.Status = "committed";
      response = claim;
    } else if (route === "/cancel") {
      assert.equal(data, claim.Offer.ID);
      claim.Status = "cancelled";
      response = claim;
    } else {
      assert(route.startsWith("/claims/"));
      if (!claim) return result(null, 404);
      response = claim;
    }
    if (route === "/entries") return result(response);
    claim = response;
    if (mode === "cancel" && route === "/claims") {
      control("a", "busy");
      control("b", "cancel");
      return; // Lose the hold reply while the proposer withdraws.
    }
    if (claim.Status === "committed") {
      ticket ??= encodeTicket({ key: key(3), keyId: Buffer.alloc(8), id: Buffer.alloc(16, 5),
        host: "staging.yougame.co", profile: "toy@0", mode: "unranked", fingerprint: Buffer.alloc(32, 0xaa),
        seats: claim.Offer.Roster.map((e, machine) => ({ machine, seat: 0,
          player: players[e.Owner.split(":")[1]].pub })),
        notAfter: Math.floor(Date.now() / 1000) + 600 }).toString("base64");
      if (mode === "restart" && !crashed) {
        crashed = true;
        const child = children.get(side);
        children.delete(side);
        const ended = once(child, "exit");
        child.kill("SIGKILL"); // our own fixture after the vote, before its reply
        await ended;
        launch(side);
        return;
      }
      return result({ ...claim, Ticket: ticket });
    }
    result(claim);
  }

  const first = {};
  async function line(side, text) {
    const other = side === "a" ? "b" : "a";
    if (text.startsWith("pool mail ")) {
      const kind = text.split(" ")[2];
      // Drop each first proposal. The two choices are split until expiry.
      if (mode === "split" && kind === "0" && !split.has(side)) {
        split.add(side);
        return;
      }
      if (kind === "1") sentChoice = true;
      if (kind === "3") sentReason = true;
      return control(other, text.slice(5));
    }
    if (text === "pool register") {
      registered.add(side);
      if (mode === "split") control(side, "meeting");
      return;
    }
    if (text === "pool recovered") { recovered = true; return; }
    if (text === "pool error") {
      assert.equal(mode, "restart", "unexpected SDK error");
      return;
    }
    if (text === "pool needs_omc1") {
      if (!registered.has(side)) return; // local N=4 declaration rejected before publication
      refused = true;
      return control(side, "cancel");
    }
    if (text === "pool go") {
      assert(!ready.has(side));
      ready.add(side);
      if (ready.size === 2) for (const s of sides) control(s, mode === "split" ? "failed" : "leave");
      return;
    }
    if (!text.startsWith("yg ")) return;
    const msg = JSON.parse(text.slice(3));
    if (msg.type === "hello")
      send(side, msg, { game: { id: "g", slug: "relay-test" }, app: true,
        netBroker: { mode: "yougame" }, siteUrl: "https://staging.yougame.co" });
    if (msg.type === "mpTicket") send(side, msg, { ticket: "fixture" });
    if (msg.type === "playerSeat") {
      const notAfter = Math.floor(Date.now() / 1000) + 3600;
      const grant = delegationMsg("toy@0", Buffer.from(msg.session, "hex"), 0, notAfter);
      send(side, msg, { player: players[side].pub.toString("hex"), notAfter,
        delegation: sign(players[side], grant).toString("hex") });
    }
    if (msg.type === "poolMember") {
      if (msg.path === "/entries" && msg.body) first[side] ??= msg;
      await pool(side, msg);
    }
  }
  function launch(side) {
    const child = spawn(exe, [side, journal(side)], { stdio: ["pipe", "pipe", "inherit"],
      env: { ...process.env, YOUGAME_STDIO: "1", YOUGAME_STAGING: "1", YOUGAME_GAME: "relay-test",
        YOUGAME_AGENT_TEST: "1", YOUGAME_AGENT_COPY: "1" } });
    children.set(side, child);
    createInterface({ input: child.stdout }).on("line", text => line(side, text).catch(fail));
    child.on("exit", code => {
      if (children.get(side) === child && code !== 0) fail(Error(mode + ": child exited " + code));
    });
  }
  try {
    launch("a");
    if (mode !== "withdraw") launch("b");
    await completed;
    if (mode === "restart") assert(crashed && recovered && retried && lostExit);
    if (mode === "split") assert.equal(split.size, 2);
    if (mode === "cancel") assert(sentReason && paths.includes("/cancel"));
    if (mode !== "withdraw") assert(sentChoice && cursor);
    if (ready.size) assert.equal(ready.size, 2);
    await Promise.all([...children].map(async ([side, child]) => {
      const ended = once(child, "exit");
      control(side, "finish");
      assert.equal((await ended)[0], 0);
      if (ready.size) assert(readFileSync(journal(side)).equals(Buffer.from("null")));
    }));
    console.log("native pool", mode, "ok");
  } finally {
    clearTimeout(timer);
    for (const child of children.values()) if (child.exitCode === null) child.kill("SIGKILL");
    await fixture.close();
  }
}

const cwd = process.cwd();
try {
  process.chdir(dir);
  await run("withdraw");
  await run("cancel");
  await run("restart");
  await run("split");
  if (process.env.KIT_POOL_TEST) await run("reference");
} finally {
  process.chdir(cwd);
  rmSync(dir, { recursive: true, force: true });
}
