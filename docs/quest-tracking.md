# Quest 3 calibration and tracking

These findings come from the connected Quest 3 (`eureka`), build `52433670036000520`. The controller calibration identifies Touch Plus as `Ruby`. The local extract is under `quest-extract/`, which Git ignores. The raw files contain device-specific calibration and identifiers.

## Controller calibration

The Quest stores factory controller calibration under `/persist/controllercal/` and its runtime copies under `/data/vendor/misc/sensors/controllercal/`. Each directory names the records by controller UUID. `/persist/controller_uuid_left.txt` and `/persist/controller_uuid_right.txt` identify the two files on this headset. Each controller’s factory record and runtime record matched byte for byte.

The four records were 8,168 bytes each. The first eight bytes are two little-endian 32-bit words. Both controllers had `8160` for the payload size and zero for the reserved word. The payload is UTF-8 JSON padded with zero bytes. The decoder checks the length and parses the JSON.

| JSON field | Observed contents |
| --- | --- |
| `Device` | Build type, device type, and serial number |
| `TrackedObject.AccCalibration` | 12 accelerometer calibration values |
| `TrackedObject.GyroCalibration` | 12 gyroscope calibration values |
| `TrackedObject.ImuPosition` | Three position components |
| `TrackedObject.Lensing` | One lensing model |
| `TrackedObject.ModelPoints` | Eight LED model points, each with nine values |

The first three values of each LED entry are its position and the next three are its normal. The binary uses both LED positions and normals during tracking. The exact interpretation of the final three values and the IMU matrix layout remains unverified.

### Pull and decode

Run from the repository root with the Quest attached over ADB. The runtime copies and online calibration were pulled using the existing root ADB shell.

```bash
export LC_ALL=C
umask 077
out=quest-extract/calibration/controller
mkdir -p "$out"
for hand in left right; do
    id=$(adb exec-out cat "/persist/controller_uuid_${hand}.txt" | tr -d '[:space:]')
    id=${id#0x}
    if ! printf '%s\n' "$id" | grep -Eq '^[[:xdigit:]]{16}$'; then
        printf 'Unexpected controller UUID for %s\n' "$hand" >&2
        exit 1
    fi
    adb pull "/persist/controllercal/$id" "$out/$hand.factory.bin" || exit
    adb pull "/data/vendor/misc/sensors/controllercal/$id" "$out/$hand.runtime.bin" || exit
    cmp "$out/$hand.factory.bin" "$out/$hand.runtime.bin" || exit
    python3 quest/decode_controller_calibration.py "$out/$hand.runtime.bin" \
        > "$out/$hand.json" || exit
done
```

The local JSON outputs are `quest-extract/calibration/controller/left.json` and `quest-extract/calibration/controller/right.json`. If factory and runtime records differ on another dump, decode both and retain their provenance.

## Headset calibration

| Device path | Contents |
| --- | --- |
| `/persist/calibration/camera_calibration.json` | Factory calibration for six headset cameras |
| `/persist/calibration/imu_calibration.json` | Headset accelerometer and gyroscope calibration and the device-from-IMU transform |
| `/persist/calibration/mag_calibration.json` | Magnetometer offset and rectification matrix |
| `/persist/calibration/rgb_calibration.json` | RGB sensor calibration and multi-camera gain data |
| `/persist/calibration/online/` | The online record on this unit is JSON with both camera and IMU calibration |

```bash
umask 077
out=quest-extract/calibration/headset
mkdir -p "$out"
for file in camera imu mag rgb; do
    adb pull "/persist/calibration/${file}_calibration.json" "$out/" || exit
done
adb pull /persist/calibration/online "$out/online"
```

The initial pull saved the single online record as `quest-extract/calibration/headset/online-calibration.json`.

## Tracking pipeline

The Quest’s running process was `/odm/bin/trackingservice`. The process loaded `/odm/lib64/libtrackingengines.so` and exposed `oculus.internal.tracking.IControllerTrackingService/default`. Its live dump showed `HybridTrackingPipeline` registering cameras and adding the right controller as a Constellation tracked object. The process mapped `ConstellationTrackingStream`, `ControllerTrackingCompositeStream`, and per-hand controller streams.

