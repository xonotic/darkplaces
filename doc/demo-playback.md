# Demo playback

Controls for playing back demos (`playdemo`): speed, pause, seeking, a demo
length, and a pause at the end of the demo. They work for any DarkPlaces demo,
recorded by a client (`record`, `cl_autodemo`) or by a server
(`sv_autodemo_perclient`). The code is in `cl_demo_play.c`; the demo reader in
`cl_demo.c`, the parser in `cl_parse.c` and the frame loop in `cl_main.c` call
it at fixed points.

Live play is not affected: every hook does nothing unless a demo is playing
(`cls.demoplayback`). `timedemo` runs as before: no speed, no seeking, no end
pause, no mute.

## Commands

| Command | Description |
|---|---|
| `pausedemo` | Pause or resume playback (an existing command). Game sounds now pause too. A seek still runs while the demo is paused. |
| `demo_speedup`, `demo_speeddown` | Next higher or lower speed on the ladder 0.125, 0.25, 0.5, 1, 2, 4, 8, 16, and print the new speed. From a speed between two steps they go to the next step in that direction. |
| `demo_seek <time>` | Go to a time: seconds, `m:ss` or `h:mm:ss` from the start of the demo (fractions allowed, e.g. `2:03.5`). `+t` / `-t` is relative to the current time. When the length is known the target is clamped to the demo (0 to the length minus 1 ms). Not available in `timedemo`. |
| `demo_skip [seconds]` | Skip forward by the given seconds (default `cl_demo_skipstep`). A negative value skips back. Same as `demo_seek +seconds`. |
| `demo_info` | Print the playback state. The first line (`MVINFO time=... length=... speed=... paused=... seeking=... viewent=... health=...`) is meant for scripts; the next lines give the file range, the pacing times and seek statistics. `demo_info sound` prints the game sound channels (`MVSOUND active=... looping=... paused=... dropped=...`). |
| `demo_statehash` | Print a hash of the client state (stats, scores, entities, CSQC entity numbers) as `MVHASH ...`. Tests use it to compare a seek with linear playback. |

## Cvars

| Cvar | Default | Saved | Description |
|---|---|---|---|
| `cl_demo_speed` | 1 | no | Playback speed multiplier, clamped to 0.01..64 (also when set by hand). Reset to 1 by every `playdemo`. Multiplies with `host_timescale`. Not applied to `timedemo`. |
| `cl_demo_speed_mute` | 4 | yes | At `cl_demo_speed` >= this value, game sounds pause and one-shot sounds are dropped. 0 = never. |
| `cl_demo_endpause` | 1 | yes | Pause on the last frame instead of disconnecting (see "End of the demo"). |
| `cl_demo_prescan` | 1 | yes | Scan the demo when it is opened, to find its length (see "Demo length"). Without it a demo has no length and only forward relative seeks work. |
| `cl_demo_skipstep` | 10 | yes | Default step of `demo_skip`, in seconds. |
| `cl_demo_seekbudget` | 0.02 | yes | Seconds of fast-forward work per rendered frame. At least one record is read per frame, whatever the value. |
| `cl_demo_info_interval` | 0 | no | Print the `MVINFO` line every this many seconds of real time during playback. 0 = off. |

Read-only cvars, for menus, HUDs and scripts. They are updated once per frame
and reset to 0 when the demo is closed:

| Cvar | Description |
|---|---|
| `cl_demo_paused` | 1 while playback is paused (by `pausedemo` or by the end pause). |
| `cl_demo_time` | Current time in seconds from the start of the demo. While a seek is pending or running, the target time, so a timeline jumps to the target at once. 0 while the demo is still loading. |
| `cl_demo_length` | Length of the demo in seconds. 0 = unknown. |
| `cl_demo_seeking` | 0 = no seek, 1 = seek requested, waiting for its first frame, restarting the demo or loading a keyframe (multiview demos), 2 = fast-forwarding. |
| `cl_demo_seektarget` | Target time of the pending or running seek, seconds from the start of the demo; 0 when idle. |

## Speed and pause

The speed scales the client frame time of demo playback (after
`host_timescale`), so the demo's own pacing (`svc_time`) is followed faster or
slower. A paused demo does not advance at all.

