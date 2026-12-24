# 02 – Engine playback side of multiview demos (DarkPlaces client)

> **Change 2026-12-18:** the in-game download of match demos was removed: `sv_allowdownloads_mvdemo`, the client's dlcache handling of match demos, `cmd mvdemo_list`, `cl_cmd mvdemo_announce`, `mvdemo_download` and `cl_mvdemo_autodownload`. Server operators host `sv_mvdemo_dir` by HTTP themselves; with `sv_mvdemo_url` set, the server prints the download URL to the players at match end (`sv_mvdemo_announce`). The engine still refuses a download of a recording in progress (`.part`, the file being recorded, Win32 alias names, anything under `sv_mvdemo_partdir`) when `sv_allowdownloads 1`; recordings in progress are written to `sv_mvdemo_partdir` (default `demos/mv-recording`), which must not be served, and moved into `sv_mvdemo_dir` when they stop (01 section 13.2). Text below about the removed parts describes the earlier design.

> **Change 2026-12-24:** the playback controls that work for any demo (speed, pause and sound pause, the prescan for the length, seeking by restart and fast-forward, the end-of-demo pause, the read-only cvars `cl_demo_time` / `cl_demo_length` / `cl_demo_seeking` / `cl_demo_seektarget` / `cl_demo_paused`, `demo_info` and `demo_statehash`) moved to `cl_demo_play.c` / `cl_demo_play.h`, documented in `doc/demo-playback.md`. Their state is `demoplay` there (seek states `DEMOSEEK_NONE/PENDING/FF`); the end pause applies to every demo started with `playdemo`. `cl_mvdemo.c` keeps what this spec describes for multiview files and is called from the generic code at fixed points: `CL_MVDemo_Open` / `OpenDone` / `PrescanRecord` (header, trailer, keyframe index, section 6), `CL_MVDemo_SeekToKey` / `SeekRestart` / `SeekRetry` / `SeekReady` / `SeekFinish` (keyframe seeks, section 13; reading a KEY is `mvd.seek_in_key` while `demoplay.seekstate` is `DEMOSEEK_FF`), `CL_MVDemo_OnMapChange`, and the multiview parts of the cvars, `CL_Demo_Frame`, `demo_info` and `demo_statehash`. Where the sections below name `mvd` fields or functions for the generic part (`mvd.seekstate`, `mvd.start_time`, `CL_MVDemo_Open(f, data_start)`, `CL_MVDemo_OnServerinfo`, `CL_MVDemo_NoteCSProgs`, ...), read the `demoplay` / `CL_Demo_` counterpart.


Status: implementation spec. Engine tree: darkplaces (base `d93f9c42`).
Every `file:line` below was checked against that tree. Lines drift as patches land, so each hook also names its function and the statement it sits next to.

This section covers the client: reading a multiview (MV) file, per-slot state, applying the selected point of view (POV), per-viewer entity visibility (OWNERS), speed, pause, seek, skip, end of demo, the cvars that CSQC reads, and the engine half of demo download.

**The byte format is owned by `00-format.md` ("00"), which is normative.** Section 2 here only lists what the reader does with each 00 structure. If 00 and this file disagree, 00 wins. The writer is `01-engine-recorder.md` ("01"); QC server is "03"; QC client/UI is `04-qc-client-ui.md` ("04").

Verification log (adversarial review, 2026-12-16): the first draft of this file had its own wire layout (different HDR, POV, KEY, IDX layouts, no OWNERS, no FOOTER, POV-before-datagram tick order). It was rewritten against 00. See section 21 for the list of corrections.

---

## 0. Corrections to earlier exploration that affect playback

1. **`cl.realplayerentity` for DP protocols comes from the first `svc_setview`** (`cl_parse.c:4012-4013`), not from serverinfo. The serverinfo player-number byte the CRITIC cites (`cl_parse.c:1746-1749`) sits inside the `PROTOCOL_QUAKEWORLD` branch only. The DP branch (`cl_parse.c:1810+`) has no player byte, so there is no 128 cap (00 section 7.3 agrees). 04 §1/§5.1/§6.3 agree.
   `SV_SendServerinfo` writes `svc_setview` before `svc_signonnum 1` (`sv_main.c:905-910`), and `CL_VM_Init` runs later from `cl_begindownloads` (`cl_parse.c:532-537`). So `player_localnum = cl.realplayerentity - 1` (`csprogs.c:1121`) is the recorder's entnum minus 1.
   This reader goes further: in MV mode it forces `cl.realplayerentity = hdr.recorder_entnum` whatever a setview says (section 9.4), so a KEY or PRIV setview can never change the csqcmodel `islocalplayer` layout.
2. `CL_ReadDemoMessage` ignores the return value of the 4-byte length read (`cl_demo.c:255`). At EOF, `cl_message.cursize` keeps its old value, which can include bit 31 from a previous side record, so the loop can spin forever skipping. Fixed in section 7.
3. Demo progs: after the first playback, the embedded csprogs is either written to `dlcache/csprogs.dat.<size>.<crc>` or matched to an existing file (`cl_parse.c:1423-1446`). So re-running `CL_VM_Init` during a seek finds it again. For safety, this spec also keeps a private copy (section 13.6).

---

## 1. Overview

```
CL_Frame (cl_main.c:2802)
  cl.time += clframetime * host_timescale * cl_demo_speed        (section 12)
  CL_ReadDemoMessage (cl_demo.c:187)                              (section 7)
     CL_Demo_SeekPlan()           consumes a pending demo_seek    (section 13)
     loop over records:
       paced stop: only before a BASE record; MVD records that
                   follow the datagram are drained first          (section 7.1)
       bit31 + "MVD1" -> CL_MVDemo_ReadSideRecord()               (section 8)
            HDR / POV / ROSTER / OWNERS -> state in `mvd` (cl_mvdemo.c)
            PRIV (watched slot) -> CL_ParseServerMessage in restricted mode (section 10)
            KEY  -> skipped, or parsed as svc stream while seeking
            IDX / FOOTER -> skipped (read at open time)
       other bit31  -> skipped (unchanged)
       normal record -> CL_ParseServerMessage (base stream)
  CL_Demo_Frame()  NEW  POV resolve, viewentity, stats overlay, read-only cvars, sound pause
  CL_UpdateWorld -> CL_LerpPlayer -> CL_MVDemo_LerpPlayer() (view angles/punch/vel from POV)
                 -> CL_UpdateNetworkEntities / CL_RelinkNetworkEntities: OWNERS filter (section 9.6)
  CL_UpdateScreen -> CSQC_UpdateView -> CSQC_SetGlobals (pmove_org/pmove_vel from POV)
```

All new logic goes in **`cl_mvdemo.c` / `cl_mvdemo.h`** (new). The other files get small guarded hooks. Every hook is a no-op unless `mvd.active` is set (a valid MV HDR was seen) or a seek is running (any demo). Legacy demos keep today's code paths.

---

## 2. What the reader does with each 00 structure

Container: stock DP `.dem` (00 section 3). Framing `[i32 len_and_flag][3×f32 angles][payload]`; bit 31 = `DEMOMSG_CLIENT_TO_SERVER` (`quakedef.h:178`). MVD records = bit 31 set and payload starting with `"MVD1"` + `u8 type` (00 section 4). All integers little-endian. `MSG_ReadShort` returns a signed value, so every u16 is read as `(unsigned short)MSG_ReadShort(sb)`. There is no `MSG_ReadLong64`: a u64 is read as two `MSG_ReadLong` (low, high) combined into `fs_offset_t`, and rejected if the high word is not 0 and `fs_offset_t` is 32-bit.

### 2.1 Size limits enforced by the reader (00 sections 3.1 and 8.5)
| kind | accepted L | outside the range |
|---|---|---|
| base record | 1 ..= 65536 (`cl_message.maxsize`, `netconn.c:73,4190-4191`) | linear play: today's `CL_DisconnectEx` (`cl_demo.c:263-268`); prescan: end of playable data |
| MVD record | 5 ..= 65600 (`MVD_MAX_RECORD_PAYLOAD`) | end of playable data (prescan), skip with warning (linear) |
| foreign bit31 record (no `"MVD1"`) | any | skipped with `FS_Seek`, as today |

MVD bodies are read into a dedicated buffer `mvd_recbuf[65600]` (file-static, BSS, 65,600 bytes) wrapped in a `sizebuf_t mvd_rec` and decoded with the `MSG_Read*(&mvd_rec)` helpers. They are **not** read into `cl_message`, because 65600 > `cl_message.maxsize`. Only the svc bytes of PRIV (≤ 65472) and KEY (≤ 65536) are copied into `cl_message` for `CL_ParseServerMessage` (sections 10.1, 13.4).

### 2.2 Types and reader action
| type | 00 section | reader |
|---|---|---|
| 0x01 HDR | 5.1 | first record. `version_major == 1` → MV mode; else play as a plain demo (section 17). Fields used: `flags`, `maxclients`, `recorder_entnum`, `protocol` (informational), `tick_interval`, `keyframe_interval`, `start_time`, `num_stats` (must be ≤ 256, else not MV), strings `matchid`, `map` (the others are kept for `demo_info`). Trailing bytes ignored. |
| 0x02 POV | 5.2 | section 8.2 |
| 0x03 ROSTER | 5.3 | section 8.3 |
| 0x04 PRIV | 5.4 | section 10 |
| 0x05 KEY | 5.5 | skipped in linear play; section 13.4 while seeking |
| 0x06 IDX | 5.6 | read once at open via the FOOTER (section 6.3); skipped in linear play |
| 0x07 OWNERS | 5.7 | section 8.4 and 9.6 |
| 0x7F FOOTER | 5.8 | read once at open; skipped in linear play |
| other | – | skipped (00 section 4: readers must skip unknown types) |

### 2.3 Tick group order and what it means for pacing (00 section 6.3)
`REL* DGRAM UNREL* KEY* OWNERS? ROSTER? POV* PRIV*` per recorded server frame. `DGRAM` starts with `svc_time t`; every MVD record of the group carries the same `time` t.

Consequence: the MVD records for tick t come **after** the datagram with `svc_time t`. Stock pacing (`cl_demo.c:240-244`) stops right after that datagram because `cl.time < cl.mtime[0] = t`, which would leave POV(t), PRIV(t) and OWNERS(t) unread for a whole client frame while the entities already interpolate towards t. The reader therefore **drains** MVD records before honouring a paced stop (section 7.1). `UNREL` base records (rare: only when broadcast unreliables overflow a datagram) still stop the drain; in such a tick POV(t) is applied one client frame late. This is accepted.

### 2.4 Keyframes (00 sections 5.5, 6.2, 8.4)
- A KEY is a run of KEY records `part = 0,1,…` with the same `key_id`, last one flagged `LAST`, nothing interleaved. Body header 15 bytes (`key_id u32, tick u32, time f32, part u16, kflags u8`), then svc bytes of length `L - 20`, 1..65536.
- `key_id` starts at **0** for the KEY at tick 0 (00 section 6.3: KEY "always on tick 0"). Key ids are not used as a sentinel by this reader; the implicit "restart from file start" entry is a separate `kind` (section 4.2).
- The svc parts concatenated are a full join stream (serverinfo .. signonnum 3) plus entity batches, each starting with `svc_time Tk`. The first `svc_entities` brings the client to signon 4 (`cl_parse.c:4256-4258`).
- KEY carries **no** POV/ROSTER/OWNERS bodies. The FULL ROSTER, FULL OWNERS and FULL POV chain of the keyframe tick follow the LAST KEY part as ordinary top-level records (tick-group positions 5-7). The seek therefore continues reading after the KEY until those are consumed (section 13.5).

### 2.5 Trailer (00 sections 3, 5.6, 5.8)
`… DGRAM(last) [svc_disconnect base record] IDX+ FOOTER`. FOOTER is a fixed 48-byte record at EOF holding `idx_offset`, `key_count`, `start_time`, `end_time`. IDX records hold `{u32 tick, f32 time, u64 offset}` entries, `key_id == index`, chained with `first`/`count`/`LAST`.

---

## 3. New files and build

- `cl_mvdemo.h`, `cl_mvdemo.c`. Add `	cl_mvdemo.o \` to `makefile.inc` after `	cl_demo.o \` (line 26), and `<ClCompile Include="cl_mvdemo.c" />` to `darkplaces-sdl2-vs2019.vcxproj` after line 199 (`cl_demo.c`). There is no CMakeLists.txt in this tree.
- `client.h`: `#include "cl_mvdemo.h"` near the end, after `client_state_t`. It needs `MAX_CL_STATS` and `MAX_VM_STAT` from `qstats.h` (lines 7 and 29).
- `CL_MVDemo_Init()` is called from `CL_Demo_Init` (`cl_demo.c:737`) after the existing registrations (after `:751`).

---

## 4. Client state

### 4.1 Lifetime rule
None of the MV or seek state lives in `cl` or `cls`.
- `cl` is wiped by `CL_ClearState` (`cl_main.c:125-134`: `CL_VM_ShutDown`, `Mem_EmptyPool(cls.levelmempool)`, `memset(&cl,0)`). That runs on every `svc_serverinfo` (`cl_parse.c:1713`), which means on every KEY-based seek.
- `cls.demoplayback`, `cls.timedemo` and `cls.demopaused` are reset by `CL_DisconnectEx` (`cl_main.c:465`), `cls.signon` at `:464`.

State lives in a file-static `cl_mvdemo_t mvd` in `cl_mvdemo.c`. Its arrays come from a dedicated pool `mvd.pool = Mem_AllocPool("mvdemo", 0, NULL)`, created in `CL_MVDemo_Init` and emptied in `CL_MVDemo_Close`. User-facing settings are cvars, which survive everything.

### 4.2 Structures (byte sizes assume 4-byte int/float; `float[3]` is used on purpose so `vec_t == double` builds keep the same layout)

