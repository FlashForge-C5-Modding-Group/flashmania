# Sonic Mania for the Creator 5

The [Sonic Mania decompilation](https://github.com/RSDKModding/Sonic-Mania-Decompilation) on the printer's touchscreen, with a C5 render device for its RSDKv5 engine. It needs `Data.rsdk` from a copy of the game you own: none of the game's data is here.

## What the C5 device does

- **Display:** the engine draws every frame in software (RGB565). The device fills the 800x480 landscape view with it, at 400x240 doubled, turned to the panel's portrait framebuffer the way GrumpyScreen's `display_rotate: 1` is (`C5_ROTATE=3` for the other way up). Full-screen images and Theora videos are shown the same way. Fades use the engine's dimming. Split screen shows the first player's view. The framebuffer has two pages (480x1600): each frame is drawn into the one not shown, then switched to whole. The driver takes a switch at the panel's next refresh but has no working `FBIO_WAITFORVSYNC` to say when. So the device reads the display controller's `DC_RDMA_CHAIN_SITE` (0x13050000 + 0x2204) through `/dev/mem`, read only: it shows a page's descriptor as soon as a switch is asked for, and goes back to its usual value at the refresh that takes the switch. The old page is drawn into only after that. A display thread does that waiting and the copy to the panel, from three frame buffers in RAM: the game makes each frame at its own 60 Hz, hands it over and carries on, so it never waits for the panel and always runs at the right speed. A frame is only left out if the game is late with the next. `C5_THREAD=0` draws inline instead, with the game waiting for the panel. Without `/dev/mem`, or with `C5_DPU=0`, it waits a full refresh (16.7 ms) after each switch instead, which is slower. On exit the display goes back to the first page, where GrumpyScreen draws.
- **Video:** decoding a Theora frame takes longer than a game frame on this CPU, so `src/C5Video.cpp` replaces the engine's `ProcessVideo` (patched into `Video.cpp`). A video thread decodes up to three frames ahead and converts each to 400x240 straight away. The game thread keeps the engine's timing and only puts up a frame that's ready. If one is late, the last frame stays up a little longer and the game doesn't slow down.
- **Input:** USB keyboards and gamepads, read from `/dev/input`, and looked for again every 2 seconds, so they can be plugged in while it runs. The touchscreen is left out. Keyboards are the engine's keyboard. Each gamepad is a gamepad to the engine, as on the SDL2 build: the game shows pad buttons (Xbox, PlayStation, Switch or Saturn, from the pad's name), reads both sticks and the triggers as they are, and each pad can be its own player. A pad plugged back in gets its player back. A tap shorter than a frame still counts. Wired Xbox 360 (XInput) pads and their clones aren't in `/dev/input` (the printer's kernel has no `xpad` driver), so the game claims their XInput interface through usbfs (`/dev/bus/usb`) and reads its reports itself, on a thread per pad that waits for each report, so every frame sees the pad as it is right then.
- **Analog steering in the UFO special stages:** `patch_mania.py` makes the UFO stages turn as far as the left stick is pushed: from a quarter of a full turn at the stick's 0.3 dead zone to a full turn at 0.85, on the ground and in the air. The d-pad, the keyboard and a stick pushed all the way turn exactly as before.
- **Faster UFO special stages:** the engine transformed, projected and lit every face corner of its 3D models, so a vertex shared by four faces was worked out four times. `src/C5Scene3D.cpp` (patched into `Scene3D.cpp`) does each vertex once per frame and copies it to its corners, with the engine's own arithmetic, and the floor looks a tile up only when the position moves into another one. The picture is the same, pixel for pixel; `C5_FAST=0` turns this off to compare.
- **Audio:** the printer has no speaker for this, so the sound goes to a browser. The game serves a page on port 8095: open `http://<printer>:8095` on a phone or PC on the same network and tap **Start audio** (`mania.sh` prints the address). It streams 44.1 kHz 16-bit stereo, about 176 KB/s, over a WebSocket, and keeps about 80 ms of it buffered: the page plays up to 2% faster or slower to hold the buffer there, so a Wi-Fi hiccup or the two clocks drifting apart doesn't leave the sound behind the picture (300 ms at most). Up to 4 pages can listen. Nothing is mixed while none is open, so the music waits for you. The page uses `ScriptProcessorNode`, as `AudioWorklet` needs HTTPS.

| Gamepad | Keyboard | In the game |
|---|---|---|
| D-pad, left stick | Arrows | Move |
| A (south) | A | Jump |
| B (east) | S | Jump, back in menus |
| X (west) | Q | Jump |
| Y (north) | W | Swap character (Encore), debug mode |
| Start | Enter | Start, pause |
| Back / Select | Tab | Select |
| Guide / Mode | Esc | Dev menu, when enabled |

## Settings

| Variable | Meaning |
|---|---|
| `C5_ROTATE` | `3` turns the picture upside down. `mania.sh` matches GrumpyScreen, HelixScreen or HappyScreen |
| `C5_BENCH` | Set to print the frame rate, and how long showing each frame takes, every 300 frames |
| `C5_FB_RAW` | A file to draw into in place of `/dev/fb0`, for running off the printer |
| `C5_AUDIO_PORT` | The sound page's port, 8095 by default. `0` turns the sound off |
| `C5_THREAD` | `0` draws on the game's own thread instead of a display thread |
| `C5_DPU` | `0` times page switches by the clock instead of reading the display controller |
| `C5_PAGES` | `1` draws straight into the shown page, as before: it tears, but works if a display driver ignores page switches |
| `C5_LOG` | `1` writes the engine's log to `log.txt` (every file loaded, and more). Off by default: no log is kept |
| `C5_FAST` | `0` turns off the engine shortcuts in `src/C5Scene3D.cpp` and the floor's tile lookup, to compare. They draw the same pixels |

## Build

```sh
./build.sh ingenic   # for the printer: static, with Ingenic's toolchain
./build.sh host      # for this machine, to try with C5_FB_RAW
```

It needs `cmake`, `git`, `curl` and `python3`. It checks out the decompilation at a pinned commit, adds the C5 device to its engine with `patch_rsdk.py` and the game changes with `patch_mania.py`, and builds libogg and libtheora (checksums pinned) once into `$WORK` (`~/c5mania-build`). The output is `dist/<mode>/RSDKv5U`.

## Run

### As an OpenCreator plugin

```sh
oc-plugin install https://github.com/FlashForge-C5-Modding-Group/flashmania.git
```

The install puts the game in `/usr/data/opencreator/plugins/.data/sonic-mania`, which is kept across updates and reinstalls. Copy `Data.rsdk` there over SFTP or scp. A `Data.rsdk` already elsewhere in `/usr/data` is found and linked instead (no second 200 MB copy), with its `Settings.ini` and saves. Then run the `SONIC_MANIA` macro from Fluidd, Mainsail or GrumpyScreen's Console → Macros; `SONIC_MANIA_STOP` quits. The plugin is for SoC installs: on a tunneled printer Klipper runs on the other computer.

### By hand

Copy `RSDKv5U`, `mania.sh` and `Data.rsdk` into one folder on the printer, then run `mania.sh`. Like Doom's launcher, it won't start during a print, stops GrumpyScreen, HelixScreen or HappyScreen while the game runs, quits the game if a print starts, and brings the screen back afterwards. The game keeps `Settings.ini` and its saves in that folder. It runs at niceness 10, below Klipper, also when started from a macro.
