# 03: QC server audit of viewer-dependent networking for multiview demos

> **Change 2026-12-18:** the in-game download of match demos was removed: `sv_allowdownloads_mvdemo`, the client's dlcache handling of match demos, `cmd mvdemo_list`, `cl_cmd mvdemo_announce`, `mvdemo_download` and `cl_mvdemo_autodownload`. Server operators host `sv_mvdemo_dir` by HTTP themselves; with `sv_mvdemo_url` set, the server prints the download URL to the players at match end (`sv_mvdemo_announce`). The engine still refuses a download of a recording in progress (`.part`, the file being recorded, Win32 alias names, anything under `sv_mvdemo_partdir`) when `sv_allowdownloads 1`; recordings in progress are written to `sv_mvdemo_partdir` (default `demos/mv-recording`), which must not be served, and moved into `sv_mvdemo_dir` when they stop (01 section 13.2). Text below about the removed parts describes the earlier design.


Status: implementation spec. No code has been written yet.
Game tree: xonotic-data `qcsrc` (base `53322d0f0c`).
Engine tree: darkplaces (`d93f9c42`).
All `file:line` references below were checked against these trees. Paths are relative to `qcsrc/` unless they start with an engine file name.

This section covers the QuakeC (QC) side of the approved architecture:
- the omniscient recorder pseudo-client R;
- the superset rule for viewer-dependent sends;
- slot-tagged PRIV records;
- KEY shadow keyframes.

It lists every place where Xonotic server QC sends different bytes depending on the receiving client. For each place it says what R must receive and how the client reads it without changing live play.

### Reconciliation with 01 (engine recorder) and 04 (client QC), verification pass

The first draft of this section and the first drafts of 01 and 04 disagreed in several places. This section is the owner of the QC server side and of the MV wire extensions inside CSQC messages. Decisions after verification:

| Topic | 01 / 04 draft said | Decision here (other sections must follow, see section 16) |
|---|---|---|
| How QC learns R | 01: builtin `#644 mvdemo_recorder()` | Keep 01's builtins **and** add three engine-maintained globals (`sv_mvdemo_recorder`, `sv_mvdemo_keyframe`, `sv_mvdemo_tee`, section 1.1). The globals are required: QC cannot otherwise tell a KEY pass from a base pass (both have `to == R`, 01 section 11.2), and without a tee control a bot-targeted MSG_ONE from QC is broadcast live (see D3). |
| Stop / last file / match id | 03 draft: `localcmd mvdemo_stop`, cvar `sv_mvdemo_lastfile` | Use 01's `mvdemo_command("stop" / "lastfile" / "setmatchid")` (`#645`). The cvar is dropped. |
| Join callback | 03 draft: `SV_MVDemo_RecorderJoin(float)` | 01's name and signature: `void MVDemo_RecorderJoin(entity recorder, float iskeyframe)`. |
| MV payload marking | 04 draft: new `REGISTER_NET_LINKED(<ID>_MV)` ids | **Prefix byte 0** (section 2.3). New linked ids change the `LinkedEntities` hash and renumber every existing id (`lib/net.qh:116-121`), so every CSQC entity header on the live wire would change. That breaks the "byte-identical with `sv_mvdemo 0`" rule. |
| ClientData to R | 04 draft: none | Sent, owner-tagged (5.3). 04 must add the reader. |
| Notification `MSG_CHOICE` | 03 draft: per-recipient copies to R | 04's approach: one R-only copy with the original broadcast (5.9). Client filter semantics are owned by 04 (13.6). |
| Waypoints | 04 draft: client-side re-evaluation, hooks unmirrored | Per-slot server masks (5.11). They are exact for all 13 visibility variants. |
| MatchEnd announce | 03 draft: `set _mvdemo_file` + alias + sprint | 04's `cl_cmd mvdemo_announce <path> <bytes> <url\|->` (section 12). |
| PRIV stuffcmd | 03 draft: never executed | Never Cbuf-executed raw. 04 may apply allowlisted lines through `CSQC_Parse_StuffCmd` (04 section 15). |
| Identifier prefix (05 reconciliation) | 03 draft: `mv_*`, `MV_Slot` | QC identifiers use `mvd_*` / `MVD_*` (04 §21 "All"): `mv_*` is the map vote's prefix. Locals inside one function are exempt. Macro/const names `NET_MV_PREFIX`, `NET_MV_TE_PREFIX`, `WriteHeader_MV*`, `MVDEMO_*`, `IS_RECORDER` are kept. |
| Client per-slot stores (05) | 04 draft: separate arrays `mvd_inventory[]`, `mvd_wepstore[]`, ... | One store: `MVD_Slot(entnum)` entities of section 3, owned and reset by 04 (`MVD_SlotReset` on a generation change in `cl_demo_mvslots`, `Multiview_ApplyPOV` from `MVD_OnPOVChange`). |
| Announce size (05) | 03 draft: bytes | KiB, rounded up, from `mvdemo_command("lastsize")` which returns KiB (01 3.5); 0 = unknown. |
| tee modes / globals (05) | 01 draft: no globals, bot MSG_ONE teed | 01 sections 3.6 and 9.0 now implement exactly 1.1 below, including `DP_SV_MVDEMO_TEE`. |

---

## 0. Conventions and priorities

| Tag | Meaning |
|---|---|
| **P0** | Needed for a correct POV HUD and view, for a correct base stream, or to avoid a QC runtime fault or a desynced parse when `to == R`. |
| **P1** | Visible quality: something is missing or wrong in some modes or for bots. Ship in the same MR if possible. |
| **P2** | Ignore for now. Document only: either R gets the neutral observer variant, or R gets nothing. |

Other terms used throughout:
- **R** is the recorder edict (`sv_mvdemo_recorder`, see section 1).
- **POV** is the slot currently selected on the playback client. **pov** is its entnum (slot+1).
- **MV block** is the extra bytes written only when `to == R`. Section 2.3 gives the wire rule.
- **Owner entnum** is always the *player's* edict number (1..maxclients, at most 255). It is written as `u8` where the value is guaranteed to be a client, and as `u16` where it could be any edict.
- **Class A/B/C/J** classify MSG_ONE sites (section 8).

---

## 1. Engine to QC contract: extension `DP_SV_MVDEMO`

QC learns about R through **engine-maintained globals** on the hot path. It also uses 01's builtins `#644 mvdemo_recorder()` and `#645 mvdemo_command()` (01 section 3.5) for control (start, stop, last file, match id).
- The globals cost nothing per call. `IS_RECORDER()` runs inside every SendEntity and customize function for every live client, so this matters.
- They are always coherent, even when `mvdemo_start` / `mvdemo_stop` run in the middle of a frame.
- `sv_mvdemo_keyframe` and `sv_mvdemo_tee` cannot be expressed as cheap builtin calls at all.

Facts about R from 01 section 5.1 that QC relies on: R is allocated with `PRVM_ED_Alloc`, so `etof(R) > maxclients` always. `clienttype(R) == CLIENTTYPE_NOTACLIENT`. As a consequence **`IS_FAKE_CLIENT(R)` is true** (`server/utils.qh:16`). No code reached with `to == R` may treat `IS_FAKE_CLIENT` as "bot". The engine `PRVM_ED_Free`s R when a recording stops, so QC never stores R anywhere but the global.

### 1.1 dpextensions entry

Add the following text verbatim to engine `dpdefs/dpextensions.qc`. Xonotic copies it into `qcsrc/dpdefs/upstream/dpextensions.qc`, which is only included for SVQC (`lib/_all.inc:55`).

```c
//DP_SV_MVDEMO
//idea: multiview server demos (one omniscient recording per match)
//darkplaces implementation: (see doc/mvdemo)
//globals (all optional; the engine looks them up by name and ignores them if absent):
entity sv_mvdemo_recorder;
// set by the engine. While a multiview demo is being recorded it is the recorder
// pseudo-client edict R; otherwise world. QC must treat the global as read-only. QC must
// never remove(), setmodel(), setSendEntity() or link R into the world. QC may write
// plain fields on R: the STAT fields (GlobalStats_update, section 10.1), and origin/angles
// by plain assignment for the freecam start position. R is not a client:
// clienttype(R) == CLIENTTYPE_NOTACLIENT, IS_CLIENT(R) is false and R._cs/_ps are NULL.
// SendEntity and customizeentityforclient run with other/to == R for every networked
// entity. The engine does not apply PVS culling or trace culling for R, and, while the
// effective omniscient mode is on (sv_mvdemo_omniscient 1, or -1 with this QC defining
// MVDemo_RecorderJoin and this global), no drawonlytoclient, nodrawtoclient or
// viewmodelforclient rejection either. It still calls
// customizeentityforclient and honours a FALSE return.
float sv_mvdemo_keyframe;
// set by the engine. TRUE only while it builds a KEY (shadow keyframe) stream for R.
// SendEntity and customize calls with to == R must then act as they would for a freshly
// connected viewer: any per-viewer delta base counts as empty, and per-viewer server
// state must not change.
float sv_mvdemo_tee;
// set by QC; the engine resets it to 0 at the start of every server frame. It controls
// how MSG_ONE writes, sprint, centerprint, stuffcmd, svc_setview and svc_setangle
// aimed at a client are copied into slot-tagged PRIV records:
//   0 MVDEMO_TEE_DEFAULT  the live write happens; if the target is a real client, a PRIV
//                         copy is recorded for its slot. If the target is a bot, the
//                         sprint, centerprint or stuffcmd is recorded as PRIV only; bot
//                         MSG_ONE keeps today's reliable_datagram fallback, which the
//                         base stream already captures.
//   1 MVDEMO_TEE_NONE     the live write happens; no PRIV copy (QC writes its own copy to R).
//   2 MVDEMO_TEE_PRIVONLY nothing is sent live. The write goes only into a PRIV record for
//                         the slot of msg_entity (MSG_ONE) or of the builtin's client
//                         argument. Valid for bots and for real clients.
// MSG_ONE with msg_entity == sv_mvdemo_recorder always goes to R's own stream: the base
// stream, or the KEY stream while sv_mvdemo_keyframe is set. It is never PRIV, whatever
// sv_mvdemo_tee says.
//builtins (01 section 3.5, unchanged):
entity mvdemo_recorder() = #644;
string mvdemo_command(string cmd, string arg) = #645;
// cmds used by QC: "setmatchid", "stop" (deferred; returns the path being closed),
// "status", "lastfile", "lastsize" (NEW, requested from 01: byte size of the last
// closed file as a decimal string, "" if unknown).
//callback (optional QC function, looked up by name, 01 section 3.5):
void MVDemo_RecorderJoin(entity recorder, float iskeyframe);
// called with sv_mvdemo_recorder already set, at tick 0 before R's first entity frame
// (iskeyframe = FALSE), and inside every KEY capture with sv_mvdemo_keyframe = TRUE and
// iskeyframe = TRUE. MSG_ONE writes to R made during the call land in the base stream or
// the KEY stream respectively.
```

Engine-side requirements that follow from this contract (the engine sections must agree):
1. `PRVM_ED_FindGlobalOffset` returns -1 when a global is missing (`prvm_edict.c:143-149`). The globals are declared in `prvm_offsets.h` and guarded with `>= 0` (01 section 3.6). If `sv_mvdemo_recorder` is missing (QC without this support), auto mode resolves to omniscient 0 (01 section 3.1).
2. `WriteDest` (`svvm_cmds.c:1456`) must test `msg_entity == R` **before** the `entnum < 1 || entnum > svs.maxclients` check at `:1471`. Today a non-client target falls back to `&sv.reliable_datagram`, which broadcasts to every live client. 01 section 9.1 already does this.
3. `customizeentityforclient` runs before the rejection checks (`sv_send.c:874-882` vs `:884-912`). The R path must keep that call and only skip the checks. 01 section 6.3 already does this.
4. Set `sv_mvdemo_recorder` before `MVDemo_RecorderJoin(R, 0)` and before the first SendEntity call for R. Clear it to world **after** the last one, in `MVD_StopNow` step 5 (01 section 12.3), after the file was closed in step 4. QC uses "global cleared" as its "file closed" signal (section 12).
5. `sv_mvdemo_keyframe` is 1 exactly between `mvd.inkey = true` and `mvd.inkey = false` in `MVD_WriteKeyframe` (01 section 11.2), and 0 otherwise.
6. `sv_mvdemo_tee` is read by the `WriteDest`/`sprint`/`centerprint`/`stuffcmd` tees (01 sections 9.1-9.3) and reset to 0 by the engine at the start of `SV_Physics` every frame. Mode 2 must suppress the live write **and** the bot `sv.reliable_datagram` fallback.

### 1.2 QC-side declarations and helpers (`common/mvdemo.qh`, new file)

```c
#pragma once
// Shared by SVQC and CSQC.
const int NET_MV_PREFIX = 0;      // never a valid LinkedEntities id: m_id = 1 + i (lib/net.qh:118-121)
const int NET_MV_TE_PREFIX = 255; // never a valid TempEntities id: m_id = 80 + i, at most 175 entries (lib/net.qh:77-86)
const int MVDEMO_QC_VERSION = 1;  // sent once in the _ENT_CLIENT_INIT MV block

#ifdef SVQC
const float MVDEMO_TEE_DEFAULT  = 0;
const float MVDEMO_TEE_NONE     = 1;
const float MVDEMO_TEE_PRIVONLY = 2;

#define MVDEMO_RECORDING     (sv_mvdemo_recorder != NULL)
#define IS_RECORDER(v)       (sv_mvdemo_recorder && (v) == sv_mvdemo_recorder)
#define MVDEMO_KEYFRAME      (sv_mvdemo_keyframe != 0)
#define MVDEMO_CAN_COPY      (MVDEMO_RECORDING && mvdemo_have_tee)   // class A copies to R (section 8)

// Use instead of WriteHeader(MSG_ENTITY, id) in every SendEntity that writes an MV block.
#define WriteHeader_MV(viewer, id) MACRO_BEGIN \
	if (IS_RECORDER(viewer)) WriteByte(MSG_ENTITY, NET_MV_PREFIX); \
	WriteHeader(MSG_ENTITY, id); \
MACRO_END

// Temp-entity variant for copies to R that must be hidden in one POV (section 8, Send_Effect
// with `ignore`). Wire: [SVC_TEMPENTITY][u8 255][u16 hide_entnum][u8 id][guard if !NDEBUG][body].
#define WriteHeader_MVTE(chan, hide_entnum, id) MACRO_BEGIN \
	WriteByte(chan, SVC_TEMPENTITY); \
	WriteByte(chan, NET_MV_TE_PREFIX); \
	WriteShort(chan, (hide_entnum)); \
	WriteByte(chan, NET_##id.m_id); \
	bool _net_valid = false; net_guard_marker(chan, _net_valid); \
MACRO_END

// Run `statement` once more with msg_entity = R (MSG_ONE then lands in R's stream).
#define MVDEMO_TO_RECORDER(statement) MACRO_BEGIN \
	if (MVDEMO_RECORDING) { \
		entity _mv_prev = msg_entity; \
		msg_entity = sv_mvdemo_recorder; \
		LAMBDA(statement) \
		msg_entity = _mv_prev; \
	} \
MACRO_END

// Wrap a loop that sends the same bytes to every real client: no PRIV copies.
#define MVDEMO_NOTEE(statement) MACRO_BEGIN \
	float _mv_tee = sv_mvdemo_tee; \
	if (MVDEMO_RECORDING && mvdemo_have_tee) sv_mvdemo_tee = MVDEMO_TEE_NONE; \
	LAMBDA(statement) \
	sv_mvdemo_tee = _mv_tee; \
MACRO_END

// Record `statement` (MSG_ONE to msg_entity = target) as a PRIV record only; nothing goes live.
#define MVDEMO_PRIVONLY(target, statement) MACRO_BEGIN \
	if (MVDEMO_RECORDING && mvdemo_have_tee) { \
		entity _mv_prev = msg_entity; float _mv_tee = sv_mvdemo_tee; \
		msg_entity = (target); sv_mvdemo_tee = MVDEMO_TEE_PRIVONLY; \
		LAMBDA(statement) \
		sv_mvdemo_tee = _mv_tee; msg_entity = _mv_prev; \
	} \
MACRO_END
#endif
```

