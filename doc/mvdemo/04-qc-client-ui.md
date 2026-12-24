# 04: CSQC client and playback UI for multiview demos

> **Change 2026-12-18:** the in-game download of match demos was removed: `sv_allowdownloads_mvdemo`, the client's dlcache handling of match demos, `cmd mvdemo_list`, `cl_cmd mvdemo_announce`, `mvdemo_download` and `cl_mvdemo_autodownload`. Server operators host `sv_mvdemo_dir` by HTTP themselves; with `sv_mvdemo_url` set, the server prints the download URL to the players at match end (`sv_mvdemo_announce`). The engine still refuses a download of a recording in progress (`.part`, the file being recorded, Win32 alias names, anything under `sv_mvdemo_partdir`) when `sv_allowdownloads 1`; recordings in progress are written to `sv_mvdemo_partdir` (default `demos/mv-recording`), which must not be served, and moved into `sv_mvdemo_dir` when they stop (01 section 13.2). Text below about the removed parts describes the earlier design.


Status: implementation spec, not code.
Game tree: xonotic-data (base `53322d0f0c`). QC paths below are relative to `qcsrc/` and cfg paths are relative to the data root.
Engine tree: darkplaces (base `d93f9c42`).
Every `file:line` below was checked against these two trees.

Other sections are named by topic: **01** is the engine recorder, **02** is engine playback (client `.dem` reader, `cl.mvstats`, seek and speed), and **03** is QC server (`IS_RECORDER`, superset payloads). Where this spec needs something from another section, it says so in §21. If one of those sections already chose differently, follow that section and adapt this one.

---

## 0. Goals and non-goals

Goals:
- During playback of a multiview demo, the viewer picks any player's POV, or a free camera, entirely on the client.
- The HUD shows the selected POV's stats, which works because 02 copies `cl.mvstats[slot]` into `cl.stats`.
- A timeline with click-to-seek, a player list, speed and pause controls, and a key or mouse UI.
- Per-viewer superset data (notifications, waypoints, weapon state, inventory) is filtered to the watched POV.
- No change to live play (`isdemo()==0`) or to normal single-POV demos. The only changes that are not gated are equivalence-preserving; §6.3 proves this.
- The base stream still parses on a **stock engine** running this csprogs (the multiview UI is simply absent there).

Non-goals (v1):
- Minigames in multiview.
- Re-implementing per-gametype spectate restrictions. CA and survival "same team only" are ignored on purpose, because a replay is omniscient.
- Arc-beam first-person origin polish (§13.6).

### Key design rules

- **R1. Wire layout never depends on engine multiview state.** All parsing decisions use bits or IDs present in the message itself, so the same csprogs parses the file on a stock engine, which lacks `cl_demo_multiview`. This rule drives two choices: CSQCModel uses the `psf & ISPLAYER_LOCAL` bit (§6), and recorder superset payloads carry an in-band marker, the prefix byte `0x00` before the linked-entity id (03 §2.3), so their layout is visible in the message itself (§13).
- **R2. One accessor answers "whose view is this?":** `View_POVEntnum()`. A second, `View_SelfSlot()`, answers "which slot counts as 'me' for team, name and highlight". In live play and normal demos both return exactly what the old expressions returned.
- **R3. The engine owns POV, time, speed and seek state** (cvars survive `CL_Disconnect` and the CSQC VM restart on seek). CSQC holds only derived and UI state. Anything CSQC must keep across a seek-induced VM restart goes into `_cl_mvdemo_state` (§4.4).
- **R4. Every UI action has a console equivalent** (`cl_cmd mvdemo …`), so the harness exercises the same code paths as the keyboard and mouse (§18).

---

## 1. Engine-to-CSQC contract consumed by this section

All of these are engine cvars. "RO" means `CF_READONLY`: set by the engine, rejected from the console. CSQC reads them with `cvar()` / `cvar_string()` and writes only the writable ones with `cvar_set()`.

| Name | Type | RO | Semantics required by 04 |
|---|---|---|---|
| `cl_demo_multiview` | int | RO | 1 from the moment the HDR record is parsed until playback ends; else 0. It must already be 1 **before** `CSQC_Init` of the first VM, because HDR is the first record after the cdtrack line. It stays 1 across seek VM restarts. |
| `cl_demo_pov` | int | rw | **Request**: entnum (slot+1) to watch, 0 = freecam. The cvar callback only records the request; 02 evaluates it in `CL_Demo_Frame` (02 §11.3-11.4), i.e. before the next `CSQC_UpdateView`. A `cvar_set("cl_demo_pov")` issued *inside* `CSQC_UpdateView` therefore never changes `cl.stats` in that frame. Survives seek. |
| `cl_demo_pov_active` | int | RO | The POV the engine **applied** for this frame (entnum, 0 = freecam/none). Changes only in `CL_Demo_Frame`, together with the stats: for this slot 02 copies the slot's stats `[0,220)` into `cl.stats` and the interpolated `v_angle`/punch/velocity into `cl.viewangles`/`cl.punchangle`/`cl.punchvector`/`cl.velocity`, which `CSQC_SetGlobals` (`darkplaces/csprogs.c:247-279`) copies into `view_angles`/`view_punchangle`/`view_punchvector`; `pmove_org`/`pmove_vel` are the slot's interpolated origin/velocity (02 §9.5). With 0 the stats are the recorder stream's own stats (`basestats`), the angles are left to the demo camera, and `pmove_org` is the recorder entity. `mvd_pov` is read from this cvar (§4.2 step 5). |
| `cl_demo_pov_follow` | int | rw | 1 = when the watched slot disconnects or is reused, the engine moves to the next selectable non-observer slot; 0 = to freecam. 04 mirrors `cl_mvdemo_follow_on_leave` into it (§4.1). |
| `cl_demo_pov_auto` | int | rw | engine auto-pick of the first non-observer slot on fresh playback (default 1). 04 relies on it (§4.2 step 7). |
| `cl_demo_pov_serial` | int | RO | increments on every effective POV change (user, fallback, auto-pick, seek completion). |
| `cl_demo_time` | float | RO | Demo-relative seconds (0 = first `svc_time` of the file). Updated every frame and during seek. |
| `cl_demo_length` | float | RO | Total demo-relative length (from IDX, or from the prescan). 0 while unknown. |
| `cl_demo_speed` | float | rw | Playback multiplier applied in `CL_Frame` (not `host_timescale`). |
| `cl_demo_paused` | int | RO | Mirror of `cls.demopaused`. |
| `cl_demo_seeking` | int | RO | Non-zero (1 = pending/KEY load, 2 = fast-forward) from the moment `demo_seek` is accepted until the target is reached, **including** across the `CL_VM_ShutDown`/`CL_VM_Init` it causes. 0 otherwise. 04 tests non-zero only. |
| `cl_demo_seektarget` | float | RO | Target of the seek in progress (demo-relative); meaningful while `cl_demo_seeking`. |
| `cl_demo_keyframes` | string | RO | Space-separated demo-relative KEY times, `%.2f`, set once the index is known. May be empty. |
| `cl_demo_mvslots` | string | RO | Space-separated `entnum:generation:flags`, ascending entnum, for every slot that is occupied per ROSTER **and** has POV state (02 §11.1; no recency rule, because POV is delta coded and an idle player sends no entry). flags bit0 = bot, bit1 = observer (`frags == -666`). Updated when it changes, at most once per frame. Example: `1:3:0 2:1:1 5:7:2`. |
| `cl_demo_mvmatchid` | string | RO | matchid from HDR. |
| `cl_demo_skipstep` | float | rw | Default 10. Read by CSQC for arrow skips. |

Engine commands invoked by CSQC through `localcmd`: `pausedemo`, `demo_speedup`, `demo_speeddown`, `demo_seek <t>` (absolute demo-relative seconds). CSQC does **not** use `demo_skip`; it computes the absolute target itself (§9.4), so it does not depend on whether `demo_skip`'s argument means steps or seconds.

Engine behaviour that 04 assumes:
- In the DP protocols `player_localnum` is `cl.realplayerentity - 1` (`darkplaces/csprogs.c:1121`), and `cl.realplayerentity` is taken from the **first `svc_setview`** received after `CL_ClearState` (`darkplaces/cl_parse.c:4012-4013`). The serverinfo player byte (`cl_parse.c:1749`) is only parsed in the QuakeWorld branch. The server sends that first setview during signon, before `svc_signonnum 1` (`darkplaces/sv_main.c:904-906`), so it is already set when `CL_VM_Init` runs.
- In multiview the engine pins `cl.realplayerentity` to the recorder entnum R from HDR (02 §9.4), so `player_localnum = R-1` for the whole playback and every seek. Recorded `svc_setangle` is never applied; recorded `svc_setview` never changes `realplayerentity` (a PRIV setview only updates the watched slot's view entity, 02 §10.3).
- `player_localentnum` (= `cl.viewentity`) **follows the POV**: the watched slot's effective view entity (its entnum, or the vehicle/spectatee it views through), and R in freecam (02 §9.1). 04 does not depend on this: every "whose view" use goes through `View_POVEntnum()` (§5.1).
- PRIV `svc_stufftext` is never `Cbuf`-executed: the engine applies its allowlist (02 §10.2), drops `csqc*` lines, and hands the rest only to `CSQC_Parse_StuffCmd` (02 §10.2), where §15 applies the allowlist. If the VM is not loaded (seek restart), PRIV stufftext is dropped.
- PRIV `svc_print`/`svc_centerprint`/`svc_stufftext` for the slot equal to `cl_demo_pov_active` are delivered to CSQC through the normal `CSQC_Parse_Print` / `CSQC_Parse_CenterPrint` / `CSQC_Parse_StuffCmd` entry points. PRIV MSG_ONE CSQC payloads (temp entities, `soundto`) for that slot are parsed as if they were in the main stream. PRIV for other slots are dropped.
- During seek fast-forward the engine drops non-looping sound starts globally, including CSQC `sound()` builtins, at the `S_StartSound_StartPosition_Flags` hook.

---

## 2. New files and global state

Files to add. Afterwards run `qcsrc/tools/genmod.sh` to regenerate `_mod.inc`/`_mod.qh`, because `client/_mod.inc` is autogenerated.

- `client/mvdemo.qh`, `client/mvdemo.qc`: core state, POV logic, input, filtering helpers, test hooks.
- `client/mvdemo_slots.qc` (+ `.qh`): the per-slot stores `MVD_Slot(entnum)` and `Multiview_ApplyPOV(pov)`, exactly as specified in 03 §3 (03 owns the wire, 04 owns this file and calls it).
- `common/mvdemo.qh`: shared constants `NET_MV_PREFIX`, `NET_MV_TE_PREFIX`, `MVDEMO_QC_VERSION` (03 §1.2), plus the CSQC globals `net_mv`, `net_mv_te_hide`, `mvd_stream`, `mvd_stream_qcversion`, `mvd_stream_maxclients`.
- `client/hud/panel/multiview.qh`, `client/hud/panel/multiview.qc`: the HUD panel.

`client/mvdemo.qh`:

```c
#pragma once
// ---- engine-derived, refreshed once per frame by Multiview_Frame() ----
bool  mvd_active;          // isdemo() && cvar("cl_demo_multiview") >= 1
int   mvd_pov;             // cvar("cl_demo_pov_active") sampled at frame start; 0 = freecam
bool  mvd_freecam;         // user is in free camera (mvd_pov == 0 by choice)
int   mvd_pov_prev;        // mvd_pov of the previous frame (change detection)
int   mvd_pov_gen;         // generation of mvd_pov when it was selected (slot-reuse detection, persisted across seek)
float mvd_settle_until;    // realtime before which leave handling is suppressed (fresh VM / seek end)
bool  mvd_seeking_prev;
bool  mvd_need_resync;     // run View_HitSounds_Resync() on the next Multiview_Frame
float mvd_saved_mousegrab; // user's cl_demo_mousegrab before multiview touched it (persisted)
float mvd_seek_local_target; int mvd_seek_local_frame; bool mvd_seek_local_pending; // §9.4
// held keys seen by Multiview_InputEvent, for freecam movement (§8.2)
const int MVD_MAX_HELD = 16;
float mvd_held_key[MVD_MAX_HELD]; int mvd_held_count;
// rects cached by the last panel draw (§10, §14)
vector mvd_rect_tl_pos, mvd_rect_tl_size, mvd_rect_panel_pos, mvd_rect_panel_size;
int   mvd_rects_frame;
const int MVD_MAX_ROWS = 256;
vector mvd_row_pos[MVD_MAX_ROWS], mvd_row_size[MVD_MAX_ROWS]; int mvd_row_entnum[MVD_MAX_ROWS]; int mvd_row_count;
int   mvd_hover_row; float mvd_hover_time; // -1 / -1 when nothing is hovered
// per-player hook entity per weapon slot (§5.3 hook.qc:357)
entity mvd_hook[255 * MAX_WEAPONSLOTS];
bool  mvd_seeking;         // cvar("cl_demo_seeking")
float mvd_time, mvd_length, mvd_speed;  // cl_demo_time/length/speed
bool  mvd_paused;
// slot table (index = entnum-1, size 255 = engine maxclients cap)
int   mvd_slot_gen[255];   // generation, -1 = not present
int   mvd_slot_flags[255]; // bit0 bot, bit1 observer
string mvd_slots_str_prev; // last parsed cl_demo_mvslots (strzone'd)
// keyframes
const int MVD_MAX_KEYFRAMES = 1024;
float mvd_keyframe[MVD_MAX_KEYFRAMES]; int mvd_keyframe_count;
string mvd_keyframes_str_prev;
// UI
int   mvd_list_scroll;     // first visible row of the player list
bool  mvd_autopick_pending;// fresh playback, user has not chosen yet
int   mvd_last_pov;        // last non-zero POV, for F toggle back
vector mvd_last_vieworigin, mvd_last_viewangles; // final camera of last frame (test + freecam entry)
float mvd_test_next;       // realtime of next MVTEST line
int   mvd_keys_down;       // bitset of handled keys currently held (MVD_KB_*)
bool  mvd_drag_timeline;   // mouse1 held on the timeline
// cvars
bool  autocvar_cl_mvdemo_cursor = true;
bool  autocvar_cl_mvdemo_follow_on_leave = true;
bool  autocvar_cl_mvdemo_notify_as_player = false;
float autocvar_cl_mvdemo_hitsounds_maxspeed = 4;
int   autocvar_cl_mvdemo_test = 0;
bool  autocvar_cl_mvdemo_autodownload = false;
float autocvar_cl_mvdemo_autodownload_maxsize = 200; // MB
// API
int    View_POVEntnum();
entity View_POVEntity();
int    View_SelfSlot();
bool   MVD_SlotPresent(int entnum);   // engine-side: in cl_demo_mvslots
bool   MVD_SlotEligible(int entnum);  // present + scores known + playing (for picking/cycling)
bool   MVD_SlotShouldLeave(int entnum); // for the watched POV only (§11.4)
int    MVD_CycleFrom(int entnum, int dir);    // dir +1/-1, returns 0 if none
void   MVD_SetPOV(int entnum, string reason); // entnum 0 = freecam
void   MVD_ToggleFreecam();
void   Multiview_Init();      // end of CSQC_Init
void   Multiview_Shutdown();  // start of Shutdown()
void   Multiview_Frame();     // start of CSQC_UpdateView
void   Multiview_PostCamera();// after View_DemoCamera, before renderscene
float  Multiview_InputEvent(int bInputType, float nPrimary, float nSecondary);
bool   Multiview_WantsCursor();
void   Multiview_Mouse();     // from HUD_Mouse
bool   MVD_OwnerVisible(int owner_entnum);
bool   MVD_NotifVisible(int broadcast_ordinal, int recip_entnum, int recip_team);
bool   MVD_WaypointVisible(entity wp);
const int MVD_NOSLOT_MAX = 254; // see View_SelfSlot
```

Hygiene:
- Every `string` global that holds a cvar snapshot is `strzone`d and freed with `strfree` in `Multiview_Shutdown`.
- No entity is spawned until `Multiview_Init`.
- Holder entities that 04 creates itself (the `MVD_Slot` entities and their wepent stores, 03 §3, §5.4) are `new_pure`, created lazily and deleted in `Multiview_Shutdown`. References to **networked** CSQC entities (`MVD_Slot(e).mvd_inventory`, `.mvd_statuseffects`, `mvd_hook[]`) are only cleared (set to NULL), never `delete`d: the engine owns those and removes them through `entremove`.
- Non-autocvar cvars that CSQC writes must exist even if the local data pk3 is older than the demo's embedded csprogs (`cvar_set` on a missing cvar is ignored). `Multiview_Init` therefore calls `registercvar("_cl_mvdemo_state", "")`, `registercvar("_cl_mvdemo_last", "")` and `registercvar("_cl_mvdemo_last_size", "0")` before using them. The `cl_mvdemo_*`/`hud_panel_multiview_*` settings are autocvars, which DP creates with the QC default if they are missing.

---

## 3. Detection

```c
bool MVD_Detect() { return isdemo() && cvar("cl_demo_multiview") >= 1; }
```

On a stock engine the cvar does not exist, so `cvar()` returns 0 and nothing activates.

**Stock-engine fallback (01 D15, 03 §14.8).** `mvd_stream` becomes true as soon as any MV-prefixed message is parsed (§13.1; the first one is `_ENT_CLIENT_INIT`). If `isdemo() && mvd_stream && !mvd_active`, the file is a multiview recording played by an engine without multiview support: the view entity R is never networked and R's own stats only carry global values. `Multiview_Frame` then only does `SpectateeStatus_Set(-1)` every frame (player HUD panels hide, as for an observer) and enters the free camera once through `MVD_FreecamEnter(view_origin, view_angles)` (§8.2, which drives `CSQC_Demo_Camera` through `mvd_freecam` without touching the user's `camera_*` cvars); `MVD_Leave` leaves it. Input, panel, POV selection and the stores stay inactive.

