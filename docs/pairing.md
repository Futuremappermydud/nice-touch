# Quest 3 Touch Plus pairing

The Quest 3 can pair a Touch Plus controller entirely from the headset. The headset UI starts the scan, and the headset’s SyncBoss firmware handles discovery and the secure exchange over **Pulsar**. These notes come from the local Quest software, firmware, and a live right-controller pairing trace.

## Call path

1. **Headset UI.** The Settings pairing action opens the controller setup flow in `FirstTimeNuxEureka`. Its `ControllerModule.pair()` calls `com.oculus.os.Controllers.scanAndPairDevice()`.
2. **Android service.** `Controllers` forwards the request through `IRemoteService` to the headset’s `OVRRemoteService` Binder service. The Java interface exposes scan-and-pair calls by device type, by ID, and with a filter. The live attempt used a 60-second timeout.
3. **Device management.** The SyncBoss HAL stops normal Pulsar beacon mode and repeatedly starts and stops Pulsar’s device-management mode, labeled `DMM` in the logs, to enumerate advertisers. In this run the discovery windows were about 250 ms each. After finding the controller, `pulsar_manager_pair` starts a DMM session with that device.
4. **Secure pairing.** SyncBoss firmware logs keypair generation, transmission of encrypted pairing information, and secure-pairing success. The controller bootloader contains public-key exchange and decrypted-length checks. Both firmware images contain `x25519.c` markers, which point to X25519 for the ECDH exchange.
5. **Normal connection.** After the secure exchange, the Quest writes DMM register `0x15` to reboot the controller before disconnecting the DMM link. The headset resumes normal Pulsar beacons. SyncBoss then reports the controller connected with connection-layer version `2`, and the HAL enumerates it and populates the input cache.

## Timing from the live trace

| Event | Time after scan started |
|---|---:|
| Right controller advertisement found | 22.80 s |
| Device-management link connected and secure pairing started | 23.05 s |
| Firmware reported secure pairing success | 23.22 s |
| Normal beacon mode resumed | 26.22 s |
| Right controller connected on the normal link | 27.12 s |

**The bond and the input connection are separate milestones.** In this run, the controller established its normal link about 3.9 seconds after the secure exchange succeeded.

## Evidence and limits

- The UI and Binder path come from `settings-pair-click.dis`, `ControllerModule.java`, `Controllers.java`, and `IRemoteService.java`.
- Device management and reconnect are recorded in `pulsar-manager-pair.dis` and `live-pairing-filtered.local.log`, especially lines 332–396 of the log.
- The key exchange is visible in `syncboss-app.bin` and `elk-spl-contained.bin`, cross-checked against the live `{ECDH}` log entries.

The original Quest trace established the call path and exchange sequence. Later firmware inspection recovered the fields below, and the Frame test confirmed that the right controller accepts the exchange. The ordinary Pulsar input link and the broader peer authentication rules remain open.

To inspect the firmware and reproduce the Quest-side trace, use these device paths. On the inspected build, the Elk bootloader is 60,848 bytes at offset `0x2e98` inside `elk-spl-updater.bin`. The relevant Thumb virtual addresses are `0x4744c`–`0x4779c` in SyncBoss for the key exchange and bond payload and `0x39f8` in Elk for decrypting and checking the bond payload. The firmware image bases used in analysis were `0x1000` for SyncBoss and `0x2000` for the contained Elk image.

```bash
out=quest-extract/firmware
mkdir -p "$out"
adb pull /odm/firmware/syncboss-app.bin "$out/"
adb pull /odm/firmware/ruby_archive.bin "$out/"
tar -xOf "$out/ruby_archive.bin" elk-spl-updater.bin > "$out/elk-spl-updater.bin"
python3 -c 'import sys; from pathlib import Path; p = Path(sys.argv[1]); (p / "elk-spl-contained.bin").write_bytes((p / "elk-spl-updater.bin").read_bytes()[0x2e98:0x2e98 + 60848])' "$out"
adb logcat -s SyncBossHAL SyncBossFW
```

Start the Quest’s controller-pairing flow while `logcat` is running. This captures the Quest-side reference behavior. The two source images on build `52433670036000520` matched the following SHA-256 values.

| Image | SHA-256 |
| --- | --- |
| `syncboss-app.bin` | `ca39220b8233d23d17dbaded60ad25daf3157c1f48a4daaa33f1a77ed92bbcb4` |
| `ruby_archive.bin` | `78c397236a7a37a6b8c4df4ab632f13ec3ace58375bcbd1e0358edfe94d4573a` |

## Steam Frame implementation

The Roy program runs in the radio’s RAM. Stock SteamVR uses `/dev/spidev0.1` for its controller traffic and programs Roy over SWD at startup. The pairing tool uses the same on-board SWD connection to load a temporary program. OpenOCD uses `linuxgpiod` on GPIO chip 9, with SWCLK on 51, SWDIO on 50, and reset on 164. The Frame’s `steamos` user had access through the `gpiod` group. See [the OpenOCD configuration](../roy/swd.cfg) and [the radio program](../roy/listen.cpp).

The program listens for device-management advertisements on **2402 MHz** using Nordic 2 Mbit mode and a 3-byte CRC. It uses the low 32 bits of the selected controller’s 64-bit advertisement ID as the radio base address for a session on **2426 MHz**. It checks the full 64-bit ID before switching channels. A live discovery test received 268 CRC-valid advertisements and two CRC failures. The capture decoder prints the controller ID and type without printing the rest of the advertisement by default.

