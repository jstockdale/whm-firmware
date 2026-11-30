# Third-party components and licenses

This project (first-party code) is licensed **GPL-3.0-or-later** (see `LICENSE`).
All third-party code below is under permissive terms, one-way compatible with
GPLv3 today and with a possible future **BSD-3-Clause** relicense of the
first-party code. **No copyleft exists anywhere in the link graph.** The only
obligation either way is notice preservation.

## Vendored into `main/` (compiled into the binary)

| Files | Upstream | License (SPDX) | GPLv3 now | BSD-3 later |
|---|---|---|---|---|
| `main/monocypher.{c,h}` (4.0.2) | monocypher.org | `BSD-2-Clause OR CC0-1.0` | yes | yes (keep notice) |
| `main/minimp3.h` | github.com/lieff/minimp3 | `CC0-1.0` | yes | yes |

## Ported into `main/` (compiled into the binary)

| Files | Upstream | License (SPDX) | GPLv3 now | BSD-3 later |
|---|---|---|---|---|
| `main/fire_core.{c,h}` (0.76.0): the fire model - a port of `web/js/furnace.js` and `web/js/sources.js` (her demo scenarios) to C; the layouts, the wire format and the rest are first-party | github.com/nthmost/fireplace (Naomi Most, 758f0c0) | `GPL-3.0-or-later AND MIT` (her notice whole in `fire_core.c`) | yes | yes (keep notice) |

## Test-only (not compiled into the binary)

| Files | Upstream | License (SPDX) | Notes |
|---|---|---|---|
| `tools/fire/naomi/` - `furnace.js`, `sources.js`, her server at 758f0c0 and with the `/api/torrents` pull request offered to her | github.com/nthmost/fireplace (Naomi Most) | `MIT` (her `LICENSE` beside them) | the fire's fidelity check runs her furnace in node; the end-to-end runs serve from her server (tools/fire/naomi/README.md) |

## Vendored components (compiled into the binary)

| Component | Upstream | License (SPDX) | GPLv3 now | BSD-3 later |
|---|---|---|---|---|
| `components/esp-hub75` (0.3.6, patched: `WHM-PATCH.md`) | github.com/esphome-libs/esp-hub75 - HUB75 LCD_CAM/GDMA panel driver | `MIT` | yes | yes (keep notice) |
| `components/opus` (libopus 1.5.2, the decoder only, unmodified: `WHM-VENDOR.md`; 0.76.0-rc4) | gitlab.xiph.org/xiph/opus (tag v1.5.2) - the live lane's sound | `BSD-3-Clause` (`COPYING`; the IETF patent licences: `LICENSE_PLEASE_READ.txt`) | yes | yes (keep notice) |

## Managed components (linked)

| Component | Role | License | GPLv3 now | BSD-3 later |
|---|---|---|---|---|
| `espressif__esp_codec_dev` | ES8311/ES7210 codec glue | Apache-2.0 | yes | yes |
| `espressif__mdns` | mDNS responder | Apache-2.0 | yes | yes |
| `pedrominatel__shtc3` | SHTC3 T/RH sensor | Apache-2.0 | yes | yes |
| `waveshare__pcf85063a` | PCF85063 RTC | Apache-2.0 | yes | yes |
| `waveshare__qmi8658` | QMI8658 IMU | Apache-2.0 | yes | yes |

## Platform / ROM

| Piece | License | Notes |
|---|---|---|
| ESP-IDF v5.5.2 (incl. mbedtls SHA-256) | Apache-2.0 | one-way into GPLv3; fine under BSD-3 |
| TJpgDec (`esp32s3/rom/tjpgd.h`) | ChaN permissive | ROM-resident; not distributed by us |

## First-party

Everything else in `main/` and `components/whlink/` is (c) 2026 John Stockdale,
`GPL-3.0-or-later`, SPDX-stamped per file. Sole-copyright status preserves the
right to relicense first-party code (e.g., to BSD-3-Clause) at any time;
vendored files retain their own licenses under either regime.
