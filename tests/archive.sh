#!/usr/bin/env bash
# Exercise the installed tools without a source checkout or SteamVR.
set -euo pipefail
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
tar -xzf "$1" -C "$tmp"
cd "$tmp"
export HOME="$tmp/home"
mkdir "$HOME"
[[ $(<VERSION) == "$2" && -s LICENSE ]]
[[ -s steamvr/nice-touch-evpr.service && -x build/evpr-capture && -x build/evpr-run ]]
[[ -s build/libnice_touch_link.so ]]
[[ -s steamvr/nice_touch/bin/linuxarm64/driver_nice_touch.so ]]
for hand in left right; do
    grep -q '"device_serial_number": "@SERIAL@"' "steamvr/nice_touch/resources/config/touch_plus_$hand.json"
done
if find . \( -name '*.ptl' -o -name '*.pgm' -o -name '*.bond.json' -o -name '*.map' -o -name '*.hxfg' -o -name quest-extract \) -print -quit | grep -q .; then
    echo 'Private data in release archive' >&2
    exit 1
fi
bash install.sh --help | grep -q -- '--firmware-zip'
for args in '--firmware' '--firmware-zip http://example.org/test.zip' '--models-only' '--firmware https://example.org --firmware-zip /tmp/file'; do
    read -ra options <<< "$args"
    status=0
    bash install.sh "${options[@]}" >/dev/null 2>&1 || status=$?
    [[ $status == 2 ]]
done
python3 -m quest.quest_models --help >/dev/null
python3 tracking/evpr_replay.py replay --help >/dev/null
build/nice-touch-ctl steam-link on
test -f "$HOME/.local/state/nice-touch/steam-link"
build/nice-touch-ctl steam-link off
test ! -f "$HOME/.local/state/nice-touch/steam-link"
build/nice-touch-ctl steam-link-patch status | grep -q '^off'
