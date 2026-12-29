#!/usr/bin/env bash
# Stop the radio service, remove the app from Steam's list, and unregister the driver. Roy returns to its stock firmware.
set -euo pipefail
if [[ -f /etc/nice-touch-link/patch.py ]]; then
    echo "Remove the optional Steam Link helper first with sudo bash ~/.local/share/nice-touch/steamlink/setup.sh remove" >&2
    exit 1
fi
here=$(cd "$(dirname "$0")" && pwd)
if ! systemctl --user show-environment >/dev/null 2>&1; then
    export XDG_RUNTIME_DIR=/run/user/$EUID DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/$EUID/bus
fi
units="$HOME/.config/systemd/user"
# nice-touch-ui.service is from earlier installs (the panel inside Steam's UI).
systemctl --user disable --now nice-touch.service nice-touch-ui.service nice-touch-evpr.service 2>/dev/null || true
rm -f "$units/nice-touch.service" "$units/nice-touch-ui.service" "$units/nice-touch-evpr.service" "$units"/*.wants/nice-touch{,-ui,-evpr}.service
rm -f "$HOME/.local/share/applications/nice-touch.desktop"
systemctl --user daemon-reload 2>/dev/null || true
/opt/steamvr/bin/vrpathreg.sh removedriver "$here/nice_touch"
echo "Removed. Restart SteamVR to unload the driver: systemctl --user restart steamvr.service"
