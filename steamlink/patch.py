"""One-shot Nice Touch patcher. No user-provided code, paths or binaries."""
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys

ROOT = Path('/opt/steamvr')
CLIENT = ROOT / 'tools/vrlink/bin/linuxarm64/vrlink'
RES = ROOT / 'tools/vrlink/resources'
BIND = ROOT / 'drivers/oculus/resources/input/legacy_bindings_touch.json'
RUN = Path('/run/nice-touch-link')
EXE = RUN / 'vrlink'
TREE = RUN / 'resources'
CHOICE = Path('/var/lib/nice-touch-link/choice')
BASE = '8ccabd2192c6988cd939be8e9adaefd7fa96b240cfe4fa7e0809fda6ec4cc92f'
PATCHED = '97ee3ae3c4fe570802093c711508883b1127dc50aca8af22940272dc06c88d17'
CODE = Path(__file__).with_name('touch.bin')
CODE_HASH = '46c66542baca2b4938a4e4611c928435a10b150d893f40f0b33358aa9b26b636'
RANGES = ((0x5ae58, 0x5ae5c), (0x5af04, 0x5af08), (0xe3460, 0xe3550))

class Unsupported(Exception):
    pass

def checked(data, expected):
    if hashlib.sha256(data).hexdigest() != expected:
        raise Unsupported('Unrecognized Steam Link files')
    return data


# Accept rebuilds with the same executable layout, instructions, imports,
# relocation tables, controller path strings and data. Ignore the build ID,
# debug link, comments and unrelated read-only strings such as build dates.
def fingerprint(b):
    if len(b) != 2494688:
        raise Unsupported('Different ELF layout')
    return hashlib.sha256(b[:0x29c]+b[0x2b0:0x1ba500]+b[0x1c4000:0x1c5400]+b[0x1de618:0x2607a0]+b[0x260920:]).hexdigest()

def validate_result(data):
    if fingerprint(data) != 'ff2e13c96bc23e63281c90e9ad96b79433e706cd7774ee919ab60e7bc76b238d':
        raise Unsupported('Patched client verification failed')
    return data

def patch(data):
    exact = hashlib.sha256(data).hexdigest() == BASE
    if not exact and fingerprint(data) != '629934ef986f7529fb9efc08d8b7ce3a4e991b20f27c215e4b353cc72959182e':
        raise Unsupported('Incompatible Steam Link code or layout')
    buf = bytearray(data)
    code = checked(CODE.read_bytes(), CODE_HASH)
    for start, end in RANGES:
        buf[start:end] = code[start:end]
    result = validate_result(bytes(buf))
    print('Steam Link compatibility:', 'exact' if exact else 'compatible rebuild', flush=True)
    return checked(result, PATCHED) if exact else result

def unique_keys(items):
    if len(dict(items)) != len(items):
        raise Unsupported('Duplicate binding key')
    return dict(items)

def resources(raw, touch):
    # Preserve new binding entries, refuse conflicting or native Touch support.
    try:
        manifest = json.loads(raw, object_pairs_hook=unique_keys)
        bindings = json.loads(touch, object_pairs_hook=unique_keys)
        checked(json.dumps(bindings, sort_keys=True).encode(),
                'a0ede8ea40632520580318076f7f3350ec9f9592d57d71a93277691ad68647b2')
        entries = manifest['default_bindings']
        if manifest['legacy_binding_manifest'] is not True or not isinstance(entries,list):
            raise Unsupported('Unknown manifest')
        by_type = {b['controller_type']: b['binding_url'] for b in entries}
        if (len(by_type) != len(entries) or 'oculus_touch' in by_type or
            by_type.get('frame_controller') != 'vrlink_legacy_bindings_frame_controller.json'):
            raise Unsupported('Changed controller mapping or built-in Touch binding')
        entries.append(dict(controller_type='oculus_touch', binding_url=BIND.name))
        return manifest
    except (ValueError, KeyError, TypeError) as e:
        raise Unsupported('Unexpected binding format') from e

def owned(src, dst):
    return src.exists() and dst.exists() and src.samefile(dst)

def detach():
    for src, dst in [(EXE, CLIENT), (TREE, RES)]:
        if owned(src, dst):
            subprocess.run(['/usr/bin/umount', '-l', str(dst)], check=True)
    if EXE.exists():
        EXE.unlink()
    if TREE.exists():
        shutil.rmtree(TREE)

def apply():
    if owned(EXE, CLIENT) and owned(TREE, RES):
        validate_result(CLIENT.read_bytes())
        return
    detach()
    if any(line.split()[4] in (str(CLIENT), str(RES)) for line in Path('/proc/self/mountinfo').read_text().splitlines()):
        raise Unsupported('Other mounted override')
    if not all(p.is_file() for p in (CLIENT, RES/'legacy_manifest.json', BIND)):
        raise Unsupported('Steam Link files missing')
    output = patch(CLIENT.read_bytes())
    touch = BIND.read_bytes()
    manifest = resources((RES/'legacy_manifest.json').read_bytes(), touch)
    if (RES/BIND.name).exists():
        raise Unsupported('Existing Touch resource')
    shutil.copytree(RES, TREE)
    (TREE/BIND.name).write_bytes(touch)
    (TREE/'legacy_manifest.json').write_text(json.dumps(manifest, indent=2))
    EXE.write_bytes(output)
    EXE.chmod(0o755)
    for src, dst in [(TREE, RES), (EXE, CLIENT)]:
        subprocess.run(['/usr/bin/mount','--bind',str(src),str(dst)], check=True)
        if not owned(src, dst):
            raise RuntimeError('Mount failed')

def main():
    RUN.mkdir(mode=0o755, exist_ok=True)
    state = 'error'
    try:
        with CHOICE.open('rb') as f:
            enabled = f.read(4) == b'on\n'
        if enabled:
            apply()
            state = 'on'
        else:
            detach()
            state = 'off'
    except Exception as exc:
        print(exc, file=sys.stderr)
        detach()
        if isinstance(exc, Unsupported):
            state = 'unsupported'
        else:
            raise
    finally:
        tmp = RUN/'next'
        tmp.write_text(state+'\n')
        tmp.replace(RUN/'state')

if __name__ == '__main__':
    main()
