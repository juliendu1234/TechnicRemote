import Foundation
import Security

/// Technic Direct — unique machine ID (TIC-XXXXXX) + relay configuration.
///
/// Shared with `technic-direct/connector.mjs` through
/// `~/.technic-remote/direct.json`: the app displays the machine ID and, when
/// the user connects to a remote ID, builds the viewer URL of the relay.
/// The connector reads the same file (ID, token, relay) so both stay in sync.
@MainActor
enum DirectIDConfig {
    struct Info: Equatable {
        var id: String = ""
        var relay: String = ""
        var relayPublic: String = ""
        var tls: Bool = false
        var token: String = ""
        var localPort: Int = 7444
        var fromDefaultRelay: Bool = false

        var configured: Bool { !relay.isEmpty || !relayPublic.isEmpty }
    }

    static let idAlphabet = Array("ACDEFGHJKLMNPQRSTUVWXYZ2345679")
    static let idAlphabetSet = Set("ACDEFGHJKLMNPQRSTUVWXYZ2345679")
    // Official Technic Direct relay, hardcoded — no relay field in the UI.
    // Control channel on :8447, public viewer on :8446.
    static let officialRelay = "assistance.technic-informatique.fr:8447"
    static let officialRelayPublic = "http://assistance.technic-informatique.fr:8446"

    static var configURL: URL {
        FileManager.default.homeDirectoryForCurrentUser
            .appendingPathComponent(".technic-remote", isDirectory: true)
            .appendingPathComponent("direct.json")
    }

    // MARK: - Load / save

    static func load() -> Info {
        var info = Info()
        let url = configURL
        let fileExists = (try? FileManager.default.attributesOfItem(atPath: url.path)) != nil
        if let data = try? Data(contentsOf: url),
           let obj = (try? JSONSerialization.jsonObject(with: data)) as? [String: Any] {
            info.id = normalizeID(obj["id"] as? String ?? "") ?? ""
            info.relay = (obj["relay"] as? String ?? "").trimmingCharacters(in: .whitespacesAndNewlines)
            info.relayPublic = (obj["relayPublic"] as? String ?? "").trimmingCharacters(in: .whitespacesAndNewlines)
            info.tls = obj["tls"] as? Bool ?? false
            info.token = obj["token"] as? String ?? ""
            info.localPort = obj["localPort"] as? Int ?? 7444
        }

        if info.id.isEmpty && !fileExists {
            // First launch: mint a stable unique ID so the app can always
            // display it. Never rewrite an existing config — the connector
            // owns its token there.
            info.id = generateID()
            write(info)
        }

        if !info.configured {
            // Official relay, hardcoded. Persist it so the connector picks it
            // up too.
            info.relay = officialRelay
            info.relayPublic = officialRelayPublic
            info.tls = false
            info.fromDefaultRelay = true
            if fileExists || !info.token.isEmpty {
                write(info)
            }
        }
        return info
    }

    /// Saves the relay spec typed in the Direct card and merges it into direct.json.
    /// Accepted: `host`, `host:8444`, `https://assistance.example.com[:8443]`.
    /// Returns a localized error message, or nil on success.
    static func saveRelay(_ rawSpec: String) -> String? {
        let spec = rawSpec.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !spec.isEmpty else { return AppLanguage.shared.t("direct.relayFieldHint") }
        // A machine ID (TIC-XXXXXX) typed into the relay field would produce a
        // viewer URL on a host no DNS can resolve — catch it immediately.
        guard !looksLikeID(spec) else { return AppLanguage.shared.t("direct.relayLooksLikeId") }
        guard let parsed = parseRelaySpec(spec) else {
            return AppLanguage.shared.t("direct.relayFieldHint")
        }
        var info = load()
        info.relay = parsed.relay
        info.relayPublic = parsed.relayPublic
        info.tls = parsed.tls
        info.fromDefaultRelay = false
        if info.id.isEmpty { info.id = generateID() }
        guard write(info) else {
            return "Cannot write \(configURL.path)"
        }
        return nil
    }

    // MARK: - Viewer URL

