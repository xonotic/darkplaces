# 00 - Multiview demo file format (MVD1), normative

Status: version 1.0 of the format. This file is the single source of truth for the bytes on disk. The
writer (`sv_mvdemo.c`) and every reader must agree with it; `design.md` explains how the writer works.
Where the code and this file disagree, this file wins.

Code is referred to by file and function name. Paths prefixed `QC:` are in the Xonotic game code
(`xonotic-data.pk3dir/qcsrc`), not in this repository.

---

## 1. Design constraints (why the format looks like this)

1. **Container = stock DarkPlaces `.dem`.** An unpatched engine must play the file as an ordinary
   demo: `CL_PlayDemo` (`cl_demo.c`) parses the cd track line, then `CL_ReadDemoMessage` reads records
   `[int32 len][3 x float angles][payload]`. A multiview file therefore *is* a demo; everything new is
   hidden in records that the stock reader already ignores.
2. **Stock engines skip records with bit 31 set** (`DEMOMSG_CLIENT_TO_SERVER`, `quakedef.h`): in
   `CL_ReadDemoMessage` they `FS_Seek(12 + len, SEEK_CUR)` and `continue`, without a size check and
   without consuming pacing time. Such records exist since per-client server demos
   (`sv_autodemo_perclient 2` and higher write the client's packets with this bit). All multiview data therefore
   lives in such records ("MVD records"). Because the stock reader consumes no time for them, they can be
   placed anywhere without disturbing playback speed.
3. **Stock engines reject server-to-client records larger than `cl_message.maxsize`** = `NET_MAXMESSAGE`
   = 65536 (`qdefs.h`): `CL_ReadDemoMessage` disconnects with `Demo message (...) > cl_message.maxsize`.
   Every non-MVD record is at most 65536 payload bytes. MVD records are not checked by stock engines,
   but this format still caps them (65600) so a reader can use a fixed buffer.
4. **Stock engines `Host_Error` on unknown svc numbers** (`CL_ParseServerMessage`, "Illegible server
   message"). The base stream therefore contains only svc messages the stock DP7 parser knows. No new svc
   numbers are introduced; all new data is in MVD records.
5. **Records carry no timestamp.** Pacing comes from `svc_time` inside the base stream. MVD records carry
   their own `tick` and `time` so they can be matched to the base stream and indexed.
6. **A file cut at any point must stay playable** (crash, `kill -9`, full disk). There is no header
   that must be patched at the end; the index is a trailer, and readers can rebuild it by scanning
   (section 8.3).

---

## 2. Conventions

| Item | Rule |
|---|---|
| Byte order | Little-endian for every multi-byte integer and float. |
| `u8 u16 u32 u64` | Unsigned integers of 1/2/4/8 bytes. |
| `i16 i32` | Two's-complement signed integers. |
| `f32` | IEEE-754 binary32, LE (same as `MSG_WriteFloat`). |
| `string` | Bytes up to and including a terminating `0x00` (same as `MSG_WriteString`). DP colour codes and UTF-8 are stored verbatim. Player names are at most `MAX_SCOREBOARDNAME-1` (127) bytes, the size of `client_t.name`. |
| `svc bytes` | A sequence of complete svc messages, exactly as `CL_ParseServerMessage` would receive them from the network for protocol `HDR.protocol` (DP7 for Xonotic). |
| `slot` | 0-based client slot (`svs.clients` index). Entity number of a slot = `slot + 1`. Range 0..254. |
| `tick` | u32 counter of recorded server frames, 0 for the first recorded frame of the file, +1 per recorded frame. Never wraps in practice (2^32 ticks at 64 Hz = 2.1 years). |
| `time` | f32 holding `(float)sv.time` of the tick. Bit-identical to the `svc_time` value of the same tick's DGRAM record. |
| offsets | u64 absolute byte offset from the start of the file, pointing at the **first byte of a record's length field**. |

The writer builds bodies with the stock `MSG_Write*` helpers on a `sizebuf_t`; the encodings above are
what those helpers produce (`MSG_WriteLong` = i32 LE, `MSG_WriteFloat` = f32 LE, and so on).

---

## 3. File layout

```
"-1\n"                                    ASCII cd track line (3 bytes), as SV_StartDemoRecording writes it
REC  HDR                                   MVD record, must be the first record
REC* csprogs download records              base (s2c) records, only if HDR.flags & CSPROGS_EMBEDDED (6.1)
REC+ join-state records                    base records: serverinfo .. signonnum 3 (6.2)
TICK*                                      one group per recorded server frame (6.3)
REC  svc_disconnect                        base record: payload = 1 byte 0x02 (svc_disconnect)
REC* IDX                                   MVD records, trailer index (5.6); none if no keyframe was written
REC  FOOTER                                MVD record, fixed 48 bytes total, last bytes of the file (5.8)
```

A file whose last 48 bytes are not a valid FOOTER is **unterminated** (crash, `kill -9`, full disk, write
error). Readers must still play it (section 8.3).

How much a cut can lose: the writer buffers records in memory and only ever holds whole records. It
writes the buffer out when it holds 64 KiB or after 1 s of real time, and at the stop. A periodic write
stops after the **last base record** in the buffer; MVD records after it wait for the next write. So a
file cut by a crash ends with a complete base record, or with a partial record written by the OS in the
middle of a write. It loses at most about one second of data, or one tick group if that is larger (a
keyframe tick can be a few hundred KB).

Why periodic writes end after a base record: when the stock reader hits the end of the file while
reading a record length, it keeps the previous length. If that previous record was a bit-31 record, it
skips "the same record" past the end of the file again and again and never stops. Ending on a base
record makes the stock reader fail the payload read and disconnect normally.

### 3.1 Record framing (unchanged DP framing)

```
offset size  field
0      4     i32 len_and_flag     bit 31 = DEMOMSG_CLIENT_TO_SERVER, bits 0..30 = payload length L
4      12    f32 angles[3]        base records: v_angle of the recorder entity R (0 0 0 unless QC turns R)
                                  MVD records: 0.0 0.0 0.0 (writer must write zeros, reader must ignore)
16     L     payload
```
Total record size = 16 + L.

| Record kind | bit 31 | L limit | Payload |
|---|---|---|---|
| base (s2c) | 0 | 1 ..= 65536 (`MVD_MAX_SVC`) | svc bytes |
| MVD | 1 | 5 ..= 65600 (`MVD_MAX_RECORD_PAYLOAD` = `NET_MAXMESSAGE + 64`) | `"MVD1"` + u8 type + body |

A bit-31 record whose payload does not start with the 4 bytes `4D 56 44 31` ("MVD1") is a foreign
client-to-server record (e.g. an `sv_autodemo_perclient 2` dump). Readers skip it. Writers never emit one.

The writer refuses to emit a record outside these limits (`MVD_WriteRecord` prints an internal error and
writes nothing), so a conforming file never contains one.

---

## 4. MVD record header

```
offset size  field
0      4     u8[4] magic = "MVD1"   (0x4D 0x56 0x44 0x31)
4      1     u8    type
5      ...   body (type specific)
```

| type | name | where | count |
|---|---|---|---|
| 0x01 | HDR | first record | exactly 1 |
| 0x02 | POV | tick groups | 0..n per tick (several only as a CONT chain) |
| 0x03 | ROSTER | tick groups | 0..n per tick (several only as a CONT chain) |
| 0x04 | PRIV | tick groups | 0..n per tick (at most 1 per (slot, generation); see 5.4) |
| 0x05 | KEY | tick groups (keyframe ticks only) | 1..n per keyframe |
| 0x06 | IDX | trailer | 0..n |
| 0x07 | OWNERS | tick groups | 0..n per tick (several only as a CONT chain) |
| 0x7F | FOOTER | last record | exactly 1 in a terminated file |
| 0x08..0x7E | reserved for future minor versions | | |
| 0x80..0xFF | reserved for local experiments, never in released files | | |

Readers **must skip** MVD records with an unknown type (by their length, as stock engines do). This is
what lets a minor version add record types (section 9).

---

## 5. Record bodies

Sizes are in bytes. "body" offsets start after the 5-byte MVD header. Field offsets in the record
payload = body offset + 5.

### 5.1 HDR (0x01)

Written by `MVD_WriteHeader`.

| off | size | field | value / meaning |
|---|---|---|---|
| 0 | 1 | u8 version_major | 1. Readers must not use the multiview data if != 1; they may still play the base stream as an ordinary demo. |
| 1 | 1 | u8 version_minor | 0. Readers accept any minor (section 9). |
| 2 | 2 | u16 flags | bit0 `CSPROGS_EMBEDDED` (the csprogs download follows, 6.1); bit1 `OMNISCIENT` (the *effective* omniscient mode was on at the start, see `design.md`); other bits 0 |
| 4 | 1 | u8 maxclients | `svs.maxclients` at the start, 1..255. Slots 0..maxclients-1 may appear. |
| 5 | 1 | u8 reserved | 0 |
| 6 | 2 | u16 recorder_entnum | R, the edict number of the recorder entity. Always > maxclients. Equals the entity of the join-state `svc_setview`. |
| 8 | 4 | u32 protocol | `Protocol_NumberForEnum(sv.protocol)` (3504 = DP7). The writer only records DP5..DP8. |
| 12 | 4 | f32 tick_interval | `sys_ticrate * sv_mvdemo_framedivisor` at the start: the nominal seconds between recorded ticks. The real spacing comes from `time`. |
| 16 | 4 | f32 keyframe_interval | `sv_mvdemo_keyframe_interval` at the start, clamped to 1..60 seconds. |
| 20 | 4 | f32 start_time | `sv.time` of tick 0 (the HDR is written in the same server frame as tick 0). |
| 24 | 2 | u16 num_stats | `MAX_CL_STATS` = 256. |
| 26 | 2 | u16 reserved | 0 |
| 28 | var | string matchid | the match id (the console argument of `mvdemo_start`, QC `mvdemo_command("setmatchid", ...)`, or 8 hex digits made from the clock); also part of the file name. Xonotic sets it to the match id it reports to XonStat. |
| | var | string map | `sv.worldbasename` |
| | var | string hostname | `hostname` cvar |
| | var | string engine | `engineversion` |
| | var | string date_utc | `YYYY-MM-DDTHH:MM:SSZ` at the start |

Minor versions may append fields after `date_utc`. Readers ignore trailing bytes.

A reader should refuse the multiview data (and play the file as an ordinary demo) if the HDR is shorter
than its fixed part, `version_major != 1`, `num_stats > 256`, `maxclients` is not 1..255, or
`recorder_entnum` is not in `maxclients+1 .. 32767`.

### 5.2 POV (0x02): per-slot point of view, delta coded

Written by `MVD_WritePOV`, from the state captured by `SV_MVDemo_CapturePOV`. Record body:

| off | size | field |
|---|---|---|
| 0 | 4 | u32 tick |
| 4 | 4 | f32 time |
| 8 | 1 | u8 flags: bit0 `FULL`, bit1 `CONT` |
| 9 | 1 | u8 count (0..255) |
| 10 | var | `count` entries, strictly ascending `slot` across all POV records of one tick |

- `FULL`: every entry in this record has `ENTRYFULL`, and the union of all POV records of this tick lists
  **every** slot that has a POV (section 7.2). Slots not listed are "no POV". Emitted on tick 0 and on
  every keyframe tick, also when no slot has a POV (then one record with count 0).
- `CONT`: another POV record with the same `tick` follows (in the same tick group). Used when the entries
  do not fit in one record (65600-byte limit, or 255 entries). The writer splits only between
  entries.
- A non-FULL tick with no changed slot emits **no** POV record.

Entry:

| size | field |
|---|---|
| 1 | u8 slot |
| 2 | u16 generation (section 7.1) |
| 2 | u16 fieldbits |
| var | fields present, in ascending bit order |

| bit | mask | field | encoding | size | kind |
|---|---|---|---|---|---|
| 0 | 0x0001 | ORIGIN | 3 x f32, edict `origin` | 12 | state |
| 1 | 0x0002 | VIEWOFS | 3 x f32, edict `view_ofs` | 12 | state |
| 2 | 0x0004 | VANGLE | 3 x f32, degrees: the angles the player's own client is told to look at. `angles` if the edict's `fixangle` was set at capture; else the pending `svc_setangle` angles if client physics already moved a fixangle into the client (`client_t.fixangle_angles`); else `v_angle` | 12 | state |
| 3 | 0x0008 | VELOCITY | 3 x i16, `velocity` rounded to nearest, clamped to -32768..32767 (NaN -> 0) | 6 | state |
| 4 | 0x0010 | PUNCHANGLE | 3 x f32, edict `punchangle` | 12 | state |
| 5 | 0x0020 | PUNCHVECTOR | 3 x f32, edict `punchvector` | 12 | state |
| 6 | 0x0040 | POVFLAGS | u16: bit0 ONGROUND (`flags & FL_ONGROUND`), bit1 INWATER (`waterlevel >= 2`), bit2 SNAP (one of the two fixangle cases of VANGLE happened since the last written entry: do not interpolate the view into this tick), bit3 BOT (no netconnection), bit4 BEGUN (`client->begun`); bits 5..15 are 0 | 2 | state |
| 7 | 0x0080 | DAMAGE | u8 dmg_save, u8 dmg_take, 3 x f32 inflictor centre (see below) | 14 | event |
| 8 | 0x0100 | STATS | stats block (5.2.1) | var | state |
| 9 | 0x0200 | VIEWENT | u16 view entity: `client->clientcamera` (validated by `SV_UpdateToReliableMessages`); equals slot+1 unless QC set `.clientcamera` | 2 | state |
| 10..14 | 0x7C00 | | reserved, must be 0 | | |
| 15 | 0x8000 | ENTRYFULL | flag only. All state fields (bits 0..6, 8, 9) are present; the stats block lists every non-zero stat, and every stat not listed is 0. | 0 | |

DAMAGE: `dmg_save` and `dmg_take` are the sums of the *increases* of the edict fields `dmg_save` /
`dmg_take` seen since the last written entry of that slot, each clamped to 0..255. Each increase is counted
once, also when the engine did not send (and clear) the fields in that frame, for example for a
rate-limited client or a bot. The centre is `origin + 0.5 * (mins + maxs)` of the edict in `dmg_inflictor`
at the latest increase, the same formula the engine uses for `svc_damage`. DAMAGE may also appear in an
ENTRYFULL entry.

Semantics:
- A **state** field that is absent keeps its last value for this `(slot, generation)`.
- An **event** field that is absent means "no event in this tick". SNAP, although stored in the state
  field POVFLAGS, is per tick: a reader clears it when POVFLAGS is absent.
- The first entry of a `(slot, generation)` in a file, and every entry in a `FULL` record, has `ENTRYFULL`.
  The writer also uses ENTRYFULL in a non-FULL record when a slot gets a POV again or gets a new occupant.
  A reader that sees a non-full entry for a `(slot, generation)` it has no state for ignores the entry
  (this can only happen after seeking into the middle of a KEY-less region, which a correct reader never
  does).
- Change detection for f32 fields is bitwise (`memcmp`), so `-0.0` vs `0.0` counts as a change.
- For interpolation, an omitted entry in a tick where other slots are present means "unchanged at this
  tick".
- A reader that finds a reserved fieldbit set cannot know the field sizes and must stop decoding the
  record there (entries before it stay valid). New fields need a new major version.

Maximum entry size: 5 + (12+12+12+6+12+12+2+14) + (2 + 256 x 6) + 2 = 5 + 82 + 1538 + 2 = 1627 bytes
(the 6-byte stat entry is an upper bound: explicit index + i32). 255 full entries = 414,885 bytes, so a
FULL tick with many slots always needs a `CONT` chain (at least 40 entries of maximal size fit one
record).

#### 5.2.1 Stats block

Written by `MVD_WriteStatsBlock`.

```
u16 n                       number of entries, 0..256
n x entry, strictly ascending stat index:
   u8  h
       h & 3   size code: 0 = value is 0, no value bytes
                          1 = u8  value (zero-extended)
                          2 = i16 value (sign-extended)
                          3 = i32 value
       h >> 2  g: 0..62 -> index = prev + 1 + g
                  63    -> an explicit u8 index follows (must be > prev)
   [u8 index]               only if g == 63
   [value bytes]            0/1/2/4 bytes per size code
prev starts at -1 for each block.
```
- The value **replaces** `stats[index]` (absolute value, not an arithmetic delta).
- A non-full entry lists exactly the stats whose value changed; an ENTRYFULL entry lists every non-zero
  stat.
- The writer chooses the smallest code: `v == 0` -> 0; `1 <= v <= 255` -> 1; `-32768 <= v <= 32767` -> 2;
  else 3. Float stats are stored as their int32 bit pattern (as `VM_SV_UpdateCustomStats` produces them)
  and almost always use code 3.
- The stat array is exactly what the engine would have sent to that slot's own client: the engine part
  computed by `SV_ComputeClientdata` (the side-effect-free half of `SV_WriteClientdataToMessage`, see
  `design.md`) followed by `VM_SV_UpdateCustomStats`. `STAT_WEAPON` is the model index of `weaponmodel`
  (0 if that model is not precached; the recorder never precaches).

### 5.3 ROSTER (0x03): slot occupancy

Written by `MVD_WriteRoster`.

| off | size | field |
|---|---|---|
| 0 | 4 | u32 tick |
| 4 | 4 | f32 time |
| 8 | 1 | u8 flags: bit0 `FULL` (the union of all ROSTER records of this tick lists every occupied slot; unlisted slots are empty), bit1 `CONT` (another ROSTER record with the same tick follows) |
| 9 | 2 | u16 count (0..510) |
| 11 | var | entries, ascending slot |

`count` is u16 and `CONT` exists because a non-FULL tick may carry two entries per slot (see below):
255 x 2 entries x up to 138 bytes = 70,380 bytes, which exceeds the 65,600-byte record limit. The writer
splits only between entries, never between the DISCONNECT/CONNECT pair of one slot.

Entry:

| size | field |
|---|---|
| 1 | u8 slot |
| 1 | u8 event: 0 STATE (only in FULL), 1 CONNECT (new generation), 2 DISCONNECT, 3 CHANGE (name/colors/team/cflags changed) |
| 2 | u16 generation (for DISCONNECT: the generation that left) |
| 1 | u8 cflags: bit0 BOT (no netconnection), bit1 BEGUN, bit2 OBSERVER (`frags == -666`, the Nexuiz-derived spectator marker that the engine also uses for `sv_cullentities_trace_spectators`) |
| 1 | u8 colors (`client->colors`) |
| 4 | f32 team (edict `team` field, raw) |
| var | string name (`client->name`; "" for DISCONNECT) |

A DISCONNECT entry has cflags 0, colors 0, team 0.0 and an empty name.

Emitted when any listed property of any slot changed since the last ROSTER, and FULL on tick 0 and every
keyframe tick (also when no slot is occupied: one record with count 0). A disconnect followed by a connect
in the same tick yields two entries for the slot (DISCONNECT old gen, then CONNECT new gen); this is the
only case where a slot appears twice, and the "ascending slot" rule is relaxed for it. In a FULL record a
STATE entry whose generation differs from what the reader knows is a disconnect of the old occupant plus a
connect.

ROSTER duplicates information already in the base stream (`svc_updatename/colors/frags`) but adds the
generation, the bot flag and `team`, and is the reader's authority for slot lifetime.

### 5.4 PRIV (0x04): private svc bytes for one slot

Written by `MVD_WritePriv`.

| off | size | field |
|---|---|---|
| 0 | 4 | u32 tick |
| 4 | 4 | f32 time |
| 8 | 1 | u8 slot |
| 9 | 2 | u16 generation (occupant the bytes were addressed to) |
| 11 | 1 | u8 channel: 0 RELIABLE, 1 UNRELIABLE (reserved, not emitted by v1.0 writers), 2 LOST (bytes for this slot and tick exceeded `MVD_PRIV_MAX` and were dropped; no svc bytes follow) |
| 12 | var | svc bytes (channel 0/1), length = L - 17, at most `MVD_PRIV_MAX` = 65472 |

Content of channel 0: the concatenation, in program order within the frame, of every byte the server
addressed to that one client outside the broadcast buffers, subject to the QC tee mode
(`sv_mvdemo_tee`, see `design.md`):
- QC `WriteByte/Char/Short/Long/Angle/Coord/String/UnterminatedString/Entity/Picture(MSG_ONE, ...)`
  with `msg_entity` = that slot's edict (teed in `WriteDest` and the `VM_SV_Write*` builtins of
  `svvm_cmds.c`), including Xonotic `soundto`, `SVC_SETVIEW` and `TE_CSQC_*` messages. For a **bot**
  slot, tee mode 0 does not copy MSG_ONE bytes here, because the engine's fallback for a MSG_ONE to a
  client without netconnection already put them into `sv.reliable_datagram`, which the base stream
  records; only tee mode 2 (PRIV only, nothing sent live) puts bot MSG_ONE bytes into PRIV;
- QC `sprint` (`svc_print`), `centerprint` (`svc_centerprint`), `stuffcmd` (`svc_stufftext`), for humans
  and bots;
- the engine `svc_setview` emitted by `SV_UpdateToReliableMessages` when `.clientcamera` changes, for
  humans and bots.

Tee mode 1 suppresses the copy (QC sends its own copy to R's base stream instead, e.g. public chat).
Bytes written to a destination buffer that overflowed are not copied.

Ordering and multiplicity: PRIV records of one tick are sorted by slot ascending. A slot normally has at
most one PRIV record per tick. The exception is a slot whose occupant changed during the frame (drop +
connect in the same frame: `SV_ConnectClient` calls `SV_MVDemo_OnConnect`). It then has up to two
records: first the departing generation's bytes, then the new generation's. Readers drop PRIV records
whose `(slot, generation)` does not match the ROSTER state at that point of the tick (a departed
generation's bytes are only useful for logging).

Bots are included (the bytes are captured even though bots have no netconnection). Readers must treat
the content as **what that player's own client would have parsed**, and must parse it only while
watching that player. Readers must not apply `svc_setview`, `svc_setangle` or `svc_stufftext` from
PRIV to the playback client's own view or console: a PRIV `svc_setview` changes the watched player's view
entity, and a private `svc_stufftext` was meant for that player's console, so executing it on the viewer's
machine would let a recorded server run commands there. A reader parses PRIV in a restricted mode (only
messages a client may receive privately, no connection or signon messages) and passes private stufftext
only through an allowlist.

Fix-angle events are **not** carried as `svc_setangle` in PRIV (the engine writes those inside the
per-client datagram, `SV_WriteClientdataToMessage`); they are carried by `POVFLAGS.SNAP` + `VANGLE`.
`svc_damage` is not in PRIV either (it is part of the per-client datagram too); it is carried by the POV
DAMAGE event.

### 5.5 KEY (0x05): shadow keyframe

Written by `MVD_WriteKeyframe` (and `MVD_KeyPart`). A keyframe is a run of consecutive KEY records with
the same `key_id`, `part` = 0, 1, 2, ... and the last one flagged `LAST`. Nothing else is interleaved
inside the run.

| off | size | field |
|---|---|---|
| 0 | 4 | u32 key_id (0 for the first keyframe of the file, +1 each) |
| 4 | 4 | u32 tick |
| 8 | 4 | f32 time |
| 12 | 2 | u16 part |
| 14 | 1 | u8 kflags: bit0 LAST |
| 15 | var | svc bytes, length = L - 20, 1..65536 |

Each part's svc bytes are one complete message batch for `CL_ParseServerMessage` (the reader feeds each
part as if it were a base record). Concatenated, the parts are the full join-state stream that a client
connecting at this tick would receive (section 6.2), the bytes the QC join hook sent to R, then entity
frames until every networked entity has been sent at least once (full CSQC resend with sendflags
0xFFFFFF, non-delta E5 frame, every non-zero stat of the recorder once). csprogs is **not** re-embedded
in keyframes: a reader keeps the csprogs from the start of the file.

The writer assembles a keyframe in memory and writes it in one piece, so a file never contains a
keyframe without its LAST part, except when it was cut in the middle of writing it. A keyframe that
fails while it is built (a batch that does not fit, the recorder entity removed by QC) is not written at
all; `key_id` then does not advance, so the ids in a file stay consecutive.

Meaning: after a reader has (a) reset its client state as for a new connection (`cls.signon = 0` and the
multiview state of section 7), (b) parsed all parts of a keyframe in order, and (c) continued with the
records that follow the LAST part (the FULL OWNERS, ROSTER and POV of the same tick), its state is
equivalent (except one-shot effects, sounds and interpolation history) to having played the file linearly
up to the end of that tick.

KEY records are never needed for linear playback; linear readers skip them.

The `svc_entities` frame numbers inside a KEY continue from the recorder's latest frame number at that
tick. The base stream's next DGRAM therefore reuses the same numbers. Readers must not assume E5 frame
numbers are unique within a file. Demo playback sends no acks, so the stock E5 parser does not care.

### 5.6 IDX (0x06): keyframe index (trailer)

Written by `MVD_WriteTrailer`.

| off | size | field |
|---|---|---|
| 0 | 4 | u32 first (index of this record's first entry in the whole index) |
| 4 | 4 | u32 count (entries in this record, 1..4000) |
| 8 | 1 | u8 flags: bit0 LAST (last IDX record) |
| 9 | 16 x count | entries |

Entry (16 bytes): `u32 tick`, `f32 time`, `u64 offset` (offset of the KEY record with `part == 0`).
Entries are sorted by tick, one per keyframe, `key_id == index`. 4000 entries (64,009 bytes) fit one
record; a longer index (more than 5.5 hours at the default keyframe interval) continues in further IDX
records.

### 5.7 OWNERS (0x07): per-viewer visibility of legacy (non-CSQC) entities

Written by `MVD_WriteOwners`, from the diff `MVD_ComputeOwners` makes right after the recorder's entity
pass.

Legacy E5 entities carry no owner on the wire. A real client simply does not receive (or does not draw)
an entity meant for another viewer: `SV_MarkWriteEntityStateToClient` drops entities with
`drawonlytoclient` / `nodrawtoclient` / `viewmodelforclient` rules for other viewers, and the E5 writer
sets `RENDER_EXTERIORMODEL` only for the owner. The omniscient recorder sends all of them, so OWNERS
tells the reader whom each one belongs to, and the reader applies the same rules for the watched POV.

| off | size | field |
|---|---|---|
| 0 | 4 | u32 tick |
| 4 | 4 | f32 time |
| 8 | 1 | u8 flags: bit0 FULL (the union of all OWNERS records of this tick lists all current non-zero pairs; anything unlisted is 0), bit1 CONT (another OWNERS record with the same tick follows) |
| 9 | 2 | u16 count (0..13116) |
| 11 | 5 x count | entries |

At most 13,116 entries fit one record (floor((65600 - 16) / 5); 16 + 13117 x 5 = 65601 is one byte over
the limit). A FULL set can be larger: up to 4 kinds x 32767 entities. So the writer chains records with
`CONT`, like POV.

Entry: `u16 entnum`, `u8 kind`, `u16 owner_entnum` (0 = cleared).

| kind | engine field (`entity_state_t`) | reader rule when watching the player with entity number P (P = 0 for the free camera) |
|---|---|---|
| 0 | `viewmodelforclient` | draw only if owner == P (the entity has `RENDER_VIEWMODEL`), and only while the view is P's own first-person view |
| 1 | `exteriormodelforclient` | if owner == P, flag it `RENDER_EXTERIORMODEL`, as the E5 writer does for the owner (the renderer then hides it in P's first-person view and still draws it in mirrors and shadows) |
| 2 | `drawonlytoclient` | draw only if owner == P |
| 3 | `nodrawtoclient` | hide if owner == P |

P is the watched player's own edict, not its view entity, as on the server. The player entity P itself is
never hidden by these rules.

Only entities that the recorder's pass actually sent as legacy E5 entities (`ACTIVE_NETWORK`) are
listed; an entity that was not sent in a tick counts as having all four owners 0 (so if it had owners, it
is listed as cleared). CSQC entities carry ownership in their QC payload (section 6.5). Emitted when any pair changes,
FULL on tick 0 and keyframe ticks; a record with `FULL` and count 0 is allowed.

### 5.8 FOOTER (0x7F)

Written by `MVD_WriteTrailer`. Fixed: L = 32, record size 48, `len_and_flag` = `0x80000020`, angles 0.

| off (payload) | size | field |
|---|---|---|
| 0 | 4 | "MVD1" |
| 4 | 1 | u8 type = 0x7F |
| 5 | 1 | u8 version_major = 1 |
| 6 | 2 | u16 reserved = 0 |
| 8 | 8 | u64 idx_offset (offset of the first IDX record, 0 if none) |
| 16 | 4 | u32 key_count (total IDX entries) |
| 20 | 4 | f32 start_time (same as HDR) |
| 24 | 4 | f32 end_time (time of the last recorded tick's DGRAM) |
| 28 | 4 | "1DVM" (0x31 0x44 0x56 0x4D) |

The reversed magic at the end lets a reader recognise the footer from the end of the file without
knowing where the last record starts.

Reader check from EOF: file size >= 48; read the last 48 bytes; `len_and_flag == 0x80000020`; payload
starts with "MVD1", type 0x7F, `version_major` 1, ends with "1DVM"; then either `key_count == 0 &&
idx_offset == 0` (a terminated file without keyframes: no keyframe was ever written; a reader has no index
and replays from the start to seek), or `idx_offset` lies after the HDR and before `filesize - 48`, the
records from there are IDX records with `first` counting up from 0 until `LAST`, their entries add up to
`key_count`, are strictly ascending in tick, time and offset, and point before `idx_offset`. A careful
reader also checks that an entry points at a KEY record with the same `key_id`, `tick` and `time` and
`part == 0` (at least for the first and the last entry). Anything else = unterminated file.

---

## 6. Base stream (what stock engines see)

### 6.1 csprogs embedding
If the server has CSQC progs, right after HDR the writer (`MVD_WriteCsprogs`) emits the same records
that `SV_SendServerinfo` writes into per-client demos: `MakeDownloadPacket(sv.csqc_progname,
svs.csqc_progdata, sv.csqc_progsize, sv.csqc_progcrc, k, &sb, sv.protocol)` for k = 0, 1, ... with
`sb.maxsize = NET_MAXMESSAGE` (`csprogs.c`): one `cl_downloadbegin <size> <name>` stufftext record, n
`svc_downloaddata` records of up to 65536 bytes, one `cl_downloadfinished <size> <crc>` stufftext record.
Embedded exactly once per file. This is how every DarkPlaces demo of a CSQC game carries its client code,
so the file plays with the game code it was recorded with (`csqc_usedemoprogs 1`, the default). Xonotic's
csprogs is about 4 MB, which is most of the fixed size of a file.

### 6.2 Join-state stream (used at file start and inside every KEY)

Built by `MVD_WriteJoinState`. It reproduces what `SV_SendServerinfo`, `SV_PreSpawn_f` and `SV_Spawn_f`
send a connecting client, from the current server state. Message order (one batch per line group; a
batch never exceeds 65536 bytes; the writer starts a new record/part only between messages):

1. `svc_print "\nServer: <engineversion> (progs <crc> crc)\n"` (cosmetic, as `SV_SendServerinfo`)
2. if the server has CSQC progs: `svc_stufftext "csqc_progname <name>\n"`, `"csqc_progsize <n>\n"`,
   `"csqc_progcrc <n>\n"`; then, inside the same condition and exactly as `SV_SendServerinfo` does,
   `svc_stufftext "<SV_InitCmd>\n"` whenever the QC global `SV_InitCmd` is a valid string (an empty
   global yields a lone `"\n"`; this matches live clients)
3. `svc_stufftext "cl_serverextension_download 2\n"`
4. `svc_serverinfo` with protocol, maxclients, game type, world message, and the **current** model and
   sound precache lists (models and sounds precached during the match are included)
5. `svc_cdtrack`, `svc_setview R` (u16), `svc_signonnum 1`
6. **new batch**: the `sv.signon` buffer (static entities, baselines, static sounds; current content, as
   `SV_PreSpawn_f` sends it), one batch by itself (it can be up to 65536 bytes)
7. **new batch**: `svc_signonnum 2`, `svc_time`, then for every active slot `svc_updatename` (only if the
   broadcast name is not still "unconnected"), `svc_updatefrags` and `svc_updatecolors` with the values
   last broadcast (`old_name`, `old_frags`, `old_colors`), `svc_lightstyle` for every non-empty style,
   the four `svc_updatestat` messages (total secrets, total monsters, secrets, monsters), `svc_setangle`
   (R's `angles`, roll 0), `svc_clientdata` for R, `svc_signonnum 3`. Split into further batches between
   messages if larger than 65536 (255 slots x ~140 bytes + 64 styles).
8. Optional: the bytes the QC callback `MVDemo_RecorderJoin(R, iskeyframe)` sent to R (what
   `ClientConnect` would send a new client: CSQC init messages, scores, etc.).
9. KEY only: entity batches, each `svc_time` + the recorder's stats and entity data (E5 stats,
   `svc_csqcentities`, `svc_entities`), repeated until nothing is pending (max 64 batches). Bytes QC sends
   to R while a batch is built (from SendEntity or customize functions) go into a part of their own
   *before* that batch, so a reader has them before the entities that need them.

At file start, items 1-7 are base records; item 8 lands in tick 0's REL records (6.3); the entity data
comes from the normal tick 0 DGRAM, which (like every DGRAM of a fresh recorder) sends every entity in
full. Inside a KEY, items 1-5, item 6, item 7, item 8 and each entity batch are separate parts.

`Curl_SendRequirements` output (the `curl` download list) is deliberately omitted: it would make a
playback client download packs.

### 6.3 Tick group (normative order)

For each recorded server frame (`MVD_Frame`):

```
1. REL      0..n base records   reliable svc bytes for "everyone" (captured sv.reliable_datagram,
                                 bprint, lightstyle) + bytes QC addressed to R.
                                 Split only at message boundaries, each <= 65536.
2. DGRAM    1 base record       svc_time, svc_clientdata(R), whole queued broadcast unreliable
                                 messages while the record stays within 32768 bytes, then the
                                 SV_WriteEntitiesToClient output for R (stats, CSQC, E5).
3. UNREL    0..n base records   broadcast unreliables that did not fit into DGRAM (no svc_time).
4. KEY      1..n MVD records    only on keyframe ticks (always on tick 0).
5. OWNERS   0..n MVD records    FULL on tick 0 / keyframe ticks, CONT chains.
6. ROSTER   0..n MVD records    FULL on tick 0 / keyframe ticks, CONT chains.
7. POV      0..n MVD records    FULL on tick 0 / keyframe ticks, CONT chains.
8. PRIV     0..n MVD records    ascending slot; per slot old generation before new (5.4).
```

Why this order: REL precedes DGRAM because QC may send R reliable messages from a SendEntity function
during the entity pass, and the entities of the DGRAM may depend on them (the writer builds the DGRAM
first, then writes REL, then the DGRAM). The side records come after the base records of their tick, so
a paced reader that has just shown a DGRAM can read the tick's side records in the same frame (they take
no time). KEY comes before the FULL side records, so a seek that loaded a keyframe gets the full slot
state of exactly that tick right after it.

- Ticks in which `sv.time` did not advance (server paused) are not recorded, with one exception: the
  final tick written when a stop was requested during a pause. That tick may have the same `time` as
  the tick before it. Readers must accept equal consecutive times (`svc_time` is non-decreasing, not
  strictly increasing).
- With `sv_mvdemo_framedivisor` N > 1 only every Nth server frame is recorded; events (damage, PRIV
  bytes, ROSTER changes) accumulate over the skipped frames.
- REL may be empty and then emits no record. DGRAM is always emitted.
- If the entity pass overflows the DGRAM buffer, the DGRAM of that tick holds only its `svc_time` (the
  lost updates are not resent; a warning is printed). If more than 256 KiB of reliable or 1 MiB of
  unreliable broadcast bytes queue up in one tick, or one message does not fit a record, REL or UNREL of
  that tick is dropped as a whole (with a warning) rather than split in the middle of a message.
- `time` in all MVD records of the group = the DGRAM `svc_time` value.
- The base-record angle field is R's `v_angle` (0 0 0 unless QC turns R).

### 6.4 End of stream
Immediately before the trailer: one base record with the single byte `svc_disconnect` (0x02), as
`SV_StopDemoRecording` writes it for per-client demos. Stock engines stop reading there (or, with the end
pause of the demo playback controls, pause there).

### 6.5 CSQC payload markers inside the base stream (informative; defined by the game code)
The base stream is ordinary svc data, but Xonotic's server QC writes recorder-only variants of some CSQC
messages. They need no engine support and are listed here so that tools and readers know them:
- inside `svc_csqcentities`, a linked-entity message whose first byte (the type id) is `0x00`
  (`NET_MV_PREFIX`) is followed by the real type id, the debug guard marker (only in `!NDEBUG` builds), an
  "MV block" with owner/recipient information, and then the unchanged payload;
- a `svc_temp_entity` whose first byte is `0xFF` (`NET_MV_TE_PREFIX`) is followed by `u16 hide_entnum`,
  the real temp-entity id, and the unchanged body ("show in every POV except hide_entnum");
- `_ENT_CLIENT_INIT` with the prefix carries `u8 qc_version, u8 maxclients` (QC MV-block version,
  independent of `HDR.version_*`).
Live clients never receive either marker. A csprogs without multiview support never sees them either,
because only the recorder receives them and the file embeds the csprogs of the recording server.

### 6.6 Timeline events (informative; defined by the game code)

The Xonotic game code (`QC: server/mvdemo.qc` writes, `QC: client/mvdemo_events.qc` reads) writes
timeline events into the base stream as `svc_stufftext` comment lines, which every client ignores:
`\n//MVEV1 <matchid> <tokens>\n`. `<matchid>` is the match id of the recording (`mvdemo_command("matchid")`),
or `-` if it has other characters than `[A-Za-z0-9._-]`. QC sends the line to R (`MSG_ONE` with
`msg_entity` = R) at the end of each server frame with events, so it lands in the REL records of the next
recorded tick, and a recording that is cut off still has every event up to then. A frame with many events
writes several lines of at most about 900 characters. Tokens are separated by spaces, times are server
times (`%.3f`); a reader ignores tokens it does not know.

| Token | Meaning |
|---|---|
| `j:<time>:<entnum>` | a player joined that slot (all present ones at the start) |
| `k:<time>:<attacker>:<victim>` | death; attacker 0 = none or self |
| `s:<time>:<start>` | the match start time was set to `<start>` |
| `d:<name>:<a\|p>:<r>:<g>:<b>:<label>[:<icon>]` | definition of a server-defined event, written right before its first `e:` token; `a` = shown always, `p` = only while watching the player who did it; r, g, b = colour 0..1 (`%.2f`); `_` in the label = space; icon = name of a HUD skin picture to draw instead of a coloured line. Name, label and icon are at most 32 characters of `[A-Za-z0-9_-]`; an invalid definition is not written |
| `e:<time>:<name>:<entnum>` | a server-defined event; entnum 0 = nobody. Without a definition it is ignored |
| `end` | alone on the last line if QC stopped the recording; lets a reader stop scanning. May be missing |

---

## 7. Identity and lifetime

### 7.1 Generation
`generation` is a u16 per slot, incremented (skipping 0) every time `SV_ConnectClient` initialises the
slot (humans and bots; `SV_MVDemo_OnConnect`, also while nothing is recorded). It does not change across
map changes for the same occupant. `(slot, generation)` identifies one occupant within a file. Readers
must key all per-player state by it and drop state when ROSTER reports DISCONNECT or a different
generation. Without it, a player who leaves and another who takes the same slot in the same tick would
look like one player.

### 7.2 Which slots have a POV
A slot has a POV in a tick iff `client->active && (client->begun || client->clientconnectcalled)` and
its edict is not free. Bots qualify (`spawnclient` marks them as begun). Connecting humans that have not
reached `ClientConnect` have a ROSTER entry but no POV.

### 7.3 The recorder entity R
- R is an engine-allocated edict (classname `mvdemo_recorder`), never a client slot, never networked (no
  model, no SendEntity), so it never appears as a player entity. The base stream's `svc_setview R` makes
  stock and patched clients set `cl.viewentity = cl.realplayerentity = R` (`CL_ParseServerMessage`),
  thus CSQC `player_localnum = R - 1`.
- For DP protocols the player number is **not** taken from the `svc_serverinfo` byte (that path is
  QuakeWorld only), so there is **no 128 cap**; R may be any edict number < 32768.
- Because the server calls every viewer-dependent QC function with `to = R` and the client computes
  `islocalplayer = (entnum == player_localnum + 1)` (`QC: lib/csqcmodel/cl_model.qc`), no player is
  "local" on either side and the CSQCModel wire layout (`QC: common/csqcmodel_settings.qh`) stays
  consistent. (The patched csprogs additionally reads the transmitted `psf & ISPLAYER_LOCAL` bit instead,
  so the layout no longer depends on the client's guess at all.) Readers must never change
  `player_localnum` / `realplayerentity` during playback; `cl.viewentity` (`player_localentnum`) may
  follow the watched POV.
- `cl.playerentity` stays 0 for the whole playback (`svc_setview` only sets it for 1..maxclients).

### 7.4 Playing the file on a stock engine (known caveats)

A stock engine plays the base stream as a spectator demo: the view of R, with whatever camera the
embedded csprogs offers for demos, and no player selection. Known caveats:

- **`cl.scores[-1]`.** With `cl.playerentity` 0, stock engines read `cl.scores[cl.playerentity-1]` in
  the "nonsolid player" checks of `CL_TracePoint`, `CL_TraceLine` and `CL_TraceBox` (`cl_collision.c`).
  That is one whole `scoreboard_t` (~1.5 KB) *before* the allocation, so it lands in neighbouring heap
  memory, not in the `Mem_Alloc` header. It is undefined behaviour that does not crash in practice (heap
  memory is readable), but it shows up under ASan. This change adds the missing `cl.playerentity >= 1`
  guard to those three checks.
- **`csqc_usedemoprogs 0`** (non-default) runs the locally installed csprogs instead of the embedded one.
  If the game code changes any SendEntity payload layout when `to == R` (the recorder-only markers of
  6.5), an older local csprogs misparses the stream. Only the default (`csqc_usedemoprogs 1`) is
  supported for these files.
- **Stacked view models.** Stock engines draw every legacy entity flagged `RENDER_VIEWMODEL` as a view
  model, and the omniscient recorder sends all of them. In Xonotic that is the muzzle-flash entity of
  every player (`QC: server/weapons/weaponsystem.qc`). Stacked muzzle flashes on stock playback are a
  known cosmetic defect; a patched reader filters them with OWNERS.
- **Jump pads and gravity.** R is not a player, so the per-player QC stats (Xonotic sets them in the
  player think functions) stay 0 for it, including the gravity stat. With game code that predicts jump
  pads by dividing by the flight time (stock Xonotic before the jump pad fix, `QC:
  common/mapobjects/trigger/jumppads.qc`, `trigger_push_calculatevelocity`), an item that touches a jump
  pad then gets an infinite velocity and playback stops with `NAN errors detected in tracebox`. The
  csprogs embedded in the file decides, so this affects files recorded by a server running such game
  code, on any engine that shows R's view (a stock engine always does). Xonotic game code with the jump
  pad fix (no division by zero without gravity) avoids it.

---

## 8. Reader procedures (normative behaviour)

### 8.1 Detect
After the cd track line, read the first record. If it is an MVD HDR that passes the checks of 5.1, the
file is multiview. Otherwise it is an ordinary demo (also a multiview file of an unknown major version).

### 8.2 Index
1. Check the FOOTER and the IDX records (section 5.8). If valid, the index is the IDX entries and the
   length is `end_time - start_time`. The playable data ends at `idx_offset` (or at the FOOTER if there
   is no index).
2. Else scan the file (8.3). A reader does this even if it was told not to prescan ordinary demos: the
   index is what makes seeking cheap.

### 8.3 Prescan (unterminated or damaged files)
Read records from just after HDR. For each record: stop if fewer than 16 bytes remain, if `L` is outside
the limit of its kind (section 3.1), or if fewer than `L` payload bytes remain. Stop also at an MVD record
of type IDX or FOOTER: a trailer that failed validation still marks the end of the data. The last
complete record is the playable end; the partial tail is ignored.

Index: for a KEY with `part == 0`, add `{tick, time, offset}`. The keyframe stays in the index only if
its parts follow without gaps (`part` = previous + 1, same `key_id`) up to one flagged `LAST`. Any other
record in the middle of a keyframe (a base record, another MVD record, an orphan or out-of-sequence part),
or the end of the data before `LAST`, removes it again.

Length: track the last DGRAM `svc_time` (a base record whose first byte is 0x07 = `svc_time`, followed by
the f32) as `end_time`. `start_time` comes from the HDR.

### 8.4 Seek to time T
Pick the last index entry with `time <= T`; if there is none, start from the first record after the HDR
(replaying the join state of the file start). If T is ahead of the current position and either no
keyframe lies between the current position and T, or T is close (the reader's fast-forward limit), just
continue reading without pacing instead.

Otherwise reset the client (`cls.signon = 0`, multiview slots and owners cleared; keep the embedded
csprogs from the start of the file), `FS_Seek` to the entry's `offset`, and parse the KEY parts in order
without pacing. After the LAST part the client must be fully signed on again (signon 4). Then continue
reading records without pacing; the seek is complete when

- a DGRAM with `svc_time >= T` was read,
- a FULL ROSTER and a complete FULL POV chain of one tick were read since the reset (the slot state is
  known), and
- the side records that follow that DGRAM were read too (the next record is not an MVD record).

If a keyframe turns out to be broken (an interleaved record, a missing or out-of-sequence part, a part
outside 1..65536 svc bytes, the end of the file inside it, or no signon 4 after LAST), try again with
the keyframe before it, down to the start of the file.

### 8.5 Limits a reader must enforce

Malformed side records must never stop playback with an error; a reader drops what it cannot use.

| Limit | Value | Action if violated |
|---|---|---|
| base record L | 1..65536 | treat as end of playable data |
| MVD record L | 5..65600 | prescan: end of playable data; linear playback: skip the record |
| POV/ROSTER/PRIV slot | < HDR.maxclients | ignore the entry / record |
| POV reserved fieldbits | 0 | stop parsing that record |
| POV entry for unknown (slot, generation) without ENTRYFULL | | ignore the entry |
| ROSTER count | <= 510 per record | ignore the record |
| OWNERS count | <= 13116 per record | ignore the record |
| OWNERS entnum / kind | < 32768 / < 4 | ignore the entry |
| stats count / index | <= 256 / < 256, ascending | stop parsing that record |
| truncated entry | | stop parsing that record; entries before it stay applied |
| PRIV payload | only allowed svcs | stop parsing the payload at the first other svc |
| KEY part svc length | 1..65536 | discard the keyframe (8.4) |
| IDX count per record | 1..4000 | ignore the trailer, prescan |
| second HDR during playback | | ignore it |

---

## 9. Versioning

- `version_major` changes for any incompatible change: new POV fieldbits, a different stats coding, a
  different tick group order, other KEY semantics, a changed field in an existing record. A reader that
  does not know the major version must not use any MVD record of the file; the base stream stays
  playable as an ordinary demo.
- `version_minor` changes for compatible additions: new MVD record types (0x08..0x7E), new trailing
  fields at the end of HDR, or after the entries of an IDX record. Never in PRIV or KEY (their svc bytes
  run to the end of the record) and never in the fixed-size FOOTER. Readers accept any minor version,
  skip unknown record types by their length and ignore trailing bytes of known types. Arrays (POV, ROSTER, OWNERS, IDX entries) are never
  extended in a minor version, because their entries have no length field.
- The magic stays "MVD1" for major 1. A major 2 would use "MVD2"; a major-1 reader then treats its
  records as foreign client-to-server records and skips them.

---

## 10. Worked example

An annotated record listing of a real file (Xonotic, DP7, 64 Hz, `maxclients 16`, `sv_mvdemo_minplayers
0`, so recording started on an empty server and four bots joined at tick 84..87). `@` is the file offset
of the record's length field, `L` the payload length. Sizes depend on the map and the game code.

File start (header, csprogs, join state) and tick 0 with the first keyframe:

```
@0        "-1\n"                         cd track line
@3        HDR    L=152                   v1.0, flags=1 (csprogs embedded, not omniscient on this
                                         server), maxclients=16, R=4415, protocol 3504,
                                         tick_interval 0.015625, keyframe_interval 5,
                                         start_time 1.2157, matchid "6b2c4c68", map "afterslime" ...
@171      base   L=40                    svc_stufftext "\ncl_downloadbegin 4129677 csprogs.dat\n"
@227      base   L=65536                 svc_downloaddata (csprogs, 63 records of 65536 bytes ...
 ...
@4130003  base   L=1357                  ... and the rest)
@4131376  base   L=37                    svc_stufftext "\ncl_downloadfinished 4129677 53265\n"
@4131429  base   L=21715                 join state 1-5: svc_print "Server: ...", svc_stufftext x5
                                         (csqc_progname, csqc_progsize, csqc_progcrc, the empty
                                         SV_InitCmd "\n", cl_serverextension_download 2),
                                         svc_serverinfo (precache lists), svc_cdtrack,
                                         svc_setview 4415, svc_signonnum 1
@4153160  base   L=119                   join state 6: the sv.signon buffer
@4153295  base   L=401                   join state 7: svc_signonnum 2, svc_time 1.2157,
                                         13 x svc_lightstyle, 4 x svc_updatestat, svc_setangle,
                                         svc_clientdata, svc_signonnum 3 (no slot is occupied yet)
                                         -- tick 0 --
@4153712  base   L=6878                  REL: what MVDemo_RecorderJoin sent to R (svc_temp_entity
                                         messages of the game's CSQC init)
@4160606  base   L=7823                  DGRAM: svc_time 1.2157, svc_clientdata, svc_csqcentities
@4168445  KEY    L=21735  key 0 part 0   = join state 1-5 again, as of tick 0
@4190196  KEY    L=139    key 0 part 1   = join state 6
@4190351  KEY    L=421    key 0 part 2   = join state 7
@4190788  KEY    L=6898   key 0 part 3   = join state 8 (MVDemo_RecorderJoin with iskeyframe 1)
@4197702  KEY    L=7840   key 0 part 4 LAST  entity batch: svc_time and every entity in full
@4205558  OWNERS L=16     tick 0 FULL count 0
@4205590  ROSTER L=16     tick 0 FULL count 0   (nobody connected)
@4205622  POV    L=15     tick 0 FULL count 0
```

Ordinary ticks: on an empty server a tick is just its DGRAM (`@4205653 base L=59`: svc_time,
svc_clientdata, svc_entities). Tick 84, where the first bot joins, in detail:

```
@4212003  base   L=28                    REL: reliable broadcasts of the join, among them
                                         svc_updatename 0 "[BOT]Necrotic", svc_updatecolors 0,
                                         svc_updatefrags 0
@4212047  base   L=293                   DGRAM: svc_time 2.5282, svc_clientdata, the queued
                                         broadcast unreliables, svc_csqcentities (the new player)
@4212356  ROSTER L=40     tick 84        count 1: slot 0 CONNECT gen 1, cflags 3 (BOT, BEGUN),
                                         colors 0xce, team -1, "[BOT]Necrotic"
@4212412  POV    L=463    tick 84        count 1: slot 0 gen 1 ENTRYFULL (all state fields and
                                         every non-zero stat)
```

Later ticks with four bots are a DGRAM (about 230 bytes here) and one POV record (about 110-150
bytes: four entries, mostly ORIGIN, VANGLE, VELOCITY and a few stats). A keyframe tick (every 5 s)
looks like tick 0, with the full sets filled in:

```
@4755901  base   L=228                   DGRAM of tick 1600, time 26.2157
@4756145  KEY    L=21735  key 5 part 0   join state 1-5
@4777896  KEY    L=139    key 5 part 1   join state 6
@4778051  KEY    L=517    key 5 part 2   join state 7 (now with 4 x updatename/frags/colors)
@4778584  KEY    L=6898   key 5 part 3   MVDemo_RecorderJoin
@4785498  KEY    L=9177   key 5 part 4 LAST  entity batch
@4794691  OWNERS L=16     tick 1600 FULL count 0
@4794723  ROSTER L=116    tick 1600 FULL count 4 (STATE entries)
@4794855  POV    L=1856   tick 1600 FULL count 4 (ENTRYFULL entries)
```

Trailer:

```
@9501006  base   L=279                   DGRAM of the last tick (10788), time 169.7782
@9501301  POV    L=107    tick 10788
@9501424  base   L=1                     svc_disconnect
@9501441  IDX    L=558    first 0, count 34, LAST   (9 + 34 x 16 bytes of entries)
@9502015  FOOTER L=32     idx_offset 9501441, key_count 34, start 1.2157, end 169.7782
          (end of file at 9502063 = 9502015 + 48)
```

This file has no PRIV records because the bots received no private messages that tee mode 0 copies;
with human players PRIV records follow POV in the ticks where they got prints, centerprints or MSG_ONE
messages.

---

## 11. Size expectations (measured)

Measured with bots on afterslime at 64 Hz (Xonotic game code with multiview support):

| players | file growth |
|---|---|
| 8 | ~3.3-3.4 MB per minute |
| 16 | ~6-6.2 MB per minute |
| 32 | ~12 MB per minute |
| 64 | ~23 MB per minute |

Plus about 5 MB per file, most of it the embedded csprogs (6.1) and the join state. A keyframe with a few
players is about 40 KB (38 KB on average in the example above). zstd or gzip shrink a file to about a
third. The per-tick POV of a moving player is typically 25-40 bytes; ROSTER, OWNERS and PRIV are small.

The built-in download is capped at 1 GiB by both sides (`SV_Download_f` in `sv_main.c`,
`CL_DownloadBegin_f` in `cl_parse.c`); the writer stops a recording cleanly at `sv_mvdemo_maxsize`
(default 1000 MiB).
