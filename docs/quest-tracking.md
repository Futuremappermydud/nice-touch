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
