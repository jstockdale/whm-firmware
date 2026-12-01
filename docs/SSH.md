# SSH on the WHM panels (whssh)

Ported whole from the Whitehat Watch's wh-console-ssh r1. Public-key auth
ONLY (passwords refused in the auth callback), one session at a time,
per-device host key minted from the hardware RNG on first boot and stored
in NVS - fail-closed: no shared-key fallback, ever.

## First key (over USB, once per client key)
    ssh addkey ssh-ed25519 AAAAC3Nza...your-pubkey-b64...
Then from your machine (any username):
    ssh whm@<panel-ip>
`ssh keys` lists, `ssh rmkey <n>` removes, `ssh newkey` remints the host
key (reboot applies). With a card mounted, SD is the PRIMARY store
(/sdcard/.ssh/authorized_keys - survives NVS erase, readable
off-device): `ssh addkey sd ssh-ed25519 <b64>`. Card-less panels fall
back to NVS exactly as the watch designed.

## When the keys are read (0.74.2-rc8)
As each client connects - after the connection is accepted, before the
handshake - from the card's authorized_keys, or from NVS when the card
holds no key. So a card that mounts after boot, a key added to or taken
off the card on a computer, or another card put in, counts at the very
next connection. `ssh` (status) reads them as they are now too. At boot
the listener starts before /sdcard mounts; without a key in NVS the log
then says "no authorized_keys yet - none in NVS, no SD
.ssh/authorized_keys readable (the card may not be mounted yet); read
again as each client connects" - not news. NVS is only the fallback:
with a key on the card, `ssh addkey` (to NVS) adds the key and says
"note: the SD card's authorized_keys holds keys, so keys in NVS are not
used - 'ssh addkey sd <type> <base64>' adds to the card".
Until rc8 the keys were read when the listener began waiting for a
client - after a boot, before the card mounted - so the first connection
after every boot was refused, however long after the boot it came, and
the next one got in (the owner's report: "there were keys saved to the
sd card but they didn't load on boot"); a key added to or taken off the
card took effect one connection late. A reload and a lookup now hold
one lock (a console reload could show a handshake a half-loaded set).
tools/sshkeys runs the real wh_ssh.c on the host against every case.

## What you get on connect
The ENTIRE fleet console, verbatim: help, fleet, version, wifi, show,
keys, tz - every esp_console verb. The bridge is per-task stdio: the SSH
session fopencookie()s its own stdout onto the wolfSSH channel and runs
your line through esp_console_run(), so command output flows to you while
the USB REPL (its own task, its own stdout) is completely untouched.
Plus the LOG TEE: ESP_LOG lines stream to the session live (colourised,
CRLF-safe), while USB keeps its full feed - `log debug` works remotely.
Line editing: history, arrows, ^A/^E/^W/^U/^K, ^L - the watch's editor.
`exit` leaves.

## When a connection is refused (0.76.0-rc8)
The owner's One closed every ssh connection during the key exchange
after one session ("Connection closed by ... port 22"), its free internal
RAM 18 KB in the session's MOTD - and nothing on a panel without USB said
why. `ssh` (status) now says the last refusal and the memory at that
instant:

    ssh    : enabled on :22  |  idle  |  2 authorized key(s)
             last refused: handshake failed (-1033) at up 5127 s, 3 in all
             then: internal RAM 17920 B free (largest 9216), PSRAM 5310 KB
             accept() failed 4 times, the last errno 23 (no socket free?)

(Illustrative.) A refusal is `wolfSSH_new failed` or `handshake failed`
with wolfSSH's error; every wolfSSL/wolfSSH allocation is in the PSRAM
arena below, so internal RAM short at that instant means something else
holds it then. `accept()` failing means no socket was free (lwIP's
sockets are shared with the web server and the cast). The log says each
as it happens (`ssh: handshake failed: -1033 - internal RAM ...`).
One cause it can name is in the build: lwIP had 10 sockets, and 6 are
held from boot (the web server's listener and two control sockets, the
fleet's UDP socket, the listeners of ssh and the DJ). The 4 left served
the web server's clients (a cast's frames and sound, the page, a test),
an ssh session, the fire's poll - up to 7 s of every 8 while its server
does not answer - and any fetch; with none free, lwIP closes a connection
as it accepts it, which an ssh client reports as "Connection closed by
... port 22". rc8 has 16 (as many as the TCP connections lwIP allows).
Whether that was the owner's refusal, `accept() failed` above will say.
A session now ends with the client closing first: after `exit-status`,
EOF and CLOSE the panel waits up to 1.5 s for the client's FIN before
sending its own, so `ssh <panel> <line>` no longer ends "Connection to
... closed by remote host".

## The key exchange in software (0.76.0-rc9)
rc8's `ssh` status named the refusals on the owner's One: in its log,
wolfSSL's ESP32 big-number unit failing in its own set-up –
`wolfssl_esp32_mp: failed to calculate mp_mod()`, then `calculate r_inv
failed`, then the handshake's -1033 – three refusals, with 27 KB of
internal RAM free (largest block 12.8 KB) and no `accept()` failing. Two
answered; Three refused with "Permission denied (publickey)" (the client's
key most likely is not on Three: `ssh keys` there lists them, `ssh addkey sd
ssh-ed25519 <base64>` adds it).
Why the unit's set-up fails now and then is not known; rc3 met the same
-1033.

rc9 builds every component with `NO_WOLFSSL_ESP32_CRYPT_RSA_PRI`: wolfSSL's
big-number multiplications, modular multiplications and exponentiations
(RSA and ECC) run in its software math (fastmath, with
`WOLFSSL_SMALL_STACK`: the temporaries on the heap, not on the task's
stack - in rc9 that heap was internal RAM, not the arena: see rc10 below),
as on every other platform. SHA and AES keep the hardware.
The two error strings are no longer in the binary (a gate checks). The
cost is the key exchange's arithmetic in software: an estimate of some
hundreds of ms a handshake, not yet measured on a panel – the virtual
fleet has no ssh, and `whm_probe_rc9.sh` times `ssh -v` on every panel.

`ssh` (status) also says the crypto arena now, and each refusal's line
what it held then:

    ssh    : enabled on :22  |  idle  |  2 authorized key(s)
             last refused: handshake failed (-1033) at up 5127 s, 3 in all
             then: internal RAM 17920 B free (largest 9216), PSRAM 5310 KB
             and the crypto arena 81920 B free (largest 65536)
             crypto arena: 120832 B free (largest 118784), least 64512

(Illustrative.) The arena is 128 KB; `least` is its least free since boot,
so a leak across sessions shows as it falling.

## The crypto arena, really used (0.76.0-rc10)
rc9's probe on the bench: ssh answered on One and Two (the key exchange in
software works), and right after, every panel's internal RAM least-ever
read 10 KB, where it had been 41–43 KB through every cast; the arena line
said `least 130200` – its size, never drawn from. rc8's One had been at 1
KB, and its refusals' `failed to calculate mp_mod()` was the hardware
maths failing an allocation.

