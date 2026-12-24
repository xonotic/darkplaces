#!/usr/bin/env python3
"""mvdemo_dump.py - reader, checker and rewriter for DarkPlaces multiview demos (MVD1).

Format: doc/mvdemo/00-format.md.
Python 3.8+, standard library only, no network; pure reader except --rewrite.

    mvdemo_dump.py FILE [--summary] [--records] [--pov ENTNUM] [--roster] [--keys] [--check]
                        [--range T0:T1] [--json] [--skip RULES]
    mvdemo_dump.py FILE --rewrite OUT [--split-cont N] [--drop-trailer] [--truncate-at OFFSET]
                        [--inject-unknown] [--corrupt-footer]

Exit code: 0 success, 1 check failure or parse error, 2 usage error.
"""
import argparse
import json
import random
import signal
import bisect
import struct
import sys

# --- format constants (00-format.md) ------------------------------------------------------------

MAGIC = b"MVD1"
FOOTER_MAGIC = b"1DVM"
C2S = 0x80000000
MAX_SVC = 65536
MAX_MVD = 65600
PRIV_MAX = 65472
FOOTER_SIZE = 48

T_HDR, T_POV, T_ROSTER, T_PRIV, T_KEY, T_IDX, T_OWNERS, T_FOOTER = 1, 2, 3, 4, 5, 6, 7, 0x7F
TYPE_NAMES = {T_HDR: "HDR", T_POV: "POV", T_ROSTER: "ROSTER", T_PRIV: "PRIV", T_KEY: "KEY", T_IDX: "IDX",
              T_OWNERS: "OWNERS", T_FOOTER: "FOOTER"}
# order of MVD records inside a tick group (00 6.3)
GROUP_ORDER = {T_KEY: 0, T_OWNERS: 1, T_ROSTER: 2, T_POV: 3, T_PRIV: 4}

F_FULL, F_CONT = 1, 2
HDR_CSPROGS, HDR_OMNISCIENT = 1, 2

POV_FIELDS = [  # bit, name, size or None for variable
    (0, "origin"), (1, "viewofs"), (2, "vangle"), (3, "velocity"), (4, "punchangle"), (5, "punchvector"),
    (6, "povflags"), (7, "damage"), (8, "stats"), (9, "viewent")]
POV_ENTRYFULL = 0x8000
POV_STATE_BITS = 0x037F          # bits 0..6, 8, 9
POV_RESERVED_BITS = 0x7C00       # bits 10..14
POVFLAG_NAMES = ["ONGROUND", "INWATER", "SNAP", "BOT", "BEGUN"]

ROSTER_EVENTS = {0: "STATE", 1: "CONNECT", 2: "DISCONNECT", 3: "CHANGE"}

# svc numbers (protocol.h)
SVC = dict(disconnect=2, updatestat=3, setview=5, sound=6, time=7, print=8, stufftext=9, setangle=10,
           serverinfo=11, lightstyle=12, updatename=13, updatefrags=14, clientdata=15, updatecolors=17,
           temp_entity=23, signonnum=25, centerprint=26, cdtrack=32, downloaddata=50, updatestatubyte=51,
           precache=54, entities=57, csqcentities=58)

# --- small helpers --------------------------------------------------------------------------------


class ParseError(Exception):
    pass


class Reader:
    """bounds-checked little-endian reader over a bytes-like object."""
    __slots__ = ("b", "p", "end")

    def __init__(self, b, p=0, end=None):
        self.b, self.p, self.end = b, p, len(b) if end is None else end

    def left(self):
        return self.end - self.p

    def need(self, n):
        if self.p + n > self.end:
            raise ParseError("truncated (need %d bytes, %d left)" % (n, self.end - self.p))

    def u8(self):
        self.need(1)
        v = self.b[self.p]
        self.p += 1
        return v

    def i8(self):
        v = self.u8()
        return v - 256 if v >= 128 else v

    def u16(self):
        self.need(2)
        v = struct.unpack_from("<H", self.b, self.p)[0]
        self.p += 2
        return v

    def i16(self):
        self.need(2)
        v = struct.unpack_from("<h", self.b, self.p)[0]
        self.p += 2
        return v

    def u32(self):
        self.need(4)
        v = struct.unpack_from("<I", self.b, self.p)[0]
        self.p += 4
        return v

    def i32(self):
        self.need(4)
        v = struct.unpack_from("<i", self.b, self.p)[0]
        self.p += 4
        return v

    def u64(self):
        self.need(8)
        v = struct.unpack_from("<Q", self.b, self.p)[0]
        self.p += 8
        return v

    def f32(self):
        self.need(4)
        v = struct.unpack_from("<f", self.b, self.p)[0]
        self.p += 4
        return v

    def f32raw(self):
        self.need(4)
        v = bytes(self.b[self.p:self.p + 4])
        self.p += 4
        return v

    def vec(self):
        return (self.f32(), self.f32(), self.f32())

    def string(self):
        i = self.p
        while i < self.end and self.b[i] != 0:
            i += 1
        if i >= self.end:
            raise ParseError("unterminated string")
        s = bytes(self.b[self.p:i]).decode("utf-8", "replace")
        self.p = i + 1
        return s

    def raw(self, n):
        self.need(n)
        v = bytes(self.b[self.p:self.p + n])
        self.p += n
        return v


def f32bits(f):
    return struct.unpack("<I", struct.pack("<f", f))[0]


def fmt_vec(v, prec=3):
    return ",".join(("%%.%df" % prec) % x for x in v)


# --- svc walker -----------------------------------------------------------------------------------

SU_VIEWHEIGHT, SU_IDEALPITCH, SU_PUNCH1, SU_VELOCITY1, SU_ITEMS = 1 << 0, 1 << 1, 1 << 2, 1 << 5, 1 << 9
SU_WEAPONFRAME, SU_ARMOR, SU_WEAPON, SU_EXTEND1, SU_PUNCHVEC1, SU_VIEWZOOM, SU_EXTEND2 = \
    1 << 12, 1 << 13, 1 << 14, 1 << 15, 1 << 16, 1 << 19, 1 << 23


def walk_svc(payload, protocol=3504):
    """decode the leading svc messages that can be sized without protocol tables.

    Returns (msgs, stop): msgs = list of (svc, value-or-None); stop = svc number where decoding stopped
    (None when the whole payload was consumed)."""
    r = Reader(payload)
    msgs = []
    dp6plus = protocol in (3503, 3504, 3505)   # DP6 DP7 DP8: clientdata carries no stats
    angle16 = protocol in (3502, 3503, 3504, 3505)
    try:
        while r.left() > 0:
            start = r.p
            c = r.u8()
            if c in (SVC["print"], SVC["stufftext"], SVC["centerprint"]):
                msgs.append((c, r.string()))
            elif c == SVC["setview"]:
                msgs.append((c, r.u16()))
            elif c == SVC["signonnum"]:
                msgs.append((c, r.u8()))
            elif c == SVC["disconnect"]:
                msgs.append((c, None))
            elif c == SVC["time"]:
                msgs.append((c, r.f32()))
            elif c == SVC["serverinfo"]:
                proto = r.u32()
                maxclients = r.u8()
                gametype = r.u8()
                message = r.string()
                models, sounds = [], []
                while True:
                    s = r.string()
                    if not s:
                        break
                    models.append(s)
                while True:
                    s = r.string()
                    if not s:
                        break
                    sounds.append(s)
                msgs.append((c, dict(protocol=proto, maxclients=maxclients, gametype=gametype, message=message,
                                     models=len(models), sounds=len(sounds))))
            elif c == SVC["cdtrack"]:
                msgs.append((c, (r.u8(), r.u8())))
            elif c == SVC["updatename"]:
                msgs.append((c, (r.u8(), r.string())))
            elif c == SVC["updatefrags"]:
                msgs.append((c, (r.u8(), r.i16())))
            elif c == SVC["updatecolors"]:
                msgs.append((c, (r.u8(), r.u8())))
            elif c == SVC["lightstyle"]:
                msgs.append((c, (r.u8(), r.string())))
            elif c == SVC["updatestat"]:
                msgs.append((c, (r.u8(), r.i32())))
            elif c == SVC["updatestatubyte"]:
                msgs.append((c, (r.u8(), r.u8())))
            elif c == SVC["setangle"]:
                if angle16:
                    msgs.append((c, tuple(r.u16() * 360.0 / 65536 for _ in range(3))))
                else:
                    msgs.append((c, tuple(r.u8() * 360.0 / 256 for _ in range(3))))
            elif c == SVC["downloaddata"]:
                off = r.u32()
                size = r.u16()
                r.raw(size)
                msgs.append((c, (off, size)))
            elif c == SVC["precache"]:
                msgs.append((c, (r.u16(), r.string())))
            elif c == SVC["clientdata"] and dp6plus:
                bits = r.u16()
                if bits & SU_EXTEND1:
                    bits |= r.u8() << 16
                if bits & SU_EXTEND2:
                    bits |= r.u8() << 24
                if bits & SU_VIEWHEIGHT:
                    r.i8()
                if bits & SU_IDEALPITCH:
                    r.i8()
                for i in range(3):
                    if bits & (SU_PUNCH1 << i):
                        r.i16()
                    if bits & (SU_PUNCHVEC1 << i):
                        r.f32()
                    if bits & (SU_VELOCITY1 << i):
                        r.f32()
                if bits & SU_ITEMS:
                    r.i32()
                msgs.append((c, bits))
            else:
                r.p = start
                return msgs, c
    except ParseError:
        return msgs, -1
    return msgs, None


