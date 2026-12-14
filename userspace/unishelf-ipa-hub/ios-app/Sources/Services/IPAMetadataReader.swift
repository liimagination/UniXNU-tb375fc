import Foundation
import zlib

/// Metadata extracted directly from an `.ipa` archive's `Payload/*.app/Info.plist`
/// without external unzip dependencies.
struct IPAMetadata: Sendable, Hashable {
    var bundleIdentifier: String
    var displayName: String
    var version: String
    var build: String
    var minimumOSVersion: String?
    var appBundleName: String
    var iconPathInArchive: String?
}

struct IPAMetadataReadResult: Sendable {
    var metadata: IPAMetadata
    var iconData: Data?
}

enum IPAMetadataError: LocalizedError, Sendable {
    case unreadableFile(String)
    case invalidZipArchive
    case missingInfoPlist
    case unsupportedCompressionMethod(UInt16)
    case inflateFailed(Int32)
    case invalidInfoPlist
    case missingBundleIdentifier

    var errorDescription: String? {
        switch self {
        case .unreadableFile(let msg):
            return "无法读取 .ipa 文件：\(msg)"
        case .invalidZipArchive:
            return "不是有效的 .ipa（ZIP）压缩包。"
        case .missingInfoPlist:
            return "压缩包内未找到 Payload/*.app/Info.plist。"
        case .unsupportedCompressionMethod(let method):
            return "不支持的 ZIP 压缩方式（method=\(method)）。"
        case .inflateFailed(let code):
            return "解压 Info.plist 失败（zlib error \(code)）。"
        case .invalidInfoPlist:
            return "无法解析应用 Info.plist 属性列表。"
        case .missingBundleIdentifier:
            return "Info.plist 缺少 CFBundleIdentifier。"
        }
    }
}

/// Pure-Swift + `zlib` ZIP Central Directory inspector for `.ipa` archives.
/// Streams only EOCD + Central Directory + `Info.plist` (and optional icon) via `FileHandle`,
/// so multi-gigabyte `.ipa` packages can be inspected with minimal memory.
enum IPAMetadataReader {
    private struct ZipEntry {
        let name: String
        let compressionMethod: UInt16
        let compressedSize: UInt64
        let uncompressedSize: UInt64
        let localHeaderOffset: UInt64
    }

    static func readMetadata(from ipaURL: URL) throws -> IPAMetadata {
        try readMetadataAndIcon(from: ipaURL, extractIcon: false).metadata
    }

    static func readMetadataAndIcon(from ipaURL: URL, extractIcon: Bool = true) throws -> IPAMetadataReadResult {
        let handle: FileHandle
        do {
            handle = try FileHandle(forReadingFrom: ipaURL)
        } catch {
            throw IPAMetadataError.unreadableFile(error.localizedDescription)
        }
        defer { try? handle.close() }

        let fileSize = try handle.seekToEnd()
        guard fileSize >= 22 else {
            throw IPAMetadataError.invalidZipArchive
        }

        // Verify local file header magic PK\x03\x04
        try handle.seek(toOffset: 0)
        guard let magic = try handle.read(upToCount: 4),
              magic.count == 4,
              magic[0] == 0x50, magic[1] == 0x4B, magic[2] == 0x03, magic[3] == 0x04 else {
            throw IPAMetadataError.invalidZipArchive
        }

        let (cdOffset, cdSize) = try locateCentralDirectory(handle: handle, fileSize: fileSize)
        guard cdOffset < fileSize,
              cdSize > 0,
              cdSize <= fileSize - cdOffset,
              cdSize <= 64 * 1024 * 1024 else {
            throw IPAMetadataError.invalidZipArchive
        }

        try handle.seek(toOffset: cdOffset)
        guard let cdData = try handle.read(upToCount: Int(cdSize)),
              UInt64(cdData.count) == cdSize else {
            throw IPAMetadataError.invalidZipArchive
        }

        let entries = parseCentralDirectory(cdData)
        guard let infoEntry = entries.first(where: { isTopLevelAppInfoPlist($0.name) }) else {
            throw IPAMetadataError.missingInfoPlist
        }

        let plistData = try extractEntry(infoEntry, handle: handle, fileSize: fileSize, maxBytes: 16 * 1024 * 1024)
        let parsedAny: Any
        do {
            parsedAny = try PropertyListSerialization.propertyList(from: plistData, options: [], format: nil)
        } catch {
            throw IPAMetadataError.invalidInfoPlist
        }
        guard let dict = parsedAny as? [String: Any] else {
            throw IPAMetadataError.invalidInfoPlist
        }

        guard let bundleID = (dict["CFBundleIdentifier"] as? String)?
            .trimmingCharacters(in: .whitespacesAndNewlines),
              !bundleID.isEmpty else {
            throw IPAMetadataError.missingBundleIdentifier
        }

        let appPrefix = String(infoEntry.name.dropLast("Info.plist".count)) // "Payload/Foo.app/"
        let appBundleName = String(appPrefix.dropFirst("Payload/".count).dropLast(1)) // "Foo.app"
        let bundleStem = appBundleName.hasSuffix(".app")
            ? String(appBundleName.dropLast(4))
            : appBundleName

        let displayName = [
            dict["CFBundleDisplayName"] as? String,
            dict["CFBundleName"] as? String,
            bundleStem
        ]
            .compactMap { $0?.trimmingCharacters(in: .whitespacesAndNewlines) }
            .first(where: { !$0.isEmpty }) ?? bundleID

        let shortVersion = (dict["CFBundleShortVersionString"] as? String)?
            .trimmingCharacters(in: .whitespacesAndNewlines)
        let buildVersion = (dict["CFBundleVersion"] as? String)?
            .trimmingCharacters(in: .whitespacesAndNewlines)
        let version = (shortVersion?.isEmpty == false ? shortVersion : nil)
            ?? (buildVersion?.isEmpty == false ? buildVersion : nil)
            ?? "1.0"
        let build = (buildVersion?.isEmpty == false ? buildVersion : nil) ?? version
        let minOS = (dict["MinimumOSVersion"] as? String)?
            .trimmingCharacters(in: .whitespacesAndNewlines)

        let iconEntry = selectBestIconEntry(entries: entries, appPrefix: appPrefix, plist: dict)
        var iconData: Data? = nil
        if extractIcon, let iconEntry, iconEntry.uncompressedSize <= 4 * 1024 * 1024 {
            iconData = try? extractEntry(iconEntry, handle: handle, fileSize: fileSize, maxBytes: 4 * 1024 * 1024)
        }

        let metadata = IPAMetadata(
            bundleIdentifier: bundleID,
            displayName: displayName,
            version: version,
            build: build,
            minimumOSVersion: (minOS?.isEmpty == false ? minOS : nil),
            appBundleName: appBundleName,
            iconPathInArchive: iconEntry?.name
        )
        return IPAMetadataReadResult(metadata: metadata, iconData: iconData)
    }

