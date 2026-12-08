# WHM - Prebuilt Flash Package
version: in the tarball's name, and printed at boot and by `status`
(the build takes it from version.txt - the only place it is written)

Waveshare ESP32-S3-RGB-Matrix (N32R16) + P2.5 64x64 1/32 HUB75E.
ESP-IDF v5.5.2, fullclean, gate-verified (diags=0, whlink PASS).

## Flash it

    bash flash.sh          # the one board on USB; BOOT-hold if sync fails

With PORT unset it flashes the one board on USB (an Espressif one, by its
stable /dev/serial/by-id name, before any other serial device). With
several boards plugged in it flashes NOTHING and lists them - name one:

    PORT=/dev/serial/by-id/usb-Espressif_..._<MAC>-if00 bash flash.sh

(0.74.2-rc7. Until then an unset PORT meant /dev/ttyACM0 - whichever
board that happened to be.)

Writes ONLY: bootloader @0x0, partition-table @0x8000, otadata
@0x10000, app @0x20000. **NVS is never touched: your node's
identity keys, approved pins, WiFi credentials, and settings all
survive every update.** Peers keep trusting this node across
releases.

From 0.74.2-rc8 or older (0.74.2-rc9 approves pins): the first
rc9 boot keeps the pins the panel had as APPROVED and lists them
once - `identity: rc9 keeps the pins this panel had as N pins
approved - review them` - with each fingerprint. Compare each with
`keys` on that panel; `keys forget <name>` (on the anchor) drops
one you do not know. A pin of the panel's own key (rc8 pinned its
own IDENT) is not kept. Until a member runs rc9 it keeps trusting
by TOFU; flash the anchor first, then `fleet ota`.

From 0.74.2-rc9 (rc10): nothing to do. The music screen gains `mp3
span on|off` and `mp3 layout wall` (new settings; a panel taken back
to rc9 with the wall saved draws the full layout). See docs/MP3.md 9a.

From 0.74.2-rc10 (rc11): nothing to do - no new setting, no new key.
`help` now lists every word each verb takes (`help mp3` included);
the info screens no longer read the NTP setting from NVS on every
frame (they asked the settings broker 2 to 9 times a frame).

From 0.74.2-rc11 (rc12): nothing to do - no new setting, no new key.
After a power-up the panel with the higher `sync prio` is the anchor
(the one you ran `sync anchor` on saved 200; the others keep 100), so
`sync anchor` after a fleet power-up is no longer needed. A member
whose prio is above the live anchor's takes over once it holds the
fleet key - 11.1 s at 200, plus up to a second - and the anchor steps
down; so when that panel reboots alone, another holds the anchor until
it is back and keyed. Flash every panel: an rc11 panel never takes
over (it still steps down for a higher claim). Timestamped console
lines are written whole (another task's line can no longer land
between the time and the text).

From 0.74.2-rc12 (rc13): nothing to do - no new setting, no new key.
An anchor that reboots alone no longer splits the fleet: back without
the fleet key (it lives in RAM), it waits for the fleet's keywrap
instead of minting a key of its own - another panel elects meanwhile
(about 15 s after the reboot) and wraps it the key, and it takes the
anchor back 11.1 s later (plus up to a second), on the key the fleet
had. A panel at rc12 or older can still split the fleet so when it
reboots: flash every panel.

From 0.74.2-rc13 (0.75.0-rc1 - the next release is 0.75.0): nothing to
do - no new setting, no new key. An input typed at a panel (its console,
the /walk page, a pad, the watch) takes the next walker step it has not
drawn yet: `walk lat` about 27 ms median, 35 ms to the glass (rc13: 44-57
ms on the bench); a panel that hears it after drawing that step re-runs
from it and draws the right pose at its next frame - on that panel the
walker can skip a step. `fleet walk ...` lines keep their timing. Every
fleet answer is sent twice, 30 ms apart, and printed once (rc13: once -
a lost packet looked like a missing panel); the default event task has
512 B more stack (2,816 B); a display-mode show (the type 33 beacon) draws
each frame from that frame's own time, so two panels draw the same line
the same. Flash every panel: a panel at rc13 still stamps its inputs 1-2
steps on, and answers once.