# --- MVD body decoders ----------------------------------------------------------------------------

def decode_stats(r):
    n = r.u16()
    if n > 256:
        raise ParseError("stats count %d > 256" % n)
    prev = -1
    out = []
    for _ in range(n):
        h = r.u8()
        code, g = h & 3, h >> 2
        if g == 63:
            idx = r.u8()
            if idx <= prev:
                raise ParseError("stats explicit index %d not > %d" % (idx, prev))
        else:
            idx = prev + 1 + g
        if idx >= 256:
            raise ParseError("stats index %d >= 256" % idx)
        if code == 0:
            v = 0
        elif code == 1:
            v = r.u8()
        elif code == 2:
            v = r.i16()
        else:
            v = r.i32()
        out.append((idx, v))
        prev = idx
    return out


def decode_pov_entry(r):
    start = r.p
    e = dict(slot=r.u8(), gen=r.u16(), bits=r.u16())
    bits = e["bits"]
    if bits & 0x0001:
        e["origin"] = r.vec()
    if bits & 0x0002:
        e["viewofs"] = r.vec()
    if bits & 0x0004:
        e["vangle"] = r.vec()
    if bits & 0x0008:
        e["velocity"] = (r.i16(), r.i16(), r.i16())
    if bits & 0x0010:
        e["punchangle"] = r.vec()
    if bits & 0x0020:
        e["punchvector"] = r.vec()
    if bits & 0x0040:
        e["povflags"] = r.u16()
    if bits & 0x0080:
        e["damage"] = (r.u8(), r.u8(), r.vec())
    if bits & 0x0100:
        e["stats"] = decode_stats(r)
    if bits & 0x0200:
        e["viewent"] = r.u16()
    e["raw"] = bytes(r.b[start:r.p])
    return e


def decode_body(t, b):
    """b = payload after the 5-byte MVD header. Returns a dict (raises ParseError)."""
    r = Reader(b)
    d = {}
    if t == T_HDR:
        d.update(version_major=r.u8(), version_minor=r.u8(), flags=r.u16(), maxclients=r.u8(), reserved=r.u8(),
                 recorder_entnum=r.u16(), protocol=r.u32(), tick_interval=r.f32(), keyframe_interval=r.f32(),
                 start_time=r.f32(), num_stats=r.u16(), reserved2=r.u16())
        d.update(matchid=r.string(), map=r.string(), hostname=r.string(), engine=r.string(), date_utc=r.string())
    elif t == T_POV:
        d.update(tick=r.u32(), time=r.f32(), flags=r.u8(), count=r.u8())
        d["entries"] = [decode_pov_entry(r) for _ in range(d["count"])]
    elif t == T_ROSTER:
        d.update(tick=r.u32(), time=r.f32(), flags=r.u8(), count=r.u16())
        if d["count"] > 510:
            raise ParseError("roster count %d > 510" % d["count"])
        ents = []
        for _ in range(d["count"]):
            s = r.p
            e = dict(slot=r.u8(), event=r.u8(), gen=r.u16(), cflags=r.u8(), colors=r.u8(), team=r.f32(),
                     name=r.string())
            e["raw"] = bytes(b[s:r.p])
            ents.append(e)
        d["entries"] = ents
    elif t == T_PRIV:
        d.update(tick=r.u32(), time=r.f32(), slot=r.u8(), gen=r.u16(), channel=r.u8())
        d["data"] = r.raw(r.left())
    elif t == T_KEY:
        d.update(key_id=r.u32(), tick=r.u32(), time=r.f32(), part=r.u16(), kflags=r.u8())
        d["data"] = r.raw(r.left())
    elif t == T_IDX:
        d.update(first=r.u32(), count=r.u32(), flags=r.u8())
        if not 1 <= d["count"] <= 4000:
            raise ParseError("idx count %d outside 1..4000" % d["count"])
        d["entries"] = [dict(tick=r.u32(), time=r.f32(), offset=r.u64()) for _ in range(d["count"])]
    elif t == T_OWNERS:
        d.update(tick=r.u32(), time=r.f32(), flags=r.u8(), count=r.u16())
        if d["count"] > 13116:
            raise ParseError("owners count %d > 13116" % d["count"])
        d["entries"] = [dict(entnum=r.u16(), kind=r.u8(), owner=r.u16()) for _ in range(d["count"])]
    elif t == T_FOOTER:
        d.update(version_major=r.u8(), reserved=r.u16(), idx_offset=r.u64(), key_count=r.u32(), start_time=r.f32(),
                 end_time=r.f32(), magic=r.raw(4))
    d["_trailing"] = r.left()
    return d


# --- record container -----------------------------------------------------------------------------

class Record:
    __slots__ = ("offset", "length", "c2s", "angles", "payload", "kind", "type", "body", "error", "svc", "svcstop",
                 "time", "tick")

    def __init__(self, offset, length, c2s, angles, payload):
        self.offset, self.length, self.c2s, self.angles, self.payload = offset, length, c2s, angles, payload
        self.kind, self.type, self.body, self.error = "BASE", None, None, None
        self.svc, self.svcstop, self.time, self.tick = None, None, None, None

    @property
    def size(self):
        return 16 + self.length

    def raw(self):
        return struct.pack("<I3f", self.length | (C2S if self.c2s else 0), *self.angles) + bytes(self.payload)


def make_record(c2s, payload, angles=(0.0, 0.0, 0.0)):
    return struct.pack("<I3f", len(payload) | (C2S if c2s else 0), *angles) + payload


