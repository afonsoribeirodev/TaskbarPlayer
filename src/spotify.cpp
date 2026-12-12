#ifndef UNICODE
#define UNICODE
#endif
#define NOMINMAX
#define _WIN32_WINNT 0x0A00
#include <winsock2.h>
#include <ws2tcpip.h>

#include "spotify.h"

#include <bcrypt.h>
#include <dpapi.h>
#include <shellapi.h>
#include <winhttp.h>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cwctype>
#include <mutex>
#include <vector>

#include "json.h"
#include "resource.h"

#ifndef WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY
#define WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY 4
#endif

void DebugLog(const char* fmt, ...);

namespace spotify {
namespace {

constexpr wchar_t kKey[] = L"Software\\TaskbarPlayer";
constexpr wchar_t kClientIdValue[] = L"SpotifyClientId";
constexpr wchar_t kTokenValue[] = L"SpotifyToken";  // refresh token, DPAPI encrypted
constexpr wchar_t kDashboard[] = L"https://developer.spotify.com/dashboard";
// What the user registers. With PKCE Spotify accepts any port on the loopback address.
constexpr wchar_t kRedirectToRegister[] = L"http://127.0.0.1:8000/callback";
constexpr char kScopes[] = "user-read-currently-playing user-library-read user-library-modify";

#ifdef SPOTIFY_MOCK_PORT  // tests only: plain HTTP to a fake Spotify on this machine
constexpr wchar_t kApiHost[] = L"127.0.0.1", kAccountsHost[] = L"127.0.0.1";
constexpr INTERNET_PORT kPort = SPOTIFY_MOCK_PORT;
constexpr DWORD kRequestFlags = 0;
#else
constexpr wchar_t kApiHost[] = L"api.spotify.com", kAccountsHost[] = L"accounts.spotify.com";
constexpr INTERNET_PORT kPort = INTERNET_DEFAULT_HTTPS_PORT;
constexpr DWORD kRequestFlags = WINHTTP_FLAG_SECURE;
#endif

HWND g_host;
UINT g_msg;
bool g_pt;
HINSTANCE g_inst;
HANDLE g_wake;
std::atomic<bool> g_dialogOpen{false};
std::atomic<unsigned> g_loginRun{0};  // a newer login cancels the one still waiting for the browser

std::mutex g_lock;  // guards everything below; never held during network calls
std::string g_clientId, g_refresh, g_access;
ULONGLONG g_accessExpires;
bool g_active;
std::wstring g_title, g_artist;
unsigned g_track;       // increases with every track change
int g_want = -1;        // 1 add, 0 remove, -1 nothing asked
bool g_recheck;
ULONGLONG g_checkedAt;
Like g_like = Like::Unknown;

void Changed() { PostMessageW(g_host, g_msg, 0, 0); }

std::wstring Widen(const std::string& s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    if (n) MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n);
    return w;
}
std::string Narrow(const std::wstring& w) {
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    if (n) WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
}

std::string UrlEncode(const std::string& s) {
    static const char* hex = "0123456789ABCDEF";
    std::string r;
    for (unsigned char c : s) {
        if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || strchr("-_.~", c)) r += (char)c;
        else {
            r += '%';
            r += hex[c >> 4];
            r += hex[c & 15];
        }
    }
    return r;
}
std::string UrlDecode(const std::string& s) {
    std::string r;
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] == '%' && i + 2 < s.size()) {
            r += (char)strtol(s.substr(i + 1, 2).c_str(), nullptr, 16);
            i += 2;
        } else {
            r += s[i] == '+' ? ' ' : s[i];
        }
    }
    return r;
}
std::string QueryValue(const std::string& query, const std::string& key) {
    size_t p = 0;
    while (p < query.size()) {
        size_t e = std::min(query.find('&', p), query.size());
        std::string part = query.substr(p, e - p);
        if (part.compare(0, key.size() + 1, key + "=") == 0) return UrlDecode(part.substr(key.size() + 1));
        p = e + 1;
    }
    return {};
}