`IS_RECORDER` is a single global load and compare. When nothing is being recorded, `sv_mvdemo_recorder` is world, so every branch below is skipped. That is the basis of the byte-identity guarantee in section 13.

Macro rules:
- The `statement` of `MVDEMO_TO_RECORDER`, `MVDEMO_NOTEE` and `MVDEMO_PRIVONLY` must not `return`, `break` out of the macro or `continue` an enclosing loop. A non-local exit skips the restore, which leaves `msg_entity` wrong or the tee mode set for the rest of the frame. The engine reset only happens at the next frame. `continue` inside a `FOREACH_CLIENT` that is itself the statement is fine.
- Temporaries used by helpers (for example the waypoint mask scratch in 5.11) are **globals**, not local arrays.
- `MVDEMO_NOTEE` and `MVDEMO_PRIVONLY` are only correct on an engine that implements `sv_mvdemo_tee` (D3). `common/mvdemo.qh` (SVQC part) declares `bool mvdemo_have_ext, mvdemo_have_tee;`. They are set in `spawnfunc(worldspawn)` (`mvdemo_have_tee = mvdemo_have_ext && checkextension("DP_SV_MVDEMO_TEE");`), right after `matchid` is set (`server/world.qc:958`). Both macros additionally require `mvdemo_have_tee`. Without it, `MVDEMO_PRIVONLY` does nothing. Running it there would broadcast a bot-targeted MSG_ONE live through the `sv.reliable_datagram` fallback (`svvm_cmds.c:1481-1485`): every human would play the bot's `wframe` animation on their own viewmodel. Without it, `MVDEMO_NOTEE` does not suppress tees, so class A sites skip their `MVDEMO_TO_RECORDER` copy to avoid duplicates. Expose this as `#define MVDEMO_CAN_COPY (MVDEMO_RECORDING && mvdemo_have_tee)` and use it in every class A site.

Runtime sanity check in `server/mvdemo.qc`, `MVDemo_Frame()` (section 12): if `MVDEMO_RECORDING && (IS_CLIENT(sv_mvdemo_recorder) || wasfreed(sv_mvdemo_recorder) || etof(sv_mvdemo_recorder) <= maxclients)`, call `LOG_SEVERE` once.

---

## 2. Rules every change must follow

### 2.1 The superset rule
For every viewer-dependent decision:
- **Visibility.** customize or SendEntity returns TRUE for R whenever *any* player slot could get the entity. The exceptions are listed under "hide from R".
- **Content.** R gets the variant a neutral third-person observer would see. In practice this means a non-local, non-teammate observer who is allowed to see private info.
- **Recipient info.** Whatever information the server used to pick the recipient is written into the payload (MV block): owner entnum, broadcast type, team, or per-slot mask. The playback client then applies the same filter for the selected POV.

