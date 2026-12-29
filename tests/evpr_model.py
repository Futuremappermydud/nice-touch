"""Optional image-path regression with a private Quest model and calibration.

Run from the repository root with python3 -m tests.evpr_model MODEL CAMERA_CALIBRATION.
The generated scenes test direction of motion, not tracking accuracy on a headset.
"""
import argparse
import itertools
import json
from pathlib import Path
import subprocess
import tempfile

import numpy as np

from tracking import evpr_replay as replay


def render(rays, origin, hands):
    """Coarse sleeves, hands and controllers on a uniform background."""
    image = np.full(rays.shape[:2], 100, np.uint8)

    def sphere(center, radius, value):
        offset = center - origin
        image[rays @ offset > np.sqrt(offset @ offset - radius**2)] = value

    for sign, p in zip((-1, 1), hands):
        elbow = np.array([.24 * sign, -.42, .04])
        for point in np.linspace(elbow, p, 15):
            sphere(point, .046, 50)
        sphere(p + [.015 * sign, -.035, .025], .055, 145)
        sphere(p, .042, 214)
        sphere(p + [0, .014, 0], .033, 250)
        sphere(p + [0, .02, .015], .012, 55)
    return image


def check(model, calibration, directory):
    right = np.array(list(itertools.product([.12, .28, .48], [-.36, -.12, .06], [-.22, -.51])))
    left = np.random.default_rng(32).permutation(right) * [-1, 1, 1]
    hands = np.stack([left, right], axis=1)
    cameras = replay.quest_views(json.loads(calibration.read_text()))
    rotations = [replay.device_from_render(hand)[:3, :3].T[:2] for hand in (False, True)]
    orientation = " ".join(map(str, np.ravel(rotations)))
    names = [[] for _ in hands]
    for i, camera in enumerate(cameras):
        rays, _ = camera.rays()
        for n, pair in enumerate(hands):
            path = directory / f"{n}-{i}.pgm"
            replay.write_pgm(path, render(rays, camera.t, pair))
            names[n].append(json.dumps(str(path), ensure_ascii=False))
    batch = directory / "scenes.txt"
    batch.write_text("".join(" ".join(paths) + " " + orientation + "\n" for paths in names))
    for layout in ([], ["--views", "0123"]):
        result = subprocess.check_output([replay.ROOT / "build/evpr-run", model, "--batch", batch, *layout], text=True)
        tensors = np.fromstring(result, sep=" ").reshape(len(hands), 2, 2, 7, 3)
        if not np.isfinite(tensors).all():
            raise ValueError("nonfinite model output")
        origins = tensors[:, 0, :, 0, :]
        errors = np.median(np.linalg.norm(origins - hands, axis=2), axis=0)
        print(" ".join(layout) or "default", "median synthetic origin error (m)", errors)
        if not layout:
            baseline = errors
            for h in (0, 1):
                correlations = np.diag(np.corrcoef(hands[:, h].T, origins[:, h].T)[:3, 3:])
                print(("left", "right")[h], "motion correlations (x, y, z)", correlations)
                if not np.all(correlations > [.1, .6, .4]):
                    raise ValueError("predictions no longer follow the synthetic hands")
        elif not np.all(baseline < errors):
            raise ValueError("default layout should outperform the original view order")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("model", type=Path)
    parser.add_argument("calibration", type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="evpr test ") as tmp:
        check(args.model, args.calibration, Path(tmp))
