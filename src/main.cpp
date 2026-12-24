// TaskbarPlayer — a compact media player embedded in the left side of the Windows 11 taskbar.
//
// * Reads the current track from any app through the system media session API
//   (Windows.Media.Control.GlobalSystemMediaTransportControlsSessionManager), called through the raw
//   WinRT ABI so it builds with plain MinGW-w64 (no C++/WinRT headers needed).
// * Draws itself as a layered child window of Shell_TrayWnd (same approach as BatteryHub's widget.cpp),
//   placed at the far left of the taskbar, right of the Widgets button when that is there.
//
// Threads:
//   UI thread     — windows, painting, input. Its input queue is attached to Explorer's (child window of
//                   the taskbar), so it must never block: all WinRT and UI Automation work is elsewhere.
//   media thread  — owns the session manager, subscribes to its events, reads track info, runs commands.
//   layout thread — measures the taskbar (Start / task buttons / Widgets button) with UI Automation.

#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#define NOMINMAX
#define _WIN32_WINNT 0x0A00
#define WINVER 0x0A00
#include <windows.h>
#include <windowsx.h>
#include <algorithm>
#include <cmath>
#include <cwctype>
namespace Gdiplus {
using std::max;
using std::min;
}
#include <appmodel.h>
#include <commctrl.h>
#include <gdiplus.h>
#include <inspectable.h>
#include <objbase.h>
#include <propsys.h>
#include <roapi.h>
#include <shellapi.h>
#include <shobjidl.h>
#include <uiautomation.h>
#include <winstring.h>

#include "spotify.h"
#include "update.h"
#include "volume.h"

#include <cstdarg>
#include <cstdio>
#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------------------------------
// Minimal WinRT ABI declarations for Windows.Media.Control (MinGW ships no header for it).
// Method order and IIDs checked against the Windows metadata; delegate IIDs are the parameterized
// (pinterface) IIDs computed from their type signatures.

void DebugLog(const char* fmt, ...);  // set TASKBARPLAYER_LOG=1 to write %TEMP%\TaskbarPlayer.log

#define ABI_METHOD(name, ...) virtual HRESULT STDMETHODCALLTYPE name(__VA_ARGS__) = 0

