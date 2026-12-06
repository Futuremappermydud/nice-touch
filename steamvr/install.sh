#!/usr/bin/env bash
# Build the driver, register it with SteamVR, and start the radio service with SteamVR.
# Run on the Frame from the checkout: bash steamvr/install.sh
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
repo=$(dirname "$here")
[[ $repo == "$HOME/nice-touch" ]] || { echo "expected the checkout at ~/nice-touch (the service runs from there)" >&2; exit 1; }

make -C "$here"
/opt/steamvr/bin/vrpathreg.sh adddriver "$here/nice_touch"
mkdir -p "$HOME/.config/systemd/user"
ln -sf "$here/nice-touch.service" "$HOME/.config/systemd/user/nice-touch.service"
systemctl --user daemon-reload
systemctl --user enable nice-touch.service
echo "Installed. Restart SteamVR to load the driver: systemctl --user restart steamvr.service"
