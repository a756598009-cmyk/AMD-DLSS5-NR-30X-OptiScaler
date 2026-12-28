# OpenNR on Linux (Proton)

English | [Português (Brasil)](LINUX.pt-BR.md)

**Experimental, new in OptiScaler 0.8.0-opennr.** OpenNR runs on Linux through Proton with Mesa's RADV driver.
The modules stay Windows DLLs inside the game's Proton prefix; there is no native Linux build of them. The installer is
a native Linux app.

**In games, everything here has only been tested on the RX 9070 XT.** Other cards are noted below.

Discord: <https://discord.gg/2Tvt9KNWTt>

## What you need

- **Card**: an RX 9000. Only the RX 9070 XT has been tested. RX 7000 cards, and RX 6000 cards with OpenSR preset K only,
  are offered the same modules as on Windows, but nobody has played with them on Linux, and they can be slower there than
  on Windows. Steam Deck and RX 6000 integrated graphics are not supported.
- **Driver**: Mesa's RADV, **26.2 or newer**. The installer warns below that; 26.2.8 is the oldest version a tester has
  played with. The package is `vulkan-radeon` on Arch and CachyOS (`libvulkan_radeon` on openSUSE), `mesa-vulkan-drivers`
  on Debian, Ubuntu and Fedora. AMDVLK and AMD's proprietary driver are untested.
- **Proton**: Proton Experimental or GE-Proton 11. The installer looks at the vkd3d-proton the game last ran with, not at
  the Proton's name, and warns when it is too old: OpenSR, OpenRR and OpenFG refuse to start on it.
