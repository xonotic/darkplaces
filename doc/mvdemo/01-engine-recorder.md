# 01 - Engine, server side: the multiview recorder

> **Change 2026-12-18:** the in-game download of match demos was removed: `sv_allowdownloads_mvdemo`, the client's dlcache handling of match demos, `cmd mvdemo_list`, `cl_cmd mvdemo_announce`, `mvdemo_download` and `cl_mvdemo_autodownload`. Server operators host `sv_mvdemo_dir` by HTTP themselves; with `sv_mvdemo_url` set, the server prints the download URL to the players at match end (`sv_mvdemo_announce`). The engine still refuses a download of a recording in progress (`.part`, the file being recorded, Win32 alias names, anything under `sv_mvdemo_partdir`) when `sv_allowdownloads 1`. On 2026-12-19 the now unused `mvdemo_command("lastsize")` was removed too. Text below about the removed parts describes the earlier design.
>
> **Change 2026-12-23:** recordings in progress are written to a separate folder `sv_mvdemo_partdir` (default `demos/mv-recording`) and moved into `sv_mvdemo_dir` when they stop, so an HTTP server that serves `sv_mvdemo_dir` never exposes a live omniscient recording. New `sv_mvdemo_maxage` and `mvdemo_prune` delete old demos and crash leftovers (13.3). Sections 3.1, 3.2, 12.3, 13.2, 13.3 and 15 describe this.


Implements the writer for the format in `00-format.md`. Engine tree: darkplaces (darkplaces
`d93f9c42`). QC tree: xonotic-data `qcsrc` (prefix `QC:`). Every line reference below was checked against
those trees; "insert at X" means "immediately before the statement currently at line X".

Hard requirement carried through every change: **with `sv_mvdemo 0` and no `mvdemo_start`, the bytes
sent to real clients are identical to today.** Every hook is either a pure refactor (proved identical in
section 8.1) or guarded by `sv_mvdemo_client != NULL`, which is only non-NULL while recording.

---

## 1. Summary of the design

- One recorder per server, state in a file-static `mvd_state_t mvd` in the new `sv_mvdemo.c`.
- The recorder is a **heap-allocated `client_t`** (`rec`, 775,024 bytes measured with `sizeof`) that is
  *not* in `svs.clients[]`, plus an engine-allocated edict **R** (`PRVM_ED_Alloc`, classname
  `"mvdemo_recorder"`). QC sees R as `to`/`other` in SendEntity/customize.
- Once per server frame, after the real clients were sent, `SV_MVDemo_Frame` builds the recorder's
  datagram through the normal `SV_WriteEntitiesToClient` with a recorder flag (no PVS/trace cull,
  no per-viewer rejection), self-acks E5, and writes the tick group of `00-format.md` section 6.3.
- Broadcast buffers are teed where they are cleared; private (per-slot) bytes are teed at
  `WriteDest(MSG_ONE)`, `sprint`, `centerprint`, `stuffcmd` and the engine `svc_setview`.
- Per-slot POV + stats are captured **before** the real-client loop (because that loop consumes
  `dmg_take`/`dmg_save`/`fixangle`) with a side-effect-free refactor of `SV_WriteClientdataToMessage`.
- Every `sv_mvdemo_keyframe_interval` seconds a second heap `client_t` (`key`) is reset to "just joined"
  and run through serverinfo/signon/entity generation into KEY records.
- Output goes through a 256 KiB memory buffer flushed in >= 64 KiB chunks.
- Starts happen only where no QC is executing (end of `SV_SpawnServer`, console, top of
  `SV_SendClientMessages`); omniscient mode is on only when QC opts in (auto) or the operator forces it.

---

## 2. Files

| File | Change |
|---|---|
| `sv_mvdemo.c` (new, ~1500 lines) | everything recorder-specific |
| `sv_mvdemo.h` (new) | public API, section 3.4 |
| `server.h` | 3 fields in `server_t`, 1 field in `client_t`, 2 prototypes (section 3.3) |
| `sv_main.c` | `SV_Init`, `SV_ConnectClient`, `SV_SpawnServer`, `SV_Shutdown`, `SV_Download_f` hooks |
| `sv_send.c` | `SV_BroadcastPrint`, `SV_PrepareEntityForSending`, `SV_MarkWriteEntityStateToClient`, `SV_WriteClientdataToMessage` refactor, `SV_FlushBroadcastMessages`, `SV_UpdateToReliableMessages` (tee B + setview tee), `SV_SendClientMessages` (FrameBegin, CapturePOV, Frame) |
| `sv_ents.c` | `SV_WriteEntitiesToClient` |
| `sv_ents_csqc.c` | `EntityFrameCSQC_WriteFrame` (client pointer, no-history mode) |
| `svvm_cmds.c` | `WriteDest` + `VM_SV_Write*` tee (with tee modes, 9.1), `VM_SV_sprint`, `VM_SV_centerprint`, `VM_SV_stuffcmd`, `VM_SV_lightstyle`, builtins #644/#645, extension strings `DP_SV_MVDEMO` and `DP_SV_MVDEMO_TEE` |
| `prvm_offsets.h` | three optional server globals `sv_mvdemo_recorder`, `sv_mvdemo_keyframe`, `sv_mvdemo_tee` (section 3.6) |
| `sv_phys.c` | `SV_Physics`: reset `sv_mvdemo_tee` to 0 at frame start (3.6) |
| `dpdefs/dpextensions.qc` | the `DP_SV_MVDEMO` block, verbatim from `03-qc-server-audit.md` section 1.1 |
| `makefile.inc:100`, `darkplaces-sdl2-vs2019.vcxproj` | add `sv_mvdemo.c` next to `sv_demo.c` |

`sv_demo.c` (per-client demos) is untouched; both features work at the same time.

---

## 3. Interfaces

### 3.1 Cvars (all `CF_SERVER`, registered in `SV_MVDemo_Init`)

