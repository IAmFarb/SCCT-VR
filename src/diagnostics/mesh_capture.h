#pragma once

// 7f (user: "look for more detailed version of Sam's hands and if you can't find that could you take the finger bones
// that aren't attached and look into attaching them to the hand"). Sam's model isn't in the plain packages (it's inside
// System\dynamic-pc.umd, Ubisoft's own container), so it's captured as the game draws it: one click in the debug menu
// keeps Sam shown for a few frames and saves one frame of his GPU-skinned body (every stride-36 draw: its vertex
// declaration, vertices, indices, bone palette c36.. and c8-c11, texture) to SCCTVR\sam_capture.bin, read offline.
namespace scctvr::meshcap {

void Request();       // Debug menu.
bool KeepSamShown();  // Camera hook: don't hide his body while capturing.
bool Busy();
// 7h: the next two frames' draws logged (the game's reticle hunt: called once a gun is raised).
void RequestDrawLog();

}  // namespace scctvr::meshcap
