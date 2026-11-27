# Media – the `.whm` player, the live lane and uploads (fleet 0.74.1)

What this document describes is what `main/whm_media.c`, the type-15
code in `main/sync.c` and `main/http_svc.c` do in 0.74.1, and what the
host harness (`tools/video/`) checks. Where something has only been
checked on the host, it says so.

## What works

| Path | Status in 0.74.1 | Checked by |
|---|---|---|
| Browser → one panel's `/live` → type-15 → every panel | Works. Video file over plain http; screen share and camera through `whmcast.py --serve` (a secure context). Every panel shows each frame on the same 60 Hz grid line. | `tools/video` e2e scenarios; `browser_test.py` (headless Chromium) |
| `tools/whmcast.py` → panels | Works (file or screen). Refusals stop it with the panel's reason and exit 1. | `tools_test.py`, e2e scenarios |
| `.whm` on the card → `media play` / `fleet media play` | Works. Every panel computes the same frame on the same grid line; the panel returns to its screen at the end. | `file`, `fleet-late`, `races`, `parser` scenarios |
| Host → panel card | Works: `PUT /media/<name>` inside an upload window, or `sync media <host>` between panels. | `upload`, `sanitize` scenarios, `tools_test.py` |

Hardware has not run any of this yet; see "Limits" and the bench
procedure (docs/BENCH-PROTOCOL.md, T14).

## The `.whm` container

32-byte header, little-endian:

| Offset | Field | Rule |
|---|---|---|
| 0 | `"WHMV"` | magic |
| 4 | `ver` u8 | must be 1 |
| 5 | `flags` u8 | 0 (ignored) |
| 6 | `w` u16 | 1..512 (8 panels × 64) |
| 8 | `h` u16 | 1..64 |
| 10 | `fps_q8` u16 | fps × 256, 1..15360 (≤ 60 fps) |
| 12 | `nframes` u32 | 1..262144, and at most (file size − 32) / 8 |
| 16 | `loop` u32 | 0 = once, else loop |
| 20 | reserved[12] | 0 |

Then per frame: `size` u32 + payload. Payload = **RGB888 row-RLE**:
each row is runs of `[len u8 (1..255), r, g, b]` that end exactly at the
row's `w` pixels. Frames are independent – every frame is a seek point.
A frame's `size` must be a multiple of 4, 4..w·h·4, and fit inside the
file. The player checks every one of these in arithmetic that cannot
wrap; a size that fails ends the movie at the last good frame (0.74.0
let a crafted file write past the heap). `python3 tools/whmconv.py
--check f.whm` applies the same rules on the host, plus a full RLE
decode.

Fleet-wide files (`w > 64`) are cropped per panel at
`x = strip × 64`, where `strip` is the `wander <idx> <n>` index (read
from NVS before the first frame; 0.74.0 used 0 until another screen had
loaded it).

## Playing a file

    media play clip.whm [loop|once]     # this panel
    fleet media play clip.whm           # every panel (from the anchor)
    media stop                          # back to the screen
    media status                        # state, frame, live counters

- **Start slot.** The downbeat is two 500 ms TSF slots after a base
  time. For a fleet line the base is the line's shared deadline
  (`exec_at`), so every panel picks the same slot however late it runs
  the line. 0.74.0 used each panel's own clock at execution and split
  about 1% of fleet plays by 500 ms.
- **Clock.** `frame = (tf − start) × fps / 1e6`, where `tf` is the grid
  line the UI task is drawing.
- **The screen.** The panel stays on its current screen or pattern until
  150 ms before the downbeat, then shows the media pattern. When a
  non-looping file ends, on `media stop`, or if the TSF jumps back (a
  router reboot), it returns to the screen or pattern it came from. A
  panel that leaves the media pattern (button, `screen …`, `pattern
  off`) closes the file.
- **Drawing.** The decoded frame is kept in PSRAM and redrawn on every
  grid line, so both HUB75 buffers always carry it. 0.74.0 drew only on
  a frame change while the UI flipped every line, so the panel
  alternated between the frame and the old buffer at 30 Hz.
- **Card reads.** The index is built a few frames at a time, ahead of
  need; the next frame is read after the flip, so the grid line it falls
  due on draws from RAM.
- **One owner.** `media play/stop/live` only post a request; the UI task
  opens, reads and closes the file and frees its buffers, and the newest
  request wins. 0.74.0 opened the file on the console task while the UI
  task read it (a crash on a second `media play`).