std::string Base64Url(const unsigned char* d, size_t n) {
    static const char* a = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    std::string r;
    for (size_t i = 0; i < n; i += 3) {
        unsigned v = d[i] << 16 | (i + 1 < n ? d[i + 1] << 8 : 0) | (i + 2 < n ? d[i + 2] : 0);
        r += a[v >> 18 & 63];
        r += a[v >> 12 & 63];
        if (i + 1 < n) r += a[v >> 6 & 63];
        if (i + 2 < n) r += a[v & 63];
    }
    return r;
}
std::string RandomText(size_t bytes) {
    std::vector<unsigned char> b(bytes);
    if (BCryptGenRandom(nullptr, b.data(), (ULONG)bytes, BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) return {};
    return Base64Url(b.data(), bytes);
}
std::string Challenge(const std::string& verifier) {
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE h = nullptr;
    unsigned char d[32] = {};
    bool ok = BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) == 0 &&
              BCryptCreateHash(alg, &h, nullptr, 0, nullptr, 0, 0) == 0 &&
              BCryptHashData(h, (PUCHAR)verifier.data(), (ULONG)verifier.size(), 0) == 0 &&
              BCryptFinishHash(h, d, sizeof(d), 0) == 0;
    if (h) BCryptDestroyHash(h);
    if (alg) BCryptCloseAlgorithmProvider(alg, 0);
    return ok ? Base64Url(d, sizeof(d)) : std::string();
}

// ---------------------------------------------------------------------------------------------------
// HTTP

struct Response {
    DWORD status = 0;  // 0: no answer
    DWORD retryAfter = 0;
    std::string body;
};

Response Http(const wchar_t* host, const wchar_t* method, const std::string& path, const std::string& headers,
              const std::string& body) {
    Response res;
    HINTERNET s = WinHttpOpen(L"TaskbarPlayer", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
                              WINHTTP_NO_PROXY_BYPASS, 0);
    HINTERNET c = s ? WinHttpConnect(s, host, kPort, 0) : nullptr;
    HINTERNET r = c ? WinHttpOpenRequest(c, method, Widen(path).c_str(), nullptr, WINHTTP_NO_REFERER,
                                         WINHTTP_DEFAULT_ACCEPT_TYPES, kRequestFlags)
                    : nullptr;
    if (r) {
        WinHttpSetTimeouts(r, 8000, 8000, 10000, 15000);
        std::wstring h = Widen(headers);
        DWORD len = sizeof(res.status);
        if (WinHttpSendRequest(r, h.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : h.c_str(), h.empty() ? 0 : (DWORD)-1L,
                               body.empty() ? WINHTTP_NO_REQUEST_DATA : (LPVOID)body.data(), (DWORD)body.size(),
                               (DWORD)body.size(), 0) &&
            WinHttpReceiveResponse(r, nullptr)) {
            WinHttpQueryHeaders(r, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                                &res.status, &len, WINHTTP_NO_HEADER_INDEX);
            len = sizeof(res.retryAfter);
            WinHttpQueryHeaders(r, WINHTTP_QUERY_RETRY_AFTER | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                                &res.retryAfter, &len, WINHTTP_NO_HEADER_INDEX);
            for (;;) {
                char buf[8192];
                DWORD n = 0;
                if (!WinHttpReadData(r, buf, sizeof(buf), &n) || !n || res.body.size() > 2 * 1024 * 1024) break;
                res.body.append(buf, n);
            }
        }
    }
    if (r) WinHttpCloseHandle(r);
    if (c) WinHttpCloseHandle(c);
    if (s) WinHttpCloseHandle(s);
    return res;
}

// ---------------------------------------------------------------------------------------------------
// Account