From 0.75.0-rc1 (0.76.0-rc1): the fire - `pattern fire`, Naomi Most's
fireplace (docs/FIRE.md in the source). New settings, saved, with
defaults: `fire each|one`, `fire span|frame|names on|off`, `fire rotate`,
`fire maxrate` (5 MB/s), `fire demo`, `fire source` (none). Nothing else
changes. The fire needs every panel on 0.76.0: a panel without it ignores
the fire's beacon (type 34) and answers 'unknown pattern'. For the live
fire, run her server with the `/api/torrents` patch
(`fireplace-api-torrents-v2.tar.gz`) on the machine with Transmission,
then on the anchor: `fire source http://<its address>:8673` and `fleet
pattern fire`. With no server: `fleet fire demo`, then `fleet pattern
fire`.

From 0.76.0-rc1 (0.76.0-rc2): casting no longer panics a panel. Every
release from 0.74.1 to 0.76.0-rc1 read the clock inside the live lane's
critical section, and the first casts on three panels panicked two of them
within 20 s. The /live page is rebuilt: pick a source, choose the crop and
zoom over it, then Start and Stop casting. The fire draws the same pixels
for less, 10 ms ahead of its line, and `fire time` says where each frame's
time goes. No setting changes. Flash every panel before casting.

From 0.76.0-rc2 (0.76.0-rc3): casts run at the frame rate asked, and the
other panels keep the feed. The frames go as JPEG (quality 90, 4:4:4, a
few KB each) instead of ~48 KB of RLE, the panels decode them, and the
ingest panel fans them out on a task of its own while the next frame
arrives. The /live page has a picture choice (JPEG with a quality slider,
or lossless) and `whmcast.py` `--quality` and `--codec rle` (it needs
Pillow for JPEG: `pip install pillow`). Video's dark colours are dithered
below the panels' 7-bit step; `media dither off` turns that off (saved).
The type-15 layout is new: rc2 and rc3 panels refuse each other's video
frames, so flash every panel before casting. Nothing else changes.

