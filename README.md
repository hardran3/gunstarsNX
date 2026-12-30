# GunstarsNX

Nintendo Switch port of [gunstars](https://github.com/1nputs/gunstars), the C rewrite of Gunstar Heroes that runs on the portable Mega Drive runtime [pulseman](https://github.com/1nputs/pulseman).

This is a Switch-only fork of gunstars 0.2.2 (upstream commit `bb41264`). It is not meant for the desktop builds of upstream.

GunstarsNX contains no game data. Bring your own copy of the game.

## Status

It runs on a Switch under Atmosphère (homebrew menu or title override). Seen on the console:

- Boot, menu, ROM picker, display, sound, controllers, save states, captures.
- All 7 pixel upscalers on the GPU: Scale2x, Scale3x, MMPX 2x, MMPX 4x, xBR 2x, xBR 3x, xBR 4x. Scale2x/3x, MMPX 2x/4x and xBR 2x/3x/4x hold 60 FPS at 1280x720. MMPX uses an indexed two-pass shader. While MMPX or xBR is selected, the app asks the Switch for the 460.8 MHz handheld GPU profile (memory clock unchanged) and restores the startup profile when another scaler is selected or the app exits.
- Audio at 48 kHz through libnx `audren`; game, render and audio threads pinned to cores 0, 1 and 2.
- True 60 Hz playback with vsync on: each game frame locks to the screen refresh, and NTSC audio is resampled by 0.13% (about 2 cents higher) so the sound buffer stays level. PAL, fast-forward, slow motion, netplay and vsync off keep the old timing.
- On-screen messages, FPS counter (averaged over 2 s), SaltyNX FPS block for Status Monitor Overlay, ReverseNX-RT handheld/docked mode support, software keyboard, `sdmc:/` ROM browser.
- Controls page on the Switch: game buttons and system buttons (menu, rewind, fast-forward) mapped to controller buttons.
- Online play with a PC running upstream gunstars 0.2.2 (the Switch reports the upstream build id for netplay).
- Widescreen (beta): a 400x224 gameplay picture with 40 px extra on each side. Turn it on in the Video menu ("Widescreen"), or set `video.widescreen = 16:9` in `settings.ini`. It is off by default, and it is ignored in netplay. The wide side bands are new and may have visual bugs in some rooms.

Not tested yet: netplay between two Switches, software keyboard on hardware, real dock/undock, sleep/wake, long audio runs, PAL games with the 60 Hz lock.

## Install

1. Get the release zip from the Releases page (or build it, see below) and copy `switch/gunstarsNX/` to the root of the SD card:
   `sdmc:/switch/gunstarsNX/`
2. Put your own ROM in that folder as `Gunstar Heroes (U) [!].gen`, or pick it from the ROM page in the menu.
3. Launch `gunstars.nro` from the homebrew menu. Title override is fine.

The app folder holds `settings.ini`, `states/`, `screenshots/`, `videos/` and `gunstars.log`. Copy `gunstars.log` if you need to report a problem.

### Default controls (handheld Joy-Cons and Pro Controller)

| Button | Action |
| --- | --- |
| D-pad / left stick | move |
| Switch Y | Mega Drive A (weapon) |
| Switch B | Mega Drive B (shoot) |
| Switch A | Mega Drive C (jump) |
| Plus | Start |
| Minus | open the menu |
| L | Rewind (held) |
| R | Fast-forward (held) |

Menu: D-pad moves, Switch A or Plus confirms, Switch B or Minus goes back. Remap game buttons and system buttons (menu, rewind, fast-forward) on the Controls page. Other system buttons (pause, slow motion, frame step, save replay, record, screenshot, mute, volume) can be set in `settings.ini` with `controller.pause`, `controller.slow_motion`, `controller.frame_step`, `controller.save_replay`, `controller.record`, `controller.screenshot`, `controller.mute`, `controller.volume_down` and `controller.volume_up`. Values are SDL names: `a` is Switch B, `b` is Switch A, `x` is Switch Y, `y` is Switch X; `leftshoulder` is L, `rightshoulder` is R, `lefttrigger` is ZL, `righttrigger` is ZR, `back` is Minus, `start` is Plus.

## Build

Needs podman with the devkitPro image `docker.io/devkitpro/devkita64:latest` (GCC, libnx, SDL2, Mesa/EGL).

```
cd gunstars
tools/build_switch.sh        # or: make switch
```

Output:

- `gunstars/build/switch/gunstars.nro`
- `gunstars/build/gunstarsNX-switch.zip`

The script builds the pulseman core, the SDL2 platform, the game and the native files, then links with libnx and packs the NRO with `nacptool` and `elf2nro`. The icon comes from `gunstars/icon.jpg` (256x256, made from `gs_icon.png`). Switch flags include `-fsigned-char` and `-Werror`.

## Layout

| Path | Contents |
| --- | --- |
| `gunstars/` | The game: upstream gunstars source plus the Switch port |
| `gunstars/native/switch_gles.c` | OpenGL ES 2 renderer and GPU upscaler shaders |
| `gunstars/native/switch_saltynx.cpp` | SaltyNX FPS and ReverseNX-RT blocks |
| `gunstars/native/switch_clock.c` | Handheld GPU clock request for MMPX/xBR |
| `gunstars/tools/build_switch.sh` | Switch build and zip |
| `gs_icon.png` | Source icon |

## Changes from upstream gunstars

- Switch OpenGL ES 2 renderer (`native/switch_gles.c`) replaces SDL's renderer under `__SWITCH__`. Pixel upscalers draw on the GPU into an FBO; the same screen, mask, FPS and menu paths draw it. The CPU path stays as fallback.
- libnx `audren` 48 kHz audio output in the SDL2 platform, core pinning, and a pthread core-mask wrapper in `native/main.c`.
- True 60 Hz lock to the screen refresh with vsync on: a 1/60 s floor guards pacing, and NTSC audio is resampled by 0.13%.
- Switch menu buttons (A confirms, B goes back), software keyboard, on-screen toasts, FPS counter (averaged over 2 s) and FPS overlay.
- SaltyNX FPS block and ReverseNX-RT mode block (no plugin needed); ReverseNX-RT resizes between 1280x720 and 1920x1080.
- Official APM handheld GPU profile request (460.8 MHz, fallback 384 MHz) while MMPX or xBR is active; the startup profile returns when it is not.
- Switch Controls page for game buttons and system buttons (menu, rewind, fast-forward).
- `sdmc:/switch/gunstarsNX` app folder and `gunstars.log`.
- Widescreen (beta): 400x224 gameplay picture with 40 px side bands; off by default. Some rooms may still have visual bugs.
- Netplay socket init, IPv4 `sin_len`, and the upstream build id in the netplay identity so it joins PC games on upstream 0.2.2. The startup log shows the Switch build id.
- `make switch` target and `tools/build_switch.sh`; NRO icon.

## Credits and license

This fork uses the same MIT license as upstream gunstars (`gunstars/LICENSE`). Gunstar Heroes is a trademark of Sega and Treasure. This project grants nothing over the game itself, its name or its data.

- gunstars and pulseman: MIT (`gunstars/LICENSE`, `gunstars/ext/pulseman/LICENSE`).
- ymfm: BSD-3-Clause. Nuked-OPN2: LGPL-2.1.
- MMPX, xBR, Scale2x/Scale3x: their authors' MIT-licensed algorithms.
- SDL2, libnx, devkitPro, Mesa.
