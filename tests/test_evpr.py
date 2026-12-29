"""Camera, replay and model extraction tests using synthetic inputs only."""
import io
import json
import lzma
import os
import platform
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch
import zipfile

import numpy as np

from tracking import evpr_replay as replay
from quest import quest_models as models


class ReplayTest(unittest.TestCase):
    def test_quest_rays(self):
        # Forward-project a known off-axis ray including both tangential terms.
        r = np.array([.75, -.4])
        theta = np.linalg.norm(r)
        p = np.array([.0004, -.0005])
        radial = r * (1 + .03 * theta**2)
        distorted = radial * (1 + 2 * (p @ radial)) + p * (radial @ radial)
        center = np.array([12, 1]) - 10 * distorted
        cam = dict(Projection=dict(Coefficients=[10, *center]),
                   Distortion=dict(Model="Fisheye62", Coefficients=[.03, 0, 0, 0, 0, 0, *p]),
                   DeviceFromCamera=np.eye(4).ravel().tolist(), ImageSize=[16, 10])
        rays, valid = replay.QuestCamera(cam).rays()
        self.assertTrue(valid[1, 12])
        np.testing.assert_allclose(rays[1, 12], [*(np.sin(theta) * r / theta), np.cos(theta)], atol=1e-10)

    def test_replay_layout(self):
        args = SimpleNamespace(mirror=True, stem_mirror=False, s2_plain=16, canyon_top=8, views="1032", sweep=False)
        command = ["--mirror", "--no-stem-mirror", "--s2-plain", "16", "--canyon-top", "8", "--views", "1032"]
        self.assertEqual(list(replay.inference_layouts(args)), [command])
        args.sweep = True
        variants = list(replay.inference_layouts(args))
        self.assertEqual(variants[0], command)
        self.assertIn(["--mirror", "--no-stem-mirror", "--canyon-top", "8", "--views", "1032"], variants)
        self.assertIn(["--mirror", "--s2-plain", "16", "--canyon-top", "8", "--views", "1032"], variants)
        self.assertEqual(len(set(map(tuple, variants))), len(variants))

    def test_pixels(self):
        with tempfile.TemporaryDirectory() as root:
            path = Path(root) / "image.pgm"
            pixels = np.array([[10, 13], [32, 255]], np.uint8)
            replay.write_pgm(path, pixels)
            np.testing.assert_array_equal(replay.read_pgm(path), pixels)
            lut = np.array([[16 + 16 * 32, 0xffffffff]], dtype=np.uint32)
            np.testing.assert_array_equal(replay.render(lut, [pixels], 1), [[78, 0]])

    def test_render_to_device(self):
        for right in [False, True]:
            device = np.eye(4)
            device[:3, 3] = [.1, -.3, -.5]
            head = np.eye(4)
            head[:3, 3] = [1, 2, 3]
            frame = {"poses": {0: head, 2: head @ device @ replay.device_from_render(right)}}
            np.testing.assert_allclose(replay.controller_in_head(frame, 0, 2, right), device, atol=1e-7)

    def test_two_hand_replay(self):
        frame = {"poses": {0: np.eye(4)}}
        for right, device in enumerate((6, 5)):
            pose = np.eye(4)
            pose[0, 3] = .2 if right else -.2
            pose[:2, :2] = [[0, -1], [1, 0]]
            frame["poses"][device] = pose @ replay.device_from_render(right)
        controllers = {False: 6, True: 5}
        poses = replay.replay_poses(frame, controllers)
        np.testing.assert_allclose([poses[h][0, 3] for h in (False, True)], [-.2, .2], atol=1e-7)
        for pose in poses.values():
            np.testing.assert_allclose(pose[:2, :2], [[0, -1], [1, 0]], atol=1e-7)
        del frame["poses"][5]
        self.assertEqual(list(replay.replay_poses(frame, controllers)), [False])
        del frame["poses"][0]
        self.assertEqual(replay.replay_poses(frame, controllers), {})

    def test_rig(self):
        # Principal ray maps to the principal point after extrinsics and mm conversion.
        kb = dict(cameraModel="kb", fx=10, fy=10, cx=12, cy=11, k1=0, k2=0, k3=0, k4=0)
        extrinsics = dict(plus_x=[1, 0, 0], plus_z=[0, 0, 1], position=[100, 0, 0])
        head = np.eye(4)
        head[:3, 3] = [.3, -.2, 0]
        camera = replay.FrameCamera(dict(intrinsics=[kb], extrinsics=extrinsics, width=24, height=24), head)
        uv, ok, _ = camera.project(np.array([[.4, -.2, .6], [.4, -.2, -.6]]))
        np.testing.assert_allclose(uv[0], [12, 11])
        self.assertEqual(ok.tolist(), [True, False])


def varint(value):
    return bytes([value]) if value < 128 else bytes([128 | (value & 127)]) + varint(value >> 7)


def field(key, value):
    if isinstance(value, int):
        return varint(key * 8) + varint(value)
    return varint(key * 8 + 2) + varint(len(value)) + value