class Demo:
    def __init__(self, data):
        self.data = data
        self.records = []
        self.cdtrack = None
        self.tail = None          # description of why parsing stopped before EOF
        self.parse_errors = []
        self.hdr = None
        self.footer = None        # decoded footer if valid
        self.footer_problem = None
        self.protocol = 3504
        self._parse()

    def _parse(self):
        b = self.data
        nl = bytes(b[:33]).find(b"\n")
        if nl < 0 or nl >= 32:
            raise ParseError("no cdtrack line within 32 bytes")
        self.cdtrack = bytes(b[:nl]).decode("ascii", "replace")
        pos = nl + 1
        size = len(b)
        while pos < size:
            if size - pos < 16:
                self.tail = "%d trailing bytes (< 16) at @%d" % (size - pos, pos)
                break
            lf, a0, a1, a2 = struct.unpack_from("<I3f", b, pos)
            c2s = bool(lf & C2S)
            length = lf & 0x7FFFFFFF
            limit_ok = (length <= MAX_MVD) if c2s else (1 <= length <= MAX_SVC)
            if not limit_ok:
                self.tail = "record @%d length %d outside limits (%s)" % (pos, length, "mvd" if c2s else "base")
                break
            if size - pos - 16 < length:
                self.tail = "record @%d truncated (%d of %d payload bytes)" % (pos, size - pos - 16, length)
                break
            rec = Record(pos, length, c2s, (a0, a1, a2), memoryview(b)[pos + 16:pos + 16 + length])
            self._classify(rec)
            self.records.append(rec)
            pos += 16 + length
        self._check_footer()

    def _classify(self, rec):
        p = rec.payload
        if rec.c2s:
            if rec.length >= 5 and bytes(p[:4]) == MAGIC:
                rec.type = p[4]
                rec.kind = TYPE_NAMES.get(rec.type, "MVD%02X" % rec.type)
                if rec.type in TYPE_NAMES:
                    try:
                        rec.body = decode_body(rec.type, p[5:])
                        rec.tick = rec.body.get("tick")
                        rec.time = rec.body.get("time")
                        if rec.type == T_HDR and self.hdr is None:
                            self.hdr = rec.body
                            self.protocol = rec.body["protocol"]
                    except ParseError as e:
                        rec.error = str(e)
            else:
                rec.kind = "FOREIGN"
        else:
            rec.svc, rec.svcstop = walk_svc(p, self.protocol)
            if rec.svc and rec.svc[0][0] == SVC["time"]:
                rec.time = rec.svc[0][1]

    def _check_footer(self):
        b = self.data
        size = len(b)
        if size < FOOTER_SIZE:
            self.footer_problem = "file shorter than a footer"
            return
        lf = struct.unpack_from("<I", b, size - FOOTER_SIZE)[0]
        p = bytes(b[size - 32:size])
        if lf != 0x80000020 or p[:4] != MAGIC or p[4] != T_FOOTER or p[28:32] != FOOTER_MAGIC:
            self.footer_problem = "no valid footer at EOF"
            return
        f = decode_body(T_FOOTER, p[5:])
        if f["key_count"] == 0 and f["idx_offset"] == 0:
            self.footer = f
            return
        off = f["idx_offset"]
        if off >= size - FOOTER_SIZE:
            self.footer_problem = "footer idx_offset %d beyond the trailer" % off
            return
        rec = next((r for r in self.records if r.offset == off), None)
        if rec is None or rec.type != T_IDX or rec.body is None or rec.body.get("first") != 0:
            self.footer_problem = "footer idx_offset %d does not point at the first IDX record" % off
            return
        self.footer = f

    # --- derived views ---

    def mvd(self, t):
        return [r for r in self.records if r.type == t and r.body is not None]

    def key_runs(self):
        """list of keyframes found by scanning: dict(key_id, tick, time, offset, parts, bytes, complete, records)."""
        runs = []
        cur = None
        for r in self.records:
            if r.type == T_KEY and r.body is not None:
                k = r.body
                if cur is not None and k["key_id"] == cur["key_id"] and k["part"] == len(cur["records"]) and \
                        not cur["complete"]:
                    cur["records"].append(r)
                    cur["bytes"] += len(k["data"])
                    if k["kflags"] & 1:
                        cur["complete"] = True
                    continue
                if cur is not None:
                    runs.append(cur)
                cur = dict(key_id=k["key_id"], tick=k["tick"], time=k["time"], offset=r.offset, records=[r],
                           bytes=len(k["data"]), complete=bool(k["kflags"] & 1))
            elif cur is not None:
                runs.append(cur)
                cur = None
        if cur is not None:
            runs.append(cur)
        for run in runs:
            run["parts"] = len(run["records"])
        return runs

    def prescan_index(self):
        """index as a reader would build it from an unterminated file (00 8.3)."""
        return [(k["tick"], k["time"], k["offset"]) for k in self.key_runs()
                if k["complete"] and k["records"][0].body["part"] == 0]

    def groups(self):
        """split the post-join records into tick groups. Returns (join, groups, trailer)."""
        join, groups, trailer = [], [], []
        recs = self.records
        i = 0
        # join: everything up to and including the base record that holds svc_signonnum 3
        while i < len(recs):
            r = recs[i]
            join.append(r)
            i += 1
            if not r.c2s and r.svc and any(c == SVC["signonnum"] and v == 3 for c, v in r.svc):
                break
        cur = None
        pending = []   # base records seen before the DGRAM of the next group
        while i < len(recs):
            r = recs[i]
            i += 1
            if r.type in (T_IDX, T_FOOTER) or (not r.c2s and r.length == 1 and r.payload[0] == SVC["disconnect"]):
                trailer.append(r)
                trailer.extend(recs[i:])
                break
            if not r.c2s:
                if r.time is not None:       # DGRAM
                    if cur is not None:
                        groups.append(cur)
                    cur = dict(rel=pending, dgram=r, unrel=[], mvd=[], late=[])
                    pending = []
                elif cur is not None and not cur["mvd"]:
                    cur["unrel"].append(r)   # UNREL (or the next tick's REL; indistinguishable, both legal)
                else:
                    pending.append(r)
            else:
                if cur is None:
                    pending.append(r)
                else:
                    if pending:
                        cur["late"].extend(pending)   # base records between MVD records of one group
                        pending = []
                    cur["mvd"].append(r)
        if cur is not None:
            groups.append(cur)
        if pending:
            trailer[:0] = pending
        return join, groups, trailer


# --- POV state tracking ---------------------------------------------------------------------------

class PovTracker:
    def __init__(self):
        self.state = {}   # (slot, gen) -> dict

    def apply(self, e):
        key = (e["slot"], e["gen"])
        bits = e["bits"]
        if bits & POV_ENTRYFULL:
            st = dict(origin=(0.0,) * 3, viewofs=(0.0,) * 3, vangle=(0.0,) * 3, velocity=(0,) * 3,
                      punchangle=(0.0,) * 3, punchvector=(0.0,) * 3, povflags=0, viewent=0, stats=[0] * 256)
            self.state[key] = st
        else:
            st = self.state.get(key)
            if st is None:
                return None, 0
        changed = 0
        for name in ("origin", "viewofs", "vangle", "velocity", "punchangle", "punchvector", "povflags", "viewent"):
            if name in e:
                st[name] = e[name]
        if "stats" in e:
            for idx, v in e["stats"]:
                if st["stats"][idx] != v:
                    changed += 1
                st["stats"][idx] = v
        st["damage"] = e.get("damage")
        return st, changed


def povflags_str(f):
    s = [n for i, n in enumerate(POVFLAG_NAMES) if f & (1 << i)]
    return "|".join(s) if s else "-"


# --- output ---------------------------------------------------------------------------------------

class Out:
    def __init__(self, as_json):
        self.as_json = as_json

    def emit(self, text, **obj):
        if self.as_json:
            print(json.dumps(obj, sort_keys=True))
        else:
            print(text)


def flags_str(f):
    s = []
    if f & F_FULL:
        s.append("FULL")
    if f & F_CONT:
        s.append("CONT")
    return "|".join(s) if s else "-"


def in_range(t, rng):
    if rng is None or t is None:
        return True
    return rng[0] <= t <= rng[1]


def record_fields(r):
    d = dict(offset=r.offset, kind=r.kind, len=r.length)
    if r.error:
        d["error"] = r.error
    if r.kind == "BASE":
        if r.time is not None:
            d["time"] = round(r.time, 6)
        d["svc"] = [c for c, _ in r.svc] + ([r.svcstop] if r.svcstop not in (None,) else [])
        return d
    b = r.body
    if b is None:
        return d
    if r.type == T_HDR:
        d.update({k: v for k, v in b.items() if not k.startswith("_")})
    elif r.type in (T_POV, T_ROSTER, T_OWNERS):
        d.update(tick=b["tick"], time=round(b["time"], 6), flags=flags_str(b["flags"]), count=b["count"])
    elif r.type == T_PRIV:
        d.update(tick=b["tick"], time=round(b["time"], 6), slot=b["slot"], gen=b["gen"], ch=b["channel"],
                 dlen=len(b["data"]))
        if b["data"]:
            d["svc"] = b["data"][0]
    elif r.type == T_KEY:
        d.update(key_id=b["key_id"], tick=b["tick"], time=round(b["time"], 6), part=b["part"],
                 last=int(bool(b["kflags"] & 1)), dlen=len(b["data"]))
    elif r.type == T_IDX:
        d.update(first=b["first"], count=b["count"], last=b["flags"] & 1)
    elif r.type == T_FOOTER:
        d.update(idx_offset=b["idx_offset"], key_count=b["key_count"], start_time=b["start_time"],
                 end_time=b["end_time"])
    return d


