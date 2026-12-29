# Optional Touch Plus input over Steam Link

Steam Link on the Frame can forward a tracked pose while dropping button and axis updates. This experimental option targets the Linux ARM64 client in SteamVR 2.19.7. It reads the existing controller state and thumbrest contact and uses the client's Touch packet layout. The PC needs no additional software.

## Install

The regular Nice Touch installation leaves this option uninstalled and off. On a Frame with a matching Nice Touch release, disconnect Steam Link, review the helper and run the following once.

```sh
cd ~/.local/share/nice-touch
sudo bash steamlink/setup.sh install
```

For a source checkout, first build and install Nice Touch as usual. Run `make steamlink/touch.bin` with Clang and GNU objcopy on the Frame, then run the setup command from the checkout. The release includes the assembled code. No Valve executable or binding file is distributed.

Enable **Steam Link input patch** below Mode in Nice Touch. Restart SteamVR on the Frame after changing this setting so the driver registers the matching profile, then reconnect. The CLI provides the same preference.

```sh
~/.local/share/nice-touch/build/nice-touch-ctl steam-link-patch on
~/.local/share/nice-touch/build/nice-touch-ctl steam-link-patch status
~/.local/share/nice-touch/build/nice-touch-ctl steam-link-patch off
```

The patch takes priority over the existing `steam-link on` compatibility mode. Turning the patch off restores the previous profile choice. Use `steam-link off` as well if you want the local Nice Touch profile.

## How it works

The privileged installation puts the helper in `/etc/nice-touch-link` and registers a systemd path unit and a one-shot service. The steamos group can change the on/off preference in `/var/lib/nice-touch-link/choice`. No privileged process runs in the input loop. On boot or a setting change, the service verifies the installed client, assembles temporary copies in `/run/nice-touch-link` and bind-mounts them over the client and resources. The driver uses Valve's Touch profile and Quest Plus models only when the helper reports success.

The patch checks the executable layout, instructions, imports, relocation tables and controller strings. Rebuilds can differ in build ID, debug metadata and unrelated read-only strings. Binding formatting and additional controller entries may change. Conflicting Touch mappings and unknown code are refused. This cannot verify changes in the PC receiver. If an update breaks input, turn the option off, restart Frame SteamVR and check `journalctl -u nice-touch-link.service -b`.

## Remove

Disconnect Steam Link and remove the helper before uninstalling Nice Touch. Restart Frame SteamVR afterward.

```sh
sudo bash ~/.local/share/nice-touch/steamlink/setup.sh remove
```

Removing the helper detaches its mounts and removes its units and preference. The original SteamVR installation stays on disk throughout.
