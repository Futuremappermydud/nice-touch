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
            build/{evpr-run,evpr-capture,libnice_touch_link.so} quest/quest_models.py tracking/evpr_replay.py build/{host.elf,host-spi.elf,listen.elf,stock-wake.elf} roy/swd.cfg \
            steamvr/nice_touch/bin/linuxarm64/driver_nice_touch.so; do
            [[ -f "$repo/$path" ]] || { echo "missing release file: $path" >&2; exit 1; }
        done
        ;;
    *) echo "usage: bash steamvr/install.sh [--prebuilt]" >&2; exit 2 ;;
esac
# Terminals opened from Steam's app launcher can lack the user manager's address (issue #3).
user_systemd=false
if systemctl --user show-environment >/dev/null 2>&1; then
    user_systemd=true
elif [[ -S /run/user/$EUID/systemd/private || -S /run/user/$EUID/bus ]]; then
    export XDG_RUNTIME_DIR=/run/user/$EUID DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/$EUID/bus
    systemctl --user show-environment >/dev/null 2>&1 && user_systemd=true
fi
"$repo/build/nice-touch-bindings" \
    /opt/steamvr/drivers/oculus/resources/input/vrcompositor_bindings_touch.json \
    "$here/nice_touch/resources/input/vrcompositor_bindings_touch_plus.json"
/opt/steamvr/bin/vrpathreg.sh adddriver "$here/nice_touch"
units="$HOME/.config/systemd/user"
mkdir -p "$units"
# Earlier installs put the panel into Steam's own UI through nice-touch-ui.service; the app replaces it.
ui_unit="$units/nice-touch-ui.service"
if [[ -L $ui_unit || -e $ui_unit ]]; then
    if $user_systemd; then systemctl --user disable --now nice-touch-ui.service 2>/dev/null || true; fi
    rm -f "$ui_unit" "$units"/*.wants/nice-touch-ui.service
fi
# Install the camera worker alongside the radio service. Only the user enables it.
for service in nice-touch nice-touch-evpr; do
    unit=$(mktemp "$units/.$service.service.XXXXXXXX")
    trap 'rm -f -- "$unit"' EXIT
    sed "s|%h/\.local/share/nice-touch|$install_dir|g" "$here/$service.service" > "$unit"
    chmod 644 "$unit"
    mv -fT -- "$unit" "$units/$service.service"
done
# If the user already enabled the optional Steam Link input patch, keep its drop-in pointed here.
link_dropin="$units/steam.service.d/nice-touch-link.conf"
if [[ -f "$link_dropin" ]]; then
    cat > "$link_dropin" <<EOF
# Managed by Nice Touch (disable Steam Link input patch or uninstall Nice Touch to remove)
[Service]
Environment="LD_PRELOAD=$repo/build/libnice_touch_link.so"
EOF
fi
if $user_systemd; then
    systemctl --user daemon-reload
    systemctl --user enable nice-touch.service
else
    # What systemctl enable would do; the user manager reads it when it next starts.
    mkdir -p "$units/steamvr.service.wants"
    ln -sfnT -- "$units/nice-touch.service" "$units/steamvr.service.wants/nice-touch.service"
fi
# Steam lists the entries in ~/.local/share/applications in its app launcher on the Frame.
mkdir -p "$HOME/.local/share/applications"
sed "s|@REPO@|$repo|g" "$repo/ui/nice-touch.desktop.in" > "$HOME/.local/share/applications/nice-touch.desktop"
if $user_systemd; then
    echo "Installed. Restart SteamVR to load the driver: systemctl --user restart steamvr.service"
else
    echo "Installed. Restart the Steam Frame to finish: this terminal can't reach the user service manager."
fi