- **Game**: a 64-bit DX12 game that runs through Proton. Vulkan games have not been tried on Linux (on Windows OpenRR runs
  there; OpenSR there is experimental and the installer doesn't offer it).
- **DLSS files**: as on Windows, the modules read their networks from the DLSS files of your own game.
- **For the installer**: a desktop session (X11 or XWayland) with libX11, libICE, libSM and fontconfig. Any desktop
  distribution already has them; started without one of them, the installer says which. It does not need the system's
  ICU library. It does need **OpenSSL 3** (`libssl.so.3`): on a system with only OpenSSL 4, such as Fedora 45, it closes at
  start with "No usable version of libssl was found". Install OpenSSL 3 beside it (Fedora: `sudo dnf install
  openssl3-libs`); nothing else changes. Thanks to the Baron for finding it.

Check your driver with:

```
vulkaninfo --summary | grep -E "deviceName|driverInfo"
```

You should see `RADV` and the Mesa version.

## Install

1. In Steam, pick Proton Experimental or GE-Proton 11 for the game (Properties > Compatibility), start it once and close it.
   That makes the game's Proton prefix, which the installer sets up.
2. Download `OpenNR-Installer-linux.tar.gz` from the
   [installer's releases](https://github.com/zmodelerlover/OpenNR-Installer/releases), unpack it and open it:

   ```
   tar -xzf OpenNR-Installer-linux.tar.gz
   cd OpenNR-Installer-linux
   ./OpenNR-Installer
   ```

   The bare `OpenNR-Installer-linux-x64` on the same page is the file the app updates itself from.
3. Let it find your games. It reads Steam (native, Flatpak and Snap, every library), Heroic (Epic, GOG, Amazon and your
   own games), Lutris and Bottles, and you can add any folder by hand. Only Steam's layouts were checked against real
   files; Heroic's, Lutris' and Bottles' only against examples we wrote.
4. Open the game's page, pick what you want (OpenSR, OpenRR, OpenFG, mochizuki NR) and press Install. The game has to be
   closed.
5. Start the game and press **Insert** for the OptiScaler menu. It shows which modules are running, or why one refused.

**Launch options: usually nothing to set.** Proton already loads a `dxgi.dll` that sits beside the game. For the other
names OptiScaler can take (`winmm.dll`, `version.dll` and so on), the installer writes the setting into the game's own
Proton prefix, for that executable only, and uninstalling takes it back. It never touches Steam's own files. After an
install the game's page says **Nothing to set in the launcher**. When it could not set the prefix (the game was never
started with Proton, or it runs on plain Wine in another launcher), the page says **One step left** and shows the line to
copy, with where it goes in Steam, Heroic, Lutris or Bottles. For Steam it looks like this:

```
WINEDLLOVERRIDES="dxgi=n,b" %command%
```

If you already have launch options, keep them and leave a single `%command%` in the line.
A game starting with OptiScaler and no launch option was seen on a real Steam + GE-Proton install with `dxgi.dll`; the
prefix setting for the other names passes the installer's self-test.

The first start builds shaders: expect some stutter or a still picture in the first minute. Each game has its own cache, so this
happens once per game.

Don't use GE-Proton's `PROTON_USE_OPTISCALER`: it loads another OptiScaler over ours. Leave `PROTON_FSR4_UPGRADE` off too; the two
together are untested.

**To update or remove it**, use the same page of the game. Uninstall puts the game's files and the prefix setting back as
they were. If you pasted the launch option yourself, delete it in the launcher.

**The installer itself**: Settings has a button that adds it to your applications menu. It updates itself in place (it
checks the new file's signature and tries it once before swapping). Its data is in `~/.local/share/AmdNrInstaller`.

### If something is wrong: the self-test

```
./OpenNR-Installer --self-test
```

It makes a pretend game in a temporary folder, installs, updates, repairs and uninstalls on it, checks that every byte,
name, permission and link is back as it was, and writes a report. It doesn't touch your games. Send the report with your
problem. It passed (25 of 25 checks) on Ubuntu 26.04, with and without the system's ICU library.

### By hand

Only if the installer can't handle your game. mochizuki NR is not covered here.

1. Back up the folder with the game's `.exe` and take out any other `dxgi.dll` (ReShade, another mod).
2. Unpack next to the `.exe` the zips from the [OptiScaler](https://github.com/MatheusFerreiraS/OpenNR-OptiScaler/releases),
   [OpenSR](https://github.com/OpenNeuralRendering/OpenSR/releases), [OpenRR](https://github.com/OpenNeuralRendering/OpenRR/releases) and
   [OpenFG](https://github.com/OpenNeuralRendering/OpenFG/releases) releases. Rename `OptiScaler.dll` to `dxgi.dll`.
3. In `OptiScaler.ini`: `[OpenSR] Enabled=true`, `[OpenNR-RR] Enabled=true`, and for OpenFG `[FrameGen] FGInput=dlssg` and
   `FGOutput=openfg`. With `dxgi.dll` no launch option is needed; with another name, use the line above with that name.

To undo it, delete those files. Steam's "Verify integrity" does not delete extra files.

## What works

"In a game" means someone played with it on Linux, always on an RX 9070 XT, with our earlier test packages or with this version.

| Part | State on Linux |
|---|---|
| OpenSR K, L, M | In a game: Cyberpunk 2077, also with this version |
| OpenRR | In a game: Cyberpunk 2077, also with this version |
| OpenFG | In a game: Cyberpunk 2077, 2X to 6X |
| mochizuki NR | In a game: Cyberpunk 2077 with this version, on OpenRR's denoised image too; Batman: Arkham City, by Thiago Fraga, with his own build |
| Hardware overlay (GPU, CPU, RAM) and screenshots in your Pictures folder | New in this version. In Cyberpunk 2077 the log shows the GPU sensors found and the screenshots saved |
| Anti-Lag 2 | Proton provides it; LatencyFleX 2 is the default |
| The installer | Self-test passed on Ubuntu 26.04 (WSL2). Install, game start with no launch option and uninstall: Cyberpunk 2077 on Steam + GE-Proton (CachyOS, Mesa 26.3.2), with this version |

Setups that ran Cyberpunk 2077: Mesa 26.2.8; Mesa 26.3.1 with GE-Proton 11-16 (CachyOS); Mesa 26.3.2 (Arch); Mesa 26.3.2 with GE-Proton (CachyOS, this version).

GPU time, RX 9070 XT, 1080p Quality. On an RX 9000 the installer adds kernel sets built for Mesa's compiler
(`opensr\radv\` and `opennr-rr\shaders-radv\`); the Linux numbers are with them:

| | Linux (Mesa 26.3.1) | Windows |
|---|---|---|
| OpenSR K / L / M, outside a game | 0.72 / 1.84 / 1.27 ms | 0.71 / 1.73 / 1.17 ms |
| OpenRR, Cyberpunk 2077 (not the same scene) | 2.85 ms | 2.63 ms |

The Windows numbers are from this release, where L and M keep their history in textures on RX 9000; the Linux ones are
from an earlier test build. Under Proton L and M keep their history in buffers, as `opensr.log` says.

RX 7000 and RX 6000 don't have such sets in this release, so expect them to be slower than on Windows.

## What doesn't

- **danielblnc and lmxxf**: they need HIP, which Proton doesn't have. Use mochizuki for NR.
- **Foveated NR** is off on Linux for now. The cause of the pulsing brightness is fixed, but it hasn't been played yet.
- **ReShade route** of the installer, the **Flip Meter** output and the OpenRR **Compiler** choice: Windows only.
- **HDR screenshots** are saved as PNG only.

Known problems:

- **Frame times are less steady than on Windows**, with frame generation most of all. We're looking into it.
- **Black dots on the ground in Cyberpunk 2077** with ray tracing: one tester sees them, others don't. The cause isn't known.
- **A crash when switching to 4K** in Cyberpunk 2077, seen once.
- **Pictures are very close to Windows, not always identical**: Mesa compiles the shaders with another compiler.

Never tested on Linux: RX 7000, RX 6000, RX 9060, DX11, DX10 and Vulkan games, HDR, games outside Steam. 32-bit games
neither: the installer says so on the game's page. Only one was seen running on Linux (Batman: Arkham City), by a tester with a build
of his own, not with this one.

## Reporting a problem

Use **Report a problem** on the game's page: on Linux the zip also carries your distro, Mesa and Proton details and
Proton's log when there is one. Post it in our Discord and say it's on Linux. If you collect the files by hand, send:

1. Your card, distro, Mesa version (`vulkaninfo --summary | grep driverInfo`) and Proton version.
2. Which modules were on, what you saw and when.
3. From the folder with `dxgi.dll`: `OptiScaler.log`, `OptiScaler.previous.log` if it is there, `opensr.log`, `opennr_rr.log`
   and `mochizuki_nr.log`. If `OptiScaler.log` isn't there, set `LogToFile=true` under `[Log]` in `OptiScaler.ini`.
4. If the game doesn't start, Proton's log. Add `PROTON_LOG=1` before `%command%`, start the game once and send
   `~/steam-<appid>.log`. Take it out afterwards: it slows the game down.
5. If the screen froze: `sudo dmesg | grep -i amdgpu | tail -n 80`
6. If the installer is the problem: the report from `./OpenNR-Installer --self-test`.

Copy the logs before starting the game again: each start writes new ones, and only a large `OptiScaler.log` is kept, as
`OptiScaler.previous.log`. They can contain your Linux user name in file paths, so check before posting.
