# Developing the OpenNR OptiScaler fork

For someone who wants to continue this code. [BUILDING.md](BUILDING.md) says how to compile and package it,
[KNOWN-ISSUES.md](KNOWN-ISSUES.md) lists the open problems and [FUTURE-DRIVERS.md](FUTURE-DRIVERS.md) says what to expect
from new drivers. `CONTRIBUTING.md` has the rules of the original project.

## The projects

| Project | Repository | Loaded here as |
|---|---|---|
| This fork | `MatheusFerreiraS/OpenNR-OptiScaler`, branch `dlss-neural-rendering` | `dxgi.dll`, `winmm.dll` or another proxy name in the game's folder |
| OpenSR, Super Resolution | `OpenNeuralRendering/OpenSR` | `OpenSrRuntime.dll` + `opensr\` |
| OpenRR, Ray Reconstruction | `OpenNeuralRendering/OpenRR` | `OpenNrRrRuntime.dll` + `opennr-rr\` |
| OpenFG, Frame Generation | `OpenNeuralRendering/OpenFG` | `OpenFgRuntime.dll` + `openfg\` |
| Neural Rendering (NR) | runtimes of several authors | see "Neural Rendering" below |
| Installer | `zmodelerlover/OpenNR-Installer` | not loaded: it puts the files in the game's folder |

OptiScaler loads each runtime by its C interface. The headers are copies: `upscalers\opensr\opensr_api.h`,
`upscalers\opennr_rr\opennr_rr_api.h` and `framegen\openfg\openfg_api.h`. When the interface changes in a runtime, copy its
header here again.

## What happens in a game

1. **Load** (`dllmain.cpp`). The game loads our DLL under a proxy name. `Config` reads `OptiScaler.ini`, `misc\GameConfigs.cpp`
   adds the defaults of the game, and `hooks\` hooks D3D12, D3D11, Vulkan, OpenGL, DXGI and Streamline.
2. **The game asks for an upscaler** (`inputs\`). DLSS calls come in through `NVNGX_DLSS_Dx12.cpp`, `_Dx11.cpp` and `_Vk.cpp`; FSR and
   XeSS have files of their own there.
3. **Choice of the upscaler** (`upscalers\FeatureProvider_Dx12.cpp`, `_Dx11`, `_Vk`). It picks the one in the config and falls
   back when that one cannot run. Our two are `OpenSrFeatureDx12` / `Vk` and `OpenNrRrFeatureDx12` / `Vk`.
4. **NR**, before or after the upscaler (`DlssNr::EvaluateAtSeam` in `shaders\dlssnr\DlssNr_Dx12.cpp`). In a game without an
   upscaler it runs on the final image, at present (`dlssnr\amd\*PresentExperimental*`).
5. **Frame generation** (`framegen\`). `inputs\FG\` collects depth, motion and the image without HUD.
6. **Present and menu** (`wrapped\`, `hooks\FG_Hooks.cpp`, `menu\`).

## Where our parts are

| Part | Files |
|---|---|
| OpenSR | `upscalers\opensr\` |
| OpenRR | `upscalers\opennr_rr\`. `OpenNrRrOutputNr*` is NR on the denoised image |
| OpenFG in D3D12, called by Streamline | `framegen\nvngx\Nvngx_OpenFG.*` (the DLSS-G entry points) and `framegen\openfg\OpenFG_Bridge.*` (loads the runtime) |
| OpenFG pacing | `framegen\openfg\OpenFG_Pacer.*`: presents the frames itself at 4X and above, and from 2X with ReShade. The comment at the top of the header explains why |
| OpenFG in Vulkan | `OpenFG_VkMulti.*` (3X to 6X), `OpenFG_VkNative.*` (games without an upscaler), `OpenFG_VkGuides.*` |
| NR, hosts | `dlssnr\backend\` (choice of the runtime, lmxxf's interface), `dlssnr\amd\` (danielblnc's runtime, present paths) |
| NR, command lists | `dlssnr\submission\`: splits the game's command list in two around the network |
| NR, our mochizuki DLL | `dlssnr\backend\mochizuki_runtime\` and `third_party\mochizuki\` (the origin of each file and the local changes are in `UPSTREAM.md`) |
| Person protection | `dlssnr\person\` |
| Benchmark | `menu\Benchmark.h` |

These folders have notes of their own: `dlssnr\README.md`, `dlssnr\backend\README.md`, `dlssnr\submission\README.md`,
`dlssnr\design\DEVELOPMENT.md`. Parts of `dlssnr\README.md` are about NVIDIA cards and are older than the AMD work.

## Neural Rendering

`[DlssNr] NrBackend` chooses the runtime when the game starts:

- `mochizuki` (`MochizukiNrRuntime.dll`): built from this repository. It has the same interface as lmxxf's
  (`LmxxfNrApi.h`), so `LmxxfBackend` drives both. Its own settings go through `MochizukiNrSetControls`.
- `lmxxf` (`LmxxfNrRuntime.dll`): built from this repository.
- `daniel`: a closed DLL. `dlssnr\amd\AmdLayout.h` holds one table for each known version, chosen by size and SHA-256. A new version
  does nothing until somebody writes a table for it.

## Common changes

**A setting.** Declare it in `Config.h` with its default, read it and save it in `Config.cpp`, and document it in
`OptiScaler.ini`. If one of the four is missing, the setting does nothing or is lost.

**A menu text.** Write it in English in the source. Then run `python tools\i18n\i18n.py keys`, and `status`, `next` and `apply` to
translate; the top of the script explains them. `check` fails when the tables are out of date.

**A fix for one game.** The top of `misc\GameConfigs.cpp` shows how to add a game. Prefer a changed default to a new quirk. A quirk
(`misc\Quirks.h`) needs code that reads it.

**The version.** `VER_FORK_VERSION` in `resource.h`. `VER_MAJOR`, `VER_MINOR` and `VER_HOTFIX` are the version of the original
OptiScaler: leave them alone. The menu and the log also show the commit, so check that you are testing the build you think you are.

**A new runtime version.** The DLL and its kernel folder always go together. See the runtime's `DEVELOPMENT.md`.

**Merging the original OptiScaler.** Merge small steps, and read every conflict in `dllmain.cpp`, `hooks\` and `inputs\`: our calls
there are short and easy to lose. Then run the smoke tests.

## Rules that came from real bugs

- **Little stack.** Some games call the upscaler from job threads with a very small stack (192 KiB in UNCHARTED: Legacy of
  Thieves). Every entry point the game calls runs through `Util::RunWithStackHeadroom`. Use it for a new one, and don't put
  big structures on the stack. `tools\test-ngx-stack.cmd` checks it.
- **Never free what the GPU may still use.** Retired objects wait some frames, or for a fence.
- **Leave the game's state as it was**: resource states, root signature, descriptor heaps, pipeline.
- **A failure turns our part off, not the game.** Every runtime has a fallback and the reason goes to the log and the menu.
- **Proxy command lists stay away from the runtimes.** Code that makes its own lists puts `SuppressProxyWrap` around it. On Proton,
  vkd3d-proton refuses a list that it did not make.
- **A setting that is off changes nothing.** The picture must be the same, bit by bit, as before the setting existed.
- **Resource states of Unreal games.** Some leave the DLSS inputs in another state than they declare. The `*ResourceBarrier` keys and
  `GameConfigs.cpp` correct that.
- **Other tools hook the same functions.** ReShade, RTSS, Special K and overlays do it too. Test with and without
  them before you blame the runtime.

## Finding a bug

1. Ask for `OptiScaler.log` (`LogLevel=1` in `[Log]` writes more; 0 makes very big files) and the logs of the runtimes: `opensr.log`, `opennr_rr.log` and
   `mochizuki_nr.log`. The installer's report collects them. The first lines say the version, the card and the driver.
2. Read the page of the game in the wiki of the original OptiScaler. Many problems are already explained there.
3. For a crash, get the `.dmp` file and open it with the PDB of the same build. Look at the stack size of the thread too.
   **Keep the PDB of every release.** They are not in the packages.
4. Turn the parts off one by one (frame generation, NR, upscaler) to find the one with the problem.
5. Try to reproduce it outside the game, with one of the smoke tests. `tests\` has a small program for each API.

If the GPU can hang, don't repeat the test again and again: a hang can take the driver down.

## Before a release

Run the tests in [BUILDING.md](BUILDING.md), then play at least one D3D12 game with each part on. Try to change the resolution, the
quality mode and the upscaler while the game runs, to alt-tab, and to close the game: most bugs were there. The steps to publish are in
`RELEASING.md` of the installer repository.

Some comments cite `docs/FASE*.md`, `handoff` or `opt-loop` files. They were internal work notes in Portuguese and most are not
published. The comment has what you need.
