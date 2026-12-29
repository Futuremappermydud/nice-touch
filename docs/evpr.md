# Running Meta's extended-volume model

The Quest tracks a Touch Plus with few visible LEDs using its extended-volume pose regression model (EVPR); see [Quest tracking](quest-tracking.md#controller-in-camera-view-leds-facing-away-image-regression). Nice Touch doesn't ship the model. [`quest/quest_models.py`](../quest/quest_models.py) copies it from a Quest 3 update that the user supplies. [`evpr/evpr.cpp`](../evpr/evpr.cpp) decodes it and runs it on the CPU. [`evpr/hxfg.cpp`](../evpr/hxfg.cpp) can also turn it into a graph for the Frame's CDSP, which runs it through Hexecutor; see [On the Frame's CDSP](#on-the-frames-cdsp).

```bash
python3 -m quest.quest_models q3_53145330037100520.zip
make build/evpr-run
build/evpr-run ~/.local/state/nice-touch/quest-models/extended_volume_pose_regression/model.ptl --report --bench 20
build/evpr-run MODEL.ptl glacier0.pgm glacier1.pgm canyon0.pgm canyon1.pgm   # 640x512, 640x512, 640x480, 640x480
```

Without images, `evpr-run` uses a synthetic scene. That checks the model loads and runs, but doesn't check the predicted pose.

## Trying extended-volume tracking on the Frame

This is an opt-in fallback for [issue #9](https://github.com/Futuremappermydud/nice-touch/issues/9). The normal installation uses XRService and the controller IMU. To try EVPR, you need your own model, a Quest 3 camera calibration, and a short recording to identify the Frame's four cameras. The [four-recording comparison](#four-recording-comparison) shows why the worker is experimental. A small fit residual alone does not show the hand was found.

### Install or upgrade

Use the installer for a release that includes EVPR and restart SteamVR. For a prerelease, use the version-specific command in its release notes. An upgrade installs the tools and the disabled service. Existing pairings, the model and the map live outside the installation and survive updates. An already enabled worker stays enabled.

Use the [single-command installer](../README.md#optional-extended-volume-tracking-experimental) to upgrade and extract the model together. On a Frame that already has this version, run **one** of the commands below as your regular user. Substitute your own path or trusted HTTPS URL.

```bash
# Local full Quest 3 update
bash ~/.local/share/nice-touch/install.sh --models-only --firmware-zip "$HOME/Downloads/quest-3-update.zip"

# Direct download, including signed URLs
bash ~/.local/share/nice-touch/install.sh --models-only --firmware-zip 'https://example.org/q3_53145330037100520.zip'

# Archive base address, as in UmeFrame
bash ~/.local/share/nice-touch/install.sh --models-only --firmware 'https://your-archive.example/'
```

The installer looks for links on the archive’s `Quest_3_firmware` page. It prefers builds `53145330037100520` and `52433670036000520`, then tries the newest numbered build listed. Use a direct ZIP to choose a specific build. HTTPS range requests fetch only the needed blocks when possible. Otherwise allow space for a temporary copy of the full update. No archive is built in. Do not share signed URLs or the extracted model.

Extraction needs Python 3 and does not flash firmware. The installer runs a CPU inference before replacing the model at `~/.local/state/nice-touch/quest-models/extended_volume_pose_regression/model.ptl`. If the service is already running, restart it to load the replacement. The model test checks that it runs. It cannot verify tracking accuracy.

Your headset calibration is separate from the firmware. If you cannot get your own calibration or the Frame denies camera access, leave the worker off. Normal tracking still works.

### Calibrate and test

The commands below use the installed release directory. For a checkout, build with `make app` and use that directory instead. The calibration and replay steps use Python 3 and NumPy. They can also run on a development machine with copies of the recording, both Frame calibration files and the Quest calibration.

1. Copy your Quest's `/persist/calibration/camera_calibration.json` to a private path. The Frame supplies `/persist/xrservice.json` and `/persist/device_config.json`. Keep those files, the recording and the model out of version control.
2. Wear the Frame with SteamVR and Nice Touch running. Use one well-tracked right Touch Plus and move it across both sides and up into the upper cameras' view, keeping LEDs visible. Recording requires access to XRService's camera descriptors. If the system denies access, the worker exits without changing kernel permissions. Allow about 1 GB for five seconds of uncompressed recordings. Use a fresh output directory each time.
3. Check the assignment and compare the network with known good SteamVR poses. Choose the device with `--controller INDEX` if there are other tracked devices. For a left-hand capture add `--hand left` to both `check` and `replay`. The check uses the same LED geometry as the driver. You can supply your own decoded controller JSON with `--controller-cal`.

```bash
cd ~/.local/share/nice-touch
state="$HOME/.local/state/nice-touch"
model="$state/quest-models/extended_volume_pose_regression/model.ptl"
quest="$HOME/camera_calibration.json"
rec="$state/evpr-recording-$(date +%s)"
build/evpr-capture "$rec" 5
python3 tracking/evpr_replay.py check "$rec" --frame-cal /persist/xrservice.json
python3 tracking/evpr_replay.py replay "$rec" --frame-cal /persist/xrservice.json --quest-cal "$quest" --model "$model" --step 5 --sweep
```

For two controllers, use `--controller INDEX --hand right` or `--controller INDEX --hand left` on `check`. For `replay` use `--controllers LEFT_INDEX RIGHT_INDEX` to supply both orientations and report each hand separately. Find the indices in your device report while recording. They can change between sessions.

```bash
python3 -c 'import json
for d in json.load(open("/dev/shm/nice-touch-devices.json"))["devices"]:
    if d["driver"] == "nice_touch" and d["connected"]:
        print(d["role"], d["index"])'
```

The check scores the brightness at projected LED positions in short exposures. It requires a unique one-to-one assignment that respects image sizes. A tie usually means the controller never reached one pair of cameras. Replay reports position and rotation errors, rigid fit residual and predicted uncertainty. Test the chosen layout on a second recording. Large errors even with the LEDs visible mean the model is unsuitable for that setup.

4. Save the projection map and start the worker. Include the same layout options you validated, such as `--views 2013`, on the `map` command. Both replay and map accept `--depth` in metres (default 0.35) and `--gain` (default 1). The depth approximates the distance from each virtual camera to the hands.

```bash
python3 tracking/evpr_replay.py map "$rec" --frame-cal /persist/xrservice.json --quest-cal "$quest"
install -m 600 "$rec/evpr.map" "$state/evpr.map"
systemctl --user enable --now nice-touch-evpr.service
journalctl --user -u nice-touch-evpr.service -b
```

The service uses the default model path shown above. For a different model location, run `build/evpr-capture --live "$model" "$state/evpr.map"` in the foreground instead. Only one worker should run at a time. Stop automatic use with `systemctl --user disable --now nice-touch-evpr.service`. Recreate the map if the camera nodes, calibration or lighting change.

### What runs live

The worker reads the four GREY tracking cameras. It accepts long exposures within 8 ms of one another, resamples them into four virtual Quest views and asks SteamVR for raw poses at their exposure time. It removes the render-model rotation before computing the headset-relative orientation input. The map and offline replay use the same fixed-point bilinear sampling. The worker permits one inference at a time and skips sets while busy. It keeps live images in memory and only sends per-hand measurements over the user's local socket.

The driver checks hand, serial, timestamp, pose fit, uncertainty and rotation against the IMU. The decoded deviation head saturates near 48 mm. Predictions with an RMS deviation of 40 mm or higher are rejected. Three predictions must agree with optical positions at exposure within 12 cm. While optical tracking is lost, the driver uses relative EVPR position changes with a speed limit and keeps IMU rotation. It ignores estimates older than 150 ms, rejects implausible jumps and holds the last accepted position if no estimate qualifies. A gap over 250 ms or a poor fit requires optical agreement again. These thresholds are provisional. SteamVR's driver log reports `following EVPR` when a measurement actually changes the fallback position. XRService resumes control when it recovers.

## Four-recording comparison

Two hands were replayed together at the default layout, 0.35 m depth and unit gain. Each cell shows median / 90th percentile position disagreement with the recorded SteamVR pose, in millimetres. All synchronized long exposures were used.

| Recording | Sets | Left | Right |
| --- | ---: | ---: | ---: |
| Four cameras | 150 | 24 / 42 | 33 / 45 |
| Fast motion | 300 | 62 / 283 | 63 / 358 |
| Seated, static | 233 | 263 / 597 | 346 / 531 |
| Turn back | 235 | 49 / 192 | 53 / 64 |

SteamVR can lose tracking even when it marks a pose valid. In the seated clip the recorded left controller moved 1.27 m between consecutive synchronized samples. These figures measure disagreement with the recorded poses. Absolute accuracy during a dropout remains unknown. Rotation is an input to the model, so a small rotation error is also insufficient evidence of tracking quality.

The Linux ARM64 worker and Python replay produced identical pixels across all 918 sets. Hexecutor’s portable reference was also checked on the first, middle and last sets of each clip at both INT8 splits. The largest point-coordinate difference from CPU inference was 5.93 mm. These checks do not measure live Frame latency.

## What the file holds

`model.ptl` is a TorchScript Lite archive. `ControllerWithAvgPoolInference` normalizes the inputs, calls a module lowered to Meta's BoltNN backend, and fits a pose to its output. The lowered module is a QNN 2.8 context for the Hexagon NPU: an 8,904,064-byte string in `archive/data.pkl`, which the zip stores uncompressed. It holds two graphs:

| Graph | Layers |
| --- | --- |
| 0 | Each view is average-pooled 4×4 to 160×128; the canyon views are padded from 120 rows. A shared backbone (3×3 convs 1→32, 32→64/2, 64→64, 64→128/2, 128→128, 128→256/2, 256→256, all ReLU) runs per view. The four 16×20×256 maps are stacked view-major into 1024 channels, then 1024→300/2, 300→300, 300→300/2, 300→300, 300→300 (ReLU) and 300→256 without padding. The result is averaged over the 2×3 map |
| 1 | The 256 features plus the 12 orientation values (the first two rows of each controller's rotation relative to the headset) go through FC 268→208→160 (ReLU), then a standard-deviation head 160→96→42 |

The points head, FC 160→96→42, runs in float32 on the CPU in Meta's runtime too. Its weights are plain float tensors in the blob. The points are `FC(…)` reshaped to 2×7×3. The standard deviations are `sigmoid(4·x − 3)·0.9999 + 0.0001`. The seven control points are the origin, three 10 cm axis points, and three diagonal points 10 cm from the origin. A Horn/Kabsch fit of them to the predicted points gives `T_HmdDevice_Device`.

## Decoding

The weights are int8 with one scale per tensor. Each 32 output channels have a parameter block of 32 multiplier words and 32 int32 biases. The multiplier's low 16 bits are a float16 `m` with `s_in·s_w/s_out = m·2⁻⁹`. The layout follows UmeFrame's notes on later QNN versions:

- **3×3 conv weights:** `[cout/32][cin/32][tap][8][32 cout][4 cin]`. Each block is zero-padded to 32 channels.
- **First conv:** 10 rows of `[32 cout][4]` with the input in byte 0.
- **FC weights:** `[cout/32][cin/4][32 cout][4 cin]`.
- **Stored bias:** `b − zp_in·Σw + zp_out/(m·2⁻⁹)`.

No offsets are recorded in a form that was decoded. Each tensor was located by its shape instead, using two tests:

- **Padding:** the padded channels are all zero.
- **Pruning:** an output channel pruned in training has zero weights, and its stored bias is zero too.

With the right offset, the zero-bias channels and the zero-weight channels are the same set, apart from a few channels with zero weights and a nonzero bias. One block in the wrong place fails this in almost every channel. The compiled graph stores the three consecutive 300→300 layers out of execution order. To connect them, match the zero-weight, zero-bias outputs to the next layer's unused inputs. Conv43 has 5 such outputs, conv44 has 34, conv45 has 46 and conv46 has 10. The loader checks those connections, including all four branches at the view join. The last 44 outputs of conv44 are a separate chunk, 8 bytes after the first 256.

The activation scales confirm which weights go with which parameters. Starting at the input's scale of 1/255.12, each layer's output scale computed from `m` and `s_w` matches the scale recorded in the graph to within 0.06%. That holds for all 13 convs and 4 FCs. Three convs have no recorded output scale; their scales come from that calculation, and conv49's recorded scale closes the chain.

## How it runs

The engine runs in float32 and clamps each layer to the range its uint8 output can hold, as the NPU does. Each 3×3 conv gathers its inputs and multiplies them in 4-pixel by 16-output tiles, with a NEON kernel on aarch64.

| Where | Time per run |
| --- | --- |
| Apple M-series, macOS | 13.8 ms mean |
| Same machine, Linux arm64 container | 18.6 ms mean |
| Steam Frame, 4 threads | 57 ms mean, 50 ms best |

The timing figures above and the Frame benchmarks below predate the correction to the order of the 300-channel layers. They describe runtime cost only. With the updated decoder, the portable Hexecutor reference and CPU engine agree to within 0.01 mm on the four sample views bundled in the tested model. That sample has no reference positions.

## On the Frame's CDSP

**Hexecutor is optional.** The [public Hexecutor releases](https://github.com/Futuremappermydud/hexecutor-frame/releases) have no guest bundle at the time of this test. Use the CPU until a compatible guest release is available. The old kernel-module installer does not provide this guest mode. Nice Touch does not install system services or kernel modules for Hexecutor.

After the [Hexecutor guest installer](https://github.com/Futuremappermydud/hexecutor-frame) and a compatible release are published, run the following on the Frame. For a test release, append `-s -- --prerelease` after `bash`. This is a separate system installation and can prompt for your sudo password.

```bash
curl -fsSL https://raw.githubusercontent.com/Futuremappermydud/hexecutor-frame/monorepo/hexecutor/install.sh | bash
```

When a compatible broker is installed, check `systemctl status hexecutord.service`, then restart the enabled worker with `systemctl --user restart nice-touch-evpr.service`. Verify the selected backend with `journalctl --user -u nice-touch-evpr.service -b`.

Hexecutor, from frame-spatial-runtime, runs static graphs in its HXFG format on the Frame's CDSP. Its daemon, `hexecutord`, shares the DSP between programs over a Unix socket (`HXB1` protocol). `evpr-run` and `evpr-capture` speak `HXB1` directly (`evpr/npu.cpp`), with **no compile-time SDK dependency and no extra build flags**.

When `evpr-capture --live` starts (including via `nice-touch-evpr.service`), it checks `HEXECUTORD_SOCKET` and `/run/hexecutor/hexecutord.sock`. If `hexecutord` is running, it negotiates the mode automatically via `HELLO` + `STATUS` and falls back cleanly to 4-thread CPU if the daemon is absent or disconnects:

- **Guest mode (`hexecutord --guest`, recommended — no `cdsp_mem` kernel module, eye tracking stays running):** `WriteGuestU8Hxfg` emits an INT8 (`HX_CONV_U8`) backbone from the model's exact original int8 weights and QNN requant tables. It tries `conv34..43` first (98.9% of compute, 5.17 MiB of the 5.34 MiB guest DMA pool, 1.25 MiB VTCM) and automatically falls back to `conv34..40` (91.4% of compute, 1.59 MiB pool) if another guest app is sharing the pool. The tiny remaining tail (`conv44..49` + FCs, ~1–5 ms) runs on ARM CPU. If Valve's firmware holds the CDSP for a turn (`Status::busy`), `evpr-capture` skips that frame cleanly.
- **Exclusive mode (`hexecutord` with `cdsp_mem`):** `WriteHxfg` emits the full FP16 graph (96 ops, 5.3 MiB activation arena, 48.1 MiB constants in DDR).

```bash
# Test guest mode locally with hexecutord's portable CPU reference (enforces guest limits):
hexecutord --socket /tmp/hexecutor.sock --reference --guest
build/evpr-run MODEL.ptl G0.pgm G1.pgm C0.pgm C1.pgm --npu /tmp/hexecutor.sock

# nice-touch-evpr.service picks it up automatically; pass --npu cpu to force CPU.
```

`--npu` writes the generated graph beside the model (`evpr-hxfg*` or `--graph PREFIX`), registers it with the broker, benchmarks it, and compares against the CPU engine. `--hxfg PREFIX` writes the exclusive FP16 graph; `--hxfg-u8 PREFIX [--guest-layers 7|9]` writes the INT8 guest graph. `--dump` and `--compare` write inputs for `hexecutor_tensor_run` and read its outputs back.

The graph is shaped to fit the DSP's fast FP16 plan:

- **Clamps folded into ReLU6.** Each conv's ReLU and clamp at the top of its uint8 range become ReLU6 on outputs scaled by 6/hi. The next layer's weights take hi/6 back, so the result is unchanged. With separate clamp ops, each clamp copies a whole activation, and the activations come to 7.8 MiB. The engine only plans FP16 for graphs whose FP32 arena is at most 7 MB (`engine.c`); above that the graph ran in FP32 from DDR, at 820 ms a frame. Folded, the arena is 5.3 MiB.
- **Four compact view inputs.** Each one-channel view feeds its own first conv. The plan accepts several compact inputs when they share a geometry. The shared backbone weights are stored once.
- **Convs sized to the HMX budget.** conv42 reads the four views as 1024 channels, so it runs as one conv per view and the results are summed. Outputs wider than the per-op HMX scratch allows are split into channel chunks and joined.

The graph has 96 ops and 48 MiB of constants: float32 weights plus FP16 copies packed for HMX.

| Steam Frame, 2026-12-20 | Time per frame |
| --- | --- |
| CDSP through `hexecutord` | 13.4 ms on the DSP, 13.7 ms round trip; the first run, which opens the session, 735 ms |
| Same graph with separate clamps (FP32 plan) | 820 ms |
| CPU engine, 4 threads | 57 ms |

On the test images the CDSP output is within 0.33 mm of the CPU engine's points and 0.04 mm of its deviations. Hexecutor's portable reference matches the CPU engine exactly. On the run above, XRService had CDSP use switched off (`disableCDSPUsage`), so nothing else was using the DSP. The broker closed and restored the session afterwards. Running EVPR alongside the hand tracker in one broker, and with stock CDSP users, hasn't been tried. The 48 MiB of constants also has to fit beside the other graphs' constants.

## Checking the image path

The input file order stays glacier 0, glacier 1, canyon 0, canyon 1. Internally, the default `--views 2013` stacks the views from left to right, with the two canyon cameras on the outside. This order produced the smallest median position error in sweeps of all 24 permutations on separate one-hand and two-hand synthetic scenes.

To repeat the two-hand regression in a checkout with the user's own files, run:

```bash
make build/evpr-run
python3 -m tests.evpr_model MODEL.ptl camera_calibration.json
```

It renders simple hands and sleeves at 18 pairs of known positions and checks that both predictions move in the expected directions. On the calibration tested here the median origin errors were 294 mm left and 197 mm right, compared with 492 mm and 373 mm for `0123`. The shapes, lighting and backgrounds are artificial. These figures help detect layout regressions and cannot establish headset accuracy. Use a real capture before enabling the worker.

## Settled layout options

Real Steam Frame recordings settled the options in `evpr::Layout` and `evpr-run`:

- **Kernel left-right order (`--mirror`, `--no-stem-mirror`).** All 3×3 convs — including the first 1-channel conv (`stem_mirror = true`) — use the reversed column order (`2 - kw`).
- **Stride-2 tap order (`--s2-plain`).** All five stride-2 layers use phase order (`0`).
- **Canyon padding (`--canyon-top 4`)** and **view order (`--views 2013`)** beat all alternatives on real frames.
- **The Frame's cameras.** The model has no camera input; it assumes the Quest 3's camera layout (64 mm front baseline vs. the Frame's 106 mm). The projection map accounts for camera positions at a fixed depth (`--depth 0.35` m), so depth parallax across reach distance remains the primary source of error. On SteamOS kernel 7.2 with the colour passthrough module attached (`ValveSoftware/SteamOS#3227`), `evpr-capture` and `nice-touch-service` also restore `csid2` RDI1's virtual-channel filter (`VC 0 -> 1`) via Valve's private V4L2 ioctl so `/dev/video7` delivers `upper_right` rather than a copy of `upper_left`.

On the runner's built-in texture, the fit residuals are only 3–6 mm even though the deviations saturate near 48 mm. The driver requires agreement with recent optical positions before accepting any fallback motion.
