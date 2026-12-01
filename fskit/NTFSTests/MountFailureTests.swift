// SPDX-License-Identifier: GPL-2.0
//
// When a mount fails, the dialog should say why — not the DiskArbitration
// dissenter code. The case behind it: disk4s1 (4 TB) refused by the upstream
// release with "error 0x0000C001" while Paragon mounts it fine. The code is
// a generic dissenter error; the reason was already in the extension's log.
//
// These pin down the three pieces: the core line is stripped to its
// sentence, the record is only believed right after our own attempt, and
// the note shows the reason when one is known and the old text otherwise.

import XCTest

final class MountFailureTests: XCTestCase {

    private let now = Date(timeIntervalSince1970: 1_757_000_000)

    private func failure(reason: String = "Failed to read $MFT.",
                         failedAt: Date? = nil) -> MountFailure {
        MountFailure(bsdName: "disk4s1", reason: reason, errno: Int(EIO),
                     failedAt: failedAt ?? now)
    }

    // MARK: displayLine — the core's framing, stripped

    /// An ntfs_error line arrives with three machine prefixes: the module
    /// ("ntfs: "), the device ("(device disk4s1): ") and the function
    /// ("ntfs_fill_super(): "). The dialog shows the sentence only.
    func testNtfsErrorLineStripsToItsSentence() {
        XCTAssertEqual(
            MountFailure.displayLine("ntfs: (device disk4s1): ntfs_fill_super(): Failed to read $MFT."),
            "Failed to read $MFT.")
    }

    /// A platform_log line has only the module prefix; the device name in
    /// the sentence itself stays — it is true, and it names the disk the
    /// note is about.
    func testPlatformLogLineKeepsItsSentence() {
        XCTAssertEqual(
            MountFailure.displayLine("ntfs: disk4s1: cannot mount read-write because the volume is marked dirty (run chkdsk in Windows)"),
            "disk4s1: cannot mount read-write because the volume is marked dirty (run chkdsk in Windows)")
    }

    /// A line in no recognised shape is left verbatim: stripping must never
    /// eat user-visible words.
    func testPlainSentenceIsUnchanged() {
        XCTAssertEqual(MountFailure.displayLine("Failed to read $MFT."), "Failed to read $MFT.")
        XCTAssertEqual(MountFailure.displayLine("  Failed to read $MFT.  "), "Failed to read $MFT.")
    }

    /// The function prefix is optional: a line with a device but no
    /// function still strips to its sentence.
    func testLineWithoutAFunctionStillStrips() {
        XCTAssertEqual(
            MountFailure.displayLine("ntfs: (device disk4s1): Failed to read $MFT."),
            "Failed to read $MFT.")
    }

    /// Parentheses inside the sentence itself must not be mistaken for the
    /// function prefix: the head has to be a single identifier.
    func testParenthesesInTheSentenceAreNotStripped() {
        XCTAssertEqual(
            MountFailure.displayLine("ntfs: (device disk4s1): ntfs_fill_super(): MFT LCN (123, 0x7b) is beyond end of volume. Weird."),
            "MFT LCN (123, 0x7b) is beyond end of volume. Weird.")
        XCTAssertEqual(
            MountFailure.displayLine("MFT LCN (123, 0x7b) is beyond end of volume. Weird."),
            "MFT LCN (123, 0x7b) is beyond end of volume. Weird.")
    }

    // MARK: reason — core line first, errno sentence second

    func testCoreLineWinsOverTheErrno() {
        XCTAssertEqual(
            MountFailure.reason(lastCoreError: "ntfs: (device disk4s1): ntfs_fill_super(): Failed to read $MFT.",
                                errno: EIO),
            "Failed to read $MFT.")
    }

    func testNoCoreLineFallsBackToTheErrnoSentence() {
        XCTAssertEqual(MountFailure.reason(lastCoreError: nil, errno: EIO),
                       "The disk could not be read.")
        XCTAssertEqual(MountFailure.reason(lastCoreError: "   ", errno: EINVAL),
                       "The volume is not a supported NTFS filesystem.")
        XCTAssertEqual(MountFailure.reason(lastCoreError: "", errno: ENXIO),
                       "The volume does not contain an NTFS filesystem.")
    }

    /// A core line without a trailing period gets one: the dialog must not
    /// show a sentence that runs into the next line of UI.
    func testCoreLineWithoutAPeriodGetsOne() {
        XCTAssertEqual(
            MountFailure.reason(lastCoreError: "ntfs: disk4s1: cannot mount read-write because X",
                                errno: EROFS),
            "disk4s1: cannot mount read-write because X.")
    }