void SaveRefresh(const std::string& token) {
    DATA_BLOB in{(DWORD)token.size(), (BYTE*)token.data()}, out{};
    if (!CryptProtectData(&in, L"TaskbarPlayer", nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out)) return;
    RegSetKeyValueW(HKEY_CURRENT_USER, kKey, kTokenValue, REG_BINARY, out.pbData, out.cbData);
    LocalFree(out.pbData);
}
std::string LoadRefresh() {
    BYTE buf[8192];
    DWORD n = sizeof(buf);
    if (RegGetValueW(HKEY_CURRENT_USER, kKey, kTokenValue, RRF_RT_REG_BINARY, nullptr, buf, &n) != ERROR_SUCCESS) return {};
    DATA_BLOB in{n, buf}, out{};
    if (!CryptUnprotectData(&in, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out)) return {};
    std::string s((char*)out.pbData, out.cbData);
    SecureZeroMemory(out.pbData, out.cbData);
    LocalFree(out.pbData);
    return s;
}
std::string LoadClientId() {
    wchar_t buf[128];
    DWORD n = sizeof(buf);
    if (RegGetValueW(HKEY_CURRENT_USER, kKey, kClientIdValue, RRF_RT_REG_SZ, nullptr, buf, &n) != ERROR_SUCCESS) return {};
    return Narrow(buf);
}

// Takes over the tokens of a token-endpoint answer. `previousRefresh` guards against a login or
// disconnect that happened while a refresh was under way.
bool StoreTokens(const Response& r, const std::string& clientId, const std::string* previousRefresh) {
    json::Value v = json::Parse(r.body);
    std::string access = v["access_token"].str, refresh = v["refresh_token"].str;
    if (r.status != 200 || access.empty()) return false;
    std::lock_guard<std::mutex> lock(g_lock);
    if (previousRefresh && g_refresh != *previousRefresh) return false;
    g_access = access;
    double life = v["expires_in"].num;
    g_accessExpires = GetTickCount64() + (ULONGLONG)(std::max(120.0, life) - 60) * 1000;
    if (!refresh.empty() && refresh != g_refresh) {
        g_refresh = refresh;
        SaveRefresh(refresh);
    }
    g_clientId = clientId;
    return true;
}

Response TokenRequest(const std::string& form) {
    return Http(kAccountsHost, L"POST", "/api/token", "Content-Type: application/x-www-form-urlencoded\r\n", form);
}

void Forget() {
    {
        std::lock_guard<std::mutex> lock(g_lock);
        g_refresh.clear();
        g_access.clear();
        g_like = Like::Unknown;
        g_want = -1;
        RegDeleteKeyValueW(HKEY_CURRENT_USER, kKey, kTokenValue);
    }
    Changed();
}

// A valid access token, or empty.
std::string AccessToken(bool forceNew) {
    std::string clientId, refresh;
    {
        std::lock_guard<std::mutex> lock(g_lock);
        if (g_refresh.empty()) return {};
        if (!forceNew && !g_access.empty() && GetTickCount64() < g_accessExpires) return g_access;
        clientId = g_clientId;
        refresh = g_refresh;
    }
    Response r = TokenRequest("grant_type=refresh_token&refresh_token=" + UrlEncode(refresh) + "&client_id=" + UrlEncode(clientId));
    DebugLog("spotify: refresh status=%lu", r.status);
    if (!StoreTokens(r, clientId, &refresh)) {
        if (r.status == 400 && json::Parse(r.body)["error"].str == "invalid_grant") {
            bool same;
            {
                std::lock_guard<std::mutex> lock(g_lock);
                same = g_refresh == refresh;
            }
            if (same) Forget();  // access was revoked: back to "not linked"
        }
        return {};
    }
    std::lock_guard<std::mutex> lock(g_lock);
    return g_access;
}

ULONGLONG g_blockedUntil;  // worker thread only: Spotify asked us to slow down

Response Api(const wchar_t* method, const std::string& path) {
    Response r;
    if (GetTickCount64() < g_blockedUntil) return r;
    for (int attempt = 0; attempt < 2; attempt++) {
        std::string token = AccessToken(attempt > 0);
        if (token.empty()) return {};
        r = Http(kApiHost, method, "/v1" + path, "Authorization: Bearer " + token + "\r\n", "");
        if (r.status != 401) break;
    }
    if (r.status == 429) g_blockedUntil = GetTickCount64() + 1000ULL * std::max<DWORD>(r.retryAfter, 30);
    DebugLog("spotify: %ls %s -> %lu", method, path.c_str(), r.status);
    return r;
}

// ---------------------------------------------------------------------------------------------------
// Worker: finds the Spotify URI of the track on screen and reads / changes whether it is liked.

