// The game's culling, replaced. Bully tests each object's bounding sphere against the six planes of the camera
// (MdBullyCullingProcess) and hands on only what touches the screen: the rays then lose everything behind the camera
// and beside it, and the renderer had to guess from where objects were last seen. With the plane test off the game
// hands on every object it has loaded (its own day/night and hidden flags still apply), and RaytracingBridge culls
// the raster itself against the real view while the rays keep the whole world.

#pragma once
#include <functional>
#include <string>

namespace gameculling {

bool DisableFrustum(const std::function<void(const std::string&)>& log);

// Shadow maps: skip(background) is asked before each one, on the thread that renders, with its target bound and the
// colour the game clears it to. True leaves the whole pass out: culling, scene walk and draws.
// False if the running game is not the known build; it then keeps drawing them.
bool HookShadowMaps(std::function<bool(const float*)> skip, const std::function<void(const std::string&)>& log);

bool ShadowMapsHooked();

// Lab only, and only with ARC_TEST. ARC_WORLD chooses:
//   time  measures the game's world pass, changes nothing
//   loop  also draws the sorted objects from a loop of our own, which fetches the next objects from memory in advance
//   ab    changes between the two every 64 frames, to compare them within one run
// Rows go to worldloop.csv. The order of the draws and every call the game makes stay the same.
void StartWorldLab(const std::function<void(const std::string&)>& log);

// Undoes all of it.
void Restore();

bool Active();

}