The tracking engine contains camera registration, IR blob detectors, LED-to-image matching with pose priors, IMU correction, pose fusion, and controller motion models. Named motion models include at-rest, out-of-field-of-view rotation, and near-head movement. Diagnostic strings describe holding the last known 6DoF pose for a stationary controller that lost position tracking. These strings describe supported behavior. The live dump confirms the hybrid pipeline and Constellation registration. See [pose prediction](quest-prediction.md) for the split between estimator prediction and runtime extrapolation.

The shipped tracking configuration sets `nice_constellation = "ruby"`. The build has these model assets under `/odm/etc/input_tracking/runtime/eureka/ruby/`.

| Model family | Files bundled with the headset |
| --- | --- |
| Direct pose regression | `direct_pose_regression/release/dpr_executorch_boltnn_final.pte` and `dpr_torchscript_boltnn_qnn_lite_final.pt` |
| Extended-volume pose regression | `extended_volume_pose_regression/{release,experimental}/torchscript_boltnn/model.ptl`. The two files had identical SHA-256 hashes |
| IMU-only tracker | `imu_only_tracker/release/{left,right}_imuml_torchscript_boltnn_lite_final.pt` |

The live dump reported `input_tracking.hybrid.enable_imu_only_tracker=0` and selected the release directory for extended-volume pose regression. It also reported the direct-pose override `direct_pose_regression/f686360648`. That directory was not located in the inspected firmware and tracking data paths, so the bundled direct-pose files cannot be identified as the active model from this evidence.

### Pull binaries and model assets

```bash
umask 077
out=quest-extract/tracking
mkdir -p "$out/bin" "$out/etc" "$out/lib64" "$out/runtime"
adb pull /odm/bin/trackingservice "$out/bin/"
adb pull /odm/etc/trackingservice.cfg "$out/etc/"
adb pull /odm/lib64/libhzos_trackingclient_internal.meta.so "$out/lib64/"
adb pull /odm/lib64/libhzos_trackinghost.meta.so "$out/lib64/"
adb pull /odm/lib64/libtrackingengines.so "$out/lib64/"
adb pull /system_ext/lib64/libheadtracker.oculus.so "$out/runtime/"
adb pull /system_ext/lib64/libtrackingserviceclients.so "$out/runtime/"
adb pull /system_ext/lib64/libmrengine.so "$out/runtime/"
adb pull /odm/etc/input_tracking/runtime/eureka/ruby "$out/ruby"
```

The initial workspace already had `libtrackingengines.so`, `libhzos_trackinghost.meta.so`, and `libmrengine.so`; they now sit in `quest-extract/tracking/lib64/` and `quest-extract/tracking/runtime/`. The first two matched the copies on the headset. These are extracted Android binaries and model files. Reusing them would require reproducing their runtime interfaces and inputs.

### Check the running pipeline

```bash
adb shell 'dumpsys -t 6 tracking' | grep -E \
    'HybridTrackingPipeline|ControllerTrackingGlue|input_tracking.hybrid.enable_imu_only_tracker|model_relative_directory'
```

## When the LEDs are not visible

These findings come from static analysis of `libtrackingengines.so` from the same build. The library is stripped. Classes were located through their RTTI names and vtables (`.data.rel.ro` stores plain pointers because the library uses RELR relocations). The parameter values are compiled into a settings builder at `0xab0610` and have not been decoded.

### Controller in camera view, LEDs facing away: image regression

The extended-volume pose regression model (EVPR, `ruby/extended_volume_pose_regression/release`) does not use LED blobs. Its TorchScript source (`ControllerWithAvgPoolInference`) takes whole images from two camera groups, `glacier` (2×1×512×640) and `canyon` (2×1×480×640), shrinks them to 160×128, and adds the controller's IMU orientation relative to the headset, `R_HmdDevice_Device_input` (1×2×6). There is no camera calibration input, so it has probably learned the Quest 3's camera layout. It outputs 3D control points on the controller in the headset frame, `points_in_HmdDevice`, with a per-point standard deviation. A Procrustes alignment of the points (`ControlPointAlignment`) gives `T_HmdDevice_Device`. The tracker adds the result as a pose measurement and marks it invalid when its covariance is bad (`EVPR pose measurement has bad covariance`). The exporter's build rule is `hand_detection/scripts/dpe/lib:model_exporter_handbody`.

### Getting the model from your own Quest update

