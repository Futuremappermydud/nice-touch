#!/usr/bin/env bash
# Borrow an idle Linux adapter for a bounded diagnostic. Stock Roy must be offline.
set -euo pipefail

if (( EUID != 0 )) || (( $# < 4 )); then
    echo "usage: sudo $0 HCI_INDEX STATIC_RANDOM_ADDRESS RUN_AS COMMAND [ARGS...]" >&2
    exit 2
fi
adapter=$1
identity=$2
run_as=$3
shift 3

if ! [[ $adapter =~ ^hci[0-9]+$ && $identity =~ ^[C-Fc-f][0-9A-Fa-f](:[0-9A-Fa-f]{2}){5}$ ]]; then
    echo "expected an HCI index such as hci0 and a static random BLE address" >&2
    exit 2
fi

# btmgmt needs a pollable stdin even for individual commands under systemd.
mgmt() { printf '' | timeout 8 btmgmt -i "$adapter" "$@"; }
settings() { mgmt info | sed -n 's/.*current settings: //p'; }
original=$(settings)
if [[ -n $(mgmt con | sed -n '/LE Random\|LE Public\|BR\/EDR/p') ]]; then
    echo "$adapter has an active Bluetooth connection" >&2
    exit 2
fi
for setting in powered br/edr le privacy; do
    if [[ " $original " != *" $setting "* ]]; then
        echo "$adapter is missing expected setting $setting" >&2
        exit 2
    fi
done
if [[ " $original " == *" static-addr "* ]]; then
    echo "$adapter already has a configured static identity" >&2
    exit 2
fi
public=$(mgmt info | awk '$1=="addr" { print $2; exit }')
[[ $public =~ ^[0-9A-Fa-f]{2}(:[0-9A-Fa-f]{2}){5}$ ]]
irk=$(sed -n 's/^IdentityResolvingKey=//p' "/var/lib/bluetooth/$public/identity")
[[ $irk =~ ^[0-9a-fA-F]{32}$ ]]

restore() {
    local result=$?
    trap - EXIT
    set +e
    mgmt power off
    mgmt static-addr 00:00:00:00:00:00
    mgmt bredr on
    mgmt privacy on "$irk"
    mgmt power on
    if [[ " $original " == *" fast-connectable "* ]]; then
        mgmt fast-conn on
    fi
    local restored
    restored=$(settings)
    if [[ " $restored " == *" static-addr "* || " $restored " != *" privacy "* ||
          " $restored " != *" powered "* || " $restored " != *" br/edr "* ]]; then
        echo "Bluetooth adapter settings did not restore: $restored" >&2
        exit 1
    fi
    exit "$result"
}
trap restore EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
mgmt power off
mgmt bredr off
mgmt privacy off
mgmt static-addr "$identity"
mgmt power on
current=$(settings)
if [[ " $current " != *" static-addr "* || " $current " == *" privacy "* ||
      " $current " == *" br/edr "* || " $current " != *" powered "* ]]; then
    echo "Bluetooth adapter did not adopt its temporary identity: $current" >&2
    exit 1
fi
setpriv --reuid "$run_as" --regid "$(id -g "$run_as")" --init-groups -- "$@"
