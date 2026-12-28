# New drivers, new NVIDIA files, new Windows

OpenNR is not updated any more. This page says what should happen when something around it changes, and what you can set.

The AMD part was tested by faking a newer driver on an RX 9070 XT with driver 26.11.2. A real future driver did not exist to
test with.

## A new AMD driver

OpenNR runs some machine code made in advance, because it is faster. Before using it, each part checks what the driver gives it.
If a new driver changes that format:

| Part | What happens |
|---|---|
| OpenRR, OpenSR, mochizuki's NR | They move by themselves to code that the driver compiles. The picture is right. It is slower, and the first start takes longer |
| OpenFG | It does not turn on, and says "this driver is newer than OpenFG". Use FSR or XeSS frame generation |

How much slower, on an RX 9070 XT at 1080p: OpenRR about 0.4 ms, OpenSR up to 0.1 ms, NR 0.6 to 0.8 ms per frame.

The OptiScaler log and the Insert menu say when this happens and why.

If you can choose, a driver that works for you today is the safest one to keep.

### If something crashes or looks wrong after a driver update

1. In `OptiScaler.ini`, set:

   ```ini
   [OpenNR]
   DriverPath=safe
   ```

   OpenRR, OpenSR and mochizuki's NR then take the slower path from the start. OpenFG has no slower path.
2. If it still fails, turn off the parts one by one in the Insert menu.
3. If nothing helps, go back to the driver you had.

### The values of DriverPath

| Value | Meaning |
|---|---|
| `auto` | the default: check the driver and choose |
| `safe` | always the slower path |
| `trust` | treat a newer format as the known one. Use it only when the log says "PAL metadata version 3.7", or a later number that starts with 3, and the slower path is too slow for you. It was never tried on a real card. If it crashes, go back to `auto` |

It is read when the game starts. In a game without OpenNR's OptiScaler (the plugins), set the environment variable
`OPENNR_DRIVER_PATH` to `safe` or `trust` instead.

### The self-test file

The first time on each driver, OpenRR, OpenSR and OpenFG run a short test. If the game closes during it twice, they stop trying:
OpenRR and OpenSR take the slower path and OpenFG stays off. The log names the file to delete to try again. Its name ends in
`-running`.

### Settings for one part only

You should not need these. They are for finding out which part has the problem.

| Part | Setting | Effect |
|---|---|---|
| OpenRR | `Compiler=llpc` in `[OpenNR-RR]` | the driver compiles the kernels |
| OpenRR | `Backend=vulkan` in `[OpenNR-RR]` | runs the network through Vulkan, in D3D12 games |
| mochizuki's NR | `MochizukiAco=false` in `[DlssNr]` | the driver compiles the network |
| OpenSR | environment variable `OSR_VK_EXEC=1` | runs the network through Vulkan, in D3D12 games |
| OpenSR | environment variable `OSR_ACO=0` | the driver compiles the kernels |
| OpenSR | environment variable `OSR_ELF_TRIM=0` | uses the driver's code without changes |

Add the line if it is not in your `OptiScaler.ini`.

## A new NVIDIA file

The networks are read from the NVIDIA DLL of the game, and each part knows only some versions. A game update can bring a
newer one.

| File | Used by | Known versions | With an unknown version |
|---|---|---|---|
| `nvngx_dlssd.dll` | OpenRR | 310.7.128, 310.9.0, 310.9.1, 310.9.16 | OpenRR stays off and Ray Reconstruction uses FSR-RR |
| `nvngx_dlss.dll` | OpenSR | 310.5.3 to 310.9.16 for K, L and M; 310.2.1 and 310.3.0 for K only. A later file works if its networks are the same | OpenSR stays off ("not a mapped version") and the game uses FSR |
| `nvngx_dlssg.dll` | OpenFG | no fixed list: it looks for the network inside the file | OpenFG stays off ("structure changed?") |

What to do: **keep a copy of the DLLs that work today**. OpenSR looks in the `opensr` folder beside OptiScaler before the game's
own folder, so an older `nvngx_dlss.dll` can stay there. For the others, put the older file back in the game's folder. Do not
do this in online games with anti-cheat.

A new DLSS version from NVIDIA with a different network will not work without new code.

## A new Windows

Nothing in OpenNR asks for one exact Windows version. It uses the public names of the Windows functions and not fixed
positions, so a new Windows should not break it by itself. This was not tested.

## New games

Most new games that ask for DLSS should work the same way as the current ones. Games with anti-cheat may refuse any mod. The list
of games inside the installer will not grow: for a game it does not know, add the folder by hand.
