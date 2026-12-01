// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2026 TechTag GmbH
//
// The reason a mount failed, shared between the extension and the host app,
// without XPC: the extension writes one JSON file into the app-group
// container when a mount fails, the app reads it right after its own mount
// attempt. Same patterns as MountStatus (advisory lock, atomic write,
// decode-tolerant reads), separate file so a decode failure in one can
// never take out the other.
//
//   <group container>/Library/Application Support/mount-failures.json
//   { "disk4s1": { ...MountFailure... }, ... }

import Foundation

struct MountFailure: Codable, Equatable {
    static let fileName = "mount-failures.json"

    /// A record is only believed right after our own mount attempt, so it
    /// has to be this fresh. Older than that it is from another disk that
    /// wore the same BSD name, or a background probe. The skew allowance
    /// the other way is for a clock that runs slightly ahead.
    static let maxAge: TimeInterval = 120
    static let maxSkew: TimeInterval = 60

    var bsdName: String
    /// One complete sentence, e.g. "Failed to read $MFT." The app shows it
    /// verbatim; see `reason(lastCoreError:errno:)`.
    var reason: String
    /// The core's errno, converted to a Darwin errno by the extension.
    /// For diagnostics; not shown.
    var errno: Int
    var failedAt: Date

    /*
     * Decoded by hand because Swift's synthesized decoder ignores property
     * defaults: a key missing from the JSON throws, default or not. Same
     * lesson as MountStatus (2026-09-14): this file survives upgrades, and
     * since readAll() decodes the whole dictionary in one go, one old entry
     * must not make the app show no failure for ANY volume.
     *
     * A record without a reason reads as stale (failedAt defaults to the
     * distant past), so leniency here can never show a wrong reason — only
     * fall back to the generic text.
     */
    init(from decoder: Decoder) throws {
        let c = try decoder.container(keyedBy: CodingKeys.self)
        bsdName = try c.decode(String.self, forKey: .bsdName)
        reason = try c.decodeIfPresent(String.self, forKey: .reason) ?? ""
        errno = try c.decodeIfPresent(Int.self, forKey: .errno) ?? Int(EIO)
        failedAt = try c.decodeIfPresent(Date.self, forKey: .failedAt) ?? .distantPast
    }

    /// The memberwise initialiser, which the custom `init(from:)` suppresses.
    init(bsdName: String, reason: String, errno: Int, failedAt: Date) {
        self.bsdName = bsdName; self.reason = reason; self.errno = errno; self.failedAt = failedAt
    }

    /// Fresh enough to describe the mount attempt that just happened.
    static func isFresh(_ failure: MountFailure, now: Date = Date()) -> Bool {
        let age = now.timeIntervalSince(failure.failedAt)
        return age >= -maxSkew && age <= maxAge
    }

    /// The reason to publish for a failed mount, in priority order: the
    /// core's own error line if one was captured during the failed call,
    /// else a sentence mapped from the returned errno. Total: always a
    /// sentence, never a guessed cause.
    static func reason(lastCoreError: String?, errno: Int32) -> String {
        if let raw = lastCoreError {
            let line = displayLine(raw)
            if !line.isEmpty {
                return line.hasSuffix(".") ? line : line + "."
            }
        }
        return errnoSentence(errno)
    }

    /// The core's log lines carry machine framing the dialog does not need:
    /// `ntfs_error` arrives as "ntfs: (device disk4s1): ntfs_fill_super():
    /// Failed to read $MFT." Strip the prefixes, keep the sentence.
    /// Anything not in that shape is left verbatim.
    static func displayLine(_ line: String) -> String {
        var s = line.trimmingCharacters(in: .whitespacesAndNewlines)
        if s.hasPrefix("ntfs: ") { s = String(s.dropFirst("ntfs: ".count)) }
        if s.hasPrefix("(device ") {
            if let close = s.firstIndex(of: ")") {
                var rest = s.index(after: close)
                // The device prefix ends ": " — "(device disk4s1): ...".
                // Without the colon the function strip below sees the head
                // ": ntfs_fill_super" (not a single identifier) and leaves
                // the whole framing in the dialog.
                if rest < s.endIndex && s[rest] == ":" { rest = s.index(after: rest) }
                if rest < s.endIndex && s[rest] == " " { rest = s.index(after: rest) }
                s = String(s[rest...])
            }
        }
        // "<func>(): " — a single identifier followed by "(): ".
        if let paren = s.firstIndex(of: "("), s[paren...].hasPrefix("(): ") {
            let head = s[..<paren]
            if !head.isEmpty && head.allSatisfy({ $0.isLetter || $0.isNumber || $0 == "_" }) {
                s = String(s[s.index(paren, offsetBy: 4)...])
            }
        }
        return s.trimmingCharacters(in: .whitespacesAndNewlines)
    }

