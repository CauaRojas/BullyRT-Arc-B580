# Distribution notes for the Arc branch

## Publishing source

Keep BullyRT's [GPLv3 license](LICENSE), copyright notices and change history.
Identify the fork and date the changes. Keep SDKs as Git references so builders
obtain them directly from their publishers under their own terms. Review any
copied SDK samples, generated headers, assets and repository history before
publishing. Exclude game files, saves, compiled shaders and packaged SDKs.
A submodule reference alone does not resolve licensing for a combined build.

## Distributing the bridge

Treat binary distribution as unresolved. The [bridge build](bridge/CMakeLists.txt)
compiles [SHaRC](external/SHARC/License.md) and [RTXDI](external/RTXDI/LICENSE.txt)
code into shaders, embeds them in the executable and statically links
[NRD](external/NRD/LICENSE.txt) and the [NGX library](external/DLSS/LICENSE.txt).
Turning off Ray Reconstruction or omitting the optional DLSS DLL leaves those
dependencies in the executable.

The pinned NVIDIA RTX SDK licenses limit redistribution and restrict applying
open source obligations to SDK code (sections 1, 2 and 4(e)). GPLv3 sections
5, 6, 10 and 12 require downstream freedoms and corresponding source for
covered combined works. If both sets of terms cannot be satisfied, do not
distribute the combined work. No applicable linking exception was found in
this checkout.

Before a binary release, confirm the terms with the relevant copyright holders
and NVIDIA (nvidia-rtx-license-questions@nvidia.com). Ask about a GPLv3
section 7 exception covering the integrated SDKs and about NVIDIA's requirements
for object code, notices and downstream terms. A fork maintainer can grant
permissions only for code they control. Review the RTX supplement's NVIDIA
interoperability and DLSS/NGX hardware conditions for an Intel-targeted build.
An NGX-free build would address that specific dependency only.

If permissions cannot be obtained, replace or exclude the incompatible
components from the distributable build. Preserve the separate notices for
[NRI](external/NRI/LICENSE.txt) and [Dear ImGui](external/imgui/LICENSE.txt).
Review any bundled runtime DLLs and lab tools separately. These notes do not
change any license or grant distribution rights.
