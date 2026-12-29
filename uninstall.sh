#!/usr/bin/env bash

main() (
    set -euo pipefail

    if [[ $(uname -sm) != 'Linux aarch64' ]] || (( EUID == 0 )); then
        echo 'Run this uninstaller as your regular user on the Steam Frame.' >&2
        exit 1
    fi

    if [[ -f /etc/nice-touch-link/patch.py ]]; then
        echo "Remove the optional Steam Link helper first with sudo bash ~/.local/share/nice-touch/steamlink/setup.sh remove" >&2
        exit 1
    fi
    user_systemd=false
    if systemctl --user show-environment >/dev/null 2>&1; then
        user_systemd=true
    elif [[ -S /run/user/$EUID/systemd/private || -S /run/user/$EUID/bus ]]; then
        export XDG_RUNTIME_DIR=/run/user/$EUID DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/$EUID/bus
        systemctl --user show-environment >/dev/null 2>&1 && user_systemd=true
    fi

    units="$HOME/.config/systemd/user"
    if $user_systemd; then
        systemctl --user disable --now nice-touch.service nice-touch-ui.service nice-touch-evpr.service 2>/dev/null || true
    fi
    rm -f "$units/nice-touch.service" "$units/nice-touch-ui.service" "$units/nice-touch-evpr.service" "$units"/*.wants/nice-touch{,-ui,-evpr}.service
    rm -f "$HOME/.local/share/applications/nice-touch.desktop"
    if $user_systemd; then
        systemctl --user daemon-reload 2>/dev/null || true
    fi

    if [[ -x /opt/steamvr/bin/vrpathreg.sh ]]; then
        /opt/steamvr/bin/vrpathreg.sh removedriver "$HOME/.local/share/nice-touch/steamvr/nice_touch" 2>/dev/null || true
        /opt/steamvr/bin/vrpathreg.sh removedriver "$HOME/nice-touch/steamvr/nice_touch" 2>/dev/null || true
    fi

    rm -rf \
        "$HOME/.local/share/nice-touch" \
        "$HOME/.local/share/.nice-touch-install.lock" \
        "$HOME/.local/share"/.nice-touch-install.* \
        "$HOME/.local/state/nice-touch" \
        "$HOME/.config/nice-touch" \
        "/run/user/$EUID/nice-touch" \
        /dev/shm/nice-touch-* \
        /tmp/nice-touch-*

    if $user_systemd; then
        echo "Uninstalled Nice Touch and removed all pairings and settings. Restart SteamVR to unload the driver: systemctl --user restart steamvr.service"
    else
        echo "Uninstalled Nice Touch and removed all pairings and settings. Restart the Steam Frame to finish."
    fi
)

main "$@"
