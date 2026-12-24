#ifndef UNICODE
#define UNICODE
#endif
#define NOMINMAX
#define _WIN32_WINNT 0x0A00
#include "volume.h"

#include <audiopolicy.h>
#include <mmdeviceapi.h>

#include <algorithm>
#include <cmath>
#include <mutex>
#include <vector>

void DebugLog(const char* fmt, ...);
// main.cpp
bool ProcessIsApp(DWORD pid, const std::wstring& aumid);
HWND FindWindowOfApp(const std::wstring& aumid);

namespace volume {
namespace {

constexpr float kStep = 0.02f;  // the same as one press of a volume key

HWND g_host;
UINT g_msg;
HANDLE g_wake;
std::mutex g_lock;
std::wstring g_aumid;
int g_steps;

template <class T>
struct Com {
    T* p = nullptr;
    Com() = default;
    Com(const Com&) = delete;
    Com& operator=(const Com&) = delete;
    ~Com() {
        if (p) p->Release();
    }
    T* operator->() const { return p; }
};

std::wstring ExePath(DWORD pid) {
    std::wstring path;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return path;
    wchar_t buf[1024];
    DWORD n = 1024;
    if (QueryFullProcessImageNameW(h, 0, buf, &n)) path.assign(buf, n);
    CloseHandle(h);
    return path;
}

struct Session {
    DWORD pid;
    bool active;
    ISimpleAudioVolume* volume;
};

// Every session on every active output: a mixer may have routed the app away from the default one.
std::vector<Session> AllSessions() {
    std::vector<Session> out;
    Com<IMMDeviceEnumerator> devices;
    Com<IMMDeviceCollection> list;
    UINT count = 0;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator),
                                (void**)&devices.p)) ||
        FAILED(devices->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &list.p)) || FAILED(list->GetCount(&count)))
        return out;
    for (UINT i = 0; i < count; i++) {
        Com<IMMDevice> device;
        Com<IAudioSessionManager2> manager;
        Com<IAudioSessionEnumerator> sessions;
        int n = 0;
        if (FAILED(list->Item(i, &device.p)) ||
            FAILED(device->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr, (void**)&manager.p)) ||
            FAILED(manager->GetSessionEnumerator(&sessions.p)) || FAILED(sessions->GetCount(&n)))
            continue;
        for (int k = 0; k < n; k++) {
            Com<IAudioSessionControl> control;
            Com<IAudioSessionControl2> control2;
            DWORD pid = 0;
            AudioSessionState state = AudioSessionStateInactive;
            ISimpleAudioVolume* v = nullptr;
            if (FAILED(sessions->GetSession(k, &control.p)) ||
                FAILED(control->QueryInterface(__uuidof(IAudioSessionControl2), (void**)&control2.p)) ||
                FAILED(control2->GetProcessId(&pid)) || !pid || FAILED(control->GetState(&state)) ||
                state == AudioSessionStateExpired ||
                FAILED(control->QueryInterface(__uuidof(ISimpleAudioVolume), (void**)&v)))
                continue;
            out.push_back({pid, state == AudioSessionStateActive, v});
        }
    }
    return out;
}

void Apply(const std::wstring& aumid, int steps) {
    DWORD start = GetTickCount();
    std::vector<Session> all = AllSessions(), app;
    for (const Session& s : all)
        if (ProcessIsApp(s.pid, aumid)) app.push_back(s);
    if (app.empty()) {
        // Ids that do not name the exe ("Brave.EC7WW52…"): the app's window tells which exe it is.
        DWORD pid = 0;
        HWND w = FindWindowOfApp(aumid);
        if (w) GetWindowThreadProcessId(w, &pid);
        std::wstring exe = pid ? ExePath(pid) : std::wstring();
        if (!exe.empty())
            for (const Session& s : all)
                if (_wcsicmp(ExePath(s.pid).c_str(), exe.c_str()) == 0) app.push_back(s);
    }
    // One new value for all of the app's sessions, based on one that is playing, so that they stay together.
    const Session* base = nullptr;
    for (const Session& s : app)
        if (!base || (s.active && !base->active)) base = &s;
    float level = 0;
    if (base && SUCCEEDED(base->volume->GetMasterVolume(&level))) {
        level = std::min(1.0f, std::max(0.0f, std::round((level + steps * kStep) * 100) / 100));
        for (const Session& s : app) s.volume->SetMasterVolume(level, nullptr);
        PostMessageW(g_host, g_msg, (WPARAM)std::lround(level * 100), 0);
    }
    DebugLog("volume: %ls steps=%d sessions=%d of %d level=%.2f %lums", aumid.c_str(), steps, (int)app.size(),
             (int)all.size(), level, GetTickCount() - start);
    for (const Session& s : all) s.volume->Release();
}

DWORD WINAPI Worker(LPVOID) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    for (;;) {
        WaitForSingleObject(g_wake, INFINITE);
        std::wstring aumid;
        int steps;
        {
            std::lock_guard<std::mutex> lock(g_lock);
            aumid = g_aumid;
            steps = g_steps;
            g_steps = 0;
        }
        if (steps && !aumid.empty()) Apply(aumid, steps);
    }
}

}  // namespace

void Start(HWND host, UINT msg) {
    g_host = host;
    g_msg = msg;
    g_wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    HANDLE t = CreateThread(nullptr, 0, Worker, nullptr, 0, nullptr);
    if (t) CloseHandle(t);
}

void Step(const std::wstring& aumid, int steps) {
    {
        std::lock_guard<std::mutex> lock(g_lock);
        if (aumid != g_aumid) g_steps = 0;
        g_aumid = aumid;
        g_steps += steps;
    }
    SetEvent(g_wake);
}

}  // namespace volume
