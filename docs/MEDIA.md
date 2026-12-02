# Media – the `.whm` player, the live lane and uploads (fleet 0.76.0-rc10)

What this document describes is what `main/whm_media.c`, `main/whm_jpeg.c`,
`main/whm_color.c`, the type-15 and type-20 code in `main/sync.c`,
`main/http_svc.c` and (rc4, the sound) `main/whm_la_pkt.c` and MODE L in
`main/mp3_player.c` do in 0.76.0-rc10 (and `tools/whmcast.py`: `--serve`'s
conversion of sound a browser cannot decode, rc5; the direct lane, rc7;
the strips and the hardening, rc8; the sender's clock, the adaptive
quality and `tools/whm_watch.py`, rc9; the cushion and the holds, rc10), and
what the host harnesses
(`tools/video/`, `tools/modea/live_harness.c`, `tools/audio/`) check. Where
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
| (rc4) The cast's sound → every panel's speaker, and the browser | Opus, 48 kHz stereo, 128 or 160 kbps, 20 ms packets: every panel plays each sample at its due, on the frames' own clock; the page plays it too, delayed to meet the panels (Bluetooth, speakers, headphones). The page's sound needs a secure context (`whmcast.py --serve`); `whmcast.py --file` sends a file's. Unmeasured on the panels: the decode time. | `tools/modea/live_harness.c` (MODE L's code on a model DAC), `tools/audio/opus_test.c`, the video harness's `sound`, `sound-air`, `sound-refuse`; `browser_test.py`, `tools_test.py` |
| (rc5) A film whose sound the browser cannot decode (DTS, AC-3, E-AC-3, TrueHD) | Via `whmcast.py --serve`: converted on the computer by ffmpeg as it plays (the picture copied, the sound stereo Opus), the page lending whmcast the file, seeking and loop; without it the page says the browser decodes no sound from the file. | `tools_test.py` (the lent file's reads, the probe, the remux, the refusals), `browser_test.py` (DTS 5.1 and AC-3 films: the panel gets the film's sound at its level; the clock and a seek; an Opus film played as it is; no ffmpeg: what the page says) |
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

**0.76.0-rc4: the sound, and the replies' stall.** On rc3 (the owner's
bench, 2026-11-30 00:35) One showed every frame (605 of 605) and every
JPEG fan-out left with +193 ms or more of its due; but whmcast asked for
15 fps was taken at ~6 fps whatever the frame's size – ~160 ms a request,
while the panel's own work was 1–25 ms (a 2 KB frame: 0.8 ms to arrive,
0.1 ms waiting, 22 ms of fan-out after the reply). ESP-IDF's httpd writes
a reply in pieces and never sets TCP_NODELAY: lwIP's Nagle held each
reply's tail until the client's delayed ACK (Linux 40 ms at least, macOS
~100). rc4:
- **TCP_NODELAY** on the stream lanes' sockets (`/stream/frame`,
  `/stream/audio`), and on whmcast's `--serve` proxy (Python's server
  writes a reply's headers and its body apart, the same pattern; the test
  panel stalled there at 62 ms a request). An RLE frame's reply now waits out the Wi-Fi driver's queue of
  its datagrams, which the stall had done by accident. See "Ingest".
- **The sound.** `POST /stream/audio`: Opus packets, stamped on the
  frames' own clock, fanned out as type 20, played on every panel's
  speaker with each sample at its due. The page sends its source's sound
  (a video file's, a shared tab's, the camera's microphone) and plays it
  in the browser in step with the panels; whmcast sends a file's. See
  "The sound".
- **The page's cast in a worker**: the frames from the track itself where
  the browser can (scaled before a pixel is read), the JPEG encoding and
  the POSTs off the page's thread. See "Clients".
- **Where a fan-out's time goes**, in `media status`: the seals, the
  `sendto` calls, the pauses, the sound's datagrams between. rc3's bench
  took 5.5–6.6 ms a datagram (22 ms for 2 fragments to 2 peers, 92 ms for
  7, no wait for a Wi-Fi buffer) where the model's air takes 0.3; the
  cause is not known, and this line will say.
- The JPEG decoder's 8 KB of tables and the dither's 4 KB moved to PSRAM:
  in internal RAM they took ~13 KB of the panels' free heap (the members
  47 → 34 KB from rc2), and an SSH handshake failed in its ECC step
  (`handshake failed: -1033` on One; the cast test's ssh to Two was
  closed too).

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
| 200 `ok seq N, due +400 ms, jpeg 5421 B queued; last fan-out: unicast x2, 1 ms, due +398 ms` | queued here and given to the sender; then the last fan-out that finished: to 2 peers (`broadcast` when none is known; `FAN-OUT FAILED` when nothing went), how long it took, and how much of its due was left when its last fragment went (negative: the peers drop it as late). For an RLE frame the reply waits for that frame's own fan-out (see "Fan-out"), so the last one is this one – and (rc4) for the Wi-Fi driver's queue of its datagrams to drain: 8 datagrams at the pace that fan-out measured, at most 100 ms. |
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

(rc4) **One lane, one clock.** The frames and the sound share that
anchor: a frame or a bundle of sound stamped with pts `p` is due at
`due0 + (p − pts0)`, so a sound and a picture the sender captured at one
instant are due at one instant on every panel. The re-anchor rules are
per medium: a medium's pts going back or jumping more than 1 s against
its own last re-anchors (and the re-anchor forgets both media's last
pts); the lane idle 3 s with neither medium re-anchors; and a frame off
the 400 ± 150 ms window re-anchors. A bundle of sound is not held to that
window while frames come (it arrives ~0.1 s older than a frame – it
carries 100 ms of sound, encoded before it goes – and would re-anchor on
every one); with no frames, sound alone, it is. Frames alone: rc3's
rules exactly.

(rc4) **Every reply at once.** The stream lanes' sockets set
TCP_NODELAY: httpd writes a reply in pieces (status and headers, then
the body), and with Nagle on, lwIP held each later piece until the
client acknowledged the first – which a client delays (Linux 40 ms at
least, macOS ~100). On rc3's bench that was ~160 ms a request whatever
the frame (6 fps of 15 asked); on a Linux loopback the same pattern
costs 44 ms a request, 0.2 ms with TCP_NODELAY. The file and page
handlers keep Nagle (a bulk transfer wants it).

### The direct lane (0.76.0-rc7)

The owner, on rc6's design: "Can we do the fan-out ourselves and send
each frame data directly to each panel rather than relaying it through
the anchor?" – and "it makes no sense to relay the frame content in this
case". Until rc7 the ingest took each frame over TCP and sent it on as
type-15 datagrams to every other panel. On the bench that went at ~6 ms
a datagram with no wait for a Wi-Fi buffer (rc3: a 9.6 KB frame, 7
fragments to 2 peers, 88–93 ms), and with the sound's datagrams the cast
topped out at 8–10 fps. From rc7 the sender sends every panel its copy
itself; the ingest is only the clock.

    POST http://<ingest>/stream/frame?w=192&h=64&pts=<ms>&e=jpeg&direct=1
      200 ok seq 1234, due +400 ms, tsf 7960197529000, jpeg 9641 B queued; direct: nothing sent on
    POST http://<other>/stream/frame?w=192&h=64&pts=<ms>&e=jpeg&due=7960197529000&via=One&seq=1234
      200 ok seq 1234, due +371 ms, jpeg 9641 B queued; direct, via One
    POST http://<ingest>/stream/audio?sid=..&s=..&pts=..&n=..&skip=..&direct=1
      200 ok sound 8 packets, due +302 ms; here: playing; tsf 7960197831000, direct: nothing sent on
    POST http://<other>/stream/audio?sid=..&s=..&pts=..&n=..&skip=..&due=7960197831000&via=One
      200 ok sound 8 packets, due +290 ms; here: playing; direct, via One
    GET  http://<panel>/stream/peers
      me One
      fw 0.76.0-rc7
      peer Two 192.168.1.21 412
      peer Three 192.168.1.22 1306

(Every one with the write token; the numbers are illustrative.)

