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

Use 64-bit Windows 10 or 11, the PC version of Bully (Steam 1.200), Git with Git LFS, Visual Studio 2022 with **Desktop development with C++**, CMake tools, a recent Windows SDK with FXC and DXC, and Python 3. The first build downloads dependencies.

From the root of a Git checkout, run these commands in Command Prompt. GitHub's ZIP download leaves out submodules.

```bat
git lfs install --local
git submodule update --init
build.bat Release
```

The script builds the Win32 game proxy and extensions in `build` and the x64 ray-tracing bridge in `build64`. It leaves your game folder alone.

## Try it in a separate game copy

> [!IMPORTANT]
> Use a disposable, writable copy of the game. This branch redirects the game's Documents lookup to a private folder. It exits with code 83 if the executable or the save folders fail validation. Keep your real saves backed up and use ordinary folders, never junctions or symlinks.

1. In the copy, create `TestSaves\Bully Scholarship Edition` beside `Bully.exe`. Start fresh or copy a spare save into that folder. Leave your original save where it is.
2. Copy these files into the **game copy**, creating the destination folders as needed.

| From the repository | Destination relative to the game copy |
|---|---|
| `build\Release\d3d9.dll` | `d3d9.dll` |
| `dist\BullyDX12.ini` | `BullyDX12.ini` |
| `build\extensions\PostFX\Release\PostFX.dll` | `BullyDX12\extensions\PostFX.dll` |
| `build\extensions\RaytracingBridge\Release\RaytracingBridge.dll` | `BullyDX12\extensions\RaytracingBridge.dll` |
| `build64\Release\BullyRTBridge.exe` | `BullyDX12\bridge\BullyRTBridge.exe` |
| `build64\Release\D3D12\D3D12Core.dll` | `BullyDX12\bridge\D3D12\D3D12Core.dll` |
| `bridge\materials.ini` | `BullyDX12\bridge\materials.ini` |

3. Generate the lamp catalog from your own game files. Replace the example path in both arguments.

```bat
python tools\lampcatalog.py "C:\Games\BullyLab" "C:\Games\BullyLab\BullyDX12\bridge\lamps.dat"
```

4. The 60 FPS setup used SilentPatch for Bully with `FPSLimit = 60` and `CustomMemoryMgr = 0`. Supply it and a compatible ASI loader separately. Keep `d3d9.dll` for BullyRT. The renderer alone does not raise the game's stock cap.
5. Start the copy. **Insert** opens the renderer menu. **F9** toggles ray tracing. The preset uses borderless desktop resolution, so use a 1080p desktop to match the captures.

## Testing notes

The first launch after clearing the shader cache can take about a minute. Frame pacing varies with the scene. The 60 FPS target is not a guarantee, and game timing has not been verified across every mission or minigame.

For startup problems check `BullyDX12.log` and `BullyDX12\bridge\BullyRTBridge.log`. Logs can contain local paths. Review them before sharing.

To try the optional [Lighting Lab script](tools/LightingLab.lua) with [Derpy's Script Loader 5](https://bullylua.neocities.org/downloads), place it in `_derpy_script_loader\scripts`. Press **F6** in free roam to inspect the comic shop and basement. Use a disposable save, avoid missions and allow each area to load before jumping again. Rapid jumps have stalled the game in testing.

## Contributions

This is my personal B580 setup. I don't take pull requests or provide build support. Fork it, build it and make it yours. You have access to the same AI tools I do.

## Credits and license

The original [BullyRT v0.1.2](https://github.com/lucid29a/BullyRT/tree/v0.1.2) is by **lucid29a**. The Arc fork changes the renderer, lighting, memory management, diagnostics and preset. See the Git history for dated changes.

BullyRT is licensed under the GNU General Public License v3.0. See [LICENSE](LICENSE).

It uses:

- [D3D9On12](https://github.com/microsoft/D3D9On12) by Microsoft, the system component.
- [NRD](https://github.com/NVIDIA-RTX/NRD), [NRI](https://github.com/NVIDIA-RTX/NRI), [RTXDI](https://github.com/NVIDIA-RTX/RTXDI-Library), [SHaRC](https://github.com/NVIDIA-RTX/SHARC) and [DLSS](https://github.com/NVIDIA/DLSS) by NVIDIA.
- [Dear ImGui](https://github.com/ocornut/imgui) by Omar Cornut.

The NVIDIA libraries and Dear ImGui are separate Git submodules under `external`.
Their own licenses apply. See [Distribution notes](DISTRIBUTION.md) before packaging a build.

Bully: Scholarship Edition and its game assets belong to their respective owners. This unofficial fan project is unaffiliated with Rockstar Games. No game installation files are included.