### 2.2 The R path is pure
SendEntity and customize code that runs for R runs **after** every live client has been written this frame. `SV_MVDemo_Frame` is called inside `SV_SendClientMessages`, after the real-client loop and before `SV_CleanupEnts` (01 section 6). In a frame with a KEY it runs a **second** time for the same entities (`MVD_WriteKeyframe`, 01 section 11.2). It must not change state that live clients, or the next base pass, will read:
- Never clear one-shot flags: entcs and wepent `m_forceupdate` (`common/ent_cs.qc:230-231`, `common/wepent.qc:102-103`). For R, OR them in and leave them set. (wepent's flag is never set today, `common/wepent.qh:23`; the guard is for symmetry.) R does not reliably see entcs's forced origin bit (`common/ent_cs.qc:41`), because the first live client consumes it earlier in the frame. That is harmless: R sends origin whenever it changes.
- Never write `to.*` per-viewer bookkeeping, such as `to.ignore_list_send_time` (`server/client.qc:165`).
- Per-viewer delta stores used by Inventory and StatusEffects get a **separate** recorder store. The live `to.*_store` is never used for R. Under `MVDEMO_KEYFRAME` the delta base is empty and nothing is committed. Every recorder store is tagged with the recording session (5.5), so a second recording on the same map starts from an empty base.
- Every R-only "last sent" state (waypoint `mvd_wp_*_sent`, 5.11) is committed only when `!MVDEMO_KEYFRAME`.
- `ClientInit_SendEntity` for R must not move `W_PROP_reloader.nextthink` (5.2). Otherwise a KEY every 5 s starves the periodic `W_PROP_reload(MSG_ALL)` that live clients receive (`common/weapons/all.qh:112`, `:123-126`, `w_prop_interval` = 5).
- `CSQCModel_Send` writes `csqcmodel_originupdatetime = time` (`lib/csqcmodel/sv_model.qc:65-68`). That stamp drives the forced origin resend (`:80-90`) for the player's own client. For R, skip the write: `if (isplayer && (sf & CSQCMODEL_PROPERTY_ORIGIN) && !IS_RECORDER(to))`. This is P1 and the only server change in CSQCModel.
- `SendFlags |= x` from R's customize is allowed only where noted (waypoint masks, 5.11). It changes live traffic only while recording.
- Customize functions that mutate the entity for the viewer (`ball_customize`, `buffs_BuffModel_Customize`, `nade_customize`, `Portal_Customize`, `LOD_customize`) leave the entity in R's variant at the end of the frame. That is the same as today with one more client. Each live client's customize call sets the fields again before that client's state is built, and `UncustomizeEntitiesRun` (`server/main.qc:343`) restores LOD entities. No action is needed.

### 2.3 Wire rule for MV blocks
```
[u8 NET_MV_PREFIX = 0x00][u8 linked-entity id][4-byte guard marker if !NDEBUG][MV block][original payload]
```
- The prefix comes before `WriteHeader`, so the guard marker stays right after the id, as before.
- The MV block always comes right after the header, before the original payload.
- The original payload is byte-for-byte what the code writes today for the neutral variant.
- Live clients never get a prefixed message, because `IS_RECORDER(to)` is false for them.

Client reader change, in one place: `client/main.qc:878` `CSQC_Ent_Update`, right after `int t = ReadByte();` at `:881` and before the `DP_CSQC_ENTITY_REMOVE_IS_B0RKED` block at `:896`:
```c
net_mv = false;
if (t == NET_MV_PREFIX) { net_mv = true; mvd_stream = true; t = ReadByte(); }
```
New CSQC globals: `bool net_mv;` (valid only during one `CSQC_Ent_Update`) and `bool mvd_stream;` (sticky: the stream came from a recorder).
- `enttype` keeps the real type id.
- Readers branch on `net_mv`.
- **Reset `net_mv = false` again right after the `FOREACH(LinkedEntities, …)` dispatch** (before `time = savetime;`). Otherwise a stale `true` leaks into temp-entity readers that share code with linked readers. `ReadWepent` serves both `ENT_CLIENT_WEPENT` and the temp `CLIENT_WEPENT` (`common/wepent.qc:192-200`), and would read a phantom owner byte.
- When `!isdemo()`, a prefixed message is a bug. In developer builds call `LOG_FATAL("MV prefix in live stream")`; this check doubles as a test.

Temp-entity variant, used only for the hidden-in-one-POV copies of section 8. In `CSQC_Parse_TempEntity` (`client/main.qc:1010`), right after `int nTEID = ReadByte();` at `:1013`:
```c
net_mv_te_hide = 0;
if (nTEID == NET_MV_TE_PREFIX) { mvd_stream = true; net_mv_te_hide = ReadShort(); nTEID = ReadByte(); }
```
`net_effect`'s handler (`common/effects/all.qc:12`) reads the whole message as today. It then skips the spawn if `net_mv_te_hide && net_mv_te_hide == View_POVEntnum()`. The engine hands every `svc_temp_entity` to CSQC first, so the unknown value 255 never reaches the engine's TE parser while csprogs are loaded. The same applies to a stock engine with the demo's csprogs.

The csprogs embedded in the demo always come from the same build as the server QC that wrote the stream. A stock engine playing the base stream uses those csprogs too (`csprogs.c:1002`, `csqc_usedemoprogs`). It therefore parses MV blocks correctly and shows a freecam observer view (section 14.8).

### 2.4 No changes to networked registries
None of these may get an entry added, removed or renamed:
- any `REGISTRY_CHECK`ed registry (26 of them; their hashes are sent by `Registry_send_all`, `lib/registry.qh:251-254`);
- `LinkedEntities` or `TempEntities`;
- Notifications, Stats, Mutators;
- precache lists.

So:
- the MV prefix is the unused id 0, not a new `REGISTER_NET_LINKED`;
- **no new `REGISTER_MUTATOR`**: every added mutator becomes a networked entity (`common/mutators/base.qh:285-293`), so use direct calls;
- **no new notifications** (the announce uses `sprint` and `stuffcmd`);
- no new stats, sounds or models;
- `CLIENT_COMMANDS` (`server/command/reg.qh:21`, no `REGISTRY_CHECK`) may grow, so `mvdemo_list` is fine.

---

## 3. CSQC per-slot stores (contract with the client section)

Readers that get an MV block store per-player data in `client/mvdemo_slots.qc` (new file) instead of the single "my HUD" globals. The client section owns when `Multiview_ApplyPOV(pov)` runs (once per frame before HUD drawing, and on every POV change). This section defines what it copies.

```c
// one pure entity per player slot, created on demand
entity mvd_slot[255];
entity MVD_Slot(int entnum);              // 1..maxclients; spawns new_pure(mvd_slot) on first use
void   MVD_SlotReset(int entnum);        // called by the ROSTER generation bump (client section)

// fields on mvd_slot entities
.int    mvd_cd_flags;                      // ClientData f byte (5.3)
.int    mvd_cd_spectatee;                  // ClientData spectatee byte (0 if bit1 unset)
.int    mvd_cd_numspecs;
.int    mvd_cd_speclist[MAX_SPECTATORS];  // client/main.qh:177, 7 entries, slot numbers (0-based)
.entity mvd_inventory;                     // CSQC entity of ENT_CLIENT_INVENTORY for this player (5.5)
.entity mvd_statuseffects;                 // (5.6)
.float  mvd_acc[REGISTRY_MAX(Weapons)];   // same encoding as weapon_accuracy[] (5.7)
.bool   mvd_acc_valid;
.entity mvd_wepent[MAX_WEAPONSLOTS];      // store entities, MAX_WEAPONSLOTS = 2 (common/weapons/weapon.qh:15) (5.4)
```

`Multiview_ApplyPOV(int pov)` (pov = 0 means freecam):

| target global (client) | source | freecam (pov = 0) |
|---|---|---|
| `scoreboard_showscores_force` | `mvd_cd_flags & BIT(0)` | false |
| `spectatorbutton_zoom` | `mvd_cd_flags & BIT(2)` | false |
| `observe_blocked` | `mvd_cd_flags & BIT(3)` | false |
| `teamnagger` | `(mvd_cd_flags & 0x60) >> 5` | same, from any slot |
| `num_spectators`, `spectatorlist[]` | `mvd_cd_numspecs`, `mvd_cd_speclist[]` | 0 |
| `g_inventory` | `MVD_Slot(pov).mvd_inventory` | NULL |
| `g_statuseffects` | `MVD_Slot(pov).mvd_statuseffects` | NULL |
| `weapon_accuracy[w]` | `mvd_acc[w]` if `mvd_acc_valid`, else -1 | -1 |
| `viewmodels[s].<wepent fields>` (list in 5.4) | `MVD_Slot(pov).mvd_wepent[s]` | `activeweapon = switchweapon = WEP_Null` |
| `spectatee_status` | **not from the slot**: the client section sets pov (or -1 in freecam) | |

On a POV change, also reset the HUD's "previous value" trackers: `prev_health`, `prev_p_health`, and `hud_dynamic_shake_factor = -1`, the same way `client/main.qc:749-760` handles a spectatee change.

---

## 4. Exhaustive table of SendEntity functions

Built from `grep -rn 'Net_LinkEntity|setSendEntity|REGISTER_NET_LINKED|trigger_link'` (outside `client/`) plus the bodies of all 75 send functions. "to-dep" lists every use of the viewer parameter (`to`/`client`/`dest`) or of `msg_entity`, `IS_SPEC` or `IS_REAL_CLIENT` inside the body.

| # | Function (def) | Linked at | to-dep | Recorder rule | MV block | Client reader | P |
|---|---|---|---|---|---|---|---|
| 1 | `CSQCModel_Send` lib/csqcmodel/sv_model.qc:31 | sv_model.qc:134 | `islocalplayer = (this == to)` changes `psf` and **the wire layout** (`common/csqcmodel_settings.qh:74-77`) | none: never local for R; skip the `csqcmodel_originupdatetime` write for R (2.2) | none | parse local from `psf` (5.1, insurance) | P0 (insurance) |
| 2 | `ClientData_Send` server/client.qc:128 | client.qc:174 (+`drawonlytoclient` :175) | `assert(to==owner)`, `CS(to)`, spectatee redirect, ignore list writes `to.*` | send for every client slot, computed as if `to = owner`; bit7 never | `u8 owner` | per-slot store (5.3) | **P0** |
| 3 | `ClientInit_SendEntity` server/client.qc:897 | client.qc:951 | `msg_entity = to`, MSG_ONE registry/W_PROP/`ClientInit_misc`; `W_PROP_reload` moves `W_PROP_reloader.nextthink` (`common/weapons/all.qh:112`) | send to R (MSG_ONE goes to R's stream); keep `W_PROP_reloader.nextthink` for R (5.2) | `u8 version, u8 maxclients` | sets `mvd_stream` early (5.2) | **P0** |
| 4 | `_wepent_send` common/wepent.qc:100 (`wepent_send` :123) | wepent.qc:167, cefc :166 | customize: only the viewer's own or spectatee's weapon | customize TRUE for R; `m_forceupdate` not cleared | `u8 owner` | per-slot store (5.4) | **P0** |
| 5 | `Inventory_Send` common/items/inventory.qh:134 | inventory.qh:155, cefc :152 | customize `PS(client).inventory == this`; delta vs `to.inventory_store` | customize TRUE for R; delta vs per-inventory recorder store | `u8 owner` | per-slot store (5.5) | **P0** |
| 6 | `StatusEffects_Send` status_effects.qh:124 | status_effects.qh:146, cefc :145 | customize `client.statuseffects == this`; delta vs `to.statuseffects_store` | same as #5 | `u8 owner` | per-slot store (5.6) | **P0** |
| 7 | `Net_Write_Notification` common/notifications/all.qc:1449 | all.qc:1491, :1641 | `Notification_ShouldSend` (:62) returns false for `!IS_REAL_CLIENT` | always send to R, except per-recipient `MSG_CHOICE` copies; one extra R-only copy per `MSG_CHOICE` (5.9) | `u8 bcast, u8 client, u8 team` | filter by POV (5.9, 04 section 13.6) | **P0** |
| 8 | `ScoreInfo_SendEntity` server/scores.qc:205 | scores.qc:242 | `CS(to)` at :225 (asserts in debug builds; in release builds `!CS(R)` is true, so R would get a welcome message), welcome message | send; `welcome_msg_too = false` for R | none | none | **P0** (fault) |
| 9 | `minigame_SendEntity` common/minigames/sv_minigames.qc:68 | minigames.qc:104 (cefc :103), sv_minigames.qc:150 (cefc :149), :187 (**no cefc**) | `CS(to).active_minigame` at :85 | **hide from R**: `return false` at the top | none | none | **P0** (fault) |
| 10 | `WarpZone_Teleported_Send` lib/warpzone/server.qc:72 | server.qc:161, `drawonlytoclient` :163 | private "you were teleported" event | **hide from R**: `return false` | none | none (the POV view comes from POV records) | **P0** (wrong view) |
| 11 | `entcs_send` / `_entcs_send` common/ent_cs.qc:242/213 | ent_cs.qc:277 | private props if `SAME_TEAM(to,p)` or `!(IS_PLAYER(to)||INGAME(to))` | R is not a player and not in game, so it already gets everything; do not clear `m_forceupdate` for R | none (payload has entnum) | none | P0 (one-line purity fix) |
| 12 | `WaypointSprite_SendEntity` waypointsprites.qc:9 | waypointsprites.qc:1068, cefc :1063 (+5 custom cefcs) | `hide_flags` "my own" (:21), `SendWaypoint` hook (:23), helpme only for teammate (:76); customize visibility | customize TRUE for R; per-slot masks | `u8 mvf …` (5.11) | hide by POV mask | P1 |
| 13 | `accuracy_send` server/weapons/accuracy.qc:26 | accuracy.qc:55, `drawonlytoclient` :54 | spectatee redirect, `sf = 0` unless shared | owner's own data; follow the share rule unless `sv_mvdemo_record_accuracy 2` | `u8 owner` | per-slot store (5.7) | P1 |
| 14 | `write_damagetext` sv_damagetext.qc:23 | sv_damagetext.qc:135 | only to attacker / spectators / observers by mode | always send to R | `u16 attacker, u8 dmode` | show if allowed for POV (5.12.1) | P1 |
| 15 | `SpawnEvent_Send` server/spawnpoints.qc:32 | client.qc:717 | without `g_spawn_alloweffects`: only owner and spectators, with entnum 0 | send to R | `u8 owner`, only in the no-effects branch | local actions if owner == POV (5.12.2) | P1 |
| 16 | `SurvivalStatuses_SendEntity` sv_survival.qc:16 | sv_survival.qc:51 | hunters list only if `dest` is a hunter | R always gets `STATUS_SEND_HUNTERS` | none | show hunters only if the POV's bit is set (5.12.3) | P1 |
| 17 | `W_Arc_Beam_Send` common/weapons/weapon/arc.qc:7 | arc.qc:494 | `drawlocal` truncation for owner/spectators (:15) | R gets the full non-local data already | none | none (draw every beam as non-local) | P2 |
| 18 | `W_Tuba_NoteSendEntity` tuba.qc:205 | tuba.qc:289 | `msg_entity=to` for `sound_allowed`, `f bit0 = realowner != to` (:217) | R gets "not own" | none | none | P2 |
| 19 | `Nagger_SendEntity` server/command/vote.qc:37 | vote.qc:99 | `to.ready` (:57), `to.vote_selection` (:65, :77) | none (R reads 0s) | none | in MV mode, recompute BIT(1) from the ready bitmap for the POV and clear BIT(3) | P2 |
| 20 | `MapVote_SendEntity` common/mapvoting/net.qc:250 | net.qc:10 | `to.mapvote` (:290) | none (recording stops before map vote) | none | none | P2 |
| 21 | `SendAuxiliaryXhair` common/vehicles/sv_vehicles.qc:15 | sv_vehicles.qc:60, cefc :58 | customize: the viewer's own vehicle crosshairs | **hide from R** | none | none | P2 |
| 22 | `Violence_GibSplash_SendEntity` common/effects/qc/gibs.qc:9 | called directly per real client (gibs.qc:49) | MSG_ONE loop over real clients | add a copy to R; no tee (section 8, A) | none | none | P1 |
| 23 | `debug_send` common/debug.qh:42 | on demand | `msg_entity = to` | none | none | none | P2 |
| 24-75 | all others: `RandomSeed_Send` server/world.qc:598, `TeamScore_SendEntity` scores.qc:64, `PlayerScore_SendEntity` scores.qc:258, `ItemSend` server/items/items.qc:32, `EliminatedPlayers_SendEntity` server/elimination.qc:7, `SpawnPoint_Send` server/spawnpoints.qc:22 (cefc `spawnpoint_customize` :79 is viewer-independent), `GrapplingHookSend` server/hook.qc:81, `CSQCProjectile_SendEntity` server/weapons/csqcprojectile.qc:14, `bd_controller_send` minigame/bd.qc:114, `turret_send` sv_turrets.qc:314, `ons_Link_Send` sv_onslaught.qc:253, `clientcamera_send` sv_onslaught.qc:875, `cpicon_send` sv_controlpoint.qc:5, `generator_send` sv_generator.qc:3, `g_clientmodel_genericsendentity` mapobjects/models.qc:100, `rainsnow_SendEntity` func/rainsnow.qc:5, `conveyor_send` func/conveyor.qc:58, `func_ladder_send` func/ladder.qc:36, `trigger_teleport_send` trigger/teleport.qc:100, `plat_send` func/plat.qc:15, `train_send` func/train.qc:143, `corner_send` misc/corner.qc:5, `laser_SendEntity` misc/laser.qc:123, `trigger_keylock_send` trigger/keylock.qc:93, `trigger_viewloc_send` / `viewloc_send` trigger/viewloc.qc:50/101, `bumble_raygun_send` bumblebee_weapons.qc:18, `trigger_music_SendEntity` target/music.qc:103, `door_send` func/door.qc:580, `electro_orb_send` electro.qc:56, `teleport_dest_send` misc/teleport_dest.qc:6, `Mutator_SendEntity` common/mutators/base.qh:244, `pointparticles_SendEntity` func/pointparticles.qc:7, `trigger_push_send` / `trigger_push_velocity_send` / `target_push_send` trigger/jumppads.qc:793/807/900, `orb_send` nades/net.qc:101, `Damage_DamageInfo_SendEntity` damageeffects.qc:7, `target_speed_send` target/speed.qc:170, `modeleffect_SendEntity` modeleffects.qc:9, `trigger_impulse_send` trigger/impulse.qc:154, `WarpZone_Send` / `WarpZone_Camera_Send` lib/warpzone/server.qc:226/264, and the `trigger_link` users (common/mapobjects/triggers.qc:102) | | none | send unchanged (no viewer dependency; team, if relevant, is already in the payload) | none | none | none needed |

---

## 5. Detailed changes (P0 and P1 SendEntity items)

### 5.1 CSQCModel: the `islocalplayer` layout trap (P0 as insurance, client-only change)

Server side: `lib/csqcmodel/sv_model.qc:35` gives `islocalplayer = (this == to)`. R never has a CSQCModel, so for R every player is sent non-local, which includes `anim_lower_action` and `anim_lower_time`. That is correct. The wire layout needs **no server change**. The only server edit in this file is the P1 purity guard in 2.2.

Client side: today the parse layout comes from `this.entnum == player_localnum + 1`. In DP protocols `player_localnum + 1` is `cl.realplayerentity`, which is the first `svc_setview` after signon (`cl_parse.c:4011-4013`, `csprogs.c:1121`). The serverinfo player byte at `cl_parse.c:1749` (capped at 128) is read **only** in the QuakeWorld branch, so the first draft's "capped at 128" premise was wrong. 01 writes `svc_setview R` in every join stream and every KEY, and R > maxclients (01 section 5.2). So with a correct engine no player matches, and the layouts agree on stock and patched engines. The change below is still required as insurance. With it, the layout depends only on bytes in the message itself, not on `cl.realplayerentity`. That protects against a playback bug that applies a recorded PRIV `svc_setview` (D7), against a reset path that clears `realplayerentity` before the join stream's setview, and against any future engine that picks R differently. It is behaviour-identical in live play (04 section 6.3).

Change these lines to use the transmitted bit (`ISPLAYER_LOCAL = BIT(2)`, `lib/csqcmodel/common.qh:58`):
- `lib/csqcmodel/cl_model.qc:235`: `bool islocalplayer = boolean(psf & ISPLAYER_LOCAL);`
- `lib/csqcmodel/cl_model.qc:183-184` (`CSQCModel_Draw`): `islocalplayer = boolean(this.isplayermodel & ISPLAYER_LOCAL)`, `isnolocalplayer = isplayer && !islocalplayer`.
- `lib/csqcmodel/cl_player.qc:682` (`CSQCPlayer_PostUpdate`): `if (!(this.isplayermodel & ISPLAYER_LOCAL)) return false;`. This stops prediction from attaching to a recorded player.

This is equivalent in live play: the server sets the bit exactly when `this == to`, and the client's own player has `entnum == player_localnum + 1`. It is unaffected in old demos, which carry their own csprogs.

Remaining `player_localentnum` uses (own-model hiding at `cl_model.qc:300` and `:196`) are replaced by `View_POVEntnum()` in the client section.

### 5.2 ClientInit: stream marker and MSG_ONE routing (P0)

`server/client.qc:897`:
```c
bool ClientInit_SendEntity(entity this, entity to, int sf)
{
	bool mv = IS_RECORDER(to);
	WriteHeader_MV(to, _ENT_CLIENT_INIT);
	if (mv) { WriteByte(MSG_ENTITY, MVDEMO_QC_VERSION); WriteByte(MSG_ENTITY, maxclients); }
	return = true;
	msg_entity = to;   // unchanged; for R, engine requirement 1.1(2) routes these to R's stream
	Registry_send_all();
	float mvd_wprop_nt = W_PROP_reloader.nextthink;
	W_PROP_reload(MSG_ONE, to);
	if (mv) W_PROP_reloader.nextthink = mvd_wprop_nt;   // 2.2: do not postpone the live MSG_ALL reload
	ClientInit_misc(this);
	MUTATOR_CALLHOOK(Ent_Init);
}
```
- This is where all registries, W_PROP and `ClientInit_misc` reach the base stream and every KEY: the entity is sent in full to a fresh viewer.
- The engine must route these MSG_ONE writes into the **KEY** buffer while `sv_mvdemo_keyframe` is set (01 section 9.6 `mvd.keyrel`).
- Size: `Registry_send_all` (26 hash strings) plus `W_PROP_reload` for every weapon plus `ClientInit_misc` is a few KiB. That is well below `NET_MAXMESSAGE`, but it must fit 01's `keyrel` capacity, because 01 drops a KEY's QC bytes on overflow. A KEY without registries and W_PROP would seek into wrong weapon properties. Test T19 measures it.
- `W_PROP_reload` also runs `it.wr_update(it)` for every weapon. That re-reads balance cvars and is idempotent, so running it for R is harmless.

Client: `common/net_linked.qh:33` `NET_HANDLE(_ENT_CLIENT_INIT)` becomes:
```c
if (net_mv) { mvd_stream_qcversion = ReadByte(); mvd_stream_maxclients = ReadByte(); }
```
If `mvd_stream_qcversion > MVDEMO_QC_VERSION`, warn once ("demo written by a newer game version").

### 5.3 ClientData (P0)

`server/client.qc:128`, replacing the first lines:
```c
bool ClientData_Send(entity this, entity to, int sf)
{
	bool mv = IS_RECORDER(to);
	if (mv)
	{
		if (!this.owner || !IS_CLIENT(this.owner)) return false;
		to = this.owner;                   // compute everything as the owner would see it
	}
	else
		assert(to == this.owner, return false);

	entity e = to;
	if (IS_SPEC(e)) e = e.enemy;
	sf = 0;
	... (bits 0..6 unchanged) ...
	if (!mv && to.ignore_list && to.ignore_list_send_time == IGNORE_LIST_SEND_NOW && !IS_SPEC(to))
		sf |= BIT(7);                      // private, never recorded

	if (mv) WriteByte(MSG_ENTITY, NET_MV_PREFIX);
	WriteHeader(MSG_ENTITY, ENT_CLIENT_CLIENTDATA);
	if (mv) WriteByte(MSG_ENTITY, etof(this.owner));   // MV block
	WriteByte(MSG_ENTITY, sf);
	... rest unchanged ...
```
- `ClientData_Attach` (client.qc:173-177) is unchanged. `drawonlytoclient = owner` no longer hides it from R because the engine bypasses that check for R.
- Bots get ClientData too (`ClientState_attach`, `common/state.qc:46`, which calls `ClientData_Attach` at `:56`), so bot POVs get zoom and race_completed.
- `CountSpectators` / `WriteSpectators` (`server/client.qc:100`, `:114`) are called with `to = owner`, which is what the owner would see. Both only read. `WriteSpectators` writes entnums (1-based), so the reader stores `slot - 1` like the live reader (`client/main.qc:735`).
- Cost: one entity per client slot, updated only on `ClientData_Touch`.

Client: `client/main.qc:702`, start of `NET_HANDLE(ENT_CLIENT_CLIENTDATA)`:
```c
if (net_mv)
{
	entity s = MVD_Slot(ReadByte());
	int f = s.mvd_cd_flags = ReadByte();
	s.mvd_cd_spectatee = (f & BIT(1)) ? ReadByte() : 0;
	if (f & BIT(4)) { s.mvd_cd_numspecs = ReadByte(); for (i < num) { slot = ReadByte(); if (i < MAX_SPECTATORS) s.mvd_cd_speclist[i] = slot - 1; } }
	else s.mvd_cd_numspecs = 0;
	return true;                           // bit7 can never be set for R
}
```
The globals are applied by `Multiview_ApplyPOV` (section 3).

### 5.4 wepent and the viewmodel (P0)

Server, `common/wepent.qc`:
```c
bool _wepent_send(entity this, entity to, int sf, int chan)
{
	bool mv = (chan == MSG_ENTITY && IS_RECORDER(to));
	sf |= this.m_forceupdate;
	if (!mv) this.m_forceupdate = 0;       // R path is pure (2.2)
	if (chan == MSG_ENTITY)
	{
		if (mv) WriteByte(chan, NET_MV_PREFIX);
		WriteHeader(chan, ENT_CLIENT_WEPENT);
	}
	else
		WriteHeader(chan, CLIENT_WEPENT);
	if (mv) WriteByte(chan, etof(this.owner.owner));   // wepent.owner = weaponentity, .owner = player
	... unchanged ...
}

bool wepent_customize(entity this, entity client)   // :150
{
	if (IS_RECORDER(client)) return true;
	... unchanged ...
}
```

Client, `common/wepent.qc:174` `ReadWepent`:
- Add a CSQC global `entity wepent_dest;`.
- In every `cl` clause of `WEPENT_NETPROPS`, replace `(viewmodels[this.m_wepent_slot])` with `wepent_dest`. This is a mechanical change to the 17 PROP lines at `common/wepent.qc:7-84`.
```c
bool ReadWepent(entity this)
{
	int owner = net_mv ? ReadByte() : 0;
	int slot = ReadByte();
	...
	if (owner) { wepent_dest = MVD_WepentStore(owner, slot); if (this) { this.mvd_owner = owner; this.entremove = MVD_Wepent_Remove; } }
	else       { wepent_dest = viewmodels[slot]; this.m_wepent_slot = slot; viewmodels[slot].m_wepent_slot = slot; }
	... read loop unchanged ...
}
```
- `MVD_WepentStore(owner, slot)` returns `MVD_Slot(owner).mvd_wepent[slot]`, spawning `new_pure(mvd_wepent_store)` on first use.
- `MVD_Wepent_Remove` resets that store's fields to defaults (`WEP_Null`, 0).

Fields `Multiview_ApplyPOV` copies from the store to `viewmodels[s]`, in the same order as the props:
`switchweapon, switchingweapon, activeweapon, m_alpha, vortex_charge, oknex_charge, m_gunalign, angles_held_status, angles_held, tuba_instrument, hagar_load, minelayer_mines, arc_heat_percent, vortex_chargepool_ammo, oknex_chargepool_ammo, clip_load, clip_size, m_skin`.

Legacy viewmodel-type entities (see section 7):
- The real weapon viewmodel is the CSQC `viewmodels[]`, fed by wepent.
- The server weaponentity `w_ent` is **never networked**: `CL_Weaponentity_CustomizeEntityForClient` (`server/weapons/weaponsystem.qc:56-62`) always returns false, and that stays true for R.
- The first-person animation comes from `wframe` MSG_ONE (`common/weapons/all.qc:556`) and `w_muzzleflash` (`:694-718`). These are PRIV per slot (section 8), with bot PRIV-only copies (P1).

### 5.5 Inventory (P0)

Server, `common/items/inventory.qh`. Refactor `Inventory_Write` (:87) into an extended form; the live path is unchanged:
```c
void Inventory_Write_Ex(Inventory data, Inventory store, bool commit)   // store may be NULL = all zeros
{
	if (!data) { WriteShort(MSG_ENTITY, 0); return; }
	... for each item:
		int prev = store ? store.(fld) : 0;
		bool changed = (prev != data.(fld));
		if (commit) store.(fld) = data.(fld);
	... rest identical ...
}
void Inventory_Write(Inventory data, Inventory store) { Inventory_Write_Ex(data, store, true); }

.Inventory mvd_inventory_store;   // on the networked Inventory object, recorder-only, created lazily

bool Inventory_Send(Inventory this, Client to, int sf)                  // :134
{
	TC(Inventory, this);
	if (IS_RECORDER(to))
	{
		WriteByte(MSG_ENTITY, NET_MV_PREFIX);
		WriteHeader(MSG_ENTITY, ENT_CLIENT_INVENTORY);
		WriteByte(MSG_ENTITY, etof(this.owner.m_client));   // PlayerState.m_client (common/state.qh:9)
		if (MVDEMO_KEYFRAME)
			Inventory_Write_Ex(this, NULL, false);
		else
		{
			if (!this.mvd_inventory_store) this.mvd_inventory_store = NEW(Inventory);
			if (this.mvd_store_session != mvdemo_session)            // new recording: empty base
			{
				Inventory_clear(this.mvd_inventory_store);           // inventory.qh:170
				this.mvd_store_session = mvdemo_session;
			}
			Inventory_Write_Ex(this, this.mvd_inventory_store, true);
		}
		return true;
	}
	WriteHeader(MSG_ENTITY, ENT_CLIENT_INVENTORY);
	TC(PlayerState, this.owner);
	Inventory_Write(this, to.inventory_store);
	return true;
}

bool Inventory_customize(entity this, entity client)                    // :143
{
	if (IS_RECORDER(client)) return true;
	return (PS(client) && PS(client).inventory == this);
}
```
- Delete `mvd_inventory_store` in `Inventory_delete` (:158): `if (e.inventory.mvd_inventory_store) delete(e.inventory.mvd_inventory_store);`.
- The store object `NEW(Inventory)` is not networked: it has no SendEntity and no modelindex.
- **Recording session.** Declare `int mvdemo_session;` (SVQC global) and `.int mvd_store_session;`. `MVDemo_RecorderJoin(R, 0)` increments `mvdemo_session` (section 10). Without this, `mvdemo_stop` followed by `mvdemo_start` on the same map, or a QC stop/start at warmup end, would delta the new file's first Inventory/StatusEffects message against the previous file's last state. Unchanged items would then be missing from the new file. The engine's fresh `rec` client sends every entity with 0xFFFFFF, but the QC delta base is not reset by that. The waypoint `_sent` masks (5.11) use the same session check.

Client, `common/items/inventory.qh:50`:
- If `net_mv`: `int owner = ReadByte();`, then `MVD_Slot(owner).mvd_inventory = this; this.mvd_owner = owner;`. Do **not** set `g_inventory`.
- Set `this.entremove` to clear `MVD_Slot(owner).mvd_inventory` if it points to `this`.
- Read the groups as today.
- Call `Pickup_Update(it, next - prev)` only if `owner == View_POVEntnum()`, so the pickup panel follows the watched player.

### 5.6 StatusEffects, which drive the powerup timers (P0)

Same pattern as 5.5 in `common/mutators/mutator/status_effects/status_effects.qh`:
- `StatusEffects_Write_Ex(data, store_or_NULL, commit)` (:74). A NULL store means time 0 and flags 0.
- `.StatusEffect mvd_statuseffects_store`, created lazily and deleted in `StatusEffects_delete` (:150). The same `mvd_store_session` check as 5.5 applies, with `StatusEffects_clearall(store)` (:156) to empty it.
- `StatusEffects_Send` (:124): R branch with prefix and `u8 etof(this.owner)`. The `eff.owner` is the client (:142).
- `StatusEffects_customize` (:132): `if (IS_RECORDER(client)) return true;`.

Client reader (:48): if `net_mv`, read the owner and set `MVD_Slot(owner).mvd_statuseffects = this` instead of `g_statuseffects`. Use the same entremove pattern as 5.5.

### 5.7 Accuracy (P1)

`server/weapons/accuracy.qc:26`:
```c
bool accuracy_send(entity this, entity to, int sf)
{
	bool mv = IS_RECORDER(to);
	if (mv) WriteByte(MSG_ENTITY, NET_MV_PREFIX);
	WriteHeader(MSG_ENTITY, ENT_CLIENT_ACCURACY);
	entity a;
	if (mv)
	{
		a = this;                                       // owner's own accuracy, no spectate redirect
		WriteByte(MSG_ENTITY, etof(this.owner));
		if (autocvar_sv_mvdemo_record_accuracy < 2)     // 1 (default) = same privacy rule as live
			if (!autocvar_sv_accuracy_data_share && !CS_CVAR(this.owner).cvar_cl_accuracy_data_share)
				sf = 0;
		if (autocvar_sv_mvdemo_record_accuracy <= 0) sf = 0;
	}
	else
	{
		a = this.owner; if (IS_SPEC(a)) a = a.enemy; a = CS(a).accuracy;
		if (to != a.owner) if (!autocvar_sv_accuracy_data_share && !CS_CVAR(a.owner).cvar_cl_accuracy_data_share) sf = 0;
	}
	... WriteInt24_t(sf) and bytes unchanged ...
}
```
Client: `client/main.qc:850`. If `net_mv`, read the owner and write into `MVD_Slot(owner).mvd_acc[w]` (set `mvd_acc_valid = (sf != 0)`) instead of `weapon_accuracy[w]`.

### 5.8 entcs (P0, one line)

`common/ent_cs.qc:230-231`: `sf |= this.m_forceupdate; if (!IS_RECORDER(to)) this.m_forceupdate = 0;`
- No other change. R is neither `IS_PLAYER` nor `INGAME`, so it gets private props (origin, health, armor, angles) for every player through the existing rule at `:219-221`.
- The payload already carries the player number (`:236`) and team.

### 5.9 Notifications (P0)

Server, `common/notifications/all.qc`. Client filtering semantics belong to 04 section 13.6. This section owns the wire and the server-side creation rules.

New SVQC globals and fields:
```c
.bool nent_mv_only;       // entity is sent to R only (the MSG_CHOICE summary copy)
.bool nent_mv_skip;       // entity is never sent to R (per-recipient MSG_CHOICE expansions)
bool  notif_mv_creating;      // one-shot: the next Send_Notification creates the R-only summary copy
bool  notif_choice_expanding; // one-shot: the next Send_Notification is a per-recipient CHOICE copy
```

(a) `Net_Write_Notification` (:1449):
```c
bool Net_Write_Notification(entity this, entity client, int sf)
{
	bool mv = IS_RECORDER(client);
	if (mv ? this.nent_mv_skip
	       : (this.nent_mv_only || !Notification_ShouldSend(this.nent_broadcast, client, this.nent_client)))
		return false;
	if (mv) WriteByte(MSG_ENTITY, NET_MV_PREFIX);
	WriteHeader(MSG_ENTITY, ENT_CLIENT_NOTIFICATION);
	if (mv)
	{
		entity c = this.nent_client;
		WriteByte(MSG_ENTITY, ORDINAL(this.nent_broadcast));                 // NOTIF enum, all.qh:244-257
		WriteByte(MSG_ENTITY, (c && IS_CLIENT(c)) ? etof(c) : 0);            // recipient slot entnum, 0 = none/non-client
		WriteByte(MSG_ENTITY, c ? c.team : 0);                               // server team value of nent_client
	}
	... unchanged ...
}
```
- The same function serves `Kill_Notification` entities (`MSG_CENTER_KILL`, created at :1486, linked at :1491), so centerprint kills are filtered the same way. 04 gates the kill branch too.
- `nent_client` may be a non-client for `NOTIF_TEAM` (`Notification_CheckArgs`, `all.qc:41-47`), so the team byte carries the information, not the entnum. That makes u8 enough for the entnum (maxclients <= 255).
- `nent_mv_only` is also checked on the live path. It is false on every entity created while `!MVDEMO_RECORDING`, so live output is unchanged.

(b) Bots and `NOTIF_ONE_ONLY` (:1505): `if (broadcast == NOTIF_ONE_ONLY && !IS_REAL_CLIENT(client) && !(MVDEMO_RECORDING && IS_BOT_CLIENT(client))) return;`. While recording, the bot's entity is created. Live clients reject it: `ShouldSend` is false for every real client except the target, and the target is the bot. So only R gets it.

(c) `MSG_CHOICE` (:1577-1621). Today the expansion creates one `NOTIF_ONE_ONLY` entity per real recipient, each with that recipient's choice (`RECURSE_FROM_CHOICE`, :1583-1601, loop at :1613-1614). For a "spectator of P" those copies are invisible (04 table: ONE_ONLY is false), and in freecam all of them would be lost. Change:
- **One-shot flags consumed at entry.** The first statements of `Send_Notification` (:1500), before the `NOTIF_ONE_ONLY` early return at :1505, are:
  `bool mv_only = notif_mv_creating, mv_skip = notif_choice_expanding; notif_mv_creating = notif_choice_expanding = false;`.
  The flags are set immediately before the single call that should see them. So the `return` / `continue` that `RECURSE_FROM_CHOICE` can execute in its `default: action` (:1588-1592, `RECURSE_FROM_CHOICE(client, return)` at :1609) can never leave a flag set for unrelated later notifications.
- In `RECURSE_FROM_CHOICE`, immediately before its `Send_Notification_Core(` (:1595): `notif_choice_expanding = MVDEMO_RECORDING;`.
- Directly after `if (net_type == MSG_CHOICE) {`, **before** the `switch` (so the `return` in the `NOTIF_ONE_ONLY` branch cannot skip it):
```c
	if (MVDEMO_RECORDING)                              // one summary copy for R, original broadcast and client
	{
		notif_mv_creating = true;
		Send_Notification_Core(broadcast, client, notif.nent_optiona.nent_type, notif.nent_optiona,
			s1, s2, s3, s4, f1, f2, f3, f4);
	}
```
- In the non-CHOICE `else` branch (:1622-1641), after `new_pure(net_notification)`: `net_notif.nent_mv_only = mv_only; net_notif.nent_mv_skip = mv_skip;`.
- Guard the dedicated-server console echo (:1568-1574) with `&& !mv_only`. Otherwise the summary copy prints every CHOICE line twice in the server log while recording.
- The summary copy uses `nent_optiona` (the default). The viewer's own `msg_choice_choices` cannot be applied, because the text is already resolved on the server.
- A CHOICE whose `optiona` is itself `MSG_CHOICE` does not exist (options are INFO/CENTER). Recursion therefore stops after one level.
- With `broadcast == NOTIF_ONE_ONLY` and a bot `client`, the summary copy passes (b) and is created. The per-recipient branch keeps its `IS_REAL_CLIENT(client)` check (:1607-1609).

(d) `Notification_ShouldSend` is unchanged. The first draft's split into `_NoRealCheck` and the bot CHOICE expansion are no longer needed and are removed.

Client, `NET_HANDLE(ENT_CLIENT_NOTIFICATION)` (:1365): 04 section 13.6 refactors the body into `Read_Notification_Body(isNew, mv_b, mv_r, mv_t)`. With the prefix design it becomes:
```c
NET_HANDLE(ENT_CLIENT_NOTIFICATION, bool isNew)
{
	make_pure(this);
	int b = -1, r = 0, t = 0;
	if (net_mv) { b = ReadByte(); r = ReadByte(); t = ReadByte(); }
	return Read_Notification_Body(isNew, b, r, t);
}
```
- 04 must move `ENUMCLASS(NOTIF)` to GAMEQC (04 section 13.6). That is client-visible only and changes no wire bytes.
- The visibility table (spectator-of-P by default, ONE_ONLY hidden unless `cl_mvdemo_notify_as_player 1`) and the seek suppression (`MSG_ANNCE`, `MSG_INFO`) are 04's.
- Notifications stay alive for `notification_lifetime_runtime` / `_mapload`, so they reappear with `isNew` in a KEY. That is why 04 needs the seeking flag.
### 5.10 ScoreInfo and the scoreboard (P0 fault fix)

`server/scores.qc:225`: `bool welcome_msg_too = !IS_RECORDER(to) && (!CS(to) || time < CS(to).jointime + 5);`
- `SendWelcomeMessage` dereferences `CS(this).version` (server/client.qc:1088) and must never run for R.
- `PlayerScore_SendEntity` (:258) and `TeamScore_SendEntity` (:64) do not depend on the viewer.
- KEY re-emits all score entities naturally (fresh viewer).
- Nothing else is needed for the scoreboard. The MV HUD's player list reuses the scoreboard sort lists (client section).

### 5.11 Waypoint sprites (P1)

Why a mask:
- Visibility is decided per viewer in at least 13 places:
  - `WaypointSprite_visible_for_player` (waypointsprites.qc:960);
  - eight `waypointsprite_visible_for_player` overrides, assigned at race.qc:897/1122, sv_assault.qc:121, sv_tka.qc:166, sv_keepaway.qc:178, sv_lms.qc:468, sv_keyhunt.qc:358/779, sv_buffs.qc:140;
  - the `CustomizeWaypoint` hook (powerups, sv_powerups.qc:63);
  - five replacement cefcs: `ctf_Stalemate_Customize` sv_ctf.qc:887, `ctf_Return_Customize` :154, `ctf_FlagBase_Customize` :1307, `nb_Goal_Customize` sv_nexball.qc:614, and the default `WaypointSprite_Customize` :1002.
- `hide_flags` bit 2 ("radar only") also varies per viewer. It is set for "my own" (:21) and by the onslaught `SendWaypoint` hook (sv_onslaught.qc:2015-2035, only when `sf & 16`). The nexball `SendWaypoint` hook (sv_nexball.qc:930) only clears the 0x80 health bit in `sendflags`; it is viewer-independent.
- These cannot be reproduced on the client (04's first-draft mirror missed the 5 replacement cefcs and both hooks), so the server evaluates them **per player slot** for R.
- All listed customize, visible-for-player and hook functions were read for this audit. They only read state (they read `view.team`, `IS_SPEC`, `CS_CVAR(view)`, `StatusEffects_active`), so calling them for every slot is side-effect free.

Server (`server/mvdemo.qc`; the waypoint fields live in `common/mutators/mutator/waypoints/waypointsprites.qh`, SVQC-only):
```c
const int MVD_MASKINTS = 11;                 // 11 * 24 bits >= 255 slots (same idiom as sv_damagetext.qc:18-21)
.int mvd_wp_vis[MVD_MASKINTS];                // scratch: computed by the last R customize call (base or KEY)
.int mvd_wp_vis_sent[MVD_MASKINTS];           // last mask written to the BASE stream
.int mvd_wp_rad_sent[MVD_MASKINTS];
.int mvd_wp_ref_sent;
.int mvd_wp_session;                         // mvdemo_session the _sent values belong to (5.5)
int  mvd_wp_tmp[MVD_MASKINTS];                // global scratch (no local arrays)

// First line of each of the 5 waypoint customize functions:
//   if (IS_RECORDER(client)) return WaypointSprite_RecorderCustomize(this);
bool WaypointSprite_RecorderCustomize(entity wp)
{
	bool(entity, entity) cust = getcefc(wp);    // lib/self.qh:93, the (this, client) form
	if (wp.mvd_wp_session != mvdemo_session)     // new recording: nothing has been sent yet
	{
		for (int k = 0; k < MVD_MASKINTS; ++k) { wp.mvd_wp_vis_sent[k] = -1; wp.mvd_wp_rad_sent[k] = -1; }
		wp.mvd_wp_ref_sent = -1;
		wp.mvd_wp_session = mvdemo_session;
	}
	for (int k = 0; k < MVD_MASKINTS; ++k) wp.mvd_wp_vis[k] = 0;
	FOREACH_CLIENT(true, {
		if (cust(wp, it)) wp.mvd_wp_vis[(etof(it) - 1) / 24] |= BIT((etof(it) - 1) % 24);
	});
	if (!MVDEMO_KEYFRAME)
		for (int k = 0; k < MVD_MASKINTS; ++k)
			if (wp.mvd_wp_vis[k] != wp.mvd_wp_vis_sent[k]) { wp.SendFlags |= 1; break; }   // 2.2 exception
	return true;                                 // superset: R always has it
}
```
- `cust(wp, it)` is called with a real client or bot, so the R branch at the top of each customize is not re-entered.
- The comparison is against `_sent`, not against the previous scratch value. A KEY pass overwrites the scratch without sending to the base stream. Comparing scratch with scratch would then hide a change from the base stream forever.
- `SendFlags |= 1` is fanned out at once (customize re-runs `SV_PrepareEntityForSending`, `sv_send.c:880`, which 01 section 6.1 extends to `rec`). So R's own send in the same pass includes bit 0. Live clients resend `team`/`rule` (2 bytes + header) next frame. This happens only while recording. If R's send is deferred because the message is full, the flag is set again every frame until it goes out.

`WaypointSprite_SendEntity` (:9) for R, in this order:
1. `WriteByte(MSG_ENTITY, NET_MV_PREFIX)` before the existing `WriteHeader` at :11.
2. Run the existing code up to and including `MUTATOR_CALLHOOK(SendWaypoint, this, to, sendflags, hide_flags)` (:23-25), with `to = R`. Keep the resulting `sendflags` in a local. The `hide_flags` written for R are the viewer-neutral `base_hide_flags`, not the hook's result for R: R is a team 0 non-client, and the onslaught hook is not neutral for team 0 (a free control point is `SAME_TEAM` with R and not attackable by team 0, so R alone would get "radar only"). Playback can only add bit 2 per POV (step 3's mask, `mvd_ref`), never clear it, so R's result would hide the sprite in every POV.
3. If `sendflags & 16`: compute the radar-only mask into `mvd_wp_tmp`. For each client `it`: `hf = base_hide_flags | ((this.exteriormodeltoclient == it) ? 2 : 0)`, `MUTATOR_CALLHOOK(SendWaypoint, this, it, sendflags | 16, hf)`, and take bit 2 of `M_ARGV(3, int)`. Do this **after** step 2's locals are saved, because the hook overwrites `M_ARGV`. Computing it only with bit 16 mirrors live, where a viewer's `hide_flags` updates only when bit 16 is sent.
4. Write the MV block, then continue with `WriteByte(MSG_ENTITY, sendflags)` (:27) and the rest unchanged.

MV block (between the header and `sendflags`):
```
u8  mvf
    bit0: vis mask follows        set if KEY, or sendflags & 1, or mvd_wp_vis != mvd_wp_vis_sent
    bit1: radar-only mask follows set if sendflags & 16 (mask computed in step 3)
    bit2: u16 ref entnum follows  set if KEY or sendflags & 16 (etof(exteriormodeltoclient), 0 = none)
    bit3: helpme block follows    set if sendflags & 32
if bit0: u8 n, then n bytes; n = ceil(maxclients / 8), written explicitly so the reader does not
         depend on having parsed ClientInit first; bit (slot) of byte (slot / 8) = visible to entnum slot+1
if bit1: u8 n, then n bytes (same layout)
if bit2: u16 ref
if bit3: u8 helpme_dt (always the real value, as for a teammate), u8 owner_team, u8 owner_entnum (0 if the owner is not a client)
```
- After writing, when `!MVDEMO_KEYFRAME`, copy the written masks and ref into `mvd_wp_*_sent`.
- Payload cost: at most 1 + 33 + 33 + 2 + 3 = 72 bytes, and only on mask changes. Typical cost is 1 byte.

Client (`Ent_WaypointSprite`, :104):
- If `net_mv`, parse the block into `this.mvd_vis[]`, `this.mvd_rad[]`, `this.mvd_ref`, `this.mvd_help*` before reading `sendflags`. A mask that is not present keeps its previous value.
- `Draw_WaypointSprite` and the radar icon loop (`client/hud/panel/radar.qc`, 04 section 13.4) both apply:
  - if `this.mvd_has_vis && !bit(pov)`, skip;
  - OR `hide_flags |= 2` (on a local copy) if `bit(pov)` is set in `mvd_rad` or `mvd_ref == pov`;
  - show helpme only if `teamplay ? owner_team == pov_team : owner_entnum == pov`;
  - freecam: show everything with `hide_flags` as received.
### 5.12 Smaller P1 SendEntity changes

#### 5.12.1 damagetext
In `common/mutators/mutator/damagetext/sv_damagetext.qc:23`, before the mode check:
```c
if (IS_RECORDER(client))
{
	WriteByte(MSG_ENTITY, NET_MV_PREFIX);
	WriteHeader(MSG_ENTITY, damagetext);
	WriteShort(MSG_ENTITY, etof(attacker));
	WriteByte(MSG_ENTITY, (SV_DAMAGETEXT_ALL() ? 1 : 0) | (SV_DAMAGETEXT_PLAYERS() ? 2 : 0) | (SV_DAMAGETEXT_SPECTATORS_ONLY() ? 4 : 0));
	goto payload;   // or restructure: shared write of hit/deathtype/flags/values
}
```
Client: `cl_damagetext.qc:219`.
- If `net_mv`, read `att` and `dm` first, then read everything as before.
- After parsing, drop the entity unless `(dm & 1) || ((dm & 6) && att == pov) || (pov == 0 && (dm & 4))`.

#### 5.12.2 SpawnEvent
In `server/spawnpoints.qc:32`, the else-branch at :46 becomes:
```c
else if (IS_RECORDER(to)) { WriteByte(MSG_ENTITY, NET_MV_PREFIX); WriteHeader(...); WriteByte(MSG_ENTITY, etof(this.owner)); WriteByte(MSG_ENTITY, 0); send = true; }
```
This needs restructuring because the header is written at :36 before the branch: compute the branch first, then write the header.

Client (`client/spawnpoints.qc:40`):
- If `net_mv`, `owner = ReadByte()`.
- The local-action condition at :72 becomes `entnum == View_POVEntnum() || (net_mv && owner == View_POVEntnum())`.
- Never touch `cl_autodemo_delete` (:75-80) when `isdemo()`.

#### 5.12.3 Survival
In `sv_survival.qc:19`: `if (IS_RECORDER(dest) || dest.survival_status == SURV_STATUS_HUNTER) sendflags |= STATUS_SEND_HUNTERS;`

Client (`cl_survival.qc:6`): in MV mode, keep the received bitmap in `mvd_survival_hunters[]` and apply hunter statuses only when the POV's own bit is set. That matches what the POV saw live, because only hunters got the bitmap.

---

## 6. Every `customizeentityforclient` / `setcefc` user

From `grep -rn 'setcefc|SetCustomizer|customizeentityforclient'` (23 code sites; the first draft missed `SetCustomizer` in `subs.qc`).

| Site | Function | What varies | R rule | P |
|---|---|---|---|---|
| server/weapons/weaponsystem.qc:199 | `CL_Weaponentity_CustomizeEntityForClient` :56 | sets `viewmodelforclient`; always returns false | unchanged (never networked) | none |
| server/player.qc:111 | copies the cefc to the corpse clone | n/a | n/a | none |
| server/portals.qc:653 | `Portal_Customize` :511 | `modelindex` hidden for "independent players" | `if (IS_RECORDER(client)) { this.modelindex = this.savemodelindex; return true; }` | P2 |
| server/spawnpoints.qc:152 | `spawnpoint_customize` :79 | nothing viewer-specific | unchanged | none |
| common/minigames/sv_minigames.qc:149, minigames.qc:103 | `minigame_CheckSend` sv_minigames.qc:118 | members only | unchanged (false for R) | none (see #9) |
| common/wepent.qc:166 | `wepent_customize` | own or spectatee weapon | TRUE for R (5.4) | **P0** |
| sv_onslaught.qc:91 | `ons_CaptureShield_Customize` :43 | per team | `if (IS_RECORDER(client)) return false;` (hide) | P2 |
| common/items/inventory.qh:152 | `Inventory_customize` | own or spectatee | TRUE (5.5) | **P0** |
| sv_ctf.qc:186, :966 | `ctf_Stalemate_Customize` :887 | waypoint, team | `RecorderCustomize` (5.11) | P1 |
| sv_ctf.qc:197 | `ctf_Return_Customize` :154 | carrier only | `RecorderCustomize` | P1 |
| sv_ctf.qc:348 | `ctf_CaptureShield_Customize` :321 | shielded, team | hide from R | P2 |
| sv_ctf.qc:1342 | `ctf_FlagBase_Customize` :1307 | waypoint | `RecorderCustomize` | P1 |
| common/vehicles/sv_vehicles.qc:58 | `AuxiliaryXhair_customize` :35 | own vehicle | `if (IS_RECORDER(client)) return false;` | P2 |
| sv_nexball.qc:633 | `nb_Goal_Customize` :614 | waypoint, team | `RecorderCustomize` | P1 |
| sv_nexball.qc:778 (:720 clears) | `ball_customize` :714 | carrier sees a scaled "viewmodel" ball | R takes the else-branch (third-person): `if (IS_RECORDER(client)) { this.effects &= ~EF_FLAME; this.scale = 1; return true; }` placed after the `!this.owner` block | P2 |
| status_effects.qh:145 | `StatusEffects_customize` | own or spectatee | TRUE (5.6) | **P0** |
| sv_buffs.qc:91 | `buffs_BuffModel_Customize` :10 | own: alpha -1 / no effects; enemy hidden if owner semi-invisible | R: third-person variant, never hidden: `if (IS_RECORDER(client)) { if (!heldbuff) return false; this.effects = EF_FULLBRIGHT | EF_LOWPRECISION; this.alpha = myowner.alpha; return true; }` | P2 |
| sv_buffs.qc:475 | `buff_Customize` :404 | `team_forced` per viewer | R: active variant | P2 |
| sv_nades.qc:356 (clears), :526 | `nade_customize` :455 | own nade alpha -1, no trail | R: else-branch (visible) | P2 |
| waypointsprites.qc:1063 | `WaypointSprite_Customize` :1002 | waypoint | `RecorderCustomize` | P1 |
| common/mapobjects/subs.qc:530 | `LOD_customize` :442 (via `SetCustomizer`, uncustomize `LOD_uncustomize` :467) | picks the LOD `modelindex` from the distance to `client.origin` | `if (IS_RECORDER(client)) { this.modelindex = this.lodmodelindex0; return true; }` placed after the `loddebug` block. R's origin is meaningless (`'0 0 0'` or the freecam start), so without this, map models far from the origin are recorded in their lowest detail | P2 |
| lib/net.qh:206 | `SetCustomizer` (generic wrapper) | n/a | n/a | none |

The "hide from R" rows cannot carry an owner or team. They are legacy E5 entities, or entities whose meaning is purely first-person. Showing them to every POV would be wrong.

---

## 7. `drawonlytoclient` / `nodrawtoclient` / `exteriormodeltoclient` / `viewmodelforclient`

The engine skips these rejections for R. Every user must therefore either be safe to show, or be hidden by QC.

| Site | Entity | CSQC? | Effect with bypass | Action | P |
|---|---|---|---|---|---|
| server/client.qc:175 | clientdata | yes | `ClientData_Send(R)` would hit the assert | 5.3 | **P0** |
| server/client.qc:395 (cleared :724) | observer's player edict (`MDL_Null`, :318) | yes (CSQCModel) | observer csqcmodels reach R with `ISPLAYER_PLAYER` = 0 and a null model, so they are invisible | none. The client excludes slots whose psf lacks `ISPLAYER_PLAYER`, or whose entcs spec state is set, from the POV list | none |
| server/weapons/accuracy.qc:54 | accuracy | yes | gets sent | 5.7 | P1 |
| common/items/inventory.qh:180 | `inventory_store` (delta base) | **not networked** (no SendEntity, no model) | none | none | none |
| status_effects.qh:168 | `statuseffects_store` | not networked | none | none | none |
| common/mutators/mutator/nades/nade/spawn.qc:12 | `nade_spawn_loc` (EF_STARDUST, owner-only marker) | E5 | every player's spawn marker shows in R | when `MVDEMO_RECORDING` at creation, `setcefc(spawnloc, MVDemo_NotRecorder_Customize)` (returns `!IS_RECORDER(client)`) | P2 |
| lib/warpzone/server.qc:163 | `warpzone_teleported` | SendEntity | would rotate the playback view | `return false` for R (#10) | **P0** |
| common/gametypes/gametype/ctf/sv_ctf.qc:2555 (`nodrawtoclient`, cleared :2575) | flag carried while in a vehicle | E5 | flag visible to R | none: correct for third person | none |
| common/vehicles/sv_vehicles.qc:841 (`nodrawtoclient` cleared) | n/a | | | none | none |
| server/client.qc:1385 | chat bubble `exteriormodeltoclient = player`, `setattachment` to the player | E5 | R gets `RENDER_EXTERIORMODEL` = 0 and draws it, so in first-person POV it appears in the face | engine client rule (dependency D8): in a first-person multiview POV, treat E5 entities with `tagentity == pov` as `RENDER_EXTERIORMODEL` | P2 |
| common/mutators/mutator/buffs/sv_buffs.qc:85 | buff model (attached) | E5 | same | D8 | P2 |
| common/vehicles/vehicle/raptor.qc:611 | raptor `tur_head` | E5 | same | D8 | P2 |
| common/mutators/mutator/nades/sv_nades.qc:525 | held nade (not attached; `nade_customize`) | E5 | visible | none | P2 |
| waypointsprites.qc:1040, :21 | waypoint `exteriormodeltoclient = ref` used as "my own" | yes | handled by `mvd_ref` (5.11) | 5.11 | P1 |
| server/weapons/weaponsystem.qc:197 (+:58/:60) | `w_ent`, and its `weaponchild` (the `v_` model attached to the `h_` model, `common/weapons/all.qc:362-369`, which has a model and no cefc) | never networked: cefc false for `w_ent`; `weaponchild` is rejected by the tag-parent rule | none, **provided** the engine keeps the tag-parent rule for R (01 section 6.3 does, for entities without `viewmodelforclient`) | none | none |
| server/weapons/weaponsystem.qc:676 | muzzle flash `flash.viewmodelforclient = actor` (tagged to `w_ent`, which is not networked) | E5 | R gets **every** player's first-person flash. 01 section 6.3 skips the tag-parent rule for entities with `viewmodelforclient`, so the flash arrives tagged to the never-networked `w_ent`: wrong position, drawn as a viewmodel | when `MVDEMO_RECORDING`, `setcefc(flash, MVDemo_NotRecorder_Customize)` in `W_AttachToShotorg` (:662). The third-person `xflash` (:670) is unaffected | **P0** (visual garbage) |
| common/mutators/mutator/nades/sv_nades.qc:543 | `fake_nade` view model | E5 | same as the flash | same customize | P1 |
| common/vehicles/sv_vehicles.qc:344, :857, :995, :1112; spiderbot.qc:477; bumblebee.qc:276, :348 | vehicle HUD models | E5 | same | same customize at each assignment | P1 |
| common/weapons/all.qc:386/:444 | `CL_WeaponEntity_SetModel` on `w_ent` / exterior | not networked as viewmodel | none | none | none |

`MVDemo_NotRecorder_Customize(entity this, entity client) { return !IS_RECORDER(client); }` lives in `server/mvdemo.qc`. It is installed only while recording, so live entities get no extra customize call when `sv_mvdemo 0`.
- Gap: if `mvdemo_start` is issued mid-match, entities created before the start lack it. Flashes are short-lived; vehicle HUD models persist until re-entry. This is acceptable.
- Optional simplification for the engine section: if the engine's R path keeps rejecting **non-CSQC** entities that have `viewmodelforclient` set, this whole row group becomes unnecessary. E5 cannot carry their owner, so they are useless to R anyway. 01's OWNERS record (01 section 6.5, D7) can tell the client the owner, but it cannot fix the dangling tag of the weapon flash. Keep the customize either way.
- The `exteriormodeltoclient` rows (chat bubble, buff model, raptor head) are also covered by 01's OWNERS kind 1, which gives D8 its data.

---

## 8. Every `msg_entity` / MSG_ONE writer

From `grep -rn 'msg_entity\s*='` (61 sites, plus `WRITESPECTATABLE_MSG_ONE` users). Classes:
- **A** (broadcast-equivalent): the same bytes go to every real client.
  - The base stream does not get them today, because R is not a client.
  - Action: move the per-recipient writes into a local helper (or macro) taking no recipient, call it in the loop wrapped in `MVDEMO_NOTEE`, then `if (MVDEMO_CAN_COPY) MVDEMO_TO_RECORDER(helper())`. Playback then shows them in every POV and in freecam, with no duplicate. Without engine tee support (`!mvdemo_have_tee`) no R copy is made (section 1.2), because the per-slot PRIV copies would duplicate it.
- **B** (private per slot): rely on the engine's default PRIV tee.
  - Bots get nothing today: QC skips them with `IS_REAL_CLIENT`.
  - Where the HUD needs it, add `MVDEMO_PRIVONLY(bot, ...)`.
- **C**: irrelevant for demos.
- **J** (join-time state sent per client on connect): R needs it too; see section 10.

| Site | What | Class | Action | P |
|---|---|---|---|---|
| common/effects/all.qc:118-152 (`Send_Effect_Core`, :74) | every networked particle effect (`net_effect`) to every real client except `ignore` (and its spectators) | **A** | Body of the loop becomes `Send_Effect_Write(chan, hide)`. `MVDEMO_NOTEE(FOREACH_CLIENT(...))`, then `if (MVDEMO_CAN_COPY) MVDEMO_TO_RECORDER(...)` once. If `ignore` is NULL the copy uses `WriteHeader(MSG_ONE, net_effect)`. If `ignore` is set it uses `WriteHeader_MVTE(MSG_ONE, etof(ignore), net_effect)` (2.3), so the copy shows in freecam and every POV except `ignore`'s. Users with `ignore`: the exterior muzzle effect (`common/weapons/all.qc:699`, the shooter gets the first-person flash instead), buffs (`sv_buffs.qc:110`), vampire (`sv_vampire.qc:26`). The first draft showed the ignored effect in the shooter's POV too, which doubles the muzzle flash right in front of the camera | **P0** |
| common/effects/qc/gibs.qc:49 | gib splash (`net_gibsplash`) per real client | A | `MVDEMO_NOTEE(FOREACH_CLIENT(...))`; `if (MVDEMO_CAN_COPY) Violence_GibSplash_SendEntity(e, sv_mvdemo_recorder, 0);` (it sets `msg_entity = to` itself, `gibs.qc:12`) | P1 |
| common/effects/qc/casings.qc:22-45 | casings; first-person bit 0x40, PVS filter, `r_drawviewmodel` | A (per-client variant) | NOTEE the loop; copy to R with `casingtype & 0x3F` (third person, not silent, no PVS check) | P2 |
| common/weapons/all.qc:556 `wframe_send` | first-person weapon frame (viewmodel animation) | B | at :558: `if (!IS_REAL_CLIENT(actor)) { if (IS_BOT_CLIENT(actor)) MVDEMO_PRIVONLY(actor, <writes>); return; }` | P1 |
| common/weapons/all.qc:710-718 `W_MuzzleFlash` | first-person muzzle flash to actor and spectators | B | after the loop: `if (IS_BOT_CLIENT(actor)) MVDEMO_PRIVONLY(actor, <writes>)` | P1 |
| server/items/items.qc:513 `Item_NotifyWeapon` (loop :515-519) | weapon pickup HUD (`TE_CSQC_WEAPONPICKUP`) | B | after the loop: `if (IS_BOT_CLIENT(player)) MVDEMO_PRIVONLY(player, { WriteHeader(MSG_ONE, TE_CSQC_WEAPONPICKUP); WriteRegistered(Weapons, MSG_ONE, wep); })` | P1 |
| server/weapons/selection.qc:18 `Send_WeaponComplain` | "weapon unavailable" HUD | B | callers check `IS_REAL_CLIENT`; inside: `if (IS_BOT_CLIENT(e)) { MVDEMO_PRIVONLY(e, ...); return; }` | P2 |
| lib/net.qh:438 `WRITESPECTATABLE_MSG_ONE` (race.qc:237, 365, 629, 655, 688, 1250, 1264) | race and CTS checkpoint HUD | B | in the macro, after the loop: `if (IS_BOT_CLIENT(dst)) MVDEMO_PRIVONLY(dst, statement);`. **Callers return early for bots** (for example `race.qc:233` `if(!IS_REAL_CLIENT(e)) return;`). Each such guard becomes `if (!IS_REAL_CLIENT(e) && !(MVDEMO_RECORDING && IS_BOT_CLIENT(e))) return;`, and that is only safe because the macro sends nothing live to a bot | P1 |
| server/race.qc:337, 585 | race records and rankings to one player (plain MSG_ONE) | B | default tee | P2 |
| server/client.qc:1924 (`SetSpectatee_status` race init) | spectator race HUD | B | default tee (spectator slots only) | P2 |
| server/client.qc:306, :871, :1894 | `svc_setview` to self or spectatee | B | default tee; **the client never applies a PRIV setview** (approved) | none |
| common/vehicles/sv_vehicles.qc:83 (`CSQCVehicleSetup`), :798, :1048; bumblebee.qc:224, :352 | vehicle HUD setup, `svc_setviewport`, `svc_setviewangles` | B | default tee; never apply PRIV setview or setangle | P2 |
| common/vehicles/vehicle/raptor.qc:420 | missile alarm sound | B | default | P2 |
| common/sounds/all.qc:118 `play2` | private UI sounds | B | default | P2 |
| common/effects/qc/globalsound.qc:359, :369 (last attacker), :388/:392 (team radio), :429/:435 (taunts), :444 (player sound) | voice and player sounds | B (taunts are A-ish) | default tee; taunts: R copy with `cl_autotaunt = 1` semantics and NOTEE | P2 |
| server/items/items.qc:304 | item respawn countdown sound to players who can see the sprite | B | default | P2 |
| server/weapons/tracing.qc:319-328 (`msg_entity` :325) | vortex whoosh at each client's nearest point | B (positional per viewer) | default | P2 |
| common/gametypes/gametype/onslaught/sv_onslaught.qc:1034 | generator alarm to team | B | default | P2 |
| common/gametypes/gametype/ctf/sv_ctf.qc:97 `ctf_FakeTimeLimit` | raw `svc_updatestat` `STAT_TIMELIMIT` to one player | B | default. The client must apply PRIV `svc_updatestat` only into `cl.mvstats[slot]` (engine client section) | P2 |
| common/mapobjects/target/speaker.qc:29, target/music.qc:65/:69 | activator-only sound or music | B | default | P2 |
| common/mapobjects/func/rotating.qc:49, breakable.qc:192, vectormamamam.qc:127 (`init_for_player`) | ambient looping sounds per connecting client | **J** | section 10 | P1 |
| common/mutators/mutator/itemstime/itemstime.qc:9 `IT_Write` (`msg_entity` :12; +`Item_ItemsTime_SetTimesForAllPlayers` :122-127) | item respawn timers for spectators/observers (or all in warmup or with `sv_itemstime 2`) | J + A-ish | `IT_Write`: `if (!IS_REAL_CLIENT(e) && !IS_RECORDER(e)) return;`; `Item_ItemsTime_SetTimesForAllPlayers` (:122): add `if (MVDEMO_RECORDING) Item_ItemsTime_SetTimesForPlayer(sv_mvdemo_recorder);`; section 10 for join. The updates are idempotent, so the duplicate PRIV copy is harmless | P2 |
| server/client.qc:901 (`ClientInit_SendEntity`), common/weapons/all.qh:113 (`W_PROP_reload`) | init registries and weapon props | J (via entity) | 5.2 | **P0** |
| common/weapons/weapon/tuba.qc:207, common/effects/qc/gibs.qc:12, common/debug.qh:45 | `msg_entity = to` inside a SendEntity | n/a | covered by the table in section 4 | none |
| common/net_notice.qc:23, server/command/vote.qc:969/1065/1246/1330 | `sv_notice` and vote replies | B | default | P2 |
| server/intermission.qc:535 | `svc_intermission` per client | C (after the MatchEnd stop) | none | none |
| common/mapvoting/net.qc:344, sv_mapvoting.qc:495 | map vote pictures | C | none | none |
| common/ent_cs.qc:284 | inside `#if 0` | C | none | none |

Writes added for R use only formats that already exist, so playback needs no new reader.

---

## 9. sprint, centerprint, stuffcmd

- **Engine tee.** `VM_SV_sprint`, `VM_SV_centerprint` and `VM_SV_stuffcmd` (`svvm_cmds.c:374/416/960`) bypass `WriteDest` and return early for bots (`:399`, `:433`). The engine section must tee them **before** the bot early return, so that bot POVs get chat and centerprints. This is the meaning of `MVDEMO_TEE_DEFAULT` for bots (section 1.1).
- **Chat privacy** (`server/chat.qc:27` `Say`; the delivery block is :280-358):
  - Muted sender (`ret < 0`, :283-288): the fake echo `sprint(source, sourcemsgstr)` contains the text. If `privatesay`, wrap the branch in `MVDEMO_NOTEE` unless `autocvar_sv_mvdemo_record_tells`, same as the next item.
  - Private `tell` branch (:289-303): wrap the **whole** branch, including the sender's own echo `sprint(source, sourcemsgstr)` at :291, in `MVDEMO_NOTEE`, unless `autocvar_sv_mvdemo_record_tells` (new, default **0**). Tells must not end up in a downloadable file. The branch contains `return -1` (:297), so it cannot sit inside the macro (section 1.2). Instead set and restore the mode by hand around it: `float mv_tee = sv_mvdemo_tee; if (MVDEMO_CAN_COPY && !autocvar_sv_mvdemo_record_tells) sv_mvdemo_tee = MVDEMO_TEE_NONE;` before the branch, and restore it at the `return -1` and at the end.
  - Team chat (:317-333): NOTEE unless `autocvar_sv_mvdemo_record_teamchat` (new, default **1**). With the default, each real teammate's slot gets a PRIV copy. Bots receive no team chat live, so bot POVs show none.
  - Minigame chat (:304-316) and spectator chat (:333-344): NOTEE always (P2).
  - Public chat (:345-358): NOTEE both the sender echo `sprint(source, sourcemsgstr)` (:349) and the `FOREACH_CLIENT` loop (:353-358). Then add one base-stream copy, without needing sprint-to-R support in the engine:
    `if (MVDEMO_CAN_COPY) MVDEMO_TO_RECORDER({ WriteByte(MSG_ONE, SVC_PRINT); WriteString(MSG_ONE, msgstr); })`.
    Define `const int SVC_PRINT = 8;` in `server/mvdemo.qh`, next to the existing `SVC_SETVIEW` precedent (`server/client.qh:333`). It is the DP protocol constant and is not networked as a registry. Public chat then shows once in every POV and in freecam. The first draft left the sender echo teed, which showed the line twice in the sender's POV. Per-recipient `ignore` lists are not applied to the base copy (POV is a spectator view). P1.
  - This resolves 01 D9 ("QC must not additionally sprint the same text to R"): every site that copies to R suppresses the per-slot tees with NOTEE.
- **centerprint builtin users** (`compat/quake3.qc:225/245`, `sv_assault.qc:76`, `sv_cmd.qc:138`, `target/items.qc:29`, `trigger/keylock.qc:76`, `misc/keys.qc:89`, `triggers.qc:276`): trigger messages to the activator. Default PRIV. P2.
- **stuffcmd** (43 sites, for example `server/client.qc:1004-1219`, `intermission.qc:481-533`, race/cts `cl_movecliptokeyboard`, vehicles `cl_eventchase_vehicle`): recorded as PRIV by default.
  - **The playback client must never execute PRIV stuffcmd payloads** (security: `quit`, `bind`, `set`). This is a hard requirement for the client section.
  - The QC side has nothing to do. `stuffcmd(R, …)` is never called.

---

## 10. Join-time state sent through MSG_ONE (class J) and `MVDemo_RecorderJoin`

A KEY is "what a fresh client would get on join". Some of that state is pushed by QC in `ClientConnect` (`server/client.qc:1146`) through MSG_ONE, not through entities. R never connects. QC therefore provides the engine callback (in `server/mvdemo.qc`, name and signature from 01 section 3.5):

```c
void MVDemo_RecorderJoin(entity r, float iskeyframe)
{
	if (!r || r != sv_mvdemo_recorder) return;
	if (!iskeyframe)
	{
		++mvdemo_session;                       // new file: empty recorder delta bases (5.5, 5.11)
		MVDemo_PlaceRecorder(r);                // optional freecam start, see below
	}
	GlobalStats_update(r);                      // 10.1; R's stats are read right after this call
	// ambient looping sounds (same as client.qc:1234-1237 for a connecting client)
	IL_EACH(g_initforplayer, it.init_for_player, it.init_for_player(it, r));
	// item respawn timers
	if (autocvar_sv_itemstime) Item_ItemsTime_SetTimesForPlayer(r);
	// gore setting, as FixClientCvars does (client.qc:1005-1006); settemp is reverted on disconnect
	if (autocvar_sv_gentle) MVDEMO_TO_RECORDER({ WriteByte(MSG_ONE, SVC_STUFFTEXT); WriteString(MSG_ONE, "cl_cmd settemp cl_gentle 1\n"); });
}
```
- The three `init_for_player` functions (`func/rotating.qc:45`, `func/breakable.qc:188`, `func/vectormamamam.qc:123`) check `IS_REAL_CLIENT(player)`. Change each to `(IS_REAL_CLIENT(player) || IS_RECORDER(player))`.
- With `iskeyframe = 1` the engine routes these MSG_ONE writes into the KEY buffer, so a seek restores the ambient sounds.
- **Base-stream stufftext is executed by every playback client**, stock or patched (it is not PRIV). R's join therefore stuffs only the harmless `cl_cmd settemp cl_gentle 1`. It does not replay `cmd clientversion`, `_teams_available`, `cl_jumpspeedcap_*`, `cl_shootfromfixedorigin` or the quickmenu file (`client.qc:1004-1219`). Those are prediction or menu settings that do not matter for playback. 01 D10 asked for them, and they are declined here. `SVC_STUFFTEXT` is 9; define it next to `SVC_PRINT` in `server/mvdemo.qh`.
- `MVDemo_PlaceRecorder(r)` (P2): assign `r.origin`/`r.angles` from the first `info_intermission`, else the first spawn point, by **plain field assignment** (no `setorigin`, so R is never linked into the world). 01 uses R's `angles` for the join `svc_setangle` and R's origin only for E5 priority, so this gives stock players a sensible first view.
- Not replayed (P2): `target_music` current track, race record tables, and `CSQCVehicleSetup`. These are per player and arrive through PRIV when they change.

### 10.1 Recorder stats (P0 for freecam and stock playback)

Xonotic's global HUD stats (`TIMELIMIT`, `FRAGLIMIT`, `GAMESTARTTIME`, `WARMUP_TIMELIMIT`, `ROUNDSTARTTIME`, `GAME_STOPPED`, `MOVEVARS_TICRATE`, `MOVEVARS_TIMESCALE`, ...) are `REGISTER_STAT` with an expression (`lib/stats.qh:176-191`, `common/stats.qh:95-128`, `:416-428`). They are copied into each **client** every frame by `GlobalStats_update(it)` in `StartFrame` (`server/main.qc:376-383`). R is not in `FOREACH_CLIENT`, so its stat fields stay 0. The engine sends R's stats in every base DGRAM (01 section 10 step 5) and KEY, and the client uses them in freecam (pov 0) and on stock engines. Without a fix the match timer and warmup display are wrong there. `CSQC_Ent_Update` also computes `serverdeltatime = STAT(MOVEVARS_TICRATE) * STAT(MOVEVARS_TIMESCALE)` = 0 (`client/main.qc:892`).

Fix: in `StartFrame`, right after the `FOREACH_CLIENT` loop that ends at `server/main.qc:383`:
```c
	if (MVDEMO_RECORDING) GlobalStats_update(sv_mvdemo_recorder);
```
- `GlobalStats_update` only assigns fields on its argument. Two expressions take `this`: `W_WeaponRateFactor(this)` (`server/weapons/weaponsystem.qc:33`, mutator hook `WeaponRateFactor`) and `this.multijump_count`. Both only read R. T4 covers mutators that might assume a player.
- Per-player movement stats (`Physics_UpdateStats`, `common/physics/player.qc:44`) are **not** computed for R. That function fires `PlayerPhysics_UpdateStats` hooks that assume a player, and the values only matter for prediction, which never runs in playback.
- The early returns in `StartFrame` (`RedirectionThink`, `ReadyRestart`) skip one update. The values are a frame stale at worst.

## 11. Items, scoreboard, minigames, spectators and observers

- **Items** (`ItemSend`, server/items/items.qc:32): no viewer dependency and no cefc. Culling (`docull` at :1252) is off for R. Nothing to do. Item respawn timers: section 8 (itemstime). Weapon pickup HUD: section 8.
- **Scoreboard**: 5.10. `ENT_CLIENT_SCORES` / `TEAMSCORES` / `ELIMINATEDPLAYERS` do not depend on the viewer. Per-player "ready" comes through the Nagger bitmap (#19).
- **Minigames**: hidden from R (#9). In-game minigame chat is NOTEE.
- **Spectators and observers**:
  - R is not a client, so it is never counted by `FOREACH_CLIENT`, `CountSpectators` (`server/client.qc:99`), team balance or `player_count`. It never appears in `SpectateNext`/`SpectatePrev` (`find(classname, STR_PLAYER)`; R's classname is `mvdemo_recorder`).
  - Spectator and observer clients' own HUD entities (clientdata, accuracy, statuseffects) also reach R, tagged with their entnum. The client ignores them unless the POV list includes that slot, and the approved design limits the POV list to playing slots.
  - `.clientcamera` (onslaught, sv_onslaught.qc:910) is per client and never set on R.
- **Bots** are included everywhere above: clientdata, wepent, inventory, statuseffects, accuracy and entcs all exist for bots, and notifications are covered by 5.9 (b) and the CHOICE summary copy (c). PRIV-only copies cover the private temp entities in section 8 (only with engine tee support, 1.2). Notifications that callers skip for bots before calling `Send_Notification` (`IS_REAL_CLIENT` checks at call sites) do not exist for bot POVs. This is a documented deviation, not audited per call site.
- **`IS_FAKE_CLIENT` callers**: `StartFrame` runs `sys_phys_update`, `PlayerPreThink` and `PlayerPostThink` for `FOREACH_CLIENT(IS_FAKE_CLIENT(it))` (`server/main.qc:303-309`, `:380-381`). `FOREACH_CLIENT` requires `IS_CLIENT` (`server/utils.qh:52`), so R, which lacks `FL_CLIENT`, is never iterated there. The engine must therefore never set `FL_CLIENT` on R.

---

## 12. MatchEnd: stop, announce, and `mvdemo_list`

New files: `server/mvdemo.qc` and `server/mvdemo.qh`, plus `common/mvdemo.qh` and the client file `client/mvdemo_slots.qc`. Run `qcsrc/tools/genmod.sh` so that `server/_mod.inc`/`_mod.qh`, `common/_mod.*` and `client/_mod.*` pick them up.

Builtin availability: every call to `mvdemo_command` / `mvdemo_recorder` is guarded by `mvdemo_have_ext`. It is set once in `spawnfunc(worldspawn)` right after `matchid` is assigned (`server/world.qc:958`): `mvdemo_have_ext = checkextension("DP_SV_MVDEMO");`. Calling an unimplemented builtin is a VM error.

Match id (01 D11), directly after that line:
```c
	if (mvdemo_have_ext) mvdemo_command("setmatchid", matchid);
```
`matchid` has at most 64 chars, ASCII 33-126 without `: ; ' " \ $` (`server/world.qc:953-958`). The engine maps anything outside `[A-Za-z0-9._-]` to `_` and truncates to 48 (01 section 13.2).

New server cvars (QC `AUTOCVAR`s with these defaults, also listed in `xonotic-server.cfg` in the data repo root; none is networked):

| cvar | default | meaning |
|---|---|---|
| `sv_mvdemo_tail` | 3 | seconds after `MatchEnd` before stopping, so the final scoreboard and winner announcement are recorded. Clamped to `sv_mapchange_delay - 1` (`server/world.qh:23`) |
| `sv_mvdemo_announce` | 1 | tell clients where the file is after it closes |
| `sv_mvdemo_url` | `""` | optional HTTP prefix; if set, the announce carries `<prefix><basename>` as the curl URL |
| `sv_mvdemo_record_tells` | 0 | section 9 |
| `sv_mvdemo_record_teamchat` | 1 | section 9 |
| `sv_mvdemo_record_accuracy` | 1 | 0 never, 1 follow the share rule, 2 always (5.7) |
| `sv_mvdemo_list_max` | 20 | entries printed by `cmd mvdemo_list` |

Code:
```c
float  mvdemo_stop_at;          // 0 = nothing scheduled
string mvdemo_closing;          // strzone'd path returned by "stop"; "" = not waiting
string mvdemo_last_announced;   // strzone'd, for late joiners during intermission
float  mvdemo_last_size;        // KiB (rounded up), 0 = unknown

void MVDemo_MatchEnd()          // call at server/world.qc:1470, right after MUTATOR_CALLHOOK(MatchEnd)
{
	if (!MVDEMO_RECORDING || !mvdemo_have_ext) return;
	mvdemo_stop_at = time + bound(0, autocvar_sv_mvdemo_tail, max(0, autocvar_sv_mapchange_delay - 1));
}

void MVDemo_Frame()             // call in StartFrame right after `serverframetime = frametime;` (server/main.qc:315),
{                               // i.e. before the RedirectionThink / ReadyRestart early returns
	if (mvdemo_stop_at && time >= mvdemo_stop_at)
	{
		mvdemo_stop_at = 0;
		if (MVDEMO_RECORDING)
			strcpy(mvdemo_closing, mvdemo_command("stop", ""));   // deferred: closed at the end of this frame's SV_MVDemo_Frame
	}
	if (mvdemo_closing != "" && !MVDEMO_RECORDING)               // engine cleared the global = file closed (1.1 req. 4)
	{
		string f = mvdemo_closing;
		if (autocvar_sv_mvdemo_announce && MVDemo_SafePath(f))
		{
			strcpy(mvdemo_last_announced, f);
			mvdemo_last_size = stof(mvdemo_command("lastsize", ""));  // KiB, "" -> 0 = unknown
			FOREACH_CLIENT(IS_REAL_CLIENT(it), MVDemo_AnnounceTo(it));
		}
		strfree(mvdemo_closing);
	}
	// sanity checks from 1.2 and 13.2
}

bool MVDemo_SafePath(string f)   // prevents stuffcmd injection: [A-Za-z0-9._/-] only, prefix sv_mvdemo_dir + "/",
                                 // suffix ".dem", no "..", length <= 200 (same rules as 04 section 17.1)
void MVDemo_AnnounceTo(entity cl)
{
	string url = "-";
	if (autocvar_sv_mvdemo_url != "")
	{
		url = strcat(autocvar_sv_mvdemo_url, substring(mvdemo_last_announced, strlen(cvar_string("sv_mvdemo_dir")) + 1, -1));
		if (!MVDemo_SafeURL(url)) url = "-";   // 04 section 17.1 url charset; no ; " $ whitespace
	}
	stuffcmd(cl, sprintf("\ncl_cmd mvdemo_announce %s %d %s\n", mvdemo_last_announced, mvdemo_last_size, url));
}
```
- The announce format is 04's (04 section 17.1): `<kib>` is the size in KiB rounded up. The client validates again before it builds the `mvdemo_download` alias, prints the message and handles autodownload. QC no longer sends `set _mvdemo_file` or a `sprint`; the client prints. A size of 0 means unknown; 04 then autodownloads only when a URL was announced (04 section 17.1).
- Late joiners during intermission: at the end of `ClientConnect` (`server/client.qc:1146`), call `if (intermission_running && mvdemo_last_announced != "" && IS_REAL_CLIENT(this)) MVDemo_AnnounceTo(this);`.
- The `stuffcmd` runs after the file closed and R was freed, so it is never recorded.
- `Kill_Notification(... MSG_CENTER ...)` at `world.qc:1444` and the winner `bprint`s at `:1451-1463` are still recorded (inside the tail), which is correct. `bprint` reaches the file through 01's `SV_BroadcastPrint` tee (01 section 7.3).
- Matches that end without `MatchEnd` (`gotomap`, `endmatch` votes, server shutdown) are closed by the engine in `SV_SpawnServer` / `SV_Shutdown` (01 section 12.1) with no announce. That is by design.
- Warmup: with `sv_mvdemo 1` the engine starts recording at map load, so the file contains warmup + match. `ReadyRestart` keeps recording (same map, 01 section 18), and every recorder store survives correctly because the restart deletes and recreates the networked objects. Match-only files are a possible follow-up (QC "stop" at `ReadyRestart_force` + "start" on the next frame). They are not part of this MR, because the leftover warmup file would need an engine "discard" command.

`cmd mvdemo_list` in `server/command/cmd.qc`:
- Add after :1111 (`mv_getpicture`), keeping alphabetical order (`_` sorts before `d`; the registry is sorted anyway, `server/command/reg.qh:23`): `CLIENT_COMMAND(mvdemo_list, "List multiview demos available for download") { ClientCommand_mvdemo_list(caller, request); }`.
```c
.float mvdemo_list_time;
void ClientCommand_mvdemo_list(entity caller, int request)
{
	switch (request)
	{
		case CMD_REQUEST_COMMAND:
		{
			if (time < caller.mvdemo_list_time) return;           // flood guard
			caller.mvdemo_list_time = time + 2;
			if (!cvar("sv_allowdownloads_mvdemo")) { sprint(caller, "Multiview demo downloads are disabled on this server.\n"); return; }
			string dir = cvar_string("sv_mvdemo_dir");           // engine cvar, default "demos/mv"
			string cur = (MVDEMO_RECORDING && mvdemo_have_ext) ? mvdemo_command("status", "") : "";
			int h = search_begin(strcat(dir, "/*.dem"), true, true);
			if (h < 0) { sprint(caller, "No multiview demos.\n"); return; }
			int n = search_getsize(h), first = max(0, n - autocvar_sv_mvdemo_list_max);
			for (int i = n - 1; i >= first; --i)                   // default names start with the date: newest first
			{
				string fn = search_getfilename(h, i);
				if (fn == cur) sprint(caller, sprintf("^3%s^7  (recording)\n", fn));
				else sprint(caller, sprintf("^3%s^7  (download %s)\n", fn, fn));
			}
			search_end(h);
			return;
		}
		default:
		case CMD_REQUEST_USAGE:
			sprint(caller, "\nUsage:^3 cmd mvdemo_list\n  Lists the newest multiview demos on this server.\n");
			return;
	}
}
```
- "Newest first" holds only for the default `sv_mvdemo_nameformat` `%Y-%m-%d_%H-%M-%S` (01 section 3.1). With a custom format the order is alphabetical. That is documented in the command help.
- `CLIENT_COMMANDS` holds 64 entries (`reg.qh:21`) and about 23 server-side ones are used (22 in `cmd.qc` plus `weapon_find`, `common/weapons/all.qc:589`), so there is room.

## 13. `sv_mvdemo 0` produces byte-identical live output

Byte-identical here means: same bytes sent to every live client, compared with the same tree before this MR, under the same deterministic inputs.

Two things differ by construction and are excluded from the comparison:
- the csprogs file contents and its `csqc_progname`/`csqc_progcrc`/`csqc_progsize` stufftexts, because the client QC changed;
- nothing else.

### 13.1 Construction rules (enforced in review)
1. Every new `Write*` call, `setcefc`, `SendFlags |=`, `spawn`/`NEW`, `Send_Notification` and loop sits behind `IS_RECORDER(x)`, `MVDEMO_RECORDING` or `MVDEMO_KEYFRAME`. All three are false while `sv_mvdemo_recorder == world`.
2. Refactors on the live path keep the exact write sequence:
   - `Inventory_Write` → `_Ex(…, true)`;
   - `StatusEffects_Write` → `_Ex(…, true)`;
   - `Net_Write_Notification` gate (`nent_mv_only` is false on every live-created entity);
   - `ClientInit_SendEntity` (`W_PROP_reloader.nextthink` restore only for R);
   - `Send_Effect_Core` / `Violence_GibSplash_At` loop-body helpers (same bytes, same order);
   - `ClientData_Send` restructure;
   - `SpawnEvent_Send` restructure (header after the branch decision; same bytes);
   - `damagetext` restructure.
3. Assignments to `sv_mvdemo_tee` only happen inside `if (MVDEMO_RECORDING)`. They would not reach the wire anyway.
3a. Calls added on every path regardless of recording: `checkextension("DP_SV_MVDEMO")` / `("DP_SV_MVDEMO_TEE")` and `mvdemo_command("setmatchid", matchid)` in worldspawn, and `MVDemo_Frame()` in `StartFrame`. None of them writes to the network, consumes `random()`, or spawns an edict.
4. Section 2.4: no networked registry changes, no new mutator, no new precache, and no entity spawned at map start. Edict numbering is unchanged, so `WriteEntity` values are unchanged. (This is why the MV marking is a prefix byte and not 04's first-draft `_MV` linked ids: those would renumber every `LinkedEntities` id on the live wire.)
5. Client-only changes (5.1, readers, the HUD panel) never reach the server's output. A new **client-only** registry (for example a HUD panel) is fine. A **shared** registry must not gain client-only entries, because `Registry_check` would fatal.

### 13.2 Verification
- **Registry fingerprint test.** Start the server with `developer 1` and `sv_mvdemo 0`, connect one client, and capture the `registry` temp-entity strings (`lib/registry_net.qh:18-24`). They are equal on the old and new builds when all `REGISTRY_HASH` values match.
- **Inertness counter.** In developer builds, `MVDemo_Frame` checks a QC global `mvdemo_mvwrites_live`. It is incremented whenever an MV branch executes while `!MVDEMO_RECORDING`, which can only happen through a bug, and it must stay 0. Assert it in the harness log.
- **Client assert.** The 2.3 `LOG_FATAL` on any prefix outside `isdemo()`.
- **Wire diff.** In a test harness:
  - run old and new dedicated servers with `sv_mvdemo 0`, `+host_framerate 0.015625`, `bot_number 0`, two scripted offscreen clients replaying the same `altest_*.cfg`, and `sv_autodemo_perclient 1`;
  - strip `svc_time`, `csqc_prog*` stufftexts and download data from each per-client server demo;
  - the CSQC entity payloads must be identical. The comparison script must report the first differing record.
  - If scheduling jitter makes this flaky, compare the per-entity-type byte histograms from `ENTITYSIZEPROFILING` instead.

---

## 14. Edge cases

1. **Join, leave and slot reuse.**
   - Every MV block carries the owner's entnum. A slot reused by a new player gets new CSQC entities: the server deletes and recreates clientdata, inventory, statuseffects, wepent, accuracy and entcs, so the client's `entremove` clears the store references.
   - The client also calls `MVD_SlotReset(entnum)` on the ROSTER generation bump (engine POV/ROSTER records). This clears stale ClientData and accuracy that have no entity lifetime of their own.
2. **Bots.** No netconnection; covered in 11. `MVDEMO_PRIVONLY` with a bot `msg_entity` needs the engine's PRIV-only scratch path (dependency D3).
3. **Recording starts mid-match** (`mvdemo_start`):
   - the engine sends R a full CSQC resend;
   - `MVDemo_RecorderJoin(R, 0)` bumps `mvdemo_session` and replays join state;
   - legacy "hide from R" customizes are missing on entities created earlier (section 7).
4. **Map change.**
   - The engine closes the file in `SV_SpawnServer`. The QC tail is clamped below `sv_mapchange_delay`.
   - `mvdemo_stop_at` and `mvdemo_closing` are plain globals and reset with the new progs instance.
   - If the map changes before the close is observed, the announce is skipped (by design).
5. **Crash-truncated file.** No QC impact. Notifications and scores re-sync from the next KEY.
6. **`maxclients` up to 255.**
   - Owner entnums fit in `u8`. Non-client references (waypoint `ref`, damagetext attacker) use `u16`. Notification recipient and waypoint owner are written as `u8` with 0 for non-clients; their team byte carries the rest.
   - Waypoint masks are at most 32 bytes (+1 length byte) and QC holds them in 11 × 24-bit ints.
   - CPU: `WaypointSprite_RecorderCustomize` calls the waypoint's customize once per client per waypoint per recorded tick (about 50 waypoints × 255 clients = 12750 calls in the worst case). Measure it in T18. If it is too slow, evaluate the masks every 4th tick and on `SendFlags & 1`.
   - `mvd_slot[255]`.
   - None of this depends on `cl.realplayerentity`, thanks to 5.1.
7. **NET_MAXMESSAGE.**
   - The largest single MV-tagged CSQC message is a KEY ClientInit: registry hashes and W_PROP go through MSG_ONE into R's reliable buffer, not the entity message.
   - The largest entity message is waypoint + MV block, at most 72 + payload bytes.
   - Splitting is the engine's job; QC writes no message larger than its live counterpart plus 72 bytes. The KEY's MSG_ONE burst (ClientInit) must fit 01's `keyrel` (T19).
8. **Stock engine playing the base stream.**
   - It skips MV records but uses the embedded csprogs, which detect `mvd_stream` via the prefix (5.2).
   - CSQC sees no `cl_demo_*` multiview cvars from the engine. It should fall back to freecam semantics (`spectatee_status = -1`, POV 0): HUD panels hide, notifications show ALL and ALL_EXCEPT, waypoints are unfiltered. This avoids a confusing HUD made from R's empty stats.
9. **R freed or replaced** while QC holds no references: QC stores R only in the engine global, so nothing goes stale.
10. **`sv_mvdemo_tee` left non-zero** by a QC error mid-macro: the engine resets it every frame (1.1). The macros must not contain non-local exits (1.2).
11. **Stop and start on the same map** (`mvdemo_stop` + `mvdemo_start`, or a size-limit stop followed by a manual start): `mvdemo_session` makes every QC delta base and waypoint `_sent` mask start empty (5.5, 5.11). Without it, the new file would miss unchanged inventory items.
12. **Base pass and KEY pass in the same frame**: every R-path function is idempotent under a repeat with `sv_mvdemo_keyframe = 1` (2.2). The checked list: Inventory, StatusEffects, waypoint masks, ClientInit/W_PROP, entcs, wepent, CSQCModel.
13. **Engine without tee support** (`!mvdemo_have_tee`): class A sites make no R copy, `MVDEMO_PRIVONLY` does nothing, and chat NOTEE has no effect. The file is then missing effects and gibs in freecam and bot private HUD events, but live play is never affected.

---

## 15. Tests (QC-side)

| # | Test | Pass condition |
|---|---|---|
| T1 | Registry fingerprint (13.2), `sv_mvdemo 0` | all registry hashes equal between the old and new builds |
| T2 | Inertness: 10-minute bot match with `sv_mvdemo 0`, developer build | `mvdemo_mvwrites_live == 0`; no "MV prefix in live stream" fatal on two connected offscreen clients |
| T3 | Wire diff (13.2) | identical CSQC payloads, or identical histograms |
| T4 | No QC errors with R: 6 bots plus 2 clients, `sv_mvdemo 1`, gametypes dm, ctf, ca, kh, race, nb, ons, survival | server log has no `assertion failed`, `NULL pointer`, `CS(` or `runaway` lines |
| T5 | CSQCModel parse | test engine build that writes the join `svc_setview` with a player's entnum instead of R: no "Last message not fully parsed" or `CSQC_Ent_Update` fatal (requires `NDEBUG` off for guard markers) |
| T6 | POV HUD parity | for a real client C also recording `sv_autodemo_perclient`, sample its HUD every 1 s: health, armor, ammo, active weapon (`viewmodels[0].activeweapon`), powerup timers (`g_statuseffects`), inventory counts, zoom, accuracy. Compare with the multiview playback of C's slot at the same `sv.time`. Equal within one tick |
| T7 | Bot POV | a bot's wepent/inventory/statuseffects stores are populated; `wframe` PRIV records exist for the bot slot |
| T8 | Notifications | a NOTIF_ONE centerprint to player A shows only with POV = A; a kill-feed ALL message shows in every POV and in freecam; a broadcast `MSG_CHOICE` appears exactly once in freecam and in every POV (summary copy), and the per-recipient copies are absent from the file; the server console prints each CHOICE line once |
| T9 | Effects | the number of `net_effect` temp entities in the base stream equals the number in a live spectator's stream, within PVS (PVS off for both); no duplicates when a POV is selected; the shooter's exterior muzzle effect is absent in the shooter's POV and present in every other POV and freecam (TE prefix 255) |
| T10 | Waypoints (ctf) | the enemy flag carrier sprite is visible only for POVs of the other team; `ctf_Return` sprite only for the carrier POV; masks update within one frame of a team change |
| T11 | Muzzle flashes | in POV and freecam playback, no foreign viewmodel-attached flashes (screenshot diff in a scripted firefight) |
| T12 | KEY freshness | `demo_seek` to a KEY, then compare the inventory, statuseffects and clientdata stores with linear playback at the same time: equal. Live R deltas after the KEY are unaffected (inventory never "skips" a change) |
| T13 | Slot reuse | kick a bot and add a new one into the same entnum mid-match: the new POV starts with empty stores; no data from the previous occupant |
| T14 | MatchEnd | `timelimit 1`: the file closes `sv_mvdemo_tail` seconds after `MatchEnd`; every real client receives `cl_cmd mvdemo_announce <path> <kib> -` with `<kib>` = `ceil(filesize/1024)`; a client connecting during intermission also gets it; with `sv_mapchange_delay 2` the tail is clamped to 1 s; a path with a forbidden character is never announced |
| T15 | `mvdemo_list` | lists the newest entries first; marks the file being recorded; respects `sv_allowdownloads_mvdemo 0`; flood guard |
| T16 | Chat privacy | `tell` text (also from a muted sender, and the sender's own echo) is absent from the file (`strings` + grep) with default cvars; team chat present only in that team's PRIV slots; a public line appears once in the base stream and in no PRIV record |
| T17 | Mid-match `mvdemo_start` | ambient `func_rotating` sounds present in the base stream after start; no QC errors |
| T18 | maxclients 255 | `maxclients 255` with 64 bots: waypoint mask bytes = 32; owner bytes correct for entnum > 128; log the time spent in `WaypointSprite_RecorderCustomize` per tick |
| T19 | KEY ClientInit size | log the size of the MSG_ONE burst `ClientInit_SendEntity` writes to `keyrel` in a KEY; it is below 01's `keyrel` capacity with margin; after a seek the weapon properties (`W_PROP`) on the client equal linear playback |
| T20 | W_PROP not starved | recording with `sv_mvdemo_keyframe_interval 5`, change a `g_balance_*` cvar mid-match: a live client receives the `W_PROP_reload(MSG_ALL)` within `w_prop_interval` + 1 s |
| T21 | Restart on the same map | `mvdemo_stop`, then `mvdemo_start` 10 s later: in the second file the first Inventory/StatusEffects message per player carries every non-zero item; the waypoint masks are present in the first send |
| T22 | Freecam stats | in freecam (and on a stock engine) playback of a timelimit match, `STAT(TIMELIMIT)`, `STAT(GAMESTARTTIME)` and `STAT(MOVEVARS_TICRATE)` are non-zero and the HUD timer matches a live spectator's |
| T23 | No tee support | engine build without `DP_SV_MVDEMO_TEE`, 4 bots + 2 humans, recording: the humans' per-client demos show no bot `wframe`/`w_muzzleflash`/weapon-pickup temp entities (live play unaffected) |

---

## 16. Cross-section dependencies (other sections must agree)

Status column: **conflict** = the current draft of that section disagrees and must change; **ok** = already compatible; **new** = a requirement not yet in that section.

| ID | Owner section | Requirement | Status |
|---|---|---|---|
| D1 | 01 engine server | Keep builtins `#644`/`#645` and callback `MVDemo_RecorderJoin(entity, float)` as in 01 section 3.5. **Add** the three globals of 1.1: `sv_mvdemo_recorder` (set before the join callback, cleared in `MVD_StopNow` step 5 after the file is closed), `sv_mvdemo_keyframe` (1 exactly while `mvd.inkey`), `sv_mvdemo_tee`. **Add** `mvdemo_command("lastsize")`. Add a sub-extension string `DP_SV_MVDEMO_TEE` once the tee modes work. R is a non-client edict (`etof > maxclients`), classname `mvdemo_recorder`, reused as the viewer of the `key` pseudo-client | ok (01 sections 3.5 `lastsize` in KiB, 3.6 globals, 9.0 tee modes) |
| D2 | 01 engine server | `WriteDest`: `msg_entity == R` goes to R's base stream, or to `keyrel` while in a KEY, before the non-client fallback (`svvm_cmds.c:1471`). R's reliable bytes precede R's datagram | ok (01 sections 9.1, 9.6, 10 step 6) |
| D3 | 01 engine server | Tee modes. 0: real-client MSG_ONE/sprint/centerprint/stuffcmd are PRIV-copied (01 as written). For a **bot** target, sprint/centerprint/stuffcmd are PRIV-copied, but MSG_ONE is **not**, because the live `sv.reliable_datagram` fallback already puts it in the base stream (this removes 01 D8's double). 1: no PRIV copy. 2: PRIV only, with **no live write and no reliable_datagram fallback**, valid for bots and real clients. Reset to 0 at the start of every `SV_Physics`. Tee sprint/centerprint/stuffcmd before the bot early returns | ok (01 section 9.0-9.3, 7.4; test T30) |
| D4 | 01 engine server | Keep calling `customizeentityforclient` for R and honour FALSE. Skip only the PVS/trace/drawonly/nodraw/viewmodel rejections. Keep the tag-parent rule for entities without `viewmodelforclient` (hides `weaponchild`) | ok (01 section 6.3) |
| D5 | 01 engine server | R participates in the CSQC SendFlags fan-out, including the re-run after customize (`sv_send.c:880`, `:692-694`) | ok (01 section 6.1) |
| D6 | 04 client QC | Use the **prefix byte 0** (2.3) instead of `_MV` linked ids, and the temp-entity prefix 255 for `net_effect`. Reset `net_mv` after dispatch. Readers for ClientData (5.3, owner-tagged; 04 first draft expected none), wepent, Inventory, StatusEffects, accuracy, notifications (`u8 b, u8 r, u8 t`), waypoints (per-slot mask block, 5.11, replacing 04's client-side mirror), damagetext, SpawnEvent, survival. Own `Multiview_ApplyPOV`, `View_POVEntnum()`, the seeking flag, `MVD_SlotReset` on the ROSTER generation bump, POV list = playing slots, freecam fallback when `mvd_stream` is set without engine multiview cvars | ok (04 section 13 rewritten to the prefix design) |
| D7 | 02 engine client / 04 | Never Cbuf-execute PRIV stufftext raw (04's allowlist through `CSQC_Parse_StuffCmd` is fine). Never apply PRIV `svc_setview`/`svc_setangle`/`svc_setviewport`. Apply PRIV `svc_updatestat` only into `cl.mvstats[slot]`. Base-stream stufftext (R's join, section 10) is executed normally | ok with 04 section 15 |
| D8 | 02 engine client | In a first-person multiview POV, treat E5 entities with `tagentity == pov`, or with OWNERS `exteriormodelforclient == pov` (01 section 6.5), as `RENDER_EXTERIORMODEL` (chat bubble, buff model, raptor head) | ok (02 section 9.6) |
| D9 | 01 download / 04 | Files under `sv_mvdemo_dir` (default `demos/mv`), names restricted to `[A-Za-z0-9._-]` (QC also refuses to announce anything else). `sv_allowdownloads_mvdemo` read by QC for `mvdemo_list`. Announce = `cl_cmd mvdemo_announce <path> <kib> <url\|->` (04 section 17.1), KiB rounded up. `kib` = 0 means unknown; 04 then autodownloads only with a URL | ok |
| D10 | 00 format | QC MV-block version lives in the `_ENT_CLIENT_INIT` MV block (`MVDEMO_QC_VERSION = 1`), independent of the HDR format version | ok |
| D11 | 01 engine server | `MVDemo_RecorderJoin(R, 0)` runs before the first entity frame of the file (01 section 10 step 4 does). QC relies on it to bump `mvdemo_session` before any R SendEntity | ok |
| D12 | 01 | 01 D9 ("QC must not sprint the same text to R"): satisfied, because every QC copy to R is paired with NOTEE (section 9). It depends on D3 | ok if D3 |
| D13 | 01 | 01 D10 (replay `ClientConnect` stuffcmds, fill movevars stats): partially declined. Only `cl_gentle` is replayed, and global stats are filled through `GlobalStats_update(R)` (10.1), but `Physics_UpdateStats` is not called for R. Reason in section 10 | declined in part |