class ExtractionTest(unittest.TestCase):
    def test_archive(self):
        page = "https://example.org/updates/Quest_3_firmware"
        index = b"""
            <a href="q3_99999999999999999.zip">newer</a>
            <a href="/get?build=1&amp;sig=abc"><span>53145330037100520</span></a>
            <a href="http://example.org/q3_53145330037100520.zip">insecure</a>
        """
        for base in (page, page + "/", "https://example.org/updates/"):
            reply = io.BytesIO(index)
            reply.geturl = lambda: page
            with patch.object(models, "fetch", return_value=reply) as fetch:
                self.assertEqual(models.archive_update(base), "https://example.org/get?build=1&sig=abc")
                self.assertEqual(fetch.call_args.args[0].full_url, page)
        links = models.FirmwareLinks(page)
        links.feed('<a href="file:///tmp/evil.zip">53145330037100520</a>')
        with self.assertRaises(models.Failure):
            links.select()
        links.feed('<a href="q3_11000000000.zip">older</a><a href="q3_22000000000.zip">newer</a>')
        self.assertEqual(links.select(), "https://example.org/updates/q3_22000000000.zip")

    def test_firmware_https(self):
        url = "https://example.org/q3_53145330037100520.zip?x=1"
        self.assertEqual(models.archive_update(url), url)
        for invalid in ("http://example.org/", "https://", "https://user:password@example.org"):
            with self.assertRaises(models.Failure):
                models.archive_update(invalid)
        with self.assertRaises(models.Failure):
            models.SecureRedirect().redirect_request(models.RangeUrl.request(url, 0, 0),
                                                      None, 302, "", {}, "http://example.org/insecure")

    def test_remote_reads(self):
        url = "https://example.org/file"

        def reply(data, status, content_range):
            response = io.BytesIO(data)
            response.status = status
            response.headers = {"Content-Range": content_range}
            return response

        replies = [reply(b"a", 206, "bytes 0-0/6"), reply(b"ab", 206, "bytes 0-1/6"),
                   reply(b"cd", 206, "bytes 2-3/6")]
        with patch.object(models, "fetch", side_effect=replies):
            source = models.RangeUrl.open(url)
            self.assertEqual(source.read(2, 2), b"cd")
            self.assertEqual(source.fetched, 2)
        with tempfile.TemporaryDirectory() as tmp:
            with patch.object(models, "fetch", side_effect=[reply(b"", 200, ""), reply(b"bad", 200, "")]):
                with self.assertRaises(models.Failure), models.open_source(url, tmp):
                    self.fail("malformed update accepted")
            self.assertEqual(list(Path(tmp).iterdir()), [])

    def make_update(self, root):
        if not shutil.which("mkfs.ext4"):
            self.skipTest("needs e2fsprogs")
        name, path = next(iter(models.MODELS.items()))
        model = root / "odm" / path
        model.parent.mkdir(parents=True)
        model.write_bytes(b"synthetic model")
        image = root / "odm.img"
        subprocess.run(["mkfs.ext4", "-q", "-d", str(root / "odm"), str(image), "8M"], check=True)
        data = lzma.compress(image.read_bytes())
        extent = field(1, 0) + field(2, image.stat().st_size // 4096)
        operation = field(1, 8) + field(3, len(data)) + field(6, extent)
        manifest = field(13, field(1, b"odm") + field(8, operation))
        header = struct.pack(">4sQQI", b"CrAU", 2, len(manifest), 0)
        update = root / ".update-user.zip"
        with zipfile.ZipFile(update, "w") as archive:
            archive.writestr("META-INF/com/android/metadata", "post-build-incremental=123", zipfile.ZIP_DEFLATED)
            archive.writestr("payload.bin", header + manifest + data)
        return update, model, name

    @unittest.skipUnless(platform.system() == "Linux" and platform.machine() == "aarch64" and os.geteuid() != 0,
                         "installer requires a regular user on Linux ARM64")
    def test_model_install(self):
        with tempfile.TemporaryDirectory() as tmp:
            home = Path(tmp)
            update, model, name = self.make_update(home)
            app = home / ".local/share/nice-touch"
            (app / "quest").mkdir(parents=True)
            (app / "build").mkdir()
            (app / ".nice-touch-release").touch()
            (app / "VERSION").write_text("test")
            shutil.copyfile(models.__file__, app / "quest/quest_models.py")
            script = Path(__file__).resolve().parents[1] / "install.sh"
            runner = app / "build/evpr-run"
            runner.write_text("#!/bin/bash\nexit 1\n")
            runner.chmod(0o755)
            args = ["bash", str(script), "--models-only", "--firmware-zip", str(update)]
            env = dict(os.environ, HOME=tmp)
            dest = home / ".local/state/nice-touch/quest-models" / name
            dest.mkdir(parents=True)
            installed = dest / model.name
            installed.write_bytes(b"previous")
            failed = subprocess.run(args, env=env, capture_output=True)
            self.assertNotEqual(failed.returncode, 0)
            self.assertIn(b"Checking the model", failed.stdout)
            self.assertEqual(installed.read_bytes(), b"previous")
            runner.write_text('#!/bin/bash\n[[ $(<"$1") == "synthetic model" ]]\n')
            subprocess.run(args, env=env, check=True, capture_output=True)
            self.assertEqual(installed.read_bytes(), model.read_bytes())
            self.assertEqual(installed.stat().st_mode & 0o777, 0o600)
            self.assertFalse(list(dest.parent.glob(".install.*")))

    def test_full_ota(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            update, model, name = self.make_update(root)
            models.extract(str(update), root)
            self.assertTrue(update.is_file())
            dest = root / name
            self.assertEqual((dest / model.name).read_bytes(), model.read_bytes())
            self.assertEqual(json.loads((dest / "source.json").read_text())["build"], "123")

    def test_malformed(self):
        for value in (b"\x80", b"\x0a\x06abc"):
            with self.assertRaises(models.Failure):
                list(models.protobuf(value))
        self.assertEqual(models.described("https://user:pass@host/update.zip?token=secret"), "https://host/update.zip")
