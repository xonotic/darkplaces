# 00 - Multiview demo file format (MVD1), normative

Status: implementation spec, version 1.0 of the format. This file is the single source of truth for
the bytes on disk. `01-engine-recorder.md` (writer) and the client sections (reader) must agree with it.
Where this file and another section disagree, this file wins; fix the other section.

Line references point into darkplaces `d93f9c42` unless prefixed `QC:`
(xonotic-data `qcsrc`, `53322d0f0c`). They were checked against those trees.

---

## 1. Design constraints (why the format looks like this)

1. **Container = stock DarkPlaces `.dem`.** An unpatched engine must play the file as an ordinary
   observer demo: it parses the cdtrack line, then reads records `[int32 len][3 x float angles][payload]`
   (`cl_demo.c:187-293`).
2. **Stock engines skip records with bit 31 set** (`DEMOMSG_CLIENT_TO_SERVER`, `quakedef.h:178`): they
   `FS_Seek(12 + len, SEEK_CUR)` and `continue` without a size check and without consuming pacing time
   (`cl_demo.c:257-262`). All multiview data therefore lives in such records ("MVD records").
3. **Stock engines reject server-to-client records larger than `cl_message.maxsize`** = `NET_MAXMESSAGE`
   = 65536 (`cl_demo.c:263`, `qdefs.h:103`). Every non-MVD record is at most 65536 payload bytes.
4. **Stock engines `Host_Error` on unknown svc numbers.** The base stream therefore contains only svc
   messages the stock DP7 parser knows. No new svc numbers are introduced.
5. **Records carry no timestamp.** Pacing comes from `svc_time` inside the base stream. MVD records carry
   their own `tick` and `time` so they can be matched to the base stream and indexed.

---

## 2. Conventions

| Item | Rule |
|---|---|
| Byte order | Little-endian for every multi-byte integer and float. |
| `u8 u16 u32 u64` | Unsigned integers of 1/2/4/8 bytes. |
| `i16 i32` | Two's-complement signed integers. |
| `f32` | IEEE-754 binary32, LE (same as `MSG_WriteFloat`). |
| `string` | Bytes up to and including a terminating `0x00` (same as `MSG_WriteString`). DP colour codes and UTF-8 are stored verbatim. The writer truncates names to `MAX_SCOREBOARDNAME-1` (127) bytes. |
| `svc bytes` | A sequence of complete svc messages, exactly as `CL_ParseServerMessage` would receive them from the network for protocol `HDR.protocol` (DP7 for Xonotic). |
| `slot` | 0-based client slot (`svs.clients` index). Entity number of a slot = `slot + 1`. Range 0..254. |
| `tick` | u32 counter of recorded server frames, 0 for the first recorded frame of the file, +1 per recorded frame. Never wraps in practice (2^32 ticks at 64 Hz = 2.1 years). |
| `time` | f32 holding `(float)sv.time` of the tick. Bit-identical to the `svc_time` value of the same tick's datagram record. |
| offsets | u64 absolute byte offset from the start of the file, pointing at the **first byte of a record's length field**. |

The writer builds bodies with the stock `MSG_Write*` helpers on a `sizebuf_t`; the encodings above are
what those helpers produce (`MSG_WriteLong` = i32 LE, `MSG_WriteFloat` = f32 LE, and so on).

---

## 3. File layout

```
"-1\n"                                    ASCII cdtrack line (3 bytes), identical to sv_demo.c:30
REC  HDR                                   MVD record, must be the first record
REC* csprogs download records              base (s2c) records, only if HDR.flags & CSPROGS_EMBEDDED
REC+ join-state records                    base records: serverinfo .. signonnum 3 (section 6.2)
TICK*                                      one group per recorded server frame (section 6.3)
REC  svc_disconnect                        base record: payload = 1 byte 0x02 (svc_disconnect)
REC* IDX                                   MVD records, trailer index (section 5.6); none if no keyframe
REC  FOOTER                                MVD record, fixed 48 bytes total, last bytes of the file
```

A file whose last 48 bytes are not a valid FOOTER is **unterminated** (crash, kill -9, disk full).
Readers must still play it (section 8.3). The writer guarantees that its own buffer only holds whole
records. A crash can still leave a partial last record (from the OS write) and loses at most the
unflushed buffer: about 1 s of data, or one tick group if that is larger. A KEY tick can be ~150 KB.

