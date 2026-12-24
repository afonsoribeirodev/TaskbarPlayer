// Volume of one app (its Windows audio sessions, as in the volume mixer), not of the whole PC.
#pragma once
#include <windows.h>

#include <string>

namespace volume {

// `host` gets `msg` with wParam = the app's new volume in percent after a change.
void Start(HWND host, UINT msg);

// Changes the volume of `aumid`'s app by `steps` wheel notches. Returns at once; does nothing when the app
// has no audio session.
void Step(const std::wstring& aumid, int steps);

}  // namespace volume