static const GUID IID_IAsyncInfoX = {0x00000036, 0x0000, 0x0000, {0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
static const GUID IID_AgileObject = {0x94ea2b94, 0xe9cc, 0x49e0, {0xc0, 0xff, 0xee, 0x64, 0xca, 0x8f, 0x5b, 0x90}};
static const GUID IID_ManagerStatics = {0x2050c4ee, 0x11a0, 0x57de, {0xae, 0xd7, 0xc9, 0x7c, 0x70, 0x33, 0x82, 0x45}};
// TypedEventHandler<Manager, CurrentSessionChangedEventArgs>
static const GUID IID_CurrentSessionChangedHandler = {0x228bd0ed, 0x1fa2, 0x5e9b, {0xa6, 0xec, 0x42, 0x56, 0x61, 0x73, 0x10, 0x3b}};
// TypedEventHandler<Manager, SessionsChangedEventArgs>
static const GUID IID_SessionsChangedHandler = {0x2e2a8630, 0xdc8c, 0x530a, {0x97, 0x46, 0xbc, 0x98, 0x4d, 0x4b, 0x02, 0x9e}};
// TypedEventHandler<Session, MediaPropertiesChangedEventArgs>
static const GUID IID_MediaPropsChangedHandler = {0x0f2ce2b7, 0xafa7, 0x5ed0, {0x8c, 0xb6, 0x8c, 0x40, 0xcf, 0x9b, 0x3a, 0x5f}};
// TypedEventHandler<Session, PlaybackInfoChangedEventArgs>
static const GUID IID_PlaybackChangedHandler = {0x2bdf1426, 0xd41f, 0x5896, {0x89, 0x7f, 0xef, 0xc0, 0xb0, 0xfa, 0x73, 0x92}};

struct IAsyncInfoX : IInspectable {
    ABI_METHOD(get_Id, UINT32*);
    ABI_METHOD(get_Status, int*);
    ABI_METHOD(get_ErrorCode, HRESULT*);
    ABI_METHOD(Cancel);
    ABI_METHOD(Close);
};
struct IAsyncOperationRaw : IInspectable {  // IAsyncOperation<T> for any interface T
    ABI_METHOD(put_Completed, IUnknown*);
    ABI_METHOD(get_Completed, IUnknown**);
    ABI_METHOD(GetResults, void**);
};
struct IMediaControls : IInspectable {
    ABI_METHOD(get_IsPlayEnabled, boolean*);
    ABI_METHOD(get_IsPauseEnabled, boolean*);
    ABI_METHOD(get_IsStopEnabled, boolean*);
    ABI_METHOD(get_IsRecordEnabled, boolean*);
    ABI_METHOD(get_IsFastForwardEnabled, boolean*);
    ABI_METHOD(get_IsRewindEnabled, boolean*);
    ABI_METHOD(get_IsNextEnabled, boolean*);
    ABI_METHOD(get_IsPreviousEnabled, boolean*);
    ABI_METHOD(get_IsChannelUpEnabled, boolean*);
    ABI_METHOD(get_IsChannelDownEnabled, boolean*);
    ABI_METHOD(get_IsPlayPauseToggleEnabled, boolean*);
};
struct IPlaybackInfo : IInspectable {
    ABI_METHOD(get_Controls, IMediaControls**);
    ABI_METHOD(get_PlaybackStatus, int*);  // 0 Closed, 1 Opened, 2 Changing, 3 Stopped, 4 Playing, 5 Paused
};
struct IMediaProperties : IInspectable {
    ABI_METHOD(get_Title, HSTRING*);
    ABI_METHOD(get_Subtitle, HSTRING*);
    ABI_METHOD(get_AlbumArtist, HSTRING*);
    ABI_METHOD(get_Artist, HSTRING*);
    ABI_METHOD(get_AlbumTitle, HSTRING*);
    ABI_METHOD(get_TrackNumber, INT32*);
    ABI_METHOD(get_Genres, IInspectable**);
    ABI_METHOD(get_AlbumTrackCount, INT32*);
    ABI_METHOD(get_PlaybackType, IInspectable**);
    ABI_METHOD(get_Thumbnail, IInspectable**);  // IRandomAccessStreamReference
};
struct IStreamReferenceX : IInspectable {
    ABI_METHOD(OpenReadAsync, IInspectable**);
};
static const GUID IID_StreamReference = {0x33ee3134, 0x1dd6, 0x4e3a, {0x80, 0x67, 0xd1, 0xc1, 0x62, 0xe8, 0x64, 0x2b}};

struct ISession : IInspectable {
    ABI_METHOD(get_SourceAppUserModelId, HSTRING*);
    ABI_METHOD(TryGetMediaPropertiesAsync, IInspectable**);
    ABI_METHOD(GetTimelineProperties, IInspectable**);
    ABI_METHOD(GetPlaybackInfo, IPlaybackInfo**);
    ABI_METHOD(TryPlayAsync, IInspectable**);
    ABI_METHOD(TryPauseAsync, IInspectable**);
    ABI_METHOD(TryStopAsync, IInspectable**);
    ABI_METHOD(TryRecordAsync, IInspectable**);
    ABI_METHOD(TryFastForwardAsync, IInspectable**);
    ABI_METHOD(TryRewindAsync, IInspectable**);
    ABI_METHOD(TrySkipNextAsync, IInspectable**);
    ABI_METHOD(TrySkipPreviousAsync, IInspectable**);
    ABI_METHOD(TryChangeChannelUpAsync, IInspectable**);
    ABI_METHOD(TryChangeChannelDownAsync, IInspectable**);
    ABI_METHOD(TryTogglePlayPauseAsync, IInspectable**);
    ABI_METHOD(TryChangeAutoRepeatModeAsync, int, IInspectable**);
    ABI_METHOD(TryChangePlaybackRateAsync, double, IInspectable**);
    ABI_METHOD(TryChangeShuffleActiveAsync, boolean, IInspectable**);
    ABI_METHOD(TryChangePlaybackPositionAsync, INT64, IInspectable**);
    ABI_METHOD(add_TimelinePropertiesChanged, IUnknown*, INT64*);
    ABI_METHOD(remove_TimelinePropertiesChanged, INT64);
    ABI_METHOD(add_PlaybackInfoChanged, IUnknown*, INT64*);
    ABI_METHOD(remove_PlaybackInfoChanged, INT64);
    ABI_METHOD(add_MediaPropertiesChanged, IUnknown*, INT64*);
    ABI_METHOD(remove_MediaPropertiesChanged, INT64);
};
struct ISessionManager : IInspectable {
    ABI_METHOD(GetCurrentSession, ISession**);
    ABI_METHOD(GetSessions, IInspectable**);
    ABI_METHOD(add_CurrentSessionChanged, IUnknown*, INT64*);
    ABI_METHOD(remove_CurrentSessionChanged, INT64);
    ABI_METHOD(add_SessionsChanged, IUnknown*, INT64*);
    ABI_METHOD(remove_SessionsChanged, INT64);
};
struct ISessionManagerStatics : IInspectable {
    ABI_METHOD(RequestAsync, IInspectable**);
};

// A TypedEventHandler<S, A> that just wakes the media thread.
// No virtual destructor: its vtable must be exactly IUnknown + Invoke (GCC would add two slots for it).
struct WakeHandler final : IUnknown {
    GUID iid;
    HANDLE wake;
    std::atomic<ULONG> refs{1};
    WakeHandler(const GUID& i, HANDLE w) : iid(i), wake(w) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override {
        if (!out) return E_POINTER;
        if (IsEqualGUID(riid, IID_IUnknown) || IsEqualGUID(riid, IID_AgileObject) || IsEqualGUID(riid, iid)) {
            *out = this;
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG n = --refs;
        if (!n) delete this;
        return n;
    }
    virtual HRESULT STDMETHODCALLTYPE Invoke(IInspectable*, IInspectable*) {
        DebugLog("event %08lx", iid.Data1);
        SetEvent(wake);
        return S_OK;
    }
};

void DebugLog(const char* fmt, ...) {
    static const bool on = GetEnvironmentVariableW(L"TASKBARPLAYER_LOG", nullptr, 0) > 0;
    if (!on) return;
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    static std::mutex m;
    std::lock_guard<std::mutex> lock(m);
    static const std::wstring path = [] {
        wchar_t tmp[MAX_PATH];
        DWORD n = GetTempPathW(MAX_PATH, tmp);
        return std::wstring(tmp, n) + L"TaskbarPlayer.log";
    }();
    if (FILE* f = _wfopen(path.c_str(), L"a")) {
        fprintf(f, "%lu %s\n", GetTickCount(), buf);
        fclose(f);
    }
}

template <class T> void SafeRelease(T*& p) {
    if (p) p->Release();
    p = nullptr;
}

std::wstring FromHString(HSTRING h) {
    if (!h) return {};
    UINT32 n = 0;
    const wchar_t* s = WindowsGetStringRawBuffer(h, &n);
    std::wstring r(s ? s : L"", s ? n : 0);
    WindowsDeleteString(h);
    return r;
}

// Waits for `h` (or the timeout) while dispatching this thread's window messages: the media session
// objects deliver some of their events through messages on the thread that created them.
DWORD PumpWait(HANDLE h, DWORD timeoutMs) {
    DWORD start = GetTickCount();
    for (;;) {
        DWORD elapsed = GetTickCount() - start;
        DWORD left = timeoutMs == INFINITE ? INFINITE : (elapsed >= timeoutMs ? 0 : timeoutMs - elapsed);
        DWORD r = MsgWaitForMultipleObjectsEx(h ? 1 : 0, h ? &h : nullptr, left, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        if (r == WAIT_OBJECT_0 + (h ? 1 : 0)) {
            MSG m;
            while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
                TranslateMessage(&m);
                DispatchMessageW(&m);
            }
            continue;
        }
        return r;
    }
}

// Blocks (media thread only) until an IAsyncOperation<T*> finishes, then returns its result.
template <class T> HRESULT Await(IInspectable* op, T** out, DWORD timeoutMs = 4000) {
    *out = nullptr;
    if (!op) return E_POINTER;
    IAsyncInfoX* info = nullptr;
    HRESULT hr = op->QueryInterface(IID_IAsyncInfoX, (void**)&info);
    if (FAILED(hr)) return hr;
    int status = 0;
    DWORD start = GetTickCount();
    while (SUCCEEDED(info->get_Status(&status)) && status == 0) {
        if (GetTickCount() - start > timeoutMs) {
            info->Cancel();
            info->Release();
            return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
        }
        PumpWait(nullptr, 3);
    }
    info->Release();
    if (status != 1) return E_FAIL;
    return static_cast<IAsyncOperationRaw*>(static_cast<IUnknown*>(op))->GetResults((void**)out);
}

bool SameObject(IUnknown* a, IUnknown* b) {
    if (a == b) return true;
    if (!a || !b) return false;
    IUnknown *ua = nullptr, *ub = nullptr;
    a->QueryInterface(IID_IUnknown, (void**)&ua);
    b->QueryInterface(IID_IUnknown, (void**)&ub);
    bool same = ua && ua == ub;
    SafeRelease(ua);
    SafeRelease(ub);
    return same;
}

// ---------------------------------------------------------------------------------------------------
// Shared state

constexpr UINT WM_APP_MEDIA = WM_APP + 1;   // media thread published a new state
constexpr UINT WM_APP_LAYOUT = WM_APP + 2;  // layout thread measured a different taskbar layout
constexpr UINT WM_APP_LIKE = WM_APP + 3;    // Spotify: linked / liked state changed
constexpr UINT WM_APP_VOLUME = WM_APP + 4;  // the app's volume was changed: wParam = percent
constexpr UINT_PTR kTimerCheck = 1;
constexpr UINT_PTR kTimerVolume = 2;  // hides the volume shown after scrolling
constexpr wchar_t kStripClass[] = L"TaskbarPlayerStrip";
constexpr wchar_t kHostClass[] = L"TaskbarPlayerHost";
constexpr wchar_t kRunKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t kAppName[] = L"TaskbarPlayer";

struct MediaState {
    bool has = false;
    std::wstring title, artist, aumid;
    int status = 0;
    bool canPrev = false, canNext = false, canToggle = false;
    std::shared_ptr<Gdiplus::Bitmap> art;
    bool operator==(const MediaState& o) const {
        return has == o.has && title == o.title && artist == o.artist && aumid == o.aumid && status == o.status &&
               canPrev == o.canPrev && canNext == o.canNext && canToggle == o.canToggle && art == o.art;
    }
};

HINSTANCE g_inst;
HWND g_host;   // hidden top-level window: broadcasts (theme, TaskbarCreated), menus
HWND g_strip;  // the layered child of the taskbar
HWND g_tip;
UINT g_taskbarCreatedMsg;
bool g_portuguese;

std::mutex g_mediaLock;
MediaState g_published;  // guarded by g_mediaLock
HANDLE g_mediaWake;
enum Command { CmdNone, CmdPrev, CmdToggle, CmdNext };
std::atomic<int> g_command{CmdNone};
int g_volumeShown = -1;  // percent, shown in place of the artist right after scrolling; -1 = not shown

// ---------------------------------------------------------------------------------------------------
// Media thread

using CreateStreamOverRasFn = HRESULT(WINAPI*)(IUnknown*, REFIID, void**);

std::shared_ptr<Gdiplus::Bitmap> LoadThumbnail(IMediaProperties* mp) {
    static auto createStream = (CreateStreamOverRasFn)GetProcAddress(LoadLibraryW(L"shcore.dll"),
                                                                    "CreateStreamOverRandomAccessStream");
    IInspectable* ref = nullptr;
    if (!createStream || FAILED(mp->get_Thumbnail(&ref)) || !ref) return nullptr;
    std::shared_ptr<Gdiplus::Bitmap> result;
    IStreamReferenceX* sr = nullptr;
    IInspectable *op = nullptr, *ras = nullptr;
    IStream* stream = nullptr;
    if (SUCCEEDED(ref->QueryInterface(IID_StreamReference, (void**)&sr)) && SUCCEEDED(sr->OpenReadAsync(&op)) &&
        SUCCEEDED(Await(op, &ras)) && ras && SUCCEEDED(createStream(ras, IID_IStream, (void**)&stream))) {
        std::unique_ptr<Gdiplus::Bitmap> src(Gdiplus::Bitmap::FromStream(stream));
        if (src && src->GetLastStatus() == Gdiplus::Ok && src->GetWidth() > 0 && src->GetHeight() > 0) {
            // Keep a square, centre-cropped 128 px copy so the stream can go and painting stays cheap.
            constexpr int kSide = 128;
            auto bmp = std::make_shared<Gdiplus::Bitmap>(kSide, kSide, PixelFormat32bppPARGB);
            Gdiplus::Graphics g(bmp.get());
            g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
            g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHighQuality);
            int w = (int)src->GetWidth(), h = (int)src->GetHeight(), side = std::min(w, h);
            g.DrawImage(src.get(), Gdiplus::Rect(0, 0, kSide, kSide), (w - side) / 2, (h - side) / 2, side, side,
                        Gdiplus::UnitPixel);
            result = bmp;
        }
    }
    SafeRelease(stream);
    SafeRelease(ras);
    SafeRelease(op);
    SafeRelease(sr);
    SafeRelease(ref);
    return result;
}

struct IVectorViewRaw : IInspectable {  // IVectorView<T> for any interface T
    ABI_METHOD(GetAt, UINT32, void**);
    ABI_METHOD(get_Size, UINT32*);
};

// Apps whose sessions are music players: preferred over e.g. an Electron app that registered a session.
bool IsMusicApp(std::wstring aumid) {
    std::transform(aumid.begin(), aumid.end(), aumid.begin(), ::towlower);
    for (const wchar_t* k : {L"tidal", L"spotify", L"music", L"deezer", L"qobuz", L"soundcloud", L"vlc", L"foobar",
                             L"winamp", L"aimp", L"musicbee", L"plexamp", L"zune"})
        if (aumid.find(k) != std::wstring::npos) return true;
    return false;
}

// One session as read on a refresh.
struct SessionInfo {
    ISession* s = nullptr;  // not owned
    std::wstring aumid, title, artist, album;
    int status = 0;
    IMediaProperties* mp = nullptr;  // owned
    int score = -1;
};

// Which session to show: the one playing; else one with music metadata (e.g. TIDAL paused) rather than
// whatever Windows made "current" last (a browser or Electron window that registered a session).
int Score(const SessionInfo& i, bool isCurrent, bool wasSelected) {
    if (i.status == 0 || (i.title.empty() && i.artist.empty())) return -1;  // closed / empty
    int score = i.status == 4 ? 1000 : i.status == 5 ? 100 : 10;
    if (!i.artist.empty()) score += 50;
    if (IsMusicApp(i.aumid)) score += 30;
    if (isCurrent) score += 5;
    if (wasSelected) score += 3;  // no flip-flopping between equals
    return score;
}

DWORD WINAPI MediaThread(LPVOID) {
    RoInitialize(RO_INIT_MULTITHREADED);
    ISessionManagerStatics* statics = nullptr;
    ISessionManager* mgr = nullptr;
    INT64 tokCurrent = 0, tokSessions = 0;
    struct Tracked {
        ISession* s;
        INT64 tokProps, tokPlayback;
    };
    std::vector<Tracked> tracked;  // every session, subscribed to its state / track events
    ISession* selected = nullptr;  // the one shown (owned)
    std::wstring artKey;
    std::shared_ptr<Gdiplus::Bitmap> art;

    HSTRING cls = nullptr;
    const wchar_t* name = L"Windows.Media.Control.GlobalSystemMediaTransportControlsSessionManager";
    WindowsCreateString(name, (UINT32)wcslen(name), &cls);
    RoGetActivationFactory(cls, IID_ManagerStatics, (void**)&statics);
    WindowsDeleteString(cls);

    for (;;) {
        // Event driven; the timeout is only a safety net for apps whose events go missing.
        PumpWait(g_mediaWake, selected ? 5000 : 15000);
        PumpWait(nullptr, 40);  // let bursts of events (title, then art, then state) settle into one refresh

        if (!mgr && statics) {
            IInspectable* op = nullptr;
            if (SUCCEEDED(statics->RequestAsync(&op)) && SUCCEEDED(Await(op, &mgr)) && mgr) {
                auto* h1 = new WakeHandler(IID_CurrentSessionChangedHandler, g_mediaWake);
                auto* h2 = new WakeHandler(IID_SessionsChangedHandler, g_mediaWake);
                mgr->add_CurrentSessionChanged(h1, &tokCurrent);
                mgr->add_SessionsChanged(h2, &tokSessions);
                h1->Release();
                h2->Release();
            }
            SafeRelease(op);
        }
        if (!mgr) continue;

        // A button press goes to the session that was on screen when it was pressed.
        int cmd = g_command.exchange(CmdNone);
        if (selected && cmd != CmdNone) {
            IInspectable* op = nullptr;
            if (cmd == CmdPrev) selected->TrySkipPreviousAsync(&op);
            else if (cmd == CmdNext) selected->TrySkipNextAsync(&op);
            else if (cmd == CmdToggle) selected->TryTogglePlayPauseAsync(&op);
            SafeRelease(op);  // fire and forget: the state events report the outcome
        }

        // All sessions now.
        std::vector<ISession*> sessions;
        IInspectable* list = nullptr;
        if (SUCCEEDED(mgr->GetSessions(&list)) && list) {
            auto* v = reinterpret_cast<IVectorViewRaw*>(list);
            UINT32 n = 0;
            v->get_Size(&n);
            for (UINT32 i = 0; i < n && i < 64; i++) {
                ISession* s = nullptr;
                if (SUCCEEDED(v->GetAt(i, (void**)&s)) && s) sessions.push_back(s);
            }
            list->Release();
        }

        // Keep exactly those subscribed.
        for (size_t i = 0; i < tracked.size();) {
            bool alive = false;
            for (ISession* s : sessions) alive = alive || SameObject(s, tracked[i].s);
            if (alive) {
                i++;
                continue;
            }
            tracked[i].s->remove_MediaPropertiesChanged(tracked[i].tokProps);
            tracked[i].s->remove_PlaybackInfoChanged(tracked[i].tokPlayback);
            tracked[i].s->Release();
            tracked.erase(tracked.begin() + i);
        }
        for (ISession* s : sessions) {
            bool known = false;
            for (auto& t : tracked) known = known || SameObject(s, t.s);
            if (known) continue;
            Tracked t{s, 0, 0};
            s->AddRef();
            auto* h1 = new WakeHandler(IID_MediaPropsChangedHandler, g_mediaWake);
            auto* h2 = new WakeHandler(IID_PlaybackChangedHandler, g_mediaWake);
            s->add_MediaPropertiesChanged(h1, &t.tokProps);
            s->add_PlaybackInfoChanged(h2, &t.tokPlayback);
            h1->Release();
            h2->Release();
            tracked.push_back(t);
        }

        // Read each one and pick.
        ISession* cur = nullptr;
        mgr->GetCurrentSession(&cur);
        std::vector<SessionInfo> infos;
        int best = -1;
        for (ISession* s : sessions) {
            SessionInfo i;
            i.s = s;
            HSTRING h = nullptr;
            if (SUCCEEDED(s->get_SourceAppUserModelId(&h))) i.aumid = FromHString(h);
            IPlaybackInfo* pi = nullptr;
            if (SUCCEEDED(s->GetPlaybackInfo(&pi)) && pi) {
                pi->get_PlaybackStatus(&i.status);
                pi->Release();
            }
            IInspectable* op = nullptr;
            if (i.status != 0 && SUCCEEDED(s->TryGetMediaPropertiesAsync(&op)) && SUCCEEDED(Await(op, &i.mp)) && i.mp) {
                std::wstring albumArtist;
                if (SUCCEEDED(i.mp->get_Title(&h))) i.title = FromHString(h);
                if (SUCCEEDED(i.mp->get_Artist(&h))) i.artist = FromHString(h);
                if (SUCCEEDED(i.mp->get_AlbumArtist(&h))) albumArtist = FromHString(h);
                if (SUCCEEDED(i.mp->get_AlbumTitle(&h))) i.album = FromHString(h);
                if (i.artist.empty()) i.artist = albumArtist;
            }
            SafeRelease(op);
            i.score = Score(i, SameObject(s, cur), SameObject(s, selected));
            DebugLog("session %ls status=%d artist=%d score=%d", i.aumid.c_str(), i.status, (int)!i.artist.empty(), i.score);
            infos.push_back(i);
            if (i.score >= 0 && (best < 0 || i.score > infos[best].score)) best = (int)infos.size() - 1;
        }
        SafeRelease(cur);

        MediaState st;
        SafeRelease(selected);
        if (best >= 0) {
            SessionInfo& i = infos[best];
            selected = i.s;
            selected->AddRef();
            st.aumid = i.aumid;
            st.title = i.title;
            st.artist = i.artist;
            st.status = i.status;
            IPlaybackInfo* pi = nullptr;
            if (SUCCEEDED(selected->GetPlaybackInfo(&pi)) && pi) {
                IMediaControls* c = nullptr;
                if (SUCCEEDED(pi->get_Controls(&c)) && c) {
                    boolean b = 0;
                    if (SUCCEEDED(c->get_IsPreviousEnabled(&b))) st.canPrev = b;
                    if (SUCCEEDED(c->get_IsNextEnabled(&b))) st.canNext = b;
                    boolean t = 0, play = 0, pause = 0;
                    c->get_IsPlayPauseToggleEnabled(&t);
                    c->get_IsPlayEnabled(&play);
                    c->get_IsPauseEnabled(&pause);
                    st.canToggle = t || play || pause;
                    c->Release();
                }
                pi->Release();
            }
            std::wstring key = i.aumid + L"\n" + i.title + L"\n" + i.artist + L"\n" + i.album;
            if (key != artKey) {
                art = i.mp ? LoadThumbnail(i.mp) : nullptr;
                // No art yet (apps often send it a moment after the title): try again next refresh.
                artKey = art ? key : std::wstring();
            }
            st.art = art;
            st.has = true;
        } else {
            art.reset();
            artKey.clear();
        }
        for (auto& i : infos) SafeRelease(i.mp);
        for (ISession* s : sessions) s->Release();

        bool changed;
        {
            std::lock_guard<std::mutex> lock(g_mediaLock);
            changed = !(g_published == st);
            if (changed) g_published = st;
        }
        DebugLog("refresh pick=%ls status=%d changed=%d", st.aumid.c_str(), st.status, (int)changed);
        if (changed) PostMessageW(g_host, WM_APP_MEDIA, 0, 0);
    }
}

// ---------------------------------------------------------------------------------------------------
// Layout thread: where Start, the task buttons, the Widgets button and the clock are (UI Automation).

struct Span {
    HWND bar = nullptr;
    bool measured = false;
    bool hasFirst = false;  // leftmost of Start / task buttons
    int firstLeft = 0;
    bool hasTasks = false;  // right edge of the last task button (left-aligned taskbar)
    int tasksRight = 0;
    bool hasWidgets = false;
    RECT widgets{};
    bool hasClock = false;
    int clockLeft = 0;
    bool operator==(const Span& o) const {
        return bar == o.bar && measured == o.measured && hasFirst == o.hasFirst && firstLeft == o.firstLeft &&
               hasTasks == o.hasTasks && tasksRight == o.tasksRight && hasWidgets == o.hasWidgets &&
               EqualRect(&widgets, &o.widgets) && hasClock == o.hasClock && clockLeft == o.clockLeft;
    }
};

SRWLOCK g_spanLock = SRWLOCK_INIT;
Span g_span;
HANDLE g_layoutWake;

IUIAutomationCondition* IdCondition(IUIAutomation* uia, PROPERTYID prop, const wchar_t* value) {
    VARIANT v;
    VariantInit(&v);
    v.vt = VT_BSTR;
    v.bstrVal = SysAllocString(value);
    IUIAutomationCondition* c = nullptr;
    if (v.bstrVal) uia->CreatePropertyCondition(prop, v, &c);
    VariantClear(&v);
    return c;
}

template <class F> void ForEachMatch(IUIAutomation* uia, IUIAutomationElement* root, PROPERTYID prop,
                                     const wchar_t* value, F f) {
    IUIAutomationCondition* cond = IdCondition(uia, prop, value);
    if (!cond) return;
    IUIAutomationElementArray* all = nullptr;
    int n = 0;
    if (SUCCEEDED(root->FindAll(TreeScope_Descendants, cond, &all)) && all && SUCCEEDED(all->get_Length(&n)))
        for (int i = 0; i < n; i++) {
            IUIAutomationElement* el = nullptr;
            RECT r{};
            if (SUCCEEDED(all->GetElement(i, &el)) && el && SUCCEEDED(el->get_CurrentBoundingRectangle(&r)) &&
                r.right > r.left)
                f(r);
            SafeRelease(el);
        }
    SafeRelease(all);
    cond->Release();
}

Span MeasureSpan(IUIAutomation* uia, HWND bar) {
    Span s;
    s.bar = bar;
    RECT br{};
    IUIAutomationElement* root = nullptr;
    if (!GetWindowRect(bar, &br) || FAILED(uia->ElementFromHandle(bar, &root)) || !root) return s;
    auto inBar = [&](const RECT& r) { return r.left >= br.left && r.right <= br.right && r.top < br.bottom && r.bottom > br.top; };
    ForEachMatch(uia, root, UIA_AutomationIdPropertyId, L"SystemTrayIcon", [&](const RECT& r) {
        if (inBar(r) && (!s.hasClock || r.left < s.clockLeft)) {
            s.clockLeft = r.left;
            s.hasClock = true;
        }
    });
    ForEachMatch(uia, root, UIA_AutomationIdPropertyId, L"WidgetsButton", [&](const RECT& r) {
        if (inBar(r)) {
            s.widgets = r;
            s.hasWidgets = true;
        }
    });
    ForEachMatch(uia, root, UIA_AutomationIdPropertyId, L"StartButton", [&](const RECT& r) {
        if (inBar(r) && (!s.hasFirst || r.left < s.firstLeft)) {
            s.firstLeft = r.left;
            s.hasFirst = true;
        }
    });
    ForEachMatch(uia, root, UIA_ClassNamePropertyId, L"Taskbar.TaskListButtonAutomationPeer", [&](const RECT& r) {
        if (!inBar(r)) return;
        if (!s.hasFirst || r.left < s.firstLeft) {
            s.firstLeft = r.left;
            s.hasFirst = true;
        }
        if ((!s.hasClock || r.right <= s.clockLeft) && (!s.hasTasks || r.right > s.tasksRight)) {
            s.tasksRight = r.right;
            s.hasTasks = true;
        }
    });
    root->Release();
    s.measured = s.hasFirst;
    return s;
}

DWORD WINAPI LayoutThread(LPVOID) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    IUIAutomation* uia = nullptr;
    CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER, IID_IUIAutomation, (void**)&uia);
    for (;;) {
        Span s;
        HWND bar = FindWindowW(L"Shell_TrayWnd", nullptr);
        if (bar && uia) s = MeasureSpan(uia, bar);
        bool changed;
        AcquireSRWLockExclusive(&g_spanLock);
        changed = !(g_span == s);
        if (changed) g_span = s;
        ReleaseSRWLockExclusive(&g_spanLock);
        if (changed) PostMessageW(g_host, WM_APP_LAYOUT, 0, 0);
        // Taskbar buttons move when apps open or close; a few seconds is enough and keeps it light.
        WaitForSingleObject(g_layoutWake, 2500);
    }
}

