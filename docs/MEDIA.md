# Media – the `.whm` player, the live lane and uploads (fleet 0.76.0-rc3)

What this document describes is what `main/whm_media.c`, `main/whm_jpeg.c`,
`main/whm_color.c`, the type-15 code in `main/sync.c` and `main/http_svc.c`
do in 0.76.0-rc3, and what the host harness (`tools/video/`) checks. Where
something has only been checked on the host, it says so.

**0.74.2 in one paragraph.** Writes need the panel's **write token**
(below): a cast, an upload and the upload preflight are refused (401)
without it, and the 0.74.1 upload window (`media recv`) is gone. Names
may contain spaces. A refusal reads the whole body before it answers, so
a client sees the reason instead of a connection reset; a full card is
507. Two panels casting at once settle on one lane everywhere. A short
TSF dropout no longer ends a `.whm`. The peer table moves a name only on
a verified announce.

## What works

| Path | Status in 0.74.2 | Checked by |
|---|---|---|
| Browser → one panel's `/live` → type-15 → every panel | Works. Video file over plain http; screen share and camera through `whmcast.py --serve` (a secure context). Every panel shows each frame on the same 60 Hz grid line. (rc3) JPEG at quality 90 by default, or lossless. | `tools/video` e2e scenarios; `browser_test.py` (headless Chromium) |
| `tools/whmcast.py` → panels | Works (file or screen). Refusals stop it with the panel's reason and exit 1. (rc3) JPEG at `--quality 90` by default, `--codec rle` for lossless. | `tools_test.py`, e2e scenarios |
| `.whm` on the card → `media play` / `fleet media play` | Works. Every panel computes the same frame on the same grid line; the panel returns to its screen at the end. | `file`, `fleet-late`, `races`, `parser` scenarios |
| Host → panel card | Works: `PUT /media/<name>` with the write token, or `sync media <host>` between panels. | `upload`, `sanitize` scenarios, `tools_test.py` |

At the bench, 0.74.2-rc1 ran on two panels for the walker, the fleet OTA,
`http token` and `media status`; casting and uploads had run in the
host model alone. See "Limits" and the bench procedure
(docs/BENCH-PROTOCOL.md, T15).

**0.76.0-rc2: the first casts on the panels.** On 0.76.0-rc1 (three
panels, 2026-11-29) a cast, from whmcast or from the page, panicked the
ingest panel and one member within 20 s, over and over. The live lane
read the TSF inside its critical section; that read takes the Wi-Fi
API's mutex, which a task may not do there. The host model had stubbed
the read without its mutex. 0.76.0-rc2 reads the TSF before the lock.
The video harness and the virtual panel now end a panel that reads it
inside a critical section, and `tools/gates/crit_check.py` reads every
critical section in the firmware (docs/AUDIT-2026-11-27.md, 0.76.0-rc2).
Every release from 0.74.1 to 0.76.0-rc1 has it (0.75.0-rc1 too); flash 0.76.0-rc2
before casting.

**0.76.0-rc3: the frame rate and the colour.** On rc2 the casts ran at
about 2 fps, and Two and Three sometimes lost the feed (the owner, 21:59).
A 192 × 64 frame of video is ~48 KB of RLE (4 bytes a pixel: runs are 1
pixel long), 36 fragments to each of two peers; the ingest panel sent all
72 before it replied, ~410 ms on the bench's air, and the sender waits for
each reply – that was the frame rate. 410 ms is also more than the 400 ms
every frame has from its arrival to its due: the last fragments reached
the peers late, and they dropped the frame. rc3:
- **JPEG frames** (`?e=jpeg`): baseline, 4:4:4, quality 90 by default in
  the page and whmcast – 3–10 KB a frame, a few fragments – decoded by
  every panel at show time (`main/whm_jpeg.c`). RLE stays as the
  lossless choice. See "The frames".
- **The live sender**: the fan-out runs on a task of its own while httpd
  takes the next frame. See "Fan-out".
