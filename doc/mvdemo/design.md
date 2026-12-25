# Multiview demos: design overview

A multiview demo is one file per match, recorded by the server, that holds
every player's point of view. Played on a patched client, the viewer picks any
player (or a free camera) and seeks freely. The byte layout is specified in
`00-format.md`; how to run a recording server and how to watch a demo is in
`HOWTO.md`. This document explains how the engine produces the files (the
recorder, first half) and how it plays them (the reader, second half), and what
the game code has to do. Generic demo playback (speed, pause, seeking, the end
pause), which multiview playback builds on, is described in
`doc/demo-playback.md`.

## Goals and constraints

- **Stock engines must play the file.** The file is an ordinary DarkPlaces
  demo: the "base stream" is what an omniscient spectator receives. Everything
  else lives in records flagged as client-to-server, which every stock demo
  reader skips. A stock engine therefore shows a spectator demo of the match
  (`00-format.md` section 1 lists the constraints this puts on the format).
- **Nothing changes when not recording.** Every server hook is either a pure
  refactor or guarded by `sv_mvdemo_client != NULL`, which is only set while a
  file is open. The bytes sent to real clients are the same as without the
  feature, and per-client demos (`sv_autodemo_perclient`) are unaffected.
- **Live play is never put at risk by default.** Recording costs one extra
  unculled entity pass per frame and a periodic keyframe. Omniscient mode
  (below) is only switched on when the game code declares it handles the
  recorder.
- **One file per match, complete or recoverable.** The file is written under
  a temporary name in its own folder and moved into the demo folder only when
  it is complete. A crash leaves a file that still plays and whose index a
  reader can rebuild.
- **No new network protocol.** Nothing new is sent to live clients; the
  recorder reuses the existing entity, stats and message writers.

## Why not per-client demos

`sv_autodemo_perclient` already writes one demo per human player. Each one is
culled by the PVS and the client's rate, bots have none, and there is no index
to seek with. At 16 humans they add up to about four times the disk space of
one multiview file, and a player without a demo cannot be watched at all.

## The recorder pseudo client

The recorder is a `client_t` allocated on the heap. It is not in
`svs.clients`, has no netconnection and is flagged `mvdemo_pseudoclient`
(new field in `server.h`). Because it is not in `svs.clients`, no loop over
the clients (physics, `SV_UpdateToReliableMessages`, the send loop, the
scoreboard, `status`) ever sees it. Its rate is unlimited and it has its own
E5 entity database.

Its view entity is an engine-allocated edict R (classname `mvdemo_recorder`),
always above `maxclients`. R has no model and no `SendEntity`, so it is never
networked, never counted as a player and never has `FL_CLIENT`; for QC
`clienttype(R)` is `CLIENTTYPE_NOTACLIENT`. QC sees R as `to` / `other` in
SendEntity and customize functions. R is allocated when the file is opened
and freed when it is closed; its edict number is then reused.

Once per frame the recorder's datagram is built by the normal
`SV_WriteEntitiesToClient` path. A recorder flag
(`sv.writeentitiestoclient_recorder`, new in `server.h`) skips the PVS, the
trace culling and the camera eyes. In omniscient mode it also skips
`drawonlytoclient`, `nodrawtoclient` and `viewmodelforclient`, keeping only
viewer-independent rejections (`EF_NODRAW`, no model and no light, a tag
parent that was not sent). Customize functions still run with `other = R` and
can still refuse. CSQC SendFlags are fanned out to the recorder like to every
real client, and the CSQC writer runs without a frame history for pseudo
clients (nobody acknowledges them), so the 256-entities-per-frame cap does
not apply. Every recorder frame counts as received at once
(`EntityFrame5_AckFrame`), so the E5 writer always sends deltas against the
previous frame.

