# ps4web: PS4 Remote Play in your browser (view only)

Status: **written, not compiled, not tested.** Nothing here has run against a real PS4 yet.
License: AGPL-3.0 (it links Chiaki). Add the AGPL-3.0 text as `LICENSE` before publishing.

## How it works
Chiaki's protocol library (C) talks to the PS4. `ps4web.exe` forwards the raw H.264 and Opus
packets over a localhost WebSocket (127.0.0.1:8765 only). Your browser decodes them with WebCodecs,
so the old CPU never needs FFmpeg, OpenGL 3.2, AVX or a GPU. No input is ever sent to the PS4
(only a neutral keep-alive state that the protocol requires).

## Build (no compiler needed on your PC)
1. Create a free GitHub repo and upload this folder.
2. Actions tab > "build-windows" > Run workflow. Wait for it to finish.
3. Download the `ps4web-windows-x64` artifact. If the build fails, send me the log; the likely
   culprit is a Chiaki function signature in `src/bridge.cpp`.

## First-time setup
1. PS4: Settings > Remote Play Connection Settings > enable Remote Play, then Add Device (shows an 8-digit PIN).
2. Get your PSN AccountID (base64) once. This is the only step that touches Sony's servers.
3. Run: `ps4web.exe register <PS4-IP> <PIN> <AccountID-base64>`
   Keys are saved encrypted (Windows DPAPI) in `%APPDATA%\ps4web\console.bin`.

## Daily use
Run `ps4web.exe`, open http://127.0.0.1:8765 in Chrome or Edge, click Connect.
The stream is requested at 640x360, 30 FPS.

## Troubleshooting
- A log is written to `%APPDATA%\ps4web\ps4web.log`. Send it to me if anything fails.
- Registration fails with 403 or a "reason" code: wrong PIN (it expires), wrong AccountID, or PS4 not in Add Device mode.
- Black picture: wait for the first keyframe (up to a few seconds), or click Disconnect then Connect.
- No audio: audio starts only after you press Connect (browser rule).
- Stutter: open Diagnostics. "Dropped" rising with a full decode queue means the browser decode is the bottleneck.

## Verified / unverified
| Item | State |
|---|---|
| Web page, WebSocket relay, DPAPI storage | written |
| Chiaki glue (`bridge.cpp`) | written from memory of v2.2.0 API, expect small fixes |
| Compiles on MSVC | unverified |
| Registers with PS4 FW 11.02 | unverified |
| 640x360@30 on i5-650 | unverified |
