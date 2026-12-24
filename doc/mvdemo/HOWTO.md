# How to run a server that records multiview demos

A multiview demo is one `.dem` file per match that holds every player's view. The server records it, you host
the file, and viewers watch it with the patched client, switching between players and seeking freely (section 6).
A stock client plays the file as an ordinary spectator demo. How recorder and playback work is in `design.md`, the
file format in `00-format.md`, the generic demo playback controls in `../demo-playback.md`.

Paths below assume a checkout of the Xonotic git repository (https://gitlab.com/xonotic/xonotic) in `$XON`,
with the engine (`darkplaces`) and the game code (`data/xonotic-data.pk3dir`) on branches that have multiview
demos:

```bash
XON=~/xonotic
```

## 1. Build (skip if already built)

You need both the patched engine and the patched game code. The engine alone records too, but without game code
that supports the recorder it records only what a spectator without a slot sees (no private entities, no per-player
HUD data; see `sv_mvdemo_omniscient` below).

```bash
make -C $XON/darkplaces sv-release sdl-release
make -C $XON/data/xonotic-data.pk3dir/qcsrc qc QCC=$XON/gmqcc/gmqcc
```

This gives you `darkplaces-dedicated` (server) and `darkplaces-sdl` (client) in `darkplaces`, and
`progs.dat`, `csprogs.dat` and `menu.dat` in `data/xonotic-data.pk3dir`.

## 2. Create the server folder

This keeps the server separate from your normal `~/.xonotic`.

```bash
mkdir -p ~/mvserver/data
```

Create `~/mvserver/data/server.cfg`:

```
hostname "My multiview server"
sv_public -1                 // private; 1 = show in the public server list
port 26000
g_maplist "afterslime atelier"
bot_number 4

sv_mvdemo 1                  // record every match
//sv_mvdemo_minplayers 0     // uncomment both to record bot-only matches too
//bot_join_empty 1
//sv_mvdemo_url "https://example.org/demos/"   // see step 5
```

## 3. Start it

```bash
$XON/darkplaces/darkplaces-dedicated -xonotic -basedir $XON -userdir ~/mvserver +serverconfig server.cfg
```

With the default `sv_mvdemo_minplayers 1` the server waits for a human player (`mvdemo_status` then says
`mvdemo: waiting for 1 human player(s) to start recording`). Join with any client (`connect 127.0.0.1:26000`);
once you are in the game the console prints `mvdemo: recording to demos/mv/... (R = <entity>, omniscient)`.
`omniscient` appears when the game code supports the recorder. Players do not need the patched client to play;
a stock one downloads the new client code when it connects.

Only humans that have fully joined count (bots and connecting players do not). If the start fails (see "If it does not work"),
it is not retried on that map.

## 4. Find the recording

All paths are relative to the server's game folder, here `~/mvserver/data`.

| Folder | Setting | Content |
|---|---|---|
| `demos/mv/` | `sv_mvdemo_dir` | finished demos; created when the first file is moved there |
| `demos/mv-recording/` | `sv_mvdemo_partdir` | the recording in progress, as `<name>.<8 hex digits>.part`; crash leftovers |

**File names.** `<date>_<map>_<matchid>.dem`, for example `2026-12-24_18-02-11_afterslime_6b2c4c68.dem`:

- `<date>`: server local time at the start, formatted by `sv_mvdemo_nameformat` (strftime);
- `<map>`: the map name, at most 32 characters;
- `<matchid>`: the argument of `mvdemo_start`, else the match id the game code set (Xonotic uses the id it
  reports to XonStat, so a demo can be matched with its stats), else 8 hex digits made from the clock; at most 48
  characters.

Characters other than `A-Z a-z 0-9 . _ -` become `_`. The whole path is kept within 120 characters (the match id
is shortened first, then the map). If the name exists, `_2` to `_99` is appended; if another server process took
the name while the match was recorded, the file gets `_r2` to `_r99`.

**When a file appears.** The `.part` file is moved to `demos/mv` as `.dem` when the recording stops: a few
seconds after the match ends (the game code keeps recording the final scoreboard for `sv_mvdemo_tail` seconds),
on a map change, on `mvdemo_stop`, at `sv_mvdemo_maxsize`, or when the server quits. If the server crashes, the
`.part` file stays in `demos/mv-recording`. It is still playable after renaming it to `.dem` (playback stops
where it was cut; seeking needs a patched client that rebuilds the index).

**Console commands:**

| Command | What it does |
|---|---|
| `mvdemo_status` | Not recording: whether a start is pending or waiting for players, and the last file with its size. Recording: path, match id, recorder entity, omniscient mode, frame divisor, size, duration, ticks, keyframes, bytes per second, tick CPU time (mean and max) and keyframe CPU time and size |
| `mvdemo_start [matchid]` | Starts recording at the next server frame; the optional argument is used as the match id in the file name. Refused while recording or while a start is pending |
| `mvdemo_stop` | Stops recording at the end of the current frame and closes the file. Without a recording it cancels a pending start, or the auto-start of this map |
| `endmatch` | (game command) Ends the match, which also finishes the recording |

The stop message lists the size, the number of ticks and keyframes, and the CPU time per tick.

## 5. Let players download the demos

There is no in-game download. Serve the `demos/mv` folder (`sv_mvdemo_dir`) over HTTPS and set `sv_mvdemo_url`
to its address, with the trailing slash. Players then see `Match demo: <link>` in chat when the file is ready
(also players who join during the intermission).

### What never to serve

Serve only `sv_mvdemo_dir`, never `demos/mv-recording` (`sv_mvdemo_partdir`) and never a folder above both (such
as `demos/` or the whole game folder). The recording in progress is written to the partdir, and a multiview demo
shows every player: anyone who can download it during the match can see where everyone is, their health and
their weapons, live. That is a wallhack. The server therefore:

- refuses to record if `sv_mvdemo_partdir` is the same as `sv_mvdemo_dir` or inside it
  (`mvdemo: sv_mvdemo_partdir ... must not be sv_mvdemo_dir ... or inside it`);
- refuses in-game downloads (`sv_allowdownloads`) of any `.part` file, of anything under the partdir, and of the
  file being recorded, also under alias names.

It cannot stop a web server you point at the wrong folder. Also keep in mind that a finished demo contains what the
game code records for each player: team chat (unless `sv_mvdemo_record_teamchat 0`) and, if you enable it,
private messages (`sv_mvdemo_record_tells`). Anyone who gets the file can read them while watching that player.

### Trying it locally

```bash
python3 -m http.server 8099 --bind 127.0.0.1 -d ~/mvserver/data/demos/mv
```

with `sv_mvdemo_url "http://127.0.0.1:8099/"` in `server.cfg`.

### nginx

With `sv_mvdemo_url "https://example.org/demos/"`, inside the `server { ... }` block that already has TLS set up
for `example.org`:

```nginx
location /demos/ {
    alias /home/YOU/mvserver/data/demos/mv/;   # sv_mvdemo_dir, with the trailing slash
    autoindex on;                               # optional: a browsable list
    location ~ \.part$ { return 404; }          # belt and braces: no unfinished file is ever served
    types { application/octet-stream dem; }
}
```

### Caddy

Caddy gets a certificate by itself. `Caddyfile`, with `sv_mvdemo_url "https://demos.example.org/"`:

```
demos.example.org {
    root * /home/YOU/mvserver/data/demos/mv
    @part path *.part
    respond @part 404
    file_server browse
}
```

or, to share a folder quickly without a config file:

```bash
caddy file-server --root ~/mvserver/data/demos/mv --listen :8099 --browse
```

In each case the root is `sv_mvdemo_dir` itself. If the web server runs as another user, give it read access to
that folder only.

### Disk space

Old demos are kept until you delete them. Expect about 5 MB per file plus, per minute, 3.4 MB with 8 players and
6.2 MB with 16 (measured in 5-minute bot deathmatches; about 12 MB with 32 and 23 MB with 64). zstd or gzip
shrinks the files to about a third. `sv_mvdemo_maxsize` stops a single recording cleanly at a size you choose.

## 6. Watch a demo

Viewers need the patched client (`darkplaces-sdl` from step 1). Set up a client folder once:

```bash
mkdir -p ~/mvclient/data/demos
```

Put the demo in `~/mvclient/data/demos/` and play it (here as `match.dem`):

```bash
$XON/darkplaces/darkplaces-sdl -xonotic -basedir $XON -userdir ~/mvclient +playdemo demos/match.dem
```

or, from the console of a running client, `playdemo demos/match.dem`. The demo runs with the client code embedded
in it, so the viewer does not need the server's game code. A file that was cut off (crash, full disk) plays too;
it is scanned for its seek points when it is opened, which takes a moment for a large file.

### Keys (Xonotic game code with multiview playback)

| Key | Action |
|---|---|
| Left click / right click | Next / previous player |
| Down / Up, mouse wheel | Next / previous player (the wheel scrolls the player list when it is shown) |
| TAB | Scoreboard; click a player to watch them |
| F | Free camera (move with your movement keys); again to go back |
| Space, Pause | Pause or resume |
| Left / Right | Skip back / forward (`cl_demo_skipstep`, 10 seconds) |
| `=` / `-` (or keypad `+` / `-`) | Faster / slower; Backspace = normal speed |
| H | Hide or show the timeline (and with it the legend and key hints) |
| L | Hide or show the legend alone (game code with timeline events) |

Clicking on the timeline seeks there. The game code's own settings and commands are described with the game
code.

### Engine commands and settings

Generic playback controls work for any demo (details in `../demo-playback.md`):

| Command | What it does |
|---|---|
| `demo_seek <time>` | Go to a time: seconds, `m:ss` or `h:mm:ss` from the start; `+t` / `-t` relative |
| `demo_skip [seconds]` | Skip forward (negative: back) by the given seconds or `cl_demo_skipstep` |
| `pausedemo` | Pause or resume |
| `demo_speedup`, `demo_speeddown` | Next speed on 0.125, 0.25, 0.5, 1, 2, 4, 8, 16 |
| `demo_info` | Playback state; for a multiview demo also the header, the keyframe index, the watched player, seek statistics and every player slot |
| `demo_pov_next`, `demo_pov_prev` | Watch the next / previous player, in slot order, with the free camera between the last and the first; observers are skipped unless you are watching one |

| Setting | Default | Saved | Meaning |
|---|---|---|---|
| `cl_demo_pov` | 0 | no | Entity number (slot + 1) of the player to watch; 0 = free camera. Applied at the next frame. A player who is not active is refused with a message. Reset to 0 by `playdemo` |
| `cl_demo_pov_auto` | 1 | yes | When the demo starts with the free camera, watch the first active player as soon as the players are known |
| `cl_demo_pov_follow` | 1 | no | When the watched player leaves (or someone else takes the slot): 1 = watch the next player, 0 = free camera |
| `cl_demo_seek_ffmax` | 0 | yes | Seeks forward by at most this many seconds fast-forward instead of loading a keyframe; 0 = the keyframe interval of the demo, at least 5 |
| `cl_demo_seekbudget` | 0.02 | yes | Seconds of fast-forward work per frame (generic) |
| `cl_demo_speed` | 1 | no | Playback speed (generic) |
| `cl_demo_endpause` | 1 | yes | Pause on the last frame instead of leaving (generic) |

Read-only settings, for the game code and scripts (empty or 0 when no multiview demo is playing):

| Setting | Meaning |
|---|---|
| `cl_demo_multiview` | 1 while a multiview demo is playing |
| `cl_demo_pov_active` | Entity number of the player actually watched this frame, 0 = free camera |
| `cl_demo_pov_serial` | Counts every change of the watched player |
| `cl_demo_mvslots` | The selectable players as `entnum:generation:flags`, ascending; flags 1 = bot, 2 = observer |
| `cl_demo_keyframes` | The seek points, in seconds from the start, separated by spaces |
| `cl_demo_mvstarttime` | Server time at demo time 0 |
| `cl_demo_mvmatchid` | The match id from the file header |
| `cl_demo_mvfile` | The path of the demo being played |
| `cl_demo_time`, `cl_demo_length`, `cl_demo_paused`, `cl_demo_seeking`, `cl_demo_seektarget` | Generic playback state (`../demo-playback.md`); `cl_demo_seeking` is 1 while a keyframe is loaded |

### What you see

- The watched player's view, HUD, crosshair, weapon and damage flashes, and what that player was told privately
  (prints, centerprints, team chat if the server recorded it). Private messages of other players are not shown.
- Entities only that player saw (their weapon model, effects meant for them) are shown only while watching them.
  The free camera shows none of the players' private entities.
- When the watched player leaves, the view moves to the next player (`cl_demo_pov_follow`).
- A seek back or far ahead loads the seek point before the target and plays forward from there; it typically takes
  a fraction of a second.

A stock client can also open the file, but only as an ordinary spectator demo (no player selection, see
`00-format.md` 7.4 for its known defects).

## 7. Settings

### Engine

| Setting | Default | Meaning |
|---|---|---|
| `sv_mvdemo` | 0 | 1 = record every map: the recording starts at the end of map load, or once `sv_mvdemo_minplayers` humans are in. Setting it to 0 does not stop a running recording; use `mvdemo_stop` |
| `sv_mvdemo_minplayers` | 1 | Human players (fully joined, bots not counted) needed before `sv_mvdemo 1` starts recording; 0 = start at map load |
| `sv_mvdemo_dir` | `demos/mv` | Folder for finished demos, relative to the game folder; the one to serve |
| `sv_mvdemo_partdir` | `demos/mv-recording` | Folder for recordings in progress; must not be `sv_mvdemo_dir` or inside it, must be on the same file system, never serve it |
| `sv_mvdemo_nameformat` | `%Y-%m-%d_%H-%M-%S` | strftime format of the date part of the file name (local time) |
| `sv_mvdemo_keyframe_interval` | 5 | Seconds between seek points (keyframes), 1 to 60. Shorter = faster seeking, bigger files |
| `sv_mvdemo_maxsize` | 1000 | Stop the recording cleanly when the file reaches this many MiB; 0 = no limit |
| `sv_mvdemo_framedivisor` | 1 | Record every Nth server frame (1 to 8): 2 halves the update rate in the demo and makes the files smaller. Read at the start of a recording |
| `sv_mvdemo_omniscient` | -1 | -1 = automatic: the recorder sees every player's private entities only if the game code declares that it supports it; 1 = always; 0 = never (the demo then shows what a spectator without a slot sees). Read at the start of a recording. Leave it at -1 unless you know the game code |

The folder settings are checked when a recording starts. They must be relative paths without `..`, not inside
`dlcache`, shorter than 128 characters (and `sv_mvdemo_dir` short enough to leave room for the file name in
the 120-character path), and no folder name may end in a dot or a space or contain `~` (Windows
treats such names as aliases of other files). A refused start is reported in the console.

### Game code (Xonotic, `xonotic-server.cfg`)

| Setting | Default | Meaning |
|---|---|---|
| `sv_mvdemo_url` | empty | Address under which you serve `sv_mvdemo_dir`, with the trailing slash; shown to players after the match. Empty = no message |
| `sv_mvdemo_announce` | 1 | With `sv_mvdemo_url` set: 0 = never show the link |
| `sv_mvdemo_tail` | 3 | Seconds to keep recording after the match ends (final scoreboard), at most `sv_mapchange_delay` - 1 |
| `sv_mvdemo_record_teamchat` | 1 | Record team chat (shown only while watching a player of that team) |
| `sv_mvdemo_record_tells` | 0 | Record private messages (`tell`); they end up in a file that may be shared |
| `sv_mvdemo_record_accuracy` | 1 | Record weapon accuracy: 0 = never, 1 = only of players who share it (`sv_accuracy_data_share` or `cl_accuracy_data_share`), 2 = always |

Game code with timeline events adds the `sv_mvdemo_event_*` settings (see "Timeline events").

## 8. Timeline events (game code)

Game code with timeline support marks kills, deaths, joins and the match start in the demo. The server config can
add more; capture the flag, key hunt and most other objective modes come with some already (see
`sv_mvdemo_event_*` in `xonotic-server.cfg`):

```
set sv_mvdemo_event_ctf_caps "all 1 0.8 0 Flag capture"
```

- **Name:** `sv_mvdemo_event_<game mode>_<scoreboard column>`. The event happens when a player's number in that
  column goes up. Other columns in CTF are `fckills`, `returns`, `pickups` and `drops`.
- **`all` or `player`:** show the mark always, or only while watching the player who did it.
- **Three numbers:** the color (red, green, blue, 0 to 1).
- **Icon (optional):** `icon=<name>` after the colors draws a picture of the HUD skin instead of a colored line,
  e.g. `icon=health_mega`.
- **Rest:** the label shown when pointing at the mark; letters, digits, spaces, `-` and `_`, at most 32.

An invalid definition is reported in the server console and the event is not recorded. Picked up items are events
too, named `sv_mvdemo_event_item_<item>`. Mega health and mega armor are on by default; another example:

```
set sv_mvdemo_event_item_strength "all 0.3 0.3 1 icon=strength Strength"
```

Set one to `""` to turn it off. The definitions are stored in the demo, so viewers need no settings. Game code can
add events that are not in the scoreboard with `MVDemo_Event("name", player)` and a matching
`sv_mvdemo_event_name` setting. Events are written as they happen, so a recording that is stopped early or cut off
still has them.

## 9. Running it on another machine

The server there needs Xonotic data that matches this source version, the `darkplaces-dedicated` binary and the
game code. Pack the game code into one file:

```bash
cd $XON/data/xonotic-data.pk3dir && zip ~/zzz-multiview.pk3 *.dat *.cfg
```

Copy it into that server's `data` folder.

## 10. If it does not work

| Problem | Check |
|---|---|
| `Unknown command "mvdemo_status"` | You are running a stock engine, not the one built in step 1 |
| `mvdemo_status` says `waiting for 1 human player(s)` | Join the server, or set `sv_mvdemo_minplayers 0` (takes effect at once) |
| `mvdemo: auto-start failed, not retrying on this map` | The reason is printed just before it; fix it and change the map, or use `mvdemo_start` |
| `protocol ... is not supported (needs DP5..DP8)` | The server runs an old protocol (`sv_protocolname`); Xonotic uses DP7 |
| `invalid sv_mvdemo_dir` / `invalid sv_mvdemo_partdir` | See the folder rules under the engine settings |
| `sv_mvdemo_partdir ... must not be sv_mvdemo_dir ... or inside it` | Use separate folders, for example the defaults `demos/mv` and `demos/mv-recording` |
| `could not open ... for writing` | The partdir is not writable by the server user, or the disk is full |
| `could not rename ... the demo stays under the temporary name` | The finished file is still the `.part` file in the partdir. Usually the two folders are on different file systems (a second message says so; for example a separate disk or a symlink for `demos/mv`): put both on the same file system, then move the file by hand and rename it to `.dem`. No link is announced for it |
| `write failed, ... left unterminated` | The disk is full (or the file system failed). The file is still moved to `demos/mv` and plays up to where writing stopped; seeking needs a patched client that rebuilds the index |
| `sv_mvdemo_dir/sv_mvdemo_nameformat too long for a 120 byte path` | Shorten `sv_mvdemo_dir` or `sv_mvdemo_nameformat` |
| `reached sv_mvdemo_maxsize` | The recording stopped cleanly at the size limit; raise `sv_mvdemo_maxsize` or set 0 |
| `keyframe N ... skipped` or `... overflow ... dropped` warnings | Very large maps or game states; the demo still plays, seeking near that point is slower. Report it with the map name |
| Only a `.part` file in `demos/mv-recording` | The match is still running; use `mvdemo_stop` or `endmatch`. If the server crashed, rename it to `.dem` by hand |
| The recording shows no weapons, HUD or private effects of the players | The game code does not support the recorder (`mvdemo_status` shows `omniscient 0`) |
| No link in chat | `sv_mvdemo_url` is empty, `sv_mvdemo_announce` is 0, the file could not be moved (see above), or the URL or file name contains characters other than letters, digits and `_.~:/?=&%-` (the server console says so) |
| Setting `sv_mvdemo 0` does not stop it | It only affects the next map; use `mvdemo_stop` |
| `playdemo` shows the demo, but no player can be selected | The client is a stock engine, or the console printed why the multiview header was refused (`multiview demo version ... is not supported`, `header ... invalid`); the file then plays as an ordinary demo |
| `demo_seek: this demo cannot be seeked` | The file contains a map change (this recorder never writes one); play it linearly |
| `cl_demo_pov: N is not an active player` | Nobody is in that slot at this time; see `cl_demo_mvslots` or use `demo_pov_next` |
| A player gets `Download rejected: ...` when downloading a demo in game | In-game downloads of recordings in progress are refused on purpose; serve finished demos over HTTPS |