- **The colour**: an ordered dither below the panels' 7-bit step (`media
  dither on|off`). See "The colour".
- **`media status`** gives the upload, the wait, the fan-out and the
  decode times. See "media status".

In the host model on the bench's measured air (`HV_BENCH_AIR_US`, 5.7 ms a
datagram, from rc2's own numbers): RLE at 15 fps asked is taken at 2.4 fps
and Two and Three draw 16% of the frames – the owner's numbers; JPEG q90
of the harness's video-like scene (~3.6 KB a frame) keeps the 15 fps, and
of a busier one (~7 KB, 12 datagrams to two peers: 68 ms of that air)
14.8 fps, about the most that air carries – every frame taken on every
panel on its line (the harness's `bench-air`). On the panels, unmeasured until the rc3 bench: the decode
time (estimated 5–10 ms for a detailed 192 × 64 frame at quality 90, from
this computer's time and the cores' speeds) and the air for JPEG.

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
  non-looping file ends, or on `media stop`, it returns to the screen,
  pattern or text it came from. A panel that leaves the media pattern
  (button, `screen …`, `pattern off`) closes the file.
- **The show clock.** A TSF that reads 0 for a moment (a Wi-Fi blip)
  holds the last frame and the movie carries on when it reads again.
  Only a TSF that comes back on another timeline – more than 1 s behind
  its last reading, or after a gap more than 1 s from where it should
  be (a router reboot) – ends the movie ("media: the show clock jumped
  (a new TSF timeline) - media stopped"). 0.74.1 ended it on any read
  of 0.
- **Drawing.** The decoded frame is kept in PSRAM and redrawn on every
  grid line, so both HUB75 buffers always carry it. 0.74.0 drew only on
  a frame change while the UI flipped every line, so the panel
  alternated between the frame and the old buffer at 30 Hz.
- **Card reads.** The index is built a few frames at a time, ahead of
  need, and the next frame is read in the same call, after the flip, so
  the grid line it falls due on draws from RAM – at 30 and 60 fps alike
  (0.74.1 read in the draw above 30 fps). The harness counts card reads
  made inside the draw: 0.
- **One owner.** `media play/stop/live` only post a request; the UI task
  opens, reads and closes the file and frees its buffers, and the newest
  request wins. 0.74.0 opened the file on the console task while the UI
  task read it (a crash on a second `media play`).
- **A live stream wins.** A complete live frame from a sender that is not
  muted stops a playing file ("media: live from One – 'clip.whm'
  stopped").

## The live lane

### Ingest

Any encoder POSTs one frame per request to one panel, the **ingest
panel**:

    POST http://<panel>/stream/frame?w=192&h=64&pts=<ms>&e=jpeg   body = a JPEG
    POST http://<panel>/stream/frame?w=192&h=64&pts=<ms>          body = RLE (or &e=rle)
    Authorization: Bearer <token>          (or ?t=<token> in the URL)

| Reply | Meaning |
|---|---|
| 200 `ok seq N, due +400 ms, jpeg 5421 B queued; last fan-out: unicast x2, 1 ms, due +398 ms` | queued here and given to the sender; then the last fan-out that finished: to 2 peers (`broadcast` when none is known; `FAN-OUT FAILED` when nothing went), how long it took, and how much of its due was left when its last fragment went (negative: the peers drop it as late). For an RLE frame the reply waits for that frame's own fan-out (see "Fan-out"), so the last one is this one. |
| 401 | no write token, or the wrong one (see "The write token") |
| 400 | `w`/`h` outside 1..512 / 1..64, `pts` missing, `e` neither `jpeg` nor `rle`, or the body is not a frame of exactly w × h pixels in that coding (JPEG: see "The frames") |
| 413 | body larger than the coding allows: RLE w·h·4, JPEG w·h·4 + 2048 (the reply says the bound) |
| 409 | another client is casting to this panel; another panel is casting to the fleet ("Two is casting to the fleet - cast there, or wait until it idles 3 s (one lane)"); or `media stop` muted it here – each until 3 s idle |
| 503 | no TSF (not on Wi-Fi), no PSRAM for the ring or the sender's buffers, the ring is full (fps too high), or the frame before was still going out after 1 s |

The ingest panel stamps each frame with an absolute **due TSF**: its
arrival + `WHM_LIVE_DUE_MS` (400 ms, above the fleet lead of 333 ms
that covers a 307 ms DTIM). It re-anchors (due = arrival + 400 ms
again) after 3 s idle, when `pts` goes backwards or jumps by more than
1 s, and when the sender drifts more than 150 ms early or late. Its own
copy goes through the same ring as everyone else's.

### The frames

- **JPEG** (`e=jpeg`): baseline (SOF0/SOF1), 8 bits, 1 or 3 components,
  4:4:4, 4:2:2 or 4:2:0, one scan, Huffman, restart markers allowed; APPn
  and COM segments skipped. Not taken: progressive, arithmetic, 12-bit,
  CMYK, a size other than w × h. The ingest panel checks the headers of
  the whole frame before it takes it (`whm_jpeg_check`); every panel
  decodes it when it is due, only its own 64 columns (the whole stream is
  read; only its blocks are transformed). The decoder (`main/whm_jpeg.c`)
  is this tree's own, integers only, with libjpeg's accurate IDCT and
  colour arithmetic: a 4:4:4 or greyscale frame decodes to the same bytes
  as libjpeg-turbo on every panel and on a computer (subsampled chroma is
  replicated, where libjpeg smooths it). A frame that will not decode
  leaves the last one up and is counted (`drops: decode`).
- **What the page and whmcast write**: 4:4:4 (each pixel its own colour –
  the panels are 64 pixels tall, chroma at half resolution would show),
  quality 90 by default, the standard Huffman tables. The page's encoder
  (`jpegEnc` in `main/live_page.html`; `tools/video/jpeg_enc.c` is the
  same in C) writes the same bytes libjpeg-turbo does (Pillow's
  `save(quality=q, subsampling=0)`), which is what whmcast uses. A 192 ×
  64 frame of video at quality 90: 3–10 KB (a busy test pattern 7 KB);
  at 100 about 20 KB; at 50 about 3 KB. A frame larger than the bound
  (quality 100 of noise) goes as RLE.
- **RLE** (`e=rle`, or no `e`): row-bounded runs of RGB888, as in a .whm
  file – lossless, ~4 B a pixel of video.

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
- **One lane, one sender.** The lane belongs to the sender of its first
  frame until that sender is silent for 3 s; another panel's frames are
  dropped meanwhile. Two ingest panels that start within a few frames of
  each other used to split the fleet – each panel kept whichever it heard
  first. Now the lower node name (case-insensitive) wins on every panel:
  a lower-named sender takes the lane from a higher one, never the
  reverse, and an ingest panel refuses its own client (409) while it
  hears another sender – even one it has muted. One HTTP client (one IP
  address) per ingest panel, likewise.
- **`media stop`** during a stream returns that panel to its screen and
  ignores the stream until it pauses for 3 s.
- **The ring.** `WHM_LIVE_SLOTS` = 400 ms × 30 fps + 4 = 16 slots of
  128 KiB (the worst-case RLE of a 512 × 64 frame): 2 MiB of PSRAM,
  allocated on the first frame, freed after 60 s without live video.
  Above 30 fps (`WHM_LIVE_MAX_FPS`) frames are refused or skipped; the
  page and whmcast clamp to 30. Frames wait there coded; a JPEG frame is
  decoded on the display task on its line, then drawn.

### The colour

The panels show 7 bits a channel through the driver's CIE 1931 curve
(`CONFIG_HUB75_BIT_DEPTH` 7, `CONFIG_HUB75_GAMMA_MODE` 1): the 256 input
values reach 123 light levels, and the dark end is coarse – inputs 0–9
are off, 10–26 all level 1 (the light the curve asks for runs from 0.55
to 1.46 levels across them). A dark scene loses its gradients, and its
hues where the channels round apart: a dark blue-green (20, 30, 45) asks
for (1.10, 1.74, 3.10) and shows (1, 2, 3).

From rc3 each panel dithers a video frame before it draws it
(`main/whm_color.c`): each pixel gets the input whose level, over a 4 × 4
ordered (Bayer) pattern, averages the light the curve asks for – between
the two levels either side of it, never another. The worst error over
the 256 inputs goes from 0.50 levels to 0.06 (`tools/video/color_test.c`).
It is spatial only: the same frame is the same pixels on every line and
every panel (no flicker), and the pattern runs on across the strip (each
panel's phase is its column). An input that is already at its level is
left as it is. Files (.whm) and live frames both; the screens, patterns
and the walker are untouched.

    media dither            # says on or off
    media dither off        # as the 7-bit table shows them (kept in NVS)
    fleet media dither on   # every panel

The dither assumes the driver's table; each panel compares the driver's
live table with it before the first dithered frame, and if they differ
(a BCM-adjusted table) says so once and does not dither (`media status`:
"on, but off").

### media status

    media: live
    live:  sender One, ring 2/16, lead 391 ms, re-anchors 1
           frags 4211, frames ready 1499 shown 1499 skipped 0
           drops: shape 0 clock 0 late 0 ahead 0 sender 0 muted 0 noring 0 full 0 dup 0 mismatch 0 other 0
    frames: 1499 jpeg, 0 rle shown; the last jpeg, 5421 B, decoded in 6.1 ms (worst 7.9); dither on
           drops: decode 0
    ingest: 1499 frames taken, the last jpeg 5421 B, uploaded in 2.3 ms (worst 9.0), then 0.0 ms waiting for the frame before to be out (worst 0.4)
    fan-out: 1499 sent, the last in 1.2 ms (worst 31.0) - 4 fragments to 2 peers, 12 waits for Wi-Fi buffers in all; due +396 ms as the last fragment went (worst +361); 0 not sent (due passed in the queue)

(The numbers here are illustrative.) `frames:` is every panel's own: the
frames it drew by coding, the last one's size, its decode and dither
time (the display task, on its line) and the worst since boot. `ingest:`
and `fan-out:` only on the ingest panel. The upload is the body's
arrival; the wait is for the frame before to be out. The fan-out's time
is until its last datagram is handed to the stack (the air takes longer
when the Wi-Fi buffers are full: then it waits, and the waits are
counted); its margin is the due left then – the peers drop a frame whose
last fragment reaches them after it.

### Type-15 on the wire (layout 4)

UDP :7777, little-endian, packed. The family version byte stays 2 (the
receive door admits 1..2); the layout is told by `lver`.

| Offset | Size | Field |
|---|---|---|
| 0 | 4 | `"WHML"` |
| 4 | 1 | ver = 2 |
| 5 | 1 | type = 15 |
| 6 | 1 | lver = 4 (0.76.0-rc3; rc2 and earlier sent 3, 0.74.0 sent 0: both refused) |
| 7 | 1 | flags: bit 0 the frame's coding (0 RLE, 1 JPEG); every other bit 0 |
| 8 | 16 | `from` – the ingest panel's node name |
| 24 | 4 | `seq` – frame number, per sender |
| 28 | 1 | `frag_i` |
| 29 | 1 | `frag_n` = ⌈total / 1400⌉ |
| 30 | 2 | `plen` – payload bytes in this datagram |
| 32 | 2 | `w` (1..512) |
| 34 | 2 | `h` (1..64) |
| 36 | 4 | `total` – the frame's coded bytes (RLE 1..w·h·4, JPEG 1..w·h·4 + 2048) |
| 40 | 8 | `due` – TSF at which every panel shows this frame |
| 48 | 4 | `pts` – the sender's clock, ms (diagnostic) |
| 52 | plen | payload: bytes `frag_i × 1400 …` of the frame |
| 52 + plen | 16 | the Seal (keyed BLAKE2b over bytes 0..52+plen) |

The receive door is exact: the datagram is `52 + plen` or `52 + plen +
16` bytes, `plen ≤ 1400`, `lver = 4`, no flag but bit 0, the seal
verifies (docs/SEAL.md),
and then every fragment must state the frame's exact geometry: `frag_i
< frag_n`, `plen` = 1400 for every fragment but the last, which carries
the rest; the same `w`, `h`, `total`, `due` on every fragment; the due
no more than 1 s ahead and not already past. A frame is complete only
when every fragment index has arrived once (a mask of up to 94 fragments; duplicates
are dropped). The receive buffer is a static 1536 B (0.74.0's 320 B
stack buffer kept 296 B of each 1124 B fragment – B-5).

**Fan-out.** The ingest panel sends each fragment by **unicast** to every
peer in the unicast peer table (`whm_sync_upeers`, sync.h), fragment by
fragment across peers, in bursts of 6 datagrams with 600 µs between
bursts; an `ENOMEM` from the stack backs off 500 µs and retries up to 40
times. The pauses block (an esp_timer wake, `main/whm_nap.c`); 0.74.1
spun through them on the httpd task and starved the tasks below it.
Only when no peer is known does it broadcast – held by the AP until its
DTIM beacon, sent at the basic rate without ACK or retry. `status`
prints the table.

**The live sender (rc3).** The fan-out runs on its own task,
`whm_live_tx` (core 0 beside Wi-Fi, priority 10: below the display
task's sender at 12, above the receiver at 8 and httpd at 5; a PSRAM
stack – it seals and sends, no flash operation, no Wi-Fi API call). Two
PSRAM buffers of 128 KiB, allocated on the first frame and kept. For
each frame httpd: takes a free buffer and receives the frame into it –
while the sender fans the one before out; checks it; waits until the
frame before is out (up to 1 s, else 503); only then stamps its due,
queues its own copy, gives the buffer to the sender; replies. So a
frame's 400 ms are its own fan-out's, never spent waiting behind
another's, every frame this panel shows goes to the fleet, and the
sender's pace is the fan-out's. A JPEG frame's datagrams fit the Wi-Fi
buffers: it is out in a millisecond or so, and the reply goes at once.
An RLE frame of video takes ~0.4 s to go out – its whole budget – and
its reply waits for it, as every frame's did up to rc2: the next frame
then comes with a fresh pts and the whole budget (replied at once, it
would wait at the panel for that fan-out and be stamped from a pts 0.4 s
old: the harness's bench-air drew none of those on the peers, against
rc2's 16%). The sender does not send a frame whose due has passed (it
is counted: `not sent`).

**The peer table** learns addresses from announces, same subnet only,
one entry per address, expired after 20 s. Since 0.74.2 each keyed panel
also sends a **verified copy** of its announce, sealed over the announce
and the panel's own IPv4 address (docs/SEAL.md), so a copy replayed from
another address fails. A verified copy places its name at its address
and removes that name's other entries; a bare announce (unsealed – a
0.74.1 panel, or a LAN host) only refreshes an entry for that exact name
and address, can never move a verified name or take a verified
address, and holds at most two addresses per name.

### Clients

- **The panel's page**, `http://<panel>/live` (0.76.0-rc2; the picture
  rc3), in four steps:
  1. **Source.** A video or image file, the screen, or a camera (a choice
     of camera once there are several). A file has play/pause, a seek
     bar and loop.
  2. **Panels.** 1 to 4 panels (64 × 64 to 256 × 64), or any W × H up to
     512 × 64; fps up to 30. (rc3) **Picture**: JPEG with a quality slider
     (50–100, 90 by default), or lossless (RLE; it says what that costs).
  3. **Crop and zoom.** The source is previewed with a box over it: the
     part the panels get. Drag the box to move it; drag its corner to
     size it; the wheel, a pinch or the slider zooms (from the whole
     picture with black bars to 8 × in). Fill fills the frame, cutting
     the edges; Fit shows all of it; Center centres the box. Dashed lines
     in the box mark where the panels meet.
  4. **What the panels show.** The frame as the strip hangs, each panel's
     64 columns with a gap between them. Then **Start casting** and
     **Stop casting**. The panels go back to their screens 3 s after the
     last frame.

  The token: paste it into the field, or open
  `http://<panel>/live#t=<token>` (the page keeps it in the browser and
  drops it from the address bar). Every refusal shows with its status and
  reason. A 401, 400 or 413 stops the cast and says why; a 401 also says
  where the token comes from. A 409 (another caster) or 503 (the panel not
  ready) keeps trying and says so. (rc3) When the panel's reply says its
  last fan-out went out after the frame's due, the page says the other
  panels drop those frames, and what to change. The settings (the picture
  too), and each kind of source's crop, are kept in the browser.

  Browsers expose screen share and camera only in a secure context
  (https, or http://localhost), which a panel's plain http page is not:
  the page says so and disables those two buttons. The crop, the scaling
  (the browser's high-quality smoothing) and the JPEG encoding happen in
  the browser. The page's source is `main/live_page.html`;
  `tools/video/live_page_gen.py` writes it into `http_svc.c`.
- **`tools/whmcast.py --serve`** fetches that same page from the panel,
  serves it on `http://localhost:<port>/live` and forwards each frame to
  the panel:

      HOST=one.local     # the ingest panel
      PORT=8090
      python3 tools/whmcast.py --host "$HOST" --serve "$PORT"
      # then open http://localhost:8090/live

  It forwards the page's own token if the page sent one, else its own
  (`--token`, `$WHM_TOKEN`, or one fetched over ssh as below).

- **`tools/whmcast.py`** casts a file (`--file`, decoded by ffmpeg as it
  plays, scaled with lanczos) or the screen (needs `mss` and Pillow),
  paced on the wall clock: a late frame is skipped so `pts` stays true.
  (rc3) Frames go as JPEG, 4:4:4, `--quality 90` by default (Pillow,
  which it then needs), or lossless with `--codec rle`; it prints the KB
  a frame and says when the panel reports its fan-out late. It stops on
  any 4xx with the panel's reason and exits 1; ten failed frames in a row
  also end it. The token: `--token`, else `$WHM_TOKEN`, else it runs
  `ssh -o BatchMode=yes <panel> http token` (`--ssh user@host` to name
  another target) – so a panel you can ssh into needs nothing else.

## The write token

Every write over HTTP – a live frame, an upload, the upload preflight –
needs the panel's write token: `Authorization: Bearer <token>`, or
`?t=<token>` in the URL. Reads (`/`, `/manifest`, `/media/<f>` GET,
`/live`) stay open.

    http token          # at the panel: prints the token alone on a line
    TOKEN=$(ssh one.local http token)      # from a computer, over ssh

- **One token per fleet.** A panel holding the fleet key derives it
  (keyed BLAKE2b of a fixed label, 24 hex characters), so every panel in
  a fleet has the same token and a token taken from one works on all.
  It changes only when the fleet key does.
- **A panel without a fleet key** keeps its own random token in NVS;
  `http token new` replaces it. On a keyed panel `token new` is refused
  (the token follows the key).
- **Never over the fleet link.** `fleet http …` is refused on every
  panel: a fleet line's output stays on each panel, and a line from the
  link must not change anyone's token. `ssh <panel> <line>` runs one
  console line and returns its output and exit status (127 unknown
  command, 2 an error), which is what makes the one-liner above work.
- `http` alone prints the endpoints and which token is in use.
- **What it keeps out (0.74.2 review #1):** casual clients on the LAN - a
  browser, a stray script, someone who doesn't know the token. **Not an
  attacker on the LAN:** the anchor still wraps the fleet key to any
  name that pins itself (B-3), and the token derives from that key; and
  an unsigned fleet line can still make every panel pull from a server
  of the sender's choosing (`sync media`, B-2). Both close in the 0.76.0
  security round. Until then, treat the panels' LAN as trusted, as
  before.

## Getting `.whm` files onto the panels

**Uploads** need the write token (0.74.1's upload window and `media
recv` are gone):

    PUT http://<panel>/media/<name>      body = the file, Content-Length set
    Authorization: Bearer <token>

- `name`: 5..63 bytes ending `.whm` or `.mp3` (any case), none of
  `/ \ : * ? " < > |`, no leading dot or space. Spaces are fine (URL-
  encode them: `My%20Song.mp3`); on a console line, quote them:
  `media play "My Clip.whm"`, `fleet media play "My Clip.whm"` (the
  fleet line keeps the quotes).
- Before the first byte is written, in this order: no token (401), a bad
  name (400), no Content-Length (411), over 64 MiB (413), the file is
  playing here (409), no card (503), less free space than the file plus
  1 MiB (507). Every refusal reads the rest of the body before it
  answers (up to 64 MiB, 60 s), so the client reads the reason – 0.74.1
  answered with the body unread and lwIP reset the connection over it.
- **Preflight:** `GET /upload?n=<name>&s=<bytes>` (with the token)
  answers the same refusals without the body: 200 = go. A 0.74.1 panel
  answers 404 there; whmcast then just sends.
- The body goes to `<name>.up`, then replaces `<name>`; a `.whm` whose
  header is wrong is deleted (400). If the card fills during the write,
  the rest of the body is read and dropped and the answer is 507. 201 =
  stored; the file's SHA-256 replaces the name's line in the card's hash
  cache.

From a computer (validates the names and `.whm` files first, preflights
each panel, and fetches the token over ssh again on a 401):

    HOSTS=one.local,two.local
    python3 tools/whmconv.py clip.mp4 clip.whm --size 128x64 --fps 12
    python3 tools/whmcast.py --host "$HOSTS" --upload clip.whm

**Between panels**, `sync media <host>` pulls every `.mp3` and `.whm` that
differs. Every name in the remote manifest must pass the rule above;
others are refused and printed. Names with spaces now pass. A whole-file
pull is hashed as it lands; a mismatch with the source's hash keeps the
file and says so. The manifest holds 64 files (0.74.1: 24, shared with
the mp3 list); past that it says how many were left out.

## Limits

- **Unverified on hardware** (until the 0.76.0-rc2 bench): casting
  without a panic on every panel; Wi-Fi drop behaviour, the AP's real DTIM
  hold, TX buffer exhaustion and the pacing constants, the UDP mailbox
  (6 deep) under real bursts, card read times, and PSRAM headroom for
  the 2 MiB ring.
- **Airtime:** unicast sends one copy per follower. A 192 × 64 frame of
  natural video is ~48 KB of RLE (36 fragments) or 3–10 KB of JPEG at
  quality 90 (3–8 fragments). On the bench's measured air (5.7 ms a
  datagram, measured under rc2's load) that is ~0.4 s a frame of RLE to
  two peers, and ~35–90 ms of JPEG: about 11–29 fps of quality-90 frames
  before the air is full (a 7 KB frame: ~17 fps), fewer with more panels;
  past that the sender's pace slows the cast to what the air carries
  (every frame still on every panel). Unmeasured for JPEG on the panels
  until the rc3 bench; the cast test's 30 fps step shows it. Broadcast fallback through a DTIM AP
  carried 10 fps of ~5 KB frames in the host model.
- **The decode time** on the panels (rc3) is estimated, not measured: a
  detailed 192 × 64 frame at quality 90 decodes in ~0.12–0.16 ms on the
  computer the tests run on; the panel's core is some 40–60 times slower:
  5–10 ms, on the display task, between the frame's line and its flip.
  `media status` prints it. A frame spaced two or more lines from the
  next (30 fps and less) has 33 ms.
- **Trust:** writes over HTTP need the write token. The token travels in
  clear over plain http on the LAN (there is no TLS on the panels): a
  host that can sniff the LAN can learn it. Type-15 is sealed, but in
  grace mode (`secure` off) an unsealed fragment is honoured, as for
  every sealed type; `secure strict on` refuses it. A LAN host can still
  add an address under a new name with a bare announce (audit B-4) –
  never move a verified panel's name, never a second copy to one
  address, never one off the subnet.
- **Mixed firmware:** 0.76.0-rc3 sends and takes type-15 layout 4 only;
  rc2 and earlier (layout 3) and rc3 refuse each other's frames ("DROP
  type-15 ... mixed firmware?" once in 10 s). 0.74.0 panels parse layout
  3 as their old layout and may draw garbage; 0.74.1 panels take uploads
  without a token and ignore verified announce copies; flash every panel.
- **Late joiners:** a panel that reboots during a `.whm` does not rejoin
  it; nothing about a running file is on the wire.
- **Not built:** GIF/PNG playback on the panel, JPEG in .whm files (they
  stay RLE; JPEG is the live lane's), playlists, a power governor (the
  original P1 plan). Convert with `whmconv.py`.