    // MARK: - ZIP EOCD & Central Directory

    private static func locateCentralDirectory(handle: FileHandle, fileSize: UInt64) throws -> (offset: UInt64, size: UInt64) {
        let tailLen = Int(min(fileSize, 65_557))
        let tailOffset = fileSize - UInt64(tailLen)
        try handle.seek(toOffset: tailOffset)
        guard let tail = try handle.read(upToCount: tailLen), tail.count == tailLen else {
            throw IPAMetadataError.invalidZipArchive
        }

        var eocdIndex: Int? = nil
        var idx = tailLen - 22
        while idx >= 0 {
            if readLE32(tail, at: idx) == 0x06054b50 {
                let commentLen = Int(readLE16(tail, at: idx + 20))
                if idx + 22 + commentLen == tailLen {
                    eocdIndex = idx
                    break
                }
            }
            idx -= 1
        }
        guard let found = eocdIndex else {
            throw IPAMetadataError.invalidZipArchive
        }

        let eocdFilePos = tailOffset + UInt64(found)
        var cdSize = UInt64(readLE32(tail, at: found + 12))
        var cdOffset = UInt64(readLE32(tail, at: found + 16))
        let totalEntries = UInt64(readLE16(tail, at: found + 10))

        // Handle ZIP64 EOCD Locator + ZIP64 EOCD if sentinel values are present
        if cdSize == 0xFFFF_FFFF || cdOffset == 0xFFFF_FFFF || totalEntries == 0xFFFF {
            if eocdFilePos >= 20 {
                try handle.seek(toOffset: eocdFilePos - 20)
                if let loc = try handle.read(upToCount: 20),
                   loc.count == 20,
                   readLE32(loc, at: 0) == 0x07064b50 {
                    let z64Offset = readLE64(loc, at: 8)
                    if z64Offset + 56 <= fileSize {
                        try handle.seek(toOffset: z64Offset)
                        if let z64 = try handle.read(upToCount: 56),
                           z64.count == 56,
                           readLE32(z64, at: 0) == 0x06064b50 {
                            cdSize = readLE64(z64, at: 40)
                            cdOffset = readLE64(z64, at: 48)
                        }
                    }
                }
            }
        }

        return (cdOffset, cdSize)
    }

