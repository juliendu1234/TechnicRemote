#include "PanelState.h"
#include <windows.h>
#include <bcrypt.h>
#include <shlobj.h>
#include <algorithm>
#include <cstdint>
#include <cwctype>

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

// Same disambiguated alphabet as technic-direct/connector.mjs so IDs stay
// readable and pronounceable over the phone.
constexpr wchar_t kIdAlphabet[] = L"ACDEFGHJKLMNPQRSTUVWXYZ2345679";
static_assert((sizeof(kIdAlphabet) / sizeof(kIdAlphabet[0])) == 31, "direct id alphabet drift");

std::wstring generateMachineId() {
    std::wstring id = L"TIC-";
    for (int i = 0; i < 6; ++i) {
        unsigned char byte = 0;
        if (BCryptGenRandom(nullptr, &byte, 1, BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0)
            byte = static_cast<unsigned char>((GetTickCount64() >> (i * 3)) ^ (GetCurrentProcessId() * 31));
        id += kIdAlphabet[byte % 30];
    }
    return id;
}

bool writeDirectConfig(const std::wstring &id, const std::wstring &relay, const std::wstring &relayPublic,
                       bool tls, int localPort) {
    auto path = directConfigPath();
    if (path.empty()) return false;
    auto dir = directConfigDir();
    CreateDirectoryW(dir.c_str(), nullptr);
    std::string json = "{\n";
    json += "  \"id\": \"" + utf8(id) + "\",\n";
    json += "  \"relay\": \"" + utf8(relay) + "\",\n";
    json += "  \"relayPublic\": \"" + utf8(relayPublic) + "\",\n";
    json += "  \"localPort\": " + std::to_string(localPort) + ",\n";
    json += "  \"tls\": ";
    json += tls ? "true" : "false";
    json += "\n}\n";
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
    if (info.id.size() != 10 || info.id.compare(0, 4, L"TIC-") != 0)
        info.id.clear();
    if (info.id.empty() && !fileExists) {
        // First run on this machine: mint a stable unique ID so the panel can
        // always display it. The connector reuses it from the same file. Never
        // rewrite an existing config — the connector owns its token there.
        info.id = generateMachineId();
        writeDirectConfig(info.id, info.relay, info.relayPublic, info.tls, 7444);
    }
    info.configured = !info.relay.empty() || !info.relayPublic.empty();
    directIdInfo = std::move(info);
    directIdLoaded = true;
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
        // viewer port: 8444 -> 8443, 443 -> 443, otherwise same port.
        auto scheme = directIdInfo.tls ? L"https://" : L"http://";
        size_t colon = directIdInfo.relay.rfind(L':');
        std::wstring host = colon == std::wstring::npos ? directIdInfo.relay
                                                       : directIdInfo.relay.substr(0, colon);
        std::wstring port = colon == std::wstring::npos ? L""
                           : directIdInfo.relay.substr(colon + 1);
        std::wstring publicPort = L"8443";
        if (port == L"443") publicPort = L"443";
        else if (!port.empty() && port != L"8444") publicPort = port;
        base = scheme + host + (publicPort.empty() ? L"" : L":" + publicPort);
    }
    if (base.empty())
        return {};
    return base + L"/r/" + remoteId + L"/";
}

} // namespace panel_ui