    func testEveryMappedErrnoHasItsOwnSentence() {
        var seen: [String: Int32] = [:]
        for errno in [EIO, EINVAL, ENXIO, ENOMEM, ENOTSUP, EROFS] as [Int32] {
            let text = MountFailure.errnoSentence(errno)
            XCTAssertFalse(text.isEmpty, "errno \(errno) has no sentence")
            XCTAssertTrue(text.hasSuffix("."), "errno \(errno) is not a complete sentence: \(text)")
            if let other = seen[text] {
                XCTFail("errnos \(other) and \(errno) share a sentence: \(text)")
            }
            seen[text] = errno
        }
    }

    /// An errno nobody mapped is still a sentence, not a crash and not a
    /// guessed cause: it names the code.
    func testUnknownErrnoNamesItsCode() {
        XCTAssertEqual(MountFailure.errnoSentence(99), "Mount failed (error 99).")
    }

    // MARK: isFresh — only right after our own attempt

    func testFreshWithinTwoMinutes() {
        XCTAssertTrue(MountFailure.isFresh(failure(failedAt: now), now: now))
        XCTAssertTrue(MountFailure.isFresh(failure(failedAt: now.addingTimeInterval(-10)), now: now))
        XCTAssertTrue(MountFailure.isFresh(failure(failedAt: now.addingTimeInterval(-119)), now: now))
    }

    /// Older than two minutes it is from another disk that wore the same
    /// BSD name, or a background probe — never shown as this attempt's
    /// reason.
    func testStaleAfterTwoMinutes() {
        XCTAssertFalse(MountFailure.isFresh(failure(failedAt: now.addingTimeInterval(-121)), now: now))
        XCTAssertFalse(MountFailure.isFresh(failure(failedAt: now.addingTimeInterval(-3600)), now: now))
        XCTAssertFalse(MountFailure.isFresh(failure(failedAt: .distantPast), now: now))
    }

    /// A clock slightly ahead must not discard a real record; a clock far
    /// ahead is the same staleness in the other direction.
    func testSmallClockSkewIsTolerated() {
        XCTAssertTrue(MountFailure.isFresh(failure(failedAt: now.addingTimeInterval(30)), now: now))
        XCTAssertFalse(MountFailure.isFresh(failure(failedAt: now.addingTimeInterval(61)), now: now))
    }

    // MARK: Codable

    func testRoundTripPreservesEveryField() throws {
        let original = failure()
        let enc = JSONEncoder()
        enc.dateEncodingStrategy = .iso8601
        let dec = JSONDecoder()
        dec.dateDecodingStrategy = .iso8601
        let back = try dec.decode(MountFailure.self, from: enc.encode(original))
        XCTAssertEqual(back, original)
    }

    /// A record written before a field existed must still decode: the
    /// whole dictionary decodes in one go, so one old entry must not make
    /// the app show no failure for ANY volume (the MountStatus 2026-09-14
    /// lesson). A record without a reason reads as stale.
    func testAFileFromBeforeReasonExistedStillDecodes() throws {
        let json = """
        {"disk4s1":{"bsdName":"disk4s1","errno":5,"failedAt":"2026-12-01T10:00:00Z"}}
        """
        let all = MountFailure.readAll(from: try write(json))
        XCTAssertEqual(all["disk4s1"]?.bsdName, "disk4s1")
        XCTAssertEqual(all["disk4s1"]?.reason, "", "the default must be used")
        XCTAssertFalse(MountFailure.isFresh(all["disk4s1"]!, now: now),
                       "a record without a reason must never be shown")
    }

    func testAFileMissingARequiredFieldDoesNotDecode() throws {
        let json = """
        {"disk4s1":{"reason":"Failed to read $MFT.","errno":5,"failedAt":"2026-12-01T10:00:00Z"}}
        """
        XCTAssertTrue(MountFailure.readAll(from: try write(json)).isEmpty)
    }

    func testMissingFileReadsAsEmpty() {
        let missing = FileManager.default.temporaryDirectory
            .appendingPathComponent("ttntfs-tests-absent-\(UUID().uuidString).json")
        XCTAssertTrue(MountFailure.readAll(from: missing).isEmpty)
    }

    func testNilURLReadsAsEmpty() {
        XCTAssertTrue(MountFailure.readAll(from: nil).isEmpty)
    }

    func testCorruptFilesReadAsEmpty() throws {
        // Note: a record with only bsdName is NOT junk — the lenient
        // decoder fills reason/errno/failedAt with defaults (see
        // testAFileFromBeforeReasonExistedStillDecodes), so it decodes and
        // reads as stale. It must not appear in this list.
        for junk in ["", "{", "not json at all", "[]", "null",
                     #"{"disk4s1":{"bsdName":42}}"#,                      // wrong type
                     #"{"disk4s1":"a string"}"#] {
            XCTAssertTrue(MountFailure.readAll(from: try write(junk)).isEmpty,
                          "junk file decoded to something: \(junk)")
        }
    }