    /// A sentence for the returned errno, when no core line was captured.
    /// The errno is the core's return converted to a Darwin errno by the
    /// extension (hostErrno); the mapping is deliberately coarse — it names
    /// the class of failure, not a cause.
    static func errnoSentence(_ errno: Int32) -> String {
        switch errno {
        case EIO: return "The disk could not be read."
        case EINVAL: return "The volume is not a supported NTFS filesystem."
        case ENXIO: return "The volume does not contain an NTFS filesystem."
        case ENOMEM: return "There was not enough memory to mount the volume."
        case ENOTSUP: return "The volume uses a feature this driver does not support."
        case EROFS: return "The volume cannot be mounted read-write."
        default: return "Mount failed (error \(errno))."
        }
    }

    static var fileURL: URL? {
        guard let base = FileManager.default.containerURL(forSecurityApplicationGroupIdentifier: MountStatus.appGroup) else { return nil }
        let dir = base.appendingPathComponent("Library/Application Support", isDirectory: true)
        return dir.appendingPathComponent(fileName)
    }

    static func readAll() -> [String: MountFailure] { readAll(from: fileURL) }

    /// Takes the URL so the tests can point at a file they own; the container
    /// path is fixed and shared with whatever extension process is running.
    /// A missing or unreadable file is not an error and never throws: nothing
    /// has failed to mount yet is the normal state, and a half-written file
    /// must leave the app showing the generic text rather than failing.
    static func readAll(from url: URL?) -> [String: MountFailure] {
        guard let url, let data = try? Data(contentsOf: url) else { return [:] }
        let dec = JSONDecoder()
        dec.dateDecodingStrategy = .iso8601
        return (try? dec.decode([String: MountFailure].self, from: data)) ?? [:]
    }

    private static let lock = NSLock()

    /// Read-modify-write. Same shape as MountStatus.update: the NSLock
    /// serialises threads inside one process; an advisory lock on a sidecar
    /// file serialises the processes (FSKit runs one extension process per
    /// mounted volume, plus a probe instance).
    static func update(_ body: (inout [String: MountFailure]) -> Void) {
        lock.lock(); defer { lock.unlock() }
        guard let url = fileURL else { return }
        try? FileManager.default.createDirectory(at: url.deletingLastPathComponent(),
                                                 withIntermediateDirectories: true)
        let fd = open(url.appendingPathExtension("lock").path, O_CREAT | O_RDWR, 0o644)
        if fd >= 0 {
            flock(fd, LOCK_EX)
        }
        defer {
            if fd >= 0 { flock(fd, LOCK_UN); close(fd) }
        }
        var all = readAll()
        body(&all)
        let enc = JSONEncoder()
        enc.dateEncodingStrategy = .iso8601
        enc.outputFormatting = [.prettyPrinted, .sortedKeys]
        do {
            try FileManager.default.createDirectory(at: url.deletingLastPathComponent(), withIntermediateDirectories: true)
            let data = try enc.encode(all)
            try data.write(to: url, options: .atomic)
        } catch {
            NSLog("mount-failure: cannot write %@: %@", url.path, error.localizedDescription)
        }
    }

    /// Publish the reason for a failed mount. `errno` is the core's return
    /// converted to a Darwin errno; `lastCoreError` is the line captured
    /// during the failed call, if any.
    static func publishFailure(bsdName: String, lastCoreError: String?, errno: Int32) {
        publish(MountFailure(bsdName: bsdName,
                             reason: reason(lastCoreError: lastCoreError, errno: errno),
                             errno: Int(errno), failedAt: Date()))
    }

    static func publish(_ f: MountFailure) { update { $0[f.bsdName] = f } }
    static func remove(bsdName: String) { update { $0.removeValue(forKey: bsdName) } }
}
