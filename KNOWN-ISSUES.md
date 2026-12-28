# Known issues

Problems that are still open in the last version, and what you can do about each one. Nobody is working on them any more.

"Insert menu" is OptiScaler's menu, opened with the Insert key. `OptiScaler.ini` is in the game's folder. Close the game
before you edit it.

## Try this first

1. Update the AMD driver. OpenRR needs Adrenalin **26.11.2 or newer** on Windows.
2. Update the game's other mods, or take them out to test.
3. Turn things off one at a time in the Insert menu: first frame generation, then NR, then the upscaler. This tells you
   which part has the problem.
4. If the game does not open, uninstall with the OpenNR Installer. It puts the game's files back.

## Crashes and freezes

| Problem | What to do |
|---|---|
| Resident Evil Requiem: the GPU can hang a few seconds after the game opens, with OpenFG and frame generation input set to "upscaler". Rare. The cause is not known; an old REFramework is the main suspect | Replace REFramework's `dinput8.dll` with a newer nightly from its own page: the build the installer puts in (1437) is older than their fix. Or use the game's own DLSS Frame Generation as the input (`FGInput=dlssg`) |
| Resident Evil Requiem: the GPU can crash when you change from Quality to DLAA while playing | Change it in the main menu, or restart the game after changing |
| The Witcher 3 in exclusive fullscreen, 4K and HDR: one PC froze | Use borderless window |
| Half-Life 2 (32-bit) freezes after about 8 minutes | No fix. Use another upscaler, or play without OpenNR |
| Forza Horizon 6 closes on the loading screen when the danielblnc runtime is loaded. The cause is not known. OptiScaler loads it there only if you ask for it: danielblnc as the NR runtime, DLSS as the upscaler, or `FGOutput=dlssg` | Use mochizuki for NR and FSR, XeSS or OpenSR as the upscaler. If it still closes, rename `dlssnr_amd_pass1.dll` |
| danielblnc's frame generation is unstable at 4X and above | Use 2X or 3X, or OpenFG |
| RivaTuner (RTSS) with frame generation: stutter, or a problem when the game closes | Close RTSS, or turn off its overlay for that game |

## Picture

| Problem | What to do |
|---|---|
| The HUD flickers or doubles in frames made by OpenFG. It happens when the game does not give an image without the HUD | Use the game's own frame generation as input if it has one. If not, use FSR or XeSS frame generation |
| Resident Evil Requiem: noise on glass and reflections with OpenRR | It comes from NVIDIA's network (preset F) and is there on NVIDIA cards too. `ClampSssGuide=1` in `[OpenNR-RR]` makes it weaker |
| Fine details "boil" or shimmer with NR | It is there in the original network too. Try "Boiling filter" in the NR part of the menu (off by default; 0.9 is a good start) |
| Foveated NR: shimmer or a pulse near the edges | Use the light level, or turn it off (`Foveation=0`). It does not run on Linux |
| Crimson Desert: blur with XeSS frame generation at 3X and 4X | No defect was found in the frames: with a low real frame rate, more of what you see is generated. Use 2X, or raise the real frame rate |
| Games without an upscaler, HDR in FP16 (scRGB): NR cuts what is brighter than 80 nits | Turn off HDR in that game, or turn off NR |
| The Witcher 3: black dots with ray tracing | They come from the game's ray tracing |
| Black dots on Linux with OpenSR, more with OpenRR, on some PCs | The cause is not known. Use FSR as the upscaler |
| Games without an upscaler, 10-bit HDR (HDR10): NR does not run | Turn off HDR in that game or in Windows |
| You move the game to an HDR screen, or switch HDR on or off, and the colours are wrong | Restart the game |
| NR goes away for a few frames when the game makes a second upscaler (a menu, a cutscene) | It comes back by itself |

## Speed

| Problem | What to do |
|---|---|
| The first start after an install or a driver update is slow, or the picture changes after some seconds | Normal. The kernels are being compiled. It takes from seconds to a minute on Windows, and up to a few minutes with NR on Linux. It happens once per driver |
| A Vulkan game with OpenFG can stop for several seconds if you close it or change a graphics option soon after the first start | Normal the first time: the kernels are still being compiled. Wait |
| Detroit: Become Human: about 30 fps with frame generation turned off in the menu, seen in one test | Not seen again, cause not known. Try restarting the game |
| OpenFG at 4X, 5X or 6X: uneven frames or more input delay | These are for testing. Use 2X or 3X |
| OpenFG preset A is much slower than C and does not run above 1440p | Use preset C (the default) |
| Frame generation stops when the game loses focus | Normal: many games turn it off themselves |

## A part does not turn on

| Problem | What to do |
|---|---|
| OpenRR stays on FSR-RR | The game's `nvngx_dlssd.dll` must be 310.7.128, 310.9.0, 310.9.1 or 310.9.16. The Insert menu shows the reason |
| OpenSR does not start | It needs an `nvngx_dlss.dll` 310.5.3 or newer. Put one in the `opensr` folder |
| OpenSR presets L and M on RX 6000 | Not supported, too slow. Use K |
| OpenRR and OpenFG on RX 6000 | Not supported |
| DOOM: The Dark Ages: no DLSS options | The game hides them on AMD cards |
| NR: the menu asks you to restart | Restart the game with NR left on |
| "The self-test never ended on this driver" | The game closed, or the PC crashed, during the first test, twice. The log names a file: delete it and start the game again |
| The antivirus deletes a file or calls it a trojan | OpenNR's files are not signed, and antivirus programs often suspect unsigned files that hook games. Download only from the project's own GitHub pages or with the installer, compare the file with `SHA256SUMS.txt`, then allow it |
| A new driver broke something | See [FUTURE-DRIVERS.md](FUTURE-DRIVERS.md) |

## Little tested

These may work, but few people or nobody tried them with the last version:

- RX 7000 and RX 6000 cards. The project was made on an RX 9070 XT
- Linux, with anything other than an RX 9070 XT; Heroic, Lutris and Bottles; DX11, Vulkan, 32-bit and HDR games there; Steam Deck
  is not supported
- the ASI plugins for the official OptiScaler, in most games
- OpenFG in Vulkan and D3D11 games
- OpenSR in Vulkan games other than Red Dead Redemption 2
