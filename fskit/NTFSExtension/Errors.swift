// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2026 TechTag GmbH
//
// Error mapping. The core returns negative errnos; some of them are Linux-only
// values defined in platform/include/linux/errno.h (EUCLEAN, ENOMEDIUM, ...).
// Every one of them passes through platform_errno_to_host() and then through a
// Darwin range check before it becomes an FSKit NSError, so the kernel never
// sees an errno it does not know.

import Foundation
import FSKit
import os

let log = Logger(subsystem: "ch.techtag.ntfs", category: "extension")

/// Largest errno Darwin defines (`ELAST` in <sys/errno.h>). Anything above it
/// that platform_errno_to_host() did not translate is collapsed to EIO.
private let darwinLastErrno: Int32 = ELAST

/// Negative-errno (or positive) return from the core -> positive Darwin errno.
@inline(__always)
func hostErrno(_ rc: Int32) -> Int32 {
    let e = platform_errno_to_host(rc < 0 ? -rc : rc)
    if e <= 0 { return EIO }
    if e > darwinLastErrno { return EIO }
    return e
}

@inline(__always)
func hostErrno(_ rc: Int) -> Int32 { hostErrno(Int32(clamping: rc)) }

/// Converts a negative-errno return from the core into an FSKit error.
@inline(__always)
func posixError(_ rc: Int32) -> Error {
    fs_errorForPOSIXError(hostErrno(rc))
}

@inline(__always)
func posixError(_ rc: Int) -> Error { posixError(Int32(clamping: rc)) }

func posixError(_ rc: Int32, _ message: String) -> Error {
    let e = hostErrno(rc)
    if e == ENOENT || e == EEXIST || e == ENOTEMPTY || e == ENOATTR || e == ENODATA {
        log.debug("\(message, privacy: .public): errno \(e)")
    } else {
        log.error("\(message, privacy: .public): rc \(rc) -> errno \(e)")
    }
    return fs_errorForPOSIXError(e)
}

func posixError(_ rc: Int, _ message: String) -> Error { posixError(Int32(clamping: rc), message) }

/// A Darwin errno we produce ourselves (never passes through the core).
@inline(__always)
func fsError(_ errno: Int32) -> Error { fs_errorForPOSIXError(errno) }

/// Xattr calls: Linux says ENODATA where Darwin's xattr(2) says ENOATTR.
func xattrError(_ rc: Int32, _ message: String) -> Error {
    let e = hostErrno(rc)
    if e == ENODATA { return fs_errorForPOSIXError(ENOATTR) }
    return posixError(rc, message)
}

/// The FSKit-domain error for a directory cookie that no longer resolves.
func invalidCookieError() -> Error {
    FSError(.invalidDirectoryCookie)
}

/// The last error-level line the core logged, for the mount-failure dialog
/// (compatibility item 11; design in docs/DIALOG-MOUNT-REASON-DESIGN.md).
/// The logger callback is a C function pointer, so the state is a module
/// global guarded by a lock — the same reason `log` is a file-global.
///
/// The window is one core call: the caller resets it immediately before the
/// call and reads it only if the call failed. A successful mount can log
/// non-fatal errors ("Failed to load $UpCase... Using default."), so a stale
/// line must never be read as the reason for a later failure.
enum CoreErrorCapture {
    private static let lock = NSLock()
    private static var lastError: String?

    static func beginAttempt() {
        lock.withLock { lastError = nil }
    }

    /// The captured line, if any, and clear it: a line belongs to exactly
    /// one attempt.
    static func takeLastError() -> String? {
        lock.withLock { defer { lastError = nil }; return lastError }
    }

    /// Called from the logger callback on error level only. Warnings and
    /// info during a mount ("Volume is dirty and read-only") are not
    /// failures and must not overwrite the line.
    static func record(level: Int32, text: String) {
        guard level == Int32(NTFS_LOG_ERROR) else { return }
        lock.withLock { lastError = text }
    }
}

/// Installs the core's logger so its messages land in the unified log.
func installCoreLogger() {
    ntfs_set_logger({ level, msg, _ in
        let text = msg.map { String(cString: $0) } ?? ""
        switch level {
        case Int32(NTFS_LOG_ERROR):
            CoreErrorCapture.record(level: level, text: text)
            log.error("core: \(text, privacy: .public)")
        case Int32(NTFS_LOG_WARN):  log.warning("core: \(text, privacy: .public)")
        case Int32(NTFS_LOG_INFO):  log.info("core: \(text, privacy: .public)")
        default:                    log.debug("core: \(text, privacy: .public)")
        }
    }, nil)
}
