# The fireplace – `pattern fire` (0.76.0)

The fire is Naomi Most's fireplace ([github.com/nthmost/fireplace](https://github.com/nthmost/fireplace),
MIT), ported to the panels. Her furnace turns a BitTorrent swarm into fire. The download is
the flame and the coals, the peers feeding it are the heat, and the peers it feeds are smoke
over the coals. Here every live torrent can have a fire of its own, one fire can span the
whole strip, and the fleet can rotate through them. Every panel draws its part of the same fire, to the
pixel, on the fleet clock.

![one fire across three panels](img/fire-live-one.png)

It is a pattern only. `pattern fire` (or `fleet pattern fire`) shows it, and nothing else
does: it is not in the screens' rotation and not in `pattern cycle`'s tour.

## Quick start

1. **Her server, on the machine that runs Transmission.** Clone her repository, apply the
   pull request offered to her (`fireplace-api-torrents-v2.tar.gz`: one patch, it adds
   `GET /api/torrents`) and start it listening on the LAN:

        git clone https://github.com/nthmost/fireplace && cd fireplace
        git apply ../fireplace-api-torrents/0001-server-GET-api-torrents-every-torrent-at-once.patch
        TR_HOST=127.0.0.1 TR_PORT=9091 TR_RPC_USER=<user> TR_RPC_PASS=<pass> \
        FIREPLACE_HOST=0.0.0.0 FIREPLACE_PORT=8673 python3 server/server.py

   The Transmission login stays on that machine; the panels never see it. Her original
   server (no patch) works too, with one torrent only: the one her `/api/progress` mirrors.
   Port 8673 must be reachable from the panels (a firewall on that machine may need it
   opened).
