#pragma once
// Privacy modes (Windows host, runs in the user's session):
//   - photo mode: fullscreen branded photo on every monitor + local input
//     blocked (low-level hooks swallow physical input; input injected by the
//     remote technician, e.g. SendInput, still passes through);
//   - black mode: fullscreen black overlay on every monitor ("virtual
//     unplug"). Requires the Virtual Display Driver so the technician can
//     keep working on the virtual display while the physical screens are
//     covered. Input blocked the same way.
//
// Both modes are toggled from the viewer via POST /api/privacy.

#include <string>

namespace privacy {

bool setPhotoMode(bool enable, std::string *err);
bool setBlackMode(bool enable, std::string *err);
bool photoActive();
bool blackActive();

} // namespace privacy
