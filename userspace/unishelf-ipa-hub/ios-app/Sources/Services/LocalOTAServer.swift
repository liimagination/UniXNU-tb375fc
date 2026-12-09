import Foundation
import Network

/// Lightweight on-device loopback HTTP server powered by `Network.framework` (`NWListener`).
/// Serves downloaded `.ipa` packages (with HTTP Range support) and dynamically generated
/// OTA `manifest.plist` documents on `127.0.0.1` for local installation handoff.
@MainActor
final class LocalOTAServer: ObservableObject {
    @Published private(set) var isRunning = false
    @Published private(set) var boundPort: UInt16 = 0
    @Published private(set) var lastStatusMessage: String = ""

    private var listener: NWListener?
    private let queue = DispatchQueue(label: "dev.unishelf.local-ota", qos: .userInitiated)
    private let registry = HostedRegistry()

    private final class HostedRegistry: @unchecked Sendable {
        private let lock = NSLock()
        private var entries: [String: HostedEntry] = [:]

        func set(_ entry: HostedEntry, for key: String) {
            lock.lock()
            entries[key] = entry
            lock.unlock()
        }

        func get(_ key: String) -> HostedEntry? {
            lock.lock()
            defer { lock.unlock() }
            return entries[key]
        }
    }

    struct HostedEntry: Sendable {
        let token: String
        let bundleIdentifier: String
        let appName: String
        let version: String
        let fileURL: URL
        let iconURL: String
    }

    func start(preferredPort: UInt16 = 0) {
        if isRunning { return }
        do {
            let params = NWParameters.tcp
            params.allowLocalEndpointReuse = true
            params.requiredInterfaceType = .loopback

            let nwListener: NWListener
            if preferredPort > 0, let p = NWEndpoint.Port(rawValue: preferredPort) {
                nwListener = try NWListener(using: params, on: p)
            } else {
                nwListener = try NWListener(using: params)
            }

            nwListener.stateUpdateHandler = { [weak self] newState in
                Task { @MainActor [weak self] in
                    guard let self else { return }
                    switch newState {
                    case .ready:
                        self.boundPort = nwListener.port?.rawValue ?? preferredPort
                        self.isRunning = true
                        self.lastStatusMessage = "http://127.0.0.1:\(self.boundPort)"
                    case .failed(let err):
                        self.isRunning = false
                        self.boundPort = 0
                        self.lastStatusMessage = err.localizedDescription
                    case .cancelled:
                        self.isRunning = false
                        self.boundPort = 0
                    default:
                        break
                    }
                }
            }

            nwListener.newConnectionHandler = { [weak self] connection in
                self?.handle(connection: connection)
            }

            self.listener = nwListener
            nwListener.start(queue: queue)
        } catch {
            self.isRunning = false
            self.lastStatusMessage = error.localizedDescription
        }
    }

    func stop() {
        listener?.cancel()
        listener = nil
        isRunning = false
        boundPort = 0
        lastStatusMessage = ""
    }

    /// Registers a local vault `.ipa` and returns its loopback `manifest.plist` & `.ipa` URLs.
    func register(record: LocalPackageRecord, fileURL: URL) -> (manifestURL: URL, packageURL: URL)? {
        if !isRunning {
            start()
        }
        let port = boundPort
        guard port > 0 else { return nil }

        let token = record.id.replacingOccurrences(of: "[^A-Za-z0-9._-]", with: "_", options: .regularExpression)
        let entry = HostedEntry(
            token: token,
            bundleIdentifier: record.bundleIdentifier,
            appName: record.appName,
            version: record.version,
            fileURL: fileURL,
            iconURL: record.iconURL
        )
        registry.set(entry, for: token)

        guard let manifestURL = URL(string: "http://127.0.0.1:\(port)/manifest/\(token).plist"),
              let packageURL = URL(string: "http://127.0.0.1:\(port)/ipa/\(token).ipa") else {
            return nil
        }
        return (manifestURL, packageURL)
    }

    // MARK: - Connection Handling (Background Queue)

    private nonisolated func lookupEntry(token: String) -> HostedEntry? {
        registry.get(token)
    }