### 3.1 Record framing (unchanged DP framing)

```
offset size  field
0      4     i32 len_and_flag     bit 31 = DEMOMSG_CLIENT_TO_SERVER, bits 0..30 = payload length L
4      12    f32 angles[3]        base records: recorder edict v_angle (normally 0 0 0)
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
| 0x02 | POV | tick groups | 0..n per tick |
| 0x03 | ROSTER | tick groups | 0..1 per tick |
| 0x04 | PRIV | tick groups | 0..n per tick (at most 1 per (slot, generation, channel); see 5.4) |
| 0x05 | KEY | tick groups (keyframe ticks only) | 1..n per keyframe |
| 0x06 | IDX | trailer | 1..n |
| 0x07 | OWNERS | tick groups | 0..1 per tick |
| 0x7F | FOOTER | last record | exactly 1 in a terminated file |
| 0x08..0x7E | reserved for future minor versions | | |
| 0x80..0xFF | reserved for local experiments, never in released files | | |

Readers **must skip** MVD records with an unknown type (same `FS_Seek` as stock).

---

## 5. Record bodies

Sizes are in bytes. "body" offsets start after the 5-byte MVD header.

### 5.1 HDR (0x01)

| off | size | field | value / meaning |
|---|---|---|---|
| 0 | 1 | u8 version_major | 1. Readers must refuse to use multiview data if != 1 (they may still play the base stream). |
| 1 | 1 | u8 version_minor | 0. Readers accept any minor. |
| 2 | 2 | u16 flags | bit0 `CSPROGS_EMBEDDED`; bit1 `OMNISCIENT` (the *effective* omniscient mode at start was on, 01 section 3.1 `sv_mvdemo_omniscient`); others 0 |
| 4 | 1 | u8 maxclients | `svs.maxclients`, 1..255. Slots 0..maxclients-1 may appear. |
| 5 | 1 | u8 reserved | 0 |
| 6 | 2 | u16 recorder_entnum | R, the edict number of the recorder pseudo-client. Always > maxclients. Equals the entity of the join-state `svc_setview`. |
| 8 | 4 | u32 protocol | `Protocol_NumberForEnum(sv.protocol)` (3504 = DP7). |
| 12 | 4 | f32 tick_interval | seconds between recorded ticks = `sys_ticrate * sv_mvdemo_framedivisor` at start (nominal; real spacing comes from `time`). |
| 16 | 4 | f32 keyframe_interval | `sv_mvdemo_keyframe_interval` at start, seconds. |
| 20 | 4 | f32 start_time | `sv.time` of tick 0. |
| 24 | 2 | u16 num_stats | `MAX_CL_STATS` = 256. |
| 26 | 2 | u16 reserved | 0 |
| 28 | var | string matchid | QC `matchid` (`QC: server/world.qc:958`) or engine-generated id. |
| | var | string map | `sv.worldbasename` |
| | var | string hostname | `hostname` cvar |
| | var | string engine | `engineversion` |
| | var | string date_utc | `YYYY-MM-DDTHH:MM:SSZ` at start |

Minor versions may append fields after `date_utc`. Readers ignore trailing bytes.

### 5.2 POV (0x02): per-slot point of view, delta coded

Record body:

| off | size | field |
|---|---|---|
| 0 | 4 | u32 tick |
| 4 | 4 | f32 time |
| 8 | 1 | u8 flags: bit0 `FULL`, bit1 `CONT` |
| 9 | 1 | u8 count (0..255) |
| 10 | var | `count` entries, strictly ascending `slot` across all POV records of one tick |

- `FULL`: every entry in this record has `ENTRYFULL`, and the union of all POV records of this tick lists
  **every** slot that has a POV (section 7.2). Slots not listed are "no POV". Emitted on tick 0 and on
  every keyframe tick.
- `CONT`: another POV record with the same `tick` follows (in the same tick group). Used when the entries
  do not fit in one record (65600-byte limit; needed with many slots). The writer splits only between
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
| 2 | 0x0004 | VANGLE | 3 x f32, degrees. `angles` if `fixangle` was set at capture, else `v_angle` | 12 | state |
| 3 | 0x0008 | VELOCITY | 3 x i16, `velocity` rounded to nearest, clamped to -32768..32767 | 6 | state |
| 4 | 0x0010 | PUNCHANGLE | 3 x f32 | 12 | state |
| 5 | 0x0020 | PUNCHVECTOR | 3 x f32 | 12 | state |
| 6 | 0x0040 | POVFLAGS | u16: bit0 ONGROUND (`flags & FL_ONGROUND`), bit1 INWATER (`waterlevel >= 2`), bit2 SNAP (`fixangle` was set: do not interpolate view angles into this tick), bit3 BOT (no netconnection), bit4 BEGUN (`client->begun`) | 2 | state |
| 7 | 0x0080 | DAMAGE | u8 dmg_save, u8 dmg_take (each clamped 0..255: the sum of the *increases* of the edict fields observed since the last written tick, each increase counted once even when the engine did not consume the fields in that frame, see 01 section 8.2), 3 x f32 inflictor centre (same formula as `sv_send.c:1113-1114`, inflictor of the latest increase) | 14 | event |
| 8 | 0x0100 | STATS | stats block (5.2.1) | var | state |
| 9 | 0x0200 | VIEWENT | u16 `client->clientcamera` (the engine-validated camera, `sv_send.c:1655-1661`; equals slot+1 unless QC set `.clientcamera`) | 2 | state |
| 10..14 | | reserved, must be 0 | | | |
| 15 | 0x8000 | ENTRYFULL | flag only. All state fields (bits 0..6, 8, 9) are present; the stats block lists every non-zero stat, and every stat not listed is 0. | 0 | |

Semantics:
- A **state** field that is absent keeps its last value for this `(slot, generation)`.
- An **event** field that is absent means "no event in this tick".
- The first entry of a `(slot, generation)` in a file, and every entry in a `FULL` record, has `ENTRYFULL`.
  A reader that sees a non-full entry for a `(slot, generation)` it has no state for ignores the entry
  (this can only happen after seeking into the middle of a KEY-less region, which a correct reader never does).
- Change detection for f32 fields is bitwise (`memcmp`), so `-0.0` vs `0.0` counts as a change.
- For interpolation, an omitted entry in a tick where other slots are present means "unchanged at this tick".

Maximum entry size: 5 + (12+12+12+6+12+12+2+14) + (2 + 256 x 6) + 2 = 5 + 82 + 1538 + 2 = 1627 bytes
(the 6-byte stat entry is an upper bound: explicit index + i32). 255 full entries = 414,885 bytes, so a
FULL tick with many slots always needs a `CONT` chain (at most 40 entries of maximal size per record).

#### 5.2.1 Stats block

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
- Writer chooses the smallest code: `v == 0` -> 0; `1 <= v <= 255` -> 1; `-32768 <= v <= 32767` -> 2;
  else 3. Float stats are stored as their int32 bit pattern (as `VM_SV_UpdateCustomStats` produces,
  `svvm_cmds.c:1748-1753`) and almost always use code 3.
- The stat array is exactly what the engine would have sent to that slot's own client: the engine part of
  `SV_WriteClientdataToMessage` (`sv_send.c:1144-1259`) followed by `VM_SV_UpdateCustomStats`
  (`svvm_cmds.c:1723`), computed without side effects (see `01-engine-recorder.md` section 8).
  `STAT_WEAPON` is the model index of `weaponmodel` (0 if not precached).

### 5.3 ROSTER (0x03): slot occupancy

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
| 1 | u8 cflags: bit0 BOT, bit1 BEGUN, bit2 OBSERVER (`frags == -666`, the Nexuiz-derived spectator marker used at `sv_send.c:1673-1675`) |
| 1 | u8 colors (`client->colors`) |
| 4 | f32 team (edict `team` field, raw) |
| var | string name (`client->name`; "" for DISCONNECT) |

Emitted when any listed property of any slot changed since the last ROSTER, and FULL on tick 0 and every
keyframe tick. A disconnect followed by a connect in the same tick yields two entries for the slot
(DISCONNECT old gen, then CONNECT new gen); this is the only case where a slot appears twice, and the
"ascending slot" rule is relaxed for it.

ROSTER duplicates information already in the base stream (`svc_updatename/colors/frags`) but adds the
generation, the bot flag and `team`, and is the reader's authority for slot lifetime.

### 5.4 PRIV (0x04): private svc bytes for one slot

| off | size | field |
|---|---|---|
| 0 | 4 | u32 tick |
| 4 | 4 | f32 time |
| 8 | 1 | u8 slot |
| 9 | 2 | u16 generation (occupant the bytes were addressed to) |
| 11 | 1 | u8 channel: 0 RELIABLE, 1 UNRELIABLE (reserved, not emitted by v1.0 writers), 2 LOST (bytes for this slot/tick were dropped on overflow; no svc bytes follow) |
| 12 | var | svc bytes (channel 0/1), length = L - 17, at most `MVD_PRIV_MAX` = 65472 |

Content of channel 0: the concatenation, in program order within the frame, of every byte the server
addressed to that one client outside the broadcast buffers, subject to the QC tee mode
(`sv_mvdemo_tee`, 01 section 9.0):
- QC `WriteByte/Char/Short/Long/Angle/Coord/String/UnterminatedString/Entity/Picture(MSG_ONE, ...)`
  with `msg_entity` = that slot's edict (`svvm_cmds.c:1468-1487`), including Xonotic `soundto`,
  `SVC_SETVIEW`, `TE_CSQC_*` messages. For a **bot** slot, tee mode 0 does not copy MSG_ONE bytes here,
  because the live fallback already put them into the base stream (01 section 7.4); only tee mode 2
  (PRIV-only, nothing sent live) puts bot MSG_ONE bytes into PRIV,
- QC `sprint` (`svc_print`), `centerprint` (`svc_centerprint`), `stuffcmd` (`svc_stufftext`), for humans
  and bots,
- the engine `svc_setview` emitted when `.clientcamera` changes (`sv_send.c:1662-1666`).

Tee mode 1 suppresses the copy (QC sends its own copy to R's base stream instead, e.g. public chat).

Ordering and multiplicity: PRIV records of one tick are sorted by slot ascending. A slot normally has at
most one PRIV record per tick. The exception is a slot whose occupant changed during the frame (drop +
connect in the same frame, `SV_ConnectClient` at `sv_main.c:936`). It then has up to two channel-0/2
records: first the departing generation's bytes, then the new generation's. Readers drop PRIV records
whose `(slot, generation)` does not match the ROSTER state at that point of the tick (a departed
generation's bytes are only useful for logging).

Bots are included (the bytes are captured even though bots have no netconnection). Readers must treat
the content as **what that player's own client would have parsed**. Readers must not apply
`svc_setview`, `svc_setangle` or `svc_stufftext` from PRIV to the playback client's own view/console
(the client section decides what it does with them).

Fix-angle events are **not** carried as `svc_setangle` in PRIV (the engine writes those inside the
per-client datagram, `sv_send.c:1126-1142`); they are carried by `POVFLAGS.SNAP` + `VANGLE`.

### 5.5 KEY (0x05): shadow keyframe

A keyframe is a run of consecutive KEY records with the same `key_id`, `part` = 0, 1, 2, ... and the
last one flagged `LAST`. Nothing else is interleaved inside the run.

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
connecting at this tick would receive (section 6.2), followed by entity frames until every networked
entity has been sent at least once (full CSQC resend with sendflags 0xFFFFFF, non-delta E5 frame, all
non-zero stats of the recorder). csprogs is **not** re-embedded in keyframes.

Meaning: after a reader has (a) set `cls.signon = 0`, (b) parsed all parts of a keyframe, and
(c) continued with the records that follow the LAST part, its state is equivalent (except one-shot
effects, sounds and interpolation history) to having played the file linearly up to the end of that tick.

KEY records are never needed for linear playback; linear readers skip them.

The `svc_entities` frame numbers inside a KEY continue from the recorder's latest frame number at that
tick. The base stream's next DGRAM therefore reuses the same numbers. Readers must not assume E5 frame
numbers are unique within a file. Demo playback sends no acks, so the stock E5 parser does not care.

### 5.6 IDX (0x06): keyframe index (trailer)

| off | size | field |
|---|---|---|
| 0 | 4 | u32 first (index of this record's first entry in the whole index) |
| 4 | 4 | u32 count (entries in this record, 1..4000) |
| 8 | 1 | u8 flags: bit0 LAST (last IDX record) |
| 9 | 16 x count | entries |

Entry (16 bytes): `u32 tick`, `f32 time`, `u64 offset` (offset of the KEY record with `part == 0`).
Entries are sorted by tick, one per keyframe, `key_id == index`.

### 5.7 OWNERS (0x07): per-viewer visibility of legacy (non-CSQC) entities

Legacy E5 entities carry no owner on the wire, but the omniscient recorder sends entities that a real
client would only receive (or draw) for one viewer (`sv_send.c:888-903`, `sv_ents.c:410-416`). OWNERS
lets the reader apply those rules per watched POV.

| off | size | field |
|---|---|---|
| 0 | 4 | u32 tick |
| 4 | 4 | f32 time |
| 8 | 1 | u8 flags: bit0 FULL (the union of all OWNERS records of this tick lists all current non-zero pairs; anything unlisted is 0), bit1 CONT (another OWNERS record with the same tick follows) |
| 9 | 2 | u16 count (0..13116) |
| 11 | 5 x count | entries |

At most 13,116 entries fit one record (floor((65600 - 16) / 5); 16 + 13117 x 5 = 65601 is one byte over the limit). A FULL set can be larger: up to 4 kinds x 32767
entities. So the writer chains records with `CONT`, like POV.

Entry: `u16 entnum`, `u8 kind`, `u16 owner_entnum` (0 = cleared).

| kind | engine field | reader rule when watching POV entity P |
|---|---|---|
| 0 | `viewmodelforclient` | draw only if owner == P (entity has `RENDER_VIEWMODEL`) |
| 1 | `exteriormodeltoclient` | hide when owner == P and the view is first-person |
| 2 | `drawonlytoclient` | draw only if owner == P |
| 3 | `nodrawtoclient` | hide if owner == P |

Only entities sent as legacy E5 entities (`ACTIVE_NETWORK`) are listed; CSQC entities carry ownership in
their QC payload (QC section). Emitted when any pair changes, FULL on tick 0 and keyframe ticks; a
record with `FULL` and count 0 is allowed.

### 5.8 FOOTER (0x7F)

Fixed: L = 32, record size 48, `len_and_flag` = `0x80000020`, angles 0.

| off (payload) | size | field |
|---|---|---|
| 0 | 4 | "MVD1" |
| 4 | 1 | u8 type = 0x7F |
| 5 | 1 | u8 version_major = 1 |
| 6 | 2 | u16 reserved = 0 |
| 8 | 8 | u64 idx_offset (offset of the first IDX record) |
| 16 | 4 | u32 key_count (total IDX entries) |
| 20 | 4 | f32 start_time |
| 24 | 4 | f32 end_time (time of the last recorded tick) |
| 28 | 4 | "1DVM" (0x31 0x44 0x56 0x4D) |

Reader check from EOF: file size >= 48; read the last 48 bytes; `len_and_flag == 0x80000020`; payload
starts with "MVD1", type 0x7F, ends with "1DVM"; then either `key_count == 0 && idx_offset == 0`
(terminated file without keyframes: the stop happened before tick 0; reader prescans / plays linearly),
or `idx_offset < filesize - 48` and the record at `idx_offset` is an IDX record with `first == 0`.
Anything else = unterminated file.

---

## 6. Base stream (what stock engines see)

### 6.1 csprogs embedding
If the server has CSQC progs, right after HDR the writer emits the same records `SV_SendServerinfo`
writes into per-client demos (`sv_main.c:841-852`): `MakeDownloadPacket(sv.csqc_progname,
svs.csqc_progdata, sv.csqc_progsize, sv.csqc_progcrc, k, &sb, sv.protocol)` for k = 0, 1, ... with
`sb.maxsize = NET_MAXMESSAGE` (`csprogs.c:940-976`): one `cl_downloadbegin` stufftext record, n
`svc_downloaddata` records, one `cl_downloadfinished` stufftext record. Embedded exactly once per file.

### 6.2 Join-state stream (used at file start and inside every KEY)

Built by `SV_MVDemo_WriteJoinState` (01, section 11). Message order (one batch per line group; a batch
never exceeds 65536 bytes; the writer starts a new record/part only between messages):

1. `svc_print "\nServer: <engineversion> (progs <crc> crc)\n"` (cosmetic parity with `sv_main.c:806-808`)
2. if CSQC: `svc_stufftext "csqc_progname <name>\n"`, `"csqc_progsize <n>\n"`, `"csqc_progcrc <n>\n"`;
   then, exactly as `sv_main.c:855-859` does, `svc_stufftext "<SV_InitCmd>\n"` whenever
   `PRVM_GetString(SV_InitCmd)` is non-NULL (an empty global yields a lone `"\n"`; this matches live clients)
3. `svc_stufftext "cl_serverextension_download 2\n"` (`sv_main.c:866-867`)
4. `svc_serverinfo` with protocol, maxclients, game type, world message, **current** model and sound
   precache lists (`sv_main.c:879-897`)
5. `svc_cdtrack`, `svc_setview R` (u16), `svc_signonnum 1` (`sv_main.c:899-910`)
6. **new batch**: `sv.signon` bytes (current content, `sv_user.c:47`) - one batch by itself (it can be up
   to 65536 bytes)
7. **new batch**: `svc_signonnum 2`, `svc_time`, `svc_updatename/updatefrags/updatecolors` for every
   active slot, `svc_lightstyle` for every non-empty style, the four `svc_updatestat` messages,
   `svc_setangle` (R's `angles`), `svc_clientdata` for R, `svc_signonnum 3` (`sv_user.c:118-196`). Split
   into further batches between messages if larger than 65536 (255 slots x ~140 bytes + 64 styles).
8. Optional: bytes the QC recorder-join hook wrote to R (01, section 11.3).
9. KEY only: entity batches, each `svc_time` + entity/stat data (E5 stats, `svc_csqcentities`,
   `svc_entities`), repeated until nothing is pending (max 64 batches).

At file start, items 1-7 are base records; item 8 lands in tick 0's reliable record; the entity data
comes from the normal tick 0 datagram. `Curl_SendRequirements` output is deliberately omitted.

### 6.3 Tick group (normative order)

For each recorded server frame:

```
1. REL      0..n base records   reliable svc bytes for "everyone" (captured sv.reliable_datagram,
                                 broadcast prints, lightstyles) + bytes QC addressed to R.
                                 Split only at message boundaries, each <= 65536.