bool SameText(const std::wstring& a, const std::wstring& b) {
    return CompareStringOrdinal(a.c_str(), (int)a.size(), b.c_str(), (int)b.size(), TRUE) == CSTR_EQUAL;
}

// URI of what Spotify is playing if it is the track called `title`; empty otherwise (Spotify's servers run
// a moment behind the desktop app, and the account may be playing on another device).
std::string ResolveUri(const std::wstring& title) {
    Response r = Api(L"GET", "/me/player/currently-playing");
    if (r.status != 200) return {};
    json::Value v = json::Parse(r.body);
    const json::Value& item = v["item"];
    std::string uri = item["uri"].str;
    if (uri.compare(0, 14, "spotify:track:") != 0) return {};  // podcasts, adverts and local files
    return SameText(Widen(item["name"].str), title) ? uri : std::string();
}

DWORD WINAPI Worker(LPVOID) {
    unsigned track = 0;
    std::string uri;
    int tries = 0;
    DWORD wait = INFINITE;
    for (;;) {
        WaitForSingleObject(g_wake, wait);
        wait = INFINITE;
        std::wstring title;
        int want;
        bool recheck;
        {
            std::lock_guard<std::mutex> lock(g_lock);
            if (g_refresh.empty() || !g_active) continue;
            if (track != g_track) {
                track = g_track;
                uri.clear();
                tries = 0;
            }
            title = g_title;
            want = g_want;
            recheck = g_recheck;
            g_recheck = false;
        }
        // True while the screen still shows the track this round is about.
        auto publish = [&](Like like) {
            {
                std::lock_guard<std::mutex> lock(g_lock);
                if (g_track != track) return;
                g_like = like;
                if (g_want == want) g_want = -1;
                g_checkedAt = GetTickCount64();
            }
            Changed();
        };

        bool found = false;
        if (uri.empty()) {
            uri = ResolveUri(title);
            found = !uri.empty();
            if (!found) {
                static const DWORD delays[] = {700, 1500, 3000, 6000};
                if (tries < 4) wait = delays[tries++];
                else publish(Like::Unknown);
                continue;
            }
        }
        std::string q = "uris=" + UrlEncode(uri);
        if (want >= 0) {
            {
                std::lock_guard<std::mutex> lock(g_lock);
                if (g_track != track) {  // skipped to another track meanwhile: never like the wrong one
                    SetEvent(g_wake);
                    continue;
                }
            }
            Response r = Api(want ? L"PUT" : L"DELETE", "/me/library?" + q);
            if (r.status >= 200 && r.status < 300) {
                publish(want ? Like::Yes : Like::No);
                continue;
            }
            found = true;  // failed: show what it really is
        }
        if (found || recheck) {
            Response r = Api(L"GET", "/me/library/contains?" + q);
            json::Value v = json::Parse(r.body);
            publish(r.status == 200 && v.arr.size() == 1 ? (v.arr[0].boolean ? Like::Yes : Like::No) : Like::Unknown);
        }
        std::lock_guard<std::mutex> lock(g_lock);
        if (g_track != track || g_want >= 0) SetEvent(g_wake);
    }
}

// ---------------------------------------------------------------------------------------------------
// Login: Authorization Code with PKCE, the browser comes back to a one-off loopback listener.

void Tell(const wchar_t* text, UINT icon) {
    MessageBoxW(nullptr, text, L"TaskbarPlayer", MB_OK | icon | MB_TOPMOST | MB_SETFOREGROUND);
}

