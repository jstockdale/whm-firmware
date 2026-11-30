# tools/fire – the fire's checks (0.76.0)

`main/fire_core.c` – Naomi Most's fireplace, ported – is pure: no ESP-IDF, no clock, no
network. These tools build it unchanged on this computer and check what it draws.
docs/FIRE.md describes the fire itself; `tools/gates/release_gates.sh` runs all of these
(its 0.76.0 block).

| Tool | What it checks |
|---|---|
| `fire_host.c` | the harness. `render` writes PPM frames of a strip. `seams`: each panel's 64 columns equal the whole strip drawn at once (strips of 1–4, every setting). `same`: two panels holding the same snapshots draw the same pixels, with beacons lost, doubled, late and out of order; a panel that joins late draws the same within 11 s. `memo`: the demo is the same run on or afresh. `parse`: what the poller reads from an answer. `fidelity`: compares with her furnace |
| `golden.c` | (0.76.0-rc2) the picture is rc1's: 0.76.0-rc1's own `fire_core.c` (from git, 46d8c59, its public names prefixed `rc1_`) built beside this one, every frame drawn both ways from the same snapshots - a panel's life, the harness's way, the clock jumping, beacons lost and doubled, a restart, two sources at once, a source silent 21-31 s. Exit 0: not one byte apart. The gate builds it; by hand: below |
| `fidelity.mjs` | runs her own `furnace.js` (in `naomi/`) in node on a recording canvas sized as a panel's furnace, 16,380 cases, for `fire_host fidelity` |
| `fuzz_parse.c` | the JSON reader under AddressSanitizer and UndefinedBehaviorSanitizer: recorded answers and edge cases, mutated, each in a buffer exactly its length, then the source step and a frame |
| `fake_transmission.py` | a stand-in Transmission daemon: the session-id handshake, Basic auth, `torrent-get`, scripted torrents; `/ctl/down`, `/ctl/slow` (a busy daemon), `/ctl/torrents` |
| `test_api_torrents.py` | her server with `/api/torrents` (the pull request offered to her) against the stand-in, and `/api/progress` against her original, word for word |
| `naomi/` | her files, for the tests only (MIT, her `LICENSE`): `furnace.js`, `sources.js`, her server at 758f0c0 and with the pull request – `naomi/README.md` |
| `series/` | three live series from a real Transmission, for `series:<dir>` scenes – `series/README.md` |

Build and run (from the repo root):

    cc -std=gnu11 -O2 -ffp-contract=off -Wall -Wextra -Imain -o /tmp/fire_host \
       tools/fire/fire_host.c main/fire_core.c main/gfx5x7.c -lm
    /tmp/fire_host seams series:tools/fire/series/three 4 0 134 2
    /tmp/fire_host same series:tools/fire/series/three 3 0 134 0.3 -1 each
    node tools/fire/fidelity.mjs | /tmp/fire_host fidelity
    /tmp/fire_host render /tmp/frames demo 3 0 30 24 one   # PPM frames

`-DFIRE_REF` builds the plain path every fast path is checked against (the gates compare
the two frame for frame). The comparison with rc1 (`R` any scratch folder):

    R=/tmp/rc1; mkdir -p $R
    git show 46d8c59:main/fire_core.c > $R/fire_core.c; git show 46d8c59:main/fire_core.h > $R/fire_core.h
    DEFS=$(grep -oE "\bfire_[a-z0-9_]+[[:space:]]*\(" $R/fire_core.h | sed "s/[ (]//g" | sort -u | sed "s/.*/-D&=rc1_&/")
    cc -std=gnu11 -O2 -ffp-contract=off -c -I$R $DEFS -o $R/fire_core_rc1.o $R/fire_core.c
    cc -std=gnu11 -O2 -ffp-contract=off -Imain -o $R/golden tools/fire/golden.c \
       main/fire_core.c main/gfx5x7.c $R/fire_core_rc1.o -lm
    $R/golden 8 1      # seconds a run, seed

The end-to-end run is the virtual fleet's:
`sudo python3 tools/vfleet/vfleet.py fire`.