2. DGRAM    1 base record       svc_time, svc_clientdata(R), queued broadcast unreliables up to 32768
                                 bytes, then SV_WriteEntitiesToClient output (stats, CSQC, E5).
3. UNREL    0..n base records   broadcast unreliables that did not fit into DGRAM (no svc_time).
4. KEY      1..n MVD records    only on keyframe ticks (always on tick 0).
5. OWNERS   0..n MVD records    FULL on tick 0 / keyframe ticks, CONT chains.
6. ROSTER   0..n MVD records    FULL on tick 0 / keyframe ticks, CONT chains.
7. POV      0..n MVD records    FULL on tick 0 / keyframe ticks, CONT chains.
8. PRIV     0..n MVD records    ascending slot; per slot old generation before new (5.4).
```

- Ticks in which `sv.time` did not advance (server paused) are normally not recorded. There is one
  exception: the final tick written when a stop was requested during a pause (01 section 10 step 2). That
  tick may have the same `time` as the tick before it. Readers must accept equal consecutive times
  (`svc_time` is non-decreasing, not strictly increasing).
- REL may be empty and then emits no record. DGRAM is always emitted.
- `time` in all MVD records of the group = the DGRAM `svc_time` value.
- The base-record angle field is R's `v_angle` (0 0 0 unless QC moves R).

### 6.4 End of stream
Immediately before the trailer: one base record with the single byte `svc_disconnect` (0x02), as
`SV_StopDemoRecording` does (`sv_demo.c:66-67`). Stock engines stop reading there.

### 6.5 CSQC payload markers inside the base stream (informative; owned by `03-qc-server-audit.md` 2.3)
The base stream is ordinary svc data, but Xonotic's server QC writes recorder-only variants of some CSQC
messages. They need no engine support and are listed here so that tools (`tools/mvdemo_dump.py`) and
readers know them:
- inside `svc_csqcentities`, a linked-entity message whose first byte (the type id) is `0x00`
  (`NET_MV_PREFIX`) is followed by the real type id, the debug guard marker (only in `!NDEBUG` builds), an
  "MV block" with owner/recipient information, and then the unchanged payload;
- a `svc_temp_entity` whose first byte is `0xFF` (`NET_MV_TE_PREFIX`) is followed by `u16 hide_entnum`,
  the real temp-entity id, and the unchanged body ("show in every POV except hide_entnum");
- `_ENT_CLIENT_INIT` with the prefix carries `u8 qc_version, u8 maxclients` (QC MV-block version,
  independent of `HDR.version_*`).
Live clients never receive either marker.

---

### 6.6 Timeline events (informative; written by `server/mvdemo.qc`, read by `client/mvdemo_events.qc`)

The game code writes timeline events into the base stream as `svc_stufftext` comment lines, which every client
ignores: `\n//MVEV1 <matchid> <tokens>\n`. `<matchid>` is `-` if the match id has other characters than
`[A-Za-z0-9._-]`. A line is written at the end of each server frame with events. Tokens are separated by spaces,
times are server times; a reader ignores tokens it does not know.