The cause: `WOLFSSL_TRACK_MEMORY` (below – the switch that sends wolfSSL's
`XMALLOC` through the allocators at all on FreeRTOS) also makes
`wolfCrypt_Init()`'s first call run `InitMemoryTracker()`, which calls
`wolfSSL_SetAllocators(TrackMalloc, …)`. `wolfSSH_Init()` makes that call,
and `wh_ssh_start()` made it after setting the arena's allocators: the
tracker replaced them, and `TrackMalloc` is `pvPortMalloc` – internal RAM
for small blocks. Every handshake's big numbers and buffers have been in
internal RAM since the port.

rc10: `wolfCrypt_Init()` first (the tracker goes in), then the arena's
allocators, then `wolfSSH_Init()` (its `wolfCrypt_Init()` is a no-op past
the first, by its count). Nothing allocates in between on this build
(`wolfCrypt_Init`'s rest makes mutexes only; the debug options that would
log are off). `wolfSSL_GetAllocators()` confirms they stayed, and `ssh`
says so:

             crypto arena: 120832 B free (largest 118784), least 64512
             wolfSSL allocates there (rc10)

The sshkeys host test models the tracker (a stand-in `wolfCrypt_Init`
whose first call installs other allocators) and fails on rc9's
`wh_ssh.c`.

## PSRAM placement (the watch's law, applied)
- wolfSSL/wolfSSH crypto arena: 128 KiB private multi_heap in PSRAM,
  mutex-guarded, ALL wolf allocation routed via wolfSSL_SetAllocators
  (only from 0.76.0-rc10: before it, wolfCrypt_Init's memory tracker
  replaced them - "The crypto arena, really used");
  fallback chain arena -> general PSRAM -> internal. Condition B
  (WOLFSSL_TRACK_MEMORY) is set GLOBALLY in the top CMakeLists so the
  managed components honor the allocators - without it the arena is
  dead code.
- authorized_keys table, log-tee ring: EXT_RAM_BSS_ATTR (task-only).
- per-session line editor (~4.9 KB): heap_caps SPIRAM, internal fallback.
- host key + 4 KB scratch: INTERNAL (small, boot-touched) - per the law.
- [VERIFY-HW] Condition A (register-mode, non-DMA S3 crypto) is the
  Espressif port's documented behavior; confirm on first on-device
  handshake, and if DMA crypto is ever enabled these buffers must move.

## Licensing
wolfSSL + wolfSSH are GPLv2 (or commercial). Same terms the watch builds
under; noted for THIRD_PARTY.md.
