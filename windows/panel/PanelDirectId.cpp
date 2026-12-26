#include "PanelState.h"
#include "HttpClient.h"
#include <windows.h>
#include <winhttp.h>
#include <bcrypt.h>
#include <shlobj.h>
#include <algorithm>
#include <cstdint>
#include <cwctype>

#ifndef TECHNIC_DIRECT_DEFAULT_RELAY
#define TECHNIC_DIRECT_DEFAULT_RELAY L""
#endif

namespace panel_ui {

DirectIdInfo directIdInfo{};
bool directIdLoaded = false;

namespace {

std::wstring directConfigDir() {
    wchar_t *p = nullptr;
    std::wstring home;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Profile, 0, nullptr, &p))) {
        home = p;
        CoTaskMemFree(p);
    }
    if (home.empty()) {
        wchar_t buf[MAX_PATH]{};
        DWORD n = GetEnvironmentVariableW(L"USERPROFILE", buf, ARRAYSIZE(buf));
        if (n > 0 && n < ARRAYSIZE(buf)) home = buf;
    }
    if (home.empty()) return {};
    return home + L"\\.technic-remote";
}

std::wstring directConfigPath() {
    auto dir = directConfigDir();
    if (dir.empty()) return {};
    return dir + L"\\direct.json";
}

std::string readFileUtf8(const std::wstring &path) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return {};
    std::string out;
    char buf[4096];
    DWORD got = 0;
    for (;;) {
        if (!ReadFile(f, buf, sizeof buf, &got, nullptr) || got == 0) break;
        out.append(buf, got);
        if (out.size() > 256 * 1024) break;
    }
    CloseHandle(f);
    return out;
}

bool writeFileUtf8Atomic(const std::wstring &path, const std::string &data) {
    auto tmp = path + L".tmp";
    HANDLE f = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL,
                           nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    bool ok = WriteFile(f, data.data(), static_cast<DWORD>(data.size()), &written, nullptr) &&
              written == data.size();
    CloseHandle(f);
    if (!ok || written != data.size()) {
        DeleteFileW(tmp.c_str());
        return false;
    }
    if (!MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileW(tmp.c_str());
        return false;
    }
    return true;
}

// Same 10-digit ID scheme as technic-direct/connector.mjs: a plain run of
// 10 digits, easy to read out over the phone.
std::wstring generateMachineId() {
    std::wstring id;
    for (int i = 0; i < 10; ++i) {
        unsigned char byte = 0;
        if (BCryptGenRandom(nullptr, &byte, 1, BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0)
            byte = static_cast<unsigned char>((GetTickCount64() >> (i * 3)) ^ (GetCurrentProcessId() * 31));
        id += static_cast<wchar_t>(L'0' + byte % 10);
    }
    return id;
}

// Official Technic Direct relay, hardcoded — there is no relay field in the
// UI any more. Control channel on :8447, public viewer on :8446.
constexpr wchar_t kOfficialRelay[] = L"assistance.technic-informatique.fr:8447";
constexpr wchar_t kOfficialRelayPublic[] = L"http://assistance.technic-informatique.fr:8446";

// Parses a relay spec: "host", "host:8444" or "https://host[:8443]"/"http://host[:8444]".
bool parseRelaySpec(const std::wstring &raw, std::wstring &relayOut, std::wstring &publicOut, bool &tlsOut) {
    std::wstring s = raw;
    // Trim
    size_t a = s.find_first_not_of(L" \t\r\n");
    if (a == std::wstring::npos) return false;
    size_t b = s.find_last_not_of(L" \t\r\n");
    s = s.substr(a, b - a + 1);
    if (s.empty() || s.size() > 260 || s.find(L' ') != std::wstring::npos) return false;

    auto isHttp = false, isHttps = false;
    if (s.size() > 8 && _wcsnicmp(s.c_str(), L"https://", 8) == 0) { isHttps = true; }
    else if (s.size() > 7 && _wcsnicmp(s.c_str(), L"http://", 7) == 0) { isHttp = true; }

    if (isHttp || isHttps) {
        std::wstring rest = s.substr(isHttps ? 8 : 7);
        size_t slash = rest.find_first_of(L"/?#");
        if (slash != std::wstring::npos) rest = rest.substr(0, slash);
        if (rest.empty()) return false;
        std::wstring host, port;
        size_t colon = rest.rfind(L':');
        if (colon != std::wstring::npos) {
            host = rest.substr(0, colon);
            port = rest.substr(colon + 1);
            if (port.empty() || port.find_first_not_of(L"0123456789") != std::wstring::npos) return false;
            int p = _wtoi(port.c_str());
            if (p <= 0 || p > 65535) return false;
        } else {
            host = rest;
        }
        relayOut = host + (port.empty() ? L":8444" : L":" + port);
        publicOut = s;
        while (!publicOut.empty() && publicOut.back() == L'/') publicOut.pop_back();
        tlsOut = isHttps;
        return true;
    }

    std::wstring host, port;
    size_t colon = s.rfind(L':');
    if (colon != std::wstring::npos) {
        host = s.substr(0, colon);
        port = s.substr(colon + 1);
        if (port.empty() || port.find_first_not_of(L"0123456789") != std::wstring::npos) return false;
        int p = _wtoi(port.c_str());
        if (p <= 0 || p > 65535) return false;
    } else {
        host = s;
    }
    if (host.empty()) return false;
    for (wchar_t ch : host) {
        if (!((ch >= L'A' && ch <= L'Z') || (ch >= L'a' && ch <= L'z') || (ch >= L'0' && ch <= L'9') ||
              ch == L'.' || ch == L'-'))
            return false;
    }
    relayOut = port.empty() ? host : host + L":" + port;
    publicOut.clear();
    tlsOut = false;
    return true;
}

bool writeDirectConfig(const std::wstring &id, const std::wstring &relay, const std::wstring &relayPublic,
                       bool tls, int localPort) {
    auto path = directConfigPath();
    if (path.empty()) return false;
    auto dir = directConfigDir();
    CreateDirectoryW(dir.c_str(), nullptr);
    // Read-modify-write so the connector's token (and any future keys) survive.
    std::string json;
    {
        std::string raw = readFileUtf8(path);
        auto doc = tv::MutJsonDoc::parseObjectOrEmpty(raw);
        auto root = doc.root();
        if (utf8(id).size() == 10) root.set("id", utf8(id));
        root.set("relay", utf8(relay));
        root.set("relayPublic", utf8(relayPublic));
        root.set("localPort", localPort);
        root.set("tls", tls);
        json = doc.dump(/*pretty=*/true);
    }
    return writeFileUtf8Atomic(path, json);
}

} // namespace