From 0.76.0-rc15 (0.76.0-rc16): one fleet, one access point. On a
network whose name is served by more than one radio (a mesh, an extender,
a second access point), panels could join different radios - each has its
own clock, so each radio's panels chose their own anchor ("One thinks it
is the anchor, Two and Three follow each other"), and no reboot healed
it. An rc16 panel joins the strongest radio of the name, says which one
it is on (`sync status`: `ap:`), and moves by itself to the radio of the
fleet's best-ranked panel (the highest `sync prio`, as the election
ranks) within about 20 s; a panel that cannot hear that radio stays and
says so. whmcast refuses a file's cast to panels on two clocks and says
which. `tools/whm_split_check.sh` asks every panel and says whether the
fleet is on one key and one clock. No new setting, no new key; the
verified announce is the same size (an rc15 panel says no radio: flash
every panel). A join takes about 2 s longer (it scans every channel).
A fleet that is split when you flash it: One's `fleet ota` does not reach
the panels on the other radio - on each, `ota one.local force` (over ssh:
`ssh two.local ota one.local force`; by One's name, not its address).

From 0.76.0-rc14 (0.76.0-rc15): the music's two channels. MP3s the panels
play themselves (`mp3 play`, `mp3 fleet play`, a DJ's set) now reach the
speaker as a mix of both channels on every panel - until rc15 the two
channels went to a one-channel codec, which plays one of them, so half of
every stereo track was not heard. THIS CHANGES HOW MUSIC SOUNDS on a
flashed panel: what was in the other channel is there now, and what was
only in the one channel is 6 dB lower. And the stereo across the panels
for the music: `mp3 fleet spread on` (saved on every panel; `off` to go
back; `mp3 spread` says a panel's share) - the left end plays the left
channel, the right end the right, the middle both, by each panel's place
in the strip (`wander <i> <n>`). One new setting, off unless asked for
(`mp3_spread`); no new key. Flash every panel.

From 0.76.0-rc13 (0.76.0-rc14): the stereo across the panels; a film
still downloading. Both are the sender's work - on the panels only the
cast page changes. The page's sound row has a new box, `stereo across the
panels` (off unless ticked): each panel then plays its own mix by its
place in the strip - the left end the left channel, the right end the
right, the middle both, which is what every panel plays without it;
`whmcast.py --file ... --spread` does it for a file's cast. It needs
whmcast in the path and panels showing their strips (`wander <i> <n>`).
And `whmcast.py --serve <port> --media-dir <folder>`: the page lists that
folder's films and whmcast reads the one picked from the disk itself - a
film still downloading plays as it arrives (a browser cannot read a file
that is still being written). Flash every panel for the page; take rc14's
whmcast from the source tarball. No setting changes, no new key.

From 0.76.0-rc12 (0.76.0-rc13): a film scrubs. On the cast page a film
whose sound whmcast converts (DTS, AC-3) could not be scrubbed when it was
an MP4 (or a Matroska file without duration tags): after a seek the
picture stood at the new place and the playhead ran from 0:00. rc13's
whmcast writes the film's length into the stream it gives the browser,
and rc13's page puts the browser's clock right if it starts at 0 all the
same. Nothing else changes on the panels: rc12's notes below hold (the
20 MHz channel, the volume, the quiet panel). Flash every panel; take
rc13's whmcast from the source tarball. No setting changes, no new key.
(Straight from rc11 to rc13 is fine: read both notes.)

From 0.76.0-rc11 (0.76.0-rc12): twenty megahertz, the volume, a quiet
panel. A panel asks for a 20 MHz channel - as a station and for its own
network - whatever the access point offers (until rc12 it took 40 MHz
where offered; on a 2.4 GHz gateway set to 40 MHz the fleet's downlink was
held for 0.3-2.5 s at a time). After the flash, `wifi air` on each panel
should end `...; 20 MHz (ch <n>), 0 channel changes, 0 beacon timeouts`;
if it says 40 MHz, tell us (`wifi width 40` asks for that on purpose - a
test; `wifi width 20`, the default; either from the next boot). The cast
page's volume slider now sets the panels' sound as well as the computer's
(it starts at 100, the sound as it is; `whmcast.py --volume` for a file),
and shows the panels' own saved speaker level - `panel speakers: max 70` -
with a field and a Set button (`GET`/`POST /stream/volume`, the write
token; it sets every panel, as `mp3 fleet vol`). Through `whmcast.py
--serve` the page says in red when a panel has taken no frame for 3 s.
Flash every panel; take rc12's whmcast and whm_watch from the source
tarball (the page is the panel's own: an rc11 panel serves rc11's). One
new setting, off unless asked for (`w_bw40`); no new key.

From 0.76.0-rc10 (0.76.0-rc11): the stream. A cast is one long upload a
panel (`POST /stream/push`) with no reply a frame waits for - rc10's stall
was a reply the air lost, sent again only when the panel's TCP timer fired
1.0-1.5 s later, with `whmcast.py` waiting for each. `whmcast.py` streams
when every panel is on rc11 and says so; to a fleet with an older panel it
sends a request a frame, as rc10 (`--transport request` asks for that).
The panels go back to their pattern together when a cast ends; a live
frame is decoded ahead of its line. New on the panels: `wifi air` (this
panel's transmissions sent and failed at the radio), `wifi ampdu tx|rx
on|off` (for a test; from the next boot), `wifi stats`; the `air:` and
`lines:` lines of `media status`; `ble` says OFF first when Bluetooth was
never started. The panel's TCP timer is 100 ms and its first resend after
0.2-0.4 s (1.0-1.5); its Wi-Fi buffers are by Espressif's rule again (two
more static receive buffers - about 3 KB of internal RAM, to be seen in
`status brief`'s heap - the rest in PSRAM). Flash every
panel; take rc11's whmcast and whm_watch from the source tarball. No
setting changes, no new key.

From 0.76.0-rc9 (0.76.0-rc10): the cushion and the holds. `whmcast.py`
sends a file's frames as far ahead as the panels' ring holds - 1300 ms
at 10-20 fps, 1000 at 30 - and the sound 1300 ms ahead; the page through
`--serve` 1000 ms (`--lead 600` for a camera or screen share). A held
reply is no longer taken for a slow link: the quality stays where the
link puts it. New on the panels: `GET /stream/clock` also says the ring
(`slots`, `ahead`); ssh's crypto takes its memory from its PSRAM arena,
not internal RAM (each ssh had taken a panel's internal RAM from 43 KB to
10 KB; on rc8 One's to 1 KB). Flash every panel; take rc10's whmcast from
the source tarball. No setting changes.

From 0.76.0-rc8 (0.76.0-rc9): the sender keeps the clock. `whmcast.py`
(and the page through `--serve`) stamps every frame's due itself on the
panels' shared Wi-Fi clock and sends every panel, One too, its own strip
on its own connection, 800 ms ahead (the page 600): a panel that stalls
loses only its own frames, and nothing restarts the sound. Each panel's
JPEG quality follows its link (`--adapt off` keeps `--quality`).
`tools/whm_watch.py` watches every panel during a cast. New on the
panels: `GET /stream/clock` (the token), the panel's own line in `media
status` (RAM, failed allocations, RSSI) and why the lane re-anchored;
One rides out a stall when it stamps (`--clock ingest`, or the page
served by a panel); ssh's key exchange in software (One's refusals came
from the ESP32 big-number unit). It needs every panel on rc9 and rc9's
whmcast (from the source tarball); with a panel on rc8 One stamps as
before, and whmcast says why. Flash every panel. No setting changes.

From 0.76.0-rc7 (0.76.0-rc8): the cast hardened. `whmcast.py` (and the
page through `--serve`) sends each panel only its own 64 columns, a
third of the bytes; the panels decode the sound as one channel and take
a cast's uploads with a larger TCP window. whmcast keeps a frame for a
slow panel while it can still be on time, looks a panel's name up once
and keeps the address, and at the end says each panel's upload times.
New on the panels: `GET /stream/status` (the token: `media status`
over HTTP), 16 network sockets instead of 10 (a cast, the page, ssh and
the fire at once), and, in `ssh`, the last refused connection and the
memory then. It needs every panel on rc8 and rc8's whmcast (from the source
tarball); with a panel on rc7 every panel gets the whole frame, as
before (`--whole` asks for that). Flash every panel. No setting
changes.

From 0.76.0-rc6 (0.76.0-rc7): the direct lane. `whmcast.py` (and its
`--serve` proxy, for the page) sends every panel its frames and sound
itself; One, the ingest, only stamps when each is due and sends nothing
on. Until now One sent every frame on to the other panels, and that was
the cast's pace (8-10 fps of busy video). It needs every panel on rc7
and rc7's whmcast (from the source tarball); with a panel on an older
release whmcast relays through One as before, and says why. Its last
line says what each panel took. `whmcast.py --relay` relays always. New
on the panels: `GET /stream/peers` (the token). Flash every panel. No
setting changes.

From 0.76.0-rc5 (0.76.0-rc6): the three panels' sound in lockstep. Each
panel measures where its speaker is at the sound hardware's own instant
(it measured when its task got round to it, so a busy panel played a
little early), and when the sound task was kept from the speaker long
enough to leave a gap, the panel catches up at once instead of playing
5 ms late for seconds. New: `media sound` (one line; `fleet media sound`
on One shows all three), `media trim <ms>` (a panel's sound later or
earlier for where it stands - sound takes 2.9 ms a metre; kept; 0 unless
set) and `media txbench` (measures the fan-out, the cast stopped). The
page and `whmcast.py` send the sound in fewer, fuller datagrams (use
rc6's whmcast from the source tarball). Flash every panel. No setting
changes.

From 0.76.0-rc4 (0.76.0-rc5): a film whose sound the browser cannot
decode - DTS, AC-3, E-AC-3 or TrueHD, common in films; Chrome on Linux
decodes none of them and played the picture alone - now plays with its
sound on the panels and the computer when the page is served by
`whmcast.py --serve` (rc5's, from the source tarball; it needs ffmpeg and
ffprobe, which whmcast's --file casts need already). The page says what
it is doing. Seeking such a film restarts the conversion (~0.2 s). The
firmware change is the page itself; flash every panel so each serves the
same page. No setting changes.

From 0.76.0-rc3 (0.76.0-rc4): casts carry sound, and run at the frame
rate asked. The /live page sends its source's sound (a video file's, a
shared tab's, the camera's microphone) to every panel's speaker, in step
with the frames, and plays it in the browser too, delayed to meet the
panels (for Bluetooth, speakers or headphones; a slider takes up what
the browser does not know of its own latency). The page's sound needs a
secure context: run `whmcast.py --serve` and open the localhost page
(the panel's own plain-http page plays the picture only, and says so).
`whmcast.py --file` sends a file's sound too (it needs an ffmpeg with
libopus; `--sound off` to leave it). The replies to each frame no longer
wait for the computer's delayed ACK (rc3 took ~6 fps of 15 for that).
SSH works again (rc3's new tables crowded its handshake out of internal
RAM). `media status` has the sound's lines and where the fan-out's time
goes. rc3 panels show rc4's frames but play no sound: flash every panel.
No setting changes.

## A new panel, or a reborn one

    esptool.py erase_flash     # wipes EVERYTHING incl. identity

A new panel - and one after a factory erase, which mints a NEW
identity - is trusted by no one, and trusts no one: every panel
lists it as PENDING (`keys`), and a reborn one shows `identity:
MISMATCH for <name>! ... REJECTED` on the panels that approved its
old key. On the panel itself: `keys approve <anchor> <fp>`. On the
anchor: `keys forget <name>` (reborn: the old key goes, the fleet
gets a new fleet key) then `keys approve <name> <fp>` - the anchor
tells the fleet and hands the panel its list. Compare each
fingerprint with `keys` on the panel it names. If you didn't erase
and see MISMATCH, treat it as an alarm, not a chore.

## First boot / quick start

    wifi join YourSSID YourPass
    tz PST8PDT,M3.2.0,M11.1.0
    status                    # sync, identity fp, seal, audio, heap

Fleet: nodes elect an anchor automatically (`sync` shows status;
`sync help` for options). Music: `mp3 fleet play <n>`. Media:
`media play <f.whm>` / browser live-cast at `http://<node>/live`.
Diagnostics: 1Hz `[A]` ledger during fleet audio (`mp3 diag off`).

## The bench run (whm_bench.py, 0.74.2-rc9)

    python3 whm_bench.py --help        # needs pyserial; SSH optional

With the anchor on USB, it checks every panel (`fleet status
brief`), the fleet link's door against forged, unsigned, replayed
and unsealed packets sent from your computer, the HTTP token, SSH,
the patterns and screens, the walker, the sounds, the OTA's skip
path and one panel's reboot - and ends with `fleet pattern walker`.
What only you can judge it prints as LOOK / LISTEN (`--ask` asks).
Its logs and report go to a folder it names. rc10: it also sets each
panel's music look (`mp3 span`, `mp3 layout wall`) and puts it back as
found; with `--music`, in a show, every panel must say it draws the one
display across the strip. 0.76.0: section J, the fire - her demo on
every panel; with `--fire-source http://<host>:8673` (or a source One
already has) the live fire: one source, the same snapshots on every
panel, one fire across the strip, rotation, the frame - and each panel's
fire settings put back as found.

Panel power from its own 5V supply, never the logic board's USB.
