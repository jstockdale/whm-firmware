#!/usr/bin/env bash
# WHM fleet panel flasher - no ESP-IDF required, esptool only.
# OTA layout: bootloader 0x0, partition table 0x8000,
#             ota_data 0x10000, app 0x20000.
# ==================== EDIT IF NEEDED ====================
PORT="${PORT:-}"     # empty: the one board on USB (refused if several)
BAUD=921600
# ========================================================
DEVDIR="${WHM_DEVDIR:-/dev}"   # where the ports are (the release gate's fake)
cd "$(dirname "$0")"
fail() { echo; echo "!! $1"; echo "   $2"; exit 1; }

command -v python3 >/dev/null 2>&1 || \
  fail "python3 not found" "install: sudo apt install python3"

if ! python3 -m esptool version >/dev/null 2>&1; then
  echo "esptool (python module) not found. Install with ONE of:"
  echo "  sudo apt install esptool"
  echo "  python3 -m pip install --user --break-system-packages esptool"
  exit 1
fi

for f in bootloader.bin partition-table.bin ota_data_initial.bin \
         whm_bringup.bin; do
  [ -f "$f" ] || fail "$f missing" \
    "run this script inside the extracted whm-flash dir"
done

# THE PORT (0.74.2-rc7). Until rc7 an unset PORT meant /dev/ttyACM0 -
# whichever board that was, with several plugged in. Now: the one board
# on USB (an Espressif one by its stable name if any is listed), and with
# several, nothing is flashed - they are listed, to be named.
if [ -z "$PORT" ]; then
  esp=(); byid=(); raw=()
  for p in "$DEVDIR"/serial/by-id/*; do
    [ -e "$p" ] || continue
    byid+=("$p")
    case "$(basename "$p" | tr '[:upper:]' '[:lower:]')" in
      *espressif*) esp+=("$p") ;;
    esac
  done
  for p in "$DEVDIR"/ttyACM* "$DEVDIR"/ttyUSB* "$DEVDIR"/cu.usbmodem*; do
    [ -e "$p" ] && raw+=("$p")
  done
  if [ ${#esp[@]} -gt 0 ]; then cands=("${esp[@]}")
  elif [ ${#byid[@]} -gt 0 ]; then cands=("${byid[@]}")
  else cands=("${raw[@]}"); fi
  if [ ${#cands[@]} -eq 0 ]; then
    fail "no board on USB" \
      "plug one in with a data cable, or name it: PORT=/dev/ttyACM0 ./flash.sh"
  fi
  if [ ${#cands[@]} -gt 1 ]; then
    echo "!! ${#cands[@]} boards on USB - nothing flashed. Name the one to flash:"
    for p in "${cands[@]}"; do echo "   PORT=$p ./flash.sh"; done
    exit 1
  fi
  PORT="${cands[0]}"
  echo "== the one board on USB: $PORT"
fi

if [ ! -e "$PORT" ]; then
  echo "!! $PORT not found. Candidates:"
  ls "$DEVDIR"/serial/by-id/* "$DEVDIR"/ttyACM* "$DEVDIR"/ttyUSB* 2>/dev/null \
    || echo "   (none visible)"
  echo "   pick one:  PORT=/dev/ttyACM1 ./flash.sh"
  echo "   permission denied later? sudo usermod -aG dialout \$USER"
  echo "   (then log out/in)"
  exit 1
fi

echo "== flashing WHM panel via $PORT =="
python3 -m esptool --chip esp32s3 -p "$PORT" -b "$BAUD" \
  --before default_reset --after hard_reset write_flash \
  0x0 bootloader.bin 0x8000 partition-table.bin \
  0x10000 ota_data_initial.bin 0x20000 whm_bringup.bin || \
  fail "esptool failed" "check the port, cable, and dialout group"

echo
echo "== done. console (115200): =="
echo "  python3 -m serial.tools.miniterm $PORT 115200"
echo "     (quit: ctrl-])  pyserial: sudo apt install python3-serial"
echo "The other panels can pull it from this one - on its console:"
echo "  sync anchor"
echo "  fleet ota @<this panel's name>.local force"
echo "  fleet pattern walker"
