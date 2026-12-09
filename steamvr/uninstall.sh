#!/usr/bin/env bash
# Stop the radio service, remove the app from Steam's list, and unregister the driver. Roy returns to its stock firmware.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
# nice-touch-ui.service is from earlier installs (the panel inside Steam's UI).
systemctl --user disable --now nice-touch.service nice-touch-ui.service 2>/dev/null || true
rm -f "$HOME/.config/systemd/user/nice-touch.service" "$HOME/.config/systemd/user/nice-touch-ui.service"
rm -f "$HOME/.local/share/applications/nice-touch.desktop"
systemctl --user daemon-reload
/opt/steamvr/bin/vrpathreg.sh removedriver "$here/nice_touch"
echo "Removed. Restart SteamVR to unload the driver: systemctl --user restart steamvr.service"
