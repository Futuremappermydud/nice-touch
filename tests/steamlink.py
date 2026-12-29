"""Verify steamlink/touch.bin, header generation, and rootless LD_PRELOAD hygiene."""
import hashlib
import os
from pathlib import Path
import platform
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'steamlink'))
import gen_patch_header as gen


class SteamLinkTest(unittest.TestCase):
    def test_patch_code_and_header(self):
        code_path = ROOT / 'steamlink/touch.bin'
        code = code_path.read_bytes()
        self.assertEqual(hashlib.sha256(code).hexdigest(), gen.CODE_HASH)
        self.assertEqual(len(code), gen.RANGES[-1][1])
        with tempfile.TemporaryDirectory() as tmp:
            header = Path(tmp) / 'steamlink_patch.h'
            gen.generate(code_path, header)
            text = header.read_text()
            self.assertIn('0x5ae58u, 4u', text)
            self.assertIn('0x5af04u, 4u', text)
            self.assertIn('0xe3460u, 240u', text)

    def test_preload_scoping(self):
        lib = ROOT / 'build/libnice_touch_link.so'
        if platform.system() != 'Linux' or not lib.is_file():
            self.skipTest('libnice_touch_link.so not built on this host')

        env = os.environ.copy()
        env['LD_PRELOAD'] = str(lib)

        # Shell wrappers keep LD_PRELOAD so run_vrlink.sh passes it to vrlink.
        shell_out = subprocess.check_output(
            ['/bin/bash', '-c', 'printf %s "$LD_PRELOAD"'],
            env=env,
            text=True,
        )
        self.assertEqual(shell_out, str(lib))

        # Other processes strip libnice_touch_link.so before main() runs.
        py_out = subprocess.check_output(
            [sys.executable, '-c', 'import os; print(os.environ.get("LD_PRELOAD", ""), end="")'],
            env=env,
            text=True,
        )
        self.assertEqual(py_out, '')


if __name__ == '__main__':
    unittest.main()