- `mvd_active` is set in `Multiview_Init()`, called as the last statement of `CSQC_Init` (`client/main.qc:47`; the body ends at `:160`).
- `Multiview_Frame()` re-evaluates it every frame. If it flips to 0 (playback ended without a VM shutdown), the frame runs the leave path in §4.3.

Caveat to document for users: demo playback uses the **embedded** csprogs (`csqc_usedemoprogs`, `darkplaces/csprogs.c:1002`). So the multiview UI exists only if the recording server ran a csprogs that contains it. `csqc_usedemoprogs 0` forces the local one.

---

## 4. Lifecycle

### 4.1 `Multiview_Init()` (end of `CSQC_Init`)

1. Set `mvd_active = MVD_Detect()`. If it is false, return.
2. Register client commands: they are `CLIENT_COMMAND`s, so nothing to do here (§18). Run the `registercvar` calls from §2 "Hygiene".
3. Restore state (§4.4). If restore fails, this is a fresh playback: set `mvd_autopick_pending = true`, `mvd_freecam = false`, and `cvar_set("cl_demo_pov","0")` until the autopick.
4. Remember `cl_demo_mousegrab` in `mvd_saved_mousegrab` the first time only (persisted in the state string), so it can be restored at playback end.
5. `mvd_settle_until = gettime(GETTIME_REALTIME) + 0.5; mvd_need_resync = true; mvd_pov_prev = cvar("cl_demo_pov_active");`
6. `cvar_set("cl_demo_pov_follow", ftos(autocvar_cl_mvdemo_follow_on_leave));` (engine-side fallback target, 02 §11.3). (on a restore, `mvd_pov_prev` equals the restored POV, so step 8 of §4.2 does not run a spurious `MVD_OnPOVChange` on the first frame. Statics are fresh anyway, and `mvd_need_resync` covers the hit-sound counters).

### 4.2 `Multiview_Frame()`: first statement of `CSQC_UpdateView` (`client/view.qc:1663`), before `execute_next_frame()` at `:1667`

It must run before `stats_get()` (`:1671`) and `CSQCPlayer_SetCamera()` (`:1717`). In order:

1. `mvd_active = MVD_Detect()`. If false and it was true last frame, call `MVD_Leave()` (§4.3) and return.
2. Sample `mvd_time`, `mvd_length`, `mvd_speed`, `mvd_paused`, `mvd_seeking`. If `mvd_seeking_prev && !mvd_seeking` (a seek finished without a VM restart), set `mvd_settle_until = now + 0.5` and `mvd_need_resync = true`. Clear `mvd_seek_local_pending` if `!mvd_seeking && framecount > mvd_seek_local_frame + 1` (§9.4). Then `mvd_seeking_prev = mvd_seeking`. If `mvd_need_resync`, call `View_HitSounds_Resync()` and clear the flag.
3. If `cl_demo_mvslots` differs from `mvd_slots_str_prev`, re-parse it into `mvd_slot_gen`/`mvd_slot_flags` (all other entries = -1). A **generation change** is `old >= 0 && new >= 0 && old != new`. The first parse after a VM restart (old = -1) is never a change. For each changed slot, call `MVD_SlotReset(entnum)`, which clears 04's per-slot stores (§13). Leaving is decided only in step 6.
4. If `cl_demo_keyframes` changed, re-parse it. If there are more than `MVD_MAX_KEYFRAMES` entries, keep every n-th.
5. `mvd_pov = cvar("cl_demo_pov_active")`, clamped to `[0, maxclients]`. This is the only place `mvd_pov` is assigned. The user or harness may set `cl_demo_pov` directly; any change the engine accepts shows up here at the next frame: `mvd_pov>0` means POV mode, and 0 means freecam. The value is the one the engine used for this frame's stats, so stats, angles and `mvd_pov` always agree.
6. **Leave handling.** Disconnects and slot reuse are handled by the engine before this frame (02 §11.3, `cl_demo_pov_follow`), so they normally arrive here as an already changed `mvd_pov`. This step adds the QC-only conditions (became spectator, eliminated) and is a second line of defence for the others. If `mvd_pov > 0 && MVD_SlotShouldLeave(mvd_pov)` (§11.4; always false while `mvd_seeking` or before `mvd_settle_until`):
   - if `autocvar_cl_mvdemo_follow_on_leave`, then `n = MVD_CycleFrom(mvd_pov, +1)`, else `n = 0`;
   - call `MVD_SetPOV(n, "leave")`. With `n == 0` this requests freecam at `mvd_last_vieworigin`/`mvd_last_viewangles`.
   - `MVD_SetPOV` only writes the cvar (§11.3). This frame still renders the old slot, whose stats the engine already copied. The switch happens on the next frame, in step 8, with matching stats.
7. **Autopick.** The engine auto-picks (`cl_demo_pov_auto 1`, 02 §11.3) as soon as the match state is synced. If `mvd_pov > 0`, clear `mvd_autopick_pending`. Fallback only (e.g. the user set `cl_demo_pov_auto 0`): if `mvd_autopick_pending && !mvd_seeking`, `cvar("cl_demo_pov_auto") == 0` and `MVD_CycleFrom(0,+1)` is non-zero, request that POV with `MVD_SetPOV` (effective next frame) and clear `mvd_autopick_pending`. Any explicit user POV action, including freecam, also clears it, and so does a 3 s realtime timeout from `Multiview_Init`; then step 8 enters freecam.
8. **POV change** (applies changes requested in earlier frames, by input, commands or steps 6/7). If `mvd_pov != mvd_pov_prev`:
   - if `mvd_pov == 0 && !mvd_freecam`, call `MVD_FreecamEnter(mvd_last_vieworigin, mvd_last_viewangles)`;
   - if `mvd_pov > 0 && mvd_freecam`, call `MVD_FreecamLeave()`;
   - if `mvd_pov > 0`, set `mvd_last_pov = mvd_pov` and `mvd_pov_gen = mvd_slot_gen[mvd_pov-1]`;
   - call `MVD_OnPOVChange(mvd_pov_prev, mvd_pov)` (§12), then set `mvd_pov_prev = mvd_pov`.

   Independently of a change, if `mvd_pov == 0 && !mvd_freecam && !mvd_autopick_pending`, call `MVD_FreecamEnter(mvd_last_vieworigin, mvd_last_viewangles)`. This covers a fresh playback where autopick was cancelled or timed out. Before that, the view is the engine's recorder view, which `Multiview_PostCamera` records as the pose.

   `mvd_freecam` is therefore always `mvd_pov == 0` once step 8 has run, except during a pending autopick on a fresh playback and while multiview is inactive.
9. **Spectatee status.** Call `SpectateeStatus_Set(mvd_pov > 0 ? mvd_pov : -1)` (§5.2).
10. **Mouse grab.** `want = (mvd_freecam && !Multiview_WantsCursor()) || (Multiview_WantsCursor() && !autocvar_hud_cursormode)`. The first case needs relative deltas for freecam look. The second is cursor emulation (`update_mousepos()`, `view.qc:388-393`), which also needs deltas, and they only arrive while the mouse is grabbed (`darkplaces/vid_sdl.c:1337`). Set `cl_demo_mousegrab` to `1` if `want`, else to `mvd_saved_mousegrab`. Write the cvar only when the value changes.
11. **Freecam movement.** If `mvd_freecam`, recompute `camera_direction` from the held keys (§8.2).
12. Test output (§18.1).

### 4.3 `MVD_Leave()` (playback ended without a VM restart, or `mvd_active` dropped)

- Restore `cl_demo_mousegrab`.
- If `mvd_freecam`, call `MVD_FreecamLeave()`, which sets `camera_active=false`. This must happen **before** the body of `Shutdown()` runs: `client/main.qc:177-178` restores `chase_active` from `chase_active_backup` whenever `camera_active` is set, and multiview never fills that backup, so the user's `chase_active` would be reset to 0.
- `setcursormode(0)` if multiview requested the cursor.
- `cvar_set("_cl_mvdemo_state","")`.

### 4.4 Persistence across the seek VM restart

A seek runs `CL_ClearState`, which shuts down the CSQC VM. Everything in §2 is lost; `cl_demo_*` survive.

- `Multiview_Shutdown()` is the first statement of `Shutdown()` (`client/main.qc:163`).
  - If `mvd_active && cvar("cl_demo_seeking")`, write:
    ```
    _cl_mvdemo_state = "mv1 <matchid> <freecam> <last_pov> <pov_gen> <ox> <oy> <oz> <ax> <ay> <az> <list_scroll> <hookbits> <saved_mousegrab>"
    ```
    `<matchid>` is `cl_demo_mvmatchid` with any spaces replaced by `_`. `<pov_gen>` is `mvd_pov_gen` (-1 in freecam). `<o*>`/`<a*>` are `mvd_last_vieworigin`/`mvd_last_viewangles` (`%.2f`). `hookbits` bit0 means `cl_hook_demointermission` already fired in this playback.
    Then, if `mvd_freecam`, call `MVD_FreecamLeave()` (the `chase_active` reason is in §4.3). The pose is already in the string.
  - Otherwise run `MVD_Leave()`, which writes an empty string.
  - In both cases, delete 04's own holder entities, clear the references to networked entities (§2 "Hygiene"), and free the strings.
- Restore in `Multiview_Init()`: only if `cvar("cl_demo_seeking")`, the string starts with `mv1 `, and the matchid matches. On restore:
  - set `mvd_freecam`, `mvd_last_pov`, `mvd_pov_gen`, `mvd_list_scroll` and `mvd_saved_mousegrab`;
  - if freecam, call `MVD_FreecamEnter(o, a)`;
  - the slot-reuse check against `mvd_pov_gen` happens in `MVD_SlotShouldLeave` once `cl_demo_mvslots` has been parsed (§11.4). Seeking back to before a reconnect, when the slot belonged to someone else, therefore counts as a leave.
  - if hookbits bit0 is set, OR `HOOK_INTERMISSION` into `calledhooks` after `calledhooks = 0` (`client/main.qc:121`). This means `Multiview_Init` must run after that line, which it does because it runs at the end of `CSQC_Init`.

The state string is also written right before CSQC issues its own `demo_seek`, as a safety net in case the engine shuts down the VM before the next `Shutdown()`.

### 4.5 Hooks that must not refire on seek

| Site | Change |
|---|---|
| `client/main.qc:980` `cl_hook_demostart` in `Gametype_Init` | Skip if `mvd_active && cvar("cl_demo_seeking")`; still set `calledhooks |= HOOK_START`. |
| `client/main.qc:209` `cl_hook_demoend` in `Shutdown` | Skip if `cvar("cl_demo_multiview") && cvar("cl_demo_seeking")`. |
| `client/view.qc:1803` `cl_hook_demointermission` | Skip while `mvd_seeking`. Let it fire normally once the seek has finished, unless restored hookbits say it has already fired; in that case `calledhooks` already contains it. |
| `client/main.qc:186` `cvar_set("slowmo", …)` | Unchanged. Speed is `cl_demo_speed`, not `slowmo`. |

---

## 5. "Whose view" accessors and every call site

### 5.1 Accessors (in `client/mvdemo.qc`)

```c
int View_POVEntnum()
{
	return mvd_active ? mvd_pov : player_localentnum;
}
entity View_POVEntity()      // NULL in freecam; never indexes CSQCModel_players[-1]
{
	int e = View_POVEntnum();
	return (e > 0) ? CSQCModel_server2csqc(e - 1) : NULL;
}
int View_SelfSlot()          // 0-based slot that counts as "me"
{
	if (!mvd_active) return player_localnum;
	if (mvd_pov > 0) return mvd_pov - 1;
	return min(maxclients, MVD_NOSLOT_MAX); // freecam: a slot index that is not a client
}
```

Why the freecam `View_SelfSlot` value is `min(maxclients, 254)`:
- It is always a valid index for the 255-sized arrays `playerslots[]` (`client/main.qh:84`), `_entcs` (`common/ent_cs.qh:54`) and `CSQCModel_players[]` (`lib/csqcmodel/cl_model.qc:215`).
- For maxclients < 255 it can never be a client, because slot index maxclients is entnum maxclients+1.
- With exactly 255 slots, freecam "self" aliases slot 254. Every use of that is cosmetic (highlight, team tint); listed in §19.
- `player_localnum` is **not** used in multiview. In the DP protocols it is the recorder entnum minus 1, taken from the signon `svc_setview` (`darkplaces/cl_parse.c:4012-4013`, `csprogs.c:1121`), not from the serverinfo byte. CRITIC 1.2's "serverinfo byte, capped at 128" applies only to the QW branch at `cl_parse.c:1749`. It is never a watched player, and if 01 ever gave the recorder a client slot, it would alias that slot.

### 5.2 `spectatee_status` and `current_player`

Refactor `client/main.qc:749-763` (the change-detection block in `NET_HANDLE(ENT_CLIENT_CLIENTDATA)`) into:

```c
void SpectateeStatus_Set(int newstatus)   // client/main.qc, declared in main.qh
{
	if (newstatus != spectatee_status) { hud_dynamic_shake_factor = -1; spectatee_status_changed_time = time; }
	if (autocvar_hud_panel_healtharmor_progressbar_gfx) { /* body of :754-762 verbatim */ }
	spectatee_status = newstatus;
}
```

The handler calls `SpectateeStatus_Set(newspectatee_status)` unless `mvd_active`. In the recorder stream ClientData always arrives with the MV prefix and an owner byte (03 §5.3): the `net_mv` branch at the top of the handler stores it into `MVD_Slot(owner)` and returns before any of the live code runs, so `spectatee_status` is never touched by it. `Multiview_ApplyPOV` applies the watched owner's flags (03 §3).

In multiview, `Multiview_Frame` sets it every frame: POV gives `entnum` (">0 = spectating that entnum"), freecam gives `-1` (observer). Consequences:
- The existing HUD rules work unchanged: player panels hide in freecam (ammo, powerups, pressedkeys, physics…), "Spectating: X" text, and eventchase on spectatee change (`view.qc:756`).
- `player_currententnum` (`client/main.qh:200`) becomes the POV automatically.

`current_player` (`client/view.qc:1719-1723`) becomes:

```c
if (mvd_active)
	current_player = View_SelfSlot();
else if (player_localentnum <= maxclients) current_player = player_localentnum - 1;
else current_player = player_localnum;
```

This covers every `current_player` user without touching it: `hud.qc:728/733`, `hud.qh:330/332`, `view.qc:306`, `shownames.qc:42`, `scoreboard.qc:1746/1764`, `racetimer.qc:121/148/158/254/262`, `radar.qc:327/332`, `score.qc:170`, `infomessages.qc:99/106`. `myteam` (`view.qc:1723`) follows.

### 5.3 Exhaustive site table

Found with `grep -rn 'player_localentnum\|player_localnum\|player_currententnum\|current_player\|spectatee_status\|csqcplayer'` over `client common lib` (server excluded). "Unchanged" means the semantics are already right once §5.2 is in place.

**`player_localentnum`**

| Site | Current | Change |
|---|---|---|
| `client/hud/hud.qc:597` Hud_Dynamic_Frame | `CSQCModel_server2csqc(player_localentnum - 1)` | `View_POVEntity()`; skip `calc_followmodel_ofs` if NULL |
| `client/hud/hud.qc:669` | commented out | none |
| `client/main.qc:765` | comment | none |
| `client/shownames.qc:132` | `this.sv_entnum == player_localentnum` | `== View_POVEntnum()` |
| `client/hud/panel/scoreboard.qc:1905` death scoreboard | `CSQCModel_server2csqc(player_localentnum - 1).death_time` | add `!mvd_active &&` to the condition at `:1904` (no auto scoreboard when the POV dies); use `View_POVEntity()` |
| `client/view.qc:262` viewmodel_animate | `CSQCModel_server2csqc(player_localentnum - 1)` | `View_POVEntity()`; return if NULL |
| `client/view.qc:303` viewmodel_draw | `invehicle = player_localentnum > maxclients` | `mvd_active ? (hud != HUD_NORMAL) : (old expr)`. In multiview `player_localentnum` is the POV's view entity (the vehicle while driving) or R in freecam (02 §9.1), so the old test is not a reliable "in vehicle" signal and would draw the gun while the POV drives a vehicle. `hud` is `STAT(HUD)` of the POV (`view.qc:1672`). |
| `client/view.qc:308` viewmodel_draw | `me = CSQCModel_server2csqc(player_localentnum - 1)` | `View_POVEntity()`; also `mask = 0` when `mvd_active && mvd_pov == 0` (no viewmodel in freecam) |
| `client/view.qc:1719-1722` | current_player | §5.2 |
| `client/view.qc:1725` | `local_player = csqcplayer ? csqcplayer : CSQCModel_server2csqc(player_localentnum - 1)` | `mvd_active ? View_POVEntity() : (old expr)`; the existing `if(!local_player) local_player = this;` fallback stays |
| `client/hud/crosshair.qc:114` | `entcs_receiver(player_localentnum - 1).origin` | `entcs_receiver(View_SelfSlot()).origin` in multiview (the crosshair is hidden in freecam anyway, since `spectatee_status == -1`, `crosshair.qc:227`) |
| `client/hud/panel/strafehud/util.qc:114` | `CSQCModel_server2csqc(player_localentnum - 1)` | `View_POVEntity()` |
| `client/spawnpoints.qc:72` | `entnum == player_localentnum` | unchanged: it is guarded by `!spectatee_status` at `:74`, so it never fires in multiview |
| `common/ent_cs.qh:65` `entcs_is_self` | `sv_entnum == player_localentnum - 1` | `== View_POVEntnum() - 1` (freecam gives -1, so nothing matches) |
| `common/viewloc.qc:99` | `CSQCModel_server2csqc(player_localentnum - 1)` | `View_POVEntity()` (it already returns on NULL) |
| `common/minigames/cl_minigames.qc:157` | | unchanged (minigames out of scope) |
| `common/weapons/weapon/hook.qc:280` | `owner.sv_entnum == player_localentnum - 1` | `== View_POVEntnum() - 1`; in the `autocvar_chase_active` branch (`:283`), use `View_POVEntity()` instead of `csqcplayer` when `mvd_active` |
| `common/weapons/weapon/hook.qc:357` | `if (sv_entnum == player_localentnum) viewmodels[slot].hook = this;` | `== View_POVEntnum()`; also store every hook in `mvd_hook[(sv_entnum-1)*MAX_WEAPONSLOTS+slot]` so `MVD_OnPOVChange` can re-point `viewmodels[slot].hook` |
| `common/weapons/all.qc:745` | `rlplayer = CSQCModel_server2csqc(player_localentnum - 1)` | `View_POVEntity()`; keep the csqcplayer fallback |
| `lib/csqcmodel/cl_player.qc:645` CSQCPlayer_SetCamera | `view = CSQCModel_server2csqc(player_localentnum - 1)` | `View_POVEntity()` (§8) |
| `lib/csqcmodel/cl_model.qc:196` CSQCModel_Draw | `entnum == player_localentnum` → RF_EXTERNALMODEL | `entnum == View_POVEntnum()` |
| `lib/csqcmodel/cl_model.qc:300` ENT_CLIENT_MODEL | same | same |

**`player_localnum`**

| Site | Change |
|---|---|
| `client/csqcmodel_hooks.qc:327` forced player colors | `View_SelfSlot() + 1` |
| `client/main.qc:715` | unchanged (the ClientData handler ignores the result in multiview, §5.2) |
| `client/main.qc:1296` race rank | `entcs_GetName(View_SelfSlot())` |
| `client/hud/panel/scoreboard.qc:2386` | `View_SelfSlot()` |
| `client/hud/panel/scoreboard.qc:2832` | `playerslots[View_SelfSlot()]` |
| `client/hud/panel/score.qc:59` | `View_SelfSlot()` |
| `client/hud/panel/quickmenu.qc:817` | `View_SelfSlot()` |
| `common/gametypes/gametype/survival/cl_survival.qc:54,59` | `View_SelfSlot()` |
| `common/gametypes/gametype/lms/cl_lms.qc:11` | `View_SelfSlot()` |
| `common/gametypes/gametype/race/cl_race.qc:64,146` | `View_SelfSlot()` |
| `common/gametypes/gametype/clanarena/cl_clanarena.qc:16` | `View_SelfSlot()` |
| `common/turrets/cl_turrets.qc:65` | `View_SelfSlot()` |
| `common/mutators/mutator/waypoints/waypointsprites.qc:471` | `View_SelfSlot()` (combined with §13.4) |
| `common/weapons/weapon/arc.qc:1180` | `entcs_receiver(View_SelfSlot())` |
| `common/minigames/cl_minigames.qc:227`, `cl_minigames_hud.qc:329` | unchanged |
| `lib/csqcmodel/cl_model.qc:183,184,235` | §6 |
| `lib/csqcmodel/cl_player.qc:682` | §6 |

**`spectatee_status` / `player_currententnum` users.** All 78 references in client, common and lib work unchanged, because §5.2 makes `spectatee_status` mean "POV entnum, or -1 in freecam". Three need explicit gates:

