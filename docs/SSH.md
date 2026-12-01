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

## PSRAM placement (the watch's law, applied)
- wolfSSL/wolfSSH crypto arena: 128 KiB private multi_heap in PSRAM,
  mutex-guarded, ALL wolf allocation routed via wolfSSL_SetAllocators;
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
