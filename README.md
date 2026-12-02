# Rally de Europe (PS1) VR

An unofficial mod that lets you play **Rally de Europe for the PlayStation** in virtual reality on PC. The program runs
the original game code and redraws the world in true stereoscopic 3D: you sit at the driver's eye, look into the
corners and around you with your head, and drive with a gamepad. Stages, cars, opponents and rules are the original
game's; only the game's own graphics are shown (no cockpit or other objects are added), with its HUD on a panel in
front of you and a working 3D rear-view mirror.

> A fan project, not affiliated with or endorsed by Prism Arts. "Rally de Europe" is a trademark of its respective
> owners. This repository does **not** contain the game or any part of it.

☕ **Enjoying this mod?** If you'd like to say thanks, you can buy me a coffee on [Ko-fi](https://ko-fi.com/migcar69). Every coffee keeps the next PS1 game coming to VR. Thank you!

## Requirements

- **Your own copy of the game**: Rally de Europe, **Japanese release (SLPS-02679)**, as a `.cue` + `.bin` disc image
  made from your CD (full 2352-byte sector copy). Other releases do not work: the program tells you at startup.
  `.iso`, `.chd` and `.pbp` are not supported (convert them to `.bin`/`.cue`).
- Windows 10/11 64-bit, a DirectX 11 graphics card.
- A PC VR headset with an **OpenXR runtime** (SteamVR, or the Meta / Oculus PC app). Tested with **PS VR2**,
  **Pico Neo 3 Link** and **Oculus Rift S** (through SteamVR).
- A **gamepad**: a DualSense (USB or Bluetooth, read directly: no Steam Input needed, analog triggers, vibration and
  adaptive trigger resistance) or any XInput pad (Xbox and compatibles). Without a pad the VR motion controllers are
  used as one.

No PlayStation BIOS is needed.

## Installation

1. Download the zip from the [Releases](../../releases) page and extract it to a folder.
2. Copy your disc image (`.cue` and `.bin`) into the same folder. The file name does not matter: the program takes any
   `.cue` it finds there (or start it with `--cue path\to\disc.cue`).
3. Start SteamVR, turn on the headset, then run **`Play in VR.bat`**. `Play on PC.bat` plays in a window on the desktop.

The game's menus are mostly in English. Saves go to `memcard0.mcd` in the program's folder (OPTIONS → DATA SAVE / DATA
LOAD in the game).

## Controls

Keep the game's controller setting on **TYPE E** (its default for an analog pad).

| Pad (DualSense / Xbox) | Game |
|---|---|
| Left stick | steering (analog) |
| R2 / RT (or Cross / A) | accelerator |
| L2 / LT (or Square / X) | brake |
| R1 / L1 (RB / LB) | gear up / down (manual gearbox) |
| Triangle / Y | change view (bumper / chase) |
| Options / Start | pause |
| Cross, Circle, D-pad | menus |
| **Hold Create** (Back) | **VR options** (the game pauses) |
| **Hold R3** (right stick click) | recentre the seat on your head |

The game reads the accelerator and brake only as on / off buttons (a pulsed throttle does not give partial power), so
the triggers act as buttons with an adjustable press point.

**Without a pad** (VR motion controllers): left stick = steering (and the D-pad in menus), right trigger = accelerator,
left trigger = brake, right / left grip = gear up / down, A / B (Cross / Circle on PS VR2 Sense) = Cross / Circle,
X / Y (Square / Triangle) = Square / Triangle, a short left stick click (or the left menu button) = pause, **left stick
click held** = VR options, **right stick click held** = recentre. The game's vibration goes to both controllers.

Keyboard (desktop window): arrows = D-pad, Enter = Start, Backspace = Select, X / Z / C / V = Cross / Circle / Square /
Triangle, Q / E = L1 / R1, 1 / 3 = L2 / R2.

## VR options

Saved in `vr_options.ini`. Up / down chooses, left / right (or Cross) changes, Triangle closes.

| Option | Choices (default in bold) |
|---|---|
| Horizon | follow the car / half level / **level**: takes the car's pitch and roll out of the view |
| Shake filter | off / **light** / strong: removes the quick bumps that remain |
| Vignette in fast turns | off / **light** / strong: the view narrows while the car turns or tilts quickly (an effect, not an object) |
| HUD distance / size / height | the panel with the game's HUD (times, position, speedometer, rear-view mirror) |
| Seat height | -15 … +10 cm from the game's camera |
| World scale | 100% (measured) … **115%** … 200%: how big the world looks |
| Field of view | original / **wide**: the game draws around you, not only in its original frame |
| Rear-view mirror | flat / **3D**: the mirror shows the game's rear scene in stereo, like a real mirror |
| Accelerator / Brake | **R2 / L2 (or Cross / Square)** or the face buttons only |
| Trigger press point | light / **normal** / deep |
| Steering response / dead zone / full lock at | curve, dead zone and how far to push the stick for full lock |
| Vibration | off / light / **full** |
| Trigger resistance (DualSense) | off / **light** / strong (brake firmer than the accelerator) |
| Save state for analysis | saves the machine state, the game's picture and the headset's picture in `states\` |

While you play, a window on the desktop shows a view from your head (handy for recording videos); closing it closes the
game (`RDEVR_NO_WINDOW=1` to not open it).

## Building from source

You need Visual Studio 2022 (C++) and CMake 3.20 or later:

```
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release
```

The program is `build/Release/rdevr.exe` (the `.bat` files find it). `tools/make_release.ps1 -Version x.y` builds it and
packs the release zip in `dist/`.

## How it works

- `src/core` – a PlayStation core written for this project (MIPS CPU, GTE, GPU, SPU with XA audio, CD-ROM, MDEC,
  DualShock, memory card, high-level BIOS), NTSC 60 Hz timing. Every point the GTE projects is tagged with its 3D
  position, which is followed through registers and memory up to the GPU packets, so each frame can be redrawn in
  stereo from the real geometry.
- `src/game/game.cpp` – knowledge of Rally de Europe: the double-buffered screen (the game moves the GTE centre instead
  of the drawing offset), the camera matrix's vertical squash, the race camera's look-at turned by your head, the
  car's pitch / roll for the comfort options, the panorama rebuilt as a cylinder fixed in the world, the rear-view
  mirror's own scene, culling widened for the VR view (terrain at the screen edges, back faces seen by the other eye,
  near quads), larger GPU packet buffers, and the pad mapping.
- `src/vr/scene.cpp` – Direct3D 11 redraw of the captured scene (reversed depth, anisotropic filtering of far
  textures); `src/vr/vr_main.cpp` – OpenXR front end, comfort, HUD panel, VR options, desktop window;
  `src/platform/gamepad.cpp` – DualSense over HID and XInput.
- `tools/` – Python helpers used for the analysis (`dis.py` MIPS disassembler, `callers.py`, `tim2png.py`, `vrdiff.py`
  game picture vs reconstruction, ...).

## License

The code of this project is released under the [MIT license](LICENSE). The OpenXR loader (`openxr_loader.dll`) is by
the Khronos Group, Apache 2.0 license (`third_party/openxr/share/doc/openxr/LICENSE`). The game belongs to its owners:
do not share disc images.
