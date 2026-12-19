# Who played, and a signed result

[OMC1 §6](OMC1.md) requires one delegation per occupied port and one result signature per peer.
Each computer uses one session key and numbers its local seats by ascending game port. For a
launcher handoff, append all local delegation rows to the session seed and keep optional vouchers
in the same order, with an empty entry for a guest. Vouchers stay off the peer wire. The local
receipt can attach them in port and byte order. Check them separately before attributing accounts.

Use `omc_receipt_read_v4` for a complete receipt with a trusted issuer. Compare the returned
ticket hash, match and policy with the saved commit. A group digest also needs the trusted
fingerprint list for verification. Match ID is the first 16 bytes of SHA-256 of A. Receipt ID
covers the fields preceding the optional vouchers. See [the fixtures](../vectors/omc1).

## OMC0

Identity is optional in wire version 0.1. A build without it still plays one that has it; that match leaves no
receipt. A missing or wrong signature never stops, voids or refuses a match.

- **A player is a key they keep**, a different one for each game. No account is needed.
- **A voucher** is a server's signed statement that the key belongs to one of its accounts. Any server can
  give one; whoever reads it decides which servers to trust. Nobody vouches for a guest.
- **A ticket** is a matchmaker's signed statement that it put these players together.
- **A receipt** is what a match leaves behind: anyone can check it later, offline.

Code: `omc/identity.h`, and [how to use it](INTEGRATE.md#signed-results). Test data: `vectors/receipts.txt`.

## Encoding

Signatures are Ed25519, over a purpose (the ASCII text in quotes, no zero byte) followed by the data. **Check
them strictly**, or one reader accepts a receipt another refuses: compute R and compare it byte for byte,
refuse S ≥ L, and refuse keys and R of small order or not in their one normal form (libsodium does all of
this). Names are printable ASCII. Hashes are SHA-256. Numbers are big-endian, times are Unix seconds. A "list"
is what [messages](WIRE.md#messages-types-under-32) are: key u8, length u32, value, in ascending key order. A
key appears once unless it says "repeated", and nothing follows the last one.

## Keys

The **player key** signs one thing: that a **session key** plays for it. That is the delegation:

`"omc deleg1"` ‖ profile id ‖ session public key ‖ seat u8 ‖ not after u64

Seat n is the n-th port this machine plays, lowest first. `not after` is at most 24 hours after the match.
The session key signs the rest, so the player key can stay in another program.

## Voucher

| Key | Field |
| --- | ----- |
| 1   | issuer: its host name, up to 64 characters |
| 2   | which of the issuer's keys, 8 bytes |
| 3   | player key |
| 4   | the account, as the issuer names it for this game: up to 64 characters |
| 5   | profile id |
| 6, 7 | not before, not after: u64, at most 30 days apart |
| 15  | signature by the issuer, over `"omc vouch1"` ‖ everything before this field |

## Ticket

| Key | Field |
| --- | ----- |
| 1, 2 | matchmaker and which of its keys, as in a voucher |
| 3   | ticket id, 16 bytes |
| 4   | fingerprint (32 bytes) ‖ profile id ‖ a zero byte ‖ mode |
| 5   | a seat, repeated: machine u8 (0 host, 1 guest), seat u8, team u8, player key |
| 6   | not after, u64 |
| 15  | signature by the matchmaker, over `"omc ticket1"` ‖ everything before this field |

## In the match

| Message | Key | Field |
| ------- | --- | ----- |
| HELLO   | 16  | an identity: 1 session public key, 2 a new 16-byte nonce, 3 a seat, repeated: player key, not after u64, delegation, then vouchers, each after its length u16; 7 ticket. At most 16 kB |
| SETUP   | 16  | the host's clock, u64. 0 or absent: unknown. Never a reason to refuse |
| HASH    | 16  | the session key's signature over `"omc hash1"` ‖ SHA-256 of the match part ‖ state |
| RESULT  | 16  | the same over `"omc result1"` ‖ SHA-256 of the match part ‖ result |

HASH and RESULT are signed when both sides showed an identity, with different session keys.

**State** = frame u32, its L1 u64, SHA-256 of all inputs through that frame (32 bytes). Inputs: cleaned, frame
by frame, ports ascending. The last part isn't sent: the other side uses its own, so a signature over inputs
nobody played is simply wrong.

**Result** = the final frame's state, then a row per port as in RESULT field 6: port u8, placement u8, stocks
u8, damage u32.

**OMC0 match part**, which both machines build after BARRIER:

| Key | Field |
| --- | ----- |
| 1   | 1, u8 |
| 2, 3, 4 | profile id, fingerprint, mode |
| 5, 6 | session public key of the host, of the guest |
| 7, 8 | nonce of the host, of the guest |
| 9   | how many matches this session has started, u32. The first is 1 |
| 10  | a port, repeated, ascending: port u8, machine u8, player key (zeros: no seat for it) |
| 11  | SHA-256 of the complete setup record |
| 12  | start time, u64: SETUP field 16, or 0 |
| 13  | SHA-256 of the ticket, only if both sides showed the same one |
| 14, 15 | only for a match that met through an [equivalence group](WIRE.md#equivalence-groups): the guest's fingerprint (3 is then the host's), the group's digest. Both or neither, and 14 differs from 3 |

The **match id** is the first 16 bytes of its SHA-256. Every signature covers all of this, so none can be
passed off as being about another match.

## Receipt

| Key | Field |
| --- | ----- |
| 1   | match part |
| 2   | result |
| 3   | a delegation for each player key, repeated, in port order: port u8, not after u64, signature |
| 4   | the ticket, if the match part names one |
| 5, 6 | signature of the result by the host, by the guest |
| 7, 8 | a checkpoint by the host, by the guest: state, then its signature |
| 16  | a voucher, repeated: port u8, voucher |

The **receipt id** is the SHA-256 of everything before field 16, so vouchers can be removed later.

Each kind has exactly the fields listed, besides 1, 3, 4 and 16. Refuse anything else.

| Kind | Fields | Means |
| ---- | ------ | ----- |
| complete   | 2, 5, 6 | both signed this result |
| one-sided  | 2, then 5 and 8, or 6 and 7 | one signed this result; the other signed the match up to a checkpoint, not after the final frame |
| unfinished | 7, 8: same frame, same L1 | both signed the match up to there, and there is no result |
| void       | 7, 8: same frame and inputs, different L1s | a desync |

Who keeps score should know:

- **A player can refuse to sign a loss.** Then the winner holds a one-sided receipt. What it is worth is up to
  you; a recording of the match can settle it.
- **A one-sided or void receipt can be a lie:** whoever signs can sign a wrong result or a wrong state, also
  afterwards. A complete one of the same match outranks them.
- **Both machines can belong to one person.** A ticket from a matchmaker you trust is the answer to that.
- **Check vouchers yourself**: the issuer's signature, the date, the profile, and that its player key is the
  one at that port.
- **It is the ticket's match** only if the ticket's signature is right and its profile, fingerprint, mode and
  seats are the receipt's. Through a group (fields 14 and 15), the ticket's fingerprint is one of the two seats'.
- The start time is the host's word. If it doesn't fit the delegations, `omc_receipt` says `in_time` = 0.

## Test data

`vectors/receipts.txt` has one of each kind. Its private keys (Ed25519 seeds) are one byte repeated 32 times:
1 the host's player, 2 the guest's, 3 and 4 their session keys, 9 the server that signs the voucher and the
ticket. Its clock says 1800000000. `test_identity` checks the file, and writes it with `--write`.