Span CurrentSpan() {
    AcquireSRWLockShared(&g_spanLock);
    Span s = g_span;
    ReleaseSRWLockShared(&g_spanLock);
    return s;
}

// ---------------------------------------------------------------------------------------------------
// UI: layout, painting, input

enum Hit { HitNone, HitInfo, HitLike, HitPrev, HitToggle, HitNext };

struct Layout {
    bool ok = false;
    bool idle = false;
    int dpi = 96, W = 0, H = 0;
    RECT art{}, text{}, like{}, prev{}, toggle{}, next{};  // like is empty when there is no such button
};

MediaState g_media;  // UI thread copy
Layout g_layout;
bool g_light;
Hit g_hover = HitNone, g_pressed = HitNone;
bool g_tracking;
bool g_dirty = true;
int g_lastX = INT_MIN;

int Sc(int v, int dpi) { return MulDiv(v, dpi, 96); }

bool ReadLightTheme() {
    DWORD v = 0, sz = sizeof(v);
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                     L"SystemUsesLightTheme", RRF_RT_REG_DWORD, nullptr, &v, &sz) != ERROR_SUCCESS)
        return false;
    return v != 0;
}

Layout ComputeLayout(int dpi, int H, int avail, bool idle, bool like) {
    Layout L;
    L.dpi = dpi;
    L.H = H;
    L.idle = idle;
    auto S = [&](int v) { return Sc(v, dpi); };
    int pad = S(4), art = std::min(S(32), H - S(10)), btn = S(34), btnH = std::min(S(36), H - S(8));
    if (idle) {
        L.W = art + 2 * pad;
        L.art = {pad, (H - art) / 2, pad + art, (H + art) / 2};
        L.ok = avail >= L.W;
        return L;
    }
    int fixed = pad + art + S(10) + S(6) + (like ? 4 : 3) * btn + pad;
    int textW = std::min(S(190), avail - fixed);
    if (textW < S(56)) textW = 0;  // too tight for text: art and buttons only
    int x = pad;
    L.art = {x, (H - art) / 2, x + art, (H + art) / 2};
    x += art + (textW ? S(10) : S(4));
    L.text = {x, 0, x + textW, H};
    x += textW + (textW ? S(6) : 0);
    int by = (H - btnH) / 2;
    if (like) {
        L.like = {x, by, x + btn, by + btnH};
        x += btn;
    }
    L.prev = {x, by, x + btn, by + btnH};
    L.toggle = {x + btn, by, x + 2 * btn, by + btnH};
    L.next = {x + 2 * btn, by, x + 3 * btn, by + btnH};
    L.W = x + 3 * btn + pad;
    L.ok = L.W <= avail;
    return L;
}

