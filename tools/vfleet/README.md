# The virtual fleet (tools/vfleet, 0.74.2-rc11; rc12, rc13)

The firmware - `main/*.c` exactly as released, `app_main` and all - built
for this computer and run as virtual panels: each panel one process, on a
runtime that plays ESP-IDF and the board. What runs is the release's own
code (the console, the fleet link and its crypto, the HTTP server, the
screens and the walker, the settings, the SD card's media and music code,
OTA's checks); what is played is what sits below it (FreeRTOS, NVS, Wi-Fi,
the HUB75 glass, the SD card, the sensors, the speaker).

    python3 tools/vfleet/smoke.py                 # one panel, checked (a release gate)
    python3 tools/vfleet/vfleet.py build          # the virtual panel (build/vfleet/vpanel)
    sudo python3 tools/vfleet/vfleet.py provision # a new fleet: names, Wi-Fi, the anchor, keys
    sudo python3 tools/vfleet/vfleet.py up        # the fleet, until Ctrl-C (provisions a new one)
    sudo python3 tools/vfleet/vfleet.py bench     # the bench run against it (A-D), coverage
    sudo python3 tools/vfleet/vfleet.py reboot    # (rc13) the anchor reboots alone, its link
                                                  # down 0-12 s after: the fleet WHOLE after?
    sudo python3 tools/vfleet/vfleet.py cast      # (0.76.0-rc7) whmcast casts a clip with its
                                                  # sound, direct then relayed: what each panel took
                                                  # (rc8: first each panel its own strip, then
                                                  # --whole, then relayed; rc9: stamped by
                                                  # whmcast, strips and whole, whm_watch.py
                                                  # beside the first; then --clock ingest,
                                                  # rc8's way; then relayed; rc10: every panel
                                                  # says its ring, whmcast's lead fits it;
                                                  # rc11: streamed, ended together, decoded
                                                  # ahead; then THE STALL, REPRODUCED - every
                                                  # panel loses 15% of its packets back and
                                                  # resends after 1.5 s: a request a frame
                                                  # loses frames, the stream none - and with
                                                  # 3% of the upload lost as well)
    python3 tools/vfleet/vfleet.py cover          # the coverage of the runs so far
    python3 tools/vfleet/vfleet.py reset          # forget the panels

A run's folder (`build/vfleet/runs/<when>-<what>/`) holds every panel's
console (`One.console.log`, with what the runner typed as `>>>` lines) and
stderr, the bench's report and logs (`bench/`), a picture of the strip at
each LOOK (`looks/`) and at the end (`end.png`), and `coverage.txt`.

Needs: gcc with 32-bit support (`sudo apt install gcc-multilib`: the panels
are 32-bit, as the ESP32-S3 - `long` and pointers are 4 bytes), binutils,
ESP-IDF 5.5.2 (its HTTP server, http_parser, cJSON and console are compiled
in as they are), the firmware built once (`idf.py build`: the virtual panel
takes `build/config/sdkconfig.h` - its password values replaced - and
serves `build/whm_bringup.bin` as its running image). The fleet (`up`,
`bench`) also needs `ip` (iproute2) and `unshare`/`nsenter` (util-linux),
and root - or unprivileged user namespaces where the system allows them.
Nothing outside its namespaces changes: the fleet's bridge, links, routes
and `/etc/hosts` live in a namespace of its own and vanish with it.
Everything it writes is under `build/vfleet/`.

## A panel