`sv_mvdemo_omniscient` -1 (default) turns omniscient mode on only if the
progs define `MVDemo_RecorderJoin` with a body (a prototype or a builtin of
that name does not count) and declare the global `sv_mvdemo_recorder`. That is
the game code's declaration that every viewer-dependent function handles R. A
QC runtime error in a function called for R ends a dedicated server, so
unaudited game code never sees R with private entities. 0 applies the
per-viewer rules with R as the viewer (R still gets every entity regardless of
the PVS, but no player's private entities); 1 forces omniscient mode. The effective mode is latched at
the start and stored in the header (`OMNISCIENT` flag).

## What the records carry

| Record | Carries |
|---|---|
| HDR | version, flags (csprogs embedded, omniscient), maxclients, R, protocol, tick and keyframe interval, start time, match id, map, host, engine, date |
| POV | per player and tick: origin, view offset, view angles, velocity, punch, flags (on ground, in water, snap, bot, begun), view entity, a damage event and the full stats array, delta coded against that player's last entry |
| ROSTER | slot occupancy: connect, disconnect, name, colours, team, bot / observer flags, with a per-slot generation that changes on every new occupant |
| PRIV | the private svc bytes one player received this tick (MSG_ONE, sprint, centerprint, stuffcmd, engine setview), tagged with slot and generation |
| OWNERS | for legacy (non-CSQC) entities: the owner for viewmodel, exterior model, drawonly and nodraw, so the reader hides them per watched player |
| KEY | a keyframe: a complete join stream plus all entities, as svc bytes |
| IDX, FOOTER | the keyframe index and a fixed-size trailer pointing to it |

Field layouts, limits and the reader rules are in `00-format.md`; its
section 10 is an annotated listing of a real file.

## Per-frame data flow

A tick is one `SV_SendClientMessages` call (`sv_send.c`). With a recording
running, a server frame goes like this:

1. **Physics and QC** (`SV_Physics`) run as always. Whenever QC or the
   engine writes a broadcast or a private message, the tees (below) copy it
   into the recorder's buffers as it is written. `SV_Physics` also resets the
   QC global `sv_mvdemo_tee` to 0 at the start of every frame, so a tee mode
   set by QC never leaks into the next frame.
2. **Start.** A pending start (`mvdemo_start`, QC `start`, or `sv_mvdemo 1`
   with enough players) runs at the top of `SV_SendClientMessages`
   (`SV_MVDemo_FrameBegin`), where no QC is executing, so the tees never switch
   on in the middle of a QC message. The file is opened, the HDR, the embedded
   csprogs and the join state are written, and tick 0 follows in the same call.
3. **Broadcast tees.** `sv.datagram` is copied wherever it is flushed
   (`SV_FlushBroadcastMessages`, tee A), and `sv.reliable_datagram` when
   `SV_UpdateToReliableMessages` clears it (tee B). `bprint`
   (`SV_BroadcastPrint`) and `lightstyle` (`VM_SV_lightstyle`) bypass those
   buffers and are teed where they are written. The recorder gets every flush,
   unlike real clients, which skip non-begun states and full buffers. The
   copies are kept as whole messages, so a record can be split only between
   messages.
4. **POV capture** (`SV_MVDemo_CapturePOV`), after
   `SV_UpdateToReliableMessages` and before the real-client loop, because that
   loop consumes `dmg_take`, `dmg_save` and `fixangle`. For every slot it reads
   origin, view offset, angles, velocity, punch, flags and the camera, and
   computes the stats array with `SV_ComputeClientdata` plus
   `VM_SV_UpdateCustomStats`: the stats the player's own client gets, computed
   without side effects (no precache, no `host_client`, no field cleared).
   Damage counts only increases since the value the previous frame's loop left
   behind, so a rate-limited client is not counted twice.
5. **The real clients** are sent as before.
6. **The recorded tick** (`SV_MVDemo_Frame`, after the client loop; if no real
   client was sent this frame, `SV_PrepareEntitiesForSending` runs first):
   - the QC join hook at tick 0 (its bytes to R go into this tick's REL);
   - the DGRAM is built: `svc_time`, `svc_clientdata` of R, whole broadcast
     chunks while it stays within half a message (as `SV_SendClientDatagram`
     does for real clients), then the entity pass for R; bytes QC sends to R
     during that pass go into REL;
   - the OWNERS diff is taken while the entity marks of that pass are still
     current;
   - written in the order of `00-format.md` 6.3: REL records, the DGRAM, the
     leftover broadcast chunks (UNREL), a keyframe when due, then OWNERS,
     ROSTER, POV and PRIV;
   - the write buffer is flushed when it is due, and `sv_mvdemo_maxsize` is
     checked.
7. `SV_CleanupEnts` stays last, so the recorder still sees muzzle flashes.

The recorder saves and restores every global it touches while building its
tick (`host_client`, `sv.writeentitiestoclient_*`), so the real clients'
next frame is built exactly as without it. Debug builds (`_DEBUG` or
`MVDEMO_DEBUG`) check this after every tick and stop with `Sys_Error` if a
global was not restored.

`sv_mvdemo_framedivisor` records every Nth call; events accumulate over the
skipped ones. Paused frames (`sv.time` unchanged) are not recorded. A stop
always forces a final tick, so the last messages of the match (for example
the final scoreboard) end up in the file.

## Private messages

Private bytes are teed per slot at the builtins: `WriteDest(MSG_ONE)` and the
`Write*` builtins (`svvm_cmds.c`), `sprint`, `centerprint`, `stuffcmd`, and the
engine's `svc_setview` on a `.clientcamera` change
(`SV_UpdateToReliableMessages`). They are teed before the netconnection
check, so bots get PRIV records too. A MSG_ONE to a bot falls back to the
broadcast stream as before, which the recorder already captures, so it is not
copied again. Bytes written to a destination that overflowed are not copied.
Messages addressed to R itself go to the base stream (or into the keyframe
while one is built). A slot reused within one frame keeps the previous
occupant's bytes apart (`SV_MVDemo_OnConnect`), so no record is written in
the middle of a frame.

The QC global `sv_mvdemo_tee` (extension `DP_SV_MVDEMO_TEE`) lets the game
code choose per builtin call: 0 sends live and copies to PRIV, 1 sends live
only (QC writes its own copy to R, for example for public chat that should be
in the base stream), 2 copies to PRIV only and sends nothing live (for data
that exists only for the demo). The engine resets it every frame.

Private data reaches only the watched POV: the format ties every PRIV record
to one `(slot, generation)`, and a reader parses only the watched player's
records (`00-format.md` 5.4). What the server sends a player privately (team
chat, private messages, stuffcmds) is in the file, though; the game code
decides what it sends privately while recording, and the server operator
decides whom the files are given to (`HOWTO.md`).

## Keyframes and the index

Every `sv_mvdemo_keyframe_interval` seconds (and on tick 0, and when QC asks
with `mvdemo_command("keyframe")`), a second, throwaway pseudo client is reset
to "just joined" and run through the join state (serverinfo, signon, spawn
block), the QC join hook (`MVDemo_RecorderJoin` with `iskeyframe` 1, while
the QC global `sv_mvdemo_keyframe` is 1) and entity passes until everything
was sent once (at most 64 batches). The output becomes the KEY parts of that
tick. The keyframe pseudo client shares R as its view entity and starts its
E5 frame numbers at the recorder's, so the numbering stays monotonic.

A keyframe is assembled in memory and written in one piece, so an error (or
a `Host_Error`) in the middle never leaves half a keyframe in the file; one
whose join state or entity batch does not fit a record is skipped with a
warning. The OWNERS, ROSTER and POV records of a keyframe tick are full sets,
so a reader that loaded the KEY has the whole match state. Keyframes never
repeat the embedded csprogs.

At the stop the writer appends `svc_disconnect`, the IDX records (tick, time
and offset per keyframe) and the FOOTER. A file without a valid trailer
(crash, full disk) still plays; readers rebuild the index by scanning.

## File lifecycle

1. **Reserve the name** (`SV_MVDemo_Start`, from the console command, QC or
   the auto-start). `<sv_mvdemo_dir>/<date>_<map>_<matchid>.dem`: the date in
   `sv_mvdemo_nameformat` (local time), the map, and the match id from the
   console argument, QC (`setmatchid`) or a clock-based value. Characters
   other than `A-Z a-z 0-9 . _ -` become `_`, the whole path stays within 120
   bytes (the id is shortened first, then the map), and a name that exists
   gets `_2` to `_99`. The checks that can refuse a start run here and again
   when the file is opened: a running server with DP5..DP8, a valid
   `sv_mvdemo_dir` and `sv_mvdemo_partdir` (relative, no `..`, not under
   `dlcache`, no component ending in `.` or a space and no `~`, because
   Windows aliases such names), the partdir not equal to the demo directory
   or inside it, and a free edict for R.
2. **Record into `sv_mvdemo_partdir`** as `<name>.<8 hex digits>.part`,
   opened at the top of the next `SV_SendClientMessages`. The partdir must
   not be the demo directory or inside it, so an HTTP server that serves
   `sv_mvdemo_dir` never exposes a live omniscient recording (see below).
3. **Rename on close** (`MVD_FinishFile`) into `sv_mvdemo_dir` (`_r2` ... if
   another server process took the name meanwhile). If that fails, for
   example because the folders are on different file systems, the file keeps
   its `.part` name, the console says why, and `mvdemo_command("lastfile")`
   names the `.part` file.
4. **Crash leftovers** stay as `.part` files in the partdir. Periodic flushes
   end after a base record, so a cut file stops cleanly on stock engines.

Ways a recording ends:

- `mvdemo_stop`, QC `mvdemo_command("stop", seconds)` (at most 30 s later, so
  the intermission can be kept; an earlier stop request wins) or
  `sv_mvdemo_maxsize`: a final tick, the trailer, the rename.
- A map change (`SV_SpawnServer` calls `SV_MVDemo_SpawnServerBegin` before
  the VM goes away) and a server shutdown or `Host_Error` (`SV_Shutdown` calls
  `SV_MVDemo_Shutdown`): the trailer and the rename right away, without
  running QC. A pending start and a QC `setmatchid` are dropped with the map.
- A write error (disk full): no more writes, the file is closed without a
  trailer and still moved to its final name; the console reports it
  unterminated. Readers play it and rebuild the index.
- QC removed R: the recorder stops (with the trailer if possible).

Setting `sv_mvdemo 0` does not stop a running recording; it only prevents
the next auto-start.

## Downloads: why the in-progress folder exists

A multiview demo shows every player at once. A copy of a file that is still
being recorded is therefore a live wallhack for whoever gets it: positions,
health and weapons of every player, a fraction of a second old. Two ways to
get one are closed:

- **HTTP.** Operators publish finished demos by serving `sv_mvdemo_dir` with
  a web server (`sv_mvdemo_url`). If recordings were written there, the web
  server would hand out the growing file. So they are written to
  `sv_mvdemo_partdir`, which must not be `sv_mvdemo_dir` or inside it (the
  start is refused otherwise), and only the finished file is moved into the
  served folder.
- **The engine's own download** (`sv_allowdownloads 1`, `SV_Download_f` in
  `sv_main.c`). `SV_MVDemo_DownloadRefused` rejects any `.part` file, anything
  under the current or the recording's latched `sv_mvdemo_partdir` (compared
  case-insensitively, with repeated slashes collapsed), the file being
  recorded or reserved under any spelling (compared by its last path
  component), and Win32 alias names (a component ending in `.` or a space, or
  an 8.3 short name with `~` and a digit) that could reach those files by
  another name. The csprogs download is not affected.

