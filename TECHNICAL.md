# Nice Touch: technical details

Nice Touch connects Quest 3 Touch Plus controllers to the Steam Frame through the Frame's built-in Roy radio. The repository also records what was recovered from the Quest 3 about controller calibration, optical tracking and pose prediction. The implementation and findings come from the connected devices and their installed software.

For installing and using Nice Touch, see the [README](README.md).

## Current status

| Milestone | Result |
| --- | --- |
| Roy discovery | Captured 268 CRC-valid advertisements from the right Touch Plus controller |
| Roy secure bond | Both controllers pair from the Nice Touch app, which tells left from right by itself and saves confirmed bonds on the Frame |
| Pulsar input on the Frame | Roy beacons as the bonded host, accepts the connection, and decrypts the controller's buttons, touches, trigger, grip, thumbstick, battery and IMU stream |
| SteamVR driver | Touch Plus controllers appear as Oculus Touch controllers with Touch Plus inputs and models. The Frame's built-in constellation tracker supplies position and orientation, with an elbow model as a fallback |
| Controller switching | Automatic switching in both directions, including a Touch Plus wake probe that runs inside Valve's Roy firmware |
| Quest calibration | Pulled both controllers' factory and runtime records, decoded the JSON, and pulled the headset's factory and online calibration |
| Quest tracking and prediction | Identified the live hybrid tracking pipeline and recovered controller and headset extrapolation code from the installed binaries |

## Documentation

### How Nice Touch works

- [EVPR](docs/evpr.md) covers the optional camera worker, model extraction, replay and verification.
- [SteamVR driver](docs/steamvr-driver.md) covers installation from a checkout, the Roy/service/driver split, IMU scales and axes, prediction, haptics, and what is not done.
- [Switching between Frame and Quest controllers](docs/controller-switching.md) covers automatic switching, the Touch Plus wake probe in the stock firmware, powering off Frame controllers, the Nice Touch app and the control socket.
- [Pulsar host and controller input](docs/pulsar-host.md) covers the beacon, connection, encryption and notification formats, and how to read controller input on the Frame.
- [MX Ink](docs/mx-ink.md) covers the stylus: its inputs, how it shares the right hand, and the optional OpenXR layer.
- [Pairing and radio operation](docs/pairing.md) covers the Quest pairing trace, Pulsar register exchange, pairing from the app or by hand, and recovery.
- [LED phase lock](docs/led-phase-lock.md) covers timing the Touch Plus IR LEDs to the Frame's controller-camera exposure.
- [XRService controller queues](docs/xrservice-controller-queues.md) covers the `driver_cv` side of the controller tracking interface.
- [Roy SPI protocol](docs/roy-spi-protocol.md) records the first capture of the Roy ↔ `driver_cv` SPI traffic.

### Findings from the Quest 3

- [Calibration and tracking](docs/quest-tracking.md) lists the device paths, records the recovered formats, and shows how to pull the files again.
- [Pose prediction](docs/quest-prediction.md) records the algorithms, constants, disassembly offsets, and what the live diagnostics establish.

### Investigations and handoffs

- [Constellation handoff](docs/constellation-handoff.md) is the original investigation into constellation tracking on the Frame.
- [Stock Roy coexistence](docs/stock-roy-coexistence-handoff.md) records the attempt to run Frame and Quest controllers on one Roy at the same time, and why MPSL timeslots look infeasible for it.

## Layout

| Folder | Contents |
| --- | --- |
| [`app/`](app/) | C++ controller service, radio transport, pairing, switching policy and command-line tools |
| [`ui/`](ui/) | The Nice Touch app, the controller manager in Steam's app launcher on the Frame |
| [`steamvr/`](steamvr/) | The SteamVR driver, its resources, and the install scripts |
| [`roy/`](roy/) | C++ firmware for Roy and standalone SWD probes |
| [`pulsar/`](pulsar/) | Python protocol codecs used by radio probes |
| [`tracking/`](tracking/) | Constellation-tracking and radio experiments on the Frame |
| [`quest/`](quest/) | Tools for files pulled from the Quest |
| [`evpr/`](evpr/) | Optional controller pose model, CPU inference and Hexecutor integration |
| [`tests/`](tests/) | Native, Python and release archive tests |

Device extracts stay local under `quest-extract/`. Confirmed bonds contain keys and live on the Frame in `~/.local/state/nice-touch`.

## Building from source

Build the native binaries and Roy firmware with `make app`, and run the native tests with `make check`. Run the Python tests with `python3 -m unittest discover -s tests -p "test_*.py"` (NumPy and e2fsprogs). The build needs a C++17 compiler, Clang and LLD with ARM support, GTK 4 development files (`pkg-config gtk4`), nlohmann JSON headers, OpenSSL and zlib.

On the Frame, `bash steamvr/install.sh` also builds and registers the OpenVR driver and installs the systemd and Steam launcher entries. If you installed from a source checkout at `~/nice-touch`, run `bash ~/nice-touch/steamvr/uninstall.sh` before switching to release builds.

- `./build/nice-touch` opens the controller manager.
- `./build/nice-touch-ctl` shows status and changes switching mode. `./build/nice-touch-ctl pair` pairs a Touch Plus like the app's **Pair** button.
- `./build/nice-touch-pair` scans for and pairs a controller by hand.
- `bash roy/capture.sh` runs the radio discovery probe.
- Run Python probes from the checkout root, for example `python3 -m roy.host` for a standalone link diagnostic. They use `cryptography` from `requirements.txt`. The installed app and service run without Python.

## Releases and updates

GitHub Actions builds and tests the Linux ARM64 app, SteamVR driver and Roy firmware on every branch push and pull request. Push a tag, or publish a release in GitHub with a new tag, to build and test the tagged commit and attach `nice-touch-linux-arm64.tar.gz` to that tag's release. A pushed tag without a release gets one created for it. Stable tags are dotted version numbers such as `1.2.0`. CI creates a GitHub prerelease for a tag containing a hyphen, such as `1.2.0-rc.1`. Add `docs/releases/<tag>.md` before tagging to supply the release notes. When that file is absent, GitHub generates the notes. The app ignores prereleases, including installed builds with a prerelease suffix. Run the installer again to move from a test version to stable.

The prebuilt release uses the Frame's GTK 4, OpenSSL and zlib libraries, and includes the compiled Roy firmware and wake probe. `install.sh` installs it to `~/.local/share/nice-touch` and registers the driver, service and Steam launcher entry for the current user. Updates replace that managed directory. Settings stay in `~/.config/nice-touch`, and pairings in `~/.local/state/nice-touch`.

The app checks GitHub for the latest release each time it opens, and every six hours while it stays open. It offers a release only when its tag compares newer than the `VERSION` file CI put in the installed archive. **Update** runs the bundled `install.sh` with that release's tag, and **Restart SteamVR** then loads the new service and driver. The app treats an update as installed but not yet active while the running service or SteamVR still maps replaced files, so the restart prompt also comes back after the app is reopened. Source checkouts and builds without a release `VERSION` never check.