| Token | Meaning |
|---|---|
| `j:<time>:<entnum>` | a player joined that slot (all present ones at the start) |
| `k:<time>:<attacker>:<victim>` | death; attacker 0 = none or self |
| `s:<time>:<start>` | the match start time was set to `<start>` |
| `d:<name>:<a\|p>:<r>:<g>:<b>:<label>[:<icon>]` | definition of a server-defined event, before its first use; `a` = shown always, `p` = only for the player who did it; `_` in the label = space; icon = name of a HUD skin picture to draw instead of a colored line |
| `e:<time>:<name>:<entnum>` | a server-defined event; entnum 0 = nobody. Without a definition it is ignored |
| `end` | alone on the last line if QC stopped the recording; lets a reader stop scanning. May be missing |

Files before 2026-12-19 have the `j`, `k` and `s` tokens in one block at the end of the file, and none if the
recording was not stopped by the match end.

## 7. Identity and lifetime

### 7.1 Generation
`generation` is a u16 per slot, incremented (skipping 0) every time `SV_ConnectClient` initialises the
slot (humans and bots, `sv_main.c:954`). It does not change across map changes for the same occupant.
`(slot, generation)` identifies one occupant within a file. Readers must key all per-player state by it
and drop state when ROSTER reports DISCONNECT or a different generation.

