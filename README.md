# Clip Audio Fix (Sunbird plugin, Windows)

Tries to fix two Discord Phoenix Clips problems:

- **Roblox clips with no game audio.** Discord records a game's sound by capturing one process (WASAPI process loopback). If it picks a launcher such as Bloxstrap or RobloxPlayerLauncher, or a process that has already exited, the clip is silent. The plugin points that capture at `RobloxPlayerBeta.exe` instead.
- **Crackly or poppy clip audio.** On the capture Discord opens, the plugin asks Windows for its high-quality resampler and a bigger buffer. A low-quality resampler and a buffer that overruns are the usual causes of pops, especially when your DAC runs at 96 or 192 kHz.

It also logs which process Discord captures, the audio format, and how many packets were dropped, and how loud the captured audio really is. That tells you which problem you actually have.

## Files

| File | What it is |
|---|---|
| `clip-audio-fix.js` | The Sunbird plugin. Install it from a file. |
| `dist/clipaudio.dll` | The native half, which hooks the Windows audio capture calls. |
| `native/clipaudio.c`, `native/build.sh` | Source code and the build command (MinGW-w64). |

## Install

1. In Discord, go to **Settings → Sunbird → Plugins → + URL** and paste
   `https://github.com/SuperCater/clip-audio-fix/blob/main/clip-audio-fix.js`
   (or download that file and use **+ File**).
2. Accept the native-library warning. The plugin reloads and downloads `clipaudio.dll` from [`dist/clipaudio.dll`](dist/clipaudio.dll) in this repo. Sunbird checks the file against the SHA-256 pinned in the plugin (`dd6b7185…58173`) and refuses anything else.
3. Restart Roblox (or turn Clips off and on), play for a bit, and save a clip.
4. Press **Show capture status**, or open the Sunbird console (Ctrl+Shift+X).

## Reading the status

- **Right target, `0% all-zero`, real dBFS level, but the clip is silent**: Discord received real game audio and lost it while saving the clip. That's a Phoenix bug, not something this plugin can reach.
- **Right target but ~100% all-zero**: Windows handed Discord silence for that process, e.g. the game renders audio from a different process.
- **Captures: 0** after saving a clip: Phoenix isn't using process loopback inside `Discord.exe` for clips. This plugin can't reach that path. Report it to Discord.
- **dropped** keeps rising: the capture is overrunning. Raise **Minimum capture buffer** (for example to 200).
- **fell back** is above 0: Windows refused the tuned settings and Discord's own were used.

## Rebuilding

Run `native/build.sh` (needs `x86_64-w64-mingw32-gcc`), copy the DLL to `dist/`, then put the new SHA-256 it prints into `LIB_SHA256` in `clip-audio-fix.js`.