def text_record(d):
    s = "@%d %s L=%d" % (d["offset"], d["kind"], d["len"])
    for k, v in d.items():
        if k in ("offset", "kind", "len"):
            continue
        if isinstance(v, list):
            v = ",".join(str(x) for x in v)
        if isinstance(v, float):
            v = "%.4f" % v
        s += " %s=%s" % (k, v)
    return s


def do_records(demo, out, rng):
    cur_time = None
    for r in demo.records:
        if r.time is not None:
            cur_time = r.time
        if not in_range(cur_time, rng):
            continue
        d = record_fields(r)
        out.emit(text_record(d), **d)


def do_summary(demo, out):
    h = demo.hdr
    if h is not None:
        hd = {k: v for k, v in h.items() if not k.startswith("_")}
        out.emit("HDR " + " ".join("%s=%s" % (k, v) for k, v in hd.items()), what="hdr", **hd)
    else:
        out.emit("HDR absent", what="hdr", absent=True)
    counts, totals, maxes = {}, {}, {}
    for r in demo.records:
        counts[r.kind] = counts.get(r.kind, 0) + 1
        totals[r.kind] = totals.get(r.kind, 0) + r.size
        maxes[r.kind] = max(maxes.get(r.kind, 0), r.length)
    for k in sorted(counts):
        out.emit("KIND %-8s records=%d bytes=%d maxpayload=%d" % (k, counts[k], totals[k], maxes[k]),
                 what="kind", kind=k, records=counts[k], bytes=totals[k], maxpayload=maxes[k])
    join, groups, trailer = demo.groups()
    times = [g["dgram"].time for g in groups]
    duration = (times[-1] - times[0]) if times else 0.0
    nbytes = len(demo.data)
    keys = demo.key_runs()
    kbytes = [k["bytes"] for k in keys]
    out.emit("TICKS %d duration=%.3f bytes/s=%.0f" % (len(groups), duration, nbytes / duration if duration > 0 else 0),
             what="ticks", ticks=len(groups), duration=duration)
    out.emit("KEYS %d mean=%.0f max=%d" % (len(keys), sum(kbytes) / len(kbytes) if kbytes else 0,
                                           max(kbytes) if kbytes else 0),
             what="keys", keys=len(keys), mean=sum(kbytes) / len(kbytes) if kbytes else 0,
             max=max(kbytes) if kbytes else 0)
    slots = {}
    for r in demo.mvd(T_ROSTER):
        for e in r.body["entries"]:
            if e["event"] == 2:
                continue
            k = (e["slot"], e["gen"])
            s = slots.setdefault(k, dict(slot=e["slot"], gen=e["gen"], bot=bool(e["cflags"] & 1), first=r.body["tick"],
                                         last=r.body["tick"], name=e["name"]))
            s["last"] = r.body["tick"]
            s["name"] = e["name"] or s["name"]
    for r in demo.mvd(T_POV):
        for e in r.body["entries"]:
            k = (e["slot"], e["gen"])
            s = slots.setdefault(k, dict(slot=e["slot"], gen=e["gen"], bot=bool(e.get("povflags", 0) & 8),
                                         first=r.body["tick"], last=r.body["tick"], name=""))
            s["first"] = min(s["first"], r.body["tick"])
            s["last"] = max(s["last"], r.body["tick"])
    for k in sorted(slots):
        s = slots[k]
        out.emit("SLOT entnum=%d gen=%d bot=%d first=%d last=%d name=%s" % (s["slot"] + 1, s["gen"], s["bot"],
                                                                         s["first"], s["last"], s["name"]),
                 what="slot", entnum=s["slot"] + 1, **s)
    if demo.footer is not None:
        out.emit("FOOTER valid key_count=%d" % demo.footer["key_count"], what="footer", valid=True,
                 key_count=demo.footer["key_count"])
    else:
        out.emit("FOOTER absent (%s)" % demo.footer_problem, what="footer", valid=False, problem=demo.footer_problem)
    if demo.tail:
        out.emit("TAIL %s" % demo.tail, what="tail", tail=demo.tail)
    ok = demo.hdr is not None and not demo.parse_errors
    out.emit("SUMMARY ok=%d records=%d ticks=%d keys=%d duration=%.3f bytes=%d" % (
        ok, len(demo.records), len(groups), len(keys), duration, nbytes),
        what="summary", ok=int(ok), records=len(demo.records), ticks=len(groups), keys=len(keys), duration=duration,
        bytes=nbytes)
    return ok


def do_pov(demo, out, entnum, rng):
    slot = entnum - 1
    tr = PovTracker()
    for r in demo.mvd(T_POV):
        for e in r.body["entries"]:
            st, changed = tr.apply(e)
            if e["slot"] != slot or st is None:
                continue
            if not in_range(r.body["time"], rng):
                continue
            d = dict(tick=r.body["tick"], time=round(r.body["time"], 6), gen=e["gen"], origin=st["origin"],
                     vangle=st["vangle"], vel=st["velocity"], flags=st["povflags"], health=st["stats"][0],
                     stats_changed=changed, viewent=st["viewent"], full=int(bool(e["bits"] & POV_ENTRYFULL)))
            if st["damage"]:
                d["damage"] = [st["damage"][0], st["damage"][1]]
            out.emit("%d %.4f gen=%d origin=%s vangle=%s vel=%s flags=%s health=%d stats_changed=%d%s" % (
                d["tick"], d["time"], d["gen"], fmt_vec(st["origin"]), fmt_vec(st["vangle"]),
                ",".join(str(v) for v in st["velocity"]), povflags_str(st["povflags"]), d["health"], changed,
                (" damage=%d,%d" % (st["damage"][0], st["damage"][1])) if st["damage"] else ""), **d)


def do_roster(demo, out, rng):
    for r in demo.mvd(T_ROSTER):
        if not in_range(r.body["time"], rng):
            continue
        for e in r.body["entries"]:
            d = dict(tick=r.body["tick"], time=round(r.body["time"], 6), flags=flags_str(r.body["flags"]),
                     entnum=e["slot"] + 1, event=ROSTER_EVENTS.get(e["event"], str(e["event"])), gen=e["gen"],
                     cflags=e["cflags"], colors=e["colors"], team=e["team"], name=e["name"])
            out.emit("%d %.4f %s entnum=%d gen=%d cflags=%d colors=%d team=%g name=%s" % (
                d["tick"], d["time"], d["event"], d["entnum"], d["gen"], d["cflags"], d["colors"], d["team"],
                d["name"]), **d)


def do_keys(demo, out):
    for k in demo.key_runs():
        d = dict(key_id=k["key_id"], tick=k["tick"], time=round(k["time"], 6), offset=k["offset"], parts=k["parts"],
                 bytes=k["bytes"], complete=int(k["complete"]))
        out.emit("key_id=%d tick=%d time=%.4f offset=%d parts=%d bytes=%d%s" % (
            d["key_id"], d["tick"], d["time"], d["offset"], d["parts"], d["bytes"],
            "" if k["complete"] else " INCOMPLETE"), **d)


# --- checks ---------------------------------------------------------------------------------------

RULES = ["hdr-first", "limits", "joinstate", "tick-order", "pov", "roster", "priv", "key", "owners", "trailer",
         "budget"]


