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
    static let defaultRelayFromBundle: String = {
        Bundle.main.object(forInfoDictionaryKey: "TechnicDirectDefaultRelay") as? String ?? ""
    }()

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
            info.id = normalizeID(obj["id"] as? String)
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
            let fallback = defaultRelayFromBundle.trimmingCharacters(in: .whitespacesAndNewlines)
            if !fallback.isEmpty, let parsed = parseRelaySpec(fallback) {
                info.relay = parsed.relay
                info.relayPublic = parsed.relayPublic
                info.tls = parsed.tls
                info.fromDefaultRelay = true
                if fileExists || !info.token.isEmpty {
                    // Persist the default so the connector picks it up too.
                    write(info)
                }
            }
        }
        return info
    }

    /// Parses a relay spec typed by the user and merges it into direct.json.
    /// Accepted: `host`, `host:8444`, `https://assistance.example.com[:8443]`.
    /// Returns a localized error message, or nil on success.
    static func saveRelay(_ rawSpec: String) -> String? {
        let spec = rawSpec.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !spec.isEmpty else { return AppLanguage.shared.t("direct.relayFieldHint") }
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
            // Heuristic: default control port 8444 pairs with public 8443.
            let publicPort = port == 443 ? 443 : (port == 8444 ? 8443 : port)
            base = publicPort > 0 ? "\(scheme)://\(host):\(publicPort)" : "\(scheme)://\(host)"
        }
        while base.hasSuffix("/") { base.removeLast() }
        return URL(string: "\(base)/r/\(remoteID)/")
    }

    /// Normalizes a typed ID (strips spaces/dashes, uppercases, accepts the
    /// TIC- prefix). Returns the 6-character body, or nil when invalid.
    static func normalizeID(_ raw: String) -> String? {
        var body = raw.uppercased().filter { $0 != " " && $0 != "-" && $0 != "\t" }
        if body.count == 9 && body.hasPrefix("TIC") { body.removeFirst(3) }
        guard body.count == 6, body.allSatisfy({ idAlphabetSet.contains($0) }) else { return nil }
        return body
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
        var id = "TIC-"
        for _ in 0..<6 {
            var byte: UInt8 = 0
            guard SecRandomCopyBytes(kSecRandomDefault, 1, &byte) == errSecSuccess else {
                byte = UInt8.random(in: 0...255)
            }
            id.append(idAlphabet[Int(byte) % idAlphabet.count])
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
            try FileManager.default.setAttributes(
                ofItemAtPath: configURL.path,
                attributes: [.posixPermissions: 0o600]
            )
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