## QC interface

- **`DP_SV_MVDEMO`**: builtins `mvdemo_recorder()` (#644) and
  `mvdemo_command(cmd, arg)` (#645); globals `sv_mvdemo_recorder` (R while a
  file is open, world otherwise) and `sv_mvdemo_keyframe` (1 only while a
  keyframe is built); optional callback `MVDemo_RecorderJoin(entity recorder,
  float iskeyframe)`, called with `self` = R at tick 0 and inside every
  keyframe to send R what `ClientConnect` would send a new client.
- **`DP_SV_MVDEMO_TEE`**: global `sv_mvdemo_tee`, see "Private messages".
- **`mvdemo_command`**: `setmatchid` (for the next start; ignored while
  recording), `start` (reserves the name and returns it, starts at the next
  frame), `stop [seconds]` (deferred, up to 30 s; also cancels a pending
  start), `status` (the path being recorded), `keyframe` (force one on the next
  recorded tick), `matchid`, `lastfile` (the path the last closed file got).
- The definitions are in `dpdefs/dpextensions.qc`; the globals are declared
  in `prvm_offsets.h` and are optional (the engine only writes them if the
  progs declare them).

The global goes back to world only after the file was closed, so QC can use
that as "file complete" and then announce `lastfile`. QC must not cache R
across frames: it is freed at the stop and its edict number is reused.

## Game code side

The engine records whatever the game code sends R. The game code makes that
complete and safe by following the **IS_RECORDER rule**: every branch added
for the recorder is guarded by `IS_RECORDER(to)`, `MVDEMO_RECORDING` or
`MVDEMO_KEYFRAME`, all false while nothing is recorded, so live output stays
byte-identical. On top of it:

- **Superset.** Customize and SendEntity functions let R see whatever any
  player could see, in the variant a neutral observer gets, and add the
  recipient information (owner, team, per-slot mask) to the payload.
- **In-band marking.** Recorder-only payloads start with a prefix byte that is
  never a valid entity id (`00-format.md` 6.5), so the same csprogs parses the
  stream on any engine and no networked registry changes.
- **Pure recorder path.** Code that runs for R does not change state that live
  clients or the next pass read; recorder delta bases are separate and empty
  inside a keyframe. A QC runtime error in that path would end a dedicated
  server, which is why omniscient mode needs the game code's opt-in.
- **Match end.** The server stops the recording with a tail and announces the
  closed file (download URL when the operator serves the folder).
- **Client.** CSQC reads the engine's `cl_demo_*` cvars, routes every "whose
  view" question through one accessor (the applied POV), keeps per-player stores
  of the owner-tagged data, filters notifications, waypoints and private
  stuffcmds for the watched player, and draws the player list and timeline.

## Playback

### Overview

Multiview playback is a layer on top of the generic demo playback of
`cl_demo_play.c` (`doc/demo-playback.md`), which does speed, pause, the length
prescan, seeking by restart and fast-forward, and the end pause for every demo.
`cl_mvdemo.c` adds what is specific to multiview files. The generic code and
the demo reader call it at fixed points, and every call returns at once unless
the open demo has a multiview header (`mvd.active`), so live play and ordinary
demos are unchanged.

The base stream is parsed exactly as for any demo: the client is "connected"
as the recorder R, receives every entity, and the embedded csprogs runs
(`csqc_usedemoprogs 1`). What changes is whose view is drawn: the reader keeps a
state per slot from the side records and puts the watched player's view, stats
and private messages in place of R's.

### Opening a file

`CL_MVDemo_Open`, called by `CL_Demo_Play_Open` before the prescan:

1. Peek the first record. If it is an MVD HDR, `CL_MVDemo_ParseHDR` checks it
   (`00-format.md` 5.1: major 1, `num_stats` at most 256, `maxclients` 1..255,
   R above `maxclients` and below `MAX_EDICTS`, not truncated). Any minor
   version is accepted. On a failure the console says why and the file plays as
   an ordinary demo.
2. `CL_MVDemo_ReadTrailer` validates the FOOTER and the IDX records
   (`00-format.md` 5.8): magic and type, major 1, `idx_offset` in range, IDX
   records contiguous with `first` counting up, 1..4000 entries each, the total
   equal to `key_count`, entries strictly ascending in tick, time and offset and
   pointing between the data start and `idx_offset`, and a spot check that the
   first and the last entry point at a KEY part 0 with the same `key_id`, tick
   and time. With a valid trailer the index and the length are known and the
   file is not scanned, even with `cl_demo_prescan 1`. Playable data ends at
   `idx_offset`.
3. Without a valid trailer the file is always scanned (also with
   `cl_demo_prescan 0`): `CL_MVDemo_PrescanRecord` sees every record of the
   generic prescan, collects the keyframes and stops at a record over the size
   limit, at an IDX or FOOTER record, or at a cut-off record
   (`00-format.md` 8.3). A keyframe stays in the index only if its parts follow
   each other without gaps up to the `LAST` part. A truncated file prints
   `mvdemo: file truncated at ..., playable up to ...s`.
4. Index entry 0 is always "restart from the first record after the HDR", so a
   seek before the first keyframe has a place to start.
5. `CL_MVDemo_OpenDone` publishes the read-only cvars (`cl_demo_multiview`,
   `cl_demo_keyframes`, `cl_demo_mvstarttime`, `cl_demo_mvmatchid`,
   `cl_demo_mvfile`).

Demo time 0 is the HDR `start_time`, which equals the first `svc_time` of the
file.

### Reading side records

`CL_ReadDemoMessage` (`cl_demo.c`) passes every bit-31 record to
`CL_MVDemo_ReadSideRecord`:

- records without the "MVD1" magic (per-client dumps) are skipped as before;
- records over 65600 bytes are skipped with a developer message;
- IDX and FOOTER (already read at open), unknown types (`00-format.md` 4) and
  KEY records in linear playback are skipped by their length;
- HDR (a second one is ignored, with a message if it differs), POV, ROSTER,
  OWNERS and PRIV are parsed.

Side records take no time, but they belong to the DGRAM before them. The paced
reader therefore drains all side records that follow a base record before it
stops for the frame (`CL_MVDemo_NextIsSideRecord`, which uses the new
`FS_Peek` so that a deflated file inside a pk3 is not re-decompressed), so the
view never lags the entities by a frame. Playback ends at the end of the data
(`CL_MVDemo_PastEnd`), not at the trailer.

Malformed side records never cause a `Host_Error` (`00-format.md` 8.5): a
truncated entry ends the record, entries before it stay applied.

- **ROSTER** (`CL_MVDemo_ParseROSTER`): connect, disconnect, name, colours,
  team and flags per slot. A STATE entry of a FULL list with another generation
  is a new occupant; slots missing from a FULL list are empty.
- **POV** (`CL_MVDemo_ParsePOV`): the delta-coded samples. Each slot keeps its
  last two samples for interpolation, its stats array (`CL_MVDemo_ReadStatsBlock`)
  and its view entity. An entry is applied only when it was read completely; a
  non-full entry for a `(slot, generation)` without state is ignored; a reserved
  fieldbit ends the record. SNAP, or an origin jump of more than 256 units,
  disables interpolation into that sample. The DAMAGE event of the watched
  player is applied through `V_ApplyDamage` (`view.c`, split out of
  `V_ParseDamage`), the same feedback a live client shows for `svc_damage`, but
  not while seeking. A complete FULL POV chain of the same tick as the FULL
  ROSTER makes the reader "synced".
- **OWNERS** (`CL_MVDemo_ParseOWNERS`): the owner table for legacy entities. Only
  the first record of a FULL chain clears the table.
- **PRIV** (`CL_MVDemo_ParsePRIV`): see "Private messages on playback".

### Point of view

`cl_demo_pov` is a request: the entity number of the player to watch (slot + 1),
0 for the free camera. Setting it (by the user, a binding or CSQC, possibly from
inside `CSQC_UpdateView`) only marks the request. `CL_MVDemo_FrameBegin` applies
it once per frame, at the start of `CL_Demo_Frame` and so before CSQC draws, so
the watched player and `cl.stats` never change in the middle of a frame.
`cl_demo_pov_active` publishes the POV actually applied and `cl_demo_pov_serial`
counts changes, so CSQC can tell a switch from a value it set itself.

When a POV is applied (`CL_MVDemo_SetPOV`, `CL_MVDemo_ApplyViewEntity`):

- `cl.stats` indices below `MAX_VM_STAT` (220) come from the watched slot's POV
  stats; higher indices stay those of the base stream. With the free camera
  the recorder's own stats are used.
- `cl.viewentity` follows the slot's view entity (its own entity, or the
  `.clientcamera` the server set); `cl.playerentity` is the watched player (or
  the camera if that is a player). `cl.realplayerentity` always stays R, so
  `player_localnum` never names a player and the CSQC entity layout stays the
  one the server wrote (`00-format.md` 7.3).
