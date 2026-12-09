#!/usr/bin/env bash
# Register the driver, start the radio service with SteamVR, and add the Nice Touch app to Steam.
# Run on the Frame: bash steamvr/install.sh [--prebuilt]
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
repo=$(dirname "$here")
case "$repo" in
    "$HOME/.local/share/nice-touch") install_dir='%h/.local/share/nice-touch' ;;
    "$HOME/nice-touch") install_dir='%h/nice-touch' ;;
    *) echo 'Expected Nice Touch at ~/.local/share/nice-touch or ~/nice-touch.' >&2; exit 1 ;;
esac

case ${1-} in
    '') make -C "$repo" all ;;
    --prebuilt)
        for path in build/{nice-touch,nice-touch-service,nice-touch-ctl,nice-touch-vr,nice-touch-pair,nice-touch-bindings} \
            build/{host.elf,host-spi.elf,listen.elf,stock-wake.elf} roy/swd.cfg \
            steamvr/nice_touch/bin/linuxarm64/driver_nice_touch.so; do
            [[ -f "$repo/$path" ]] || { echo "missing release file: $path" >&2; exit 1; }
        done
        ;;
    *) echo "usage: bash steamvr/install.sh [--prebuilt]" >&2; exit 2 ;;
esac
"$repo/build/nice-touch-bindings" \
    /opt/steamvr/drivers/oculus/resources/input/vrcompositor_bindings_touch.json \
    "$here/nice_touch/resources/input/vrcompositor_bindings_touch_plus.json"
/opt/steamvr/bin/vrpathreg.sh adddriver "$here/nice_touch"
mkdir -p "$HOME/.config/systemd/user"
# Earlier installs put the panel into Steam's own UI through nice-touch-ui.service; the app replaces it.
ui_unit="$HOME/.config/systemd/user/nice-touch-ui.service"
if [[ -L $ui_unit || -e $ui_unit ]]; then
    systemctl --user disable --now nice-touch-ui.service 2>/dev/null || true
    rm -f "$ui_unit"
fi
unit=$(mktemp "$HOME/.config/systemd/user/.nice-touch.service.XXXXXXXX")
trap 'rm -f -- "$unit"' EXIT
sed "s|%h/\.local/share/nice-touch|$install_dir|g" "$here/nice-touch.service" > "$unit"
chmod 644 "$unit"
mv -fT -- "$unit" "$HOME/.config/systemd/user/nice-touch.service"
systemctl --user daemon-reload
systemctl --user enable nice-touch.service
# Steam lists the entries in ~/.local/share/applications in its app launcher on the Frame.
mkdir -p "$HOME/.local/share/applications"
sed "s|@REPO@|$repo|g" "$repo/ui/nice-touch.desktop.in" > "$HOME/.local/share/applications/nice-touch.desktop"
echo "Installed. Restart SteamVR to load the driver: systemctl --user restart steamvr.service"