    func testAWellFormedFileReadsBack() throws {
        let enc = JSONEncoder()
        enc.dateEncodingStrategy = .iso8601
        let all = ["disk4s1": failure()]
        let url = try write(String(decoding: try enc.encode(all), as: UTF8.self))
        XCTAssertEqual(MountFailure.readAll(from: url), all)
    }

    // MARK: mountNote — the dialog text

    /// The disk4s1 case, as it should have read: the reason, one trailing
    /// period, no dissenter code, no generic suffix. The record is dated
    /// now (the real clock): mountNote judges freshness against it, not
    /// against the fixed date the other tests use.
    func testReasonKnownShowsTheReasonOnly() {
        let note = DiskInventory.mountNote(problem: "error 0x0000C001", failure: failure(failedAt: Date()))
        XCTAssertEqual(note, "Could not be mounted: Failed to read $MFT.")
    }

    /// No record at all: the text this has always shown, byte-identical.
    func testNoRecordKeepsTheOldText() {
        let note = DiskInventory.mountNote(problem: "error 0x0000C001", failure: nil)
        XCTAssertEqual(note, "Could not be mounted: error 0x0000C001. It may not contain NTFS, or may need repair in Windows.")
    }

    /// A stale record is the same as no record: the old text, not a reason
    /// from another disk. Dated an hour before the real clock, so it is
    /// stale however the test is timed.
    func testStaleRecordKeepsTheOldText() {
        let stale = failure(failedAt: Date().addingTimeInterval(-3600))
        XCTAssertEqual(DiskInventory.mountNote(problem: "error 0x0000C001", failure: stale),
                       "Could not be mounted: error 0x0000C001. It may not contain NTFS, or may need repair in Windows.")
    }

    /// A record with no reason (an older file) falls back too.
    func testEmptyReasonKeepsTheOldText() {
        XCTAssertEqual(DiskInventory.mountNote(problem: "error 0x0000C001", failure: failure(reason: "")),
                       "Could not be mounted: error 0x0000C001. It may not contain NTFS, or may need repair in Windows.")
    }

    /// The remount actions never had the advice suffix; a reason there
    /// replaces the code the same way, and the fallback keeps their text.
    func testRemountActionsKeepTheirOwnFallback() {
        XCTAssertEqual(DiskInventory.mountNote(problem: "error 0x0000C001", failure: failure(failedAt: Date()),
                                               fallbackSuffix: ""),
                       "Could not be mounted: Failed to read $MFT.")
        XCTAssertEqual(DiskInventory.mountNote(problem: "error 0x0000C001", failure: nil,
                                               fallbackSuffix: ""),
                       "Could not be mounted: error 0x0000C001")
    }

    // MARK: CoreErrorCapture — one line, one attempt

    func testCaptureKeepsOnlyTheLastErrorLine() {
        CoreErrorCapture.beginAttempt()
        CoreErrorCapture.record(level: Int32(NTFS_LOG_ERROR), text: "first")
        CoreErrorCapture.record(level: Int32(NTFS_LOG_ERROR), text: "second")
        XCTAssertEqual(CoreErrorCapture.takeLastError(), "second")
        XCTAssertNil(CoreErrorCapture.takeLastError(), "a line belongs to exactly one attempt")
    }

    /// Warnings and info during a mount are not failures and must not
    /// overwrite the line — a successful mount logs "Volume is dirty and
    /// read-only" at error level only when it refuses, never as a warning.
    func testNonErrorLevelsDoNotOverwrite() {
        CoreErrorCapture.beginAttempt()
        CoreErrorCapture.record(level: Int32(NTFS_LOG_ERROR), text: "the failure")
        CoreErrorCapture.record(level: Int32(NTFS_LOG_WARN), text: "a warning")
        CoreErrorCapture.record(level: Int32(NTFS_LOG_INFO), text: "some info")
        XCTAssertEqual(CoreErrorCapture.takeLastError(), "the failure")
    }

    func testBeginAttemptClearsAStaleLine() {
        CoreErrorCapture.record(level: Int32(NTFS_LOG_ERROR), text: "from an earlier call")
        CoreErrorCapture.beginAttempt()
        XCTAssertNil(CoreErrorCapture.takeLastError())
    }

    // MARK: helpers

    private var scratch: [URL] = []

    /// A failures file of our own, so nothing here can read or disturb the
    /// one a running extension shares with the app.
    private func write(_ contents: String) throws -> URL {
        let dir = FileManager.default.temporaryDirectory
            .appendingPathComponent("ttntfs-tests-\(UUID().uuidString)", isDirectory: true)
        try FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
        scratch.append(dir)
        let url = dir.appendingPathComponent(MountFailure.fileName)
        try contents.write(to: url, atomically: true, encoding: .utf8)
        return url
    }

    override func tearDownWithError() throws {
        for dir in scratch { try? FileManager.default.removeItem(at: dir) }
        scratch = []
    }
}
