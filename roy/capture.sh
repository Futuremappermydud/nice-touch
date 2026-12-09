#!/usr/bin/env bash
set -euo pipefail
cd -- "$(dirname -- "$0")"

duration=${1:-10}
if [[ ! $duration =~ ^[1-9][0-9]?$ ]]; then
    echo 'Capture duration must be between 1 and 99 seconds' >&2
    exit 2
fi

scratch=$(mktemp -d)
output="$scratch/capture.bin"
firmware=../build/listen.elf
cleanup() {
    rm -rf -- "$scratch"
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

if [[ -f listen.cpp ]]; then
    firmware="$scratch/listen.elf"
    clang++ --target=arm-none-eabi -mcpu=cortex-m4 -mthumb -Oz -ffreestanding \
        -fno-exceptions -fno-rtti -fno-unwind-tables -fno-asynchronous-unwind-tables \
        -fno-builtin -Wall -Wextra -Werror -nostdlib -fuse-ld=lld \
        -Wl,-T,listen.ld listen.cpp -o "$firmware"
fi
[[ -f "$firmware" ]] || { echo "Missing listener firmware: $firmware" >&2; exit 1; }

bash with-radio.sh openocd -c 'gdb_port disabled; tcl_port disabled; telnet_port disabled' \
    -f swd.cfg \
    -c "init; reset halt; load_image {$firmware} 0 elf" \
    -c 'mww 0x20006000 0; reg sp 0x20008000; reg xpsr 0x01000000; resume 0x20002000' \
    -c "echo {Roy capture running}; sleep $((duration * 1000)); halt; dump_image {$output} 0x20004000 4108" \
    -c 'reset run; shutdown'

python3 capture.py "$output"