For the Frame installer, see [local and HTTPS firmware options](evpr.md#install-or-upgrade). The following commands are for developers using the extractor directly.

Nice Touch doesn't include Meta's model. [`quest/quest_models.py`](../quest/quest_models.py) copies it out of a Quest 3 OTA update that you supply, as UmeFrame does for hand tracking. It accepts a full update zip, the zip's `payload.bin` or an ODM image, as a file or an HTTP(S) URL:

```bash
python3 -m quest.quest_models q3_53145330037100520.zip
python3 -m quest.quest_models 'https://…/q3_53145330037100520.zip'
```

It decompresses only the blocks of the ODM partition's ext4 filesystem that lead to the model. From a server that accepts range requests it reads about 14 MB of a 1.35 GB update. Otherwise it downloads the whole zip to a temporary file first. Incremental updates and EROFS ODM images aren't supported. It writes `~/.local/state/nice-touch/quest-models/extended_volume_pose_regression/model.ptl` and a `source.json` with the build, the source (a URL without its query) and the SHA-256. A hash not seen before is still copied and is reported as unchecked. Builds `52433670036000520` and `53145330037100520` have the same model, `7c26eb59…`. Keep the output private; it holds Meta's weights.

[Running the model](evpr.md) describes how Nice Touch decodes it and runs it, on the CPU or on the Frame's CDSP through Hexecutor. The optional camera worker supplies position estimates to the driver during optical dropouts. See [setup and validation](evpr.md#trying-extended-volume-tracking-on-the-frame).

### Controller out of view: motion models

Each hand has a set of motion models. They share one vtable layout, with the main update method in slot 2:

| Model | vtable | Update | What it does |
| --- | --- | --- | --- |
| `BehindBack` | `0x27ab3f0` | `0x1326be0` | Holds the controller at `controllerBbs.lastReliablePositionInHmd`, its last reliable position in the headset frame, transformed by the current head pose. The controller stays fixed relative to the head. Entry depends on the time since the last reliable fix and how far the head has moved since then. Settings: `covarianceForEntrance`, `covarianceForBehindCheck`, `maxAccelRatio`, `maxCovarianceRatioForExitTorso`, `maxCovarianceRatioForExitOther` |
| `OutOfFoVRotation` | `0x27ab448` | `0x1328240` | Starts from `controllerBbs.lastReliablePositionInWorld`. While active, it places the controller with a torso-relative pivot model (`T_worldFromTorso`, `pivotPosInTorso`, `R_controllerFromElbow`, `controllerPosInElbow`), so rotating the controller swings it about the pivot. A transition phase blends from the previous pose into the model pose |
| `NearHeadMoving` | `0x27ab230` | `0x7e6780` | Same structure with an elbow model (`elbowPosInTorso`) |
| `WaistSide` | `0x27ab4f8` | `0x7e4e60` | Not decoded |
| `AtRest` | `0x27ab0b8` | `0x131f7f0` | Stationary controller. A controller that stops while tracked has its 6DoF pose locked ("Locking 6DoF pose … stationary for {:.2f} seconds"), and one that loses tracking while stationary keeps its last 6DoF pose |
| `HandOverHand`, `FaceDownWobbling` | `0x27ab288`, `0x27ab4a0` | `0x1322ef0`, `0x132a6d0` | Not decoded |

A separate per-controller state machine (`0x121e0d0`, `0x1224600`) classifies whether the controller is static, loosely static, swinging on its lanyard, or wobbling face down, using button touches and motion. A controller that loses tracking while swinging on its lanyard is hidden: all its tracking flags are cleared.

### Reacquisition

When tracking returns, the output moves from the guessed pose to the tracked pose instead of snapping. The transition velocity (`0x7e62c0`) points along the gap `g` with speed `max(clamp(|g|·gain, v_min, v_max), |g|)` per second. The speed is proportional to the gap and clamped, but always fast enough to close the gap within a second. The log line `Reacquired device {} … jump distance {:.3f} m, behaviorType was {}` reports the gap.

### Other fallbacks

`input_tracking.hybrid.enable_imu_only_tracker` was 0 on the inspected headset, so the bundled IMU-only network (`ruby/imu_only_tracker`) did not run. The function at `0x73fc80` logs "Lost position tracking, waiting for 6DoF reset" and requests a "3dof fallback pose" after a duration threshold.
