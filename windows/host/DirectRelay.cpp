#include "DirectRelay.h"

#include "DirectNetwork.h"
#include "Json.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <memory>
#include <cctype>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

namespace tv::directrelay {
namespace {

constexpr char kOfficialRelay[] = "assistance.technic-informatique.fr:8447";
constexpr uint16_t kDefaultControlPort = 8447;
constexpr uint16_t kDefaultLocalPort = 7444; // DirectConfig::kDefaultPort
constexpr unsigned kConnectTimeoutMs = 6000;
constexpr unsigned kFirstByteTimeoutMs = 15000;

std::atomic_bool gStop{false};
std::thread gThread;

// Diagnostics land in %ALLUSERSPROFILE%\\TechnicRemote\\relay.log so client
// machines can be checked without DebugView (the host child runs without a
// console and, under the service, with no visible desktop of its own).
void logf(const char* fmt, ...) {
    char buf[512]{};
    va_list args;
    va_start(args, fmt);
    (void)std::vsnprintf(buf, sizeof buf, fmt, args);
    va_end(args);
    OutputDebugStringA("[direct-relay] ");
    OutputDebugStringA(buf);
    OutputDebugStringA("\n");

    char allUsers[MAX_PATH]{};
    const DWORD n = GetEnvironmentVariableA("ALLUSERSPROFILE", allUsers, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return;
    const std::string dir = std::string(allUsers) + "\\TechnicRemote";
    const std::string path = dir + "\\relay.log";
    CreateDirectoryA(dir.c_str(), nullptr);
    // Keep the log bounded: restart it once it grows past ~128 KiB.
    WIN32_FIND_DATAA fd{};
    HANDLE find = FindFirstFileA(path.c_str(), &fd);
    if (find != INVALID_HANDLE_VALUE) {
        FindClose(find);
        const ULONGLONG size =
            (static_cast<ULONGLONG>(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
        if (size > 128 * 1024) DeleteFileA(path.c_str());
    }
    HANDLE file = CreateFileA(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ, nullptr,
                              OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return;
    SYSTEMTIME st{};
    GetLocalTime(&st);
    char stamped[600]{};
    std::snprintf(stamped, sizeof stamped, "%04u-%02u-%02u %02u:%02u:%02u %s\n",
                  st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, buf);
    DWORD written = 0;
    WriteFile(file, stamped, static_cast<DWORD>(std::strlen(stamped)), &written, nullptr);
    CloseHandle(file);
}

// ------------------------------------------------------------------ config

struct RelayConfig {
    std::string id;
    std::string token;
    std::string relayHost;
    uint16_t relayPort = kDefaultControlPort;
    uint16_t localPort = kDefaultLocalPort;
    bool valid = false;
};

// direct.json lives in the user's profile, but the host child is spawned by
// the Windows service under LocalSystem (only the session id matches the
// user), where USERPROFILE is systemprofile and the file does not exist.
// USERPROFILE is tried first, then every local profile is scanned.
std::vector<std::string> configCandidates() {
    std::vector<std::string> out;
    char home[MAX_PATH]{};
    const DWORD n = GetEnvironmentVariableA("USERPROFILE", home, MAX_PATH);
    if (n != 0 && n < MAX_PATH)
        out.push_back(std::string(home) + "\\.technic-remote\\direct.json");
    WIN32_FIND_DATAA fd{};
    HANDLE find = FindFirstFileA("C:\\Users\\*", &fd);
    if (find != INVALID_HANDLE_VALUE) {
        do {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
            if (fd.cFileName[0] == '.') continue;
            out.push_back(std::string("C:\\Users\\") + fd.cFileName +
                          "\\.technic-remote\\direct.json");
        } while (FindNextFileA(find, &fd));
        FindClose(find);
    }
    return out;
}

// A machine ID stored as the relay host is a config mix-up carried over from
// older versions: it can never resolve. Flatten the host and compare.
bool looksLikeIdHost(std::string host) {
    std::string flat;
    for (char c : host) {
        if (c == '.' || c == '-') continue;
        flat += static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    }
    if (flat.size() == 10 &&
        flat.find_first_not_of("0123456789") == std::string::npos) return true;
    return flat.size() == 9 && flat.compare(0, 3, "TIC") == 0 &&
           flat.find_first_not_of("0123456789ABCDEFGHJKLMNPQRSTUVWXYZ") == std::string::npos;
}

// Logs the config verdict whenever it changes (no 5 s spam): relay.log then
// explains on its own why a connector stays idle.
void reportConfigState(const RelayConfig& cfg, const std::string& path) {
    static std::string lastDiag;
    std::string diag = cfg.valid ? "ok" : "incomplete";
    diag += " path=";
    diag += path.empty() ? std::string("(aucune)") : path;
    diag += " id=";
    diag += cfg.id.empty() ? std::string("(absent)") : cfg.id;
    diag += " token=";
    diag += cfg.token.empty() ? "absent" : "present";
    diag += " relay=";
    diag += cfg.relayHost + ":" + std::to_string(cfg.relayPort);
    if (diag != lastDiag) {
        logf("config: %s", diag.c_str());
        lastDiag = std::move(diag);
    }
}

RelayConfig loadConfig() {
    RelayConfig out;
    std::unique_ptr<JsonDoc> doc;
    std::string loadedPath, loadedRaw;
    for (const auto& path : configCandidates()) {
        std::ifstream file(path, std::ios::binary);
        if (!file) continue;
        const std::string raw{std::istreambuf_iterator<char>(file),
                              std::istreambuf_iterator<char>()};
        auto parsed = JsonDoc::parse(raw);
        if (!parsed) continue;
        doc = std::make_unique<JsonDoc>(std::move(parsed));
        loadedPath = path;
        loadedRaw = raw;
        break;
    }
    if (!doc) {
        reportConfigState(out, {});
        return out;
    }
    auto root = doc->root();

    out.id = root.str("id");
    out.token = root.str("token");
    std::string relay = root.str("relay");
    if (relay.empty()) relay = kOfficialRelay;
    // Strip an optional scheme and path, then split host:port.
    {
        const char* schemes[] = {"https://", "http://"};
        for (const char* scheme : schemes) {
            const size_t len = std::strlen(scheme);
            if (relay.size() > len &&
                _strnicmp(relay.c_str(), scheme, len) == 0) {
                relay = relay.substr(len);
                break;
            }
        }
        if (auto slash = relay.find_first_of("/?#"); slash != std::string::npos)
            relay = relay.substr(0, slash);
        if (auto colon = relay.rfind(':'); colon != std::string::npos) {
            out.relayHost = relay.substr(0, colon);
            const unsigned long parsed = std::strtoul(relay.c_str() + colon + 1, nullptr, 10);
            if (parsed > 0 && parsed <= 65535) out.relayPort = static_cast<uint16_t>(parsed);
        } else {
            out.relayHost = relay;
        }
    }
    const int localPort = root.i32("localPort", int(kDefaultLocalPort));
    if (localPort > 0 && localPort <= 65535) out.localPort = static_cast<uint16_t>(localPort);

    if (looksLikeIdHost(out.relayHost)) {
        logf("relay host looks like a machine id, using official relay");
        out.relayHost = kOfficialRelay;
        out.relayPort = kDefaultControlPort;
    }
    // The panel writes id/relay but never a token: the connector owns it
    // (same contract as connector.mjs). Generate and persist on first run —
    // the relay uses open registration, the token is stored for future use.
    if (out.token.empty()) {
        out.token = generateDirectToken();
        if (!out.token.empty()) {
            auto mut = MutJsonDoc::parseObjectOrEmpty(loadedRaw);
            mut.root().set("token", out.token);
            std::ofstream persist(loadedPath, std::ios::binary | std::ios::trunc);
            if (persist) {
                persist << mut.dump(/*pretty=*/true);
                logf("token genere et persiste dans %s", loadedPath.c_str());
            } else {
                logf("token genere, ecriture impossible dans %s", loadedPath.c_str());
            }
        }
    }
    const bool idOk = out.id.size() == 10 &&
                      out.id.find_first_not_of("0123456789") == std::string::npos;
    out.valid = idOk && !out.token.empty() && !out.relayHost.empty();
    reportConfigState(out, loadedPath);
    return out;
}

// ----------------------------------------------------------------- sockets

// Non-blocking connect with a timeout; returns INVALID_SOCKET on failure.
SOCKET connectTimeout(const std::string& host, uint16_t port, unsigned timeoutMs) {
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* list = nullptr;
    if (getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &list) != 0)
        return INVALID_SOCKET;

    SOCKET sock = INVALID_SOCKET;
    for (addrinfo* it = list; it; it = it->ai_next) {
        sock = socket(it->ai_family, it->ai_socktype, it->ai_protocol);
        if (sock == INVALID_SOCKET) continue;
        u_long nonBlocking = 1;
        ioctlsocket(sock, FIONBIO, &nonBlocking);
        const int rc = connect(sock, it->ai_addr, static_cast<int>(it->ai_addrlen));
        if (rc == 0 || WSAGetLastError() == WSAEWOULDBLOCK) {
            fd_set writeSet, errSet;
            FD_ZERO(&writeSet);
            FD_ZERO(&errSet);
            FD_SET(sock, &writeSet);
            FD_SET(sock, &errSet);
            timeval tv{static_cast<long>(timeoutMs / 1000),
                       static_cast<long>((timeoutMs % 1000) * 1000)};
            if (select(0, nullptr, &writeSet, &errSet, &tv) > 0) {
                int soErr = 0;
                int len = sizeof soErr;
                getsockopt(sock, SOL_SOCKET, SO_ERROR,
                           reinterpret_cast<char*>(&soErr), &len);
                if (soErr == 0) {
                    nonBlocking = 0;
                    ioctlsocket(sock, FIONBIO, &nonBlocking);
                    break; // connected
                }
            }
        }
        closesocket(sock);
        sock = INVALID_SOCKET;
    }
    freeaddrinfo(list);
    return sock;
}

bool sendAll(SOCKET sock, const char* data, size_t len) {
    while (len > 0) {
        const int sent = send(sock, data, static_cast<int>(len), 0);
        if (sent == SOCKET_ERROR) return false;
        data += sent;
        len -= static_cast<size_t>(sent);
    }
    return true;
}

// Grows a line buffer from a socket, splitting complete "\n" lines.
class LineReader {
public:
    // Returns false on error/close. `line` is set when a full line is ready.
    bool poll(SOCKET sock, timeval tv, bool* closed, std::string* line) {
        fd_set readSet, errSet;
        FD_ZERO(&readSet);
        FD_ZERO(&errSet);
        FD_SET(sock, &readSet);
        FD_SET(sock, &errSet);
        const int ready = select(0, &readSet, nullptr, &errSet, &tv);
        if (ready <= 0) return !FD_ISSET(sock, &errSet);
        char chunk[4096];
        const int n = recv(sock, chunk, sizeof chunk, 0);
        if (n <= 0) {
            *closed = true;
            return false;
        }
        buf_.append(chunk, static_cast<size_t>(n));
        for (;;) {
            const auto nl = buf_.find('\n');
            if (nl == std::string::npos) return true;
            std::string out = buf_.substr(0, nl);
            buf_.erase(0, nl + 1);
            while (!out.empty() && (out.back() == '\r' || out.back() == ' '))
                out.pop_back();
            *line = std::move(out);
            return true;
        }
    }

private:
    std::string buf_;
};

// Sleeps in 1 s slices so `stop()` interrupts promptly.
void stoppableSleep(int ms) {
    while (ms > 0 && !gStop) {
        const int slice = std::min(ms, 1000);
        std::this_thread::sleep_for(std::chrono::milliseconds(slice));
        ms -= slice;
    }
}

// ------------------------------------------------------- data tunnel pump

void pump(SOCKET a, SOCKET b) {
    for (;;) {
        if (gStop) return;
        fd_set readSet, errSet;
        FD_ZERO(&readSet);
        FD_ZERO(&errSet);
        FD_SET(a, &readSet);
        FD_SET(b, &readSet);
        FD_SET(a, &errSet);
        FD_SET(b, &errSet);
        timeval tv{1, 0};
        const int ready = select(0, &readSet, nullptr, &errSet, &tv);
        if (ready <= 0) {
            if (FD_ISSET(a, &errSet) || FD_ISSET(b, &errSet)) return;
            continue;
        }
        SOCKET from = INVALID_SOCKET;
        if (FD_ISSET(a, &readSet)) from = a;
        else if (FD_ISSET(b, &readSet)) from = b;
        else return; // error set
        char chunk[16384];
        const int n = recv(from, chunk, sizeof chunk, 0);
        if (n <= 0) return;
        if (!sendAll(from == a ? b : a, chunk, static_cast<size_t>(n))) return;
    }
}

void dataTunnel(std::string connId, RelayConfig cfg, uint16_t localPort) {
    SOCKET relay = connectTimeout(cfg.relayHost, cfg.relayPort, kConnectTimeoutMs);
    if (relay == INVALID_SOCKET) return;
    std::string hello = "DATA " + connId + " " + cfg.id + "\n";
    if (!sendAll(relay, hello.data(), hello.size())) {
        closesocket(relay);
        return;
    }
    // The relay sends nothing before the pairing completes: the first bytes
    // received are already the viewer's HTTP request.
    std::string first;
    for (;;) {
            fd_set readSet;
            FD_ZERO(&readSet);
            FD_SET(relay, &readSet);
            timeval tv{kFirstByteTimeoutMs / 1000, 0};
            const int ready = select(0, &readSet, nullptr, nullptr, &tv);
            if (ready <= 0 || gStop) {
                closesocket(relay);
                return;
            }
            char chunk[16384];
            const int n = recv(relay, chunk, sizeof chunk, 0);
            if (n <= 0) {
                closesocket(relay);
                return;
            }
            first.assign(chunk, static_cast<size_t>(n));
            break;
        }
    SOCKET local = connectTimeout("127.0.0.1", localPort, 3000);
    if (local == INVALID_SOCKET) {
        logf("tunnel %s: local server not reachable on 127.0.0.1:%u", connId.c_str(),
             static_cast<unsigned>(localPort));
        closesocket(relay);
        return;
    }
    if (!sendAll(local, first.data(), first.size())) {
        closesocket(local);
        closesocket(relay);
        return;
    }
    logf("tunnel %s: viewer bridged to 127.0.0.1:%u", connId.c_str(),
         static_cast<unsigned>(localPort));
    pump(local, relay);
    closesocket(local);
    closesocket(relay);
}

// ------------------------------------------------------------ control loop

void controlLoop(std::function<uint16_t()> localPortFn) {
    int backoffMs = 2000;
    while (!gStop) {
        const RelayConfig cfg = loadConfig();
        if (!cfg.valid) {
            // No id/token yet (first launch waits for the panel to write the
            // config) — retry quietly.
            stoppableSleep(5000);
            continue;
        }
        SOCKET control = connectTimeout(cfg.relayHost, cfg.relayPort, kConnectTimeoutMs);
        if (control == INVALID_SOCKET) {
            logf("relay unreachable: %s:%u (retry in %d ms)", cfg.relayHost.c_str(),
                 static_cast<unsigned>(cfg.relayPort), backoffMs);
            stoppableSleep(backoffMs);
            backoffMs = std::min(backoffMs * 2, 60000);
            continue;
        }
        backoffMs = 2000;
        std::string reg = "REG " + cfg.id + " " + cfg.token + "\n";
        if (!sendAll(control, reg.data(), reg.size())) {
            closesocket(control);
            stoppableSleep(backoffMs);
            continue;
        }
        logf("registered with relay %s:%u as %s", cfg.relayHost.c_str(),
             static_cast<unsigned>(cfg.relayPort), cfg.id.c_str());

        LineReader reader;
        bool reconnect = false;
        while (!gStop && !reconnect) {
            bool closed = false;
            std::string line;
            timeval tv{1, 0};
            if (!reader.poll(control, tv, &closed, &line)) {
                if (closed) logf("relay connection closed");
                reconnect = true;
                break;
            }
            if (line.empty()) continue;
            if (line.compare(0, 2, "OK") == 0) {
                // (re)registered; backoff already reset
            } else if (line == "PING") {
                sendAll(control, "PONG\n", 5);
            } else if (line.compare(0, 4, "OPEN") == 0) {
                std::string connId = line.size() > 5 ? line.substr(5) : std::string();
                if (!connId.empty()) {
                    uint16_t port = localPortFn ? localPortFn() : cfg.localPort;
                    if (port == 0) port = cfg.localPort;
                    std::thread(dataTunnel, std::move(connId), cfg, port).detach();
                }
            } else if (line.compare(0, 3, "ERR") == 0) {
                logf("relay refused: %s", line.c_str());
                reconnect = true;
            }
        }
        closesocket(control);
        if (gStop) break;
        stoppableSleep(reconnect ? backoffMs : 2000);
    }
}

} // namespace

void start(std::function<uint16_t()> localPort) {
    gStop = false;
    if (gThread.joinable()) gThread.join();
    gThread = std::thread(controlLoop, std::move(localPort));
}

void stop() {
    gStop = true;
    if (gThread.joinable()) gThread.join();
}

} // namespace tv::directrelay