class Checker:
    def __init__(self, demo, out, skip):
        self.demo, self.out, self.skip = demo, out, set(skip)
        self.fails = 0
        self.warns = 0
        self.unterminated = False

    def fail(self, rule, offset, detail):
        if rule in self.skip:
            return
        self.fails += 1
        self.out.emit("CHECK FAIL %s @%s: %s" % (rule, offset, detail), what="fail", rule=rule, offset=offset,
                      detail=detail)

    def warn(self, rule, offset, detail):
        if rule in self.skip:
            return
        self.warns += 1
        self.out.emit("CHECK WARN %s @%s: %s" % (rule, offset, detail), what="warn", rule=rule, offset=offset,
                      detail=detail)

    def run(self):
        d = self.demo
        for e in d.parse_errors:
            self.fail("limits", "-", e)
        if d.tail:
            self.warn("limits", "-", "playable data ends early: " + d.tail)
        for r in d.records:
            if r.error:
                self.fail(self.rule_for(r), r.offset, "%s record does not decode: %s" % (r.kind, r.error))
        self.hdr_first()
        self.limits()
        join, groups, trailer = d.groups()
        # unterminated (crashed or truncated) file: the last tick group may be cut anywhere,
        # readers ignore the partial tail (00 8.3), so it is not held to the per-tick rules
        self.unterminated = d.footer is None and not any(
            not r.c2s and r.length == 1 and r.payload[0] == SVC["disconnect"] for r in trailer)
        if self.unterminated and groups:
            self.warn("trailer", groups[-1]["dgram"].offset, "unterminated file: last tick group not checked")
            groups = groups[:-1]
        self.joinstate(join)
        self.tick_order(groups)
        self.pov(groups)
        self.roster(groups)
        self.priv(groups)
        self.key(groups)
        self.owners(groups)
        self.trailer(groups, trailer)
        self.budget(groups)
        if self.fails:
            self.out.emit("CHECK FAILED %d" % self.fails, what="result", ok=0, fails=self.fails, warns=self.warns)
        else:
            self.out.emit("CHECK OK records=%d ticks=%d keys=%d warnings=%d" % (
                len(d.records), len(groups), len(d.key_runs()), self.warns), what="result", ok=1,
                records=len(d.records), ticks=len(groups), warns=self.warns)
        return self.fails == 0

    @staticmethod
    def rule_for(r):
        return {T_HDR: "hdr-first", T_POV: "pov", T_ROSTER: "roster", T_PRIV: "priv", T_KEY: "key",
                T_IDX: "trailer", T_OWNERS: "owners", T_FOOTER: "trailer"}.get(r.type, "limits")

    # 1
    def hdr_first(self):
        d = self.demo
        if not d.records:
            self.fail("hdr-first", "-", "no records")
            return
        r = d.records[0]
        if r.type != T_HDR or r.body is None:
            self.fail("hdr-first", r.offset, "first record is %s, not an MVD HDR" % r.kind)
            return
        h = r.body
        if h["version_major"] != 1:
            self.fail("hdr-first", r.offset, "version_major %d" % h["version_major"])
        if not 1 <= h["maxclients"] <= 255:
            self.fail("hdr-first", r.offset, "maxclients %d" % h["maxclients"])
        if h["recorder_entnum"] <= h["maxclients"]:
            self.fail("hdr-first", r.offset, "recorder_entnum %d <= maxclients %d" % (h["recorder_entnum"],
                                                                                      h["maxclients"]))
        if h["num_stats"] != 256:
            self.warn("hdr-first", r.offset, "num_stats %d" % h["num_stats"])
        if d.cdtrack != "-1":
            self.warn("hdr-first", 0, "cdtrack line %r" % d.cdtrack)
        if sum(1 for x in d.records if x.type == T_HDR) != 1:
            self.fail("hdr-first", r.offset, "more than one HDR record")

    # 2
    def limits(self):
        for r in self.demo.records:
            if r.c2s:
                if r.kind == "FOREIGN":
                    self.warn("limits", r.offset, "foreign client-to-server record (no MVD1 magic), L=%d" % r.length)
                    continue
                if not 5 <= r.length <= MAX_MVD:
                    self.fail("limits", r.offset, "MVD L=%d outside 5..65600" % r.length)
                if any(a != 0.0 or f32bits(a) != 0 for a in r.angles):
                    self.fail("limits", r.offset, "MVD record angles not all 0.0: %s" % (r.angles,))
                if r.type not in TYPE_NAMES:
                    self.warn("limits", r.offset, "unknown MVD type 0x%02x" % r.type)
                if r.body is not None and r.body.get("_trailing") and r.type not in (T_HDR, T_PRIV, T_KEY):
                    self.fail("limits", r.offset, "%d undecoded bytes after the %s body" % (r.body["_trailing"],
                                                                                         r.kind))
            elif not 1 <= r.length <= MAX_SVC:
                self.fail("limits", r.offset, "base L=%d outside 1..65536" % r.length)

    # 3
    def joinstate(self, join):
        d = self.demo
        h = d.hdr
        if h is None:
            return
        recs = [r for r in join if not r.c2s]
        msgs = []
        dl_first = None
        csprogs_done = False
        for r in recs:
            if r.svc and r.svc[0][0] == SVC["stufftext"] and r.svc[0][1].startswith("\ncl_downloadbegin"):
                dl_first = r.offset if dl_first is None else dl_first
                if msgs:
                    self.fail("joinstate", r.offset, "csprogs download records after join-state messages")
            if r.svc and r.svc[0][0] == SVC["stufftext"] and r.svc[0][1].startswith("\ncl_downloadfinished"):
                csprogs_done = True
                continue
            if dl_first is not None and not csprogs_done:
                continue
            msgs.extend((r.offset, c, v) for c, v in r.svc)
            if r.svcstop not in (None,) and r.svcstop != -1:
                pass
        emb = bool(h["flags"] & HDR_CSPROGS)
        if emb and dl_first is None:
            self.fail("joinstate", "-", "HDR says CSPROGS_EMBEDDED but no csprogs download records")
        if not emb and dl_first is not None:
            self.fail("joinstate", dl_first, "csprogs download records without CSPROGS_EMBEDDED")
        if emb and dl_first is not None and not csprogs_done:
            self.fail("joinstate", dl_first, "csprogs download not finished")
        si = [m for m in msgs if m[1] == SVC["serverinfo"]]
        if len(si) != 1:
            self.fail("joinstate", "-", "%d svc_serverinfo before tick 0 (want 1)" % len(si))
        else:
            if si[0][2]["protocol"] != h["protocol"]:
                self.fail("joinstate", si[0][0], "serverinfo protocol %d != HDR %d" % (si[0][2]["protocol"],
                                                                                    h["protocol"]))
            if si[0][2]["maxclients"] != h["maxclients"]:
                self.fail("joinstate", si[0][0], "serverinfo maxclients %d != HDR %d" % (si[0][2]["maxclients"],
                                                                                      h["maxclients"]))
        sv = [m for m in msgs if m[1] == SVC["setview"]]
        if len(sv) != 1:
            self.fail("joinstate", "-", "%d svc_setview before tick 0 (want exactly 1)" % len(sv))
        elif sv[0][2] != h["recorder_entnum"]:
            self.fail("joinstate", sv[0][0], "svc_setview %d != R %d" % (sv[0][2], h["recorder_entnum"]))
        sig = [m[2] for m in msgs if m[1] == SVC["signonnum"]]
        if sig != [1, 2, 3]:
            self.fail("joinstate", "-", "signon sequence %s (want [1, 2, 3])" % sig)
        if si and sv and sig and msgs.index(si[0]) > msgs.index(sv[0]):
            self.fail("joinstate", sv[0][0], "svc_setview before svc_serverinfo")
        if not join or not any(not r.c2s and r.svc and any(c == SVC["signonnum"] and v == 3 for c, v in r.svc)
                               for r in join):
            self.fail("joinstate", "-", "no svc_signonnum 3 found")
        for r in join:
            if r.c2s and r.type != T_HDR:
                self.fail("joinstate", r.offset, "%s record inside the join state" % r.kind)

    # 4
    def tick_order(self, groups):
        last_time = None
        h = self.demo.hdr
        if h and groups and f32bits(groups[0]["dgram"].time) != f32bits(h["start_time"]):
            self.fail("tick-order", groups[0]["dgram"].offset, "tick 0 time %.6f != HDR start_time %.6f" % (
                groups[0]["dgram"].time, h["start_time"]))
        for n, g in enumerate(groups):
            dg = g["dgram"]
            if dg.svc[0][0] != SVC["time"]:
                self.fail("tick-order", dg.offset, "DGRAM does not start with svc_time")
            t = dg.time
            if last_time is not None and t < last_time:
                self.fail("tick-order", dg.offset, "svc_time %.6f < previous %.6f" % (t, last_time))
            last_time = t
            if g["late"]:
                self.fail("tick-order", g["late"][0].offset, "base record between MVD records of tick %d" % n)
            order = -1
            for r in g["mvd"]:
                if r.type not in GROUP_ORDER:
                    if r.type in TYPE_NAMES:
                        self.fail("tick-order", r.offset, "%s record inside tick group %d" % (r.kind, n))
                    continue
                if r.body is None:
                    continue
                o = GROUP_ORDER[r.type]
                if o < order:
                    self.fail("tick-order", r.offset, "%s after a later record kind in tick %d" % (r.kind, n))
                order = max(order, o)
                if r.body["tick"] != n:
                    self.fail("tick-order", r.offset, "%s tick %d in group %d" % (r.kind, r.body["tick"], n))
                if f32bits(r.body["time"]) != f32bits(t):
                    self.fail("tick-order", r.offset, "%s time %.6f != DGRAM time %.6f" % (r.kind, r.body["time"], t))

    # 5
    def pov(self, groups):
        known = set()
        hdr = self.demo.hdr
        for n, g in enumerate(groups):
            povs = [r for r in g["mvd"] if r.type == T_POV and r.body is not None]
            last_slot = -1
            for i, r in enumerate(povs):
                b = r.body
                cont = bool(b["flags"] & F_CONT)
                if cont and i == len(povs) - 1:
                    self.fail("pov", r.offset, "CONT set on the last POV record of tick %d" % n)
                if not cont and i != len(povs) - 1:
                    self.fail("pov", r.offset, "POV record without CONT followed by another POV record")
                if i > 0 and (b["flags"] & F_FULL) != (povs[0].body["flags"] & F_FULL):
                    self.fail("pov", r.offset, "FULL flag differs inside a CONT chain")
                for e in b["entries"]:
                    if e["slot"] <= last_slot:
                        self.fail("pov", r.offset, "slot %d not ascending (prev %d)" % (e["slot"], last_slot))
                    last_slot = e["slot"]
                    if hdr and e["slot"] >= hdr["maxclients"]:
                        self.fail("pov", r.offset, "slot %d >= maxclients" % e["slot"])
                    if e["bits"] & POV_RESERVED_BITS:
                        self.fail("pov", r.offset, "reserved fieldbits set: 0x%04x" % e["bits"])
                    key = (e["slot"], e["gen"])
                    full = bool(e["bits"] & POV_ENTRYFULL)
                    if full and (e["bits"] & POV_STATE_BITS) != POV_STATE_BITS:
                        self.fail("pov", r.offset, "ENTRYFULL entry for slot %d misses state fields (0x%04x)" % (
                            e["slot"], e["bits"]))
                    if (b["flags"] & F_FULL) and not full:
                        self.fail("pov", r.offset, "non-ENTRYFULL entry in a FULL record (slot %d)" % e["slot"])
                    if key not in known and not full:
                        self.fail("pov", r.offset, "first entry of slot %d gen %d is not ENTRYFULL" % key)
                    known.add(key)

    # 6
    def roster(self, groups):
        lastgen = {}
        active = {}
        keyticks = {k["tick"] for k in self.demo.key_runs()}
        for n, g in enumerate(groups):
            recs = [r for r in g["mvd"] if r.type == T_ROSTER and r.body is not None]
            full = bool(recs and recs[0].body["flags"] & F_FULL)
            if (n == 0 or n in keyticks) and not full:
                self.fail("roster", g["dgram"].offset, "tick %d (%s) has no FULL ROSTER" % (
                    n, "tick 0" if n == 0 else "keyframe"))
            listed = set()
            for i, r in enumerate(recs):
                b = r.body
                cont = bool(b["flags"] & F_CONT)
                if cont != (i < len(recs) - 1):
                    self.fail("roster", r.offset, "CONT chain not closed properly in tick %d" % n)
                ents = b["entries"]
                for j, e in enumerate(ents):
                    s = e["slot"]
                    if e["event"] not in ROSTER_EVENTS:
                        self.fail("roster", r.offset, "unknown event %d" % e["event"])
                    if e["event"] == 0 and not full:
                        self.fail("roster", r.offset, "STATE event outside a FULL record")
                    if e["event"] == 2:
                        if j == len(ents) - 1 and i < len(recs) - 1:
                            nxt = recs[i + 1].body["entries"]
                            if nxt and nxt[0]["slot"] == s and nxt[0]["event"] == 1:
                                self.fail("roster", r.offset, "DISCONNECT/CONNECT pair of slot %d split across CONT" % s)
                        active.pop(s, None)
                        continue
                    if e["event"] == 1 or (e["event"] == 0 and active.get(s) != e["gen"]):
                        prev = lastgen.get(s)
                        if e["gen"] == 0:
                            self.fail("roster", r.offset, "generation 0 for slot %d" % s)
                        elif prev is not None and e["event"] == 1 and not (0 < ((e["gen"] - prev) & 0xFFFF) < 0x8000):
                            self.fail("roster", r.offset, "CONNECT generation %d of slot %d not greater than %d" % (
                                e["gen"], s, prev))
                        lastgen[s] = e["gen"]
                    active[s] = e["gen"]
                    listed.add(s)
            if full:
                for s in list(active):
                    if s not in listed:
                        active.pop(s)

    # 7
    def priv(self, groups):
        prev_active = set()
        cur_active = {}
        tr_gen = {}
        for n, g in enumerate(groups):
            # roster state of this tick
            for r in g["mvd"]:
                if r.type == T_ROSTER and r.body is not None:
                    if r.body["flags"] & F_FULL and r is next(x for x in g["mvd"] if x.type == T_ROSTER):
                        cur_active = {}
                    for e in r.body["entries"]:
                        if e["event"] == 2:
                            cur_active.pop(e["slot"], None)
                        else:
                            cur_active[e["slot"]] = e["gen"]
            # POV entries also prove a slot was active
            for r in g["mvd"]:
                if r.type == T_POV and r.body is not None:
                    for e in r.body["entries"]:
                        tr_gen[(e["slot"], e["gen"])] = n
            now = set(cur_active.items())
            last = None
            per_slot = {}
            for r in g["mvd"]:
                if r.type != T_PRIV or r.body is None:
                    continue
                b = r.body
                if last is not None and b["slot"] < last:
                    self.fail("priv", r.offset, "PRIV slot %d after slot %d" % (b["slot"], last))
                last = b["slot"]
                per_slot.setdefault(b["slot"], []).append(b)
                if b["channel"] not in (0, 2):
                    self.fail("priv", r.offset, "channel %d" % b["channel"])
                if b["channel"] == 2 and b["data"]:
                    self.fail("priv", r.offset, "LOST record carries %d bytes" % len(b["data"]))
                if b["channel"] == 0 and not b["data"]:
                    self.fail("priv", r.offset, "empty channel 0 record")
                if len(b["data"]) > PRIV_MAX:
                    self.fail("priv", r.offset, "PRIV data %d > %d" % (len(b["data"]), PRIV_MAX))
                key = (b["slot"], b["gen"])
                if b["channel"] == 0 and key not in now and key not in prev_active and tr_gen.get(key) not in (n, n - 1):
                    self.fail("priv", r.offset, "PRIV for slot %d gen %d which was not active" % key)
            for s, lst in per_slot.items():
                if len(lst) > 2:
                    self.fail("priv", "-", "%d PRIV records for slot %d in tick %d" % (len(lst), s, n))
                if len(lst) == 2 and lst[0]["gen"] == lst[1]["gen"]:
                    self.fail("priv", "-", "two PRIV records for slot %d gen %d in tick %d" % (s, lst[0]["gen"], n))
            prev_active = now

    # 8
    def key(self, groups):
        d = self.demo
        runs = d.key_runs()
        hdr = d.hdr
        for k in runs:
            for j, r in enumerate(k["records"]):
                b = r.body
                if b["part"] != j:
                    self.fail("key", r.offset, "part %d at position %d" % (b["part"], j))
                if b["tick"] != k["tick"] or f32bits(b["time"]) != f32bits(k["time"]):
                    self.fail("key", r.offset, "tick/time differ inside keyframe %d" % k["key_id"])
                if not 1 <= len(b["data"]) <= MAX_SVC:
                    self.fail("key", r.offset, "KEY part svc length %d" % len(b["data"]))
                if (b["kflags"] & 1) and j != len(k["records"]) - 1:
                    self.fail("key", r.offset, "LAST before the end of the run")
            if not k["complete"]:
                if self.unterminated and k is runs[-1] and k["records"][-1] is d.records[-1]:
                    self.warn("key", k["offset"], "keyframe %d cut off at the end of an unterminated file" % k["key_id"])
                else:
                    self.fail("key", k["offset"], "keyframe %d has no LAST part" % k["key_id"])
            if k["records"][0].body["part"] != 0:
                self.fail("key", k["offset"], "keyframe %d does not start with part 0" % k["key_id"])
            data = b"".join(r.body["data"] for r in k["records"])
            setviews = []
            for r in k["records"]:
                msgs, _ = walk_svc(r.body["data"], d.protocol)
                setviews += [v for c, v in msgs if c == SVC["setview"]]
            if hdr and setviews.count(hdr["recorder_entnum"]) != 1:
                self.fail("key", k["offset"], "keyframe %d has %d svc_setview R (want 1)" % (k["key_id"],
                                                                                            setviews.count(hdr["recorder_entnum"])))
            del data
        ids = [k["key_id"] for k in runs]
        if ids != list(range(len(ids))):
            self.fail("key", runs[0]["offset"] if runs else "-", "key_ids %s not 0,1,2,..." % ids[:10])
        if groups and (not runs or runs[0]["tick"] != 0):
            self.fail("key", "-", "first KEY is not at tick 0")
        # KEY placement and FULL side records
        keyticks = {}
        for n, g in enumerate(groups):
            ks = [r for r in g["mvd"] if r.type == T_KEY and r.body is not None]
            if ks:
                keyticks[n] = g
                for t in (T_OWNERS, T_ROSTER, T_POV):
                    rs = [r for r in g["mvd"] if r.type == t and r.body is not None]
                    if not rs or not rs[0].body["flags"] & F_FULL:
                        self.fail("key", ks[0].offset, "keyframe tick %d has no FULL %s" % (n, TYPE_NAMES[t]))
        if hdr and len(runs) > 1:
            ki, ti = hdr["keyframe_interval"], hdr["tick_interval"]
            ticktimes = [g["dgram"].time for g in groups]
            for a, b in zip(runs, runs[1:]):
                gap = b["time"] - a["time"]
                if gap > ki + ti + 1e-3:
                    # the recorder writes a KEY on the first tick at or after it is due; an overloaded
                    # server's ticks can be further apart than tick_interval, so a long gap is only
                    # wrong when an earlier tick was already due
                    i = bisect.bisect_left(ticktimes, b["time"] - 1e-6)
                    prev = ticktimes[i - 1] if i > 0 else None
                    if prev is None or prev >= a["time"] + ki - 1e-4:
                        self.fail("key", b["offset"], "keyframe gap %.3f s > interval %.3f s + one tick "
                                  "(previous tick %s was already due)" % (gap, ki, "%.3f" % prev if prev is not None else "-"))
                elif gap < ki - ti - 1e-3:
                    self.warn("key", b["offset"], "keyframe gap %.3f s < interval %.3f s (forced keyframe?)" % (gap, ki))

    # 9
    def owners(self, groups):
        keyticks = {k["tick"] for k in self.demo.key_runs()}
        for n, g in enumerate(groups):
            recs = [r for r in g["mvd"] if r.type == T_OWNERS and r.body is not None]
            if (n == 0 or n in keyticks) and (not recs or not recs[0].body["flags"] & F_FULL):
                self.fail("owners", g["dgram"].offset, "tick %d has no FULL OWNERS" % n)
            for i, r in enumerate(recs):
                if bool(r.body["flags"] & F_CONT) != (i < len(recs) - 1):
                    self.fail("owners", r.offset, "CONT chain not closed properly in tick %d" % n)
                for e in r.body["entries"]:
                    if e["kind"] > 3:
                        self.fail("owners", r.offset, "kind %d" % e["kind"])

    # 10
    def trailer(self, groups, trailer):
        d = self.demo
        runs = d.key_runs()
        idx = [r for r in d.records if r.type == T_IDX]
        disc = [r for r in trailer if not r.c2s and r.length == 1 and r.payload[0] == SVC["disconnect"]]
        if d.footer is None:
            self.warn("trailer", "-", "trailer absent (%s): unterminated file" % d.footer_problem)
            if disc and idx:
                pass
        else:
            if not disc:
                self.fail("trailer", "-", "no svc_disconnect record before the trailer")
            elif idx and disc[0].offset > idx[0].offset:
                self.fail("trailer", disc[0].offset, "svc_disconnect after the first IDX")
            f = d.footer
            entries = []
            expect_first = 0
            for i, r in enumerate(idx):
                if r.body is None:
                    continue
                b = r.body
                if b["first"] != expect_first:
                    self.fail("trailer", r.offset, "IDX first %d, expected %d" % (b["first"], expect_first))
                expect_first = b["first"] + b["count"]
                if bool(b["flags"] & 1) != (i == len(idx) - 1):
                    self.fail("trailer", r.offset, "IDX LAST flag wrong")
                entries.extend(b["entries"])
            if len(entries) != f["key_count"]:
                self.fail("trailer", "-", "footer key_count %d != %d IDX entries" % (f["key_count"], len(entries)))
            if idx and f["idx_offset"] != idx[0].offset:
                self.fail("trailer", "-", "footer idx_offset %d != first IDX @%d" % (f["idx_offset"], idx[0].offset))
            byoff = {r.offset: r for r in d.records}
            for i, e in enumerate(entries):
                r = byoff.get(e["offset"])
                if r is None or r.type != T_KEY or r.body is None or r.body["part"] != 0:
                    self.fail("trailer", e["offset"], "IDX entry %d does not point at a KEY part 0" % i)
                    continue
                if r.body["tick"] != e["tick"] or f32bits(r.body["time"]) != f32bits(e["time"]):
                    self.fail("trailer", e["offset"], "IDX entry %d tick/time mismatch" % i)
                if r.body["key_id"] != i:
                    self.fail("trailer", e["offset"], "IDX entry %d points at key_id %d" % (i, r.body["key_id"]))
            if len(entries) != len(runs):
                self.fail("trailer", "-", "%d IDX entries but %d keyframes in the file" % (len(entries), len(runs)))
            if d.hdr and f32bits(f["start_time"]) != f32bits(d.hdr["start_time"]):
                self.fail("trailer", "-", "footer start_time %.6f != HDR %.6f" % (f["start_time"], d.hdr["start_time"]))
            if groups and f32bits(f["end_time"]) != f32bits(groups[-1]["dgram"].time):
                self.fail("trailer", "-", "footer end_time %.6f != last tick time %.6f" % (
                    f["end_time"], groups[-1]["dgram"].time))
            if not groups and f["key_count"]:
                self.fail("trailer", "-", "keyframes listed but no ticks")
        pre = d.prescan_index()
        complete = [(k["tick"], k["time"], k["offset"]) for k in runs if k["complete"]]
        if pre != complete:
            self.fail("trailer", "-", "prescan index differs from the KEY runs found")

    # 11
    def budget(self, groups):
        if not groups:
            return
        dur = groups[-1]["dgram"].time - groups[0]["dgram"].time
        size = len(self.demo.data)
        runs = self.demo.key_runs()
        kmax = max((k["bytes"] for k in runs), default=0)
        bps = size / dur if dur > 0 else 0
        if "budget" not in self.skip:
            self.out.emit("CHECK INFO budget: %.0f bytes/s (estimate 75-120 KB/s at 16 players), max KEY %d bytes "
                          "(estimate 60-150 KB)" % (bps, kmax), what="info", rule="budget", bytes_per_s=bps,
                          max_key=kmax)
        if bps > 200 * 1024:
            self.warn("budget", "-", "%.0f bytes/s above 200 KB/s" % bps)
        if kmax > 300 * 1024:
            self.warn("budget", "-", "max KEY %d bytes above 300 KB" % kmax)


