// "Add to Liked Songs" for Spotify, through the official Web API.
//
// Windows' media sessions have no "like", so the user links their account once: OAuth with PKCE (no client
// secret) using the Client ID of an app they create at developer.spotify.com. Only the refresh token is
// stored, encrypted for the Windows user (DPAPI). Every network call runs on background threads.
#pragma once
#include <windows.h>

#include <string>

namespace spotify {

enum class Like { Unknown, No, Yes };

// `host` gets `changedMsg` whenever Connected() or Current() may have changed.
void Start(HWND host, UINT changedMsg, bool portuguese);

bool Connected();
void ShowConnectDialog();  // returns at once; the dialog runs on its own thread
void Disconnect();

bool IsSpotify(const std::wstring& aumid);

// The track on screen; pass active = false when the player shows something other than Spotify.
void SetTrack(bool active, const std::wstring& title, const std::wstring& artist);
Like Current();
void Toggle();   // adds the track on screen to Liked Songs, or removes it
void Recheck();  // the user may have changed it inside Spotify; rate limited

}  // namespace spotify