- `CL_MVDemo_LerpPlayer` (called from `CL_LerpPlayer`) interpolates view angles,
  punch angle and vector, velocity and origin between the slot's last two
  samples and sets zoom, on-ground and in-water from the newest; CSQC's
  `pmove_org` / `pmove_vel` get the interpolated origin and the newest velocity
  (`CL_MVDemo_GetViewOrigin`, `csprogs.c`). With the free camera the view
  angles are left to the camera code and punch, velocity and zoom are cleared.

The base stream's own view messages must not undo this, so during multiview
playback `cl_parse.c` ignores `svc_setangle`, passes `svc_setview` to
`CL_MVDemo_OnSetview` (from the watched player's PRIV it changes that slot's
view entity; from the base stream it only updates the free camera's player
entity, and `cl.realplayerentity` stays R), parses
the base `svc_clientdata` on top of the recorder's saved stats
(`CL_MVDemo_BaseClientdataBegin` / `End`), and routes every `svc_updatestat`
through `CL_MVDemo_RedirectStat` (base stream writes go to the recorder's
stats, PRIV writes to that slot's stats; a PRIV write at index 220 or above is
dropped).

Choosing and keeping a player (`CL_MVDemo_ResolvePOV`):

- A request for a slot that is not selectable yet is kept while the match
  state is not known (right after opening or during a seek) and applied once it
  is; otherwise the console says `cl_demo_pov: N is not an active player` and
  the cvar goes back.