| Part | On the device | On a virtual panel |
|---|---|---|
| The firmware | `main/*.c` | the same files, compiled with `-m32 -O2 -ffp-contract=off -fno-strict-aliasing` as the release (plus `--coverage`); `display_hal.cpp` and `whlink_glue.c` (the HUB75 and BLE drivers' glue) are the runtime's |
| FreeRTOS | ESP-IDF's SMP kernel, 2 cores, 100 Hz | every task a host thread (`rt/vf_rtos.c`): queues, semaphores, mutexes (a give by a task that does not hold it asserts, as `CONFIG_FREERTOS_CHECK_MUTEX_GIVEN_BY_OWNER`), notifications, event groups, ticks on the panel's crystal; priorities and pinning recorded, not enforced - every task can run at once |
| stdout | newlib's, one per task (IDF gives each task's reent its own; the console's until the task sets another) | the same (`inc/stdio.h`, `rt/vf_rtos.c`): for the firmware's and IDF's sources `stdout` is the running task's, and printf, vprintf, puts, putchar and ESP_LOG write to it - so the display task's deferred console and a fleet line's captured answer take only their own task's output, as on the device (glibc's one `stdout` would take every task's). The build refuses a firmware object that reaches the process's stdout |
| Stacks | the size each task asks for | the host's (512 KB each); `mem tasks` reports the deepest the task's frames went on this computer against what it asked for. Not the device's figure: i386 GCC inlines differently and glibc's printf is not newlib's - the main task's `whm_id_init` is a 2,236 B frame here, 240 B on the ESP32-S3, so `main` always reads 0 B left here (the bench's A15 warns; on the board it had 2,156 B left at rc7, and the method of tools/gates/stackcheck.py puts its worst case at 3,072 B of 4,608 - main_task through app_main, a release gate since rc12). Where both were read, the other tasks went 300-700 B deeper here than on the board at rc7 (whm_ui, whm_repl, whm_tsf, nvs_broker - different workloads: a long bench session there, minutes here) |
| Heap | internal RAM + 16 MB PSRAM | a model (`rt/vf_heap.c`): two pools sized to what the bench's boards print at `app_main` (276 KB internal, 16242 KB PSRAM); every allocation charged where IDF would take it (malloc under 8 KB internal, larger PSRAM, the 64 KB reserve kept), and what runs on the device but not here (Wi-Fi and lwIP, the HUB75 and I2S DMA, mDNS) charged once where it starts; no fragmentation; an overdraft is logged, never refused. `kill -USR1` a panel: who holds what (by call site), and every NVS key's reads and writes |
| NVS | the `nvs` partition | `nvs.txt` in the panel's folder, IDF 5.5's semantics (typed entries - a get as another type is `ESP_ERR_NVS_TYPE_MISMATCH`, a set of another type replaces; 15-character keys; a read-only open of a namespace never written is `NOT_FOUND`; strings and blobs answer their length; 5 pages of 126 entries); every set reaches the file before it returns, as IDF's does. Faults on demand: `VFLEET_NVS_FAIL=whm/ntp_en:1` fails the next read of that key with an error other than "no such key" (as a broker timeout or a flash error would), and says so on stderr |
| Wi-Fi | a station on the home AP | a network namespace per panel: its own 127.0.0.1, `wlan0` on the fleet's bridge (10.77.0.11, .12, .13; the bench computer .2); `esp_wifi` posts IDF's events (start, connected, got IP - and a beacon timeout when the link's carrier goes, `Panel.link(False)` in vfleet.py); broadcasts reach every panel and the bench, the sender too, as on the air. The radio's own tasks (wifi, tiT) and IDLE are not modelled; the runtime's tasks (`vf_...`) are left out of `mem tasks` |
| TSF | the AP's beacon clock | the fleet's one clock: every panel reads the same microsecond (the host's monotonic clock from an epoch the runner chose) |
| The crystal | ~10 ppm off | each panel its own (`PPM` in vfleet.py: +11.5, -7.25, +3.75): its uptime, ticks and esp_timer run that much fast or slow - `tsf` shows the drift |
| The system clock | RTC-seeded, SNTP-disciplined | the panel's own: seeded from its RTC (the host's local time, then whatever `rtc set` and SNTP write - kept in `rtc.txt`), kept across resets (`wall.txt`), set by SNTP from the host's clock; `settimeofday` moves the panel's clock, never the host's |
| The glass | 64x64 HUB75, double-buffered | two buffers swapped at `whm_display_flip` - the next frame is drawn into the one shown before the last, as the GDMA driver's - published to `glass.bin` (RGB888 as the firmware drew it, before the CIE table) at every flip; the walker draws through `set_pixel` (no bit-plane path; tools/hub75 proves the two draw the same) |
| SD card | 32 GB SDHC, FAT | the panel's `sd/` folder, as a 30436 MB card; the firmware's `/sdcard` paths land there and nowhere else (its file calls are renamed to the runtime's at build time: no firmware call reaches the host's files); FAT's own limits (8.3, 4 GB) not modelled |
| Sensors | QMI8658, SHTC3, PCF85063A | flat and still (gravity on Z, the bench unit's gyro bias, a little noise), a 22.5 C 45 % room, an RTC that keeps its time |
| Audio | ES8311 + speaker, ES7210 + mics | the codec API takes samples at the I2S rate, no faster (writes block as DMA would); the mics hear a quiet room |
| Flash, OTA | 32 MB, two app slots | `flash.bin` laid out by `partitions.csv`; the running slot holds the release's image (`GET /fw` serves it); an OTA writes the other slot and is checked as IDF checks it (header, segments, checksum, SHA-256); after the reboot the panel runs this build again and says so |
| USB console | USB-Serial-JTAG | a pty (`build/vfleet/runs/<run>/tty/<name>`) the bench opens (`--port`, `--watch`) as it opens a board's `/dev/ttyACM0`; CR -> LF in, LF -> CRLF out; output dropped when nobody reads; unplugged and plugged again when the panel resets |
| Resets | `esp_restart`, panics, watchdogs | the process ends with a code the runner restarts it on, and the next boot's `esp_reset_reason()` says why (SW, PANIC); a crash prints what IDF's panic handler prints (`Guru Meditation Error`, `abort() was called`, `assert failed`, the backtrace - the host's), then `Rebooting...` |
| Bluetooth | wh-link, the BLE pad | none: the link stays down, as a panel with BLE disabled |
| SSH | wolfSSH on :22 | not yet (slice 3): `ssh` says so |
| Album art | the ROM's JPEG decoder | not yet (slice 2): the placeholder, as for a JPEG that will not decode |
| mDNS | `one.local` on the LAN | answers nothing (`sync discover`: no nodes); the bench finds `one.local` in the fleet's own `/etc/hosts` |

The host's C library hardens what newlib does not: `_FORTIFY_SOURCE` and
the stack protector abort on a buffer overrun the device would let corrupt
memory silently - such an abort is a firmware bug the device has too.

## What it is for

A run on the real fleet takes the panels, an hour and a person; a run here
takes a minute, any number of times, from a fresh flash or a long-lived
NVS, with every byte of every console logged, every panel's glass
snapshotted, coverage counted, and faults on demand. It does not replace
the bench: no radio timing, loss or power save (the LAN is perfect unless
a link is taken down), no HUB75 driver or brownouts, no flash or card
timing, two cores played by however many the host has, priorities not
enforced, heap figures from a model, stack depth measured on this
computer's frames. What it shows about timing is a hint; what it shows
about logic - what a panel says, stores, sends and draws - is the firmware's
own.

Found by it already:

- rc10's info screens asked the NVS broker for the NTP setting on every
  frame (`ntp_en`: 1,093 reads in one smoke run, 14 seconds on the
  screens) - fixed in rc11, where no key is read more than 5 times in the
  same run.
- After a power-up the anchor was whichever panel's election timer ran
  out first, and the timer (3-6 s) was hashed from the name, not the
  `sync prio`: powered up together, Three was the anchor in every run here
  (its name hashed to a 4.6 s wait, One's to 5.8 s), though One was made
  the anchor with `sync anchor` (prio 200). A member never took over a
  live anchor, whatever its prio - only an anchor stepped down for a
  better one (sync.c's comment said a better unit returning takes over;
  no path did). The bench claimed One itself (A03). Found in rc11; fixed
  in rc12: the wait falls 20 ms a step of prio, and a member above the
  anchor's prio, holding the fleet key, takes over after a hold
  (tools/video's elect-prio and prio-* scenarios; the provisioning here
  still runs `sync anchor` on One, as README's 'A new panel' does).
- A timestamped console line was two writes (`whm_lts()`, then the
  line): another task's line could land between them. On One, a member's
  fleet result (the receive task) and One's own `status brief` (the fleet
  task) met once in four bench runs - `[ts] brief: ...` and `[Two] ... `
  without its time - and the bench, reading `^brief:`, failed D27. Both
  tasks write the console's one FILE on the device too. Found in rc11;
  fixed in rc12: the stamp and the line are written holding the stream
  (`whm_ltsf`; `whm_lts_begin`/`_end` for a line in pieces), gated by
  tools/gates/lts_check.py and lts_test.sh.

- (rc12) An anchor that reboots alone can split the fleet into two keys
  and two anchors: back without the key (RAM), it mints before a member's
  keywrap reaches it while a member claims before its wrap reaches them
  (keyed members weigh verified claims alone, since rc9). One split in 11
  reboots of One with its link held down 0-12 s after the restart (6 s);
  rc11 has the same race (no split in 12, two within 0.15 s). Cured in
  rc13 (a panel without the key that hears a keyed fleet waits for its
  keywrap - docs/AUDIT-2026-11-27.md, 'rc13'): on rc13, 17
  reboots of One (its link down 0-12 s after) - the fleet whole every time,
  One the anchor again on the fleet's own key, no key minted.

The provisioning is README's 'A new panel', typed at each console as a
person would: `name`, `tz`, `wifi join`, `sync auto`, `wander <i> 3`; then
`sync anchor` on One - before the keys, so One mints the fleet key - then
`keys` on each, and the approvals: each member approves One, One approves
each member. While a member waits for its keywrap, One drops its first
fleet results (`SEAL: UNSEALED fleet result DROPPED`), as a real fleet
does.

## Status

- Slice 1 (rc11, done): the runtime and the build; one panel from a fresh
  flash, booted and checked (`smoke.py`, a release gate - each of its
  checks shown to fail on a planted fault); the three-panel LAN in
  namespaces, the USB consoles, the provisioning, and the bench's sections
  A-D against it: 106 PASS and the one WARN A15 (above, 'Stacks') in
  three runs of four; the fourth failed D27 on a split console line
  (above). 47 % of main/'s lines run (`vfleet.py cover`: ui.c 52 %,
  sync.c 65 %, console.c 40 %, mp3_player.c 8 % - the music is slice 2).
  On rc12: 106 PASS and the WARN A15 in four runs of four, no FAIL (D27
  among the PASSes), and from each power-up (runs 2-4) One - prio 200 -
  the anchor by election (`promoted to anchor (prio 200)` at 6.5 s of
  uptime), with no `sync anchor` from the bench.
- (rc12, tools) A panel that reset never came back: a restart was started
  from the dying process's own watcher thread, which then ended - and a
  child's parent-death signal (`pdeathsig`, PR_SET_PDEATHSIG) fires when
  the THREAD that started it ends, so each restarted panel was killed
  (SIGKILL) as it booted, again and again (`boot 164 (reset PANIC)` in a
  minute). Each panel now has one watcher for its whole life, which
  restarts it. Found probing an anchor's reboot; no slice-1 run had a
  reset.
- Slice 2: the walker and the media and music sections (a speaker that
  records, the JPEG decoder).
- Slice 3: OTA between panels, SSH, reboots and persistence (section I).
  Begun in rc13: `vfleet.py reboot` - a panel (the anchor by default)
  reboots alone, its link held down N s after the restart; the fleet
  judged WHOLE or SPLIT a minute later (rc13: 17 of 17 whole).
