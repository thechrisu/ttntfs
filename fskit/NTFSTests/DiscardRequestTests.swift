// SPDX-License-Identifier: GPL-2.0
//
// Discard-request handling: when "Discard Session…" may be offered, and what
// happens to the one-shot request when the attempt fails. Both sit between
// the user and a destructive action — discarding a suspended Windows session
// destroys whatever Windows had open — so a stale request or a pointless
// offer is not a cosmetic mistake: the first acts on a disk the user never
// agreed about, the second throws the session away for nothing.

import XCTest

final class DiscardRequestTests: XCTestCase {

    // MARK: discardCanSucceed

    /// A hibernated volume that is read-only for the session alone.
    private func partition(hibernated: Bool, mountedReadOnly: Bool = true,
                           logfileClean: Bool = true, dirty: Bool = false,
                           mediaWritable: Bool = true,
                           readOnlySetting: Bool = false) -> Partition {
        var p = Partition(bsdName: "disk6s1", content: "EBD0A0A2-B9E5-4433-87C0-68B6B72699C7",
                          size: 512 << 20, mediaWritable: mediaWritable)
        p.hibernated = hibernated
        p.mountedReadOnly = mountedReadOnly
        p.logfileClean = logfileClean
        p.dirty = dirty
        p.readOnlySetting = readOnlySetting
        return p
    }

    func testDiscardOfferedWhenHibernationIsTheOnlyReason() {
        XCTAssertTrue(partition(hibernated: true).discardCanSucceed)
    }

    /// The core's reason ranking reports hibernation first, so an unclean
    /// journal underneath it is invisible in roReason. The driver declines
    /// the discard on such a disk and it stays read-only for hibernation,
    /// so offering it is a dead end the user only discovers after
    /// confirming a destructive action.
    func testDiscardNotOfferedWhenJournalIsUnclean() {
        XCTAssertFalse(partition(hibernated: true, logfileClean: false).discardCanSucceed)
    }

    /// Same masking for the dirty mark: the driver declines the discard
    /// and the volume stays read-only for hibernation.
    func testDiscardNotOfferedWhenVolumeIsDirty() {
        XCTAssertFalse(partition(hibernated: true, dirty: true).discardCanSucceed)
    }

    func testDiscardNotOfferedWhenDirtyAndJournalUnclean() {
        XCTAssertFalse(partition(hibernated: true, logfileClean: false, dirty: true).discardCanSucceed)
    }

    func testDiscardNotOfferedWhenNotHibernated() {
        XCTAssertFalse(partition(hibernated: false).discardCanSucceed)
    }

    func testDiscardNotOfferedWhenNotReadOnly() {
        XCTAssertFalse(partition(hibernated: true, mountedReadOnly: false).discardCanSucceed)
    }

    /// Write-protect is the one core-gate conjunct the app could not see:
    /// the core refuses the discard when `dev->read_only` (super_glue.c),
    /// and hibernation masks it in the reason ranking the same way it
    /// masks the journal and the dirty mark. `mediaWritable` is IOMedia's
    /// "Writable" — the media's writability, which is the serving
    /// instance's `dev->read_only` inverted — so a write-protected
    /// hibernated disk must not be offered the action. (G46.)
    func testDiscardNotOfferedWhenMediaIsNotWritable() {
        XCTAssertFalse(partition(hibernated: true, mediaWritable: false).discardCanSucceed)
    }

    /// The new conjunct does not disturb the old pins: a write-protected
    /// disk with an unclean journal is refused for both reasons.
    func testDiscardNotOfferedWhenMediaNotWritableAndJournalUnclean() {
        XCTAssertFalse(partition(hibernated: true, logfileClean: false,
                                 mediaWritable: false).discardCanSucceed)
    }

    /// The Settings "Mount volumes read-only" toggle is the other
    /// core-gate conjunct the app could not see: the extension reads it
    /// on every mount (NTFSMountOptions.fromDefaults), so a toggle-on
    /// volume remounts read-only and the core refuses the discard for
    /// want_rw false (super_glue.c) — and the serving instance has
    /// already spent the one-shot request by then. The toggle is sticky
    /// across remounts, unlike --rdonly, which is a per-mount task
    /// option the discard remount never carries. (Round-172 follow-up.)
    func testDiscardNotOfferedWhenReadOnlyToggleIsOn() {
        XCTAssertFalse(partition(hibernated: true, readOnlySetting: true).discardCanSucceed)
    }