- With `cl_demo_pov_auto 1`, once the slot state is known and the request is
  still 0, the first active non-observer player is watched (once per file).
- When the watched player leaves or the slot gets a new occupant (a new
  generation), the view is never silently attached to the new occupant: with
  `cl_demo_pov_follow 1` it moves to the next active player, otherwise to the
  free camera.
- `demo_pov_next` / `demo_pov_prev` step through the active players in slot
  order with the free camera between the last and the first; observers are
  skipped unless one is being watched.
- `playdemo` resets `cl_demo_pov` to 0.

### Owners filter

`CL_MVDemo_EntityVisibility` applies the `00-format.md` 5.7 rules for the
watched player P (P = 0 for the free camera) to each legacy entity, from
`cl_main.c` (`CL_UpdateNetworkEntity`, `CL_UpdateViewEntities`,
`CL_UpdateNetworkEntities`, `CL_RelinkNetworkEntities`):

- hidden if its `nodrawtoclient` owner is P, or its `drawonlytoclient` owner is
  someone else (so the free camera hides every private entity);
- a viewmodel is hidden unless P owns it and the view is P's own first-person
  view (not a chase, vehicle or spectator camera);
- drawn as an exterior model (`RENDER_EXTERIORMODEL`) if its
  `exteriormodelforclient` owner is P, or if it is tagged to P's entity while
  the view is P's own (chat bubbles and buff models on the head);
- the player entity P itself is never hidden.

CSQC entities carry their recipient information in their own payload; the
game code filters those (see "Game code side").

### Private messages on playback

Only the PRIV records of the watched slot and generation are parsed; the
others are dropped. Channel 2 (lost) is only logged. The payload goes through
`CL_ParseServerMessage` with `cl_parse_restricted` set:

- only an allowlist of svcs is parsed (`CL_MVDemo_PrivAllowed`: nop, print,
  centerprint, stufftext, sound, stopsound, temp entities, damage, updatestat,
  updatestatubyte, setview, setangle, the particle and effect messages); the
  first other svc ends the payload, so no connection, signon, precache or
  entity message can come from a private stream;
- a private `svc_stufftext` must pass `CL_MVDemo_PrivStuffAllowed`: every command
  of the line (split at `;` and newlines outside quotes) must be `echo`,
  `infobar`, `cl_particles_reloadeffects`, `defer clear`, `set` / `settemp` of a
  temporary cvar (name starting with `_`, not `_cl_`, of letters, digits and
  `_`, and not an engine or archived cvar), or `cl_cmd` / `qc_cmd_cl` (CSQC
  commands; their `settemp` again only for temporaries); no `$` anywhere;
- even then the engine never executes it: `CL_VM_Parse_StuffCmd` (`csprogs.c`)
  hands it only to `CSQC_Parse_StuffCmd` and drops it if the CSQC does not
  define that function or the text starts with `csqc`; the allowlist is the
  only filter for a csprogs whose `CSQC_Parse_StuffCmd` runs `localcmd`;
