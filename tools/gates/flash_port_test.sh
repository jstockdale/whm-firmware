#!/bin/sh
# FLASH PORT (0.74.2-rc7): dist-flash/flash.sh with PORT unset flashes the
# one board on USB, and with several flashes nothing and names them. Until
# rc7 it flashed /dev/ttyACM0, whichever board that was. A fake /dev
# (WHM_DEVDIR) and a fake python3 (esptool) - nothing is written anywhere.
#     sh tools/gates/flash_port_test.sh [flash.sh]
# exit 0 = every case passes.
F=$(cd "$(dirname "${1:-dist-flash/flash.sh}")" && pwd)/$(basename "${1:-dist-flash/flash.sh}")
[ -f "$F" ] || { echo "no $F"; exit 2; }
command -v bash > /dev/null || { echo "need bash"; exit 2; }
T=$(mktemp -d) || exit 2
trap 'rm -rf "$T"' EXIT
mkdir -p "$T/bin" "$T/pkg"
cp "$F" "$T/pkg/flash.sh"
for b in bootloader.bin partition-table.bin ota_data_initial.bin whm_bringup.bin; do
    : > "$T/pkg/$b"
done
cat > "$T/bin/python3" << 'EOF'
#!/bin/sh
[ "$1 $2" = "-m esptool" ] || exit 0
[ "$3" = "version" ] && exit 0
while [ $# -gt 0 ]; do [ "$1" = "-p" ] && echo "FLASHED $2" >> "$FAKELOG"; shift; done
exit 0
EOF
chmod +x "$T/bin/python3"
FAIL=0
# dev <name> <files...>: a fake /dev; by-id/<x> links to the tty after '='
dev() {
    D="$T/dev-$1"; shift
    mkdir -p "$D/serial/by-id"
    for e in "$@"; do
        case "$e" in
            *=*) ln -s "../../${e#*=}" "$D/serial/by-id/${e%%=*}" ;;
            *) : > "$D/$e" ;;
        esac
    done
    echo "$D"
}
run() {  # run <devdir> <PORT or ''> -> sets OUT, RC, FLASHED
    : > "$T/log"
    OUT=$(cd "$T" && FAKELOG="$T/log" WHM_DEVDIR="$1" PORT="$2" PATH="$T/bin:$PATH" \
          bash "$T/pkg/flash.sh" 2>&1)
    RC=$?
    FLASHED=$(cat "$T/log")
}
check() { if eval "$1"; then echo "  ok    $2"; else echo "  FAIL  $2"; echo "$OUT" | sed 's/^/        | /'; FAIL=1; fi; }

E1=usb-Espressif_USB_JTAG_serial_debug_unit_9C:CC:01:FB:84:B8-if00
E2=usb-Espressif_USB_JTAG_serial_debug_unit_90:E5:B1:D1:8C:54-if00
SDR=usb-Silicon_Labs_CP2102_USB_to_UART_Bridge_0001-if00-port0

D=$(dev two ttyACM0 ttyACM1 "$E1=ttyACM0" "$E2=ttyACM1")
run "$D" ""
check '[ $RC -ne 0 ] && [ -z "$FLASHED" ] && echo "$OUT" | grep -q "2 boards on USB - nothing flashed" && echo "$OUT" | grep -q "PORT=$D/serial/by-id/$E1 " && echo "$OUT" | grep -q "PORT=$D/serial/by-id/$E2 "' \
      "two panels on USB, no PORT: nothing flashed, both named"
run "$D" "$D/serial/by-id/$E2"
check '[ $RC -eq 0 ] && [ "$FLASHED" = "FLASHED $D/serial/by-id/$E2" ]' \
      "two panels, PORT named: that one flashed"
D=$(dev one ttyACM0 ttyUSB0 "$E1=ttyACM0" "$SDR=ttyUSB0")
run "$D" ""
check '[ $RC -eq 0 ] && [ "$FLASHED" = "FLASHED $D/serial/by-id/$E1" ]' \
      "one panel and another USB serial device: the panel (Espressif) flashed"
D=$(dev bare ttyACM3)
rmdir "$D/serial/by-id" "$D/serial"
run "$D" ""
check '[ $RC -eq 0 ] && [ "$FLASHED" = "FLASHED $D/ttyACM3" ]' \
      "no by-id names, one tty: that one flashed"
D=$(dev none)
run "$D" ""
check '[ $RC -ne 0 ] && [ -z "$FLASHED" ] && echo "$OUT" | grep -q "no board on USB"' \
      "nothing on USB: nothing flashed, said so"
D=$(dev barepair ttyACM0 ttyACM1)
rmdir "$D/serial/by-id" "$D/serial"
run "$D" ""
check '[ $RC -ne 0 ] && [ -z "$FLASHED" ] && echo "$OUT" | grep -q "2 boards on USB"' \
      "two ttys without by-id names: nothing flashed"
[ $FAIL = 0 ] && echo "FLASH PORT: ALL PASS" || echo "FLASH PORT: FAILURES"
exit $FAIL
