// Automatic updates: reads the latest GitHub release of this project, and when it is newer than the
// running build downloads its TaskbarPlayer.exe (HTTPS only, from this repository's releases, checked
// against the SHA-256 digest GitHub publishes for the asset), swaps it in place of the running exe and
// restarts. The running exe can be renamed but not deleted, so it is moved aside to *.old and removed
// by the next start.

#ifndef UNICODE
#define UNICODE
#endif
#define NOMINMAX
#define _WIN32_WINNT 0x0A00
#include "update.h"

#include <bcrypt.h>
#include <winhttp.h>

#include <atomic>
#include <cstdio>
#include <string>

#ifndef WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY
#define WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY 4
#endif

void DebugLog(const char* fmt, ...);

namespace update {
namespace {

constexpr wchar_t kApiHost[] = L"api.github.com";
constexpr wchar_t kLatestPath[] = L"/repos/afonsoribeirodev/TaskbarPlayer/releases/latest";
constexpr char kAssetPrefix[] = "https://github.com/afonsoribeirodev/TaskbarPlayer/releases/download/";
constexpr char kAssetName[] = "TaskbarPlayer.exe";
constexpr wchar_t kSettingsKey[] = L"Software\\TaskbarPlayer";
// Written by the installer (installer/TaskbarPlayer.iss AppId + "_is1").
constexpr wchar_t kUninstallKey[] =
    L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\{6F2B8C1E-4D3A-4E7B-9A51-7C2D0E9B4F13}_is1";
constexpr DWORD kFirstCheckMs = 45 * 1000;
constexpr DWORD kIntervalMs = 6 * 60 * 60 * 1000;
constexpr size_t kMaxExe = 16 * 1024 * 1024;

HWND g_host;
bool g_pt;
HANDLE g_wake;
std::atomic<bool> g_manual{false};
std::atomic<bool> g_busy{false};

std::wstring ExePath() {
    wchar_t buf[MAX_PATH];
    DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    return std::wstring(buf, n);
}

std::wstring Widen(const std::string& s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n);
    return w;
}

// HTTPS GET; follows redirects (github.com -> its download host). False on any error or non-200.
bool HttpGet(const std::wstring& url, std::string& out, size_t maxBytes, bool api) {
    out.clear();
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    wchar_t host[256], path[4096], extra[4096];
    uc.lpszHostName = host;
    uc.dwHostNameLength = 256;
    uc.lpszUrlPath = path;
    uc.dwUrlPathLength = 4096;
    uc.lpszExtraInfo = extra;
    uc.dwExtraInfoLength = 4096;
    if (!WinHttpCrackUrl(url.c_str(), 0, 0, &uc) || uc.nScheme != INTERNET_SCHEME_HTTPS) return false;
    std::wstring object = std::wstring(path, uc.dwUrlPathLength) + std::wstring(extra, uc.dwExtraInfoLength);
    bool ok = false;
    HINTERNET s = WinHttpOpen(L"TaskbarPlayer-updater/" APP_VERSION_W, WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                              WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!s) s = WinHttpOpen(L"TaskbarPlayer-updater", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME,
                            WINHTTP_NO_PROXY_BYPASS, 0);
    HINTERNET c = s ? WinHttpConnect(s, std::wstring(host, uc.dwHostNameLength).c_str(), uc.nPort, 0) : nullptr;
    HINTERNET r = c ? WinHttpOpenRequest(c, L"GET", object.c_str(), nullptr, WINHTTP_NO_REFERER,
                                         WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE)
                    : nullptr;
    if (r) {
        WinHttpSetTimeouts(r, 10000, 10000, 20000, 60000);
        const wchar_t* hdr = api ? L"Accept: application/vnd.github+json\r\nX-GitHub-Api-Version: 2022-11-28\r\n"
                                 : WINHTTP_NO_ADDITIONAL_HEADERS;
        DWORD status = 0, len = sizeof(status);
        if (WinHttpSendRequest(r, hdr, api ? (DWORD)-1L : 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
            WinHttpReceiveResponse(r, nullptr) &&
            WinHttpQueryHeaders(r, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                                &status, &len, WINHTTP_NO_HEADER_INDEX) &&
            status == 200) {
            ok = true;
            for (;;) {
                DWORD avail = 0, read = 0;
                if (!WinHttpQueryDataAvailable(r, &avail)) { ok = false; break; }
                if (!avail) break;
                if (out.size() + avail > maxBytes) { ok = false; break; }
                size_t at = out.size();
                out.resize(at + avail);
                if (!WinHttpReadData(r, &out[at], avail, &read)) { ok = false; break; }
                out.resize(at + read);
            }
        }
        DebugLog("update: GET status=%lu ok=%d bytes=%u", status, (int)ok, (unsigned)out.size());
    }
    if (r) WinHttpCloseHandle(r);
    if (c) WinHttpCloseHandle(c);
    if (s) WinHttpCloseHandle(s);
    return ok;
}

// Value of the JSON string field `key` at or after `from` (no escapes expected in the fields we read).
std::string JsonString(const std::string& json, const char* key, size_t from = 0, size_t* at = nullptr) {
    std::string k = std::string("\"") + key + "\"";
    size_t p = json.find(k, from);
    if (p == std::string::npos) return {};
    p = json.find(':', p + k.size());
    if (p == std::string::npos) return {};
    p = json.find('"', p);
    if (p == std::string::npos) return {};
    size_t e = json.find('"', p + 1);
    if (e == std::string::npos) return {};
    if (at) *at = p;
    return json.substr(p + 1, e - p - 1);
}

struct Version {
    int part[3] = {0, 0, 0};
};
Version ParseVersion(std::string s) {
    Version v;
    if (!s.empty() && (s[0] == 'v' || s[0] == 'V')) s.erase(0, 1);
    sscanf(s.c_str(), "%d.%d.%d", &v.part[0], &v.part[1], &v.part[2]);
    return v;
}
bool Newer(const Version& a, const Version& b) {
    for (int i = 0; i < 3; i++)
        if (a.part[i] != b.part[i]) return a.part[i] > b.part[i];
    return false;
}

std::string Sha256Hex(const std::string& data) {
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE h = nullptr;
    unsigned char digest[32];
    std::string hex;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) == 0 &&
        BCryptCreateHash(alg, &h, nullptr, 0, nullptr, 0, 0) == 0 &&
        BCryptHashData(h, (PUCHAR)data.data(), (ULONG)data.size(), 0) == 0 &&
        BCryptFinishHash(h, digest, sizeof(digest), 0) == 0) {
        char b[3];
        for (unsigned char c : digest) {
            snprintf(b, sizeof(b), "%02x", c);
            hex += b;
        }
    }
    if (h) BCryptDestroyHash(h);
    if (alg) BCryptCloseAlgorithmProvider(alg, 0);
    return hex;
}