- private bytes are not written into a demo the viewer records at the same
  time.

### Seeking with keyframes

The generic seek (`doc/demo-playback.md`) replays without pacing from where
it is, or restarts the file for a backward seek. A multiview demo replaces the
restart with a keyframe load:

1. `CL_MVDemo_SeekToKey` picks the last index entry at or before the target
   (`CL_MVDemo_FindKey`, binary search). A forward seek just fast-forwards when
   the target is at most `cl_demo_seek_ffmax` seconds ahead (0 = the keyframe
   interval, at least 5 s) or when no keyframe lies between the current
   position and the target.
2. Otherwise `CL_MVDemo_SeekRestart` resets the multiview state
   (`CL_MVDemo_ResetMatch`: slots, owners, synced; the POV request stays) and
   the generic restart seeks the file to the KEY record instead of the start.
3. The KEY parts are parsed back to back in that frame, without the seek
   budget, because they run the signon and the CSQC restart (with the kept
   csprogs), which cannot be split (`CL_MVDemo_ParseKEYPart`). `cl_demo_seeking`
   stays 1 meanwhile.
4. After the `LAST` part the client must be signed on again. Then the reader
   fast-forwards under `cl_demo_seekbudget` like any seek.
5. The seek ends (`CL_MVDemo_SeekReady`) when the server time has reached the
   target, the reader is synced (a FULL ROSTER and a complete FULL POV of the
   same tick were read) and the next record is not a side record, so the slot
   state of the target tick is complete. `CL_MVDemo_SeekFinish` then drops the
   interpolation history, binds the watched slot to the occupant it has at the
   target, applies the POV and bumps `cl_demo_pov_serial`.

A broken keyframe aborts the load (`CL_Demo_SeekAbort`: a record interleaved
inside the KEY, a bad or out-of-sequence part, the end of the file inside it,
or no signon after `LAST`), and `CL_MVDemo_SeekRetry` tries the keyframe before
it, down to the start of the file.

A map change inside a multiview file (which the recorder never writes)
resets the match state and disables seeking: `demo_seek: this demo cannot be
seeked`.

A keyframe seek typically took about 160 ms in the measurements (the
keyframe load with its CSQC restart, then up to one keyframe interval of
fast-forward).

### Playback hooks in existing client code, and why each is inert for other demos

| File | Change | Other demos and live play |
|---|---|---|
| `cl_demo.c` | `CL_ReadDemoMessage` hands bit-31 records to `CL_MVDemo_ReadSideRecord`, drains side records before a paced stop, stops at the end of the data and aborts a seek on the end of the file inside a KEY | every call returns at once without a multiview header; other bit-31 records are skipped as before |
| `cl_demo_play.c`, `cl_demo_play.h` | open, close, prescan, seek, info and state hash call the `CL_MVDemo_*` functions; the playback state struct moved to the header so `cl_mvdemo.c` can read it; `cl_demo_seeking` 1 also covers a keyframe load | same paths and output when `mvd.active` is false (`demo_info` and `MVINFO` gain fields that are 0) |
| `cl_main.c` | owners filter in the four entity passes; `CL_LerpPlayer` asks `CL_MVDemo_LerpPlayer` first | `CL_MVDemo_EntityVisibility` returns 0 and `CL_MVDemo_LerpPlayer` false without a multiview demo |
| `cl_parse.c`, `cl_parse.h` | restricted parsing for PRIV (`cl_parse_restricted`); `svc_setangle`, `svc_setview`, `svc_clientdata` and `svc_updatestat` redirected during multiview playback | the flag is only set while a PRIV payload is parsed and reset on a parse error; the redirects check `CL_MVDemo_Active()` |
| `csprogs.c` | `pmove_org` / `pmove_vel` from the watched player; private stufftext only to `CSQC_Parse_StuffCmd` | both only with a multiview demo or `cl_parse_restricted` |
| `view.c`, `view.h` | `V_ApplyDamage` split out of `V_ParseDamage` | a refactor: `svc_damage` takes the same path |
| `fs.c`, `fs.h` | `FS_Peek` (read up to 64 bytes without moving the position or restarting the decompression) | not used elsewhere |
| `client.h`, `makefile.inc`, `darkplaces-sdl2-vs2019.vcxproj` | declarations and the new file | |

All reader state is in `cl_mvdemo.c` (`mvd`); `cl_mvdemo.h` is its interface.

## Recorder hooks in existing engine code, and why each is inert when not recording

