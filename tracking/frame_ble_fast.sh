#!/usr/bin/env bash
# Request the fastest standard BLE interval when a Frame receiver subscribes.
set -euo pipefail

if (( EUID != 0 )) || (( $# != 4 )); then
    echo "usage: sudo $0 HCI_INDEX RECEIVER_UNIT LEFT_BLE_ADDRESS RIGHT_BLE_ADDRESS" >&2
    exit 2
fi
adapter=$1
unit=$2
left=${3^^}
right=${4^^}
if ! [[ $adapter =~ ^hci[0-9]+$ && $unit =~ ^[a-zA-Z0-9_.@-]+\.service$ &&
       $left =~ ^[0-9A-F]{2}(:[0-9A-F]{2}){5}$ && $right =~ ^[0-9A-F]{2}(:[0-9A-F]{2}){5}$ &&
       $left != "$right" ]]; then
    echo "expected an HCI index, a receiver service name and two distinct BLE addresses" >&2
    exit 2
fi

journalctl --follow --lines=0 --no-pager --output=cat --unit="$unit" |
while IFS= read -r message; do
    case "$message" in
        "$left: subscribed to Valve data at handle "*|"$right: subscribed to Valve data at handle "*) ;;
        *) continue ;;
    esac
    peer=${message%%: subscribed*}
    handle=$(hcitool -i "$adapter" con | awk -v peer="$peer" '$2=="LE" && toupper($3)==peer && $4=="handle" {print $5}')
    if ! [[ $handle =~ ^[0-9]+$ ]]; then
        echo "$peer: connection disappeared before interval update" >&2
        continue
    fi
    if hcitool -i "$adapter" lecup --handle="$handle" --min=6 --max=6 --latency=0 --timeout=400; then
        echo "$peer: requested 7.5 ms BLE interval on handle $handle"
    else
        echo "$peer: BLE interval request failed on handle $handle" >&2
    fi
done