bool LooksLikeExe(const std::string& data) {
    if (data.size() < 64 * 1024 || data[0] != 'M' || data[1] != 'Z') return false;
    DWORD pe = *(const DWORD*)(data.data() + 0x3C);
    return pe + 4 < data.size() && memcmp(data.data() + pe, "PE\0\0", 4) == 0;
}

enum class Result { UpToDate, Installed, NoNetwork, Failed };

// Writes the new exe next to the running one, swaps them and starts the new one.
bool Install(const std::string& data) {
    std::wstring exe = ExePath(), fresh = exe + L".new", old = exe + L".old";
    HANDLE f = CreateFileW(fresh.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    bool ok = WriteFile(f, data.data(), (DWORD)data.size(), &written, nullptr) && written == data.size();
    CloseHandle(f);
    if (!ok) {
        DeleteFileW(fresh.c_str());
        return false;
    }
    DeleteFileW(old.c_str());
    if (!MoveFileExW(exe.c_str(), old.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileW(fresh.c_str());
        return false;
    }
    if (!MoveFileExW(fresh.c_str(), exe.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        MoveFileExW(old.c_str(), exe.c_str(), MOVEFILE_REPLACE_EXISTING);  // put the running one back
        DeleteFileW(fresh.c_str());
        return false;
    }
    std::wstring cmd = L"\"" + exe + L"\" --updated";
    STARTUPINFOW si{sizeof(si)};
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(exe.c_str(), &cmd[0], nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
        MoveFileExW(exe.c_str(), fresh.c_str(), MOVEFILE_REPLACE_EXISTING);  // roll back
        MoveFileExW(old.c_str(), exe.c_str(), MOVEFILE_REPLACE_EXISTING);
        DeleteFileW(fresh.c_str());
        return false;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

Result Check(std::string& latestTag) {
    std::string json;
    if (!HttpGet(std::wstring(L"https://") + kApiHost + kLatestPath, json, 1024 * 1024, true)) return Result::NoNetwork;
    latestTag = JsonString(json, "tag_name");
    if (latestTag.empty()) return Result::Failed;
    if (!Newer(ParseVersion(latestTag), ParseVersion(APP_VERSION))) return Result::UpToDate;

    // The asset object: "name":"TaskbarPlayer.exe", ... "digest":"sha256:…", ... "browser_download_url":"…"
    size_t at = 0, from = 0;
    std::string url, digest;
    for (;;) {
        std::string name = JsonString(json, "name", from, &at);
        if (name.empty()) break;
        from = at + 1;
        if (name != kAssetName) continue;
        size_t urlAt = 0;
        url = JsonString(json, "browser_download_url", at, &urlAt);
        size_t dAt = 0;
        std::string d = JsonString(json, "digest", at, &dAt);
        if (!d.empty() && dAt < urlAt) digest = d;
        break;
    }
    DebugLog("update: latest=%s url=%s digest=%s", latestTag.c_str(), url.c_str(), digest.c_str());
    if (url.compare(0, sizeof(kAssetPrefix) - 1, kAssetPrefix) != 0) return Result::Failed;  // only from this repo

    std::string exe;
    if (!HttpGet(Widen(url), exe, kMaxExe, false)) return Result::NoNetwork;
    if (!LooksLikeExe(exe)) return Result::Failed;
    if (digest.compare(0, 7, "sha256:") == 0 && Sha256Hex(exe) != digest.substr(7)) {
        DebugLog("update: digest mismatch");
        return Result::Failed;
    }
    if (!Install(exe)) return Result::Failed;
    // Installed with the setup: keep the version shown in Settings > Apps in step.
    std::wstring ver = Widen(latestTag[0] == 'v' ? latestTag.substr(1) : latestTag);
    HKEY k;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kUninstallKey, 0, KEY_SET_VALUE, &k) == ERROR_SUCCESS) {
        RegSetValueExW(k, L"DisplayVersion", 0, REG_SZ, (const BYTE*)ver.c_str(), (DWORD)((ver.size() + 1) * sizeof(wchar_t)));
        RegCloseKey(k);
    }
    return Result::Installed;
}

void Tell(const std::wstring& text, UINT icon) {
    MessageBoxW(nullptr, text.c_str(), L"TaskbarPlayer", MB_OK | icon | MB_TOPMOST | MB_SETFOREGROUND);
}

DWORD WINAPI Thread(LPVOID) {
    DWORD wait = kFirstCheckMs;
    for (;;) {
        WaitForSingleObject(g_wake, wait);
        wait = kIntervalMs;
        bool manual = g_manual.exchange(false);
        if (!manual && !AutoEnabled()) continue;
        g_busy = true;
        std::string tag;
        Result r = Check(tag);
        g_busy = false;
        DebugLog("update: result=%d", (int)r);
        if (r == Result::Installed) {
            PostMessageW(g_host, WM_CLOSE, 0, 0);  // the new version is already starting
            return 0;
        }
        if (!manual) continue;
        std::wstring ver = Widen(APP_VERSION);
        if (r == Result::UpToDate)
            Tell(g_pt ? L"Já tens a versão mais recente (" + ver + L")." : L"You have the latest version (" + ver + L").",
                 MB_ICONINFORMATION);
        else if (r == Result::NoNetwork)
            Tell(g_pt ? L"Não foi possível contactar o GitHub. Tenta mais tarde."
                      : L"Could not reach GitHub. Try again later.",
                 MB_ICONWARNING);
        else
            Tell(g_pt ? L"Não foi possível instalar a atualização " + Widen(tag) +
                            L".\nPodes descarregá-la em github.com/afonsoribeirodev/TaskbarPlayer/releases"
                      : L"Could not install update " + Widen(tag) +
                            L".\nYou can download it from github.com/afonsoribeirodev/TaskbarPlayer/releases",
                 MB_ICONWARNING);
    }
}

}  // namespace

bool AutoEnabled() {
    DWORD v = 1, sz = sizeof(v);
    RegGetValueW(HKEY_CURRENT_USER, kSettingsKey, L"AutoUpdate", RRF_RT_REG_DWORD, nullptr, &v, &sz);
    return v != 0;
}

void SetAutoEnabled(bool on) {
    DWORD v = on ? 1 : 0;
    RegSetKeyValueW(HKEY_CURRENT_USER, kSettingsKey, L"AutoUpdate", REG_DWORD, &v, sizeof(v));
    if (on && g_wake) SetEvent(g_wake);
}

void CleanupOldExe() {
    std::wstring old = ExePath() + L".old";
    for (int i = 0; i < 20 && GetFileAttributesW(old.c_str()) != INVALID_FILE_ATTRIBUTES; i++) {
        if (DeleteFileW(old.c_str())) break;
        Sleep(250);  // the previous version may still be exiting
    }
}

void Start(HWND host, bool portuguese) {
    g_host = host;
    g_pt = portuguese;
    g_wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    HANDLE t = CreateThread(nullptr, 0, Thread, nullptr, 0, nullptr);
    if (t) CloseHandle(t);
}

void CheckNow() {
    if (!g_wake || g_busy) return;
    g_manual = true;
    SetEvent(g_wake);
}

}  // namespace update