    /// Builds the relay viewer URL for a remote ID (`<base>/r/<ID>/`).
    static func viewerURL(for remoteID: String, info: Info) -> URL? {
        guard normalizeID(remoteID) != nil, info.configured else { return nil }
        var base = info.relayPublic
        if base.isEmpty {
            let (host, port) = splitRelay(info.relay)
            guard !host.isEmpty else { return nil }
            let scheme = info.tls ? "https" : "http"
            // Heuristic: control port 8447 pairs with public 8446 (legacy
            // upstream pair 8444 -> 8443 kept for old configs).
            let publicPort = port == 443 ? 443 : (port == 8447 ? 8446 : (port == 8444 ? 8443 : port))
            base = publicPort > 0 ? "\(scheme)://\(host):\(publicPort)" : "\(scheme)://\(host)"
        }
        while base.hasSuffix("/") { base.removeLast() }
        return URL(string: "\(base)/r/\(remoteID)/")
    }

    /// Normalizes a typed ID (strips spaces/dashes, uppercases, accepts the
    /// legacy TIC- prefix). Returns the full canonical ID — a run of 10
    /// digits, or the legacy `TIC-XXXXXX` form — or nil when invalid.
    static func normalizeID(_ raw: String) -> String? {
        var body = raw.uppercased().filter { $0 != " " && $0 != "-" && $0 != "\t" }
        if body.count == 9 && body.hasPrefix("TIC") { body = "TIC-" + body.dropFirst(3) }
        if body.count == 10, body.allSatisfy({ $0.isNumber }) { return body }
        if body.count == 10, body.hasPrefix("TIC-"),
           body.dropFirst(4).allSatisfy({ idAlphabetSet.contains($0) }) { return body }
        return nil
    }

    /// True when the typed relay spec is actually a machine ID (TIC-XXXXXX)
    /// rather than a relay address — a common mix-up between the two fields.
    nonisolated static func looksLikeID(_ raw: String) -> Bool {
        var s = raw
        if let range = s.range(of: "https://", options: .caseInsensitive) {
            s.removeSubrange(s.startIndex..<range.upperBound)
        } else if let range = s.range(of: "http://", options: .caseInsensitive) {
            s.removeSubrange(s.startIndex..<range.upperBound)
        }
        if let cut = s.firstIndex(where: { "/?:#:".contains($0) }) {
            s = String(s[..<cut])
        }
        let flat = s.uppercased().filter { $0 != "-" && $0 != "." && !$0.isWhitespace }
        guard flat.count == 9, flat.hasPrefix("TIC") else { return false }
        let alphabet = Set("ACDEFGHJKLMNPQRSTUVWXYZ2345679")
        return flat.dropFirst(3).allSatisfy { alphabet.contains($0) }
    }

    // MARK: - Relay probe

    enum RelayProbe {
        case ok
        case dnsFailed
        case unreachable
    }

    /// Reachability check of the relay's public endpoint (the exact URL the
    /// browser is about to open), so a dead relay surfaces as a clear hint
    /// instead of a browser "server not found" page. Pure POSIX sockets so it
    /// can run off the main thread without any AppKit dependency.
    nonisolated static func probeRelay(viewerURL url: URL, timeoutMs: Int32 = 2500) -> RelayProbe {
        guard let host = url.host, !host.isEmpty else { return .unreachable }
        let service = String(url.port ?? (url.scheme?.lowercased() == "https" ? 443 : 80))
        var hints = addrinfo()
        hints.ai_family = AF_UNSPEC
        hints.ai_socktype = SOCK_STREAM
        var info: UnsafeMutablePointer<addrinfo>?
        guard getaddrinfo(host, service, &hints, &info) == 0, let first = info else {
            return .dnsFailed
        }
        defer { freeaddrinfo(info) }

        var connected: Int32 = -1
        var current: UnsafeMutablePointer<addrinfo>? = first
        while let p = current, connected < 0 {
            let fd = socket(p.pointee.ai_family, p.pointee.ai_socktype, p.pointee.ai_protocol)
            if fd >= 0 {
                let flags = fcntl(fd, F_GETFL, 0)
                _ = fcntl(fd, F_SETFL, flags | O_NONBLOCK)
                if connect(fd, p.pointee.ai_addr, p.pointee.ai_addrlen) == 0 {
                    connected = fd
                    break
                }
                if errno == EINPROGRESS {
                    var pfd = pollfd(fd: fd, events: Int16(POLLOUT), revents: 0)
                    if poll(&pfd, 1, timeoutMs) > 0 {
                        var soError: Int32 = 0
                        var length = socklen_t(MemoryLayout<Int32>.size)
                        if getsockopt(fd, SOL_SOCKET, SO_ERROR, &soError, &length) == 0, soError == 0 {
                            connected = fd
                            break
                        }
                    }
                }
                if connected < 0 {
                    close(fd)
                }
            }
            current = p.pointee.ai_next
        }
        if connected >= 0 {
            close(connected)
            return .ok
        }
        return .unreachable
    }

