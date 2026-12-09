# Nice Touch

Pairs Quest 3 Touch Plus controllers using the Steam Frame’s built-in Roy radio. The repository also records what was recovered from the Quest 3 about controller calibration, optical tracking, and pose prediction. The implementation and findings come from the connected devices and their installed software.

## Current status

| Milestone | Result |
| --- | --- |
| Roy discovery | Captured 268 CRC-valid advertisements from the right Touch Plus controller |
| Roy secure bond | Both controllers pair from the Nice Touch app, which tells left from right by itself and saves confirmed bonds on the Frame |
| Normal Pulsar input on Frame | Working on the right controller. Roy beacons as the bonded host, accepts the connection, and decrypts the controller's buttons, touches, trigger, grip, thumbstick, battery, and IMU stream |
| SteamVR driver | The right controller appears as an Oculus Touch controller with Touch Plus inputs and model. The Frame's built-in constellation tracker supplies position and orientation, with an elbow model as a fallback |
| Quest calibration | Pulled both controllers’ factory and runtime records, decoded the JSON, and pulled the headset’s factory and online calibration |
| Quest tracking and prediction | Identified the live hybrid tracking pipeline and recovered controller and headset extrapolation code from the installed binaries |

## Documentation

- [Pairing and radio operation](docs/pairing.md) covers the Quest pairing trace, Pulsar register exchange, Frame setup, live test, and recovery.
- [Calibration and tracking](docs/quest-tracking.md) lists the device paths, records the recovered formats, and shows how to pull the files again.
- [Pose prediction](docs/quest-prediction.md) records the algorithms, constants, disassembly offsets, and what the live diagnostics establish.
- [Switching between Frame and Quest controllers](docs/controller-switching.md) covers automatic switching by waking the unused pair, and the Nice Touch app in Steam's app launcher.
- [SteamVR driver](docs/steamvr-driver.md) covers installation, the Roy/service/driver split, IMU scales and axes, and what is not done.
- [Pulsar host and controller input](docs/pulsar-host.md) covers the beacon, connection, encryption, and notification formats, and how to read controller input on the Frame.
- [LED phase lock](docs/led-phase-lock.md) covers timing the Touch Plus IR LEDs to the Frame's controller-camera exposure.
- [Roy SPI protocol](docs/roy-spi-protocol.md) records the first capture of the Roy ↔ `driver_cv` SPI traffic.
- [XRService controller queues](docs/xrservice-controller-queues.md) covers the `driver_cv` side of the controller tracking interface.
- [Constellation handoff](docs/constellation-handoff.md) is the starting point for constellation tracking on the Frame.

## Layout

| Folder | Contents |
| --- | --- |
| [`pulsar/`](pulsar/) | Python protocol codecs used by radio probes |
| [`roy/`](roy/) | C++ firmware for Roy and standalone SWD probes |
| [`app/`](app/) | C++ controller service, radio transport, pairing, and command-line tools |
| [`ui/`](ui/) | The Nice Touch app: the controller manager in Steam's app launcher on the Frame |
| [`steamvr/`](steamvr/) | The SteamVR driver, its resources, and the install scripts |
| [`tracking/`](tracking/) | Constellation-tracking experiments on the Frame |
| [`quest/`](quest/) | Tools for files pulled from the Quest |

Build the native binaries and Roy firmware with `make app`. The build requires a C++17 compiler, Clang and LLD with ARM support, GTK 4 development files (`pkg-config gtk4`), nlohmann JSON headers, OpenSSL and zlib. On the Frame, `bash steamvr/install.sh` also builds and registers the OpenVR driver and installs the systemd and Steam launcher entries.

- `./build/nice-touch` opens the controller manager.
- `./build/nice-touch-ctl` shows status and changes switching mode.
- Pair a Touch Plus with the **Pair** button in the app or `./build/nice-touch-ctl pair`, then hold Menu and Y (left) or Meta and B (right) until the light blinks. `./build/nice-touch-pair` scans for and pairs a controller by hand.
- `bash roy/capture.sh` runs the radio discovery probe. Run Python probes from the checkout root, for example `python3 -m roy.host` for a standalone link diagnostic. The standalone Python test probes use `cryptography` from `requirements.txt`. The installed app and service run without Python.

Device extracts are local under `quest-extract/`. Confirmed bonds contain keys and live on the Frame.

## CI and release builds

GitHub Actions builds and tests the Linux ARM64 app, SteamVR driver, and Roy firmware on every branch push and pull request. Push a tag, or publish a release in GitHub with a new tag, to build and test the tagged commit and attach `nice-touch-linux-arm64.tar.gz` to that tag's release. A pushed tag without a release gets one created for it. Tags are dotted version numbers such as `1.1.0`. The app offers a release only when its tag compares newer than the installed `VERSION`.

Run this as your regular user on the Steam Frame to install or update from the latest GitHub Release.

```sh
curl -fsSL https://raw.githubusercontent.com/Futuremappermydud/nice-touch/main/install.sh | bash
```

The installer puts Nice Touch in `~/.local/share/nice-touch` and registers the driver, service, and Steam launcher for your user. Updates replace that managed directory.

After that, the Nice Touch app keeps itself up to date. Each time it opens, and every six hours while it stays open, it asks GitHub for the latest release. When that release is newer than the `VERSION` file CI put in the installed archive, an **Update** button appears at the right of the status line. The button runs the bundled `install.sh` with that release's tag. A **Restart SteamVR** button then loads the new service and driver. The app treats an update as installed but not yet active while the running service or SteamVR still maps replaced files, so the restart prompt also comes back after the app is reopened. Source checkouts and builds without a release `VERSION` never check. Keep pairing files in `~/.local/state/nice-touch`. If you previously installed from a source checkout at `~/nice-touch`, run `bash ~/nice-touch/steamvr/uninstall.sh` before switching to release builds. Restart SteamVR when the installer finishes.

The prebuilt app uses the Frame’s GTK 4, OpenSSL, and zlib libraries. The release includes the compiled Roy firmware and wake probe, so nothing needs Python.

To unregister a release install, run `bash ~/.local/share/nice-touch/steamvr/uninstall.sh` and restart SteamVR.
