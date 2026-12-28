"""Build the controller config XRService gets for a Touch Plus, from the Quest calibration.

The output follows the Frame controller's device JSON (see docs/xrservice-controller-queues.md):
metres, model frame = the Touch Plus controller frame (+X right, +Y up, -Z forward), which is
also the frame the service sends IMU samples in. So `imu` is the identity rotation at
ImuPosition, and `head` is the identity at the model origin.

    python3 tracking/make_controller_config.py quest-extract/calibration/controller/right.json \
        --role right_hand > steamvr/nice_touch/resources/config/touch_plus_right.json
"""
import argparse
import json
import math
import sys
from pathlib import Path


def unit(v):
    n = math.sqrt(sum(c * c for c in v))
    return [c / n for c in v]


def main() -> None:
    p = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    p.add_argument("calibration", type=Path, help="Quest controller calibration JSON (right.json / left.json)")
    p.add_argument("--serial", default="@SERIAL@", help="default: fill from the paired controller at runtime")
    p.add_argument("--role", choices=("left_hand", "right_hand"), required=True)
    p.add_argument("--model-number", default=None)
    args = p.parse_args()

    cal = json.loads(args.calibration.read_text())["TrackedObject"]
    points = [cal["ModelPoints"][k] for k in sorted(cal["ModelPoints"], key=lambda k: int(k[5:]))]
    model = args.model_number or ("Touch_Plus_Right" if args.role == "right_hand" else "Touch_Plus_Left")
    identity = {"plus_x": [1, 0, 0], "plus_z": [0, 0, 1]}
    config = {
        "device_class": "controller",
        "device_serial_number": args.serial,
        "head": {**identity, "position": [0, 0, 0]},
        "imu": {**identity, "position": cal["ImuPosition"]},
        "lighthouse_config": {
            "modelPoints": [pt[0:3] for pt in points],
            "modelNormals": [unit(pt[3:6]) for pt in points],
        },
        "manufacturer": "Oculus",
        "model_number": model,
        "revision": 1,
        "tracked_controller_role": args.role,
    }
    json.dump(config, sys.stdout, indent=2)
    sys.stdout.write("\n")


if __name__ == "__main__":
    main()