    // MARK: - Internals

    struct ParsedRelaySpec {
        var relay: String
        var relayPublic: String
        var tls: Bool
    }

    static func parseRelaySpec(_ spec: String) -> ParsedRelaySpec? {
        let trimmed = spec.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !trimmed.isEmpty, !trimmed.contains(" "), trimmed.count <= 253 + 8 else { return nil }

        if trimmed.lowercased().hasPrefix("https://") || trimmed.lowercased().hasPrefix("http://") {
            guard let url = URL(string: trimmed), let host = url.host, !host.isEmpty else { return nil }
            let tls = trimmed.lowercased().hasPrefix("https://")
            let typedPort = url.port ?? 0
            let controlPort = typedPort == 8443 ? 8444 : (typedPort == 0 ? 8444 : typedPort)
            return ParsedRelaySpec(
                relay: "\(host):\(controlPort)",
                relayPublic: trimmed.hasSuffix("/") ? String(trimmed.dropLast()) : trimmed,
                tls: tls
            )
        }

        // Plain host[:port]
        let parts = trimmed.split(separator: ":", maxSplits: 1, omittingEmptySubsequences: false)
        let host = String(parts[0])
        guard !host.isEmpty,
              host.allSatisfy({ $0.isLetter || $0.isNumber || $0 == "." || $0 == "-" }) else { return nil }
        if parts.count == 2 {
            guard let port = Int(parts[1]), port > 0 && port <= 65535 else { return nil }
            return ParsedRelaySpec(relay: "\(host):\(port)", relayPublic: "", tls: false)
        }
        return ParsedRelaySpec(relay: host, relayPublic: "", tls: false)
    }

    static func splitRelay(_ relay: String) -> (host: String, port: Int) {
        let parts = relay.split(separator: ":", maxSplits: 1)
        let host = parts.first.map(String.init) ?? ""
        let port = parts.count > 1 ? Int(parts[1]) ?? 0 : 0
        return (host, port)
    }

    static func generateID() -> String {
        var id = ""
        for _ in 0..<10 {
            var byte: UInt8 = 0
            if SecRandomCopyBytes(kSecRandomDefault, 1, &byte) != errSecSuccess {
                byte = UInt8.random(in: 0...255)
            }
            id.append(String(Int(byte) % 10))
        }
        return id
    }

    @discardableResult
    static func write(_ info: Info) -> Bool {
        var obj: [String: Any] = [:]
        if let data = try? Data(contentsOf: configURL),
           let existing = (try? JSONSerialization.jsonObject(with: data)) as? [String: Any] {
            obj = existing
        }
        obj["id"] = info.id
        obj["relay"] = info.relay
        obj["relayPublic"] = info.relayPublic
        obj["tls"] = info.tls
        obj["localPort"] = info.localPort
        if !info.token.isEmpty || obj["token"] == nil {
            obj["token"] = info.token.isEmpty ? newToken() : info.token
        }
        guard JSONSerialization.isValidJSONObject(obj),
              let data = try? JSONSerialization.data(withJSONObject: obj, options: [.prettyPrinted, .sortedKeys])
        else { return false }
        do {
            try FileManager.default.createDirectory(
                at: configURL.deletingLastPathComponent(),
                withIntermediateDirectories: true
            )
            try data.write(to: configURL, options: .atomic)
            try FileManager.default.setAttributes([.posixPermissions: 0o600], ofItemAtPath: configURL.path)
            return true
        } catch {
            return false
        }
    }

    static func newToken() -> String {
        var bytes = [UInt8](repeating: 0, count: 24)
        _ = SecRandomCopyBytes(kSecRandomDefault, bytes.count, &bytes)
        return bytes.map { String(format: "%02x", $0) }.joined()
    }
}