    /// The new conjunct does not disturb the old pins: a toggle-on disk
    /// with an unclean journal is refused for both reasons.
    func testDiscardNotOfferedWhenReadOnlyToggleIsOnAndJournalUnclean() {
        XCTAssertFalse(partition(hibernated: true, logfileClean: false,
                                 readOnlySetting: true).discardCanSucceed)
    }

    /// A partition built with no status file behind it carries no
    /// hibernation claim, so nothing is offered. Guards the defaults,
    /// not the gate.
    func testPartitionWithoutStatusOffersNothing() {
        XCTAssertFalse(Partition(bsdName: "disk6s1",
                                 content: "EBD0A0A2-B9E5-4433-87C0-68B6B72699C7",
                                 size: 512 << 20, mediaWritable: true).discardCanSucceed)
    }

    // MARK: withdrawOneShotRequest

    /// Withdrawing a request removes only that disk's entry and leaves the
    /// others, so one failed attempt cannot take another disk's consent
    /// with it. A throwaway defaults suite stands in for the app group, so
    /// the test never touches the real one.
    func testWithdrawRemovesOnlyTheNamedDisk() throws {
        let suite = "ttntfs-tests-\(UUID().uuidString)"
        let d = try XCTUnwrap(UserDefaults(suiteName: suite))
        defer { d.removePersistentDomain(forName: suite) }
        d.set(["disk6s1", "disk7s2"], forKey: SharedSettings.pendingHibernationDiscard)

        DiskInventory.withdrawOneShotRequest("disk6s1",
                                             key: SharedSettings.pendingHibernationDiscard, in: d)
        XCTAssertEqual(d.stringArray(forKey: SharedSettings.pendingHibernationDiscard), ["disk7s2"])
    }

    func testWithdrawIsANoOpWhenTheDiskHasNoRequest() throws {
        let suite = "ttntfs-tests-\(UUID().uuidString)"
        let d = try XCTUnwrap(UserDefaults(suiteName: suite))
        defer { d.removePersistentDomain(forName: suite) }
        d.set(["disk7s2"], forKey: SharedSettings.pendingHibernationDiscard)

        DiskInventory.withdrawOneShotRequest("disk6s1",
                                             key: SharedSettings.pendingHibernationDiscard, in: d)
        XCTAssertEqual(d.stringArray(forKey: SharedSettings.pendingHibernationDiscard), ["disk7s2"])
    }

    /// Withdrawing when nothing was ever filed writes nothing: the key stays
    /// absent rather than gaining an empty array.
    func testWithdrawIsANoOpWhenTheKeyIsAbsent() throws {
        let suite = "ttntfs-tests-\(UUID().uuidString)"
        let d = try XCTUnwrap(UserDefaults(suiteName: suite))
        defer { d.removePersistentDomain(forName: suite) }

        DiskInventory.withdrawOneShotRequest("disk6s1",
                                             key: SharedSettings.pendingHibernationDiscard, in: d)
        XCTAssertNil(d.stringArray(forKey: SharedSettings.pendingHibernationDiscard))
    }

    /// The same rule covers the journal-replay request: a failed replay
    /// attempt must not leave a live replay behind for the next disk to
    /// wear the name.
    func testWithdrawRemovesAReplayRequest() throws {
        let suite = "ttntfs-tests-\(UUID().uuidString)"
        let d = try XCTUnwrap(UserDefaults(suiteName: suite))
        defer { d.removePersistentDomain(forName: suite) }
        d.set(["disk6s1"], forKey: SharedSettings.pendingJournalReplay)

        DiskInventory.withdrawOneShotRequest("disk6s1",
                                             key: SharedSettings.pendingJournalReplay, in: d)
        XCTAssertEqual(d.stringArray(forKey: SharedSettings.pendingJournalReplay), [])
    }
}
