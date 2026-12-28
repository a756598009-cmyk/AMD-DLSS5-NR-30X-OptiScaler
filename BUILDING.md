# Building the OpenNR OptiScaler fork

Windows only. Run the commands from the root of the repository, in `cmd`.

## What you need

| Tool | Version | Used for |
|---|---|---|
| Visual Studio with "Desktop development with C++" | 2026 (18), with toolset v145 and the MSVC **14.44** x64/x86 tools | everything |
| Windows SDK | 10.0.26100.0 | everything |
| Git | any | submodules, and the commit id shown in the log |
| Vulkan SDK | 1.4.357 or newer | mochizuki runtime |
| Python | 3 | mochizuki runtime, menu translations |
| PowerShell | 5.1 | packaging |

The project files say toolset v143, but the build scripts pass v145 and 14.44.35207 to MSBuild. The releases were built
with the scripts. A build from the Visual Studio window with v143 was not tested for the last versions.

## Get the code

```
git clone https://github.com/MatheusFerreiraS/OpenNR-OptiScaler.git
cd OpenNR-OptiScaler
git submodule update --init
```

The submodules come from GitHub: FidelityFX SDK (four copies), XeSS, Vulkan-Headers, NVAPI, spdlog, simpleini, magic_enum
and unordered_dense. `.gitmodules` also names `RTX40MFG-Unlock`; it has no commit in the tree, so git skips it.

## Build

```
tools\build-optiscaler-fast.cmd
```

The result is `exports\release-local\OptiScaler.dll`, with its PDB. If the script does not find Visual Studio, set `VS_ROOT`
to its folder first (the one that holds `VC` and `MSBuild`).

`tools\build-release-local.cmd` builds the same DLL and runs the regression tests that need no game.

The other parts:

| Command | Makes | Notes |
|---|---|---|
| `tools\build-lmxxf-runtime.cmd exports\lmxxf-runtime` | `LmxxfNrRuntime.dll` | run it in an "x64 Native Tools" prompt |
| `tools\build-mochizuki-runtime.cmd exports\mochizuki-runtime` | `MochizukiNrRuntime.dll` and `dlssnr-amd\` | same prompt, `VULKAN_SDK` set. Downloads glslang 16.5.0 and Slang 2026.19 from GitHub the first time |
| `tools\build-person-worker.cmd` | `person-worker.exe` | the models it reads are listed in `third_party\onnxruntime\README.md` |
| `tools\build-dx9-x86.cmd` | the 32-bit D3D9 / D3D10 / D3D11 / OpenGL bridge and its 64-bit host | needs `OptiScaler.dll` built first. Always ship the bridge and the host from the same build |

OpenRR, OpenSR and OpenFG are built from their own repositories.

**The mochizuki runtime needs a model file, `dlssnr.bin`.** It is not in this repository. The tool that makes it from an
`nvngx_dlssnr.dll` 310.8.0 is in `third_party\mochizuki\linux\package\model-tools\`.

**Kernels.** The mochizuki kernels are GLSL files that the script compiles. The offline machine code for them (`*.nrp`) is
already in `third_party\mochizuki\windows\data\aco\`. You only make it again if you change a kernel: see
`tools\aco-records\`. In a folder of your own put `build-mesa.cmd`, Mesa 25.3.6 as `mesa` with the patch applied, and
`build-capture.cmd` with `nr_aco_capture.cpp` in a `producer` folder. Run both scripts and set `NR_ACO_TOOLS` to that folder:
`produce.py` makes the records. It needs meson, ninja, mako, packaging and pyyaml from pip, and no GPU.

## Package

```
powershell -ExecutionPolicy Bypass -File tools\PACKAGE_RELEASE.ps1
```

This writes `dist\OptiScaler-<version>.zip`. It takes the FSR DLLs from the FidelityFX SDK v2.4 submodule and stops if one
is missing. The mochizuki runtime is not in this zip. The version comes from `OptiScaler\resource.h`; the default of the
script's `-Version` must match it.

## Tests

`tools\test-*.cmd` and `tools\test-*.ps1` each test one area. The comment at the top of each file says what it needs.

No game needed, and no AMD card for most:

```
tools\test-amd-host-contracts.cmd exports\release-local
tools\test-shader-compatibility.cmd exports\release-local\shader-tests
tools\test-live-lists.cmd
```

These open a window and use the GPU. Close every game first, run one at a time, and don't touch the mouse or keyboard:

```
tools\test-nr-reset.cmd
tools\test-dx12-final-image.cmd <danielblnc runtime> <its weights> <folder with the XeFG DLLs>
tools\test-vulkan-openfg.cmd <see the comment in the file>
```

Known results: `test-vulkan-present.cmd` can fail on "clicking Active" and on vsync above the refresh rate, and the
D3D11 final image test can fail on frame time with the menu open. Both also failed on released versions.

Some scripts wait for a file or folder beside the checkout (`gpu-timing.lock`, `wt\locks\gpu`): it only keeps two GPU tests
from running at the same time. `test-dx9-x86.ps1` and `test-final-image-gate.ps1` ask for the runtime files they need.

## Code format

`clang-format` runs on GitHub for every push. `.github\workflows\clang-format.yml` says which version.
