# Nice Touch

Pairs Quest 3 Touch Plus controllers using the Steam Frame’s built-in Roy radio. The repository also records what was recovered from the Quest 3 about controller calibration, optical tracking, and pose prediction. The implementation and findings come from the connected devices and their installed software.

## Current status

| Milestone | Result |
| --- | --- |
| Roy discovery | Captured 268 CRC-valid advertisements from the right Touch Plus controller |
| Roy secure bond | The right controller acknowledged the bond write. A confirmed bond is saved on the Frame |
| Normal Pulsar input on Frame | Working on the right controller. Roy beacons as the bonded host, accepts the connection, and decrypts the controller's buttons, touches, trigger, grip, thumbstick, battery, and IMU stream |
| SteamVR driver | The right controller appears in SteamVR as an Oculus Touch controller with the Touch Plus model. Buttons, touches, trigger, grip, thumbstick, and IMU orientation work, and SteamVR's Touch bindings apply. Position uses an elbow model until constellation tracking exists |
| Quest calibration | Pulled both controllers’ factory and runtime records, decoded the JSON, and pulled the headset’s factory and online calibration |
| Quest tracking and prediction | Identified the live hybrid tracking pipeline and recovered controller and headset extrapolation code from the installed binaries |

## Documentation

- [Pairing and radio operation](docs/pairing.md) covers the Quest pairing trace, Pulsar register exchange, Frame setup, live test, and recovery.
- [Calibration and tracking](docs/quest-tracking.md) lists the device paths, records the recovered formats, and shows how to pull the files again.
- [Pose prediction](docs/quest-prediction.md) records the algorithms, constants, disassembly offsets, and what the live diagnostics establish.
- [SteamVR driver](docs/steamvr-driver.md) covers installation, the Roy/service/driver split, IMU scales and axes, and what is not done.
- [Pulsar host and controller input](docs/pulsar-host.md) covers the beacon, connection, encryption, and notification formats, and how to read controller input on the Frame.
- [LED phase lock](docs/led-phase-lock.md) covers timing the Touch Plus IR LEDs to the Frame's controller-camera exposure.
- [Roy SPI protocol](docs/roy-spi-protocol.md) records the first capture of the Roy ↔ `driver_cv` SPI traffic.
- [XRService controller queues](docs/xrservice-controller-queues.md) covers the `driver_cv` side of the controller tracking interface.
- [Constellation handoff](docs/constellation-handoff.md) is the starting point for constellation tracking on the Frame.

## Layout

| Folder | Contents |
| --- | --- |
| [`pulsar/`](pulsar/) | Touch Plus protocol codecs: link and connection layers, DMM registers, secure pairing, and input notifications. No hardware access |
| [`roy/`](roy/) | Programs that run in Roy's RAM (`host.c`, `listen.c`) and the Python that loads and drives them over SWD |
| [`service/`](service/) | `nice-touch.service`: hosts the controller on Roy, locks the LED phase, and publishes state to the driver |
| [`steamvr/`](steamvr/) | The SteamVR driver, its resources, and the install scripts |
| [`tracking/`](tracking/) | Constellation-tracking experiments on the Frame |
| [`quest/`](quest/) | Tools for files pulled from the Quest |

Run the Python from the repository root as modules, for example `python3 -m roy.host`. The software entry points are [`roy/capture.sh`](roy/capture.sh) for radio discovery, [`roy/pair.py`](roy/pair.py) for the secure exchange, [`roy/host.py`](roy/host.py) for the connected input link, [`steamvr/install.sh`](steamvr/install.sh) for the SteamVR driver and service, and [`quest/decode_controller_calibration.py`](quest/decode_controller_calibration.py) for calibration decoding. Device extracts are local under `quest-extract/`. Confirmed bonds contain keys and live on the Frame.