```c
#define MVD_MAGIC               "MVD1"
#define MVD_FOOTER_MAGIC        "1DVM"
#define MVD_VERSION_MAJOR       1
enum { MVD_HDR = 0x01, MVD_POV = 0x02, MVD_ROSTER = 0x03, MVD_PRIV = 0x04,
       MVD_KEY = 0x05, MVD_IDX = 0x06, MVD_OWNERS = 0x07, MVD_FOOTER = 0x7F };
#define MVD_MAX_RECORD_PAYLOAD  (NET_MAXMESSAGE + 64)   // 65600, 00 section 3.1
#define MVD_FOOTER_SIZE         48
#define MVD_IDX_MAX_PER_RECORD  4000
#define MVD_POV_STAT_LIMIT      MAX_VM_STAT             // 220 (qstats.h:29): [0,220) follow the POV, [220,256) movevars from base
#define MVD_MAX_SLOTS           255
#define MVD_SNAP_DIST           256.0f                  // origin jump per tick above which the view does not lerp

// POV fieldbits (00 section 5.2)
#define MVD_POVF_ORIGIN    0x0001
#define MVD_POVF_VIEWOFS   0x0002
#define MVD_POVF_VANGLE    0x0004
#define MVD_POVF_VELOCITY  0x0008   // 3 x i16
#define MVD_POVF_PUNCHANG  0x0010
#define MVD_POVF_PUNCHVEC  0x0020
#define MVD_POVF_POVFLAGS  0x0040   // u16
#define MVD_POVF_DAMAGE    0x0080   // event: u8 save, u8 take, 3 x f32 from
#define MVD_POVF_STATS     0x0100   // stats block 5.2.1
#define MVD_POVF_VIEWENT   0x0200   // u16
#define MVD_POVF_ENTRYFULL 0x8000
#define MVD_POVREC_FULL    0x01     // record flags
#define MVD_POVREC_CONT    0x02
// POVFLAGS
#define MVD_PF_ONGROUND 0x01
#define MVD_PF_INWATER  0x02
#define MVD_PF_SNAP     0x04
#define MVD_PF_BOT      0x08
#define MVD_PF_BEGUN    0x10
// ROSTER
#define MVD_RF_FULL        0x01
#define MVD_REV_STATE      0
#define MVD_REV_CONNECT    1
#define MVD_REV_DISCONNECT 2
#define MVD_REV_CHANGE     3
#define MVD_CF_BOT      0x01
#define MVD_CF_BEGUN    0x02
#define MVD_CF_OBSERVER 0x04
// OWNERS kinds
enum { MVD_OWN_VIEWMODEL = 0, MVD_OWN_EXTERIOR = 1, MVD_OWN_DRAWONLY = 2, MVD_OWN_NODRAW = 3, MVD_OWN_KINDS = 4 };

typedef struct mvd_povsample_s           // 80 bytes
{
	float time;                           //  4  absolute svc time this sample is valid at
	float origin[3];                      // 12
	float view_ofs[3];                    // 12
	float v_angle[3];                     // 12
	float velocity[3];                    // 12
	float punchangle[3];                  // 12
	float punchvector[3];                 // 12
	unsigned short povflags;              //  2  MVD_PF_*
	unsigned short pad;                   //  2
} mvd_povsample_t;

typedef struct mvd_slot_s                 // 1328 bytes; 255 slots = 338,640 bytes
{
	unsigned char active;                 //   1  occupied per ROSTER
	unsigned char cflags;                 //   1  MVD_CF_*
	unsigned char colors;                 //   1
	unsigned char npov;                   //   1  0 = no POV state, 1 = one sample, 2 = two samples
	unsigned short generation;            //   2
	unsigned short viewent;               //   2  effective view entity: VIEWENT field or watched-slot PRIV setview; 0 = slot+1
	float team;                           //   4  raw edict team
	unsigned char seen_in_full;           //   1  scratch for FULL POV chains
	unsigned char pad[3];                 //   3
	char name[128];                       // 128  MAX_SCOREBOARDNAME (qdefs.h:44)
	mvd_povsample_t s[2];                 // 160  s[0] newest, s[1] previous
	int stats[MAX_CL_STATS];              // 1024 absolute values (00 5.2.1)
} mvd_slot_t;

typedef enum { MVD_KEYKIND_KEY = 0, MVD_KEYKIND_RESTART = 1 } mvd_keykind_t;
typedef struct mvd_key_s                  // 24 bytes
{
	float time;                           // 4  absolute svc time
	unsigned int tick;                    // 4
	unsigned int key_id;                  // 4  == index in the 00 index; unused for RESTART
	unsigned int kind;                    // 4  mvd_keykind_t
	fs_offset_t offset;                   // 8  record start (length field)
} mvd_key_t;

typedef enum { MVSEEK_NONE, MVSEEK_PENDING, MVSEEK_KEY, MVSEEK_FF } mvd_seekstate_t;

typedef struct cl_mvdemo_s
{
	mempool_t *pool;

	// ---- per file: set by CL_MVDemo_Open, cleared by CL_MVDemo_Close ----
	qbool open;                 // a demo file is attached
	qbool active;               // a valid MV HDR (version_major 1) was parsed: multiview mode
	int version_major, version_minor, hdrflags, maxclients, recorder_entnum, protocol;
	float tick_interval, keyinterval;
	float start_time, end_time; // absolute svc times; end_time 0 = unknown
	qbool times_valid;          // start/end known and monotonic
	char matchid[64], mapname[64], hostname[128], engine[128], date_utc[32]; // truncated copies
	fs_offset_t data_start;     // file offset just after the cd-track line (= HDR record start)
	fs_offset_t file_end;       // end of playable data: FOOTER idx_offset, prescan end, or file size
	mvd_key_t *keys; int numkeys, maxkeys;   // keys[0] = RESTART {start_time, data_start}; then KEYs by time
	qbool seekable;             // false: timedemo, or a mid-file serverinfo was seen
	qbool seen_serverinfo;      // first svc_serverinfo of linear playback seen
	unsigned char *csprogs; fs_offset_t csprogs_size; // section 13.6

	// ---- match state: reset by CL_MVDemo_ResetMatch (open, KEY start, restart) ----
	mvd_slot_t *slots;          // [maxclients]
	unsigned short (*owners)[MVD_OWN_KINDS]; // [MAX_EDICTS] owner entnum per kind, 0 = none (262,144 bytes)
	int numowners;              // count of non-zero pairs; 0 = OWNERS filter skipped entirely
	unsigned int pov_full_tick; qbool pov_full_open; // FULL POV chain tracking (8.2)
	unsigned int roster_synced_tick; // tick of the last FULL ROSTER (8.3)
	qbool synced;               // a FULL ROSTER and a complete FULL POV chain were parsed since ResetMatch
	int basestats[MVD_POV_STAT_LIMIT]; // the recorder's own stats from the base stream
	int base_viewentity, base_playerentity; // what a base svc_setview would have set

	// ---- view selection ----
	int pov;                    // effective slot index, or -1 = freecam
	int pov_serial;             // ++ on every effective change; mirrored to cl_demo_pov_serial
	qbool pov_autopicked;       // cl_demo_pov_auto already used in this playback
	qbool pov_cvar_guard;       // set while the engine writes cl_demo_pov
	float view_origin[3], view_velocity[3]; // lerped this frame, for CSQC_SetGlobals
	qbool view_valid;

	// ---- PRIV parsing ----
	int priv_slot;              // >= 0 only while parsing a PRIV payload

	// ---- seek (any demo) ----
	mvd_seekstate_t seekstate;
	qbool seek_pending; double seek_pending_rel; qbool seek_pending_isrel; // from demo_seek
	double seek_target;         // absolute svc time
	int seek_key;               // index into keys[] being loaded
	unsigned int seek_key_nextpart;
	int pending_frames;         // frames spent in MVSEEK_PENDING
	double slice_start;         // Sys_DirtyTime() at the start of this frame's slice
	qbool at_end;               // end-of-demo pause is active
	qbool autopaused_at_end;
	qbool sound_paused;         // last value passed to S_PauseGameSounds

	// ---- cvar mirror cache (to call Cvar_SetQuick only on change) ----
	char cv_time[32], cv_slots[4096];
	int cv_seeking, cv_paused;
} cl_mvdemo_t;

static unsigned char mvd_recbuf[MVD_MAX_RECORD_PAYLOAD]; // 65,600 bytes BSS
static sizebuf_t mvd_rec;                                // data = mvd_recbuf, maxsize = sizeof
```

Global flags read by sound, particle and decal code. They are declared `extern` in `cl_mvdemo.h` and defined in `cl_mvdemo.c`:
```c
extern qbool cl_demo_suppress_oneshot_sounds; // seeking, or speed >= cl_demo_speed_mute
extern qbool cl_demo_suppress_effects;        // seeking: particles, decals, light flashes, prints
```

`owners` is allocated only when `active` (in `CL_MVDemo_Open`), so legacy demos cost nothing.

### 4.3 Functions (in `cl_mvdemo.h`)
```c
void  CL_MVDemo_Init(void);
void  CL_MVDemo_Open(qfile_t *f, fs_offset_t data_start);   // from CL_PlayDemo
void  CL_MVDemo_Close(void);                                // from CL_StopPlayback
qbool CL_MVDemo_ReadSideRecord(unsigned int len, fs_offset_t recstart); // false = playback ended/paused, caller returns
qbool CL_MVDemo_NextIsSideRecord(void);       // peek: next record is a complete bit31 record before file_end
qbool CL_MVDemo_Active(void);                 // mvd.active
qbool CL_Demo_Seeking(void);                  // mvd.seekstate != MVSEEK_NONE
void  CL_Demo_SeekPlan(void);                 // top of CL_ReadDemoMessage
qbool CL_Demo_SeekStep(void);                 // in the paced check; true = stop reading this frame
qbool CL_Demo_End(fs_offset_t rewind_to);     // EOF or svc_disconnect; -1 = no rewind; true = handled (paused)
void  CL_Demo_Frame(void);                    // CL_Frame after CL_ReadDemoMessage
qbool CL_MVDemo_LerpPlayer(void);             // CL_LerpPlayer; true = handled
qbool CL_MVDemo_GetViewOrigin(vec3_t org, vec3_t vel); // CSQC_SetGlobals
qbool CL_MVDemo_RedirectStat(int i, int value);        // svc_updatestat(ubyte)
void  CL_MVDemo_BaseClientdataBegin(int *save);        // svc_clientdata wrapper; save = int[MVD_POV_STAT_LIMIT]
void  CL_MVDemo_BaseClientdataEnd(const int *save);
void  CL_MVDemo_OnSetview(int ent);           // svc_setview in MV mode (base, KEY or PRIV)
qbool CL_MVDemo_OnServerinfo(void);           // svc_serverinfo; false = abort
qbool CL_MVDemo_PrivAllowed(int cmd);         // restricted parse
qbool CL_MVDemo_PrivStuffAllowed(const char *text);
void  CL_MVDemo_NoteCSProgs(const unsigned char *data, fs_offset_t size); // cl_parse.c download catch
int   CL_MVDemo_EntityVisibility(int entnum); // section 9.6: 0 normal, 1 hide, 2 force RENDER_EXTERIORMODEL
qbool CL_MVDemo_IsMatchDemoPath(const char *name); // section 16
void  CL_MVDemo_ResetMatch(void);             // slots/owners/basestats/synced; keeps mvd.pov as the request
void  V_ApplyDamage(int armor, int blood, const vec3_t from); // view.c, split out of V_ParseDamage (9.7)
```

---

## 5. Cvars and commands (registered in `CL_MVDemo_Init`)

Names follow the contract 04 consumes (04 section 1). Where 04 and this section differ, the names here were changed to 04's.

| cvar | flags | default | meaning |
|---|---|---|---|
| `cl_demo_speed` | CF_CLIENT | 1 | playback speed. Callback clamps to [0.01, 64]. Reset to 1 by `CL_MVDemo_Open`. Applies to every demo, not to timedemo. |
| `cl_demo_skipstep` | CF_CLIENT\|CF_ARCHIVE | 10 | default step in seconds for `demo_skip` (also read by 04) |
| `cl_demo_pov` | CF_CLIENT | 0 | slot+1 (= entnum) to watch, 0 = freecam. Callback (section 11.4). Reset to 0 by Open. |
| `cl_demo_pov_auto` | CF_CLIENT\|CF_ARCHIVE | 1 | when the match state is first synced and `cl_demo_pov` is 0, pick the first selectable non-observer slot |
| `cl_demo_pov_follow` | CF_CLIENT | 1 | when the watched slot becomes unselectable: 1 = next player, 0 = freecam. 04 mirrors its `cl_mvdemo_follow_on_leave` into it. |
| `cl_demo_seekbudget` | CF_CLIENT\|CF_ARCHIVE | 0.02 | seconds of fast-forward work per rendered frame; at least one record is read per frame whatever the value |
| `cl_demo_seek_ffmax` | CF_CLIENT\|CF_ARCHIVE | 0 | forward seeks shorter than this fast-forward with no KEY load. 0 = `max(hdr.keyframe_interval, 5)`. |
| `cl_demo_endpause` | CF_CLIENT\|CF_ARCHIVE | 1 | MV demos pause on the last frame instead of disconnecting |
| `cl_demo_speed_mute` | CF_CLIENT\|CF_ARCHIVE | 4 | at speed ≥ this value, pause game sounds and drop one-shots. 0 = never. |
| `cl_demo_prescan` | CF_CLIENT\|CF_ARCHIVE | 1 | prescan legacy (non-MV) demos at open so they get a length and timeline |

Read-only cvars (`CF_CLIENT|CF_READONLY`), set only by the engine through `Cvar_SetQuick` (`cvar.c:436`; only `VM_cvar_set` (`prvm_cmds.c:838-842`) and the console `set` path check `CF_READONLY`). QC reads them with `cvar()`, `cvar_string()` or autocvars:

