// OMC formats the kit needs: field lists, Ed25519, delegations, identities, tickets.
// Byte layouts follow docs/IDENTITY.md (libomc 0.1). Node's built-in crypto only, no dependencies.
import crypto from "node:crypto";

export const sha256 = (...parts) => {
  const h = crypto.createHash("sha256");
  for (const p of parts) h.update(buf(p));
  return h.digest();
};

export function buf(x) {
  if (Buffer.isBuffer(x)) return x;
  if (x instanceof Uint8Array) return Buffer.from(x);
  if (typeof x === "string") return Buffer.from(x, "utf8");
  throw new TypeError("not bytes");
}

export const u8 = (n) => Buffer.from([n & 0xff]);
export const u16 = (n) => {
  const b = Buffer.alloc(2);
  b.writeUInt16BE(n);
  return b;
};
export const u32 = (n) => {
  const b = Buffer.alloc(4);
  b.writeUInt32BE(n >>> 0);
  return b;
};
export const u64 = (n) => {
  const b = Buffer.alloc(8);
  b.writeBigUInt64BE(BigInt(n));
  return b;
};

// ---- Ed25519 ----
const PKCS8_ED25519 = Buffer.from("302e020100300506032b657004220420", "hex");

export function keyFromSeed(seed) {
  const priv = crypto.createPrivateKey({
    key: Buffer.concat([PKCS8_ED25519, seed]),
    format: "der",
    type: "pkcs8",
  });
  const pub = Buffer.from(
    crypto.createPublicKey(priv).export({ format: "jwk" }).x,
    "base64url",
  );
  return { priv, pub };
}
export const newKey = () => keyFromSeed(crypto.randomBytes(32));
export const sign = (key, ...parts) =>
  crypto.sign(null, Buffer.concat(parts.map(buf)), key.priv);

// IDENTITY.md "Encoding": check strictly, as libomc does (src/identity.c weak()). OpenSSL checks S < L and
// compares R byte for byte; these also refuse small-order keys and R, and every second way to write a
// point (y >= p, or a sign bit on x = 0).
const ORDER8 = [
  "26e8958fc2b227b045c3f489f2ef98f0d5dfac05d3c63339b13802886d53fc",
  "c7176a703d4dd84fba3c0b760d10670f2a2053fa2c39ccc64ec7fd7792ac03",
].map((h) => Buffer.from(h, "hex"));
const L = 2n ** 252n + 27742317777372353535851937790883648493n;

export function weak(k) {
  const top = k[31] & 127;
  if (ORDER8.some((o) => k.subarray(0, 31).equals(o))) return true;
  if (!k.subarray(1, 30).equals(k.subarray(2, 31))) return false;
  return k[1] ? k[1] === 255 && top === 127 && k[0] >= 0xec : !top && k[0] < 2;
}

export function verify(pubRaw, sig, ...parts) {
  try {
    if (!pubRaw || pubRaw.length !== 32 || !sig || sig.length !== 64)
      return false;
    if (weak(pubRaw) || weak(sig.subarray(0, 32))) return false;
    if (BigInt("0x" + Buffer.from(sig.subarray(32)).reverse().toString("hex")) >= L)
      return false;
    const pk = crypto.createPublicKey({
      key: { kty: "OKP", crv: "Ed25519", x: pubRaw.toString("base64url") },
      format: "jwk",
    });
    return crypto.verify(null, Buffer.concat(parts.map(buf)), pk, sig);
  } catch {
    return false;
  }
}

// ---- field lists: key u8, length u32, value; ascending keys ----
export function encodeList(fields) {
  const out = [];
  let last = -1;
  for (const [k, v] of fields) {
    if (k < last) throw new Error("field list keys must ascend");
    last = k;
    const b = buf(v);
    out.push(u8(k), u32(b.length), b);
  }
  return Buffer.concat(out);
}

// Returns [{key, value, start}] where start is the offset of the field's key byte.
export function decodeList(b) {
  const fields = [];
  let off = 0;
  let last = -1;
  while (off < b.length) {
    if (off + 5 > b.length) throw new Error("truncated field header");
    const key = b[off];
    const len = b.readUInt32BE(off + 1);
    if (off + 5 + len > b.length) throw new Error("truncated field value");
    if (key < last) throw new Error("field keys out of order");
    last = key;
    fields.push({ key, value: b.subarray(off + 5, off + 5 + len), start: off });
    off += 5 + len;
  }
  return fields;
}

// ---- delegation and identity (IDENTITY.md "Keys", "In the match") ----
export const delegationMsg = (profile, sessionPub, seat, notAfter) =>
  Buffer.concat([
    buf("omc deleg1"),
    buf(profile),
    sessionPub,
    u8(seat),
    u64(notAfter),
  ]);