    private nonisolated func handle(connection: NWConnection) {
        connection.start(queue: queue)
        connection.receive(minimumIncompleteLength: 1, maximumLength: 16 * 1024) { [weak self] data, _, _, error in
            guard let self, let data, error == nil,
                  let rawRequest = String(data: data, encoding: .utf8) else {
                connection.cancel()
                return
            }
            self.processHTTPRequest(rawRequest, on: connection)
        }
    }

    private nonisolated func processHTTPRequest(_ raw: String, on connection: NWConnection) {
        let lines = raw.components(separatedBy: "\r\n")
        guard let requestLine = lines.first else {
            sendSimple(status: "400 Bad Request", body: Data(), contentType: "text/plain", on: connection)
            return
        }
        let parts = requestLine.split(separator: " ")
        guard parts.count >= 2 else {
            sendSimple(status: "400 Bad Request", body: Data(), contentType: "text/plain", on: connection)
            return
        }
        let method = String(parts[0]).uppercased()
        let rawPath = String(parts[1]).split(separator: "?").first.map(String.init) ?? "/"
        guard method == "GET" || method == "HEAD" else {
            sendSimple(status: "405 Method Not Allowed", body: Data(), contentType: "text/plain", on: connection)
            return
        }
        let headOnly = (method == "HEAD")

        var headers: [String: String] = [:]
        for line in lines.dropFirst() where !line.isEmpty {
            if let colon = line.firstIndex(of: ":") {
                let k = line[..<colon].trimmingCharacters(in: .whitespaces).lowercased()
                let v = line[line.index(after: colon)...].trimmingCharacters(in: .whitespaces)
                headers[k] = v
            }
        }
        let hostHeader = headers["host"] ?? "127.0.0.1"

        if rawPath == "/health" {
            let json = Data("{\"status\":\"ok\",\"service\":\"UniShelf-LocalOTA\"}".utf8)
            sendSimple(status: "200 OK", body: headOnly ? Data() : json, contentType: "application/json", explicitLength: json.count, on: connection)
            return
        }

        if rawPath.hasPrefix("/manifest/"), rawPath.hasSuffix(".plist") {
            let token = String(rawPath.dropFirst("/manifest/".count).dropLast(".plist".count))
            guard let entry = lookupEntry(token: token) else {
                sendSimple(status: "404 Not Found", body: Data("Not Found".utf8), contentType: "text/plain", on: connection)
                return
            }
            let plistData = Self.makeManifestPlist(entry: entry, hostHeader: hostHeader)
            sendSimple(
                status: "200 OK",
                body: headOnly ? Data() : plistData,
                contentType: "application/xml; charset=utf-8",
                explicitLength: plistData.count,
                on: connection
            )
            return
        }

        if rawPath.hasPrefix("/ipa/"), rawPath.hasSuffix(".ipa") {
            let token = String(rawPath.dropFirst("/ipa/".count).dropLast(".ipa".count))
            guard let entry = lookupEntry(token: token),
                  FileManager.default.fileExists(atPath: entry.fileURL.path) else {
                sendSimple(status: "404 Not Found", body: Data("Not Found".utf8), contentType: "text/plain", on: connection)
                return
            }
            streamIPA(url: entry.fileURL, rangeHeader: headers["range"], headOnly: headOnly, on: connection)
            return
        }

        sendSimple(status: "404 Not Found", body: Data("Not Found".utf8), contentType: "text/plain", on: connection)
    }

    private nonisolated static func makeManifestPlist(entry: HostedEntry, hostHeader: String) -> Data {
        var assets: [[String: Any]] = [
            [
                "kind": "software-package",
                "url": "http://\(hostHeader)/ipa/\(entry.token).ipa",
            ]
        ]
        if !entry.iconURL.isEmpty {
            assets.append([
                "kind": "display-image",
                "needs-shine": false,
                "url": entry.iconURL,
            ])
        }
        let payload: [String: Any] = [
            "items": [
                [
                    "assets": assets,
                    "metadata": [
                        "bundle-identifier": entry.bundleIdentifier,
                        "bundle-version": entry.version,
                        "kind": "software",
                        "platform-identifier": "com.apple.platform.iphoneos",
                        "title": entry.appName,
                    ],
                ]
            ]
        ]
        return (try? PropertyListSerialization.data(fromPropertyList: payload, format: .xml, options: 0)) ?? Data()
    }

