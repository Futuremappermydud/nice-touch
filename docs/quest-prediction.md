# Quest 3 pose prediction

These findings are scoped to Quest 3 build `52433670036000520`. They come from the headset’s live tracking dump and disassembly of its installed binaries. There are two places where prediction occurs.

| Stage | What it predicts | Evidence |
| --- | --- | --- |
| Tracking estimator | The state at a sensor or camera timestamp, including a pose prior for Constellation LED matching | `libtrackingengines.so` contains `EkfEstimator`, `DualHybridEkfEstimator`, IMU preintegration, and `PosePredictionForMatching`. The live service used `HybridTrackingPipeline` and registered the controller with Constellation |
| Runtime tracking client | The pose at the time a consumer asks for it, using timestamped tracking states | `/system_ext/lib64/libtrackingserviceclients.so` contains historical interpolation and separate headset and controller extrapolation paths |

In OpenXR, `xrWaitFrame` supplies a predicted display timestamp and `xrLocateSpace` accepts the requested timestamp. Those API semantics explain why the extrapolator receives a time. The equations below came from the Quest binary. [OpenXR specification](https://registry.khronos.org/OpenXR/specs/1.1/man/html/xrLocateSpace.html)

## Touch Plus extrapolation

The controller client finds surrounding samples for historical interpolation. For a future query, one path takes the most recent tracking state and computes the interval between that sample and the requested time. That entry point rejects intervals over **200 ms**. This is the stale-query limit in the inspected client path. The usual render prediction interval depends on the timestamps supplied by the runtime.

The generic controller predictor has device-family and tracking-status branches. In the motion-scaled branch, `v` is the linear velocity, `ω` the angular velocity, and `dt` the requested time interval in seconds.

```text
h = dt × min(1, 2.75 × (norm(ω) + 5 × norm(v)))
rotation increment = SO(3) exponential of (ω × h)
```

The code composes the rotation increment with the sample orientation and normalizes the quaternion. A position-enabled branch applies a displacement of `v × w_v(h) + a × w_a(h)`, where `a` is the linear acceleration after its magnitude is limited to 140. Its short-horizon coefficients are close to constant-acceleration integration. The same helper uses fitted weights at longer intervals.

| Effective time `h` in seconds | `w_v(h)` | `w_a(h)` |
| --- | --- | --- |
| `0 ≤ h < 0.026` | `0.9879h` | `0.49915h²` |
| `0.026 ≤ h < 0.2` | `−0.002239 + 1.142h − 2.616h²` | `0.0002635 + 0.00226h + 0.02242h²` |

Other branches include rotation without position advancement, constant-velocity position, and a device-family-specific translation path. The disassembly establishes these branches and the math above. A live motion trace selecting the exact branch for every Touch Plus tracking state, including occlusion and reacquisition, has yet to be captured.

## Headset extrapolation

The inspected headset client uses the requested time minus the tracking sample time. It applies the same damped integration helper to the linear and angular state, with different parameter values. The linear displacement adds to position. The angular displacement becomes a rotation increment through the same SO(3) helper used by the controller path.

The helper always adds velocity times `dt`. Above its motion threshold, it adds an acceleration term with a Gaussian falloff. In the expression below, `u` is the supplied linear or angular velocity, `a` is the corresponding acceleration, and `T` is the time scale for that component.

```text
r = dt / T
displacement = u × dt + a × (T² / 2) × (exp(−r²) − 1 + √π × r × erf(r))
```

The binary approximates `erf` with a polynomial in `1 / (1 + 0.47047r)`. The recovered time scales are **37 ms for translation** and **8 ms for rotation**. Both calls pass `0.02` as the velocity magnitude threshold for adding acceleration. The acceleration contribution behaves approximately like `½a·dt²` near zero time and grows more slowly at longer horizons. The live dump showed `oculus_shared_vision.oculus_rotation_extrapolation_model_version=1`. The VIO estimator’s separate IMU state-prediction classes include `VegaStatePredictor` and `StateFromImuPredictor`.

## Hand tracking

The client also contains a distinct `HandPosePrediction` path. Its diagnostic strings and configuration keys show separate velocity filtering and extrapolation for root position, root rotation, and joint angles. It bounds extrapolation when a raw sample is stale and resets prediction state after a large sample gap. The active hand-prediction defaults were not measured.

## Reproduce the disassembly

The [tracking extraction commands](quest-tracking.md#pull-binaries-and-model-assets) get the client library. Its SHA-256 for this build is `0d326f487ef9977f5797ef5e630ab242f1a074b29ce01cb57c3c7f382ef6c165`. The binary is stripped, so use addresses rather than LLVM’s nearest exported-symbol labels. These are ELF virtual addresses for this exact image.

| Address or range | Evidence |
| --- | --- |
| `0xa9284`–`0xa9540` | Controller client selects historical or future state paths |
| `0xb104c`–`0xb1394` | Controller extrapolation entry point, time check, and call to the predictor |
| `0x30484` | Controller upper interval limit, float `0.2` |
| `0xb40fc`–`0xb469c` | Device/status dispatch, motion scaling, bounded acceleration, and quaternion update |
| `0xdb704` → `0xdbba4` → `0xdc020` → `0xdd23c` | Headset client converts the timestamp and predicts linear and angular displacements |
| `0x273e0` and `0xdbbcc`–`0xdbbdc` | Headset parameters `0.037`, `0.008`, and `0.02` for both thresholds |
| `0xdcfe4`–`0xdd100` | Headset displacement helper, including `exp` and the error-function approximation |

```bash
client=quest-extract/tracking/runtime/libtrackingserviceclients.so
llvm-objdump -d --no-show-raw-insn --start-address=0xb40fc --stop-address=0xb469c "$client"
llvm-objdump -d --no-show-raw-insn --start-address=0xdcfe4 --stop-address=0xdd100 "$client"
adb shell 'dumpsys -t 6 tracking' | grep -E \
    'HybridTrackingPipeline|rotation_extrapolation_model_version|hybrid.enable_imu_only_tracker'
```
