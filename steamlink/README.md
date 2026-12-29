# Optional Touch Plus input over Steam Link

Steam Link on the Frame can forward a tracked pose while dropping button and axis updates. This experimental option targets the Linux ARM64 client in SteamVR 2.19.7. It reads the existing controller state and thumbrest contact and uses the client's Touch packet layout. The PC needs no additional software, and no `sudo` or root access is required.

## Enable

This option is installed with Nice Touch and disabled by default.

Enable **Steam Link input patch** below Mode in the Nice Touch app, or use the CLI:

```sh
~/.local/share/nice-touch/build/nice-touch-ctl steam-link-patch on
~/.local/share/nice-touch/build/nice-touch-ctl steam-link-patch status
~/.local/share/nice-touch/build/nice-touch-ctl steam-link-patch off
```

After enabling it for the first time, restart Steam and SteamVR on the Frame (or reboot) so Steam picks up the user environment drop-in and the driver registers the matching profile, then reconnect Steam Link:

```sh
systemctl --user restart steam.service steamvr.service
```

The patch takes priority over the existing `steam-link on` compatibility mode. Turning the patch off restores the previous profile choice after restarting SteamVR. Use `steam-link off` as well if you want the local Nice Touch profile.

## How it works

Enabling the option verifies the installed Steam Link client and bindings, writes a staged copy of the resource manifest and Valve's Touch bindings into `~/.local/state/nice-touch/steamlink/resources`, and installs a user systemd drop-in at `~/.config/systemd/user/steam.service.d/nice-touch-link.conf` that sets `LD_PRELOAD` to `libnice_touch_link.so`.

- No privileged process, bind mount, or change to `/opt/steamvr` is used.
- `libnice_touch_link.so` leaves `LD_PRELOAD` untouched only for Steam and shell wrappers so `run_vrlink.sh` passes it to `vrlink`, and strips itself from `LD_PRELOAD` in every other process (including games, FEX, and `steamwebhelper`).
- Inside `vrlink`, the library verifies the executable layout, instructions, imports, relocation tables, and controller strings against the expected fingerprint (accepting compatible rebuilds and refusing unknown binaries), patches the three verified code ranges in memory, and redirects `legacy_manifest.json` via `realpath` to the user's staged copy.
- The Nice Touch SteamVR driver switches to Valve's `oculus_touch` profile and Quest Plus models only when the option is enabled, the installed Steam Link build passes verification, and Steam is configured with the preload library.

If a SteamVR update changes the client in an incompatible way, both the driver and `libnice_touch_link.so` leave the patch inactive automatically. This cannot verify changes in the PC receiver; if an update breaks input, turn the option off and restart SteamVR.

## Disable and remove

Disable the toggle in Nice Touch or run `nice-touch-ctl steam-link-patch off` and restart SteamVR. That removes the `steam.service.d` drop-in and staged resources immediately. Regular Nice Touch uninstallation (`uninstall.sh` or `steamvr/uninstall.sh`) also cleans up all files automatically without `sudo`.