Gdiplus::GraphicsPath* RoundRect(Gdiplus::GraphicsPath& p, const Gdiplus::RectF& r, float rad) {
    float d = rad * 2;
    p.AddArc(r.X, r.Y, d, d, 180, 90);
    p.AddArc(r.X + r.Width - d, r.Y, d, d, 270, 90);
    p.AddArc(r.X + r.Width - d, r.Y + r.Height - d, d, d, 0, 90);
    p.AddArc(r.X, r.Y + r.Height - d, d, d, 90, 90);
    p.CloseFigure();
    return &p;
}

Gdiplus::RectF ToRectF(const RECT& r) {
    return Gdiplus::RectF((float)r.left, (float)r.top, (float)(r.right - r.left), (float)(r.bottom - r.top));
}

const wchar_t* IconFont() {
    static std::wstring face = [] {
        Gdiplus::FontFamily f(L"Segoe Fluent Icons");
        return std::wstring(f.GetLastStatus() == Gdiplus::Ok ? L"Segoe Fluent Icons" : L"Segoe MDL2 Assets");
    }();
    return face.c_str();
}

// Centres the glyph's visible shape, not its line box: the icon font's line box sits a pixel or two high.
void DrawGlyph(Gdiplus::Graphics& g, wchar_t glyph, const RECT& r, float px, const Gdiplus::Color& c) {
    Gdiplus::FontFamily fam(IconFont());
    Gdiplus::GraphicsPath path;
    path.AddString(&glyph, 1, &fam, Gdiplus::FontStyleRegular, px, Gdiplus::PointF(0, 0),
                   Gdiplus::StringFormat::GenericTypographic());
    Gdiplus::RectF box;
    if (path.GetBounds(&box) != Gdiplus::Ok || box.Width <= 0) return;
    Gdiplus::Matrix move;
    float left = std::floor((r.left + r.right - box.Width) / 2 + 0.5f);  // whole pixel: crisp pause bars
    move.Translate(left - box.X, (r.top + r.bottom - box.Height) / 2 - box.Y);
    path.Transform(&move);
    Gdiplus::GraphicsState state = g.Save();
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
    Gdiplus::SolidBrush b(c);
    g.FillPath(&b, &path);
    g.Restore(state);
}

