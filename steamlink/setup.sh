#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")"
unit=nice-touch-link
dir=/etc/$unit
conf=/var/lib/$unit
units=/etc/systemd/system
[[ $EUID -eq 0 ]] || { echo "Run with sudo" >&2; exit 1; }
case "${1-install}" in
install)
    echo "46c66542baca2b4938a4e4611c928435a10b150d893f40f0b33358aa9b26b636  touch.bin" | sha256sum -c -
    install -d -m755 "$dir" "$conf"
    install -m644 patch.py touch.bin "$dir/"
    install -m644 "$unit.service" "$unit.path" "$units/"
    if [[ ! -e $conf/choice ]]; then
        printf 'off\n' > "$conf/choice"
    fi
    chown root:steamos "$conf/choice"
    chmod 664 "$conf/choice"
    systemctl daemon-reload
    systemctl enable --now "$unit.path" "$unit.service"
    ;;
remove)
    systemctl disable --now "$unit.path"
    printf 'off\n' > "$conf/choice"
    systemctl start "$unit.service"
    systemctl disable "$unit.service"
    rm -f "$units/$unit.path" "$units/$unit.service" "$dir/patch.py" "$dir/touch.bin" "$conf/choice" "/run/$unit/state"
    rmdir "$dir" "$conf" "/run/$unit" || true
    systemctl daemon-reload
    ;;
*) exit 2;;
esac
