// The kit's ticket reader against libomc's vectors/receipts.txt (keys: docs/IDENTITY.md "Test data").
import assert from "node:assert/strict";
import fs from "node:fs";
import path from "node:path";
import { fileURLToPath } from "node:url";
import {
  keyFromSeed,
  parseTicket,
  verifyTicket,
  encodeTicket,
  makeIdentity,
  parseIdentity,
  verify,
  delegationMsg,
  newKey,
  encodeList,
  decodeList,
  sign,
} from "../lib/omc.mjs";

const here = path.dirname(fileURLToPath(import.meta.url));
const lines = fs
  .readFileSync(path.join(here, "../../vectors/receipts.txt"), "utf8")
  .split("\n");
const row = lines.find((l) => l.startsWith("ticket "));
assert.ok(row, "vectors/receipts.txt has a ticket row");
const bytes = Buffer.from(row.trim().split(/\s+/).pop(), "hex");

const server = keyFromSeed(Buffer.alloc(32, 9));
const host = keyFromSeed(Buffer.alloc(32, 1));
const guest = keyFromSeed(Buffer.alloc(32, 2));

const t = parseTicket(bytes);
assert.equal(t.host, "example.org");
assert.equal(t.profile, "toy@0");
assert.equal(t.id.length, 16);
assert.deepEqual(
  t.seats.map((s) => s.player.toString("hex")),
  [host.pub.toString("hex"), guest.pub.toString("hex")],
);
assert.ok(verifyTicket(t, server.pub), "vector ticket verifies under seed 9");
assert.ok(!verifyTicket(t, host.pub), "and not under another key");

const flipped = Buffer.from(bytes);
flipped[40] ^= 1;
assert.ok(
  !verifyTicket(parseTicket(flipped), server.pub),
  "one changed bit fails",
);

// Our writer reproduces the vector byte for byte.
const again = encodeTicket({
  host: t.host,
  keyId: t.keyId,
  key: server,
  id: t.id,
  fingerprint: t.fingerprint,
  profile: t.profile,
  mode: t.mode,
  seats: t.seats,
  notAfter: t.notAfter,
});
assert.equal(
  again.toString("hex"),
  bytes.toString("hex"),
  "encodeTicket matches the vector",
);

// Identity round trip and delegation.
const player = newKey();
const session = newKey();
const id = parseIdentity(
  makeIdentity({ profile: "toy@0", player, session, notAfter: 1800000000 }),
);
assert.deepEqual(id.sessionPub, session.pub);
assert.ok(
  verify(
    id.seats[0].player,
    id.seats[0].delegation,
    delegationMsg("toy@0", session.pub, 0, 1800000000),
  ),
);

// Tickets libomc refuses, the kit refuses too.
const fields = decodeList(bytes).filter((x) => x.key !== 15);
const reseal = (list) => {
  const body = encodeList(list.map((x) => [x.key, x.value]));
  return Buffer.concat([body, encodeList([[15, sign(server, "omc ticket1", body)]])]);
};
const swap = (key, value) => fields.map((x) => (x.key === key ? { key, value } : x));
for (const [why, list] of [
  ["32-byte id", swap(3, Buffer.alloc(32, 7))],
  ["7-byte key id", swap(2, Buffer.alloc(7))],
  ["4-byte not after", swap(6, Buffer.alloc(4))],
  ["matchmaker with a newline", swap(1, Buffer.from("example.org\n"))],
  ["empty mode", swap(4, Buffer.concat([t.fingerprint, Buffer.from("toy@0\0")]))],
  ["no seats", fields.filter((x) => x.key !== 5)],
  ["field 1 twice", [fields[0], ...fields]],
]) assert.throws(() => parseTicket(reseal(list)), undefined, why);
// An unknown field 7 is skipped, as libomc does, and the ticket still verifies.
const extra = reseal([...fields, { key: 7, value: Buffer.from("x") }]);
assert.ok(verifyTicket(parseTicket(extra), server.pub), "unknown field 7 skipped");