Game sounds pause while the demo is paused (`pausedemo`, the end pause, or a
paused server in the demo) and while `cl_demo_speed` >= `cl_demo_speed_mute`.
While paused, the pause is applied again every frame, so a looping sound that
starts after the pause (an entity coming into view) does not play. At or above
the mute speed, one-shot sounds are also dropped. Menu
sounds are never paused or dropped.

## Demo length

A demo file has no index and no header with its length. When
`cl_demo_prescan` is 1, `playdemo` reads the record headers once from start
to end before playback starts, and looks at the first 5 bytes of each server
to client record. A server message starts with `svc_time`, so the first and
last `svc_time` of the file give the start and the end of the demo. Demo time
0 is the first `svc_time`. Client to server records are skipped by their
length.

The scan stops at the first record that does not fit: fewer than 16 bytes
left for its header, a server to client length outside 1..65536, or a
payload that runs past the end of the file. Everything before it counts.

The length is unknown (`cl_demo_length` 0) when:

- `cl_demo_prescan` is 0;
- the demo contains no `svc_time` at the start of a record;
- the time jumps back by more than a second between two records: the demo
  spans a map change.

A map change the prescan did not notice (a second `svc_serverinfo` during
linear playback) also makes the length unknown from then on.

With an unknown length only forward relative seeks work (`demo_skip 10`,
`demo_seek +10`). They count from the current server time, not from the start
of the demo. `cl_demo_time` still counts from the first `svc_time` if the
prescan found one.

## How a seek works

A seek replays the demo without pacing until the server time reaches the
target. Nothing is skipped: entities, stats, scores and CSQC get the same state
as in linear playback, because every record is parsed as usual.

A seek requested while the demo is still loading (before the signon is
complete) waits until it is loaded. A seek requested while another one runs
replaces its target: relative seeks count from the earlier target, a target
ahead of the current position continues the fast-forward, a target behind it
restarts the demo.

- **Forward** (target at or after the current server time). The reader goes on
  from where it is, without pacing, until `svc_time` reaches the target.
- **Backward.** The demo restarts. In the frame after the request (so that the
  frame showing `cl_demo_seeking 1` is drawn first) all sounds stop, the file
  goes back to its first record and the client signon starts again
  (`cls.signon = 0`); the `svc_serverinfo` at the start of the file then
  clears the client state as for any new connection. Then it fast-forwards to
  the target.

What a restart keeps, because it reloads the same map:

- the demo's embedded csprogs: a copy is kept from the first load and handed
  to the CSQC VM again, which restarts with it (and with the previous VM's
  edict space, so it does not have to grow again);
- the skybox (it is set once per map and only reloaded when its name
  changes), and the map's models and sounds (signon 4 does not purge
  "unused" models and sounds, and does not clear the notify lines);
- the downloaded `dlcache` packs the map came from;
- no loading screen is shown, and the `cl_begindownloads` step of the signon
  runs at once instead of in the next frame. If the CSQC VM does not load
  there, the seek fails with `demo_seek failed: csqc did not load` and the
  demo stops.

While a seek runs:

- one-shot sounds are dropped; looping sounds and menu sounds still start;
- particles (also from effects), decals, light flashes, `svc_print` and
  `svc_centerprint` are suppressed (prints are not added to the console or
  given to CSQC);
- entities do not interpolate, and the client time follows the server time of
  each message directly;
- the fast-forward reads records for `cl_demo_seekbudget` seconds per frame,
  so the game keeps drawing frames during a long seek; the signon part of a
  restart (from `svc_serverinfo` until the client is fully connected again,
  including the CSQC restart) is not split and runs in one frame;
- the target is checked before each record: the seek ends with the first
  `svc_time` at or after it.

At the target, interpolation, particles, light flashes, beams, effects and
the CSQC print buffer are reset, so the view does not lerp across the jump.

A demo paused with `pausedemo` stays paused after a seek, on the frame of the
target. A demo that was paused by the end pause is unpaused by a seek and
plays on from the target. A seek past the end ends at the last frame (and
pauses there again, see below).

## End of the demo

A demo started with `playdemo` pauses on its last frame instead of
disconnecting. It prints `End of demo (paused). Use demo_seek or stopdemo.`
once. From there `demo_seek` / `demo_skip` go back, and `stopdemo` leaves.
Unpausing at the end reads the end again, which pauses again.