### 7.2 Which slots have a POV
A slot has a POV in a tick iff `client->active && (client->begun || client->clientconnectcalled)` and
its edict is not free. Bots qualify (spawnclient sets `begun`, `sv_main.c:1006-1007`, `svvm_cmds.c:2750-2753`).
Connecting humans that have not reached `ClientConnect` have a ROSTER entry but no POV.

### 7.3 The recorder entity R
- R is an engine-allocated edict, never a client slot, never networked (no model, no SendEntity), so
  it never appears as a player entity. Base stream `svc_setview R` makes stock and patched clients set
  `cl.viewentity = cl.realplayerentity = R` (`cl_parse.c:4005-4013`), thus CSQC `player_localnum = R-1`
  (`csprogs.c:1121`).
- For DP protocols the player number is **not** taken from the `svc_serverinfo` byte (that path,
  `cl_parse.c:1749`, is QuakeWorld only), so there is **no 128 cap**; R may be any edict number < 32768.
- Because the server calls every viewer-dependent QC function with `to = R` and the client computes
  `islocalplayer = (entnum == player_localnum + 1)` (`QC: lib/csqcmodel/cl_model.qc:242`), no player is
  "local" on either side and the CSQCModel wire layout (`QC: common/csqcmodel_settings.qh:74-77`) stays
  consistent. (The patched csprogs additionally reads the transmitted `psf & ISPLAYER_LOCAL` bit instead,
  03 section 5.1 / 04 section 6, so the layout no longer depends on the client's guess at all.) Readers
  must never change `player_localnum` / `realplayerentity` during playback; `cl.viewentity`
  (`player_localentnum`) may follow the watched POV (02 section 9.1).
- `cl.playerentity` stays 0 for the whole playback (`cl_parse.c:4015-4016` only accepts 1..maxclients).
  Stock engines then read `cl.scores[-1]` in `cl_collision.c:310/534/785`. That is one whole
  `scoreboard_t` (~1.5 KB) *before* the allocation, so it lands in neighbouring heap memory, not in the
  `Mem_Alloc` header. It is undefined behaviour that does not crash in practice (heap memory is readable),
  but it shows up under ASan. Patched readers guard it (01 D13).
- Stock engines + `csqc_usedemoprogs 0` (non-default) run the locally installed csprogs instead of the
  embedded one. If the QC section changes any SendEntity payload layout when `to == R`, an older local
  csprogs misparses the stream. Only the default (`csqc_usedemoprogs 1`) is supported for these files.
- Stock engines draw every legacy entity flagged `RENDER_VIEWMODEL` as a view model (01 section 6.3 sends
  all of them). In Xonotic that is the muzzle-flash entity of every player
  (`QC: server/weapons/weaponsystem.qc:676`). Stacked muzzle flashes on stock playback are a known
  cosmetic defect.

---

## 8. Reader procedures (normative behaviour)

### 8.1 Detect
After the cdtrack line, read the first record. If it is an MVD HDR with `version_major == 1`, the file is
multiview. Otherwise it is an ordinary demo.

### 8.2 Index
1. Check the FOOTER (section 5.8). If valid, read IDX records starting at `idx_offset` until `LAST`.
   `cl_demo_length = end_time - start_time`.
2. Else prescan (8.3).

### 8.3 Prescan (unterminated or damaged files)
Read records from just after HDR. For each record: stop if fewer than 16 bytes remain, if
`L > limit` for its kind (section 3.1), or if fewer than L payload bytes remain. For an MVD KEY with
`part == 0` add `{tick, time, offset}` to the index; track the last POV/KEY time and the last DGRAM
`svc_time` (first byte 0x07 = `svc_time` followed by f32) as `end_time`. The last complete record is the
playable end; the partial tail is ignored. A keyframe whose LAST part is missing is removed from the index.

### 8.4 Seek to time T
Pick the last index entry with `time <= T` (or the first entry if T is earlier). Reset the client
(`cls.signon = 0`, client section), `FS_Seek` to its `offset`, parse KEY parts in order, then continue
reading records unpaced until the first DGRAM whose `svc_time >= T`.

### 8.5 Limits a reader must enforce
| Limit | Value | Action if violated |
|---|---|---|
| base record L | 1..65536 | treat as end of playable data |
| MVD record L | 5..65600 | treat as end of playable data |
| POV/ROSTER/PRIV slot | < HDR.maxclients | ignore entry / record |
| ROSTER count | <= 510 per record | stop parsing that record |
| OWNERS count | <= 13116 per record | stop parsing that record |
| stats index | < 256 | stop parsing that record |
| KEY part svc length | 1..65536 | discard keyframe |
| IDX count per record | 1..4000 | ignore index, prescan |

---

## 9. Versioning

- `version_major` changes for any incompatible change: new POV fieldbits, a different stats coding, a
  different tick group order, KEY semantics.
- `version_minor` changes for compatible additions: new MVD record types (0x08..0x7E), new trailing
  fields at the end of HDR, IDX or FOOTER-adjacent records. Readers ignore unknown types and trailing
  bytes of known types; arrays (POV, ROSTER, OWNERS, IDX entries) are never extended in a minor version.
- The magic stays "MVD1" for major 1. A major 2 would use "MVD2".

---

## 10. Size expectations (to be measured, see 01 section 16)

| Component | Estimate at 64 Hz, 16 active players |
|---|---|
| base stream (unculled spectator) | 15-40 KB/s |
| POV (origin+angles+velocity change every tick, few stats) | 16 x 64 x ~45 B = ~46 KB/s; ~23 KB/s with `sv_mvdemo_framedivisor 2` |
| ROSTER/PRIV/OWNERS | < 1 KB/s |
| KEY every 5 s (~60-150 KB each) | 12-30 KB/s |
| Total | ~75-120 KB/s, 90-140 MB per 20 min |

The built-in download is capped at 1 GiB by both sides (`sv_main.c:1350`, `CL_DownloadBegin_f` in `cl_parse.c`);
the writer stops at `sv_mvdemo_maxsize` (default 1000 MiB).
