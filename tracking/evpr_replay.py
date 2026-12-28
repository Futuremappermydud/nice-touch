"""Replay a Frame recording through EVPR and compare it with the Frame's own controller tracking.

Takes a recording made by tracking/evpr_capture.cpp (the Frame's four IR cameras plus SteamVR
poses at each frame). Each set of long-exposure frames is resampled into the four views a
Quest 3 would have had at the same head pose ("glacier" 640x512 x2, "canyon" 640x480 x2), using
the Quest's factory calibration and the Frame's, and run through build/evpr-run --batch. The
predicted controller pose is compared with the pose SteamVR reported.

Before that, `check` projects the controller's LEDs into the short-exposure frames. That tests
the whole chain (camera to calibration mapping, head frame, timing) on its own, and picks the
conventions the calibration files leave open.

    python3 tracking/evpr_replay.py check  REC --frame-cal xrservice.json
    python3 tracking/evpr_replay.py replay REC --frame-cal xrservice.json --model model.ptl

    python3 tracking/evpr_replay.py map REC --frame-cal xrservice.json --quest-cal camera_calibration.json

The map command writes the live worker's lookup table. NumPy is the only Python dependency.
"""
import argparse
import itertools
import json
import subprocess
import sys
from pathlib import Path

import numpy as np

DEFAULT_VIEWS = "2013"  # match evpr::Layout, canyon cameras on the outside
ROOT = Path(__file__).resolve().parent.parent
QUEST_CAL = ROOT / "quest-extract/calibration/headset/camera_calibration.json"
CONFIG = ROOT / "steamvr/nice_touch/resources/config"
CONTROL_POINTS = np.array([[0, 0, 0], [.1, 0, 0], [0, .1, 0], [0, 0, .1],
                           [-.0707, -.0707, 0], [-.0707, 0, -.0707], [0, -.0707, -.0707]])


# ------------------------------------------------------------------ images and recordings

def read_pgm(path):
    data = Path(path).read_bytes()
    header, size, maximum, pixels = data.split(b"\n", 3)
    w, h = map(int, size.split())
    if header != b"P5" or maximum != b"255" or len(pixels) != w * h:
        raise ValueError(f"{path}: invalid capture PGM")
    return np.frombuffer(pixels, np.uint8).reshape(h, w)


def write_pgm(path, im):
    Path(path).write_bytes(b"P5\n%d %d\n255\n" % (im.shape[1], im.shape[0]) + np.ascontiguousarray(im, np.uint8).tobytes())


def load_recording(rec):
    frames = {}
    for line in (rec / "frames.csv").read_text().splitlines()[1:]:
        node, seq, ts, age, w, h, mean, mx = line.split(",")
        frames[(node, int(seq))] = dict(node=node, seq=int(seq), ts=int(ts), w=int(w), h=int(h), mean=float(mean),
                                        file=rec / f"{node}-{int(seq):06d}.pgm", poses={})
    for line in (rec / "poses.csv").read_text().splitlines()[1:]:
        f = line.split(",")
        key = (f[0], int(f[1]))
        if key in frames and f[3] == "1":
            m = np.eye(4)
            m[:3, :4] = np.array([float(x) for x in f[4:16]]).reshape(3, 4)
            frames[key]["poses"][int(f[2])] = m
    return sorted(frames.values(), key=lambda f: f["ts"])


def split_exposures(frames):
    """Per camera, frames whose mean is above the midpoint of that camera's means are the long
    (scene) exposures; the rest are the short LED exposures."""
    out = {}
    for node in sorted({f["node"] for f in frames}):
        fs = [f for f in frames if f["node"] == node]
        means = np.array([f["mean"] for f in fs])
        cut = (means.min() + means.max()) / 2
        out[node] = ([f for f in fs if f["mean"] > cut], [f for f in fs if f["mean"] <= cut])
    return out


# ------------------------------------------------------------------ camera models