# --- rewrite --------------------------------------------------------------------------------------

def body_header(t):
    return MAGIC + bytes([t])


def encode_chain(t, tick, time_, full, entries, n):
    """re-chunk entries (list of lists of raw bytes; inner lists stay together) into records of <= n entries."""
    out = []
    chunks = []
    cur = []
    for grp in entries:
        if cur and len(cur) + len(grp) > n:
            chunks.append(cur)
            cur = []
        cur = cur + grp
    if cur or not chunks:
        chunks.append(cur)
    for i, c in enumerate(chunks):
        flags = (F_FULL if full else 0) | (F_CONT if i < len(chunks) - 1 else 0)
        if t == T_POV:
            head = struct.pack("<IfBB", tick, time_, flags, len(c))
        else:
            head = struct.pack("<IfBH", tick, time_, flags, len(c))
        out.append(make_record(True, body_header(t) + head + b"".join(c)))
    return out


def rewrite(demo, args):
    rng = random.Random(0x4D564431)
    out = []        # list of (raw bytes, info) where info = ('KEY0', tick, time) for KEY part 0
    recs = demo.records
    data = demo.data
    trailer_start = None
    for r in recs:
        if r.type == T_IDX or (r.type == T_FOOTER and trailer_start is None):
            trailer_start = r
            break
    header = bytes(data[:recs[0].offset]) if recs else bytes(data)
    i = 0
    injected_foreign = False
    disc_kept = False
    while i < len(recs):
        r = recs[i]
        if trailer_start is not None and r is trailer_start:
            break
        if args.split_cont and r.type in (T_POV, T_ROSTER, T_OWNERS) and r.body is not None:
            chain = [r]
            while chain[-1].body["flags"] & F_CONT and i + len(chain) < len(recs):
                nxt = recs[i + len(chain)]
                if nxt.type != r.type or nxt.body is None or nxt.body["tick"] != r.body["tick"]:
                    break
                chain.append(nxt)
            groups = []
            if r.type == T_POV:
                for c in chain:
                    groups += [[e["raw"]] for e in c.body["entries"]]
            elif r.type == T_ROSTER:
                ents = [e for c in chain for e in c.body["entries"]]
                j = 0
                while j < len(ents):
                    if ents[j]["event"] == 2 and j + 1 < len(ents) and ents[j + 1]["slot"] == ents[j]["slot"] and \
                            ents[j + 1]["event"] == 1:
                        groups.append([ents[j]["raw"], ents[j + 1]["raw"]])
                        j += 2
                    else:
                        groups.append([ents[j]["raw"]])
                        j += 1
            else:
                for c in chain:
                    groups += [[struct.pack("<HBH", e["entnum"], e["kind"], e["owner"])] for e in c.body["entries"]]
            for raw in encode_chain(r.type, r.body["tick"], r.body["time"], bool(r.body["flags"] & F_FULL), groups,
                                    args.split_cont):
                out.append((raw, None))
            i += len(chain)
            continue
        info = None
        if r.type == T_KEY and r.body is not None and r.body["part"] == 0:
            info = ("KEY0", r.body["tick"], r.body["time"])
        out.append((r.raw(), info))
        if not r.c2s and r.length == 1 and r.payload[0] == SVC["disconnect"]:
            disc_kept = True
        if args.inject_unknown and not r.c2s and r.time is not None:
            out.append((make_record(True, body_header(0x55) + bytes(rng.getrandbits(8) for _ in range(8))), None))
            if not injected_foreign:
                injected_foreign = True
                out.append((make_record(True, b"FOREIGN-c2s-record"), None))
        i += 1
    # trailer
    tail_recs = recs[i:]
    for r in tail_recs:
        if not disc_kept and not r.c2s and r.length == 1 and r.payload[0] == SVC["disconnect"]:
            out.append((r.raw(), None))
            disc_kept = True
    had_trailer = demo.footer is not None
    blob = bytearray(header)
    keyoffs = []
    for raw, info in out:
        if info:
            keyoffs.append((info[1], info[2], len(blob)))
        blob += raw
    if had_trailer and not args.drop_trailer:
        if not disc_kept:
            blob += make_record(False, bytes([SVC["disconnect"]]))
        idx_offset = len(blob) if keyoffs else 0
        for first in range(0, len(keyoffs), 4000):
            chunk = keyoffs[first:first + 4000]
            last = 1 if first + len(chunk) >= len(keyoffs) else 0
            body = body_header(T_IDX) + struct.pack("<IIB", first, len(chunk), last)
            body += b"".join(struct.pack("<IfQ", t, tm, o) for t, tm, o in chunk)
            blob += make_record(True, body)
        f = demo.footer
        end_time = f["end_time"]
        body = body_header(T_FOOTER) + struct.pack("<BHQIff", 1, 0, idx_offset, len(keyoffs), f["start_time"],
                                                   end_time) + FOOTER_MAGIC
        blob += make_record(True, body)
        if args.corrupt_footer:
            blob[-1] ^= 0xFF
    elif args.corrupt_footer and not had_trailer:
        raise ParseError("--corrupt-footer: input has no valid footer")
    if args.truncate_at is not None:
        blob = blob[:args.truncate_at]
    with open(args.rewrite, "wb") as fh:
        fh.write(blob)
    print("REWRITE wrote %s (%d bytes, %d keyframes indexed)" % (args.rewrite, len(blob), len(keyoffs)))