| File | Change | When not recording |
|---|---|---|
| `sv_main.c` | `SV_MVDemo_Init` registers the cvars and commands; `SV_ConnectClient` calls `SV_MVDemo_OnConnect`; `SV_SpawnServer` calls `SV_MVDemo_SpawnServerBegin` / `SpawnServerEnd`; `SV_Shutdown` calls `SV_MVDemo_Shutdown`; `SV_Download_f` asks `SV_MVDemo_DownloadRefused` | `OnConnect` only bumps a per-slot counter. The lifecycle calls do nothing without a recording or `sv_mvdemo 1`. The download check refuses only names a recording uses (`.part`, partdir, the current file) and Win32 alias names. `SV_DropClient` also copes with progs that a QC crash already unloaded (no edict lookup then), a path a crash in a recorder tick can reach. |
| `sv_send.c` | tees in `SV_BroadcastPrint`, `SV_FlushBroadcastMessages`, `SV_UpdateToReliableMessages` (also the camera `svc_setview`); CSQC SendFlags fan-out in `SV_PrepareEntityForSending`; omniscient path and PVS/trace bypass in `SV_MarkWriteEntityStateToClient`; `SV_WriteClientdataToMessage` split into `SV_ComputeClientdata` + `SV_WriteClientdataPayload`; start, capture and tick calls in `SV_SendClientMessages` | every tee and call is guarded by `sv_mvdemo_client` (or `mvd_wants_start`), the bypasses by `sv.writeentitiestoclient_recorder`, which is only set for pseudo clients. The clientdata split is a pure refactor: real clients call it with precaching allowed, in the same order, and produce the same bytes. |
| `sv_ents.c` | `SV_WriteEntitiesToClient` records which client is being written (`sv.writeentitiestoclient_client`) and skips PVS, eyes and camera eyes for pseudo clients; `EntityFrame5_WriteFrame` gets the viewer's edict number from the edict instead of the slot index | `pseudo` is false for real clients, and for them the edict number equals slot + 1, so the code path and the output are unchanged. |
| `sv_ents_csqc.c` | `EntityFrameCSQC_WriteFrame` takes the client from `sv.writeentitiestoclient_client` and keeps no frame history for pseudo clients | for real clients the client is the same and the history is kept exactly as before. |
| `svvm_cmds.c` | tees in `sprint`, `centerprint`, `stuffcmd`, `lightstyle`, `WriteDest` and the `Write*` builtins; messages to R; `WritePicture` calls `WriteDest` once instead of three times; builtins #644 / #645; the extensions are listed | without a recording R's number is 0 and the tees return at once; the tee macros copy nothing when no slot was chosen. `centerprint` formats its string before the client checks (same result). |
| `sv_phys.c` | `SV_Physics` resets `sv_mvdemo_tee` to 0 every frame | only if the progs declare the global; it is a value only the recorder reads. |
| `fs.c`, `fs.h` | `FS_SysRename` (rename outside the packages, wide paths on Windows) | not called by anything else. |
| `server.h`, `prvm_offsets.h` | new `client_t` and `server_t` fields, optional QC globals | fields are zero for real clients; undeclared globals are not touched. |
| `cl_collision.c` | `CL_TracePoint`, `CL_TraceLine`, `CL_TraceBox` check `cl.playerentity >= 1` before reading `cl.scores` | playing a recorder file leaves `cl.playerentity` 0 (`00-format.md` 7.4); for live play and other demos it is >= 1 and nothing changes. |

All new state lives in `sv_mvdemo.c`; the only new globals outside it are
`sv_mvdemo_client`, `sv_mvdemo_recorder_entnum`,
`sv_mvdemo_omniscient_effective` and `mvd_wants_start` (`sv_mvdemo.h`).

## Cost

Measured with bots on afterslime at 64 Hz, the server pinned to one core, two
runs per setting:

| bots | server CPU, recording off -> on | extra send time per tick | slowest keyframe tick | file growth |
|---|---|---|---|---|
| 8 | 4.45 -> 5.35 % | +163 us | 2.0 ms | ~3.3 MB/min |
| 16 | 7.64 -> 9.15 % | +249 us | 3.7 ms | ~6 MB/min |
| 32 | 15.1 -> 14.7 % (*) | +353 us | 5.7 ms | ~12 MB/min |
| 64 | 21.8 -> 24.4 % | +522 us | 7.5 ms | ~23 MB/min |

(*) Whole-tick CPU varies by up to 2 points between identical runs, because
bots play differently in real time; the send-time column is the stable
measure.

- With recording off, CPU and send time match the unpatched engine within
  noise (the send phase differs by at most 5 us).
- A tick at 64 Hz has 15.6 ms. Keyframe ticks never caused a run's slowest
  tick; those were game physics spikes, the same with and without recording.
- Files: 3.4 MB/min with 8 players and 6.2 MB/min with 16 in 5-minute
  deathmatches, plus about 5 MB per file (mostly the embedded csprogs).
  zstd or gzip shrink a file to about a third.
- Memory while recording: about 2 MiB of fixed buffers (the 256 KiB write
  buffer, grown temporarily for a large keyframe; the 256 KiB reliable and
  1 MiB unreliable broadcast buffers; the 288 KiB owner table; two 64 KiB
  scratch buffers), the keyframe buffer (as large as a keyframe, freed when it
  grew beyond 4 MiB), and per slot a few KB of POV reference state plus the
  private bytes of the current tick.
- Output is buffered and flushed in 64 KiB chunks or once per second.
- `mvdemo_status` reports the size, the mean and maximum tick CPU time and the
  keyframe CPU time and size of the running recording; the stop message
  repeats the totals.
- Client: side records cost little per frame (`demo_info` prints the mean and
  maximum as `sidecost`). Fast-forward work is bounded by
  `cl_demo_seekbudget` per frame (at least one record per frame); only the
  keyframe load runs in one go, because the CSQC restart cannot be split. The
  reader allocates the owner table (256 KiB), the slot states and the index
  when a multiview demo is opened and frees them when it is closed.

## Safety

- While not recording, no hook changes what a real client receives (table
  above).
- QC never runs from the recorder except where QC would run for a client:
  customize and SendEntity functions during the entity pass, and the join
  hook. Starts happen where no QC is executing.
- A `Host_Error` during a recorder tick reaches `SV_Shutdown`, which closes
  the file without trusting any per-frame state; the write buffer only ever
  holds whole records.
- Malformed input cannot make the writer emit a record over the limits:
  `MVD_WriteRecord` refuses it, and buffers that overflow are dropped as a
  whole with a warning.
- A live recording is never served (see "Downloads").
- On playback, malformed side records never cause a `Host_Error`; svc bytes
  from PRIV and KEY records go through the normal parser and its checks, PRIV
  only through the restricted mode and the stufftext allowlist.
- Private data reaches only the watched POV: PRIV of other slots is dropped,
  and private entities of other players are hidden.

## How to review this

Suggested reading order. Recorder, in `sv_mvdemo.c` (the file is ordered
roughly bottom-up: helpers first, the frame and the builtins last):