| cvar | value |
|---|---|
| `cl_demo_multiview` | 1 from `CL_MVDemo_Open` of an MV file (so before the first `CSQC_Init`) until Close; stays 1 across seeks; else 0 |
| `cl_demo_time` | `bound(cl.mtime[1], cl.time, cl.mtime[0]) - start_time`, `%.3f`. While a seek is pending or running it shows the seek target, so the timeline does not jitter. |
| `cl_demo_length` | `end_time - start_time` (`%.3f`), 0 = unknown |
| `cl_demo_seeking` | 0 idle; 1 seek accepted/pending or loading a KEY or restarting; 2 fast-forwarding. Non-zero from the moment `demo_seek` is accepted (the command handler sets it) until `SeekFinish`, including across the `CL_VM_ShutDown`/`CL_VM_Init` of a KEY load (section 13.3). 04 tests non-zero only. |
| `cl_demo_seektarget` | target of the pending/running seek, demo-relative, `%.3f`; 0 when idle |
| `cl_demo_paused` | mirror of `cls.demopaused` |
| `cl_demo_mvslots` | space-separated `entnum:generation:flags` of selectable slots (section 11.1), ascending entnum. flags: bit0 bot (`MVD_CF_BOT`), bit1 observer/spectator (`MVD_CF_OBSERVER`). Example `"1:3:0 2:1:1 5:7:2"`. At most 255 × 14 chars = 3570, fits `cv_slots[4096]`. |
| `cl_demo_keyframes` | space-separated KEY times relative to start (`%.2f`; RESTART entry excluded). If longer than 8000 chars, only every 2nd/4th/… key is listed (QC `tokenize` handles 16384-byte strings, `prvm_cmds.c:2659-2669`). |
| `cl_demo_mvmatchid` | HDR matchid |
| `cl_demo_mvstarttime` | HDR start_time: server time = this + `cl_demo_time`, also during a seek (when the svc time is that of the keyframe or fast-forward) |
| `cl_demo_pov_serial` | increments on every effective POV change, including engine fallbacks and seek completion. QC may reset view smoothing when it changes. |
| `cl_demo_pov_active` | entnum (slot+1) of the POV the engine **actually applied** for the current frame, 0 = freecam / none. Written only in `CL_Demo_Frame` (and by `CL_MVDemo_Open`/`Close`), never in the middle of `CSQC_UpdateView`. It differs from `cl_demo_pov` only while a request is pending (not yet selectable, or made during this frame's `CSQC_UpdateView`). 04 reads this one for "whose stats am I showing" (04 §4.2 step 5). |

Selectability is "occupied per ROSTER **and** has POV state" (11.1). Under 00's delta coding an idle player can go seconds without a POV entry, so no recency rule applies; 04 uses the list as published (04 §1 agrees).

Commands (`CF_CLIENT`):

| command | behaviour |
|---|---|
| `demo_seek <t>` | `t` is seconds, `m:ss` or `h:mm:ss`, demo-relative. A leading `+` or `-` makes it relative to the current target if a seek is pending/running, else to `cl_demo_time`. Sets `mvd.seek_pending` and `cl_demo_seeking 1`/`cl_demo_seektarget` immediately; the work happens in `CL_ReadDemoMessage`. |
| `demo_skip [n]` | `demo_seek +n`; `n` defaults to `cl_demo_skipstep`; a negative `n` skips back |
| `demo_speedup` / `demo_speeddown` | next value up or down the ladder `{0.125, 0.25, 0.5, 1, 2, 4, 8, 16}`, starting from the current `cl_demo_speed` (first ladder value strictly greater or strictly smaller; stays at the ends). Prints the new speed. |
| `demo_pov_next` / `demo_pov_prev` | next or previous selectable slot by entnum, with wrap. Skips observers unless the current POV is one. Freecam lies between the last and the first. For binds and tests; QC normally sets `cl_demo_pov` itself. |
| `demo_info` | First line, always, machine-readable (the engine-side counterpart of 04's `MVTEST` line, usable without the QC client): `MVINFO active=%d time=%.3f length=%.3f pov=%d serial=%d speed=%g paused=%d seeking=%d synced=%d slots=%d keys=%d viewent=%d health=%d matchid=%s` (`pov` = `cl_demo_pov_active`, `health` = `cl.stats[STAT_HEALTH]`, `slots` = number of selectable slots, `keys` = index entries excluding RESTART, `matchid` with spaces replaced by `_`). Then a human-readable dump of HDR, index (count, first/last), times, slots, owners count and seek state. With `cl_demo_info_interval <s>` (CF_CLIENT, default 0 = off) the MVINFO line alone is printed every `s` seconds of real time from `CL_Demo_Frame`. For tests. |
| `demo_statehash` | (developer) prints a CRC over `cl.stats`, `cl.scores` (names/frags/colors), active `cl.entities[].state_current` (number, modelindex, origin rounded to 1/8), CSQC entity count, the server→CSQC entity map, and the active `mvd.slots` (generation, stats, newest sample origin rounded to 1/8). Tests compare seek results against linear playback with it. |

`pausedemo` (`cl_demo.c:728-735`) is kept and changed in section 12.2. Download announce, the `mvdemo_download` alias, `mvdemo_list` and the `cl_mvdemo_autodownload*` cvars belong to QC/cfg (04 section 17, approved architecture). The engine part of download is only the save-location rule in section 16.

---

## 6. Opening a demo: header, trailer, prescan

### 6.1 Hooks
- `cl_demo.c` `CL_PlayDemo`, after the cd-track loop, right before `cls.demostarting = false;` (`:458`):
  `CL_MVDemo_Open(cls.demofile, FS_Tell(cls.demofile));`
- `cl_demo.c` `CL_StopPlayback`, after the `if (!cls.demoplayback) return;` check and before `FS_Close (cls.demofile);` (`:91`):
  `CL_MVDemo_Close();`
  `CL_PlayDemo` calls `CL_Disconnect` (`:434`) → `CL_StopPlayback` before opening, so the previous file is always closed first.

### 6.2 `void CL_MVDemo_Open(qfile_t *f, fs_offset_t data_start)`
1. `CL_MVDemo_Close()` (idempotent), then zero `mvd` except `pool`. Set `open = true`, `data_start`, `file_end = FS_FileSize(f)`, `pov = -1`, `priv_slot = -1`. Init `mvd_rec` (`data = mvd_recbuf`, `maxsize = sizeof(mvd_recbuf)`).
2. Reset `cl_demo_speed` to 1 and `cl_demo_pov` to 0 with `pov_cvar_guard` set.
3. Peek the first record: `FS_Read` 4 bytes. If bit 31 is set and `33 ≤ L ≤ 65600` (5 + 28 fixed HDR body), skip 12 angle bytes and read L bytes into `mvd_recbuf`. If they start with `"MVD1"` and type 0x01 → `CL_MVDemo_ParseHDR()`. That checks `version_major == 1` and `num_stats <= 256`; if supported it sets `active` and the fields of section 2.2, `slots = Mem_Alloc(pool, maxclients * sizeof(mvd_slot_t))` (zeroed), `owners = Mem_Alloc(pool, MAX_EDICTS * sizeof(*owners))`. If `recorder_entnum` is 0 or `<= maxclients` or `>= MAX_EDICTS` the HDR is refused (`Con_Printf`, plain demo).
4. `keys[0] = {start_time (or -1 if unknown), 0, 0, MVD_KEYKIND_RESTART, data_start}`, `numkeys = 1`.
5. If `active`: `CL_MVDemo_ReadTrailer(f)`. If that fails, `CL_Demo_Prescan(f)`.
   If not `active` and `cl_demo_prescan`: `CL_Demo_Prescan(f)`, which only collects times.
6. `seekable = true`. `cls.timedemo` is set after `CL_PlayDemo` returns (`CL_TimeDemo_f`), so `CL_Demo_Seek_f` and `CL_Demo_SeekPlan` check `cls.timedemo` at seek time.
7. `FS_Seek(f, data_start, SEEK_SET)`. The linear reader then reads the HDR record again; `ParseHDR` ignores a second, identical HDR.
8. Set the read-only cvars `cl_demo_multiview`, `cl_demo_length`, `cl_demo_keyframes`, `cl_demo_mvmatchid`.

### 6.3 `static qbool CL_MVDemo_ReadTrailer(qfile_t *f)` (00 sections 5.6, 5.8, 8.2)
1. `size = FS_FileSize(f)`. If `size < data_start + MVD_FOOTER_SIZE`, fail.
2. `FS_Seek(f, size - 48, SEEK_SET)`, read 48 bytes. Require: `len_and_flag == 0x80000020`; payload `"MVD1"`, type 0x7F, `version_major == 1`, last 4 bytes `"1DVM"`; `data_start ≤ idx_offset < size - 48`.
3. Walk IDX records from `idx_offset`: each must be bit31, `5 ≤ L ≤ 65600`, end at or before `size - 48`, payload `"MVD1"` type 0x06, `first == entries_so_far`, `1 ≤ count ≤ 4000`, `L ≥ 5 + 9 + 16*count` (trailing bytes ignored). Append entries `{time, tick, key_id = index, KEY, offset}` to `keys` (growing with `Mem_Realloc` in `pool`). Stop after the record with `LAST`. Total must equal FOOTER `key_count`.
4. Entries: ticks strictly increasing, times not decreasing, offsets strictly increasing, each within `[data_start, idx_offset)`. Spot-check the first and the last entry: at `offset` there must be a bit31 record with `"MVD1"`, type KEY, `part == 0`, and `key_id == index`.
5. On success: `start_time` must equal HDR `start_time` (else warn, keep HDR's), set `end_time` from FOOTER, `times_valid = true`, `file_end = idx_offset` (so the linear reader treats the IDX as end of data; the `svc_disconnect` record lies before it). Return true. On any failure, `Con_DPrintf` the reason, drop the appended keys (`numkeys = 1`) and return false.

### 6.4 `static void CL_Demo_Prescan(qfile_t *f)` (00 section 8.3)
A synchronous forward pass that only reads headers. Used for unterminated MV files and for legacy demos. Cost: one `FS_Read` of ≤ 36 bytes plus one `FS_Seek` per record; a 20-minute 64 Hz match has about 300k records, which takes well under 1 s from a loose file (from a deflated pk3 it decompresses everything once).
```
FS_Seek(f, data_start); first = 1; last = -1; monotonic = true; open_key = -1 (index in keys of a KEY whose LAST part is not seen yet)
loop:
  pos = FS_Tell(f)
  if pos + 16 > size: break                                   // fewer than 16 bytes remain
  FS_Read(f, &raw, 4); side = raw & 0x80000000; L = raw & 0x7fffffff
  if !side and (L < 1 or L > 65536): break
  if pos + 16 + L > size: break                                // truncated record
  FS_Seek(f, 12, SEEK_CUR); n = min(L, 36); FS_Read(f, peek, n)
  if side and n >= 5 and peek starts with "MVD1":
     if L < 5 or L > 65600: break
     type = peek[4]
     if type == IDX or type == FOOTER: break                   // trailer that failed validation: stop here
     if active and type == KEY and n >= 20:
        key_id = u32(peek+5), tick = u32(peek+9), t = f32(peek+13), part = u16(peek+17), kflags = peek[19]
        if part == 0: if open_key >= 0: remove keys[open_key]; append {t, tick, key_id, KEY, pos}; open_key = new index
        else if open_key < 0 or keys[open_key].key_id != key_id: (orphan part) ignore
        if kflags & LAST: open_key = -1
     else if open_key >= 0: remove keys[open_key]; open_key = -1   // something interleaved: key invalid
     if active and (type == POV or type == KEY) and n >= 13: lastmv_t = f32(peek + (type == POV ? 9 : 13))
  else if !side and n >= 5 and peek[0] == svc_time:
     if open_key >= 0: remove keys[open_key]; open_key = -1
     t = f32(peek+1)
     if first: first_t = t; first = 0
     if last >= 0 and t < last - 1.0: monotonic = false      // legacy map change
     last = t
  FS_Seek(f, pos + 16 + L, SEEK_SET)
  file_end = pos + 16 + L
after loop: if open_key >= 0: remove keys[open_key]          // LAST part missing
```
After the loop:
- if `active` and `start_time` is unknown, `start_time = first_t`;
- `end_time = last` (the last DGRAM `svc_time`);
- `times_valid = monotonic && !first`;
- for a legacy demo that is not monotonic, `cl_demo_length` stays 0 and `demo_seek` is refused, except forward relative skips, which fast-forward (section 13.8).

If an MV file stopped before EOF, print `"mvdemo: file truncated at %lld, playable up to %.1fs"`.

---

## 7. `CL_ReadDemoMessage` (cl_demo.c:187-297), new structure

Changes are tagged `[NEW]` or `[CHG]`. Unchanged parts (timedemo stats) are elided.

```c
void CL_ReadDemoMessage(void)
{
	int i; float f; fs_offset_t recstart; unsigned int len;

	if (!cls.demoplayback)
		return;

	CL_Demo_SeekPlan();                                   // [NEW] may FS_Seek, set signon 0, start FF

	if (cls.demopaused && !CL_Demo_Seeking())             // [CHG] was: if (cls.demopaused) return;  (:196-197)
		return;
	if (mvd.seekstate == MVSEEK_PENDING)                  // [NEW] wait one frame so "seeking" is drawn
		return;

	for (;;)
	{
		if (cls.signon == SIGNONS)
		{
			if (CL_Demo_Seeking())                        // [NEW] unpaced fast-forward
			{
				if (CL_Demo_SeekStep())                   // finished, or budget used up
					return;
			}
			else if (cls.timedemo && td_drain)            // [NEW] after this frame's datagram: only its side records
			{
				if (!CL_MVDemo_NextIsSideRecord())
					return;
			}
			else if (cls.timedemo && td_counted) { }      // [NEW] one timedemo frame per call
			else if (cls.timedemo) { td_counted = true; /* unchanged :205-239 */ }
			else if (cl.time < cl.mtime[0])               // :240
			{
				if (!(mvd.active && CL_MVDemo_NextIsSideRecord()))   // [NEW] drain MVD records of tick t (7.1)
					return;                               // unchanged :242-243
			}
		}

		if (cls.signon == 1 && cl.loadcsqc)               // :251
		{
			if (CL_Demo_Seeking())                        // [NEW] cl_begindownloads is in the cbuf
			{
				Cbuf_Execute((cmd_local)->cbuf);
				if (cl.loadcsqc) { CL_Demo_SeekAbort("csqc did not load"); return; }
			}
			else
				return;
		}

		recstart = FS_Tell(cls.demofile);                 // [NEW]
		if (mvd.open && recstart + 16 > mvd.file_end)     // [NEW] truncated tail or IDX reached
		{
			if (CL_Demo_End(recstart)) return;
			CL_Disconnect(); return;
		}
		if (FS_Read(cls.demofile, &len, 4) != 4)          // [CHG] :255, the return value is now checked
		{
			if (CL_Demo_End(recstart)) return;
			CL_Disconnect(); return;
		}
		len = LittleLong(len);
		if (len & DEMOMSG_CLIENT_TO_SERVER)               // :257
		{
			if (!CL_MVDemo_ReadSideRecord(len & ~DEMOMSG_CLIENT_TO_SERVER, recstart)) // [CHG] was FS_Seek
				return;
			if (!cls.demoplayback || mvd.seekstate == MVSEEK_PENDING) return;  // abort path re-planned a key
			continue;
		}
		if (mvd.seekstate == MVSEEK_KEY)                  // [NEW] base record inside a KEY run = corrupt
		{
			CL_Demo_SeekAbort("unexpected base record inside KEY"); return;
		}
		cl_message.cursize = len;
		if (cl_message.cursize > cl_message.maxsize) { /* unchanged :263-268 */ }

		if (mvd.active)                                   // [NEW] record angles mean nothing in MV files
			FS_Seek(cls.demofile, 12, SEEK_CUR);
		else
		{
			VectorCopy(cl.mviewangles[0], cl.mviewangles[1]);   // unchanged :269-274
			for (i = 0;i < 3;i++) { FS_Read(cls.demofile, &f, 4); cl.mviewangles[0][i] = LittleFloat(f); }
		}

		if (FS_Read(cls.demofile, cl_message.data, cl_message.cursize) == cl_message.cursize)
		{
			MSG_BeginReading(&cl_message);
			CL_ParseServerMessage();
			if (cls.signon != SIGNONS)
				Cbuf_Execute((cmd_local)->cbuf);          // unchanged :281-282
			if (!cls.demoplayback)
				return;
			if (mvd.at_end)                               // [NEW] svc_disconnect -> end pause
				return;
			if (cls.timedemo)
			{
				if (mvd.active && CL_MVDemo_NextIsSideRecord())   // [NEW] side records of this tick, same frame
				{
					td_drain = true;
					continue;
				}
				return;
			}
		}
		else
		{
			if (CL_Demo_End(recstart)) return;            // [NEW]
			CL_Disconnect();
			return;
		}
	}
}
```

`CL_Demo_End(recstart)` (section 14) rewinds the file to `recstart` when it pauses, so a later unpause hits the end again instead of reading garbage.

### 7.1 `qbool CL_MVDemo_NextIsSideRecord(void)`
```
pos = FS_Tell(f)
if pos + 16 > mvd.file_end: return false
if FS_Read(f, &raw, 4) != 4: FS_Seek(f, pos, SEEK_SET); return false
FS_Seek(f, pos, SEEK_SET)
raw = LittleLong(raw)
return (raw & 0x80000000) && pos + 16 + (raw & 0x7fffffff) <= mvd.file_end
```
Cost: one 4-byte read from the `qfile_t` buffer and one seek back inside the buffer per paced stop (`fs.c` `FS_Seek` buffer fast path, `:3391-3396`). The drain reads foreign bit31 and KEY records too; they are skipped as usual. The drain is also used by `CL_Demo_SeekStep` before finishing (section 13.5).

---

## 8. Side-record dispatch

### 8.1 `qbool CL_MVDemo_ReadSideRecord(unsigned int len, fs_offset_t recstart)`
```
FS_Seek(f, 12, SEEK_CUR)                        // angles, ignored
if len < 5: FS_Seek(f, len, SEEK_CUR); return true
FS_Read(f, mvd_recbuf, 5)
if memcmp(mvd_recbuf, "MVD1", 4): FS_Seek(f, len-5, SEEK_CUR); return true   // foreign c2s record (sv_user.c:993)
type = mvd_recbuf[4]
if mvd.seekstate == MVSEEK_KEY and type != MVD_KEY:
    CL_Demo_SeekAbort("record interleaved inside KEY"); return true            // 00 5.5: nothing interleaved
if !mvd.active and type != MVD_HDR: skip; return true                          // e.g. unsupported version
if len > MVD_MAX_RECORD_PAYLOAD: Con_DPrintf; skip; return true
switch type:
  MVD_KEY: if mvd.seekstate != MVSEEK_KEY: skip; return true                   // linear playback never reads KEYs
  MVD_IDX, MVD_FOOTER: skip; return true
  MVD_HDR, MVD_POV, MVD_ROSTER, MVD_PRIV, MVD_OWNERS: break
  default: skip; return true                                                    // unknown type (00 section 4)
if FS_Read(f, mvd_recbuf+5, len-5) != len-5: return !CL_Demo_End(recstart) && (CL_Disconnect(), false)
mvd_rec.cursize = len; MSG_BeginReading(&mvd_rec); mvd_rec.readcount = 5
dispatch: ParseHDR / ParsePOV / ParseROSTER / ParsePRIV / ParseOWNERS / (KEY while seeking) ParseKEYPart
if mvd_rec.badread: Con_DPrintf("mvdemo: short %s record"); state stays as parsed so far
return cls.demoplayback
```
`skip` means `FS_Seek(f, len-5, SEEK_CUR)`. A badread inside an MV body never calls `Host_Error`. Only PRIV and KEY svc bytes go through `CL_ParseServerMessage`, which keeps its usual `Host_Error` on malformed svc data, as base records do today.

### 8.2 `static void CL_MVDemo_ParsePOV(void)` (00 section 5.2)
```
tick = ReadLong; t = ReadFloat; rflags = ReadByte; count = ReadByte
if rflags & FULL and !(mvd.pov_full_open and tick == mvd.pov_full_tick):
    for all slots: seen_in_full = 0
    mvd.pov_full_tick = tick; mvd.pov_full_open = true
prev_tick_time = (cl.mtime[0] == t) ? cl.mtime[1] : t - mvd.tick_interval      // "unchanged at the previous tick"
repeat count:
  slot = ReadByte; gen = (u16)ReadShort; bits = (u16)ReadShort
  if mvd_rec.badread: return
  valid = slot < mvd.maxclients
  sl = valid ? &mvd.slots[slot] : &scratch
  full = bits & ENTRYFULL
  if valid and !full and (sl->npov == 0 or gen != sl->generation): sl = &scratch   // 00: no state for (slot,gen): ignore
  if valid and full and gen != sl->generation: sl->generation = gen      // POV may precede ROSTER after a seek; trust ENTRYFULL
  if full: memset(sl->stats, 0, sizeof); memset(&sl->s[0], 0, sizeof); sl->npov = 0; sl->viewent = 0
  new = sl->s[0]                                 // copy of the previous newest
  old = sl->s[0]; if old.time < prev_tick_time: old.time = prev_tick_time    // idle slot: hold its value until the previous tick
  new.time = t
  if bits & ORIGIN:   ReadFloat x3 -> new.origin
  if bits & VIEWOFS:  ReadFloat x3 -> new.view_ofs
  if bits & VANGLE:   ReadFloat x3 -> new.v_angle
  if bits & VELOCITY: (short)ReadShort x3 -> new.velocity
  if bits & PUNCHANG: ReadFloat x3 -> new.punchangle
  if bits & PUNCHVEC: ReadFloat x3 -> new.punchvector
  if bits & POVFLAGS: new.povflags = (u16)ReadShort
  else                new.povflags &= ~MVD_PF_SNAP                       // SNAP is per tick
  if bits & DAMAGE:   dsave = ReadByte; dtake = ReadByte; ReadFloat x3 -> dfrom; have_dmg = true
  if bits & STATS:    CL_MVDemo_ReadStatsBlock(sl->stats)   // 00 5.2.1; on index overflow: badread, stop this record
  if bits & VIEWENT:  sl->viewent = (u16)ReadShort
  if bits & 0x7C00:   (reserved bits set) Con_DPrintf; stop parsing this record   // sizes unknown
  if sl == &scratch: continue
  sl->s[1] = (sl->npov ? old : new); sl->s[0] = new; sl->npov = min(sl->npov+1, 2)
  if full or (new.povflags & SNAP) or VectorDistance(old.origin, new.origin) > MVD_SNAP_DIST: sl->s[1] = new  // no lerp across teleports/fixangle
  if rflags & FULL: sl->seen_in_full = 1
  if slot == mvd.pov:
      memcpy(cl.stats, sl->stats, MVD_POV_STAT_LIMIT*4)                // overlay, section 9.2
      if have_dmg and !CL_Demo_Seeking(): V_ApplyDamage(dsave, dtake, dfrom)   // 9.7
      if full: CL_MVDemo_POVChanged(false)                              // snap, no serial bump
if rflags & FULL and !(rflags & CONT):                                   // end of the FULL chain
    for all slots with !seen_in_full: npov = 0                           // 00: slots not listed have no POV
    mvd.pov_full_open = false
    if mvd.roster_synced_tick == tick: mvd.synced = true                 // 11.3
```
`CL_MVDemo_ReadStatsBlock(int *stats)`:
```
n = (u16)ReadShort; if n > 256: badread
prev = -1
repeat n:
  h = ReadByte; code = h & 3; g = h >> 2
  idx = (g == 63) ? ReadByte : prev + 1 + g
  if idx <= prev or idx > 255: mvd_rec.badread = true; return       // 00 8.5: stop parsing that record
  v = code==0 ? 0 : code==1 ? ReadByte : code==2 ? (short)ReadShort : ReadLong
  stats[idx] = v; prev = idx
```
A slot whose `active == 0` still accepts POV data, because ROSTER may come in another order after a seek. Selectability needs `active && npov > 0` (section 11.1).

### 8.3 `static void CL_MVDemo_ParseROSTER(void)` (00 section 5.3)
```
tick = ReadLong; t = ReadFloat; rflags = ReadByte; count = (u16)ReadShort      // 00 5.3: count is u16 (<= 510)
if count > 510: Con_DPrintf; return                                             // 00 8.5
if rflags & FULL and !(mvd.roster_full_open and tick == mvd.roster_full_tick):  // first record of a FULL chain
    memset(mvd.roster_listed, 0, sizeof); mvd.roster_full_tick = tick; mvd.roster_full_open = true
repeat count: slot = ReadByte; ev = ReadByte; gen = (u16)ReadShort; cflags = ReadByte; colors = ReadByte; team = ReadFloat; name = ReadString
  if badread: break
  if slot >= maxclients: continue
  sl = &slots[slot]; mvd.roster_listed[slot] = 1
  switch ev:
    CONNECT, STATE: if gen != sl->generation or !sl->active:
                        if gen != sl->generation: memset(sl, 0, sizeof); sl->generation = gen
                    sl->active = 1; cflags/colors/team/name
    DISCONNECT:     if gen == sl->generation: sl->active = 0; sl->npov = 0
    CHANGE:         if gen == sl->generation: cflags/colors/team/name
if rflags & FULL and !(rflags & CONT):                                // end of the FULL chain
    for slots with !roster_listed: active = 0; npov = 0              // unlisted = empty
    mvd.roster_full_open = false
    mvd.roster_synced_tick = tick
    if !mvd.pov_full_open and mvd.pov_full_tick == tick: mvd.synced = true
CL_MVDemo_ResolvePOV()          // fallback if the watched slot left or was reused (section 11.3)
```
DISCONNECT followed by CONNECT for the same slot in one record (00 5.3) works because each entry is applied in order; the writer never splits such a pair across a `CONT` boundary. `roster_listed` is `unsigned char[MVD_MAX_SLOTS]` in `mvd` (not a local), because a FULL set may span several `CONT` records; add `roster_listed[255]`, `roster_full_open`, `roster_full_tick` to `cl_mvdemo_t` (+260 bytes). A FULL STATE entry whose generation differs from the slot's current one is a DISCONNECT(old)+CONNECT(new) (the `memset` branch above), as 01 section 10.1 requires.

### 8.4 `static void CL_MVDemo_ParseOWNERS(void)` (00 section 5.7)
```
tick = ReadLong; t = ReadFloat; rflags = ReadByte; count = (u16)ReadShort
if count > 13116: Con_DPrintf; return                                          // 00 8.5
if rflags & FULL and !(mvd.owners_full_open and tick == mvd.owners_full_tick):  // only the first record of a FULL CONT chain clears
    memset(mvd.owners, 0, MAX_EDICTS * sizeof(*mvd.owners)); mvd.numowners = 0
    mvd.owners_full_tick = tick; mvd.owners_full_open = true
if !(rflags & CONT): mvd.owners_full_open = false
repeat count: ent = (u16)ReadShort; kind = ReadByte; owner = (u16)ReadShort
  if badread: break
  if ent >= MAX_EDICTS or kind >= MVD_OWN_KINDS: continue
  if (mvd.owners[ent][kind] != 0) != (owner != 0): numowners += owner ? 1 : -1
  mvd.owners[ent][kind] = owner
```
The memset of 256 KB happens only on the first record of a FULL set (tick 0 and keyframe ticks, every few seconds). A FULL set larger than 13,117 entries arrives as a `CONT` chain (00 5.7) and must not be cleared again by its later records. Add `owners_full_open`, `owners_full_tick` to `cl_mvdemo_t`.

### 8.5 `static void CL_MVDemo_ParseHDR(void)`
Idempotent. The first HDR sets fields (section 6.2 step 3). A later HDR with a different matchid or maxclients only produces `Con_Printf` and is ignored.

### 8.6 PRIV, see section 10. KEY, see section 13.4. IDX and FOOTER: read only at open.

---

## 9. Applying the selected POV

### 9.1 Where the view is consumed today, and what MV mode does there
| consumer | location | normal source | MV mode |
|---|---|---|---|
| view angles (engine and CSQC `view_angles`, `input_angles`) | `CL_LerpPlayer` `cl_main.c:2005-2018` lerps `cl.mviewangles` in demos. `CSQC_SetGlobals` `csprogs.c:256,273` copies `cl.viewangles`. | record header angles (`cl_demo.c:269-274`) | `cl.viewangles` = lerp of the slot's `v_angle` samples (9.3). Freecam: left alone, so the CSQC demo camera / mouse owns it. Record angles are never written (section 7). |
| punchangle / punchvector / velocity / viewzoom | `CL_LerpPlayer` `cl_main.c:1998-2003` from `cl.m*` set by `CL_ParseClientdata` (`cl_parse.c:2144`) | base `svc_clientdata` | from slot samples (9.3). |
| `cl.viewentity` (`player_localentnum` `csprogs.c:278`, `V_CalcRefdef` `view.c:949-956`, local sound `snd_main.c:1159,1356`, `RENDER_EXTERIORMODEL` `cl_main.c:1306-1307`, damage kick `view.c:310-318`) | `svc_setview` `cl_parse.c:4005-4016` | recorder setview | `CL_Demo_Frame` sets it to the slot's effective view entity (`viewent`, else `pov+1`), or to `R` in freecam. Recorded base/KEY setviews only update `base_*` (9.4). |
| `cl.playerentity` | same | same | `viewent` if it is in `1..maxclients`, else `pov+1` (mirrors `cl_parse.c:4014-4015`); in freecam, `base_playerentity` (normally 0, because R > maxclients) |
| `player_localnum` (`csprogs.c:1121`, at `CL_VM_Init`) | `cl.realplayerentity` | first setview | forced to `R` (9.4). Never a player, so csqcmodel `islocalplayer` is false on both ends of the wire (00 section 7.3). |
| `pmove_org` / `pmove_vel` (`csprogs.c:267-269`) | `cl.entities[cl.viewentity]` matrix; `cl.movement_velocity` | | the slot's lerped origin and velocity (9.5) |
| `cl.stats` (`getstatf/getstati/getstats` `clvm_cmds.c:2026-2095`, engine HUD, `V_CalcRefdef` `view.c:954`) | `svc_updatestat(ubyte)` `cl_parse.c:4165-4178`; `svc_clientdata` | recorder | overlay: `[0,220)` from the slot (or `basestats` in freecam); `[220,256)` from the base stream (9.2) |
| `cl.onground` / `cl.inwater` | `CL_ParseClientdata` (`cl_parse.c:2212-2213`) | | from the slot's `povflags` |
| damage flash, `dmg_*` CSQC globals | `svc_damage` → `V_ParseDamage` (`view.c:260`) | per-client datagram | POV `DAMAGE` event of the watched slot (9.7) |
| per-viewer legacy entity visibility | server-side culling (`sv_send.c:885-903`, `sv_ents.c:410-416`) | | OWNERS filter (9.6) |

Note for 04: because `cl.viewentity` follows the POV, `player_localentnum` is the POV entnum (or the vehicle / spectated entity while the watched player uses one), and R in freecam, while `player_localnum` stays R-1. 04 §1 states exactly this, and 04 routes every "whose view" use through `View_POVEntnum()` anyway.

### 9.2 Stats overlay and redirection
Invariant while `mvd.active`: `cl.stats[0..219]` equals `slots[pov].stats[0..219]` (or `basestats[0..219]` when `pov < 0`). `cl.stats[220..255]` holds whatever the base stream wrote: global movevars, `STAT_FRAGLIMIT` (235), `STAT_TIMELIMIT` (236). These feed `CL_UpdateMoveVars` (`cl_input.c:1495-1545`) and `cl.movevars_timescale` (used at `cl_main.c:2857`). `STAT_MOVEVARS_ENTGRAVITY` (249) is per player on the server (`sv_send.c:1246`) but only matters for prediction, which is off in demos (`cl_input.c:1632`).

Base writes are redirected rather than overwritten afterwards. That way CSQC entity parsing later in the same record never sees the recorder's stats.

- `cl_parse.c` `svc_updatestat` (`:4165-4170`) and `svc_updatestatubyte` (`:4172-4178`): replace `cl.stats[i] = X;` with
  `{ int v = X; if (!CL_MVDemo_RedirectStat(i, v)) cl.stats[i] = v; }`.
- `qbool CL_MVDemo_RedirectStat(int i, int v)`:
  ```
  if !mvd.active: return false
  if i >= MVD_POV_STAT_LIMIT: return mvd.priv_slot >= 0   // base: write normally; PRIV: drop
  if mvd.priv_slot >= 0: slots[priv_slot].stats[i] = v; if priv_slot == pov: cl.stats[i] = v
  else:                  basestats[i] = v;              if pov < 0:        cl.stats[i] = v
  return true
  ```
- `cl_parse.c` `svc_clientdata` (`:3906-3908`):
  ```c
  case svc_clientdata:
      if (CL_MVDemo_Active()) { int save[MVD_POV_STAT_LIMIT]; CL_MVDemo_BaseClientdataBegin(save); CL_ParseClientdata(); CL_MVDemo_BaseClientdataEnd(save); }
      else CL_ParseClientdata();
      break;
  ```
  `Begin` copies `cl.stats[0..219]` into `save` (880 bytes). `End` copies the freshly parsed `cl.stats[0..219]` into `basestats`, then copies `save` back into `cl.stats[0..219]`, or `basestats` when `pov < 0`.
  The `cl.m*` arrays, `cl.onground`, `cl.inwater` and `cl.idealpitch` written by `CL_ParseClientdata` (`cl_parse.c:2148-2213`) are left as parsed: in MV mode they are overwritten every frame by `CL_MVDemo_LerpPlayer` before anyone reads them.
- `svc_killedmonster` / `svc_foundsecret` (`cl_parse.c:4157-4163`) are Quake-only and stay unchanged.
- `CL_UpdateItemsAndWeapon` (`cl_parse.c:1064`) runs after every parse and sees the overlay. On a POV switch the item-blink state is reset (section 11.2).

### 9.3 `qbool CL_MVDemo_LerpPlayer(void)`
Hook: first statement of `CL_LerpPlayer` (`cl_main.c:1994-1996`): `if (CL_MVDemo_LerpPlayer()) return;`.
It is called from `CL_UpdateWorld` (`cl_main.c:2064`) only at signon 4, before `CL_ClientMovement_Replay` (`:2075`).
```
if !mvd.active: return false
mvd.view_valid = false
if mvd.pov < 0 or slots[pov].npov == 0:          // freecam (or POV data not there yet during a seek)
    cl.viewzoom = 1; VectorClear(cl.punchangle); VectorClear(cl.punchvector); VectorClear(cl.velocity)
    return true                                   // cl.viewangles untouched
sl = &slots[pov]; a = &sl->s[1]; b = &sl->s[0]
frac = (b->time > a->time) ? bound(0, (cl.time - a->time) / (b->time - a->time), 1) : 1
if CL_Demo_Seeking() or sl->npov < 2: frac = 1
cl.viewangles = anglelerp(a->v_angle, b->v_angle, frac)    // per component, shortest path (±180 wrap as at cl_main.c:2011-2016)
cl.punchangle, cl.punchvector, cl.velocity = linear lerp
cl.viewzoom = max(sl->stats[STAT_VIEWZOOM], 2) / 255.0f     // STAT_VIEWZOOM = 21 (qstats.h:27)
cl.onground = (b->povflags & MVD_PF_ONGROUND) != 0; cl.inwater = (b->povflags & MVD_PF_INWATER) != 0
VectorCopy(b->velocity, cl.mvelocity[0])   // CL_ClientMovement_Replay copies it to movement_velocity (cl_input.c:1613)
mvd.view_origin = lerp(a->origin, b->origin, frac); mvd.view_velocity = cl.velocity; mvd.view_valid = true
return true
```
POV sample times equal the base `svc_time`s. Using them, rather than `CL_LerpPoint`'s `mtime`, keeps the lerp right straight after a POV switch, because both samples belong to the new slot. Because of the drain rule (7.1), `s[0].time == cl.mtime[0]` for every slot that changed at the newest tick.

### 9.4 Suppressing `svc_setview`, `svc_setangle` and `mviewangles`
- `cl_parse.c` `svc_setangle` (`:3992-4003`). Before the existing body:
  `if (CL_MVDemo_Active()) { for (i=0;i<3;i++) MSG_ReadAngle(&cl_message, cls.protocol); break; }`
  The existing code writes `cl.viewangles` even in demos (`:3994`), so this guard is required. The base join stream contains one (00 section 6.2 item 7).
- `cl_parse.c` `svc_setview` (`:4005-4016`). Change the first statement to read into a local `int ent = (unsigned short)MSG_ReadShort(&cl_message);`, keep the `>= MAX_EDICTS` `Host_Error`, then:
  `if (CL_MVDemo_Active()) { CL_MVDemo_OnSetview(ent); break; }`
  followed by the unchanged body using `cl.viewentity = ent`.
  `CL_MVDemo_OnSetview(ent)`:
  - when parsing PRIV (`priv_slot >= 0`): `slots[priv_slot].viewent = ent` (section 10.3), then `CL_ExpandEntities(ent)` if needed, return;
  - otherwise set `base_viewentity = ent`, and `base_playerentity = ent` if `1 ≤ ent ≤ cl.maxclients`;
  - `cl.realplayerentity = mvd.recorder_entnum`;
  - set `cl.viewentity` to what `CL_Demo_Frame` would set (R while no POV is selected), so `CL_VM_Init` (`csprogs.c:1122`) and anything parsed before the first frame see a valid entity;
  - `CL_ExpandEntities` for `ent`, R and `cl.viewentity` if needed.
- `mviewangles`: never written in MV mode (section 7). `CL_LerpPlayer`'s demo branch is bypassed by 9.3.
- `cl.fixangle` is not touched (demos never set it, `cl_parse.c:3995`).

### 9.5 CSQC globals
`csprogs.c` `CSQC_SetGlobals`, replacing lines `:267-269`:
```c
vec3_t pmove_vel_tmp;   // declared at the top of the function
if (!CL_MVDemo_GetViewOrigin(pmove_org, pmove_vel_tmp))
{
	Matrix4x4_OriginFromMatrix(&cl.entities[cl.viewentity].render.matrix, pmove_org);
	VectorCopy(cl.movement_velocity, pmove_vel_tmp);
}
VectorCopy(pmove_org, PRVM_clientglobalvector(pmove_org));
VectorCopy(pmove_vel_tmp, PRVM_clientglobalvector(pmove_vel));
```
`CL_MVDemo_GetViewOrigin` returns `mvd.view_valid`, which is false in freecam. `player_localentnum = cl.viewentity` (`:278`) then holds the POV's effective view entity.

Result for Xonotic: `CSQCPlayer_SetCamera` (`QC lib/csqcmodel/cl_player.qc:645-653`) takes `CSQCModel_server2csqc(player_localentnum - 1)` as the view entity, adds `STAT_VIEWHEIGHT` from the overlaid stats, and uses `view_angles` and `view_punch*`. That is the existing spectator path, so even an unmodified camera works. 04 replaces it with `View_POVEntity()` (04 section 5.3), which resolves to the same entity.

### 9.6 OWNERS: per-viewer visibility of legacy entities
The omniscient recorder sends every viewmodel, `drawonlytoclient` and `nodrawtoclient` entity. `RENDER_VIEWMODEL` is set in the entity state whatever the viewer is (`sv_send.c:434-435,586-587`), so without this filter every player's legacy viewmodel would be drawn relative to the watched player's view, on top of each other.

`int CL_MVDemo_EntityVisibility(int n)` returns 0 normal, 1 hide, 2 force `RENDER_EXTERIORMODEL`:
```
if !mvd.active or mvd.numowners == 0 or n <= 0 or n >= MAX_EDICTS: return 0
o = mvd.owners[n]; P = (mvd.pov >= 0) ? mvd.pov + 1 : 0     // server compares with the client's own edict (sv_ents.c:361), not the camera
if n == P: return 0                                          // "never reject player" (sv_send.c:884-885)
if o[NODRAW]   && o[NODRAW] == P:            return 1
if o[DRAWONLY] && o[DRAWONLY] != P:          return 1       // freecam (P = 0) hides every private entity
if o[VIEWMODEL]:
    if o[VIEWMODEL] != P: return 1
    if mvd.slots[mvd.pov].viewent > 0 and mvd.slots[mvd.pov].viewent != P: return 1   // chase/vehicle/spectate view: no first-person viewmodel
if o[EXTERIOR] && o[EXTERIOR] == P: return 2
if P and first-person (viewent == 0 or viewent == P) and cl.entities[n].state_current.tagentity == P: return 2   // 03 D8: chat bubble, buff model, raptor head
return 0
```
Hooks (`cl_main.c`):
- `CL_UpdateNetworkEntities` (`:1481`), inside `if (ent->state_current.active)`: `if (CL_MVDemo_EntityVisibility(i) == 1) continue;` before `CL_UpdateNetworkEntity` (no matrix, no trail, no light for a hidden entity).
- `CL_RelinkNetworkEntities` (`:1770`), same condition before `CL_LinkNetworkEntity(ent)` (that is the function `CSQC_RelinkAllEntities` uses for `ENTMASK_ENGINE`, `cl_main.c:2035`).
- `CL_UpdateViewEntities` (`:1432`): skip hidden entities in the `RENDER_VIEWMODEL`/tagentity loop.
- `CL_UpdateNetworkEntity`, next to `if (e->state_current.number == cl.viewentity) e->render.flags |= RENDER_EXTERIORMODEL;` (`:1306-1307`): `if (CL_MVDemo_EntityVisibility(e->state_current.number) == 2) e->render.flags |= RENDER_EXTERIORMODEL;`.

Entities attached by `tagentity` to a hidden parent inherit nothing automatically; they are rendered relative to the parent's last matrix. A writer that hides a parent should list its children too (dependency on 01). Hidden brush entities still collide in client-side traces (`CL_UpdateNetworkCollisionEntities` is not filtered); cosmetic. CSQC entities are not affected; their ownership travels in the QC payload (03/04).

### 9.7 Damage (POV `DAMAGE` event)
The engine writes `svc_damage` inside the per-client datagram (`sv_send.c:1107-1118`), not through `MSG_ONE`, so it is not in PRIV. 00 carries it as the POV `DAMAGE` event field.
- `view.c`: split `V_ParseDamage` (`:260-318`) into `V_ParseDamage(void)`, which reads `armor`, `blood` and `from` (`:270-272`) and calls the new `void V_ApplyDamage(int armor, int blood, const vec3_t from)`, which holds the rest of the old body unchanged (`CL_VM_UpdateDmgGlobals`, cshift, face time, view kick against `cl.entities[cl.viewentity]`).
- `CL_MVDemo_ParsePOV` calls `V_ApplyDamage(save, take, from)` for the watched slot only, and not while seeking (8.2). Declare it in `client.h` next to `V_ParseDamage`.

### 9.8 `void CL_Demo_Frame(void)`
Hook: `cl_main.c` `CL_Frame`, right after `CL_ReadDemoMessage();` (`:2896`).
```
if !cls.demoplayback: return
if mvd.active and cls.signon == SIGNONS:
   CL_MVDemo_ResolvePOV()                        // validity, auto-pick, fallback (section 11)
   CL_MVDemo_ApplyViewEntity()                   // cl.viewentity / cl.playerentity from 9.1, CL_ExpandEntities as needed
   memcpy(cl.stats, pov >= 0 ? slots[pov].stats : basestats, MVD_POV_STAT_LIMIT*4)  // defensive, 880 bytes
CL_Demo_UpdateCvars()          // section 5 mirrors, each set only when the formatted string changed
CL_Demo_UpdateSoundState()     // section 12.3
```

---

## 10. PRIV dispatch (watched slot only)

### 10.1 `static void CL_MVDemo_ParsePRIV(void)` (00 section 5.4)
```
tick = ReadLong; t = ReadFloat; slot = ReadByte; gen = (u16)ReadShort; channel = ReadByte
if badread or slot >= maxclients or slot != mvd.pov or gen != slots[slot].generation: return   // dropped
if channel == 2 (LOST): Con_DPrintf("mvdemo: private data for slot %d lost at tick %u\n"); return
if channel != 0 and channel != 1: return
n = mvd_rec.cursize - mvd_rec.readcount           // = L - 17, <= 65472
if n <= 0: return
memcpy(cl_message.data, mvd_rec.data + mvd_rec.readcount, n); cl_message.cursize = n; MSG_BeginReading(&cl_message)
mvd.priv_slot = slot
cl_parse_restricted = true
CL_ParseServerMessage()
cl_parse_restricted = false
mvd.priv_slot = -1
```
`cl_message` is free here: the previous base record has been parsed completely, and side records are never processed in the middle of one.
PRIV records for slots other than the watched one are dropped, stateful stufftexts included. When the user switches POV, the new slot's earlier private messages are not replayed. This is accepted (CRITIC section 2), and QC must not rely on per-player stufftext state in multiview.

### 10.2 Restricted mode in `CL_ParseServerMessage` (cl_parse.c:3435)
- New file-scope `qbool cl_parse_restricted;` in `cl_parse.c` (extern in `client.h`).
- In the DP loop, right after the `if (cmd == -1) { … break; }` block (`:3836-3841`) and before `cmdindex = cmdcount & 31;` (`:3843`):
  ```c
  if (cl_parse_restricted && ((cmd & 128) || !CL_MVDemo_PrivAllowed(cmd)))
  {
  	Con_DPrintf("mvdemo: svc %i not allowed in PRIV, rest of payload dropped\n", cmd);
  	break;
  }
  ```
  (`cmd & 128` is the Quake fast-update path, which never occurs in DP7.)
- At the end (`:4300-4304`), skip `CL_WriteDemoMessage` when `cl_parse_restricted` is set (never reached in playback anyway, since `record` refuses while connected, `cl_demo.c:366-370`).
- `CL_UpdateItemsAndWeapon`, `EntityFrameQuake_ISeeDeadEntities` (a no-op for DP7: `cl.lastquakeentity` stays 0, `cl_ents_nq.c:117-121`) and `CL_UpdateMoveVars` still run afterwards. All are harmless.

Allowlist (`CL_MVDemo_PrivAllowed`):
| svc | handling |
|---|---|
| `svc_nop` | – |
| `svc_print` | normal (dropped while seeking, 13.5) |
| `svc_centerprint` | normal (dropped while seeking) |
| `svc_stufftext` | Never `Cbuf`-executed from PRIV. Routing in restricted mode: (1) `CL_MVDemo_PrivStuffAllowed(text)`, below; (2) a text starting with `csqc` is dropped (the `csprogs.c:609-623` path would otherwise rewrite `csqc_progcrc`/`csqc_progsize` from a private record); (3) if `CLVM_prog->loaded && PRVM_clientfunction(CSQC_Parse_StuffCmd)`, call `CL_VM_Parse_StuffCmd`, where 04 section 15 applies its own allowlist; otherwise drop (the `Cbuf_AddText` fallbacks at `csprogs.c:625-628` and `:640-641` are bypassed with `if (cl_parse_restricted) return;`). `CL_MVDemo_PrivStuffAllowed(text)` is an allowlist (a stock csprogs passes stufftext on with `localcmd`, so for those recordings it is the only filter): it rejects the whole string if it contains `$`, otherwise it splits the text at `;` and newlines (outside double quotes), tokenizes every command and allows only `echo ...`, `infobar ...`, `cl_particles_reloadeffects`, `defer clear`, `cl_cmd ...` / `qc_cmd_cl ...` (but `cl_cmd settemp <name> <value>` only for a temporary name, below) and `set` / `settemp <name> <value>` for a temporary name: `_` followed by letters, digits and `_`, not starting with `_cl_`, and not an existing cvar that is engine-registered (no `CF_ALLOCATED`) or `CF_ARCHIVE`. Everything else (bare cvar assignments, `defer` with a command, `cd`, `packet`, `unset`, `bind`, `connect`, `demo_*` ...) rejects the string. A rejected string is dropped with a `Con_DPrintf`. |
| `svc_sound`, `svc_stopsound` | normal; the one-shot filter applies |
| `svc_temp_entity` | normal (CSQC `Parse_TempEntity` first) |
| `svc_damage` | `V_ParseDamage` (QC may send one explicitly) |
| `svc_updatestat`, `svc_updatestatubyte` | redirected to the slot's stats (9.2) |
| `svc_setview` | updates the watched slot's `viewent` (10.3) |
| `svc_setangle` | read and ignored (9.4) |
| `svc_particle`, `svc_effect`, `svc_effect2`, `svc_pointparticles`, `svc_pointparticles1`, `svc_trailparticles` | normal |

Everything else stops the payload: `svc_serverinfo`, `svc_signonnum`, `svc_disconnect`, entity frames, `svc_clientdata`, `svc_downloaddata`, `svc_csqcentities`, precache, lightstyle, intermission and so on.

### 10.3 View entity of the watched slot
Xonotic switches a client's view with `WriteByte(MSG_ONE, SVC_SETVIEW)` for spectating (`QC server/client.qc:1895`), respawn (`:307`, `:872`) and vehicles (`common/vehicles/vehicle/bumblebee.qc:225,353`). Those bytes are in PRIV (00 section 5.4). The engine's own clientcamera setview is in POV `VIEWENT` (00 section 5.2). The reader keeps one `viewent` per slot, written by whichever arrives last: a POV `VIEWENT` field, or a PRIV `svc_setview` of the watched slot. `viewent == slot+1` or 0 means first person.

Limitation: PRIV of an unwatched slot is not parsed, so a slot that switched view via QC `SVC_SETVIEW` while unwatched shows first person when selected, until its next setview. Proper fix is on the writer side (section 20 item 3).

---

## 11. POV selection, fallback, and the roster for CSQC

### 11.1 Selectable slot
A slot is selectable when `slot < maxclients && slots[slot].active && slots[slot].npov > 0`. This list is `cl_demo_mvslots`.

### 11.2 `static void CL_MVDemo_SetPOV(int slot, qbool user)` (slot −1 = freecam)
```
if slot == mvd.pov: return
mvd.pov = slot; mvd.pov_serial++
src = slot >= 0 ? slots[slot].stats : basestats
memcpy(cl.stats, src, MVD_POV_STAT_LIMIT*4)
CL_MVDemo_POVChanged(false)
CL_MVDemo_ApplyViewEntity()
set cvar cl_demo_pov to (slot+1) with pov_cvar_guard
```
`CL_MVDemo_POVChanged(false)`: `cl.olditems = cl.stats[STAT_ITEMS]; cl.activeweapon = cl.stats[STAT_ACTIVEWEAPON]; memset(cl.item_gettime, 0, sizeof(cl.item_gettime)); cl.weapontime = cl.time; cl.faceanimtime = 0; cl.cshifts[CSHIFT_DAMAGE].percent = 0; cl.cshifts[CSHIFT_BONUS].percent = 0; v_dmg_time = 0`. It does not bump the serial. Used by SetPOV, FULL POV entries of the watched slot, and seek completion.

### 11.3 `static void CL_MVDemo_ResolvePOV(void)`
```
if mvd.pov_request_pending: mvd.pov_request_pending = false; CL_MVDemo_ApplyPOVRequest()   // 11.4
if !mvd.synced or CL_Demo_Seeking(): goto publish             // hold the selection until the match state is complete
if mvd.pov >= 0 and not selectable(mvd.pov):
    next = cl_demo_pov_follow ? first selectable non-observer slot with entnum > pov+1, wrapping : -1
    CL_MVDemo_SetPOV(next, false)                            // "target left -> next player or freecam"
if mvd.pov < 0 and cl_demo_pov.integer > 0 and selectable(cl_demo_pov.integer-1):
    CL_MVDemo_SetPOV(cl_demo_pov.integer-1, false)           // requested before data arrived
else if mvd.pov < 0 and cl_demo_pov.integer == 0 and cl_demo_pov_auto.integer and !mvd.pov_autopicked
   and some non-observer slot is selectable:
    CL_MVDemo_SetPOV(that slot, false); mvd.pov_autopicked = true
publish:
set cl_demo_pov_active to mvd.pov + 1 (only if the formatted value changed)
```
`synced` is cleared by `CL_MVDemo_ResetMatch` and set when the FULL ROSTER and the end of the FULL POV chain of the same tick have been parsed (8.2, 8.3). This matters after a KEY seek: `ResetMatch` empties every slot, and without the guard the first `CL_Demo_Frame` after the KEY would see the watched slot as "left" and throw the user's selection away.

A generation change on the watched slot, meaning slot reuse, shows up as `memset` plus `npov = 0` in ROSTER. That makes the slot unselectable until its ENTRYFULL POV arrives, so the fallback runs. The viewer never silently jumps to the new occupant.

### 11.4 `cl_demo_pov` callback
`static void CL_Demo_POV_Callback(cvar_t *var)` (note: `Cvar_SetQuick` calls the callback even when the value did not change, `cvar.c:398,431-434`):
- if `mvd.pov_cvar_guard`, return (the engine set it);
- otherwise only set `mvd.pov_request_pending = true` and return. **The callback never calls `SetPOV` and never touches `cl.stats`**: QC may `cvar_set("cl_demo_pov")` from inside `CSQC_UpdateView`, and changing `cl.stats` there would give the rest of that CSQC frame the new player's stats under the old POV (04 §4.2, §11.3). The request is evaluated by `CL_MVDemo_ApplyPOVRequest()`, called at the start of `CL_MVDemo_ResolvePOV` (so in `CL_Demo_Frame`, before the next `CSQC_UpdateView`), with the rules below;
- if not `mvd.active`, keep it (the value is applied by `ResolvePOV` once data arrives);
- `v = cl_demo_pov.integer`:
  - `v == 0` → `SetPOV(-1, true)`;
  - `1 ≤ v ≤ maxclients` and selectable → `SetPOV(v-1, true)`;
  - `1 ≤ v ≤ maxclients`, not selectable, and (`!synced` or seeking) → keep as a request (ResolvePOV applies it later);
  - otherwise `Con_Printf("cl_demo_pov: %i is not an active player\n", v)` and put the cvar back to `pov+1` under the guard.
- Afterwards set `cl_demo_pov_active` to `pov+1` (0 in freecam). `CL_MVDemo_SetPOV` called by the engine's own fallback/auto-pick also runs only inside `CL_Demo_Frame` (11.3), so `cl_demo_pov_active` and `cl.stats` change together, once per frame.

### 11.5 Exposure to CSQC (no new builtin)
- `cl_demo_multiview` tells CSQC it is in multiview playback. `isdemo()` stays true.
- `cl_demo_mvslots` lists the selectable slots with generation and flags. Names, teams and frags come from the scoreboard that the base stream already carries (`getplayerkeyvalue`, `entcs`), because the recorder receives all `svc_updatename/frags/colors`.
- `cl_demo_pov` (read/write) and `cl_demo_pov_serial` (read-only) describe the selection. QC switches POV with `cvar_set("cl_demo_pov", ftos(entnum))`. That is allowed, because the cvar is not `CF_READONLY` (`prvm_cmds.c:838`).
- `cl_demo_time`, `cl_demo_length`, `cl_demo_keyframes`, `cl_demo_speed`, `cl_demo_paused`, `cl_demo_seeking` and `cl_demo_seektarget` drive the timeline. QC seeks with `localcmd("demo_seek 123.4\n")` and pauses with `localcmd("pausedemo\n")`.

The cvar strings stay under 4 KB. Updating them only on change costs at most one `Z_Malloc` per change (`cvar.c:401-407`, `Z_Malloc` at `:406`).

---

## 12. Speed, pause, sound

### 12.1 Speed hook
`cl_main.c` `CL_Frame`, the demo branch at `:2859-2865` becomes:
```c
if (cls.demoplayback)
{
	clframetime *= host_timescale.value;          // kept for compatibility (slowmo in demos)
	if (!cls.timedemo)
		clframetime *= cl_demo_speed.value;       // [NEW]
	if (cls.demopaused)
		clframetime = 0;
}
```
The per-frame advance is capped at `0.1 × speed` (`cl_main.c:2819,2849`). At 16× and 60 fps that is about 0.27 s of game time per frame, about 17 ticks at 64 Hz, which the existing read loop already handles (the `cl.time < newtime - 0.1` rule at `cl_parse.c:3298-3299` only acts when the demo runs ahead of `cl.time`).
The fixed-framerate capture path (`cl_main.c:2831-2841`) is multiplied too, so `cl_capturevideo` at 2× produces a 2× video.
`cl_demo_speed` is a cvar, so it survives `CL_Disconnect` and seeks. It is reset to 1 only in `CL_MVDemo_Open`, so a new `playdemo` starts at 1×.

### 12.2 Pause
- `CL_PauseDemo_f` (`cl_demo.c:728-735`): after toggling, **only if `cls.demoplayback`**, set `mvd.autopaused_at_end = false` and call `CL_Demo_UpdateSoundState()`. `pausedemo` is also used while *recording* a demo of a live game (`CL_WriteDemoMessage`, `cl_demo.c:116`); there it must keep today's behaviour and must not pause live game sounds.
- `cls.demopaused` is reset by `CL_DisconnectEx` (`cl_main.c:465`). A seek never disconnects (section 13), so pause survives seeks. Seeking while paused shows the target frame and stays paused.
- `CL_ReadDemoMessage` still reads while paused if a seek is running (section 7).
- At the end, `CL_Demo_End` sets `cls.demopaused = true` and `mvd.autopaused_at_end = true` (section 14).

### 12.3 Sound state, `static void CL_Demo_UpdateSoundState(void)`
```
if !cls.demoplayback: return                               // never touches live play
mute = !cls.timedemo && cl_demo_speed_mute.value > 0 && cl_demo_speed.value >= cl_demo_speed_mute.value
cl_demo_suppress_oneshot_sounds = CL_Demo_Seeking() || mute
cl_demo_suppress_effects = CL_Demo_Seeking()
want_pause = cls.demopaused || cl.paused || mute
if want_pause or want_pause != mvd.sound_paused: S_PauseGameSounds(want_pause); mvd.sound_paused = want_pause   // snd_main.c:1749
```
While `want_pause` holds, `S_PauseGameSounds(true)` is re-applied every frame (one loop over `total_channels`, cheap), because looping sounds started after the pause (for example by a seek's fast-forward) would otherwise play.
`svc_setpause` (`cl_parse.c:4139-4146`) calls `S_PauseGameSounds(cl.paused)` directly. Change it to `if (cls.demoplayback) CL_Demo_UpdateSoundState(); else S_PauseGameSounds(cl.paused);` so the two do not fight.
`CL_MVDemo_Close` calls `S_PauseGameSounds(false)` if `mvd.sound_paused`, and clears both flags. Without that, game sounds would stay paused after leaving a paused demo.
Sounds play at normal pitch at speeds other than 1×. Pitch scaling is out of scope.

One-shot filter. `snd_main.c` `S_StartSound_StartPosition_Flags` (`:1571`), right after the `snd_renderbuffer == NULL || sfx == NULL || nosound` early return (`:1575-1576`):
```c
if (cl_demo_suppress_oneshot_sounds && sfx != &changevolume_sfx
 && !(sfx->flags & SFXFLAG_MENUSOUND)
 && !(flags & CHANNELFLAG_FORCELOOP)
 && !(sfx->fetcher && sfx->loopstart < sfx->total_length))
	return -1;
```
Looping sounds still start (the same test the engine uses at `snd_main.c:1163`), so entity and ambient loops are present after a seek. Static sounds (`S_StaticSound`) do not go through this function. CSQC `sound()`/`localsound` one-shots are dropped too (04 relies on this).

---

## 13. Seek

### 13.1 Model
A seek never calls `CL_Disconnect` and never reopens the file. There are two ways to reach the target:
- **KEY / restart:** set `cls.signon = 0`, `FS_Seek` to a keyframe, and parse its join stream. Its `svc_serverinfo` runs `CL_ClearState`, which shuts down and restarts the CSQC VM; models stay cached. Then fast-forward.
- **FF only:** forward seeks within reach of the current position just read ahead without pacing.

`keys[0]` (RESTART, `data_start`) is the implicit keyframe for legacy demos and the last-resort fallback for MV files (whose KEY 0 sits at tick 0 anyway). Its "join stream" is the start of the demo itself (HDR, csprogs records, join state), so it is parsed as normal records.

### 13.2 `demo_seek` / `demo_skip` commands
`CL_Demo_Seek_f`:
- refuse if `!cls.demoplayback || cls.timedemo || !mvd.seekable`;
- refuse if `!mvd.times_valid`, except a positive relative skip;
- parse `t` (absolute, or relative per section 5);
- set `mvd.seek_pending = true; mvd.seek_pending_rel = t`; set `cl_demo_seeking 1` and `cl_demo_seektarget` right away.

Several seeks in one frame collapse into the last one. Scrubbing a timeline issues many seeks and only the last counts.

### 13.3 `void CL_Demo_SeekPlan(void)`
It runs at the top of `CL_ReadDemoMessage`. At that point nothing is mid-parse and `Cbuf_Execute` is not on the stack.
```
mvd.slice_start = Sys_DirtyTime()                    // every frame, also when nothing is pending
if mvd.seekstate == MVSEEK_PENDING:
    if mvd.pending_frames++ >= 1: CL_Demo_SeekStartKey()     // the frame showing "Seeking…" was drawn
    return
if !mvd.seek_pending: return
if mvd.seekstate == MVSEEK_KEY: return               // finish the key load first
if cls.signon != SIGNONS and mvd.seekstate == MVSEEK_NONE: return   // still loading the demo
mvd.seek_pending = false
rel = max(0, mvd.seek_pending_rel); if length known: rel = min(rel, max(0, length - 0.001))
target = mvd.start_time + rel                        // legacy without valid times: cl.mtime[0] + rel (13.8)
cur = cl.mtime[0]
ffmax = cl_demo_seek_ffmax.value > 0 ? cl_demo_seek_ffmax.value : max(mvd.keyinterval, 5)
k = last index with keys[k].time <= target         // binary search; RESTART is keys[0], a KEY with equal time wins
if target >= cur and (keys[k].time <= cur or target - cur <= ffmax):
    begin FF: seek_target = target; seekstate = MVSEEK_FF
    if mvd.at_end: at_end = false; if autopaused_at_end: cls.demopaused = false, autopaused_at_end = false
    CL_Demo_UpdateSoundState(); CL_Demo_UpdateCvars(); return
// backward, or far forward: key load
seek_target = target; seek_key = k; seekstate = MVSEEK_PENDING; pending_frames = 0
CL_Demo_UpdateCvars()                                // cl_demo_seeking 1 is visible before the VM is torn down
```

`static void CL_Demo_SeekStartKey(void)`:
```
S_StopAllSounds()                          // CL_ClearState does it too; done explicitly so a failed key is silent
CL_MVDemo_ResetMatch()                     // slots empty, npov 0, owners 0, basestats 0, synced = false; mvd.pov kept as the request
if mvd.csprogs: re-arm cls.caughtcsprogsdata (13.6)
cls.signon = 0                             // svc_signonnum checks (cl_parse.c:4152-4153)
mvd.at_end = false; if autopaused_at_end: cls.demopaused = false, autopaused_at_end = false
FS_Seek(cls.demofile, keys[seek_key].offset, SEEK_SET)
seekstate = (keys[seek_key].kind == MVD_KEYKIND_KEY) ? MVSEEK_KEY : MVSEEK_FF
seek_key_nextpart = 0; slice_start = Sys_DirtyTime()
CL_Demo_UpdateSoundState(); CL_Demo_UpdateCvars()
```
`cl.loadcsqc`, `cl.loadbegun` and the rest are reset by `CL_ClearState`/`CL_ParseServerInfo` (`cl_parse.c:1913-1916`) when the KEY's serverinfo is parsed.

### 13.4 Parsing a KEY, `static void CL_MVDemo_ParseKEYPart(void)` (00 section 5.5)
Called from `ReadSideRecord` while `seekstate == MVSEEK_KEY`. The whole record is in `mvd_rec`, readcount 5.
```
key_id = ReadLong; tick = ReadLong; t = ReadFloat; part = (u16)ReadShort; kflags = ReadByte
n = mvd_rec.cursize - 20
if badread or n < 1 or n > cl_message.maxsize: CL_Demo_SeekAbort("bad KEY part"); return
if key_id != keys[seek_key].key_id or part != seek_key_nextpart: CL_Demo_SeekAbort("KEY sequence broken"); return
seek_key_nextpart++
memcpy(cl_message.data, mvd_rec.data + 20, n); cl_message.cursize = n; MSG_BeginReading(&cl_message)
CL_ParseServerMessage()                                   // normal (unrestricted) mode
if (cls.signon != SIGNONS) Cbuf_Execute((cmd_local)->cbuf) // runs cl_begindownloads -> CL_VM_Init synchronously
if !cls.demoplayback: return
if kflags & LAST:
  if cls.signon != SIGNONS: CL_Demo_SeekAbort("KEY did not reach signon 4"); return
  seekstate = MVSEEK_FF; slice_start = Sys_DirtyTime()    // continue with the FULL OWNERS/ROSTER/POV after the key
```
The KEY load itself ignores the per-frame budget. `CL_VM_Init` cannot be split, and the parts must be consumed back to back. Expected cost is 100-500 ms, dominated by Xonotic `CSQC_Init` plus `CL_SetupWorldModel` → renderer new-map. It is measured in test T-SEEK-COST.

Things that must not happen during a KEY load or restart:
- `cl_parse.c` `CL_ParseServerInfo` (`:1691-1700`): wrap `SCR_BeginLoadingPlaque(false);` (`:1693`) and `FS_UnloadPacks_dlcache();` (`:1696`) in `if (!CL_Demo_Seeking())`. Keep `S_StopAllSounds()`. This stops a loading screen being drawn synchronously (`cl_screen.c:1837-1856`) and avoids unloading dlcache packs the cached map came from. Without `scr_loading`, `SCR_PushLoadingScreen` does not redraw (`cl_screen.c:1895-1896`).
- `cl_parse.c` `CL_SignonReply` case 4 (`:1657-1667`): skip `Mod_FreeQ3Shaders()`, `Mod_PurgeUnused()`, `S_PurgeUnused()` and `Con_ClearNotify()` while `CL_Demo_Seeking()`. The same models and sounds are needed again immediately, and the notify lines should survive a seek.
- `cl_parse.c` `svc_serverinfo` (`:3988-3990`): call `if (!CL_MVDemo_OnServerinfo()) break;` before `CL_ParseServerInfo()`. `OnServerinfo` returns true when seeking or when this is the first serverinfo of linear playback (it sets `seen_serverinfo`). Otherwise it is an unexpected map change inside an MV file (00 promises one map per file). It prints a warning, sets `seekable = false`, runs `CL_MVDemo_ResetMatch()`, and returns true so parsing continues as a legacy demo would.

`CL_Demo_SeekAbort(reason)`: `Con_Printf("demo_seek failed: %s\n")`.
- If `seek_key > 0`, retry with `seek_key - 1`: set `MVSEEK_PENDING` (pending_frames = 1, so it starts next frame). This works down to `keys[0]` = restart from `data_start`.
- If the restart from `data_start` itself fails, `CL_Disconnect()`.

### 13.5 Fast-forward, `qbool CL_Demo_SeekStep(void)`
It is called from the paced check while `seekstate == MVSEEK_FF` and `cls.signon == SIGNONS`. Before signon 4 (restart path) the existing "always read until connected" rule applies, so it is not called.
```
if cl.mtime[0] >= seek_target and (!mvd.active or (!CL_MVDemo_NextIsSideRecord() and mvd.synced)):
    CL_Demo_SeekFinish(); return true            // the MVD records of the target tick were drained first
if a record was read in this slice and Sys_DirtyTime() - slice_start > cl_demo_seekbudget.value: return true      // continue next frame
return false                                                                  // read one more record
```
The `synced` condition makes a seek whose target is exactly a key time continue until the FULL ROSTER/POV after the KEY are parsed (2.4). If they never come (truncated file), the EOF path finishes the seek (section 14).

During FF (`CL_Demo_Seeking()` true):
| concern | hook |
|---|---|
| time snap | `cl_parse.c` `CL_NetworkTimeReceived` `:3292`: `if (cls.timedemo || CL_Demo_Seeking() || cl.mtime[1] == cl.mtime[0] || cls.signon < SIGNONS)` → `cl.time = cl.mtime[1] = newtime`. `CSQC_UpdateNetworkTimes` follows as today. |
| no interpolation | `cl_main.c` `CL_UpdateNetworkEntity` `:1171`: `if (cl_nolerp.integer || cls.timedemo || CL_Demo_Seeking()) interpolate = false;` |
| one-shot sounds | 12.3 filter (`cl_demo_suppress_oneshot_sounds`) |
| particles | `cl_particles.c` `CL_NewParticle` `:702`: `if (!cl_particles.integer || cl_demo_suppress_effects) return NULL;` (callers already handle NULL). Also an early return at the top of `CL_NewParticlesFromEffectinfo` (definition at `:1569`) and `CL_ParticleEffect_Fallback` (definition at `:1024`) to skip their trace/dlight work. |
| decals | `gl_rmain.c` `R_DecalSystem_SplatEntities` `:9506`, `cl_particles.c` `CL_SpawnDecalParticleForSurface` `:959` and `CL_SpawnDecalParticleForPoint` `:981`: `if (cl_demo_suppress_effects) return;` |
| light flashes | `cl_main.c` `CL_AllocLightFlash` `:852`: `if (cl_demo_suppress_effects) return;` |
| prints | `cl_parse.c` `svc_print` `:3928` and `svc_centerprint` `:3935`: still read the string, then `if (cl_demo_suppress_effects) break;` |
| damage | POV DAMAGE not applied while seeking (8.2) |
| stufftext | not suppressed, because it carries state (cvars and `csqc_*`). Commands queue in the cbuf and run on the next host-frame pass (or immediately before signon 4). One 20 ms slice cannot overflow `CMDBUFSIZE` (655360, `qdefs.h:100`). |
| CSQC | keeps receiving `CSQC_Ent_Update`, `Parse_TempEntity`, `StuffCmd` and so on. `think`/`predraw` run only in `UpdateView`, once per rendered frame. QC must check `cl_demo_seeking` to skip gibs, casings, kill-feed sounds and notification sounds it would spawn while FF runs (dependency, section 20). |

The world is drawn between slices at whatever time has been reached. HUD and timeline show `cl_demo_seeking 2` and the target time.

### 13.6 Keeping the embedded csprogs across seeks
`cl_parse.c` `CL_StopDownload`, next to `cls.caughtcsprogsdata = … memcpy …` (`:1440-1443`): add `CL_MVDemo_NoteCSProgs(cls.caughtcsprogsdata, cls.caughtcsprogsdatasize);`.
That function keeps a copy in `mvd.pool` when `cls.demoplayback`.
`CL_Demo_SeekStartKey` re-arms it: if `cls.caughtcsprogsdata == NULL`, allocate a copy from `cls.permanentmempool`. `CL_VM_Init` (`csprogs.c:1002-1012`) then uses it whenever size and CRC match the KEY's `csqc_progsize`/`csqc_progcrc` stufftexts. If no copy was caught (the file was already in `dlcache/`, or matched the local `csprogs.dat`), `CL_VM_Init` finds it on disk as it did on the first load. csprogs is never embedded in KEYs (00 section 5.5), so this matters.

### 13.7 `static void CL_Demo_SeekFinish(void)`
```
cl.mtime[1] = cl.mtime[0]; cl.oldtime = cl.time = cl.mtime[0]   // CL_LerpPoint returns 1 until the next tick
for i in [0, cl.num_entities): e = &cl.entities[i]
    e->persistent.lerpdeltatime = 0; e->persistent.trail_allowed = false
    VectorCopy(e->state_current.origin, e->persistent.oldorigin/neworigin); angles likewise
cl.num_particles = cl.free_particle = 0
memset(cl.dlights, 0, sizeof(dlight_t)*cl.max_dlights); cl.num_dlights = 0
memset(cl.effects, 0, sizeof(cl_effect_t)*cl.max_effects); cl.num_effects = 0
memset(cl.beams, 0, sizeof(beam_t)*cl.max_beams); cl.num_beams = 0
for all slots with npov: s[1] = s[0]                              // no POV lerp across the jump
cl.csqc_printtextbuf_len = 0; cl.csqc_printtextbuf[0] = 0
seekstate = MVSEEK_NONE
CL_MVDemo_ResolvePOV()                                            // the hold of 11.3 ends here
CL_MVDemo_POVChanged(false); mvd.pov_serial++                     // QC resets smoothing / InterpolateOrigin
CL_Demo_UpdateSoundState(); CL_Demo_UpdateCvars()
if mvd.seek_pending: leave it; CL_Demo_SeekPlan handles it next frame
```
Decals from before an FF-only seek are kept; they would exist anyway. A KEY seek starts from a clean world, because `CL_ClearState` reallocates everything.

Known limitation: a looping sound started by server-side `sound()` before the key, and not re-created by CSQC or by static sounds, is missing after a KEY seek until it is restarted.

### 13.8 Skip and legacy demos
`demo_skip n` is `demo_seek` with a relative target.
On legacy demos:
- `keys = {RESTART data_start}`;
- backward seeks restart from the start and fast-forward;
- forward seeks fast-forward;
- with no valid times (client demos without leading `svc_time`, or files with map changes), only forward relative skips work: the target is `cl.mtime[0] + n`, and the FF stops at the first `mtime[0]` at or past it.

### 13.9 Seek edge cases
- Target past the end: clamped to `length - 0.001`. FF that reaches EOF calls `CL_Demo_End`, which finishes the seek (`SeekFinish`) and pauses.
- A new seek during FF: picked up by `SeekPlan` in the next frame. It may switch from FF to a key load.
- A new seek during a key load: kept pending until the key finishes (13.3).
- `svc_disconnect` during FF or key: goes through `CL_Demo_End` (14).
- Timedemo or `-benchmark`: seeking refused.
- Pause during seek: allowed. The seek finishes and the demo stays paused.
- `cl_demo_pov` set during a key load: stored as a request (11.4) and applied by `ResolvePOV` once synced.
- Seek target inside a FULL POV chain split by `CONT`: `synced` stays false until the chain ends, so FF keeps reading.

---

## 14. End of demo, `qbool CL_Demo_End(fs_offset_t rewind_to)`

Called on EOF, a short payload read, reaching `file_end`, or `svc_disconnect` (`cl_parse.c:3921`, new first statement of the case: `if (cls.demoplayback && CL_Demo_End(-1)) break;`).
```
if mvd.seekstate == MVSEEK_KEY: CL_Demo_SeekAbort("end of file inside KEY"); return true
if mvd.seekstate == MVSEEK_PENDING: return true                  // a retry is already planned
if CL_Demo_Seeking(): CL_Demo_SeekFinish()
pausable = mvd.active && cl_demo_endpause.integer && cls.demonum == -1 && !cls.timedemo
           && !Sys_CheckParm("-demo") && !Sys_CheckParm("-capturedemo")
           && !cl_capturevideo.integer && !cls.capturevideo.active   // a capture ends with the demo (cl_capturevideo_demo_stop)
if !pausable: return false                     // caller does today's CL_Disconnect / CL_NextDemo
if rewind_to >= 0: FS_Seek(cls.demofile, rewind_to, SEEK_SET)
mvd.at_end = true; cls.demopaused = true; mvd.autopaused_at_end = true
CL_Demo_UpdateSoundState(); Con_Print("End of demo (paused). Use demo_seek or stopdemo.\n")
return true
```
Unpausing at the end reads the end again and pauses again. Any seek clears `at_end` and, if the pause was automatic, unpauses (13.3). `stopdemo` and `disconnect` work as before.
For `svc_disconnect` (00 section 6.4 puts one right before the trailer), the record is not re-read; the next read reaches `file_end = idx_offset` and pauses again. Legacy behaviour (`cls.demonum != -1` → `CL_NextDemo`, `cl_parse.c:3922-3923`) is untouched because `pausable` requires `demonum == -1`.

---

## 15. State lifetime and `CL_Disconnect` hygiene

| state | lives in | cleared by |
|---|---|---|
| speed | cvar `cl_demo_speed` | `CL_MVDemo_Open` (set to 1) |
| POV request | cvar `cl_demo_pov` | Open (set to 0) |
| pause | `cls.demopaused` | `CL_DisconnectEx` (`cl_main.c:465`); never touched by seeks |
| seek state, pending target | `mvd.*` | `CL_MVDemo_Close`; set again only by commands |
| index, header, csprogs copy | `mvd.*` in `mvd.pool` | Close |
| per-slot stats/view/roster, owners | `mvd.slots`, `mvd.owners` in `mvd.pool` | `CL_MVDemo_ResetMatch` (Open, KEY start), Close |
| read-only cvars | cvars | Close resets them to 0 / "" |
| sound pause | `S_PauseGameSounds` | Close → `S_PauseGameSounds(false)` |
| suppress flags | globals | Close and `SeekFinish` |
| per-level view data (`cl.viewentity`, `cl.stats`, …) | `cl` | rebuilt every frame by `CL_Demo_Frame` |

`CL_MVDemo_Close`:
- `if (!mvd.open) return;`
- `Mem_EmptyPool(mvd.pool)`;
- zero `mvd` except `pool`;
- clear the suppress flags, `cl_parse_restricted = false`;
- `S_PauseGameSounds(false)` if it was paused;
- reset the read-only cvars.

Global-state hygiene inside the engine:
- `cl_message` is reused for PRIV and KEY svc bytes. The base record that was just parsed has been consumed fully by then, so nothing is nested. MVD bodies use their own `mvd_rec` buffer, never `cl_message`.
- `cl_parse_restricted` and `mvd.priv_slot` are set and cleared around exactly one `CL_ParseServerMessage` call.
- A `Host_Error` inside it longjmps to the host frame (`host.c:75`), and `CL_DisconnectEx` (`host.c:133`) → `CL_StopPlayback` → `CL_MVDemo_Close` runs. Also reset `cl_parse_restricted = false` and `mvd.priv_slot = -1` in `CL_Parse_ErrorCleanUp` (`cl_parse.c:4317`, called from `cl_main.c:414`), which runs before `CL_StopPlayback`.
- `CL_Demo_UpdateSoundState` and the pause hook return immediately unless `cls.demoplayback`, so live play is unaffected.

---

## 16. Engine side of demo download

Approved design: the announce, the `mvdemo_download` alias, `mvdemo_list` and the autodownload cvars live in QC and cfg (04 section 17); the server-side download permission is 01/03 (`sv_allowdownloads_mvdemo`). The engine registers **no** `mvdemo_*` command, because a registered command would collide with the cfg alias of the same name.

The only engine change on the client is where a built-in transfer of a match demo is saved. Today, for Xonotic (`IS_NEXUIZ_DERIVED`), `CL_StopDownload` stores every download as `dlcache/<name>.<size>.<crc>` (`cl_parse.c:1423-1437`), which gives a `.dem.<size>.<crc>` name. With the change, a match demo lands at a stable path next to curl's (`libcurl.c:966-970` puts `curl --as <path>` at `dlcache/<path>`).

`cl_parse.c` `CL_StopDownload`, inside the finished-file branch, before `existingcrc = FS_CRCFile(...)` (`:1423`):
```c
if (CL_MVDemo_IsMatchDemoPath(cls.qw_downloadname))   // ^demos/mv/[A-Za-z0-9_.-]+\.dem$ , no "..", length <= 200
{
	char name[MAX_QPATH*2];
	dpsnprintf(name, sizeof(name), "dlcache/%s", cls.qw_downloadname);
	if (FS_FileExists(name) && (FS_CRCFile(name, &existingsize) != crc || (int)existingsize != size))
	{
		// keep the .dem extension so playdemo and dir patterns still work
		dpsnprintf(name, sizeof(name), "dlcache/%.*s.%i.dem", (int)strlen(cls.qw_downloadname) - 4, cls.qw_downloadname, crc);
	}
	if (!FS_FileExists(name))
		FS_WriteFile(name, cls.qw_downloadmemory, cls.qw_downloadmemorycursize);
	Con_Printf("Downloaded match demo to %s (playdemo %s)\n", name, name);
}
else
	{ /* existing code :1423-1458 */ }
```
Why this is safe without a "requested name" check: `cls.qw_downloadname` already passed `FS_CheckNastyPath` in `CL_DownloadBegin_f` (`cl_parse.c:1521`); the target stays inside `dlcache/`; only `.dem` files under `demos/mv/` qualify, and `.dem` files are never loaded as packs or configs. Today's code already lets a server write `dlcache/<name>.<size>.<crc>` for any name.

`CL_DownloadFinished_f` calls `CL_BeginDownloads(false)` after a mid-game download (`cl_parse.c:1569`). That is harmless: `loadfinished` is already true, and the only side effect is one unmatched `SCR_PopLoadingScreen` debug message (`cl_screen.c:1905`). It is checked by test T-DL-3.

---

## 17. Compatibility

- **Stock engines with the new file:** they skip every bit31 record (`cl_demo.c:257-261`) without a size check, so KEY, IDX and FOOTER are safe. They play the base stream as an observer demo of `R`. The embedded new csprogs then sees `cl_demo_multiview` as an undefined cvar, which reads as 0, and must behave like a plain demo (QC dependency).
- **New engine with old demos:** `mvd.active` stays false and every MV hook is inert. Behaviour changes for all demos:
  - `cl_demo_speed`, default 1, has no effect at default;
  - `pausedemo` during playback now also pauses sounds (not while recording);
  - the EOF length read is checked, which only fixes a possible infinite loop or garbage parse;
  - `demo_seek`/`demo_skip`/`demo_info` are available, using the prescan when `cl_demo_prescan 1`;
  - KEY-load suppressions (loading plaque, dlcache unload, signon-4 purge) apply only while seeking.
- **New engine with `version_major != 1`:** `ParseHDR` prints `"multiview demo version %d is not supported; playing as a normal demo"` and leaves `active = false`. All MV records are then skipped, as on a stock engine. Any `version_minor` is accepted (00 section 9).
- **Live play:** no hook runs unless `cls.demoplayback`. The `svc_setview`, `svc_setangle`, `svc_clientdata`, `svc_updatestat`, `svc_setpause` and `svc_disconnect` changes are guarded by `CL_MVDemo_Active()` / `cls.demoplayback`. The `CL_StopDownload` rule only affects `demos/mv/*.dem` names.
- **Client-recorded demos** of a server that ran a recorder: unaffected. The recorder is a pseudo-client, and its stream never reaches real clients.
- **PK3-packed demos** (deflated): play and seek, but every backward `FS_Seek` restarts zlib (`fs.c:3412-3430`). Expect about 0.3 s extra per 50 MB per KEY seek. Trailer lookup at `size - 48` costs one full decompress at open.

---

## 18. Edge cases (checklist)

| case | behaviour |
|---|---|
| Player joins mid-match | ROSTER CONNECT (new gen) followed by an ENTRYFULL POV once the slot qualifies (00 7.2). The slot becomes selectable and appears in `cl_demo_mvslots`. |
| Connecting human with no POV yet | in ROSTER, not selectable until its first POV. |
| Watched player leaves | ROSTER DISCONNECT → `ResolvePOV` picks the next non-observer by entnum (or freecam with `cl_demo_pov_follow 0`). `pov_serial++`. |
| Slot reused | gen differs → slot wiped, unselectable until its ENTRYFULL POV. The viewer is moved away (11.3). |
| Disconnect + connect same slot in one tick | two ROSTER entries applied in order (8.3). |
| Bots | identical to players; flags bit0 in `cl_demo_mvslots`. |
| Spectators / observers | selectable manually (flags bit1). Auto-pick and fallback skip them. Their view follows their `viewent` (10.3). |
| Watched player in a vehicle | `viewent` = vehicle entity from PRIV setview; `cl.playerentity` stays the player; viewmodel entities hidden (9.6). |
| maxclients 255 | slots array 339 KB, owners 256 KB. POV records split with `CONT` by the writer; FULL chain tracking handles any number of records per tick. `cl_demo_mvslots` ≤ 3570 chars. |
| MVD record > 65600 | prescan: end of playable data; linear: skipped with a warning (8.1). That slot's view stays at its last value until the next ENTRYFULL. |
| KEY part svc > 65536 or broken sequence | seek abort and retry with the previous key (13.4). |
| KEY whose LAST part is missing (crash during keyframe write) | removed from the prescan index (6.4); if reached anyway, abort and retry. |
| Crash-truncated file | no FOOTER → prescan → `file_end` = end of the last complete record. Linear play stops there and pauses; seeks within the valid range work. |
| FOOTER present but IDX corrupt | prescan fallback (6.3). |
| `svc_serverinfo` in the middle of an MV file | warning, seeking disabled, match state reset (13.4). |
| `cl_demo_pov` set by QC to an inactive slot | refused and restored, or kept as a request while not synced (11.4). |
| Seek while CSQC is missing (no csprogs found) | `CL_VM_Init` disconnects, as normal playback would. |
| `Host_Error` in a PRIV or KEY body | demo stops, as for a corrupt base record; `CL_Parse_ErrorCleanUp` clears the restricted flag. |
| Speed change during FF | takes effect after the seek (FF is unpaced anyway). |
| Server paused during the match | 00 6.3: paused ticks are not recorded, so the demo has no pause. |
| User records a client demo during playback | impossible: `record` refuses while connected (`cl_demo.c:366-370`). |
| `pausedemo` while recording a live demo | unchanged; no sound pause (12.2). |
| `cl.playerentity == 0` (freecam, or before the first POV) | `cl_collision.c:310/534/785` read `cl.scores[cl.playerentity-1]` (01 D13). Guard each with `cl.playerentity >= 1 &&` in front of the `cl.scores[...]` test (the `IS_OLDNEXUIZ_DERIVED` spectator check). Identical for live play, where `playerentity` is always ≥ 1 there. |

---

## 19. Tests

Harness: a test harness with a recorded 2-minute match: 8 bots, 2 joins and 2 leaves, one slot reused, one kick of the watched bot, one player in a vehicle (if the map allows), one spectator. Also a 255-maxclients synthetic file (200 bots, 30 s) and a crash-truncated copy (`truncate -s` at 10 random offsets, including inside a KEY run). Each test runs the client with `-nosound` where sound is irrelevant, and uses `demo_info` / `demo_statehash` / `condump` output.

| id | test | pass criterion |
|---|---|---|
| T-COMPAT-1 | stock engine (`master` build) plays the MV file to the end | no error, reaches end-of-demo, `developer 1` log has no "Illegible server message" |
| T-COMPAT-2 | new engine with 3 legacy demos (server demo, client demo, demo with csprogs embedded) | `timedemo` frame count and a per-record `CL_ParseServerMessage` checksum identical to the `master` build |
| T-COMPAT-3 | live play on a local and a remote server, with `pausedemo` while recording | no MV hook active (`demo_info` says not playing); game sounds not paused by `pausedemo` |
| T-HDR | open the MV file | `cl_demo_multiview 1` before `CSQC_Init`, `cl_demo_length` equals FOOTER end − start, `cl_demo_keyframes` count equals FOOTER key_count |
| T-IDX-1 | strip the trailer (truncate at `idx_offset`) | prescan index identical to the trailer index (times, ticks, ids, offsets) |
| T-IDX-2 | corrupt the FOOTER magic, `idx_offset`, an IDX `first`, a KEY spot-check | falls back to prescan, same index |
| T-IDX-3 | truncate inside the last KEY run | that key is not in the index |
| T-PACE | compare, per rendered frame, the time of the newest POV sample of the watched slot with `cl.mtime[0]` | equal on every frame except frames following an UNREL record |
| T-POV-1 | script cycles `cl_demo_pov 1..N`, once per second | after each switch: `getstati(STAT_HEALTH)` from QC equals the POV stats value; `player_localentnum == pov` (first person); `player_localnum == R-1` |
| T-POV-2 | csqcmodel layout | no "CSQCModel: bad read" or drift warnings over a full playback with POV switching every frame (exercises the `islocalplayer` trap) |
| T-POV-3 | watched bot kicked | `cl_demo_pov` moves to the next player within the same frame; `cl_demo_pov_serial` increments; with `cl_demo_pov_follow 0` → 0 |
| T-POV-4 | slot reuse | viewer not attached to the new occupant until selected again |
| T-POV-5 | idle slot (no POV entry for several seconds), then moves | no slow-motion lerp at movement start (view lerp spans one tick) |
| T-POV-6 | vehicle / spectator | watched slot's `cl.viewentity` follows the PRIV setview |
| T-POV-7 | request timing | a test CSQC does `cvar_set("cl_demo_pov", k)` inside `CSQC_UpdateView` and reads `getstati(STAT_HEALTH)` and `cl_demo_pov_active` afterwards in the same call: both still belong to the old POV; in the next frame both belong to k |
| T-ROSTER-CONT | 255-slot file with a slot-churn tick and a FULL ROSTER spanning two `CONT` records | every listed slot stays active after the chain; unlisted slots inactive only after the last record; same for an OWNERS FULL set > 13,117 entries (synthetic file from `tools/mvdemo_dump.py --synth`) |
| T-STATS | redirection | with `pov` set, inject a base `svc_updatestat 0` and check `cl.stats[0]` unchanged; `[220..255]` follow the base; stats block with explicit-index (g = 63) and all four size codes decodes to the expected values |
| T-OWNERS | legacy viewmodel / drawonlytoclient / nodrawtoclient test entities owned by two players | only the watched player's viewmodel is linked; freecam links none; nodrawtoclient hidden only for its owner |
| T-DAMAGE | watched player takes damage | CSQC `dmg_take` set and damage cshift > 0; damage to an unwatched player has no effect |
| T-PRIV-1 | centerprint to the watched player | shown; same for an unwatched player: not shown |
| T-PRIV-2 | PRIV with `svc_stufftext "disconnect"`, `"set cl_demo_speed 64"` and with `svc_serverinfo` | first two dropped by the allowlist, third stops the payload; playback continues |
| T-SEEK-1 | 200 random `demo_seek` (forward/backward, paused/unpaused, some exactly at key times) | after each, `demo_statehash` equals the hash from linear playback at the same `cl.mtime[0]`, and `cl_demo_pov` is unchanged unless the slot was not selectable at the target |
| T-SEEK-2 | FF frame budget | during FF, wall time of `CL_ReadDemoMessage` per frame ≤ `cl_demo_seekbudget` + one record parse (log with `host_speeds`) |
| T-SEEK-COST | KEY seek latency | report median and p95 of key load time; flag if p95 > 500 ms |
| T-SEEK-3 | memory | `memstats` after 200 seeks within 5 % of after 1 seek (no leaked CSQC/progs pools) |
| T-SEEK-4 | seek into the truncated region / past the end | clamps, pauses at end, no crash |
| T-SEEK-5 | seek during a key load, and scrubbing (10 seeks per frame for 2 s) | only the last target is reached; no `Host_Error` |
| T-SEEK-6 | legacy server demo: backward seek (restart) and forward skip | statehash matches linear playback |
| T-SEEK-7 | `cl_demo_seeking` observed from QC `CSQC_Shutdown` and `CSQC_Init` during a KEY seek | non-zero in both |
| T-SND | seek with sound on | no one-shot sound starts during FF (count `S_StartSound` calls via `snd_show`); looping ambient present after; seek while paused leaves all game channels paused |
| T-SPEED | `demo_speedup` ×8 and `demo_speeddown` ×8 | ladder values printed in order; speed survives a seek; resets on new `playdemo`; game sounds paused at ≥ 4 |
| T-PAUSE | `pausedemo` | sounds pause; seek while paused shows the target, `cl_demo_paused` stays 1 |
| T-END | play to the end | pauses on the last frame (`cl_demo_endpause 1`); with 0, or while `cl_capturevideo` runs → disconnect; `startdemos` loop still advances; `-demo` still quits |
| T-255 | 200-bot file | `cl_demo_mvslots` lists 200 entries; per-frame client overhead of MV parsing < 0.5 ms (`host_speeds`) |
| T-PK3 | the MV file inside a deflated pk3 | plays and seeks correctly |
| T-DL-1 | built-in download of `demos/mv/x.dem` | file lands at `dlcache/demos/mv/x.dem`; second download with different content lands at `dlcache/demos/mv/x.<crc>.dem`; `playdemo` on both works |
| T-DL-2 | server pushes `cl_downloadbegin` with `demos/mv/../../a.cfg`, `demos/x.dem`, `demos/mv/a.cfg` | first rejected by `FS_CheckNastyPath`; the other two use today's rule (not the match-demo rule) |
| T-DL-3 | mid-game built-in download, then map change | transfer completes; no reconnect side effects |

---

## 20. Cross-section dependencies (others must agree)

1. **Format (00):** this reader implements 00 as written, including: tick group order (MVD records after DGRAM, handled by the drain of 7.1); KEY = svc-only parts with a 15-byte body header and `key_id` from 0; FULL ROSTER/OWNERS/POV after every KEY; FOOTER + chained IDX; ENTRYFULL semantics; stats block coding; VIEWENT; DAMAGE event; OWNERS.
2. **Recorder entnum (00 7.3 / 01):** `R > maxclients`, `R < MAX_EDICTS`. The reader forces `realplayerentity = R` (section 0.1) and refuses an HDR that violates this.
3. **VIEWENT (00 5.2 / 01) — requested change:** VIEWENT should be the last view entity the server sent to that client by *any* path: the engine clientcamera setview (`sv_send.c:1662-1666`) **and** QC `WriteByte(MSG_ONE, SVC_SETVIEW); WriteEntity(MSG_ONE, e)` (Xonotic spectate/respawn/vehicles, 10.3). The writer can detect that exact pair of builtin calls in its MSG_ONE capture. Without it, a slot that switched view while unwatched shows first person when selected (10.3 limitation).
4. **KEY completeness (00 5.5 / 01):**
   - everything the recorder got as one-time join state must be in the KEY: `csqc_*` stufftexts, `SV_InitCmd`/Xonotic connect-time stufftexts, scoreboard, ScoreInfo, all CSQC entities with full SendFlags, and a first E5 frame;
   - the base stream after a KEY must decode against that state, so the recorder must not defer entity updates at the KEY tick;
   - the throwaway client's own `svc_clientdata`/stats are fine; they only land in `basestats`.
5. **OWNERS (00 5.7 / 01):** list tag-attached children of owner-restricted legacy entities with the same owner (9.6), or accept that children of hidden parents may float.
6. **Stats (00 5.2.1 / 01):** the full `SV_WriteClientdataToMessage` `stats[]` array plus custom stats, side-effect free. The reader overlays only indices < 220 (`MAX_VM_STAT`).
7. **PRIV contents (00 5.4 / 01):** complete svc messages; the reader honours the allowlist in 10.2 and drops the rest of a payload at the first disallowed svc. A bot's MSG_ONE bytes appear only in the base stream (tee mode 0) or only in PRIV (tee mode 2), never both (01 7.4/9.0), so no de-duplication is needed. QC must not put state-changing commands in `stuffcmd` that multiview playback needs (they are dropped for unwatched slots and filtered by the engine allowlist and by 04's allowlist).
8. **QC client (04)** (reconciled; 04 §1 and §21 now state the same):
   - cvar names of section 5, `cl_demo_seeking` tested as non-zero (values 1 and 2 are used);
   - `cl_demo_mvslots` means "occupied and has POV state" (11.1), format `entnum:generation:flags`, flags bit0 bot, bit1 observer;
   - `player_localentnum` follows the POV (9.1), `player_localnum` stays R-1; 04 uses `View_POVEntnum()` = `cl_demo_pov_active` in multiview;
   - 04 reads `cl_demo_pov_active` (applied POV) and writes `cl_demo_pov` (request), effective at the next `CL_Demo_Frame` (11.4);
   - the engine performs auto-pick (`cl_demo_pov_auto`) and the "target left / slot reused" fallback (`cl_demo_pov_follow`, which 04 mirrors from `cl_mvdemo_follow_on_leave`); 04 adds only QC-only leave conditions (became spectator, eliminated) and freecam entry;
   - the CSQC VM is rebuilt on every KEY seek, so UI state must persist through cvars (04 section 4.4 does this);
   - skip gibs, casings and notification sounds while `cl_demo_seeking` is non-zero;
   - with `cl_demo_multiview` 0, or the cvar undefined (stock engine), behave as for a plain demo.
9. **QC server (03):** announce after the file is closed (04 section 17.1 owns the client command); the recorder pseudo-client must not receive the announce.
10. **Server download policy (01/03):** `sv_allowdownloads_mvdemo` must allow `download demos/mv/*.dem` even with `sv_allowdownloads 0`. The client saves it per section 16.

---

## 21. Corrections made in the adversarial review

1. Section 2 replaced: the draft's own HDR/POV/ROSTER/PRIV/KEY/IDX layouts did not match normative 00 (field order and sizes, u16 fieldbits, i16 velocity, u16 POVFLAGS, stats block coding, tick/time in every body, KEY 15-byte header with svc-only parts, FOOTER + chained IDX). All parsers (6.3, 6.4, 8.2-8.4, 10.1, 13.4) were rewritten against 00.
2. Tick order: 00 puts POV/PRIV/OWNERS **after** the datagram; the draft required the opposite. Added the side-record drain before paced stops (7.1) and before seek completion (13.5).
3. MVD records may be 65600 bytes > `cl_message.maxsize`; the draft read them into `cl_message`. Added `mvd_recbuf` (2.1).
4. `key_id 0` is the real tick-0 KEY in 00; the draft used it as the restart sentinel. Added `mvd_key_t.kind`.
5. KEY has no inner POV/ROSTER bodies in 00; seek now continues until the FULL records after the KEY are read (`synced`, 11.3, 13.5).
6. After a KEY seek, `ResolvePOV` would run before any POV/ROSTER arrived and discard the user's selection; added the `synced`/seeking hold.
7. OWNERS (00 5.7) was not handled at all: every legacy viewmodel would have rendered in the watched view. Added 9.6.
8. Damage: 00 carries it as a POV event, not PRIV `svc_damage`; added `V_ApplyDamage` (9.7).
9. View entity: added per-slot `viewent` from POV VIEWENT and PRIV `svc_setview` (spectate, vehicles); the draft ignored both.
10. Idle-slot lerp across many ticks fixed (`prev_tick_time`, 8.2); teleport snap without POVFLAGS.SNAP added.
11. `pausedemo` while recording a live demo would have paused live game sounds; guarded (12.2, 12.3). New loops started while paused are re-paused.
12. Download: the draft registered engine `mvdemo_available`/`mvdemo_download`/`mvdemo_list` and autodownload cvars, colliding with the approved QC/cfg alias design (04 section 17). Reduced to a save-location rule (16).
13. Cvar names aligned with 04 (`cl_demo_mvslots` with generation, `cl_demo_mvmatchid`, `cl_demo_seektarget`, `%.2f` keyframes); `cl_demo_seeking` is now set when the seek is accepted and before the VM is torn down.
14. Signon-4 purges and `Con_ClearNotify` skipped during seeks; clientdata save shrunk to the stats (the draft's 261-int count was wrong and the `m*` restore unnecessary); HDR version check uses `version_major`.
15. Line references corrected: `cl_demo.c:197` (pause check), `cl_main.c:465` (`demopaused` reset), `cl_parse.c:1746-1749`, `sv_main.c:905-910`, `cl_screen.c:1895-1896`, `cl_input.c:1495-1545`, `fs.c:3412-3430`, particle function definitions.

## 22. Cross-section reconciliation pass (05)

1. ROSTER `count` is u16 and FULL ROSTER/OWNERS sets may span `CONT` chains (00 5.3/5.7); 8.3/8.4 clear only on the first record of a chain and finalize on the last.
2. `cl_demo_pov` callback only records a request; the request, fallbacks and auto-pick are applied in `CL_Demo_Frame`, and the new read-only `cl_demo_pov_active` publishes the applied POV (11.3, 11.4). 04 reads it.
3. PRIV stufftext routing made explicit: denylist, `csqc*` dropped, then only `CSQC_Parse_StuffCmd`, never `Cbuf` (10.2).
4. OWNERS visibility also hides legacy entities tag-attached to the first-person POV (03 D8, 9.6).
5. `cl_collision.c` guard for `cl.playerentity == 0` (01 D13, section 18).
6. `demo_info` prints a machine-readable `MVINFO` line (engine-only test hook).
7. Bot MSG_ONE is never in both the base stream and PRIV (01 9.0), so section 20 item 7 needs no de-duplication.

