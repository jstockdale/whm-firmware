# Naomi Most's fireplace, for the fire's tests

These are Naomi Most's files from https://github.com/nthmost/fireplace, under
her MIT licence (`LICENSE`, here as in her repo). The panels' firmware does not
run them. The fire's checks use them as the reference and the far end:

| here | what | from |
|---|---|---|
| `furnace.js`, `sources.js` | her canvas furnace and its sources, unmodified | `web/js/` at 758f0c0 |
| `srv-758f0c0/` | her live server (`server/server.py`, `fireplace/`), unmodified | 758f0c0 |
| `srv-api-torrents/` | the same with `GET /api/torrents` added: the pull request offered to her (`fireplace-api-torrents-v2.tar.gz`), not yet hers | 758f0c0 + b5fbb58 |

- `tools/fire/fidelity.mjs` runs her `furnace.js` in node on a recording canvas,
  and `fire_host fidelity` compares her flame and coal cells with
  `main/fire_core.c`'s ("THE FLAMES ARE HERS").
- `tools/vfleet/vfleet.py fire` runs both servers, over the stand-in
  Transmission (`tools/fire/fake_transmission.py`), for the virtual fleet's
  end-to-end run ("THE FIRE, END TO END").
- `tools/fire/test_api_torrents.py` checks the patched server against the
  stand-in, and checks that `/api/progress` answers as the original does.