# --- main -----------------------------------------------------------------------------------------

def main(argv=None):
    if hasattr(signal, "SIGPIPE"):
        signal.signal(signal.SIGPIPE, signal.SIG_DFL)   # "| head" ends quietly
    ap = argparse.ArgumentParser(description="DarkPlaces multiview demo (MVD1) dump/check/rewrite tool")
    ap.add_argument("file")
    ap.add_argument("--summary", action="store_true")
    ap.add_argument("--records", action="store_true")
    ap.add_argument("--pov", type=int, metavar="ENTNUM")
    ap.add_argument("--roster", action="store_true")
    ap.add_argument("--keys", action="store_true")
    ap.add_argument("--check", action="store_true")
    ap.add_argument("--skip", default="", help="comma list of --check rules to skip (%s)" % ",".join(RULES))
    ap.add_argument("--range", metavar="T0:T1")
    ap.add_argument("--json", action="store_true")
    ap.add_argument("--rewrite", metavar="OUT")
    ap.add_argument("--split-cont", type=int, metavar="N")
    ap.add_argument("--drop-trailer", action="store_true")
    ap.add_argument("--truncate-at", type=int, metavar="OFFSET")
    ap.add_argument("--inject-unknown", action="store_true")
    ap.add_argument("--corrupt-footer", action="store_true")
    try:
        args = ap.parse_args(argv)
    except SystemExit as e:
        return 2 if e.code else 0
    rw_opts = args.split_cont is not None or args.drop_trailer or args.truncate_at is not None or \
        args.inject_unknown or args.corrupt_footer
    if rw_opts and not args.rewrite:
        print("rewrite options need --rewrite OUT", file=sys.stderr)
        return 2
    if args.split_cont is not None and args.split_cont < 1:
        print("--split-cont needs N >= 1", file=sys.stderr)
        return 2
    skip = [s for s in args.skip.split(",") if s]
    bad = [s for s in skip if s not in RULES]
    if bad:
        print("unknown rule(s): %s" % ",".join(bad), file=sys.stderr)
        return 2
    rng = None
    if args.range:
        try:
            a, b = args.range.split(":")
            rng = (float(a) if a else float("-inf"), float(b) if b else float("inf"))
        except ValueError:
            print("--range wants T0:T1", file=sys.stderr)
            return 2
    try:
        with open(args.file, "rb") as fh:
            data = fh.read()
    except OSError as e:
        print("cannot read %s: %s" % (args.file, e), file=sys.stderr)
        return 1
    try:
        demo = Demo(data)
    except ParseError as e:
        print("PARSE ERROR %s" % e)
        return 1
    if args.rewrite:
        try:
            rewrite(demo, args)
        except (ParseError, OSError) as e:
            print("REWRITE ERROR %s" % e)
            return 1
        return 0
    out = Out(args.json)
    ok = True
    any_mode = args.records or args.pov is not None or args.roster or args.keys or args.check or args.summary
    if args.records:
        do_records(demo, out, rng)
    if args.pov is not None:
        do_pov(demo, out, args.pov, rng)
    if args.roster:
        do_roster(demo, out, rng)
    if args.keys:
        do_keys(demo, out)
    if args.summary or not any_mode:
        ok = do_summary(demo, out) and ok
    if args.check:
        ok = Checker(demo, out, skip).run() and ok
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
