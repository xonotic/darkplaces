# How to run a server that records multiview demos

A multiview demo is one `.dem` file per match that holds every player's view. The server records it, you host
the file, and players watch it with the patched client.

Paths below assume a checkout of the Xonotic git repository (https://gitlab.com/xonotic/xonotic) in `$XON`,
with the engine (`darkplaces`) and the game code (`data/xonotic-data.pk3dir`) on branches that have multiview
demos:

```bash
XON=~/xonotic
```

## 1. Build (skip if already built)

You need both the patched engine and the patched game code.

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

The console prints `mvdemo: waiting for 1 human player(s) to start recording`. Join with any client
(`connect 127.0.0.1:26000`) and it prints `mvdemo: recording to demos/mv/...`. Players do not need the patched
client to play; a stock one downloads the new client code when it connects.

## 4. Find the recording

Files are in `~/mvserver/data/demos/mv/`, named `<date>_<map>_<matchid>.dem`. While a match is running the file
is written to `~/mvserver/data/demos/mv-recording/` with a name ending in `.part`. It is moved to `demos/mv` as
`.dem` a few seconds after the match ends (`sv_mvdemo_tail`). If the server crashes, the `.part` file stays in
`demos/mv-recording`; it is still playable after renaming it to `.dem`.

Server console commands:

| Command | What it does |
|---|---|
| `mvdemo_status` | Shows whether it is recording, and the file name and size |
| `mvdemo_start` | Starts recording now |
| `mvdemo_stop` | Stops recording and closes the file |
| `mvdemo_prune` | Deletes old demos now (see `sv_mvdemo_maxage` in step 5) |
| `endmatch` | Ends the match, which also finishes the recording |

## 5. Let players download the demos

There is no in-game download. Serve the `demos/mv` folder (`sv_mvdemo_dir`) over HTTP and set `sv_mvdemo_url`
to its address, with the trailing slash. Players then see `Match demo: <link>` in chat when the file is ready.

Serve only that folder, never `demos/mv-recording` (`sv_mvdemo_partdir`) or a folder above both. The recording
in progress is written there, and a multiview demo shows every player: anyone who can download it during the
match can see where everyone is, live. The server refuses to record if `sv_mvdemo_partdir` is the same as
`sv_mvdemo_dir` or inside it.

To try it on your own machine:

```bash
python3 -m http.server 8099 --bind 127.0.0.1 -d ~/mvserver/data/demos/mv
```

with `sv_mvdemo_url "http://127.0.0.1:8099/"` in `server.cfg`.

On a public server, use a real web server. For nginx (example, not tested here; the path is
`<userdir>/data/demos/mv/`), with `sv_mvdemo_url "https://example.org/demos/"`:

```nginx
location /demos/ {
    alias /home/YOU/mvserver/data/demos/mv/;
    autoindex on;
}
```

For a quick public share with Caddy:

```bash
caddy file-server --root ~/mvserver/data/demos/mv --listen :8099 --browse
```

Old demos are kept forever unless you set `sv_mvdemo_maxage` to a number of days. The server then deletes
`.dem` files in `demos/mv` and leftover `.part` files in `demos/mv-recording` that are older than that each
time a recording starts. `mvdemo_prune` does the same right away, also when nothing is recording. It never
deletes the file being recorded, folders, links, or files with other names. Expect about 5 MB per file plus,
per minute, 3.4 MB with 8 players and 6.2 MB with 16 (measured in 5-minute bot deathmatches). zstd or gzip
shrinks the files to about a third.

## 6. Watch a demo

Viewers need the patched client. Set up a client folder once:

```bash
mkdir -p ~/mvclient/data/demos
```

Put the demo in `~/mvclient/data/demos/` and play it (here as `match.dem`):

```bash
$XON/darkplaces/darkplaces-sdl -xonotic -basedir $XON -userdir ~/mvclient +playdemo demos/match.dem
```

| Key | Action |
|---|---|
| Left / right click | Next / previous player |
| Up / Down | Change player |
| TAB | Pick a player from the scoreboard |
| F | Free camera |
| Space | Pause |
| H | Hide or show the timeline, legend and key hints |
| L | Hide or show the legend alone |
| Left / Right | Skip 10 seconds (`cl_demo_skipstep`) |
| `+` / `-` | Faster / slower |

A stock client can also open the file, but only as an ordinary spectator demo.

## Settings

| Setting | Default | Meaning |
|---|---|---|
| `sv_mvdemo` | 0 | 1 = record every match |
| `sv_mvdemo_minplayers` | 1 | Humans needed before recording starts; 0 = start at map load |
| `sv_mvdemo_dir` | `demos/mv` | Output folder, inside the server's `data` folder; serve this one |
| `sv_mvdemo_partdir` | `demos/mv-recording` | Folder for recordings in progress; never serve it |
| `sv_mvdemo_maxage` | 0 | Delete demos older than this many days; 0 = keep forever |
| `sv_mvdemo_url` | empty | Address shown to players after the match; empty = no message |
| `sv_mvdemo_announce` | 1 | 0 = never show the link |
| `sv_mvdemo_tail` | 3 | Seconds to keep recording after the match ends |
| `sv_mvdemo_keyframe_interval` | 5 | Seconds between seek points |
| `sv_mvdemo_maxsize` | 1000 | Stop at this many MiB; 0 = no limit |
| `sv_mvdemo_record_teamchat` | 1 | Record team chat |
| `sv_mvdemo_record_tells` | 0 | Record private messages |

Demos are shared files: anyone who gets one can read the team chat in it. Set `sv_mvdemo_record_teamchat 0` if
you do not want that.

## Timeline events

Kills, deaths and the match start are always marked. The server config can add more; capture the flag, key hunt
and most other objective modes come with some already (see `sv_mvdemo_event_*` in `xonotic-server.cfg`):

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

Viewers can click an entry of the legend under the timeline to hide or show these marks.

Picked up items are events too, named `sv_mvdemo_event_item_<item>`. Mega health and mega armor are on by
default; another example:

```
set sv_mvdemo_event_item_strength "all 0.3 0.3 1 icon=strength Strength"
```

Set one to `""` to turn it off. The definitions are stored in the demo, so viewers need no settings. Game code can
add events that are not in the scoreboard with `MVDemo_Event("name", player)` and a matching
`sv_mvdemo_event_name` setting.

Events are written as they happen, so a recording that is stopped early or cut off still has them.

## Running it on another machine

The server there needs Xonotic data that matches this source version, the `darkplaces-dedicated` binary and the
game code. Pack the game code into one file:

```bash
cd $XON/data/xonotic-data.pk3dir && zip ~/zzz-multiview.pk3 *.dat *.cfg
```

Copy it into that server's `data` folder.

## If it does not work

| Problem | Check |
|---|---|
| `Unknown command "mvdemo_status"` | You are running a stock engine, not the one built in step 1 |
| `waiting for 1 human player(s)` | Join the server, or set `sv_mvdemo_minplayers 0` |
| Only a `.part` file in `demos/mv-recording` | The match is still running; use `mvdemo_stop` or `endmatch`. If the server crashed, rename it to `.dem` by hand |
| Console warns about `sv_mvdemo_partdir`, nothing is recorded | `sv_mvdemo_partdir` must not be `sv_mvdemo_dir` or a folder inside it |
| No link in chat | `sv_mvdemo_url` is empty |
| Setting `sv_mvdemo 0` does not stop it | It only affects the next map; use `mvdemo_stop` |
