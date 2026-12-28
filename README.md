# BullyRT for Intel Arc B580

A personal **Intel Arc B580** fork of [lucid29a's BullyRT](https://github.com/lucid29a/BullyRT) for *Bully: Scholarship Edition* on PC. I tuned it for **1080p output and a 60 FPS target** on that card. Other GPUs are untested here.

![Sunlight from the tall windows falls across the entrance hall, seen from the stair landing](docs/screenshots/entrance.jpg)

*Bullworth Academy, looking down from the stairs toward the main entrance.*

**Source only.** Bring your own game and build locally. There are no prebuilt downloads for this fork. For the original project and its releases, visit [upstream](https://github.com/lucid29a/BullyRT).

## What changed on the B580

The original renderer captures the game's Direct3D 9 scene and sends it to a separate 64-bit process for hardware ray tracing. This fork keeps that design and changes how frames reach the GPU and how the light looks when they come back.

- A render thread handles graphics work alongside the game. The bridge synchronizes shared resources, caches pipelines and manages GPU memory in the background.
- The Arc preset traces at one third of the output width and height, uses NRD for denoising and reconstructs shadows at edges. At 1920 x 1080 that means a 640 x 360 tracing grid before reconstruction.
- The lighting blends back 65% of the original color grade. Local fixtures, window light and contact shadows give interiors more depth. The main hall keeps the entrance windows lit as you approach from the stairs.

| Across campus | Library balcony | Chemical plant |
|:---:|:---:|:---:|
| [![The courtyard outside the library](docs/screenshots/campus.jpg)](docs/screenshots/campus.jpg) | [![Warm light over the library shelves and reading tables](docs/screenshots/library.jpg)](docs/screenshots/library.jpg) | [![Green industrial lighting along a metal walkway](docs/screenshots/chemical-plant.jpg)](docs/screenshots/chemical-plant.jpg) |

These are gameplay captures from the B580. Click a thumbnail for the full frame.

## Build from source

Use 64-bit Windows 10 or 11, Bully on PC (Steam 1.200), Git, MSVC with **Desktop development with C++**, CMake, a recent Windows SDK with FXC and DXC, and Python 3. Run the commands from the repository root. GitHub's ZIP leaves out dependencies, so start from a Git clone.

```bat
git submodule update --init
```

### Ninja (verified)

Install Ninja and open an **x86 Native Tools Command Prompt**. Make sure `fxc.exe` is on PATH. Build the game proxy and extensions here.

```bat
cmake -S . -B out/ninja-x86 -G Ninja -DCMAKE_BUILD_TYPE=Release -DBULLYDX12_BUILD_TESTS=OFF
cmake --build out/ninja-x86 -j 3
```

Open a separate **x64 Native Tools Command Prompt** at the repository root. Make sure `dxc.exe` is on PATH. Build the ray-tracing bridge here.

```bat
cmake -S bridge -B out/ninja-x64 -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_POLICY_VERSION_MINIMUM=3.10
cmake --build out/ninja-x64 -j 3
```

Both builds were tested with MSVC and Ninja. The bridge verification used cached dependencies. A first build needs network access to download them.

### Visual Studio alternative (untested)

With Visual Studio 2022 and CMake tools installed, run `build.bat Release` in a Developer Command Prompt. If your SDK is outside the usual Windows Kits folder, add its shader compilers to PATH. This route uses different output folders, shown below. Neither build deploys to the game.

## Try it in a separate game copy

> [!IMPORTANT]
> Use a disposable, writable copy of the game. By default, the game uses a private save folder. It exits with code 83 if the executable or the save folders fail validation. Keep your real saves backed up and use ordinary folders, never junctions or symlinks.

1. For private saves, create `TestSaves\Bully Scholarship Edition` beside `Bully.exe`. Start fresh or copy a spare save into that folder. Leave your original save where it is. To use your normal Documents saves instead, skip creating this folder and set `UseGameSaves=1` under `[Saves]` in the installed `BullyDX12.ini` before launch. Switching folders does not copy or merge progress. Runs with `ARC_TEST` always use isolated saves.
2. Copy these files into the **game copy**, creating the destination folders as needed.

| Ninja | Visual Studio | Destination in the game copy |
|---|---|---|
| `out\ninja-x86\d3d9.dll` | `build\Release\d3d9.dll` | `d3d9.dll` |
| `dist\BullyDX12.ini` | `dist\BullyDX12.ini` | `BullyDX12.ini` |
| `out\ninja-x86\extensions\PostFX\PostFX.dll` | `build\extensions\PostFX\Release\PostFX.dll` | `BullyDX12\extensions\PostFX.dll` |
| `out\ninja-x86\extensions\RaytracingBridge\RaytracingBridge.dll` | `build\extensions\RaytracingBridge\Release\RaytracingBridge.dll` | `BullyDX12\extensions\RaytracingBridge.dll` |
| `out\ninja-x64\BullyRTBridge.exe` | `build64\Release\BullyRTBridge.exe` | `BullyDX12\bridge\BullyRTBridge.exe` |
| `out\ninja-x64\D3D12\D3D12Core.dll` | `build64\Release\D3D12\D3D12Core.dll` | `BullyDX12\bridge\D3D12\D3D12Core.dll` |
| `bridge\materials.ini` | `bridge\materials.ini` | `BullyDX12\bridge\materials.ini` |

3. Generate the lamp catalog from your own game files. Replace the example path in both arguments.

```bat
python tools\lampcatalog.py "C:\Games\BullyLab" "C:\Games\BullyLab\BullyDX12\bridge\lamps.dat"
```

4. The 60 FPS setup used SilentPatch for Bully with `FPSLimit = 60` and `CustomMemoryMgr = 0`. Supply it and a compatible ASI loader separately. Keep `d3d9.dll` for BullyRT. The renderer alone does not raise the game's stock cap.
5. With the game closed, rename any existing `BullyDX12.log` in the game copy and in `%LOCALAPPDATA%\BullyDX12` so an old log cannot pass the save check. Start the copy. **Insert** opens the renderer menu. **F9** toggles ray tracing. The preset uses borderless desktop resolution, so use a 1080p desktop to match the captures.

### Optional anti-aliasing

Set `SMAA=1` under `[PostFX]` in `BullyDX12.ini` and restart the game. Keep
`SingleSample=1` so the RT bridge can read the depth buffer. The log should
show `PostFX: SMAA 1x medium active` with your resolution.

SMAA smooths edges in the final frame, including the HUD, and shares the last
pass with sharpening and color grading. It works with RT on or off. It uses
only the current frame, so fine details can still shimmer in motion.
Set `SMAA=0` to restore the original post-processing.

### Optional pedestrian pop-in fix

With the game closed, run this from the repository root to move the minimum on-screen spawn distance for ambient pedestrians from 25 to 38 game units. The maximum stays at 45. This affects the whole game wherever it uses that population setting, even with RT off.

```bat
python tools\pedpop.py "C:\Games\BullyLab"
```

The tool edits one value in your copy of `Config\dat\PedPop.dat`. Append `--restore` to return it to 25. If you already use a population mod, check its settings first.

Across four downtown walks per setting, the median distance at which the game first reported a new pedestrian on screen ahead rose from 31 to 42 units. Streets looked a little less crowded up close. Average FPS was similar (55.2 before, 55.7 after), while the 99th-percentile frame time went from 34.0 to 34.8 ms.

## Testing notes

The first launch after clearing the shader cache can take about a minute. Frame pacing varies with the scene. The 60 FPS target is not a guarantee, and game timing has not been verified across every mission or minigame.

**Before saving**, confirm that this launch created a new `BullyDX12.log` in one of those locations. For private saves, look for `Test60 private Documents:` followed by the expected private folder. If the proxy did not load, the game can still use your regular saves. For normal saves, look for `Saves: using the game's normal Documents folder`. Quit without saving if the log does not match your choice.

For startup failures, check `BullyDX12.log` in the game folder or `%LOCALAPPDATA%\BullyDX12`. The latter also contains `startup.txt`. Review logs for private paths before sharing.

- **Exit 83** means the executable check or private save setup failed. Check the exact reason in the log. A short path with plain ASCII characters avoids conversion problems.
- **Exit 84** means the game memory guard could not be installed. Check for a modified executable or conflicting patches.
- For lighting problems, check `BullyDX12\bridge\BullyRTBridge.log`. Per-frame CSV logs are off by default. For a timing trace set `FrameLog=1` under `[Telemetry]` with `Enabled=0` and restart. This replaces `Test60-frames.csv` each session.

To try the optional [Lighting Lab script](tools/LightingLab.lua) with [Derpy's Script Loader 5](https://bullylua.neocities.org/downloads), place it in `_derpy_script_loader\scripts`. Press **F6** in free roam to inspect the comic shop and basement. Use a disposable save, avoid missions and allow each area to load before jumping again. Rapid jumps have stalled the game in testing.

## Contributions

This is my personal B580 setup. I don't take pull requests or provide build support. Fork it, build it and make it yours. You have access to the same AI tools I do.

## Credits and license

The original [BullyRT v0.1.2](https://github.com/lucid29a/BullyRT/tree/v0.1.2) is by **lucid29a**. Modified December 2026. The Arc fork changes the renderer, lighting, memory management, diagnostics and preset. See the Git history for dated changes.

BullyRT is licensed under the GNU General Public License v3.0. See [LICENSE](LICENSE).

It uses:

- [D3D9On12](https://github.com/microsoft/D3D9On12) by Microsoft, the system component.
- [NRD](https://github.com/NVIDIA-RTX/NRD), [NRI](https://github.com/NVIDIA-RTX/NRI), [RTXDI](https://github.com/NVIDIA-RTX/RTXDI-Library), [SHaRC](https://github.com/NVIDIA-RTX/SHARC) and [DLSS](https://github.com/NVIDIA/DLSS) by NVIDIA.
- [Dear ImGui](https://github.com/ocornut/imgui) by Omar Cornut.
- [SMAA](https://github.com/iryoku/smaa) by Jorge Jimenez, Jose I. Echevarria, Belen Masia, Fernando Navarro and Diego Gutierrez. The PostFX extension embeds the compiled shaders and lookup tables. See the [SMAA license](external/SMAA/LICENSE.txt).

The NVIDIA libraries, Dear ImGui and SMAA are separate Git submodules under `external`.
Their own licenses apply. See [Distribution notes](DISTRIBUTION.md) before packaging a build.

Bully: Scholarship Edition and its game assets belong to their respective owners. This unofficial fan project is unaffiliated with Rockstar Games. No game installation files are included.