class FrameCamera:
    """A Frame camera from XRService's calibration: Kannala-Brandt intrinsics, extrinsics in mm in
    the calibration frame."""

    def __init__(self, c, head_from_cal):
        k = next(i for i in c["intrinsics"] if i["cameraModel"] == "kb")
        self.fx, self.fy, self.cx, self.cy = k["fx"], k["fy"], k["cx"], k["cy"]
        self.k = [k["k1"], k["k2"], k["k3"], k["k4"]]
        self.w = c.get("width", 1056)
        self.h = c["height"]
        self.fov = np.radians(c.get("imageCircleDiameterInDeg", 180)) / 2
        head_from_cam = head_from_cal @ transform(c["extrinsics"], .001)
        self.R, self.t = head_from_cam[:3, :3], head_from_cam[:3, 3]

    def project(self, p_head):
        """Head-frame points (N,3) -> pixels (N,2), and whether each is in view."""
        p = (p_head - self.t) @ self.R
        rho = np.hypot(p[:, 0], p[:, 1])
        theta = np.arctan2(rho, p[:, 2])
        t2 = theta * theta
        r = theta * (1 + t2 * (self.k[0] + t2 * (self.k[1] + t2 * (self.k[2] + t2 * self.k[3]))))
        s = np.where(rho > 1e-9, r / np.maximum(rho, 1e-9), 0)
        uv = np.stack([self.fx * s * p[:, 0] + self.cx, self.fy * s * p[:, 1] + self.cy], 1)
        ok = (theta < self.fov) & (uv[:, 0] >= 0) & (uv[:, 1] >= 0) & (uv[:, 0] <= self.w - 1) & (uv[:, 1] <= self.h - 1)
        return uv, ok, theta


class QuestCamera:
    """A Quest 3 camera from its factory calibration (Fisheye62, DeviceFromCamera)."""

    def __init__(self, c, scale=1):
        f, cx, cy = c["Projection"]["Coefficients"]
        self.f, self.cx, self.cy = f / scale, (cx + .5) / scale - .5, (cy + .5) / scale - .5
        distortion = c["Distortion"]
        if distortion.get("Model") != "Fisheye62" or len(distortion["Coefficients"]) != 8:
            raise ValueError("expected Quest Fisheye62 calibration")
        self.k = distortion["Coefficients"][:6]
        self.p = distortion["Coefficients"][6:]
        T = np.array(c["DeviceFromCamera"], float).reshape(4, 4)
        self.R, self.t = T[:3, :3], T[:3, 3]
        self.w, self.h = c["ImageSize"][0] // scale, c["ImageSize"][1] // scale

    def rays(self):
        """Unit rays (H,W,3) in the device frame for every pixel."""
        u, v = np.meshgrid(np.arange(self.w), np.arange(self.h))
        x, y = (u - self.cx) / self.f, (v - self.cy) / self.f
        # Invert Meta's tangential term 2 (p dot r) r + p |r|^2 before
        # solving the radial polynomial. The two coefficients are tiny.
        a, b = x, y
        px, py = self.p
        for _ in range(5):
            r2, dot = a*a + b*b, 2 * (px*a + py*b)
            a, b = x - dot*a - px*r2, y - dot*b - py*r2
        rd = np.hypot(a, b)
        theta = rd.copy()
        for _ in range(20):  # invert theta_d = theta (1 + k0 theta^2 + ... + k5 theta^12)
            t2 = theta * theta
            poly = 1 + t2 * (self.k[0] + t2 * (self.k[1] + t2 * (self.k[2] + t2 * (self.k[3] + t2 * (self.k[4] + t2 * self.k[5])))))
            dpoly = 1 + t2 * (3 * self.k[0] + t2 * (5 * self.k[1] + t2 * (7 * self.k[2] + t2 * (9 * self.k[3] + t2 * (11 * self.k[4] + t2 * 13 * self.k[5])))))
            theta = theta - (theta * poly - rd) / dpoly
        s = np.where(rd > 1e-9, np.sin(theta) / np.maximum(rd, 1e-9), 0)
        d = np.stack([a * s, b * s, np.cos(theta)], -1)
        valid = (theta >= 0) & (theta < np.radians(100)) & (np.abs(theta * poly - rd) < 1e-5)
        return d @ self.R.T, valid


def transform(e, units=1):
    x, z = np.array(e["plus_x"]), np.array(e["plus_z"])
    t = np.eye(4)
    t[:3, :3] = np.stack([x, np.cross(z, x), z], 1)
    t[:3, 3] = np.array(e["position"]) * units
    return t


