"""ctypes for omc/omc1.h. The v2/v3 types in toy2 stay separate."""
# SPDX-License-Identifier: MIT OR Apache-2.0
import ctypes as C
import hashlib

U8, U16, U32, U64 = C.c_uint8, C.c_uint16, C.c_uint32, C.c_uint64
I, Z, P, Text = C.c_int, C.c_size_t, C.c_void_p, C.c_char_p
Digest = U8 * 32
Peers, Ports = 4, 8


def fields(names, kind=U8):
    return [(s, kind) for s in names.split()]


class Sized(C.Structure):
    def __init__(self, **kwargs):
        super().__init__(**kwargs)
        self.struct_size = C.sizeof(self)


class Port(C.Structure):
    _fields_ = fields("port peer_id local_seat team_id")


class Policy(C.Structure):
    _fields_ = fields("drop_policy queue friends share_replay")


class Roster(Sized):
    _fields_ = [("struct_size", U32), ("n_peers", U8), ("n_ports", U8), ("port_mask", U8 * Peers),
                ("ports", Port * Ports), ("policy", Policy)]


class Row(C.Structure):
    _fields_ = [("owner", Port), ("placement", U8), ("stocks", U8), ("damage_bits", U32)]


class Result(Sized):
    _fields_ = [("struct_size", U32), ("final_frame", U32), ("final_l1", U64), ("input_hash", U64),
                ("inputs_sha256", Digest), ("n_ports", U8), ("ports", Row * Ports)]


class Signer(C.Structure):
    _fields_ = [("peer_id", U8), ("session_key", Digest), ("nonce", U8 * 16),
                ("fingerprint", Digest), ("signature", U8 * 64)]


class Receipt(Sized):
    _fields_ = ([("struct_size", U32), ("id", Digest), ("match_id", U8 * 16)] +
                fields("roster_hash setup_hash ticket_hash", Digest) + fields("profile mode", C.c_char * 64) +
                [("roster", Roster), ("result", Result), ("signers", Signer * Peers), ("players", Digest * Ports)])


class Pair(C.Structure):
    _fields_ = [("peer_id", U8), ("pair_secret", Digest)]


class Config(Sized):
    def __init__(self, **kwargs):
        super().__init__(**kwargs)
        self.roster.struct_size = C.sizeof(Roster)

    _fields_ = ([("struct_size", U32), ("roster", Roster), ("local_peer", U8), ("pairs", C.POINTER(Pair)),
                 ("n_pairs", Z), ("ticket", P), ("ticket_len", Z), ("issuer", Digest), ("commit_digest", Digest),
                 ("me", P), ("unix_time", U64)] + fields("profile mode build name", Text) + [("fingerprint", Digest)] +
                fields("equiv engine_release input_schema picks_schema", Text) + [("input_bytes", U16)] +
                fields("shared_picks delay max_prediction") +
                fields("first_frame hash_every frame_us meet_us resim_budget_us pacing", U32))


class Event(Sized):
    _fields_ = (fields("struct_size type", U32) + fields("peer_id path link_state admission_error") +
                fields("roster_hash setup_hash", Digest) + fields("frame next_input acked_input acked_control confirmed", U32) +
                [("rolling_back", I), ("mine", U64), ("theirs", U64), ("data", P), ("len", Z),
                 ("text", Text), ("result", C.POINTER(Result))])


class Peer(Sized):
    _fields_ = ([("struct_size", U32)] +
                fields("peer_id port_mask connected proposed accepted ready signed_result link_state path") +
                fields("next_input acked_input next_control acked_control rtt_us rtt_median_us checks_equal", U32) +
                [("frames_ahead", C.c_float), ("last_rx_us", U64), ("name", Text), ("build", Text)])


def status_type(stats):
    class Status(Sized):
        _fields_ = ([("struct_size", U32)] + fields("local_peer max_prediction shared_picks major minor admission_error") +
                    fields("roster_hash setup_hash", Digest) + fields("state reason", Text) +
                    [("roster", Roster), ("stats", stats), ("peers", Peer * Peers)])
    return Status


class Pick(C.Structure):
    _fields_ = [("peer_id", U8), ("data", P), ("len", Z)]


F = C.CFUNCTYPE
Send = F(None, P, U8, P, Z)
CheckPick = F(I, P, C.POINTER(Roster), C.POINTER(Pick), I)
CheckSetup = F(I, P, C.POINTER(Roster), C.POINTER(Pick), Z, P, Z, P, Z)


