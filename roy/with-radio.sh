#!/usr/bin/env bash
set -euo pipefail

exec 9>"${XDG_RUNTIME_DIR:?}/nice-touch-roy.lock"
flock -n 9
state=$(systemctl --user show -p ActiveState --value steamvr.service)
masked=0
cleanup() {
    if (( masked )); then
        systemctl --user unmask --runtime steamvr.service
        case "$state" in
            active|activating|deactivating) systemctl --user start steamvr.service ;;
        esac
    fi
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

if [[ $(systemctl --user show -p LoadState --value steamvr.service) != masked ]]; then
    systemctl --user mask --runtime steamvr.service
    masked=1
fi
systemctl --user stop steamvr.service
if pgrep -x vrserver >/dev/null; then
    echo 'vrserver still owns Roy' >&2
    exit 1
fi

"$@"
