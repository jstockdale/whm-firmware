# whbridge exploration - a BT Classic bridge for the fleet
Owner ask: DualSense-class pads (BT Classic HID) -> panels (S3,
BLE-only). Survey the parts drawer; design the bridge.

## Radio truth table (the whole decision)
| Board            | BR/EDR | BLE | WiFi | Verdict for THIS role |
|------------------|--------|-----|------|------------------------|
| Pi Zero 2 W      |  YES   | YES | YES  | Works; heavyweight     |
| ESP32-WROOM      |  YES   | YES | YES  | THE PICK               |
| micro:bit v1.5   |  no    | YES | no   | wrong radio            |
| nRF52840 dongle  |  no    | YES | no   | wrong radio            |

- DualSense/DS4/DS3/Switch Pro speak BT CLASSIC HID. No BR/EDR
  radio, no pairing - firmware cannot conjure a modulator.
- nRF52840: superb BLE, USB *device-only* (no USB host), so it
  cannot even take the pad wired. Park it: future wh-link ring
  sniffer / BLE dev probe / custom BLE remote.
- micro:bit v1.5 (nRF51): BLE-only, 16 KB RAM. Park: kid-sized
  BLE button remotes for whpad, someday.
- Pi Zero 2 W: BlueZ + kernel hid-playstation = mature DualSense
  host; would bridge fine over WiFi. Costs: Linux boot time, SD
  card care, ~10x the power, another OS to babysit. Right answer
  only if we later want gyro-heavy processing or many pads.

## The pick: whbridge on classic ESP32-WROOM
- Controller layer: BluePad32 (Apache-2.0; ESP-IDF component) -
  battle-tested Classic+BLE HID host: DualSense, DS4, DS3,
  Switch Pro, Wiimote, 8BitDo, Stadia... the 'just works'
  umbrella in one dependency. (Alt: esp_hidh directly - more
  code, fewer pads; BluePad32 first.)
- Bridge OUT = R2's HTTP API: BluePad32 events -> debounced
  verb state -> GET http://<panel>/walk/<verb> on the anchor.
  The PANEL does the signed fleet fan-out, so the bridge holds
  NO fleet keys - clean trust boundary, and latency rides LAN
  HTTP (~5-15 ms, inside the 25 ms law).
- Config: NVS - panel host, SSID creds (share Manor), pad
  allow-list. Status LED: scanning / paired / link-up.
- Deploy: any WROOM devkit off a USB wart behind a panel.
- DEPENDENCY: R2 must land first (the /walk API is the socket
  this bridge plugs into). Slot as R2.5.

## Also noted
- S3 USB-OTG host + DualSense USB-wired is a future wired lane
  (no bridge at all) - separate exploration.
- THIRD_PARTY.md gains BluePad32 when R2.5 lands.