1. `sv_mvdemo.h`: the whole interface to the rest of the engine.
2. `SV_SendClientMessages` in `sv_send.c`: where the frame hooks sit
   (`SV_MVDemo_FrameBegin`, `SV_MVDemo_CapturePOV`, `SV_MVDemo_Frame`).
3. `MVD_StartNow`, `MVD_WriteHeader`, `MVD_WriteCsprogs`,
   `MVD_WriteJoinState`: the start of a file (`00-format.md` 6.1, 6.2).
4. `MVD_Frame`: one tick, in the order of `00-format.md` 6.3.
5. `SV_MVDemo_CapturePOV`, `MVD_WritePOV`, `MVD_WriteStatsBlock`; then
   `SV_ComputeClientdata` in `sv_send.c` and its caller
   `SV_WriteClientdataToMessage` (the refactor).
6. `MVD_WriteRoster`, `MVD_WritePriv`, `SV_MVDemo_PrivAppend`,
   `SV_MVDemo_OnConnect`, and the tees in `svvm_cmds.c` (`WriteDest`,
   `MVD_TEE_BEGIN` / `MVD_TEE_END`, `VM_SV_MVDemoPrivString`).
7. `MVD_ComputeOwners`, `MVD_WriteOwners`; the omniscient branch of
   `SV_MarkWriteEntityStateToClient`.
8. `MVD_WriteKeyframe`, `MVD_KeyPart`, `MVD_PseudoClientPending`.
9. The writer: `MVD_WriteRecord`, `MVD_Reserve`, `MVD_FlushUpTo` (why flushes
   stop at `wsafe`), the chunk buffers (`MVD_ChunkAppend`,
   `MVD_ChunkWriteRecords`, `MVD_UnrelIntoDgram`).
10. The end: `MVD_StopNow`, `MVD_WriteTrailer`, `MVD_FinishFile`,
    `SV_MVDemo_SpawnServerBegin`, `SV_MVDemo_Shutdown`.
11. Names and downloads: `MVD_BuildPath`, `MVD_GetDirCvar`,
    `MVD_DirComponentsOk`, `MVD_CanStart`, `SV_MVDemo_DownloadRefused`.
12. QC: `VM_SV_mvdemo_command`, `MVD_FindJoinFunction`, `MVD_CallJoin`, and
    `DP_SV_MVDEMO` / `DP_SV_MVDEMO_TEE` in `dpdefs/dpextensions.qc`.
13. The rest of the diff outside `sv_mvdemo.c` (the table above): each hunk
    should be either guarded or a refactor with identical output.

Playback, in `cl_mvdemo.c` and its callers:

14. `cl_mvdemo.h`: the interface; then the `CL_MVDemo_*` calls in
    `cl_demo.c` (`CL_ReadDemoMessage`) and `cl_demo_play.c`.
15. Opening: `CL_MVDemo_Open`, `CL_MVDemo_ParseHDR`, `CL_MVDemo_ReadTrailer`,
    `CL_MVDemo_PrescanRecord`, `CL_MVDemo_OpenDone`.
16. Side records: `CL_MVDemo_ReadSideRecord`, `CL_MVDemo_ParseROSTER`,
    `CL_MVDemo_ParsePOV`, `CL_MVDemo_ReadStatsBlock`, `CL_MVDemo_ParseOWNERS`.
17. Point of view: `CL_MVDemo_FrameBegin`, `CL_MVDemo_ResolvePOV`,
    `CL_MVDemo_ApplyPOVRequest`, `CL_MVDemo_SetPOV`,
    `CL_MVDemo_ApplyViewEntity`, `CL_MVDemo_LerpPlayer`,
    `CL_MVDemo_RedirectStat`, `CL_MVDemo_BaseClientdataBegin` / `End`,
    `CL_MVDemo_OnSetview`, `CL_Demo_POVStep`; the matching hunks in
    `cl_parse.c`, `cl_main.c` (`CL_LerpPlayer`) and `csprogs.c`.
18. Owners: `CL_MVDemo_EntityVisibility` and its four callers in `cl_main.c`.
19. PRIV: `CL_MVDemo_ParsePRIV`, `CL_MVDemo_PrivAllowed`,
    `CL_MVDemo_PrivStuffAllowed`, `cl_parse_restricted` in `cl_parse.c`, and the
    stufftext check in `CL_VM_Parse_StuffCmd` (`csprogs.c`).
20. Seek: `CL_MVDemo_SeekToKey`, `CL_MVDemo_FindKey`, `CL_MVDemo_SeekRestart`,
    `CL_MVDemo_ParseKEYPart`, `CL_MVDemo_SeekRetry`, `CL_MVDemo_SeekReady`,
    `CL_MVDemo_SeekFinish`, `CL_MVDemo_OnMapChange`, and their callers in
    `cl_demo_play.c` (`CL_Demo_SeekPlan`, `CL_Demo_SeekStep`,
    `CL_Demo_SeekRestart`, `CL_Demo_SeekAbort`).
21. Cvars and diagnostics: `CL_MVDemo_UpdateCvars`, `CL_MVDemo_Info`,
    `CL_MVDemo_InfoCommand`, `CL_MVDemo_StateHash`, `CL_MVDemo_Init`.

Things worth checking on playback: that every `CL_MVDemo_*` call is a no-op
without a multiview header; that no PRIV byte can reach the console or the
connection; that a malformed record cannot cause an error or read out of
bounds; and that a seek gives the same state as linear playback (tests compare
`demo_statehash`).

Things worth checking on the recorder: that every hook outside `sv_mvdemo.c` is guarded;
that `MVD_SaveGlobals` / `MVD_RestoreGlobals` cover every global the tick
changes; that no QC runs at the start; that the tick group order matches
`00-format.md` 6.3; and that nothing under `sv_mvdemo_partdir` can be
downloaded.