- **A live stream wins.** A complete live frame from a sender that is not
  muted stops a playing file ("media: live from One – 'clip.whm'
  stopped").

## The live lane

### Ingest

Any encoder POSTs one RLE frame per request to one panel, the
**ingest panel**:

    POST http://<panel>/stream/frame?w=128&h=64&pts=<ms>    body = RLE

| Reply | Meaning |
|---|---|
| 200 `ok seq N, due +400 ms, unicast x2` | queued here and sent to 2 peers (`broadcast x1` when none is known) |
| 400 | `w`/`h` outside 1..512 / 1..64, `pts` missing, or the body is not RLE of exactly w × h pixels |
| 413 | body larger than w·h·4 |
| 409 | another client is casting to this panel, the lane belongs to another ingest panel, or `media stop` muted it here – each until 3 s idle |
| 503 | no TSF (not on Wi-Fi), no PSRAM for the ring, or the ring is full (fps too high) |

The ingest panel stamps each frame with an absolute **due TSF**: its
arrival + `WHM_LIVE_DUE_MS` (400 ms, above the fleet lead of 333 ms
that covers a 307 ms DTIM). It re-anchors (due = arrival + 400 ms
again) after 3 s idle, when `pts` goes backwards or jumps by more than
1 s, and when the sender drifts more than 150 ms early or late. Its own
copy goes through the same ring as everyone else's.

### Showing a frame

Every panel – the ingest panel included – draws a frame on the first
60 Hz grid line at or after its due TSF, **and only on that line**: a
frame that completes after its line, or whose line this panel missed,
is dropped, never drawn late. The previous frame stays up. Because the
due is one number carried by every fragment, panels agree on the line.

- **Engaging.** The first complete frame puts the media pattern up
  150 ms before its due line; the panel returns to its screen or
  pattern 3 s after the last complete frame. `media live` puts the
  pattern up at once and waits up to 60 s for a sender.
- **One sender.** The lane belongs to the sender of its first frame until
  that sender is silent for 3 s; another panel's frames are dropped
  meanwhile. One HTTP client (one IP address) per ingest panel,
  likewise.
- **`media stop`** during a stream returns that panel to its screen and
  ignores the stream until it pauses for 3 s.
- **The ring.** `WHM_LIVE_SLOTS` = 400 ms × 30 fps + 4 = 16 slots of
  128 KiB (the worst-case RLE of a 512 × 64 frame): 2 MiB of PSRAM,
  allocated on the first frame, freed after 60 s without live video.
  Above 30 fps (`WHM_LIVE_MAX_FPS`) frames are refused or skipped; the
  page and whmcast clamp to 30.

### Type-15 on the wire (layout 3)

UDP :7777, little-endian, packed. The family version byte stays 2 (the
receive door admits 1..2); the layout is told by `lver`.

| Offset | Size | Field |
|---|---|---|
| 0 | 4 | `"WHML"` |
| 4 | 1 | ver = 2 |
| 5 | 1 | type = 15 |
| 6 | 1 | lver = 3 (0.74.0 sent 0 here and is refused) |
| 7 | 1 | flags = 0 |
| 8 | 16 | `from` – the ingest panel's node name |
| 24 | 4 | `seq` – frame number, per sender |
| 28 | 1 | `frag_i` |
| 29 | 1 | `frag_n` = ⌈total / 1400⌉ |
| 30 | 2 | `plen` – payload bytes in this datagram |
| 32 | 2 | `w` (1..512) |
| 34 | 2 | `h` (1..64) |
| 36 | 4 | `total` – the frame's RLE bytes (1..w·h·4) |
| 40 | 8 | `due` – TSF at which every panel shows this frame |
| 48 | 4 | `pts` – the sender's clock, ms (diagnostic) |
| 52 | plen | payload: bytes `frag_i × 1400 …` of the frame |
| 52 + plen | 16 | the Seal (keyed BLAKE2b over bytes 0..52+plen) |

The receive door is exact: the datagram is `52 + plen` or `52 + plen +
16` bytes, `plen ≤ 1400`, `lver = 3`, the seal verifies (docs/SEAL.md),
and then every fragment must state the frame's exact geometry: `frag_i
< frag_n`, `plen` = 1400 for every fragment but the last, which carries
the rest; the same `w`, `h`, `total`, `due` on every fragment; the due
no more than 1 s ahead and not already past. A frame is complete only
when every fragment index has arrived once (a mask of up to 94 fragments; duplicates
are dropped). The receive buffer is a static 1536 B (0.74.0's 320 B
stack buffer kept 296 B of each 1124 B fragment – B-5).

**Fan-out.** The ingest panel sends each fragment by **unicast** to every
peer in the unicast peer table (`whm_sync_upeers`, sync.h: learned from
the source address of each peer's announce, same subnet only, one entry
per address, expired after 20 s), fragment by fragment across peers, in
bursts of 6 datagrams with 600 µs between bursts; an `ENOMEM` from the
stack backs off 500 µs and retries up to 40 times. Only when no peer is
known does it broadcast – held by the AP until its DTIM beacon, sent at
the basic rate without ACK or retry. `status` prints the table.

### Clients

- **The panel's page**, `http://<panel>/live`: pick a video file; W, H
  and fps are clamped to 512, 64 and 30; every refusal shows with its
  status and reason. Browsers expose screen share and camera only in a
  secure context (https, or http://localhost), which a panel's plain
  http page is not – the page says so and disables those two buttons.
- **`tools/whmcast.py --serve`** fetches that same page from the panel,
  serves it on `http://localhost:<port>/live` and forwards each frame to
  the panel:

      HOST=one.local     # the ingest panel
      PORT=8090
      python3 tools/whmcast.py --host "$HOST" --serve "$PORT"
      # then open http://localhost:8090/live

- **`tools/whmcast.py`** casts a file (`--file`, decoded by ffmpeg as it
  plays) or the screen (needs `mss` and Pillow), paced on the wall
  clock: a late frame is skipped so `pts` stays true. It stops on any
  4xx with the panel's reason and exits 1; ten failed frames in a row
  also end it.

## Getting `.whm` files onto the panels

**Upload window.** HTTP has no authentication on these panels. Writes are
therefore accepted only inside a window an operator opens at a console:

    media recv [secs]          # this panel, default 120 s, max 3600, 0 closes
    fleet media recv [secs]    # every panel - a SIGNED fleet line only

An unsigned (legacy 212 B) fleet line cannot open it. While it is open:

    PUT http://<panel>/media/<name>      body = the file

- `name`: `[A-Za-z0-9._-]`, 5..63 characters, no leading `.`, ending
  `.whm` or `.mp3` (any case). Anything else is 400.
- At most 64 MiB (413). The body goes to `<name>.up`, then replaces
  `<name>`; a `.whm` whose header is wrong is deleted (400). A file that
  is playing on that panel is refused (409).
- Anyone on the LAN can upload while the window is open; close it with
  `media recv 0` when done.

From a computer (validates the names and `.whm` files first):

    HOSTS=one.local,two.local
    python3 tools/whmconv.py clip.mp4 clip.whm --size 128x64 --fps 12
    python3 tools/whmcast.py --host "$HOSTS" --upload clip.whm

**Between panels**, `sync media <host>` pulls every `.mp3` and `.whm` that
differs. Every name in the remote manifest must pass the rule above;
others are refused and printed ("refused 'My Song.mp3' …"). This
includes `.mp3` names with spaces, which 0.74.0 replicated: rename them
on the source panel.

## Limits

- **Unverified on hardware:** Wi-Fi drop behaviour, the AP's real DTIM
  hold, TX buffer exhaustion and the pacing constants, the UDP mailbox
  (6 deep) under real bursts, card read times, and PSRAM headroom for
  the 2 MiB ring.
- **Airtime:** unicast sends one copy per follower. A 128 × 64 frame of
  natural video is 10–30 KB (8–22 fragments). Broadcast fallback through
  a DTIM AP carried 10 fps of ~5 KB frames in the host model.
- **Trust:** `POST /stream/frame` is open to the LAN while the lane is
  free. Type-15 is sealed, but in grace mode (`secure` off) an unsealed
  fragment is honoured, as for every sealed type; `secure strict on`
  refuses it. The peer table learns from type-1 announces, which are not
  sealed (audit B-4): a LAN host can add a destination – never a second
  copy to one address, never one off the subnet.
- **Mixed firmware:** 0.74.0 panels parse layout 3 as their old layout and
  may draw garbage; flash every panel.
- **Late joiners:** a panel that reboots during a `.whm` does not rejoin
  it; nothing about a running file is on the wire.
- **Not built:** GIF/PNG/JPEG playback on the panel, playlists, a power
  governor (the original P1 plan). Convert with `whmconv.py`.