| Cvar | Default | Meaning |
|---|---|---|
| `sv_mvdemo` | 0 | 1 = auto-start a recording at the end of every `SV_SpawnServer`. Setting it to 0 does not stop a running recording (use `mvdemo_stop`). |
| `sv_mvdemo_keyframe_interval` | 5 | seconds between KEYs, clamped to [1, 60] at use |
| `sv_mvdemo_dir` | `demos/mv` | output directory of finished demos, relative to the game dir; also the download whitelist prefix and the folder to serve by HTTP. Trailing `/` stripped; must pass `FS_CheckNastyPath(dir, false) == 0`, must not start with `dlcache`; otherwise recording refuses to start |
| `sv_mvdemo_partdir` | `demos/mv-recording` | directory of recordings in progress (`.part` files, 13.2), relative to the game dir. Must never be served by a web server: a live omniscient demo shows every player. Validated like `sv_mvdemo_dir`. If, after normalisation, it equals `sv_mvdemo_dir` or starts with `sv_mvdemo_dir` + `/`, recording refuses to start with one `Con_Printf` warning |
| `sv_mvdemo_maxage` | 0 | days (float); > 0 = delete finished demos in `sv_mvdemo_dir` and leftover `.part` files in `sv_mvdemo_partdir` older than this (13.3). 0 = keep forever. The same value is the demo lifetime announced elsewhere (game code) |
| `sv_mvdemo_nameformat` | `%Y-%m-%d_%H-%M-%S` | `Sys_TimeString` format of the date part of the file name |
| `sv_mvdemo_framedivisor` | 1 | record every Nth `SV_SendClientMessages` call (1..8). POV damage/SNAP are accumulated over skipped frames |
| `sv_mvdemo_omniscient` | -1 | 1 = ignore `drawonlytoclient`/`nodrawtoclient`/`viewmodelforclient` for R (approved design). 0 = apply them with R as the viewer (bring-up/safety mode for unaudited QC). -1 = auto: 1 if the server progs define the QC function `MVDemo_RecorderJoin` (section 3.5; its presence is the QC's declaration that its viewer-dependent code handles `to == R`) **and** the global `sv_mvdemo_recorder` (3.6; without it QC cannot recognise R), else 0. The effective value is latched at start into `mvd.omniscient` and HDR flag bit1. PVS/trace are skipped either way. Why auto: on a dedicated server a QC runtime error inside a SendEntity/customize called for R becomes `Host_Error` and then `Sys_Error` (`host.c:128-129`), which kills the live match. Unaudited QC such as stock Xonotic's `ClientData_Send` (`QC: server/client.qc:128`) must never see R by default |
| `sv_mvdemo_minplayers` | 1 | auto-start (`sv_mvdemo 1`) waits until at least this many *human* clients (`netconnection && begun`) are present. Checked at the top of every `SV_SendClientMessages` while `mvd.autostart_armed`. 0 = start right at the end of `SV_SpawnServer`. Without this, an idle server records KEYs every 5 s for hours (~12-30 KB/s). Explicit `mvdemo_start` / QC `"start"` ignore it |
| `sv_mvdemo_maxsize` | 1000 | MiB; stop cleanly (with trailer) when the file reaches it. 0 = unlimited. Default stays below the 1 GiB download cap (`sv_main.c:1350`) |
| `sv_allowdownloads_mvdemo` | 0 | 1 = allow `download` of `.dem` files directly in `sv_mvdemo_dir`, even with `sv_allowdownloads 0` (section 15). Xonotic's server cfg may set 1 |

### 3.2 Console commands (`CF_SERVER`, registered in `SV_MVDemo_Init`)

| Command | Effect |
|---|---|
| `mvdemo_start [matchid]` | start now if `sv.active && sv.state == ss_active` and not recording; optional matchid overrides the QC-provided one. Console commands run between server frames (no QC executing), so the start is immediate |
| `mvdemo_stop` | request stop at the end of the current/next `SV_SendClientMessages` (section 12.3) |
| `mvdemo_status` | print path, size, duration, ticks, keyframes, bytes/s, mean/max tick CPU us, max KEY CPU us |
| `mvdemo_prune` | run `MVD_Prune` (13.3) now, also when not recording; never touches the current recording |

Commands run on the main thread; when `svs.threaded`, they wrap their work in
`SV_LockThreadMutex()` / `SV_UnlockThreadMutex()` (the pattern of `SV_Shutdown`, `sv_main.c:2132`).

### 3.3 `server.h` additions

```c
// in server_t, after writeentitiestoclient_msg (server.h:152)
	struct client_s *writeentitiestoclient_client;   // client whose frame is being built (real or pseudo)
	qbool writeentitiestoclient_recorder;           // true while building a recorder/keyframe frame
	// (writeentitiestoclient_clientnumber is set to -1 for pseudo clients)

// in client_t, after lastmovesequence (server.h:306)
	/// true for the multiview recorder and keyframe pseudo clients (never in svs.clients)
	qbool mvdemo_pseudoclient;

// prototypes near SV_WriteClientdataToMessage
void SV_ComputeClientdata(prvm_edict_t *ent, char *weaponmodel, int *weaponmodelindex, qbool allowprecache,
                          int *stats, int *bits, vec3_t punchvector);
void SV_WriteClientdataPayload(sizebuf_t *msg, prvm_edict_t *ent, const int *stats, int bits, const vec3_t punchvector);
```
`client_t` grows by 4 bytes; harmless (allocated by `Mem_Alloc` in `sv_ccmds.c:73` / `sv_main.c:493`).

### 3.4 `sv_mvdemo.h`

```c
extern struct client_s *sv_mvdemo_client;   // == mvd.rec while recording, else NULL
extern int sv_mvdemo_recorder_entnum;       // R while recording, else 0
extern qbool sv_mvdemo_omniscient_effective; // mvd.omniscient while recording (read by sv_send.c 6.3)
extern qbool mvd_wants_start;               // start_pending || autostart_armed (checked in sv_send.c, 6)
void SV_MVDemo_FrameBegin(void);            // top of SV_SendClientMessages: pending/auto start

void SV_MVDemo_Init(void);                  // cvars, commands
// lifecycle
void SV_MVDemo_SpawnServerBegin(void);      // stop now (no QC), clear pending matchid
void SV_MVDemo_SpawnServerEnd(void);        // auto-start if sv_mvdemo
void SV_MVDemo_Shutdown(void);              // stop now (no QC, no ED_Free)
qbool SV_MVDemo_Start(const char *matchid); // returns false (with Con_Printf reason) on refusal
void SV_MVDemo_RequestStop(void);           // deferred stop
// per frame (sv_send.c)
void SV_MVDemo_CapturePOV(void);
void SV_MVDemo_Frame(void);
// identity
void SV_MVDemo_OnConnect(int slot);         // always (also when not recording): bumps generation
// tees
void SV_MVDemo_GlobalReliable(const unsigned char *data, int len);
void SV_MVDemo_GlobalUnreliable(const unsigned char *data, int len);
void SV_MVDemo_PrivAppend(int slot, const unsigned char *data, int len);
sizebuf_t *SV_MVDemo_RecorderReliable(void);                          // QC MSG_ONE target when msg_entity == R
void SV_MVDemo_RecorderAppend(const unsigned char *data, int len);    // complete message to R
// downloads: 0 = not an mvdemo path, 1 = allowed, -1 = refused (*reason set)
int SV_MVDemo_DownloadCheck(const char *path, const char **reason);
// QC builtins
void VM_SV_mvdemo_recorder(prvm_prog_t *prog);  // #644
void VM_SV_mvdemo_command(prvm_prog_t *prog);   // #645
```

### 3.5 QC builtins (extension `DP_SV_MVDEMO`, appended to `vm_sv_extensions[]`, `svvm_cmds.c:11`)

The builtin table ends at `#643` (`svvm_cmds.c:3913`). Append:

```c
VM_SV_mvdemo_recorder,          // #644 entity() mvdemo_recorder (DP_SV_MVDEMO)
VM_SV_mvdemo_command,           // #645 string(string cmd, string arg) mvdemo_command (DP_SV_MVDEMO)
```
`#644/#645` are unused in all three VMs (`clvm_cmds.c:5648-5650`, `mvm_cmds.c:1738-1741`).

QC declarations (for the QC section, `dpdefs`):
```c
entity mvdemo_recorder() = #644;               // R, or world when not recording
string mvdemo_command(string cmd, string arg) = #645;
```

| cmd | arg | effect | returns |
|---|---|---|---|
| `"setmatchid"` | id | store id for the next start (filename + HDR); ignored while recording | `""` |
| `"start"` | `""` | validate and reserve the path now (all checks of 12.2 except allocation), set `mvd.start_pending`; the actual start (open file, allocate R, join state, tees on) runs at the top of the next `SV_SendClientMessages` (section 6). Reason: starting while QC is executing would switch the MSG_ONE tee on in the middle of a multi-call QC message, so PRIV/REL would begin with a message tail. Refused while recording, while a start is pending, or inside `SV_MVDemo_Frame` | reserved path or `""` |
| `"stop"` | `""` or seconds | deferred stop (section 12.3). Numeric `arg` > 0: stop at the first recorded tick with `sv.time >= now + arg`, for example to keep the intermission scoreboard. Clamped to 0..30 | path of the file being closed, or `""` |
| `"status"` | `""` | | current path or `""` |
| `"keyframe"` | `""` | force a KEY on the next recorded tick | `""` |
| `"matchid"` | `""` | | match id of the file being recorded (as in its HDR), or `""` |
| `"lastfile"` | `""` | | path of the most recently closed file, or `""` |

Returned strings are `PRVM_SetTempString`. Unknown cmd: `VM_Warning`, returns `""`.

Optional QC entry point (looked up with `PRVM_ED_FindFunctionOffset(prog, "MVDemo_RecorderJoin")` at
start; 0 = absent): `void MVDemo_RecorderJoin(entity recorder, float iskeyframe)`. Called with
`self = R`, `time = sv.time` at tick 0 (`iskeyframe = 0`) and inside every KEY after `signonnum 3`
(`iskeyframe = 1`). Anything it sends to R (`MSG_ONE` with `msg_entity = R`, `stuffcmd(R, ...)`,
`sprint(R, ...)`) lands in the join stream. Purpose: replay what `ClientConnect` normally stuffs into a
new client (`QC: server/client.qc:1004-1011, 1182-1219`), which R never runs. Defining this function is
also the QC's opt-in for `sv_mvdemo_omniscient -1` (auto). QC must define it only once its
viewer-dependent code has been audited for `to == R` (D2).

QC must guard every call to #644/#645 with `checkextension("DP_SV_MVDEMO")`. On an engine without the
builtins the call is a fatal "No such builtin" error.
QC must not cache the entity returned by `mvdemo_recorder()` across frames. R is `ED_Free`d on a deferred
stop (12.3), and the edict number is reused after `prvm_reuseedicts_*` delays. A cached reference would
then match an unrelated entity in an `IS_RECORDER(to)` test.

### 3.6 QC globals (contract shared with `03-qc-server-audit.md` section 1.1)

This is **how QC learns R** on the hot path: through engine-maintained globals. The builtin `#644` stays
for completeness but Xonotic QC uses the global (03 section 1). All three globals are optional; the
engine looks them up by name and ignores any that the progs do not declare.

`prvm_offsets.h`: add `PRVM_DECLARE_global(sv_mvdemo_keyframe)`, `PRVM_DECLARE_global(sv_mvdemo_recorder)`,
`PRVM_DECLARE_global(sv_mvdemo_tee)` to the sorted generic list (next to `PRVM_DECLARE_global(SV_InitCmd)`,
`prvm_offsets.h:454`), and `PRVM_DECLARE_serverglobaledict(sv_mvdemo_recorder)`,
`PRVM_DECLARE_serverglobalfloat(sv_mvdemo_keyframe)`, `PRVM_DECLARE_serverglobalfloat(sv_mvdemo_tee)` to the
server list (next to `:811-843`). Missing globals get offset -1 (`prvm_edict.c:143-149`, `:1631`); every
access is guarded by `prog->globaloffsets.<name> >= 0` (helper macros `MVD_HAVE_GLOBAL(x)`).

| global | type | written by | value |
|---|---|---|---|
| `sv_mvdemo_recorder` | entity | engine | R from `SV_MVDemo_Start` step 5 (11.3), i.e. before `MVDemo_RecorderJoin(R, 0)` and before the first SendEntity/customize call with `to == R`; `world` (0) after `MVD_StopNow` step 4 closed the file, and before R is `ED_Free`d (12.3 step 5). QC uses "global back to world" as its "file closed" signal (03 section 12). Also reset to 0 by `SV_MVDemo_Shutdown` if the progs are still loaded. |
| `sv_mvdemo_keyframe` | float | engine | 1 exactly between `mvd.inkey = true` and `mvd.inkey = false` in `MVD_WriteKeyframe` (11.2), else 0. Restored to 0 by `SV_MVDemo_Shutdown` (Host_Error inside a KEY). |
| `sv_mvdemo_tee` | float | QC (engine resets) | tee mode for private copies, section 9.0. The engine sets it to 0 at the top of `SV_Physics` (`sv_phys.c:3013`, right after `PRVM_GarbageCollection(prog)` at `:3020`), every frame, recording or not, so a QC error inside a macro cannot leave it set. |

Extension strings appended to `vm_sv_extensions[]` (`svvm_cmds.c:11`): `"DP_SV_MVDEMO"` (builtins #644/#645,
globals `sv_mvdemo_recorder`/`sv_mvdemo_keyframe`, callback `MVDemo_RecorderJoin`) and `"DP_SV_MVDEMO_TEE"`
(the `sv_mvdemo_tee` modes of 9.0). Both are always advertised by this engine; the split exists only so the QC
can run degraded on a hypothetical engine with the first but not the second (03 section 1.2).

R is never given `FL_CLIENT` (QC's `FOREACH_CLIENT` requires it, 03 section 11), and `clienttype(R)` is
`CLIENTTYPE_NOTACLIENT` because R > maxclients.

---

## 4. Data structures (`sv_mvdemo.c`)

```c
#define MVD_MAGIC                 "MVD1"
#define MVD_VERSION_MAJOR         1
#define MVD_VERSION_MINOR         0
#define MVD_MAX_SVC               NET_MAXMESSAGE            // 65536
#define MVD_MAX_RECORD_PAYLOAD    (NET_MAXMESSAGE + 64)     // 65600
#define MVD_PRIV_MAX              (NET_MAXMESSAGE - 64)     // 65472
#define MVD_WRITEBUF_SIZE         (256 * 1024)
#define MVD_FLUSH_THRESHOLD       (64 * 1024)
#define MVD_FLUSH_INTERVAL        1.0                      // seconds of host.realtime
#define MVD_REL_MAX               (256 * 1024)
#define MVD_UNREL_MAX             (1024 * 1024)
#define MVD_UNREL_IN_DGRAM        (NET_MAXMESSAGE / 2)      // 32768, mirrors maxsize/2 in sv_send.c:1542
#define MVD_KEY_MAX_ENTITY_PARTS  64
#define MVD_IDX_PER_RECORD        4000

enum { MVD_HDR = 0x01, MVD_POV, MVD_ROSTER, MVD_PRIV, MVD_KEY, MVD_IDX, MVD_OWNERS, MVD_FOOTER = 0x7F };

typedef struct mvd_povstate_s            // one POV sample; also the delta reference
{
	float origin[3];                     // 12
	float view_ofs[3];                   // 12
	float v_angle[3];                    // 12
	short velocity[3];                   //  6
	float punchangle[3];                 // 12
	float punchvector[3];                // 12
	unsigned short povflags;             //  2
	unsigned short viewent;              //  2
	int stats[MAX_CL_STATS];             // 1024
} mvd_povstate_t;                        // 1094 -> 1096 with padding

typedef struct mvd_chunkbuf_s            // byte buffer that may only be split at bounds[]
{
	sizebuf_t sb;                        // allowoverflow = true (QC MSG_ONE-to-R writes go straight in via
	                                     // MSG_Write*; without it SZ_GetSpace would Host_Error); data
	                                     // Mem_Alloc'ed once at cap
	int *bounds; int numbounds, maxbounds;  // offsets where a record may start
	qbool overflowed;                    // set by MVD_ChunkAppend; sb.overflowed is checked too (section 7)
} mvd_chunkbuf_t;

typedef struct mvd_slot_s
{
	// identity
	unsigned short generation;           // generation captured this frame
	qbool haspov;                        // captured this frame (section 7.2 of 00)
	// delta coding
	qbool written_valid;                 // 'written' is the reference for (slot, written_generation)
	unsigned short written_generation;
	mvd_povstate_t written;              // last emitted
	mvd_povstate_t pending;              // latest capture
	// events accumulated since the last written tick
	int dmg_take, dmg_save;              // summed increases, clamped at write
	float dmg_origin[3];
	qbool dmg_pending, snap_pending;
	float dmg_take_seen, dmg_save_seen;  // edict values left after the previous frame's client loop (8.2)
	// roster reference
	qbool r_active; unsigned short r_generation; unsigned char r_cflags, r_colors; float r_team;
	char r_name[MAX_SCOREBOARDNAME];
	// side-effect-free clientdata fill cache (replaces client->weaponmodel*); a 0 index is never cached (8.1)
	char weaponmodel[MAX_QPATH]; int weaponmodelindex;
	// private bytes of this tick
	sizebuf_t priv;                      // data grown lazily (1 KiB, doubling) up to MVD_PRIV_MAX
	unsigned short priv_generation;      // generation at first append this tick
	qbool priv_overflowed;
	// bytes of the occupant that left during this frame (slot reused in the same frame, 9.5)
	sizebuf_t orphan; unsigned short orphan_generation; qbool orphan_valid, orphan_overflowed;
} mvd_slot_t;                            // ~2.6 KiB + priv data

typedef struct mvd_keyentry_s { unsigned int tick; float time; unsigned long long offset; } mvd_keyentry_t;

typedef struct mvd_state_s
{
	qbool active, in_frame, stop_requested, key_requested, first_tick;
	qbool start_pending;                            // QC "start" accepted, runs at top of SendClientMessages
	qbool autostart_armed;                          // sv_mvdemo 1 waiting for sv_mvdemo_minplayers
	qbool write_failed;                             // short write seen: never write again (12.3)
	qbool omniscient;                               // effective sv_mvdemo_omniscient, latched at start
	double stop_at;                                 // deferred stop time (sv.time), 0 = end of next frame
	char path[MAX_QPATH], lastpath[MAX_QPATH];
	char dir[MAX_QPATH];                            // sv_mvdemo_dir latched at start (download check, 15)
	char partpath[MAX_QPATH + 32];                  // <sv_mvdemo_partdir>/<basename of path>.<hex>.part (13.2)
	char matchid[64], pending_matchid[64];
	qfile_t *file;
	unsigned char *wbuf; int wfill;                 // MVD_WRITEBUF_SIZE
	unsigned long long flushed;                     // bytes already FS_Write'n
	double lastflush;
	client_t *rec, *key;                            // 775,024 bytes each
	int R;                                          // recorder entnum
	int joinfunc;                                   // MVDemo_RecorderJoin or 0
	qbool joinpending;                              // call joinfunc at the next tick
	unsigned int tick, framecounter, key_id;
	float lasttime, start_time;
	double nextkeytime;
	mvd_keyentry_t *keys; int numkeys, maxkeys;
	int maxclients; mvd_slot_t *slots;              // svs.maxclients entries
	mvd_chunkbuf_t rel;                             // cap MVD_REL_MAX
	mvd_chunkbuf_t unrel;                           // cap MVD_UNREL_MAX
	sizebuf_t keyrel;                               // MSG_ONE-to-R while building a KEY, cap MVD_PRIV_MAX
	sizebuf_t privscratch;                          // tee mode 2 (PRIV only) MSG_ONE target, cap MVD_PRIV_MAX,
	                                                // allowoverflow; emptied after every builtin (9.1)
	qbool inkey;
	unsigned short *owner;                          // [4 * MAX_EDICTS], last emitted OWNERS value
	unsigned char *ownerchanges; int numownerchanges; // 5-byte entries computed at step 5b, emitted at step 10 (6.5)
	// stats
	double cpu_acc, cpu_max, key_cpu_max; unsigned int cpu_frames;
} mvd_state_t;

static mvd_state_t mvd;
static unsigned short mvd_generation[MAX_SCOREBOARD];   // survives maps; 0 = never connected
static unsigned char mvd_dgram_buf[NET_MAXMESSAGE];
static unsigned char mvd_part_buf[NET_MAXMESSAGE];
static unsigned char mvd_body_buf[MVD_MAX_RECORD_PAYLOAD];
client_t *sv_mvdemo_client;
int sv_mvdemo_recorder_entnum;
```

Memory while recording: `rec` + `key` 1.55 MB, `rec->entitydatabase5` ~0.6 MB + per-edict arrays,
the keyframe E5 database (allocated per KEY, freed after) ~0.6 MB, `owner` 256 KiB, write buffer
256 KiB, `rel`/`unrel` up to 1.25 MiB (allocated at cap), slots 255 x 2.6 KiB = 0.66 MB + priv buffers.
Total ~5 MB. Nothing is allocated while idle except the 510-byte generation table and the three
static 64 KiB buffers (could be heap too; keep static like `sv_sendclientdatagram_buf`, `sv_send.c:1430`).
`ownerchanges` is allocated at start with room for a FULL set: 5 bytes x 4 x `MAX_EDICTS` = 640 KiB.
It could grow lazily instead.

---

## 5. Recorder identity: R, the pseudo client, and what the client derives from them

### 5.1 Choice of R
`R = PRVM_NUM_FOR_EDICT(PRVM_ED_Alloc(prog))` at start. Consequences:
- R > `svs.maxclients` always (client edicts 1..maxclients are reserved), so R is never a player
  entity, never in `FOREACH_CLIENT`, not counted by `status`, team balance, or player counts.
- R has no model and no `SendEntity`, so `SV_PrepareEntityForSending` drops it at
  `sv_send.c:499` and it is never networked; no CSQCModel entity ever has entnum R.
- The engine sets: `classname = "mvdemo_recorder"` (`PRVM_SetEngineString`), everything else stays
  `PRVM_ED_ClearEdict` default (origin 0, `v_angle` 0). QC may set fields on R (e.g. movevars stats
  fields, origin) but must not give it a model, a SendEntity, or `remove()` it.
- Before allocating: refuse to start if no edict can be allocated without hitting `prog->limit_edicts`
  (check `prog->num_edicts < prog->limit_edicts` or a reusable free edict exists), because
  `PRVM_ED_Alloc` would `Host_Error`.
- If QC frees R anyway, `SV_MVDemo_Frame` detects `PRVM_EDICT_NUM(R)->free` at entry and stops
  (trailer written, `Con_Printf(CON_ERROR ...)`).
- `prvm_edict_t *` for R stays valid across `PRVM_MEM_IncreaseEdicts`: `prog->edicts` itself is not
  reallocated, only `edictsfields`/`edictprivate` (`prvm_edict.c:105-129`), and the per-edict field
  pointers are rewritten in place. Still, the code always re-derives the pointer with
  `PRVM_EDICT_NUM(mvd.R)` at frame entry and refreshes `mvd.rec->edict`, mirroring `sv_send.c:1610`.
- R is a normal QC-visible edict: QC `nextent`/`find*` loops see it with classname `"mvdemo_recorder"`.
  `SV_Physics` runs it as `MOVETYPE_NONE` without think, which costs almost nothing.

### 5.2 Why the 128 cap from the CRITIC does not apply
The CRITIC said `cl.realplayerentity` comes from the `svc_serverinfo` player byte capped at 128. That
code (`cl_parse.c:1745-1749`) is inside `if (protocol == PROTOCOL_QUAKEWORLD)`. For DP protocols the
server writes no player byte (`sv_main.c:879-897`) and the client takes the player from the **first
`svc_setview`** (`cl_parse.c:4005-4013`). The join stream writes `svc_setview R` (u16), so
`cl.viewentity = cl.realplayerentity = R` with R up to 32767, and CSQC gets `player_localnum = R - 1`,
`player_localentnum = R` (`csprogs.c:1121-1122`).
`cl.playerentity` is only updated if `1 <= viewentity <= cl.maxclients` (`cl_parse.c:4015-4016`), so
it stays 0 in recorder demos. Known stock-engine consequence: `cl_collision.c:310/534/785` read
`cl.scores[cl.playerentity-1]`, i.e. index -1. That is a whole `scoreboard_t` (~1.5 KB, `client.h:487-502`)
before the allocation, so the read lands in neighbouring heap memory, not in the Mem_Alloc header. It is
UB: no crash in practice, but ASan flags it (D13). It is only reached for `IS_OLDNEXUIZ_DERIVED`
gamemodes when a trace asks for `hitnetworkplayers`.
CSQC init order is safe: `CL_VM_Init` runs from `CL_SetupWorldModel` (`cl_parse.c:532-536`) after
`svc_signonnum 1`, and the join stream puts `svc_setview R` before it. So `player_localnum` is already
R-1 when `csprogs.c:1121` runs.

### 5.3 CSQCModel wire layout
The server computes `islocalplayer = (this == to)` (`QC: lib/csqcmodel/sv_model.qc:35`) and with
`to = R` it is false for every player. The client computes `islocalplayer = (entnum == player_localnum + 1)`
= `(entnum == R)`, false for every player. Layouts agree on stock and patched engines. Nothing else is
needed engine-side; the client section must never alter `player_localnum`/`realplayerentity`.

### 5.4 Pseudo-client initialisation
```c
static void MVD_InitPseudoClient(client_t *c, prvm_edict_t *ed, const char *name)
{
	prvm_prog_t *prog = SVVM_prog;
	int i;
	memset(c, 0, sizeof(*c));
	c->active = c->prespawned = c->spawned = c->begun = true;   // never consulted by svs loops: not in svs.clients
	c->mvdemo_pseudoclient = true;
	c->netconnection = NULL;
	c->edict = ed;
	c->clientcamera = PRVM_NUM_FOR_EDICT(ed);
	c->rate = 1000000000;
	dp_strlcpy(c->name, name, sizeof(c->name));                 // "mvdemo" / "mvdemo_key" (sv_cullentities_stats)
	c->unreliablemsg.data = c->unreliablemsg_data;              // unused, keeps invariants
	c->unreliablemsg.maxsize = sizeof(c->unreliablemsg_data);
	c->entitydatabase5 = EntityFrame5_AllocDatabase(sv_mempool);
	for (i = 0; i < prog->max_edicts; i++)
		c->csqcentitysendflags[i] = 0xFFFFFF;                    // as SV_SendServerinfo, sv_main.c:792-796
	for (i = 0; i < NUM_CSQCENTITYDB_FRAMES; i++)
		c->csqcentityframehistory[i].framenum = -1;
}
```
The recorder requires E5: start is refused unless `sv.protocol` is one of `PROTOCOL_DARKPLACES5..8`
(the set for which `SV_SendServerinfo` allocates `entitydatabase5`, `sv_main.c:781-789`). Xonotic = DP7.

---

## 6. Server frame ordering

`SV_SendClientMessages` (`sv_send.c:1697-1734`) becomes:

```c
void SV_SendClientMessages(void)
{
	int i, prepared = false;
	if (sv.protocol == PROTOCOL_QUAKEWORLD) Sys_Error(...);

	if (mvd_wants_start)                  // NEW: cheap global flag = start_pending || autostart_armed
		SV_MVDemo_FrameBegin();           // runs a pending QC start, or the auto-start once
	                                      // sv_mvdemo_minplayers humans are begun. No QC is executing
	                                      // here, so no message is half-written when the tees switch on
	SV_FlushBroadcastMessages();          // tee A inside (7.1)
	SV_UpdateToReliableMessages();        // tee B + setview tee inside (7.2, 9.4)
	if (sv_mvdemo_client)
		SV_MVDemo_CapturePOV();           // NEW (8): before the loop consumes dmg_take/fixangle

	for (... unchanged loop, sv_send.c:1710-1730 ...)

	if (sv_mvdemo_client)                 // NEW
	{
		if (!prepared)                    // no real client this frame (bots only / empty server)
		{
			prepared = true;
			SV_PrepareEntitiesForSending();
		}
		SV_MVDemo_Frame();                // NEW (10); also resyncs dmg_*_seen after the loop (8.2)
	}

	SV_CleanupEnts();                     // must stay last: clears EF_MUZZLEFLASH after everyone was sent
}
```

Full order of one host frame with recording active:

| # | Where | What | Recorder relevance |
|---|---|---|---|
| 1 | `SV_Frame` -> `SV_Physics` (`sv_main.c:2673`) | QC thinks, `WriteByte(...)`, sounds, `sprint`... | tees fill `mvd.rel`, `mvd.unrel`, `slots[k].priv` as bytes are produced |
| 2 | `prvm_exec.c:1077/1173/1273`, builtins | `SV_FlushBroadcastMessages` many times | tee A |
| 3 | `SV_SendClientMessages` start | flush + `SV_UpdateToReliableMessages` | tee A, tee B, setview tee |
| 4 | new | `SV_MVDemo_CapturePOV` | reads `dmg_*`, `fixangle` before step 5 clears them |
| 5 | client loop | real clients' datagrams; `SV_PrepareEntitiesForSending` once (fan-out includes `rec`, 6.1) | none |
| 6 | new | `SV_MVDemo_Frame` | writes the tick group, maybe a KEY, handles deferred stop |
| 7 | `SV_CleanupEnts` | clears muzzle flashes | after 6, so the recorder sees them |

Threaded server (`svs.threaded`, `sv_main.c:2820-2823`) runs the same function on the server thread.

A "tick" is one `SV_SendClientMessages` call, not one physics frame. `SV_Frame` may run several
`SV_Physics` calls per send (`sv_maxphysicsframesperserverframe`, `sv_main.c:2633-2675`). POV events
(damage, SNAP) accumulate across them like they do for real clients. When paused, `SV_Physics` does not
run but `SV_SendClientMessages` still does. QC `SV_PausedTic` runs *after* the send (`sv_main.c:2688-2692`),
so its output belongs to the next tick.

---

## 6A. Entity path changes (subsections 6.1-6.5)

### 6.1 CSQC SendFlags fan-out (`SV_PrepareEntityForSending`, `sv_send.c:690-694`)
```c
		if (sendflags)
		{
			for (i = 0;i < svs.maxclients;i++)
				svs.clients[i].csqcentitysendflags[enumber] |= sendflags;
			if (sv_mvdemo_client)                                        // NEW
				sv_mvdemo_client->csqcentitysendflags[enumber] |= sendflags;
		}
```
This also covers SendFlags that QC sets inside a customize function (which re-runs this function,
`sv_send.c:880`). The keyframe client needs no fan-out (fresh, all 0xFFFFFF).

### 6.2 `SV_WriteEntitiesToClient` (`sv_ents.c:337-468`)
```c
	qbool pseudo = client->mvdemo_pseudoclient;
	sv.writeentitiestoclient_msg = msg;
	sv.writeentitiestoclient_client = client;                                   // NEW
	sv.writeentitiestoclient_recorder = pseudo;                                 // NEW
	sv.writeentitiestoclient_clientnumber = pseudo ? -1 : client - svs.clients; // was line 352
	... stats reset unchanged ...
	sv.writeentitiestoclient_cliententitynumber = PRVM_EDICT_TO_PROG(clent);
	if (pseudo)
	{
		// skip FatPVS, prediction eye, SV_AddCameraEyes (:362-394).
		// Do NOT touch sv.writeentitiestoclient_pvs: it is a Mem_Alloc'ed buffer that Mod_BSP_FatPVS
		// reuses (model_brush.c:3825-3835). Setting it to NULL would leak one buffer per recorded
		// frame and force a reallocation for the next real client. The PVS test is bypassed by the
		// recorder flag instead (6.3), so the stale contents are never read.
		sv.writeentitiestoclient_numeyes = 0;
	}
	else
	{ ... existing eye/PVS block, lines 362-394, unchanged ... }
	... marking loop, exterior model loop unchanged ...
	E5 call (line 447): replace `client - svs.clients + 1` with `PRVM_NUM_FOR_EDICT(clent)`
```
The E5 change is identical for real clients (`SV_SendClientDatagram` passes `client->edict`, which is
`EDICT_NUM(slot + 1)`, `sv_main.c:978`, refreshed at `sv_send.c:1610`). For the recorder it makes
`d->viewentnum = R`, which only affects priority (`sv_ents5.c:74-75`); R has no state so the distance
boost is computed against the origin and is harmless.
`SV_AddCameraEyes` is skipped for pseudo clients because it indexes `svs.clients[clientnumber]`
(`sv_send.c:1045-1049`) and may run QC `camera_transform`.
The exterior-model loop (`:408-416`) already clears `RENDER_EXTERIORMODEL` for everyone except the
owner; with viewer R nobody is the owner, so every exterior model is drawn (OWNERS kind 1 tells the
reader which to hide).

### 6.3 `SV_MarkWriteEntityStateToClient` (`sv_send.c:863-988`)
Customize (`:874-882`) runs unchanged with `other = R` (QC decides the superset). Then:
```c
	if (s->number != sv.writeentitiestoclient_cliententitynumber)
	{
		if (sv.writeentitiestoclient_recorder && sv_mvdemo_omniscient_effective)   // NEW branch; exported copy of mvd.omniscient
		{
			// viewer-independent rejections only; players are "own entity" for some POV
			if (s->number > svs.maxclients)
			{
				if (s->effects & EF_NODRAW) return;
				if (!s->modelindex && s->specialvisibilityradius == 0) return;
			}
			if (s->tagentity && !s->viewmodelforclient)                          // same parent rule as :904-912
			{
				if (!sv.sendentitiesindex[s->tagentity]) return;
				SV_MarkWriteEntityStateToClient(sv.sendentitiesindex[s->tagentity], client);
				if (sv.sententities[s->tagentity] != sv.sententitiesmark) return;
			}
			goto marked;                                                         // skip PVS and trace
		}
		... existing rejection code :886-912 unchanged ...
		else if (...)   // PVS/trace block :916-981
		{
			// add `!sv.writeentitiestoclient_recorder &&` to the PVS condition (:923) and the trace
			// condition (:950). Required for effective omniscient 0: the PVS test would otherwise read the
			// stale buffer of the last real client (6.2), and the trace path would index
			// svs.clients[-1].visibletime (:967/:973)
		}
	}
marked:
	sv.writeentitiestoclient_stats_visibleentities++;
	sv.sententities[s->number] = sv.sententitiesmark;
```
With effective omniscient 0, the existing `nodrawtoclient`/`drawonlytoclient`/`viewmodelforclient`
checks run with viewer R (so all such entities are rejected); only PVS/trace are skipped. Customize
functions are still called with `other = R` in both modes. QC whose customize functions *write* through
`other` (e.g. into `CS(other)`, which is world for R) still faults: writing to world is a QC runtime error.
Auto mode cannot protect against that (D2).

Side effect to be aware of: customize functions often set edict fields for the current viewer. The
recorder now runs last, so between frames those fields hold the values set for R rather than for the
last real client. `SV_PrepareEntitiesForSending` re-reads them next frame and every real client re-runs
customize, so network output is unaffected. Only QC physics code that reads such fields could notice.
Accepted.

### 6.4 `EntityFrameCSQC_WriteFrame` (`sv_ents_csqc.c:164-435`)
- Line 171: `client_t *client = sv.writeentitiestoclient_client;` (identical for real clients because
  6.2 sets it to the same pointer that `svs.clients + clientnumber` gave).
- No-history mode for pseudo clients (they are never acked and need no loss recovery, and must not be
  capped at `NUM_CSQCENTITIES_PER_FRAME` = 256 entities per frame):
  ```c
	qbool nohistory = client->mvdemo_pseudoclient;
	int dbframe = nohistory ? -1 : EntityFrameCSQC_AllocFrame(client, framenum);
	csqcentityframedb_t *db = nohistory ? NULL : &client->csqcentityframehistory[dbframe];
	int dbnum = 0;                          // replaces every read of db->num
	#define CSQC_DB_FULL()  (!nohistory && dbnum >= NUM_CSQCENTITIES_PER_FRAME)
	#define CSQC_DB_ADD(e, f) do { if (!nohistory) { db->entno[dbnum] = (e); db->sendflags[dbnum] = (f); } dbnum++; } while (0)
  ```
  Replace the three caps (`:228`, `:296`, `:332`) by `if (CSQC_DB_FULL()) goto outofspace;`, the three
  record sites (`:247-249`, `:375-377`, `:399-401`) by `CSQC_DB_ADD(...)`, the `lastreset` init (`:175-176`)
  by `if (!nohistory && ...)` (`:175`), and the tail (`:429-432`) by
  `if (!nohistory) { db->num = dbnum; if (dbnum == 0) EntityFrameCSQC_DeallocFrame(client, framenum); }`.
  For real clients this is the same sequence of operations (db->num was only read/written in these
  places), so output is unchanged.
- The pseudo client is limited only by message space (`maxsize` = 65536); entities that do not fit stay
  `SCOPE_WANTSEND` and go out next tick (base stream) or in the next KEY part (keyframe).

### 6.5 OWNERS table
Computed at step 5b of section 10 and **emitted at step 10**. It must be computed right after step 5,
while `sv.sententitiesmark` is still the recorder's mark: the KEY at step 9 calls
`SV_WriteEntitiesToClient` again, which increments the mark. The diff entries go into
`mvd.ownerchanges` and `mvd.owner` is updated at the same time. For every
`s` in `sv.sendentities` with `s->active == ACTIVE_NETWORK` and `sv.sententities[s->number] == mark`,
compare `{viewmodelforclient, exteriormodelforclient, drawonlytoclient, nodrawtoclient}` against
`mvd.owner[kind * MAX_EDICTS + num]`; for every entnum `1 <= n < prog->num_edicts` that has a non-zero
owner but was not marked this tick, the new value is 0. Changes (or the full non-zero set on FULL ticks)
form the OWNERS record(s), chained with `CONT` beyond 13,117 entries (00 section 5.7). Cost: one pass over
`num_edicts` (~2-4k) per tick. On FULL ticks the full non-zero set is taken from `mvd.owner` after the update.

---

## 7. Broadcast capture (tees A and B, global reliable writers)

`mvd_chunkbuf_t` append rule (`MVD_ChunkAppend(cb, data, len)`): if `cb->overflowed` return; if
`sb.cursize + len > sb.maxsize`: set `overflowed`, `Con_DPrintf`, return (never a partial write); else
record a bound at the current `cursize` (if it differs from the last bound), `SZ_Write`, record a bound at
the new `cursize`. QC `MSG_ONE` bytes to R are written straight into `mvd.rel.sb` by `MSG_Write*` and get
no bounds of their own. A run of QC bytes between two engine appends is therefore one unsplittable
segment. That is correct as long as QC does not interleave an engine-generated reliable append (e.g.
`bprint`) inside its own multi-call message to R; it never does in practice.

Overflow has two sources and both must be detected:
1. `MVD_ChunkAppend` refuses an engine append: it sets `cb->overflowed`.
2. A QC `MSG_Write*` to R overflows `sb`: `SZ_GetSpace` (`common.c:49-70`) prints, sets `sb.overflowed`
   and **clears the buffer** (`cursize = length`). All earlier bytes of the tick are lost, and every
   recorded bound is now stale (it may be > `cursize`).

So at tick end (and before any use of `bounds`) the buffer counts as overflowed if
`cb->overflowed || cb->sb.overflowed`. `MVD_ChunkAppend` also returns early when `sb.overflowed`.
An overflowed buffer is discarded whole (a real client would have been dropped, `sv_send.c:1717-1720`),
with `Con_Printf(CON_WARN "mvdemo: %s overflow, dropped %d bytes this tick")`. Then `SZ_Clear`,
`sb.overflowed = false`, `numbounds = 0`. Packing into records: walk the bounds and close a record
whenever the next segment would push it past 65536. A single segment > 65536 (only possible from a QC
run without bounds) cannot be split: the whole REL of that tick is dropped with the same warning.
Writing it unsplit would break the stock reader's 65536 limit.
`mvd.keyrel` gets the same treatment: `allowoverflow = true`, and `keyrel.overflowed` drops that KEY's
QC join bytes with a warning (KEY still written).

### 7.1 Tee A: `sv.datagram` (MSG_BROADCAST, sounds, temp entities, particles)
`SV_FlushBroadcastMessages` (`sv_send.c:1371-1385`), insert at 1384 (`SZ_Clear(&sv.datagram)`):
```c
	if (sv_mvdemo_client)
		SV_MVDemo_GlobalUnreliable(sv.datagram.data, sv.datagram.cursize);
```
This captures **every** flush unconditionally, unlike the per-client copy that skips non-begun clients and
full buffers (`sv_send.c:1379`). Each flush becomes one chunk.

### 7.2 Tee B: `sv.reliable_datagram` (MSG_ALL, updatename/colors/frags, svc_precache, drop notices)
`SV_UpdateToReliableMessages`, insert at `sv_send.c:1688` (`SZ_Clear (&sv.reliable_datagram)`):
```c
	if (sv_mvdemo_client && sv.reliable_datagram.cursize)
		SV_MVDemo_GlobalReliable(sv.reliable_datagram.data, sv.reliable_datagram.cursize);
```
The recorder receives it regardless of the `begun || clientconnectcalled` filter at `sv_send.c:1685`.

### 7.3 Reliable writers that bypass `sv.reliable_datagram`
| Site | Change |
|---|---|
| `SV_BroadcastPrint` (`sv_send.c:91-107`), after the client loop (insert at 105) | build `svc_print` + string in a local `sizebuf_t` (`MAX_INPUTLINE + 2`; QC `bprint` strings are at most `VM_TEMPSTRING_MAXSIZE` = `MAX_INPUTLINE`, `prvm_cmds.h:215`), `SV_MVDemo_GlobalReliable(...)` when `sv_mvdemo_client`. Covers QC `bprint` (`prvm_cmds.c:453`), `SV_BroadcastPrintf` (CF_NOTIFY cvar changes, `cvar.c:411`, lag reports) |
| `VM_SV_lightstyle` (`svvm_cmds.c:1285-1316`), after the `sv.state != ss_active` return | same with `svc_lightstyle, style, val` |

Not teed on purpose: per-client engine replies (`SV_ClientPrint` from console commands, `pingplreport`,
`sv_ccmds.c:696-735`), `reconnect` at map change (`sv_main.c:1892`, recording already stopped), download
traffic.

### 7.4 Bot MSG_ONE (no duplicate)
`WriteDest(MSG_ONE)` to a bot (or a disconnected client) falls back to `sv.reliable_datagram` with a warning
(`svvm_cmds.c:1476-1485`). Those bytes reach the base stream through tee B. In tee mode 0 the MSG_ONE tee
therefore does **not** also copy them into the bot's PRIV (9.1), so no reader ever sees them twice. QC
that wants a private, bot-only copy uses tee mode 2 (PRIV only, no live write, no fallback; 9.0).
Xonotic QC normally guards `MSG_ONE` with `IS_REAL_CLIENT`.

---

## 8. POV capture and the side-effect-free clientdata fill

### 8.1 Refactor of `SV_WriteClientdataToMessage` (`sv_send.c:1091-1368`), byte-identical
Side effects of the current function (all must stay for real clients, none may happen for the recorder):
1. clears `dmg_take`/`dmg_save` after writing `svc_damage` (`:1104-1118`);
2. `SV_SetIdealPitch()` writes `idealpitch` of `host_client->edict` (`:1123`, `sv_user.c:240+`);
3. consumes `fixangle` into `host_client->fixangle_angles*` and writes `svc_setangle` (`:1126-1142`);
4. caches `weaponmodel`/`weaponmodelindex` in the `client_t` and may **precache** via
   `SV_ModelIndex(s, 1)` (`:1154-1161`), which can append `svc_precache` to `sv.reliable_datagram`.

Split into:
```c
// pure: reads ent and globals/cvars only; the only writes go to the caller's cache and outputs
void SV_ComputeClientdata(prvm_edict_t *ent, char *weaponmodel /*[MAX_QPATH]*/, int *weaponmodelindex,
                          qbool allowprecache, int *stats /*[MAX_CL_STATS]*/, int *bits, vec3_t punchvector);
// pure writer of svc_clientdata (current lines 1262-1368)
void SV_WriteClientdataPayload(sizebuf_t *msg, prvm_edict_t *ent, const int *stats, int bits, const vec3_t punchvector);
```
`SV_ComputeClientdata` = current lines 1147-1260 (items, punchvector, weapon model, viewzoom, `bits`,
`memset(stats)` + engine stats + movevars + protocol-dependent bits). For the weapon model:
`allowprecache ? SV_ModelIndex(s, 1) : MVD_ModelIndexSilent(s)` where the silent variant loops
`sv.model_precache[2..MAX_MODELS)` with `strcmp` and stops at the first empty slot, as `SV_ModelIndex`
does (`sv_main.c:1421-1460`). It returns 0 if absent, never prints, never precaches.
**Cache rule for the silent path:** update the name cache only when the lookup returned non-zero. On 0,
leave `weaponmodel[0] = 0` so the next frame looks up again. Otherwise this can happen: CapturePOV runs
*before* the client loop, the loop's `SV_ModelIndex(s, 1)` precaches a not-yet-precached weapon model
later in the same frame, and the recorder would have cached index 0 under the same string forever, since
the cache only re-looks-up on a string change. For bots no real client ever runs the precaching path, so
`STAT_WEAPON` stays 0 for models nobody precached. That is the correct stock behaviour as well.
For `allowprecache == true` the cache logic stays exactly as today (`sv_send.c:1153-1160`).

`SV_WriteClientdataToMessage` keeps lines 1104-1142 (damage, ideal pitch, fixangle) unchanged, then
calls `SV_ComputeClientdata(ent, client->weaponmodel, &client->weaponmodelindex, true, stats, &bits,
punchvector)` and `SV_WriteClientdataPayload(msg, ent, stats, bits, punchvector)`. Order of reads and
writes is the same as today (ideal pitch is still computed before `idealpitch` is read for
`SU_IDEALPITCH`), so the output is identical. Verified by test T2.

### 8.2 `SV_MVDemo_CapturePOV` (called at step 4 of section 6)
```c
void SV_MVDemo_CapturePOV(void)
{
	for (slot = 0; slot < mvd.maxclients; slot++)
	{
		client_t *cl = svs.clients + slot; mvd_slot_t *s = mvd.slots + slot;
		prvm_edict_t *ent = PRVM_EDICT_NUM(slot + 1);
		s->haspov = cl->active && (cl->begun || cl->clientconnectcalled) && !ent->free;
		s->generation = mvd_generation[slot];
		if (!s->haspov) continue;
		mvd_povstate_t *p = &s->pending;
		VectorCopy(origin, p->origin); VectorCopy(view_ofs, p->view_ofs);
		if (fixangle) { VectorCopy(angles, p->v_angle); s->snap_pending = true; }   // matches svc_setangle content
		else            VectorCopy(v_angle, p->v_angle);
		p->velocity[i] = (short)bound(-32768, (int)floor(velocity[i] + 0.5f), 32767);
		VectorCopy(punchangle, p->punchangle); VectorCopy(punchvector, p->punchvector);
		p->povflags = ONGROUND/INWATER/BOT(!cl->netconnection)/BEGUN(cl->begun);   // SNAP added at write
		p->viewent = cl->clientcamera;      // engine-validated in SV_UpdateToReliableMessages (sv_send.c:1655-1661),
		                                    // which ran just before; slot+1 unless QC set .clientcamera
		SV_ComputeClientdata(ent, s->weaponmodel, &s->weaponmodelindex, false, p->stats, &bits, pv);
		VM_SV_UpdateCustomStats(mvd.rec, ent, NULL, p->stats);    // reads ent only (svvm_cmds.c:1723-1762); msg unused
		// damage: peek, never clear. Count only the increase since the value the engine left behind
		// after the previous frame's client loop (dmg_*_seen, refreshed at step 0 of SV_MVDemo_Frame).
		// A real client skipped by NetConn_CanSend (rate limit, sv_send.c:1437) keeps dmg_take
		// uncleared across frames; summing raw values would count that damage several times.
		dt = dmg_take - s->dmg_take_seen; if (dt < 0) dt = dmg_take;   // QC may have reset the field
		ds = dmg_save - s->dmg_save_seen; if (ds < 0) ds = dmg_save;
		if (dt > 0 || ds > 0)
		{
			s->dmg_take += dt; s->dmg_save += ds; s->dmg_pending = true;
			other = dmg_inflictor; s->dmg_origin[i] = other.origin[i] + 0.5*(other.mins[i] + other.maxs[i]);
		}
		s->dmg_take_seen = dmg_take; s->dmg_save_seen = dmg_save;
	}
}
```
Step 0 of `SV_MVDemo_Frame` (after the client loop, before anything else, also on skipped/paused frames)
re-reads `dmg_take`/`dmg_save` of every slot into `dmg_*_seen`. If the loop consumed them (written
`svc_damage`, `sv_send.c:1106-1119`), the seen value becomes 0, so the next increase is counted in full.
If the client was skipped, the seen value stays and the same damage is not counted again. Same idea for
SNAP: a `fixangle` that survives a skipped send is seen again next frame and re-sets `snap_pending`. That
is harmless because SNAP is idempotent and the angles are the same.

Notes: runs every frame even when `framedivisor` skips the write (so events accumulate). For bots,
Xonotic clears `dmg_take` and `fixangle` in `bot_think` (`QC: server/bot/default/bot.qc:84-93`) during
physics, so bot damage is captured only when it happened after the bot's own think in that frame;
accepted. `idealpitch` is not recorded (Xonotic does not use it).

### 8.3 POV write (inside `SV_MVDemo_Frame`, section 10 step 10)
For each slot ascending with `haspov`: `full = tickfull || !written_valid || written_generation != generation`.
Compute `fieldbits` by `memcmp` of each field of `pending` vs `written`; STATS lists indices where
`pending.stats[i] != written.stats[i]` (full: all non-zero). Add DAMAGE if `dmg_pending` (values clamped
to 255), SNAP into `povflags` if `snap_pending`. Skip the entry if `fieldbits == 0` and not full. Copy
`pending` to `written`, clear events. Pack entries into POV records per `00-format.md` 5.2 (start a new
record with `CONT` on the previous one when the next entry would exceed `MVD_MAX_RECORD_PAYLOAD`).
Slots without `haspov` set `written_valid = false`.

---

## 9. Private (per-slot) tee points, and messages addressed to R

All tees are no-ops unless `sv_mvdemo_client` is non-NULL. In particular the tee mode global is only read
while recording, so with `sv_mvdemo 0` every builtin behaves exactly as today whatever QC writes into it.

### 9.0 Tee modes (`sv_mvdemo_tee`, 3.6; semantics owned jointly with 03 section 1.1)

`static int MVD_TeeMode(void)` = `(int)PRVM_serverglobalfloat(sv_mvdemo_tee)` if the global exists and
recording, else 0; values other than 1 and 2 count as 0.

| mode | MSG_ONE to a real client | MSG_ONE to a bot | sprint/centerprint/stuffcmd to a real client | ... to a bot |
|---|---|---|---|---|
| 0 DEFAULT | live write + PRIV copy | live fallback to `sv.reliable_datagram` (base stream via tee B), **no** PRIV copy (7.4) | live + PRIV copy | PRIV copy only (bots have no live path) |
| 1 NONE | live write, no PRIV | live fallback, no PRIV | live, no PRIV | nothing |
| 2 PRIVONLY | **no live write**; PRIV only | **no live write, no fallback**; PRIV only | PRIV only | PRIV only |

`msg_entity == R` ignores the mode: always R's own stream (9.6). Disconnected-slot targets keep today's
fallback in every mode (no PRIV). `svc_setview` from `.clientcamera` (9.4) is engine-generated and always
mode 0.

### 9.1 `WriteDest` and the `VM_SV_Write*` builtins (`svvm_cmds.c:1456-1590`)
```c
static int sv_mvdemo_tee_slot = -1;   // file static, set by WriteDest
static qbool sv_mvdemo_tee_scratch;   // dest is mvd.privscratch (mode 2): copy then empty

static sizebuf_t *WriteDest(prvm_prog_t *prog)
{
	...
	sv_mvdemo_tee_slot = -1; sv_mvdemo_tee_scratch = false;
	switch (dest)
	{
	case MSG_ONE:
		ent = ...; entnum = ...;
		if (sv_mvdemo_recorder_entnum && entnum == sv_mvdemo_recorder_entnum)
			return SV_MVDemo_RecorderReliable();               // NEW: before the non-client warning
		if (sv_mvdemo_client && entnum >= 1 && entnum <= svs.maxclients && svs.clients[entnum-1].active)
		{                                                      // NEW: before the bot/disconnected checks
			int mode = MVD_TeeMode();
			qbool bot = !svs.clients[entnum-1].netconnection;
			if (mode == 2)
			{
				sv_mvdemo_tee_slot = entnum - 1; sv_mvdemo_tee_scratch = true;
				return SV_MVDemo_PrivScratch();                // &mvd.privscratch, SZ_Clear'ed
			}
			if (mode == 0 && !bot)
				sv_mvdemo_tee_slot = entnum - 1;
		}
		... existing checks and returns unchanged ...
```
Each builtin becomes "get dest once, remember `cursize`, write, tee the appended bytes":
```c
#define MVD_TEE_BEGIN(dest) int mvd_start_ = (dest)->cursize; qbool mvd_ovf_ = (dest)->overflowed
#define MVD_TEE_END(dest) \
	if (sv_mvdemo_tee_slot >= 0 && !mvd_ovf_ && !(dest)->overflowed && (dest)->cursize > mvd_start_) \
		SV_MVDemo_PrivAppend(sv_mvdemo_tee_slot, (dest)->data + mvd_start_, (dest)->cursize - mvd_start_); \
	if (sv_mvdemo_tee_scratch) { SZ_Clear(dest); (dest)->overflowed = false; }   // mode 2: nothing stays behind

static void VM_SV_WriteByte(prvm_prog_t *prog)
{
	sizebuf_t *dest;
	VM_SAFEPARMCOUNT(2, VM_SV_WriteByte);
	dest = WriteDest(prog);
	{ MVD_TEE_BEGIN(dest); MSG_WriteByte(dest, (int)PRVM_G_FLOAT(OFS_PARM1)); MVD_TEE_END(dest); }
}
```
Apply to `WriteByte, WriteChar, WriteShort, WriteLong, WriteAngle, WriteCoord, WriteString,
WriteUnterminatedString, WriteEntity` (`:1504-1562`) and `WritePicture` (`:1565-1590`, call `WriteDest`
once instead of up to three times; same dest, so output is unchanged). Overflow: `SZ_GetSpace` clears
the buffer on overflow and then appends (`common.c:53-66`). The earlier "cursize < start" test is **not**
sufficient. `WritePicture` can `SZ_Write` up to 65535 bytes, so after the clear `cursize = length` may
exceed `start`, and the tee would copy unrelated bytes. Hence the `overflowed` checks in the macro: if the
dest was already overflowed, or overflowed during this write, nothing is teed. The client is about to be
dropped anyway; for a bot the dest is `sv.reliable_datagram`, which has no `allowoverflow` and would have
`Host_Error`ed. `MSG_ENTITY` and other dests never set the tee slot.

### 9.2 `VM_SV_sprint` (`:374-404`), `VM_SV_centerprint` (`:416-439`)
After the range/active checks and **before** `if (!client->netconnection) return;`:
```c
	if (sv_mvdemo_client) { int mode = MVD_TeeMode();
	                        if (mode != 1) { build [svc_print|svc_centerprint][string\0] in a local sizebuf
	                                         (VM_TEMPSTRING_MAXSIZE + 2); SV_MVDemo_PrivAppend(entnum - 1, buf, len); }
	                        if (mode == 2) return; }                    // PRIV only: no live write
```
and before the "non-client" warning: if `entnum == sv_mvdemo_recorder_entnum`, build the same bytes and
`SV_MVDemo_RecorderAppend(...)`, then return. Real-client bytes are written exactly as today (mode 0/1).
In `VM_SV_centerprint` the `VM_VarString(prog, 1, string, ...)` call (`svvm_cmds.c:435`) currently sits
*after* the `netconnection` return. Move it up to just after `VM_SAFEPARMCOUNTRANGE`, as `VM_SV_sprint`
already has it. It is a pure function of the parameters, so live output is unchanged.

### 9.3 `VM_SV_stuffcmd` (`:960-981`)
Before the range check: R -> `SV_MVDemo_RecorderAppend([svc_stufftext][string\0])`, return.
After it: unless tee mode 1, tee `[svc_stufftext][string\0]` into `PrivAppend(entnum - 1, ...)`; in mode 2
return here; then the existing `SV_ClientCommands` call (which returns early for bots, `sv_send.c:140-141`). `SV_ClientCommands` itself is
not teed (it also carries engine-internal commands such as `stopdownload`).

### 9.4 Engine `svc_setview` on `.clientcamera` change (`sv_send.c:1655-1667`)
Inside `if (oldclientcamera != host_client->clientcamera ...)`: tee the 3 bytes `[svc_setview][u16 cam]`
into `PrivAppend(i, ...)` **independently of** the existing `host_client->netconnection` condition (so
bot cameras are recorded too); the netconnection write stays as is.

### 9.5 `SV_MVDemo_PrivAppend(slot, data, len)`
```c
	mvd_slot_t *s = mvd.slots + slot;
	if (s->priv.cursize == 0) s->priv_generation = mvd_generation[slot];
	if (s->priv_overflowed) return;
	if (s->priv.cursize + len > MVD_PRIV_MAX) { s->priv_overflowed = true; s->priv.cursize = 0; return; }
	grow s->priv.data (Mem_Realloc, doubling from 1 KiB) as needed; memcpy; cursize += len;
```
`SV_MVDemo_OnConnect(slot)` handles a non-empty `priv` or a set `priv_overflowed`. Those bytes were
addressed to the previous occupant. It must **not** write a record at that point: `SV_ConnectClient` runs
mid-frame (QC `spawnclient`, `svvm_cmds.c:2750`, or `netconn.c:3442/3698` between frames), and a record
written there would land inside the previous tick group, breaking 00 section 6.3. Instead it moves `priv`
into `orphan` (swap the buffers; `orphan_generation = priv_generation`, `orphan_valid = true`,
`orphan_overflowed = priv_overflowed`) and resets `priv`. If `orphan_valid` is already set (two reuses in
one frame), the older orphan is dropped with a `Con_DPrintf`. Step 11 of `SV_MVDemo_Frame` writes the
orphan record before the slot's regular record (00 section 5.4). When not recording, OnConnect only bumps
the generation.

### 9.6 Messages addressed to R
`SV_MVDemo_RecorderReliable()` returns `&mvd.keyrel` while a KEY is being built (`mvd.inkey`), else
`&mvd.rel.sb`. `SV_MVDemo_RecorderAppend` = `MVD_ChunkAppend(&mvd.rel, ...)` or `SZ_Write` into `keyrel`
(after a capacity check; overflow sets a flag and drops that KEY's QC bytes). Real case:
`ClientInit_SendEntity` writes `W_PROP_reload(MSG_ONE, to)` with `msg_entity = to`
(`QC: server/client.qc:897-906`); with `to = R` this now lands in the recorder stream instead of
`sv.reliable_datagram` + a warning.

---

## 10. `SV_MVDemo_Frame` (one recorded tick)

```c
void SV_MVDemo_Frame(void)
{
	double t0 = Sys_DirtyTime();
	saved = { host_client, sv.writeentitiestoclient_msg, _clientnumber, _cliententitynumber,
	          _client, _recorder };                                                  // section 17
	mvd.in_frame = true;

	0. for each slot: dmg_take_seen/dmg_save_seen = current edict values (8.2); mvd.rec->edict = PRVM_EDICT_NUM(mvd.R)
	   if (mvd.stop_requested && mvd.stop_at && sv.time < mvd.stop_at) keep recording (delayed stop not due yet)
	1. if (PRVM_EDICT_NUM(mvd.R)->free) { Con_Printf(CON_ERROR "recorder entity removed");
	       restore globals; in_frame = false; MVD_StopNow(false /*R already gone: no ED_Free*/); return; }
	       // pending rel/unrel/priv of this frame are dropped; no tick is written without a viewer
	2. forcetick = stop due this frame (stop_requested && (!stop_at || sv.time >= stop_at));
	   if (!forcetick && ++mvd.framecounter % framedivisor) goto out_keep;     // buffers keep accumulating
	   if (!forcetick && !mvd.first_tick && (float)sv.time == mvd.lasttime) goto out_keep;   // paused: no tick
	   // forcetick: the final tick is always written so the frame's last QC messages (MatchEnd) are not
	   // dropped by a divisor-skipped or paused frame. Its time may equal the previous tick (00 section 6.3).
	3. tickfull = mvd.first_tick || keydue, where keydue = mvd.key_requested || sv.time >= mvd.nextkeytime
	4. host_client = mvd.rec;
	   if (mvd.joinpending) { call MVDemo_RecorderJoin(R, 0) (bytes -> mvd.rel); joinpending = false; }
	5. build DGRAM in mvd_dgram_buf (maxsize NET_MAXMESSAGE):
	     MSG_WriteByte(svc_time); MSG_WriteFloat(sv.time);
	     SV_ComputeClientdata(R, recslot cache, false, stats, &bits, pv);
	     VM_SV_UpdateCustomStats(mvd.rec, R, NULL, stats);
	     SV_WriteClientdataPayload(&msg, R, stats, bits, pv);                 // svc_clientdata for stock parsers
	     Protocol_UpdateClientStats(stats);                                    // host_client == rec
	     append whole unrel chunks while msg.cursize + chunk <= MVD_UNREL_IN_DGRAM (mark consumed)
	     SV_WriteEntitiesToClient(mvd.rec, R, &msg, NET_MAXMESSAGE);           // recorder flag set inside (6.2)
	     EntityFrame5_AckFrame(mvd.rec->entitydatabase5, mvd.rec->entitydatabase5->latestframenum);
	   (QC run here may append to mvd.rel / priv / unrel.)
	5b. compute OWNERS changes into mvd.ownerchanges (6.5) - must precede step 9, which bumps sententitiesmark.
	6. write REL: pack mvd.rel into base records at bounds (each <= 65536), angles = R.v_angle; clear rel.
	   (Written after building DGRAM so bytes QC sent to R during SendEntity precede the entities that
	    need them, like a real client's reliable part preceding its unreliable part in one packet.)
	7. write DGRAM as one base record.
	8. write UNREL overflow: remaining unrel chunks packed into base records (no svc_time); clear unrel.
	9. if (keydue) { MVD_WriteKeyframe(); mvd.key_requested = false;
	                 mvd.nextkeytime = sv.time + bound(1, sv_mvdemo_keyframe_interval.value, 60); }
	10. OWNERS (6.5), ROSTER (10.1), POV (8.3) with FULL = tickfull.
	11. PRIV: for each slot ascending: if orphan_valid, one record for orphan_generation (channel 0 or 2);
	    then if priv.cursize or priv_overflowed, one record for priv_generation (channel 0 or 2). Clear both.
	12. mvd.tick++; mvd.lasttime = sv.time; mvd.first_tick = false;
	13. MVD_MaybeFlush(); size limit check -> request stop (stop_at = 0).
out_keep:
	restore saved globals; mvd.in_frame = false;
	if (forcetick) MVD_StopNow(true /*allow ED_Free*/);       // only after the forced final tick
	account CPU (Sys_DirtyTime() - t0) into cpu_acc/cpu_max.
}
```

### 10.1 ROSTER diff
For each slot: current = `{active, gen, cflags(BOT = !netconnection, BEGUN, OBSERVER = frags == -666),
colors, team, name}`. Events: inactive->active or generation change = CONNECT (preceded by DISCONNECT of
the old generation if it was active), active->inactive = DISCONNECT, any other field change = CHANGE.
`tickfull` -> FULL record listing all active slots with event STATE (plus the CONNECT/DISCONNECT entries
are folded into STATE). Emit nothing if no entry. Readers must therefore treat a FULL STATE entry whose
generation differs from their current one as DISCONNECT(old) + CONNECT(new), and a slot missing from a
FULL record as DISCONNECT. Records split with `CONT` between entries (00 section 5.3), keeping a
DISCONNECT/CONNECT pair in one record.
`team` is read with `PRVM_serveredictfloat(ent, team)` (field declared at `prvm_offsets.h:383`).

---

## 11. Join state and KEY generation

### 11.1 `MVD_WriteJoinState(mvd_partwriter_t *w, client_t *c)`
Writes `00-format.md` 6.2 items 1-7 through a part writer that either emits base records (file start) or
KEY parts (keyframe). The writer API: `MVD_PartBegin(w)`, `MVD_PartNeed(w, n)` (if the current batch
cannot take n more bytes, emit it and start a new one), `MVD_PartEnd(w)`. Every message is written as
`MVD_PartNeed(w, worst_case_size); MSG_Write...`. Sources (no access to any netconnection):

| Item | Source |
|---|---|
| print | `engineversion`, `prog->filecrc` |
| csqc stufftexts | `sv.csqc_progname`, `sv.csqc_progsize`, `sv.csqc_progcrc`, `PRVM_serverglobalstring(SV_InitCmd)` |
| serverinfo | `Protocol_NumberForEnum(sv.protocol)`, `svs.maxclients`, `GAME_DEATHMATCH`/`GAME_COOP` per `sv_main.c:883-886`, world `message`, `sv.model_precache[1..]`, `sv.sound_precache[1..]` |
| cdtrack, setview | world `sounds`; `svc_setview` u16 R; `svc_signonnum 1` |
| signon | `SZ_Write(sv.signon)` as a batch of its own; `svc_signonnum 2` starts the next batch |
| spawn block | `svc_time sv.time`; for each `svs.clients[i].active`: updatename/updatefrags/updatecolors from `name/frags/colors`; lightstyles from `sv.lightstyles`; the four `svc_updatestat` from QC globals (`sv_user.c:157-171`); `svc_setangle` from R `angles` (pitch, yaw, 0); `svc_clientdata` for R via 8.1; `svc_signonnum 3` |

`sv.signon` is the current buffer; statics added after load (rare) appear in KEYs but not in the
file-start join (real clients behave the same way: only new joiners get them).

### 11.2 `MVD_WriteKeyframe()` (section 10 step 9)
```c
	double t0 = Sys_DirtyTime();
	client_t *k = mvd.key;
	MVD_InitPseudoClient(k, PRVM_EDICT_NUM(mvd.R), "mvdemo_key");
	k->entitydatabase5->latestframenum = mvd.rec->entitydatabase5->latestframenum;   // monotonic frame numbers
	unsigned long long off0 = current file offset (flushed + wfill);
	w = KEY part writer {key_id = mvd.key_id, tick, time, part = 0};
	mvd.inkey = true; SZ_Clear(&mvd.keyrel);
	if (MVD_HAVE_GLOBAL(sv_mvdemo_keyframe)) PRVM_serverglobalfloat(sv_mvdemo_keyframe) = 1;   // 3.6
	MVD_WriteJoinState(&w, k);
	if (mvd.joinfunc) { call MVDemo_RecorderJoin(R, 1); flush keyrel as part(s) }
	host_client = k;
	for (n = 0; n < MVD_KEY_MAX_ENTITY_PARTS; n++)
	{
		msg = svc_time + R stats via Protocol_UpdateClientStats (host_client == k);
		SV_WriteEntitiesToClient(k, PRVM_EDICT_NUM(mvd.R), &msg, MVD_MAX_SVC);
		EntityFrame5_AckFrame(k->entitydatabase5, k->entitydatabase5->latestframenum);
		if (mvd.keyrel.cursize) emit keyrel as a part, SZ_Clear      // reliable before unreliable
		emit msg as a part
		if (!MVD_PseudoClientPending(k)) break;
	}
	if (n == MVD_KEY_MAX_ENTITY_PARTS) Con_Printf(CON_WARN "mvdemo: keyframe %u incomplete\n", key_id);
	mark the last emitted part LAST (the part writer holds back one part so it can set kflags).
	mvd.inkey = false; host_client = mvd.rec;
	if (MVD_HAVE_GLOBAL(sv_mvdemo_keyframe)) PRVM_serverglobalfloat(sv_mvdemo_keyframe) = 0;
	EntityFrame5_FreeDatabase(k->entitydatabase5); k->entitydatabase5 = NULL;
	append {tick, time, off0} to mvd.keys; mvd.key_id++;
	key_cpu_max = max(key_cpu_max, Sys_DirtyTime() - t0);
```
`MVD_PseudoClientPending(c)`: true if some `n < c->csqcnumedicts` has `(csqcentityscope[n] & SCOPE_WANTSEND)
&& csqcentitysendflags[n]`, or some `n < d->maxedicts` of `c->entitydatabase5` has `d->deltabits[n] != 0`.
(Unsent CSQC entities keep `SCOPE_WANTSEND`, `sv_ents_csqc.c:335-421`; unsent E5 entities keep
`deltabits`, `sv_ents5.c` priority loop.)

The same R edict is the viewer for both pseudo clients, so QC sees `to == R` in both. QC SendEntity and
customize run once more per entity (like one client joining). `sv.sententitiesmark` is incremented per
`SV_WriteEntitiesToClient` call, so marking state does not leak between passes.

### 11.3 File-start sequence (`SV_MVDemo_Start`, after all checks)
`SV_MVDemo_Start` is only ever entered when no QC is executing: from `SV_MVDemo_SpawnServerEnd`, from the
`mvdemo_start` console command, or from `SV_MVDemo_FrameBegin` at the top of `SV_SendClientMessages`
(pending QC start, or auto-start once `sv_mvdemo_minplayers` is reached). This guarantees that the tees
switch on between complete messages.
1. Write `"-1\n"` and the HDR record.
2. csprogs records (section 14).
3. `MVD_WriteJoinState` as base records (items 1-7).
4. `mvd.joinpending = true` (QC hook runs at tick 0, its bytes go out in tick 0's REL),
   `mvd.first_tick = true`, `mvd.nextkeytime = sv.time` (KEY 0 at tick 0).
5. Set `sv_mvdemo_client = mvd.rec`, `sv_mvdemo_recorder_entnum = R`, and the QC global
   `sv_mvdemo_recorder = R` (3.6). From now on fan-out and tees run.

---

## 12. Lifecycle hooks

### 12.1 Hook list

| Hook | Location (insert at) | Call |
|---|---|---|
| init | `SV_Init`, after `sv_main.c:703` (`sv_autodemo_perclient_discardable` registration) | `SV_MVDemo_Init()` |
| connect | `SV_ConnectClient`, after `client->active = true;` (`sv_main.c:954`) | `SV_MVDemo_OnConnect(clientnum)` (always; bumps `mvd_generation[clientnum]`, skipping 0) |
| drop | none needed: ROSTER/POV derive disconnects from `client->active` at the next tick; `SV_DropClient` writes `svc_updatename ""` etc. into `sv.reliable_datagram` (`sv_main.c:1116-1124`), captured by tee B |
| map change, begin | `SV_SpawnServer`, at `sv_main.c:1850` (`if(sv.active) SV_VM_Shutdown(false);`) | `SV_MVDemo_SpawnServerBegin()`: immediate stop without QC/ED_Free; `pending_matchid[0] = 0`; clear `start_pending`, `autostart_armed`. Runs before `SV_VM_Shutdown(false)`, which calls QC `SV_Shutdown` (`sv_main.c:1792-1797`); a QC `"stop"` from there returns `""` |
| map change, end | `SV_SpawnServer`, at `sv_main.c:2112` (`Con_Printf("Server spawned.\n")`), i.e. after `ss_active` (`:2079`) and after bots re-ran `ClientConnect` (`:2082-2105`) | `SV_MVDemo_SpawnServerEnd()`: if `sv_mvdemo.integer`: if `sv_mvdemo_minplayers <= 0` call `SV_MVDemo_Start(NULL)`, else set `autostart_armed` (FrameBegin starts once enough humans are begun; humans reconnecting after a map change reach `begun` a few frames later). `pending_matchid` set by worldspawn QC stays valid until then |
| shutdown / Host_Error / quit | `SV_Shutdown`, right after `if (!sv.active) goto end;` (`sv_main.c:2134-2135`) | `SV_MVDemo_Shutdown()`: immediate stop, no QC, no ED_Free (`Host_Error` reaches here via `host.hook.SV_Shutdown`, `host.c:119-120`, after `PRVM_Crash`). **Host_Error can longjmp out of the middle of `SV_MVDemo_Frame`** (a QC runtime error in a customize/SendEntity called for R, or in `MVDemo_RecorderJoin`). Then `mvd.in_frame` is still true, `host_client` and `sv.writeentitiestoclient_client` may point at `mvd.rec`/`mvd.key`, and `mvd_dgram_buf`/KEY part state is half-built. `SV_MVDemo_Shutdown` must therefore: (1) not trust any per-frame state, only write the base `svc_disconnect`, IDX, and FOOTER (the write buffer holds only whole records, 13.1); (2) if `host_client` is `mvd.rec` or `mvd.key`, set `host_client = svs.clients` before freeing (the `SV_Shutdown` drop loop reassigns it right after anyway); (3) set `sv.writeentitiestoclient_client = NULL`, `_recorder = false`, and the QC globals `sv_mvdemo_recorder`/`sv_mvdemo_keyframe` to 0 if the progs are still loaded; (4) reset the whole `mvd` struct (memset after freeing), including `in_frame`, `inkey`, `start_pending`, so a later start is not refused forever. On a dedicated server `Host_Error` then exits via `Sys_Error` (`host.c:128-129`), but the file is terminated first |
| QC | builtins #644/#645 | section 3.5 |
| console | `mvdemo_start/stop/status/prune` | section 3.2 |

### 12.2 `SV_MVDemo_Start(matchid)` checks, in order
already recording -> refuse; `!sv.active || sv.state != ss_active` -> refuse; called while `mvd.in_frame`
-> refuse; protocol not DP5..DP8 -> refuse; `sv_mvdemo_dir` or `sv_mvdemo_partdir` invalid, or partdir
equal to / inside dir -> refuse; edict allocation possible
-> else refuse; build path (13.2; a pending QC start reuses the path it reserved) and
`FS_OpenRealFile(partpath, "wb", false)` -> refuse on NULL; `MVD_Prune()` (13.3); latch `mvd.dir`, `mvd.omniscient` (resolve -1 with
`PRVM_ED_FindFunctionOffset(prog, "MVDemo_RecorderJoin") != 0 && prog->globaloffsets.sv_mvdemo_recorder >= 0`); clear `start_pending`/`autostart_armed`; allocate
`rec`, `key`, slots, `rel`, `unrel`, `keyrel`, `owner`, `wbuf`; allocate R; `MVD_InitPseudoClient(rec, R,
"mvdemo")`; look up `joinfunc`; matchid = argument, else `pending_matchid`, else
`va("%08x", (unsigned)(Sys_DirtyTime() * 1000003.0) ^ (unsigned)time(NULL))`. Do not use `rand()`: it
would shift the shared C RNG sequence that QC `random()` also draws from; 16 below has the determinism
note. Then 11.3.
`Con_Printf("mvdemo: recording to %s (R = %d)\n")`.

### 12.3 Stopping
- **Deferred** (`mvdemo_stop`, QC `"stop"`, size limit): set `mvd.stop_requested` (and `stop_at` for a
  QC delay). The stop runs at the end of the first `SV_MVDemo_Frame` where it is due, after a tick that
  is written *unconditionally* (it ignores `framedivisor` and pause, 10 step 2), so QC's last messages of
  the frame (e.g. the MatchEnd scoreboard) are in the file. QC gets the path immediately;
  the file is closed before any client can request it (the download check also refuses the file while
  it is still open). If no frame runs (server not active) a deferred stop is executed immediately.
- **Immediate** (`SpawnServerBegin`, `Shutdown`, R removed, write error): pending `rel/unrel/priv` bytes
  are dropped.
- **Write error** (short `FS_Write` in `MVD_Flush`): set `mvd.write_failed`. From then on `MVD_Write`,
  `MVD_Flush` and `MVD_StopNow` steps 1-3 are no-ops: no trailer attempt (it would fail again, and a
  partial trailer would look like a valid footer to nobody but would add garbage). `MVD_StopNow` only
  closes the file, frees everything and prints `CON_ERROR "mvdemo: write failed, %s left unterminated"`.
  This path must never recurse into itself.

`MVD_StopNow(allowqc)`:
1. Write the base record `svc_disconnect` (1 byte 0x02).
2. Write IDX records (`MVD_IDX_PER_RECORD` entries each, last one flagged LAST). If `numkeys == 0`
   (only possible if the stop happens before tick 0 was written), write no IDX record and a FOOTER with
   `idx_offset = 0, key_count = 0` (00 section 5.8: readers then prescan).
3. Write FOOTER (`end_time = mvd.lasttime`).
4. Flush, `FS_Close`, move the `.part` file from `sv_mvdemo_partdir` to `path` (`MVD_FinishFile`, 13.2),
   copy `path` to `lastpath` (or `partpath` if the move failed).
5. `sv_mvdemo_client = NULL; sv_mvdemo_recorder_entnum = 0; sv_mvdemo_omniscient_effective = false;`
   QC globals (if present and the progs are loaded): `sv_mvdemo_recorder = 0` (world), `sv_mvdemo_keyframe = 0`.
   This happens after step 4 closed the file, so QC seeing the global at world implies the file is
   complete (03 section 12).
   free the E5 DBs of `rec` and `key`, `Mem_Free` everything (slot `priv`/`orphan` data included); if
   `allowqc && sv.active && !PRVM_EDICT_NUM(R)->free`, `PRVM_ED_Free(prog, PRVM_EDICT_NUM(R))`. Then
   memset `mvd` except `lastpath`.
6. `Con_Printf("mvdemo: stopped %s, %llu bytes, %u ticks, %d keyframes, avg %.0f us/tick, max %.0f us, key max %.0f us\n")`.

### 12.4 Re-entrancy
`mvd.in_frame` guards: `Start` refused, `Stop` deferred, `"keyframe"` only sets a flag. QC called from
inside `SV_MVDemo_Frame` (customize, SendEntity, `MVDemo_RecorderJoin`) can therefore not recurse into
the writer.

---

## 13. Buffered writer and file naming

### 13.1 Writer
```c
static qbool MVD_Write(const void *data, int len);          // memcpy into wbuf; flush first if it would not fit
static qbool MVD_WriteRecord(qbool c2s, const float *angles, const void *payload, int len);
          // asserts len limits of 00 section 3.1; writes [len|flag][angles][payload] contiguously
static qbool MVD_WriteMVD(int type, const sizebuf_t *body); // prepends "MVD1"+type, c2s, zero angles
static unsigned long long MVD_Offset(void) { return mvd.flushed + mvd.wfill; }
static void MVD_Flush(void);   // one FS_Write(file, wbuf, wfill); on short write: Con_Printf(CON_ERROR), stop (immediate)
static void MVD_MaybeFlush(void) { if (wfill >= MVD_FLUSH_THRESHOLD || host.realtime - lastflush >= MVD_FLUSH_INTERVAL) MVD_Flush(); }
```
Invariant: `wbuf` only ever contains complete records (a record is assembled in `mvd_body_buf` /
`mvd_dgram_buf` first, then copied in one `MVD_Write`; `MVD_Write` flushes before copying if needed, and
no record exceeds 16 + 65600 bytes < 256 KiB). A crash therefore truncates at most the record being
written by the OS, never leaves half a record in our buffer. What is lost is the unflushed buffer:
`MVD_MaybeFlush` runs once per tick, so up to ~1 s of data, or one whole tick group if that is larger
(a KEY tick can exceed 64 KiB).
Live-play risk: `FS_Write` runs synchronously on the server thread. A flush of 64-256 KiB to a slow or
network disk can stall a server frame. Measure it in T21; if it is a problem, a writer thread with a
double buffer is the follow-up (not part of v1). `FS_Write` does `FS_Purge` + one
`FILEDESC_WRITE` per call (`fs.c:3020-3050`), so each flush is one syscall: about 1-2 syscalls/s instead of
5 per record (`sv_demo.c:45-52`).

### 13.2 Name
`<sv_mvdemo_dir>/<date>_<map>_<matchid>.dem` with `date = Sys_TimeString(sv_mvdemo_nameformat)`,
`map = sv.worldbasename`, every character of date/map/matchid outside `[A-Za-z0-9._-]` replaced by `_`,
map truncated to 32 chars, matchid truncated to 48 chars. Length budget: the whole path, including the
`_NN` suffix, must be <= 120 bytes. It is stored in `char[MAX_QPATH]` (128, `qdefs.h:169`), and both the
server `download_name` and the client download name are `MAX_QPATH` buffers, where truncation would
silently request a different file. If the budget is still exceeded (long `sv_mvdemo_dir` or
`sv_mvdemo_nameformat`), shorten matchid, then map, then refuse to start. If
`FS_SysFileExists(va("%s/%s", fs_gamedir, path))`, append `_2` ... `_99` before `.dem`.

File lifecycle:
1. **Start: reserve the name.** `path` (in `sv_mvdemo_dir`) is chosen as above; the clash check looks at
   the final folder, since that is where the file ends up.
2. **Recording: write `.part` in partdir.** The file is written as
   `<sv_mvdemo_partdir>/<basename of path>.<8 hex>.part` (`mvd.partpath`; hex from the clock, not
   `rand()`). `FS_OpenRealFile` creates the directory (`fs.c:2914-2917`, `FS_CreatePath`). Nothing in
   `sv_mvdemo_dir` exists for the live recording, so an HTTP server that serves only that folder (behind
   `sv_mvdemo_url`) and a second server process on the same userdir never see it. A write error prints
   `mvd.partpath` (the file actually left unterminated).
3. **Stop: move into dir.** After `FS_Close`, `MVD_FinishFile` creates the destination directory
   (`FS_CreatePath` on the absolute path) and moves the file with `FS_SysRename` (absolute
   `fs_gamedir` paths) to `path`. If another server process took `path` meanwhile, it tries
   `<name>_r2.dem` ... `_r99.dem`. If the rename fails the file keeps its `.part` name in partdir,
   `lastpath` names it, and no download URL is announced.
4. **Crash leftovers** stay in `sv_mvdemo_partdir` as `.part`. They are still playable after renaming
   (00 section 8.3), are never downloadable (15), and are deleted by `MVD_Prune` once older than
   `sv_mvdemo_maxage` (13.3).

### 13.3 Pruning (`MVD_Prune`)
Runs right after the `.part` file of a new recording opened, and from the console command
`mvdemo_prune` (also when not recording). Does nothing if `sv_mvdemo_maxage <= 0`. Otherwise, with
`cutoff = now - maxage * 86400`:
- lists the real files of `<fs_gamedir>/<sv_mvdemo_dir>/` with `listdirectory` (not the virtual FS:
  files in paks are never considered) and deletes regular files whose name matches
  `^[A-Za-z0-9._-]+\.dem$` and whose modification time is before `cutoff`;
- does the same in `<fs_gamedir>/<sv_mvdemo_partdir>/` for regular files ending in `.part`.

It never deletes the current recording (`mvd.partpath`, `mvd.path`), directories or symlinks (`lstat`
on POSIX; reparse points on Win32 are skipped where detectable), never recurses into subfolders, stops
after 1000 deletions per run, and prints one `Con_Printf` line with the count if anything was deleted.

---

## 14. csprogs embedding
In `SV_MVDemo_Start` step 2, if `sv.csqc_progname[0]` (same condition as `sv_main.c:841-843`, minus the per-client demo file):
```c
	sizebuf_t sb; sb.data = mvd_part_buf; sb.maxsize = NET_MAXMESSAGE; k = 0;
	while (MakeDownloadPacket(sv.csqc_progname, svs.csqc_progdata, sv.csqc_progsize, sv.csqc_progcrc, k++, &sb, sv.protocol))
		MVD_WriteRecord(false, zero, sb.data, sb.cursize);
```
(identical to `sv_main.c:844-851`), and set HDR flag `CSPROGS_EMBEDDED`. Because HDR is written before
we know this, HDR flags are computed first from the same condition. KEYs never re-embed csprogs (client
dependency D3).

---

## 15. Download whitelist (`SV_Download_f`, `sv_main.c:1209-1395`)
After `is_csqc` (`:1241`), replace the check at `:1243` with:
```c
	{
		const char *mvreason = NULL;
		int is_mvdemo = SV_MVDemo_DownloadCheck(Cmd_Argv(cmd, 1), &mvreason);
		if (is_mvdemo < 0)
		{
			SV_ClientPrintf("Download rejected: %s\n", mvreason);
			SV_ClientCommands("\nstopdownload\n");
			return;
		}
		if (!sv_allowdownloads.integer && !is_csqc && !is_mvdemo)
		{ ...existing reject... }
	}
```
`SV_MVDemo_DownloadCheck(path)`:
1. `prefix = sv_mvdemo_dir` without trailing `/`, plus `/`. If the dir is invalid (3.1) or
   `strncasecmp(path, prefix, len)` fails: return 0 (not ours; old behaviour).
2. **Before step 1, independent of the current cvar:** if recording, and `path` starts with the latched
   `mvd.dir` + `/` (case-insensitive), and the last path component of `path` equals the basename of
   `mvd.path` (case-insensitive): return -1, "multiview demo is still being recorded". This applies also
   when `sv_allowdownloads 1`. Comparing basenames rather than whole strings catches `demos/mv//x.dem`,
   which `FS_CheckNastyPath` accepts and which would otherwise slip past a `strcasecmp` with `mvd.path`.
   Using the latched dir catches a `sv_mvdemo_dir` change during recording.
   Also before step 1, for every download: a path with a component ending in `.` or ` `, or with `~`
   followed by a digit, is refused ("file name not allowed"): Win32 resolves such names to another file
   (trailing dots and spaces are dropped, `2026-1~1.DEM` is an 8.3 short name), which would bypass the name
   checks. A path ending in `.part` (case-insensitive), or anything under `sv_mvdemo_partdir` + `/`, is
   refused ("multiview demo is still being recorded"): that covers recordings of other server processes,
   which this process cannot know.
3. If `!sv_allowdownloads_mvdemo.integer`: return 0 (old behaviour).
4. If the remainder contains `/` or the extension is not `dem` (`FS_FileExtension`): return -1,
   "only .dem files directly in <dir>/ may be downloaded".
5. Return 1.
The nasty-path check (`:1223`) has already run. Later checks (`inarchive`, `cfg`, `dlcache`, archive
extension, 1 GiB, regular file) still apply and pass for a `.dem` in the game dir. With
`sv_allowdownloads 0` and `sv_allowdownloads_mvdemo 1`, nothing but `<dir>/*.dem` and csprogs can be
downloaded.
Live-play risk: built-in downloads go through the game netchannel. A 100+ MB demo pulled by several
clients during the next match competes with game traffic: `maxsize /= 2` while downloading
(`sv_send.c`, `SV_SendClientDatagram`) halves the downloader's own entity budget. Server operators should
prefer curl/HTTP (`sv_curl_defaulturl`) for demo distribution. The QC announcement should mention the
size.

---

## 16. CPU and size expectations, and how to measure them

| Cost | Estimate (16 players, ~1500 CSQC entities, 64 Hz) | Why |
|---|---|---|
| tees | < 1 us/frame | memcpy of bytes already produced |
| `CapturePOV` | 15-40 us/frame | per slot: ~60 engine stats + ~200 custom stats reads (`svvm_cmds.c:1729-1760`) |
| POV/ROSTER/OWNERS encode | 10-30 us/frame | memcmp of 16 x 1096 bytes, one pass over num_edicts |
| recorder entity pass | ~= one unculled spectator: mark all sendentities (no PVS, no trace) + customize QC per entity with a customize function + SendEntity QC for dirty entities | culling skipped is cheaper than trace culling; QC dominates. Expect 0.1-0.5 ms/frame |
| KEY | 1-5 ms spike every 5 s | full join: SendEntity for every CSQC entity, memset 775 KB, E5 DB alloc ~0.6 MB |
| writer | ~1 flush/s of 64-128 KiB | one syscall each |

Measurement: fixed `sv_random_seed`, `bot_number` 8/16/24,
`taskset` + `wait4` rusage, compare `sv_mvdemo 0` vs `1` vs `sv_autodemo_perclient 1`; `prvm_profile`
for QC customize/SendEntity cost; `mvdemo_status` for mean/max tick and max KEY time; file size per
minute. Report the KEY spike separately as max frame time.

Determinism caveat for A/B benchmarks: with recording on, extra QC runs (customize/SendEntity for R and
the KEY client, `MVDemo_RecorderJoin`), and `sv_sendentities_csqc_randomize_order` calls `rand()` in the
recorder's CSQC pass (`sv_ents_csqc.c:286`). QC `random()` draws from the same C RNG, so a
`sv_mvdemo 1` run diverges from the `sv_mvdemo 0` run with the same seed. Event-log hashes are therefore
comparable only within one arm. T1 (identity) is unaffected because it runs with `sv_mvdemo 0`.

---

## 17. Global-state hygiene

`SV_MVDemo_Frame` (and `MVD_WriteKeyframe`, which runs inside it) save on entry and restore on every exit:
`host_client`, `sv.writeentitiestoclient_msg`, `_clientnumber`, `_cliententitynumber`, `_client`,
`_recorder`. Reasons:
- `EntityFrame5_WriteFrame` reads/writes `host_client->stats/statsdeltabits` (`sv_ents5.c:519-545`),
  `Protocol_UpdateClientStats` writes `host_client` (`protocol.c:118-130`).
- `SV_PrepareEntityForSending` reads the stale `sv.writeentitiestoclient_cliententitynumber` for
  `RENDER_LOWPRECISION` (`sv_send.c:582`) at the start of the next frame; restoring keeps real clients'
  next-frame prepare identical to the no-recorder case.
- QC globals `self/other/time` are set by the existing call sites before each QC call
  (`sv_send.c:876-878`, `sv_ents_csqc.c:359-361`); `msg_entity` is QC-owned; nothing else to restore.
- `sv.writeentitiestoclient_recorder` must be false whenever a real client frame is built; it is set
  per call in 6.2, so a stale value cannot survive.
- `sv.writeentitiestoclient_pvs` is never written for pseudo clients (6.2): it is an owned heap buffer.
- `SV_MVDemo_CapturePOV` runs no QC and touches no `host_client`/`writeentitiestoclient_*` state.
  `SV_ComputeClientdata` does not call `SV_SetIdealPitch` (which uses `host_client`), see 8.1.
- A `Host_Error` longjmp skips the restore. `SV_MVDemo_Shutdown` repairs `host_client` and
  `sv.writeentitiestoclient_client/_recorder` (12.1) before freeing `rec`/`key`.
Debug builds (`#ifdef _DEBUG`) assert after `SV_MVDemo_Frame` that `host_client` and the four
`writeentitiestoclient_*` values equal the saved ones.

---

## 18. Edge cases

| Case | Behaviour |
|---|---|
| Human joins mid-match | `SV_ConnectClient` bumps generation; ROSTER CONNECT next tick; POV starts once `clientconnectcalled` (after `ClientConnect` in `SV_Spawn_f`, `sv_user.c:114`) with ENTRYFULL. |
| Player leaves | ROSTER DISCONNECT next tick; PRIV bytes queued earlier in the frame are emitted with the old generation; slot POV state invalidated. |
| Slot reused in the same frame (drop + connect) | `OnConnect` moves the old occupant's PRIV bytes to the slot's `orphan` buffer (no mid-frame record write); step 11 emits the orphan record (old gen) before the new gen's; ROSTER emits DISCONNECT(old) + CONNECT(new); first POV of new gen is ENTRYFULL. |
| Bots | full POV/ROSTER/PRIV (sprint/centerprint/stuffcmd/MSG_ONE captured before the netconnection check); `BOT` flag set. |
| No humans on the server | auto-start waits for `sv_mvdemo_minplayers` humans; an explicitly started recording forces `SV_PrepareEntitiesForSending` (section 6) and records normally. Once started, recording continues when humans leave (QC may `"stop"`). |
| Map change / `changelevel` | immediate stop in `SpawnServerBegin` before the VM shuts down; new file at `SpawnServerEnd` if `sv_mvdemo 1`. |
| Warmup / `ReadyRestart` | same map: recording continues (QC may `"stop"` + `"start"` at match start if it wants match-only files). |
| `mvdemo_start` mid-match | works: fresh `rec` sends everything (0xFFFFFF), KEY 0 at tick 0, QC sees R appear. QC `"start"` is activated at the top of the next `SV_SendClientMessages` (no half-teed QC messages). |
| Server paused | no ticks recorded while `sv.time` is unchanged; buffers keep accumulating and go out with the next tick. A stop requested while paused forces one final tick (same `time` as the previous). |
| maxclients 255 | slots u8; ROSTER count u16 (<= 510 with DISCONNECT+CONNECT pairs) and `CONT`; POV split with `CONT`; join spawn block split into several batches. |
| Huge reliable burst (> 64 KiB in one tick) | REL split at bounds into several records; > 256 KiB, an `SZ_GetSpace` overflow from a QC MSG_ONE-to-R write, or a single unsplittable segment > 65536: whole tick's REL dropped with warning (section 7). |
| Huge unreliable burst | 32 KiB in DGRAM, rest in UNREL records; > 1 MiB: dropped with warning. |
| PRIV > 65472 bytes for one slot in one tick | channel 2 (LOST) record. |
| Entities do not fit 64 KiB | stay pending, next tick (base) / next part (KEY, up to 64 parts). |
| QC removes R | stop with error at the next frame; trailer written. |
| Disk full / short write | immediate stop, file left unterminated (prescan-able), error printed. |
| Crash (`Sys_Error`, kill -9) | loses the unflushed buffer: ~1 s, or one tick group if larger; file unterminated; readers prescan. |
| `Host_Error` | `SV_Shutdown` hook stops without QC, trailer written, `mvd` fully reset even if the error longjmp'ed out of `SV_MVDemo_Frame` (12.1). A dedicated server then exits (`host.c:128-129`); this is why omniscient mode is opt-in by QC (3.1). |
| File reaches `sv_mvdemo_maxsize` | deferred stop with trailer; no automatic continuation file. |
| `sv_mvdemo` toggled while recording | no effect until the next map (stop needs `mvdemo_stop`). |
| `sv_autodemo_perclient` also on | independent; per-client demos never contain multiview records. |
| edicts grow (`PRVM_MEM_IncreaseEdicts`) | client_t arrays are `MAX_EDICTS` sized; `rec` csqcentitysendflags of new edicts start 0 like real clients and get flags via fan-out. |
| effective omniscient 0 (`sv_mvdemo_omniscient 0`, or -1 without the QC opt-in) | drawonlytoclient/nodrawtoclient/viewmodelforclient entities are not sent for R, so the file lacks private HUD entities; customize functions are still called with `other = R`. |
| Real client rate-limited (`NetConn_CanSend` false) | `dmg_take` stays uncleared across frames; CapturePOV counts only increases (8.2), so damage is not double-counted. |
| Weapon model precached by the client loop after CapturePOV | silent lookup never caches index 0; corrected the next frame (8.1). |
| Downloads of the open file via `demos/mv//x.dem` or after a `sv_mvdemo_dir` change | refused: basename + latched dir comparison (15). |
| Very long map name / matchid / dir | path budget 120 bytes, truncation, else refuse (13.2). |
| Threaded server | `SV_MVDemo_Frame` on the server thread; console commands take the server mutex. |

---

## 19. Tests

Harness: deterministic seeds, bots.
A small Python reader `tools/mvdemo_dump.py` (in this engine tree)
implementing 00-format is part of the deliverable (also used by the client section).

| # | Test | Pass criterion |
|---|---|---|
| T1 | `sv_mvdemo 0`, 16 bots, 3 min, `sv_autodemo_perclient 1` with 2 real clients, patched vs unpatched engine | per-client demo files byte-identical |
| T2 | `SV_WriteClientdataToMessage` refactor unit check: dump datagrams for 1000 frames before/after | identical |
| T3 | `mvdemo_dump.py --check` structural validation of a 5 min recording | HDR first; record limits; per-tick order of 00 6.3; `svc_time` non-decreasing; POV/ROSTER/KEY `time` equals the tick's DGRAM time; IDX offsets point at KEY part 0 with matching tick/time; FOOTER valid |
| T4 | Unpatched engine plays the file (`playdemo`, `timedemo`) | reaches signon 4, no `Host_Error`, ends at `svc_disconnect` |
| T5 | Bots only, `maxplayers 255`, 200 bots | POV `CONT` chains, no record over limits, CPU numbers logged |
| T6 | Churn: `bot_number` changes every 10 s, `kick`, human connect/disconnect, slot reuse within one frame (`kick` + `spawnclient` in one QC frame via test mod) | generations increase; first entry per gen ENTRYFULL; PRIV of a departed gen never tagged with the new gen |
| T7 | KEY equivalence: for each keyframe k, state after linear playback to tick(k) vs after seek to KEY k (patched client, debug dump of `cl.entities` E5 states, CSQC entity list + key fields, `cl.mvstats`) | equal except one-shot effects |
| T8 | kill -9 during recording; truncate copies at 1000 random offsets | reader never crashes; prescan index = keyframes whose LAST part survived; stock playback stops cleanly at EOF |
| T9 | Overflow mod: 100 KB MSG_BROADCAST and 100 KB `sprint` to one player in one frame; MSG_ALL burst > 64 KiB | UNREL records, PRIV LOST, REL split; stream still parses |
| T10 | Map change during recording | first file has FOOTER; second file starts at the new map |
| T11 | QC `mvdemo_command("stop")` at `MatchEnd`, with `sv_mvdemo_framedivisor 1` and `3`, and once while paused; also `mvdemo_command("stop", "5")` | returns path; file closed at the end of the frame where the stop is due; final tick contains the MatchEnd frame's `bprint`s even on divisor-skipped/paused frames; delayed stop contains ~5 s of intermission |
| T12 | Downloads with `sv_allowdownloads 0`, `sv_allowdownloads_mvdemo 1` | `demos/mv/x.dem` ok; `demos/mv/sub/x.dem`, `demos/mv/x.cfg`, `demos/other.dem`, `../x.dem`, `dlcache/..`, the file being recorded (also as `demos/mv//<name>`, `DEMOS/MV/<name>`, and with `sv_allowdownloads 1`, and after changing `sv_mvdemo_dir` mid-recording): rejected; csprogs still ok; with `sv_allowdownloads_mvdemo 0` old behaviour |
| T13 | QC `remove(mvdemo_recorder())` | recording stops, file valid |
| T14 | `Host_Error` during recording (`prvm_` error injected by test mod), once from normal physics and once from inside a SendEntity called with `to == R` and inside `MVDemo_RecorderJoin` during a KEY (listen server, so the process survives) | file has FOOTER; afterwards `map` + `mvdemo_start` works (no stale `in_frame`); `host_client` not dangling (ASan) |
| T15 | Write to a full tmpfs | stops with error, server keeps running |
| T16 | `pause` for 10 s | no ticks in that interval |
| T17 | `sv_mvdemo_framedivisor 2` | `tick_interval` doubled, DAMAGE accumulated, SNAP not lost |
| T18 | `sv_mvdemo_omniscient 0` with stock Xonotic QC | no QC asserts; drawonlytoclient entities absent |
| T19 | Debug-build global hygiene asserts over a 10 min match with churn | no assert |
| T20 | Fan-out: an entity sets `SendFlags` once while no human is connected | recorder sends the update in that tick |
| T21 | CPU benchmark (16 section) | report mean/max frame time, max KEY time, MB/min for 8/16/24 bots |
| T22 | `svs.threaded` server with `mvdemo_start/stop` from console | no races (run under TSan once) |
| T23 | Leak check: record 30 min, sample `memstats` / `sv_mempool` size every minute | flat (guards the PVS-buffer leak class, 6.2) |
| T24 | Rate-limited human (`rate 2500`, 64 Hz server) taking damage every second | sum of recorded DAMAGE `dmg_take` equals the sum of `svc_damage` values the client's own per-client demo received |
| T25 | QC `mvdemo_command("start")` issued in the middle of a QC function that is writing a multi-call `MSG_ONE` message to a player | first PRIV of that player parses cleanly (start activated at next frame top) |
| T26 | Auto mode: stock Xonotic QC (no `MVDemo_RecorderJoin`) with `sv_mvdemo 1` on a dedicated server, 10 min with humans | HDR OMNISCIENT bit clear, server never exits; with the QC opt-in present the bit is set |
| T27 | `sv_mvdemo 1`, `sv_mvdemo_minplayers 1`, empty server for 10 min, then one human joins | no file during idle; recording starts within one frame of the human's `begin` |
| T28 | Weapon model first precached at runtime by a real client's weapon switch | that player's POV `STAT_WEAPON` becomes non-zero within one tick |
| T29 | MSG_ONE-to-R overflow: test QC writes 300 KiB to R in one frame | REL dropped with warning, no stale-bounds crash, stream parses |
| T30 | Tee modes (test QC): to a human H and a bot B, write one MSG_ONE temp entity, one `sprint` and one `stuffcmd` each under `sv_mvdemo_tee` 0, 1 and 2 | mode 0: H's per-client demo has all three, H's PRIV has all three, B's PRIV has sprint+stuffcmd but **not** the MSG_ONE (that is in the base REL, once); mode 1: live as mode 0, no PRIV; mode 2: H's per-client demo has none of them, H's and B's PRIV have all three, base REL has no bot MSG_ONE; `sv_mvdemo_tee` reads 0 again in the next frame |
| T31 | QC globals | `sv_mvdemo_recorder` is R from the first `MVDemo_RecorderJoin` call and world right after the file is closed (QC polls it in `StartFrame`); `sv_mvdemo_keyframe` is 1 only inside KEY SendEntity calls (test QC counts calls per value); progs without the globals record normally |

---

## 20. Cross-section dependencies (other sections must agree)

| ID | Dependency | Owner |
|---|---|---|
| D1 | R is always > maxclients; `player_localnum = R-1`, `player_localentnum = R`; there is no 128 cap (DP protocols use `svc_setview`). CSQC must tolerate `player_localnum >= maxclients` (no array indexing by it) and must never change it; POV switching uses `View_POVEntnum()` only. | QC client |
| D2 | QC must handle `to == R` / `other == R` in every viewer-dependent function, notably `ClientData_Send` (`assert(to == this.owner)`, `CS(to)`; `QC: server/client.qc:128-175`), which the engine calls for R in omniscient mode because `drawonlytoclient` is ignored, and the notification entities (`Notification_ShouldSend` returns false for non-real clients and the recipient is not in the payload, `QC: common/notifications/all.qc:62/1449`). Customize functions must never *write* through `other`/`CS(other)` when it is R (writing to world is fatal and kills a dedicated server). QC opts into omniscient mode (auto, `sv_mvdemo_omniscient -1`) only by defining `MVDemo_RecorderJoin` once this audit is complete. | QC server |
| D3 | KEYs do not re-embed csprogs. The client must keep the csprogs blob from the file start (today `cls.caughtcsprogsdata` is consumed at `csprogs.c:1005-1011`) and reuse it on every seek. | engine client |
| D4 | Seek resets with `cls.signon = 0` and must cope with the reader pause at `cls.signon == 1 && cl.loadcsqc` (`cl_demo.c:251`). | engine client |
| D5 | Base records may carry `svc_clientdata`/E5 stats for R; in multiview mode the client overwrites `cl.stats` from `cl.mvstats[pov]` every frame. | engine client |
| D6 | PRIV `svc_setview`/`svc_setangle` never change the playback view (02 9.4/10.3: setview only updates that slot's `viewent`); PRIV `svc_stufftext` is never `Cbuf`-executed: it is allowlist-checked by the engine and then handed only to `CSQC_Parse_StuffCmd`, which applies 04's allowlist (02 10.2, 04 section 15). The base stream contains exactly one `svc_setview` (R) per join stream, and so does every KEY. | engine client / QC client |
| D7 | OWNERS kinds 0-3 must be applied to legacy E5 entities per watched POV (e.g. Xonotic muzzle flash `viewmodelforclient`, `QC: server/weapons/weaponsystem.qc:676`); CSQC must get a way to query it or the engine must filter E5 rendering itself. New record type 0x07 is an addition to the approved list. | engine client |
| D8 | Resolved: in tee mode 0 a MSG_ONE to a bot is **not** copied to PRIV (it already reaches the base REL stream through the live `sv.reliable_datagram` fallback, 7.4). Bot-private copies are made by QC with tee mode 2 (no live write). Readers need no de-duplication. | engine client / QC (agreed with 03 D3) |
| D9 | Chat and other `sprint`s are captured per recipient slot (N copies). QC must not additionally `sprint` the same text to R, or the client shows it twice. | QC server |
| D10 | Optional QC `MVDemo_RecorderJoin(entity recorder, float iskeyframe)` for R's join state. 03 section 10 decides what it replays: ambient sounds, item timers, `cl_gentle`, `GlobalStats_update(R)` (global HUD stats incl. `MOVEVARS_TICRATE/TIMESCALE`); it deliberately does **not** replay prediction/menu stuffcmds, because base-stream stufftext is executed by every playback client. Per-player movevars (`Physics_UpdateStats`) are not filled for R. | QC server (03 D13) |
| D11 | All calls guarded by `checkextension("DP_SV_MVDEMO")`. QC provides the matchid with `mvdemo_command("setmatchid", matchid)` right after `QC: server/world.qc:958` (inside worldspawn, before `SV_SpawnServer` ends), and calls `mvdemo_command("stop", "")` (or `"stop", "<seconds>"` to keep the intermission) in the `MatchEnd` hook (after `Kill_Notification` at `QC: server/world.qc:1444`); the returned path is what the announcement/`mvdemo_download` alias uses. With a delayed stop the file is still open (and download-refused) until the delay passes; the announcement must account for that. QC `"start"` returns the reserved path, but the file only exists from the next frame. `mvdemo_list` can be implemented in QC with `search_begin(sv_mvdemo_dir + "/*.dem")`. | QC server |
| D12 | Downloaded files keep the dlcache rename (`cl_parse.c:1425-1435`, name built at `:1431`) unless the client section changes it for `demos/mv/`. | engine client |
| D13 | `cl.playerentity` stays 0 in recorder demos; patched client should guard `cl_collision.c:310/534/785` (`cl.scores[cl.playerentity-1]`). Stock engines read one whole `scoreboard_t` (~1.5 KB) before the allocation: UB, no crash in practice, ASan-visible. | engine client |
| D15 | Xonotic CSQC on stock engines sees an observer whose view entity R is never networked; it should detect this (`player_localentnum > maxclients`), fall back to `CSQC_Demo_Camera` freecam, and ignore owner-tagged private superset entities (it cannot know the POV). Only `csqc_usedemoprogs 1` (default) is supported. | QC client |
| D16 | PRIV records may come in pairs per slot within one tick (old generation first, 00 5.4); ROSTER and OWNERS may be `CONT`-chained and ROSTER `count` is u16. FULL ROSTER STATE with a changed generation means DISCONNECT+CONNECT. | engine client |
| D17 | Consecutive ticks may carry equal `time` (final tick of a stop during pause). | engine client |
| D18 | QC learns R through the global `sv_mvdemo_recorder` (3.6), not by polling `#644`; it tells KEY passes from base passes by `sv_mvdemo_keyframe`; it controls PRIV copies with `sv_mvdemo_tee` (9.0). Extension strings `DP_SV_MVDEMO` + `DP_SV_MVDEMO_TEE`. | QC server (03 section 1) |
| D19 | `mvdemo_command("lastsize")` returns KiB rounded up; the announce carries KiB (`cl_cmd mvdemo_announce <path> <kib> <url\|->`, 04 section 17.1), 0 = unknown. | QC server / QC client |
| D18 | (D14 intentionally unused.) | - |
