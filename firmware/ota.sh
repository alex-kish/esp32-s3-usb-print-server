#!/bin/sh
# Upload build/usb_print_server.bin to the board over Wi-Fi (OTA), or reboot it.
# The password is read from sdkconfig, so it never appears on the command line.
#   ./ota.sh            upload firmware (run `idf.py build` first)
#   ./ota.sh reboot     reboot the board
# HOST=192.168.1.50 ./ota.sh    use another address (default: <hostname>.local from sdkconfig)
set -eu
cd "$(dirname "$0")"
NAME=$(sed -n 's/^CONFIG_PS_HOSTNAME="\(.*\)"$/\1/p' sdkconfig)
HOST="${HOST:-${NAME:-usb-printer}.local}"
# sdkconfig stores the string with \" and \\ escaped: undo that.
PW=$(sed -n 's/^CONFIG_PS_OTA_PASSWORD="\(.*\)"$/\1/p' sdkconfig | sed 's/\\\(.\)/\1/g')
HDR=$(mktemp)
trap 'rm -f "$HDR"' EXIT
printf 'X-Password: %s\n' "$PW" > "$HDR"
if [ "${1:-}" = "reboot" ]; then
    curl -sS -f -m 15 -X POST -H @"$HDR" "http://$HOST/reboot"
else
    size=$(( $(wc -c < build/usb_print_server.bin) / 1024 ))
    echo "Uploading ${size} KB to $HOST, takes 20-40 s; the board reboots at the end..."
    curl -sS -f -m 180 --data-binary @build/usb_print_server.bin -H @"$HDR" "http://$HOST/ota"
fi
