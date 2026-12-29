"""Run after make steamlink/touch.bin. Never mount or change live files."""
import hashlib
import json
from pathlib import Path
import sys
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'steamlink'))
import patch as link


class SteamLinkTest(unittest.TestCase):
    def test_patch_code(self):
        code = link.CODE.read_bytes()
        self.assertEqual(hashlib.sha256(code).hexdigest(), link.CODE_HASH)
        self.assertEqual(len(code), link.RANGES[-1][1])

    def test_layout(self):
        with self.assertRaises(link.Unsupported):
            link.patch(b'unknown client')
        data = bytearray(2494688)
        with self.assertRaises(link.Unsupported):
            link.patch(data)
        before = link.fingerprint(data)
        data[0x29c] ^= 1  # build ID
        self.assertEqual(link.fingerprint(data), before)
        for offset in (0x592a8, 0x5ae58, 0x5af04, 0xe3460, 0x1c4818):
            data[offset] ^= 1
            self.assertNotEqual(link.fingerprint(data), before)
            data[offset] ^= 1

    def test_manifest(self):
        entries = [dict(controller_type='frame_controller',
                        binding_url='vrlink_legacy_bindings_frame_controller.json'),
                   dict(controller_type='other', binding_url='other.json')]
        manifest = dict(legacy_binding_manifest=True, default_bindings=entries)
        with self.assertRaises(link.Unsupported):
            link.resources(json.dumps(manifest), b'{}')
        # Test manifest handling without bundling Valve's binding file.
        with patch.object(link, 'checked', side_effect=lambda data, expected: data):
            result = link.resources(json.dumps(manifest), b'{}')
            self.assertEqual(result['default_bindings'][:-1], entries)
            self.assertEqual(result['default_bindings'][-1]['controller_type'], 'oculus_touch')
            with self.assertRaises(link.Unsupported):
                link.resources(json.dumps(result), b'{}')
            with self.assertRaises(link.Unsupported):
                link.resources('{"a":1,"a":2}', b'{}')


if __name__ == '__main__':
    unittest.main()