| Site | Change |
|---|---|
| `client/view.qc:655` `View_SpectatorCamera` | `if (mvd_active) return false;` as the first statement. It sends `Impulse_Send` (`:669`, `:684`), which is dead in demos, and it toggles `chase_active` from `STAT(CAMERA_SPECTATOR)`, which in multiview is the POV player's own stat and meaningless. |
| `client/view.qc:428` `IsZooming` | unchanged |
| `client/view.qc:508`, `:576`, `client/hud/crosshair.qc:234` (`spectatee_status > 0 && STAT(CAMERA_SPECTATOR) == 2`) | Add `!mvd_active &&`. `STAT(CAMERA_SPECTATOR)` only has meaning for a spectating client (`server/client.qc:2524`). A player keeps whatever value they last toggled while spectating, which would otherwise disable zoom and change the crosshair for that POV. |
| `common/effects/qc/globalsound.qc:120,152` | unchanged (`player_currententnum` = POV, so the POV's own footsteps and voice play at camera position, as for a live spectator; in freecam it is the recorder entnum and matches nobody) |

**Other "whose origin" sites that do not use the names above:**

| Site | Change |
|---|---|
| `client/view.qc:807` `View_EventChase` | `current_view_origin = csqcplayer ? csqcplayer.origin : pmove_org`. In multiview `csqcplayer` is NULL and `pmove_org` is the POV's interpolated origin from the POV record in POV mode but the recorder entity in freecam (02 §9.5); using the CSQC model origin keeps the death, vehicle and spectatee-change chase cameras identical to the live spectator path. Change it to `(mvd_active && this) ? this.origin : (old expr)`. `this` is `local_player` = `View_POVEntity()` (`view.qc:1725-1730`). |
| `client/hud/panel/radar.qc:332` self arrow | `entcs_receiver(current_player).origin`. In freecam `current_player` is the no-slot index, so the arrow would be drawn at `'0 0 0'`. When `mvd_active && mvd_freecam`, draw it at `view_origin` instead (set correctly by §8.3). |
| `client/hud/panel/radar.qc:305` waypoint icons | Add `if (it.mvd_wp_isrec && !MVD_WaypointVisible(it)) continue;` (inside the `IL_EACH` body), so the radar applies the same POV filter as `Draw_WaypointSprite` (§13.4). |
| `common/vehicles/vehicle/raptor.qc:795-796` (`pmove_org`/`pmove_vel` drop mark) | Only runs for the local raptor driver HUD; in multiview it would use the recorder origin. Gate with `!mvd_active` (no drop mark preview in multiview). |

**`csqcplayer` users.** In multiview `csqcplayer` is always NULL (§6), and these sites must tolerate that:

| Site | Change |
|---|---|
| `client/hud/panel/physics.qc:66-69`, `client/hud/panel/strafehud.qc:54-57` | Both bail when `!csqcplayer`. In multiview replace the `csqcplayer` uses with `strafeplayer` (already `View_POVEntity()` via util.qc). Velocity comes from `pmove_vel`, which 02 fills from the POV velocity. Change the guard to `if (!strafeplayer || (!mvd_active && !csqcplayer)) return;` and the velocity source to `vector strafevelocity = mvd_active ? pmove_vel : csqcplayer.velocity;` (`physics.qc:85`, `strafehud.qc:195`). `strafehud.qc:101` `IS_DUCKED(csqcplayer)` becomes `IS_DUCKED(strafeplayer)` when `mvd_active`. |
| `client/hud/crosshair.qc:209-299` | Alpha logic: all reads are guarded by `if (csqcplayer)` or are writes to `csqcplayer.alpha`. Wrap `:209-210` in `if (csqcplayer)`; `csqcplayer.alpha = …` on NULL is a runtime error. |
| `client/view.qc:583-584,807` | Already guarded. |
| `common/mapobjects/target/music.qc:279`, `teleporters.qc:138`, `player_skeleton.qc:183`, `csqcmodel_hooks.qc:532,767` | Fine with NULL. |
| `client/hud/panel/strafehud/extra.qc:241` `sound7(csqcplayer, …)` | Fine with NULL: the sound then plays on world with `ATTN_NONE`, which is what `HitSound` already does (`sound7(NULL, …)`, `view.qc:957`). No change. |

---

## 6. CSQCModel `islocalplayer` during multiview (the wire layout trap)

Facts:
- The server writes the `anim_lower_*` fields only when `!islocalplayer` (`common/csqcmodel_settings.qh:74-77`), where `islocalplayer = (this == to)` (`lib/csqcmodel/sv_model.qc:35`). It puts the same bit into `psf` as `ISPLAYER_LOCAL` (`sv_model.qc:40`, present since `4d91f9f38e`, 2018).
- For `to == recorder`, no player model is the recorder, so **the bit is 0 for every player** in the recorder stream.
- The client currently re-derives the bit as `entnum == player_localnum + 1` (`lib/csqcmodel/cl_model.qc:235`). Here `player_localnum + 1` is the entnum of the first `svc_setview` (§1). So the parse is correct only as long as no player csqcmodel ever has the recorder's entnum. Any mismatch between the wire bit and the client's guess (for example a KEY stream whose setview names a different entnum than the base stream, or an 01 recorder that occupies a client slot) is a misparse of `anim_lower_*` and a stream desync, on stock engines as well. Reading the bit removes the whole class.

### 6.1 Changes (not gated: equivalence argued in §6.3)

1. `lib/csqcmodel/cl_model.qc:235`: `bool islocalplayer = boolean(psf & ISPLAYER_LOCAL);`
2. `lib/csqcmodel/cl_model.qc:183-184` (CSQCModel_Draw):
   `islocalplayer = boolean(this.isplayermodel & ISPLAYER_LOCAL); isnolocalplayer = isplayer && !islocalplayer;`
3. `lib/csqcmodel/cl_player.qc:682` (CSQCPlayer_PostUpdate): `if (!(this.isplayermodel & ISPLAYER_LOCAL)) return false;`. The bit is set at `cl_model.qc:239` before `CSQCPlayer_PostUpdate` runs at `:287`, so the order is fine.

Result in multiview:
- No player is "local", so `csqcplayer` stays NULL and prediction never runs. Every player is interpolated (`CSQCModel_Draw` `:188`, `!CSQCPlayer_IsLocalPlayer` → `InterpolateOrigin_Do`).
- `CSQCPlayer_ModelAppearance_Apply(…, ISPLAYER_LOCAL)` (`csqcmodel_hooks.qc:741`) treats every model as "other". That is correct for forced models: the POV player keeps their real model in third person. `cl_forcemyplayermodel`/`cl_forcemyplayercolors` do not apply to the POV; this is documented.

### 6.2 What `player_localnum` still means in multiview

Nothing used by csqcmodel. It is never read on a multiview path (§5.1).

### 6.3 Equivalence for live play and normal demos

On the server, `this == to` exactly when the model's edict is the receiving client's edict. On the client, `player_localnum` is `cl.realplayerentity - 1` (`darkplaces/csprogs.c:1121`). In the DP protocols that is the entnum of the first `svc_setview` after `CL_ClearState` (`darkplaces/cl_parse.c:4012-4013`; `:1749` is the QW branch only), and the server sends `client->clientcamera = PRVM_NUM_FOR_EDICT(client->edict)` there during signon (`darkplaces/sv_main.c:904-906`), i.e. the receiving client's own edict. So `psf & ISPLAYER_LOCAL == (entnum == player_localnum + 1)` for every live message and for every single-client server or client demo recorded since the bit was introduced (`4d91f9f38e`, 2018). Later setviews (spectating via `clientcamera`, vehicles) do not change `realplayerentity`. Vehicles: `player_localentnum` is the vehicle, but `this == to` is still the player edict, and so is `player_localnum + 1`: same. Demos recorded with csprogs older than `4d91f9f38e` would play with the embedded old csprogs anyway, so they are unaffected. No behaviour change.

Byte-identical live output: the MV marker is the unused linked-entity id 0 (03 §2.3), not a new registry entry, so the `LinkedEntities` numbering and every live header byte stay as today. Test 22 can compare raw CSQC payloads (03 §13.2, T3).

---

## 8. Camera

### 8.1 POV mode

`CSQCPlayer_SetCamera` (`lib/csqcmodel/cl_player.qc:573`) with `view = View_POVEntity()`:
- `csqcplayer` is NULL, so the prediction block at `:580-642` is skipped.
- `:645-653`: `InterpolateOrigin_Do(view)`; `view.view_ofs = '0 0 1' * vh`, where `vh = PHYS_VIEWHEIGHT(NULL)` is `STAT(VIEWHEIGHT)` and therefore the POV's; then `CSQCPlayer_CalcRefdef(view)`. The angles there are the `view_angles` global, which 02 fills from the POV's interpolated full-precision `v_angle`; punch comes from `view_punchangle`/`view_punchvector`.

This is exactly how a live spectator's camera works (spectatee csqcmodel origin + `STAT(VIEWHEIGHT)` + engine view angles). No new camera code is needed in POV mode.

- Third person: the user's `chase_active` works through `CSQCPlayer_ApplyChase` (`cl_player.qc:446`). `chase_front` uses `spectatee_status != -1`, which is fine.
- Eventchase (death, vehicle, spectatee change) works through `WantEventchase` with `spectatee_status > 0` (`view.qc:732-765`).
- Vehicles: `hud = STAT(HUD)` is the POV's, so `View_EventChase` (`:772`) uses `vehicle_chase` because `spectatee_status > 0`.

### 8.2 Freecam

Reuse `CSQC_Demo_Camera` (`client/view.qc:1896`) without touching the user's archived `camera_*` cvars.

- New global `bool mvd_freecam` (§2). In `CSQC_Demo_Camera`, replace `autocvar_camera_free` at `:1984` and `:1998` with `(autocvar_camera_free || mvd_freecam)`. Also replace `autocvar_camera_look_player` at `:1919`, `:1940` and `:1965` with `(autocvar_camera_look_player && !mvd_freecam)`, and `autocvar_camera_reset` at `:1901` with `(autocvar_camera_reset && !mvd_freecam)`. `camera_look_player` aims at `view_origin`, which in freecam is the camera itself, and `camera_reset` would switch to chase mode around the recorder.
- `View_DemoCamera` (`client/view.qc:1421`), new first statement:
  ```c
  if (mvd_active) { if (mvd_freecam) CSQC_Demo_Camera(); return; }
  ```
  This keeps the legacy `camera_enable` path from turning `chase_active`/`cl_demo_mousegrab` on and off underneath multiview.
- `MVD_FreecamEnter(vector org, vector ang)` (in `view.qc`, next to the camera globals at `:1893`):
  ```c
  camera_offset = current_camera_offset = current_position = org;
  current_origin = org; mouse_angles = current_angles = ang; mouse_angles.z = current_angles.z = 0;
  camera_direction = '0 0 0'; camera_roll = 0; camera_mode = CAMERA_FREE;
  camera_active = true;  // enables +forward etc. in ConsoleCommand_macro_movement (cl_cmd.qc:640)
  mvd_freecam = true;
  ```
  - Pre-setting `camera_mode = CAMERA_FREE` keeps `CSQC_Demo_Camera`'s reset branch (`:1901`, `!camera_mode`) from running, because that branch would zero the angles.
  - The movement commands are registered only when `isdemo()` at init (`client/command/cl_cmd.qc:605-614`), which holds for demos.
- `MVD_FreecamLeave()`: `mvd_freecam = false; camera_active = false; camera_direction = '0 0 0'; camera_roll = 0;`.
- **Movement is derived, not counted.** The stock `+forward`/`-forward` handlers increment and decrement `camera_direction` only while `camera_active` (`client/command/cl_cmd.qc:586-598`, gate at `:639`). An unmatched half therefore drifts forever. Two cases cause one: a key held while entering freecam (its `+` went to the engine, its `-` arrives with `camera_active` set), and a key released after leaving freecam. Zeroing on enter or leave does not fix the first case. So in freecam, `Multiview_Frame` step 11 **overwrites** `camera_direction` every frame (it runs before `View_DemoCamera`):
  ```c
  vector d = '0 0 0';
  for (int i = 0; i < mvd_held_count; ++i) {
      string b = getkeybind(mvd_held_key[i]);
      if (b == "+forward") d.x += 1;  else if (b == "+back")      d.x -= 1;
      else if (b == "+moveleft") d.y += 1; else if (b == "+moveright") d.y -= 1;
      else if (b == "+moveup" || b == "+jump") d.z += 1; else if (b == "+movedown" || b == "+crouch") d.z -= 1;
  }
  camera_direction = d;
  ```
  - `mvd_held_key[]` is maintained by `Multiview_InputEvent` for **every** key event of type 0/1, including ones it does not swallow, before any yield check. A down event adds the key if it is absent; an up event removes it. If the list is full, the event is ignored.
  - Tracking does not depend on the mode: it is **not** cleared on freecam enter or leave, so a key held across the toggle keeps moving and stops when released. It is cleared when `autocvar__menu_alpha > 0` (menu open) and when multiview deactivates. The engine routes a release to the destination its press went to (`tbl_keydest`, `darkplaces/keys.c:1864-1883`), so a key pressed in game and released while the console is open still delivers its up event to CSQC. Focus loss goes through `Key_ReleaseAll`, which also sends releases. A stuck entry is therefore unlikely; pressing and releasing the key clears it in any case.
  - Keys swallowed by multiview (arrows etc.) are filtered out by their bind lookup: `LEFTARROW` is `+moveleft` by default (`binds-xonotic.cfg:7`), so `MVD_KB_*` keys are explicitly excluded from the sum.
  - Console-issued `+forward` (no key) therefore does **not** move the freecam. The harness uses `cl_cmd mvdemo hold <key>`/`release <key>` instead (§18.2).
  - `camera_roll` keeps the stock counter behaviour (no default binds).
- Mouse look needs relative deltas (`getmousepos()` at `view.qc:1932`). This requires `cl_demo_mousegrab 1` (`darkplaces/vid_sdl.c:1337`) and no cursor mode; §4.2 step 10 and §10 handle both.
- `CSQC_Demo_Camera` moves a fixed step per frame, so speed depends on framerate. Known; unchanged. It works while paused (§19).
- `View_POVEntnum() == 0` in freecam, so no model gets `RF_EXTERNALMODEL` and no viewmodel is drawn (§5.3).
- `CSQCPlayer_SetCamera` finds `view == NULL` and leaves the engine refdef, and `View_DemoCamera` then overrides `VF_ORIGIN`/`VF_ANGLES`.

### 8.3 `Multiview_PostCamera()`

Called in `CSQC_UpdateView` right after `View_DemoCamera();` (`client/view.qc:1839`). It stores `mvd_last_vieworigin = getpropertyvec(VF_ORIGIN)` and `mvd_last_viewangles = getpropertyvec(VF_ANGLES)`. These are used for freecam entry (F, or a leave with no successor), the state string and MVTEST.

In freecam it also sets `view_origin = mvd_last_vieworigin; view_angles = mvd_last_viewangles; MAKE_VECTORS(view_angles, view_forward, view_right, view_up);`. The stock code captures these at `view.qc:1748-1750`, **before** `View_DemoCamera`, so in freecam they would hold the engine's recorder-entity view. The drawables (`:1842`), waypoint distance fades, shownames distance, the 2D HUD, the radar self arrow (§5.3) and the next frame's early users then use the real camera. Known residual: `WarpZone_FixView` (`:1735`) runs before the freecam pose is applied, so a freecam inside a warpzone is not transformed.

---

## 9. Input: `Multiview_InputEvent`

### 9.1 How input reaches CSQC during demo playback

- `CSQC_InputEvent` is called only when `key_dest == key_game` (`darkplaces/keys.c:2050`; escape at `:1953`). Console, chat (`key_message`) and menu input never reach it, so typing in the console is safe.
- Key repeats are delivered as additional down events, because the engine does not filter them before CSQC.
- **F1-F12 never reach CSQC** (`keys.c:1966-1984` sends them straight to binds). "F" means the letter key: `nPrimary == 'f'`.
- If CSQC returns true for a key-down, the bind's `+cmd` is not run. On key-up, the engine runs `-cmd` only if CSQC returns false (`keys.c:2051-2066`). **So for every key multiview handles, it must swallow both the down and the up event.** Otherwise default binds misfire: `LEFTARROW` → `-moveleft` (`binds-xonotic.cfg:7`) would decrement `camera_direction.y` (`cl_cmd.qc:598`) without a matching `+`, and freecam would drift.
- Mouse buttons arrive as `K_MOUSE1`/`K_MOUSE2` key events whether or not the mouse is grabbed.
- Mouse motion: type 2 (relative) when grabbed and not in cursor mode; type 3 (absolute, conwidth/conheight space) when `setcursormode(1)` is active (`darkplaces/cl_input.c:530-547`).

### 9.2 Integration point

`client/main.qc:496` `CSQC_InputEvent`. Insert as the first statement after `TC(int, bInputType);` at `:498`:

```c
if (Multiview_InputEvent(bInputType, nPrimary, nSecondary))
	return true;
```

Order inside `Multiview_InputEvent`:
1. If `!mvd_active`, return false.
2. For types 0/1, update `mvd_held_key[]` (§8.2). This never consumes the event.
3. **Release of a key multiview holds:** for type 1, if the key's `MVD_KB_*` bit is set, clear it and return true. This runs **before** the yield checks, because the UI state may change between press and release (for example TAB-UI opened while SPACE is held), and an unswallowed release would run an unmatched `-cmd`.
4. Yield (return false, leaving the event to the existing chain) if any of these holds:
   - `autocvar__hud_configure`
   - `autocvar__menu_alpha > 0`
   - `scoreboard_ui_enabled` (TAB-UI owns arrows, Space and Enter: `client/hud/panel/scoreboard.qh:40`)
   - `autocvar__con_chat_maximized` (the maximized chat owns the cursor and the wheel: `client/hud/panel/chat.qc:14-40`)
   - `QuickMenu_IsOpened()`
   - `HUD_MinigameMenu_IsOpened()`
   - `HUD_Radar_Clickable()`

   **Not** `mv_active`: the map-vote screen ignores all input during demo playback (`MapVote_InputEvent` returns false when `isdemo()`, `common/mapvoting/cl_mapvoting.qc:731`; `HUD_WouldShowCursor` likewise checks `mv_active && !isdemo()`, `client/hud/hud.qc:667`). Yielding to it would disable the multiview controls for the whole intermission, exactly when the viewer wants to seek back. (`mv_` is the mapvote prefix, which is why this spec uses `mvd_`.)
5. Handle the event (§9.3).

### 9.3 Event handling

- **Type 3 (absolute mouse).** If `Multiview_WantsCursor()`: `mousepos = (nPrimary, nSecondary)`; if `mvd_drag_timeline`, update the hover time; return true. Otherwise return false.
- **Type 2 (relative mouse).** Return false; the freecam reads `getmousepos()` itself.
- **Types 0/1 (keys).** Map the key to a bit `MVD_KB_*`.
  - Down while the bit is already set: a repeat. Swallow it (return true) and do nothing.
  - Down: set the bit, run the action, return true.
  - Up: handled in step 3 of §9.2 (swallowed if the bit is set); otherwise return false.
  - Exception: `K_MWHEELUP`/`K_MWHEELDOWN` send down and up per notch; act on down only.

Key map:

| Key (nPrimary) | Action (all go through the functions in §18.2) |
|---|---|
| `K_MOUSE1` | If the cursor is shown and over the panel: timeline → start a drag (`mvd_drag_timeline = true`, seek on release), list row → `MVD_SetPOV(row.entnum)`. Otherwise: next player, `MVD_SetPOV(MVD_ListCycleFrom(base, +1))` (the next row of the panel list, §11.2), where `base = cvar("cl_demo_pov")` (the pending value, so two clicks in one frame advance twice), or `mvd_last_pov` if that is 0. If there is no eligible player, do nothing. |
| `K_MOUSE1` up | If `mvd_drag_timeline`: `MVD_SeekAbs(t_at_cursor)`, then `mvd_drag_timeline = false`. Because releases are handled in step 3 of §9.2, the drag seek must run there: when the `MOUSE1` bit is cleared and `mvd_drag_timeline` is set, seek and then return true. |
| `K_MOUSE2` | Previous player (`dir = -1`), with the same base rule. Over the panel: same as outside. |
| `K_MWHEELUP` / `K_MWHEELDOWN` | If `IsZooming(true) && autocvar_cl_zoomscroll && autocvar_cl_zoomscroll_scale != 0`: return false, leaving it to `View_InputEvent` zoom scroll (`view.qc:465-483`). Otherwise `mvd_list_scroll -= / += 1`, clamped to `[0, max(0, rows_total - rows_visible)]`. Always swallowed otherwise, so `weapnext`/`weapprev` never run. |
| `'='`, `K_KP_PLUS` | `localcmd("demo_speedup\n")` |
| `'-'`, `K_KP_MINUS` | `localcmd("demo_speeddown\n")` |
| `K_BACKSPACE` | `cvar_set("cl_demo_speed","1")` (reset to 1x) |
| `K_LEFTARROW` / `K_RIGHTARROW` | `MVD_Skip(-1 / +1)` (§9.4) |
| `K_SPACE`, `K_PAUSE` | `localcmd("pausedemo\n")` |
| `'f'` | `MVD_ToggleFreecam()` (§11.3) |
| `K_CTRL` (held, freecam only) | While held, `Multiview_WantsCursor()` returns true (cursor shown, look frozen). Not swallowed, so `hudShiftState` tracking in `CSQC_InputEvent` (`main.qc:533-538`) still sees it. |

Not handled, so it passes to binds: `K_UPARROW`/`K_DOWNARROW` (so `+forward`/`+back` drive freecam), WASD, `K_TAB` (scoreboard), `K_ESCAPE`, and every other key.

### 9.4 Skip and seek

```c
void MVD_SeekAbs(float t)
{
	t = bound(0, t, (mvd_length > 0) ? mvd_length : max(0, t));
	MVD_WriteState();                         // §4.4 safety net
	mvd_seek_local_target = t; mvd_seek_local_frame = framecount; mvd_seek_local_pending = true;
	localcmd(sprintf("\ndemo_seek %.3f\n", t));
	if (autocvar_cl_mvdemo_test >= 2) MVD_TestEvent("seek", ftos(t));
}
void MVD_Skip(int dir)
{
	float base;
	if (mvd_seek_local_pending) base = mvd_seek_local_target;          // issued, engine may not have seen it yet
	else if (cvar("cl_demo_seeking")) base = cvar("cl_demo_seektarget");
	else base = cvar("cl_demo_time");
	MVD_SeekAbs(base + dir * max(1, cvar("cl_demo_skipstep")));
}
```

Basing a skip on the pending target makes repeated presses accumulate (three presses of → mean +30 s) instead of all starting from the same `cl_demo_time`. The local target covers the window between `localcmd` and the engine executing `demo_seek` (several presses in one frame, or `cl_cmd mvdemo key RIGHTARROW` three times on one console line). `cl_demo_seektarget` covers the time after a VM restart wiped the local. `mvd_seek_local_pending` is cleared in §4.2 step 2.

### 9.5 Bind conflicts (documented in the cfg comment and help text)

| Default bind | Effect in multiview playback |
|---|---|
| `MOUSE1 +fire`, `MOUSE2 +fire2` (`binds-xonotic.cfg:25-26`) | swallowed; next/prev player |
| `MWHEELUP/DOWN weapnext/weapprev` (`:30-31`) | swallowed; list scroll (unless zooming) |
| `SPACE +jump` (`:11`) | swallowed; pause |
| `LEFTARROW/RIGHTARROW +moveleft/+moveright` (`:7,:9`) | swallowed; skip. Freecam strafing is A/D only. |
| `f +use` (`:44`) | swallowed; freecam toggle |
| `PAUSE pause` (`:53`) | swallowed; `pausedemo` |
| `-`/`=` | swallowed. **Conflicts with `input-demoseeking.cfg`**, which binds `-` to a seek; documented. Users can still use `seekdemo` from the console. |

---

## 10. Cursor

```c
bool Multiview_WantsCursor()
{
	if (!mvd_active || !autocvar_hud_panel_multiview || !autocvar_cl_mvdemo_cursor) return false;
	if (mvd_freecam) return boolean(hudShiftState & S_CTRL);
	return true; // POV mode: cursor always shown, mouse look is not needed
}
```

- `client/hud/hud.qc:663` `HUD_WouldShowCursor`: add `if (Multiview_WantsCursor()) return true;` after the `mv_active` check at `:667`. The existing toggle (`:808-815`) then calls `setcursormode` and handles the one-frame `cursor_active == -1` skip.
- `client/view.qc:1071` `HUD_Mouse`, in the non-configure else-branch (`:1097-1105`): add `if (Multiview_WantsCursor()) Multiview_Mouse();`. `Multiview_Mouse` computes hover (row index and time under the cursor) from the rects cached by the last panel draw and sets `cursor_type = CURSOR_NORMAL`. With `hud_cursormode 0`, `update_mousepos()` (`view.qc:388`) already integrates deltas, and §4.2 step 10 keeps `cl_demo_mousegrab 1` so the deltas exist.
- `View_Lock` (`view.qc:1397-1419`) is unchanged. With `hud_cursormode 1` (the default) it does not lock the view for the cursor, and the POV camera ignores the mouse anyway.
- Clicks are processed in `Multiview_InputEvent` against rects cached by the panel draw (`mvd_rect_*`, valid only if `mvd_rects_frame == framecount - 1 || == framecount`). Before the first draw after a VM restart, clicks are not consumed as panel clicks; they act as next/prev.

---

## 11. POV selection, list order and leaving targets

### 11.1 Eligibility

```c
bool MVD_SlotPresent(int e)        // e = entnum; engine-side truth, valid immediately after a VM restart
{
	return e >= 1 && e <= maxclients && mvd_slot_gen[e - 1] >= 0;
}
bool MVD_SlotEligible(int e)       // for picking and cycling
{
	if (!MVD_SlotPresent(e)) return false;
	if (!playerslots[e - 1].gotscores) return false;                    // CSQC does not know them yet
	return entcs_GetSpecState(e - 1) == 0;                              // playing (common/ent_cs.qh:77-88)
}
```

- This mirrors live spectating: `SpectateUpdate` drops a spectatee that is no longer `IS_PLAYER`.
- `entcs_GetSpecState` reports `ENTCS_SPEC_PURE` for every slot whose scores have not arrived yet (`!playerslots[i].gotscores`, `ent_cs.qh:79-83`), and `playerslots[]` entries are created by `Playerchecker_Think` only every 0.2 s (`client/main.qc:420-458`). Right after a VM restart (every seek) *every* slot looks like a spectator for a few frames. Eligibility is therefore never used to decide that the watched player left (§11.4).
- Pure spectators and CA/survival "in scoreboard" dead players are skipped. Dead players in DM-like modes stay players, so the POV stays on them during respawn.
- Bots are eligible: they appear in `cl_demo_mvslots` with flags bit0, and entcs reaches them.

### 11.2 Cycle order

**Next / previous (LMB / RMB, `cl_cmd mvdemo next`, a click outside the panel) follow the on-screen player list** (decision of the review round): `MVD_ListCycleFrom(base, dir)` builds the panel's list (`MVD_BuildList`, scoreboard order, §14.3: teams in scoreboard order, players by score inside each team, only eligible slots), finds `base` in it and returns the entry `dir` rows away, wrapping. So the highlight always moves exactly one row, and the mouse wheel, which scrolls that list, scrolls the same order. With one entry it returns that entry.

If `base` is not in the list (free camera with no previous POV, a player who just left or became ineligible), it falls back to `MVD_CycleFrom(base, dir)`: `e = base + dir, …` over `1..maxclients`, wrapping, the first eligible entnum other than `base`, or `base` itself if it is the only eligible one, 0 if nothing is eligible; `base == 0` starts from 0 (dir +1) or `maxclients + 1` (dir -1). The automatic picks (first POV, follow-on-leave, §11.4) keep this entnum order, which matches the server's `SpectateNext` (`server/client.qc:1992`) and does not depend on scores.

- The order changes when scores reorder the list; next/prev always use the order drawn in the current frame.
- Clicking a row selects exactly that row.

### 11.3 `MVD_SetPOV(int e, string reason)` and `MVD_ToggleFreecam()`

```c
void MVD_SetPOV(int e, string reason)   // request only; applied by Multiview_Frame step 8 next frame
{
	if (e > 0 && !MVD_SlotEligible(e)) return;
	mvd_autopick_pending = false;
	if (e > 0) mvd_last_pov = e;
	cvar_set("cl_demo_pov", itos(e));
	if (autocvar_cl_mvdemo_test >= 2) MVD_TestEvent("pov", reason);
}
void MVD_ToggleFreecam()
{
	int pending = cvar("cl_demo_pov");      // not mvd_freecam: two presses in one frame must toggle twice
	if (pending == 0 && mvd_autopick_pending) { mvd_autopick_pending = false; return; } // -> freecam (step 8)
	if (pending == 0) {
		int n = MVD_SlotEligible(mvd_last_pov) ? mvd_last_pov : MVD_CycleFrom(mvd_last_pov, +1);
		if (n) MVD_SetPOV(n, "key");           // no eligible player: stay in freecam
	}
	else MVD_SetPOV(0, "key");
}
```

`MVD_SetPOV` never touches `mvd_pov`, `mvd_freecam` or the camera globals. Freecam enter and leave happen in `Multiview_Frame` step 8, which treats an external `cl_demo_pov` write (user, harness, engine) exactly like one from the UI. This is the only way to keep `mvd_pov`, the engine-copied stats and the angles from the same frame consistent (§1).

The one-frame delay is not visible to the user: input events arrive between frames, so a click's `cvar_set` precedes the next `CL_VM_UpdateView`'s stat copy, and that frame already shows the new POV. Only steps 6/7 (leave, autopick) request from inside a frame, and they show the old slot for one more frame.

### 11.4 Leaving targets

See §4.2 step 6.

```c
bool MVD_SlotShouldLeave(int e)
{
	if (mvd_seeking || gettime(GETTIME_REALTIME) < mvd_settle_until) return false; // data not settled
	if (!MVD_SlotPresent(e)) return true;                                   // disconnect
	if (mvd_pov_gen >= 0 && mvd_slot_gen[e - 1] != mvd_pov_gen) return true;  // slot reused
	if (!playerslots[e - 1].gotscores) return false;                        // unknown != left
	return entcs_GetSpecState(e - 1) != 0;                                  // spectator / eliminated
}
```

A leave is any of:
- the slot is absent from `cl_demo_mvslots` (disconnect);
- the generation differs from the one recorded when this POV was selected (`mvd_pov_gen`). The slot was reused by a new client, so the person being watched is gone even though the entnum still exists. This also covers seeking back to before a reconnect;
- the scores are known and `entcs_GetSpecState != 0` (became a spectator, or eliminated in CA).

The 0.5 s settle window after a VM restart or after a seek ends exists because `cl_demo_mvslots` and the entcs/scores data are rebuilt from the KEY stream over the first frames. Without it, every seek would immediately "lose" the watched player.

Successor: next in cycle order, else freecam at the last camera pose. A seek that lands at a time when the watched player is not connected follows the same path once the settle window has passed.

---

## 12. POV switch resets: `MVD_OnPOVChange(int from, int to)`

This runs in `Multiview_Frame` (§4.2 step 8), before `stats_get()`. The engine has already copied the new slot's stats, because `mvd_pov` is always the cvar value sampled at frame start, which is the value the engine used (§1, §11.3). Resyncing hit-sound counters against the *old* slot's stats would play a spurious sound on the next frame. That is why a POV change requested inside the frame is never applied in the same frame.

1. `SpectateeStatus_Set(to > 0 ? to : -1)`. This covers `hud_dynamic_shake_factor = -1`, `spectatee_status_changed_time = time` (which drives the shownames suppression at `shownames.qc:48` and eventchase at `view.qc:758`), and the health/armor progressbar resets (`main.qc:754-762`). The hitsound `unaccounted_damage` reset (`view.qc:908-911`) follows from the status change.
2. **View smoothing:**
   - `entity v = View_POVEntity(); if (v) v.csqcmodel_teleported = 1;` makes `CSQCPlayer_ApplySmoothing` re-seed `stairsmoothz` (`lib/csqcmodel/cl_player.qc:225-226`). `CSQCModel_Draw` clears the flag after the next draw (`cl_model.qc:213`).
   - `viewheightavg = STAT(VIEWHEIGHT); smooth_prevtime = time;` (globals at `cl_player.qc:218-219`; `stairsmoothz` is at `:215`).
3. **Viewmodel effects:** hoist the function-local statics into file scope:
   - `calc_followmodel_ofs` (`view.qc:120-122`): `vel_average`, `gunorg_adjustment_highpass/lowpass`;
   - `leanmodel_ofs` (`:171-174`): `gunangles_prev/highpass/adjustment_*`;
   - `bobmodel_ofs` (`:206-221`): `oldonground`, `hitgroundtime`, `bobmodel_scale`, `time_ofs`, `avg_xyspeed`.

   Add `void View_ResetModelEffects()` that zeroes them, with `gunangles_prev = view_angles`, and `cl_followmodel_ofs = '0 0 0'`. Call it here.
4. **Hit and kill sounds:** hoist the statics in `UpdateDamage`/`HitSound` (`view.qc:890-978`: `damage_total_prev`, `damage_dealt_time_prev`, `hitsound_time_prev`, `typehit_time_prev`, `kill_time_prev`). Add `void View_HitSounds_Resync()` that sets each `*_prev` to the current `STAT(HITSOUND_DAMAGE_DEALT_TOTAL)`, `STAT(HIT_TIME)`, `STAT(TYPEHIT_TIME)`, `STAT(KILL_TIME)` and sets `unaccounted_damage = 0`. Call it here. Without it, every switch would play a spurious hit or kill sound because the new POV's stat values differ from the old one's.
5. **Zoom and eventchase:** `current_viewzoom = 1; zoomin_effect = 0; eventchase_current_distance = 0; eventchase_running = false; avgspeed = 0;`.
6. **Weapon, inventory, status effects, accuracy and ClientData flags:** `Multiview_ApplyPOV(to)` (03 §3) copies the POV's `MVD_Slot` store into the globals (§13.2-13.5, 03 §3 table, including `prev_health`/`prev_p_health` resets). For `to == 0` (freecam), or a POV with no store yet, set `viewmodels[s].activeweapon = viewmodels[s].switchweapon = viewmodels[s].switchingweapon = WEP_Null` for each slot, so `viewmodel_draw` is not even called (`view.qc:1742-1745`) and `HitSound`'s arc check (`:918-925`) sees no weapon. For hooks: `viewmodels[s].hook = mvd_hook[(to-1)*MAX_WEAPONSLOTS+s]`, or NULL, for each slot `s`.
7. **Centerprints:** `centerprint_KillAll()`. Private centerprints of the previous POV must not linger. Global ones are lost too; accepted.
8. **Race timer:** nothing; it already tracks `current_player` changes (`racetimer.qc:121,148`).
9. Optional damage-text and crosshair-hit indicators carry over; this is harmless and left alone.

### 12.1 After a seek

The VM is fresh, so every static is at its initial value. `Multiview_Init` calls `View_HitSounds_Resync()` on the first `Multiview_Frame` (flag `mvd_need_resync`). Also, while `mvd_seeking`, `HitSound()` (`view.qc:914`) returns early: `if (mvd_seeking) { View_HitSounds_Resync(); return; }`.

### 12.2 At high speed

If `mvd_speed > autocvar_cl_mvdemo_hitsounds_maxspeed`, `HitSound()` resyncs and returns without playing sounds. This avoids machine-gun hit sounds at 8-16x.

---

## 13. Recorder superset payloads and client-side filtering

### 13.1 Pattern: prefix byte 0 (wire owned by 03 §2.3)

Following R1, 03 never changes the layout of an existing message and never adds a networked registry entry. When `IS_RECORDER(to)`, the server writes:

```
[u8 0x00 = NET_MV_PREFIX][u8 real linked-entity id][guard marker if !NDEBUG][MV block][unchanged payload]
```

Client, in one place: `CSQC_Ent_Update` (`client/main.qc:878`), right after `int t = ReadByte();` (`:881`), before the `DP_CSQC_ENTITY_REMOVE_IS_B0RKED` block (`:896`):
```c
net_mv = false;
if (t == NET_MV_PREFIX) { net_mv = true; mvd_stream = true; t = ReadByte(); }
```
and `net_mv = false;` again right after the `FOREACH(LinkedEntities, …)` dispatch (before `time = savetime;`), so temp-entity readers that share code (`ReadWepent`) never see a stale `true`. When `!isdemo()`, a prefixed message is a bug: developer builds `LOG_FATAL("MV prefix in live stream")`.

Temp entities: in `CSQC_Parse_TempEntity` (`client/main.qc:1010`), right after `int nTEID = ReadByte();` (`:1013`):
```c
net_mv_te_hide = 0;
if (nTEID == NET_MV_TE_PREFIX) { mvd_stream = true; net_mv_te_hide = ReadShort(); nTEID = ReadByte(); }
```
`net_effect`'s handler (`common/effects/all.qc:12`) reads the message as today and skips the spawn if `net_mv_te_hide && net_mv_te_hide == View_POVEntnum()`.

Each handler branches on `net_mv` and reads the MV block first. Owner-tagged data goes into the per-slot store `MVD_Slot(owner)` (03 §3, file `client/mvdemo_slots.qc`); `Multiview_ApplyPOV(mvd_pov)` copies the watched owner's store into the HUD globals (called from `MVD_OnPOVChange`, §12 step 6, and once per frame from `Multiview_Frame` after step 8, before HUD drawing). Data whose owner equals the POV is also applied immediately after it is read, so the HUD has no one-frame lag.

Generic client helper:

```c
bool MVD_OwnerVisible(int owner) { return mvd_active ? (owner == mvd_pov && owner > 0) : false; }
```

On a stock engine `mvd_active` is false and no POV exists, so owner-tagged private data is stored but never applied (freecam semantics, 03 §14.8).

| Message (def site) | MV block written by 03 | 04 handling |
|---|---|---|
| `_ENT_CLIENT_INIT` (`common/net_linked.qh:33`) | u8 `MVDEMO_QC_VERSION`, u8 maxclients (03 §5.2) | store in `mvd_stream_qcversion`/`mvd_stream_maxclients`; warn once if the version is newer than ours |
| `ENT_CLIENT_CLIENTDATA` (`client/main.qc:702`) | u8 owner (03 §5.3) | `MVD_Slot(owner).mvd_cd_*`, return before the live code (§5.2) |
| `ENT_CLIENT_WEPENT` (`common/wepent.qh:3`) | u8 owner (03 §5.4) | §13.2 |
| `ENT_CLIENT_INVENTORY` (`common/items/inventory.qh:16`) | u8 owner; body delta-coded against a recorder store per inventory, empty base in KEYs (03 §5.5) | §13.3 |
| `ENT_CLIENT_STATUSEFFECTS` (`status_effects.qh:17`) | u8 owner (03 §5.6) | §13.3 |
| `ENT_CLIENT_ACCURACY` (`common/net_linked.qh:50`) | u8 owner (03 §5.7) | §13.5 |
| `ENT_CLIENT_NOTIFICATION` (`common/notifications/all.qc:1362`) | u8 `ORDINAL(nent_broadcast)`, u8 recipient entnum (0 if not a client), u8 recipient `.team` (03 §5.9) | §13.6 |
| `waypointsprites` (`waypointsprites.qc:5`) | `u8 mvf` + optional per-slot visibility mask, radar-only mask, u16 ref, helpme block (03 §5.11) | §13.4 |
| `damagetext` (`cl_damagetext.qc:219`) | u16 attacker, u8 mode bits (03 §5.12.1) | drop unless visible for the POV, per 03 §5.12.1 |
| `SpawnEvent` (`client/spawnpoints.qc:40`) | u8 owner in the no-effects branch (03 §5.12.2) | local actions only if `owner == View_POVEntnum()`; never touch `cl_autodemo_delete` in demos |
| survival statuses (`cl_survival.qc:6`) | none; R always gets the hunter list (03 §5.12.3) | apply hunter statuses only when the POV's own bit is set |
| `net_effect` temp entity | `0xFF` TE prefix + u16 hide entnum (03 §2.3, §8) | skip spawn in that POV |
| `ENT_CLIENT_MODEL` | none | `psf` is self-describing (§6) |
| `ENT_CLIENT_ENTCS` | none | the recorder is not ingame, so it already gets the private props (`common/ent_cs.qc:213-240`) |

### 13.2 Weapon entity (`common/wepent.qc`)

- Today `ReadWepent` (`common/wepent.qc:174`) writes into the global `viewmodels[slot]` through the per-prop `cl` code (`:7-82`, every prop writes `(viewmodels[this.m_wepent_slot]).X`).
- Change (as in 03 §5.4): introduce `entity wepent_dest;`. In the `cl` code of every PROP, replace `(viewmodels[this.m_wepent_slot])` with `wepent_dest` (mechanical: 17 props after the `sv_entnum` sentinel, writing 18 fields).
  - `ReadWepent(this)`: `int owner = net_mv ? ReadByte() : 0;` then `slot = ReadByte()`, `sf = ReadInt24_t()` as today (`:176-179`).
  - `owner == 0`: `wepent_dest = viewmodels[slot]` and the existing `m_wepent_slot` assignments (`:178`); unchanged behaviour.
  - `owner > 0`: `wepent_dest = MVD_WepentStore(owner, slot)` (03 §5.4: `MVD_Slot(owner).mvd_wepent[slot]`, spawned lazily); set `this.entremove = MVD_Wepent_Remove`. It must **not** touch `viewmodels[]` except through the copy below. If `owner > maxclients`, read into a scratch holder.
  - Afterwards, `if (owner && MVD_OwnerVisible(owner)) MVD_WepCopy(viewmodels[slot], wepent_dest);`.
- `MVD_WepCopy(dst, src)` copies exactly the client-written fields:
  `switchweapon, switchingweapon, activeweapon, m_alpha, vortex_charge, oknex_charge, m_gunalign, angles_held_status, angles_held, tuba_instrument, hagar_load, minelayer_mines, arc_heat_percent, vortex_chargepool_ammo, oknex_chargepool_ammo, clip_load, clip_size, m_skin`.
  A comment in `wepent.qc` must say "keep in sync with MVD_WepCopy". `Multiview_ApplyPOV` calls it for every weapon slot.
- `viewmodel_draw` (`view.qc:294`) already reacts to `activeweapon`/`m_skin` changes through `name_last`, so the gun model switches on the next frame.

### 13.3 Inventory and status effects

- Inventory reader (`common/items/inventory.qh:50`), when `net_mv`: `owner = ReadByte(); MVD_Slot(owner).mvd_inventory = this; this.mvd_owner = owner; this.entremove = MVD_Inventory_remove;` (clears the store reference and `g_inventory` if they point to `this`). Then the body loop of `inventory.qh:55-72`, refactored into `void Inventory_ReadBody(entity this, bool notify_pickup)`, with `notify_pickup = MVD_OwnerVisible(owner)` gating `Pickup_Update`. Then `if (MVD_OwnerVisible(owner)) g_inventory = this;`. Never set `g_inventory` for other owners.
- Status effects (`status_effects.qh:48`): same shape with `MVD_Slot(owner).mvd_statuseffects` and `g_statuseffects` (`StatusEffects_ReadBody(this)`).
- `Multiview_ApplyPOV(to)`: `g_inventory = to>0 ? MVD_Slot(to).mvd_inventory : NULL; g_statuseffects = to>0 ? MVD_Slot(to).mvd_statuseffects : NULL;`. `cl_status_effects.qc:24` already handles NULL.

### 13.4 Waypoint sprites (server-computed masks, 03 §5.11)

- `Ent_WaypointSprite` (`waypointsprites.qc:104`), when `net_mv`: parse the MV block before `sendflags`: `int mvf = ReadByte();` then, in order, if `mvf & 1`: `n = ReadByte()` and n mask bytes into `this.mvd_vis[]` (set `this.mvd_has_vis = true`); if `mvf & 2`: same into `this.mvd_rad[]`; if `mvf & 4`: `this.mvd_ref = ReadShort()`; if `mvf & 8`: `this.mvd_help_dt = ReadByte(); this.mvd_help_team = ReadByte(); this.mvd_help_owner = ReadByte();`. A mask that is not present keeps its previous value. Set `this.mvd_wp_isrec = true`. Bit `(e-1) % 8` of byte `(e-1) / 8` = visible for entnum `e`.
- `MVD_WaypointVisible(wp)`: `pov = View_POVEntnum(); if (!wp.mvd_wp_isrec || pov == 0) return true; if (wp.mvd_has_vis && !MVD_MaskBit(wp.mvd_vis, pov)) return false; return true;` (freecam shows everything with `hide_flags` as received).
- In `Draw_WaypointSprite` (`waypointsprites.qc:453`), before the `hideflags` checks (`:460`, after the alpha computation at `:455-458`):
  ```c
  if (!MVD_WaypointVisible(this)) return;
  int hf = this.hideflags;
  if (this.mvd_wp_isrec && View_POVEntnum() > 0 && (MVD_MaskBit(this.mvd_rad, View_POVEntnum()) || this.mvd_ref == View_POVEntnum())) hf |= 2;  // "radar only"
  ```
  and use the local `hf` for the checks at `:460-467`; the field is not mutated.
- Helpme (`:535`, `:671`): show only if `!this.mvd_wp_isrec || View_POVEntnum() == 0 || (teamplay ? (this.mvd_help_team && this.mvd_help_team == entcs_GetTeam(View_SelfSlot()) + 1) : (this.mvd_help_owner == View_POVEntnum()))`.
- The radar icon loop (`client/hud/panel/radar.qc:305-323`) gets the same `MVD_WaypointVisible` gate (§5.3).
- No client-side re-evaluation of `WaypointSprite_visible_for_player`, the five replacement customizes or the `CustomizeWaypoint`/`SendWaypoint` hooks: the server evaluated them per slot.

### 13.5 Accuracy

- `client/main.qc:850`, when `net_mv`: `owner = ReadByte()`, then the body of `:850-875`, writing into `MVD_Slot(owner).mvd_acc[w]` (`.float mvd_acc[REGISTRY_MAX(Weapons)]`, a field array, because QC cannot pass arrays) and `mvd_acc_valid = (sf != 0)` instead of `weapon_accuracy[w]`.
- If `MVD_OwnerVisible(owner)`, also copy into `weapon_accuracy[]`. `Multiview_ApplyPOV` copies the new owner's array, or sets all -1 when there is none, `!mvd_acc_valid`, or freecam.

### 13.6 Notifications

- The `NOTIF` enum is SVQC-only (`common/notifications/all.qh:243-257`). Move `ENUMCLASS(NOTIF)…ENUMCLASS_END(NOTIF)` out of `#ifdef SVQC` into a `#ifdef GAMEQC` block so both sides share ordinals. `Get_Notif_BroadcastName` stays SVQC. No wire change.
- Refactor the body of `NET_HANDLE(ENT_CLIENT_NOTIFICATION)` (`all.qc:1365-1430`) into `bool Read_Notification_Body(bool isNew, int mv_b, int mv_r, int mv_t)`. It reads `net_type`/`net_name` and all strings and floats exactly as today, then computes `deliver = (mv_b < 0) || (MVD_NotifVisible(mv_b, mv_r, mv_t) && !(mvd_seeking && MVD_NotifIsTransient(net_type)))`, and calls `centerprint_Kill*` (the `MSG_CENTER_KILL` branch) and `Local_Notification_Core` only if `deliver`. The kill branch is gated too: another player's `Kill_Notification` (`all.qc:1486-1490`) must not wipe the POV's centerprints.
  ```c
  NET_HANDLE(ENT_CLIENT_NOTIFICATION, bool isNew)
  {
  	make_pure(this);
  	int b = -1, r = 0, t = 0;
  	if (net_mv) { b = ReadByte(); r = ReadByte(); t = ReadByte(); }
  	return Read_Notification_Body(isNew, b, r, t);
  }
  ```
- `MVD_NotifVisible(b, r, t)` mirrors `Notification_ShouldSend` (`all.qc:62-90`) for a **spectator of P** (default), or for **P itself** if `cl_mvdemo_notify_as_player 1`. Here `P = View_POVEntnum()` and `same_team = teamplay && t > 0 && P > 0 && t == entcs_GetTeam(P-1) + 1`. `t` is the server team of `nent_client`, which is what the server compares (`to_client.team == other_client.team`):

  | broadcast | freecam (P = 0) | spectator of P (default) | as player P |
  |---|---|---|---|
  | ONE | false | r == P | r == P |
  | ONE_ONLY | false | false | r == P |
  | TEAM | false | same_team | same_team |
  | TEAM_EXCEPT | false | r != P && same_team | r != P && same_team |
  | ALL | true | true | true |
  | ALL_EXCEPT | true | r != P | r != P |

  The POV's team is evaluated at parse time from entcs. In the same server tick it matches the server's `.team`. Corner case: the POV switched teams in the same tick. Accepted.
- **`MSG_CHOICE`**: 03 §5.9 (c) sends one prefixed R-only summary copy with the original broadcast and client and `nent_optiona`, and keeps the per-recipient `ONE_ONLY` expansions away from R. The client filters it like any other notification. The viewer's own `msg_choice_choices` cannot be applied, because the text is already resolved on the server.
- Bot-addressed notifications are recorded (03 §5.9 (b)). Some server callers skip bots before calling `Send_Notification`; those do not exist for bot POVs (documented deviation, 03 §11).
- **During seek**, `MVD_NotifIsTransient` drops `MSG_ANNCE` (announcer sounds) and `MSG_INFO` (console lines), so a seek does not spam up to K seconds of kill messages into the console. `MSG_CENTER`/`MSG_MULTI`/`MSG_CHOICE` are delivered: centerprints expire on their own `time` basis, which has already jumped close to the target.

### 13.7 Other viewer-dependent senders

03 §4, §6 and §7 decide each remaining `setcefc`/`drawonlytoclient` user: R gets the superset, "hide from R" (minigames, warpzone teleported event, vehicle crosshairs, first-person muzzle flash), or the neutral observer variant. None of those needs a client reader change beyond §13.1. Objects that R receives as a superset without an owner tag (for example every nade spawn orb) are visible in every POV; documented deviation.

## 14. HUD panel `MULTIVIEW`

### 14.1 Registration

`client/hud/hud.qh`, after `:277` (CHECKPOINTS, id 27), add:

```c
REGISTER_HUD_PANEL(MULTIVIEW,       HUD_Multiview,      PANEL_CONFIG_MAIN | PANEL_CONFIG_CANBEOFF, PANEL_SHOW_MAINGAME | PANEL_SHOW_MAPVOTE | PANEL_SHOW_WITH_SB) // MULTIVIEW
```

- This makes it id 28. The registry has `BITS(6)` = 64 slots (`hud.qh:31`).
- A missing id in a user's `_hud_panelorder` is appended automatically (`hud.qc:762-790`).
- `PANEL_SHOW_MAPVOTE` keeps it visible at intermission, so the viewer can seek back from the end. `PANEL_SHOW_WITH_SB` keeps it visible while TAB is held.

`client/hud/panel/multiview.qh`:

```c
#pragma once
#include "../panel.qh"
bool  autocvar_hud_panel_multiview = true;
bool  autocvar_hud_panel_multiview_dynamichud = false;
float autocvar_hud_panel_multiview_timeline_height = 0.35;   // fraction of panel height (horizontal layout)
int   autocvar_hud_panel_multiview_list_rows = 2;           // rows of player chips (horizontal layout)
float autocvar_hud_panel_multiview_fontscale = 1;
bool  autocvar_hud_panel_multiview_showhelp = false;
```

### 14.2 `HUD_Multiview(bool should_draw)` in `client/hud/panel/multiview.qc`

Skeleton (same structure as `HUD_Checkpoints`, `checkpoints.qc:92-111`):

```c
void HUD_Multiview_Export(int fh)
{
	HUD_Write_Cvar("hud_panel_multiview_timeline_height");
	HUD_Write_Cvar("hud_panel_multiview_list_rows");
	HUD_Write_Cvar("hud_panel_multiview_fontscale");
	HUD_Write_Cvar("hud_panel_multiview_showhelp");
}
void HUD_Multiview(bool should_draw)
{
	if (!should_draw) return;
	if (!autocvar__hud_configure && (!autocvar_hud_panel_multiview || !mvd_active)) return;
	HUD_Panel_LoadCvars();
	if (autocvar_hud_panel_multiview_dynamichud) HUD_Scale_Enable(); else HUD_Scale_Disable();
	HUD_Panel_DrawBg();
	if (panel_bg_padding) { panel_pos += '1 1 0' * panel_bg_padding; panel_size -= '2 2 0' * panel_bg_padding; }
	bool horiz = panel_size.x >= panel_size.y;
	// layout: horiz → timeline strip on top (timeline_height * size.y), chips grid below
	//         vertical → list rows top-down, timeline strip (2 * fontsize.y) at the bottom
	MVD_DrawTimeline(tl_pos, tl_size);
	MVD_DrawPlayerList(list_pos, list_size, horiz);
	mvd_rects_frame = framecount;   // rects valid for click handling
}
```

In `hud_configure` (`autocvar__hud_configure && !mvd_active`) it draws demo content: a timeline at 40% with 12 keyframe ticks, length 20:00, speed `1x`, and six fake players `Player1..6`, with the second highlighted.

### 14.3 Player list

- Source: the scoreboard sort lists `teams`/`players` (`client/main.qc:123-124`, entries with `.sv_entnum` (0-based) and `.team`), maintained live by `scores.qc`.
- `teamplay`: iterate `for (tm = teams.sort_next; tm; tm = tm.sort_next)`, skipping the `NUM_SPECTATOR` team (`main.qc:126`), and inside it `for (pl = players.sort_next; pl; pl = pl.sort_next) if (pl.team == tm.team)`.
- Not `teamplay`: iterate `players.sort_next` directly. Team assignment for non-team players is not reliable (`SetTeam`, `client/main.qc:347-415`, accepts 0/-1 and falls back to `NUM_SPECTATOR` for unknown teams); the scoreboard also does not group by team then (`scoreboard.qc:584`).
- In both cases include a row only if `MVD_SlotEligible(pl.sv_entnum + 1)`. During the settle window after a seek, the list is empty or partial for a few frames. That is accepted.
- Row content:
  - team-colour bar (`Team_ColorRGB(pl.team)`);
  - name `entcs_GetName(pl.sv_entnum)` (truncated with `textShortenToWidth`, colour codes kept);
  - `BOT` tag if `mvd_slot_flags[i] & 1`;
  - small health/armor bars from `GetResource(entcs_receiver(i), RES_HEALTH/RES_ARMOR)`;
  - a dead marker if `CSQCModel_server2csqc(i).csqcmodel_isdead`.
- Current POV: a highlighted background (`panel_bg_color` at alpha 0.5) plus `>` before the name. The hovered row gets alpha 0.25.
- Scrolling: `mvd_list_scroll` rows are skipped. A scroll indicator (`▲`/`▼`) is drawn when rows are hidden. When the POV changes, auto-scroll so the POV row is visible.
- Each drawn row records `mvd_row_pos[k]`, `mvd_row_size[k]`, `mvd_row_entnum[k]`, up to 256 rows, and `mvd_row_count`.

### 14.4 Timeline: `MVD_DrawTimeline(pos, size)`

- Bar: a background rect and a filled progress `mvd_time / mvd_length`. While `mvd_seeking`, also a ghost marker at `cl_demo_seektarget`.
- Keyframe ticks: one 1-px vertical line per `mvd_keyframe[k]` at `x = pos.x + size.x * t / mvd_length`, alpha 0.5.
- Optional match markers: game start at demo time `STAT(GAMESTARTTIME) - (time - mvd_time)`, if within range.
- Text, at `hud_fontsize * 0.8 * fontscale`:
  - left: `mm:ss / mm:ss` (`seconds_tostring` style; hours if ≥ 1 h);
  - right: speed `"%gx"` (via `ftos_decimals` trimmed), `"||"` if `mvd_paused`, `"seeking…"` if `mvd_seeking`;
  - centre: freecam shows `"Free camera"`, POV shows the name.
- Hover, from `Multiview_Mouse`: a tooltip with the time under the cursor (`t = (mousepos.x - pos.x) / size.x * mvd_length`, bounded).
- Click-to-seek: K_MOUSE1 down inside the bar starts the drag. K_MOUSE1 up seeks to the hover time (§9.3). Only one seek per click, which avoids flooding seeks while dragging.
- If `mvd_length == 0` (still prescanning): show `"indexing…"`, draw no ticks, and ignore timeline clicks.
- Help line (`showhelp`, vertical layout or an extra row): `"LMB/RMB next/prev  F free cam  Space pause  ←/→ ±10s  +/- speed  Wheel list"`. These keys are hardcoded, so `getcommandkey` is not used.

### 14.5 Cfg changes

`_hud_common.cfg`, next to `:29` and `:61`:

```
seta hud_panel_multiview 1 "enable this panel"
seta hud_panel_multiview_dynamichud 0 "apply the dynamic HUD effects to this panel"
```

`_hud_descriptions.cfg`: the 8 generic lines, modelled on `:183-190` (`_pos`, `_size`, `_bg`, `_bg_color`, `_bg_color_team`, `_bg_alpha`, `_bg_border`, `_bg_padding`), plus:

```
seta hud_panel_multiview_timeline_height "" "fraction of the panel height used by the timeline (horizontal layout)"
seta hud_panel_multiview_list_rows "" "rows of player entries in horizontal layout"
seta hud_panel_multiview_fontscale "" "scale the text font by this amount"
seta hud_panel_multiview_showhelp "" "show the key help line"
```

Each of the 6 skins (`hud_luma.cfg`, `hud_luminos.cfg`, `hud_luminos_minimal.cfg`, `hud_luminos_minimal_xhair.cfg`, `hud_luminos_old.cfg`, `hud_nexuiz.cfg`) gets this default layout: a horizontal strip in the top band, below modicons/score/infomessages and above the centerprint area (centerprint starts at y = 0.22, or 0.26 in nexuiz, `hud_*.cfg:279`):

```
seta hud_panel_multiview_pos "0.22 0.12"
seta hud_panel_multiview_size "0.44 0.095"
seta hud_panel_multiview_bg ""
seta hud_panel_multiview_bg_color ""
seta hud_panel_multiview_bg_color_team ""
seta hud_panel_multiview_bg_alpha ""
seta hud_panel_multiview_bg_border ""
seta hud_panel_multiview_bg_padding ""
seta hud_panel_multiview_timeline_height "0.35"
seta hud_panel_multiview_list_rows "2"
seta hud_panel_multiview_fontscale "1"
seta hud_panel_multiview_showhelp "0"
```

- Overlap check (x 0.22-0.66, y 0.12-0.215) against every skin's top-band panels (`hud_*.cfg` `_pos`/`_size` lines):
  - luma: modicons 0.37-0.63 × 0.03-0.10, infomessages 0.68-0.96 × 0.10-0.18, radar 0-0.20: clear.
  - luminos: modicons ends at y 0.08, infomessages starts at x 0.68: clear.
  - luminos_minimal(_xhair): score 0.465-0.555 × 0.06-0.12 touches the top edge only; modicons ends at 0.10; infomessages 0.71-0.99: clear.
  - luminos_old: infomessages 0.51-0.85 × 0-0.09: clear.
  - nexuiz: clear.
  - All skins: **RACETIMER** (0.36-0.64 × 0.09-0.23) overlaps. It only draws in race/CTS, so accepted and documented. The earlier 0.21-0.79 × 0.06-0.20 strip overlapped modicons (luma, luminos), score (minimal) and infomessages (luma, luminos, minimal, old).
  - At 0.095 of the screen height the strip fits one timeline row plus 2 chip rows; `showhelp` defaults to 0, and the help text lives in INFOMESSAGES (§14.6).
- Also append `28 ` to each skin's `_hud_panelorder` string (`hud_*.cfg:33`). The strings end with `"… 26 27 "` (trailing space), so the result is `"… 26 27 28 "`. The `27` already present there is CHECKPOINTS.
- Also add the two `registercvar` fallbacks for pre-existing user configs in `CSQC_Init`, following the XONRELEASE pattern at `client/main.qc:113-115`:
  ```c
  registercvar("hud_panel_multiview_pos", "0.220000 0.120000");
  registercvar("hud_panel_multiview_size", "0.440000 0.095000");
  ```

### 14.6 INFOMESSAGES

`client/hud/panel/infomessages.qc:101`: `if (mvd_active) { InfoMessage(mvd_freecam ? _("^1Multiview: free camera") : sprintf(_("^1Multiview: ^7%s"), entcs_GetName(current_player))); InfoMessage(_("^1LMB/RMB next/prev player, F free camera, Space pause")); }`. This replaces the spectator hints, which name `weapnext`/`+fire2` and are wrong in multiview. Skip the `spectatee_status` block when `mvd_active`.

---

## 15. Private payloads, stuffcmd safety, prints

- PRIV `svc_print`/`svc_centerprint` of the watched slot arrive through `CSQC_Parse_Print` (`client/main.qc:994`) and `CSQC_Parse_CenterPrint` (`:1001`). Unchanged, except: while `mvd_seeking`, `CSQC_Parse_Print` drops non-chat lines (no console spam). A line is chat if its first character is `\{1}`, the marker the server puts on every chat line (`server/chat.qc:112-125`). Chat is kept, because the chat panel is part of the replay.
- **`CSQC_Parse_StuffCmd` (`client/main.qc:987`) must filter in multiview.** Recorded per-player stuffcmds include `name …`, `seta cl_physics …`, `disconnect; defer …`, `cl_autoscreenshot_screenshot …` and `cd loop …` (found with `grep -rhno 'stuffcmd('` over the server and common QC). Executing those on the viewer's machine would rename them, change archived cvars or disconnect them. When `mvd_active`, the message is split on `\n`. A line that contains `;`, `$` or a second `"`-quoted command is dropped outright, because the console would otherwise run whatever follows a `;` after an allowed first token (for example `set _x 1; disconnect`). Each remaining line is `tokenize_console`d and is re-emitted **rebuilt from the tokens** (never the raw text) only if it matches this allowlist; everything else is dropped with `LOG_DEBUGF("mvdemo: dropped stuffcmd %s", line)`:
  - `set`/`settemp` with exactly 3 tokens whose second token is a temporary name (starts with `_`, letters, digits and `_` only, does not start with `_cl_`, and `cvar_type` has none of `CVAR_TYPEFLAG_ENGINE`, `_SAVED`, `_READONLY`: so not `_cl_name`, `_cl_color`, `_cl_rate`, `_snd_mixahead` or the playback's own `_cl_mvdemo_*`), re-emitted as `sprintf("%s %s \"%s\"\n", argv(0), argv(1), argv(2))` after rejecting values containing `"` or `\n`;
  - `cl_cmd settemp _<name> <value>` (4 tokens, same rule);
  - `infobar <float> "<text>"`;
  - `cl_particles_reloadeffects`;
  - `defer clear`.

  The same filter applies to base-stream stufftext once CSQC is up. The engine's pre-CSQC signon stufftext is not affected (stock behaviour for any demo). Stufftext that arrives while the VM is down during a seek restart is 02's responsibility (§1).
  Dropped on purpose, from the server's actual `stuffcmd` uses: `name`, `seta cl_physics`, `disconnect`, `cd loop`, `cl_autoscreenshot_screenshot`, `cl_cmd settemp chase_active 1`, `cl_cmd settemp cl_gentle 1`, `cl_cmd sendcvar`, `cmd clientversion`, `scr_printspeed`, `team_selection_show`, `qc_cmd_cl hud clickradar`, `prvm_edict server`.

---

## 16. Seek interplay summary (CSQC side)

| Concern | Handling |
|---|---|
| VM restart | §4.4 state string; hooks §4.5 |
| Sounds | The engine drops one-shot sounds; CSQC suppresses HitSound (§12.1) and `MSG_ANNCE` (§13.6) |
| Console spam | MSG_INFO and non-chat prints dropped while seeking (§13.6, §15) |
| UI during seek | Rendered frames still run `CSQC_UpdateView` between engine budget slices. The panel shows `seeking…` and a target marker. Input stays live, and further skips accumulate on `cl_demo_seektarget` (§9.4). |
| Leave after seek | Normal leave path, after the 0.5 s settle window (§11.4); slot reuse checked against the persisted `mvd_pov_gen` |
| Freecam pose | Restored from the state string |

---

## 17. Match-demo announce, autodownload, list

### 17.1 Client command `mvdemo_announce`

03 sends this to each real client from the `MatchEnd` hook, **after** the recording is closed, and again to clients that connect during intermission:

```
stuffcmd(it, sprintf("\ncl_cmd mvdemo_announce %s %d %s\n", path, kib, url_or_dash));
```

`kib` is the file size in KiB, rounded up. Bytes would not survive the trip: QC floats are 32-bit, so sizes above 2^24 bytes (16 MiB, the normal case here) lose precision on both server and client.

Example: `cl_cmd mvdemo_announce demos/mv/2026-12-16_dance_1a2b3c.dem 40266 -`.

`CLIENT_COMMAND(mvdemo_announce, "Internal: server announces a downloadable match demo")` → `LocalCommand_mvdemo_announce(request, argc)`:

1. **Validate.** `path`:
   - must start with `demos/mv/` and end with `.dem`;
   - length ≤ 200;
   - charset `[A-Za-z0-9_.\-/]` only;
   - must not contain `..`.

   `url`: `-`, or it must start with `http://` or `https://`, length ≤ 300, charset `[A-Za-z0-9_.~:/?=&%\-]`; no `;`, `"`, `$`, whitespace or newline.

   If invalid, ignore with `LOG_INFO`. This matters because the value is spliced into an alias.
2. `cvar_set("_cl_mvdemo_last", path); cvar_set("_cl_mvdemo_last_size", ftos(kib));` (KiB)
3. Define the alias:
   - with no url: `localcmd(sprintf("\nalias mvdemo_download \"download %s\"\n", path));`
   - with a url: `localcmd(sprintf("\nalias mvdemo_download \"curl --as %s %s\"\n", path, url));`
4. Notify the player:
   - `print(sprintf(_("^2Match demo available: ^7%s ^2(%.1f MB). Type ^3mvdemo_download^2 to fetch it.\n"), path, kib / 1024));`
   - `centerprint_AddStandard(_("^2Match demo available - type ^3mvdemo_download"));`. No centerprint if autodownload fires.
5. **Autodownload:** if `autocvar_cl_mvdemo_autodownload && !isdemo()` and either (a) `kib > 0 && kib <= autocvar_cl_mvdemo_autodownload_maxsize * 1024`, or (b) `kib == 0` (size unknown, 03 §12) and a URL was announced, then `localcmd("\nmvdemo_download\n")`. Unknown size without a URL never autodownloads.
   - Caveat (documented in the cvar description): the built-in transfer halves game bandwidth until it finishes and needs the connection to stay up. The announce comes at `MatchEnd`, so the transfer races the intermission and the map change. A tens-of-MB file over the built-in channel will normally not finish before the next map's signon, and whether DP resumes or aborts it across the level change is unverified (risk, §19). curl does not have this problem. Autodownload therefore only fires for the built-in path when `kib <= 8192`, unless a URL was announced.
   - `download` is a server command forwarded by the client (`darkplaces/sv_main.c:526`, `CF_SERVER_FROM_CLIENT`). It needs a live connection, which is why `!isdemo()` is checked.

### 17.2 Cfg (`xonotic-client.cfg`, near the camera block at `:866`)

```
seta cl_mvdemo_autodownload 0 "automatically download the match demo the server announces at the end of a match"
seta cl_mvdemo_autodownload_maxsize 200 "maximum size in MB for cl_mvdemo_autodownload"
seta cl_mvdemo_cursor 1 "show the mouse cursor in multiview POV mode (for the timeline and player list)"
seta cl_mvdemo_follow_on_leave 1 "when the watched player leaves, switch to the next player instead of free camera"
seta cl_mvdemo_notify_as_player 0 "multiview: show notifications as the watched player saw them (1) instead of as their spectator (0)"
seta cl_mvdemo_hitsounds_maxspeed 4 "multiview: no hit/kill sounds above this playback speed"
set cl_mvdemo_test 0 "multiview test output: 1 = MVTEST line every second, 2 = also MVTEV event lines"
set _cl_mvdemo_state ""
set _cl_mvdemo_last ""
set _cl_mvdemo_last_size 0
alias mvdemo_download "echo ^3No match demo has been announced yet"
alias mvdemo_list "echo ^2Local multiview demos:; dir demos/mv/*.dem; echo ^2Downloaded:; dir dlcache/demos/mv/*"
```

- `dir` is an engine command (`darkplaces/fs.c:2127`). Built-in downloads of `demos/mv/*.dem` land at `dlcache/demos/mv/<name>.dem` (or `<name>.<crc>.dem` on a name clash), the same place as `curl --as` (02 §16); `playdemo dlcache/demos/mv/<name>.dem` works.
- Add `seta`-line descriptions only where needed; non-`seta` `_` cvars are not archived.

---

## 18. Testability hooks

### 18.1 MVTEST line

Emitted from `Multiview_Frame` (step 12), using the previous frame's camera (`mvd_last_vieworigin`). It is emitted when:
- `autocvar_cl_mvdemo_test >= 1` and `gettime(GETTIME_REALTIME) >= mvd_test_next`; then `mvd_test_next = now + 1`;
- or on demand via `cl_cmd mvdemo_test`, immediately from the command handler.

Exact format (printed with `print()`, so it reaches the console, stdout and `log_file`). The fields are space-separated `key=value` tokens with no spaces inside a value, and the first five are always in this order:

```
MVTEST pov=%d time=%.3f speed=%g free=%d origin=%.1f,%.1f,%.1f angles=%.1f,%.1f,%.1f paused=%d seeking=%d health=%d team=%d slots=%d keyframes=%d mvactive=%d
```

- `pov` = `View_POVEntnum()` (0 in freecam);
- `time` = `cvar("cl_demo_time")`;
- `speed` = `cvar("cl_demo_speed")`;
- `free` = `mvd_freecam`;
- `origin`/`angles` = final camera (`VF_ORIGIN`/`VF_ANGLES` after `View_DemoCamera`);
- `health` = `STAT(HEALTH)` (proves that the stats follow the POV);
- `team` = `myteam`;
- `slots` = number of present slots;
- `keyframes` = `mvd_keyframe_count`;
- `mvactive` = `mvd_active`.

The origin uses commas instead of `vtos` because `vtos` contains spaces and would break token parsing.

Event lines (`cl_mvdemo_test 2`):

```
MVTEV <event> reason=<reason> pov=%d time=%.3f free=%d
```

`<event>` is one of `pov`, `seek`, `speed`, `pause`, `leave`, `init`, `restore`. They are emitted at `MVD_SetPOV`, `MVD_SeekAbs`, on a speed or pause change detected in `Multiview_Frame`, at the leave path, and in `Multiview_Init` (fresh or restored).

If `cl_mvdemo_test >= 1` while `!mvd_active` during a demo, it prints `MVTEST mvactive=0 pov=%d time=%.3f` once per second. This lets the harness distinguish "multiview not detected" from "not running".

### 18.2 `cl_cmd mvdemo <subcommand>`: console equivalents of all input

`CLIENT_COMMAND(mvdemo, "Multiview demo playback control")` → `LocalCommand_mvdemo`. Every subcommand calls the same function the input handler calls:

| Subcommand | Effect |
|---|---|
| `next` / `prev` | as mouse1 / mouse2 outside the panel |
| `pov <entnum>` | `MVD_SetPOV(entnum, "cmd")` (0 = freecam) |
| `free` | `MVD_ToggleFreecam()` |
| `speedup` / `speeddown` / `speedreset` | as the keys |
| `pause` | `pausedemo` |
| `skip <+1/-1>` | `MVD_Skip` |
| `seek <t>` | `MVD_SeekAbs(t)` |
| `scroll <n>` | list scroll by n |
| `click <u> <v>` | Simulate a mouse1 press and release at panel-relative `[0..1]` coordinates. It goes through the same hit test as a real click, so `click 0.5 0.1` in the default horizontal layout seeks to the middle. |
| `key <keyname>` | `k = stringtokeynum(keyname)`, then `Multiview_InputEvent(0,k,0)` and `Multiview_InputEvent(1,k,0)`. Exercises the real key path, including the swallow logic. If the down event is **not** swallowed, the command also runs the key's bind (`getkeybind(k)`) with `localcmd`, the `+` form on press and the `-` form on release, the way the engine would (`darkplaces/keys.c:2051-2066`). This is what makes the leak test 7 meaningful. |
| `hold <keyname>` / `release <keyname>` | Only the down or only the up half of `key`, with the same bind emulation. Used for freecam movement (§8.2), because console `+forward` without a key does not move the freecam. |
| `state` | prints `_cl_mvdemo_state` and the parsed slot table |

`cl_cmd mvdemo_test` prints one MVTEST line.

Harness recipe (documented in the cfg comment):

```
+set cl_mvdemo_test 2 +playdemo demos/mv/x.dem
wait …
cl_cmd mvdemo next
cl_cmd mvdemo_test
```

Then grep stdout or `log_file` for `^MVTEST` / `^MVTEV`.

---

## 19. Edge cases

| Case | Behaviour |
|---|---|
| maxclients 255 | All arrays are 255-sized and indexed by `entnum-1`. Freecam `View_SelfSlot` = 254, which aliases slot 255 if occupied: cosmetic only (highlight in scoreboard, team tint, radar "self" arrow at that player). |
| Slot reuse mid-match | Generation change → `MVD_SlotReset` clears the stores; if it was the POV, leave → next. |
| Join mid-match | Appears in `cl_demo_mvslots` and the list. With autopick pending (nobody chosen yet), it is picked. |
| Everybody leaves (empty server, warmup) | POV → freecam at the last pose; F stays in freecam. |
| Watched player dies (DM) | Stays (still a player); eventchase death cam as for a live spectator. |
| Watched player eliminated (CA) | `entcs_GetSpecState == IN_SCOREBOARD` → leave → next. |
| Watched player enters a vehicle | `hud != HUD_NORMAL` → vehicle chase (`view.qc:772`) around the POV player's origin (`view.qc:807` fix, §5.3); the viewmodel is hidden (`view.qc:303` fix); the recorded setview to the vehicle is ignored by the engine. |
| One frame after a leave or autopick | The old slot is shown for one more frame, because the request is made inside `CSQC_UpdateView` and applied next frame (§4.2 step 8). Stats, angles and `mvd_pov` always agree. |
| First 0.5 s after a seek / VM restart | Leave handling suppressed (`mvd_settle_until`); player list may be partial; autopick waits. |
| Key held while toggling freecam | No drift: `camera_direction` is recomputed from held keys each frame (§8.2). A key released while the console was open can stay "held" until pressed again. |
| Intermission / map vote screen in the demo | Multiview input stays active (MapVote ignores demo input, §9.2); the panel is shown via `PANEL_SHOW_MAPVOTE`. |
| Built-in download at MatchEnd | Likely cut by the map change for large files; autodownload limited to ≤ 8 MiB without a URL (§17.1). |
| Stuffcmd with `;` chaining | Dropped (§15). |
| Pause | `time` is frozen; freecam still moves (per-frame step); POV switch works because the engine keeps copying stats while paused. |
| Speed 16x | Hit sounds suppressed (§12.2); one-shot sounds per 02's policy. |
| Seek beyond end or before 0 | Clamped in `MVD_SeekAbs`. |
| `cl_demo_length == 0` | Timeline shows `indexing…`; skip still works (bounded at ≥ 0 only). |
| Crash-truncated file without IDX | 02 prescans; `cl_demo_keyframes` arrives later, and the ticks appear when the string changes. |
| End of file | Engine behaviour (02). If the engine disconnects, CSQC shuts down normally: `cl_demo_seeking 0` → state cleared, `cl_hook_demoend` fires, mousegrab restored. |
| Multiview file on a stock engine | `mvd_active == 0`, `mvd_stream == 1`; csqcmodel parses via psf; prefixed (`net_mv`) handlers apply no-POV semantics (only ALL/ALL_EXCEPT notifications, no private inventory or wepent applied, waypoints with freecam visibility); `SpectateeStatus_Set(-1)` and the `CSQC_Demo_Camera` freecam (01 D15, 03 §14.8). |
| Normal (non-multiview) demo | `mvd_active == 0`; all changes inert. The psf change is equivalent (§6.3). |
| Live game on a server with `sv_mvdemo 1` | Clients never see the MV prefix (developer builds fatal if they do, §13.1); `mvd_active == 0`. |
| `hud_configure` during playback | Panel in demo mode; `Multiview_InputEvent` yields. |
| Console or chat open | No `CSQC_InputEvent`. |
| Scoreboard TAB-UI open | Multiview yields; Enter on a player row runs `localcmd("spectate …")` (`scoreboard.qc:448`). Change: if `mvd_active`, call `MVD_SetPOV(scoreboard_selected_player.sv_entnum + 1, "scoreboard")` instead. |
| Quick menu "Spectate a player" (`quickmenu.qc:930`) | Unchanged (it sends `spectate`, a no-op in a demo); documented. |
| Waypoint mutator hooks (`CustomizeWaypoint`) | Not mirrored; a mod-specific deviation. |
| `forceplayermodels` "my model" | Not applied to the POV (§6.1). |

---

## 20. Test list

Use a deterministic bot match, recorded with `sv_mvdemo 1`, 8 bots, plus a scripted human join and leave, and a second run with `maxclients 255` (bots only, short). Assertions are made on `MVTEST`/`MVTEV` output unless stated.

1. **Detection.** With `cl_mvdemo_test 2`: `MVTEV init reason=fresh` appears, then `mvactive=1`, `slots>=8`, and `keyframes>0` once indexed.
2. **Autopick.** The first `MVTEST` with `slots>0` has `pov` = the lowest non-observer entnum (engine auto-pick, `cl_demo_pov_auto 1`), and `free=0`; it equals the `pov=` of the engine's `MVINFO` line (02 §5) at the same time.
3. **Cycle.** `cl_cmd mvdemo next` ×N visits the rows of the panel list (`cl_cmd mvdemo rows`) in display order with wrap; `prev` reverses. The `health=` and `origin=` values change in step with `pov=`.
4. **Stats follow POV.** For POV k, `health=` equals the health from a reference single-client spectator demo of k at the same `time` (±1 tick).
5. **Camera matches the spectator.** For POV k, `origin` is within 1 qu, and `angles` within 0.5°, of the reference spectator demo at the same time (r_drawviewmodel 0, chase_active 0).
6. **Freecam.**
   - `cl_cmd mvdemo key f` gives `free=1 pov=0`, and the origin equals the last POV camera.
   - `cl_cmd mvdemo hold w`, wait 1 s, `release w`: the origin moves forward, then stays stable (no drift).
   - Drift regression: `hold w` in POV mode, then `key f` (enter freecam), then `release w`: the freecam origin must not move afterwards. The old counter-based `camera_direction` would drift backwards here.
   - `key f` again returns to the previous POV.
7. **Swallowed binds.** `key LEFTARROW` in freecam must not change `origin` (no `-moveleft` leak), and `time` drops by `cl_demo_skipstep`.
8. **Skip.**
   - `key RIGHTARROW` ×3 quickly gives a final `time` of start+30 ±0.2.
   - The `MVTEV seek` targets accumulate (`reason=`, target = start+10, +20, +30).
9. **Seek and VM restart.**
   - Run `cl_cmd mvdemo seek 120` while in POV k, with k present at 120: then `MVTEV restore`, `pov=k`, `|time-120|<0.2`, and no `cl_hook_demostart` re-execution (alias it to `echo HOOKSTART`; the count must stay 1).
   - Repeat in freecam: `free=1` and the origin is preserved within 0.1 qu.
10. **Seek to when the POV is absent.** Seek to before k joined: `MVTEV leave` → next eligible (or freecam), no earlier than 0.5 s after the restore.
    - Settle regression: seek in POV k to a time when k is present; no `MVTEV leave` may appear (the empty entcs/scores right after the VM restart must not count as a leave).
    - Slot-reuse across seek: watch the reconnected client (gen g+1) and seek back to before the reconnect, when the slot held gen g: `MVTEV leave`.
11. **Leave.** The scripted human disconnects while watched: `MVTEV leave`, and `pov` becomes the next eligible within 2 frames (the request is made in-frame and applied the next frame, §4.2). With `cl_mvdemo_follow_on_leave 0` it goes to `free=1`.
12. **Slot reuse.** A new client gets the same entnum (generation bump) while it is watched: treated as a leave.
13. **Speed.** `key KP_PLUS` ×2 gives `speed=4` (per 02's ladder); `key BACKSPACE` gives `speed=1`; `key KP_MINUS` ×3 gives `0.125`. No hit sounds above 4x (check with `snd_show`, or by counting `HitSound` calls with a debug counter).
14. **Pause.** `key SPACE` gives `paused=1` and a frozen `time`; POV switching still updates `health=` while paused.
15. **Click-to-seek.** `cl_cmd mvdemo click 0.5 0.1` (horizontal default) gives `time ≈ length/2 ±(length/width_px)`. Clicking a list row (`click u v` at the row centre) gives `pov` = that row's entnum.
16. **Wheel.** With 20+ players and 2 rows, `key MWHEELDOWN` scrolls (check `cl_cmd mvdemo state`); while zoomed it zooms instead.
17. **Notifications filtered.** With POV k: a kill by k shows k's "You fragged" centerprint (MSG_CENTER ONE to k); a kill by j≠k does not show j's private centerprint; the kill feed (ALL) always shows. With freecam: only ALL/ALL_EXCEPT. Verify with `developer_csqcentities`, or by counting `Local_Notification_Core` calls with a debug counter.
18. **Waypoints.** CTF: as a red-team POV, red team-only waypoints show and blue team-only ones do not; personal waypoints of j are not shown for POV k.
19. **Weapon and viewmodel.** After switching to POV k, `viewmodels[0].activeweapon` equals k's weapon within one frame; the gun model changes.
20. **Inventory.** `g_inventory` is POV k's (the ammo panel equals k's ammo from the reference spectator demo).
21. **Stock-engine compatibility.** Play the same file on an unmodified engine with the same csprogs: no `Host_Error`, no CSQC runtime error, and no "CSQC_Ent_Remove called for already removed entity" flood over the full demo. Run `prvm_printstats`/`developer 1` and grep for "Read_Notification" errors.
22. **Live play unchanged.** Run a network test scenario against a server with `sv_mvdemo 0`: the client-side `^:` eventlog hash, the per-client wire and `csqcplayer` prediction behaviour are identical to the base branch (proves the psf change and the gating). With `sv_mvdemo 1` byte identity with the base branch cannot hold: the recorder's join and CSQC pass draw from the C RNG that QC `random()` shares (01 section 16), so bot names, spawns and everything after them shift. That arm is checked for determinism (two `sv_mvdemo 1` runs identical to each other), for recorded files, and for the absence of errors.
23. **Normal demo unchanged.** Play a pre-existing single-client demo: `mvactive=0`, own model hidden in first person, prediction state as before.
24. **Stuffcmd filter.** A recorded `name`/`seta cl_physics` stuffcmd to the POV slot does not change the viewer's `name`/`cl_physics`; a `set _teams_available 2` is applied.
25. **Announce.**
    - On a live server, the MatchEnd announce defines the `mvdemo_download` alias (check with `alias` listing) and sets `_cl_mvdemo_last`.
    - A malicious path `demos/mv/x.dem;quit` is rejected.
    - With `cl_mvdemo_autodownload 1` the download starts and is under the size limit.
26. **maxclients 255.** Cycle across entnum 200+ works; freecam with slot 255 occupied causes no runtime error.
27. **hud_configure.** The panel can be moved and resized; `hud_save` exports the 4 panel cvars.
28. **Cursor.** POV mode shows the cursor (`cursor_active`); freecam hides it, and holding CTRL shows it; mouse look in freecam works only without CTRL.

---

## 21. Cross-section dependencies (others must agree)

Status after the 05 reconciliation pass: every item below is stated identically in the owning section.

**02 (engine playback):**
- (a) The cvars in §1 with the exact semantics (02 §5): `cl_demo_multiview` set before the first `CSQC_Init`; `cl_demo_seeking` non-zero (1 or 2) across the seek-induced `CL_VM_ShutDown`/`Init`; `cl_demo_seektarget`; `cl_demo_mvslots` as `entnum:gen:flags` (bit0 bot, bit1 observer), "occupied and has POV state"; `cl_demo_keyframes` (`%.2f`); `cl_demo_paused`; `cl_demo_mvmatchid`; `cl_demo_pov` (request, applied at the next `CL_Demo_Frame`); `cl_demo_pov_active` (applied POV); `cl_demo_pov_follow`, `cl_demo_pov_auto`, `cl_demo_pov_serial`.
- (b) Stats `[0,220)`, `view_angles`/punch, `pmove_org`/`pmove_vel` follow `cl_demo_pov_active`, updated in `CL_Demo_Frame` (also while paused), never inside `CSQC_UpdateView`.
- (c) `cl.realplayerentity` is pinned to R (`player_localnum = R-1`); `cl.viewentity` (`player_localentnum`) follows the POV's effective view entity, R in freecam. Recorded `svc_setangle` is never applied; PRIV `svc_setview` only updates the slot's view entity.
- (d) PRIV print/centerprint/stufftext of the watched slot reach the CSQC parse entry points; PRIV stufftext never reaches `Cbuf` (02 §10.2); PRIV CSQC payloads are parsed as main stream.
- (e) `demo_seek <abs>` fast-forwards without a KEY load for short forward seeks (`cl_demo_seek_ffmax`).
- (f) One-shot sound drop during seek covers CSQC `sound()`.
- (g) MV demos pause at the end instead of disconnecting (`cl_demo_endpause 1`).
- (h) Built-in downloads of `demos/mv/*.dem` land at `dlcache/demos/mv/<name>.dem`.
- (i) The engine performs auto-pick and the disconnect/slot-reuse fallback; 04 adds only QC-only leave conditions.
- (j) `demo_info` prints a machine-readable `MVINFO` line whose `pov`, `time`, `speed`, `paused`, `seeking` agree with this section's `MVTEST` fields.

**03 (QC server):**
- (a) Prefix byte `0x00` before the linked-entity id for every MV block, temp-entity prefix `0xFF` + u16 hide entnum for `net_effect` copies, MV blocks exactly as listed in §13.1 (03 §5). No new networked registry entries.
- (b) Owner-tagged ClientData for every client slot (03 §5.3).
- (c) For `to == R`, `Net_Write_Notification` bypasses `Notification_ShouldSend`; `MSG_CHOICE`: one prefixed summary copy with the original broadcast/client and option a; per-recipient expansions are not sent to R (03 §5.9).
- (d) `CSQCModel_Send` layout unchanged; the recorder is never a csqcmodel player, so `ISPLAYER_LOCAL` = 0.
- (e) MatchEnd announce via `cl_cmd mvdemo_announce <path> <kib> <url|->` (KiB rounded up, 0 = unknown), sent after the file is closed and re-sent to clients that connect during intermission; path charset `[A-Za-z0-9_.-/]`.
- (f) 03 owns the per-sender decisions of §13.7 and the store layout of 03 §3 (implemented in `client/mvdemo_slots.qc` by this section).

**01 (engine recorder):**
- (a) HDR is the first record, so detection precedes CSQC init.
- (b) IDX/KEY times are `sv.time`; the reader converts with `HDR.start_time` (02 publishes demo-relative `cl_demo_keyframes`).
- (c) R is a non-client edict (> maxclients), the same entnum in the base join stream and in every KEY.
- (d) R's own stats carry the global HUD stats (filled by QC `GlobalStats_update(R)`, 03 §10.1).
- (e) File names use only `[A-Za-z0-9_.-]` (01 §13.2).

**All:**
- Prefix conventions: client cvars `cl_mvdemo_*`, engine cvars `cl_demo_*`, QC identifiers `mvd_*`/`MVD_*` (client and server QC). Never `mv_*`, which is the map vote.