    private static func parseCentralDirectory(_ cdData: Data) -> [ZipEntry] {
        var entries: [ZipEntry] = []
        let count = cdData.count
        var pos = 0

        while pos + 46 <= count {
            guard readLE32(cdData, at: pos) == 0x02014b50 else { break }
            let method = readLE16(cdData, at: pos + 10)
            var compSize = UInt64(readLE32(cdData, at: pos + 20))
            var uncompSize = UInt64(readLE32(cdData, at: pos + 24))
            let nameLen = Int(readLE16(cdData, at: pos + 28))
            let extraLen = Int(readLE16(cdData, at: pos + 30))
            let commentLen = Int(readLE16(cdData, at: pos + 32))
            var localOff = UInt64(readLE32(cdData, at: pos + 42))

            let nextPos = pos + 46 + nameLen + extraLen + commentLen
            guard nextPos <= count else { break }

            let nameSlice = cdData.subdata(in: (pos + 46)..<(pos + 46 + nameLen))
            if let name = String(data: nameSlice, encoding: .utf8) ?? String(data: nameSlice, encoding: .isoLatin1) {
                if compSize == 0xFFFF_FFFF || uncompSize == 0xFFFF_FFFF || localOff == 0xFFFF_FFFF {
                    let extraStart = pos + 46 + nameLen
                    let extraEnd = extraStart + extraLen
                    var epos = extraStart
                    while epos + 4 <= extraEnd {
                        let headerID = readLE16(cdData, at: epos)
                        let fieldSize = Int(readLE16(cdData, at: epos + 2))
                        epos += 4
                        guard epos + fieldSize <= extraEnd else { break }
                        if headerID == 0x0001 {
                            var zpos = epos
                            if uncompSize == 0xFFFF_FFFF, zpos + 8 <= epos + fieldSize {
                                uncompSize = readLE64(cdData, at: zpos)
                                zpos += 8
                            }
                            if compSize == 0xFFFF_FFFF, zpos + 8 <= epos + fieldSize {
                                compSize = readLE64(cdData, at: zpos)
                                zpos += 8
                            }
                            if localOff == 0xFFFF_FFFF, zpos + 8 <= epos + fieldSize {
                                localOff = readLE64(cdData, at: zpos)
                                zpos += 8
                            }
                            break
                        }
                        epos += fieldSize
                    }
                }

                entries.append(ZipEntry(
                    name: name,
                    compressionMethod: method,
                    compressedSize: compSize,
                    uncompressedSize: uncompSize,
                    localHeaderOffset: localOff
                ))
            }
            pos = nextPos
        }

        return entries
    }

    private static func isTopLevelAppInfoPlist(_ name: String) -> Bool {
        guard name.hasPrefix("Payload/"), name.hasSuffix(".app/Info.plist") else { return false }
        let start = name.index(name.startIndex, offsetBy: "Payload/".count)
        let end = name.index(name.endIndex, offsetBy: -".app/Info.plist".count)
        guard start < end else { return false }
        return !name[start..<end].contains("/")
    }

    private static func extractEntry(
        _ entry: ZipEntry,
        handle: FileHandle,
        fileSize: UInt64,
        maxBytes: Int
    ) throws -> Data {
        guard entry.localHeaderOffset + 30 <= fileSize,
              entry.compressedSize <= UInt64(maxBytes),
              entry.uncompressedSize <= UInt64(maxBytes) else {
            throw IPAMetadataError.invalidZipArchive
        }

        try handle.seek(toOffset: entry.localHeaderOffset)
        guard let lfh = try handle.read(upToCount: 30),
              lfh.count == 30,
              readLE32(lfh, at: 0) == 0x04034b50 else {
            throw IPAMetadataError.invalidZipArchive
        }

        let lfhNameLen = UInt64(readLE16(lfh, at: 26))
        let lfhExtraLen = UInt64(readLE16(lfh, at: 28))
        let dataOffset = entry.localHeaderOffset + 30 + lfhNameLen + lfhExtraLen
        guard dataOffset + entry.compressedSize <= fileSize else {
            throw IPAMetadataError.invalidZipArchive
        }

        try handle.seek(toOffset: dataOffset)
        let compressed: Data
        if entry.compressedSize == 0 {
            compressed = Data()
        } else {
            guard let raw = try handle.read(upToCount: Int(entry.compressedSize)),
                  UInt64(raw.count) == entry.compressedSize else {
                throw IPAMetadataError.invalidZipArchive
            }
            compressed = raw
        }

        switch entry.compressionMethod {
        case 0:
            return compressed
        case 8:
            return try inflateRawDeflate(compressed, expectedSizeHint: Int(entry.uncompressedSize), maxBytes: maxBytes)
        default:
            throw IPAMetadataError.unsupportedCompressionMethod(entry.compressionMethod)
        }
    }