// Strict signatures. With the neutral point as the key, R = [S]B "verifies" any message for plain RFC 8032
// readers; libomc refuses it, so the kit must. And S + L, the other way to write S, is refused.
const msg = Buffer.from("m");
const good = sign(server, msg);
assert.ok(verify(server.pub, good, msg));
const neutral = Buffer.alloc(32); neutral[0] = 1; // y = 1
const base = Buffer.alloc(32, 0x66); base[0] = 0x58; // B
const one = Buffer.alloc(32); one[0] = 1;
const forged = Buffer.concat([base, one]); // R = [1]B, S = 1
assert.ok(!verify(neutral, forged, msg), "small-order key refused");
const negZero = Buffer.from(neutral); negZero[31] = 0x80;
assert.ok(!verify(negZero, forged, msg), "x = 0 with a sign bit refused");
assert.ok(!verify(neutral, Buffer.concat([neutral, Buffer.alloc(32)]), msg), "small-order R refused");
const L = 2n ** 252n + 27742317777372353535851937790883648493n;
const S = BigInt("0x" + Buffer.from(good.subarray(32)).reverse().toString("hex")) + L;
const SL = Buffer.from(S.toString(16).padStart(64, "0"), "hex").reverse();
assert.ok(!verify(server.pub, Buffer.concat([good.subarray(0, 32), SL]), msg), "S + L refused");

// An agent test seat (YOUGAME_AGENT_TEST=1) never queues on YouGame's production, and its queue body says so.
{
  const { agentTestSeat, productionYouGame, YouGameComputer } = await import("../lib/yougame.mjs");
  for (const u of ["https://yougame.co/api/omc", "https://Melee.YouGame.co/x", "https://yougame.lrosias.workers.dev/"])
    assert.ok(productionYouGame(u), u);
  for (const u of ["https://staging.yougame.co/api/omc", "wss://rooms-staging.yougame.co/q", "https://melee-stg.yougame.co/",
                   "https://yougame.co.evil.example/", "https://notyougame.co/", "http://localhost:3000/api/omc", "nonsense"])
    assert.ok(!productionYouGame(u), u);
  assert.ok(agentTestSeat({ YOUGAME_AGENT_TEST: "1" }) && !agentTestSeat({}) && !agentTestSeat({ YOUGAME_AGENT_TEST: "0" }));
  const me = { yg: { game: "g" }, profile: "p", identity: null, session: { pub: Buffer.alloc(32) } };
  const q = { fingerprint: Buffer.alloc(32), mode: "m" };
  const was = process.env.YOUGAME_AGENT_TEST;
  delete process.env.YOUGAME_AGENT_TEST;
  assert.ok(!("omc_agent_test" in YouGameComputer.prototype.queueBody.call(me, q)));
  process.env.YOUGAME_AGENT_TEST = "1";
  assert.equal(YouGameComputer.prototype.queueBody.call(me, q).omc_agent_test, true);
  if (was === undefined) delete process.env.YOUGAME_AGENT_TEST; else process.env.YOUGAME_AGENT_TEST = was;
}

console.log("vectors: ok");

import { lineup, checkSeats } from "../lib/kit.mjs";
import { Computer } from "../lib/client.mjs";
for (const stem of ["1+1", "2+1", "2+2", "2+1+1", "4x1"]) {
  const split = lineup(stem === "4x1" ? "1+1+1+1" : stem);
  const raw = fs.readFileSync(path.join(here, "../../vectors/omc1", stem + ".txt"), "utf8");
  const ticket = parseTicket(Buffer.from(raw.split("\n")[0].split(" ")[1], "hex"));
  assert(verifyTicket(ticket, keyFromSeed(Buffer.alloc(32, 90)).pub, true));
  const expected = split.map((count, peer) => {
    const c = new Computer({ now: () => 1800000000 }, { profile: ticket.profile, seats: count, wire: "OMC1" });
    const queue = c.queueBody({ fingerprint: ticket.fingerprint, mode: ticket.mode });
    assert.equal(queue.pool.wire, "OMC1");
    assert.deepEqual(queue.party[0].seats, Array.from({ length: count }, (_, i) => i));
    const identity = parseIdentity(c.identity);
    assert.equal(identity.seats.length, count);
    for (const [i, seat] of identity.seats.entries()) {
      assert(verify(seat.player, seat.delegation, delegationMsg(ticket.profile, identity.sessionPub, i, seat.notAfter)));
    }
    const players = ticket.seats.flatMap((s, port) =>
      s.machine === peer ? [keyFromSeed(Buffer.alloc(32, 10 + port))] : []);
    assert.equal(players.length, count);
    return { players };
  });
  checkSeats(ticket, expected);
  const wrong = Buffer.from(ticket.roster);
  wrong[2] ^= 1;
  assert.throws(() => checkSeats({ ...ticket, roster: wrong }, expected));
  assert.throws(() => checkSeats({ ...ticket, seats: ticket.seats.slice(1) }, expected));
}