    private nonisolated func streamIPA(url: URL, rangeHeader: String?, headOnly: Bool, on connection: NWConnection) {
        guard let attrs = try? FileManager.default.attributesOfItem(atPath: url.path),
              let totalSize = (attrs[.size] as? NSNumber)?.int64Value,
              totalSize >= 0 else {
            sendSimple(status: "500 Internal Server Error", body: Data(), contentType: "text/plain", on: connection)
            return
        }

        var start: Int64 = 0
        var end: Int64 = max(0, totalSize - 1)
        var status = "200 OK"
        var extraHeader = ""

        if let rangeHeader, rangeHeader.hasPrefix("bytes=") {
            let spec = rangeHeader.dropFirst("bytes=".count).trimmingCharacters(in: .whitespaces)
            let parts = spec.split(separator: "-", omittingEmptySubsequences: false)
            if parts.count == 2, totalSize > 0 {
                let sStr = String(parts[0])
                let eStr = String(parts[1])
                if let s = Int64(sStr), s >= 0, s < totalSize {
                    start = s
                    if let e = Int64(eStr), e >= s {
                        end = min(e, totalSize - 1)
                    } else {
                        end = totalSize - 1
                    }
                    status = "206 Partial Content"
                    extraHeader = "Content-Range: bytes \(start)-\(end)/\(totalSize)\r\n"
                }
            }
        }

        let rangeStart = start
        let length = totalSize == 0 ? 0 : (end - rangeStart + 1)
        let headerString =
            "HTTP/1.1 \(status)\r\n" +
            "Content-Type: application/octet-stream\r\n" +
            "Accept-Ranges: bytes\r\n" +
            extraHeader +
            "Content-Length: \(length)\r\n" +
            "Connection: close\r\n\r\n"

        connection.send(content: Data(headerString.utf8), completion: .contentProcessed { [weak self] err in
            guard let self, err == nil, !headOnly, length > 0 else {
                connection.cancel()
                return
            }
            guard let handle = try? FileHandle(forReadingFrom: url) else {
                connection.cancel()
                return
            }
            do {
                try handle.seek(toOffset: UInt64(rangeStart))
            } catch {
                try? handle.close()
                connection.cancel()
                return
            }
            self.sendNextChunk(handle: handle, remaining: length, on: connection)
        })
    }

    private nonisolated func sendNextChunk(handle: FileHandle, remaining: Int64, on connection: NWConnection) {
        if remaining <= 0 {
            try? handle.close()
            connection.send(content: nil, isComplete: true, completion: .contentProcessed { _ in
                connection.cancel()
            })
            return
        }
        let toRead = Int(min(Int64(64 * 1024), remaining))
        let chunk = (try? handle.read(upToCount: toRead)) ?? Data()
        if chunk.isEmpty {
            try? handle.close()
            connection.cancel()
            return
        }
        let nextRemaining = remaining - Int64(chunk.count)
        connection.send(content: chunk, completion: .contentProcessed { [weak self] err in
            if err != nil {
                try? handle.close()
                connection.cancel()
                return
            }
            self?.sendNextChunk(handle: handle, remaining: nextRemaining, on: connection)
        })
    }

    private nonisolated func sendSimple(
        status: String,
        body: Data,
        contentType: String,
        explicitLength: Int? = nil,
        on connection: NWConnection
    ) {
        let len = explicitLength ?? body.count
        let header =
            "HTTP/1.1 \(status)\r\n" +
            "Content-Type: \(contentType)\r\n" +
            "Content-Length: \(len)\r\n" +
            "Connection: close\r\n\r\n"
        var full = Data(header.utf8)
        full.append(body)
        connection.send(content: full, isComplete: true, completion: .contentProcessed { _ in
            connection.cancel()
        })
    }
}