    private static func inflateRawDeflate(_ compressed: Data, expectedSizeHint: Int, maxBytes: Int) throws -> Data {
        guard !compressed.isEmpty else { return Data() }

        var stream = z_stream()
        let initStatus = inflateInit2_(&stream, -MAX_WBITS, ZLIB_VERSION, Int32(MemoryLayout<z_stream>.size))
        guard initStatus == Z_OK else {
            throw IPAMetadataError.inflateFailed(initStatus)
        }
        defer { inflateEnd(&stream) }

        var output = Data(count: max(4096, min(maxBytes, max(expectedSizeHint, compressed.count * 2))))
        var totalWritten = 0

        let finalStatus: Int32 = compressed.withUnsafeBytes { inRaw -> Int32 in
            guard let inPtr = inRaw.bindMemory(to: Bytef.self).baseAddress else {
                return Z_DATA_ERROR
            }
            stream.next_in = UnsafeMutablePointer(mutating: inPtr)
            stream.avail_in = uInt(compressed.count)

            var status: Int32 = Z_OK
            while status != Z_STREAM_END {
                if totalWritten >= output.count {
                    let nextSize = min(maxBytes, output.count * 2)
                    if nextSize <= output.count {
                        return Z_BUF_ERROR
                    }
                    output.count = nextSize
                }
                let capacity = output.count
                status = output.withUnsafeMutableBytes { outRaw -> Int32 in
                    guard let outPtr = outRaw.bindMemory(to: Bytef.self).baseAddress else {
                        return Z_MEM_ERROR
                    }
                    stream.next_out = outPtr.advanced(by: totalWritten)
                    stream.avail_out = uInt(capacity - totalWritten)
                    return inflate(&stream, Z_NO_FLUSH)
                }
                totalWritten = Int(stream.total_out)
                if status != Z_OK && status != Z_STREAM_END {
                    return status
                }
                if stream.avail_in == 0 && status != Z_STREAM_END && stream.avail_out > 0 {
                    break
                }
            }
            return status
        }

        guard finalStatus == Z_STREAM_END else {
            throw IPAMetadataError.inflateFailed(finalStatus)
        }
        output.count = totalWritten
        return output
    }

    // MARK: - Icon Selection

    private static func selectBestIconEntry(entries: [ZipEntry], appPrefix: String, plist: [String: Any]) -> ZipEntry? {
        // Direct top-level PNG files inside Payload/<App>.app/
        let appPNGs = entries.filter { entry in
            guard entry.name.hasPrefix(appPrefix),
                  entry.name.lowercased().hasSuffix(".png"),
                  entry.uncompressedSize > 0 else { return false }
            let rel = entry.name.dropFirst(appPrefix.count)
            return !rel.contains("/")
        }
        guard !appPNGs.isEmpty else { return nil }

        var iconPrefixes: [String] = []
        for iconsKey in ["CFBundleIcons~ipad", "CFBundleIcons"] {
            if let iconsDict = plist[iconsKey] as? [String: Any],
               let primary = iconsDict["CFBundlePrimaryIcon"] as? [String: Any],
               let files = primary["CFBundleIconFiles"] as? [String] {
                iconPrefixes.append(contentsOf: files)
            }
        }
        if let legacyFiles = plist["CFBundleIconFiles"] as? [String] {
            iconPrefixes.append(contentsOf: legacyFiles)
        }
        if let legacyFile = plist["CFBundleIconFile"] as? String, !legacyFile.isEmpty {
            iconPrefixes.append(legacyFile)
        }

        if !iconPrefixes.isEmpty {
            let loweredPrefixes = iconPrefixes.map { $0.lowercased() }
            let matched = appPNGs.filter { entry in
                let file = String(entry.name.dropFirst(appPrefix.count)).lowercased()
                return loweredPrefixes.contains { prefix in
                    file == prefix || file == "\(prefix).png" || file.hasPrefix(prefix)
                }
            }
            if let best = matched.max(by: { $0.uncompressedSize < $1.uncompressedSize }) {
                return best
            }
        }

        let fallback = appPNGs.filter { entry in
            let file = String(entry.name.dropFirst(appPrefix.count)).lowercased()
            return file.contains("appicon") || file.hasPrefix("icon")
        }
        return fallback.max(by: { $0.uncompressedSize < $1.uncompressedSize })
    }

    // MARK: - Little-Endian Readers

    private static func readLE16(_ data: Data, at offset: Int) -> UInt16 {
        UInt16(data[offset]) | (UInt16(data[offset + 1]) << 8)
    }

    private static func readLE32(_ data: Data, at offset: Int) -> UInt32 {
        UInt32(data[offset])
            | (UInt32(data[offset + 1]) << 8)
            | (UInt32(data[offset + 2]) << 16)
            | (UInt32(data[offset + 3]) << 24)
    }

    private static func readLE64(_ data: Data, at offset: Int) -> UInt64 {
        UInt64(readLE32(data, at: offset)) | (UInt64(readLE32(data, at: offset + 4)) << 32)
    }
}