void PaintStrip() {
    const Layout& L = g_layout;
    if (!g_strip || !L.ok || L.W <= 0 || L.H <= 0) return;
    auto S = [&](int v) { return (float)Sc(v, L.dpi); };
    HDC screen = GetDC(nullptr);
    HDC mem = CreateCompatibleDC(screen);
    BITMAPINFO bi{};
    bi.bmiHeader = {sizeof(BITMAPINFOHEADER), L.W, -L.H, 1, 32, BI_RGB};
    void* bits = nullptr;
    HBITMAP dib = CreateDIBSection(mem, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!dib) {
        DeleteDC(mem);
        ReleaseDC(nullptr, screen);
        return;
    }
    {
        Gdiplus::Bitmap canvas(L.W, L.H, L.W * 4, PixelFormat32bppPARGB, (BYTE*)bits);
        Gdiplus::Graphics g(&canvas);
        g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        g.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAliasGridFit);
        g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
        g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHighQuality);
        // Alpha 1 everywhere so the whole strip takes the mouse (alpha 0 pixels are click-through).
        g.Clear(Gdiplus::Color(1, 0, 0, 0));

        BYTE fg = g_light ? 0x1a : 0xff;
        auto ink = [&](BYTE a) { return Gdiplus::Color(a, fg, fg, fg); };

        // hover / pressed backgrounds (Windows 11 taskbar button look)
        auto highlight = [&](Hit h, const RECT& r) {
            if (g_hover != h && g_pressed != h) return;
            BYTE a = g_pressed == h ? (g_light ? 22 : 16) : (g_light ? 14 : 24);
            Gdiplus::SolidBrush b(ink(a));
            Gdiplus::GraphicsPath p;
            g.FillPath(&b, RoundRect(p, ToRectF(r), S(4)));
        };

        if (L.idle) {
            DrawGlyph(g, 0xE8D6, L.art, S(16), ink(110));
        } else {
            RECT info = L.art;
            info.top = L.prev.top;
            info.bottom = L.prev.bottom;
            info.left -= Sc(2, L.dpi);
            info.right = L.text.right > L.text.left ? L.text.right : L.art.right + Sc(2, L.dpi);
            highlight(HitInfo, info);
            bool canLike = L.like.right > L.like.left;
            if (canLike) highlight(HitLike, L.like);
            highlight(HitPrev, L.prev);
            highlight(HitToggle, L.toggle);
            highlight(HitNext, L.next);

            Gdiplus::RectF ar = ToRectF(L.art);
            Gdiplus::GraphicsPath artPath;
            RoundRect(artPath, ar, S(4));
            if (g_media.art) {
                Gdiplus::TextureBrush tb(g_media.art.get(), Gdiplus::WrapModeClamp);
                tb.TranslateTransform(ar.X, ar.Y);
                tb.ScaleTransform(ar.Width / g_media.art->GetWidth(), ar.Height / g_media.art->GetHeight());
                g.FillPath(&tb, &artPath);
            } else {
                Gdiplus::SolidBrush b(ink(28));
                g.FillPath(&b, &artPath);
                DrawGlyph(g, 0xE8D6, L.art, S(14), ink(150));
            }

            if (L.text.right > L.text.left) {
                Gdiplus::FontFamily fam(L"Segoe UI");
                Gdiplus::Font titleFont(&fam, S(12), Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
                Gdiplus::Font artistFont(&fam, S(12), Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
                Gdiplus::StringFormat sf(Gdiplus::StringFormatFlagsNoWrap);
                sf.SetTrimming(Gdiplus::StringTrimmingEllipsisCharacter);
                sf.SetLineAlignment(Gdiplus::StringAlignmentCenter);
                float mid = L.H / 2.0f, lineH = S(17);
                Gdiplus::RectF tr((float)L.text.left, mid - lineH, (float)(L.text.right - L.text.left), lineH);
                Gdiplus::RectF arr((float)L.text.left, mid, (float)(L.text.right - L.text.left), lineH);
                Gdiplus::SolidBrush tb(ink(255)), abr(ink(g_light ? 160 : 175));
                std::wstring title = g_media.title.empty() ? g_media.artist : g_media.title;
                std::wstring artist = g_media.title.empty() ? L"" : g_media.artist;
                if (g_volumeShown >= 0) artist = L"Volume " + std::to_wstring(g_volumeShown) + L" %";
                if (artist.empty()) tr.Y = mid - lineH / 2;
                g.DrawString(title.c_str(), (int)title.size(), &titleFont, tr, &sf, &tb);
                if (!artist.empty()) g.DrawString(artist.c_str(), (int)artist.size(), &artistFont, arr, &sf, &abr);
            }

            if (canLike) {  // Spotify's own look: circled plus, then a green tick
                spotify::Like like = spotify::Current();
                if (like == spotify::Like::Yes)
                    DrawGlyph(g, 0xEC61, L.like, S(16), g_light ? Gdiplus::Color(255, 0x14, 0x8A, 0x3C) : Gdiplus::Color(255, 0x1E, 0xD7, 0x60));
                else
                    DrawGlyph(g, 0xECC8, L.like, S(16), ink(like == spotify::Like::No ? 255 : 90));
            }
            bool playing = g_media.status == 4;
            DrawGlyph(g, 0xE892, L.prev, S(13), ink(g_media.canPrev ? 255 : 90));
            DrawGlyph(g, playing ? 0xE769 : 0xE768, L.toggle, S(16), ink(g_media.canToggle ? 255 : 90));
            DrawGlyph(g, 0xE893, L.next, S(13), ink(g_media.canNext ? 255 : 90));
        }
    }
    HGDIOBJ old = SelectObject(mem, dib);
    SIZE sz{L.W, L.H};
    POINT src{0, 0};
    BLENDFUNCTION bf{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
    UpdateLayeredWindow(g_strip, screen, nullptr, &sz, mem, &src, 0, &bf, ULW_ALPHA);
    SelectObject(mem, old);
    DeleteObject(dib);
    DeleteDC(mem);
    ReleaseDC(nullptr, screen);
}

void UpdateTooltip() {
    if (!g_tip || !g_strip) return;
    TOOLINFOW ti{sizeof(ti)};
    ti.hwnd = g_strip;
    ti.uId = 1;
    std::wstring text = g_media.title;
    if (!g_media.artist.empty()) text += (text.empty() ? L"" : L"\n") + g_media.artist;
    if (g_layout.idle) text = g_portuguese ? L"Nada a tocar" : L"Nothing playing";
    ti.lpszText = (LPWSTR)text.c_str();
    RECT r = g_layout.idle ? g_layout.art : RECT{g_layout.art.left, 0, std::max(g_layout.text.right, g_layout.art.right), g_layout.H};
    ti.rect = r;
    SendMessageW(g_tip, TTM_NEWTOOLRECTW, 0, (LPARAM)&ti);
    SendMessageW(g_tip, TTM_UPDATETIPTEXTW, 0, (LPARAM)&ti);
}

LRESULT CALLBACK StripProc(HWND h, UINT msg, WPARAM wp, LPARAM lp);

void DestroyStrip() {
    if (g_tip) DestroyWindow(g_tip);
    g_tip = nullptr;
    if (g_strip && IsWindow(g_strip)) DestroyWindow(g_strip);
    g_strip = nullptr;
}

bool CreateStrip(HWND bar) {
    DestroyStrip();
    g_strip = CreateWindowExW(WS_EX_LAYERED | WS_EX_NOACTIVATE, kStripClass, L"", WS_CHILD | WS_CLIPSIBLINGS, 0, 0, 1,
                              1, bar, nullptr, g_inst, nullptr);
    if (!g_strip) return false;
    g_dirty = true;
    g_lastX = INT_MIN;
    return true;
}

void HideStrip() {
    if (g_strip && IsWindowVisible(g_strip)) ShowWindow(g_strip, SW_HIDE);
}

// Places (and repaints when needed) the strip at the far left of the primary taskbar.
void Reposition() {
    HWND bar = FindWindowW(L"Shell_TrayWnd", nullptr);
    if (!bar) {
        DestroyStrip();
        return;
    }
    if (!g_strip || !IsWindow(g_strip) || GetParent(g_strip) != bar) {
        if (!CreateStrip(bar)) return;
    }
    RECT br{};
    GetWindowRect(bar, &br);
    int H = br.bottom - br.top;
    Span s = CurrentSpan();
    if (H <= 0 || br.right - br.left < H || !s.measured || s.bar != bar) {  // not measured yet, or a vertical bar
        HideStrip();
        return;
    }
    int dpi = (int)GetDpiForWindow(bar);
    if (dpi <= 0) dpi = 96;
    auto S = [&](int v) { return Sc(v, dpi); };

    // Centred taskbar: free room from the left edge (or the Widgets button there) up to Start.
    int x = br.left + S(6);
    bool widgetsLeft = s.hasWidgets && s.widgets.right < br.left + (br.right - br.left) / 2;
    if (widgetsLeft && s.widgets.left < x + S(40)) x = s.widgets.right + S(4);
    int limit = s.firstLeft - S(8);
    bool idle = !g_media.has;
    bool like = !idle && spotify::Connected() && spotify::IsSpotify(g_media.aumid);
    Layout L = ComputeLayout(dpi, H, limit - x, idle, like);
    if (!L.ok && s.hasTasks) {
        // Left-aligned taskbar (or very full): take the space after the task buttons instead.
        x = s.tasksRight + S(8);
        limit = s.hasClock ? s.clockLeft - S(8) : br.right;
        if (s.hasWidgets && s.widgets.left >= x) limit = std::min(limit, (int)s.widgets.left - S(4));
        L = ComputeLayout(dpi, H, limit - x, idle, like);
    }
    if (!L.ok) {
        HideStrip();
        return;
    }
    bool sizeChanged = memcmp(&L, &g_layout, sizeof(L)) != 0;
    g_layout = L;
    if (sizeChanged || g_dirty) {
        PaintStrip();
        UpdateTooltip();
        g_dirty = false;
    }
    POINT p{x, br.top};
    ScreenToClient(bar, &p);
    bool covered = GetWindow(g_strip, GW_HWNDPREV) != nullptr;  // keep above the taskbar's own content
    if (covered || sizeChanged || p.x != g_lastX || !IsWindowVisible(g_strip)) {
        SetWindowPos(g_strip, HWND_TOP, p.x, 0, L.W, L.H, SWP_NOACTIVATE | SWP_SHOWWINDOW);
        g_lastX = p.x;
    }
}

Hit HitTest(POINT pt) {
    const Layout& L = g_layout;
    if (L.idle) return HitNone;
    if (PtInRect(&L.like, pt)) return HitLike;
    if (PtInRect(&L.prev, pt)) return HitPrev;
    if (PtInRect(&L.toggle, pt)) return HitToggle;
    if (PtInRect(&L.next, pt)) return HitNext;
    if (pt.x >= L.art.left && pt.x < std::max(L.text.right, L.art.right)) return HitInfo;
    return HitNone;
}

void SendCommand(Command c) {
    g_command = c;
    SetEvent(g_mediaWake);
    if (c == CmdToggle && g_media.has) {  // instant feedback; the state event confirms it
        g_media.status = g_media.status == 4 ? 5 : 4;
        g_dirty = true;
        Reposition();
    }
}

// ---------------------------------------------------------------------------------------------------
// Bring the app that owns the session to the front, or minimize it when it is already there.

struct FindCtx {
    std::wstring aumid;
    HWND found = nullptr;
};

// Does process `pid` belong to the app `aumid`? Many apps do not set the id on their window, so ask the process.
bool ProcessIsApp(DWORD pid, const std::wstring& aumid) {
    HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!p) return false;
    bool match = false;
    // Store apps ("SpotifyAB.SpotifyMusic_zpdnekdrzrea0!Spotify"): the part before '!' is the package family.
    size_t bang = aumid.find(L'!');
    if (bang != std::wstring::npos) {
        wchar_t family[128];  // PACKAGE_FAMILY_NAME_MAX_LENGTH is 64
        UINT32 n = 128;
        match = GetPackageFamilyName(p, &n, family) == ERROR_SUCCESS &&
                _wcsicmp(family, aumid.substr(0, bang).c_str()) == 0;
    } else {
        wchar_t buf[MAX_PATH];
        DWORD n = MAX_PATH;
        if (QueryFullProcessImageNameW(p, 0, buf, &n)) {
            std::wstring exe(buf, n);
            exe = exe.substr(exe.find_last_of(L"\\/") + 1);
            std::wstring stem = exe.substr(0, exe.find_last_of(L'.'));
            // "Spotify.exe", "Chrome" (chrome.exe), "com.squirrel.TIDAL.TIDAL" (TIDAL.exe)
            std::wstring id = aumid;
            if (_wcsnicmp(id.c_str(), L"com.squirrel.", 13) == 0) id = id.substr(id.find_last_of(L'.') + 1);
            match = _wcsicmp(exe.c_str(), id.c_str()) == 0 || _wcsicmp(stem.c_str(), id.c_str()) == 0;
        }
    }
    CloseHandle(p);
    return match;
}