// Waits for the browser's redirect and returns the authorization code; empty if refused, cancelled or late.
std::string WaitForCode(SOCKET server, const std::string& state, unsigned run) {
    ULONGLONG end = GetTickCount64() + 5 * 60 * 1000;
    while (GetTickCount64() < end && g_loginRun == run) {
        fd_set set;
        FD_ZERO(&set);
        FD_SET(server, &set);
        timeval tv{0, 300 * 1000};
        if (select(0, &set, nullptr, nullptr, &tv) <= 0) continue;
        SOCKET c = accept(server, nullptr, nullptr);
        if (c == INVALID_SOCKET) continue;
        DWORD timeout = 3000;
        setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, (const char*)&timeout, sizeof(timeout));
        std::string req;
        char buf[2048];
        int n;
        while (req.find("\r\n") == std::string::npos && req.size() < 8192 && (n = recv(c, buf, sizeof(buf), 0)) > 0)
            req.append(buf, n);
        std::string target;
        if (req.compare(0, 4, "GET ") == 0) target = req.substr(4, req.find(' ', 4) - 4);
        size_t mark = target.find('?');
        std::string query = mark == std::string::npos ? "" : target.substr(mark + 1);
        // Anything but our own redirect (favicon, another program) is turned away and ignored.
        bool ours = target.compare(0, mark, "/callback") == 0 && QueryValue(query, "state") == state;
        std::string code = ours ? QueryValue(query, "code") : std::string();
        std::string text = !ours ? "Not found"
                           : code.empty() ? (g_pt ? "O acesso ao Spotify foi recusado. Podes fechar esta p&aacute;gina."
                                                  : "Access to Spotify was declined. You can close this page.")
                                          : (g_pt ? "Spotify ligado ao TaskbarPlayer. Podes fechar esta p&aacute;gina."
                                                  : "Spotify is linked to TaskbarPlayer. You can close this page.");
        std::string html = "<!doctype html><meta charset=utf-8><title>TaskbarPlayer</title>"
                           "<body style=\"font:18px 'Segoe UI',sans-serif;text-align:center;margin-top:20vh\">" + text;
        std::string out = std::string(ours ? "HTTP/1.1 200 OK" : "HTTP/1.1 404 Not Found") +
                          "\r\nContent-Type: text/html; charset=utf-8\r\nConnection: close\r\nContent-Length: " +
                          std::to_string(html.size()) + "\r\n\r\n" + html;
        send(c, out.data(), (int)out.size(), 0);
        shutdown(c, SD_SEND);
        closesocket(c);
        if (ours) return code;
    }
    return {};
}

void Login(const std::string& clientId) {
    unsigned run = ++g_loginRun;
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return;
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);  // this machine only, any free port
    int len = sizeof(a);
    std::string verifier = RandomText(48), state = RandomText(24), code, redirect;
    if (s != INVALID_SOCKET && !verifier.empty() && !state.empty() && bind(s, (sockaddr*)&a, sizeof(a)) == 0 &&
        listen(s, 8) == 0 && getsockname(s, (sockaddr*)&a, &len) == 0) {
        redirect = "http://127.0.0.1:" + std::to_string(ntohs(a.sin_port)) + "/callback";
        std::string query = "/authorize?client_id=" + UrlEncode(clientId) + "&response_type=code&redirect_uri=" +
                            UrlEncode(redirect) + "&state=" + state + "&scope=" + UrlEncode(kScopes) +
                            "&code_challenge_method=S256&code_challenge=" + Challenge(verifier);
#ifdef SPOTIFY_MOCK_PORT
        DebugLog("spotify: authorize http://127.0.0.1:%d/authorize?redirect_uri=%s&state=%s&code_challenge=%s", SPOTIFY_MOCK_PORT,
                 UrlEncode(redirect).c_str(), state.c_str(), Challenge(verifier).c_str());
#else
        ShellExecuteW(nullptr, L"open", Widen("https://accounts.spotify.com" + query).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
#endif
        code = WaitForCode(s, state, run);
    }
    if (s != INVALID_SOCKET) closesocket(s);
    WSACleanup();
    if (g_loginRun != run) return;  // replaced by a newer attempt
    if (code.empty()) {
        Tell(g_pt ? L"A ligação ao Spotify não foi concluída. Podes tentar de novo no menu do botão direito."
                  : L"Linking to Spotify was not completed. You can try again from the right-click menu.",
             MB_ICONWARNING);
        return;
    }
    Response r = TokenRequest("grant_type=authorization_code&code=" + UrlEncode(code) + "&redirect_uri=" + UrlEncode(redirect) +
                              "&client_id=" + UrlEncode(clientId) + "&code_verifier=" + verifier);
    if (!StoreTokens(r, clientId, nullptr)) {
        DebugLog("spotify: login failed, status=%lu", r.status);
        Tell(g_pt ? L"O Spotify não aceitou a ligação. Confirma o Client ID e o Redirect URI."
                  : L"Spotify did not accept the link. Check the Client ID and the Redirect URI.",
             MB_ICONWARNING);
        return;
    }
    std::wstring id = Widen(clientId);
    RegSetKeyValueW(HKEY_CURRENT_USER, kKey, kClientIdValue, REG_SZ, id.c_str(), (DWORD)((id.size() + 1) * sizeof(wchar_t)));
    // Logged in, but Spotify also refuses accounts that are not on the app's user list.
    std::string token = AccessToken(false);
    Response test = Http(kApiHost, L"GET", "/v1/me/player/currently-playing", "Authorization: Bearer " + token + "\r\n", "");
    if (test.status == 403) {
        Forget();
        Tell(g_pt ? L"O Spotify recusou o acesso desta conta. O dono da app precisa de ter Spotify Premium, e as outras "
                    L"contas têm de ser adicionadas em User Management, no painel do Spotify."
                  : L"Spotify refused this account. The app's owner needs Spotify Premium, and other accounts must be "
                    L"added under User Management in the Spotify dashboard.",
             MB_ICONWARNING);
        return;
    }
    {
        std::lock_guard<std::mutex> lock(g_lock);
        g_track++;  // look the current track up now
    }
    SetEvent(g_wake);
    Changed();
}

