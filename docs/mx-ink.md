# Logitech MX Ink

The stylus joins the same Pulsar network as the Touch Plus pair and is always the right hand.

| Stylus | SteamVR input |
| --- | --- |
| Tip pressure | Trigger |
| Side pressure | Grip |
| Front button | A |
| Back button | B |
| Meta button | System |

## Sharing the right hand

Only one right hand is hosted at a time. An awake stylus takes the slot from the right Touch Plus, which gets it back once the stylus sleeps. If no right Touch Plus is paired, the stylus keeps the slot and nothing swaps. When the radio goes back to the Frame controllers, the service puts a connected stylus to sleep, because an awake one keeps asking to connect and would look like it had just been picked up.

In [Steam Link mode](steamvr-driver.md#steam-link) the stylus appears as a right Frame controller, like the Touch Plus.

## Pairing

Use the **Pair** button on the MX Ink row, or `nice-touch-ctl pair stylus`, then hold the back and Meta buttons for 4 seconds. The bond is saved to `~/.local/state/nice-touch/stylus.bond.json`; delete it and restart `nice-touch.service` to forget the stylus. [How pairing works](pairing.md) covers the exchange.

`nice-touch-pair --scan 30` lists every controller in pairing mode with its type word.

## OpenXR layer

SteamVR doesn't offer `XR_LOGITECH_mx_ink_stylus_interaction`, so apps with MX Ink support see a Touch controller. The layer in `openxr/` adds the extension. It is off by default: in apps that use the extension, it reports whatever is in the right hand as a stylus, including a right Touch Plus.

To turn it on for native Linux apps:

```sh
nt=~/.local/share/nice-touch
layers=~/.local/share/openxr/1/api_layers/implicit.d
mkdir -p "$layers"
sed "s|@LIBRARY@|$nt/build/libXrApiLayer_nicetouch_mx_ink.so|" \
  "$nt/openxr/XrApiLayer_nicetouch_mx_ink.json.in" > "$layers/XrApiLayer_nicetouch_mx_ink.json"
```

Delete that JSON file to turn it off, or set `DISABLE_XR_APILAYER_NICETOUCH_MX_INK=1` for one app. For Android apps, build with `make android-layer ANDROID_NDK=…`; the header of [`mx_ink_layer.c`](../openxr/mx_ink_layer.c) says where Lepton loads it from.
