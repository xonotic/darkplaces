# Demo playback

Controls for playing back demos (`playdemo`): speed, pause, seeking, a demo
length, and a pause at the end of the demo. They work for any demo. The code
is in `cl_demo_play.c`; `cl_demo.c` calls it from the demo reader.

Live play is not affected: every hook does nothing unless a demo is playing.
`timedemo` runs as before (no speed, no seeking, no end pause).

## Commands

| Command | Description |
|---|---|
| `pausedemo` | Pause or resume playback. Game sounds pause too. |
| `demo_speedup`, `demo_speeddown` | Next higher or lower speed on the ladder 0.125, 0.25, 0.5, 1, 2, 4, 8, 16. |
| `demo_seek <time>` | Go to a time: seconds, `m:ss` or `h:mm:ss` from the start of the demo. `+t` / `-t` is relative to the current time. |
| `demo_skip [seconds]` | Skip forward by the given seconds (default `cl_demo_skipstep`). A negative value skips back. |
| `demo_info` | Print the playback state. The first line (`MVINFO key=value ...`) is meant for scripts. `demo_info sound` prints the game sound channels. |
| `demo_statehash` | Print a hash of the client state (stats, scores, entities, CSQC entities). Tests use it to compare a seek with linear playback. |

## Cvars

| Cvar | Default | Description |
|---|---|---|
| `cl_demo_speed` | 1 | Playback speed multiplier, clamped to 0.01..64. Reset to 1 by `playdemo`. |
| `cl_demo_speed_mute` | 4 | At `cl_demo_speed` >= this value, game sounds pause and one-shot sounds are dropped. 0 = never. |
| `cl_demo_endpause` | 1 | Pause on the last frame instead of disconnecting (see below). |
| `cl_demo_prescan` | 1 | Scan the demo when it is opened, to find its length. |
| `cl_demo_skipstep` | 10 | Default step of `demo_skip`, in seconds. |
| `cl_demo_seekbudget` | 0.02 | Seconds of fast-forward work per rendered frame. At least one record is read per frame. |
| `cl_demo_info_interval` | 0 | Print the `MVINFO` line every this many seconds of real time. 0 = off. |

Read-only cvars, for menus, HUDs and scripts:

| Cvar | Description |
|---|---|
| `cl_demo_paused` | 1 while playback is paused. |
| `cl_demo_time` | Current time in seconds from the start of the demo. While a seek runs, the target time. |
| `cl_demo_length` | Length of the demo in seconds. 0 = unknown. |
| `cl_demo_seeking` | 0 = no seek, 1 = seek pending or restarting the demo, 2 = fast-forwarding. |
| `cl_demo_seektarget` | Target time of the pending or running seek, 0 when idle. |

## Demo length

A demo file has no index and no header with its length. When
`cl_demo_prescan` is 1, `playdemo` reads the record headers once from start
to end. Each server message starts with `svc_time`, so the first and last of
those give the start and the end of the demo. Demo time 0 is the first
`svc_time`.

The length is unknown (`cl_demo_length` 0) when:

- `cl_demo_prescan` is 0;
- the demo contains no `svc_time`;
- the time jumps back by more than a second: the demo spans a map change.

A map change the prescan did not notice (a second `svc_serverinfo` during
playback) also makes the length unknown from then on.

With an unknown length only forward relative seeks work (`demo_skip 10`,
`demo_seek +10`). They count from the current server time.

## How a seek works

A seek replays the demo without pacing until the server time reaches the
target. Nothing is skipped: entities, stats, scores and CSQC get the same state
as in linear playback.

- **Forward.** The reader goes on from where it is, without pacing, until
  `svc_time` reaches the target.
- **Backward.** The demo restarts. In the next frame (so that the frame showing
  `cl_demo_seeking 1` is drawn first) the file goes back to its first record
  and the client signon starts again. Then it fast-forwards to the target.
  The CSQC VM restarts with the demo's embedded csprogs, which were kept from
  the first load. The skybox, models and sounds of the map stay loaded, and
  no loading screen is shown.

While a seek runs:

- one-shot sounds are dropped; looping sounds and menu sounds still start;
- particles, decals, light flashes, `svc_print` and `svc_centerprint` are
  suppressed;
- entities do not interpolate;
- the fast-forward reads records for `cl_demo_seekbudget` seconds per frame,
  so the game keeps drawing frames during a long seek.

At the target, interpolation, particles, lights, beams and effects are reset,
so the view does not lerp across the jump. A paused demo stays paused after
a seek, on the frame of the target.

## End of the demo

A demo started with `playdemo` pauses on its last frame instead of
disconnecting. It prints `End of demo (paused). Use demo_seek or stopdemo.`
From there `demo_seek` / `demo_skip` go back, and `stopdemo` leaves. Unpausing
at the end reads the end again, which pauses again.

A demo ends because the file ends (or a record is cut short), or because the
demo contains `svc_disconnect`.

The demo ends as before (disconnect, or the next demo of the loop) when:

- `cl_demo_endpause` is 0;
- it is played by `timedemo`;
- it is part of a `startdemos` loop (`demos`), which goes on to the next demo;
- the engine was started with `-demo` or `-capturedemo`;
- a video capture is running (`cl_capturevideo`).

## Other fixes in the demo reader

- At the end of the file the length of the next record is now checked. Before,
  a demo whose last record was a client to server record could loop forever.
- A demo file without a newline after the cd track number (for example an
  empty file) no longer hangs the client.

## Multiview demos

A multiview demo (recorded by the server with `sv_mvdemo`, see
`doc/mvdemo/HOWTO.md`) plays through the same controls. `cl_mvdemo.c` adds its
keyframe index, so a seek starts at the keyframe before the target instead of
the start of the file, and the point of view of every player
(`cl_demo_pov`). The format and the design are in `doc/mvdemo/`.
