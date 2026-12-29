# Nice Touch

Use Quest 3 Touch Plus controllers with the Steam Frame, and switch between them and the Frame's own controllers just by picking one up.

Nice Touch runs on the Frame and connects your Touch Plus controllers through the Frame's built-in controller radio. You don't need a dongle. In SteamVR the controllers appear as Oculus Touch controllers, so games with Touch bindings work. The Frame's cameras track them.

## Requirements

- A Steam Frame with SteamVR
- One or two Quest 3 Touch Plus controllers
- An internet connection for the install

## Install

Open a terminal on the Steam Frame and run this as your regular user:

```sh
curl -fsSL https://raw.githubusercontent.com/Futuremappermydud/nice-touch/main/install.sh | bash
```

Restart SteamVR when it finishes. **Nice Touch** then appears in Steam's app launcher.

## Pair your controllers

You pair each Touch Plus once.

1. Open **Nice Touch** from Steam's app launcher.
2. Press **Pair**.
3. On the left controller, hold **Menu** and **Y** until the light blinks. On the right controller, hold **Meta** and **B**.
4. Keep the controller close until the app shows **Paired**. You can pair the other hand in the same session.

Your Steam Frame controllers disconnect while pairing runs and come back when it ends. A newly paired Touch Plus reboots before making its first connection.

### MX Ink stylus

The Logitech MX Ink works as your right hand, with or without Touch Plus controllers.

1. In **Nice Touch**, press **Pair** next to **MX Ink**.
2. Hold the stylus's **back button** and **Meta** button for 4 seconds, until its light blinks.
3. Keep it close until the app shows it's paired.

While the stylus is awake it takes the right Touch Plus's place. When it goes to sleep, the right Touch Plus can connect again. Press the tip for trigger, squeeze the side for grip, and use the front and back buttons for A and B. Apps with their own MX Ink support need [an optional OpenXR layer](docs/mx-ink.md#openxr-layer).

## Switching controllers

The Frame's radio serves one pair of controllers at a time: either the Steam Frame controllers or the Touch Plus. In **Automatic** mode, Nice Touch switches to whichever pair you wake:

- **To use the Touch Plus**, pick one up and press a button. It takes over in a few seconds, and the Frame controllers turn off.
- **To use the Frame controllers**, press the Menu button on one.

The Nice Touch app shows which pair is in use, whether each hand is connected, and its battery level. It also lets you:

- press **Switch now** on the standby pair to switch at once;
- choose a mode: **Automatic**, **Steam Frame only** or **Touch Plus only**.

## Using the Touch Plus in SteamVR

- Tap **Menu** (left) or **Meta** (right) to open or close the SteamVR dashboard.
- Hold either of those buttons and squeeze a trigger to take a screenshot.
- Buttons, sticks, triggers, grips, capacitive touch and haptics all work.
- Hand skeletal input isn't supported yet, so games use their own hand poses.

If the controllers' lights are hidden from the cameras, for example when the controllers touch, tracking falls back to the controllers' motion sensors until the cameras see them again.

### Steam Link and camera tracking

If the PC loses controller tracking or you see two dashboards while streaming, try the experimental [Steam Link mode](docs/steamvr-driver.md#steam-link). Run `~/.local/share/nice-touch/build/nice-touch-ctl steam-link on` and restart SteamVR. Use `off` to restore normal Touch bindings.

### Optional extended-volume tracking (experimental)

When the LEDs face away, the [EVPR worker](docs/evpr.md#trying-extended-volume-tracking-on-the-frame) can use camera images to estimate controller motion. It can also move a hand incorrectly. It stays off unless you enable it.

To install Nice Touch and extract the model in one step, supply your own **full Quest 3 firmware ZIP** on the Frame. For this prerelease, use the versioned installer after the release is published.

```sh
curl -fsSL https://raw.githubusercontent.com/Futuremappermydud/nice-touch/1.2.0-rc.2/install.sh | bash -s -- 1.2.0-rc.2 --firmware-zip "$HOME/Downloads/quest-3-update.zip"
```

You can replace the file path with a quoted direct HTTPS link. For a firmware archive that lists updates on a `Quest_3_firmware` page, replace `--firmware-zip "…"` with `--firmware 'https://your-archive.example/'`. The installer uses Python 3, checks the extracted model on the CPU and keeps it in your user state directory across updates. The installer never uploads your firmware.

Already installed this version? [Install just the model](docs/evpr.md#install-or-upgrade) without downloading Nice Touch again. You still need a Quest 3 camera calibration and access to the Frame’s tracking cameras. Follow the [calibration and replay checks](docs/evpr.md#calibrate-and-test) before enabling the service. Hexecutor is optional.

## Updating

The Nice Touch app checks for new releases. When one is available, an **Update** button appears in the app's status line. After the update installs, press **Restart SteamVR** to finish.

You can also update by running the install command again.

## Troubleshooting

The app shows a message when something needs attention, along with what to do. Common ones:

- **"No Touch Plus was paired."** Follow [Pair your controllers](#pair-your-controllers).
- **"The Touch Plus can't connect right now."** Nice Touch keeps retrying. Switching to Steam Frame and back often helps.
- **"The controller service has stopped."** Restart the Steam Frame.

## Uninstall

```sh
bash ~/.local/share/nice-touch/steamvr/uninstall.sh
```

Then restart SteamVR. Your pairings stay in `~/.local/state/nice-touch` in case you reinstall. Delete that folder to remove them.

## For developers

To build from source, or to read how this works and what was learned from the Quest 3 and the Frame, see [TECHNICAL.md](TECHNICAL.md).
