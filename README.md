# No Man's Sky DSX mod

![No Man's Sky](docs/cover-keyart.jpg)

Adaptive triggers, haptics, rumble and lightbar for **No Man's Sky** on PC, for
the non-Steam versions of the game, through
[DSX](https://store.steampowered.com/app/1812620/DSX/).

The game computes the controller effect state on every PC version, but only the
Steam build sends the trigger effects. This mod reads the same state in the
non-Steam builds and forwards it to DSX, so the triggers, haptics and rumble
come from the real game effects.

> **Store support:** only the **non-Steam** versions (GOG, Microsoft Store /
> Xbox app) are implemented. The **Steam** version is not supported yet; see
> [#1](https://github.com/Haddy18/nms-dsx-mod/issues/1).

## What it does

| Input | Effect |
|---|---|
| Game trigger effects | DualSense adaptive triggers through DSX (`TriggerUpdate`, all six game modes) |
| Game rumble | haptics (rumble on a pad without haptics) |
| Lightbar | blue when idle, orange with rumble or trigger activity, red flash on a strong hit |
| Menus, pause, close | the helper drops the mod effects when the game closes |

The colours and deadzone are in `NMSDualSense.ini`. The adaptive trigger effects
are the game's own: they appear when the game sets them (tools, vehicles,
jetpack, and so on).

## Requirements

- No Man's Sky on PC, non-Steam version (`Binaries\NMS.exe`), up to date.
- A DualSense for haptics and adaptive triggers. A DualShock 4 gets rumble
  instead.
- DSX 3.2 or newer, running.
- In DSX: **Settings → Networking → Mod System** on (or **Incoming UDP** on,
  used as fallback), and the **PS4** profile for No Man's Sky. Do not use a
  PS5 profile.
- No Steam Input needed.

## Install

1. Download `nms-dsx-0.1.0.zip` from the
   [releases page](https://github.com/Haddy18/nms-dsx-mod/releases).
2. Copy these files into `...\No Man's Sky\Binaries\`: `XINPUT9_1_0.dll`,
   `nms-dsx-helper.exe`, `NMSDualSense.ini`.
3. Start the game. There is no key to press and no menu to open.

To remove the mod, delete the three files from `Binaries`. If a game update or
an anti-cheat changes the binary, the hooks check their prologues and skip
themselves instead of patching blindly.

## Verify

- `Binaries\nms-dsx.log`: says the queue is ready, the helper started, which
  hooks were installed and the effect state the game sends.
- `%LOCALAPPDATA%\nms-dsxhelper.log`: says pipe or UDP, DSX replies and
  diagnostics.
- DSX Settings → Networking live feed shows packets from `nms-dsx`.

## If it does not work

Check these in order. After each change, restart DSX and the game.

1. **DSX Mod System.** In DSX open **Settings → Networking** and turn on **Mod
   System** (and **Incoming UDP** as fallback). Turn on adaptive triggers,
   lights and haptics/rumble. DSX must run before the game.
2. **PS4 profile.** In DSX set the profile for No Man's Sky to **PS4** (or
   **Xbox**). Do not use a **PS5** profile: the game does not see that virtual
   controller.
3. **Hide the real controller with HidHide.** Without it the game may see both
   the real DualSense and the DSX virtual pad (double input, spinning camera,
   or no effect). Install HidHide, open its Configuration Client, enable
   **Device Hiding**, select the physical controller, and add DSX and
   `NMS.exe` to the Applications tab. Reconnect the pad. Do this once for USB
   and once for Bluetooth.
4. **Disable Steam Input** if you launch the game from Steam or another
   launcher: Properties → Controller → Disable Steam Input, and turn off Steam
   controller support in **Steam → Settings → Controller** while testing.
5. **Close other controller tools.** DS4Windows, reWASD, JoyShockMapper and
   x360ce must not run together with DSX.
6. **Test with a USB cable.** Use a data cable and check Windows sees the pad
   in `joy.cpl`. Haptics need USB; some effects are limited over Bluetooth.
7. **One controller.** Disconnect extra pads, wheels or joysticks, or select
   your DualSense in DSX. The mod sends to controller index `0`.
8. **Same elevation.** If the game runs as administrator, run DSX as
   administrator too.
9. **Let DSX own the pad.** `OwnOutput=1` in `NMSDualSense.ini` stops the game
   writing its own HID rumble. Set `OwnOutput=0` while debugging.
10. **Check the logs.** If DSX receives packets but the game has no effects,
    the problem is the profile or the pad. If DSX receives nothing, the problem
    is the install, the XInput proxy or the hooks (a game update can move the
    prologues; the log says `hook skipped`).
11. **A DualShock 4** has no adaptive triggers or haptics; the mod sends rumble
    instead.

To report a bug, open an issue with the **Bug report** template and send both
logs from the same session as text files. Steps and full details are in
[docs/reference.md](docs/reference.md).

## Settings

`NMSDualSense.ini` next to the DLL holds every number: `[General]`, `[Input]`,
`[Lightbar]`, `[Rumble]` and `[Triggers]`. Close the game, edit, start again.
See [docs/reference.md](docs/reference.md#settings).

## Build and contributing

Build and pull request rules are in
[docs/reference.md](docs/reference.md#build). Bug reports and pull requests
are welcome; keep the code, comments and docs in English.

## Credits

- Trigger effect documentation: Nielk1 / Steam Input API headers.
- DSX Mod System helper pattern: the NFS and Watch Dogs DSX mods by Haddy18.
- Game key art: Hello Games. Used only to identify the game.

## License

MIT, see [LICENSE](LICENSE).
