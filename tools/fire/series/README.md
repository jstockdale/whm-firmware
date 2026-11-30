# tools/fire/series – the fire's live series

Answers of `GET /api/torrents?active=60` from Naomi's server (with the pull request offered
to her) over the owner's Transmission, recorded on 2026-11-29. Each folder holds one answer
a second, `t-001.json` and on: `fire_host`'s `series:<dir>` scene runs the panel's poller
over them, and the release gates draw them (seams, the same pixels, a late join, the fast
paths).

Changed from the recordings by a one-off script (not in the repository: it reads the
private recordings):

- **Names replaced** with test names, and **sizes rounded** (5.9, 7.0 and 8.5 GB). The
  rates, peers, activity and states are as recorded.
- **one** (30 s): a single download, 1 → 40 MB/s, progress 9.5 % → 19.9 %, as recorded.
- **two** (134 s): two downloads; the second joins at 37 s (`t-038.json`). Transmission reported
  `percentDone` 0 throughout while they moved up to 7 MB/s, so the progress is rebuilt.
  Each answer's rate is converted back to the daemon's own rate (her server's smoothing,
  0.6 old + 0.4 new, undone), multiplied by the time since the answer before, and summed
  from 0. On **one**, where the daemon did report progress, this method comes within 5 %
  of the bytes it reported. The answers are placed on a one-second grid: during a stall
  (answers up to 6.6 s late) a second holds the last answer in, as a panel would.
- **three** (134 s): **two**, with **one**'s torrent joining at 30 s (`t-031.json`) for its 30 recorded
  seconds; after that it holds near its last rate (its last ten answers, repeated), and
  its progress continues at that rate.