2. **One panel asks it** (the anchor's console; saved):

        fire source http://<that machine's LAN address>:8673
3. **Every panel shows it:**

        fleet pattern fire

`fire` prints what a panel shows and where from; `fleet fire` asks every panel. With no
server, `fleet fire demo` runs her seven demo scenarios on every panel alike.

## What the fire says

Her model, axis by axis (`furnace.js` `draw()`), one cell of her grid = one LED here:

| The fire | The torrent | How |
|---|---|---|
| flame height | download speed | `clamp(rate / maxrate, 0.16, 1)`; 0 once it is done |
| flame width | the fastest it has been | a ratchet that eases out and never in; a restart (progress back by 5 %) resets it |
| coal bed | % complete | two rows of coals across the furnace's foot, the lit part growing with progress; hot after it finishes |
| heat | the peers feeding it | `1 - exp(-peers / 12)` (seeders + webseeds): colour and flicker speed – a lone seeder smoulders deep red, a big swarm burns white-gold and fast |
| smoke | the peers it feeds | smoke puffs over the coals whenever peers download from it – during the download or after |
| sparks, licks | – | sparks off the tips; rare blue, green and violet licks in the flame |

`fire maxrate <MB/s>` sets the rate that reads as a full blaze (hers: 5). On a link that
reaches 40 MB/s, every download above 5 MB/s would be the same full blaze: set it near the
link's usual best, for example `fire maxrate 40`.

## The modes

| Command | What the panels show |
|---|---|
| `fire each` (the default) | a fire per live torrent, in id order across the strip. With fewer torrents than panels the liveliest get the extra panels, and a fire spans them; with more, the panels page through them every 20 s (or every `rotate` seconds) |
| `fire one` | the liveliest torrent, across the whole strip |
| `fire rotate <5-3600>` / `off` | step through the live torrents in id order: with `one`, the whole strip turns to the next every N seconds; with `each`, the pages turn (when more torrents are live than there are panels) |
| `fire span on` / `off` | a fire may span panels / each panel its own copy (a copy differs from its neighbours, the same torrent) |
| `fire frame on` / `off` | the stone furnace / the fire edge to edge |
| `fire names on` / `off` | the torrent's name scrolls across its fire at each change (a rotation turn, the live set or its order changing) and every 5 minutes, staggered 17 s a panel. Off at the source: the names stay off the network too |
| `fire demo [all\|<name>]` / `off` | her scenarios, no server: healthy, flash, big, epic, flashpan, dyinglight, rare |
| `fire source <url>` / `off` | this panel asks her server (plain `http://` only; no credentials, queries or fragments in the URL) |
| `fire maxrate <MB/s>` | the full-blaze rate (the source's: it is in the numbers it sends) |
| `fire` / `fire status` | what this panel shows and where from; `fire brief` and `fire settings` say it in one line each (the bench reads them over the fleet) |
| `fire time` | where a frame's time goes on this panel, in ms (mean/worst over the last 10 s, a setting starting it afresh): all of it, then the body, flames, sparks, coals, smoke, name, the copy to the glass and the rest. `fleet fire time` brings every panel's line back |

`fleet fire <...>` sets every panel. Every setting is saved.

| `fire each` (3 live: a download, a trickle, a torrent seeding) | `fire one` |
|---|---|
| ![each](img/fire-live-each.png) | ![one](img/fire-live-one.png) |
| **`fire one` + `fire rotate 6`** (the name at the turn) | **`fire frame off`** |
| ![rotate](img/fire-live-one-rotate.png) | ![frame off](img/fire-live-one-noframe.png) |
| **`fire span off`** (each panel its own copy) | **embers** (nothing live, or no source) |
| ![span off](img/fire-live-one-nospan.png) | ![embers](img/fire-embers.png) |

Her demo scenarios (`fire demo <name>`):

| healthy | flash (a flash crowd) |
|---|---|
| ![healthy](img/fire-demo-healthy.png) | ![flash](img/fire-demo-flash.png) |
| **rare** (one seeder) | **dyinglight** |
| ![rare](img/fire-demo-rare.png) | ![dyinglight](img/fire-demo-dyinglight.png) |

`fire demo all` (`each`): a scenario a panel, brightest first:

![demo, each](img/fire-demo-each.png)

The pictures are this release's firmware on the virtual fleet
(`sudo python3 tools/vfleet/vfleet.py gallery`), the live ones over the stand-in
Transmission's five torrents.

## Live, and embers

A torrent is **live** if it is moving data now or moved some in the last minute
(Transmission's `activityDate`; her server reports `active_s` and `moving`). The
panel asks `/api/torrents?active=60`, so the server sends only those. The ranking
is her auto-pick: downloads first, the fastest first, then seeding torrents, the
busiest first. A new order must hold 30 s before the fire follows it, so two torrents
trading places every second do not make the strip flicker between them.
A snapshot holds the 16 liveliest.

The panels show **embers** (a glowing coal bed, no flame) when nothing is live, when the
source has had no answer from the server for 20 s, or when a panel has heard no snapshot
for 20 s.

## The source and the fleet

One panel asks the server: the panel given `fire source`. Its snapshots
are numbered; a source turned off and on again goes on from its last
number (0.76.0-rc2), so a panel's ring never sees the numbers go back. A
reboot starts them at 1. If several have a source, the
lowest-named of those heard in the last 12 s asks, and the rest follow it. Once a second,
at the second's 100 ms on the fleet clock, it:

- asks `/api/torrents?active=60`. On a 404 (her original server) it asks `/api/progress`
  instead, for a minute, then tries again;
- makes the snapshot: every number the fire needs for each live torrent, in fixed point.
  Each snapshot takes effect a fleet lead from now (0.15–1 s), so every panel has it
  before its line;
- sends it to the fleet: beacon type 34, sealed with the fleet key, by unicast to every
  peer and one broadcast, with the snapshot before it. A beacon that is lost is
  recovered from the next.

| Beacon type 34 | Bytes |
|---|---|
| magic `WHML`, ver 2, type 34, reserved | 8 |
| source panel's name | 16 |
| the snapshot (`t`, `order_t`, `seq`, n, flags, 16 × torrent) | 408 |
| the snapshot before it | 408 |
| 16 names, 24 bytes each | 384 |
| keyed-BLAKE2b tag (the Seal) | 16 |
| **total** | **1,240** |

A torrent (24 bytes): its id; progress, vigor and heat now and the values they ease from
(q16); the width ratchet and the flicker phase at the snapshot's moment; the peers it
feeds; done.

Every panel keeps the last 16 snapshots of the source it follows. What it draws is a pure
function of the fleet-clock line, its settings and those snapshots:
- its own sine, exp and log, using `+ - * /` only;
- no float contraction;
- no state carried from frame to frame;
- sparks and smoke computed from their spawn time (0.76.0-rc2: each slot's
  spawn worked out once and kept, the same numbers - see "The cost").

So two panels holding the same snapshots draw the same pixels, and one fire across the
strip is each panel drawing its own 64 columns of it. A panel that joins late draws what
the others draw within 11 s (a smoke puff lives 10.4 s).

**Timings.** A busy Transmission answers late: on the owner's home server, downloading two
torrents, her server's answers took up to 6.6 s. Her server itself waits 8 s for the
daemon. The source therefore waits 7 s for an answer and never sends snapshots more than
8.1 s apart. A source counts as polling for 12 s after it is last heard, and the fire
goes to embers after 20 s with no answer. Asserted at compile time: 12 > 8.1 + 3, and
20 > 12 + 5.

## The cost

A panel draws its fire 10 ms ahead of the line it shows on (0.76.0-rc2;
the walker draws 8 ms ahead). The fleet clock and the splice hold after
each flip set the bound: 10 + 5.5 + 1 ms spare must fit in a 16.7 ms
frame, and that is asserted at compile time. A frame that takes longer
flips late. On 0.76.0-rc1, `fire one` took 9-12 ms a frame on the panels
(worst 26), so rc2 made the frame cheaper without changing a pixel:
- the furnace body is drawn once and copied;
- each spark's and smoke puff's spawn is worked out once per slot, not
  every frame;
- floor and ceil run without libm.
On this computer that is 54-58% fewer instructions a frame.
`tools/fire/golden.c` draws 0.76.0-rc1's own `fire_core.c` against this
one, frame for frame, and the gates run it: not a byte apart. `fire time`
says where the panel's time goes.

## Where it differs from her page

- **Time.** Her page draws 24 frames a second. Her per-frame constants run on a 24 Hz
  clock here too, derived from the fleet clock: drawn at 60 Hz, a given moment looks the
  same on every panel.
- **Randomness.** Her sparks and smoke come from `Math.random`. Here they are hashed from
  their spawn time, so every panel draws the same ones.
- **Smoothing.** Her server smooths the rate and peers (EMA). The numbers in a snapshot
  ease in over 0.5 s, not jumping at each second.
- **Geometry.** Her furnace scales to its canvas; here a cell is one LED. The stone frame
  is a 3 px border, the flame area 84 % of the chamber's width (hers), and the coal bed
  two rows at the chamber's foot.
- **Names.** Her page lists the torrents beside the fire. Here a name scrolls across its
  fire at each change.
- **Fidelity.** `tools/fire/fidelity.mjs` runs her own `furnace.js` in node on a recording
  canvas sized so her grid is a panel's furnace (48 × 53 cells), for 16,380 cases.
  `fire_host fidelity` compares every flame and coal cell with fire_core.c's. The coals
  are identical. A flame cell differs only where a value sits within float precision of
  a palette step (her doubles against our floats): 7 cells of 5.84 million lit.

## Privacy and the network

- Her server is plain HTTP with no login. Anyone on the LAN who can reach port 8673 can
  read the torrent list, names included. Keep it on a trusted network.
- The panel's request carries nothing secret. The Transmission login is only in the
  server's environment.
- Names cross the fleet link sealed. `fire names off` on the source keeps them off the
  network as well as off the glass.
- A source URL with credentials (`user:pass@`), a query or a fragment is refused.

## The code

| File | What |
|---|---|
| `main/fire_core.c`, `.h` | the model and the picture, pure (no ESP-IDF, no clock, no allocation): her model ported, the layouts, the snapshot from the server's rows, the JSON reader (no allocation, depth ≤ 16), her demo scenarios |
| `main/fire.c`, `.h` | the panel around it: the pattern's frame (drawn ahead of its line on the display task), the poller task, the ring, the beacon, the console verb |
| `main/sync.c` | type 34 at the door: sealed, size-exact, never from this panel's own name |
| `tools/fire/` | the harness (`fire_host.c`: render, seams, same, join, memo, fidelity, parse), `golden.c` (rc1's picture against this one's, frame for frame), the parser fuzzer (`fuzz_parse.c`, ASan + UBSan), the stand-in Transmission and the server's tests, her files for the tests (`naomi/`), and three live series from a real Transmission (`series/`: names replaced, sizes rounded) |
| `tools/vfleet/vfleet.py fire` | three virtual panels running the release, her server over the stand-in Transmission: the end-to-end run |

The release gates' fire block (`tools/gates/release_gates.sh`, 0.76.0) runs all of it.
The bench's section J (`tools/bench/whm_bench.py --fire-source http://<host>:8673`) runs
it on the panels.

## Known limits

- Plain HTTP only (her server speaks nothing else); one source at a time.
- A snapshot holds 16 torrents. The panel reads 32 rows of an answer and refuses one
  over 32 KB. With `?active=60` that is about 100 live torrents.
- Names: ASCII, 23 characters; anything else shows as `?`.
- The coal bed is Transmission's `percentDone`. A daemon that reports 0 while data moves
  (seen on the owner's server for two new torrents) leaves the coals dark while the flame
  burns.