### Register exchange

| Field | Encoding |
| --- | --- |
| Register frame | Length byte, one-byte header, one-byte sequence, payload |
| Request header | Register in bits 1–6, read flag in bit 0 |
| Reply status | Bit 0 clear for register responses, bit 7 set on rejection. The radio program checks the sequence before accepting a reply |
| Public key | Register `0x12` takes the host’s 32-byte X25519 public key and returns the controller’s 32-byte public key |
| Bond write | Register `0x1d` takes the 8-byte IV, 20-byte ciphertext, and 4-byte AES-CCM tag |
| Controller reboot | An empty write to register `0x15` asks the controller to reboot into its main firmware |
| Bond plaintext | 32-bit little-endian host ID followed by a 16-byte network key |
| CCM inputs | First 16 bytes of the X25519 shared secret, nonce of five zero bytes followed by the IV, and one zero byte of associated data |

The implementation saves that same 16-byte shared-secret prefix as the per-device link key. The host generates a fresh X25519 keypair, host ID, and network key. The [register codec](../pulsar/dmm.py) handles framing and the [pairing module](../pulsar/pairing.py) uses the installed `cryptography` package for X25519 and AES-CCM.

### Live verification

The first live DMM connection completed the public-key read and timed out waiting for the `0x1d` reply. At that point the radio program dropped back to scanning after eight consecutive missed replies. The successful retry kept polling through gaps once the controller had replied. The controller acknowledged the secure write, and the saved bond passed a read-back check with `confirmed` set to `true` and file mode `0600`.

The confirmed bond is stored on the Frame at `~/.local/state/nice-touch/right-touch-plus.bond.json`. The SteamVR log subsequently recorded successful programming of the stock Roy image and `steamvr.service` was active. A software peer test also checked the exchange and rejection of malformed keys and frames. Pairing on the left controller remains unverified. This tool runs DMM through bond acknowledgement and writes the bond file. [The Pulsar host](pulsar-host.md) uses that bond for the normal connection and controller input. Delivery of controller input to SteamVR is not implemented.

### Run on the Frame

Run from the checkout on the Frame as `steamos`. The commands use Python 3 with dependencies from [`requirements.txt`](../requirements.txt), Clang with the `arm-none-eabi` target, `ld.lld`, OpenOCD with `linuxgpiod`, `flock`, and the SteamVR user service. If `cryptography` is missing, install the requirements in a virtual environment and run the commands with that Python.

The usual way to pair is the **Pair** button in the Nice Touch app, or `nice-touch-ctl pair` (`pair cancel` stops it). The service then owns Roy for up to a minute, loads the listener with no target, and pairs each Touch Plus it hears in pairing mode: hold Menu and Y on the left controller or Meta and B on the right until the light blinks. Bit 16 of the advertisement's type word gives the hand (left `0x10001601`, right `0x10011601`), so the bond lands in `left-touch-plus.bond.json` or `right-touch-plus.bond.json` under `~/.local/state/nice-touch`. A second controller shares the first one's host ID and network key, which the dual-controller host requires. Each success extends the window by 20 seconds for the other hand; a controller gets three tries. The Steam Frame controllers drop off while pairing runs. Unless the mode is Steam Frame only, a successful pairing then switches to the Touch Plus: a freshly paired controller seeks so rarely that the wake probe heard one packet in 25 seconds of button presses, while hosting it directly connected both within two seconds. Before the reboot request was added, first connection took 55 and 63 seconds in a live Frame test. The Touch Plus bootloader has a 60-second fallback timer. The reboot request schedules a reset after 500 ms. If the request fails, Nice Touch keeps the confirmed bond so the controller can still connect after the fallback.

The MX Ink pairs with the same exchange. It has its own session, started by the **Pair** button on its row or `nice-touch-ctl pair stylus`, because its advertisement can't be read as a hand. That session ignores both Touch Plus types and stores the first other controller it hears as `stylus.bond.json`, on the same host ID and network key as any existing pairing. The service logs the type word of everything it pairs. See [MX Ink](mx-ink.md).

To pair by hand, find the controller ID first, then pair it with a new bond path. Put the controller into pairing mode for both steps.

```bash
make build/nice-touch-pair build/listen.elf
bash roy/with-radio.sh ./build/nice-touch-pair --scan 30
bash roy/with-radio.sh ./build/nice-touch-pair CONTROLLER_ID --bond touch-plus.bond.json --timeout 45
```

The reply's register field is not checked against the request: replies to the key exchange did not echo it in the live test, and the listener already matches the sequence number.

Run the second command while the selected controller is in pairing mode. Use `--probe` in place of `--bond touch-plus.bond.json` to test the device-management link without writing a bond. If a pairing write loses its reply, the bond file retains the generated keys with `confirmed` set to `false`.

[`with-radio.sh`](../roy/with-radio.sh) serializes access, temporarily masks and stops `steamvr.service`, and restores the service afterward if it was running. Both radio entry points reset Roy when they finish. The temporary program also issues a reset after about two minutes if it keeps running without host cleanup. Check the Frame with `systemctl --user is-active steamvr.service`. If a hard interruption left the temporary service mask in place, use `systemctl --user unmask --runtime steamvr.service` followed by `systemctl --user start steamvr.service`.