BOOL CALLBACK FindAppWindow(HWND w, LPARAM lp) {
    auto* ctx = (FindCtx*)lp;
    if (!IsWindowVisible(w) || GetWindow(w, GW_OWNER) || GetWindowTextLengthW(w) == 0) return TRUE;
    if (GetWindowLongW(w, GWL_EXSTYLE) & WS_EX_TOOLWINDOW) return TRUE;
    // 1) the window's own AppUserModelID (UWP apps, Electron apps such as TIDAL, browsers' PWAs)
    IPropertyStore* ps = nullptr;
    if (SUCCEEDED(SHGetPropertyStoreForWindow(w, IID_IPropertyStore, (void**)&ps)) && ps) {
        static const PROPERTYKEY kAumid = {{0x9F4C2855, 0x9F79, 0x4B39, {0xA8, 0xD0, 0xE1, 0xD4, 0x2D, 0xE1, 0xD5, 0xF3}}, 5};
        PROPVARIANT v;
        PropVariantInit(&v);
        if (SUCCEEDED(ps->GetValue(kAumid, &v)) && v.vt == VT_LPWSTR && v.pwszVal &&
            _wcsicmp(v.pwszVal, ctx->aumid.c_str()) == 0)
            ctx->found = w;
        PropVariantClear(&v);
        ps->Release();
        if (ctx->found) return FALSE;
    }
    // 2) the process behind it
    DWORD pid = 0;
    GetWindowThreadProcessId(w, &pid);
    if (ProcessIsApp(pid, ctx->aumid)) {
        ctx->found = w;
        return FALSE;
    }
    return TRUE;
}

