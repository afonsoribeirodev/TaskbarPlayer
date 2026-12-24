# TaskbarPlayer

A tiny media player that lives **inside the Windows 11 taskbar**, on its free left side.

![TaskbarPlayer in the taskbar](docs/screenshot.jpg)

- Shows the track playing in **any app** that reports to Windows' media controls (TIDAL, Spotify,
  browsers, VLC, Media Player…): album art, title and artist.
- **Previous / play-pause / next** buttons.
- **Like button for Spotify** (optional): adds the track to your Liked Songs, or removes it. See below.
- **Scroll wheel** over it changes the volume of the app that is playing, not the whole PC's.
- **Click the title or the art** to bring the source app to the front; click again to minimize it.
- **Right-click** for *Start with Windows*, *Automatic updates*, *Check for updates now* and *Exit*.
- **Updates itself**: every few hours it checks this repository's latest release and, when it is newer,
  downloads `TaskbarPlayer.exe` (HTTPS, only from this repo's releases, SHA-256 checked against GitHub's
  digest), swaps it in and restarts. Can be turned off in the menu.
- A small music-note placeholder when nothing is playing.
- Follows the light/dark taskbar theme and the display's DPI, steps past the Widgets button, moves
  after the task buttons on a left-aligned taskbar, and comes back by itself when Explorer restarts.
- Event-driven (no fast polling), about 30 MB of memory, single ~550 KB exe with no dependencies.

## Install

Download **`TaskbarPlayer-Setup.exe`** from the [latest release](https://github.com/afonsoribeirodev/TaskbarPlayer/releases/latest)
and run it. It installs for your user only (no admin prompt) into `%LOCALAPPDATA%\Programs\TaskbarPlayer`,
adds a Start menu entry and an entry in *Settings › Apps* to uninstall, and can start it with Windows.
Prefer no installer? `TaskbarPlayer.exe` from the same release runs from any folder.

## Spotify like button

Windows has no "like" for media, so this uses Spotify's official Web API with your own (free) developer app.
Right-click the player, choose *Link Spotify* and follow the three steps:

1. In the [Spotify dashboard](https://developer.spotify.com/dashboard) create an app. Its owner needs Spotify Premium.
2. Select *Web API* and add the redirect URI `http://127.0.0.1:8000/callback`.
3. Paste the app's *Client ID* and approve the access in your browser.

Spotify limits such an app to its owner and five more accounts added under *User Management*, which is why
no shared Client ID ships with the player. The login uses PKCE (no client secret); only the refresh token
is kept, encrypted for your Windows user. *Unlink Spotify* deletes it.

## Build

Needs MinGW-w64 g++ (e.g. `winget install BrechtSanders.WinLibs.POSIX.UCRT`). Then:

```
build.bat
```

Output: `build\TaskbarPlayer.exe`, and `build\TaskbarPlayer-Setup.exe` when
[Inno Setup 6](https://jrsoftware.org/isinfo.php) is installed. The icon is drawn by `tools/make_icon.py`.

## Releasing an update

1. Bump the version in `VERSION` (e.g. `1.2.0`) and commit.
2. Tag and push: `git tag v1.2.0 && git push origin main v1.2.0`.

The `release` GitHub Action builds the exe and publishes the release; running copies update themselves.

## How it works

- **Media**: `Windows.Media.Control.GlobalSystemMediaTransportControlsSessionManager`, called through the raw
  WinRT ABI (`-lruntimeobject`), so no C++/WinRT headers are needed. The interfaces are declared by hand in
  `src/main.cpp`; the event-handler IIDs are the parameterized (`pinterface`) IIDs computed from their
  type signatures.
- **Taskbar embedding**: a `WS_EX_LAYERED | WS_EX_NOACTIVATE` child window of `Shell_TrayWnd`, painted with a
  premultiplied-alpha bitmap (GDI+) and `UpdateLayeredWindow` — the same approach as
  [BatteryHub](https://github.com/krisgfx9/Wireless-Device-Battery-Monitor)'s `widget.cpp`.
- **Placement**: UI Automation measures the Start button, task buttons, Widgets button and clock every few
  seconds on a background thread; the strip takes the free space left of Start (or after the task buttons on a
  left-aligned taskbar) and shrinks its text to fit.

Set `TASKBARPLAYER_LOG=1` to write a debug log to `%TEMP%\TaskbarPlayer.log`.

## License

MIT
