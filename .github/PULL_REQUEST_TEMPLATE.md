## What changes

<!-- What the pull request changes. One change per pull request. -->

## Why

<!-- The bug it fixes, or what it adds. Link the issue if there is one. -->

## Testing

- [ ] `./build.sh` builds without errors.
- [ ] I played it in game with DSX and the effects work (say what you tried: multi-tool, ship, vehicle, damage).
- [ ] New hooks check their 5-byte prologue and log and skip on an unknown build; no blind patch.
- [ ] I updated the `.ini` comments and the README when a setting changed.

Logs from the test session (mod log with `LogTelemetry=1` + helper log):

```
Binaries\nms-dsx.log
%LOCALAPPDATA%\nms-dsxhelper.log
```
