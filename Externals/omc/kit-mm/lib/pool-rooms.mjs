// Extra, private authority headers used on Rooms staging. Registration is
// performed by the listing owner's fixture. No account or bearer in the kit.
// SPDX-License-Identifier: MIT OR Apache-2.0
import { randomBytes } from "node:crypto";
import { Matchmaker } from "./client.mjs";
import { YouGameComputer } from "./yougame.mjs";
import { sha256, sign } from "./omc.mjs";

const host = "staging.yougame.co";
const encode = (v) => Buffer.from(JSON.stringify(v)).toString("base64");
const playerProof = (key, path, by, body, ...extra) =>
  sign(key, JSON.stringify(["pool-player-1", host, path, by, body, ...extra])).toString("base64");

export async function roomsPool(opts, fixture, entries, keys, memberProof) {
  const { game, mode = "unranked", poolName: pool, profile = "kitmm-toy@0" } = opts;
  if (!fixture.register || !game || !pool)
    throw new Error("Rooms needs --game, --pool-name and an owner --pool-fixture");
  const channel = "kit-" + randomBytes(10).toString("hex");
  const registrations = entries.map(({ Owner: member, Declaration: declaration }) => {
    const key = keys.get(member);
    const bytes = JSON.stringify({ channel, declaration, host, member, mode, pool });
    return {
      service: member.split(":")[1], key: key.pub.toString("base64"),
      signature: sign(key, bytes).toString("base64"), channel, declaration, mode, pool,
    };
  });
  const url = "https://" + host + "/api/games/" + encodeURIComponent(game) + "/pool-member";
  await fixture.register({ url, registrations, n: entries.length - 1 });

  // Get normal delegated guest tickets, never open the matchmaking sockets.
  const mm = new Matchmaker("https://" + host + "/api/omc");
  const fingerprint = randomBytes(32);
  const guests = new Map();
  for (const e of entries) {
    const pc = new YouGameComputer(mm, { profile, name: e.ID, yg: { game, poolName: pool } });
    const q = { channel, mode, fingerprint, declaration: e.Declaration };
    const { status } = await pc.queue(q);
    if (status !== 200 || !pc.socketUrl) throw new Error("staging guest queue HTTP " + status);
    const ticket = new URL(pc.socketUrl).searchParams.get("ticket");
    if (!ticket) throw new Error("missing staging guest ticket");
    const [identity] = pc.queueBody(q).identities;
    guests.set(e.Owner, { ticket, identity, key: pc.session });
  }
  return (path, by, body) => {
    if (path === "/claims") {
      const choices = Object.fromEntries(body.Roster.map((e) => [
        e.ID, memberProof("/choices", e.Owner, { Offer: body, Seat: e.ID, Yes: true }),
      ]));
      return { "Pool-Choices": encode(choices) };
    }
    const { ticket, identity, key } = guests.get(by);
    if (path === "/entries") {
      const fp = fingerprint.toString("base64");
      const sig = playerProof(key, path, by, body, sha256(ticket).toString("hex"),
        profile, mode, fp, identity.seats[0].player);
      return {
        "Pool-Ticket": ticket,
        "Pool-Identity": encode({ ...identity, profile, mode, fingerprint: fp, sig }),
      };
    }
    return { "Player-Signature": playerProof(key, path, by, body) };
  };
}