// ---------------------------------------------------------------------------------------------------
// Setup dialog

bool ValidClientId(const std::wstring& s) {
    return s.size() == 32 && std::all_of(s.begin(), s.end(), [](wchar_t c) { return c < 128 && iswalnum(c); });
}

void CopyText(HWND owner, const wchar_t* text) {
    size_t bytes = (wcslen(text) + 1) * sizeof(wchar_t);
    HGLOBAL m = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (!m) return;
    memcpy(GlobalLock(m), text, bytes);
    GlobalUnlock(m);
    if (!OpenClipboard(owner)) {
        GlobalFree(m);
        return;
    }
    EmptyClipboard();
    if (!SetClipboardData(CF_UNICODETEXT, m)) GlobalFree(m);
    CloseClipboard();
}

INT_PTR CALLBACK DialogProc(HWND d, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_INITDIALOG: {
        SetWindowLongPtrW(d, DWLP_USER, lp);
        auto set = [&](int id, const wchar_t* pt, const wchar_t* en) { SetDlgItemTextW(d, id, g_pt ? pt : en); };
        SetWindowTextW(d, g_pt ? L"Ligar ao Spotify" : L"Link to Spotify");
        set(IDC_STEP1, L"1. Abre o painel do Spotify, inicia sessão e carrega em \"Create app\" (precisa de Spotify Premium).",
            L"1. Open the Spotify dashboard, log in and choose \"Create app\" (needs Spotify Premium).");
        set(IDC_DASHBOARD, L"Abrir painel", L"Open dashboard");
        set(IDC_STEP2, L"2. Dá-lhe um nome, escolhe \"Web API\" e, em \"Redirect URIs\", adiciona:",
            L"2. Give it a name, choose \"Web API\" and under \"Redirect URIs\" add:");
        SetDlgItemTextW(d, IDC_REDIRECT, kRedirectToRegister);
        set(IDC_COPY, L"Copiar", L"Copy");
        set(IDC_STEP3, L"3. Grava, copia o \"Client ID\" da app e cola-o aqui:", L"3. Save, copy the app's \"Client ID\" and paste it here:");
        set(IDOK, L"Ligar", L"Link");
        set(IDCANCEL, L"Cancelar", L"Cancel");
        SendDlgItemMessageW(d, IDC_CLIENTID, EM_SETLIMITTEXT, 64, 0);
        {
            std::lock_guard<std::mutex> lock(g_lock);
            SetDlgItemTextW(d, IDC_CLIENTID, Widen(g_clientId).c_str());
        }
        SetForegroundWindow(d);
        SetFocus(GetDlgItem(d, IDC_CLIENTID));
        return FALSE;
    }
    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case IDC_DASHBOARD:
            ShellExecuteW(d, L"open", kDashboard, nullptr, nullptr, SW_SHOWNORMAL);
            return TRUE;
        case IDC_COPY:
            CopyText(d, kRedirectToRegister);
            return TRUE;
        case IDOK: {
            wchar_t buf[80];
            GetDlgItemTextW(d, IDC_CLIENTID, buf, 80);
            std::wstring id = buf;
            id.erase(std::remove_if(id.begin(), id.end(), ::iswspace), id.end());
            if (!ValidClientId(id)) {
                MessageBoxW(d, g_pt ? L"O Client ID tem 32 letras e números. Copia-o da página da tua app no painel do Spotify."
                                    : L"The Client ID has 32 letters and digits. Copy it from your app's page in the Spotify dashboard.",
                            L"TaskbarPlayer", MB_OK | MB_ICONINFORMATION);
                return TRUE;
            }
            *(std::string*)GetWindowLongPtrW(d, DWLP_USER) = Narrow(id);
            EndDialog(d, IDOK);
            return TRUE;
        }
        case IDCANCEL:
            EndDialog(d, IDCANCEL);
            return TRUE;
        }
    }
    return FALSE;
}

