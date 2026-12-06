# whisky-yaagl-fps-unlock

Native Windows helper used by [whisky-yaagl](https://github.com/git8e/whisky-yaagl) to change the Genshin Impact frame-rate limit.

The helper is deliberately small and has no UI:

- Only works with `GenshinImpact.exe` and `YuanShen.exe`.
- Starts only when the Whisky feature is enabled.
- Waits for the game process if it is launched later.
- Waits for the game window and a valid frame-rate value before opening the
  process, so Genshin's early-startup protection is not disturbed.
- Resolves the frame-rate address with the MIT-licensed pattern from
  [34736384/genshin-fps-unlock](https://github.com/34736384/genshin-fps-unlock).
- Uses a short-lived read-only handle for address resolution, then closes it.
- Opens a write-capable handle only for the instant of a write and closes it
  immediately; no handle to the game process is kept open while it runs.
- Writes only when the requested cap changes, not on every poll.
- Restores the original value when the feature is disabled.
- Writes status and errors to JSON/log files supplied by Whisky.

## Build

The GitHub Actions workflow builds the executable on Ubuntu with MinGW:

```sh
CXX=x86_64-w64-mingw32-g++ scripts/build.sh dist/hk4e-fps-unlock.exe
```

The result is a statically linked x86_64 Windows executable with no .NET or
MinGW runtime DLL dependencies.

## Release assets

Each `v*` tag publishes:

- `hk4e-fps-unlock.exe`
- `hk4e-fps-unlock.exe.sha256`

Whisky pins a release tag and downloads these assets during its own build. The
helper repository can be updated independently, but Whisky does not follow
`latest` automatically so builds remain reproducible.

## License

MIT. The address resolution is derived from
[34736384/genshin-fps-unlock](https://github.com/34736384/genshin-fps-unlock).