void refreshDirectIdInfo() {
    DirectIdInfo info;
    auto path = directConfigPath();
    std::string raw = path.empty() ? std::string() : readFileUtf8(path);
    const bool fileExists = !path.empty() &&
                            GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
    if (!raw.empty()) {
        if (auto doc = tv::JsonDoc::parse(raw)) {
            auto root = doc.root();
            info.id = wide(root.str("id"));
            info.relay = wide(root.str("relay"));
            info.relayPublic = wide(root.str("relayPublic"));
            info.tls = root.boolean("tls", false);
        }
    }
    std::transform(info.id.begin(), info.id.end(), info.id.begin(), ::towupper);
    const bool digitsOnly = info.id.size() == 10 &&
        info.id.find_first_not_of(L"0123456789") == std::wstring::npos;
    // IDs are 10 digits only. A legacy TIC-XXXXXX ID (or anything else) is
    // dropped and a fresh 10-digit ID is minted and persisted — the machine
    // gets a new ID on first launch of a v2.6.1+ build.
    if (!digitsOnly)
        info.id.clear();
    if (info.id.empty()) {
        info.id = generateMachineId();
        writeDirectConfig(info.id, info.relay, info.relayPublic, info.tls, 7444);
    }
    // A machine ID (legacy TIC-… or 10 digits) stored as the relay is a
    // config mix-up carried over from older versions: it can never resolve.
    // Reset it to the official relay and persist the fix.
    if (looksLikeDirectIdSpec(info.relay) || looksLikeDirectIdSpec(info.relayPublic)) {
        info.relay = kOfficialRelay;
        info.relayPublic = kOfficialRelayPublic;
        info.tls = false;
        info.fromDefaultRelay = true;
        writeDirectConfig(info.id, info.relay, info.relayPublic, info.tls,
                          info.localPort);
    }
    info.configured = !info.relay.empty() || !info.relayPublic.empty();
    if (!info.configured) {
        // Official relay, hardcoded. Applied and persisted so the connector
        // picks it up on its next start.
        info.relay = kOfficialRelay;
        info.relayPublic = kOfficialRelayPublic;
        info.tls = false;
        info.fromDefaultRelay = true;
        info.configured = true;
        if (fileExists || !info.id.empty())
            writeDirectConfig(info.id, info.relay, info.relayPublic, info.tls, 7444);
    }
    directIdInfo = std::move(info);
    directIdLoaded = true;
}

bool setDirectRelayConfig(const std::wstring &spec) {
    std::wstring relay, relayPublic;
    bool tls = false;
    if (!parseRelaySpec(spec, relay, relayPublic, tls))
        return false;
    if (!directIdLoaded)
        refreshDirectIdInfo();
    if (directIdInfo.id.empty())
        directIdInfo.id = generateMachineId();
    if (!writeDirectConfig(directIdInfo.id, relay, relayPublic, tls, directIdInfo.localPort))
        return false;
    directIdInfo.relay = relay;
    directIdInfo.relayPublic = relayPublic;
    directIdInfo.tls = tls;
    directIdInfo.fromDefaultRelay = false;
    directIdInfo.configured = true;
    return true;
}

