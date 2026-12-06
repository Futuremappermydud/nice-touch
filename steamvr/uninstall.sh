#!/usr/bin/env bash
# Stop the radio service and unregister the driver. Roy returns to its stock firmware.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
systemctl --user disable --now nice-touch.service 2>/dev/null || true
rm -f "$HOME/.config/systemd/user/nice-touch.service"
systemctl --user daemon-reload
/opt/steamvr/bin/vrpathreg.sh removedriver "$here/nice_touch"
echo "Removed. Restart SteamVR to unload the driver: systemctl --user restart steamvr.service"
