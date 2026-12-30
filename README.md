# Super Mario 64 for the AGSP console

A native ARM version of *Super Mario 64* (N64, 1996) for the AGSP, an RK3036 retro console (two Cortex-A7 cores at 1.2 GHz, Mali-400 graphics, 32-bit ARM Linux), with the Puppycam 2 free camera. It is the game's decompiled code compiled for the console, with a renderer of its own. It is not an emulator.

**Status:** finished, tested on the console, and in the AGSP Game Tool.

The console port is on the [`agsp-arm-port`](https://github.com/jjjwelch/sm64-port-agsp/tree/agsp-arm-port) branch. The default branch is the project it was made from.

## You need your own ROM

The **US** release, `.z64`, SHA-1 `9bef1128717f958171a4afac3ed78ee2bb4e86ce`. No game data is in this repository.

## What it does

* The whole game at full speed, drawn at 1280x720 in 16:9
* Two cameras, chosen in the game: pause and press **R**, then "Camera" switches between *Free (Puppycam)* and *Stock (original)*. The choice is remembered
* The game's renderer for the N64's display lists is written for this console; the port's own is still there (`native=0`)

## Getting it onto the console

The [AGSP Game Tool](https://github.com/jjjwelch/AGSPGameTool) (Windows) makes the finished game folder from your ROM. Copy it to `Games/Native/` on the SD card and start it from the Native Launcher.

## Controls

| Game | Standard / PlayStation pad | The console's own joystick |
| --- | --- | --- |
| A: jump | A / Cross | A |
| B: attack | X / Square | B |
| Z: crouch | L2 or R2 | Select |
| L, R | L1, R1 | |
| Camera (Puppycam), C buttons | right stick | Menu, Trigger (the bumpers): C-left, C-right |
| C buttons | Y / Triangle, B / Circle, D-pad | |
| Move | left stick | stick |

Player 1 is the first pad that is plugged in or paired; the console's own joystick comes after those. Any button can be moved on the
[AGSP Game Tool](https://github.com/jjjwelch/AGSPGameTool)'s Controls tab, which writes a `buttons.txt` next to the game. Hold **Home** (the PS button) for about a second to leave.

## Settings

`sm64.ini` next to the game: `renderheight` (720), `renderwidth` and more.

## How it is put together

[README.agsp.md](https://github.com/jjjwelch/sm64-port-agsp/blob/agsp-arm-port/README.agsp.md) lists the console's files, the build steps and the tests. The renderer is [`gfx_native.c`](https://github.com/jjjwelch/sm64-port-agsp/blob/agsp-arm-port/src/pc/gfx/gfx_native.c).

## Building

```
make VERSION=us TARGET_ARM=1 SDL_ARM=<sdl dir> CC=<zig cc wrapper> CC_CHECK=true -j2
```

See [README.agsp.md](https://github.com/jjjwelch/sm64-port-agsp/blob/agsp-arm-port/README.agsp.md) for what that needs. The compiler is `pip install ziglang`; the static SDL2 all these ports use is built by [`build_sdl.sh`](https://github.com/jjjwelch/Diddy-Kong-Racing-X-AGSP/blob/agsp-arm-port/tools/arm/build_sdl.sh).

## Where it comes from

[sm64-port](https://github.com/sm64-port/sm64-port), the PC port of the [Super Mario 64 decompilation](https://github.com/n64decomp/sm64), with Puppycam 2.

The original README, about the PC version and the decompilation, is kept as [README.sm64-port.md](README.sm64-port.md).
