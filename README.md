# No Man's Sky DSX mod

![No Man's Sky](docs/cover-keyart.jpg)

Adaptive triggers, haptics, rumble and lightbar for **No Man's Sky** on PC, for
the non-Steam versions of the game, through
[DSX](https://store.steampowered.com/app/1812620/DSX/).

The game computes the controller effect state on every PC version, but only the
Steam build sends the trigger effects (through Steam Input). This mod reads the
same state in the non-Steam builds and forwards it to DSX, so the triggers,
haptics and rumble come from the real game effects, as on Steam.

The game can then use the PS4 profile in DSX, and DSX applies the triggers and
the rumble to the DualSense. No Steam Input and no direct HID access are needed.

## What it does

| Input | Effect |
|---|---|
| Game trigger effects | DualSense adaptive triggers through DSX (`TriggerUpdate`, all six game modes: feedback, weapon, vibration, slope feedback, multiple position feedback and multiple position vibration) |
| Game rumble | haptics (rumble on a pad without haptics) |
| Lightbar | blue when idle, orange with rumble or trigger activity, red flash on a strong hit |
| Menus, pause, close | the helper drops the mod effects when the game closes |

The colours and deadzone are in `NMSDualSense.ini`. The mod reads the file
when the game starts.

> **Store support:** this mod is only implemented for the **non-Steam**
> versions of the game (GOG, Microsoft Store / Xbox app). The **Steam**
> version is not supported yet; see
> [#1](https://github.com/Haddy18/nms-dsx-mod/issues/1).

## Requirements

- No Man's Sky on PC, non-Steam version (`Binaries\NMS.exe`), up to date.
- A DualSense for haptics and adaptive triggers. A DualShock 4 has no
  adaptive triggers and no haptics, so the mod sends rumble instead.
- DSX 3.2 or newer, running.
- In DSX: **Settings → Networking → Mod System** on (or **Incoming UDP** on,
  which the helper uses as a fallback).
- In DSX: the **PS4** profile for No Man's Sky. Do not use a PS5 profile: the
  game does not see that virtual controller.
- Steam Input not needed.

## Install

1. Download `nms-dsx-0.1.0.zip` from the
   [releases page](https://github.com/Haddy18/nms-dsx-mod/releases).
2. Copy these files into `...\No Man's Sky\Binaries\`:
   - `XINPUT9_1_0.dll`
   - `nms-dsx-helper.exe`
   - `NMSDualSense.ini`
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

## Settings

`NMSDualSense.ini`, next to the DLL, holds every number. The mod reads it when
the game starts, so close the game, edit the file, and start again. Delete the
file, or a line, to use the built-in defaults. `0` is off, `1` is on.

- `[General]`: `Enabled`, `UpdateHz` (10-50), `LogTelemetry`, `OwnOutput`
  (stops the game writing its own HID rumble so DSX owns the pad).
- `[Input]`: `PadType` (`auto`, `dualsense`, `ds4`) for the game's HID path,
  and `Deadzone`.
- `[Lightbar]`: `Enabled`, `Brightness`, `IdleColor`, `ActiveColor` (R,G,B),
  `FullAt`, plus the event flash `HitColor`/`HitFrom`/`HitMs` (strong game
  rumble: damage, crash) and the idle breathing `Pulse`/`PulseMs`.
- `[Rumble]`: `Enabled`, `MasterPercent`.
- `[Triggers]`: `Enabled` (game trigger effects to DSX).

## Build

```bash
./build.sh              # -> build/XINPUT9_1_0.dll and build/nms-dsx-helper.exe
./package.sh 0.1.0      # -> dist/nms-dsx-0.1.0.zip
```

Needs MinGW-w64 (`x86_64-w64-mingw32-g++` and `x86_64-w64-mingw32-gcc`), for
example: `winget install BrechtSanders.WinLibs.POSIX.UCRT`.

## How it works

- `XINPUT9_1_0.dll` is a proxy placed in `Binaries`. NMS imports
  `XINPUT9_1_0.dll`, and Windows loads the copy next to the executable before
  System32. The proxy forwards `XInputGetState` and `XInputSetState` to the real
  System32 DLL.
- On the first XInput call the proxy opens the shared queue
  `Local\NmsDsxQueue`, starts `nms-dsx-helper.exe` detached and installs the
  inline hooks in `NMS.exe`. Each hook checks its 5-byte prologue first. On
  another game build the hook is skipped and logged, never patched blindly.
- The game's controller effect state holds the vibration, and for each side a
  pointer to the trigger effect object and its strength scales. Steam's build
  turns that state into trigger effect data; the mod applies the same
  conversion rules and sends the result to DSX.
- Trigger positions come from `XInputGetState` (DSX's virtual pad) and from the
  pad's own HID reports. They drive the lightbar colour.
- Packets go to the helper through shared memory because DSX ignores effect
  packets sent from inside the game process. The helper sends `TriggerUpdate`,
  `RGBUpdate`, `Haptics` (or `Rumble` on a pad without haptics) and
  `ResetToUserSettings` through `\\.\pipe\DSX.Mod.v1`, or UDP as a fallback. It
  sends a keep-alive every few seconds and drops the mod effects when the game
  closes.

## Notes

- The game keeps the pad it exposes to the game as a virtual controller; the
  mod only reads the game state and answers.
- The adaptive trigger effects are the game's own: they appear when the game
  sets them (tools, vehicles, jetpack, and so on). The mod does not invent
  effects on trigger pressure.

## Contributing

Bug reports, fixes and support for other game builds are welcome. Open an issue
before a larger change, so the approach stays in one line.

### Report a bug or a mod that does not work

Open an issue with the **Bug report** template. Send logs as text or files, not
screenshots, and send both from the **same game session**:

- `Binaries\nms-dsx.log` (in the game folder, next to `NMS.exe`)
- `%LOCALAPPDATA%\nms-dsxhelper.log`

Before you start:

1. Close the game and delete both log files.
2. In `NMSDualSense.ini` set `LogTelemetry=1` and `OwnOutput=0`.
3. Start DSX (**Settings → Networking → Mod System** on, **PS4** profile, not
   PS5), then the game.
4. Play 2-3 minutes: use the multi-tool, a ship, a vehicle, take damage.
5. Close the game and send both logs with the issue. Say the game version and
   store (GOG, Xbox app, ...), mod version, DSX version, controller model and
   what you already tried.

The [Verify](#verify) section lists the lines a healthy session shows.

### Build and test

```bash
./build.sh              # -> build/XINPUT9_1_0.dll and build/nms-dsx-helper.exe
./package.sh 0.1.0      # -> dist/nms-dsx-0.1.0.zip (release and source)
```

Needs MinGW-w64 (`x86_64-w64-mingw32-g++` and `x86_64-w64-mingw32-gcc`), for
example: `winget install BrechtSanders.WinLibs.POSIX.UCRT`.

There is no automated test suite: the only end-to-end check is a game session
with DSX, the logs, and the DSX **Settings → Networking** live feed.

### Pull requests

- One change per pull request. Say what it changes and why.
- Hooks in `main.cpp` check their 5-byte prologue before patching. Keep that
  rule: on a new game build an unknown prologue must log and skip, never patch
  blindly.
- Play the change in game with DSX and send the logs from that session.
- New tunables go in the `NMSDualSense.ini` comments, the built-in defaults and
  the Settings section of this README.
- Keep the code, comments and docs in English.
- Contributions are MIT-licensed, like this project.

## Credits

- Trigger effect documentation: Nielk1 / Steam Input API headers.
- DSX Mod System helper pattern: the NFS and Watch Dogs DSX mods by Haddy18.
- Game key art: Hello Games. Used only to identify the game.

## License

MIT, see [LICENSE](LICENSE).