A demo ends because:

- the file ends (the 4-byte length of the next record cannot be read);
- a record is cut short (its payload runs past the end of the file); the
  reader goes back to the start of that record, so unpausing reads it again;
- the demo contains `svc_disconnect`.

A record that is larger than the client's message buffer is an error, as
before: the demo stops with `Demo message (...) > cl_message.maxsize (...)`.

The demo ends as before (disconnect, or the next demo of the loop) when:

- `cl_demo_endpause` is 0;
- it is played by `timedemo`;
- it is part of a `startdemos` loop (`demos`), which goes on to the next demo;
- the engine was started with `-demo` or `-capturedemo`;
- a video capture is running or requested (`cl_capturevideo`), because a
  pause would keep writing the last frame to the video.

## Other fixes in the demo reader

- At the end of the file the length of the next record is now checked. Before,
  the reader kept the length of the previous record, and a demo whose last
  record was a client to server record skipped past the end of the file
  forever.
- A demo file without a newline after the cd track number (for example an
  empty file) no longer hangs the client.

## Multiview demos

A multiview demo (recorded by the server with `sv_mvdemo`, see
`doc/mvdemo/HOWTO.md`) plays through the same controls; `cl_mvdemo.c` adds
what is specific to it (design in `doc/mvdemo/design.md`, file format in
`doc/mvdemo/00-format.md`). It is recognised by the header record at the start
of the file. Differences from the description above:

- **Length.** Demo time 0 is the start time in the header. A file with a valid
  trailer gets its length and its keyframe index from the trailer and is not
  scanned, whatever `cl_demo_prescan` says. A file without one (cut off by a
  crash or a full disk) is always scanned when it is opened, also with
  `cl_demo_prescan 0`, because the scan also collects the keyframes; the
  console reports where it was cut.
- **Seeking.** A backward seek, or a forward seek further than
  `cl_demo_seek_ffmax` seconds (0 = the demo's keyframe interval, at least 5),
  loads the keyframe before the target instead of restarting the file, then
  fast-forwards. The keyframe load runs in one frame, like the signon part of a
  restart, with `cl_demo_seeking` 1. The seek ends once the server time
  reached the target and the full player state of that moment was read, so the
  watched player and the player list are right at once. A broken keyframe is
  retried with the one before it, down to the start of the file.
- **Map change.** A multiview file holds one map. If a file contains a map
  change anyway (a second `svc_serverinfo` during linear playback), the
  multiview state is reset and seeking is disabled instead of making the
  length unknown (`demo_seek: this demo cannot be seeked`). The keyframes
  repeat `svc_serverinfo`, but they are only read during a seek, where it does
  not count as a map change.
- **Points of view.** `cl_demo_pov` selects whose view is shown (reset to 0, the
  free camera, by every `playdemo`), `demo_pov_next` / `demo_pov_prev` step
  through the players, and `cl_demo_pov_auto`, `cl_demo_pov_follow` and the
  read-only `cl_demo_multiview`, `cl_demo_pov_active`, `cl_demo_pov_serial`,
  `cl_demo_mvslots`, `cl_demo_keyframes`, `cl_demo_mvstarttime`,
  `cl_demo_mvmatchid` and `cl_demo_mvfile` are listed in
  `doc/mvdemo/HOWTO.md` ("Watch a demo").
- **`demo_info`.** The `MVINFO` line gets `active=... pov=... serial=...
  synced=... slots=... keys=... matchid=...` (0 / empty for other demos), and
  the following lines add the header, the keyframe index, the view, the owners
  table size, the cost of the side records, keyframe seek statistics and one
  line per player slot. `demo_info stats cl|base|<entnum>` prints a whole stats
  array (`MVSTATS ...`), `demo_info owners` the owner table with what the
  watched player gets (`MVOWNERS`, `MVOWN ...`), `demo_info index` the keyframe
  index (`MVINDEX`, `MVKEY ...`). These are meant for tests.
- **`demo_statehash`** also hashes the player slots (`slots=... pov=...`).
- The end pause and the speed work as for any demo. The file's trailer is never
  played: playback ends at the `svc_disconnect` before it.