def frame_rig(args):
    cal = json.loads(Path(args.frame_cal).read_text())
    device = json.loads((args.device_config or Path(args.frame_cal).with_name("device_config.json")).read_text())
    # All extrinsics, including the upper cameras, are relative to slam_right.
    head_from_cal = np.linalg.inv(transform(device["head"])) @ transform(device["cv"]["cad_from_cal"])
    return [FrameCamera(c, head_from_cal) for c in cal["cameras"]]


def device_from_render(right):
    # SteamVR reports the render model. The training points use the factory device origin.
    sign = 1 if right else -1
    w, x, y, z = .90382423, .27627896, -.30992214 * sign, .10353727 * sign
    t = np.eye(4)
    t[:3, :3] = [[1-2*(y*y+z*z), 2*(x*y-w*z), 2*(x*z+w*y)],
                 [2*(x*y+w*z), 1-2*(x*x+z*z), 2*(y*z-w*x)],
                 [2*(x*z-w*y), 2*(y*z+w*x), 1-2*(x*x+y*y)]]
    t[:3, 3] = [.04509 * sign, .04001, -.01954]
    t[:3, 3] += np.array([-.0144 * sign, -.0135248, -.0089])
    return t


def led_model(args):
    if not args.controller_cal:
        cal = json.loads((CONFIG / f"touch_plus_{args.hand}.json").read_text())["lighthouse_config"]
        return np.array(cal["modelPoints"]), np.array(cal["modelNormals"])
    cal = json.loads(args.controller_cal.read_text())["TrackedObject"]
    pts = [cal["ModelPoints"][k] for k in sorted(cal["ModelPoints"], key=lambda k: int(k[5:]))]
    a = np.array(pts, float)
    return a[:, :3], a[:, 3:6] / np.linalg.norm(a[:, 3:6], axis=1, keepdims=True)


def controller_in_head(f, hmd, ctrl, right):
    if hmd not in f["poses"] or ctrl not in f["poses"]:
        return None
    return np.linalg.inv(f["poses"][hmd]) @ f["poses"][ctrl] @ np.linalg.inv(device_from_render(right))


def led_score(frames, cam, hmd, ctrl, right, leds, normals):
    """Mean brightness at the projected LEDs that face the camera, against the frame's mean."""
    hits, n = 0.0, 0
    for f in frames:
        T = controller_in_head(f, hmd, ctrl, right)
        if T is None:
            continue
        p = leds @ T[:3, :3].T + T[:3, 3]
        nrm = normals @ T[:3, :3].T
        facing = np.einsum("ij,ij->i", nrm, cam.t - p) > 0
        uv, ok, _ = cam.project(p)
        ok &= facing
        if ok.sum() < 3:
            continue
        im = read_pgm(f["file"]).astype(np.float32)
        # Brightest pixel within 3 px of each projected LED.
        vals = []
        for (u, v) in uv[ok]:
            u, v = int(round(u)), int(round(v))
            vals.append(im[max(v - 3, 0):v + 4, max(u - 3, 0):u + 4].max())
        hits += np.mean(vals) - im.mean()
        n += 1
    return hits / max(n, 1), n


def find_devices(frames):
    """HMD is device 0; the controller is the other device with the most valid poses."""
    counts = {}
    for f in frames:
        for d in f["poses"]:
            counts[d] = counts.get(d, 0) + 1
    others = sorted((c, d) for d, c in counts.items() if d != 0)
    if not others:
        sys.exit("the recording has no tracked controller pose")
    if len(others) > 1:
        sys.exit("multiple devices in recording, select a Touch Plus with --controller INDEX")
    return 0, others[-1][1]


