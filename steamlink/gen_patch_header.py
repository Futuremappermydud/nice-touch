#!/usr/bin/env python3
"""Verify steamlink/touch.bin and emit a C header with the three patch slices."""
import hashlib
from pathlib import Path
import sys

CODE_HASH = '46c66542baca2b4938a4e4611c928435a10b150d893f40f0b33358aa9b26b636'
RANGES = ((0x5ae58, 0x5ae5c), (0x5af04, 0x5af08), (0xe3460, 0xe3550))


def generate(bin_path: Path, out_path: Path) -> None:
    code = bin_path.read_bytes()
    digest = hashlib.sha256(code).hexdigest()
    if digest != CODE_HASH or len(code) != RANGES[-1][1]:
        raise SystemExit(
            f'Unexpected touch.bin: len={len(code)} sha256={digest}'
        )
    lines = [
        '/* Generated from steamlink/touch.S by steamlink/gen_patch_header.py. */',
        '#ifndef NICE_TOUCH_STEAMLINK_PATCH_H',
        '#define NICE_TOUCH_STEAMLINK_PATCH_H',
        '#include <stddef.h>',
        '#include <stdint.h>',
        '',
    ]
    for index, (start, end) in enumerate(RANGES):
        chunk = code[start:end]
        hex_bytes = ', '.join(f'0x{b:02x}u' for b in chunk)
        lines.append(f'static const uint8_t nt_sl_patch_{index}[] = {{ {hex_bytes} }};')
    lines.append('')
    lines.append('static const struct { size_t offset; size_t size; const uint8_t *bytes; } nt_sl_patches[] = {')
    for index, (start, end) in enumerate(RANGES):
        lines.append(f'    {{ 0x{start:x}u, {end - start}u, nt_sl_patch_{index} }},')
    lines.append('};')
    lines.append('#define NT_SL_PATCH_COUNT (sizeof(nt_sl_patches) / sizeof(nt_sl_patches[0]))')
    lines.append('#endif')
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text('\n'.join(lines) + '\n')


if __name__ == '__main__':
    if len(sys.argv) != 3:
        raise SystemExit('usage: gen_patch_header.py <touch.bin> <out.h>')
    generate(Path(sys.argv[1]), Path(sys.argv[2]))
