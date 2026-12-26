# ghost-shot

F8 screenshots for GTA San Andreas and SA-MP that don't freeze the game.

The stock SA-MP screenshot can stop the game for a second or more, especially at high resolutions. With ghost-shot
the game thread only grabs the frame. PNG encoding, disk and clipboard work run on a background thread.

Measured on one PC at 3840×2160, longest frame after pressing F8:

| | Longest frame |
|---|---|
| Stock screenshot (first ghost-shot build also running) | about 3 s |
| ghost-shot | 30–39 ms (usual frame: 8–10 ms) |

## Features

- One folder per day: `Documents\GTA San Andreas User Files\SAMP\screens\2026-12-26\17-31-05.png`
- Every screenshot is also copied to the clipboard, ready for Ctrl+V
- A small on-screen notification (in Russian) that never appears in the screenshot
- 8-bit and 10-bit color, MSAA
- No network access and nothing sent to the server

## Install

1. Copy `ghost-shot.asi` next to `gta_sa.exe`. An ASI loader is required.
2. Restart the game and press F8.

To uninstall, delete the file. If something goes wrong, see `ghost-shot.log` next to the plugin.

## Build

Requires MinGW-w64 (`g++-mingw-w64-i686-posix` on Debian and Ubuntu). There are no third-party libraries.

```sh
sh build.sh       # build/ghost-shot.asi
sh test/run.sh    # Direct3D 9 test window, needs Wine
```

## How it works

- Hooks `Present` and `Reset` of Direct3D 9. Addresses come from a temporary device, not from game or SA-MP offsets.
- Copies the back buffer on the GPU, waits up to 8 frames for it, then reads it into system memory.
- Encodes PNG with the Windows Imaging Component.
- Takes F8 before SA-MP sees it, so the stock screenshot does not run.
- If the device is reset during a capture (Alt+Tab), the screenshot is taken again.