DWORD WINAPI ConnectThread(LPVOID) {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    std::string id;
    INT_PTR r = DialogBoxParamW(g_inst, MAKEINTRESOURCEW(IDD_SPOTIFY), nullptr, DialogProc, (LPARAM)&id);
    g_dialogOpen = false;
    if (r == IDOK) Login(id);
    CoUninitialize();
    return 0;
}

}  // namespace

void Start(HWND host, UINT changedMsg, bool portuguese) {
    g_host = host;
    g_msg = changedMsg;
    g_pt = portuguese;
    g_inst = GetModuleHandleW(nullptr);
    g_clientId = LoadClientId();
    g_refresh = LoadRefresh();
    g_wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    HANDLE t = CreateThread(nullptr, 0, Worker, nullptr, 0, nullptr);
    if (t) CloseHandle(t);
}

bool Connected() {
    std::lock_guard<std::mutex> lock(g_lock);
    return !g_refresh.empty();
}

void ShowConnectDialog() {
    if (g_dialogOpen.exchange(true)) return;
    HANDLE t = CreateThread(nullptr, 0, ConnectThread, nullptr, 0, nullptr);
    if (t) CloseHandle(t);
    else g_dialogOpen = false;
}

void Disconnect() { Forget(); }

bool IsSpotify(const std::wstring& aumid) {
    // "Spotify.exe" (classic) or "SpotifyAB.SpotifyMusic_…!Spotify" (Microsoft Store)
    return _wcsicmp(aumid.c_str(), L"Spotify.exe") == 0 || _wcsnicmp(aumid.c_str(), L"SpotifyAB.SpotifyMusic_", 23) == 0;
}

void SetTrack(bool active, const std::wstring& title, const std::wstring& artist) {
    std::lock_guard<std::mutex> lock(g_lock);
    if (active == g_active && title == g_title && artist == g_artist) return;
    g_active = active;
    g_title = title;
    g_artist = artist;
    g_track++;
    g_want = -1;
    g_like = Like::Unknown;
    SetEvent(g_wake);
}

Like Current() {
    std::lock_guard<std::mutex> lock(g_lock);
    return g_like;
}

void Toggle() {
    {
        std::lock_guard<std::mutex> lock(g_lock);
        if (!g_active || g_refresh.empty()) return;
        if (g_like == Like::Unknown) {
            g_track++;  // not identified yet: try again instead of guessing
        } else {
            g_want = g_like == Like::Yes ? 0 : 1;
            g_like = g_want ? Like::Yes : Like::No;  // instant feedback; the worker corrects it on failure
        }
    }
    SetEvent(g_wake);
    Changed();
}

void Recheck() {
    std::lock_guard<std::mutex> lock(g_lock);
    if (!g_active || g_refresh.empty() || g_want >= 0 || GetTickCount64() - g_checkedAt < 15000) return;
    g_checkedAt = GetTickCount64();
    if (g_like == Like::Unknown) g_track++;
    g_recheck = true;
    SetEvent(g_wake);
}

}  // namespace spotify