def check(args):
    frames = load_recording(Path(args.recording))
    hmd, ctrl = (0, args.controller) if args.controller else find_devices(frames)
    exposures = split_exposures(frames)
    leds, normals = led_model(args)
    rig = frame_rig(args)
    nodes = sorted(exposures)
    if len(nodes) != 4 or len(rig) != 4:
        sys.exit("expected the four tracking cameras")
    scores, thresholds = {}, {}
    for node, (long, short) in exposures.items():
        if not long or not short:
            sys.exit(f"{node}: missing long or short exposures")
        thresholds[node] = (min(f["mean"] for f in long) + max(f["mean"] for f in short)) / 2
        for k, cam in enumerate(rig):
            if (cam.w, cam.h) == (short[0]["w"], short[0]["h"]):
                scores[node, k] = led_score(short[::max(1, len(short)//40)], cam, hmd, ctrl,
                                             args.hand == "right", leds, normals)
    # A maximum-weight one-to-one assignment. An upper camera may never see a given hand.
    choices = [(sum(scores[n, k][0] for n, k in zip(nodes, perm)), perm)
               for perm in itertools.permutations(range(4)) if all((n, k) in scores for n, k in zip(nodes, perm))]
    if not choices:
        sys.exit("capture sizes do not match calibration")
    choices.sort(reverse=True)
    score, order = choices[0]
    for n, k in zip(nodes, order):
        print(f"{n} -> camera {k}, LED contrast and frame count {scores[n, k]}")
    if score <= 0 or (len(choices) > 1 and choices[1][0] == score):
        sys.exit("ambiguous camera order, record with visible LEDs across both sides")
    choice = dict(cameras=dict(zip(nodes, order)), thresholds=thresholds)
    (Path(args.recording) / "geometry.json").write_text(json.dumps(choice, indent=2) + "\n")
    print("chosen:", choice)


def quest_views(quest_cal):
    cams = quest_cal["CameraCalibration"]
    return [QuestCamera(cams[0], 2), QuestCamera(cams[1], 2), QuestCamera(cams[2]), QuestCamera(cams[3])]


def projection(view, depth, rig):
    """Map each virtual pixel to the Frame camera closest to its optical axis."""
    rays, valid = view.rays()
    points = (view.t + rays * depth).reshape(-1, 3)
    best = np.full(len(points), np.inf)
    # Global pixel offset in 22 bits, two 5-bit bilinear fractions. All ones means black.
    table = np.full(len(points), 0xffffffff, dtype="<u4")
    base = 0
    for cam in rig:
        uv, ok, theta = cam.project(points)
        take = ok & valid.ravel() & (theta < best)
        best[take] = theta[take]
        u, v = np.minimum(np.rint(uv[take] * 32).astype(int), [(cam.w-1)*32-1, (cam.h-1)*32-1]).T
        index = base + (v >> 5) * cam.w + (u >> 5)
        table[take] = (index << 10) | ((v & 31) << 5) | (u & 31)
        base += cam.w * cam.h
    if base >= 1 << 22:
        raise ValueError("camera rig too large")
    return table.reshape(view.h, view.w)


def make_map(args):
    rec = Path(args.recording)
    geo = json.loads((rec / "geometry.json").read_text())
    rig = frame_rig(args)
    nodes = {v: k for k, v in geo["cameras"].items()}
    if sorted(nodes) != list(range(4)) or len(rig) != 4:
        sys.exit("expected a one-to-one four-camera mapping")
    cameras = [[nodes[k], cam.w, cam.h, geo["thresholds"][nodes[k]]] for k, cam in enumerate(rig)]
    views = quest_views(json.loads(args.quest_cal.read_text()))
    with (rec / "evpr.map.tmp").open("wb") as out:
        layout = dict(mirror=args.mirror, stem_mirror=args.stem_mirror, s2_plain=args.s2_plain,
                      canyon_top=args.canyon_top, views=list(map(int, args.views)))
        out.write((json.dumps(dict(version=1, cameras=cameras, gain=args.gain, layout=layout)) + "\n").encode())
        for view in views:
            projection(view, args.depth, rig).tofile(out)
    (rec / "evpr.map.tmp").replace(rec / "evpr.map")
    print(rec / "evpr.map")


def render(table, images, gain):
    # Same fixed-point bilinear interpolation as evpr/live.h.
    out = np.zeros(table.shape, np.float32)
    index, base = table >> 10, 0
    for im in images:
        take = (index >= base) & (index < base + im.size)
        i = index[take] - base
        u, v = table[take] & 31, (table[take] >> 5) & 31
        w, a = im.shape[1], im.ravel()
        out[take] = ((a[i]*(32-u) + a[i+1]*u)*(32-v) + (a[i+w]*(32-u) + a[i+w+1]*u)*v) / 1024
        base += im.size
    return np.clip(out * gain + .5, 0, 255).astype(np.uint8)


def align(points):
    """Rigid fit of the control points onto `points` (Kabsch): rotation, translation, rms."""
    a, b = CONTROL_POINTS, points
    ca, cb = a.mean(0), b.mean(0)
    u, _, vt = np.linalg.svd((a - ca).T @ (b - cb))
    d = np.sign(np.linalg.det(vt.T @ u.T))
    R = vt.T @ np.diag([1, 1, d]) @ u.T
    t = cb - R @ ca
    rms = np.sqrt(((a @ R.T + t - b) ** 2).sum(1).mean())
    return R, t, rms


def angle(R):
    return np.degrees(np.arccos(np.clip((np.trace(R) - 1) / 2, -1, 1)))


def inference_layouts(args):
    base = (args.mirror, args.stem_mirror, args.s2_plain, args.canyon_top, args.views)
    variants = [base]
    if args.sweep:
        for i, values in enumerate([(False, True), (False, True), (0, 16, 31), (0, 4, 8),
                                    (DEFAULT_VIEWS, "2103", "3012", "3102", "0123")]):
            variants.extend(base[:i] + (v,) + base[i+1:] for v in values if v != base[i])
        variants.append((not base[0], not base[1], *base[2:]))
    for mirror, stem, plain, top, views in variants:
        options = ["--mirror"] * mirror + ["--no-stem-mirror"] * (not stem)
        if plain:
            options.extend(["--s2-plain", str(plain)])
        if top != 4:
            options.extend(["--canyon-top", str(top)])
        if views != DEFAULT_VIEWS:
            options.extend(["--views", views])
        yield options


def replay_poses(frame, controllers):
    """Use both orientations when available, as the live worker does."""
    return {right: controller_in_head(frame, 0, index, right)
            for right, index in controllers.items() if 0 in frame["poses"] and index in frame["poses"]}


def summarize(predictions, truth, right, layout):
    pos, ang, rms, sd = [], [], [], []
    for result, poses in zip(predictions, truth):
        if right not in poses:
            continue
        T = poses[right]
        points, deviations = result[:, int(right)]
        R, t, r = align(points)
        pos.append(np.linalg.norm(t - T[:3, 3]))
        ang.append(angle(R.T @ T[:3, :3]))
        rms.append(r)
        sd.append(np.sqrt(np.mean(deviations**2)))  # same RMS as evpr::Measure
    hand = "right" if right else "left"
    if not pos:
        sys.exit(f"no synchronized poses for {hand} controller")
    pos = np.array(pos) * 1000
    print(f"{' '.join(layout) or 'default':24s} {hand:5s} n={len(pos)}  position error median {np.median(pos):6.1f} mm  p90 {np.percentile(pos, 90):6.1f}"
          f"   rotation median {np.median(ang):5.1f} deg  p90 {np.percentile(ang, 90):5.1f}"
          f"   fit rms {np.median(rms) * 1000:4.1f} mm   sigma {np.median(sd) * 1000:4.1f} mm")


def replay(args):
    rec = Path(args.recording)
    geo = json.loads((rec / "geometry.json").read_text())
    rig = frame_rig(args)
    frames = load_recording(rec)
    if args.controllers:
        controllers = dict(zip((False, True), args.controllers))
    else:
        controllers = {args.hand == "right": args.controller or find_devices(frames)[1]}
    exposures = split_exposures(frames)
    views = quest_views(json.loads(args.quest_cal.read_text()))
    tables = [projection(v, args.depth, rig) for v in views]
    out = rec / "evpr"
    out.mkdir(exist_ok=True)

    # Group long exposures across cameras by time; use the pose of the group's first frame.
    anchor_node = max(exposures, key=lambda n: len(exposures[n][0]))
    groups = []
    for f in exposures[anchor_node][0][::args.step]:
        group = {geo["cameras"][f["node"]]: f}
        for node, (long, _) in exposures.items():
            if node == anchor_node or not long:
                continue
            g = min(long, key=lambda x: abs(x["ts"] - f["ts"]))
            if abs(g["ts"] - f["ts"]) < 8e6:
                group[geo["cameras"][node]] = g
        poses = replay_poses(f, controllers)
        if (poses and set(group) == set(range(4)) and
                max(g["ts"] for g in group.values()) - min(g["ts"] for g in group.values()) <= 8e6):
            groups.append((group, poses))
    print(f"{len(groups)} frame sets with a tracked controller")

    if not groups:
        sys.exit("no synchronized four-camera sets with a tracked controller")
    lines, truth = [], []
    for n, (group, poses) in enumerate(groups):
        images = [read_pgm(group[k]["file"]) for k in range(4)]
        names = []
        for i, table in enumerate(tables):
            im = render(table, images, args.gain)
            name = out / f"{n:05d}-{'gc'[i // 2]}{i % 2}.pgm"
            write_pgm(name, im)
            names.append(str(name))
        orientations = [[1, 0, 0, 0, 1, 0]] * 2
        for right, T in poses.items():
            orientations[int(right)] = T[:2, :3].ravel().tolist()
        lines.append(" ".join([json.dumps(name, ensure_ascii=False) for name in names] +
                              [f"{x:.6f}" for hand in orientations for x in hand]))
        truth.append(poses)
    (out / "batch.txt").write_text("\n".join(lines) + "\n")
    if args.render_only:
        return

    for layout in inference_layouts(args):
        run = subprocess.run([str(ROOT / "build/evpr-run"), args.model, "--batch", str(out / "batch.txt")] + layout,
                             capture_output=True, text=True, check=True)
        rows = run.stdout.splitlines()
        if len(rows) != len(truth):
            sys.exit("missing inference results")
        predictions = np.array([row.split() for row in rows], float).reshape(len(rows), 2, 2, 7, 3)
        if not np.isfinite(predictions).all():
            sys.exit("nonfinite inference results")
        for right in controllers:
            summarize(predictions, truth, right, layout)


def main():
    p = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    sub = p.add_subparsers(dest="cmd", required=True)
    for name in ("check", "replay", "map"):
        s = sub.add_parser(name)
        s.add_argument("recording")
        s.add_argument("--frame-cal", required=True, help="the Frame's xrservice.json calibration")
        s.add_argument("--device-config", type=Path, help="default device_config.json beside xrservice.json")
        if name != "map":
            s.add_argument("--controller", type=int, help="SteamVR device index")
            s.add_argument("--hand", choices=["left", "right"], help="single controller hand (default right)")
        if name == "check":
            s.add_argument("--controller-cal", type=Path)
        else:
            s.add_argument("--quest-cal", type=Path, default=QUEST_CAL)
            s.add_argument("--depth", type=float, default=.35)
            s.add_argument("--gain", type=float, default=1.0)
            s.add_argument("--mirror", action="store_true")
            s.add_argument("--stem-mirror", action=argparse.BooleanOptionalAction, default=True)
            s.add_argument("--canyon-top", type=int, choices=range(9), default=4)
            s.add_argument("--s2-plain", type=int, choices=range(32), default=0)
            s.add_argument("--views", default=DEFAULT_VIEWS)
        if name == "replay":
            s.add_argument("--controllers", nargs=2, type=int, metavar=("LEFT", "RIGHT"),
                           help="replay both hands together using their SteamVR device indices")
            s.add_argument("--model", required=True)
            s.add_argument("--step", type=int, default=1, help="use every Nth frame set")
            s.add_argument("--sweep", action="store_true", help="also try the unsettled layout variants")
            s.add_argument("--render-only", action="store_true")
    args = p.parse_args()
    if getattr(args, "controllers", None):
        if args.controller is not None or args.hand or min(args.controllers) <= 0 or len(set(args.controllers)) != 2:
            p.error("--controllers requires distinct positive left and right indices, without --controller or --hand")
    if args.cmd != "map":
        args.hand = args.hand or "right"
    if sorted(getattr(args, "views", "0123")) != list("0123"):
        p.error("--views must be a permutation of 0123")
    if not (0 < getattr(args, "gain", 1) <= 32 and .1 <= getattr(args, "depth", 1) <= 2 and getattr(args, "step", 1) > 0):
        p.error("expected gain in (0, 32], depth in [0.1, 2] and a positive step")
    {"check": check, "replay": replay, "map": make_map}[args.cmd](args)


if __name__ == "__main__":
    main()