class Callbacks(Sized):
    _fields_ = [("struct_size", U32), ("ctx", P), ("send", Send), ("read", F(Z, P, P, P, P, Z)),
                ("done", F(None, P)), ("clean", F(None, P, U8, P, Z)), ("check_pick", CheckPick),
                ("check_setup", CheckSetup), ("frame_clock_us", F(U64, P))]


class DriverHost(Sized):
    _fields_ = [("struct_size", U32), ("ctx", P), ("picks", F(I, P, P, Z, C.POINTER(Z))),
                ("setup", F(Z, P, C.POINTER(Roster), C.POINTER(Pick), Z, P, Z)), ("load", F(I, P, P, Z)),
                ("barrier", F(I, P, P, Z, C.POINTER(Z))), ("start", F(I, P, P, Z)), ("hash", F(U64, P)),
                ("over", F(I, P, U32, C.POINTER(Result))), ("run", F(None, P, U32, P, Z, I)),
                ("save", F(None, P, U32)), ("restore", F(None, P, U32)), ("event", F(None, P, C.POINTER(Event))),
                ("receipt", F(None, P, P, Z))]


class Run(C.Structure):
    _fields_ = [("frame", U32), ("inputs", P), ("rolling_back", I), ("save", I)]


class Plan(C.Structure):
    _fields_ = [("active", I), ("load", C.c_int32), ("n", I), ("run", C.POINTER(Run))]


class Attempt(C.Structure):
    _fields_ = [("digest", P), ("issuer", Text), ("key_id", P), ("group", P), ("group_count", Z)]


def bind(lib, status):
    def declare(name, result, *args):
        fn = getattr(lib, "omc_" + name + "_v4")
        fn.restype, fn.argtypes = result, args
        return fn

    declare("receipt_read", I, C.POINTER(Receipt), P, Z, P)
    declare("receipt_check", Text, C.POINTER(Receipt), P, Z, P, C.POINTER(Attempt))
    lib.omc_key_load.restype, lib.omc_key_load.argtypes = None, [P, P]
    lib.omc_verify.restype, lib.omc_verify.argtypes = I, [P, Text, P, Z, P]
    if not hasattr(lib, "omc_sizeof_config_v4"):
        return  # standalone receipt reader, no session runtime linked
    for name, cls in [("config", Config), ("callbacks", Callbacks), ("status", status),
                      ("event", Event), ("drv_host", DriverHost)]:
        if declare("sizeof_" + name, Z)() != C.sizeof(cls):
            raise RuntimeError("v4 size mismatch for " + name)
    declare("roster_hash", I, C.POINTER(Roster), P)
    declare("session_new", P, C.POINTER(Config), C.POINTER(Callbacks))
    declare("session_free", None, P)
    declare("receive", I, P, U8, U8, P, Z, U64)
    declare("update", C.POINTER(Event), P, U64, C.POINTER(Z))
    declare("get_status", I, P, C.POINTER(status))
    for name in ("select", "propose", "setup", "barrier"):
        declare(name, I, P, P, Z)
    declare("accept", I, P)
    declare("ready", I, P, U64)
    declare("add_input", I, P, U8, P, Z)
    declare("add_hash", I, P, U32, U64)
    declare("finish", I, P, C.POINTER(Result))
    declare("frame_done", None, P, U32)
    declare("take_pacing_us_at", C.c_int32, P, U64)
    declare("set_delay", I, P, U8)
    declare("leave", None, P)
    declare("session_record", P, P)
    declare("session_receipt", P, P, C.POINTER(Z))
    declare("drv_new", P, C.POINTER(Config), C.POINTER(Callbacks), C.POINTER(DriverHost))
    declare("drv_free", None, P)
    declare("drv_poll", None, P, U64)
    declare("drv_frame", C.POINTER(Plan), P, U64, P, Z)
    declare("drv_after", None, P, U32)
    declare("drv_get_status", I, P, C.POINTER(status))
    declare("drv_session", P, P)


def read_receipt(lib, data, issuer, offer, service, key_id, group=()):
    """Verify against a saved offer. Vouchers remain untrusted."""
    if len(issuer) != 32 or len(key_id) != 8 or any(len(fp) != 32 for fp in group):
        raise ValueError("issuer or group")
    digest = C.create_string_buffer(hashlib.sha256(offer).digest())
    keys = C.create_string_buffer(b"".join(group))
    kid = C.create_string_buffer(key_id)
    attempt = Attempt(C.addressof(digest), service, C.addressof(kid), C.addressof(keys), len(group))
    r = Receipt()
    reason = lib.omc_receipt_check_v4(C.byref(r), data, len(data), issuer, C.byref(attempt))
    if reason:
        raise ValueError(reason.decode())
    return r