HWND FindWindowOfApp(const std::wstring& aumid) {
    FindCtx ctx;
    ctx.aumid = aumid;
    EnumWindows(FindAppWindow, (LPARAM)&ctx);
    return ctx.found;
}

struct ActivateRequest {
    std::wstring aumid;
    HWND foreground;  // window in front when the mouse went down
};
HWND g_foregroundAtPress;

// The app window last in front. A real click on the taskbar can make the taskbar itself the foreground window
// before the strip sees the button go down, so GetForegroundWindow() alone cannot tell what the user had in front.
std::atomic<HWND> g_lastApp{nullptr};

bool IsShellOrSelf(HWND w) {
    if (!w) return true;
    DWORD pid = 0;
    GetWindowThreadProcessId(w, &pid);
    if (pid == GetCurrentProcessId()) return true;
    wchar_t cls[64] = L"";
    GetClassNameW(w, cls, 64);
    return !wcscmp(cls, L"Shell_TrayWnd") || !wcscmp(cls, L"Shell_SecondaryTrayWnd");
}

void CALLBACK OnForeground(HWINEVENTHOOK, DWORD, HWND w, LONG object, LONG, DWORD, DWORD) {
    if (object == OBJID_WINDOW && !IsShellOrSelf(w)) g_lastApp = w;
}

HWND AppInFront() {
    HWND w = GetForegroundWindow();
    HWND app = IsShellOrSelf(w) ? g_lastApp.load() : w;
    DebugLog("press: foreground=%p app=%p", (void*)w, (void*)app);
    return app;
}

DWORD WINAPI ActivateThread(LPVOID p) {
    std::unique_ptr<ActivateRequest> req((ActivateRequest*)p);
    const std::wstring& aumid = req->aumid;
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    DWORD start = GetTickCount();
    FindCtx ctx;
    ctx.aumid = aumid;
    EnumWindows(FindAppWindow, (LPARAM)&ctx);
    if (ctx.found) {
        if (ctx.found == req->foreground && !IsIconic(ctx.found)) {
            ShowWindowAsync(ctx.found, SW_MINIMIZE);  // already in front: toggle, like a taskbar button
        } else {
            if (IsIconic(ctx.found)) ShowWindowAsync(ctx.found, SW_RESTORE);
            SetForegroundWindow(ctx.found);
            g_lastApp = ctx.found;
        }
    } else {
        std::wstring target = L"shell:AppsFolder\\" + aumid;
        ShellExecuteW(nullptr, L"open", target.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }
    DebugLog("activate %ls window=%p front=%p %lums", aumid.c_str(), (void*)ctx.found, (void*)req->foreground,
             GetTickCount() - start);
    CoUninitialize();
    return 0;
}

void ActivateSource(HWND foreground = nullptr) {
    if (g_media.aumid.empty()) return;
    HANDLE t = CreateThread(nullptr, 0, ActivateThread, new ActivateRequest{g_media.aumid, foreground}, 0, nullptr);
    if (t) CloseHandle(t);
}

// ---------------------------------------------------------------------------------------------------
// Start with Windows, menu

std::wstring ExePath() {
    wchar_t buf[MAX_PATH];
    DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    return std::wstring(buf, n);
}

bool AutostartEnabled() {
    wchar_t buf[MAX_PATH * 2];
    DWORD sz = sizeof(buf);
    if (RegGetValueW(HKEY_CURRENT_USER, kRunKey, kAppName, RRF_RT_REG_SZ, nullptr, buf, &sz) != ERROR_SUCCESS) return false;
    std::wstring v = buf;
    return v.find(ExePath()) != std::wstring::npos;
}

void SetAutostart(bool on) {
    HKEY k;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKey, 0, KEY_SET_VALUE, &k) != ERROR_SUCCESS) return;
    if (on) {
        std::wstring v = L"\"" + ExePath() + L"\"";
        RegSetValueExW(k, kAppName, 0, REG_SZ, (const BYTE*)v.c_str(), (DWORD)((v.size() + 1) * sizeof(wchar_t)));
    } else {
        RegDeleteValueW(k, kAppName);
    }
    RegCloseKey(k);
}

void ShowMenu() {
    enum { IdAutostart = 1, IdOpen, IdAutoUpdate, IdCheckUpdate, IdSpotify, IdExit };
    HMENU m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING | MF_GRAYED, 0, L"TaskbarPlayer " APP_VERSION_W);
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    if (g_media.has && !g_media.aumid.empty())
        AppendMenuW(m, MF_STRING, IdOpen, g_portuguese ? L"Abrir a aplicação" : L"Open the app");
    AppendMenuW(m, MF_STRING | (AutostartEnabled() ? MF_CHECKED : 0), IdAutostart,
                g_portuguese ? L"Iniciar com o Windows" : L"Start with Windows");
    AppendMenuW(m, MF_STRING | (update::AutoEnabled() ? MF_CHECKED : 0), IdAutoUpdate,
                g_portuguese ? L"Atualizações automáticas" : L"Automatic updates");
    AppendMenuW(m, MF_STRING, IdCheckUpdate, g_portuguese ? L"Procurar atualizações agora" : L"Check for updates now");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    bool linked = spotify::Connected();
    AppendMenuW(m, MF_STRING, IdSpotify,
                linked ? (g_portuguese ? L"Desligar do Spotify" : L"Unlink Spotify")
                       : (g_portuguese ? L"Ligar ao Spotify (botão de favoritos)…" : L"Link Spotify (like button)…"));
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, IdExit, g_portuguese ? L"Sair" : L"Exit");
    POINT pt;
    GetCursorPos(&pt);
    SetForegroundWindow(g_host);
    int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_BOTTOMALIGN, pt.x, pt.y, 0, g_host, nullptr);
    PostMessageW(g_host, WM_NULL, 0, 0);
    DestroyMenu(m);
    if (cmd == IdAutostart) SetAutostart(!AutostartEnabled());
    else if (cmd == IdOpen) ActivateSource();
    else if (cmd == IdAutoUpdate) update::SetAutoEnabled(!update::AutoEnabled());
    else if (cmd == IdCheckUpdate) update::CheckNow();
    else if (cmd == IdSpotify) linked ? spotify::Disconnect() : spotify::ShowConnectDialog();
    else if (cmd == IdExit) PostMessageW(g_host, WM_CLOSE, 0, 0);
}