export function makeIdentity({
  profile,
  player,
  players = [player],
  session,
  seat = 0,
  notAfter,
  nonce = crypto.randomBytes(16),
}) {
  const seats = players.map((key, i) => {
    const sig = sign(key, delegationMsg(profile, session.pub, seat + i, notAfter));
    return [3, Buffer.concat([key.pub, u64(notAfter), sig])];
  });
  return encodeList([[1, session.pub], [2, nonce], ...seats]);
}

export function parseIdentity(b) {
  const f = decodeList(b);
  const sessionPub = f.find((x) => x.key === 1)?.value;
  const nonce = f.find((x) => x.key === 2)?.value;
  const seats = f
    .filter((x) => x.key === 3)
    .map((x) => {
      const v = x.value;
      if (v.length < 104) throw new Error("seat too short");
      return {
        player: v.subarray(0, 32),
        notAfter: Number(v.readBigUInt64BE(32)),
        delegation: v.subarray(40, 104),
      };
    });
  if (!sessionPub || sessionPub.length !== 32)
    throw new Error("identity without session key");
  return { sessionPub, nonce, seats };
}

// ---- ticket (IDENTITY.md "Ticket") ----
export function encodeTicket({
  host,
  keyId,
  key,
  id,
  fingerprint,
  profile,
  mode,
  seats,
  notAfter,
}) {
  const pool = Buffer.concat([fingerprint, buf(profile), u8(0), buf(mode)]);
  const body = encodeList([
    [1, host],
    [2, keyId],
    [3, id],
    [4, pool],
    ...seats.map((s) => [
      5,
      Buffer.concat([u8(s.machine), u8(s.seat), u8(s.team ?? 0), s.player]),
    ]),
    [6, u64(notAfter)],
  ]);
  const sig = sign(key, "omc ticket1", body);
  return Buffer.concat([body, encodeList([[15, sig]])]);
}

// Refuses exactly what libomc's omc_ticket_read refuses (src/identity.c), so a ticket the kit passes is
// one every game takes: sizes, printable names, 1 to 8 seats, one of each other field. Like libomc it skips
// fields it does not know (7 to 14).
const MAX_SEATS = 8;
function text(v, cap, what) {
  if (!v.length || v.length >= cap || v.some((c) => c < 32 || c > 126))
    throw new Error(`ticket ${what}: 1 to ${cap - 1} printable ASCII characters`);
  return v.toString("latin1");
}
function sized(v, n, what) {
  if (v.length !== n) throw new Error(`ticket ${what} is ${v.length} bytes, not ${n}`);
  return v;
}

export function parseTicket(b) {
  const f = decodeList(b);
  for (let i = 1; i < f.length; i++)
    if (f[i].key === f[i - 1].key && f[i].key !== 5)
      throw new Error(`ticket field ${f[i].key} appears twice`);
  const one = (k) => {
    const x = f.find((y) => y.key === k);
    if (!x) throw new Error(`ticket field ${k} missing`);
    return x;
  };
  const sigF = one(15);
  if (f[f.length - 1] !== sigF)
    throw new Error("ticket: something follows the signature");
  const pool = one(4).value;
  const z = pool.length >= 35 ? pool.indexOf(0, 32) : -1;
  if (z < 0) throw new Error("ticket pool key: fingerprint, profile, zero byte, mode");
  const seats = f.filter((x) => x.key === 5);
  if (seats.length < 1 || seats.length > MAX_SEATS)
    throw new Error(`ticket has ${seats.length} seats, not 1 to ${MAX_SEATS}`);
  return {
    roster: f.find((x) => x.key === 7)?.value,
    policy: f.find((x) => x.key === 8)?.value,
    commit: f.find((x) => x.key === 9)?.value,
    host: text(one(1).value, 65, "matchmaker"),
    keyId: sized(one(2).value, 8, "key id"),
    id: sized(one(3).value, 16, "id"),
    fingerprint: pool.subarray(0, 32),
    profile: text(pool.subarray(32, z), 64, "profile"),
    mode: text(pool.subarray(z + 1), 64, "mode"),
    seats: seats.map((x) => {
      const v = sized(x.value, 35, "seat");
      return { machine: v[0], seat: v[1], team: v[2], player: v.subarray(3) };
    }),
    notAfter: Number(sized(one(6).value, 8, "not after").readBigUInt64BE(0)),
    signed: b.subarray(0, sigF.start),
    signature: sigF.value,
  };
}

export const verifyTicket = (t, pub, group = false) =>
  verify(pub, t.signature, group ? "omc1 ticket" : "omc ticket1", t.signed);