- **`direct=1`, at the ingest.** Stamped as ever – one lane, one clock:
  the due is `due0 + (pts − pts0)` with every rule of "Ingest" – its own
  copy queued, nothing sent on: no type-15, no type-20. The reply gives
  the due as a TSF (`tsf`, µs on the panels' shared clock) and the
  frame's `seq`.
- **`due`, `via` and `seq`, at any other panel.** The frame goes into the
  ring as the ingest's lane would have brought it: the lane's sender is
  `via` (the ingest's name), its seq and due the ingest's. So the lane's
  rules hold as for a relayed frame – one sender and its tie-break,
  `media stop` there muting it, the same seq twice a duplicate – and the
  panel sends nothing on. A bundle of sound takes `due` and `via`; it is
  refused only when already due (the ingest keeps the 60 ms floor; the
  bundle comes after the ingest stamped it).
- **`via` is a panel this one hears now** – a fresh peer in its unicast
  table (`sync status`), never itself. Otherwise 409 `via names no panel
  this one hears now ...`, and whmcast sends through the ingest from the
  next frame. This keeps a token holder from inventing a name that would
  win the lane's tie-break; a name only a plain announce added counts,
  as it does for the relay's unicast – the token is the gate. A frame
  without its `seq`, or with `direct=1` beside a `due`, is 400; `late`
  and `too far ahead` are 503, with the due as this panel sees it.
- **`GET /stream/peers`** (the token): the panel's name, its firmware
  and its fresh peers' names, addresses and ages in ms – whmcast's list,
  and its check that every panel takes direct frames (a panel before rc7
  answers 404).

**whmcast** (and `--serve`, for the page) at the start of a cast – the
proxy when the page starts, again after 10 s idle – asks the ingest for
its peers and each peer for its own. When every one answers, it casts
direct: each frame to the ingest with `direct=1`, then the same bytes to
every other panel with the reply's due, the ingest's name and the seq –
each panel on connections and threads of its own (a slow panel slows
only itself), at most 2 frames (8 bundles) waiting for it; past that the
oldest is dropped, as a frame past its due is no use. Otherwise it
relays as before and says why (`whmcast: the cast goes relayed (...)`):
a panel before rc7, an ingest before rc7, no peers known, a name the
lane cannot carry (1–15 of A–Z a–z 0–9 `_ - .`), a panel that refuses
the token (a fleet with no fleet key: each panel keeps its own token,
and the direct lane needs the one token every keyed panel derives). In
a cast, a panel that refuses (400, 401, 404, 413) or does not hear the
ingest (409) sends the cast back to the relay from the next frame, and
whmcast says so. `--relay` always relays. Its last line says what each
panel took: `direct to Two 240 frames and 75 bundles, Three ...`, and
how many were late, refused or dropped behind.

`media status` on the ingest: `direct: N of them stamped here and sent
to every panel by the sender - nothing fanned out` under `ingest:`, and
no `fan-out:` line while nothing was fanned out; on the others `ingest:`
counts the frames the sender sent them, and `direct: N of them sent here
by the sender, stamped by the ingest`.

**What it changes.** The panels' air carries each frame once per panel,
from the access point, and no panel spends ~6 ms a datagram sending it
on; the cast's pace is whmcast's upload, to every panel at once. The
computer sends each frame and bundle once per panel (20 fps of 9.6 KB
frames to three panels: ~4.6 Mbit/s). On the video harness (the bench's
measured air, 5.7 ms a panel's datagram; the upload as the bench
measured it with the fan-out running – a 9.6 KB frame in 20–26 ms, so 3
ms a 1460 B piece at the panel, 0.4 ms of it on the access point's
shared air), 11.3 KB frames at 20 fps with the sound beside: rc6's relay
took 7.2 fps; the direct lane 20.0 of 20 and 30.0 of 30, every frame on
every panel on its line, every packet of sound to every player with the
ingest's due, no datagram of the lane sent (`direct`). On the virtual
fleet (three panels running this firmware over real sockets and IDF's own
HTTP server, whmcast as it is run; no radio timing - the path, not the
pace: `vfleet.py cast`), a busy clip at 15 fps with its sound: 120 of 120
frames drawn on every panel and the sound taken on every one, One
fanning out none; relayed, 118 of 119. Not measured: the panels' upload
rate with no fan-out beside it, and the access point's own pace with
three uploads at once (BENCH-PROTOCOL T15.14).

### The strips, and the cast hardened (0.76.0-rc8)

The owner, on rc7's bench: "it works but we need to harden it and make
it more stable and more performant". On that bench (the busy clip, ~9.6
KB a frame, three panels on rc7's direct lane) One took 13.7 fps of 15
without the sound, 9.9 of 20 with it (54 of its 100 bundles late) and
8.8 of 30; One's uploads took 34–44 ms, Two's 19–26. Every panel was
sent the whole frame and showed a third of it.

**The strips.** On the direct lane each panel is sent only its own 64
columns:

    GET  http://<panel>/stream/peers
      me One
      fw 0.76.0-rc8
      strip 0
      peer Two 192.168.1.21 412
    POST http://<ingest>/stream/frame?w=64&h=64&pts=<ms>&e=jpeg&x=0&direct=1
    POST http://<Two>/stream/frame?w=64&h=64&pts=<ms>&e=jpeg&x=64&due=<tsf>&via=One&seq=1234

- **`x`** is the strip's first column on the canvas. The strip must hold
  this panel's first column (64 × its strip, set by `wander`), otherwise
  409 `strip mismatch: this strip is columns a..b, this panel shows c..d
  (its strip i)`. An `x` outside 0..512 − w is 400, and so is a strip on
  the relay (a relayed frame is every panel's, whole).
- **The panel** keeps the strip's `x` with the frame in the ring and
  decodes its own columns at `xoff − x` in it; the dither stays on the
  canvas's columns, so the panels' patterns meet as before.
- **`GET /stream/peers`** says the panel's strip. whmcast (and `--serve`,
  for the page) sends strips when every panel says one: the ingest its own
  with `direct=1` (it stamps the due from the pts, as ever), every other
  panel its own with the ingest's due and seq, and nothing to a panel
  whose columns are off the canvas (a canvas narrower than the fleet).
  `whmcast: the cast goes direct: One stamps, whmcast sends to One, Two,
  Three; each its own strip (One 0, Two 1, Three 2)`. A panel before rc8
  says no strip: then every panel gets the whole frame, as in rc7.
  `--whole` asks for that.
- **A JPEG strip** is coded alone, at the same quality; one over its
  bound goes RLE, as a whole frame does. The page codes the strips in its
  worker and sends them to `--serve` in one `POST /stream/strips?h=&pts=`
  – records of x (u16 LE), w (u16), the coding (u8: 1 JPEG, 0 RLE), the
  length (u32) and the bytes; `GET /stream/lane` tells it whether to.
  Served by a panel, the page sends whole frames.

What it changes: each panel receives and decodes a third of the bytes,
and its upload takes a third as long; the access point carries about one
frame in all where it carried one per panel – a little more, as each
strip has its own headers and tables (on the video harness a strip is
4.2 KB of an 11.3 KB frame). The JPEG decoder read the whole stream
before and transformed only its own blocks; now the stream is its own.

**The sound decoded as one channel.** MODE L asks libopus for one
channel. For CELT (what libopus codes the casts' music as at 128–160
kbit/s) that mixes a stereo stream's two channels in the frequency
domain and runs one inverse MDCT, one postfilter and one de-emphasis
where there were two (`celt_synthesis`, "Downmixing a stereo stream to
mono"). The mix goes to both of the DAC's slots (`la_widen`), so the
speaker gets L+R whichever slot it reads. On the host
(`tools/audio/run_opus_test.sh`, 2b: stereo streams whose channels
differ) the one channel matches the two decoded and averaged to 48 dB at
128 kbit/s and 73 dB at 160 (the fixed-point decoder halves each
channel's bands before the one transform, the reference averages two
rounded outputs), and takes 85–89% of the stereo decode's time in
these runs – less saved than hoped. The panel's own figure is `decode` in `media sound`;
on rc7's bench Two's averaged 11.5 ms a packet (worst 110) of its 20.

**A larger TCP window.** The panels' TCP receive window is 8 segments
(11.5 KB; it was 4, 5.7 KB). A 9.6 KB frame took two round trips and
more, and with 4 segments in flight a lost one seldom drew the three
duplicate ACKs a fast retransmit needs, so the sender waited out its
retransmit timeout (200 ms and more). The receive mailbox (12) and the
out-of-order queue (8) match it, and SACK is on, so the sender resends
only what was lost. The segments wait in Wi-Fi and lwIP buffers, which
this build puts in PSRAM. Not measured on the host (the virtual fleet
uses the computer's own TCP): whmcast's upload figures on the bench will
say.

**whmcast hardened.**
- A frame or bundle waits for its panel only while its due can still be
  met – the ingest's reply says how far ahead it is (`due +N ms`) – and
  goes once that has passed (less 30 ms), counted as `past due before
  they went`. rc7 kept at most 2 frames (8 bundles) and dropped the
  oldest when more came, so a stall of 100 ms dropped frames that would
  still have been on time (1–2% on the bench). At most 64 wait, whatever
  their due.
- A failed request is retried only while it can still be on time.
- At the end, each panel's own figures, a line each: `whmcast:   Two: a
  frame's upload 21 ms (p95 30, worst 64), due left as it took it 352 ms
  (p5 310, least 202); a bundle's 9 ms (p95 14, worst 40); refused: ...`
  (illustrative).
- The panel's name (`one.local`) is looked up once, with three tries, and
  the address kept: `whmcast: one.local is 192.168.1.20 - kept; looked up
  again only if it stops answering` (then with one try; the kept address
  stays if it fails). On rc7's bench a lookup that failed mid-cast
  (`gaierror`) ended the cast.
- A member's refusal sends the cast to the relay from the next frame, as
  in rc7; a frame whose strips were already being coded still goes to the
  ingest with `direct=1` (without it the ingest refuses a strip, 400, and
  the cast would end).

**The sockets.** lwIP's sockets are 16 (IDF's default, 10, until rc8).
Six are held from boot (the web server's listener and two control
sockets, the fleet's UDP socket, the listeners of ssh and the DJ), so 4
served everything else on a panel: a cast's frames and sound, the page,
a test's requests, an ssh session, the fire's poll (up to 7 s of every 8
while its server does not answer) and a fetch. With none free, lwIP
closes a new connection as it accepts it: no reply to a request, or an
ssh client's "Connection closed".

**The counters over HTTP.** `GET /stream/status` (the token) answers the
panel's `media status` and its `media sound` line. The bench test reads
every panel's counters that way, and takes the token from One's USB
console, so it no longer needs ssh. The server's thirteenth handler, its
last (`max_uri_handlers` 13).

### The sender keeps the clock (0.76.0-rc9)

The owner, on rc8's bench: "the panels cut out more than i would like";
"adaptive encoding?"; "a monitoring script or instrumentation run". What
that bench showed (the rc8 cast test, and `whm_watch.py` beside the page):

- One was the lane's one timestamp. whmcast sent One each frame first;
  One stamped its due and only then could the others be sent theirs.
  One's uploads stalled (worst 1.3 s; the others' p95 110–244 ms), and
  while they did whmcast skipped frames: 124 in a 15 fps cast, 220 at 30.
  Every panel lost those.
- One re-anchored the lane 5–11 times a cast (356 since boot): each a late
  frame after a stall. Every re-anchor started the panels' sound over
  (3–10 re-arms a cast; through the page about 22 a minute, all three
  panels at once).
- One's internal RAM had been down to 1 KB free at its least.

**The clock.** `GET /stream/clock` (the token) answers `tsf <us>`: the
panel's Wi-Fi TSF, the clock every panel on the access point shares.
whmcast asks every panel for it in turn – 8 at the start, then about one a
second – and keeps the answers that came back fastest: the TSF at the
middle of a request is known to within half its round trip. From those it
fits its own monotonic clock to the TSF (an offset, and over 10 s and more
the rate, held to ±500 ppm). The server's fourteenth handler, its last
(`max_uri_handlers` 14).

**Stamped.** When every panel answers it (rc9 and later), whmcast stamps
every due itself: the anchor (the clock's now plus the lead) plus the
frame's pts. It sends every panel – One too – its strip with that due,
`via=One` and one seq for all, on the panel's own connection and queue,
the lead before the due:

    whmcast: the cast goes stamped: whmcast keeps the clock (the fleet's clock to within
    1.2 ms (the best of 8 round trips), +0 ppm; lead 800 ms, quality adapting per panel
    35..90) and sends to One, Two, Three; each its own strip (One 0, Two 1, Three 2)

(illustrative figures).

- A panel that stalls delays only its own copies; what waits for it past
  its due is dropped there, as in rc8. whmcast keeps its pace: it skips a
  frame only when this computer itself fell more than a frame behind.
- One takes its own name as `via` (rc7 and rc8 refused it, 409: One
  stamped its own then). Nothing re-anchors: the sender's timeline is the
  only one.
- The sound: bundles of 10 packets (200 ms), each due at the anchor plus
  its pts, sent to every panel a full lead ahead. A bundle due further
  ahead than the sound's slots reach is refused: 503 `too far ahead: this
  sound is due in +N ms - at most 1500`.
- `--lead MS`, 200..1000: default 800, the page's through `--serve` 600 (a
  camera feels the lead). (rc10: as far as the ring holds – "The cushion
  and the holds" below.) The ring holds a 1 s lead at 30 fps (34 slots,
  in PSRAM); the sound's slots are 96 packets (1.92 s, asserted at build to
  reach past the 1.5 s a bundle may come ahead).
- `--clock ingest` is rc8's way (One stamps). With a panel before rc9 in
  the fleet (no `/stream/clock`) One stamps, and whmcast says why.
- The `--serve` proxy stamps the page's frames and sound the same way and
  answers the page at once (`ok seq N, due +M ms, stamped by whmcast for
  One, Two, Three`): the page never waits for a panel. `GET /stream/lane`
  says `"stamped": true`.

On the video harness (the bench's air and uploads; One's uploads stalled
1 s, 3 s into an 8 s cast at 20 fps), rc8's way drew 139 of the 160 frames
on every panel (the sender skipped 20). Stamped, Two and Three drew all 160
and every packet of sound reached their players; One drew 155 (what its
stall made late), and nothing re-anchored. At 30 fps without a stall,
stamped: 240 of 240 on every panel. Not yet measured on the panels:
`whm_probe_rc9.sh` will say.

**The ingest rides out a stall.** When One stamps (`--clock ingest`, the
page served by a panel rather than through `--serve`, or a panel before
rc9 in the fleet), a late frame no longer re-anchors the lane. A run of 8
late stamps does (a sender truly behind); one late frame keeps the line,
is late on every panel (dropped, as late frames are), and the frames after
the stall are on time again. A pts jump of more than 1 s that lands on the
line – the frames a sender skipped behind a stall, pts kept true – keeps
it too; a seek lands off the line and re-anchors as before. On the
harness, One stamping through a 1 s stall of its uploads re-anchored 17
times on rc8's firmware and drew 122 of 160; rc9 anchors once, at the
start, and draws 139 (what the sender skipped). Through 300 ms: rc8 3
times, rc9 once. `media status` says why and what it rode out:

           re-anchored: start 1, pts back 0, pts jump 0, the sender late 0, early 0; late stamps ridden out 1, pts jumps kept 1

**Adaptive quality.** Stamped, each panel's JPEG quality follows its own
link (`--adapt on`, the default; `--quality` the most, `--qmin` the
least, 35 by default):

- down 10 when a frame reaches the panel with under 40% of the lead left,
  passes its due in the queue, or its uploads are slow and stay slow (this
  one and their average both over 90% of a frame's interval – one stall is
  not a slow link);
- one step a frame coded after the last step: the frames queued behind a
  stall were coded before it, so the stall's backlog costs one step, not
  one a frame;
- up 3 after a second of frames that took under half the interval and
  reached the panel with over 60% of the lead left.

(rc10: a hold is not a slow link, and the cap comes from a fit – below.)
Each panel also has a byte cap: what its link carried in 60% of a frame's
interval (its bytes a millisecond, smoothed), at least 1200 B. A strip
coded over the cap is coded once more, 25 lower (no lower than `--qmin`):
the picture's content decides the size at a quality, and a busy or noisy
frame is caught on the frame it comes. The `--serve` proxy codes the
page's frame again for a panel whose quality fell (Pillow), and only when
that is smaller. `--adapt off` keeps `--quality` for every panel.

**What whmcast measures.** After every request it reads the socket's
`TCP_INFO` (Linux): the round trip, retransmissions, and how long the
panel's receive window held the sender back – rc8's question of whether 8
segments are enough. The figures at the end add each panel's quality and
TCP:

    whmcast:   Two: a frame's upload 21 ms (p95 30, worst 64), due left as it took it 702 ms
    (p5 640, least 410); a bundle's 9 ms (p95 14, worst 40); quality 80..90 (mean 88);
    TCP: 0 retransmitted, round trip 6 ms (p95 14)

(illustrative). `--log CSV` writes a row for every frame and bundle to
every panel: `t, panel, kind, k, pts_ms, seq, quality, bytes, status,
upload_ms, due_left_ms, tcp_rtt_ms, tcp_retrans_total, tcp_lost`.

**The panel's line.** `media status` (and so `GET /stream/status`)
prints the panel itself, and every allocation that failed (counted by
IDF's failed-allocation hook, internal RAM or PSRAM, with the last one's
size, caps and caller):

    panel: up 3605 s; internal RAM 27071 B free (least 1024, largest 12800); PSRAM 6123 KB free; RSSI -61
           allocations failed: 0 internal, 0 PSRAM

(illustrative).

**`tools/whm_watch.py`.** The watcher, now in the repo: every second it
reads every panel's `GET /stream/status` (the token from `WHM_TOKEN`, never
on the command line) and prints a line – each panel's frames drawn against
what the panels were sent a lead earlier, and flags: `CUT` (frames lost,
with why), `OFF`, `RAM` (internal RAM under 8 KB), `ALLOC-FAILED`,
`RE-ANCHORED`. A panel that does not answer in time is said as such and
does not hold the others' line. At the end (Ctrl-C, or `--duration`) a
summary per panel: sent, drew, lost and why, seconds cut, the sound
(concealed, late, refused, dry, re-arms), decode and upload worst, the
answers' times, internal RAM least, RSSI, failed allocations, and the
re-anchors with why. `--csv`, `--summary` and `--json` write files (before
anything is printed, so a closed pipe loses nothing).

    export WHM_TOKEN=<the token>
    python3 tools/whm_watch.py --hosts 192.168.1.20,192.168.1.21,192.168.1.22 \
      --names One,Two,Three --csv watch.csv | tee -i watch.txt

### The cushion and the holds (0.76.0-rc10)

The owner, on rc9's probe: "implement rc10 and fix our bugs. we would like
to maximize performance and quality both". What the probe showed
(`whm-probe-rc9-003556`, three panels on rc9, 20 fps, 20 s clips with a
tone):

- rc9's design held: internal RAM 42–43 KB at its least on every panel
  through every cast (rc8: 1 KB), no allocation failed, nothing re-anchored,
  no sound restarted. The motion clip: 400 of 400 frames on every panel.
- The other eight runs: 34–153 of 400 frames a panel; the rest passed
  their due waiting. Every ~1.5 s every panel's replies were held 1.0–1.5 s
  (now and then 2–5 s): requests to all three panels went together and the
  replies came back within 20 ms of each other. The computer's TCP round
  trip stayed 10–20 ms (each panel acknowledged at once), the panels timed
  their uploads at 100 ms at worst (since boot), and `whm_watch.py` – another program –
  was held at the same moments, before any cast too. A hold common to
  everything between the computer and the panels: its Wi-Fi or the access
  point, not the cast. Not found yet; the rc10 probe pings beside every
  run to say whether the network itself holds.
- rc9's 800 ms lead lost every frame behind a hold, and the adaptive
  quality took each hold – and every frame queued behind it – for a slow
  link: 35 in every run but one, 98–150 frames a panel coded again
  smaller.

rc10 cannot remove a hold it does not cause; it rides it out, and keeps
the picture's quality through it.

**The cushion.** A panel's `GET /stream/clock` also says its ring and the
furthest ahead a due may be:

    tsf 1234567890123
    slots 34
    ahead 1500

whmcast sends a file's frames as far ahead as the ring holds at the fps:
a frame keeps a slot from its arrival until the next is shown, so a lead
L at f fps fills L × f of them, and 4 are kept spare (the frame shown, the
next, a late one, a partial); no due past the ahead limit less 200 ms; at
most 1300 ms. That is 1300 ms at 10–20 fps, 1200 at 25, 1000 at 30. The
sound goes its own 1300 ms ahead (its slots reach 1.5 s). The page
through `--serve`: 1000 ms (the ring at its 30 fps) – a film rides out a
1 s hold; a camera or screen share feels it: `--lead 600`. A panel that
does not say its ring (rc9) is taken as rc9's (34 slots, 1500 ms), and
whmcast says which:

    whmcast: the cast goes stamped: whmcast keeps the clock (...; lead 1300 ms, the sound's
    1300 - the panels' ring 34 frames, 1500 ms ahead, quality adapting per panel 35..90) ...

On the tools test, every panel held 1 s at once, twice, at 10 fps: rc10
takes all 30 frames on every panel; rc9 26 of 30.

**A hold is not a slow link.** An upload over 300 ms and over 6 × the
panel's usual (the median of its last 32) is a hold: it moves nothing –
not the quality, the cap or the average – and neither do the frames that
waited behind it (coded before it ended). A link that is always slow
becomes the usual and is adapted to as before. The figures count the
holds: `quality 90..90 (mean 90), 2 held replies ridden out`.

**The byte cap from the link.** rc9 divided a frame's bytes by its whole
upload, latency and all: a 1.6 KB strip in 21 ms read as a slow link,
and small frames that would have gone in time were coded again smaller.
rc10 fits the uploads that were not held: upload ms = latency + bytes ÷
bandwidth (on rc9's bench ~15–20 ms, then ~4 ms a KB), and the cap is what
goes in 80% of a frame's interval after the latency (at 20 fps, 15 ms +
4 ms a KB: 6.25 KB). While the sizes vary too little to fit (under 15%),
there is no cap: the late and slow signals decide.

**The page's anchor from its frames.** Found testing the cushion: `--serve`
anchored the page's timeline on whichever came first, a frame or a sound
bundle. A bundle comes when its tenth packet is captured and coded – its
pts (its first packet's) ~200 ms and more old – so an anchor it set put
every frame ~220 ms further ahead than the lead (the page test: 1224 ms of
1000; at 30 fps 37 frames of the ring's 34 slots; on rc9 859 ms of 600),
under the 300 ms that re-anchors, slewing back at 0.5 ms a second. Now an
anchor the sound sets is provisional, and the first frame sets it again
when it is over 30 ms off (the sound's line moves once, at the start).

### The stream (0.76.0-rc11)

The owner, on rc10's probe: "why are the panels stalling. can we fix the
stall mechanism itself?" – "Root cause our panel stalls and fix it. Fix any
other video performance issues or rendering bugs."

**The stall, hold by hold.** rc10's probe (`whm-probe-rc10-023729`) logged
every request. Read one at a time, the holds are not the network holding
everything: the panel took each frame on time – its reply says how much of
the due was left – and the *reply* came 1.0–1.5 s later. Every hold ends on
that panel's own 500 ms grid, its frames' connection and its sound's
released in the same instant, about 1.45 s after it began, and each panel
has its own grid. That is lwIP's retransmission timer: it counts a round
trip in slow ticks of 500 ms, on a LAN every round trip is 0 ticks, so its
estimate never leaves the start value of 3 ticks – what a panel sent and
the air lost, it sent again 1.0–1.5 s later. whmcast's own retransmission
count stayed at 0–3 through those casts: the loss was one way. Of a panel's
packets to the computer 1–2% were lost in a good run and 10–25% in a bad
one (the pings say the same); the other way 0–3%. And whmcast waited for
every reply before it sent the next frame: a few frames, a lost reply,
1.45 s, again. A cast of 400 frames drew 38. No lead covers holds that come
back to back – the ring reaches 1.5 s ahead.

Why the panels' packets are lost is not known yet (below, "The air"). The
cast no longer depends on it.

**One upload a panel.** `POST /stream/push?via=<the lane's name>` (the
token) takes a cast's frames and sound as one long upload, record after
record, and answers nothing a frame waits for. Its `Content-Length` is as
long as the cast may be (whmcast: 1 GiB, then a new stream). A record is a
32-byte header, little-endian, and its payload:

    0  'W' 'P'    2  kind: 1 frame, 2 sound, 0 nothing, 255 the end
    3  0          4  u32 payload bytes      8  i64 due (the TSF, us)
    a frame:  16 u32 seq   20 u32 pts (ms)   24 u16 w   26 u16 h
              28 u16 x (the strip's first column; 0xFFFF: the whole frame)
              30 u8 1 JPEG / 0 RLE           31 0
    a sound:  16 u32 sid   20 u16 skip   22 u16 packets
              24 i64 the first sample's index
    the end:  its due is the TSF at which the cast is over (0: not said)

– what `POST /stream/frame` and `/stream/audio` take with `due`, `via` and
`seq` (the sender keeps the clock, rc9), by the same checks, into the same
lane. The reply starts once the first record's first byte is there and
does not end while the stream is open:

    whm-push 1 One strip 0
    s 4711 f 120 0 0 0 0 0 l 4 1262 1281 a 40 0 0 t 1234567890123
    ...
    end the end

`s`: the last frame's seq; `f`: frames taken, had already, late, ring
full, bad, other (since the stream opened); `l`: the frames since the line
before, the least due left among them (ms; a late frame's is negative),
its mean; `a`: bundles taken, late, refused; `t`: the TSF. A line goes
every 200 ms that something came, and only if the socket takes it at once
– a line the air loses holds up no frame, and the counts are since the
start, so the next line has them. `x <why>` says the lane refuses this
sender (at most once a second); `end <why>` as it closes. What flows back
besides is TCP's own acknowledgements, and those are cumulative: a lost
one is covered by the next. A lost packet of the upload is the computer's
to send again – Linux does within tens of ms, inside the lead.

On the panel the stream runs on a task of its own (made at the first
stream and kept; its stack is PSRAM's), reading the socket itself: the
server's one task stays free for the status, the clock and every other
request, and the server's own read is not used (it posts an event to the
system's loop for every call, and warns on every timeout – this read times
out by design, every 100 ms the sender is quiet). One stream a panel: the
same client opening another ends the one before; another client is refused
while a cast is on, as ever. A refused stream is answered and closed – its
body is never read away, as a refused upload's is (a stream's sender does
not stop to listen). `GET /stream/clock` says `push 1`.

**whmcast.** To a fleet whose panels all say `push 1`, each panel's sender
opens one upload and writes its frames and sound into it in the order they
come:

    whmcast: the cast goes stamped: whmcast keeps the clock (...; lead 1300 ms, the sound's
    1300 - the panels' ring 34 frames, 1500 ms ahead, quality adapting per panel 35..90) and
    streams (one upload a panel, no reply waited for) to One, Two, Three ...
    whmcast:   One: streamed - 500 records in 1 stream; a frame waited 1 ms to go (p95 2,
    worst 9), due left as the panel took them 1297 ms (its lines' least 1262), the way there
    3 ms at most; quality 90..90 (mean 90); TCP: 0 retransmitted, round trip 0 ms (p95 0)

- **What waits, waits in whmcast - and goes while its due can be met.**
  No record is begun while more than 4 KB is unsent in the socket (a
  panel's window is 11.5 KB: under 16 KB is ever on its way). It waits
  there, in order, until the socket takes it or its due passes - less only
  the connection's own round trip, 0.1 s at most. The mark is whmcast's
  own (it asks the kernel what is unsent); the socket's send buffer is
  made large and is never what a record waits on.
- **Nothing is dropped on a guess** (after rc11; the owner's rc11 probe).
  rc11 dropped a record that "would not be there by its due" - by the
  kernel's figures (the bytes out at the rate they had been leaving) and
  by the way there the panel's lines showed. On the owner's network both
  said "never" for as long as a stall lasted and a second after it: of
  One's 148 frames dropped in a 400-frame cast none had run out of time,
  104 were dropped within 0.4 s of being queued. The lead is there to ride
  a stall out; what does arrive late the panel drops, as it always has.
  The way there is still measured and said (whmcast's line), not acted on.
- **A stall is not a slow link, however often it comes.** A stall (a
  packet the air lost, a radio away) acknowledges nothing for its length
  and then everything. Nothing acknowledged for 300 ms while bytes are out
  is a stall - the connection's, found at every look at the socket,
  counted once ("long waits ridden out") - and the frames coded before it
  ended move nothing: not the quality, not what the panel's lines say of
  them.
- **A hiccup is not a slow link either.** A slow link is one whose queue
  never empties: the quality goes down 10 when, over the last second
  (eight frames at least), even the frame that waited least waited over
  90% of the frame interval - or a frame's due passed here, or the panel
  took one with under 40% of the lead left, or found one late; up 3 after
  a second in which half the frames went at once and none was lost. rc11
  took every wait over 90% of the interval (45 ms at 20 fps) for a slow
  link: on a link with round trips of 100-500 ms the quality went to 35
  within a second and stayed.
- **A refusal.** A panel that has no stream (404) gets a request a frame;
  400, 401 and 409 end the cast as a refused request does; 503 is tried
  again, and after eight in a row (2 s and more) that panel gets requests.
- **A write that moves nothing for 1 s**: the connection is dropped and a
  new one opened; the panel ends the old stream as the new one arrives.
- **The end.** The stream's last record says when the cast is over: a
  frame after the last one's due (below).
- **The first frame.** The cast's anchor is set as its first frame
  arrives, not before the source was opened – ffmpeg's start-up made the
  first frame "more than a frame behind", skipped, every cast.
- `--transport request` is rc10's way (a request a frame) on an rc11
  fleet; a fleet with a panel before rc11 goes that way by itself, and
  whmcast says why.

The stall, reproduced (`tools/vfleet/vfleet.py cast`, the last two checks):
every virtual panel loses 15% of its TCP packets to the computer and
resends no sooner than 1.5 s (no tail-loss probe, no RACK – lwIP has
neither). The same clip, 15 fps, 120 frames: a request a frame draws 58–81
a panel; the stream 119–120. At 30% loss: 400 of 400.

**The panel's own resends.** For whatever a panel still sends and the air
loses – an ssh line, a file's last piece, a status – lwIP's timer runs
every 100 ms (it was 250) and its first timeout is 400 ms (1500): 2 ticks
of 200 ms, 0.2–0.4 s on a new connection. A long-lived one resends later:
a round trip of 20–40 ms crosses a tick boundary now and then, each such
sample raises the estimate, and it settles at 3–5 ticks – 1.0 s at most
(rc10, by the same count of its 500 ms ticks: 2.5 s). That is the
connection a request a frame keeps open (`--transport request`, a panel
before rc11), and ssh. `tools/gates/lwip_rto_model.py` runs the estimator
on the build's values, both ways. Two things the shorter timer brings: a
panel's own connection attempt (an OTA pull, a file from a peer) gives up
after about 5 s, not 18 (ESP-IDF's lwIP does not back off a SYN); and a
client that stops reading what a panel sends it is dropped after about
3 minutes, not 7.5.

**The end on the show clock.** The owner: "the panels start and stop
showing our pattern at slightly different times". A panel starts on its
first frame's due – one instant on every panel that has it by then; a held
reply cost a panel its first second. It went back to its pattern 3 s after
its last frame *arrived*, on its own uptime. Now the lane is fresh until
3 s after its last frame's *due* – one instant on every panel that took
it – and a sender that knows its cast is over says when: the stream's last
record, a frame after the last due, and every panel goes back at that TSF
(on the virtual fleet: the three consoles in the same millisecond). Both
are the cast's: gone when the lane changes hands, and an end is dropped by
the first frame that completes after it (a new cast).

**Decoded ahead of its line.** Until rc11 a live frame was decoded when
its line came: the panel waited for the line, decoded (a strip 8–18 ms, a
whole frame up to 52 on the bench), drew and flipped – each panel that
long after the line, by its own strip's decode, and the picture that long
behind the sound. The walker and the fire have long been drawn ahead and
flipped *at* the line. Now, after each flip, the next frame the draw will
take – the earliest due after the one on show – is decoded into a buffer
of its own, if it will be done before that frame's draw begins (a third
more than the last decode, and 1.5 ms); the draw that picks that frame
copies it; and the video is drawn 8 ms ahead of its line and flipped at
it. A frame that could not be decoded ahead (60 fps; a decode longer than
the gap) is decoded on its line as before, begun 8 ms sooner.

Three things keep that no worse than rc10 where the time is short (the
first full gate run, and the review of 2026-12-01, F2):

- *The line's second look.* The draw runs 8 ms before its line; a frame
  that completes in those 8 ms (a fan-out's last fragment, a record after
  a stall) would be passed over – rc10 looked *at* the line. When the first
  look finds no frame for the line, the display task waits for the line
  and looks once more; such a frame is decoded on its line. (The video
  harness's bench-air: a 49 KB RLE frame's last fragment reaches Three
  0–8 ms before its line – Three drew 0 of 22 without the second look.)
- *The video's own frame wait.* The walker's wait skips a line whose lead
  has begun: its frame is 8 ms of drawing made for that line. The video's
  takes the first line after now – woken the lead before it, or at once.
  A decode ahead that ran into the next line's lead (a frame far slower
  than the one before it: a cut) would otherwise skip the very line its
  frame is due on: 30 fps at decodes of 6 and 20 ms in turn showed every
  other frame.
- *A line late, once.* A frame whose decode ahead ran past its line itself
  is shown on the next line if no frame is due there – rc10 would have
  flipped it a whole decode late.

`media status` counts all of it:

           lines: 2778 decoded ahead of their line, 1 on it (1 of those came in the
           last 8 ms before it); 0 a line late (their decode ahead ran past it)

**The air.** What a panel's own transmissions did was nowhere on the
panel. The Wi-Fi driver reports the frames it is done with – sent (the
access point acknowledged it) or failed (its retries ran out) – and rc11
counts them: `wifi air`, and the `air:` line of `media status` and `GET
/stream/status`. (The hook is the driver's private one,
`esp_wifi_set_tx_done_cb`; read from the library's code it is called for
frames with one flag set, and which frames those are is not documented –
the review of 2026-12-01, F8. The probe holds the count against a known
number: a panel that answered N pings must have counted N transmissions
at least.)

      air: tx 48211 sent, 37 failed; ampdu tx on rx on; bluetooth off; rssi -50; 20 MHz (ch 11), 0 channel changes, 0 beacon timeouts

(The width, the channel and the two counts are rc12's - below.)

`wifi ampdu tx|rx on|off` (saved, from the next boot) turns the
aggregation off for a test; `wifi stats` prints the driver's own counters
(its buffers' failed allocations, its queues' retries and age-outs) to the
console. The Wi-Fi buffers are back to Espressif's rule – no fewer static
receive buffers than the block-ack window: 6 (they were 4, cut in the RAM audit of
September); the dynamic ones and the transmit cache 32 (16). `ble` says `OFF`
first when Bluetooth was never started – the owner's fleet since
0.74.2-rc4; its "idle | window closed" read as a radio on and quiet.
`tools/whm_watch.py` reads the new lines (`TX-FAILED n` beside a second;
the totals in its summary and JSON).

### Twenty megahertz; the volume; a quiet panel (0.76.0-rc12)

**Twenty megahertz.** rc11's probes left one thing open: moments of
0.3-2.5 s, two or three a minute, in which every panel's downlink stopped
at the same instant and came back at once - the panels alive and sending
throughout (their stream lines reached the sender inside the holds; 3 of
58,663 and 0 of 65,745 of their own transmissions failed), the releases
shared between panels and on the gateway's beacon beat (102.4 ms). The
gateway holds what it has for them; why is not measured. The leading
suspect is the channel's width: an ESP32-S3 station takes a 40 MHz
channel when the access point offers one (Espressif's default), the
owner's gateway offered it on 2.4 GHz (channel 11, and 7 below it), and a
40 MHz transmission waits for both halves to be idle on a band where the
neighbours sit on 6. A panel needs about 1 Mbit/s of the 72 that 20 MHz
carries.

So from rc12 a panel asks for 20 MHz - as a station, and for its own
network as an access point - whatever is offered
(`esp_wifi_set_bandwidth`, before the Wi-Fi starts). The `air:` line says
the width in use (the driver's word: no second channel is 20 MHz), the
channel, and two counts since boot that went by unsaid until now: the
access point moving or changing its width (`WIFI_EVENT_HOME_CHANNEL_
CHANGE`) and the driver's beacon timeout. Each is logged when it
happens, and `tools/whm_watch.py` marks the second (`CHANNEL-CHANGED`,
`BEACON-TIMEOUT n`). `wifi width 40` (saved, from the next boot) takes 40
MHz again where it is offered - for a test; `wifi width 20` is the
default.

Not verified here: that the pin holds on the owner's gateway (the virtual
fleet has no radio - its driver stub says what was asked), and that the
holds go with it. The `air:` line on the panels is the first check; the
probe's quiet moments are the second.

**The volume is the cast's.** Until rc12 the page's volume slider set
only what played at the computer; the panels got the sound as it was.
Now one gain sits before the tap that feeds the Opus encoder and before
the delay that plays it here: the slider sets both. Its law is the
slider's square (50 is a gain of 0.25, -12 dB: about half as loud); it
starts at 100, the sound as it is. `whmcast.py --file ... --volume 50`
does the same to a file's sound before ffmpeg encodes it.

**The panels' own speaker level is the ceiling.** Each panel has a saved
speaker level (`mp3 vol <0-100>`; `mp3 fleet vol` for all), which a
cast's sound plays at. The page shows it - `panel speakers: max 70` - with
a number field and a Set button: a setting, typed and set once, not a
slider; the volume slider works under it. `GET /stream/volume` (the
token) answers `vol <n>`, what the panel the page talks to has saved;
`POST /stream/volume?v=<0-100>` (the token, no body) sends the signed
fleet line `mp3 vol <n>`: every panel takes it at one deadline and saves
it, and the answer is `vol <n> fleet` - or `vol <n> here` when that
panel's sync is off and it set itself alone. whmcast `--serve` passes
both on with its token, from its own page only. The sixteenth handler
(one for both methods); the server is full.

**The page knows when the panels stop.** Through `whmcast --serve` the
page's green line is whmcast's answer, given at once - never a panel's.
The owner's Wi-Fi went mid-cast and the page stayed green ("the browser
is happy but no frames are displayed"). Now whmcast keeps, for every
panel, when a frame last went to it and when it last said it took one
(the stream's counts, or a request's 200 - the panel's own word, not
what was written to a socket). A panel that has taken none for 3 s while
frames went to it - longer than the longest hold the owner's network
showed - is named in every answer (`; NO FRAMES TAKEN by Two for 4 s`),
and the page says so in red (`NOT SHOWING: no frames taken by ...`, the
pill `panels quiet`) until it takes frames again. whmcast's terminal
says it too, once when it starts and once when it ends, and a file's
cast marks the panel in its five-second line. whmcast keeps sending
throughout.

### A film's clock after a seek (0.76.0-rc13)

A film whose sound the browser cannot decode plays as whmcast's remux
(above, rc5): a Matroska stream from the time asked for, the file's own
timestamps in it. The owner could not scrub one: "It seeks but the
playhead still thinks it's starting from the beginning." Reproduced in
Chromium 158 with an H.264 film in an MP4, sought to 0:30: the stream's
data was buffered from 30 s and the browser's clock ran from 0 - the
first frame of the new place shown, frozen, the playhead counting from
0:00 towards it. The same film from a Matroska file did not do it, nor
did a VP9 film from an MP4. The difference found: the remux of a
Matroska source had a length in its header and the MP4's had none (a
stream written to a pipe has a Duration only if ffmpeg's muxer knows one
up front, and it takes one only from a stream's `DURATION` tag - which
Matroska files carry and MP4s do not). What inside Chrome decides is not
established. Two cures, each enough alone here:

- whmcast's remux says the film's length (a `DURATION` tag on the sound's
  stream, from the probe): the browser starts its clock at the stream's
  first time.
- The page puts the clock right itself: with the clock over a second
  before the first buffered time of a remux, it sets it there (at the
  first data and from the status tick, three times a load at most) - for
  an older whmcast, and for a stream that shows the same for a reason not
  met yet.

Not tried: HEVC (this Chromium decodes none in software), and Firefox.

### The stereo across the panels; a film still downloading (0.76.0-rc14)

**The stereo across the panels.** Every panel has one speaker, and until
rc14 every panel played the same thing: the two channels mixed. The
owner: "Let's do a smart stereo mix across the soundbar ... anchor a
virtual center for the stereo imaging and do a smart mixdown in the
center, and then give me stereo separation across however many panels we
have" - optional: "without it, the panels keep the current stereo
mixdown mono across the fleet".

A panel's place in the strip, left to right, is p in -1..+1 - evenly
spaced, by its strip's rank among the strips the panels show (`wander
<i> <n>`). It plays

    out = (1 - p)/2 * L + (1 + p)/2 * R

- the middle, (L+R)/2, which is what every panel plays without this, and
p times the side, (R-L)/2. The middle panel plays exactly today's mix;
the left end the left channel alone, the right end the right alone;
between them the blend is linear. What is panned to the centre - a voice
- is as loud on every panel as it is today, so the centre stays where it
was; what is panned to a side leans to that side. Two panels are L and
R; three L, both, R; four 100, 67, 33 and 0% of the left; one stays
mono. The two gains sum to 1: nothing clips that did not clip in L or R.

The mix is the sender's, as each panel's 64 columns are: each panel is
sent its own stream, coded as ONE channel (96 kbit/s). The panels' sound
code is rc13's - their packet check takes a one-channel stream as it
takes a two-channel one, and their decoder was already asked for one
channel. Every stream runs on the one sample clock: the same stream id,
the same first sample and count in each bundle, the same pre-skip (312).
The virtual fleet's panels - the firmware's own sound code - take and
play such streams as they play the two-channel one. Whether one is
cheaper for a panel to decode than the two-channel one mixed down
(`decode` in `media sound`) is not measured.

- `whmcast.py --file ... --spread`: a coder a panel (ffmpeg's `pan`
  after the usual downmix to stereo), each panel's bundles its own.
- The page: the box `stereo across the panels` in the sound row (off
  unless ticked; kept with the page's other settings). The cast worker
  runs a coder a strip and sends a bundle a strip (`POST /stream/audio
  ...&x=<strip>`); `GET /stream/lane` names the strips to mix for
  (`spread`).
- Only where whmcast stamps (every panel on rc9 or later) and every
  panel shows a strip; else every panel gets the mono mix as before, and
  whmcast - or the page, in the sound's line - says so. A page served by
  a panel itself (no whmcast) cannot: that panel sends one stream on to
  the rest.
- What plays at the computer (`here, in step with them`) stays two
  channels.

Not judged here: how it sounds. Three panels span about half a metre;
across a room the separation is small. A width beyond L and R at the
ends (some of the opposite channel taken away) is not built.

**The music too (0.76.0-rc15).** The owner: "Can we make it so our stereo
implementation is an option for the fleet mp3 playback as well" - and of
what off is: "make off a proper mix of both channels". The music a panel
decodes itself (`mp3 play`, a show - `mp3 fleet play` - or a DJ's set)
has no sender to mix for it, so each panel mixes its own
(`main/whm_spread.h`): the same law, its place taken from its own strip
setting (`wander <i> <n>`: index i of n), in Q15 gains that sum to 1.0
exactly.

- OFF (the default): half of each channel, on every panel. Until rc15
  the music went to the codec as it was decoded - the left in one slot,
  the right in the other - and the codec (ES8311) is a one-channel DAC
  that plays one of the two slots: the other channel of every track was
  not heard. (Which slot: the left, by the register default its driver
  leaves - read, not measured on a panel.) Now both slots carry the mix.
- ON: `mp3 spread on` (saved; `mp3 spread` says this panel's share),
  `mp3 fleet spread on|off` for every panel - the signed fleet line, as
  `mp3 fleet vol`. The left end plays the left channel alone, the right
  end the right, a panel between them its blend; a panel not in a strip,
  both mixed.
- Where: every block the player decodes, after the DJ's tee (a DJ's
  followers get the two channels and mix their own share) and before the
  engine - which counts samples and never looks at them; the show's sync
  is as it was. A one-channel track is the same in both slots before and
  after. The cast's sound does not pass here (mixed since rc8, or spread
  by its sender, rc14).
- It follows `wander` as it stands (read at every block), and the two
  settings are separate: the cast's box on the page, the music's verb.

**A film still downloading.** The owner: "can we improve our file reader
so that we can start playing most filetypes while they are still
downloading? ... its partial right now and we cannot load it". The page
cannot read such a file at all: once a file changes after it was picked,
the browser refuses every read of it (tried in Chromium: a picked file
read, grown by one write, then `NotReadableError`), and a download
changes it all the time - the page's own player and the lending to
whmcast both fail at the first read.

So whmcast reads it: `whmcast.py --serve <port> --media-dir <folder>`
names the one folder it may read films from. The page lists them (`GET
/media/dir`: the folder's and one level under it, the newest first, the
ones being written marked) under the source buttons, and picks one by
its name in that listing (`POST /media/open {"disk": name}`) - never a
path of the page's making; a name not in the listing, a link out of the
folder, a hidden file: 404; another site's page: 403, as for every
`/media/` path. From then on it is a film as a lent one is: probed,
remuxed from a time, its sound converted if the browser cannot decode it
(or copied as it is where it can) - ffmpeg reading it through
`/media/f/<id>` as before, whmcast answering from the disk. The page
always plays the remux (it has no file of its own to play).

What "still downloading" asks of those reads:
- The file's size is said as what it WILL be - a Matroska file says so
  in its first bytes (the Segment's size) - so ffmpeg does not take
  today's end for the film's. A growing file that does not say (an MP4,
  a transport stream) is read as open-ended.
- A read that begins beyond what is there fails at once (416): ffmpeg's
  look for a Matroska file's index at its end, which it then does
  without.
- A read that reaches what is there waits for the download, while the
  file still grows (20 s without a byte is "no longer"): the film plays
  on into what arrives.
- "What is there" is the file's first run of data: of a sparse file (a
  torrent's, its pieces out of order) it reaches to the first hole
  (`SEEK_HOLE`; a filesystem that reports none counts the whole file).
- The page asks how much is there every 2 s (`GET /media/have`), shows
  it beside the time (`downloaded to about 0:42` - by bytes, so about),
  and holds a seek inside it.

Not cured: an MP4 whose index is at its end cannot start before it is
whole (the page says so); a torrent's pieces out of order play to the
first gap and wait there (sequential download in the client avoids it);
a picture codec the browser cannot decode stays undecoded.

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
             the last's time: seals 0.2 ms, sendto 0.8 ms (the slowest 0.3, the slowest ever 4.1), pauses 0.0 ms, the sound's datagrams between 0.2 ms
    sound: playing, One's cast (stream 5f3a09c1); 1 streams, 0 re-arms
           packets: 3010 in, 2996 played, 2 concealed, 0 late, 0 twice, 0 refused; the newest due +296 ms ahead
           decode 2.1 ms a packet (worst 3.9) of its 20; on time +0.02 ms (worst 0.61), +31 ppm, 0 steps
           the DAC: 0 descriptors played unwritten (5 ms each, made up at once); measured at its own instant 2990 times (0 on waking); the pump woke 0.41 ms after it (worst 6.20) - rc5's error; trim +0.0 ms

(The numbers here are illustrative. (rc8) `GET /stream/status`, with
the token, answers the same and the `media sound` line: "The counters
over HTTP".) `frames:` is every panel's own: the
frames it drew by coding, the last one's size, its decode and dither
time (the display task, on its line) and the worst since boot. `ingest:`
and `fan-out:` only on the ingest panel ((rc7) on the direct lane: `ingest:`
on every panel the sender sent to, with its `direct:` line, and no
`fan-out:` while nothing was fanned out). The upload is the body's
arrival; the wait is for the frame before to be out. The fan-out's time
is until its last datagram is handed to the stack (the air takes longer
when the Wi-Fi buffers are full: then it waits, and the waits are
counted); its margin is the due left then – the peers drop a frame whose
last fragment reaches them after it.

(rc4) `the last's time` splits that fan-out: the time sealing its
datagrams; the time sending them – `sendto`, with any waits for a Wi-Fi
buffer (their count is above) – and the slowest single datagram, in this
fan-out and since boot; the pauses between bursts (6 datagrams, then
600 µs); and the sound's datagrams sent between its fragments (see "The
sound"). The rest of its time is the loop itself.

`sound:` (rc4) is every panel's own: `off`, `starting` (a stream heard,
waiting for its first packet's due), `playing`, or `busy` and why (the
player holds the speaker: an mp3, a show, a DJ set – the sound tunes in
when it is free); whose cast and which stream; the streams heard and the
timeline re-arms (a bundle more than 30 ms off the line the marker set:
the lane re-anchored). `packets`: taken; played (decoded from a packet);
concealed (lost or late: libopus's concealment, or silence after 5 in a
row; the wait at a stream's end to know it has ended is not counted);
late (arrived after the player had passed them – concealed then, and not
kept); arrived twice; refused (muted here, or another lane's);
and how far ahead the newest packet was due when it came. `decode`: one
packet's time on the pump (the last and the worst, of the 20 ms it
covers); `on time`: the engine's smoothed error (the sample the DAC plays
against the one due) and its worst from 3 s after the stream started
(settled), the resampler's correction and the physical steps it took.
They are the engine's own view - its error against the markers, the
markers' noise in it: on the host model the worst read 0.5–1.3 ms where
the true error stayed under 1 ms. After a stream they stay at its last
values ("(the last stream's)"). While the sound plays, an `[L]` line in the log prints the same
every 5 s (`mp3 diag off` silences it with Mode A's `[A]`).

(rc6) `the DAC:` the descriptors the DAC played that the pump had not
written in time (5 ms of silence each, every one made up at once – see
"In lockstep"); how many measurements were taken at the DAC's own instant
and how many on waking instead (the DAC's counts not known); how long
after the DAC's instant the pump woke to measure, smoothed and the worst
this stream (rc5 measured on waking: that is what it was off by); the
panel's trim. `media sound` prints the sound in one line, for `fleet
media sound`:

    [Two] media sound -> sound playing: on time +0.01 ms (worst 0.38) +12 ppm 0 steps 0 dry; decode 2.9 (worst 6.1); woke 0.40 (worst 3.10); trim +0.0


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
buffers (8), and the reply goes at once; on rc3's bench its fan-out
still took ~22 ms for 2 fragments to 2 peers (above: the split in
`media status` says where). (rc4) The sender sends the sound's queued
datagrams first on each wake and between a frame's fragments (see "The
sound").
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

### The sound (0.76.0-rc4)

The cast's sound goes beside its frames, on their clock, to every
panel's speaker – and the page plays its own copy in step with them.

**Ingest.** The same ingest panel, token and one casting client as the
frames:

    POST http://<panel>/stream/audio?sid=<stream>&s=<sample>&pts=<us>&n=<packets>&skip=<pre-skip>
    Authorization: Bearer <token>          (or ?t=<token> in the URL)
    body = n × (u16 little-endian length, one Opus packet)

- **The packets**: Opus (RFC 6716), 48 kHz stereo, each exactly 20 ms
  (960 samples) and 1..1275 B; 1..10 a POST (the page and whmcast send
  as many as fill the ingest's two datagrams of 1400 B, whole packets,
  at most 10 – eight at 128 kbps, 160 ms; rc4–rc5 sent five, which made
  a full datagram and one with a single packet). Every packet's framing is checked as libopus parses it
  (`main/whm_la_pkt.c`; `tools/audio/opus_test.c` holds the two to the
  same verdict and length on a million random packets).
- `sid`: the sender's stream, a random 32-bit number each start. `s`:
  the stream's sample index of the first packet's first sample (packet
  j starts at j × 960). `pts`: that sample's capture instant on the
  frames' clock, in µs (the frames' `pts` is ms on the same clock and
  origin). `skip`: the encoder's pre-skip, from its OpusHead (libopus:
  312), 0..2000.

| Reply | Meaning |
|---|---|
| 200 `ok sound 5 packets, due +296 ms; here: playing; sent on` | stamped on the lane's anchor ("One lane, one clock"); this panel's copy taken; the datagrams queued for the others. `here:` this panel's sound (`off`, `starting`, `playing`, or `busy (mp3 playing)` and the like); `NOT SENT ON (the sender's queue is full)` when its 16 datagrams are all still waiting. The page plays its own copy by the `due`. |
| 400 | `sid`, `s`, `pts`, `n` or `skip` missing or out of range; an empty body; or the body is not exactly `n` packets of 20 ms at 48 kHz, each framed as above |
| 401 | no write token, or the wrong one |
| 409 | another client is casting to this panel; another panel is casting to the fleet; or `media stop` muted it here – each until 3 s idle |
| 413 | the body is over 10 × (2 + 1275) B |
| 503 | no TSF here; or `late: this sound is due in +38 ms - under 60 ms`: it would be concealed on every panel (the sender is behind – smaller bundles, or JPEG frames: see "Limits") |

**Type 20 on the wire (layout 1).** UDP :7777, little-endian, packed,
sealed:

| Offset | Size | Field |
|---|---|---|
| 0 | 4 | `"WHML"` |
| 4 | 1 | ver = 2 |
| 5 | 1 | type = 20 |
| 6 | 1 | lver = 1 |
| 7 | 1 | `npk` – packets here, 1..10 |
| 8 | 16 | `from` – the ingest panel's name |
| 24 | 4 | `sid` |
| 28 | 2 | `skip` (0..2000) |
| 30 | 2 | `plen` – the packets' bytes (≤ 1400) |
| 32 | 8 | `idx` – the stream's sample index of the first packet's first sample |
| 40 | 8 | `due` – that sample's TSF; each packet after it 20 ms later |
| 48 | plen | `npk` × (u16 length, packet) |
| 48 + plen | 16 | the Seal (keyed BLAKE2b over bytes 0..48+plen) |

The ingest splits a bundle into datagrams of whole packets, as many as
fit 1400 B (a bundle of five at 128 kbps, ~320 B a packet, is two
datagrams; at 160 kbps, ~400 B, two too), seals each and queues it for
the live sender: 16 datagrams in PSRAM, httpd filling, the sender
emptying – first on each wake, and between a frame's fragments, so a
bundle never waits behind a whole frame (with no sender task httpd
sends at once). A full queue refuses the bundle's rest (counted). The
sender unicasts each datagram to every fresh peer (broadcast when none
is known), as the frames. The receive door is exact: `48 + plen` or
`48 + plen + 16` bytes, `lver` 1, `plen` ≤ 1400, `npk` 1..10, `skip` ≤
2000, `idx` ≥ 0, the seal (strict once keyed: docs/SEAL.md), then every
packet's framing; its own echo is dropped; a refused datagram is
counted and logged once in 10 s ("DROP type-20 ... mixed firmware?").
0.76.0-rc3 and earlier have no type 20 and drop it unread: they show the
frames without the sound.

**Playing it** (every panel, the ingest too: MODE L in
`main/mp3_player.c`). A panel keeps 64 packet slots (1.28 s, PSRAM);
the newest bundle is the **marker** – its first sample's index and due.
A pump task (PSRAM stack; rc6: priority 10, either core – see "In
lockstep" below) decodes each packet with libopus
1.5.2 (fixed point, `components/opus`; (rc8) as one channel, given to both
of the DAC's slots: "The sound decoded as one channel") and writes it through the music
player's sync engine (ENGINE v4: the laws that hold a Mode A show
together, docs/MP3.md). The error is absolute – the sample the DAC is
playing now against the sample due now (what was written, less the
stager and the DMA ring; the encoder's pre-skip counted) – and the
engine holds it with a PI servo that resamples (gains 2× and 4× Mode
A's: the sender's sound card may run 100+ ppm off the TSF besides the
DAC's own), or a physical step (a hold or a drop) when it is far off.
So every panel plays sample n at its due, and the frames drawn at that
instant are the ones the sender captured with it (a frame on the first
60 Hz grid line at or after its due).
- **The start.** The earliest packet still at least 60 ms ahead. A DMA
  ring and one descriptor of silence first, so the instant after the
  last write is the DAC's own; then the silence still owed puts the
  first sample on its due to the sample (or, a packet come too late for
  that, its first samples are dropped). A start timed from the clock
  alone landed 0–5 ms late (the DMA's phase), and the servo took ~20 s
  to take it out (`tools/modea/live_harness.c` found it).
- **A lost or late packet** is concealed (libopus's concealment), never
  waited for; five in a row and it plays silence instead until one
  comes.
- **A re-arm**: a new stream (another `sid` or ingest panel), or a
  bundle more than 30 ms off the marker's line (the lane re-anchored):
  the slots are cleared and it starts again.
- **The end**: no packet for 1.5 s; the speaker is released.
- **Muted** (`media stop` here, or another sender's lane): refused at
  once, and a stream playing from the muted sender stops now, not
  after the 0.3 s it holds.
- **One owner of the speaker.** The sound tunes in only while the
  player is idle – no mp3, show or DJ set (`media status` says `busy`
  and why); the player takes the speaker back before it opens anything,
  and the next bundle tunes the sound in again once it is idle. The
  volume is the music's (`mp3 vol`, live).
- **On time** (`tools/modea/live_harness.c`: MODE L's own code on a
  model DAC with its ring, crystals off the TSF and the network's
  jitter): 21 µs with clean crystals; at most ~0.7 ms with the sender's
  clock 130–150 ppm off; ~2.4 ms under ±4 ms of noise on the markers;
  at most 0.5 ms with 2% of the packets lost.

**In lockstep (0.76.0-rc6).** The owner, on rc5: "the audio is not in
sync between our three panels it is slightly out of sync". How the
panels agree: every panel's clock is the Wi-Fi TSF (the access point's
beacon timer, which every station on it keeps to within microseconds);
the ingest stamps each bundle's due on the lane's line; and each panel
plays sample n at due(n) by its own measurement – there is no leader to
follow, so the panels agree as well as each one measures itself. Two
things in that measurement were wrong in rc4–rc5, and both depend on how
busy a panel is – which is why the panels drifted apart:
- **Measured on waking.** The pump measured where the DAC was at the
  moment it came back from a write, taking the DMA ring as exactly full
  then. A write returns when the DMA frees a buffer, but the pump runs
  only when a core is free of everything above it – the display task's
  JPEG decode (7–15 ms a frame, priority 11), the live sender (10), the
  receiver (8). Measured late, the panel judged itself late and played
  early: on the live harness, a pump woken up to 12 ms late after 15% of
  its writes played 1.35–1.63 ms early; up to 4 ms after 5%, 0.12 ms.
  One, the ingest, is the busiest panel. Now the I2S DMA's end-of-
  descriptor interrupt (`main/audio_test.c`) counts the descriptors it
  finishes and stamps the newest (esp_timer), and the pump counts the
  driver's free buffers (ends − whole descriptors written − dry, from
  the stream's start; what the queue held at the start learned from the
  first write that waited). It measures at the newest end, with the
  buffers still to play then: the sample at the DAC at that instant is
  known exactly, however late the pump woke. On the harness: −21 µs
  (the harness's own half-sample) under both loads. When the counts are
  not known (the stager writing what is not whole, or no end for 100
  ms), it measures as rc5 did.
- **The ring running dry.** A pump kept from the DAC for the whole ring
  (6 × 5 ms) lets the DMA reach a buffer nobody has written: IDF's driver
  drops it from its free queue, the DAC plays it as silence, and
  everything after plays 5 ms late. rc5 counted nothing and won it back
  through the servo – 400 ppm at most, ~12 s for 5 ms – or a step at 8
  ms; on the harness, a pump kept 30–45 ms from the DAC once in 2 s left
  the panel 31–82 ms off at worst (26–33 steps). Now the queue's overflow
  is counted (`on_send_q_ovf`) and every dry descriptor is made up at
  once, physically: the stager's leftover first (written before the gap,
  now late by it), then that many samples of the source. On the harness:
  under 1.1 ms through 66–125 dry descriptors a minute. What is heard: 5
  ms of silence and a 5 ms skip, once, instead of a panel out of step for
  seconds.
- **The pump's place.** Priority 10 on either core (it was 7): above the
  receiver, level with the live sender – the two share core 0 a tick at
  a time, so it never waits out a frame's fan-out – and below the
  display (the owner's floor: render above every app task), so it runs
  on core 1 between frames and takes nothing from the fan-out then.
- **What is left.** The panels' TSF agree to microseconds; the DAC and
  its codec are the same on every panel. What the electronics cannot fix
  is the air: sound takes 2.9 ms a metre, so a listener 1 m nearer one
  panel than another hears them 2.9 ms apart. `media trim <ms>` (−50..50,
  kept) moves one panel's sound later (+) or earlier (−) for where it
  stands: trim the nearer panels by (the furthest panel's distance − this
  one's) × 2.9 ms/m.
- **Seeing it.** `media sound` prints a panel's sound in one line – on
  time, the worst since the stream settled, ppm, steps, dry descriptors,
  the decode, how late the pump woke after the DAC's instant (what rc5's
  measurement was off by), the trim – so `fleet media sound` on One shows
  all three beside each other. `media status` has it too, and the `[L]`
  line every 5 s. Untested on the panels until the owner's bench.

**In the browser** (the page's "here, in step with them"). The page
plays its sound through a delay, so it is heard when the panels play
it: the panels' lead for a captured instant – the reply's arrival, less
half the shortest round trip, plus the reply's `due +X ms`, less the
capture instant; the median of the last 9 replies – less this device's
own output latency as the browser reports it (`outputLatency +
baseLatency`; Bluetooth's is large and browsers know it only roughly),
plus the **earlier / later** slider (−400..+400 ms) for the rest; at
most 2.9 s. With the panels' sound off the page still times its copy,
from the frames' replies. Its volume is its own slider.

**whmcast.** `--file` sends the file's sound unless `--sound off`:
ffmpeg's libopus at `--sound-kbps 128` (or 160), 20 ms packets, as many
a POST as fill two datagrams (rc6; at most 10), each POSTed when its last
sample is due on the cast's clock (as
the page sends them), on a connection of its own; the frames' pts and
the sound's both start at the cast's first frame. A file without sound,
an ffmpeg without libopus, or a panel before rc4 (404): the frames go on
without it, and whmcast says so. A screen cast (no `--file`) has no sound.

**Films whose sound the browser cannot decode** (0.76.0-rc5). A film's
sound is often DTS, AC-3, E-AC-3 or TrueHD; Chrome on Linux decodes none
of them (AC-3 and E-AC-3 only through Windows' and macOS' own decoders,
DTS nowhere). It plays the picture and drops the sound without a word -
on rc4 the page then sent the panels silence, and the bundles were all
"taken". The owner's film (DTS, 6 channels) gave no sound from the panels or the
computer; Chromium here does the same with DTS, AC-3 and E-AC-3 films.
`whmcast.py --serve` now converts it, with ffmpeg on the computer:
- **What it holds.** When the page is served by `--serve` (it asks
  `GET /media/hello`; a panel answers 404) and its sound is on, picking a
  video file first asks whmcast what the file holds: ffprobe, ~0.1 s,
  reading ~6 MB of it. Sound every browser decodes (AAC, MP3, Opus,
  Vorbis, FLAC) is played as it is; a file with no sound is said to have
  none.
- **The file, lent.** The browser never says where a picked file is, and
  nothing is copied: whmcast gives ffmpeg `http://127.0.0.1:<port>/media/f/<id>`,
  a file it can seek, and each read ffmpeg makes is asked of the page
  (`GET /media/need`, a long poll) and answered with that slice of the
  page's File (`POST /media/give`), 2 MB at a time, two in flight - one
  connection of the browser's six to the server for each.
- **The remux.** The page's `<video>` plays `GET /media/play?id=&t=&a=`:
  ffmpeg from time t, the picture copied as it is, the sound track a
  (the file's default) to stereo Opus at 192 kbps (AAC 256 kbps without
  libopus), Matroska, the file's own timestamps (`-copyts`: the page's
  clock reads the film's time). The stereo is the usual downmix in
  floating point - the centre and the surrounds at -3 dB, as a browser
  mixes 5.1 it can decode - then a limiter at -0.5 dBFS for the peaks a
  loud 5.1 mix would clip (a 5.1 tone comes out at the level a browser
  gives it; a test mix with all six channels near full scale clipped
  56,000 samples in 3.5 s without it, none with it; its 5 ms look-ahead
  compensated). Everything after is the page's usual path: the panels
  and this computer get the film's sound.
- **Seeking** restarts the remux at the new time (~0.2 s); the end, with
  loop on, restarts it at 0; Play after the end too. The page says what
  it is doing (the codec, the channels, that whmcast converts it).
- **Only its own page.** `/media/*` takes the same Host and Origin rule as
  the frames: another site's page, or a rebound DNS name, gets 403; a
  file's id is 128 random bits. A file the page stops serving (closed,
  idle 30 s) is closed and its ffmpeg ended; at most four are lent at
  once.
- **Without whmcast** (or without ffmpeg there) the page plays the file as
  it is, and two seconds in, if the browser has decoded no sound from it,
  says so: it has none, or its sound is one the browser cannot decode -
  `whmcast.py --serve` converts those, or cast it with `whmcast.py --file`
  (ffmpeg decodes it there too).

### Clients

- **The panel's page**, `http://<panel>/live` (0.76.0-rc2; the picture
  rc3), in four steps:
  1. **Source.** A video or image file, the screen, or a camera (a choice
     of camera once there are several). A file has play/pause, a seek
     bar and loop.
  2. **Panels.** 1 to 4 panels (64 × 64 to 256 × 64), or any W × H up to
     512 × 64; fps up to 30. (rc3) **Picture**: JPEG with a quality slider
     (50–100, 90 by default), or lossless (RLE; it says what that costs).
     (rc4) **Sound**: on the panels, here (in step with them), Opus 128 or
     160 kbps, the camera's microphone; the earlier/later slider and the
     volume for here. A line says what the sound is doing (bundles taken,
     refused and why, the delay here and this device's output latency).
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
  the page says so and disables those two buttons. (rc4) The sound needs
  one too (the browser's Opus encoder – WebCodecs' AudioEncoder – and an
  AudioWorklet): on the plain http page its controls are off and it says
  so; a browser without an Opus encoder says that. A screen share has
  sound only when the browser shares it (Chrome: a tab's, with "share
  audio" ticked; a window's or the whole screen's only on Windows and
  ChromeOS); a camera's when "the camera's microphone" is ticked first.

  (rc4) **How the page casts.** Everything but the preview runs in a
  worker, off the page's thread (a hidden page's timers run once a
  second; a worker's run on): its own clock paces the frames; each frame
  comes from the track itself where the browser can
  (MediaStreamTrackProcessor: the browser crops and scales the video
  frame to W × H with its high-quality filter before a pixel is read),
  else from the page as an ImageBitmap scaled the same way – 0.1 ms of
  the page's thread where the old canvas grab took 4–24 ms (720p to 4K,
  headless Chromium); the JPEG encoder (its own, ~2 ms a 192 × 64 frame
  there, libjpeg-turbo's bytes) and the POSTs run there too, one frame
  and one bundle of sound in flight, each waiting for its reply. The
  sound: an AudioWorklet taps the source in 20 ms blocks to the worker;
  the browser's own Opus encoder (complexity 10, 20 ms frames) makes the
  packets; the context's clock is paired with the frames' every 250 ms,
  so the sound's pts is on the frames' clock. A frame in flight times
  out after 5 s. The status line gives the frame's time on this
  computer: the grab, the encode, the round trip to the panel.

  The page's source is `main/live_page.html`; `tools/video/live_page_gen.py`
  writes it into `http_svc.c`.
- **`tools/whmcast.py --serve`** fetches that same page from the panel,
  serves it on `http://localhost:<port>/live` and forwards each frame to
  the panel:

      HOST=one.local     # the ingest panel
      PORT=8090
      python3 tools/whmcast.py --host "$HOST" --serve "$PORT"
      # then open http://localhost:8090/live

  It forwards the page's own token if the page sent one, else its own
  (`--token`, `$WHM_TOKEN`, or one fetched over ssh as below). (rc4) It
  forwards `/stream/audio` too – the page's sound needs this secure
  context – and answers without Nagle's stall. (rc7) On a fleet that
  takes direct frames it sends every panel the page's frames and sound
  itself ("The direct lane"): `the page's cast goes direct: ...`, and at
  the next cast what the last one took on each panel. (rc8) And each
  panel only its own strip, the page coding them (`POST /stream/strips`).

- **`tools/whmcast.py`** casts a file (`--file`, decoded by ffmpeg as it
  plays, scaled with lanczos) or the screen (needs `mss` and Pillow),
  paced on the wall clock: a late frame is skipped so `pts` stays true.
  (rc3) Frames go as JPEG, 4:4:4, `--quality 90` by default (Pillow,
  which it then needs), or lossless with `--codec rle`; it prints the KB
  a frame and says when the panel reports its fan-out late. (rc4) A
  file's sound goes too (`--sound on|off`, `--sound-kbps 128|160`; see
  "The sound"); its last line counts the bundles taken and refused. (rc7) It
  sends every panel its frames and sound itself when every panel takes
  them ("The direct lane"; `--relay`: through the ingest), and its last
  line says what each panel took. (rc8) Each panel its own strip
  (`--whole`: every panel the whole frame); what waits for a panel kept
  while its due can be met; each panel's figures at the end; the panel's
  name looked up once ("The strips, and the cast hardened"). It stops on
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
  (rc6) The owner's rc5 bench: 8–10 fps of quality-90 JPEG with the sound
  – the fan-out's pace (rc3: a 9.6 KB frame, 7 fragments to 2 peers, 88–
  93 ms; ~6 ms a datagram with 0 waits for a Wi-Fi buffer, so the radio
  was keeping up and the time is spent before it; the cause unknown).
  `media txbench [n]` (the cast stopped) measures the candidates on the
  panels themselves: n datagrams of each kind to each fresh peer from a
  task where the live sender runs (core 0, priority 10) – 1400 B sealed
  as a frame's fragment and not (the seal's cost), 300 B (the fixed cost
  against the per-byte), 2800 and 5600 B in one sendto (IP-fragmented:
  fewer calls, as many frames on the air), and the peers from two tasks
  at once – and what a 9.6 KB frame would take each way. Type 251, which
  every panel's receiver passes by; with lwIP's reassembly off the
  receivers drop a fragmented datagram's pieces at the IP layer, so the
  sender's cost is what is measured.
  (rc7) On the direct lane no panel sends a datagram of the lane: the air
  carries each frame once per panel, from the access point, and the
  cast's pace is the sender's upload to the panels ("The direct lane").
  (rc8) Each panel is sent only its own strip, and the panels' TCP
  window is 8 segments: their effect on the uploads, and the one-channel
  decode's time on the panels, are for the bench (BENCH-PROTOCOL
  T15.15).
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
- **The sound** (rc4), not measured on the panels: the decode time
  (libopus, fixed point, one core – estimated 1.5–4 ms a 20 ms packet at
  128 kbps; `media status` prints it, and a decode that took longer than
  the packet would break the sound up), and the panels' agreement by ear
  and camera (the host model holds every panel within a fraction of a
  millisecond of its due). Its air: at 128 kbps two datagrams per peer
  every 100 ms (~1.4 KB and ~0.4 KB) – 40 a second to two peers; at rc3's
  measured 5.5–6.6 ms a datagram that would be about a quarter of the
  lane's time (rc6: two full datagrams every 160 ms – 25 a second to two
  peers, ~15% of the lane) (the host model on 5.7 ms: 15 fps of ~3.6 KB JPEG frames
  and the sound, every frame and every packet on every panel; a busier
  picture has less room). The
  page's sound and the RLE frames: an RLE frame's request holds the
  ingest panel's httpd for its fan-out (~0.4 s on the bench's air), and a
  bundle behind it may come under the 60 ms floor and be refused `late`
  (concealed on every panel) – cast JPEG with sound; the page says so.
  The page's local copy is only as close as the browser's own idea of
  its output latency (Bluetooth: tens to a few hundred ms, often
  misreported) – the slider is for the rest.
- **Mixed firmware:** 0.76.0-rc3 sends and takes type-15 layout 4 only;
  rc2 and earlier (layout 3) and rc3 refuse each other's frames ("DROP
  type-15 ... mixed firmware?" once in 10 s). rc4 sends the same layout
  4 (rc3 and rc4 share frames) and adds type 20, which rc3 drops unread:
  an rc3 panel shows the frames silently. 0.74.0 panels parse layout
  3 as their old layout and may draw garbage; 0.74.1 panels take uploads
  without a token and ignore verified announce copies; flash every panel.
- **Late joiners:** a panel that reboots during a `.whm` does not rejoin
  it; nothing about a running file is on the wire.
- **Not built:** GIF/PNG playback on the panel, JPEG in .whm files (they
  stay RLE; JPEG is the live lane's), playlists, a power governor (the
  original P1 plan). Convert with `whmconv.py`.