std::wstring directViewerUrlFor(const std::wstring &remoteId) {
    if (!directIdLoaded)
        refreshDirectIdInfo();
    if (remoteId.empty())
        return {};
    std::wstring base;
    if (!directIdInfo.relayPublic.empty()) {
        base = directIdInfo.relayPublic;
        if (!base.empty() && base.back() == L'/')
            base.pop_back();
    } else if (!directIdInfo.relay.empty()) {
        // relay is "host:port" (control channel). Guess the matching public
        // viewer port: 8447 -> 8446, legacy 8444 -> 8443, 443 -> 443, otherwise same port.
        auto scheme = directIdInfo.tls ? L"https://" : L"http://";
        size_t colon = directIdInfo.relay.rfind(L':');
        std::wstring host = colon == std::wstring::npos ? directIdInfo.relay
                                                       : directIdInfo.relay.substr(0, colon);
        std::wstring port = colon == std::wstring::npos ? L""
                           : directIdInfo.relay.substr(colon + 1);
        std::wstring publicPort = L"8446";
        if (port == L"443") publicPort = L"443";
        else if (port == L"8444") publicPort = L"8443";
        else if (!port.empty() && port != L"8447") publicPort = port;
        base = scheme + host + (publicPort.empty() ? L"" : L":" + publicPort);
    }
    if (base.empty())
        return {};
    return base + L"/r/" + remoteId + L"/";
}

bool looksLikeDirectIdSpec(const std::wstring &raw) {
    // Strip whitespace, an optional URL scheme and the :port/path suffix, then
    // compare the flattened host against the machine-ID patterns: a bare
    // 10-digit run or the legacy TIC-XXXXXX form. A machine ID stored in the
    // relay field is a mix-up from older versions: the result would be a
    // browser URL like http://tic-xxxxxx:8443/ that no DNS can resolve.
    std::wstring s;
    for (wchar_t ch : raw) {
        if (ch == L' ' || ch == L'\t' || ch == L'\r' || ch == L'\n')
            continue;
        s += ch;
    }
    if (s.size() > 8 && _wcsnicmp(s.c_str(), L"https://", 8) == 0)
        s = s.substr(8);
    else if (s.size() > 7 && _wcsnicmp(s.c_str(), L"http://", 7) == 0)
        s = s.substr(7);
    size_t cut = s.find_first_of(L"/?:#");
    if (cut != std::wstring::npos)
        s = s.substr(0, cut);
    std::wstring flat;
    for (wchar_t ch : s) {
        if (ch == L'-' || ch == L'.')
            continue;
        flat += static_cast<wchar_t>(towupper(ch));
    }
    if (flat.size() == 10 && flat.find_first_not_of(L"0123456789") == std::wstring::npos)
        return true;
    if (flat.size() != 9 || flat.compare(0, 3, L"TIC") != 0)
        return false;
    return flat.find_first_not_of(kDirectIdAlphabet) == std::wstring::npos;
}

DirectRelayProbe probeDirectRelayUrl(const std::wstring &viewerUrl, std::wstring *hostOut,
                                     uint16_t *portOut) {
    // Crack the exact URL the browser is about to open so the probe checks the
    // same host:port/scheme the viewer will use.
    URL_COMPONENTSW uc{};
    uc.dwStructSize = sizeof uc;
    wchar_t hostBuf[512]{};
    uc.lpszHostName = hostBuf;
    uc.dwHostNameLength = ARRAYSIZE(hostBuf);
    if (!WinHttpCrackUrl(viewerUrl.c_str(), 0, 0, &uc) || uc.dwHostNameLength == 0)
        return DirectRelayProbe::Unreachable;
    std::wstring host(uc.lpszHostName, uc.dwHostNameLength);
    uint16_t port = static_cast<uint16_t>(uc.nPort);
    bool secure = uc.nScheme == INTERNET_SCHEME_HTTPS;
    if (hostOut) *hostOut = host;
    if (portOut) *portOut = port;

    // GET /status on the relay's public port. Any HTTP answer (200, 404, …)
    // proves the relay is alive; TLS certificate problems also mean the server
    // is reachable (the browser will warn but still load the page).
    tv::http::RequestOptions opts{};
    opts.method = L"GET";
    opts.path = L"/status";
    opts.secure = secure;
    opts.maxBytes = 64 * 1024;
    auto res = tv::http::requestDirect(host.c_str(), port, opts,
                                       /*resolveTimeoutMs=*/1500, /*connectTimeoutMs=*/2500,
                                       /*sendTimeoutMs=*/1000, /*recvTimeoutMs=*/1500);
    if (res.transportOk && res.status > 0)
        return DirectRelayProbe::Ok;
    switch (res.winHttpError) {
    case ERROR_WINHTTP_SECURE_CERT_CN_INVALID:   // 12037
    case ERROR_WINHTTP_SECURE_CERT_DATE_INVALID: // 12038
    case ERROR_WINHTTP_CLIENT_AUTH_CERT_NEEDED:  // 12044
    case ERROR_WINHTTP_SECURE_FAILURE:           // 12157
        return DirectRelayProbe::Ok;
    case ERROR_WINHTTP_NAME_NOT_RESOLVED: // 12007
        return DirectRelayProbe::DnsFailed;
    default:
        return DirectRelayProbe::Unreachable;
    }
}

} // namespace panel_ui