void SetHover(Hit h) {
    if (h == g_hover) return;
    g_hover = h;
    g_dirty = true;
    Reposition();
}

LRESULT CALLBACK StripProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;
    case WM_MOUSEMOVE: {
        if (!g_tracking) {
            TRACKMOUSEEVENT t{sizeof(t), TME_LEAVE, h, 0};
            g_tracking = TrackMouseEvent(&t) != FALSE;
            spotify::Recheck();
        }
        SetHover(HitTest({GET_X_LPARAM(lp), GET_Y_LPARAM(lp)}));
        return 0;
    }
    case WM_MOUSELEAVE:
        g_tracking = false;
        g_pressed = HitNone;
        SetHover(HitNone);
        return 0;
    case WM_LBUTTONDOWN:
        g_foregroundAtPress = AppInFront();
        g_pressed = HitTest({GET_X_LPARAM(lp), GET_Y_LPARAM(lp)});
        if (g_pressed != HitNone) SetCapture(h);
        g_dirty = true;
        Reposition();
        return 0;
    case WM_LBUTTONUP: {
        Hit was = g_pressed, now = HitTest({GET_X_LPARAM(lp), GET_Y_LPARAM(lp)});
        g_pressed = HitNone;
        if (GetCapture() == h) ReleaseCapture();
        g_dirty = true;
        if (was != HitNone && was == now) {
            if (now == HitLike) spotify::Toggle();
            else if (now == HitPrev && g_media.canPrev) SendCommand(CmdPrev);
            else if (now == HitToggle && g_media.canToggle) SendCommand(CmdToggle);
            else if (now == HitNext && g_media.canNext) SendCommand(CmdNext);
            else if (now == HitInfo) ActivateSource(g_foregroundAtPress);
        }
        Reposition();
        return 0;
    }
    case WM_RBUTTONUP:
        ShowMenu();
        return 0;
    case WM_MOUSEWHEEL: {
        static int acc = 0;
        acc += GET_WHEEL_DELTA_WPARAM(wp);
        int steps = acc / WHEEL_DELTA;
        acc -= steps * WHEEL_DELTA;
        if (steps && g_media.has) volume::Step(g_media.aumid, steps);
        return 0;
    }
    case WM_DESTROY:
        if (h == g_strip) {  // Explorer went away and took us with it: rebuilt on TaskbarCreated / timer
            g_strip = nullptr;
            g_tip = nullptr;
        }
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

LRESULT CALLBACK HostProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == g_taskbarCreatedMsg && msg) {  // Explorer restarted
        DestroyStrip();
        SetEvent(g_layoutWake);
        Reposition();
        return 0;
    }
    switch (msg) {
    case WM_APP_MEDIA: {
        std::lock_guard<std::mutex> lock(g_mediaLock);
        g_media = g_published;
        g_dirty = true;
    }
        spotify::SetTrack(g_media.has && spotify::IsSpotify(g_media.aumid), g_media.title, g_media.artist);
        Reposition();
        return 0;
    case WM_APP_VOLUME:
        g_volumeShown = (int)wp;
        SetTimer(h, kTimerVolume, 1500, nullptr);
        g_dirty = true;
        Reposition();
        return 0;
    case WM_APP_LIKE:
        g_dirty = true;
        Reposition();
        return 0;
    case WM_APP_LAYOUT:
        Reposition();
        return 0;
    case WM_TIMER:
        if (wp == kTimerCheck) Reposition();
        if (wp == kTimerVolume) {
            KillTimer(h, kTimerVolume);
            g_volumeShown = -1;
            g_dirty = true;
            Reposition();
        }
        return 0;
    case WM_SETTINGCHANGE:
        if (lp && wcscmp((const wchar_t*)lp, L"ImmersiveColorSet") == 0) {
            bool light = ReadLightTheme();
            if (light != g_light) {
                g_light = light;
                g_dirty = true;
                Reposition();
            }
        }
        SetEvent(g_layoutWake);
        return 0;
    case WM_DISPLAYCHANGE:
    case WM_DPICHANGED:
        g_dirty = true;
        SetEvent(g_layoutWake);
        Reposition();
        return 0;
    case WM_CLOSE:
        DestroyStrip();
        DestroyWindow(h);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR cmdLine, int) {
    // Started by an update: the previous version is still closing, so wait for it to let go.
    bool updated = cmdLine && wcsstr(cmdLine, L"--updated");
    HANDLE single = nullptr;
    for (int i = 0;; i++) {
        single = CreateMutexW(nullptr, TRUE, L"Local\\TaskbarPlayer.SingleInstance");
        if (GetLastError() != ERROR_ALREADY_EXISTS) break;
        CloseHandle(single);
        if (!updated || i >= 50) return 0;
        Sleep(200);
    }
    update::CleanupOldExe();
    g_inst = inst;
    g_portuguese = PRIMARYLANGID(GetUserDefaultUILanguage()) == LANG_PORTUGUESE;
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    Gdiplus::GdiplusStartupInput gsi;
    ULONG_PTR gdiplusToken = 0;
    Gdiplus::GdiplusStartup(&gdiplusToken, &gsi, nullptr);
    INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_WIN95_CLASSES};
    InitCommonControlsEx(&icc);

    WNDCLASSEXW wc{sizeof(wc)};
    wc.lpfnWndProc = StripProc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kStripClass;
    RegisterClassExW(&wc);
    wc.lpfnWndProc = HostProc;
    wc.lpszClassName = kHostClass;
    RegisterClassExW(&wc);
    g_host = CreateWindowExW(WS_EX_TOOLWINDOW, kHostClass, kAppName, WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, inst, nullptr);
    if (!g_host) return 1;
    g_taskbarCreatedMsg = RegisterWindowMessageW(L"TaskbarCreated");
    ChangeWindowMessageFilterEx(g_host, g_taskbarCreatedMsg, MSGFLT_ALLOW, nullptr);
    g_light = ReadLightTheme();

    volume::Start(g_host, WM_APP_VOLUME);
    spotify::Start(g_host, WM_APP_LIKE, g_portuguese);
    g_mediaWake = CreateEventW(nullptr, FALSE, TRUE, nullptr);  // signalled: first refresh right away
    g_layoutWake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    CloseHandle(CreateThread(nullptr, 0, MediaThread, nullptr, 0, nullptr));
    CloseHandle(CreateThread(nullptr, 0, LayoutThread, nullptr, 0, nullptr));
    // Cheap safety pass (z-order, taskbar moved/resized, explorer restart missed).
    SetTimer(g_host, kTimerCheck, 2000, nullptr);
    update::Start(g_host, g_portuguese);
    HWND front = GetForegroundWindow();
    if (!IsShellOrSelf(front)) g_lastApp = front;
    SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, nullptr, OnForeground, 0, 0, WINEVENT_OUTOFCONTEXT);

    MSG m;
    while (GetMessageW(&m, nullptr, 0, 0) > 0) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    {
        std::lock_guard<std::mutex> lock(g_mediaLock);
        g_published = MediaState{};
    }
    g_media = MediaState{};
    // Worker threads are still blocked in waits; ending the process takes them down with it.
    CloseHandle(single);
    ExitProcess(0);
}
