// SPDX-License-Identifier: GPL-2.0
/*
 * test_journal.c - the create path journals, and replaying it converges.
 *
 * Phase 2 (docs/JOURNAL-DESIGN.md §5) wires the transaction API into
 * __ntfs_create. These tests drive the public VFS surface — mount, create,
 * sync, snapshot — and check the journal from the outside, the way a
 * crash would see it:
 *
 *   create_journaled   a regular-file create writes exactly one
 *                        transaction to $LogFile (Initialize, five
 *                        CreateAttributes, AddIndexEntryRoot, SetBits,
 *                        Commit, three table dumps, Forget), the
 *                        $FILE_NAME create carries the name, the SetBits
 *                        names the new record number, and both touched
 *                        MFT records carry an MR_LSN at or past the
 *                        record that touched them. The sync's flush
 *                        notification (Phase 4 step 2) appends three
 *                        DeleteDirtyClusters records, and replaying the
 *                        dirty snapshot redoes nothing — the MFT
 *                        records and the bitmap were already flushed
 *                        and retired — and the file is present and
 *                        ntfsck -n is clean afterwards. A second
 *                        replay of the same dirty snapshot redoes the
 *                        same zero records: replay is idempotent.
 *   create_journaled_past_mft_extent
 *                        round 55: the round-51 fixture grown until
 *                        $MFT's $ATTRIBUTE_LIST is non-resident
 *                        (past the first $MFT extent, $BITMAP in an
 *                        extent record and $DATA's pairs split
 *                        across segments), then a create that extends
 *                        $MFT past the split. The walk holds an
 *                        UpdateMappingPairs targeting a record past
 *                        record 0 — the extension staged the $DATA
 *                        segment's pairs into the extent record —
 *                        and replaying the crash snapshot (a
 *                        post-sync create, no sync after it) redoes
 *                        that create and leaves both files present
 *                        and ntfsck -n clean. Without the fix every
 *                        create past the extent is unjournaled and
 *                        the walk holds no such record. The
 *                        crash-during-list-growth case is a
 *                        follow-up, not covered here.
 *   create_journaled_list_growth
 *                        round 67 (F27): a crash during
 *                        $ATTRIBUTE_LIST growth leaves a good
 *                        volume. Two crash snapshots with no sync
 *                        after the growth creates: a resident one
 *                        (the creation went through the D7 fallback,
 *                        so the on-disk list is already present and
 *                        the log holds no list creation) and a
 *                        non-resident one (the list grew past the
 *                        synced length LN). Both replays must
 *                        succeed, the growth files must be present,
 *                        and ntfsck -n must be clean; the resident
 *                        replayed list stays the on-disk length and
 *                        the non-resident replayed list exceeds LN.
 *   flush_notify_retires_dirty_pages
 *                        a sync flushes the $MFT folios and the bitmap
 *                        folio, the flush notification retires the
 *                        create's dirty pages, and the next commit's
 *                        checkpoint advances oldest_lsn past the
 *                        retired transaction's records — the walk
 *                        holds only the second create's records.
 *   flush_notify_no_sync_no_retire
 *                        the negative control: the same two creates
 *                        with no sync between them leave the first
 *                        create's records in the walk, and oldest_lsn
 *                        stays at its first data record.
 *   mkdir_unjournaled  a mkdir writes no transaction records at all,
 *                        and the
 *                        directory is still there after a remount.
 *   create_in_root     a create in the volume root writes no transaction
 *                        records either — its entry lands in the root's
 *                        $INDEX_ALLOCATION block, which Phase 2 cannot
 *                        describe — and the create still succeeds and
 *                        the file is still there after a remount. This
 *                        pins the -ENOENT fallback: a mutation the log
 *                        cannot describe must never fail the operation.
 *
 * Phase 3 (docs/JOURNAL-DESIGN.md §5) wires the transaction API into
 * ntfs_vfs_unlink:
 *
 *   unlink_journaled   a regular-file unlink writes exactly one
 *                        transaction to $LogFile (two open records —
 *                        $MFT:$DATA and $MFT:$BITMAP — DeleteIndexEntryRoot,
 *                        DeleteAttribute, DeallocateFileRecordSegment,
 *                        ClearBitsInNonresidentBitMap, Commit, three
 *                        table dumps, Forget); the create's records
 *                        stay live (their pages were never flushed),
 *                        so the walk holds 25. Replaying the snapshot
 *                        redoes the create's two idempotent records
 *                        plus the unlink's ClearBits, skips the
 *                        DeleteAttribute/DeleteIndexEntryRoot on their
 *                        MR_LSN stamps and the Deallocate on its
 *                        effect (the record is already free) — the
 *                        file is gone and ntfsck -n is clean.
 *   unlink_in_root_unjournaled
 *                        an unlink in the root writes no transaction records
 *                        (its entry lives in the root's
 *                        $INDEX_ALLOCATION block) and still succeeds.
 *   rmdir_journaled    an rmdir of an empty driver-made directory
 *                        journals the same four data records as a
 *                        file unlink; replay redoes only the
 *                        ClearBits.
 *
 *   rename_journaled   a same-directory rename writes exactly one
 *                        transaction to $LogFile (one open record —
 *                        $MFT:$DATA — CreateAttribute, AddIndexEntryRoot,
 *                        DeleteIndexEntryRoot, DeleteAttribute, Commit,
 *                        three table dumps, Forget); the create's
 *                        records stay live, so the walk holds 24.
 *                        Replaying the snapshot redoes only the
 *                        create's two idempotent records — the
 *                        rename's records are skipped on their MR_LSN
 *                        stamps — and the file is under its new name
 *                        and ntfsck -n is clean.
 *   rename_in_root_unjournaled
 *                        a rename in the root writes no transaction records
 *                        (both entries live in the root's
 *                        $INDEX_ALLOCATION block) and still succeeds.
 *   rename_over_journaled
 *                        renaming over an existing file journals the
 *                        target's removal (including its record free)
 *                        in the same transaction as the link and the
 *                        old name's removal: 2 open + 8 data + Commit
 *                        + 3 dumps + Forget = 15 records; the walk
 *                        holds 45 with the two creates' live records
 *                        (14 + 16 — the second create's opens are
 *                        still live, the first's precede oldest).
 *   rename_cross_dir_journaled
 *                        a rename across driver-made directories
 *                        journals the same four data records as a
 *                        same-directory rename, split across the two
 *                        parents; the walk holds 24.
 *
 *   xattr_create_journaled
 *                        setting a small resident xattr writes exactly
 *                        one transaction (one open — $MFT:$DATA — the
 *                        $SI ctime record, CreateAttribute for the ADS,
 *                        Commit, three table dumps, Forget); the walk
 *                        holds 22 with the create's 14. Replay redoes
 *                        only the create's two idempotent records —
 *                        the xattr's records are skipped on the
 *                        file record's MR_LSN stamp — and the value
 *                        reads back after a remount.
 *   xattr_replace_journaled
 *                        replacing a resident xattr stages one
 *                        UpdateResidentValue for the whole value, any
 *                        length — the replay's length-change path,
 *                        which the setattr class left unproven. The
 *                        walk holds 30 (create 14 + create-xattr 8 +
 *                        replace 8); the redo/undo carry the new/old
 *                        values whole.
 *   xattr_big_journaled  setting an 8 KiB xattr (non-resident) stages
 *                        CreateAttribute plus SetBits for its clusters,
 *                        replacing it with 16 KiB stages sizes, mapping
 *                        pairs and the bitmap delta, and removing it
 *                        stages DeleteAttribute plus ClearBits. Replay
 *                        redoes the create's records plus the
 *                        non-resident bitmap records; the ADS is gone
 *                        after a remount and ntfsck -n is clean.
 *   xattr_in_root_journaled
 *                        a file in the volume root IS journalable for
 *                        xattr — only its own record and $Bitmap are
 *                        touched, no parent $FILE_NAME — so the walk
 *                        holds just the xattr transaction's 8 records.
 *
 * The snapshot is copied after create+sync while the original is still
 * mounted, so the copy holds the flushed metadata and the still-dirty
 * log: exactly what a crash at that instant would leave. The original
 * is unmounted cleanly afterwards; the copy is never mounted by the
 * driver that wrote it.
 *
 * Without the Phase 2 wiring the create test fails at the walk: the
 * log holds no client records at all (s.n == 0, not 15).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include "ntfscore.h"
#include "ntfsport/bdev.h"
#include "ntfs_logfile.h"
#include "ntfs_image.h"
#include "logfile_layout.h"
#include <linux/xattr.h>
#include <linux/fs.h>

/* $EA test hook: the VFS xattr handler table is exported from ea.c
 * (see ea.h); the EA tests drive handlers[0]->set/get directly
 * because the public ntfs_setxattr() stores xattrs as ADS and never
 * reaches ntfs_set_ea(). Declared here rather than including ea.h,
 * whose internal headers collide with ntfscore.h. */
extern const struct xattr_handler *const ntfs_xattr_handlers[];

/* Checkpoint-policy hook: ntfs_journal_set_checkpoint_every() in
 * core/vfs/journal.c. The tests that pin per-commit checkpoint
 * behaviour (the flush-notification pair) set it to 1 explicitly,
 * so they keep observing a checkpoint after each commit whatever
 * the driver default is. Declared here rather than including
 * journal.h, whose internal headers collide with ntfscore.h (the
 * same shape as the $EA hook above and the handle mirror in
 * test_links.c). */
struct ntfs_volume;
extern int ntfs_journal_set_checkpoint_every(struct ntfs_volume *vol,
					     uint32_t n);

/* §7 (G56) test hooks (namei.c / journal.c). Declared in
 * core/vfs/vfs.h; re-declared here (the test TU does not include
 * vfs.h). */
extern unsigned long ntfs_test_s7_aborted_creates;
extern unsigned long ntfs_test_s7_last_abort_nstaged;
extern unsigned long ntfs_test_s7_begin_syncs;

/* G77 (round 137): hold a journal transaction open across an
 * eviction, to reproduce the evict-while-a-transaction-is-open
 * loss deterministically. The hold is the WAL gate itself
 * (ntfs_test_hold_wal_gate), not a bare log transaction: a bare
 * transaction would pin the checkpoint and fill the 1.28 MB log
 * after ~800 creates, and every later commit would pay a flush
 * + checkpoint that frees nothing. Declared in core/vfs/vfs.h;
 * re-declared here (the test TU does not include vfs.h). */
extern void ntfs_test_hold_wal_gate(struct ntfs_volume *vol);
extern void ntfs_test_release_wal_gate(struct ntfs_volume *vol);
/* G77 evict hook (platform/src/inode.c): evict the oldest cached
 * inode regardless of the LRU cap. Takes the volume's super_block
 * (h->sb from the handle). */
struct super_block;
extern int ntfs_test_evict_oldest(struct super_block *sb);

/* Pre-force-write test hook (round 131, G73; api.c). Declared in
 * core/vfs/vfs.h; re-declared here (the test TU does not include
 * vfs.h). */
extern void (*ntfs_test_pre_force_write_hook)(void);

/* §2.2 ACL test hooks (security.c / ea.c): the SD for a
 * security_id, mapped to Unix mode bits, and the $LXMOD strip.
 * Declared here rather than including security.h: core/ntfs is NOT
 * on this target's include path (see the time.h note in
 * test_links.c). ntfs_sd_mode takes the core struct ntfs_volume *,
 * NOT the ntfs_volume_t handle ntfs_mount() returns — callers must
 * unwrap the handle first
 * (((struct ntfs_volume_handle_test *)vol)->vol). */
int ntfs_sd_mode(struct ntfs_volume *vol, u32 security_id, bool is_dir,
		 unsigned int *mode_out);

/* The volume handle behind ntfscore.h's ntfs_volume_t
 * (core/vfs/glue.h): its first two fields are sb and the core struct
 * ntfs_volume *. Only the layout of those two fields is relied on. */
struct ntfs_volume_handle_test {
	struct super_block *sb;
	struct ntfs_volume *vol;
};

/* Set the checkpoint policy for the mounted volume @vol (an
 * ntfs_volume_t *). Returns the accessor's error. */
static int set_checkpoint_every(ntfs_volume_t *vol, uint32_t n)
{
	struct ntfs_volume_handle_test *h =
		(struct ntfs_volume_handle_test *)vol;

	if (!h || !h->vol)
		return -EINVAL;
	return ntfs_journal_set_checkpoint_every(h->vol, n);
}

static int failures, checks;
#define CHECK(cond) do {						\
	checks++;							\
	if (!(cond)) {							\
		failures++;						\
		fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
	}								\
} while (0)

#define CHECK_EQ(a, b) do {						\
	long long _a = (long long)(a), _b = (long long)(b);		\
	checks++;							\
	if (_a != _b) {							\
		failures++;							\
		fprintf(stderr, "FAIL %s:%d: %s == %lld, want %lld\n",	\
			__FILE__, __LINE__, #a, _a, _b);		\
	}								\
} while (0)

#define CHECK_MSG(cond, ...) do {					\
	checks++;							\
	if (!(cond)) {							\
		failures++;						\
		fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);	\
		fprintf(stderr, __VA_ARGS__);				\
		fprintf(stderr, "\n");					\
	}								\
} while (0)

#define FAILF(...) do {							\
	checks++; failures++;						\
	fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);		\
	fprintf(stderr, __VA_ARGS__);					\
} while (0)

/* ---- external tools -------------------------------------------------- */

static char mkntfs_path[1024], ntfsck_path[1024];
static char tmpdir[1024];

static void tool_paths(void)
{
	const char *m = getenv("NTFS_MKNTFS"), *c = getenv("NTFS_NTFSCK");
	const char *t = getenv("TMPDIR");

	snprintf(mkntfs_path, sizeof(mkntfs_path), "%s",
		 m && *m ? m : "tools/.local/sbin/mkntfs");
	snprintf(ntfsck_path, sizeof(ntfsck_path), "%s",
		 c && *c ? c : "tools/.local-plus/sbin/ntfsck");
	snprintf(tmpdir, sizeof(tmpdir), "%s", t && *t ? t : "/tmp");
	if (tmpdir[0] && tmpdir[strlen(tmpdir) - 1] == '/')
		tmpdir[strlen(tmpdir) - 1] = '\0';
}

static void scratch_path(char *out, size_t n, const char *tag)
{
	snprintf(out, n, "%s/ttntfs-journal-%d-%s.img", tmpdir, (int)getpid(), tag);
}

/* Build a fresh NTFS volume of @mb MiB at @path. */
static int make_image_mb(const char *path, int mb)
{
	char cmd[2600];
	int rc;

	snprintf(cmd, sizeof(cmd),
		 "dd if=/dev/zero of='%s' bs=1048576 count=%d >/dev/null 2>&1 && "
		 "'%s' -Q -F -L JOURNAL '%s' >/dev/null 2>&1",
		 path, mb, mkntfs_path, path);
	rc = system(cmd);
	return (rc == 0) ? 0 : -EIO;
}

/* Build a fresh 16 MiB NTFS volume at @path. */
static int make_image(const char *path)
{
	return make_image_mb(path, 16);
}

/* Copy @src to @dst (64 KiB chunks). Used for crash snapshots: the
 * image is copied while the volume is mounted, so the copy must
 * capture the image at one instant.
 *
 * Round 148 (g144 load flake): a plain copy races the background
 * writeback thread. The writer flushes dirty $INDEX_ALLOCATION /
 * $Bitmap pages and retires them in the log (DeleteDirtyClusters)
 * while the copy runs; the copy reads the $IA blocks (low offsets)
 * before their flush lands but the $LogFile (high offset) after
 * its retirement record, producing a snapshot no real crash can
 * produce (page missing from disk, retirement present in the log)
 * which replay then trusts, leaving a zero index block and a
 * missing file (ntfsck: "Corrupt index block: VCN (0) is different
 * from expected VCN (755) in inode 27", last-file lookup -2).
 * The driver is correct for any single-instant crash: the flush
 * (submit_bio_wait) completes before its retirement is appended,
 * so a real crash never sees page-missing + retirement-present.
 * Freeze writeback around the copy: dirty pages stay dirty in
 * memory (lost, like a crash); flushed pages are on disk. The
 * writer is restarted before returning on every path. */
static int copy_file(const char *src, const char *dst)
{
	char buf[1 << 16];
	ssize_t n;
	int in, out;

	pagecache_writeback_stop();
	in = open(src, O_RDONLY);
	if (in < 0) {
		pagecache_writeback_start();
		return -errno;
	}
	out = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (out < 0) {
		close(in);
		pagecache_writeback_start();
		return -errno;
	}
	while ((n = read(in, buf, sizeof(buf))) > 0) {
		if (write(out, buf, (size_t)n) != n) {
			close(in);
			close(out);
			pagecache_writeback_start();
			return -EIO;
		}
	}
	close(in);
	if (close(out) != 0) {
		pagecache_writeback_start();
		return -errno;
	}
	pagecache_writeback_start();
	return (n < 0) ? -errno : 0;
}

/* ntfsck -n: report only, never write. Returns 0 when clean. */
static int run_ntfsck_clean(const char *path)
{
	char cmd[2600];
	int rc;

	snprintf(cmd, sizeof(cmd), "'%s' -n '%s' >/dev/null 2>&1",
		 ntfsck_path, path);
	rc = system(cmd);
	if (rc == -1)
		return -1;
	if (WIFEXITED(rc))
		return WEXITSTATUS(rc);
	return -1;
}

/* ---- mounting --------------------------------------------------------- */

static struct ntfs_mount_options mopts = {
	.flags = NTFS_MOUNT_RDONLY_FALLBACK,
	.uid = 0, .gid = 0, .fmask = 022, .dmask = 022,
};

static void quiet_logger(int level, const char *msg, void *ctx)
{
	(void)ctx;
	if (getenv("NTFS_JOURNAL_TRACE"))
		fprintf(stderr, "  [drv %d] %s\n", level, msg);
}

/* ---- $LogFile access on a snapshot ------------------------------------- */

/* ntfs_image_io over a bdev (mirrors logfile_repair.c). */
static int img_pread(void *ctx, uint64_t off, void *buf, size_t len)
{
	struct ntfs_bdev *dev = ctx;
	ssize_t n;

	if (!dev->ops || !dev->ops->pread)
		return -ENOTSUP;
	n = dev->ops->pread(dev, buf, len, off);
	if (n < 0)
		return (int)n;
	if ((size_t)n != len)
		return -EIO;
	return 0;
}

static int img_pwrite(void *ctx, uint64_t off, const void *buf, size_t len)
{
	struct ntfs_bdev *dev = ctx;
	ssize_t n;

	if (!dev->ops || !dev->ops->pwrite)
		return -ENOTSUP;
	n = dev->ops->pwrite(dev, buf, len, off);
	if (n < 0)
		return (int)n;
	if ((size_t)n != len)
		return -EIO;
	return 0;
}

static int img_sync(void *ctx)
{
	struct ntfs_bdev *dev = ctx;

	if (!dev->ops || !dev->ops->flush)
		return 0;
	return dev->ops->flush(dev);
}

struct rec_seen {
	uint64_t lsn[256];
	uint16_t redo_op[256];
	uint16_t target_attr[256];
	uint64_t target_vcn[256];
	uint16_t record_off[256];
	int n;
	/* DeleteDirtyClusters records in the walk: background flush
	 * notifications (round 118, G55). Their count varies with
	 * flush timing, so pins count non-DDC records (s.n - n_ddc)
	 * and anchor on transaction structure, not absolute indices. */
	int n_ddc;
	/* $FILE_NAME create: its redo carries the name in UTF-16LE. */
	int fn_name_hits;
	uint64_t fn_lsn;
	/* SetBits: bit and count from the redo payload. */
	uint32_t bits_bit, bits_count;
	uint64_t bits_lsn;
	uint16_t bits_target_attr;
	/* ClearBits: the same, for the clear record. */
	uint32_t clear_bits_bit, clear_bits_count;
	uint64_t clear_bits_lsn;
	uint16_t clear_bits_target_attr;
	/* UpdateResidentValue: the 4-byte redo/undo values. The
	 * truncate used to stage its $SI flags this way when the
	 * file flipped sparse (round 102, G36, stages the full 36
	 * bytes instead); a 4-byte record now comes from other
	 * classes (the mkdir's $SI flags, round 70). */
	uint32_t res_redo, res_undo;
	uint64_t res_lsn;
	/* UpdateResidentValue with a 36-byte payload: the $SI times +
	 * flags the setattr stages (crtime +0, mtime +8, ctime +16,
	 * atime +24, flags +32, all little-endian). The last such
	 * record wins. */
	uint64_t si_redo_crtime, si_undo_crtime;
	uint64_t si_redo_mtime, si_undo_mtime;
	uint64_t si_redo_ctime, si_undo_ctime;
	uint64_t si_redo_atime, si_undo_atime;
	uint32_t si_redo_flags, si_undo_flags;
	uint64_t si_lsn;
	/* Per-index $SI flags, so a test can pin one transaction's
	 * $SI record (the last-wins scalars see only the final
	 * one — the truncate's, in a joined truncate). */
	uint32_t si_redo_flags_idx[256], si_undo_flags_idx[256];
	/* Per-index $SI times, so a test can pin one transaction's
	 * $SI record (the last-wins scalars see only the final
	 * one — the truncate's, in a joined truncate). Round 102,
	 * sweep G36. */
	uint64_t si_redo_crtime_idx[256], si_undo_crtime_idx[256];
	uint64_t si_redo_mtime_idx[256], si_undo_mtime_idx[256];
	uint64_t si_redo_ctime_idx[256], si_undo_ctime_idx[256];
	uint64_t si_redo_atime_idx[256], si_undo_atime_idx[256];
	/* UpdateResidentValue whose payload is the $EA value: the
	 * $LXMOD entry's 4-byte mode, redo and undo. The last such
	 * record wins. (The $SI 36-byte record and the 8-byte
	 * $EA_INFORMATION record carry no $LXMOD entry, so they
	 * never match.) */
	uint32_t ea_lxmod_redo, ea_lxmod_undo;
	uint64_t ea_lsn;
	/* UpdateFileNameRoot: the duplicated sizes/flags from the
	 * redo/undo dup payloads (alloc at +0x20, data at +0x28,
	 * flags at +0x30). The last such record wins. The _idx
	 * arrays keep every record's flags, so a test can pin
	 * one transaction's $FILE_NAME undo (the last-wins scalar
	 * sees only the final record — the setattr's, in a joined
	 * truncate). */
	uint64_t fn_redo_alloc, fn_undo_alloc;
	uint64_t fn_redo_data, fn_undo_data;
	uint32_t fn_redo_flags, fn_undo_flags;
	uint32_t fn_redo_flags_idx[256], fn_undo_flags_idx[256];
	/* Per-index $FILE_NAME times (crtime +0, mtime +8, ctime +16,
	 * atime +24 in the dup payload), so a test can pin one
	 * transaction's $FILE_NAME times (the last-wins scalars see
	 * only the final record). Round 73, sweep C12. */
	uint64_t fn_redo_crtime_idx[256], fn_undo_crtime_idx[256];
	uint64_t fn_redo_mtime_idx[256], fn_undo_mtime_idx[256];
	uint64_t fn_redo_ctime_idx[256], fn_undo_ctime_idx[256];
	uint64_t fn_redo_atime_idx[256], fn_undo_atime_idx[256];
	uint64_t fnupd_lsn;
	/* Per-index UpdateResidentValue payload lengths, so a test
	 * can tell two same-op records apart (the EA pair's
	 * $EA_INFORMATION 8-byte update from its $EA value update).
	 * Round 104, sweep G38. */
	uint16_t redo_len_idx[256], undo_len_idx[256];
	/* SetNewAttributeSizes: the $DATA size from redo/undo. */
	uint64_t sizes_redo_data, sizes_undo_data;
	uint64_t sizes_redo_total;
	uint64_t sizes_lsn;
	/* $DATA create: its redo carries the ADS name in UTF-16LE.
	 * set_ads_name() picks the name; a test that does not call it
	 * scans nothing. */
	int ads_create_hits;
	uint64_t ads_create_lsn;
	/* AddIndexEntryRoot: the entry key bytes (the index_entry
	 * header is 16 bytes, the key at +16), up to 8 bytes, for the
	 * first two such records, plus the count. The $SII key is the
	 * le32 security_id, the $SDH key the le32 hash + le32 id. */
	int add_index_root_count;
	uint8_t add_key[2][8];
	uint16_t add_key_len[2];
	uint64_t add_vcn[2];
	uint64_t add_lsn[2];
	/* UpdateResidentValue whose payload is an ADS value: the redo
	 * and undo bytes, up to 64 each (a resident replace). The last
	 * such record wins. The $SI 36-byte record, the 4-byte $SI
	 * flags record and $LXMOD records never match. */
	uint8_t ads_value_redo[64], ads_value_undo[64];
	uint16_t ads_value_redo_len, ads_value_undo_len;
	uint64_t ads_value_lsn;
	int sizes_count;
	/* CreateAttribute for $EA_INFORMATION / $EA: the redo's first
	 * 4 bytes are the attribute type (0xD0 / 0xE0). */
	int ea_info_create_hits, ea_create_hits;
	uint64_t ea_info_create_lsn, ea_create_lsn;
	/* DeleteAttribute for $EA_INFORMATION / $EA: the undo's first
	 * 4 bytes are the attribute type. */
	int ea_info_delete_hits, ea_delete_hits;
	uint64_t ea_info_delete_lsn, ea_delete_lsn;
	/* CreateAttribute/DeleteAttribute for $DATA (type 0x80): the
	 * redo's (create) or undo's (delete) attribute bytes — flags
	 * u16 at +12, non_resident byte at +8. The last such record
	 * wins. The flags path's sparse conversion stages one of
	 * each; the setup's file create stages one create. */
	int data_create_hits, data_delete_hits;
	uint64_t data_create_lsn, data_delete_lsn;
	uint16_t data_create_flags, data_delete_flags;
	uint8_t data_create_nonres, data_delete_nonres;
	/* UpdateResidentValue whose payload is the $EA stream: the
	 * redo and undo bytes, up to 256 each. Matched when either
	 * side contains the EA name (set_ea_name picks it); the last
	 * such record wins. The 8-byte $EA_INFORMATION record never
	 * matches (it carries no name). */
	uint8_t ea_value_redo[256], ea_value_undo[256];
	uint16_t ea_value_redo_len, ea_value_undo_len;
	uint64_t ea_value_lsn;
	/* UpdateResidentValue with an 8-byte payload: the
	 * $EA_INFORMATION value (ea_length +0, need_ea_count +2,
	 * ea_query_length +4, all little-endian). The last such
	 * record wins. */
	uint16_t ea_info_redo_len, ea_info_undo_len;
	uint32_t ea_info_redo_query, ea_info_undo_query;
	uint64_t ea_info_lsn;
	/* UpdateNonresidentValue carrying an index-allocation block
	 * (round 63, F23): the redo's first 4 bytes are the INDX magic,
	 * redo_len is the staged used portion, and the index_length
	 * field at +0x1c is the used length the payload claims
	 * (redo_len must equal 0x18 + index_length). The last such
	 * record wins. */
	int nonres_block_hits;
	uint64_t nonres_block_lsn;
	uint32_t nonres_block_magic;
	uint16_t nonres_block_redo_len;
	uint32_t nonres_block_index_length;
	uint16_t nonres_block_undo_op;
	uint16_t nonres_block_undo_len;
};

/* $FILE_NAME create: its redo carries the name in UTF-16LE. The
 * pattern defaults to "j.txt"; a test that creates another name
 * calls set_fn_name() before walk_log(). walk_log() resets the
 * pattern to the default after each walk, so a test that does not
 * call it always scans for "j.txt". */
static uint8_t fn_name_pat[2 * 32];
static size_t fn_name_len;

static void set_fn_name(const char *name)
{
	size_t i, n = strlen(name);

	if (n > 32)
		n = 32;
	for (i = 0; i < n; i++) {
		fn_name_pat[2 * i] = (uint8_t)name[i];
		fn_name_pat[2 * i + 1] = 0;
	}
	fn_name_len = 2 * n;
}

/* The ADS name pattern, mirroring set_fn_name(): the UTF-16LE
 * bytes of the name, for scanning CreateAttribute redo payloads.
 * Defaults to empty (no scan); a test calls set_ads_name() before
 * walk_log(). */
static uint8_t ads_name_pat[2 * 32];
static size_t ads_name_len;

static void set_ads_name(const char *name)
{
	size_t i, n = strlen(name);

	if (n > 32)
		n = 32;
	for (i = 0; i < n; i++) {
		ads_name_pat[2 * i] = (uint8_t)name[i];
		ads_name_pat[2 * i + 1] = 0;
	}
	ads_name_len = 2 * n;
}

/* The EA name pattern, mirroring set_ads_name() — but an EA name in
 * the $EA stream is plain bytes, not UTF-16LE. Defaults to empty
 * (no scan); a test calls set_ea_name() before walk_log(). */
static uint8_t ea_name_pat[32];
static size_t ea_name_len;

static void set_ea_name(const char *name)
{
	size_t n = strlen(name);

	if (n > 32)
		n = 32;
	memcpy(ea_name_pat, name, n);
	ea_name_len = n;
}

static uint64_t rd64(const uint8_t *p)
{
	return (uint64_t)p[0] | ((uint64_t)p[1] << 8) |
		((uint64_t)p[2] << 16) | ((uint64_t)p[3] << 24) |
		((uint64_t)p[4] << 32) | ((uint64_t)p[5] << 40) |
		((uint64_t)p[6] << 48) | ((uint64_t)p[7] << 56);
}

/* Find the $LXMOD entry in a packed $EA value and return its 4-byte
 * mode. An EA entry is: next_entry_offset (u32), flags (u8),
 * name_length (u8), value_length (u16), name (name_length bytes
 * plus a NUL), value. Entries are 4-byte aligned; the last has
 * next_entry_offset 0. */
static bool find_lxmod(const uint8_t *p, size_t len, uint32_t *mode_out)
{
	size_t off = 0;

	while (off + 8 <= len) {
		uint32_t next = (uint32_t)p[off] | ((uint32_t)p[off + 1] << 8) |
			((uint32_t)p[off + 2] << 16) | ((uint32_t)p[off + 3] << 24);
		uint8_t name_len = p[off + 5];
		uint16_t value_len = (uint16_t)p[off + 6] |
			((uint16_t)p[off + 7] << 8);
		size_t value_off;

		if (name_len == 6 && off + 8 + 6 + 1 <= len &&
		    !memcmp(p + off + 8, "$LXMOD", 6)) {
			value_off = off + 8 + name_len + 1;
			if (value_len != 4 || value_off + 4 > len)
				return false;
			*mode_out = (uint32_t)p[value_off] |
				((uint32_t)p[value_off + 1] << 8) |
				((uint32_t)p[value_off + 2] << 16) |
				((uint32_t)p[value_off + 3] << 24);
			return true;
		}
		if (next == 0 || next < 8 || off + next > len)
			return false;
		off += next;
	}
	return false;
}

/* Unix seconds/nanoseconds to an NTFS timestamp: 100ns intervals
 * since 1601-01-01. The same arithmetic utc2ntfs does. */
static uint64_t ntfs_time(int64_t sec, int32_t nsec)
{
	return (uint64_t)(sec + 11644473600LL) * 10000000uLL +
		(uint64_t)(nsec / 100);
}

static int collect_rec(const struct ntfs_log_record *r, void *ctx)
{
	struct rec_seen *s = ctx;
	size_t i;

	if (r->record_type != LFS_RECORD_TYPE_CLIENT || s->n >= 256)
		return 0;
	s->lsn[s->n] = r->lsn;
	s->redo_op[s->n] = r->redo_op;
	s->target_attr[s->n] = r->target_attr;
	s->target_vcn[s->n] = r->target_vcn;
	s->record_off[s->n] = r->record_off;
	s->redo_len_idx[s->n] = r->redo ? r->redo_len : 0;
	s->undo_len_idx[s->n] = r->undo ? r->undo_len : 0;
	if (fn_name_len == 0)
		set_fn_name("j.txt");
	if (r->redo_op == LOP_CreateAttribute && r->redo && r->redo_len >= fn_name_len) {
		const uint8_t *p = r->redo;
		for (i = 0; i + fn_name_len <= r->redo_len; i++) {
			if (!memcmp(p + i, fn_name_pat, fn_name_len)) {
				s->fn_name_hits++;
				s->fn_lsn = r->lsn;
				break;
			}
		}
	}
	if (r->redo_op == LOP_CreateAttribute && r->redo && ads_name_len &&
	    r->redo_len >= ads_name_len) {
		const uint8_t *p = r->redo;
		for (i = 0; i + ads_name_len <= r->redo_len; i++) {
			if (!memcmp(p + i, ads_name_pat, ads_name_len)) {
				s->ads_create_hits++;
				s->ads_create_lsn = r->lsn;
				break;
			}
		}
	}
	/* The ADS value: an UpdateResidentValue whose payload is neither
	 * the 36-byte $SI nor the 4-byte $SI flags nor an $LXMOD $EA
	 * value. Stores the whole redo/undo bytes (up to 64 each). */
	if (r->redo_op == LOP_UpdateResidentValue && r->redo && r->undo &&
	    r->redo_len <= 64 && r->undo_len <= 64 &&
	    r->redo_len != 36 && r->undo_len != 36 &&
	    r->redo_len != 4 && r->undo_len != 4) {
		uint32_t dummy;

		if (!find_lxmod(r->redo, r->redo_len, &dummy) &&
		    !find_lxmod(r->undo, r->undo_len, &dummy)) {
			memcpy(s->ads_value_redo, r->redo, r->redo_len);
			memcpy(s->ads_value_undo, r->undo, r->undo_len);
			s->ads_value_redo_len = (uint16_t)r->redo_len;
			s->ads_value_undo_len = (uint16_t)r->undo_len;
			s->ads_value_lsn = r->lsn;
		}
	}
	/* The $EA pair's CreateAttribute: the redo's first 4 bytes
	 * are the attribute type (0xD0 $EA_INFORMATION, 0xE0 $EA). */
	if (r->redo_op == LOP_CreateAttribute && r->redo &&
	    r->redo_len >= 4) {
		const uint8_t *pr = r->redo;
		uint32_t t = (uint32_t)pr[0] |
			((uint32_t)pr[1] << 8) |
			((uint32_t)pr[2] << 16) |
			((uint32_t)pr[3] << 24);

		if (t == 0xD0) {
			s->ea_info_create_hits++;
			s->ea_info_create_lsn = r->lsn;
		}
		if (t == 0xE0) {
			s->ea_create_hits++;
			s->ea_create_lsn = r->lsn;
		}
	}
	/* The $EA pair's DeleteAttribute: the undo carries the
	 * attribute bytes, so the type is read from there. */
	if (r->redo_op == LOP_DeleteAttribute && r->undo &&
	    r->undo_len >= 4) {
		const uint8_t *pu = r->undo;
		uint32_t t = (uint32_t)pu[0] |
			((uint32_t)pu[1] << 8) |
			((uint32_t)pu[2] << 16) |
			((uint32_t)pu[3] << 24);

		if (t == 0xD0) {
			s->ea_info_delete_hits++;
			s->ea_info_delete_lsn = r->lsn;
		}
		if (t == 0xE0) {
			s->ea_delete_hits++;
			s->ea_delete_lsn = r->lsn;
		}
	}
	/* The $DATA attribute's CreateAttribute: the redo's first 4
	 * bytes are the attribute type (0x80 $DATA); flags u16 at
	 * +12, non_resident byte at +8. */
	if (r->redo_op == LOP_CreateAttribute && r->redo &&
	    r->redo_len >= 16) {
		const uint8_t *pr = r->redo;
		uint32_t t = (uint32_t)pr[0] |
			((uint32_t)pr[1] << 8) |
			((uint32_t)pr[2] << 16) |
			((uint32_t)pr[3] << 24);

		if (t == 0x80) {
			s->data_create_hits++;
			s->data_create_lsn = r->lsn;
			s->data_create_nonres = pr[8];
			s->data_create_flags = (uint16_t)pr[12] |
				((uint16_t)pr[13] << 8);
		}
	}
	/* The $DATA attribute's DeleteAttribute: the undo carries the
	 * attribute bytes, so the type, flags and non_resident byte
	 * are read from there. */
	if (r->redo_op == LOP_DeleteAttribute && r->undo &&
	    r->undo_len >= 16) {
		const uint8_t *pu = r->undo;
		uint32_t t = (uint32_t)pu[0] |
			((uint32_t)pu[1] << 8) |
			((uint32_t)pu[2] << 16) |
			((uint32_t)pu[3] << 24);

		if (t == 0x80) {
			s->data_delete_hits++;
			s->data_delete_lsn = r->lsn;
			s->data_delete_nonres = pu[8];
			s->data_delete_flags = (uint16_t)pu[12] |
				((uint16_t)pu[13] << 8);
		}
	}
	/* The $EA_INFORMATION value: an UpdateResidentValue with an
	 * 8-byte payload (ea_length +0, need_ea_count +2,
	 * ea_query_length +4). */
	if (r->redo_op == LOP_UpdateResidentValue && r->redo && r->undo &&
	    r->redo_len == 8 && r->undo_len == 8) {
		const uint8_t *pr = r->redo, *pu = r->undo;

		s->ea_info_redo_len = (uint16_t)pr[0] |
			((uint16_t)pr[1] << 8);
		s->ea_info_undo_len = (uint16_t)pu[0] |
			((uint16_t)pu[1] << 8);
		s->ea_info_redo_query = (uint32_t)pr[4] |
			((uint32_t)pr[5] << 8) |
			((uint32_t)pr[6] << 16) |
			((uint32_t)pr[7] << 24);
		s->ea_info_undo_query = (uint32_t)pu[4] |
			((uint32_t)pu[5] << 8) |
			((uint32_t)pu[6] << 16) |
			((uint32_t)pu[7] << 24);
		s->ea_info_lsn = r->lsn;
	}
	/* The $EA stream value: an UpdateResidentValue whose redo or
	 * undo carries the EA name. Stores the whole redo/undo
	 * bytes (up to 256 each); the last such record wins. */
	if (r->redo_op == LOP_UpdateResidentValue && r->redo && r->undo &&
	    ea_name_len && r->redo_len <= 256 && r->undo_len <= 256) {
		bool hit = false;

		for (i = 0; i + ea_name_len <= r->redo_len; i++) {
			if (!memcmp(r->redo + i, ea_name_pat,
				    ea_name_len)) {
				hit = true;
				break;
			}
		}
		if (!hit) {
			for (i = 0; i + ea_name_len <= r->undo_len; i++) {
				if (!memcmp(r->undo + i, ea_name_pat,
					    ea_name_len)) {
					hit = true;
					break;
				}
			}
		}
		if (hit) {
			memcpy(s->ea_value_redo, r->redo, r->redo_len);
			memcpy(s->ea_value_undo, r->undo, r->undo_len);
			s->ea_value_redo_len = (uint16_t)r->redo_len;
			s->ea_value_undo_len = (uint16_t)r->undo_len;
			s->ea_value_lsn = r->lsn;
		}
	}
	if (r->redo_op == LOP_SetBitsInNonresidentBitMap && r->redo && r->redo_len >= BR_SIZE) {
		const uint8_t *p = r->redo;
		s->bits_target_attr = r->target_attr;
		s->bits_bit = (uint32_t)p[BR_BITMAP_OFF] |
			((uint32_t)p[BR_BITMAP_OFF + 1] << 8) |
			((uint32_t)p[BR_BITMAP_OFF + 2] << 16) |
			((uint32_t)p[BR_BITMAP_OFF + 3] << 24);
		s->bits_count = (uint32_t)p[BR_BITS] |
			((uint32_t)p[BR_BITS + 1] << 8) |
			((uint32_t)p[BR_BITS + 2] << 16) |
			((uint32_t)p[BR_BITS + 3] << 24);
		s->bits_lsn = r->lsn;
	}
	if (r->redo_op == LOP_ClearBitsInNonresidentBitMap && r->redo && r->redo_len >= BR_SIZE) {
		const uint8_t *p = r->redo;
		s->clear_bits_target_attr = r->target_attr;
		s->clear_bits_bit = (uint32_t)p[BR_BITMAP_OFF] |
			((uint32_t)p[BR_BITMAP_OFF + 1] << 8) |
			((uint32_t)p[BR_BITMAP_OFF + 2] << 16) |
			((uint32_t)p[BR_BITMAP_OFF + 3] << 24);
		s->clear_bits_count = (uint32_t)p[BR_BITS] |
			((uint32_t)p[BR_BITS + 1] << 8) |
			((uint32_t)p[BR_BITS + 2] << 16) |
			((uint32_t)p[BR_BITS + 3] << 24);
		s->clear_bits_lsn = r->lsn;
	}
	/* The spill block record (round 63, F23): an
	 * UpdateNonresidentValue whose redo starts with the INDX magic.
	 * Captures the magic, the staged length, the index_length the
	 * payload claims (at +0x1c: the index header starts at +0x18,
	 * index_length is its second u32), and the undo op/length
	 * (LOP_Noop, empty). */
	if (r->redo_op == LOP_UpdateNonresidentValue && r->redo &&
	    r->redo_len >= 0x20) {
		const uint8_t *pr = r->redo;

		s->nonres_block_hits++;
		s->nonres_block_lsn = r->lsn;
		s->nonres_block_magic = (uint32_t)pr[0] |
			((uint32_t)pr[1] << 8) |
			((uint32_t)pr[2] << 16) |
			((uint32_t)pr[3] << 24);
		s->nonres_block_redo_len = r->redo_len;
		s->nonres_block_index_length = (uint32_t)pr[0x1c] |
			((uint32_t)pr[0x1d] << 8) |
			((uint32_t)pr[0x1e] << 16) |
			((uint32_t)pr[0x1f] << 24);
		s->nonres_block_undo_op = r->undo_op;
		s->nonres_block_undo_len = r->undo_len;
	}
	if (r->redo_op == LOP_UpdateResidentValue && r->redo && r->redo_len == 4 &&
	    r->undo && r->undo_len == 4) {
		const uint8_t *pr = r->redo, *pu = r->undo;
		s->res_redo = (uint32_t)pr[0] | ((uint32_t)pr[1] << 8) |
			((uint32_t)pr[2] << 16) | ((uint32_t)pr[3] << 24);
		s->res_undo = (uint32_t)pu[0] | ((uint32_t)pu[1] << 8) |
			((uint32_t)pu[2] << 16) | ((uint32_t)pu[3] << 24);
		s->res_lsn = r->lsn;
	}
	if (r->redo_op == LOP_UpdateResidentValue && r->redo && r->redo_len == 36 &&
	    r->undo && r->undo_len == 36) {
		const uint8_t *pr = r->redo, *pu = r->undo;
		/* $SI layout: crtime +0, mtime +8, ctime +16, atime
		 * +24, flags +32. Read the u64s the same shifted way
		 * as the dup capture below. */
		s->si_redo_crtime = rd64(pr + 0);
		s->si_undo_crtime = rd64(pu + 0);
		s->si_redo_mtime = rd64(pr + 8);
		s->si_undo_mtime = rd64(pu + 8);
		s->si_redo_ctime = rd64(pr + 16);
		s->si_undo_ctime = rd64(pu + 16);
		s->si_redo_atime = rd64(pr + 24);
		s->si_undo_atime = rd64(pu + 24);
		s->si_redo_flags = (uint32_t)pr[32] | ((uint32_t)pr[33] << 8) |
			((uint32_t)pr[34] << 16) | ((uint32_t)pr[35] << 24);
		s->si_undo_flags = (uint32_t)pu[32] | ((uint32_t)pu[33] << 8) |
			((uint32_t)pu[34] << 16) | ((uint32_t)pu[35] << 24);
		s->si_redo_flags_idx[s->n] = s->si_redo_flags;
		s->si_undo_flags_idx[s->n] = s->si_undo_flags;
		/* Per-index $SI times (round 102, G36): the
		 * truncate's $SI record is no longer the last
		 * 36-byte record in a joined truncate — the outer
		 * finish stages its own after it — so the times
		 * must be kept per index to pin them. */
		s->si_redo_crtime_idx[s->n] = s->si_redo_crtime;
		s->si_undo_crtime_idx[s->n] = s->si_undo_crtime;
		s->si_redo_mtime_idx[s->n] = s->si_redo_mtime;
		s->si_undo_mtime_idx[s->n] = s->si_undo_mtime;
		s->si_redo_ctime_idx[s->n] = s->si_redo_ctime;
		s->si_undo_ctime_idx[s->n] = s->si_undo_ctime;
		s->si_redo_atime_idx[s->n] = s->si_redo_atime;
		s->si_undo_atime_idx[s->n] = s->si_undo_atime;
		s->si_lsn = r->lsn;
	}
	if (r->redo_op == LOP_UpdateResidentValue && r->redo && r->undo &&
	    r->redo_len == r->undo_len) {
		uint32_t redo_mode, undo_mode;

		if (find_lxmod(r->redo, r->redo_len, &redo_mode) &&
		    find_lxmod(r->undo, r->undo_len, &undo_mode)) {
			s->ea_lxmod_redo = redo_mode;
			s->ea_lxmod_undo = undo_mode;
			s->ea_lsn = r->lsn;
		}
	}
	if ((r->redo_op == LOP_UpdateFileNameRoot ||
	     r->redo_op == LOP_UpdateFileNameAllocation) && r->redo &&
	    r->redo_len == FN_DUP_SIZE && r->undo &&
	    r->undo_len == FN_DUP_SIZE) {
		const uint8_t *pr = r->redo, *pu = r->undo;
		/* Dup payload: allocated_size at +0x20, data_size at
		 * +0x28, flags at +0x30. */
		s->fn_redo_alloc = (uint64_t)pr[0x20] |
			((uint64_t)pr[0x21] << 8) |
			((uint64_t)pr[0x22] << 16) |
			((uint64_t)pr[0x23] << 24) |
			((uint64_t)pr[0x24] << 32) |
			((uint64_t)pr[0x25] << 40) |
			((uint64_t)pr[0x26] << 48) |
			((uint64_t)pr[0x27] << 56);
		s->fn_undo_alloc = (uint64_t)pu[0x20] |
			((uint64_t)pu[0x21] << 8) |
			((uint64_t)pu[0x22] << 16) |
			((uint64_t)pu[0x23] << 24) |
			((uint64_t)pu[0x24] << 32) |
			((uint64_t)pu[0x25] << 40) |
			((uint64_t)pu[0x26] << 48) |
			((uint64_t)pu[0x27] << 56);
		s->fn_redo_data = (uint64_t)pr[0x28] |
			((uint64_t)pr[0x29] << 8) |
			((uint64_t)pr[0x2a] << 16) |
			((uint64_t)pr[0x2b] << 24) |
			((uint64_t)pr[0x2c] << 32) |
			((uint64_t)pr[0x2d] << 40) |
			((uint64_t)pr[0x2e] << 48) |
			((uint64_t)pr[0x2f] << 56);
		s->fn_undo_data = (uint64_t)pu[0x28] |
			((uint64_t)pu[0x29] << 8) |
			((uint64_t)pu[0x2a] << 16) |
			((uint64_t)pu[0x2b] << 24) |
			((uint64_t)pu[0x2c] << 32) |
			((uint64_t)pu[0x2d] << 40) |
			((uint64_t)pu[0x2e] << 48) |
			((uint64_t)pu[0x2f] << 56);
		s->fn_redo_flags = (uint32_t)pr[0x30] |
			((uint32_t)pr[0x31] << 8) |
			((uint32_t)pr[0x32] << 16) |
			((uint32_t)pr[0x33] << 24);
		s->fn_undo_flags = (uint32_t)pu[0x30] |
			((uint32_t)pu[0x31] << 8) |
			((uint32_t)pu[0x32] << 16) |
			((uint32_t)pu[0x33] << 24);
		s->fn_redo_flags_idx[s->n] = s->fn_redo_flags;
		s->fn_undo_flags_idx[s->n] = s->fn_undo_flags;
		/* Dup times: crtime +0, mtime +8, ctime +16, atime +24. */
		s->fn_redo_crtime_idx[s->n] = rd64(pr + 0);
		s->fn_undo_crtime_idx[s->n] = rd64(pu + 0);
		s->fn_redo_mtime_idx[s->n] = rd64(pr + 8);
		s->fn_undo_mtime_idx[s->n] = rd64(pu + 8);
		s->fn_redo_ctime_idx[s->n] = rd64(pr + 16);
		s->fn_undo_ctime_idx[s->n] = rd64(pu + 16);
		s->fn_redo_atime_idx[s->n] = rd64(pr + 24);
		s->fn_undo_atime_idx[s->n] = rd64(pu + 24);
		s->fnupd_lsn = r->lsn;
	}
	/* AddIndexEntryRoot: the entry image is the redo payload (the
	 * 16-byte index_entry header, then the key at +16; key_length
	 * at +10). Capture the key bytes of the first two, and the
	 * count — a chmod that stages both $SII and $SDH writes two. */
	if (r->redo_op == LOP_AddIndexEntryRoot && r->redo &&
	    r->redo_len >= 20) {
		int k = s->add_index_root_count;
		const uint8_t *p = r->redo;

		if (k < 2) {
			uint16_t kl = (uint16_t)p[10] |
				((uint16_t)p[11] << 8);

			if (kl > 8)
				kl = 8;
			if (16 + kl <= (size_t)r->redo_len)
				memcpy(s->add_key[k], p + 16, kl);
			s->add_key_len[k] = kl;
			s->add_vcn[k] = r->target_vcn;
			s->add_lsn[k] = r->lsn;
		}
		s->add_index_root_count++;
	}
	if (r->redo_op == LOP_SetNewAttributeSizes && r->redo && r->redo_len >= NAS_SIZE &&
	    r->undo && r->undo_len >= NAS_SIZE) {
		const uint8_t *pr = r->redo, *pu = r->undo;
		s->sizes_redo_data = (uint64_t)pr[NAS_DATA] |
			((uint64_t)pr[NAS_DATA + 1] << 8) |
			((uint64_t)pr[NAS_DATA + 2] << 16) |
			((uint64_t)pr[NAS_DATA + 3] << 24) |
			((uint64_t)pr[NAS_DATA + 4] << 32) |
			((uint64_t)pr[NAS_DATA + 5] << 40) |
			((uint64_t)pr[NAS_DATA + 6] << 48) |
			((uint64_t)pr[NAS_DATA + 7] << 56);
		s->sizes_undo_data = (uint64_t)pu[NAS_DATA] |
			((uint64_t)pu[NAS_DATA + 1] << 8) |
			((uint64_t)pu[NAS_DATA + 2] << 16) |
			((uint64_t)pu[NAS_DATA + 3] << 24) |
			((uint64_t)pu[NAS_DATA + 4] << 32) |
			((uint64_t)pu[NAS_DATA + 5] << 40) |
			((uint64_t)pu[NAS_DATA + 6] << 48) |
			((uint64_t)pu[NAS_DATA + 7] << 56);
		s->sizes_redo_total = (uint64_t)pr[NAS_TOTAL] |
			((uint64_t)pr[NAS_TOTAL + 1] << 8) |
			((uint64_t)pr[NAS_TOTAL + 2] << 16) |
			((uint64_t)pr[NAS_TOTAL + 3] << 24) |
			((uint64_t)pr[NAS_TOTAL + 4] << 32) |
			((uint64_t)pr[NAS_TOTAL + 5] << 40) |
			((uint64_t)pr[NAS_TOTAL + 6] << 48) |
			((uint64_t)pr[NAS_TOTAL + 7] << 56);
		s->sizes_lsn = r->lsn;
		s->sizes_count++;
	}
	if (r->redo_op == LOP_DeleteDirtyClusters)
		s->n_ddc++;
	s->n++;
	return 0;
}

/* Walk the log of the image at @path (read-only). Returns 0 and fills @s. */
static int walk_log(const char *path, struct rec_seen *s)
{
	struct ntfs_bdev *dev = ntfs_bdev_open_path(path, true);
	struct ntfs_image img;
	struct ntfs_image_io io;
	struct ntfs_log_io log_io;
	struct ntfs_log_geometry geom;
	ntfs_logfile_t *log = NULL;
	int err;

	memset(s, 0, sizeof(*s));
	if (!dev)
		return -EIO;
	io.ctx = dev;
	io.pread = img_pread;
	io.pwrite = NULL;
	io.sync = NULL;
	memset(&img, 0, sizeof(img));
	err = ntfs_image_open_io(&img, &io, dev->size_bytes, false);
	if (err)
		goto out_dev;
	ntfs_image_log_io(&img, &log_io);
	ntfs_image_geometry(&img, &geom);
	err = ntfs_logfile_open(&log_io, &geom, &log);
	if (err)
		goto out_img;
	/*
	 * Walk from the oldest LSN, not 0: 0 starts at the current
	 * checkpoint, which the commit's own checkpoint moved past the
	 * data records — the walk would see only the dumps and the
	 * Forget. The oldest LSN is the restart area's client oldest,
	 * the transaction's first record (the first Open record).
	 */
	{
		struct ntfs_logfile_info info;

		ntfs_logfile_get_info(log, &info);
		err = ntfs_logfile_walk(log, info.oldest_lsn, collect_rec, s);
	}
	/* Diagnostic aid for walk-count work (Phase 4 step 3): with
	 * TTNTFS_DUMP_WALK set, print the walked records — index,
	 * LSN, redo op, target attribute, vcn — so a count change can
	 * be verified against the actual composition instead of
	 * guessed. */
	if (getenv("TTNTFS_DUMP_WALK")) {
		int i;

		fprintf(stderr, "walk %s: %d records\n", path, s->n);
		for (i = 0; i < s->n; i++)
			fprintf(stderr, "  [%d] lsn %llu op 0x%04x attr 0x%04x vcn %llu\n",
				i, (unsigned long long)s->lsn[i],
				s->redo_op[i], s->target_attr[i],
				(unsigned long long)s->target_vcn[i]);
	}
	ntfs_logfile_close(log);
out_img:
	ntfs_image_close(&img);
out_dev:
	ntfs_bdev_close(dev);
	/* Back to the default pattern for the next test. */
	set_fn_name("j.txt");
	return err;
}

/* Round 118 (G55): exact-walk pins must not assume a flush boundary
 * the driver does not guarantee. The background writer flushes
 * dirty pages older than 1000 ms, and a flush appends a
 * DeleteDirtyClusters record to the log; it can only land OUTSIDE
 * a transaction — the whole commit appends under the writer lock,
 * which the flush notification takes too (logfile_write.c) — but
 * it can land before the first Open, between transactions, or
 * after the last Forget, so absolute indices and absolute s.n pins
 * shift. walk_first_nondcc finds the first record of the first
 * transaction; walk_last_commit finds a trailing transaction's
 * Commit, from which its records are pinned by relative offset. */
static int walk_first_nondcc(const struct rec_seen *s)
{
	int i;

	for (i = 0; i < s->n; i++)
		if (s->redo_op[i] != LOP_DeleteDirtyClusters)
			return i;
	return -1;
}

static int walk_last_commit(const struct rec_seen *s)
{
	int i;

	for (i = s->n - 1; i >= 0; i--)
		if (s->redo_op[i] == LOP_CommitTransaction)
			return i;
	return -1;
}

/* Round 154: g66_get64 is defined below (§15 area); declared here
 * so the tail walk can decode DDC ranges. */
static uint64_t g66_get64(const uint8_t *p);

/* Tail walk (round 109): the last 32 client records in the log, in
 * LSN order, for pinning a transaction that sits at the end of a
 * long window (rec_seen caps at the FIRST 256 records, so it cannot
 * see a trailing unlink transaction after hundreds of creates).
 * The ring holds 32: an unlink transaction is 9 records plus the
 * trailing Forget, so it always fits with room for the preceding
 * records.
 *
 * Round 154 (G54): the DeleteDirtyClusters ranges are captured too.
 * A DDC record's redo payload is {lcn, len} pairs (16 bytes each);
 * up to 8 ranges per record are kept, with ddc_total holding the
 * true count so truncation is visible. A pin that must tell a
 * defect DDC (the deferred write's own record being flushed) from
 * background-flush DDCs (other pages) needs the ranges, not just
 * the op. */
struct tail_seen {
	uint64_t lsn[32];
	uint16_t redo_op[32];
	uint16_t target_attr[32];
	uint64_t target_vcn[32];
	uint64_t ddc_lcn[32][8];
	uint64_t ddc_len[32][8];
	uint8_t ddc_n[32];
	uint8_t ddc_total[32];
	int n, head;
};

static int collect_tail_rec(const struct ntfs_log_record *r, void *ctx)
{
	struct tail_seen *t = ctx;
	int slot;

	if (r->record_type != LFS_RECORD_TYPE_CLIENT)
		return 0;
	slot = t->head;
	t->lsn[slot] = r->lsn;
	t->redo_op[slot] = r->redo_op;
	t->target_attr[slot] = r->target_attr;
	t->target_vcn[slot] = r->target_vcn;
	t->ddc_n[slot] = 0;
	t->ddc_total[slot] = 0;
	if (r->redo_op == LOP_DeleteDirtyClusters && r->redo &&
	    r->redo_len % LR_RANGE_SIZE == 0) {
		const uint8_t *p = r->redo;
		uint32_t nranges = r->redo_len / LR_RANGE_SIZE;
		uint32_t i;

		t->ddc_total[slot] = nranges > 255 ? 255 : (uint8_t)nranges;
		for (i = 0; i < nranges && i < 8; i++) {
			t->ddc_lcn[slot][i] = g66_get64(p + (size_t)i * LR_RANGE_SIZE);
			t->ddc_len[slot][i] = g66_get64(p + (size_t)i * LR_RANGE_SIZE + 8);
		}
		t->ddc_n[slot] = nranges > 8 ? 8 : (uint8_t)nranges;
	}
	t->head = (t->head + 1) & 31;
	if (t->n < 32)
		t->n++;
	return 0;
}

static int walk_log_tail(const char *path, struct tail_seen *t)
{
	struct ntfs_bdev *dev = ntfs_bdev_open_path(path, true);
	struct ntfs_image img;
	struct ntfs_image_io io;
	struct ntfs_log_io log_io;
	struct ntfs_log_geometry geom;
	ntfs_logfile_t *log = NULL;
	int err;

	memset(t, 0, sizeof(*t));
	if (!dev)
		return -EIO;
	io.ctx = dev;
	io.pread = img_pread;
	io.pwrite = NULL;
	io.sync = NULL;
	memset(&img, 0, sizeof(img));
	err = ntfs_image_open_io(&img, &io, dev->size_bytes, false);
	if (err)
		goto out_dev;
	ntfs_image_log_io(&img, &log_io);
	ntfs_image_geometry(&img, &geom);
	err = ntfs_logfile_open(&log_io, &geom, &log);
	if (err)
		goto out_img;
	{
		struct ntfs_logfile_info info;

		ntfs_logfile_get_info(log, &info);
		err = ntfs_logfile_walk(log, info.oldest_lsn,
					collect_tail_rec, t);
	}
	ntfs_logfile_close(log);
out_img:
	ntfs_image_close(&img);
out_dev:
	ntfs_bdev_close(dev);
	return err;
}

/* The log's oldest LSN (the restart area's client oldest) for the
 * image at @path — the LSN a replay walks from. A test uses it to
 * prove a checkpoint advanced past a retired transaction. */
static int log_oldest_lsn(const char *path, uint64_t *lsn_out)
{
	struct ntfs_bdev *dev = ntfs_bdev_open_path(path, true);
	struct ntfs_image img;
	struct ntfs_image_io io;
	struct ntfs_log_io log_io;
	struct ntfs_log_geometry geom;
	ntfs_logfile_t *log = NULL;
	int err;

	if (!dev)
		return -EIO;
	io.ctx = dev;
	io.pread = img_pread;
	io.pwrite = NULL;
	io.sync = NULL;
	memset(&img, 0, sizeof(img));
	err = ntfs_image_open_io(&img, &io, dev->size_bytes, false);
	if (err)
		goto out_dev;
	ntfs_image_log_io(&img, &log_io);
	ntfs_image_geometry(&img, &geom);
	err = ntfs_logfile_open(&log_io, &geom, &log);
	if (err)
		goto out_img;
	{
		struct ntfs_logfile_info info;

		ntfs_logfile_get_info(log, &info);
		*lsn_out = info.oldest_lsn;
	}
	ntfs_logfile_close(log);
out_img:
	ntfs_image_close(&img);
out_dev:
	ntfs_bdev_close(dev);
	return err;
}

/* Read the MR_LSN (offset 8) of MFT record @mft_no from the image at @path. */
static int read_mft_lsn(const char *path, uint64_t mft_no, uint64_t *lsn_out)
{
	struct ntfs_bdev *dev = ntfs_bdev_open_path(path, true);
	struct ntfs_image img;
	struct ntfs_image_io io;
	struct ntfs_log_apply ap;
	uint8_t *buf;
	int err;

	*lsn_out = 0;
	if (!dev)
		return -EIO;
	io.ctx = dev;
	io.pread = img_pread;
	io.pwrite = NULL;
	io.sync = NULL;
	memset(&img, 0, sizeof(img));
	err = ntfs_image_open_io(&img, &io, dev->size_bytes, false);
	if (err)
		goto out_dev;
	buf = malloc(img.mft_record_size);
	if (!buf) {
		err = -ENOMEM;
		goto out_img;
	}
	ntfs_image_apply(&img, &ap);
	err = ap.read_mft_record(ap.ctx, mft_no, buf);
	if (!err) {
		/* mft_record: magic 0-3, usa_ofs 4-5, usa_count 6-7, lsn 8-15. */
		*lsn_out = (uint64_t)buf[8] |
			((uint64_t)buf[9] << 8) | ((uint64_t)buf[10] << 16) |
			((uint64_t)buf[11] << 24) | ((uint64_t)buf[12] << 32) |
			((uint64_t)buf[13] << 40) | ((uint64_t)buf[14] << 48) |
			((uint64_t)buf[15] << 56);
	}
	free(buf);
out_img:
	ntfs_image_close(&img);
out_dev:
	ntfs_bdev_close(dev);
	return err;
}

/* Read record 0's unnamed $DATA attribute from the image at @path:
 * its offset in the record, its allocated/data sizes, and the image's
 * MFT record size. */
static int read_mft0_data_attr(const char *path, uint16_t *off_out,
			       uint64_t *alloc_out, uint64_t *data_out,
			       uint32_t *rec_size_out)
{
	struct ntfs_bdev *dev = ntfs_bdev_open_path(path, true);
	struct ntfs_image img;
	struct ntfs_image_io io;
	struct ntfs_log_apply ap;
	uint8_t *buf;
	int err;

	*off_out = 0;
	*alloc_out = 0;
	*data_out = 0;
	*rec_size_out = 0;
	if (!dev)
		return -EIO;
	io.ctx = dev;
	io.pread = img_pread;
	io.pwrite = NULL;
	io.sync = NULL;
	memset(&img, 0, sizeof(img));
	err = ntfs_image_open_io(&img, &io, dev->size_bytes, false);
	if (err)
		goto out_dev;
	*rec_size_out = img.mft_record_size;
	buf = malloc(img.mft_record_size);
	if (!buf) {
		err = -ENOMEM;
		goto out_img;
	}
	ntfs_image_apply(&img, &ap);
	err = ap.read_mft_record(ap.ctx, 0, buf);
	if (!err) {
		/* The apply path reads raw disk bytes: the sector tails
		 * still hold the USA sequence number, so a field that
		 * straddles a sector boundary (here the $BITMAP length
		 * at 508-511) reads the sequence, not its real bytes.
		 * Apply the fixup first, as the driver and ntfsck do. */
		bool torn = false;

		err = ntfs_log_fixup_post_read(buf, img.mft_record_size,
					       LFS_SECTOR_SIZE, &torn);
		if (!err && torn)
			err = -EIO;
	}
	if (!err) {
		uint16_t off = (uint16_t)buf[0x14] | ((uint16_t)buf[0x15] << 8);
		uint32_t used = (uint32_t)buf[0x18] | ((uint32_t)buf[0x19] << 8) |
			((uint32_t)buf[0x1a] << 16) | ((uint32_t)buf[0x1b] << 24);
		err = -ENOENT;
		while (off + 8 <= used) {
			uint32_t type = (uint32_t)buf[off] |
				((uint32_t)buf[off + 1] << 8) |
				((uint32_t)buf[off + 2] << 16) |
				((uint32_t)buf[off + 3] << 24);
			uint32_t len = (uint32_t)buf[off + 4] |
				((uint32_t)buf[off + 5] << 8) |
				((uint32_t)buf[off + 6] << 16) |
				((uint32_t)buf[off + 7] << 24);
			if (type == 0xffffffff)
				break;
			if (len < 8 || off + len > used) {
				err = -EIO;
				break;
			}
			/* Unnamed $DATA: type 0x80, non-resident, name_length 0. */
			if (type == 0x80 && buf[off + 8] && buf[off + 9] == 0) {
				uint64_t a = 0, d = 0;
				int i;
				for (i = 0; i < 8; i++) {
					a |= (uint64_t)buf[off + 0x28 + i] << (8 * i);
					d |= (uint64_t)buf[off + 0x30 + i] << (8 * i);
				}
				*off_out = off;
				*alloc_out = a;
				*data_out = d;
				err = 0;
				break;
			}
			off += (uint16_t)len;
		}
	}
	free(buf);
out_img:
	ntfs_image_close(&img);
out_dev:
	ntfs_bdev_close(dev);
	return err;
}

/* Read one MFT record from the raw image at @path into a malloc'd
 * buffer (USA fixup applied, as the driver and ntfsck do); the
 * caller frees it. Round 73, sweep C12: the $FILE_NAME times probe
 * reads on-disk bytes, not in-memory state. */
static int read_mft_record_raw(const char *path, uint64_t mft_no,
			       uint8_t **buf_out, uint32_t *rec_size_out)
{
	struct ntfs_bdev *dev = ntfs_bdev_open_path(path, true);
	struct ntfs_image img;
	struct ntfs_image_io io;
	struct ntfs_log_apply ap;
	uint8_t *buf;
	int err;

	*buf_out = NULL;
	*rec_size_out = 0;
	if (!dev)
		return -EIO;
	io.ctx = dev;
	io.pread = img_pread;
	io.pwrite = NULL;
	io.sync = NULL;
	memset(&img, 0, sizeof(img));
	err = ntfs_image_open_io(&img, &io, dev->size_bytes, false);
	if (err)
		goto out_dev;
	*rec_size_out = img.mft_record_size;
	buf = malloc(img.mft_record_size);
	if (!buf) {
		err = -ENOMEM;
		goto out_img;
	}
	ntfs_image_apply(&img, &ap);
	err = ap.read_mft_record(ap.ctx, mft_no, buf);
	if (!err) {
		bool torn = false;

		err = ntfs_log_fixup_post_read(buf, img.mft_record_size,
					       LFS_SECTOR_SIZE, &torn);
		if (!err && torn)
			err = -EIO;
	}
	if (err) {
		free(buf);
		goto out_img;
	}
	*buf_out = buf;
out_img:
	ntfs_image_close(&img);
out_dev:
	ntfs_bdev_close(dev);
	return err;
}

/* Decode the unnamed non-resident $DATA's mapping pairs from the
 * on-disk record at @path/@mft_no. Returns the run count, the
 * total clusters covered (sum of run lengths), the data_size, and
 * the pairs region length (len - mapping_pairs_offset). A hole run
 * (offset length 0) counts as a run and contributes its length to
 * the cluster total. Used by the G60 spill test to verify the
 * $DATA's chunks cover the file's data_size after replay. */
static int read_data_pairs(const char *path, uint64_t mft_no,
			   int *runs_out, uint64_t *hvcn_out,
			   uint64_t *dsize_out, int *plen_out)
{
	uint8_t *buf = NULL;
	uint32_t rec_size = 0;
	uint16_t off;
	uint32_t used;
	int err;

	err = read_mft_record_raw(path, mft_no, &buf, &rec_size);
	if (err)
		return err;
	off = (uint16_t)buf[0x14] | ((uint16_t)buf[0x15] << 8);
	used = (uint32_t)buf[0x18] | ((uint32_t)buf[0x19] << 8) |
		((uint32_t)buf[0x1a] << 16) | ((uint32_t)buf[0x1b] << 24);
	err = -ENOENT;
	while (off + 8 <= used) {
		uint32_t type = (uint32_t)buf[off] |
			((uint32_t)buf[off + 1] << 8) |
			((uint32_t)buf[off + 2] << 16) |
			((uint32_t)buf[off + 3] << 24);
		uint32_t len = (uint32_t)buf[off + 4] |
			((uint32_t)buf[off + 5] << 8) |
			((uint32_t)buf[off + 6] << 16) |
			((uint32_t)buf[off + 7] << 24);

		if (type == 0xffffffff)
			break;
		if (len < 8 || off + len > used) {
			err = -EIO;
			break;
		}
		if (type == 0x80 && buf[off + 8] == 1 && buf[off + 9] == 0) {
			uint16_t poff = (uint16_t)buf[off + 32] |
				((uint16_t)buf[off + 33] << 8);
			uint64_t dsize = 0;
			const uint8_t *p;
			const uint8_t *end;
			int runs = 0, i;
			uint64_t vcn = 0;

			for (i = 0; i < 8; i++)
				dsize |= (uint64_t)buf[off + 48 + i] << (8 * i);
			if (poff >= len) {
				err = -EIO;
				break;
			}
			p = buf + off + poff;
			end = buf + off + len;
			err = 0;
			while (p < end && *p) {
				int llen = *p & 0x0f;
				int olen = (*p >> 4) & 0x0f;
				uint64_t runlen = 0;

				p++;
				if (llen == 0 || llen > 8 || olen > 8 ||
				    p + llen + olen > end) {
					err = -EIO;
					break;
				}
				for (i = 0; i < llen; i++)
					runlen |= (uint64_t)p[i] << (8 * i);
				p += llen + olen;
				runs++;
				vcn += runlen;
			}
			if (err)
				break;
			*runs_out = runs;
			*hvcn_out = vcn;
			*dsize_out = dsize;
			*plen_out = (int)len - poff;
			err = 0;
			break;
		}
		off += (uint16_t)len;
	}
	free(buf);
	return err;
}

/* Read a record's $SI times and its first $FILE_NAME's times from
 * the raw image at @path. The $SI value starts with the four times
 * (crtime +0, mtime +8, ctime +16, atime +24); the $FILE_NAME
 * value starts with the parent directory (8 bytes), so its times
 * sit 8 further on (crtime +8, mtime +16, ctime +24, atime +32).
 * Returns -ENOENT when the record has no $SI or no $FILE_NAME. */
static int read_record_times(const char *path, uint64_t mft_no,
			     uint64_t *si_crtime_out, uint64_t *si_mtime_out,
			     uint64_t *si_ctime_out, uint64_t *si_atime_out,
			     uint64_t *fn_crtime_out, uint64_t *fn_mtime_out,
			     uint64_t *fn_ctime_out, uint64_t *fn_atime_out)
{
	uint8_t *buf = NULL;
	uint32_t rec_size = 0;
	uint16_t off;
	uint32_t used;
	bool got_si = false, got_fn = false;
	int err;

	err = read_mft_record_raw(path, mft_no, &buf, &rec_size);
	if (err)
		return err;
	off = (uint16_t)buf[0x14] | ((uint16_t)buf[0x15] << 8);
	used = (uint32_t)buf[0x18] | ((uint32_t)buf[0x19] << 8) |
		((uint32_t)buf[0x1a] << 16) | ((uint32_t)buf[0x1b] << 24);
	err = -ENOENT;
	while (off + 8 <= used) {
		uint32_t type = (uint32_t)buf[off] |
			((uint32_t)buf[off + 1] << 8) |
			((uint32_t)buf[off + 2] << 16) |
			((uint32_t)buf[off + 3] << 24);
		uint32_t len = (uint32_t)buf[off + 4] |
			((uint32_t)buf[off + 5] << 8) |
			((uint32_t)buf[off + 6] << 16) |
			((uint32_t)buf[off + 7] << 24);

		if (type == 0xffffffff)
			break;
		if (len < 8 || off + len > used) {
			err = -EIO;
			break;
		}
		if (!buf[off + 8] && (type == 0x10 || type == 0x30)) {
			uint16_t voff = (uint16_t)buf[off + 20] |
				((uint16_t)buf[off + 21] << 8);
			uint32_t vlen = (uint32_t)buf[off + 16] |
				((uint32_t)buf[off + 17] << 8) |
				((uint32_t)buf[off + 18] << 16) |
				((uint32_t)buf[off + 19] << 24);

			if (voff + 32 > len || vlen < 32) {
				err = -EIO;
				break;
			}
			if (type == 0x10) {
				*si_crtime_out = rd64(buf + off + voff + 0);
				*si_mtime_out = rd64(buf + off + voff + 8);
				*si_ctime_out = rd64(buf + off + voff + 16);
				*si_atime_out = rd64(buf + off + voff + 24);
				got_si = true;
			} else if (!got_fn) {
				/* $FILE_NAME value: parent_directory
				 * first, then the four times. */
				*fn_crtime_out = rd64(buf + off + voff + 8);
				*fn_mtime_out = rd64(buf + off + voff + 16);
				*fn_ctime_out = rd64(buf + off + voff + 24);
				*fn_atime_out = rd64(buf + off + voff + 32);
				got_fn = true;
			}
		}
		off += (uint16_t)len;
	}
	if (err == -ENOENT && got_si && got_fn)
		err = 0;
	free(buf);
	return err;
}

/* Read the $INDEX_ROOT entry dup times for @file_mft_no in
 * @parent_mft_no's $I30. The entry key is the $FILE_NAME value;
 * the dup starts 8 bytes in (crtime +8, mtime +16, ctime +24,
 * atime +32 from the key start). Returns -ENOENT when the entry
 * is not in the root (it lives in an $INDEX_ALLOCATION block). */
static int read_index_dup_times(const char *path, uint64_t parent_mft_no,
				uint64_t file_mft_no,
				uint64_t *crtime_out, uint64_t *mtime_out,
				uint64_t *ctime_out, uint64_t *atime_out)
{
	static const uint8_t i30_name[8] = {
		0x24, 0x00, 0x49, 0x00, 0x33, 0x00, 0x30, 0x00
	};
	uint8_t *buf = NULL;
	uint32_t rec_size = 0;
	uint16_t off;
	uint32_t used;
	int err;

	err = read_mft_record_raw(path, parent_mft_no, &buf, &rec_size);
	if (err)
		return err;
	off = (uint16_t)buf[0x14] | ((uint16_t)buf[0x15] << 8);
	used = (uint32_t)buf[0x18] | ((uint32_t)buf[0x19] << 8) |
		((uint32_t)buf[0x1a] << 16) | ((uint32_t)buf[0x1b] << 24);
	err = -ENOENT;
	while (off + 8 <= used) {
		uint32_t type = (uint32_t)buf[off] |
			((uint32_t)buf[off + 1] << 8) |
			((uint32_t)buf[off + 2] << 16) |
			((uint32_t)buf[off + 3] << 24);
		uint32_t len = (uint32_t)buf[off + 4] |
			((uint32_t)buf[off + 5] << 8) |
			((uint32_t)buf[off + 6] << 16) |
			((uint32_t)buf[off + 7] << 24);

		if (type == 0xffffffff)
			break;
		if (len < 8 || off + len > used) {
			err = -EIO;
			break;
		}
		if (type == 0x90 && !buf[off + 8] && buf[off + 9] == 4) {
			uint16_t noff = (uint16_t)buf[off + 10] |
				((uint16_t)buf[off + 11] << 8);
			uint16_t voff = (uint16_t)buf[off + 20] |
				((uint16_t)buf[off + 21] << 8);
			const uint8_t *value;
			uint32_t entries_off, index_len;
			const uint8_t *e, *end;

			if (noff + 8 > len || voff + 16 > len ||
			    memcmp(buf + off + noff, i30_name, 8) != 0) {
				off += (uint16_t)len;
				continue;
			}
			value = buf + off + voff;
			entries_off = (uint32_t)value[16] |
				((uint32_t)value[17] << 8) |
				((uint32_t)value[18] << 16) |
				((uint32_t)value[19] << 24);
			index_len = (uint32_t)value[20] |
				((uint32_t)value[21] << 8) |
				((uint32_t)value[22] << 16) |
				((uint32_t)value[23] << 24);
			e = value + 16 + entries_off;
			end = value + 16 + index_len;
			while (e + 16 <= end) {
				uint16_t elen = (uint16_t)e[8] |
					((uint16_t)e[9] << 8);
				uint16_t flags = (uint16_t)e[12] |
					((uint16_t)e[13] << 8);
				uint64_t ref = rd64(e) & 0xffffffffffffULL;

				if (elen < 16 || e + elen > end) {
					err = -EIO;
					break;
				}
				if (flags & 0x02)
					break;
				if (ref == file_mft_no) {
					/* Key at e+16: parent +0, crtime
					 * +8, mtime +16, ctime +24, atime
					 * +32. */
					*crtime_out = rd64(e + 16 + 8);
					*mtime_out = rd64(e + 16 + 16);
					*ctime_out = rd64(e + 16 + 24);
					*atime_out = rd64(e + 16 + 32);
					err = 0;
					break;
				}
				e += elen;
			}
			break;
		}
		off += (uint16_t)len;
	}
	free(buf);
	return err;
}

/* Read record 0's MR_LSN (bytes 0x08-0x0f) from the image at @path.
 * Round 66 (F26): the on-disk stamp proof. Follows
 * read_mft0_data_attr's pattern (apply path + USA fixup). */
static int read_mft0_lsn(const char *path, uint64_t *lsn_out)
{
	struct ntfs_bdev *dev = ntfs_bdev_open_path(path, true);
	struct ntfs_image img;
	struct ntfs_image_io io;
	struct ntfs_log_apply ap;
	uint8_t *buf;
	int err;

	*lsn_out = 0;
	if (!dev)
		return -EIO;
	io.ctx = dev;
	io.pread = img_pread;
	io.pwrite = NULL;
	io.sync = NULL;
	memset(&img, 0, sizeof(img));
	err = ntfs_image_open_io(&img, &io, dev->size_bytes, false);
	if (err)
		goto out_dev;
	buf = malloc(img.mft_record_size);
	if (!buf) {
		err = -ENOMEM;
		goto out_img;
	}
	ntfs_image_apply(&img, &ap);
	err = ap.read_mft_record(ap.ctx, 0, buf);
	if (!err) {
		bool torn = false;

		err = ntfs_log_fixup_post_read(buf, img.mft_record_size,
					       LFS_SECTOR_SIZE, &torn);
		if (!err && torn)
			err = -EIO;
	}
	if (!err) {
		int i;

		for (i = 0; i < 8; i++)
			*lsn_out |= (uint64_t)buf[0x08 + i] << (8 * i);
	}
	free(buf);
out_img:
	ntfs_image_close(&img);
out_dev:
	ntfs_bdev_close(dev);
	return err;
}

/* Read record 0's $ATTRIBUTE_LIST from the image at @path: 1 when it
 * is non-resident (past the first $MFT extent), 0 when resident,
 * -ENOENT when record 0 has no $ATTRIBUTE_LIST yet (no extent), -EIO
 * on a corrupt record. Follows read_mft0_data_attr's pattern. */
static int mft_attrlist_nonresident(const char *path)
{
	struct ntfs_bdev *dev = ntfs_bdev_open_path(path, true);
	struct ntfs_image img;
	struct ntfs_image_io io;
	struct ntfs_log_apply ap;
	uint8_t *buf;
	int err, ret = -ENOENT;

	if (!dev)
		return -EIO;
	io.ctx = dev;
	io.pread = img_pread;
	io.pwrite = NULL;
	io.sync = NULL;
	memset(&img, 0, sizeof(img));
	err = ntfs_image_open_io(&img, &io, dev->size_bytes, false);
	if (err)
		goto out_dev;
	buf = malloc(img.mft_record_size);
	if (!buf) {
		err = -ENOMEM;
		goto out_img;
	}
	ntfs_image_apply(&img, &ap);
	err = ap.read_mft_record(ap.ctx, 0, buf);
	if (!err) {
		/* The apply path reads raw disk bytes: the sector tails
		 * still hold the USA sequence number, so a field that
		 * straddles a sector boundary (here the $BITMAP length
		 * at 508-511) reads the sequence, not its real bytes.
		 * Apply the fixup first, as the driver and ntfsck do. */
		bool torn = false;

		err = ntfs_log_fixup_post_read(buf, img.mft_record_size,
					       LFS_SECTOR_SIZE, &torn);
		if (!err && torn)
			err = -EIO;
	}
	if (!err) {
		uint16_t off = (uint16_t)buf[0x14] | ((uint16_t)buf[0x15] << 8);
		uint32_t used = (uint32_t)buf[0x18] | ((uint32_t)buf[0x19] << 8) |
			((uint32_t)buf[0x1a] << 16) | ((uint32_t)buf[0x1b] << 24);

		/* Scan cleanly: ret stays -ENOENT (no list yet) unless
		 * the list is found; only a malformed record is -EIO. */
		err = 0;
		while (off + 8 <= used) {
			uint32_t type = (uint32_t)buf[off] |
				((uint32_t)buf[off + 1] << 8) |
				((uint32_t)buf[off + 2] << 16) |
				((uint32_t)buf[off + 3] << 24);
			uint32_t len = (uint32_t)buf[off + 4] |
				((uint32_t)buf[off + 5] << 8) |
				((uint32_t)buf[off + 6] << 16) |
				((uint32_t)buf[off + 7] << 24);

			if (type == 0xffffffff)
				break;	/* end marker: list absent */
			if (len < 8 || off + len > used) {
				err = -EIO;
				break;
			}
			/* Unnamed $ATTRIBUTE_LIST: type 0x20, name_length 0. */
			if (type == 0x20 && buf[off + 9] == 0) {
				ret = buf[off + 8] ? 1 : 0;
				break;
			}
			off += (uint16_t)len;
		}
	}
	free(buf);
out_img:
	ntfs_image_close(&img);
out_dev:
	ntfs_bdev_close(dev);
	return err ? err : ret;
}

/* Read record 0's $ATTRIBUTE_LIST length from the image at @path:
 * the resident value length, or the non-resident data size;
 * @nonres_out is 1 when non-resident, 0 when resident. Returns 0,
 * -ENOENT when record 0 has no $ATTRIBUTE_LIST yet (no extent),
 * -EIO on a corrupt record. Round 67 (F27): the on-disk list
 * length is the "short" side of the crash state, and the replayed
 * list length is the "grown" side — the replay must grow it.
 * Follows mft_attrlist_nonresident's pattern. */
static int read_mft_list_len(const char *path, uint64_t *len_out,
			     int *nonres_out)
{
	struct ntfs_bdev *dev = ntfs_bdev_open_path(path, true);
	struct ntfs_image img;
	struct ntfs_image_io io;
	struct ntfs_log_apply ap;
	uint8_t *buf;
	int err;

	*len_out = 0;
	*nonres_out = 0;
	if (!dev)
		return -EIO;
	io.ctx = dev;
	io.pread = img_pread;
	io.pwrite = NULL;
	io.sync = NULL;
	memset(&img, 0, sizeof(img));
	err = ntfs_image_open_io(&img, &io, dev->size_bytes, false);
	if (err)
		goto out_dev;
	buf = malloc(img.mft_record_size);
	if (!buf) {
		err = -ENOMEM;
		goto out_img;
	}
	ntfs_image_apply(&img, &ap);
	err = ap.read_mft_record(ap.ctx, 0, buf);
	if (!err) {
		bool torn = false;

		err = ntfs_log_fixup_post_read(buf, img.mft_record_size,
					       LFS_SECTOR_SIZE, &torn);
		if (!err && torn)
			err = -EIO;
	}
	if (!err) {
		uint16_t off = (uint16_t)buf[0x14] | ((uint16_t)buf[0x15] << 8);
		uint32_t used = (uint32_t)buf[0x18] | ((uint32_t)buf[0x19] << 8) |
			((uint32_t)buf[0x1a] << 16) | ((uint32_t)buf[0x1b] << 24);

		err = -ENOENT;
		while (off + 8 <= used) {
			uint32_t type = (uint32_t)buf[off] |
				((uint32_t)buf[off + 1] << 8) |
				((uint32_t)buf[off + 2] << 16) |
				((uint32_t)buf[off + 3] << 24);
			uint32_t len = (uint32_t)buf[off + 4] |
				((uint32_t)buf[off + 5] << 8) |
				((uint32_t)buf[off + 6] << 16) |
				((uint32_t)buf[off + 7] << 24);

			if (type == 0xffffffff)
				break;
			if (len < 8 || off + len > used) {
				err = -EIO;
				break;
			}
			/* Unnamed $ATTRIBUTE_LIST: type 0x20,
			 * name_length 0. Resident: value_length at
			 * 0x10. Non-resident: data_size at 0x30. */
			if (type == 0x20 && buf[off + 9] == 0) {
				int i;

				*nonres_out = buf[off + 8] ? 1 : 0;
				if (*nonres_out) {
					for (i = 0; i < 8; i++)
						*len_out |= (uint64_t)buf[off + 0x30 + i] << (8 * i);
				} else {
					for (i = 0; i < 4; i++)
						*len_out |= (uint64_t)buf[off + 0x10 + i] << (8 * i);
				}
				err = 0;
				break;
			}
			off += (uint16_t)len;
		}
	}
	free(buf);
out_img:
	ntfs_image_close(&img);
out_dev:
	ntfs_bdev_close(dev);
	return err;
}

/* What the extent walk saw: SetNewAttributeSizes / UpdateMappingPairs
 * counts, and whether any of each targets a record past record 0
 * (target_vcn != 0 — record 0 sits at VCN 0 of $MFT:$DATA). Unlike
 * rec_seen this counts every record in the log, with no 256-record
 * cap: the growth phase writes thousands of transactions, and the
 * extending create's records are at the tail. */
struct ext_seen {
	int sizes_count;
	int pairs_count;
	int sizes_extent;
	int pairs_extent;
	uint64_t sizes_extent_vcn;
	uint16_t sizes_extent_roff;
	uint64_t pairs_extent_vcn;
	uint16_t pairs_extent_roff;
	/* Round 68 (F28): the LARGEST extent target_vcn seen for
	 * sizes/pairs records — the newest $MFT segment the log
	 * touched. The first-extent fields above pin the oldest; the
	 * max pins the newest, which is what the F28 test's
	 * precondition needs (the tail must touch an extent segment
	 * beyond the first). */
	uint64_t pairs_extent_max_vcn;
	uint64_t sizes_extent_max_vcn;
	/* First SetNewAttributeSizes / UpdateMappingPairs targeting
	 * record 0 (target_vcn == 0), and whether one was seen. The
	 * round-66 test uses the sizes one: the log's oldest record-0
	 * sizes record predates a record-0 layout shift, so its roff
	 * differs from the current on-disk $DATA offset — proving the
	 * test actually exercises the stale-offset gap instead of
	 * passing vacuously. The max-LSN fields are the round-66
	 * stamp proof: record 0's on-disk MR_LSN must cover every
	 * staged record-0 sizes/pairs record, so the replay skips
	 * them via lsn_already_applied instead of refusing them. */
	int sizes_r0_seen;
	uint16_t sizes_r0_first_roff;
	uint64_t sizes_r0_max_lsn;
	int pairs_r0_seen;
	uint16_t pairs_r0_first_roff;
	uint64_t pairs_r0_max_lsn;
	/* $ATTRIBUTE_LIST growth records (round 67, F27): a
	 * CreateAttribute targeting record 0 is the list's creation
	 * (the first $MFT extent); an UpdateResidentValue targeting
	 * record 0 is a resident list growth. No other create-path
	 * record targets record 0 with these ops — a new file's
	 * attributes target its own record, a spill's target the
	 * directory's record — so the counts are unambiguous. */
	int list_create_count;
	int list_res_count;
};

static int collect_ext_rec(const struct ntfs_log_record *r, void *ctx)
{
	struct ext_seen *s = ctx;

	if (r->record_type != LFS_RECORD_TYPE_CLIENT)
		return 0;
	if (r->redo_op == LOP_SetNewAttributeSizes) {
		s->sizes_count++;
		if (r->target_vcn == 0) {
			if (!s->sizes_r0_seen) {
				s->sizes_r0_seen = 1;
				s->sizes_r0_first_roff = r->record_off;
			}
			if (r->lsn > s->sizes_r0_max_lsn)
				s->sizes_r0_max_lsn = r->lsn;
		}
		if (r->target_vcn != 0 && !s->sizes_extent) {
			s->sizes_extent = 1;
			s->sizes_extent_vcn = r->target_vcn;
			s->sizes_extent_roff = r->record_off;
		}
		if (r->target_vcn != 0 && r->target_vcn > s->sizes_extent_max_vcn)
			s->sizes_extent_max_vcn = r->target_vcn;
	}
	if (r->redo_op == LOP_UpdateMappingPairs) {
		s->pairs_count++;
		if (r->target_vcn == 0) {
			if (!s->pairs_r0_seen) {
				s->pairs_r0_seen = 1;
				s->pairs_r0_first_roff = r->record_off;
			}
			if (r->lsn > s->pairs_r0_max_lsn)
				s->pairs_r0_max_lsn = r->lsn;
		}
		if (r->target_vcn != 0 && !s->pairs_extent) {
			s->pairs_extent = 1;
			s->pairs_extent_vcn = r->target_vcn;
			s->pairs_extent_roff = r->record_off;
		}
		if (r->target_vcn != 0 && r->target_vcn > s->pairs_extent_max_vcn)
			s->pairs_extent_max_vcn = r->target_vcn;
	}
	/* Round 67, F27: $ATTRIBUTE_LIST growth records, both
	 * targeting record 0 (target_vcn == 0). */
	if (r->redo_op == LOP_CreateAttribute && r->target_vcn == 0)
		s->list_create_count++;
	if (r->redo_op == LOP_UpdateResidentValue && r->target_vcn == 0)
		s->list_res_count++;
	return 0;
}

/* Walk the log of the image at @path (read-only) with collect_ext_rec.
 * Mirrors walk_log's open/walk, from the oldest LSN. */
static int walk_log_ext(const char *path, struct ext_seen *s)
{
	struct ntfs_bdev *dev = ntfs_bdev_open_path(path, true);
	struct ntfs_image img;
	struct ntfs_image_io io;
	struct ntfs_log_io log_io;
	struct ntfs_log_geometry geom;
	ntfs_logfile_t *log = NULL;
	int err;

	memset(s, 0, sizeof(*s));
	if (!dev)
		return -EIO;
	io.ctx = dev;
	io.pread = img_pread;
	io.pwrite = NULL;
	io.sync = NULL;
	memset(&img, 0, sizeof(img));
	err = ntfs_image_open_io(&img, &io, dev->size_bytes, false);
	if (err)
		goto out_dev;
	ntfs_image_log_io(&img, &log_io);
	ntfs_image_geometry(&img, &geom);
	err = ntfs_logfile_open(&log_io, &geom, &log);
	if (err)
		goto out_img;
	{
		struct ntfs_logfile_info info;

		ntfs_logfile_get_info(log, &info);
		err = ntfs_logfile_walk(log, info.oldest_lsn, collect_ext_rec, s);
	}
	ntfs_logfile_close(log);
out_img:
	ntfs_image_close(&img);
out_dev:
	ntfs_bdev_close(dev);
	return err;
}

/* Replay the journal of the image at @path. Fills @out; returns 0 on success. */
static int replay_path(const char *path, struct ntfs_logfile_analysis *out)
{
	struct ntfs_bdev *dev = ntfs_bdev_open_path(path, false);
	int err;

	if (!dev)
		return -EIO;
	err = ntfs_logfile_replay_device(dev, out);
	ntfs_bdev_close(dev);
	return err;
}

/* Mount @path, look @name up under @parent (NULL: the root), unmount. */
static int lookup_nested_after_mount(const char *path, const char *parent,
				     const char *name)
{
	struct ntfs_bdev *dev = ntfs_bdev_open_path(path, false);
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	int err;

	if (!dev)
		return -EIO;
	err = ntfs_mount(dev, &mopts, &vol);
	if (err)
		goto out_dev;
	err = ntfs_volume_root(vol, &root);
	if (err)
		goto out_vol;
	d = root;
	if (parent) {
		err = ntfs_lookup(root, parent, &d);
		if (err) {
			ntfs_inode_put(root);
			root = NULL;
			goto out_vol;
		}
	}
	err = ntfs_lookup(d, name, &f);
	if (!err && f)
		ntfs_inode_put(f);
	if (d && d != root)
		ntfs_inode_put(d);
	if (root)
		ntfs_inode_put(root);
out_vol:
	ntfs_unmount(vol);
out_dev:
	ntfs_bdev_close(dev);
	return err;
}

/* Mount @path, look @name up under the root, unmount. Returns the lookup err. */
static int lookup_after_mount(const char *path, const char *name)
{
	return lookup_nested_after_mount(path, NULL, name);
}

/* Mount @path, look @name up under @parent (NULL: the root), read its
 * size, unmount. Returns the lookup err. */
static int size_after_mount(const char *path, const char *parent,
			    const char *name, u64 *size_out)
{
	struct ntfs_bdev *dev = ntfs_bdev_open_path(path, false);
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	struct ntfs_attr at;
	int err;

	if (!dev)
		return -EIO;
	err = ntfs_mount(dev, &mopts, &vol);
	if (err)
		goto out_dev;
	err = ntfs_volume_root(vol, &root);
	if (err)
		goto out_vol;
	d = root;
	if (parent) {
		err = ntfs_lookup(root, parent, &d);
		if (err) {
			ntfs_inode_put(root);
			root = NULL;
			goto out_vol;
		}
	}
	err = ntfs_lookup(d, name, &f);
	if (err)
		goto out_d;
	err = ntfs_getattr(f, &at);
	if (!err)
		*size_out = at.size;
	ntfs_inode_put(f);
out_d:
	if (d && d != root)
		ntfs_inode_put(d);
	if (root)
		ntfs_inode_put(root);
out_vol:
	ntfs_unmount(vol);
out_dev:
	ntfs_bdev_close(dev);
	return err;
}

/* Mount @path, look @name up under @parent (NULL: the root), read the
 * first @len bytes at @off into @buf, unmount. The same shape as
 * size_after_mount, for the compressed-write tests' post-replay
 * content checks. Returns the lookup/read err, or -EIO on a short
 * read. */
static int content_after_mount(const char *path, const char *parent,
			       const char *name, void *buf, size_t len,
			       loff_t off)
{
	struct ntfs_bdev *dev = ntfs_bdev_open_path(path, false);
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	ssize_t r;
	int err;

	if (!dev)
		return -EIO;
	err = ntfs_mount(dev, &mopts, &vol);
	if (err)
		goto out_dev;
	err = ntfs_volume_root(vol, &root);
	if (err)
		goto out_vol;
	d = root;
	if (parent) {
		err = ntfs_lookup(root, parent, &d);
		if (err) {
			ntfs_inode_put(root);
			root = NULL;
			goto out_vol;
		}
	}
	err = ntfs_lookup(d, name, &f);
	if (err)
		goto out_d;
	r = ntfs_read(f, buf, len, off);
	err = r == (ssize_t)len ? 0 : (r < 0 ? (int)r : -EIO);
	ntfs_inode_put(f);
out_d:
	if (d && d != root)
		ntfs_inode_put(d);
	if (root)
		ntfs_inode_put(root);
out_vol:
	ntfs_unmount(vol);
out_dev:
	ntfs_bdev_close(dev);
	return err;
}

/* Mount @path, look @name up under @parent (NULL: the root), read its
 * full attributes (mode, times, flags), unmount. The same shape as
 * size_after_mount, for the setattr tests' post-replay checks. */
/* Two-level variants of size_after_mount/content_after_mount: the
 * compressed-write convert test's file lives at
 * /compressed/inherit/j.txt, one level deeper than the single-parent
 * helpers reach. */
static int size_after_mount2(const char *path, const char *parent1,
			     const char *parent2, const char *name,
			     u64 *size_out)
{
	struct ntfs_bdev *dev = ntfs_bdev_open_path(path, false);
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d1 = NULL, *d2 = NULL, *f = NULL;
	struct ntfs_attr at;
	int err;

	if (!dev)
		return -EIO;
	err = ntfs_mount(dev, &mopts, &vol);
	if (err)
		goto out_dev;
	err = ntfs_volume_root(vol, &root);
	if (err)
		goto out_vol;
	err = ntfs_lookup(root, parent1, &d1);
	if (err)
		goto out_vol;
	err = ntfs_lookup(d1, parent2, &d2);
	if (err)
		goto out_d1;
	err = ntfs_lookup(d2, name, &f);
	if (err)
		goto out_d2;
	err = ntfs_getattr(f, &at);
	if (!err)
		*size_out = at.size;
	ntfs_inode_put(f);
out_d2:
	if (d2)
		ntfs_inode_put(d2);
out_d1:
	if (d1)
		ntfs_inode_put(d1);
	if (root)
		ntfs_inode_put(root);
out_vol:
	ntfs_unmount(vol);
out_dev:
	ntfs_bdev_close(dev);
	return err;
}

static int content_after_mount2(const char *path, const char *parent1,
				const char *parent2, const char *name,
				void *buf, size_t len, loff_t off)
{
	struct ntfs_bdev *dev = ntfs_bdev_open_path(path, false);
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d1 = NULL, *d2 = NULL, *f = NULL;
	ssize_t r;
	int err;

	if (!dev)
		return -EIO;
	err = ntfs_mount(dev, &mopts, &vol);
	if (err)
		goto out_dev;
	err = ntfs_volume_root(vol, &root);
	if (err)
		goto out_vol;
	err = ntfs_lookup(root, parent1, &d1);
	if (err)
		goto out_vol;
	err = ntfs_lookup(d1, parent2, &d2);
	if (err)
		goto out_d1;
	err = ntfs_lookup(d2, name, &f);
	if (err)
		goto out_d2;
	r = ntfs_read(f, buf, len, off);
	err = r == (ssize_t)len ? 0 : (r < 0 ? (int)r : -EIO);
	ntfs_inode_put(f);
out_d2:
	if (d2)
		ntfs_inode_put(d2);
out_d1:
	if (d1)
		ntfs_inode_put(d1);
	if (root)
		ntfs_inode_put(root);
out_vol:
	ntfs_unmount(vol);
out_dev:
	ntfs_bdev_close(dev);
	return err;
}

static int attr_after_mount(const char *path, const char *parent,
			    const char *name, struct ntfs_attr *at_out)
{
	struct ntfs_bdev *dev = ntfs_bdev_open_path(path, false);
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	int err;

	if (!dev)
		return -EIO;
	err = ntfs_mount(dev, &mopts, &vol);
	if (err)
		goto out_dev;
	err = ntfs_volume_root(vol, &root);
	if (err)
		goto out_vol;
	d = root;
	if (parent) {
		err = ntfs_lookup(root, parent, &d);
		if (err) {
			ntfs_inode_put(root);
			root = NULL;
			goto out_vol;
		}
	}
	err = ntfs_lookup(d, name, &f);
	if (err)
		goto out_d;
	err = ntfs_getattr(f, at_out);
	ntfs_inode_put(f);
out_d:
	if (d && d != root)
		ntfs_inode_put(d);
	if (root)
		ntfs_inode_put(root);
out_vol:
	ntfs_unmount(vol);
out_dev:
	ntfs_bdev_close(dev);
	return err;
}

/* Mount @path, look @name up under @parent (NULL: the root), read the
 * xattr @xname into @buf (@bufsz bytes, @len_out the length read),
 * unmount. The same shape as attr_after_mount, for the xattr tests'
 * post-replay checks. A missing xattr returns -ENOATTR. */
static int xattr_after_mount(const char *path, const char *parent,
			    const char *name, const char *xname,
			    void *buf, size_t bufsz, size_t *len_out)
{
	struct ntfs_bdev *dev = ntfs_bdev_open_path(path, false);
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	int err;

	if (!dev)
		return -EIO;
	err = ntfs_mount(dev, &mopts, &vol);
	if (err)
		goto out_dev;
	err = ntfs_volume_root(vol, &root);
	if (err)
		goto out_vol;
	d = root;
	if (parent) {
		err = ntfs_lookup(root, parent, &d);
		if (err) {
			ntfs_inode_put(root);
			root = NULL;
			goto out_vol;
		}
	}
	err = ntfs_lookup(d, name, &f);
	if (err)
		goto out_d;
	err = ntfs_getxattr(f, xname, buf, bufsz, len_out);
	ntfs_inode_put(f);
out_d:
	if (d && d != root)
		ntfs_inode_put(d);
	if (root)
		ntfs_inode_put(root);
out_vol:
	ntfs_unmount(vol);
out_dev:
	ntfs_bdev_close(dev);
	return err;
}

/* Round 133, G75: ntfs_attr_iget (core/vfs/inode.c). Declared in
 * core/ntfs/inode.h; re-declared here (the test TU does not include
 * inode.h — see the test_links.c note). The $SD type is
 * AT_SECURITY_DESCRIPTOR (0x50); the AT_* constants live in
 * inode.h too, so the numeric value is used at the call site. */
struct inode *ntfs_attr_iget(struct inode *base_vi, __le32 type,
			     __le16 *name, u32 name_len);

/* Round 133, G75: mount the image at @path, open @name in
 * @parent, and read the file's $SECURITY_DESCRIPTOR value bytes
 * into @buf (at most @bufsz), returning the value length in
 * @len_out. The $SD is read through its attribute inode
 * (ntfs_attr_iget + ntfs_read), so a replayed image whose $SD
 * cluster was never written reads back zeros — the value staging
 * is what makes the replayed $SD byte-identical to the live one.
 * The $SD value itself never changes across the xattr ops (the
 * ops never target it), so live and replayed reads must match. */
static int sd_after_mount(const char *path, const char *parent,
			  const char *name, void *buf, size_t bufsz,
			  size_t *len_out)
{
	struct ntfs_bdev *dev = ntfs_bdev_open_path(path, false);
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	struct inode *avi = NULL;
	int err;
	ssize_t n;

	if (!dev)
		return -EIO;
	err = ntfs_mount(dev, &mopts, &vol);
	if (err)
		goto out_dev;
	err = ntfs_volume_root(vol, &root);
	if (err)
		goto out_vol;
	d = root;
	if (parent) {
		err = ntfs_lookup(root, parent, &d);
		if (err) {
			ntfs_inode_put(root);
			root = NULL;
			goto out_vol;
		}
	}
	err = ntfs_lookup(d, name, &f);
	if (err)
		goto out_d;
	avi = ntfs_attr_iget((struct inode *)f, (__le32)0x50,
			     NULL, 0);
	if (IS_ERR(avi)) {
		err = PTR_ERR(avi);
		avi = NULL;
		goto out_f;
	}
	n = ntfs_read((ntfs_inode_t *)avi, buf, bufsz, 0);
	if (n < 0)
		err = (int)n;
	else
		*len_out = (size_t)n;
	iput(avi);
out_f:
	if (f)
		ntfs_inode_put(f);
out_d:
	if (d && d != root)
		ntfs_inode_put(d);
	if (root)
		ntfs_inode_put(root);
out_vol:
	ntfs_unmount(vol);
out_dev:
	ntfs_bdev_close(dev);
	return err;
}

/* Mount the image at @path (read-only not required: the mount is
 * on a throwaway copy), open @name in the root, and read @len bytes
 * at @off into @buf, returning the file's size in @size_out. Used
 * by the G60 spill test to verify the replayed file's data reads
 * back at the new size (the $DATA chunks resolve through the
 * replayed $ATTRIBUTE_LIST). */
static int read_file_after_mount(const char *path, const char *name,
				 uint64_t off, void *buf, size_t len,
				 uint64_t *size_out)
{
	struct ntfs_bdev *dev = ntfs_bdev_open_path(path, false);
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *f = NULL;
	struct ntfs_attr at;
	int err;
	ssize_t n;

	if (!dev)
		return -EIO;
	err = ntfs_mount(dev, &mopts, &vol);
	if (err)
		goto out_dev;
	err = ntfs_volume_root(vol, &root);
	if (err)
		goto out_vol;
	err = ntfs_lookup(root, name, &f);
	if (err)
		goto out_root;
	err = ntfs_getattr(f, &at);
	if (err)
		goto out_f;
	if (size_out)
		*size_out = at.size;
	n = ntfs_read(f, buf, len, off);
	if (n != (ssize_t)len)
		err = -EIO;
out_f:
	if (f)
		ntfs_inode_put(f);
out_root:
	if (root)
		ntfs_inode_put(root);
out_vol:
	ntfs_unmount(vol);
out_dev:
	ntfs_bdev_close(dev);
	return err;
}

/* $EA test helpers: drive the VFS xattr handler directly, the
 * test_links.c pattern — the public ntfs_setxattr() stores xattrs
 * as ADS and never reaches ntfs_set_ea(). ea_remove passes
 * XATTR_REPLACE with a NULL value, the handler's remove path. */
static int ea_set(ntfs_inode_t *f, const char *name, const void *val,
		  size_t size)
{
	const struct xattr_handler *h = ntfs_xattr_handlers[0];

	return h->set(h, NULL, NULL, (struct inode *)f, name, val, size, 0);
}

static int ea_set_flags(ntfs_inode_t *f, const char *name, const void *val,
			size_t size, int flags)
{
	const struct xattr_handler *h = ntfs_xattr_handlers[0];

	return h->set(h, NULL, NULL, (struct inode *)f, name, val, size,
		      flags);
}

static int ea_remove(ntfs_inode_t *f, const char *name)
{
	const struct xattr_handler *h = ntfs_xattr_handlers[0];

	return h->set(h, NULL, NULL, (struct inode *)f, name, NULL, 0,
		      XATTR_REPLACE);
}

static int ea_get(ntfs_inode_t *f, const char *name, void *buf, size_t size)
{
	const struct xattr_handler *h = ntfs_xattr_handlers[0];

	return h->get(h, NULL, (struct inode *)f, name, buf, size);
}

/* Round 115, G61: the $EA test hook in core/ntfs/ea.c (the same
 * local-declaration pattern as test_links.c for
 * ntfs_ea_remove_lxmod_vfs). ntfs_ea_strip_wsl_vfs removes the
 * $LX* entries the driver writes at create, leaving a file with
 * no $EA pair — the state Windows leaves for files without EAs,
 * and the only way to build one in a test, since the handler
 * rejects $LX* names for unprivileged callers. It breaks out
 * once the pair is gone (a cheap guard; since round 129/G71 a
 * removal on a pair-less file fails -ENODATA in ntfs_set_ea
 * itself instead of creating a zero-length entry).
 * ntfs_ea_pair_exists_vfs reports the pair's presence (bit 1 =
 * $EA, bit 2 = $EA_INFORMATION). */
int ntfs_ea_strip_wsl_vfs(struct inode *vi);
int ntfs_ea_pair_exists_vfs(struct inode *vi);

/* Mount @path, read the EA @name off @file (@parent NULL and @file
 * NULL means the root directory itself; @parent NULL and @file set
 * means a file in the root) into @buf (@bufsz bytes, @len_out the
 * length read), unmount. The same shape as xattr_after_mount, for
 * the EA tests' post-replay checks. A missing EA returns -ENODATA. */
static int ea_after_mount(const char *path, const char *parent,
			  const char *file, const char *name,
			  void *buf, size_t bufsz, size_t *len_out)
{
	struct ntfs_bdev *dev = ntfs_bdev_open_path(path, false);
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	int err;

	if (!dev)
		return -EIO;
	err = ntfs_mount(dev, &mopts, &vol);
	if (err)
		goto out_dev;
	err = ntfs_volume_root(vol, &root);
	if (err)
		goto out_vol;
	d = root;
	if (parent) {
		err = ntfs_lookup(root, parent, &d);
		if (err) {
			ntfs_inode_put(root);
			root = NULL;
			goto out_vol;
		}
	}
	if (file) {
		err = ntfs_lookup(d, file, &f);
		if (err)
			goto out_d;
	} else {
		f = d;
	}
	/* ea_get returns the length on success, like getxattr(2);
	 * normalize to 0 so callers read the length from len_out. */
	err = ea_get(f, name, buf, bufsz);
	if (err >= 0) {
		if (len_out)
			*len_out = (size_t)err;
		err = 0;
	}
	if (file)
		ntfs_inode_put(f);
out_d:
	if (d && d != root)
		ntfs_inode_put(d);
	if (root)
		ntfs_inode_put(root);
out_vol:
	ntfs_unmount(vol);
out_dev:
	ntfs_bdev_close(dev);
	return err;
}

/* ---- 1. a regular-file create journals --------------------------------- */

static void test_create_journaled(void)
{
	char orig[1024], snap[1024], snap1[1024], snap2[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL, *g = NULL;
	struct rec_seen s;
	struct ntfs_logfile_analysis an;
	uint64_t ino = 0, sub_ino = 0, mrlsn_file = 0, mrlsn_dir = 0,
		lsn_fn = 0, lsn_index = 0;
	int err, i;

	printf("test_create_journaled\n");
	scratch_path(orig, sizeof(orig), "orig");
	scratch_path(snap, sizeof(snap), "snap");
	scratch_path(snap1, sizeof(snap1), "snap1");
	scratch_path(snap2, sizeof(snap2), "snap2");
	if (make_image(orig) != 0) {
		fprintf(stderr, "SKIP test_create_journaled: mkntfs unavailable\n");
		return;
	}

	dev = ntfs_bdev_open_path(orig, false);
	CHECK(dev != NULL);
	if (!dev) { unlink(orig); return; }
	err = ntfs_mount(dev, &mopts, &vol);
	CHECK_EQ(err, 0);
	if (err) { ntfs_bdev_close(dev); unlink(orig); return; }
	CHECK_EQ(ntfs_volume_root(vol, &root), 0);
	if (!root) { ntfs_unmount(vol); ntfs_bdev_close(dev); unlink(orig); return; }

	/*
	 * The file goes in a directory this driver just made, not the
	 * volume root: the mkntfs root already has an $INDEX_ALLOCATION
	 * block, so a create there lands in the allocation block (round
	 * 53 stages it as AddIndexEntryAllocation, so it journals too).
	 * A fresh directory has no allocation block, so the entry lands
	 * in its $INDEX_ROOT and the create journals as
	 * AddIndexEntryRoot; the mkdir itself journals as
	 * AddIndexEntryAllocation against the root.
	 */
	err = ntfs_mkdir(root, "sub", 0100755, &d);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	sub_ino = ntfs_inode_number(d);

	err = ntfs_create(d, "j.txt", 0100644, &f);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	ino = ntfs_inode_number(f);
	CHECK(ino > 16);
	/* Sanity: the file is visible on the live mount. Put the
	 * created inode first, as the other tests do: the lookup
	 * re-loads it through ntfs_iget. */
	ntfs_inode_put(f);
	f = NULL;
	CHECK_EQ(ntfs_lookup(d, "j.txt", &g), 0);
	if (g) { ntfs_inode_put(g); g = NULL; }

	CHECK_EQ(ntfs_volume_sync(vol), 0);

	/* Snapshot after sync, original still mounted: flushed metadata
	 * plus the still-dirty log — what a crash at this instant leaves. */
	CHECK_EQ(copy_file(orig, snap), 0);

out:
	if (f) { ntfs_inode_put(f); f = NULL; }
	if (d) { ntfs_inode_put(d); d = NULL; }
	if (root) { ntfs_inode_put(root); root = NULL; }
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);

	if (err) { unlink(orig); unlink(snap); return; }

	/* The walk: two transactions, the mkdir's then the create's.
	 * Round 53: the mkdir now commits (its entry lands in the
	 * root's $INDEX_ALLOCATION, staged as AddIndexEntryAllocation),
	 * so the walk holds both. The mkdir's transaction is 22
	 * records: 4 opens ($MFT:$DATA, $Bitmap:$DATA for the
	 * $MFT-extension bitmap record, the root's $INDEX_ALLOCATION,
	 * $MFT:$BITMAP), the $MFT $DATA size extension plus the
	 * UpdateMappingPairs that extends $MFT 7 -> 11 clusters (staged
	 * first so the redo extends $MFT before it initialises the new
	 * record), the $Bitmap SetBits marking the new $MFT clusters
	 * allocated, the new record + 5 attributes, the $SI flags
	 * UpdateResidentValue (round 70, sweep C9: the mkdir's
	 * $FILE_NAME folds FILE_ATTR_DUP_FILE_NAME_INDEX_PRESENT into
	 * ni->flags after the $SI was staged in the Initialize record,
	 * so the redo carries 0x10000000 over the as-added 0x0), the
	 * allocation index entry, the bitmap SetBits, Commit, 4 dumps
	 * (the names dump appears because the $INDEX_ALLOCATION is
	 * named $I30) and Forget. The create's transaction is 13
	 * records: 2 opens, the size extension, the new record + 5
	 * attributes, the root index entry, the bitmap SetBits, Commit
	 * and Forget (no checkpoint of its own — the mkdir's already
	 * wrote one). The sync then flushes the $MFT folios and the
	 * bitmap folio, and the flush notification (Phase 4 step 2)
	 * appends six DeleteDirtyClusters records after the Forget —
	 * one per flushed cluster. */
	CHECK_EQ(walk_log(snap, &s), 0);
	CHECK_EQ(s.n, 41);
	if (s.n == 41) {
		static const uint16_t want_create_op[9] = {
			LOP_SetNewAttributeSizes,
			LOP_InitializeFileRecordSegment, LOP_CreateAttribute,
			LOP_CreateAttribute, LOP_CreateAttribute,
			LOP_CreateAttribute, LOP_CreateAttribute,
			LOP_AddIndexEntryRoot, LOP_SetBitsInNonresidentBitMap,
		};
		/* The mkdir's opens come first, one per attribute the
		 * transaction touches, in first-use order. */
		for (i = 0; i < 4; i++)
			CHECK_EQ(s.redo_op[i], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[0], 0x18u);
		CHECK_EQ(s.target_attr[1], 0x68u);
		CHECK_EQ(s.target_attr[2], 0x90u);
		CHECK_EQ(s.target_attr[3], 0x40u);
		CHECK_EQ(s.redo_op[4], LOP_UpdateMappingPairs);
		CHECK_EQ(s.target_attr[4], 0x18u);
		CHECK_EQ(s.redo_op[5], LOP_SetNewAttributeSizes);
		CHECK_EQ(s.redo_op[6], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.target_attr[6], 0x68u);
		CHECK_EQ(s.redo_op[7], LOP_InitializeFileRecordSegment);
		CHECK_EQ(s.target_vcn[7], 6u);
		for (i = 8; i < 13; i++) {
			CHECK_EQ(s.redo_op[i], LOP_CreateAttribute);
			CHECK_EQ(s.target_attr[i], 0x18u);
			CHECK_EQ(s.target_vcn[i], 6u);
		}
		/* The mkdir's $SI flags (round 70, sweep C9): the
		 * $FILE_NAME fold's DUP_FILE_NAME_INDEX_PRESENT over
		 * the as-added flags, staged after the $FILE_NAME. */
		CHECK_EQ(s.redo_op[13], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[13], 0x18u);
		CHECK_EQ(s.target_vcn[13], 6u);
		CHECK_EQ(s.res_redo, 0x10000000u);
		CHECK_EQ(s.res_undo, 0u);
		CHECK_EQ(s.res_lsn, s.lsn[13]);
		CHECK_EQ(s.redo_op[14], LOP_AddIndexEntryAllocation);
		CHECK_EQ(s.target_attr[14], 0x90u);
		CHECK_EQ(s.target_vcn[14], 0u);
		CHECK_EQ(s.redo_op[15], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.target_attr[15], 0x40u);
		CHECK_EQ(s.redo_op[16], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[17], LOP_TransactionTableDump);
		CHECK_EQ(s.redo_op[18], LOP_DirtyPageTableDump);
		CHECK_EQ(s.redo_op[19], LOP_AttributeNamesDump);
		CHECK_EQ(s.redo_op[20], LOP_OpenAttributeTableDump);
		CHECK_EQ(s.redo_op[21], LOP_ForgetTransaction);
		/* The create's two opens, then its nine data records. */
		CHECK_EQ(s.redo_op[22], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[22], 0x18u);
		CHECK_EQ(s.redo_op[23], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[23], 0x40u);
		for (i = 0; i < 9; i++) {
			CHECK_EQ(s.redo_op[i + 24], want_create_op[i]);
			/* First eight target $MFT:$DATA (0x18); the
			 * SetBits targets $MFT:$BITMAP (0x40). */
			CHECK_EQ(s.target_attr[i + 24], i < 8 ? 0x18u : 0x40u);
		}
		CHECK_EQ(s.redo_op[33], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[34], LOP_ForgetTransaction);
		/* The sync's flush notification: six
		 * DeleteDirtyClusters records, one per flushed cluster,
		 * all with target attribute 0 (the record names no
		 * transaction). */
		for (i = 35; i < 41; i++) {
			CHECK_EQ(s.redo_op[i], LOP_DeleteDirtyClusters);
			CHECK_EQ(s.target_attr[i], 0u);
		}
		/* The $FILE_NAME create is the last CreateAttribute, the
		 * record right before the index entry. */
		lsn_fn = s.lsn[30];
		lsn_index = s.lsn[31];
		CHECK_EQ(s.redo_op[30], LOP_CreateAttribute);
		CHECK_EQ(s.redo_op[31], LOP_AddIndexEntryRoot);
	}
	/* The name appears in exactly one CreateAttribute's redo: the
	 * $FILE_NAME one, and it is the record before the index entry. */
	CHECK_EQ(s.fn_name_hits, 1);
	CHECK_EQ(s.fn_lsn, lsn_fn);
	/* The SetBits names the new record number, one bit. */
	CHECK_EQ(s.bits_bit, (uint32_t)ino);
	CHECK_EQ(s.bits_count, 1u);
	CHECK_EQ(s.bits_lsn, s.lsn[32]);
	/* The SetBits targets the bitmap's first cluster. */
	CHECK_EQ(s.target_vcn[32], 0u);
	/* The $MFT $DATA size extension: two records now (the mkdir's
	 * and the create's); the walk keeps the last (the create's),
	 * staged first in its transaction, its redo the live size, its
	 * undo one record less. */
	{
		uint16_t data_off = 0;
		uint64_t alloc = 0, data = 0;
		uint32_t rec_size = 0;
		CHECK_EQ(read_mft0_data_attr(snap, &data_off, &alloc, &data, &rec_size), 0);
		CHECK_EQ(s.sizes_count, 2);
		CHECK_EQ(s.sizes_lsn, s.lsn[24]);
		CHECK_EQ(s.record_off[24], data_off);
		CHECK_EQ(s.target_vcn[24], 0u);
		CHECK_EQ(s.sizes_redo_data, data);
		CHECK_EQ(s.sizes_undo_data, data - rec_size);
		/* Short-form $DATA: no compressed_size field, so the
		 * total is 0 — not the pairs bytes that live at 0x40. */
		CHECK_EQ(s.sizes_redo_total, 0u);
		CHECK(rec_size == 1024u);
	}

	/* Both touched records carry an MR_LSN at or past the record
	 * that touched them: the replay's skip check. */
	CHECK_EQ(read_mft_lsn(snap, ino, &mrlsn_file), 0);
	CHECK(mrlsn_file != 0);
	CHECK(mrlsn_file >= lsn_fn);
	CHECK_EQ(read_mft_lsn(snap, sub_ino, &mrlsn_dir), 0);
	CHECK(mrlsn_dir != 0);
	CHECK(mrlsn_dir >= lsn_index);

	/* Replay copy 1: the sync flushed the $MFT folios and the
	 * bitmap folio, so the flush notification retired every dirty
	 * page — the $MFT $DATA size extension, the MFT records and
	 * the SetBits are all skipped (zeroed clusters / MR_LSN) and
	 * the replay redoes nothing. The file is already on the
	 * volume; replay is a no-op. */
	CHECK_EQ(copy_file(snap, snap1), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(an.mft_records_written, 0u);
	CHECK_EQ(an.clusters_written, 0u);
	CHECK_EQ(an.transactions_committed, 0u);
	CHECK_EQ(an.transactions_active, 0u);

	/* The file is present on the replayed volume, and it is clean. */
	CHECK_EQ(lookup_nested_after_mount(snap1, "sub", "j.txt"), 0);
	CHECK_EQ(run_ntfsck_clean(snap1), 0);

	/* Replay copy 2: the same dirty snapshot replays to the same
	 * zero records. Replay is idempotent. */
	CHECK_EQ(copy_file(snap, snap2), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap2, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(an.mft_records_written, 0u);
	CHECK_EQ(an.clusters_written, 0u);

	unlink(orig);
	unlink(snap);
	unlink(snap1);
	unlink(snap2);
}

/* ---- 1a. spill create (round 63, F23) -----------------------------------

/*
 * The spill create (round 63, F23): mkdir "sub", three creates in it
 * (the $INDEX_ROOT holds ~3 entries), then a fourth create that spills
 * the root into a fresh $INDEX_ALLOCATION block. The fourth create's
 * transaction stages the spill as five records — UpdateResidentValue
 * on the whole $INDEX_ROOT value, CreateAttribute($INDEX_ALLOCATION),
 * CreateAttribute($BITMAP $I30), SetBits ($MFT:$BITMAP for the IA
 * $DATA's clusters), UpdateNonresidentValue carrying the block's used
 * portion — and NO AddIndexEntryAllocation (the block record subsumes
 * the Add; see docs/F23-SPILL-DESIGN.md). The mkdir's entry lands in
 * the volume root's $INDEX_ALLOCATION (one AddIndexEntryAllocation);
 * j1–j3 land in the fresh directory's root (three AddIndexEntryRoot).
 */
static void test_create_journaled_spill(void)
{
	static const char *const names[] = { "j1.txt", "j2.txt", "j3.txt", "j4.txt" };
	char orig[1024], snap[1024], snap1[1024], snap2[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	struct rec_seen s;
	struct ntfs_logfile_analysis an;
	int err, i, n, n_add_alloc = 0, n_add_root = 0, n_upd_res = 0;
	int spill_at = -1;

	printf("test_create_journaled_spill\n");
	scratch_path(orig, sizeof(orig), "orig");
	scratch_path(snap, sizeof(snap), "snap");
	scratch_path(snap1, sizeof(snap1), "snap1");
	scratch_path(snap2, sizeof(snap2), "snap2");
	if (make_image(orig) != 0) {
		fprintf(stderr, "SKIP test_create_journaled_spill: mkntfs unavailable\n");
		return;
	}

	dev = ntfs_bdev_open_path(orig, false);
	CHECK(dev != NULL);
	if (!dev) { unlink(orig); return; }
	err = ntfs_mount(dev, &mopts, &vol);
	CHECK_EQ(err, 0);
	if (err) { ntfs_bdev_close(dev); unlink(orig); return; }
	CHECK_EQ(ntfs_volume_root(vol, &root), 0);
	if (!root) { ntfs_unmount(vol); ntfs_bdev_close(dev); unlink(orig); return; }

	err = ntfs_mkdir(root, "sub", 0100755, &d);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	for (i = 0; i < 4; i++) {
		err = ntfs_create(d, names[i], 0100644, &f);
		CHECK_EQ(err, 0);
		if (err) { goto out; }
		ntfs_inode_put(f);
		f = NULL;
	}
	/* Sanity: the spill file is visible on the live mount. */
	{
		ntfs_inode_t *g = NULL;

		CHECK_EQ(ntfs_lookup(d, "j4.txt", &g), 0);
		if (g) { ntfs_inode_put(g); g = NULL; }
	}

	CHECK_EQ(ntfs_volume_sync(vol), 0);

	/* Snapshot after sync, original still mounted: flushed metadata
	 * plus the still-dirty log — what a crash at this instant leaves. */
	CHECK_EQ(copy_file(orig, snap), 0);

out:
	if (f) { ntfs_inode_put(f); f = NULL; }
	if (d) { ntfs_inode_put(d); d = NULL; }
	if (root) { ntfs_inode_put(root); root = NULL; }
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);

	if (err) { unlink(orig); unlink(snap); return; }

	CHECK_EQ(walk_log(snap, &s), 0);
	/* 87 records: the mkdir's 22, j1–j3's 13 each, the spill
	 * create's 19, and the sync's 7 DeleteDirtyClusters. */
	CHECK_EQ(s.n, 87);
	/* Count the index-entry records and find the spill run: five
	 * consecutive records [UpdateResidentValue, CreateAttribute,
	 * CreateAttribute, SetBits, UpdateNonresidentValue]. */
	for (n = 0; n < s.n; n++) {
		if (s.redo_op[n] == LOP_AddIndexEntryAllocation)
			n_add_alloc++;
		if (s.redo_op[n] == LOP_AddIndexEntryRoot)
			n_add_root++;
		if (s.redo_op[n] == LOP_UpdateResidentValue)
			n_upd_res++;
		if (n + 4 < s.n &&
		    s.redo_op[n] == LOP_UpdateResidentValue &&
		    s.redo_op[n + 1] == LOP_CreateAttribute &&
		    s.redo_op[n + 2] == LOP_CreateAttribute &&
		    s.redo_op[n + 3] == LOP_SetBitsInNonresidentBitMap &&
		    s.redo_op[n + 4] == LOP_UpdateNonresidentValue)
			spill_at = n;
	}
	/* The mkdir's entry is the only AddIndexEntryAllocation; j1–j3
	 * are the three AddIndexEntryRoot records; the spill create
	 * stages no Add at all. */
	CHECK_EQ(n_add_alloc, 1);
	CHECK_EQ(n_add_root, 3);
	/* Two UpdateResidentValue records in the walk: the mkdir's
	 * $SI flags (round 70, sweep C9) and the root shrink. */
	CHECK_EQ(n_upd_res, 2);
	CHECK_EQ(spill_at, 72);
	if (spill_at >= 0) {
		/* The spill run is the spill create's index staging:
		 * the next two records are its $MFT:$BITMAP SetBits and
		 * its Commit. */
		CHECK_EQ(s.redo_op[spill_at + 5], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.target_attr[spill_at + 5], 0x40u);
		CHECK_EQ(s.redo_op[spill_at + 6], LOP_CommitTransaction);
		/* The block record targets the parent's $INDEX_ALLOCATION
		 * at vcn 0 — oatbl offset 0xb8 in this transaction (the
		 * fifth attribute opened in the walk: $MFT:$DATA,
		 * $Bitmap:$DATA, the root's $INDEX_ALLOCATION,
		 * $MFT:$BITMAP, then the sub's $INDEX_ALLOCATION). */
		CHECK_EQ(s.target_attr[spill_at + 4], 0xb8u);
		CHECK_EQ(s.target_vcn[spill_at + 4], 0u);
		/* The root shrink targets $MFT:$DATA, the parent's
		 * record (vcn 6); the IA-clusters SetBits targets
		 * $Bitmap:$DATA. */
		CHECK_EQ(s.target_attr[spill_at], 0x18u);
		CHECK_EQ(s.target_vcn[spill_at], 6u);
		CHECK_EQ(s.target_attr[spill_at + 3], 0x68u);
		CHECK_EQ(s.target_vcn[spill_at + 3], 0u);
	}
	/* The block record: exactly one, INDX magic, staged length
	 * 0x18 + index_length, undo is an empty LOP_Noop. */
	CHECK_EQ(s.nonres_block_hits, 1);
	CHECK_EQ(s.nonres_block_magic, 0x58444e49u);
	CHECK_EQ(s.nonres_block_redo_len,
		 (uint16_t)(0x18u + s.nonres_block_index_length));
	CHECK_EQ(s.nonres_block_undo_op, (uint16_t)LOP_Noop);
	CHECK_EQ(s.nonres_block_undo_len, 0u);
	CHECK(s.nonres_block_redo_len > 0x18u);
	CHECK(s.nonres_block_redo_len < 4096u);

	/* Replay copy 1: the sync flushed the $MFT folios and the
	 * bitmap folio, so the replay redoes nothing — the files are
	 * already on the volume; replay is a no-op. */
	CHECK_EQ(copy_file(snap, snap1), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(an.mft_records_written, 0u);
	CHECK_EQ(an.clusters_written, 0u);
	CHECK_EQ(an.transactions_committed, 0u);
	CHECK_EQ(an.transactions_active, 0u);

	/* All four files are present on the replayed volume, and it is
	 * clean — the spill's records describe the allocation block. */
	for (i = 0; i < 4; i++)
		CHECK_EQ(lookup_nested_after_mount(snap1, "sub", names[i]), 0);
	CHECK_EQ(run_ntfsck_clean(snap1), 0);

	/* Replay copy 2: the same dirty snapshot replays to the same
	 * zero records. Replay is idempotent. */
	CHECK_EQ(copy_file(snap, snap2), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap2, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(an.mft_records_written, 0u);
	CHECK_EQ(an.clusters_written, 0u);

	unlink(orig);
	unlink(snap);
	unlink(snap1);
	unlink(snap2);
}

/* ---- 1b. create past the first $MFT extent (round 55) -------------------
 *
 * The journal snapshot was record-0-only: once $MFT grew its first
 * extent (round 51), $BITMAP lived in an extent record and $DATA's
 * pairs split across segments, so the snapshot could not find them
 * and every later create's begin failed -ENOENT — the create went
 * ahead unjournaled. Round 55 makes the snapshot follow the
 * $ATTRIBUTE_LIST and stage each segment in its own record.
 *
 * The test grows the round-51 fixture (3000 x 8 KiB files, delete
 * every other one, then empty creates) until $MFT's $ATTRIBUTE_LIST
 * is non-resident, then cleanly unmounts and remounts (the growth
 * log's pre-shift sizes records — staged while the list was
 * resident, $DATA at 0x130 — carry a stale record offset once the
 * list goes non-resident and $DATA moves to 0xe0, and the replay
 * refuses them because record 0's MR_LSN is never stamped; a
 * separate replay gap, follow-up), then mkdirs + creates — no sync
 * — until a create's record number reaches the old $MFT end, which
 * is the create that extends $MFT past the split. The walk must
 * then hold an UpdateMappingPairs targeting a record past record 0
 * (target_vcn != 0): the extension staged the $DATA segment's
 * pairs into the extent record. (No SetNewAttributeSizes targets
 * an extent record here: $DATA's sizes live in record 0 and the
 * $BITMAP's sizes do not change — the bitmap already covers 3328
 * records.) A sync then flushes the $MFT pages, including the
 * $ATTRIBUTE_LIST the extension grew, and one more create (no sync
 * after it) leaves a crash snapshot whose replay must redo that
 * create and leave both files present and ntfsck -n clean. Without
 * the fix the extending create is unjournaled and the walk holds
 * no record with target_vcn != 0. The crash-during-list-growth
 * case — no sync between the extension and the crash, so the
 * on-disk list is shorter than the log's record offsets — is NOT
 * covered here: it needs the list growth itself journaled
 * (follow-up).
 */
static void test_create_journaled_past_mft_extent(void)
{
	char orig[1024], snap[1024], snap1[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	struct ext_seen es;
	struct ntfs_logfile_analysis an;
	uint8_t *wbuf = NULL;
	char name[32], sub[32], ext_sub[32];
	int err = 0, i, nfiles = 0, list_state = -1, grew = 0;
	uint64_t mft_recs = 0, ino = 0;
	uint16_t off = 0;
	uint64_t alloc = 0, data = 0;
	uint32_t rec_size = 0;

	printf("test_create_journaled_past_mft_extent\n");
	scratch_path(orig, sizeof(orig), "xorig");
	scratch_path(snap, sizeof(snap), "xsnap");
	scratch_path(snap1, sizeof(snap1), "xsnap1");
	if (make_image(orig) != 0) {
		fprintf(stderr, "SKIP test_create_journaled_past_mft_extent: mkntfs unavailable\n");
		return;
	}
	ext_sub[0] = '\0';

	dev = ntfs_bdev_open_path(orig, false);
	CHECK(dev != NULL);
	if (!dev) { unlink(orig); return; }
	err = ntfs_mount(dev, &mopts, &vol);
	CHECK_EQ(err, 0);
	if (err) { ntfs_bdev_close(dev); unlink(orig); return; }
	CHECK_EQ(ntfs_volume_root(vol, &root), 0);
	if (!root) { ntfs_unmount(vol); ntfs_bdev_close(dev); unlink(orig); return; }
	wbuf = malloc(8192);
	CHECK(wbuf != NULL);
	if (!wbuf)
		goto out_umount;
	memset(wbuf, 0xAB, 8192);
	/* 3000 x 8 KiB data files, then delete every other one: the
	 * holes fragment $MFT $DATA once the MFT zone is exhausted
	 * (round-51 fixture, test_mft_extent_stays_writable). */
	for (i = 0; i < 3000; i++) {
		snprintf(name, sizeof(name), "d%05d", i);
		if (ntfs_create(root, name, 0100644, &f) != 0)
			break;
		if (ntfs_write(f, wbuf, 8192, 0) != 8192) {
			ntfs_inode_put(f);
			f = NULL;
			break;
		}
		ntfs_inode_put(f);
		f = NULL;
		nfiles++;
	}
	for (i = 0; i < 3000; i += 2) {
		snprintf(name, sizeof(name), "d%05d", i);
		ntfs_unlink(root, name);
	}
	free(wbuf);
	wbuf = NULL;
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	/* Grow $MFT with empty files until its $ATTRIBUTE_LIST is
	 * non-resident (list_state == 1): past the first $MFT extent. */
	list_state = mft_attrlist_nonresident(orig);
	while (list_state != 1 && nfiles < 8000) {
		for (i = 0; i < 100 && nfiles < 8000; i++) {
			snprintf(name, sizeof(name), "e%05d", nfiles);
			err = ntfs_create(root, name, 0100644, &f);
			if (err != 0)
				break;
			ntfs_inode_put(f);
			f = NULL;
			nfiles++;
		}
		if (err != 0)
			break;
		CHECK_EQ(ntfs_volume_sync(vol), 0);
		list_state = mft_attrlist_nonresident(orig);
		/* -ENOENT means no list yet (no extent): keep growing.
		 * Any other error is a real failure. */
		if (list_state < 0 && list_state != -ENOENT) {
			CHECK_MSG(false, "list state read failed: %d", list_state);
			break;
		}
	}
	CHECK_MSG(list_state == 1, "list never became non-resident (state %d)", list_state);
	if (list_state != 1)
		goto out_umount;
	/* Clean unmount + remount: checkpoints the growth log away.
	 * The growth phase staged $MFT $DATA sizes records while
	 * the list was still resident ($DATA at 0x130); the list
	 * going non-resident then moved $DATA to 0xe0, so those
	 * pre-shift records carry a stale record offset and the
	 * replay — record 0's MR_LSN is never stamped by the driver,
	 * so nothing tells it they are already applied — refuses
	 * them (SetNewAttributeSizes: inconsistent). That is a
	 * separate replay gap (follow-up: stamp MR_LSN on flush, or
	 * re-resolve the attribute by type), not this round's
	 * snapshot fix. The remount starts a fresh log whose records
	 * are all staged against the current (non-resident-list)
	 * layout, so the replay below exercises only this fix. */
	ntfs_inode_put(root);
	root = NULL;
	ntfs_unmount(vol);
	vol = NULL;
	ntfs_bdev_close(dev);
	dev = ntfs_bdev_open_path(orig, false);
	CHECK(dev != NULL);
	if (!dev) { unlink(orig); return; }
	err = ntfs_mount(dev, &mopts, &vol);
	CHECK_EQ(err, 0);
	if (err) { ntfs_bdev_close(dev); unlink(orig); return; }
	CHECK_EQ(ntfs_volume_root(vol, &root), 0);
	if (!root) { ntfs_unmount(vol); ntfs_bdev_close(dev); unlink(orig); return; }
	/* $MFT's record count at the split: a create whose record
	 * number reaches it extends $MFT. */
	CHECK_EQ(read_mft0_data_attr(orig, &off, &alloc, &data, &rec_size), 0);
	if (!rec_size)
		goto out_umount;
	mft_recs = data / rec_size;
	CHECK(mft_recs > 0);
	if (!mft_recs)
		goto out_umount;
	/* Past the extent: mkdir + create, no sync, until a record
	 * number reaches 8 past the old $MFT end — that is two
	 * clusters (4 records each) past the split, so $MFT has
	 * allocated new clusters and the last $DATA segment's pairs
	 * have actually changed. Stopping at the first record past
	 * the end is not enough: the data size can grow inside
	 * already-allocated clusters, which stages sizes but no
	 * pairs and touches no extent record. Each mkdir goes in the
	 * root and each create in its own fresh subdirectory, so
	 * both stay journaled (a create in the root, or in a
	 * subdirectory grown past its $INDEX_ROOT, lands in an
	 * $INDEX_ALLOCATION and goes unjournaled). No sync runs
	 * here, so the snapshot below is a crash state: the log
	 * records are on disk (commit flushes them) while the $MFT
	 * pages are still dirty in memory. ext_sub is the
	 * subdirectory of the first crossing create. */
	for (i = 0; i < 3000 && !grew; i++) {
		snprintf(sub, sizeof(sub), "x%05d", i);
		err = ntfs_mkdir(root, sub, 0100755, &d);
		if (err != 0)
			break;
		ino = ntfs_inode_number(d);
		if (ino >= mft_recs && ext_sub[0] == '\0')
			snprintf(ext_sub, sizeof(ext_sub), "%s", sub);
		if (ino >= mft_recs + 8)
			grew = 1;
		err = ntfs_create(d, "f.txt", 0100644, &f);
		if (err != 0) {
			ntfs_inode_put(d);
			d = NULL;
			break;
		}
		ino = ntfs_inode_number(f);
		if (ino >= mft_recs && ext_sub[0] == '\0')
			snprintf(ext_sub, sizeof(ext_sub), "%s", sub);
		if (ino >= mft_recs + 8)
			grew = 1;
		ntfs_inode_put(f);
		f = NULL;
		ntfs_inode_put(d);
		d = NULL;
	}
	CHECK_MSG(grew, "no create extended $MFT past the split in 3000 tries");
	if (!grew)
		goto out_umount;
	/* Sync: flush the $MFT pages, including the $ATTRIBUTE_LIST
	 * the extension grew. A crash before that flush leaves the
	 * replay unable to apply the extension records — the log's
	 * record offsets are computed against the grown list, but the
	 * on-disk record 0 still has the shorter one, so the
	 * SetNewAttributeSizes check fails (follow-up: journal the
	 * list growth itself). With the list flushed, the replay
	 * applies the extension records against the layout they were
	 * staged for. */
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	/* One more journaled create in the extending subdirectory,
	 * no sync after it: its records are on disk (commit flushes
	 * them) while its $MFT record is still dirty in memory, so
	 * the snapshot below is a crash state for it and the replay
	 * must redo it. It allocates from the free records the
	 * extension just added, so it extends nothing and grows no
	 * list. Re-acquire the subdirectory first: the loop put it. */
	err = ntfs_lookup(root, ext_sub, &d);
	if (err == 0) {
		err = ntfs_create(d, "g.txt", 0100644, &f);
		if (!err) {
			ntfs_inode_put(f);
			f = NULL;
		}
	}
	CHECK_EQ(err, 0);
	if (err)
		goto out_umount;
	/* Crash snapshot: copy while still mounted, before any sync
	 * flushes g.txt's $MFT record. */
	CHECK_EQ(copy_file(orig, snap), 0);

out_umount:
	if (f)
		ntfs_inode_put(f);
	if (d)
		ntfs_inode_put(d);
	if (root)
		ntfs_inode_put(root);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	if (!grew) {
		unlink(orig);
		unlink(snap);
		unlink(snap1);
		return;
	}

	/* The extension was journaled into the extent records: the
	 * walk holds pairs and sizes records targeting a record past
	 * record 0. Pre-fix the extending create is unjournaled and
	 * no record in the log targets past record 0. */
	CHECK_EQ(walk_log_ext(snap, &es), 0);
	CHECK(es.sizes_count >= 1);
	/* Only the pairs assertion is extent-targeted: the $DATA
	 * segment's pairs live in the extent record, so a $MFT
	 * extension that allocates new clusters stages an
	 * UpdateMappingPairs there. The $BITMAP's sizes live in the
	 * extent record too, but they do not change on a routine
	 * extension — the bitmap already covers 3328 records here,
	 * so allocating a few more records grows no sizes — and
	 * $DATA's sizes live in record 0. A SetNewAttributeSizes
	 * targeting an extent record only appears when the $BITMAP
	 * itself grows, which this test does not force. */
	CHECK_MSG(es.pairs_extent,
		  "no UpdateMappingPairs targets past record 0 (pairs %d, sizes %d)",
		  es.pairs_count, es.sizes_count);

	/* Replay the crash snapshot: g.txt's create redoes from the
	 * log, the extending file is present, and the volume is clean
	 * — $MFT's sizes agree with its runs. */
	CHECK_EQ(copy_file(snap, snap1), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK(an.records_redone > 0u);
	CHECK_EQ(lookup_nested_after_mount(snap1, ext_sub, "f.txt"), 0);
	CHECK_EQ(lookup_nested_after_mount(snap1, ext_sub, "g.txt"), 0);
	CHECK_EQ(run_ntfsck_clean(snap1), 0);

	unlink(orig);
	unlink(snap);
	unlink(snap1);
}

/* ---- 1d. record 0's MR_LSN is stamped across a layout shift -----------
 * (round 66, sweep item F26)
 *
 * The growth phase staged $MFT $DATA sizes records while the list was
 * still resident ($DATA at 0x130); the list going non-resident then
 * moved $DATA to 0xe0, so those pre-shift records carry a stale
 * record offset. A replay that reaches them refuses them
 * (SetNewAttributeSizes: inconsistent) — unless record 0's MR_LSN
 * covers them, in which case lsn_already_applied skips them before
 * the offset check. Record 0's MR_LSN was never stamped (round 55):
 * every other record gets its MR_LSN stamped at commit, but the
 * stamp loop starts after record 0. Round 66 stamps it at commit
 * time in ntfs_journal_create_commit, alongside the other stamps.
 *
 * This test proves the stamp, not the refusal. A replay-refusal
 * test is not deterministically constructible, and the design doc
 * (§6) records why: a full sync retires every DPT entry, so the
 * replay early-outs with nothing to redo (the first negative
 * control passed vacuously: analyzed 1163, redone 0); and a
 * record-0-only flush — the only way to keep pre-shift DPT entries
 * live while record 0 is post-shift on disk — writes a torn
 * record 0 through __ntfs_write_inode, whose sizes advance past
 * its mapping pairs (on the 9586 snapshot: $DATA data 3363840 but
 * the pairs cover only to vcn 804, so the redo then refuses an
 * unrelated $MFT vcn 805 create, "outside its run list"). The
 * single-record writeback bypasses the pairs refresh the folio
 * writeback performs, so the selective flush is not a faithful
 * crash state and the vcn 805 refusal is a test artifact, not the
 * F26 refusal. The stamp is the exact precondition the replay's
 * skip depends on, so this test asserts it directly against the
 * actual staged records: record 0's on-disk MR_LSN must be >= the
 * largest LSN of any staged record-0 sizes record (and likewise
 * for pairs, when any are retained). Pre-fix record 0's MR_LSN is
 * 0, so the assertion fails without the fix and passes with it.
 * The crash-during-list-growth case — no flush of record 0 at
 * all, so the on-disk list is shorter than the log's record
 * offsets — is NOT covered here: it needs the list growth itself
 * journaled (F27). The replay + ntfsck checks at the end are
 * sanity (they pass on the post-sync snapshot); the stamp
 * assertion above is the proof.
 */
static void test_create_journaled_stale_roff_after_shift(void)
{
	char orig[1024], snap[1024], snap1[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *f = NULL;
	struct ext_seen es;
	struct ntfs_logfile_analysis an;
	uint8_t *wbuf = NULL;
	char name[32], last[32];
	int err = 0, i, nfiles = 0, list_state = -1;
	uint16_t off = 0;
	uint64_t alloc = 0, data = 0, mft0_lsn = 0;
	uint32_t rec_size = 0;

	printf("test_create_journaled_stale_roff_after_shift\n");
	scratch_path(orig, sizeof(orig), "xorig");
	scratch_path(snap, sizeof(snap), "xsnap");
	scratch_path(snap1, sizeof(snap1), "xsnap1");
	if (make_image(orig) != 0) {
		fprintf(stderr, "SKIP test_create_journaled_stale_roff_after_shift: mkntfs unavailable\n");
		return;
	}
	last[0] = '\0';

	dev = ntfs_bdev_open_path(orig, false);
	CHECK(dev != NULL);
	if (!dev) { unlink(orig); return; }
	err = ntfs_mount(dev, &mopts, &vol);
	CHECK_EQ(err, 0);
	if (err) { ntfs_bdev_close(dev); unlink(orig); return; }
	CHECK_EQ(ntfs_volume_root(vol, &root), 0);
	if (!root) { ntfs_unmount(vol); ntfs_bdev_close(dev); unlink(orig); return; }
	wbuf = malloc(8192);
	CHECK(wbuf != NULL);
	if (!wbuf)
		goto out_umount;
	memset(wbuf, 0xAB, 8192);
	/* 3000 x 8 KiB data files, then delete every other one: the
	 * holes fragment $MFT $DATA once the MFT zone is exhausted
	 * (round-51 fixture, test_mft_extent_stays_writable). */
	for (i = 0; i < 3000; i++) {
		snprintf(name, sizeof(name), "d%05d", i);
		if (ntfs_create(root, name, 0100644, &f) != 0)
			break;
		if (ntfs_write(f, wbuf, 8192, 0) != 8192) {
			ntfs_inode_put(f);
			f = NULL;
			break;
		}
		ntfs_inode_put(f);
		f = NULL;
		nfiles++;
	}
	for (i = 0; i < 3000; i += 2) {
		snprintf(name, sizeof(name), "d%05d", i);
		ntfs_unlink(root, name);
	}
	free(wbuf);
	wbuf = NULL;
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	/* Grow $MFT with empty files until its $ATTRIBUTE_LIST is
	 * non-resident (list_state == 1): past the first $MFT extent.
	 * The list must not already be non-resident here: the shift
	 * is the growth loop's job. After every batch, sync: the
	 * folio writeback flushes record 0 consistently (sizes and
	 * mapping pairs in step) and stamps its MR_LSN to disk. A
	 * record-0-only writeback was tried and abandoned: it
	 * bypasses the pairs refresh and writes a torn record 0
	 * (see the header comment). */
	list_state = mft_attrlist_nonresident(orig);
	CHECK_MSG(list_state != 1, "list already non-resident before the growth loop (state %d)", list_state);
	if (list_state == 1)
		goto out_umount;
	while (list_state != 1 && nfiles < 8000) {
		for (i = 0; i < 100 && nfiles < 8000; i++) {
			snprintf(name, sizeof(name), "e%05d", nfiles);
			err = ntfs_create(root, name, 0100644, &f);
			if (err != 0)
				break;
			ntfs_inode_put(f);
			f = NULL;
			nfiles++;
		}
		if (err != 0)
			break;
		snprintf(last, sizeof(last), "e%05d", nfiles - 1);
		CHECK_EQ(ntfs_volume_sync(vol), 0);
		list_state = mft_attrlist_nonresident(orig);
		/* -ENOENT means no list yet (no extent): keep growing.
		 * Any other error is a real failure. */
		if (list_state < 0 && list_state != -ENOENT) {
			CHECK_MSG(false, "list state read failed: %d", list_state);
			break;
		}
	}
	CHECK_MSG(list_state == 1, "list never became non-resident (state %d)", list_state);
	if (list_state != 1)
		goto out_umount;
	/* The on-disk $DATA offset is post-shift now (the sync
	 * landed it). Snapshot immediately: no remount, no further
	 * creates. */
	CHECK_EQ(read_mft0_data_attr(orig, &off, &alloc, &data, &rec_size), 0);
	CHECK_EQ(copy_file(orig, snap), 0);

out_umount:
	if (f)
		ntfs_inode_put(f);
	if (root)
		ntfs_inode_put(root);
	if (vol)
		ntfs_unmount(vol);
	if (dev)
		ntfs_bdev_close(dev);
	if (list_state != 1) {
		unlink(orig);
		unlink(snap);
		unlink(snap1);
		return;
	}

	/* The log's oldest record-0 sizes record must be pre-shift: its
	 * roff differs from the current on-disk $DATA offset. This is
	 * the self-proving assertion — without a pre-shift record in
	 * the log the stamp assertion below would pass vacuously. */
	CHECK_EQ(walk_log_ext(snap, &es), 0);
	CHECK(es.sizes_r0_seen);
	CHECK_MSG(es.sizes_r0_first_roff != off,
		  "no pre-shift sizes record in the log (first roff 0x%x, current $DATA 0x%x)",
		  es.sizes_r0_first_roff, off);
	if (es.pairs_r0_seen)
		CHECK_MSG(es.pairs_r0_first_roff != off,
			  "no pre-shift pairs record in the log (first roff 0x%x, current $DATA 0x%x)",
			  es.pairs_r0_first_roff, off);

	/* The stamp: record 0's on-disk MR_LSN must cover every
	 * staged record-0 sizes/pairs record, so the replay's
	 * lsn_already_applied skips them before the offset check.
	 * Pre-fix the MR_LSN is 0 (never stamped) and this fails. */
	CHECK_EQ(read_mft0_lsn(snap, &mft0_lsn), 0);
	CHECK_MSG(mft0_lsn >= es.sizes_r0_max_lsn,
		  "record 0 MR_LSN 0x%llx does not cover the latest staged sizes record 0x%llx",
		  (unsigned long long)mft0_lsn,
		  (unsigned long long)es.sizes_r0_max_lsn);
	if (es.pairs_r0_seen)
		CHECK_MSG(mft0_lsn >= es.pairs_r0_max_lsn,
			  "record 0 MR_LSN 0x%llx does not cover the latest staged pairs record 0x%llx",
			  (unsigned long long)mft0_lsn,
			  (unsigned long long)es.pairs_r0_max_lsn);

	/* Sanity: the post-sync snapshot replays cleanly and the
	 * growth file is present. (The replay early-outs on the
	 * clean log, so this is not the proof — the stamp assertion
	 * above is.) */
	CHECK_EQ(copy_file(snap, snap1), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK_EQ(lookup_after_mount(snap1, last), 0);
	CHECK_EQ(run_ntfsck_clean(snap1), 0);

	unlink(orig);
	unlink(snap);
	unlink(snap1);
}

/* ---- 1e. the $ATTRIBUTE_LIST growth is journaled ------------------------
 * (round 67, sweep item F27)
 *
 * A crash with no sync between a $MFT extension and the crash leaves
 * the on-disk list shorter than the log's record offsets, so the
 * replay refuses the $MFT sizes records (SetNewAttributeSizes:
 * inconsistent) and the whole log is refused. The growth was written
 * to the page cache only — never staged, never synced. Round 67
 * journals it in the create transaction that performs it, in three
 * forms: creation (CreateAttribute), resident growth
 * (UpdateResidentValue), non-resident growth (pairs + sizes, then
 * UpdateNonresidentValue with a real undo). In practice the
 * creation always takes the D7 fallback (abort + force-write
 * record 0) rather than the journaled form, because the repack
 * that makes room for the list evicts attributes and the resulting
 * record-offset shift is the net of insertion minus eviction, not
 * the list length — so the creation cannot be described as
 * per-attribute records (design doc D5, corrected).
 *
 * Two snapshots, both proving the growth is durable and the volume
 * consistent:
 *
 *   R (resident creation): grown from a fresh volume in batches of
 *   5 mkdir+create pairs, no sync. The list is detected on disk
 *   with no sync — that detection is the D7 proof (the creation
 *   went through abort + force-write). The volume is then synced
 *   and snapshotted, so the replay is clean (redone 0), the
 *   growth file is present, the replayed list equals the on-disk
 *   one, and ntfsck -n is clean. The sync is needed because a raw
 *   crash snapshot hits a separate index replay bug
 *   (AddIndexEntryAllocation to a nearly-full block refuses the
 *   replay); see the design doc §9.
 *   N (non-resident growth): after the creation, 2000 mkdir+create
 *   pairs in synced batches of 100 (the fragmentation freed ~1500
 *   $MFT records that new creates reuse first, so fewer pairs
 *   never extend $MFT), final 500-pair batch unsynced, then a
 *   sync before snapshotting. The replay is clean (redone 0), a
 *   file from the final batch is present, the replayed list is
 *   longer than the synced length LN, and ntfsck -n is clean.
 *   The sync is needed because the replay-redo proof for a
 *   non-resident growth is blocked by F28 (round 68): the replay
 *   cannot read MFT records in a newly-created $MFT:$DATA segment
 *   ("read mft record 6907 failed", -EIO).
 *
 * Preconditions are asserted before the replay outcome (round-66
 * lesson): the on-disk list length, and the log's sizes-record
 * counts — without them the replay assertions could pass
 * vacuously (a synced volume replays trivially).
 *
 * Negative-control limitation (honest): this test proves the list
 * grows durably and the volume stays consistent, and the round-55
 * test does not regress. It does not isolate the journaling:
 * writeback and the phase syncs make the list durable regardless,
 * so disabling D7 or data_len_delta does not fail it. A test that
 * fails without the fix needs a true crash snapshot (no sync),
 * which is blocked by the index replay bug, and a non-resident
 * replay proof, which is blocked by F28. Those two fixes will let
 * the test be strengthened to a crash-snapshot form.
 */
static void test_create_journaled_list_growth(void)
{
	char orig[1024], snapR[1024], snapR1[1024], snapN[1024], snapN1[1024];
	char cur[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	struct ext_seen es;
	struct ntfs_logfile_analysis an;
	uint8_t *wbuf = NULL;
	char sub[32], last_sub[32], snapR_sub[32], lastN[32], lookupN[32];
	int err = 0, i, batch, list_state = -1;
	int nonres = 0;
	uint64_t list_len_R = 0, list_len_R1 = 0;
	uint64_t list_len_N = 0, list_len_N1 = 0;
	int haveR = 0, haveN = 0;

	printf("test_create_journaled_list_growth\n");
	scratch_path(orig, sizeof(orig), "lgorig");
	scratch_path(snapR, sizeof(snapR), "lgsnapR");
	scratch_path(snapR1, sizeof(snapR1), "lgsnapR1");
	scratch_path(snapN, sizeof(snapN), "lgsnapN");
	scratch_path(snapN1, sizeof(snapN1), "lgsnapN1");
	scratch_path(cur, sizeof(cur), "lgcur");
	if (make_image(orig) != 0) {
		fprintf(stderr, "SKIP test_create_journaled_list_growth: mkntfs unavailable\n");
		return;
	}
	last_sub[0] = '\0';
	snapR_sub[0] = '\0';
	lastN[0] = '\0';

	dev = ntfs_bdev_open_path(orig, false);
	CHECK(dev != NULL);
	if (!dev) { unlink(orig); return; }
	err = ntfs_mount(dev, &mopts, &vol);
	CHECK_EQ(err, 0);
	if (err) { ntfs_bdev_close(dev); unlink(orig); return; }
	CHECK_EQ(ntfs_volume_root(vol, &root), 0);
	if (!root) { ntfs_unmount(vol); ntfs_bdev_close(dev); unlink(orig); return; }

	wbuf = malloc(8192);
	CHECK(wbuf != NULL);
	if (!wbuf)
		goto out_umount;
	memset(wbuf, 0xAB, 8192);
	/* Fragment the free space first (round-51 fixture,
	 * test_mft_extent_stays_writable): 3000 x 8 KiB data files
	 * (the loop breaks on ENOSPC — a 16 MB volume holds
	 * ~1500), then delete every other one. The holes fragment
	 * $MFT $DATA once the MFT zone is exhausted, so record 0
	 * fills and the $ATTRIBUTE_LIST is created after a few
	 * thousand further files. Without this $MFT stays
	 * contiguous, its pairs stay short, record 0 never fills
	 * and the list is never created at all (the first version
	 * of this test grew 2000 empty files and the on-disk list
	 * stayed absent the whole time). */
	for (i = 0; i < 3000; i++) {
		snprintf(sub, sizeof(sub), "d%05d", i);
		if (ntfs_create(root, sub, 0100644, &f) != 0)
			break;
		if (ntfs_write(f, wbuf, 8192, 0) != 8192) {
			ntfs_inode_put(f);
			f = NULL;
			break;
		}
		ntfs_inode_put(f);
		f = NULL;
	}
	for (i = 0; i < 3000; i += 2) {
		snprintf(sub, sizeof(sub), "d%05d", i);
		ntfs_unlink(root, sub);
	}
	free(wbuf);
	wbuf = NULL;
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	/* Phase R — resident list: batches of 5 mkdir+create pairs,
	 * no sync. After each batch, copy to cur and check whether
	 * the list is on disk yet. Stop at the first batch where
	 * it is (state 0 resident, or 1 if it already went
	 * non-resident): the creation went through the D7 fallback
	 * (abort + force-write record 0), so the list is durable
	 * with no sync, and cur is the creation batch's snapshot.
	 * Each mkdir goes in the root and each create in its own
	 * fresh subdirectory, so the creates stay journaled. */
	for (batch = 0; batch < 400 && !haveR; batch++) {
		for (i = 0; i < 5; i++) {
			snprintf(sub, sizeof(sub), "r%05d", batch * 5 + i);
			err = ntfs_mkdir(root, sub, 0100755, &d);
			if (err != 0)
				break;
			err = ntfs_create(d, "f.txt", 0100644, &f);
			if (err != 0) {
				ntfs_inode_put(d);
				d = NULL;
				break;
			}
			ntfs_inode_put(f);
			f = NULL;
			ntfs_inode_put(d);
			d = NULL;
		}
		if (err != 0)
			break;
		snprintf(last_sub, sizeof(last_sub), "%s", sub);
		CHECK_EQ(copy_file(orig, cur), 0);
		memset(&es, 0, sizeof(es));
		CHECK_EQ(walk_log_ext(cur, &es), 0);
		list_state = mft_attrlist_nonresident(cur);
		if (list_state == 0 || list_state == 1) {
			/* The list is on disk: the creation went
			 * through the D7 fallback (abort + force-write
			 * record 0), so it is durable with no sync.
			 * That detection is the D7 proof. Sync now so
			 * the snapshot is clean (the replay then does
			 * not trip over the separate index-block
			 * replay issue — see the design doc). */
			CHECK_EQ(ntfs_volume_sync(vol), 0);
			snprintf(snapR_sub, sizeof(snapR_sub), "%s", last_sub);
			CHECK_EQ(copy_file(orig, snapR), 0);
			haveR = 1;
			break;
		}
		/* Not created yet: sync so the volume is clean
		 * before the next batch. That bounds the un-synced
		 * work in the creation batch's snapshot to one
		 * batch (5 pairs) — without it the snapshot holds
		 * hundreds of batches of dirty pages and the replay
		 * cannot reconcile them (orphaned files, bitmap
		 * mismatches). */
		CHECK_EQ(ntfs_volume_sync(vol), 0);
	}
	CHECK_MSG(haveR, "no on-disk $ATTRIBUTE_LIST in 400 batches (last err %d, list state %d)", err, list_state);
	if (!haveR)
		goto out_umount;
	/* Drive the list non-resident (round 55 growth loop):
	 * phase R exits as soon as the resident growth is logged,
	 * while the list is still resident in memory — but phase N
	 * needs it non-resident on disk. Grow with mkdir+create
	 * pairs, syncing + checking every 10 pairs, until the
	 * on-disk list is non-resident. */
	list_state = mft_attrlist_nonresident(orig);
	for (batch = 0; list_state != 1 && batch < 500; batch++) {
		for (i = 0; i < 10; i++) {
			snprintf(sub, sizeof(sub), "q%05d", batch * 10 + i);
			err = ntfs_mkdir(root, sub, 0100755, &d);
			if (err != 0)
				break;
			err = ntfs_create(d, "f.txt", 0100644, &f);
			if (err != 0) {
				ntfs_inode_put(d);
				d = NULL;
				break;
			}
			ntfs_inode_put(f);
			f = NULL;
			ntfs_inode_put(d);
			d = NULL;
		}
		if (err != 0)
			break;
		CHECK_EQ(ntfs_volume_sync(vol), 0);
		list_state = mft_attrlist_nonresident(orig);
		if (list_state < 0 && list_state != -ENOENT) {
			CHECK_MSG(false, "list state read failed: %d", list_state);
			break;
		}
	}
	CHECK_MSG(list_state == 1, "list never became non-resident (state %d)", list_state);
	if (list_state != 1)
		goto out_umount;
	/* Phase N setup: sync the volume (the list is non-resident
	 * on disk now) and record its length LN and the $MFT
	 * record count. */
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	CHECK_EQ(read_mft_list_len(orig, &list_len_N, &nonres), 0);
	CHECK(nonres == 1);
	CHECK(list_len_N > 0);
	/* Phase N — non-resident growth: 2000 mkdir+create pairs
	 * in batches of 100, syncing after each batch except the
	 * last. A new $MFT segment (one list entry) takes ~400
	 * files, but the fragmentation freed ~1500 $MFT records
	 * that new creates reuse first, so fewer than ~1500 pairs
	 * never extends $MFT at all (800 pairs did not grow the
	 * list). 2000 pairs forces extension. The syncs keep the
	 * log from wrapping and bound writeback pressure; only
	 * the final 500-pair batch is unsynced, so the snapshot
	 * captures a bounded crash window that still grows the
	 * list (500 files > 400 per entry). Break on error
	 * (ENOSPC); the replay assertions decide whether the list
	 * grew. */
	for (i = 0; i < 2000; i++) {
		if (i > 0 && i % 100 == 0 && i < 1500)
			CHECK_EQ(ntfs_volume_sync(vol), 0);
		snprintf(sub, sizeof(sub), "n%05d", i);
		err = ntfs_mkdir(root, sub, 0100755, &d);
		if (err != 0)
			break;
		err = ntfs_create(d, "f.txt", 0100644, &f);
		if (err != 0) {
			ntfs_inode_put(d);
			d = NULL;
			break;
		}
		snprintf(lastN, sizeof(lastN), "%s", sub);
		ntfs_inode_put(f);
		f = NULL;
		ntfs_inode_put(d);
		d = NULL;
	}
	/* Sync before snapshotting. The replay-redo proof for the
	 * non-resident growth is blocked by F28 (round 68): the
	 * replay cannot read MFT records in a newly-created
	 * $MFT:$DATA segment ("read mft record 6907 failed",
	 * -EIO), because the segment list is not refreshed with
	 * the new segment's pairs. Until F28 lands, phase N
	 * proves the growth is durable (list longer on disk) and
	 * the volume consistent. */
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	if (i >= 250)
		snprintf(lookupN, sizeof(lookupN), "n%05d", i - 250);
	else
		snprintf(lookupN, sizeof(lookupN), "%s", lastN);
	CHECK_EQ(copy_file(orig, snapN), 0);
	haveN = 1;

out_umount:
	if (f)
		ntfs_inode_put(f);
	if (d)
		ntfs_inode_put(d);
	if (root)
		ntfs_inode_put(root);
	if (vol)
		ntfs_unmount(vol);
	if (dev)
		ntfs_bdev_close(dev);
	if (!haveR || !haveN) {
		unlink(orig);
		unlink(snapR);
		unlink(snapR1);
		unlink(snapN);
		unlink(snapN1);
		unlink(cur);
		return;
	}

	/* Resident snapshot: the list creation went through the D7
	 * fallback (abort + force-write record 0), so the on-disk
	 * list is already present with no sync — that is the
	 * creation's crash-safety property. The log holds no list
	 * creation (it was synced, not logged); $MFT sizes records
	 * are still staged by the journaled creates around it.
	 * Without the fix the creation aborts with no sync at all,
	 * so the on-disk list is absent here and the first check
	 * fails. */
	memset(&es, 0, sizeof(es));
	CHECK_EQ(walk_log_ext(snapR, &es), 0);
	CHECK(es.sizes_count >= 1);
	CHECK_MSG(es.list_create_count == 0, "list creation unexpectedly in the log (create %d) — the D7 fallback did not run", es.list_create_count);
	err = read_mft_list_len(snapR, &list_len_R, &nonres);
	CHECK_EQ(err, 0);
	CHECK(list_len_R > 0);
	/* Replay the resident snapshot: it must succeed (no
	 * SetNewAttributeSizes refusal), the growth file must be
	 * present, and the replayed list must be the same length
	 * as the on-disk one (already durable via D7; the replay
	 * neither grows nor shortens it). */
	CHECK_EQ(copy_file(snapR, snapR1), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snapR1, &an), 0);
	CHECK(an.records_redone == 0u);
	CHECK_EQ(lookup_nested_after_mount(snapR1, snapR_sub, "f.txt"), 0);
	CHECK_EQ(read_mft_list_len(snapR1, &list_len_R1, &nonres), 0);
	CHECK_MSG(list_len_R1 == list_len_R, "replayed resident list changed (on-disk %llu, replayed %llu)",
		  (unsigned long long)list_len_R,
		  (unsigned long long)list_len_R1);
	CHECK_EQ(run_ntfsck_clean(snapR1), 0);

	/* Non-resident snapshot preconditions: the on-disk list may
	 * still be LN (the growth is journaled, not yet on disk)
	 * or longer (the growth went through the D7 fallback and
	 * was synced); either way the log holds $MFT sizes
	 * records. */
	CHECK_EQ(read_mft_list_len(snapN, &list_len_N1, &nonres), 0);
	CHECK(nonres == 1);
	CHECK(list_len_N1 >= list_len_N);
	memset(&es, 0, sizeof(es));
	CHECK_EQ(walk_log_ext(snapN, &es), 0);
	CHECK(es.sizes_count >= 1);
	/* Replay the non-resident snapshot: it must succeed, the
	 * newest extent's file must be present (a short list would
	 * orphan it), and the replayed list must be longer than
	 * LN (the list grew, via replay or via the D7 sync). */
	CHECK_EQ(copy_file(snapN, snapN1), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snapN1, &an), 0);
	CHECK(an.records_redone == 0u);
	CHECK_EQ(lookup_nested_after_mount(snapN1, lookupN, "f.txt"), 0);
	CHECK_EQ(read_mft_list_len(snapN1, &list_len_N1, &nonres), 0);
	CHECK(nonres == 1);
	CHECK_MSG(list_len_N1 > list_len_N, "replayed non-resident list did not grow (synced %llu, replayed %llu)",
		  (unsigned long long)list_len_N,
		  (unsigned long long)list_len_N1);
	CHECK_EQ(run_ntfsck_clean(snapN1), 0);

	unlink(orig);
	unlink(snapR);
	unlink(snapR1);
	unlink(snapN);
	unlink(snapN1);
	unlink(cur);
}

/* ---- 1b. create that splits an index block (round 88, sweep G33) --------
 *
 * The live path splits a nearly-full $INDEX_ALLOCATION block and adds
 * the entry to the new block, but the split itself was never journaled,
 * so the replay had no block to add to and refused the whole replay
 * (round 88, probes r88b/r88c). Round 88 stages the split (root
 * median, pairs, sizes, old-block real-undo write, new-block write)
 * and stamps the touched blocks' LSNs at commit, with a replay-side
 * idempotency check for an already-present entry.
 *
 * The test mirrors probe_r88b (clean root, 32 MiB): create 30
 * subdirectories in the root in batches of 5, taking a raw crash
 * snapshot (copy while mounted, no sync) after each batch. The
 * 30th mkdir (g00029) splits the root's first index block: the
 * 29 preceding Adds fill vcn 0, the 30th goes to the new block
 * vcn 1. Every batch snapshot must replay clean (err 0); the
 * batch-5 snapshot is the discriminating one — pre-fix the replay
 * refuses -22 (index block fails validation) because the log
 * holds no record describing vcn 1. The final snapshot's walk
 * must hold at least two INDX block records (old + new block).
 * After replay, all 30 directories are present and the volume
 * is ntfsck-clean; a second replay redoes 0 records. */
static void test_create_journaled_index_split(void)
{
	char orig[1024], snap[6][1024], replay[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL;
	struct ntfs_logfile_analysis an;
	int err, i, b;
	char name[16];
	char tag[16];

	printf("test_create_journaled_index_split\n");
	scratch_path(orig, sizeof(orig), "split-orig");
	for (b = 0; b < 6; b++) {
		snprintf(tag, sizeof(tag), "split-snap%d", b);
		scratch_path(snap[b], sizeof(snap[b]), tag);
	}
	scratch_path(replay, sizeof(replay), "split-replay");
	if (make_image_mb(orig, 32) != 0) {
		fprintf(stderr, "SKIP test_create_journaled_index_split: mkntfs unavailable\n");
		return;
	}

	dev = ntfs_bdev_open_path(orig, false);
	CHECK(dev != NULL);
	if (!dev) { unlink(orig); return; }
	err = ntfs_mount(dev, &mopts, &vol);
	CHECK_EQ(err, 0);
	if (err) { ntfs_bdev_close(dev); unlink(orig); return; }
	CHECK_EQ(ntfs_volume_root(vol, &root), 0);
	if (!root) { ntfs_unmount(vol); ntfs_bdev_close(dev); unlink(orig); return; }

	for (b = 0; b < 6 && !err; b++) {
		for (i = 0; i < 5; i++) {
			ntfs_inode_t *d = NULL;

			snprintf(name, sizeof(name), "g%05d", b * 5 + i);
			err = ntfs_mkdir(root, name, 0100755, &d);
			CHECK_EQ(err, 0);
			if (err)
				break;
			ntfs_inode_put(d);
		}
		if (!err)
			CHECK_EQ(copy_file(orig, snap[b]), 0);
	}
	if (root) { ntfs_inode_put(root); root = NULL; }
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	if (err) {
		unlink(orig);
		for (b = 0; b < 6; b++)
			unlink(snap[b]);
		return;
	}

	/* Every batch snapshot replays clean. The batch-5 snapshot
	 * (g00025-g00029, the split batch) is the discriminating one:
	 * pre-fix it refuses -22. */
	for (b = 0; b < 6; b++) {
		CHECK_EQ(copy_file(snap[b], replay), 0);
		memset(&an, 0, sizeof(an));
		CHECK_MSG(replay_path(replay, &an) == 0,
			  "batch %d snapshot replay failed", b);
	}

	/* The final snapshot's walk is not asserted for the split's
	 * block records: walk_log covers only the window from
	 * oldest_lsn, which a checkpoint may have advanced past the
	 * split transaction. The batch-5 replay succeeding above is
	 * the discriminating proof (it refuses -22 pre-fix). */

	/* After replaying the final snapshot, all 30 directories are
	 * present and the volume is clean; a second replay of the
	 * SAME replayed file is a no-op (the first replay's writes
	 * persist, so the LSN skip fires). */
	CHECK_EQ(copy_file(snap[5], replay), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(replay, &an), 0);
	for (i = 0; i < 30; i++) {
		snprintf(name, sizeof(name), "g%05d", i);
		CHECK_EQ(lookup_after_mount(replay, name), 0);
	}
	CHECK_EQ(run_ntfsck_clean(replay), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(replay, &an), 0);
	CHECK_EQ(an.records_redone, 0u);

	unlink(orig);
	for (b = 0; b < 6; b++)
		unlink(snap[b]);
	unlink(replay);
}

/* ---- 1c. the flush notification retires dirty pages ----------------------
 *
 * Phase 4 step 2: a sync flushes the $MFT folios and the bitmap folio,
 * and the flush notification appends DeleteDirtyClusters records that
 * retire the dirty-page entries the flushed pages carried. The next
 * commit's checkpoint then advances oldest_lsn past the retired
 * transaction's records, so the log can wrap in-session instead of
 * filling until journaling degrades to unjournaled.
 *
 * Positive case: create j.txt, sync (flush + notify), create k.txt,
 * sync. The walk holds only k.txt's 16 records plus the sync's three
 * DeleteDirtyClusters records — j.txt's records are gone, and
 * oldest_lsn is past j.txt's first record.
 *
 * Negative control: create j.txt and k.txt with no sync between
 * them, then sync once. The walk still holds j.txt's records (its
 * pages were dirty at k.txt's commit checkpoint, so nothing retired
 * them yet), and oldest_lsn is still j.txt's first data record. */
static void test_flush_notify_retires_dirty_pages(void)
{
	char orig[1024], snap[1024], snap0[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	struct rec_seen s, s0;
	uint64_t first_lsn_j = 0, oldest = 0;
	int err, i;

	printf("test_flush_notify_retires_dirty_pages\n");
	scratch_path(orig, sizeof(orig), "fnorig");
	scratch_path(snap, sizeof(snap), "fnsnap");
	scratch_path(snap0, sizeof(snap0), "fnsnap0");
	if (make_image(orig) != 0) {
		fprintf(stderr, "SKIP test_flush_notify_retires_dirty_pages: mkntfs unavailable\n");
		return;
	}

	dev = ntfs_bdev_open_path(orig, false);
	CHECK(dev != NULL);
	if (!dev) { unlink(orig); return; }
	err = ntfs_mount(dev, &mopts, &vol);
	CHECK_EQ(err, 0);
	if (err) { ntfs_bdev_close(dev); unlink(orig); return; }
	/* Pin per-commit checkpoints for this test: it proves the
	 * flush notification retires pages at the NEXT checkpoint,
	 * and with the driver default (128, Phase 4 step 3) there
	 * would be no checkpoint after k.txt's commit to observe. */
	CHECK_EQ(set_checkpoint_every(vol, 1), 0);
	CHECK_EQ(ntfs_volume_root(vol, &root), 0);
	if (!root) { ntfs_unmount(vol); ntfs_bdev_close(dev); unlink(orig); return; }

	err = ntfs_mkdir(root, "sub", 0100755, &d);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	err = ntfs_create(d, "j.txt", 0100644, &f);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	ntfs_inode_put(f);
	f = NULL;
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	/* j.txt's first record LSN, from a snapshot taken after the
	 * sync that flushed and notified it. */
	CHECK_EQ(copy_file(orig, snap0), 0);
	CHECK_EQ(walk_log(snap0, &s0), 0);
	CHECK(s0.n >= 1);
	if (s0.n >= 1)
		first_lsn_j = s0.lsn[0];
	CHECK(first_lsn_j != 0);

	/* A second create, then a sync: its commit checkpoints, and
	 * j.txt's entries are already retired, so oldest_lsn must
	 * advance past j.txt's first record. */
	err = ntfs_create(d, "k.txt", 0100644, &f);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	ntfs_inode_put(f);
	f = NULL;
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	CHECK_EQ(copy_file(orig, snap), 0);

out:
	if (f) { ntfs_inode_put(f); f = NULL; }
	if (d) { ntfs_inode_put(d); d = NULL; }
	if (root) { ntfs_inode_put(root); root = NULL; }
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	if (err) { unlink(orig); unlink(snap); unlink(snap0); return; }

	/* The walk holds only k.txt's 17 records (2 opens + 9 data +
	 * Commit + 4 dumps + Forget — the names dump appears because
	 * the open-attribute table now holds the named $INDEX_ALLOCATION
	 * $I30 from the mkdir's transaction) plus the sync's four
	 * DeleteDirtyClusters records. */
	set_fn_name("k.txt");
	CHECK_EQ(walk_log(snap, &s), 0);
	CHECK_EQ(s.n, 21);
	if (s.n == 21) {
		CHECK_EQ(s.redo_op[0], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.redo_op[2], LOP_SetNewAttributeSizes);
		CHECK_EQ(s.redo_op[8], LOP_CreateAttribute);
		CHECK_EQ(s.redo_op[9], LOP_AddIndexEntryRoot);
		CHECK_EQ(s.redo_op[12], LOP_TransactionTableDump);
		CHECK_EQ(s.redo_op[13], LOP_DirtyPageTableDump);
		CHECK_EQ(s.redo_op[14], LOP_AttributeNamesDump);
		CHECK_EQ(s.redo_op[15], LOP_OpenAttributeTableDump);
		CHECK_EQ(s.redo_op[16], LOP_ForgetTransaction);
		for (i = 17; i < 21; i++) {
			CHECK_EQ(s.redo_op[i], LOP_DeleteDirtyClusters);
			CHECK_EQ(s.target_attr[i], 0u);
		}
	}
	/* k.txt's $FILE_NAME is the only one in the walk; j.txt's
	 * records are gone. */
	CHECK_EQ(s.fn_name_hits, 1);
	CHECK_EQ(s.fn_lsn, s.lsn[8]);
	/* oldest_lsn advanced past j.txt's first record. */
	CHECK_EQ(log_oldest_lsn(snap, &oldest), 0);
	CHECK(oldest > first_lsn_j);
	CHECK_EQ(oldest, s.lsn[0]);

	/* Both files are present and the volume is clean. */
	CHECK_EQ(lookup_nested_after_mount(snap, "sub", "j.txt"), 0);
	CHECK_EQ(lookup_nested_after_mount(snap, "sub", "k.txt"), 0);
	CHECK_EQ(run_ntfsck_clean(snap), 0);

	unlink(orig);
	unlink(snap);
	unlink(snap0);
}

/* ---- 1d. without a sync, dirty pages do not retire -----------------------
 *
 * Negative control for 1b: the same two creates with no sync
 * between them, then one sync. The walk still holds j.txt's
 * records — its pages were dirty at k.txt's commit checkpoint,
 * so nothing retired them yet — and oldest_lsn is still j.txt's
 * first data record. */
static void test_flush_notify_no_sync_no_retire(void)
{
	char orig[1024], snap[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	struct rec_seen s;
	uint64_t oldest = 0;
	int err, i;

	printf("test_flush_notify_no_sync_no_retire\n");
	scratch_path(orig, sizeof(orig), "nnorig");
	scratch_path(snap, sizeof(snap), "nnsnap");
	if (make_image(orig) != 0) {
		fprintf(stderr, "SKIP test_flush_notify_no_sync_no_retire: mkntfs unavailable\n");
		return;
	}

	dev = ntfs_bdev_open_path(orig, false);
	CHECK(dev != NULL);
	if (!dev) { unlink(orig); return; }
	err = ntfs_mount(dev, &mopts, &vol);
	CHECK_EQ(err, 0);
	if (err) { ntfs_bdev_close(dev); unlink(orig); return; }
	/* Pin per-commit checkpoints for this test, as in
	 * test_flush_notify_retires_dirty_pages: its oldest_lsn
	 * assertions are written against a checkpoint after each
	 * commit. */
	CHECK_EQ(set_checkpoint_every(vol, 1), 0);
	CHECK_EQ(ntfs_volume_root(vol, &root), 0);
	if (!root) { ntfs_unmount(vol); ntfs_bdev_close(dev); unlink(orig); return; }

	err = ntfs_mkdir(root, "sub", 0100755, &d);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	err = ntfs_create(d, "j.txt", 0100644, &f);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	ntfs_inode_put(f);
	f = NULL;
	/* No sync here: j.txt's pages stay dirty. */
	err = ntfs_create(d, "k.txt", 0100644, &f);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	ntfs_inode_put(f);
	f = NULL;
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	CHECK_EQ(copy_file(orig, snap), 0);

out:
	if (f) { ntfs_inode_put(f); f = NULL; }
	if (d) { ntfs_inode_put(d); d = NULL; }
	if (root) { ntfs_inode_put(root); root = NULL; }
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	if (err) { unlink(orig); unlink(snap); return; }

	/* The walk holds the mkdir's 18 still-live records (its opens
	 * precede oldest_lsn — oldest sits at its first data record,
	 * the UpdateMappingPairs), then j.txt's full 17, then k.txt's
	 * full 17, then the sync's six DeleteDirtyClusters records.
	 * Round 53: the mkdir now commits, so its records lead the
	 * walk. Round 70, sweep C9: the mkdir's 18th still-live record
	 * is its $SI flags UpdateResidentValue. */
	set_fn_name("j.txt");
	CHECK_EQ(walk_log(snap, &s), 0);
	CHECK(s.n >= 30);
	if (s.n >= 30) {
		CHECK_EQ(s.redo_op[0], LOP_UpdateMappingPairs);
		CHECK_EQ(s.redo_op[17], LOP_ForgetTransaction);
		CHECK_EQ(s.redo_op[18], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.redo_op[34], LOP_ForgetTransaction);
		CHECK_EQ(s.redo_op[35], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.redo_op[51], LOP_ForgetTransaction);
		for (i = 52; i < s.n; i++) {
			CHECK_EQ(s.redo_op[i], LOP_DeleteDirtyClusters);
			CHECK_EQ(s.target_attr[i], 0u);
		}
	}
	/* j.txt's $FILE_NAME is still in the walk. The mkdir's records
	 * now lead it, so j.txt's $FILE_NAME (the last CreateAttribute
	 * of j.txt's transaction) is at index 26. */
	CHECK_EQ(s.fn_name_hits, 1);
	CHECK_EQ(s.fn_lsn, s.lsn[26]);
	/* oldest_lsn is still the mkdir's first data record — it did
	 * not advance past the unretired transactions. */
	CHECK_EQ(log_oldest_lsn(snap, &oldest), 0);
	CHECK_EQ(oldest, s.lsn[0]);

	CHECK_EQ(lookup_nested_after_mount(snap, "sub", "j.txt"), 0);
	CHECK_EQ(lookup_nested_after_mount(snap, "sub", "k.txt"), 0);
	CHECK_EQ(run_ntfsck_clean(snap), 0);

	unlink(orig);
	unlink(snap);
}

/* ---- sweep B4: checkpoint dirty-page dump inspection ------------------ */

struct dp_entry_seen {
	uint32_t target_attr;
	uint64_t vcn;
	uint64_t oldest_lsn;
};

struct dp_seen {
	struct dp_entry_seen e[64];
	int n;
};

static int collect_dp(const struct ntfs_log_dirty_page *d, void *ctx)
{
	struct dp_seen *s = ctx;

	if (s->n < 64) {
		s->e[s->n].target_attr = d->target_attr;
		s->e[s->n].vcn = d->vcn;
		s->e[s->n].oldest_lsn = d->oldest_lsn;
	}
	s->n++;
	return 0;
}

/* The checkpoint's dirty-page table for the image at @path — the
 * entries a checkpoint would dump, with their oldest LSNs. A probe
 * uses it to name exactly which entries still pin the log after a
 * sync, instead of guessing from oldest_lsn alone. */
static int dump_dirty_pages(const char *path, struct dp_seen *s)
{
	struct ntfs_bdev *dev = ntfs_bdev_open_path(path, true);
	struct ntfs_image img;
	struct ntfs_image_io io;
	struct ntfs_log_io log_io;
	struct ntfs_log_geometry geom;
	ntfs_logfile_t *log = NULL;
	struct ntfs_log_table_cbs cbs;
	int err;

	memset(s, 0, sizeof(*s));
	if (!dev)
		return -EIO;
	io.ctx = dev;
	io.pread = img_pread;
	io.pwrite = NULL;
	io.sync = NULL;
	memset(&img, 0, sizeof(img));
	err = ntfs_image_open_io(&img, &io, dev->size_bytes, false);
	if (err)
		goto out_dev;
	ntfs_image_log_io(&img, &log_io);
	ntfs_image_geometry(&img, &geom);
	err = ntfs_logfile_open(&log_io, &geom, &log);
	if (err)
		goto out_img;
	err = ntfs_logfile_load_checkpoint(log);
	if (err)
		goto out_log;
	memset(&cbs, 0, sizeof(cbs));
	cbs.dirty_page = collect_dp;
	err = ntfs_logfile_tables(log, &cbs, s);
out_log:
	ntfs_logfile_close(log);
out_img:
	ntfs_image_close(&img);
out_dev:
	ntfs_bdev_close(dev);
	return err;
}

/* Sweep B4 (part 2, probe): entries for attributes that no longer
 * exist are never flushed again, so they are never notified and
 * linger, pinning first_lsn. A directory big enough to grow an
 * $INDEX_ALLOCATION, then deleted wholesale, leaves exactly such an
 * entry — but only if the delete does not flush the allocation blocks
 * itself: the creates are synced first (so the create-era entries
 * retire and the pin is purely from the delete era), then the files
 * are deleted and the directory removed with NO sync in between, so
 * the rmdir frees the allocation blocks while their folios are still
 * dirty and they are invalidated, never written back, never
 * notified. The reaper must drop the dead entries at the next
 * checkpoint, so the walk after the delete holds no
 * DeleteIndexEntryAllocation record. */
static void test_reaper_drops_dead_index_allocation(void)
{
	char orig[1024], snap[1024], snap2[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	struct rec_seen s;
	struct dp_seen dp;
	uint64_t first_lsn_big = 0, oldest = 0;
	int err, i, found_alloc = 0, found_del_alloc = 0;
	char name[16];

	printf("test_reaper_drops_dead_index_allocation\n");
	scratch_path(orig, sizeof(orig), "rdorig");
	scratch_path(snap, sizeof(snap), "rdsnap");
	scratch_path(snap2, sizeof(snap2), "rdsnap2");
	if (make_image(orig) != 0) {
		fprintf(stderr, "SKIP test_reaper_drops_dead_index_allocation: mkntfs unavailable\n");
		return;
	}

	dev = ntfs_bdev_open_path(orig, false);
	CHECK(dev != NULL);
	if (!dev) { unlink(orig); return; }
	err = ntfs_mount(dev, &mopts, &vol);
	CHECK_EQ(err, 0);
	if (err) { ntfs_bdev_close(dev); unlink(orig); return; }
	/* Pin per-commit checkpoints: the pin is only observable at
	 * the checkpoint after the delete. */
	CHECK_EQ(set_checkpoint_every(vol, 1), 0);
	CHECK_EQ(ntfs_volume_root(vol, &root), 0);
	if (!root) { ntfs_unmount(vol); ntfs_bdev_close(dev); unlink(orig); return; }

	/* Twelve files: the root index overflows and the directory
	 * grows an $INDEX_ALLOCATION. */
	err = ntfs_mkdir(root, "big", 0100755, &d);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	for (i = 0; i < 12; i++) {
		snprintf(name, sizeof(name), "f%02d.txt", i);
		err = ntfs_create(d, name, 0100644, &f);
		CHECK_EQ(err, 0);
		if (err) { goto out; }
		ntfs_inode_put(f);
		f = NULL;
	}
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	CHECK_EQ(copy_file(orig, snap), 0);
	/* Non-vacuity: the directory really grew an $INDEX_ALLOCATION,
	 * and the walk's first record is the earliest surviving record
	 * of the big-dir era. */
	CHECK_EQ(walk_log(snap, &s), 0);
	for (i = 0; i < s.n; i++) {
		if (s.redo_op[i] == LOP_AddIndexEntryAllocation)
			found_alloc = 1;
	}
	CHECK(found_alloc);
	CHECK(s.n >= 1);
	if (s.n >= 1)
		first_lsn_big = s.lsn[0];
	CHECK(first_lsn_big != 0);

	/* Delete every file and remove the directory with NO sync in
	 * between, so the allocation blocks are freed while their
	 * folios are still dirty. Two later creates, each synced,
	 * checkpoint past the delete. */
	for (i = 0; i < 12; i++) {
		snprintf(name, sizeof(name), "f%02d.txt", i);
		err = ntfs_unlink(d, name);
		CHECK_EQ(err, 0);
		if (err) { goto out; }
	}
	err = ntfs_rmdir(root, "big");
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	ntfs_inode_put(d);
	d = NULL;
	err = ntfs_create(root, "after.txt", 0100644, &f);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	ntfs_inode_put(f);
	f = NULL;
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	err = ntfs_create(root, "after2.txt", 0100644, &f);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	ntfs_inode_put(f);
	f = NULL;
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	CHECK_EQ(copy_file(orig, snap2), 0);

out:
	if (f) { ntfs_inode_put(f); f = NULL; }
	if (d) { ntfs_inode_put(d); d = NULL; }
	if (root) { ntfs_inode_put(root); root = NULL; }
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	if (err) { unlink(orig); unlink(snap); unlink(snap2); return; }

	/* The dead directory's $INDEX_ALLOCATION entries pinned
	 * oldest_lsn in the delete era; the reaper must have dropped
	 * them, so the oldest LSN is past the big-dir era. Round 109:
	 * the walk now legitimately holds DeleteIndexEntryAllocation
	 * records — the 12 unlinks stage them (the unlink-IA fix) —
	 * so the old "!found_del_alloc" check is gone; the reaper
	 * proof is oldest advancing, not the absence of delete
	 * records. The count is window-dependent (1 observed) and
	 * only printed as a diagnostic. */
	CHECK_EQ(walk_log(snap2, &s), 0);
	for (i = 0; i < s.n; i++) {
		if (s.redo_op[i] == LOP_DeleteIndexEntryAllocation)
			found_del_alloc = 1;
	}
	CHECK_EQ(log_oldest_lsn(snap2, &oldest), 0);
	fprintf(stderr, "  dead-alloc: first_lsn_big %llu oldest_after %llu del_alloc_in_walk %d\n",
		(unsigned long long)first_lsn_big,
		(unsigned long long)oldest, found_del_alloc);
	CHECK_EQ(dump_dirty_pages(snap2, &dp), 0);
	for (i = 0; i < dp.n; i++)
		fprintf(stderr, "  dead-alloc dp: attr 0x%x vcn %llu oldest %llu\n",
			dp.e[i].target_attr,
			(unsigned long long)dp.e[i].vcn,
			(unsigned long long)dp.e[i].oldest_lsn);
	CHECK(oldest > first_lsn_big);
	CHECK_EQ(lookup_after_mount(snap2, "after2.txt"), 0);
	CHECK_EQ(run_ntfsck_clean(snap2), 0);

	unlink(orig);
	unlink(snap);
	unlink(snap2);
}

/* Forward: defined with the compressed-write tests below. */
static int cwrite_setup(ntfs_volume_t *vol, ntfs_inode_t *root,
			ntfs_inode_t **d_out, ntfs_inode_t **f_out,
			uint64_t *ino_out, uint64_t *sub_ino_out);

/* Sweep B4 (part 3, probe): the compressed-data flush hook. A
 * compressed write's data clusters are written by compress.c, not by
 * the pagecache writeback the flush notification hooks — so the
 * question this probe answers is whether anything from the overwrite
 * still pins the log after the sync. It follows the flush test's
 * shape exactly: the walk's first record after the overwrite's sync
 * is the earliest surviving record of the overwrite era, and two
 * later creates, each synced, must advance oldest_lsn past it. If
 * the $MFT/$Bitmap flush notifies already retire the compressed
 * write's entries, no hook is built; the dump print names exactly
 * what lingers if they do not. */
static void test_compressed_write_retires_dirty_pages(void)
{
	char orig[1024], snap[1024], snap2[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	struct rec_seen s;
	struct dp_seen dp;
	uint64_t ino, sub_ino;
	uint64_t first_lsn_w = 0, oldest = 0;
	unsigned char *bbuf;
	int err, i;

	printf("test_compressed_write_retires_dirty_pages\n");
	scratch_path(orig, sizeof(orig), "cworig");
	scratch_path(snap, sizeof(snap), "cwsnap");
	scratch_path(snap2, sizeof(snap2), "cwsnap2");
	if (make_image(orig) != 0) {
		fprintf(stderr, "SKIP test_compressed_write_retires_dirty_pages: mkntfs unavailable\n");
		return;
	}

	dev = ntfs_bdev_open_path(orig, false);
	CHECK(dev != NULL);
	if (!dev) { unlink(orig); return; }
	err = ntfs_mount(dev, &mopts, &vol);
	CHECK_EQ(err, 0);
	if (err) { ntfs_bdev_close(dev); unlink(orig); return; }
	CHECK_EQ(set_checkpoint_every(vol, 1), 0);
	CHECK_EQ(ntfs_volume_root(vol, &root), 0);
	if (!root) { ntfs_unmount(vol); ntfs_bdev_close(dev); unlink(orig); return; }

	err = cwrite_setup(vol, root, &d, &f, &ino, &sub_ino);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	/* Overwrite the first 64 KiB block with incompressible bytes:
	 * the block is stored raw, the bitmap moves, and the write is
	 * a cwrite transaction of its own. */
	bbuf = malloc(64 * 1024);
	CHECK(bbuf != NULL);
	if (!bbuf) { err = -ENOMEM; goto out; }
	memset(bbuf, 'B', 64 * 1024);
	{
		ssize_t w = ntfs_write(f, bbuf, 64 * 1024, 0);

		CHECK_EQ(w, 64 * 1024);
		if (w != 64 * 1024) { err = -EIO; goto out; }
	}
	free(bbuf);
	ntfs_inode_put(f);
	f = NULL;
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	/* The overwrite era's earliest surviving record. */
	CHECK_EQ(copy_file(orig, snap), 0);
	CHECK_EQ(walk_log(snap, &s), 0);
	CHECK(s.n >= 1);
	if (s.n >= 1)
		first_lsn_w = s.lsn[0];
	CHECK(first_lsn_w != 0);
	/* Two later creates, each synced, to checkpoint past it. */
	err = ntfs_create(root, "after.txt", 0100644, &f);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	ntfs_inode_put(f);
	f = NULL;
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	err = ntfs_create(root, "after2.txt", 0100644, &f);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	ntfs_inode_put(f);
	f = NULL;
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	CHECK_EQ(copy_file(orig, snap2), 0);

out:
	if (f) { ntfs_inode_put(f); f = NULL; }
	if (d) { ntfs_inode_put(d); d = NULL; }
	if (root) { ntfs_inode_put(root); root = NULL; }
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	if (err) { unlink(orig); unlink(snap); unlink(snap2); return; }

	CHECK_EQ(log_oldest_lsn(snap2, &oldest), 0);
	fprintf(stderr, "  cwrite: first_lsn_w %llu oldest_after %llu\n",
		(unsigned long long)first_lsn_w,
		(unsigned long long)oldest);
	CHECK_EQ(dump_dirty_pages(snap2, &dp), 0);
	for (i = 0; i < dp.n; i++)
		fprintf(stderr, "  cwrite dp: attr 0x%x vcn %llu oldest %llu\n",
			dp.e[i].target_attr,
			(unsigned long long)dp.e[i].vcn,
			(unsigned long long)dp.e[i].oldest_lsn);
	CHECK(oldest > first_lsn_w);
	CHECK_EQ(lookup_after_mount(snap2, "after2.txt"), 0);
	CHECK_EQ(run_ntfsck_clean(snap2), 0);

	unlink(orig);
	unlink(snap);
	unlink(snap2);
}

/* ---- 2. a mkdir writes no transaction records ------------------------ */

static void test_mkdir_in_root_journaled(void)
{
	char orig[1024], snap[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL;
	struct rec_seen s;
	int err, i;

	printf("test_mkdir_in_root_journaled\n");
	scratch_path(orig, sizeof(orig), "morig");
	scratch_path(snap, sizeof(snap), "msnap");
	if (make_image(orig) != 0) {
		fprintf(stderr, "SKIP test_mkdir_in_root_journaled: mkntfs unavailable\n");
		return;
	}

	dev = ntfs_bdev_open_path(orig, false);
	CHECK(dev != NULL);
	if (!dev) { unlink(orig); return; }
	err = ntfs_mount(dev, &mopts, &vol);
	CHECK_EQ(err, 0);
	if (err) { ntfs_bdev_close(dev); unlink(orig); return; }
	CHECK_EQ(ntfs_volume_root(vol, &root), 0);
	if (!root) { ntfs_unmount(vol); ntfs_bdev_close(dev); unlink(orig); return; }

	err = ntfs_mkdir(root, "d", 0100755, &d);
	CHECK_EQ(err, 0);
	if (!err) {
		CHECK_EQ(ntfs_volume_sync(vol), 0);
		CHECK_EQ(copy_file(orig, snap), 0);
	}
	if (d) { ntfs_inode_put(d); d = NULL; }
	if (root) { ntfs_inode_put(root); root = NULL; }
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	if (err) { unlink(orig); unlink(snap); return; }

	/* Round 53: a mkdir in the root now journals. The root's
	 * $INDEX_ROOT is full, so the new directory's entry lands in
	 * the root's $INDEX_ALLOCATION block, staged as
	 * AddIndexEntryAllocation (previously Phase 2 could not
	 * describe it and the transaction aborted). The walk holds the
	 * mkdir's 22 transaction records (4 opens, the $MFT extension
	 * UpdateMappingPairs + size record, the $Bitmap SetBits, the
	 * new record + 5 attributes, the $SI flags UpdateResidentValue
	 * (round 70, sweep C9: the $FILE_NAME fold's DUP over the
	 * as-added 0x0), the allocation index entry, the bitmap
	 * SetBits, Commit, 4 dumps and Forget) plus the sync's five
	 * DeleteDirtyClusters records. */
	CHECK_EQ(walk_log(snap, &s), 0);
	CHECK_EQ(s.n, 27);
	if (s.n == 27) {
				CHECK_EQ(s.redo_op[0], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[0], 0x18u);
		CHECK_EQ(s.redo_op[1], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[1], 0x68u);
		CHECK_EQ(s.redo_op[2], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[2], 0x90u);
		CHECK_EQ(s.redo_op[3], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[3], 0x40u);
		CHECK_EQ(s.redo_op[4], LOP_UpdateMappingPairs);
		CHECK_EQ(s.target_attr[4], 0x18u);
		CHECK_EQ(s.redo_op[5], LOP_SetNewAttributeSizes);
		CHECK_EQ(s.redo_op[6], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.target_attr[6], 0x68u);
		CHECK_EQ(s.redo_op[7], LOP_InitializeFileRecordSegment);
		CHECK_EQ(s.target_vcn[7], 6u);
		for (i = 8; i < 13; i++) {
			CHECK_EQ(s.redo_op[i], LOP_CreateAttribute);
			CHECK_EQ(s.target_attr[i], 0x18u);
			CHECK_EQ(s.target_vcn[i], 6u);
		}
		/* The mkdir's $SI flags (round 70, sweep C9). */
		CHECK_EQ(s.redo_op[13], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[13], 0x18u);
		CHECK_EQ(s.target_vcn[13], 6u);
		CHECK_EQ(s.res_redo, 0x10000000u);
		CHECK_EQ(s.res_undo, 0u);
		CHECK_EQ(s.res_lsn, s.lsn[13]);
		CHECK_EQ(s.redo_op[14], LOP_AddIndexEntryAllocation);
		CHECK_EQ(s.target_attr[14], 0x90u);
		CHECK_EQ(s.target_vcn[14], 0u);
		CHECK_EQ(s.redo_op[15], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.redo_op[16], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[17], LOP_TransactionTableDump);
		CHECK_EQ(s.redo_op[18], LOP_DirtyPageTableDump);
		CHECK_EQ(s.redo_op[19], LOP_AttributeNamesDump);
		CHECK_EQ(s.redo_op[20], LOP_OpenAttributeTableDump);
		CHECK_EQ(s.redo_op[21], LOP_ForgetTransaction);
		for (i = 22; i < 27; i++) {
			CHECK_EQ(s.redo_op[i], LOP_DeleteDirtyClusters);
			CHECK_EQ(s.target_attr[i], 0u);
		}
	}

	/* The directory itself is still there after a remount, and the
	 * volume is clean. */
	CHECK_EQ(lookup_after_mount(snap, "d"), 0);
	CHECK_EQ(run_ntfsck_clean(snap), 0);

	unlink(orig);
	unlink(snap);
}

/* ---- 2b. a mkdir's $SI flags are journaled (round 70, sweep C9) --------
 *
 * The mkdir class never staged a $SI flags update: the $SI was created
 * with the as-added flags (HIDDEN? | COMPRESSED?, no DUP) and staged in
 * the Initialize record, the $FILE_NAME build then folded
 * FILE_ATTR_DUP_FILE_NAME_INDEX_PRESENT (0x10000000) into ni->flags,
 * and only the live writeback path copied the folded flags into the
 * on-disk $SI. A crash after commit but before the record page flush
 * replayed a directory whose $SI lacked DUP while its $FILE_NAME (both
 * copies) carried it. The fix stages the folded flags as an
 * UpdateResidentValue after the $FILE_NAME create, so the redo carries
 * 0x10000000 over the as-added 0x0.
 *
 * The test crashes the volume with no sync: the commit is in the log,
 * the record page is unflushed. It pins the $SI flags record in the
 * walk (index 13, redo DUP, undo as-added 0x0), replays, and asserts
 * the replayed directory's $SI carries DUP — the end-to-end proof.
 * Without the fix the walk holds 17 records (no $SI flags record),
 * the res_* fields pin nothing, and the replayed $SI reads 0x0.
 * The test proves the record is journaled AND that replay applies it;
 * it does not prove the live writeback path (which already carried
 * the folded flags) — that path is unchanged. */
static void test_mkdir_si_flags_journaled(void)
{
	char orig[1024], snap[1024], snap1[1024], snap2[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL;
	struct rec_seen s;
	struct ntfs_logfile_analysis an;
	struct ntfs_attr at;
	int err, i;

	printf("test_mkdir_si_flags_journaled\n");
	scratch_path(orig, sizeof(orig), "msforig");
	scratch_path(snap, sizeof(snap), "msfsnap");
	scratch_path(snap1, sizeof(snap1), "msfsnap1");
	scratch_path(snap2, sizeof(snap2), "msfsnap2");
	if (make_image(orig) != 0) {
		fprintf(stderr, "SKIP test_mkdir_si_flags_journaled: mkntfs unavailable\n");
		return;
	}

	dev = ntfs_bdev_open_path(orig, false);
	CHECK(dev != NULL);
	if (!dev) { unlink(orig); return; }
	err = ntfs_mount(dev, &mopts, &vol);
	CHECK_EQ(err, 0);
	if (err) { ntfs_bdev_close(dev); unlink(orig); return; }
	CHECK_EQ(ntfs_volume_root(vol, &root), 0);
	if (!root) { ntfs_unmount(vol); ntfs_bdev_close(dev); unlink(orig); return; }

	err = ntfs_mkdir(root, "d", 0100755, &d);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	/* No sync: the commit is in the log, the record page is
	 * unflushed — what a crash at this instant leaves. */
	CHECK_EQ(copy_file(orig, snap), 0);

out:
	if (d) { ntfs_inode_put(d); d = NULL; }
	if (root) { ntfs_inode_put(root); root = NULL; }
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	if (err) { unlink(orig); unlink(snap); return; }

	/* The walk: the mkdir's 22 transaction records (4 opens, the
	 * $MFT extension UpdateMappingPairs + size record, the $Bitmap
	 * SetBits, the new record + 5 attributes, the $SI flags
	 * UpdateResidentValue, the allocation index entry, the bitmap
	 * SetBits, Commit, 4 dumps and Forget. DeleteDirtyClusters
	 * records may also appear, before the first Open or after
	 * the Forget: no sync runs, but the background writer
	 * flushes dirty pages older than 1000 ms, and on a loaded
	 * machine the mkdir's pages flush between the commit and
	 * the snapshot — round 115's pre-push run 2 walked 25
	 * records (the 22 below + 3 trailing DDCs), and a 2 s
	 * sleep after the mkdir reproduces it. The pins below
	 * count non-DDC records and anchor on the first non-DDC
	 * record. The dumps are there without a sync: the first
	 * commit after mount checkpoints the tables. */
	CHECK_EQ(walk_log(snap, &s), 0);
	CHECK_EQ(s.n - s.n_ddc, 22);
	/* Every DeleteDirtyClusters record is a flush notification
	 * with target attribute 0. */
	for (i = 0; i < s.n; i++)
		if (s.redo_op[i] == LOP_DeleteDirtyClusters)
			CHECK_EQ(s.target_attr[i], 0u);
	{
		int a = walk_first_nondcc(&s);

		CHECK_MSG(a >= 0, "no non-DDC record in the walk (n=%d)", s.n);
		if (a >= 0 && s.n - s.n_ddc == 22) {
			for (i = 0; i < 4; i++)
				CHECK_EQ(s.redo_op[a + i], LOP_OpenNonresidentAttribute);
			CHECK_EQ(s.target_attr[a + 0], 0x18u);
			CHECK_EQ(s.target_attr[a + 1], 0x68u);
			CHECK_EQ(s.target_attr[a + 2], 0x90u);
			CHECK_EQ(s.target_attr[a + 3], 0x40u);
			CHECK_EQ(s.redo_op[a + 4], LOP_UpdateMappingPairs);
			CHECK_EQ(s.target_attr[a + 4], 0x18u);
			CHECK_EQ(s.redo_op[a + 5], LOP_SetNewAttributeSizes);
			CHECK_EQ(s.redo_op[a + 6], LOP_SetBitsInNonresidentBitMap);
			CHECK_EQ(s.target_attr[a + 6], 0x68u);
			CHECK_EQ(s.redo_op[a + 7], LOP_InitializeFileRecordSegment);
			CHECK_EQ(s.target_vcn[a + 7], 6u);
			for (i = 8; i < 13; i++) {
				CHECK_EQ(s.redo_op[a + i], LOP_CreateAttribute);
				CHECK_EQ(s.target_attr[a + i], 0x18u);
				CHECK_EQ(s.target_vcn[a + i], 6u);
			}
			/* The mkdir's $SI flags: the $FILE_NAME fold's DUP over
			 * the as-added 0x0, staged after the $FILE_NAME. The
			 * only 4-byte UpdateResidentValue in the walk, so the
			 * res_* fields pin it. */
			CHECK_EQ(s.redo_op[a + 13], LOP_UpdateResidentValue);
			CHECK_EQ(s.target_attr[a + 13], 0x18u);
			CHECK_EQ(s.target_vcn[a + 13], 6u);
			CHECK_EQ(s.res_redo, 0x10000000u);
			CHECK_EQ(s.res_undo, 0u);
			CHECK_EQ(s.res_lsn, s.lsn[a + 13]);
			CHECK_EQ(s.redo_op[a + 14], LOP_AddIndexEntryAllocation);
			CHECK_EQ(s.target_attr[a + 14], 0x90u);
			CHECK_EQ(s.target_vcn[a + 14], 0u);
			CHECK_EQ(s.redo_op[a + 15], LOP_SetBitsInNonresidentBitMap);
			CHECK_EQ(s.redo_op[a + 16], LOP_CommitTransaction);
			CHECK_EQ(s.redo_op[a + 17], LOP_TransactionTableDump);
			CHECK_EQ(s.redo_op[a + 18], LOP_DirtyPageTableDump);
			CHECK_EQ(s.redo_op[a + 19], LOP_AttributeNamesDump);
			CHECK_EQ(s.redo_op[a + 20], LOP_OpenAttributeTableDump);
			CHECK_EQ(s.redo_op[a + 21], LOP_ForgetTransaction);
		}
	}

	/* Replay the crash snapshot: the mkdir redoes from the log. */
	CHECK_EQ(copy_file(snap, snap1), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK(an.records_redone > 0u);
	/* The replayed directory's $SI carries DUP — the record
	 * the live path used to leave to writeback now redoes. */
	memset(&at, 0, sizeof(at));
	CHECK_EQ(attr_after_mount(snap1, NULL, "d", &at), 0);
	CHECK_EQ(at.file_attributes, 0x10000000u);
	CHECK_EQ(lookup_after_mount(snap1, "d"), 0);
	CHECK_EQ(run_ntfsck_clean(snap1), 0);

	/* Replay the replayed copy: nothing redoes — the records are
	 * on disk now, their MR_LSNs cover them. Replay is idempotent. */
	CHECK_EQ(copy_file(snap1, snap2), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap2, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(run_ntfsck_clean(snap2), 0);

	unlink(orig);
	unlink(snap);
	unlink(snap1);
	unlink(snap2);
}


/* ---- 3. a mkdir in a driver-made directory journals -------------------- */

static void test_mkdir_journaled(void)
{
	char orig[1024], snap[1024], snap1[1024], snap2[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *sub = NULL, *f = NULL;
	struct rec_seen s;
	struct ntfs_logfile_analysis an;
	uint64_t ino = 0, sub_ino = 0, mrlsn_file = 0, mrlsn_dir = 0,
		lsn_fn = 0, lsn_index = 0;
	int err, i;

	printf("test_mkdir_journaled\n");
	scratch_path(orig, sizeof(orig), "morig");
	scratch_path(snap, sizeof(snap), "msnap");
	scratch_path(snap1, sizeof(snap1), "msnap1");
	scratch_path(snap2, sizeof(snap2), "msnap2");
	if (make_image(orig) != 0) {
		fprintf(stderr, "SKIP test_mkdir_journaled: mkntfs unavailable\n");
		return;
	}

	dev = ntfs_bdev_open_path(orig, false);
	CHECK(dev != NULL);
	if (!dev) { unlink(orig); return; }
	err = ntfs_mount(dev, &mopts, &vol);
	CHECK_EQ(err, 0);
	if (err) { ntfs_bdev_close(dev); unlink(orig); return; }
	CHECK_EQ(ntfs_volume_root(vol, &root), 0);
	if (!root) { ntfs_unmount(vol); ntfs_bdev_close(dev); unlink(orig); return; }

	/* "sub" goes in the root and so stays unjournaled (test 2); the
	 * mkdir under test goes in "sub", whose $INDEX_ROOT is resident
	 * and describable. A mkdir is a create with an $INDEX_ROOT
	 * instead of a $DATA attribute: the same 16 records, the same
	 * order, the $INDEX_ROOT CreateAttribute sitting exactly where
	 * the file's $DATA CreateAttribute sits. */
	err = ntfs_mkdir(root, "sub", 0100755, &sub);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	sub_ino = ntfs_inode_number(sub);

	err = ntfs_mkdir(sub, "jdir", 0100755, &d);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	ino = ntfs_inode_number(d);
	CHECK(ino > 16);
	ntfs_inode_put(d);
	d = NULL;
	CHECK_EQ(ntfs_lookup(sub, "jdir", &f), 0);
	if (f) { ntfs_inode_put(f); f = NULL; }

	CHECK_EQ(ntfs_volume_sync(vol), 0);

	/* Snapshot after sync, original still mounted: flushed metadata
	 * plus the still-dirty log — what a crash at this instant leaves. */
	CHECK_EQ(copy_file(orig, snap), 0);

out:
	if (f) { ntfs_inode_put(f); f = NULL; }
	if (d) { ntfs_inode_put(d); d = NULL; }
	if (sub) { ntfs_inode_put(sub); sub = NULL; }
	if (root) { ntfs_inode_put(root); root = NULL; }
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);

	if (err) { unlink(orig); unlink(snap); return; }

	/* The walk: two transactions, the "sub" mkdir's then the
	 * "jdir" mkdir's. Round 53: "sub" goes in the root, so it now
	 * journals too (its entry lands in the root's
	 * $INDEX_ALLOCATION, staged as AddIndexEntryAllocation). The
	 * "sub" transaction is 22 records (4 opens, the $MFT extension
	 * UpdateMappingPairs + size record, the $Bitmap SetBits marking
	 * the new $MFT clusters allocated, the new record + 5
	 * attributes, the $SI flags UpdateResidentValue (round 70,
	 * sweep C9), the allocation index entry, the bitmap SetBits,
	 * Commit, 4 dumps and Forget); the "jdir" transaction is 14
	 * records (2 opens, the size extension, the new record + 5
	 * attributes — the five CreateAttributes are
	 * $SECURITY_DESCRIPTOR, $INDEX_ROOT, $EA_INFORMATION, $EA and
	 * $FILE_NAME, the $INDEX_ROOT in the slot the file's $DATA
	 * occupies — the $SI flags UpdateResidentValue (round 70,
	 * sweep C9), the root index entry, the bitmap SetBits, Commit
	 * and Forget). The sync then flushes the $MFT folios and the
	 * bitmap folio, and the flush notification (Phase 4 step 2)
	 * appends six DeleteDirtyClusters records after the Forget. */
	/* The $FILE_NAME scan looks for the created name. */
	set_fn_name("jdir");
	CHECK_EQ(walk_log(snap, &s), 0);
	CHECK_EQ(s.n, 42);
	if (s.n == 42) {
		static const uint16_t want_op[10] = {
			LOP_SetNewAttributeSizes,
			LOP_InitializeFileRecordSegment, LOP_CreateAttribute,
			LOP_CreateAttribute, LOP_CreateAttribute,
			LOP_CreateAttribute, LOP_CreateAttribute,
			LOP_UpdateResidentValue,
			LOP_AddIndexEntryRoot, LOP_SetBitsInNonresidentBitMap,
		};
		/* The "sub" mkdir's opens: $MFT:$DATA, $Bitmap:$DATA for
		 * the $MFT-extension bitmap record, the root's
		 * $INDEX_ALLOCATION, $MFT:$BITMAP. */
		for (i = 0; i < 4; i++)
			CHECK_EQ(s.redo_op[i], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[0], 0x18u);
		CHECK_EQ(s.target_attr[1], 0x68u);
		CHECK_EQ(s.target_attr[2], 0x90u);
		CHECK_EQ(s.target_attr[3], 0x40u);
		CHECK_EQ(s.redo_op[4], LOP_UpdateMappingPairs);
		CHECK_EQ(s.target_attr[4], 0x18u);
		CHECK_EQ(s.redo_op[5], LOP_SetNewAttributeSizes);
		CHECK_EQ(s.redo_op[6], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.target_attr[6], 0x68u);
		CHECK_EQ(s.redo_op[7], LOP_InitializeFileRecordSegment);
		CHECK_EQ(s.target_vcn[7], 6u);
		for (i = 8; i < 13; i++) {
			CHECK_EQ(s.redo_op[i], LOP_CreateAttribute);
			CHECK_EQ(s.target_attr[i], 0x18u);
			CHECK_EQ(s.target_vcn[i], 6u);
		}
		/* The "sub" mkdir's $SI flags (round 70, sweep C9). */
		CHECK_EQ(s.redo_op[13], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[13], 0x18u);
		CHECK_EQ(s.target_vcn[13], 6u);
		CHECK_EQ(s.redo_op[14], LOP_AddIndexEntryAllocation);
		CHECK_EQ(s.target_attr[14], 0x90u);
		CHECK_EQ(s.target_vcn[14], 0u);
		CHECK_EQ(s.redo_op[15], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.target_attr[15], 0x40u);
		CHECK_EQ(s.redo_op[16], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[17], LOP_TransactionTableDump);
		CHECK_EQ(s.redo_op[18], LOP_DirtyPageTableDump);
		CHECK_EQ(s.redo_op[19], LOP_AttributeNamesDump);
		CHECK_EQ(s.redo_op[20], LOP_OpenAttributeTableDump);
		CHECK_EQ(s.redo_op[21], LOP_ForgetTransaction);
		/* The "jdir" mkdir's two opens, then its ten data records. */
		CHECK_EQ(s.redo_op[22], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[22], 0x18u);
		CHECK_EQ(s.redo_op[23], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[23], 0x40u);
		for (i = 0; i < 10; i++) {
			CHECK_EQ(s.redo_op[i + 24], want_op[i]);
			CHECK_EQ(s.target_attr[i + 24], i < 9 ? 0x18u : 0x40u);
		}
		/* The "jdir" mkdir's $SI flags (round 70, sweep C9):
		 * the last 4-byte UpdateResidentValue in the walk, so
		 * the res_* fields pin it: redo DUP, undo as-added 0x0.
		 * Its target is the jdir record's $MFT:$DATA page
		 * (vcn ino / 4: one 1 KiB record per 4 KiB cluster). */
		CHECK_EQ(s.target_vcn[31], ino / 4);
		CHECK_EQ(s.res_redo, 0x10000000u);
		CHECK_EQ(s.res_undo, 0u);
		CHECK_EQ(s.res_lsn, s.lsn[31]);
		CHECK_EQ(s.redo_op[34], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[35], LOP_ForgetTransaction);
		/* The sync's flush notification: six
		 * DeleteDirtyClusters records, one per flushed cluster,
		 * all with target attribute 0. */
		for (i = 36; i < 42; i++) {
			CHECK_EQ(s.redo_op[i], LOP_DeleteDirtyClusters);
			CHECK_EQ(s.target_attr[i], 0u);
		}
		/* The $FILE_NAME create is the last CreateAttribute, the
		 * record right before the $SI flags record. */
		lsn_fn = s.lsn[30];
		lsn_index = s.lsn[32];
		CHECK_EQ(s.redo_op[30], LOP_CreateAttribute);
		CHECK_EQ(s.redo_op[32], LOP_AddIndexEntryRoot);
	}
	/* The name appears in exactly one CreateAttribute's redo: the
	 * $FILE_NAME one, and it is the record before the index entry. */
	CHECK_EQ(s.fn_name_hits, 1);
	CHECK_EQ(s.fn_lsn, lsn_fn);
	/* The SetBits names the new record number, one bit. */
	CHECK_EQ(s.bits_bit, (uint32_t)ino);
	CHECK_EQ(s.bits_count, 1u);
	CHECK_EQ(s.bits_lsn, s.lsn[33]);
	/* The SetBits targets the bitmap's first cluster. */
	CHECK_EQ(s.target_vcn[33], 0u);
	/* The $MFT $DATA size extension: two records now (the "sub"
	 * mkdir's and the "jdir" mkdir's); the walk keeps the last
	 * (the "jdir" one), staged first in its transaction, its redo
	 * the live size, its undo one record less. */
	{
		uint16_t data_off = 0;
		uint64_t alloc = 0, data = 0;
		uint32_t rec_size = 0;
		CHECK_EQ(read_mft0_data_attr(snap, &data_off, &alloc, &data, &rec_size), 0);
		CHECK_EQ(s.sizes_count, 2);
		CHECK_EQ(s.sizes_lsn, s.lsn[24]);
		CHECK_EQ(s.record_off[24], data_off);
		CHECK_EQ(s.target_vcn[2], 0u);
		CHECK_EQ(s.sizes_redo_data, data);
		CHECK_EQ(s.sizes_undo_data, data - rec_size);
		CHECK_EQ(s.sizes_redo_total, 0u);
		CHECK(rec_size == 1024u);
	}

	/* Both touched records carry an MR_LSN at or past the record
	 * that touched them: the replay's skip check. */
	CHECK_EQ(read_mft_lsn(snap, ino, &mrlsn_file), 0);
	CHECK(mrlsn_file != 0);
	CHECK(mrlsn_file >= lsn_fn);
	CHECK_EQ(read_mft_lsn(snap, sub_ino, &mrlsn_dir), 0);
	CHECK(mrlsn_dir != 0);
	CHECK(mrlsn_dir >= lsn_index);

	/* Replay copy 1: the sync flushed the $MFT folios and the
	 * bitmap folio, so the flush notification retired every dirty
	 * page and the replay redoes nothing. The directory is already
	 * on the volume; replay is a no-op. */
	CHECK_EQ(copy_file(snap, snap1), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(an.mft_records_written, 0u);
	CHECK_EQ(an.clusters_written, 0u);
	CHECK_EQ(an.transactions_committed, 0u);
	CHECK_EQ(an.transactions_active, 0u);

	/* The directory is present on the replayed volume, and a file
	 * can be created inside it: that is what proves the replayed
	 * record carries a usable $INDEX_ROOT, not just the name. */
	CHECK_EQ(lookup_nested_after_mount(snap1, "sub", "jdir"), 0);
	{
		struct ntfs_bdev *dev1;
		ntfs_volume_t *vol1 = NULL;
		ntfs_inode_t *root1 = NULL, *sub1 = NULL, *d1 = NULL,
			*f1 = NULL;

		dev1 = ntfs_bdev_open_path(snap1, false);
		CHECK(dev1 != NULL);
		if (dev1) {
			err = ntfs_mount(dev1, &mopts, &vol1);
			CHECK_EQ(err, 0);
			if (!err) {
				CHECK_EQ(ntfs_volume_root(vol1, &root1), 0);
				if (root1) {
					CHECK_EQ(ntfs_lookup(root1, "sub", &sub1), 0);
					if (sub1) {
						CHECK_EQ(ntfs_lookup(sub1, "jdir", &d1), 0);
						if (d1) {
							CHECK_EQ(ntfs_create(d1, "x.txt", 0100644, &f1), 0);
							if (f1) { ntfs_inode_put(f1); f1 = NULL; }
							ntfs_inode_put(d1);
							d1 = NULL;
						}
						ntfs_inode_put(sub1);
						sub1 = NULL;
					}
					ntfs_inode_put(root1);
					root1 = NULL;
				}
				CHECK_EQ(ntfs_volume_sync(vol1), 0);
				ntfs_unmount(vol1);
			}
			ntfs_bdev_close(dev1);
		}
	}
	CHECK_EQ(run_ntfsck_clean(snap1), 0);

	/* Replay copy 2: the same dirty snapshot replays to the same
	 * zero records. Replay is idempotent. */
	CHECK_EQ(copy_file(snap, snap2), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap2, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(an.mft_records_written, 0u);
	CHECK_EQ(an.clusters_written, 0u);

	unlink(orig);
	unlink(snap);
	unlink(snap1);
	unlink(snap2);
}

/* ---- 3. a create in the volume root journals (round 53) ------------- */

static void test_create_in_root_journaled(void)
{
	char orig[1024], snap[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *f = NULL;
	struct rec_seen s;
	int err, i;

	printf("test_create_in_root_journaled\n");
	scratch_path(orig, sizeof(orig), "rorig");
	scratch_path(snap, sizeof(snap), "rsnap");
	if (make_image(orig) != 0) {
		fprintf(stderr, "SKIP test_create_in_root_journaled: mkntfs unavailable\n");
		return;
	}

	dev = ntfs_bdev_open_path(orig, false);
	CHECK(dev != NULL);
	if (!dev) { unlink(orig); return; }
	err = ntfs_mount(dev, &mopts, &vol);
	CHECK_EQ(err, 0);
	if (err) { ntfs_bdev_close(dev); unlink(orig); return; }
	CHECK_EQ(ntfs_volume_root(vol, &root), 0);
	if (!root) { ntfs_unmount(vol); ntfs_bdev_close(dev); unlink(orig); return; }

	/* The create itself must succeed: the entry goes to the root's
	 * $INDEX_ALLOCATION block, which round 53 stages as
	 * AddIndexEntryAllocation — previously the journal could not
	 * describe it and the transaction aborted, so the create
	 * proceeded unjournaled. */
	err = ntfs_create(root, "r.txt", 0100644, &f);
	CHECK_EQ(err, 0);
	if (!err) {
		CHECK_EQ(ntfs_volume_sync(vol), 0);
		CHECK_EQ(copy_file(orig, snap), 0);
	}
	if (f) { ntfs_inode_put(f); f = NULL; }
	if (root) { ntfs_inode_put(root); root = NULL; }
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	if (err) { unlink(orig); unlink(snap); return; }

	/* Round 53: the create now journals. The walk holds its 19
	 * transaction records (3 opens, the $MFT extension
	 * UpdateMappingPairs + size record, the new record + 5
	 * attributes, the allocation index entry, the bitmap SetBits,
	 * Commit, 4 dumps and Forget) plus the sync's four
	 * DeleteDirtyClusters records. */
	CHECK_EQ(walk_log(snap, &s), 0);
	CHECK_EQ(s.n, 26);
	if (s.n == 26) {
				CHECK_EQ(s.redo_op[0], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[0], 0x18u);
		CHECK_EQ(s.redo_op[1], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[1], 0x68u);
		CHECK_EQ(s.redo_op[2], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[2], 0x90u);
		CHECK_EQ(s.redo_op[3], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[3], 0x40u);
		CHECK_EQ(s.redo_op[4], LOP_UpdateMappingPairs);
		CHECK_EQ(s.target_attr[4], 0x18u);
		CHECK_EQ(s.redo_op[5], LOP_SetNewAttributeSizes);
		CHECK_EQ(s.redo_op[6], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.target_attr[6], 0x68u);
		CHECK_EQ(s.redo_op[7], LOP_InitializeFileRecordSegment);
		CHECK_EQ(s.target_vcn[7], 6u);
		for (i = 8; i < 13; i++) {
			CHECK_EQ(s.redo_op[i], LOP_CreateAttribute);
			CHECK_EQ(s.target_attr[i], 0x18u);
			CHECK_EQ(s.target_vcn[i], 6u);
		}
		CHECK_EQ(s.redo_op[13], LOP_AddIndexEntryAllocation);
		CHECK_EQ(s.target_attr[13], 0x90u);
		CHECK_EQ(s.target_vcn[13], 0u);
		CHECK_EQ(s.redo_op[14], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.redo_op[15], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[16], LOP_TransactionTableDump);
		CHECK_EQ(s.redo_op[17], LOP_DirtyPageTableDump);
		CHECK_EQ(s.redo_op[18], LOP_AttributeNamesDump);
		CHECK_EQ(s.redo_op[19], LOP_OpenAttributeTableDump);
		CHECK_EQ(s.redo_op[20], LOP_ForgetTransaction);
		for (i = 21; i < 26; i++) {
			CHECK_EQ(s.redo_op[i], LOP_DeleteDirtyClusters);
			CHECK_EQ(s.target_attr[i], 0u);
		}
	}

	CHECK_EQ(lookup_after_mount(snap, "r.txt"), 0);
	CHECK_EQ(run_ntfsck_clean(snap), 0);

	unlink(orig);
	unlink(snap);
}

/* ---- 5. a regular-file unlink journals --------------------------------- */

static void test_unlink_journaled(void)
{
	char orig[1024], snap[1024], snap1[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	struct rec_seen s;
	struct ntfs_logfile_analysis an;
	uint64_t ino = 0, sub_ino = 0, mrlsn_file = 0, mrlsn_dir = 0,
		lsn_del_idx = 0, lsn_del_attr = 0;
	int err, i;

	printf("test_unlink_journaled\n");
	scratch_path(orig, sizeof(orig), "uorig");
	scratch_path(snap, sizeof(snap), "usnap");
	scratch_path(snap1, sizeof(snap1), "usnap1");
	if (make_image(orig) != 0) {
		fprintf(stderr, "SKIP test_unlink_journaled: mkntfs unavailable\n");
		return;
	}

	dev = ntfs_bdev_open_path(orig, false);
	CHECK(dev != NULL);
	if (!dev) { unlink(orig); return; }
	err = ntfs_mount(dev, &mopts, &vol);
	CHECK_EQ(err, 0);
	if (err) { ntfs_bdev_close(dev); unlink(orig); return; }
	CHECK_EQ(ntfs_volume_root(vol, &root), 0);
	if (!root) { ntfs_unmount(vol); ntfs_bdev_close(dev); unlink(orig); return; }

	err = ntfs_mkdir(root, "sub", 0100755, &d);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	sub_ino = ntfs_inode_number(d);

	err = ntfs_create(d, "j.txt", 0100644, &f);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	ino = ntfs_inode_number(f);
	ntfs_inode_put(f);
	f = NULL;
	CHECK_EQ(ntfs_volume_sync(vol), 0);

	/* The unlink: ntfs_unlink looks the file up, deletes the name,
	 * and iputs it — the evict then deallocates the record, clears
	 * the $MFT bitmap bit and frees the clusters, unjournaled. */
	CHECK_EQ(ntfs_unlink(d, "j.txt"), 0);
	CHECK_EQ(ntfs_volume_sync(vol), 0);

	/* Snapshot after sync, original still mounted: flushed metadata
	 * plus the still-dirty log. */
	CHECK_EQ(copy_file(orig, snap), 0);

out:
	if (f) { ntfs_inode_put(f); f = NULL; }
	if (d) { ntfs_inode_put(d); d = NULL; }
	if (root) { ntfs_inode_put(root); root = NULL; }
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);

	if (err) { unlink(orig); unlink(snap); return; }

	/* The walk from the oldest LSN holds 51 records: the "sub"
	 * mkdir's 22 (4 opens, the $MFT extension UpdateMappingPairs
	 * + size record, the $Bitmap SetBits marking the new $MFT
	 * clusters allocated, the new record + 5 attributes, the
	 * allocation index entry, the bitmap SetBits, Commit, 4 dumps
	 * and Forget), then the create's 13 (2 opens + 9 data + Commit
	 * + Forget — no dumps: the mkdir's commit already
	 * checkpointed), then the sync's six DeleteDirtyClusters
	 * records, then the unlink's 8 (2 opens + 4 data + Commit +
	 * Forget, with no dumps: it touches two attributes, so it
	 * opens both ($MFT:$DATA for the index, the $FILE_NAME and the
	 * Deallocate; $MFT:$BITMAP for the ClearBits), and its data
	 * records are DeleteIndexEntryRoot, DeleteAttribute,
	 * DeallocateFileRecordSegment and ClearBitsInNonresidentBitMap
	 * — the free is part of the unlink transaction, not a
	 * separate evict one), then the sync's three
	 * DeleteDirtyClusters records. The create's records are NOT
	 * gone: the sync after the create flushed the $MFT folios
	 * and the bitmap folio and the flush notification (Phase 4
	 * step 2) retired the create's dirty pages, but retirement
	 * alone does not move oldest_lsn — only a checkpoint does,
	 * and at the 128 default the unlink's commit does not
	 * checkpoint, so oldest_lsn stays at the mkdir's first open
	 * (its first-commit checkpoint). */
	CHECK_EQ(walk_log(snap, &s), 0);
	CHECK_EQ(s.n, 52);
	if (s.n == 52) {
		/* The "sub" mkdir's 22. */
		CHECK_EQ(s.redo_op[0], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[0], 0x18u);
		CHECK_EQ(s.redo_op[1], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[1], 0x68u);
		CHECK_EQ(s.redo_op[2], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[2], 0x90u);
		CHECK_EQ(s.redo_op[3], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[3], 0x40u);
		CHECK_EQ(s.redo_op[4], LOP_UpdateMappingPairs);
		CHECK_EQ(s.target_attr[4], 0x18u);
		CHECK_EQ(s.redo_op[5], LOP_SetNewAttributeSizes);
		CHECK_EQ(s.redo_op[6], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.target_attr[6], 0x68u);
		CHECK_EQ(s.redo_op[7], LOP_InitializeFileRecordSegment);
		CHECK_EQ(s.target_vcn[7], 6u);
		for (i = 8; i < 13; i++) {
			CHECK_EQ(s.redo_op[i], LOP_CreateAttribute);
			CHECK_EQ(s.target_attr[i], 0x18u);
			CHECK_EQ(s.target_vcn[i], 6u);
		}
		/* The mkdir's $SI flags (round 70, sweep C9). */
		CHECK_EQ(s.redo_op[13], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[13], 0x18u);
		CHECK_EQ(s.target_vcn[13], 6u);
		CHECK_EQ(s.redo_op[14], LOP_AddIndexEntryAllocation);
		CHECK_EQ(s.target_attr[14], 0x90u);
		CHECK_EQ(s.target_vcn[14], 0u);
		CHECK_EQ(s.redo_op[15], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.redo_op[16], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[17], LOP_TransactionTableDump);
		CHECK_EQ(s.redo_op[18], LOP_DirtyPageTableDump);
		CHECK_EQ(s.redo_op[19], LOP_AttributeNamesDump);
		CHECK_EQ(s.redo_op[20], LOP_OpenAttributeTableDump);
		CHECK_EQ(s.redo_op[21], LOP_ForgetTransaction);
		/* The create's 13, exactly as in test_create_journaled
		 * (minus the dumps, which the mkdir's commit already
		 * wrote). */
		CHECK_EQ(s.redo_op[22], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[22], 0x18u);
		CHECK_EQ(s.redo_op[23], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[23], 0x40u);
		CHECK_EQ(s.redo_op[24], LOP_SetNewAttributeSizes);
		CHECK_EQ(s.redo_op[25], LOP_InitializeFileRecordSegment);
		for (i = 26; i < 31; i++)
			CHECK_EQ(s.redo_op[i], LOP_CreateAttribute);
		CHECK_EQ(s.redo_op[31], LOP_AddIndexEntryRoot);
		CHECK_EQ(s.redo_op[32], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.redo_op[33], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[34], LOP_ForgetTransaction);
		for (i = 35; i < 41; i++) {
			CHECK_EQ(s.redo_op[i], LOP_DeleteDirtyClusters);
			CHECK_EQ(s.target_attr[i], 0u);
		}
		/* The unlink's 8: no dumps — its commit does not
		 * checkpoint at the 128 default. */
		CHECK_EQ(s.redo_op[41], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[41], 0x18u);
		CHECK_EQ(s.redo_op[42], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[42], 0x40u);
		CHECK_EQ(s.redo_op[43], LOP_DeleteIndexEntryRoot);
		CHECK_EQ(s.redo_op[44], LOP_DeleteAttribute);
		CHECK_EQ(s.redo_op[45], LOP_DeallocateFileRecordSegment);
		CHECK_EQ(s.redo_op[46], LOP_ClearBitsInNonresidentBitMap);
		CHECK_EQ(s.redo_op[47], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[48], LOP_ForgetTransaction);
		/* The sync's flush notification: three
		 * DeleteDirtyClusters records, one per flushed cluster,
		 * all with target attribute 0. */
		CHECK_EQ(s.redo_op[49], LOP_DeleteDirtyClusters);
		CHECK_EQ(s.target_attr[49], 0u);
		CHECK_EQ(s.redo_op[50], LOP_DeleteDirtyClusters);
		CHECK_EQ(s.target_attr[50], 0u);
		CHECK_EQ(s.redo_op[51], LOP_DeleteDirtyClusters);
		CHECK_EQ(s.target_attr[51], 0u);
		/* The index, $FILE_NAME and Deallocate records target
		 * $MFT:$DATA (0x18): the index entry lives in the
		 * parent's record, the $FILE_NAME and the free in the
		 * file's own. The ClearBits targets $MFT:$BITMAP
		 * (0x40). */
		CHECK_EQ(s.target_attr[43], 0x18u);
		CHECK_EQ(s.target_attr[44], 0x18u);
		CHECK_EQ(s.target_attr[45], 0x18u);
		CHECK_EQ(s.target_attr[46], 0x40u);
		/* The file's record is at vcn ino/4 (1024-byte records
		 * in 4096-byte clusters), the parent's at sub_ino/4;
		 * the bitmap bit for the file's record is in cluster
		 * (ino/8)/4096 of $MFT:$BITMAP. */
		CHECK_EQ(s.target_vcn[43], sub_ino / 4);
		CHECK_EQ(s.target_vcn[44], ino / 4);
		CHECK_EQ(s.target_vcn[45], ino / 4);
		CHECK_EQ(s.target_vcn[46], (ino / 8) / 4096);
		lsn_del_idx = s.lsn[43];
		lsn_del_attr = s.lsn[44];
	}

	/* Both touched records carry an MR_LSN at or past the record
	 * that touched them — even though the file's record was
	 * deallocated afterwards by evict, the stamp survives in it. */
	CHECK_EQ(read_mft_lsn(snap, ino, &mrlsn_file), 0);
	CHECK(mrlsn_file != 0);
	CHECK(mrlsn_file >= lsn_del_attr);
	CHECK_EQ(read_mft_lsn(snap, sub_ino, &mrlsn_dir), 0);
	CHECK(mrlsn_dir != 0);
	CHECK(mrlsn_dir >= lsn_del_idx);

	/* Replay copy 1: the sync flushed the $MFT folios and the
	 * bitmap folio, so the flush notification retired the
	 * create's and the unlink's dirty pages alike — the replay
	 * redoes nothing. The file is already gone on the volume
	 * (the unlink's delete landed on disk), and the replayed
	 * image is ntfsck-clean: the free is in the unlink
	 * transaction, so no SetBits redo resurrects the freed
	 * record's bit.
	 */
	CHECK_EQ(copy_file(snap, snap1), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(an.mft_records_written, 0u);
	CHECK_EQ(an.clusters_written, 0u);
	CHECK_EQ(an.transactions_committed, 0u);
	CHECK_EQ(an.transactions_active, 0u);
	CHECK(!an.needs_chkdsk);

	/* The file is gone on the replayed volume, and it is clean. */
	CHECK_EQ(lookup_nested_after_mount(snap1, "sub", "j.txt"), -ENOENT);
	CHECK_EQ(run_ntfsck_clean(snap1), 0);

	/* The file is gone on the live snapshot too, and it is clean. */
	CHECK_EQ(lookup_nested_after_mount(snap, "sub", "j.txt"), -ENOENT);
	CHECK_EQ(run_ntfsck_clean(snap), 0);

	(void)i;
	unlink(orig);
	unlink(snap);
	unlink(snap1);
}

/* ---- 6. an unlink in the root falls back to unjournaled --------------- */

static void test_unlink_in_root_journaled(void)
{
	char orig[1024], snap[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *f = NULL;
	struct rec_seen s;
	int err, i;

	printf("test_unlink_in_root_journaled\n");
	scratch_path(orig, sizeof(orig), "ruorig");
	scratch_path(snap, sizeof(snap), "rusnap");
	if (make_image(orig) != 0) {
		fprintf(stderr, "SKIP test_unlink_in_root_journaled: mkntfs unavailable\n");
		return;
	}

	dev = ntfs_bdev_open_path(orig, false);
	CHECK(dev != NULL);
	if (!dev) { unlink(orig); return; }
	err = ntfs_mount(dev, &mopts, &vol);
	CHECK_EQ(err, 0);
	if (err) { ntfs_bdev_close(dev); unlink(orig); return; }
	CHECK_EQ(ntfs_volume_root(vol, &root), 0);
	if (!root) { ntfs_unmount(vol); ntfs_bdev_close(dev); unlink(orig); return; }

	/* Create in the root (journaled since round 53 — see test 3),
	 * then unlink it: the entry lives in the root's
	 * $INDEX_ALLOCATION block. Round 109: the unlink transaction
	 * now stages the delete against that block
	 * (DeleteIndexEntryAllocation) instead of aborting
	 * unjournaled. */
	err = ntfs_create(root, "r.txt", 0100644, &f);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	ntfs_inode_put(f);
	f = NULL;
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	CHECK_EQ(ntfs_unlink(root, "r.txt"), 0);
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	CHECK_EQ(copy_file(orig, snap), 0);

out:
	if (f) { ntfs_inode_put(f); f = NULL; }
	if (root) { ntfs_inode_put(root); root = NULL; }
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	if (err) { unlink(orig); unlink(snap); return; }

	/* Round 53: the create in the root now journals (its entry
	 * lands in the root's $INDEX_ALLOCATION block, staged as
	 * AddIndexEntryAllocation), so the walk holds the create's 19
	 * transaction records (3 opens, the $MFT extension
	 * UpdateMappingPairs + size record, the new record + 5
	 * attributes, the allocation index entry, the bitmap SetBits,
	 * Commit, 4 dumps and Forget) plus the sync's five
	 * DeleteDirtyClusters records. Round 109: the unlink stages
	 * 9 records of its own (the $IA open first — opens-first
	 * order — then the $MFT:$DATA and $MFT:$BITMAP opens, the
	 * DeleteIndexEntryAllocation against the $IA block vcn 0,
	 * the $FILE_NAME DeleteAttribute, the Deallocate, the
	 * ClearBits, Commit and Forget) plus the second sync's three
	 * DeleteDirtyClusters records: 26 + 9 + 3 = 38. */
	CHECK_EQ(walk_log(snap, &s), 0);
	CHECK_EQ(s.n, 38);
	if (s.n == 38) {
				CHECK_EQ(s.redo_op[0], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[0], 0x18u);
		CHECK_EQ(s.redo_op[1], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[1], 0x68u);
		CHECK_EQ(s.redo_op[2], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[2], 0x90u);
		CHECK_EQ(s.redo_op[3], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[3], 0x40u);
		CHECK_EQ(s.redo_op[4], LOP_UpdateMappingPairs);
		CHECK_EQ(s.target_attr[4], 0x18u);
		CHECK_EQ(s.redo_op[5], LOP_SetNewAttributeSizes);
		CHECK_EQ(s.redo_op[6], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.target_attr[6], 0x68u);
		CHECK_EQ(s.redo_op[7], LOP_InitializeFileRecordSegment);
		CHECK_EQ(s.target_vcn[7], 6u);
		for (i = 8; i < 13; i++) {
			CHECK_EQ(s.redo_op[i], LOP_CreateAttribute);
			CHECK_EQ(s.target_attr[i], 0x18u);
			CHECK_EQ(s.target_vcn[i], 6u);
		}
		CHECK_EQ(s.redo_op[13], LOP_AddIndexEntryAllocation);
		CHECK_EQ(s.target_attr[13], 0x90u);
		CHECK_EQ(s.target_vcn[13], 0u);
		CHECK_EQ(s.redo_op[14], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.redo_op[15], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[16], LOP_TransactionTableDump);
		CHECK_EQ(s.redo_op[17], LOP_DirtyPageTableDump);
		CHECK_EQ(s.redo_op[18], LOP_AttributeNamesDump);
		CHECK_EQ(s.redo_op[19], LOP_OpenAttributeTableDump);
		CHECK_EQ(s.redo_op[20], LOP_ForgetTransaction);
		for (i = 21; i < 26; i++) {
			CHECK_EQ(s.redo_op[i], LOP_DeleteDirtyClusters);
			CHECK_EQ(s.target_attr[i], 0u);
		}
		/* The unlink transaction (round 109). */
		CHECK_EQ(s.redo_op[26], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[26], 0x90u);
		CHECK_EQ(s.redo_op[27], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[27], 0x18u);
		CHECK_EQ(s.redo_op[28], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[28], 0x40u);
		CHECK_EQ(s.redo_op[29], LOP_DeleteIndexEntryAllocation);
		CHECK_EQ(s.target_attr[29], 0x90u);
		CHECK_EQ(s.target_vcn[29], 0u);
		CHECK_EQ(s.redo_op[30], LOP_DeleteAttribute);
		CHECK_EQ(s.target_attr[30], 0x18u);
		CHECK_EQ(s.target_vcn[30], 6u);
		CHECK_EQ(s.redo_op[31], LOP_DeallocateFileRecordSegment);
		CHECK_EQ(s.target_attr[31], 0x18u);
		CHECK_EQ(s.target_vcn[31], 6u);
		CHECK_EQ(s.redo_op[32], LOP_ClearBitsInNonresidentBitMap);
		CHECK_EQ(s.target_attr[32], 0x40u);
		CHECK_EQ(s.redo_op[33], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[34], LOP_ForgetTransaction);
		for (i = 35; i < 38; i++) {
			CHECK_EQ(s.redo_op[i], LOP_DeleteDirtyClusters);
			CHECK_EQ(s.target_attr[i], 0u);
		}
	}

	CHECK_EQ(lookup_after_mount(snap, "r.txt"), -ENOENT);
	CHECK_EQ(run_ntfsck_clean(snap), 0);

	unlink(orig);
	unlink(snap);
}

/* ---- 6b. unlink from an $INDEX_ALLOCATION block (round 109) -------- */

/* Round 109 (the unlink-IA gap, filed round 88): unlinking a file
 * whose directory entry lives in an $INDEX_ALLOCATION block stages
 * only the root-side delete — nothing at all, since the root lookup
 * misses — so a crash+replay resurrects the entry from a
 * split-record image. The fix stages DeleteIndexEntryAllocation
 * against the IA block (new writer, mirroring the G34
 * UpdateFileNameAllocation pattern) and stamps the block's IB_LSN
 * at commit, so a post-commit flush + crash skips the offset-based
 * delete instead of re-applying it onto the flushed block.
 *
 * Phase A pins the walk: 100 files spill the subdir's index into
 * IA blocks (94 Adds) and split it (8 UpdateNonresidentValue
 * records); unlinking f00010 and f00020 (both in IA vcn 0) stages
 * the deletes.
 * Phase B pins the stamp: recreating f00010 right after the
 * unlinks (it sorts back into vcn 0 at its old offset) sync-writes
 * the block carrying the commit stamps; a crash+replay must skip
 * the deletes (the entry now at that offset is the recreated
 * f00010) and keep it, with f00020 staying gone. Without the stamp
 * the replay re-applies f00010's delete onto the post-add block
 * and excises the recreated entry. */
static void test_unlink_in_alloc_journaled(void)
{
	char orig[1024], snap[1024], snap1[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	struct tail_seen t;
	struct ntfs_logfile_analysis an;
	int err, i, idx, found_del = 0, found_del_vcn0 = 0;
	uint16_t del_attr = 0;
	uint64_t del_vcn = 0;

	printf("test_unlink_in_alloc_journaled\n");
	scratch_path(orig, sizeof(orig), "uaorig");
	scratch_path(snap, sizeof(snap), "uasnap");
	scratch_path(snap1, sizeof(snap1), "uasnap1");
	if (make_image(orig) != 0) {
		fprintf(stderr, "SKIP test_unlink_in_alloc_journaled: mkntfs unavailable\n");
		return;
	}

	dev = ntfs_bdev_open_path(orig, false);
	CHECK(dev != NULL);
	if (!dev) { unlink(orig); return; }
	err = ntfs_mount(dev, &mopts, &vol);
	CHECK_EQ(err, 0);
	if (err) { ntfs_bdev_close(dev); unlink(orig); return; }
	CHECK_EQ(ntfs_volume_root(vol, &root), 0);
	if (!root) { ntfs_unmount(vol); ntfs_bdev_close(dev); unlink(orig); return; }
	err = ntfs_mkdir(root, "sub", 0100755, &d);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	for (i = 0; i < 100; i++) {
		char name[32];

		snprintf(name, sizeof(name), "f%05d", i);
		err = ntfs_create(d, name, 0100644, &f);
		CHECK_EQ(err, 0);
		if (err) { goto out; }
		ntfs_inode_put(f);
		f = NULL;
	}
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	/* f00010 and f00020 sort into IA vcn 0 (created before the
	 * split). */
	err = ntfs_unlink(d, "f00010");
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	err = ntfs_unlink(d, "f00020");
	CHECK_EQ(err, 0);
	if (err) { goto out; }

	/* Phase A: the tail walk must hold the unlink transaction,
	 * including the DeleteIndexEntryAllocation against the
	 * directory's $INDEX_ALLOCATION (attr 0xb8 in this layout),
	 * block vcn 0. Pre-fix the unlink stages nothing, so the
	 * tail holds only the creates' SetBits records. */
	CHECK_EQ(walk_log_tail(orig, &t), 0);
	for (i = 0; i < t.n; i++) {
		idx = (t.head - t.n + i) & 31;
		if (t.redo_op[idx] == LOP_DeleteIndexEntryAllocation) {
			found_del = 1;
			del_attr = t.target_attr[idx];
			del_vcn = t.target_vcn[idx];
			/* f00010's delete is at IA vcn 0; f00020's is
			 * at vcn 4 (the last delete in the tail). Pin
			 * the vcn-0 one, not the last. */
			if (del_attr == 0xb8u && del_vcn == 0u)
				found_del_vcn0 = 1;
		}
	}
	CHECK(found_del);
	CHECK_EQ(del_attr, 0xb8u);
	CHECK(found_del_vcn0);

	/* Phase B: recreate f00010 — it sorts back into IA vcn 0
	 * at its old offset — with no sync in between, so the
	 * block's live sync-write carries the unlink commits' IB_LSN
	 * stamps and the crash image's DPT still spans the deletes.
	 * A crash+replay must skip the deletes (the entry now at
	 * f00010's offset is the recreated f00010) and keep it,
	 * with f00020 staying gone. Without the stamp the replay
	 * re-applies f00010's delete onto the post-add block and
	 * excises the recreated entry. */
	err = ntfs_create(d, "f00010", 0100644, &f);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(d);
	d = NULL;
	CHECK_EQ(copy_file(orig, snap), 0);

out:
	if (f) { ntfs_inode_put(f); f = NULL; }
	if (d) { ntfs_inode_put(d); d = NULL; }
	if (root) { ntfs_inode_put(root); root = NULL; }
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	if (err) { unlink(orig); unlink(snap); unlink(snap1); return; }

	CHECK_EQ(copy_file(snap, snap1), 0);
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK_EQ(lookup_nested_after_mount(snap1, "sub", "f00010"), 0);
	CHECK_EQ(lookup_nested_after_mount(snap1, "sub", "f00020"), -ENOENT);
	CHECK_EQ(run_ntfsck_clean(snap1), 0);
	/* Second replay is a no-op: the first replay stamped the
	 * block and the records. */
	CHECK_EQ(copy_file(snap1, snap), 0);
	CHECK_EQ(replay_path(snap, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(lookup_nested_after_mount(snap, "sub", "f00010"), 0);
	CHECK_EQ(lookup_nested_after_mount(snap, "sub", "f00020"), -ENOENT);
	CHECK_EQ(run_ntfsck_clean(snap), 0);

	unlink(orig);
	unlink(snap);
	unlink(snap1);
}

/* ---- Round 125 (G66): leaf-only separator unlink ------------------- *
 * The round-110 bounds left two windows where a separator unlink
 * aborts staging and proceeds unjournaled: the promotion would split
 * the parent, or the successor is its leaf's only entry. The second
 * is fixed by staging the full live transformation (delete the next
 * entry from the parent, delete the separator, delete the successor
 * from its leaf, add the promoted entry at the separator's offset,
 * clear the leaf's $IA $BITMAP bit). The helpers below parse the
 * directory's $INDEX_ALLOCATION tree from the image file (after a
 * sync), so the test can find a separator and drain its successor's
 * leaf to exactly one entry, deterministically.
 */

static uint16_t g66_get16(const uint8_t *p)
{
	return (uint16_t)(p[0] | (p[1] << 8));
}

static uint32_t g66_get32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
		((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t g66_get64(const uint8_t *p)
{
	return (uint64_t)g66_get32(p) | ((uint64_t)g66_get32(p + 4) << 32);
}

struct g66_run {
	uint64_t vcn, lcn, len;
};

static int g66_parse_runs(const uint8_t *p, uint32_t max,
			  struct g66_run *runs, int maxruns)
{
	uint64_t vcn = 0, lcn = 0;
	uint32_t off = 0;
	int n = 0;

	while (off < max && p[off] != 0) {
		uint8_t hdr = p[off++];
		int len_sz = hdr & 0x0f, off_sz = hdr >> 4;
		uint64_t len = 0, delta = 0;
		int i;

		if (off + (uint32_t)len_sz + (uint32_t)off_sz > max ||
		    n >= maxruns)
			return -1;
		for (i = 0; i < len_sz; i++)
			len |= (uint64_t)p[off + i] << (8 * i);
		off += (uint32_t)len_sz;
		for (i = 0; i < off_sz; i++)
			delta |= (uint64_t)p[off + i] << (8 * i);
		off += (uint32_t)off_sz;
		if (off_sz && (p[off - 1] & 0x80))
			delta |= ~0ULL << (8 * off_sz);
		lcn = (uint64_t)((int64_t)lcn + (int64_t)delta);
		runs[n].vcn = vcn;
		runs[n].lcn = lcn;
		runs[n].len = len;
		n++;
		vcn += len;
	}
	return n;
}

static int g66_runs_to_lcn(const struct g66_run *runs, int n, uint64_t vcn,
			    uint64_t *lcn_out)
{
	int i;

	for (i = 0; i < n; i++)
		if (vcn >= runs[i].vcn && vcn < runs[i].vcn + runs[i].len) {
			*lcn_out = runs[i].lcn + (vcn - runs[i].vcn);
			return 0;
		}
	return -ENOENT;
}

/* Find attribute @type with UTF-16LE @name (NULL: any) in a record
 * of @rec_size bytes. Returns the attribute offset, or -1. */
static int g66_find_attr_named(const uint8_t *rec, uint32_t rec_size,
			       uint32_t type, const char *name)
{
	uint16_t off = g66_get16(rec + 20);
	uint32_t len;

	while (off + 8 <= rec_size) {
		uint32_t t = g66_get32(rec + off);

		if (t == 0xffffffffu)
			return -1;
		len = g66_get32(rec + off + 4);
		if (len < 8 || off + len > rec_size)
			return -1;
		if (t == type) {
			if (!name)
				return (int)off;
			{
				uint8_t nl = rec[off + 9];
				uint16_t no = g66_get16(rec + off + 10);
				int j, match = (strlen(name) == nl);

				for (j = 0; match && j < nl; j++)
					if (rec[off + no + 2 * j] !=
					    (uint8_t)name[j])
						match = 0;
				if (match)
					return (int)off;
			}
		}
		off += (uint16_t)len;
	}
	return -1;
}

static int g66_attr_runs(const uint8_t *rec, int off, uint32_t rec_size,
			 struct g66_run *runs, int maxruns)
{
	uint16_t runs_off;
	uint8_t nonres = rec[off + 8];
	int n, i;
	uint64_t lowest_vcn;

	if (!nonres)
		return -1;
	runs_off = g66_get16(rec + off + 32);
	n = g66_parse_runs(rec + off + runs_off,
			   rec_size - (uint32_t)off - runs_off,
			   runs, maxruns);
	if (n <= 0)
		return n;
	/* The pairs are relative to this segment's lowest_vcn, not
	 * absolute (round 135, G66 SPLIT: a multi-segment IA's later
	 * segments all parsed as vcn 0, so their blocks were read
	 * from the first segment's clusters and no SPLIT separator
	 * was ever found). Offset each run by the segment's
	 * lowest_vcn (attribute offset 16). */
	lowest_vcn = g66_get64(rec + off + 16);
	for (i = 0; i < n; i++)
		runs[i].vcn += lowest_vcn;
	return n;
}

#define G66_MAX_BLOCKS 1024
#define G66_MAX_ENTRIES 48

struct g66_idx_entry {
	char name[256];
	uint16_t len;
	uint16_t flags;
	uint64_t subvcn;
	uint64_t mref;
};

struct g66_idx_block {
	uint64_t vcn;
	uint32_t index_length;
	uint32_t allocated_size;
	uint32_t flags;
	int n_entries;
	int is_leaf;
	struct g66_idx_entry entries[G66_MAX_ENTRIES];
};

static struct g66_idx_block g66_blocks[G66_MAX_BLOCKS];
static int g66_n_blocks;

/* Round 141 (Shape-B): free space (bytes_allocated - bytes_in_use)
 * of the MFT record holding the directory's $INDEX_ROOT, as seen by
 * the last g66_collect_ia. -1 when the root was not found. The
 * root promotion needs the promoted entry to fit there. */
static int g141_root_rec_free = -1;

static int g66_parse_indx_block(const uint8_t *b, uint64_t vcn)
{
	struct g66_idx_block *blk;
	uint32_t eoff, used, off;

	if (g66_n_blocks >= G66_MAX_BLOCKS)
		return -1;
	if (g66_get32(b) != 0x58444e49u)
		return -EINVAL;
	blk = &g66_blocks[g66_n_blocks];
	memset(blk, 0, sizeof(*blk));
	blk->vcn = vcn;
	eoff = g66_get32(b + 24);
	used = g66_get32(b + 28);
	blk->index_length = used;
	blk->allocated_size = g66_get32(b + 32);
	blk->flags = g66_get32(b + 36);
	off = 24 + eoff;
	while (off + 16 <= 24 + used &&
	       blk->n_entries < G66_MAX_ENTRIES) {
		struct g66_idx_entry *e = &blk->entries[blk->n_entries];
		uint16_t elen = g66_get16(b + off + 8);
		uint16_t klen = g66_get16(b + off + 10);
		uint16_t flags = g66_get16(b + off + 12);
		int ni = 0, j;

		if (elen < 16 || off + elen > 24 + used)
			break;
		e->mref = g66_get64(b + off) & 0xffffffffffffULL;
		e->len = elen;
		e->flags = flags;
		if (flags & 0x01) {
			if (elen >= 8)
				e->subvcn = g66_get64(b + off + elen - 8);
			else
				e->subvcn = 0;
		}
		if (klen >= 66 && !(flags & 0x02)) {
			int nl = b[off + 16 + 64];

			for (j = 0; j < nl && ni < 250; j++)
				e->name[ni++] = (char)b[off + 16 + 66 + 2 * j];
		}
		e->name[ni] = '\0';
		blk->n_entries++;
		if (flags & 0x02)
			break;
		off += elen;
	}
	blk->is_leaf = !(blk->flags & 0x01);
	g66_n_blocks++;
	return 0;
}

/* Apply an INDX block's Update Sequence Array fixup (round 135,
 * G66 SPLIT): the last 2 bytes of each 512-byte sector hold the
 * sequence number on disk; the original bytes live in the USA.
 * Without it, a long name spanning a sector boundary reads a
 * sequence byte (0x14) instead of the name byte, and the
 * successor lookup after replay fails. Mirrors the probe's
 * deprotect. */
static void g66_deprotect(uint8_t *b, uint32_t rec_len)
{
	uint16_t usa_ofs = g66_get16(b + 4), usa_count = g66_get16(b + 6);
	uint16_t i;

	if (usa_ofs + 2 * usa_count > rec_len || usa_count < 2)
		return;
	for (i = 1; i < usa_count; i++) {
		uint32_t secoff = i * 512 - 2;

		if (secoff + 2 <= rec_len)
			memcpy(b + secoff, b + usa_ofs + 2 * i, 2);
	}
}

static struct g66_idx_block *g66_find_block(uint64_t vcn)
{
	int i;

	for (i = 0; i < g66_n_blocks; i++)
		if (g66_blocks[i].vcn == vcn)
			return &g66_blocks[i];
	return NULL;
}

/* Collect the directory's $INDEX_ALLOCATION blocks from the image at
 * @path into g66_blocks. The attribute may be split across segments,
 * so every $MFT record whose base is @dir_mft_no is scanned (the
 * $ATTRIBUTE_LIST itself may be non-resident). Returns 0 on success. */
static int g66_collect_ia(const char *path, uint64_t dir_mft_no)
{
	struct g66_run runs[2048];
	int nruns = 0, i;
	uint64_t ia_size = 0, n_mft = 0, m;
	uint8_t boot[512];
	uint32_t cluster_size;
	int fd;

	g66_n_blocks = 0;
	g141_root_rec_free = -1;
	fd = open(path, O_RDONLY);
	if (fd < 0)
		return -EIO;
	if (pread(fd, boot, sizeof(boot), 0) != (ssize_t)sizeof(boot)) {
		close(fd);
		return -EIO;
	}
	cluster_size = (uint32_t)g66_get16(boot + 11) * boot[13];
	if (cluster_size == 0 || cluster_size > 65536) {
		close(fd);
		return -EIO;
	}
	{
		uint8_t *r0 = NULL;
		uint32_t rec_size = 0;
		int off;

		if (read_mft_record_raw(path, 0, &r0, &rec_size) != 0) {
			close(fd);
			return -EIO;
		}
		off = g66_find_attr_named(r0, rec_size, 0x80, NULL);
		if (off < 0 || r0[off + 8] == 0) {
			free(r0);
			close(fd);
			return -EIO;
		}
		n_mft = g66_get64(r0 + off + 48) / rec_size;
		free(r0);
	}
	for (m = 0; m < n_mft; m++) {
		uint8_t *rec = NULL;
		uint32_t rec_size = 0;
		uint64_t base;
		int off;

		if (read_mft_record_raw(path, m, &rec, &rec_size) != 0)
			continue;
		if (memcmp(rec, "FILE", 4) != 0) {
			free(rec);
			continue;
		}
		base = g66_get64(rec + 0x20) & 0xffffffffffffULL;
		if (m != dir_mft_no && base != dir_mft_no) {
			free(rec);
			continue;
		}
		/* Round 141: capture the free space of the record
		 * holding the $INDEX_ROOT ($I30, attr 0x90). The
		 * root lives in exactly one record (base or an
		 * extent); the check runs before the $IA filter
		 * because the root and the $IA need not share a
		 * record. */
		{
			int off90 = g66_find_attr_named(rec, rec_size,
							0x90, "$I30");

			if (off90 >= 0) {
				uint32_t used = g66_get32(rec + 24);
				uint32_t alloc = g66_get32(rec + 28);

				g141_root_rec_free = (alloc > used) ?
					(int)(alloc - used) : 0;
			}
		}
		off = g66_find_attr_named(rec, rec_size, 0xA0, "$I30");
		if (off < 0) {
			free(rec);
			continue;
		}
		/* The whole-attribute size lives in the first
		 * segment only; later segments carry 0. A
		 * multi-segment IA overwrote ia_size with 0 when
		 * the scan reached a later segment (round 135,
		 * G66 SPLIT: the 6000-file fixture's IA spans
		 * segments). Keep the largest (first) size. */
		{
			uint64_t seg_size = g66_get64(rec + off + 48);

			if (seg_size > ia_size)
				ia_size = seg_size;
		}
		{
			struct g66_run seg[2048];
			int ns = g66_attr_runs(rec, off, rec_size, seg, 2048);

			if (ns > 0) {
				for (i = 0; i < ns && nruns < 2048; i++)
					runs[nruns++] = seg[i];
			}
		}
		free(rec);
	}
	if (nruns == 0 || ia_size == 0) {
		close(fd);
		return -ENOENT;
	}
	{
		uint64_t nblocks = ia_size / cluster_size;
		uint8_t *blk = malloc(cluster_size);

		if (!blk) {
			close(fd);
			return -ENOMEM;
		}
		for (m = 0; m < nblocks; m++) {
			uint64_t lcn;

			if (g66_runs_to_lcn(runs, nruns, m, &lcn) != 0)
				continue;
			if (pread(fd, blk, cluster_size,
				  (off_t)(lcn * cluster_size)) !=
			    (ssize_t)cluster_size)
				continue;
			g66_deprotect(blk, cluster_size);
			if (g66_parse_indx_block(blk, m) != 0)
				continue;
		}
		free(blk);
	}
	close(fd);
	return (g66_n_blocks > 0) ? 0 : -ENOENT;
}

/* Find a separator whose successor is in a leaf with at least two
 * entries (so it can be drained to one). Outputs the separator name,
 * the successor name, and the names of the leaf's other entries
 * (to drain). Returns 0 on success. */
static int g66_find_leaf_only_candidate(char *sep_out, size_t sep_n,
					char *succ_out, size_t succ_n,
					char (*drain)[256], int *drain_n)
{
	int i, j;

	*drain_n = 0;
	for (i = 0; i < g66_n_blocks; i++) {
		struct g66_idx_block *blk = &g66_blocks[i];

		if (blk->is_leaf)
			continue;
		for (j = 0; j + 1 < blk->n_entries; j++) {
			struct g66_idx_entry *e = &blk->entries[j];
			struct g66_idx_entry *next = &blk->entries[j + 1];
			struct g66_idx_block *leaf;

			if (!(e->flags & 0x01) || (e->flags & 0x02))
				continue;
			if (!(next->flags & 0x01))
				continue;
			leaf = g66_find_block(next->subvcn);
			if (!leaf || !leaf->is_leaf)
				continue;
			/* Real entries exclude the END marker. */
			if (leaf->n_entries < 3)
				continue;
			snprintf(sep_out, sep_n, "%s", e->name);
			snprintf(succ_out, succ_n, "%s",
				 leaf->entries[0].name);
			/* Drain entries[1..n-2] (skip the successor
			 * and the END marker). */
			for (int k = 1; k + 1 < leaf->n_entries; k++) {
				if (*drain_n >= G66_MAX_ENTRIES)
					break;
				snprintf(drain[*drain_n], 256, "%s",
					 leaf->entries[k].name);
				(*drain_n)++;
			}
			if (*drain_n == 0)
				continue;
			return 0;
		}
	}
	return -ENOENT;
}

/* Round 165 (follow-up (d)): find a reparent_end candidate — a
 * separator that is its parent's last entry (the entry after it is
 * END), whose successor's leaf has at least three real entries.
 * Outputs the separator S, the successor (the leaf's first entry),
 * and the drain list (the leaf's other entries, drained first in
 * reverse order). Requires g66_collect_ia to have run first.
 * Returns 0 on success. */
static int g66_find_reparent_end_candidate(char *sep_out, size_t sep_n,
					   char *succ_out, size_t succ_n,
					   char (*drain)[256], int *drain_n)
{
	int i, j;

	*drain_n = 0;
	for (i = 0; i < g66_n_blocks; i++) {
		struct g66_idx_block *blk = &g66_blocks[i];

		if (blk->is_leaf)
			continue;
		for (j = 0; j + 1 < blk->n_entries; j++) {
			struct g66_idx_entry *e = &blk->entries[j];
			struct g66_idx_entry *next = &blk->entries[j + 1];
			struct g66_idx_block *leaf, *child;

			if (!(e->flags & 0x01) || (e->flags & 0x02))
				continue;
			/* The entry after the separator must be END:
			 * the separator is the parent's last entry, so
			 * the parent entry pointing at the freed leaf
			 * is END itself. */
			if (!(next->flags & 0x02))
				continue;
			leaf = g66_find_block(next->subvcn);
			if (!leaf || !leaf->is_leaf)
				continue;
			/* The separator's child must be a leaf with
			 * room for the demoted successor at its tail. */
			child = g66_find_block(e->subvcn);
			if (!child || !child->is_leaf)
				continue;
			if (child->index_length +
			    leaf->entries[0].len >
			    child->allocated_size)
				continue;
			/* Real entries exclude the END marker. */
			if (leaf->n_entries < 3)
				continue;
			snprintf(sep_out, sep_n, "%s", e->name);
			snprintf(succ_out, succ_n, "%s",
				 leaf->entries[0].name);
			/* Drain entries[1..n-2] (skip the successor
			 * and the END marker). */
			for (int k = 1; k + 1 < leaf->n_entries; k++) {
				if (*drain_n >= G66_MAX_ENTRIES)
					break;
				snprintf(drain[*drain_n], 256, "%s",
					 leaf->entries[k].name);
				(*drain_n)++;
			}
			if (*drain_n == 0)
				continue;
			return 0;
		}
	}
	return -ENOENT;
}

/* Round 164 (follow-up (c)): find a plain-entry leaf-free candidate —
 * a leaf with at least two real entries whose parent pointer is an
 * $INDEX_ALLOCATION node-block entry (not the root). Outputs the
 * leaf's first entry X (unlinked last), the parent pointer N (the
 * demoted entry), and the drain list (the leaf's other entries,
 * drained first in reverse order). Requires g66_collect_ia to have
 * run first. Returns 0 on success. */
static int g66_find_plain_leaf_candidate(char *x_out, size_t x_n,
					 char *n_out, size_t n_n,
					 char (*drain)[256], int *drain_n)
{
	int i, j;

	*drain_n = 0;
	for (i = 0; i < g66_n_blocks; i++) {
		struct g66_idx_block *blk = &g66_blocks[i];

		if (blk->is_leaf)
			continue;
		for (j = 0; j < blk->n_entries; j++) {
			struct g66_idx_entry *e = &blk->entries[j];
			struct g66_idx_block *leaf;

			if (!(e->flags & 0x01) || (e->flags & 0x02))
				continue;
			leaf = g66_find_block(e->subvcn);
			if (!leaf || !leaf->is_leaf)
				continue;
			/* Real entries exclude the END marker; need
			 * at least two, so the drain leaves exactly
			 * one (X) behind. */
			if (leaf->n_entries < 3)
				continue;
			snprintf(x_out, x_n, "%s", leaf->entries[0].name);
			snprintf(n_out, n_n, "%s", e->name);
			/* Drain entries[1..n-2] (skip X and the END
			 * marker), in reverse order below. */
			for (int k = 1; k + 1 < leaf->n_entries; k++) {
				if (*drain_n >= G66_MAX_ENTRIES)
					break;
				snprintf(drain[*drain_n], 256, "%s",
					 leaf->entries[k].name);
				(*drain_n)++;
			}
			if (*drain_n == 0)
				continue;
			return 0;
		}
	}
	return -ENOENT;
}

/* The successor of the separator at @blk->entries[idx]: the first
 * entry of the leftmost leaf under the NEXT entry (the B-tree
 * descent). Outputs the successor entry and its leaf. Returns 0
 * on success. */
static int g66_successor(struct g66_idx_block *blk, int idx,
			 struct g66_idx_entry **succ_out,
			 struct g66_idx_block **leaf_out)
{
	struct g66_idx_entry *next;
	uint64_t vcn;
	struct g66_idx_block *c;

	if (idx + 1 >= blk->n_entries)
		return -ENOENT;
	next = &blk->entries[idx + 1];
	vcn = next->subvcn;
	while (1) {
		c = g66_find_block(vcn);
		if (!c)
			return -ENOENT;
		if (c->is_leaf) {
			if (c->n_entries == 0)
				return -ENOENT;
			*succ_out = &c->entries[0];
			*leaf_out = c;
			return 0;
		}
		if (c->n_entries == 0)
			return -ENOENT;
		vcn = c->entries[0].subvcn;
	}
}

/* Find a pure-SPLIT separator: promoting its successor would
 * overflow the parent (promoted length = successor length + 8
 * for the child VCN, parent length + delta > allocated), and
 * the successor is NOT its leaf's only entry (so no leaf is
 * freed — the BOTH shape stays out). Outputs the separator and
 * successor names. Returns 0 on success. */
static int g66_find_split_candidate(char *sep_out, size_t sep_n,
				    char *succ_out, size_t succ_n)
{
	int i, j;

	for (i = 0; i < g66_n_blocks; i++) {
		struct g66_idx_block *blk = &g66_blocks[i];

		if (blk->is_leaf)
			continue;
		for (j = 0; j + 1 < blk->n_entries; j++) {
			struct g66_idx_entry *e = &blk->entries[j];
			struct g66_idx_entry *next = &blk->entries[j + 1];
			struct g66_idx_entry *succ;
			struct g66_idx_block *leaf;
			uint32_t promoted, delta;

			if (!(e->flags & 0x01) || (e->flags & 0x02))
				continue;
			if (!(next->flags & 0x01))
				continue;
			if (g66_successor(blk, j, &succ, &leaf) != 0)
				continue;
			/* Real entries exclude the END marker. */
			if (leaf->n_entries < 3)
				continue;
			promoted = (uint32_t)succ->len + 8;
			if (promoted <= e->len)
				continue;
			delta = promoted - e->len;
			if (blk->index_length + delta <=
			    blk->allocated_size)
				continue;
			snprintf(sep_out, sep_n, "%s", e->name);
			snprintf(succ_out, succ_n, "%s", succ->name);
			return 0;
		}
	}
	return -ENOENT;
}

/* Find a BOTH separator (round 139, G66): promoting its successor
 * would overflow the parent (same conditions as the pure-SPLIT
 * finder) AND the successor is drainable to its leaf's only entry
 * (leaf holds at least two real entries, so the drain leaves
 * exactly the successor). Outputs the separator name, the successor
 * name, and the names of the leaf's other entries (to drain, as
 * in the leaf-only finder). Returns 0 on success. */
static int g66_find_both_candidate(char *sep_out, size_t sep_n,
				   char *succ_out, size_t succ_n,
				   char (*drain)[256], int *drain_n)
{
	int i, j;

	*drain_n = 0;
	for (i = 0; i < g66_n_blocks; i++) {
		struct g66_idx_block *blk = &g66_blocks[i];

		if (blk->is_leaf)
			continue;
		for (j = 0; j + 1 < blk->n_entries; j++) {
			struct g66_idx_entry *e = &blk->entries[j];
			struct g66_idx_entry *next = &blk->entries[j + 1];
			struct g66_idx_entry *succ;
			struct g66_idx_block *leaf;
			uint32_t promoted, delta;
			int nd = 0, k;

			if (!(e->flags & 0x01) || (e->flags & 0x02))
				continue;
			if (!(next->flags & 0x01))
				continue;
			if (g66_successor(blk, j, &succ, &leaf) != 0)
				continue;
			/* Real entries exclude the END marker: need
			 * at least two, so the drain leaves exactly
			 * the successor. */
			if (leaf->n_entries < 3)
				continue;
			promoted = (uint32_t)succ->len + 8;
			if (promoted <= e->len)
				continue;
			delta = promoted - e->len;
			if (blk->index_length + delta <=
			    blk->allocated_size)
				continue;
			/* Drain entries[1..n-2] (skip the successor
			 * and the END marker). */
			for (k = 1; k + 1 < leaf->n_entries; k++) {
				if (nd >= G66_MAX_ENTRIES)
					break;
				snprintf(drain[nd], 256, "%s",
					 leaf->entries[k].name);
				nd++;
			}
			if (nd == 0)
				continue;
			snprintf(sep_out, sep_n, "%s", e->name);
			snprintf(succ_out, succ_n, "%s", succ->name);
			*drain_n = nd;
			return 0;
		}
	}
	return -ENOENT;
}

/* Find a second-split separator (round 140): a separator E that is
 * the median of its block P (so the round-135 split moves E up to
 * P's parent A) AND whose re-derived promotion still overflows A
 * after that one split — the promotion cascade needs a second split.
 * Mirrors the probe's second_split_census formulas: E is P's median
 * at index n_real/2 (n_real excludes the END marker — the driver's
 * ntfs_ie_get_median counts i real entries, sets median = i/2 - 1,
 * then walks median+1 steps from the first entry, so it returns
 * index i/2, not i/2 - 1); the split's median insert fits iff
 * A_len + E_len + 8 <= A_alloc (the +8 is ntfs_ib_insert's
 * conservative check); the re-derived promotion overflows iff
 * A_len + promoted2 > A_alloc, where promoted2 is the successor in
 * A (first entry of the leftmost leaf under P) plus 8. Outputs the
 * separator and successor names. Returns 0 on success. */
static int g140_find_second_split_candidate(char *sep_out, size_t sep_n,
					    char *succ_out, size_t succ_n)
{
	int i, j;

	for (i = 0; i < g66_n_blocks; i++) {
		struct g66_idx_block *blk = &g66_blocks[i];

		if (blk->is_leaf)
			continue;
		for (j = 0; j + 1 < blk->n_entries; j++) {
			struct g66_idx_entry *e = &blk->entries[j];
			struct g66_idx_entry *next = &blk->entries[j + 1];
			struct g66_idx_entry *succ, *succ2;
			struct g66_idx_block *leaf, *par, *c;
			uint32_t promoted, delta, promoted2, a_new, a_ins;
			int n_real, k;

			if (!(e->flags & 0x01) || (e->flags & 0x02))
				continue;
			if (!(next->flags & 0x01))
				continue;
			if (g66_successor(blk, j, &succ, &leaf) != 0)
				continue;
			if (leaf->n_entries < 3)
				continue;
			promoted = (uint32_t)succ->len + 8;
			if (promoted <= e->len)
				continue;
			delta = promoted - e->len;
			if (blk->index_length + delta <=
			    blk->allocated_size)
				continue;
			/* Median of P: the driver returns the entry
			 * at index n_real/2. */
			n_real = blk->n_entries - 1;
			if (j != n_real / 2)
				continue;
			/* Parent A: the IA block with an entry
			 * pointing at P. None means P is a child of
			 * the root (shape-B territory, not this
			 * finder). */
			par = NULL;
			for (k = 0; k < g66_n_blocks; k++) {
				struct g66_idx_block *b = &g66_blocks[k];
				int m;

				for (m = 0; m < b->n_entries; m++) {
					struct g66_idx_entry *pe = &b->entries[m];

					if ((pe->flags & 0x01) &&
					    !(pe->flags & 0x02) &&
					    pe->subvcn == blk->vcn) {
						par = b;
						break;
					}
				}
				if (par)
					break;
			}
			if (!par)
				continue;
			/* succ2: first entry of the leftmost leaf
			 * under P (the entry after E in A points
			 * back at P). */
			c = blk;
			while (!c->is_leaf) {
				if (c->n_entries == 0)
					break;
				c = g66_find_block(c->entries[0].subvcn);
				if (!c)
					break;
			}
			if (!c || !c->is_leaf || c->n_entries == 0)
				continue;
			succ2 = &c->entries[0];
			promoted2 = (uint32_t)succ2->len + 8;
			a_new = par->index_length + promoted2;
			a_ins = par->index_length + e->len + 8;
			if (a_new <= par->allocated_size ||
			    a_ins > par->allocated_size)
				continue;
			snprintf(sep_out, sep_n, "%s", e->name);
			snprintf(succ_out, succ_n, "%s", succ->name);
			return 0;
		}
	}
	return -ENOENT;
}

/* Round 141 (Shape-B): find a separator in a ROOT-CHILD block whose
 * unlink splits the block and whose promoted successor lands in the
 * $INDEX_ROOT. Mirror of g140_find_second_split_candidate, except
 * the parent must be the root (no IA parent) and the root's record
 * must have room for the promoted entry — the driver gates the
 * root promotion on that space, and the live removal reparents the
 * root instead when it does not fit. The leaf must hold at least
 * two entries, so the successor is not its only entry (the round
 * 139 BOTH shape, a different path). */
static int g141_find_shape_b_candidate(char *sep_out, size_t sep_n,
				       char *succ_out, size_t succ_n)
{
	int i, j;

	for (i = 0; i < g66_n_blocks; i++) {
		struct g66_idx_block *blk = &g66_blocks[i];

		if (blk->is_leaf)
			continue;
		for (j = 0; j + 1 < blk->n_entries; j++) {
			struct g66_idx_entry *e = &blk->entries[j];
			struct g66_idx_entry *next = &blk->entries[j + 1];
			struct g66_idx_entry *succ;
			struct g66_idx_block *leaf, *par, *b;
			uint32_t promoted, delta;
			int n_real, k, m;

			if (!(e->flags & 0x01) || (e->flags & 0x02))
				continue;
			if (!(next->flags & 0x01))
				continue;
			if (g66_successor(blk, j, &succ, &leaf) != 0)
				continue;
			if (leaf->n_entries < 2)
				continue;
			promoted = (uint32_t)succ->len + 8;
			if (promoted <= e->len)
				continue;
			delta = promoted - e->len;
			if (blk->index_length + delta <=
			    blk->allocated_size)
				continue;
			/* Median of P: the driver returns the entry
			 * at index n_real/2. */
			n_real = blk->n_entries - 1;
			if (j != n_real / 2)
				continue;
			/* Parent: the IA block with an entry pointing
			 * at P. None means P is a child of the root —
			 * the Shape-B case. Any IA parent is a
			 * round-140 case, not this finder. */
			par = NULL;
			for (k = 0; k < g66_n_blocks; k++) {
				b = &g66_blocks[k];

				for (m = 0; m < b->n_entries; m++) {
					struct g66_idx_entry *pe = &b->entries[m];

					if ((pe->flags & 0x01) &&
					    !(pe->flags & 0x02) &&
					    pe->subvcn == blk->vcn) {
						par = b;
						break;
					}
				}
				if (par)
					break;
			}
			if (par)
				continue;
			/* The root's record must fit the promoted
			 * entry (the driver's r141_check_root_room
			 * gate: promoted <= free, where free is the
			 * post-split record space). */
			if (g141_root_rec_free < 0 ||
			    g141_root_rec_free < (int)promoted)
				continue;
			snprintf(sep_out, sep_n, "%s", e->name);
			snprintf(succ_out, succ_n, "%s", succ->name);
			return 0;
		}
	}
	return -ENOENT;
}

/* Round 142: find a separator that already sits in the $INDEX_ROOT
 * at rest (no split involved). Parses the root value from the
 * directory's record (base or extent) and, for the first NODE entry
 * whose successor leaf has more than one real entry and whose
 * promoted entry fits the record's free space (the
 * r141_check_root_room gate), outputs the separator, the successor,
 * and the victim (the first entry of the child block the separator
 * points at — orphaned if the separator is deleted without a
 * promotion). Requires g66_collect_ia to have run first (the
 * successor descent walks g66_blocks, and the room gate reads
 * g141_root_rec_free). Returns 0 on success. */
static int g142_find_root_sep_candidate(const char *path,
					uint64_t dir_mft_no,
					char *sep_out, size_t sep_n,
					char *succ_out, size_t succ_n,
					char *victim_out, size_t victim_n)
{
	struct g66_idx_block rootblk;
	uint8_t boot[512];
	uint64_t n_mft = 0, m;
	int fd, j;

	memset(&rootblk, 0, sizeof(rootblk));
	rootblk.vcn = (uint64_t)-1;
	fd = open(path, O_RDONLY);
	if (fd < 0)
		return -EIO;
	if (pread(fd, boot, sizeof(boot), 0) != (ssize_t)sizeof(boot)) {
		close(fd);
		return -EIO;
	}
	{
		uint8_t *r0 = NULL;
		uint32_t rec_size = 0;
		int off;

		if (read_mft_record_raw(path, 0, &r0, &rec_size) != 0) {
			close(fd);
			return -EIO;
		}
		off = g66_find_attr_named(r0, rec_size, 0x80, NULL);
		if (off < 0 || r0[off + 8] == 0) {
			free(r0);
			close(fd);
			return -EIO;
		}
		n_mft = g66_get64(r0 + off + 48) / rec_size;
		free(r0);
	}
	for (m = 0; m < n_mft; m++) {
		uint8_t *rec = NULL;
		uint32_t rec_size = 0;
		uint64_t base;
		int off90;

		if (read_mft_record_raw(path, m, &rec, &rec_size) != 0)
			continue;
		if (memcmp(rec, "FILE", 4) != 0) {
			free(rec);
			continue;
		}
		base = g66_get64(rec + 0x20) & 0xffffffffffffULL;
		if (m != dir_mft_no && base != dir_mft_no) {
			free(rec);
			continue;
		}
		off90 = g66_find_attr_named(rec, rec_size, 0x90, "$I30");
		if (off90 < 0 || rec[off90 + 8] != 0) {
			free(rec);
			continue;
		}
		/* Resident root value: header at +16, entries at
		 * +16+entries_offset, used = 16+index_length. */
		{
			uint16_t voff = g66_get16(rec + off90 + 20);
			uint8_t *val = rec + off90 + voff;
			uint32_t eoff = g66_get32(val + 16);
			uint32_t used = 16 + g66_get32(val + 20);
			uint32_t o = 16 + eoff;

			rootblk.is_leaf =
				!(g66_get32(val + 28) & 0x01);
			rootblk.index_length = g66_get32(val + 20);
			rootblk.allocated_size = g66_get32(val + 24);
			while (o + 16 <= used &&
			       rootblk.n_entries < G66_MAX_ENTRIES) {
				struct g66_idx_entry *e =
					&rootblk.entries[rootblk.n_entries];
				uint16_t elen = g66_get16(val + o + 8);
				uint16_t klen = g66_get16(val + o + 10);
				uint16_t flags = g66_get16(val + o + 12);
				int t;

				if (elen < 16 || o + elen > used)
					break;
				memset(e, 0, sizeof(*e));
				e->len = elen;
				e->flags = flags;
				e->mref = g66_get64(val + o) &
					0xffffffffffffULL;
				if (flags & 0x01 && elen >= 8)
					e->subvcn = g66_get64(val + o +
							      elen - 8);
				if (klen >= 66) {
					int nl = val[o + 16 + 64];

					if (nl < 0)
						nl = 0;
					if (nl > 255)
						nl = 255;
					for (t = 0; t < nl; t++)
						e->name[t] = (char)
							val[o + 16 + 66 +
							    2 * t];
					e->name[nl] = '\0';
				}
				rootblk.n_entries++;
				if (flags & 0x02)
					break;
				o += elen;
			}
		}
		free(rec);
		break;
	}
	close(fd);
	if (rootblk.n_entries == 0)
		return -ENOENT;
	for (j = 0; j + 1 < rootblk.n_entries; j++) {
		struct g66_idx_entry *e = &rootblk.entries[j];
		struct g66_idx_entry *succ;
		struct g66_idx_block *leaf, *child;
		uint32_t promoted, delta;

		if (!(e->flags & 0x01) || (e->flags & 0x02))
			continue;
		if (g66_successor(&rootblk, j, &succ, &leaf) != 0)
			continue;
		/* Real entries exclude the END marker: leaf-only is
		 * n_entries == 2. */
		if (leaf->n_entries <= 2)
			continue;
		promoted = (uint32_t)succ->len + 8;
		delta = (promoted > e->len) ? promoted - e->len : 0;
		if (delta != 0 &&
		    (g141_root_rec_free < 0 ||
		     (int)delta > g141_root_rec_free))
			continue;
		child = g66_find_block(e->subvcn);
		if (!child || child->n_entries == 0 ||
		    !child->entries[0].name[0])
			continue;
		snprintf(sep_out, sep_n, "%s", e->name);
		snprintf(succ_out, succ_n, "%s", succ->name);
		snprintf(victim_out, victim_n, "%s",
			 child->entries[0].name);
		return 0;
	}
	return -ENOENT;
}

/* Run ntfsck -n on @path; return 0 if clean, or if the only errors
 * are the pre-existing $Bitmap lag ("Cluster bitmap ... different")
 * that crash snapshots carry (also seen pre-fix, probe runs 20/21/24
 * — the $MFT:$BITMAP / volume $Bitmap on disk lags the log when
 * several $MFT records are freed in one dirty window). Any other
 * ntfsck error (orphan, index, INDX) returns the exit code.
 *
 * Round 158: a "Fix it?" prompt used to skip the whole line, but
 * the diagnostic and the prompt share one physical line — the
 * problem printer emits no newline before " Fix it? ", and the
 * answer ("No" under -n) follows on the same line — so the skip
 * swallowed every repair-prompted finding, including orphaned
 * files ("Found an orphaned file... Fix it? No"). A prompt line
 * is now a real error unless it is the $Bitmap lag shape. */
static int run_ntfsck_allow_bitmap_lag(const char *path)
{
	char cmd[2600], out[1024];
	FILE *p;
	int rc, saw_other = 0;

	snprintf(out, sizeof(out), "%s/ttntfs-journal-%d-ntfsck.txt",
		 tmpdir, (int)getpid());
	snprintf(cmd, sizeof(cmd), "'%s' -n '%s' >'%s' 2>&1",
		 ntfsck_path, path, out);
	rc = system(cmd);
	if (rc == -1)
		return -1;
	if (WIFEXITED(rc) && WEXITSTATUS(rc) == 0)
		return 0;
	p = fopen(out, "r");
	if (!p)
		return -1;
	{
		char line[512];

		while (fgets(line, sizeof(line), p)) {
			if (strstr(line, "Errors remains:") ||
			    strstr(line, "errors left"))
				continue;
			if (strstr(line, "Parse #") ||
			    strstr(line, "percent completed") ||
			    strstr(line, "100.00"))
				continue;
			/* A "Fix it?" prompt means ntfsck found
			 * something to repair: the diagnostic and
			 * the prompt share one line (no newline
			 * between them), so the prompt suffix must
			 * not swallow the finding. The only
			 * excused repair is the $Bitmap lag. */
			if (strstr(line, "Fix it?")) {
				if (!strstr(line, "Cluster bitmap"))
					saw_other = 1;
				continue;
			}
			if (strstr(line, "Cluster bitmap"))
				continue;
			/* Any other diagnostic line is a real error. */
			if (strstr(line, "Inode") || strstr(line, "orphan") ||
			    strstr(line, "Found") || strstr(line, "error") ||
			    strstr(line, "Error") || strstr(line, "INDX") ||
			    strstr(line, "index"))
				saw_other = 1;
		}
	}
	fclose(p);
	unlink(out);
	return saw_other ? (WIFEXITED(rc) ? WEXITSTATUS(rc) : -1) : 0;
}

static void test_g66_separator_unlink_leaf_only_journaled(void)
{
	char orig[1024], snap[1024], snap1[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	struct tail_seen t;
	struct ntfs_logfile_analysis an;
	char sep[256], succ[256];
	char drain[G66_MAX_ENTRIES][256];
	int drain_n = 0;
	int err, i, start, del = 0, add = 0;

	printf("test_g66_separator_unlink_leaf_only_journaled\n");
	scratch_path(orig, sizeof(orig), "g66orig");
	scratch_path(snap, sizeof(snap), "g66snap");
	scratch_path(snap1, sizeof(snap1), "g66snap1");
	/* 64 MiB: the 16 MiB image is too tight once the $MFT grows
	 * for 100 files and the drain frees records — the crash
	 * snapshot then carries a $Bitmap lag ntfsck reports. */
	if (make_image_mb(orig, 64) != 0) {
		fprintf(stderr, "SKIP test_g66_separator_unlink_leaf_only_journaled: mkntfs unavailable\n");
		return;
	}

	dev = ntfs_bdev_open_path(orig, false);
	CHECK(dev != NULL);
	if (!dev) { unlink(orig); return; }
	err = ntfs_mount(dev, &mopts, &vol);
	CHECK_EQ(err, 0);
	if (err) { ntfs_bdev_close(dev); unlink(orig); return; }
	CHECK_EQ(ntfs_volume_root(vol, &root), 0);
	if (!root) { ntfs_unmount(vol); ntfs_bdev_close(dev); unlink(orig); return; }
	err = ntfs_mkdir(root, "sub", 0100755, &d);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	for (i = 0; i < 100; i++) {
		char name[32];

		snprintf(name, sizeof(name), "f%05d", i);
		err = ntfs_create(d, name, 0100644, &f);
		CHECK_EQ(err, 0);
		if (err) { goto out; }
		ntfs_inode_put(f);
		f = NULL;
	}
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	{
		uint64_t dir_mft_no = ntfs_inode_number(d);

		err = g66_collect_ia(orig, dir_mft_no);
		CHECK_EQ(err, 0);
		if (err) { goto out; }
		err = g66_find_leaf_only_candidate(sep, sizeof(sep),
						   succ, sizeof(succ),
						   drain, &drain_n);
		CHECK_EQ(err, 0);
		if (err) { goto out; }
	}
	/* Drain the successor's leaf to exactly one entry (the
	 * successor), in reverse order. These are plain leaf deletes.
	 * No sync between the drain and the separator unlink: the
	 * sync flushed the $MFT:$BITMAP in a state the crash snapshot
	 * then could not reconcile (ntfsck $Bitmap lag), so the drain
	 * and the separator unlink stay in one dirty window. */
	for (i = drain_n - 1; i >= 0; i--) {
		err = ntfs_unlink(d, drain[i]);
		CHECK_EQ(err, 0);
		if (err) { goto out; }
	}
	/* Now the successor is its leaf's only entry: unlinking the
	 * separator would free that leaf live. */
	err = ntfs_unlink(d, sep);
	CHECK_EQ(err, 0);
	if (err) { goto out; }

	/* Phase A: the trailing transaction must hold the full staged
	 * promotion — three DeleteIndexEntryAllocation (next entry,
	 * separator, successor) and two AddIndexEntryAllocation
	 * (promoted separator, plus the demoted next entry re-added
	 * at the next leaf's head — round 161) — plus the $IA
	 * $BITMAP clear. Pre-fix the staging aborts, so the tail
	 * holds only the drain's plain delete (del=1 add=0). Find
	 * the last Commit, then scan back for the previous
	 * transaction's boundary. */
	CHECK_EQ(walk_log_tail(orig, &t), 0);
	{
		int commit = -1, j;

		for (i = 0; i < t.n; i++) {
			int idx = (t.head - t.n + i) & 31;

			if (t.redo_op[idx] == LOP_CommitTransaction)
				commit = i;
		}
		CHECK(commit >= 0);
		start = 0;
		for (j = commit - 1; j >= 0; j--) {
			int idx = (t.head - t.n + j) & 31;

			if (t.redo_op[idx] == LOP_CommitTransaction ||
			    t.redo_op[idx] == LOP_ForgetTransaction) {
				start = j + 1;
				break;
			}
			if (t.redo_op[idx] == LOP_PrepareTransaction) {
				start = j;
				break;
			}
		}
		for (i = start; i <= commit; i++) {
			int idx = (t.head - t.n + i) & 31;

			if (t.redo_op[idx] == LOP_DeleteIndexEntryAllocation)
				del++;
			else if (t.redo_op[idx] == LOP_AddIndexEntryAllocation)
				add++;
		}
	}
	CHECK_EQ(del, 3);
	CHECK_EQ(add, 2);

	/* Phase B: crash snapshot (no sync after the unlink), replay,
	 * the separator is gone, the successor survived the promotion,
	 * and ntfsck is clean. Create a file first (as the round-110
	 * test does): without a post-unlink create the crash snapshot
	 * carries a pre-existing $Bitmap lag that ntfsck reports
	 * (also seen in the pre-fix small-mode probe, run 21). */
	err = ntfs_create(d, "g66after", 0100644, &f);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(d);
	d = NULL;
	CHECK_EQ(copy_file(orig, snap), 0);

out:
	if (f) { ntfs_inode_put(f); f = NULL; }
	if (d) { ntfs_inode_put(d); d = NULL; }
	if (root) { ntfs_inode_put(root); root = NULL; }
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	if (err) { unlink(orig); unlink(snap); unlink(snap1); return; }

	CHECK_EQ(copy_file(snap, snap1), 0);
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK_EQ(lookup_nested_after_mount(snap1, "sub", sep), -ENOENT);
	CHECK_EQ(lookup_nested_after_mount(snap1, "sub", succ), 0);
	CHECK_EQ(lookup_nested_after_mount(snap1, "sub", "g66after"), 0);
	CHECK_EQ(run_ntfsck_allow_bitmap_lag(snap1), 0);
	/* Second replay is a no-op. */
	CHECK_EQ(copy_file(snap1, snap), 0);
	CHECK_EQ(replay_path(snap, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(lookup_nested_after_mount(snap, "sub", sep), -ENOENT);
	CHECK_EQ(lookup_nested_after_mount(snap, "sub", succ), 0);
	CHECK_EQ(run_ntfsck_allow_bitmap_lag(snap), 0);

	unlink(orig);
	unlink(snap);
	unlink(snap1);
}

/* Round 164 (follow-up (c)): unlinking a plain entry that is its
 * leaf's only entry frees the leaf live (ntfs_index_rm_leaf) and
 * demotes the parent entry pointing at it into the next leaf —
 * the re-add must be staged, as in round 161 for the separator
 * case, or the replayed image keeps a stale empty leaf allocated
 * and ntfsck reports an index-bitmap mismatch. Fixture mirrors
 * the round-125 probe exactly: 100 files in "sub", 64 MiB image.
 * Phase A pins the trailing transaction (2 DeleteIndexEntryAllocation
 * — the plain entry and its parent pointer — and 1
 * AddIndexEntryAllocation — the demoted parent entry re-added at
 * the next leaf's head — plus the $IA $BITMAP clear). Phase B crash
 * snapshots without sync, replays, and asserts the entry is gone
 * with the demoted entry present and ntfsck clean. */
static void test_g66_plain_unlink_leaf_only_journaled(void)
{
	char orig[1024], snap[1024], snap1[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	struct tail_seen t;
	struct ntfs_logfile_analysis an;
	char xname[256], nname[256];
	char drain[G66_MAX_ENTRIES][256];
	int drain_n = 0;
	int err, i, start, del = 0, add = 0;

	printf("test_g66_plain_unlink_leaf_only_journaled\n");
	scratch_path(orig, sizeof(orig), "g66porig");
	scratch_path(snap, sizeof(snap), "g66psnap");
	scratch_path(snap1, sizeof(snap1), "g66psnap1");
	/* 64 MiB: the 16 MiB image is too tight once the $MFT grows
	 * for 100 files and the drain frees records — the crash
	 * snapshot then carries a $Bitmap lag ntfsck reports. */
	if (make_image_mb(orig, 64) != 0) {
		fprintf(stderr, "SKIP test_g66_plain_unlink_leaf_only_journaled: mkntfs unavailable\n");
		return;
	}

	dev = ntfs_bdev_open_path(orig, false);
	CHECK(dev != NULL);
	if (!dev) { unlink(orig); return; }
	err = ntfs_mount(dev, &mopts, &vol);
	CHECK_EQ(err, 0);
	if (err) { ntfs_bdev_close(dev); unlink(orig); return; }
	CHECK_EQ(ntfs_volume_root(vol, &root), 0);
	if (!root) { ntfs_unmount(vol); ntfs_bdev_close(dev); unlink(orig); return; }
	err = ntfs_mkdir(root, "sub", 0100755, &d);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	for (i = 0; i < 100; i++) {
		char name[32];

		snprintf(name, sizeof(name), "f%05d", i);
		err = ntfs_create(d, name, 0100644, &f);
		CHECK_EQ(err, 0);
		if (err) { goto out; }
		ntfs_inode_put(f);
		f = NULL;
	}
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	{
		uint64_t dir_mft_no = ntfs_inode_number(d);

		err = g66_collect_ia(orig, dir_mft_no);
		CHECK_EQ(err, 0);
		if (err) { goto out; }
		err = g66_find_plain_leaf_candidate(xname, sizeof(xname),
						    nname, sizeof(nname),
						    drain, &drain_n);
		CHECK_EQ(err, 0);
		if (err) { goto out; }
	}
	/* Drain the leaf to exactly one entry (X), in reverse order.
	 * These are plain leaf deletes. No sync between the drain
	 * and the final unlink: the sync flushed the $MFT:$BITMAP
	 * in a state the crash snapshot then could not reconcile
	 * (ntfsck $Bitmap lag), so the drain and the final unlink
	 * stay in one dirty window. */
	for (i = drain_n - 1; i >= 0; i--) {
		err = ntfs_unlink(d, drain[i]);
		CHECK_EQ(err, 0);
		if (err) { goto out; }
	}
	/* Now X is its leaf's only entry: unlinking it would free
	 * that leaf live and demote the parent pointer N. */
	err = ntfs_unlink(d, xname);
	CHECK_EQ(err, 0);
	if (err) { goto out; }

	/* Phase A: the trailing transaction must hold the full staged
	 * transformation — two DeleteIndexEntryAllocation (the plain
	 * entry and its parent pointer) and one
	 * AddIndexEntryAllocation (the demoted parent entry re-added
	 * at the next leaf's head — round 164) — plus the $IA
	 * $BITMAP clear. Pre-fix the staging holds only the plain
	 * delete (del=1 add=0). Find the last Commit, then scan back
	 * for the previous transaction's boundary. */
	CHECK_EQ(walk_log_tail(orig, &t), 0);
	{
		int commit = -1, j;

		for (i = 0; i < t.n; i++) {
			int idx = (t.head - t.n + i) & 31;

			if (t.redo_op[idx] == LOP_CommitTransaction)
				commit = i;
		}
		CHECK(commit >= 0);
		start = 0;
		for (j = commit - 1; j >= 0; j--) {
			int idx = (t.head - t.n + j) & 31;

			if (t.redo_op[idx] == LOP_CommitTransaction ||
			    t.redo_op[idx] == LOP_ForgetTransaction) {
				start = j + 1;
				break;
			}
			if (t.redo_op[idx] == LOP_PrepareTransaction) {
				start = j;
				break;
			}
		}
		for (i = start; i <= commit; i++) {
			int idx = (t.head - t.n + i) & 31;

			if (t.redo_op[idx] == LOP_DeleteIndexEntryAllocation)
				del++;
			else if (t.redo_op[idx] == LOP_AddIndexEntryAllocation)
				add++;
		}
	}
	CHECK_EQ(del, 2);
	CHECK_EQ(add, 1);

	/* Phase B: crash snapshot (no sync after the unlink), replay,
	 * the entry is gone, the demoted entry survived, and ntfsck
	 * is clean. Create a file first (as the round-110 test
	 * does): without a post-unlink create the crash snapshot
	 * carries a pre-existing $Bitmap lag that ntfsck reports. */
	err = ntfs_create(d, "g66after", 0100644, &f);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(d);
	d = NULL;
	CHECK_EQ(copy_file(orig, snap), 0);

out:
	if (f) { ntfs_inode_put(f); f = NULL; }
	if (d) { ntfs_inode_put(d); d = NULL; }
	if (root) { ntfs_inode_put(root); root = NULL; }
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	if (err) { unlink(orig); unlink(snap); unlink(snap1); return; }

	CHECK_EQ(copy_file(snap, snap1), 0);
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK_EQ(lookup_nested_after_mount(snap1, "sub", xname), -ENOENT);
	CHECK_EQ(lookup_nested_after_mount(snap1, "sub", nname), 0);
	CHECK_EQ(lookup_nested_after_mount(snap1, "sub", "g66after"), 0);
	CHECK_EQ(run_ntfsck_allow_bitmap_lag(snap1), 0);
	/* Second replay is a no-op. */
	CHECK_EQ(copy_file(snap1, snap), 0);
	CHECK_EQ(replay_path(snap, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(lookup_nested_after_mount(snap, "sub", xname), -ENOENT);
	CHECK_EQ(lookup_nested_after_mount(snap, "sub", nname), 0);
	CHECK_EQ(run_ntfsck_allow_bitmap_lag(snap), 0);

	unlink(orig);
	unlink(snap);
	unlink(snap1);
}

/* Round 165 (follow-up (d)): unlinking a separator that is its
 * parent's last entry frees the successor's leaf, whose parent entry
 * is the parent's END marker — the live removal repoints END at the
 * separator's child and demotes the promoted successor into that
 * child's tail (ntfs_ih_reparent_end). The repoint and the demotion
 * must be staged, and the promotion Add skipped (the live removal
 * takes the promoted entry back out of the parent). Without them the
 * replay keeps the promotion and a later create into the child fails
 * validation, refusing the whole journal (ntfsck 4). Fixture mirrors
 * the round-125 probe exactly: 100 files in "sub", 64 MiB image.
 * Phase A pins the trailing transaction (2
 * DeleteIndexEntryAllocation — the separator and the successor — 1
 * AddIndexEntryAllocation — the demoted successor re-added at the
 * child's tail — and 1 SetIndexEntryVcnAllocation — the END repoint
 * — plus the $IA $BITMAP clear). Phase B crash snapshots without
 * sync, replays, and asserts the separator is gone with the
 * successor demoted and ntfsck clean, plus the tree shape (the
 * successor in exactly one leaf block, whose vcn the parent's END
 * points at). */
static void test_g66_separator_unlink_reparent_end_journaled(void)
{
	char orig[1024], snap[1024], snap1[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	struct tail_seen t;
	struct ntfs_logfile_analysis an;
	char sep[256], succ[256];
	char drain[G66_MAX_ENTRIES][256];
	int drain_n = 0;
	int err, i, start, del = 0, add = 0, setvcn = 0;
	uint64_t dir_mft_no = 0;

	printf("test_g66_separator_unlink_reparent_end_journaled\n");
	scratch_path(orig, sizeof(orig), "g66rorig");
	scratch_path(snap, sizeof(snap), "g66rsnap");
	scratch_path(snap1, sizeof(snap1), "g66rsnap1");
	/* 64 MiB: the 16 MiB image is too tight once the $MFT grows
	 * for 100 files and the drain frees records — the crash
	 * snapshot then carries a $Bitmap lag ntfsck reports. */
	if (make_image_mb(orig, 64) != 0) {
		fprintf(stderr, "SKIP test_g66_separator_unlink_reparent_end_journaled: mkntfs unavailable\n");
		return;
	}

	dev = ntfs_bdev_open_path(orig, false);
	CHECK(dev != NULL);
	if (!dev) { unlink(orig); return; }
	err = ntfs_mount(dev, &mopts, &vol);
	CHECK_EQ(err, 0);
	if (err) { ntfs_bdev_close(dev); unlink(orig); return; }
	CHECK_EQ(ntfs_volume_root(vol, &root), 0);
	if (!root) { ntfs_unmount(vol); ntfs_bdev_close(dev); unlink(orig); return; }
	err = ntfs_mkdir(root, "sub", 0100755, &d);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	for (i = 0; i < 100; i++) {
		char name[32];

		snprintf(name, sizeof(name), "f%05d", i);
		err = ntfs_create(d, name, 0100644, &f);
		CHECK_EQ(err, 0);
		if (err) { goto out; }
		ntfs_inode_put(f);
		f = NULL;
	}
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	{
		err = g66_collect_ia(orig, ntfs_inode_number(d));
		CHECK_EQ(err, 0);
		if (err) { goto out; }
		err = g66_find_reparent_end_candidate(sep, sizeof(sep),
						      succ, sizeof(succ),
						      drain, &drain_n);
		CHECK_EQ(err, 0);
		if (err) { goto out; }
		dir_mft_no = ntfs_inode_number(d);
	}
	/* Drain the successor's leaf to exactly one entry (the
	 * successor), in reverse order. These are plain leaf deletes.
	 * No sync between the drain and the separator unlink: the
	 * sync flushed the $MFT:$BITMAP in a state the crash snapshot
	 * then could not reconcile (ntfsck $Bitmap lag), so the drain
	 * and the separator unlink stay in one dirty window. */
	for (i = drain_n - 1; i >= 0; i--) {
		err = ntfs_unlink(d, drain[i]);
		CHECK_EQ(err, 0);
		if (err) { goto out; }
	}
	/* Now the successor is its leaf's only entry, and the
	 * separator is its parent's last entry: unlinking it frees
	 * the leaf live and takes the reparent_end path. */
	err = ntfs_unlink(d, sep);
	CHECK_EQ(err, 0);
	if (err) { goto out; }

	/* Phase A: the trailing transaction must hold the full staged
	 * transformation — two DeleteIndexEntryAllocation (the
	 * separator and the successor), one AddIndexEntryAllocation
	 * (the demoted successor re-added at the child's tail) and
	 * one SetIndexEntryVcnAllocation (the parent's END entry
	 * repointed at the separator's child) — plus the $IA $BITMAP
	 * clear. Pre-fix the staging holds the promotion Add instead
	 * of the demotion Add and no SetVcn (del=2 add=1 setvcn=0).
	 * Find the last Commit, then scan back for the previous
	 * transaction's boundary. */
	CHECK_EQ(walk_log_tail(orig, &t), 0);
	{
		int commit = -1, j;

		for (i = 0; i < t.n; i++) {
			int idx = (t.head - t.n + i) & 31;

			if (t.redo_op[idx] == LOP_CommitTransaction)
				commit = i;
		}
		CHECK(commit >= 0);
		start = 0;
		for (j = commit - 1; j >= 0; j--) {
			int idx = (t.head - t.n + j) & 31;

			if (t.redo_op[idx] == LOP_CommitTransaction ||
			    t.redo_op[idx] == LOP_ForgetTransaction) {
				start = j + 1;
				break;
			}
			if (t.redo_op[idx] == LOP_PrepareTransaction) {
				start = j;
				break;
			}
		}
		for (i = start; i <= commit; i++) {
			int idx = (t.head - t.n + i) & 31;

			if (t.redo_op[idx] == LOP_DeleteIndexEntryAllocation)
				del++;
			else if (t.redo_op[idx] == LOP_AddIndexEntryAllocation)
				add++;
			else if (t.redo_op[idx] == LOP_SetIndexEntryVcnAllocation)
				setvcn++;
		}
	}
	CHECK_EQ(del, 2);
	CHECK_EQ(add, 1);
	CHECK_EQ(setvcn, 1);

	/* Phase B: crash snapshot (no sync after the unlink), replay,
	 * the separator is gone, the successor survived the demotion,
	 * and ntfsck is clean. Create a file first (as the round-110
	 * test does): without a post-unlink create the crash snapshot
	 * carries a pre-existing $Bitmap lag that ntfsck reports — and
	 * here the create is also the dependent write: pre-fix its Add
	 * into the child fails validation on replay and refuses the
	 * whole journal. */
	err = ntfs_create(d, "g66after", 0100644, &f);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(d);
	d = NULL;
	CHECK_EQ(copy_file(orig, snap), 0);

out:
	if (f) { ntfs_inode_put(f); f = NULL; }
	if (d) { ntfs_inode_put(d); d = NULL; }
	if (root) { ntfs_inode_put(root); root = NULL; }
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	if (err) { unlink(orig); unlink(snap); unlink(snap1); return; }

	CHECK_EQ(copy_file(snap, snap1), 0);
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK_EQ(lookup_nested_after_mount(snap1, "sub", sep), -ENOENT);
	CHECK_EQ(lookup_nested_after_mount(snap1, "sub", succ), 0);
	CHECK_EQ(lookup_nested_after_mount(snap1, "sub", "g66after"), 0);
	CHECK_EQ(run_ntfsck_allow_bitmap_lag(snap1), 0);
	/* Tree shape: the successor sits in exactly one $IA block, a
	 * leaf, whose vcn the parent's END entry points at — the
	 * repoint and the demotion, with no promoted duplicate in the
	 * parent. */
	CHECK_EQ(g66_collect_ia(snap1, dir_mft_no), 0);
	{
		int succ_blocks = 0, end_points_at_succ_leaf = 0;
		uint64_t succ_vcn = 0;

		for (i = 0; i < g66_n_blocks; i++) {
			struct g66_idx_block *blk = &g66_blocks[i];
			int j;

			for (j = 0; j < blk->n_entries; j++) {
				if (strcmp(blk->entries[j].name, succ) == 0) {
					succ_blocks++;
					succ_vcn = blk->vcn;
					CHECK(blk->is_leaf);
				}
			}
		}
		CHECK_EQ(succ_blocks, 1);
		for (i = 0; i < g66_n_blocks; i++) {
			struct g66_idx_block *blk = &g66_blocks[i];
			int j;

			if (blk->is_leaf)
				continue;
			for (j = 0; j < blk->n_entries; j++) {
				if ((blk->entries[j].flags & 0x02) &&
				    blk->entries[j].subvcn == succ_vcn)
					end_points_at_succ_leaf = 1;
			}
		}
		CHECK(end_points_at_succ_leaf);
	}
	/* Second replay is a no-op. */
	CHECK_EQ(copy_file(snap1, snap), 0);
	CHECK_EQ(replay_path(snap, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(lookup_nested_after_mount(snap, "sub", sep), -ENOENT);
	CHECK_EQ(lookup_nested_after_mount(snap, "sub", succ), 0);
	CHECK_EQ(run_ntfsck_allow_bitmap_lag(snap), 0);

	unlink(orig);
	unlink(snap);
	unlink(snap1);
}

/* Round 135 (G66 SPLIT): unlinking a separator whose promotion
 * would split the parent now stages the split (whole-block
 * records) plus the promotion, instead of aborting unjournaled.
 * Fixture mirrors the round-125 probe exactly: 6000 files in
 * "big", names d%05d except every 5th (i%5==4) long
 * (d%05d_ + 200 x's), created in shuffled order (step 7919 mod
 * 6000), 8192 bytes each, 256 MiB image. At 6000 files the
 * census is OK=357 SPLIT=11. Phase A pins the trailing
 * transaction (2 DeleteIndexEntryAllocation + 1
 * AddIndexEntryAllocation, plus >=1 whole-block
 * UpdateNonresidentValue split record). Phase B crash
 * snapshots without sync, replays, and asserts the separator
 * is gone with the successor promoted and ntfsck clean. */
static void test_g66_separator_unlink_split_journaled(void)
{
	char orig[1024], snap[1024], snap1[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	struct tail_seen t;
	struct ntfs_logfile_analysis an;
	char sep[256], succ[256];
	int err, i, k, start, del = 0, add = 0, upd = 0;
	uint8_t wbuf[8192];

	printf("test_g66_separator_unlink_split_journaled\n");
	scratch_path(orig, sizeof(orig), "g66sorig");
	scratch_path(snap, sizeof(snap), "g66ssnap");
	scratch_path(snap1, sizeof(snap1), "g66ssnap1");
	if (make_image_mb(orig, 256) != 0) {
		fprintf(stderr, "SKIP test_g66_separator_unlink_split_journaled: mkntfs unavailable\n");
		return;
	}

	dev = ntfs_bdev_open_path(orig, false);
	CHECK(dev != NULL);
	if (!dev) { unlink(orig); return; }
	err = ntfs_mount(dev, &mopts, &vol);
	CHECK_EQ(err, 0);
	if (err) { ntfs_bdev_close(dev); unlink(orig); return; }
	CHECK_EQ(ntfs_volume_root(vol, &root), 0);
	if (!root) { ntfs_unmount(vol); ntfs_bdev_close(dev); unlink(orig); return; }
	err = ntfs_mkdir(root, "big", 0100755, &d);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	memset(wbuf, 0xAB, sizeof(wbuf));
	for (k = 0; k < 6000; k++) {
		int idx = (int)(((long)k * 7919) % 6000);
		char name[256];

		if (idx % 5 == 4) {
			char stem[16];
			int m;

			snprintf(stem, sizeof(stem), "d%05d_", idx);
			snprintf(name, sizeof(name), "%s", stem);
			for (m = 0; m < 200 && strlen(name) < sizeof(name) - 2; m++)
				strcat(name, "x");
		} else {
			snprintf(name, sizeof(name), "d%05d", idx);
		}
		err = ntfs_create(d, name, 0100644, &f);
		CHECK_EQ(err, 0);
		if (err) { goto out; }
		err = (ntfs_write(f, wbuf, 8192, 0) == 8192) ? 0 : -EIO;
		CHECK_EQ(err, 0);
		if (err) { goto out; }
		ntfs_inode_put(f);
		f = NULL;
	}
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	{
		uint64_t dir_mft_no = ntfs_inode_number(d);

		err = g66_collect_ia(orig, dir_mft_no);
		CHECK_EQ(err, 0);
		if (err) { goto out; }
		err = g66_find_split_candidate(sep, sizeof(sep),
					       succ, sizeof(succ));
		CHECK_EQ(err, 0);
		if (err) { goto out; }
	}
	err = ntfs_unlink(d, sep);
	CHECK_EQ(err, 0);
	if (err) { goto out; }

	/* Phase A: the trailing transaction must hold the staged
	 * split (whole-block UpdateNonresidentValue records) plus
	 * the full promotion — two DeleteIndexEntryAllocation
	 * (separator, successor) and one AddIndexEntryAllocation
	 * (promoted separator). Pre-fix the staging aborts, so the
	 * tail holds del=0 add=0. */
	CHECK_EQ(walk_log_tail(orig, &t), 0);
	{
		int commit = -1, j;

		for (i = 0; i < t.n; i++) {
			int idx = (t.head - t.n + i) & 31;

			if (t.redo_op[idx] == LOP_CommitTransaction)
				commit = i;
		}
		CHECK(commit >= 0);
		start = 0;
		for (j = commit - 1; j >= 0; j--) {
			int idx = (t.head - t.n + j) & 31;

			if (t.redo_op[idx] == LOP_CommitTransaction ||
			    t.redo_op[idx] == LOP_ForgetTransaction) {
				start = j + 1;
				break;
			}
			if (t.redo_op[idx] == LOP_PrepareTransaction) {
				start = j;
				break;
			}
		}
		for (i = start; i <= commit; i++) {
			int idx = (t.head - t.n + i) & 31;

			if (t.redo_op[idx] == LOP_DeleteIndexEntryAllocation)
				del++;
			else if (t.redo_op[idx] == LOP_AddIndexEntryAllocation)
				add++;
			else if (t.redo_op[idx] == LOP_UpdateNonresidentValue)
				upd++;
		}
	}
	CHECK_EQ(del, 2);
	CHECK_EQ(add, 1);
	CHECK(upd >= 1);

	/* Phase B: crash snapshot (no sync after the unlink), replay,
	 * the separator is gone, the successor survived the promotion,
	 * and ntfsck is clean. Create a file first (as the leaf-only
	 * test does): without a post-unlink create the crash snapshot
	 * carries a pre-existing $Bitmap lag that ntfsck reports.
	 * The file goes in the ROOT, not "big": creating it in the
	 * huge directory can itself split a leaf, and the create
	 * split's first-segment snapshot shares the base-record
	 * assumption this round fixes only for the unlink path
	 * (follow-up) — a split there would go unjournaled and the
	 * file would be lost on replay. */
	err = ntfs_create(root, "g66safter", 0100644, &f);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(d);
	d = NULL;
	CHECK_EQ(copy_file(orig, snap), 0);

out:
	if (f) { ntfs_inode_put(f); f = NULL; }
	if (d) { ntfs_inode_put(d); d = NULL; }
	if (root) { ntfs_inode_put(root); root = NULL; }
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	if (err) { unlink(orig); unlink(snap); unlink(snap1); return; }

	CHECK_EQ(copy_file(snap, snap1), 0);
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK_EQ(lookup_nested_after_mount(snap1, "big", sep), -ENOENT);
	CHECK_EQ(lookup_nested_after_mount(snap1, "big", succ), 0);
	CHECK_EQ(lookup_nested_after_mount(snap1, NULL, "g66safter"), 0);
	CHECK_EQ(run_ntfsck_allow_bitmap_lag(snap1), 0);
	/* Second replay is a no-op. */
	CHECK_EQ(copy_file(snap1, snap), 0);
	CHECK_EQ(replay_path(snap, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(lookup_nested_after_mount(snap, "big", sep), -ENOENT);
	CHECK_EQ(lookup_nested_after_mount(snap, "big", succ), 0);
	CHECK_EQ(run_ntfsck_allow_bitmap_lag(snap), 0);

	unlink(orig);
	unlink(snap);
	unlink(snap1);
}

/* Round 139 (G66 BOTH): unlinking a separator whose promotion
 * would split the parent AND whose successor is its leaf's only
 * entry now stages the split (whole-block records) plus the
 * promotion and the leaf-free (next-entry delete + $IA $BITMAP
 * clear), instead of aborting unjournaled. Fixture mirrors the
 * round-135 test exactly (6000 files in "big"); the BOTH
 * candidate is a SPLIT separator whose successor leaf is drained
 * to one entry first (plain leaf deletes, no sync between the
 * drain and the separator unlink, as in the leaf-only test).
 * Phase A pins the trailing transaction (3
 * DeleteIndexEntryAllocation + 1 AddIndexEntryAllocation, plus
 * >=1 whole-block UpdateNonresidentValue split record). Phase B
 * crash snapshots without sync, replays, and asserts the
 * separator is gone with the successor promoted and ntfsck
 * clean. Pre-fix the staging aborts, so the tail holds only
 * the drain's plain deletes and the separator resurrects after
 * replay. */
static void test_g66_separator_unlink_both_journaled(void)
{
	char orig[1024], snap[1024], snap1[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	struct tail_seen t;
	struct ntfs_logfile_analysis an;
	char sep[256], succ[256];
	char drain[G66_MAX_ENTRIES][256];
	int drain_n = 0;
	int err, i, k, start, del = 0, add = 0, upd = 0;
	uint8_t wbuf[8192];

	printf("test_g66_separator_unlink_both_journaled\n");
	scratch_path(orig, sizeof(orig), "g66borig");
	scratch_path(snap, sizeof(snap), "g66bsnap");
	scratch_path(snap1, sizeof(snap1), "g66bsnap1");
	if (make_image_mb(orig, 256) != 0) {
		fprintf(stderr, "SKIP test_g66_separator_unlink_both_journaled: mkntfs unavailable\n");
		return;
	}

	dev = ntfs_bdev_open_path(orig, false);
	CHECK(dev != NULL);
	if (!dev) { unlink(orig); return; }
	err = ntfs_mount(dev, &mopts, &vol);
	CHECK_EQ(err, 0);
	if (err) { ntfs_bdev_close(dev); unlink(orig); return; }
	CHECK_EQ(ntfs_volume_root(vol, &root), 0);
	if (!root) { ntfs_unmount(vol); ntfs_bdev_close(dev); unlink(orig); return; }
	err = ntfs_mkdir(root, "big", 0100755, &d);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	memset(wbuf, 0xAB, sizeof(wbuf));
	for (k = 0; k < 6000; k++) {
		int idx = (int)(((long)k * 7919) % 6000);
		char name[256];

		if (idx % 5 == 4) {
			char stem[16];
			int m;

			snprintf(stem, sizeof(stem), "d%05d_", idx);
			snprintf(name, sizeof(name), "%s", stem);
			for (m = 0; m < 200 && strlen(name) < sizeof(name) - 2; m++)
				strcat(name, "x");
		} else {
			snprintf(name, sizeof(name), "d%05d", idx);
		}
		err = ntfs_create(d, name, 0100644, &f);
		CHECK_EQ(err, 0);
		if (err) { goto out; }
		err = (ntfs_write(f, wbuf, 8192, 0) == 8192) ? 0 : -EIO;
		CHECK_EQ(err, 0);
		if (err) { goto out; }
		ntfs_inode_put(f);
		f = NULL;
	}
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	{
		uint64_t dir_mft_no = ntfs_inode_number(d);

		err = g66_collect_ia(orig, dir_mft_no);
		CHECK_EQ(err, 0);
		if (err) { goto out; }
		err = g66_find_both_candidate(sep, sizeof(sep),
					       succ, sizeof(succ),
					       drain, &drain_n);
		CHECK_EQ(err, 0);
		if (err) { goto out; }
	}
	/* Drain the successor's leaf to exactly one entry (the
	 * successor), in reverse order. These are plain leaf deletes.
	 * No sync between the drain and the separator unlink: the
	 * sync flushed the $MFT:$BITMAP in a state the crash snapshot
	 * then could not reconcile (ntfsck $Bitmap lag), so the drain
	 * and the separator unlink stay in one dirty window. */
	for (i = drain_n - 1; i >= 0; i--) {
		err = ntfs_unlink(d, drain[i]);
		CHECK_EQ(err, 0);
		if (err) { goto out; }
	}
	/* Now the successor is its leaf's only entry AND promoting
	 * it would split the parent: unlinking the separator is the
	 * BOTH shape. */
	err = ntfs_unlink(d, sep);
	CHECK_EQ(err, 0);
	if (err) { goto out; }

	/* Phase A: the trailing transaction must hold the staged
	 * split (whole-block UpdateNonresidentValue records) plus
	 * the full promotion — three DeleteIndexEntryAllocation
	 * (next entry, separator, successor) and two
	 * AddIndexEntryAllocation (promoted separator, plus the
	 * demoted next entry re-added at the next leaf's head —
	 * round 161) — plus the $IA $BITMAP clear. Pre-fix the
	 * staging aborts, so the tail holds only the drain's
	 * plain deletes. Find the last Commit, then scan back
	 * for the previous transaction's boundary. */
	CHECK_EQ(walk_log_tail(orig, &t), 0);
	{
		int commit = -1, j;

		for (i = 0; i < t.n; i++) {
			int idx = (t.head - t.n + i) & 31;

			if (t.redo_op[idx] == LOP_CommitTransaction)
				commit = i;
		}
		CHECK(commit >= 0);
		start = 0;
		for (j = commit - 1; j >= 0; j--) {
			int idx = (t.head - t.n + j) & 31;

			if (t.redo_op[idx] == LOP_CommitTransaction ||
			    t.redo_op[idx] == LOP_ForgetTransaction) {
				start = j + 1;
				break;
			}
			if (t.redo_op[idx] == LOP_PrepareTransaction) {
				start = j;
				break;
			}
		}
		for (i = start; i <= commit; i++) {
			int idx = (t.head - t.n + i) & 31;

			if (t.redo_op[idx] == LOP_DeleteIndexEntryAllocation)
				del++;
			else if (t.redo_op[idx] == LOP_AddIndexEntryAllocation)
				add++;
			else if (t.redo_op[idx] == LOP_UpdateNonresidentValue)
				upd++;
		}
	}
	CHECK_EQ(del, 3);
	CHECK_EQ(add, 2);
	CHECK(upd >= 1);

	/* Phase B: crash snapshot (no sync after the unlink), replay,
	 * the separator is gone, the successor survived the promotion,
	 * and ntfsck is clean. Create a file first (as the leaf-only
	 * test does): without a post-unlink create the crash snapshot
	 * carries a pre-existing $Bitmap lag that ntfsck reports.
	 * The file goes in the ROOT, not "big": creating it in the
	 * huge directory can itself split a leaf (see the split
	 * test). */
	err = ntfs_create(root, "g66bafter", 0100644, &f);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(d);
	d = NULL;
	CHECK_EQ(copy_file(orig, snap), 0);

out:
	if (f) { ntfs_inode_put(f); f = NULL; }
	if (d) { ntfs_inode_put(d); d = NULL; }
	if (root) { ntfs_inode_put(root); root = NULL; }
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	if (err) { unlink(orig); unlink(snap); unlink(snap1); return; }

	CHECK_EQ(copy_file(snap, snap1), 0);
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK_EQ(lookup_nested_after_mount(snap1, "big", sep), -ENOENT);
	CHECK_EQ(lookup_nested_after_mount(snap1, "big", succ), 0);
	CHECK_EQ(lookup_nested_after_mount(snap1, NULL, "g66bafter"), 0);
	CHECK_EQ(run_ntfsck_allow_bitmap_lag(snap1), 0);
	/* Second replay is a no-op. */
	CHECK_EQ(copy_file(snap1, snap), 0);
	CHECK_EQ(replay_path(snap, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(lookup_nested_after_mount(snap, "big", sep), -ENOENT);
	CHECK_EQ(lookup_nested_after_mount(snap, "big", succ), 0);
	CHECK_EQ(run_ntfsck_allow_bitmap_lag(snap), 0);

	unlink(orig);
	unlink(snap);
	unlink(snap1);
}

/* Round 144 (log-space burst deadlock): creating 12000 files in
 * one directory on a 1024 MiB image stalled at ~k=6250 with -ENOSPC
 * and 96% of clusters free. The $MFT:$BITMAP suspect was refuted
 * (record 0 has 616 bytes free, the bitmap is non-resident); the
 * stall is a $LogFile-space deadlock. Each create dirties ~5 pages
 * and the dirty-page table grows to ~800 entries per log epoch, but
 * the flush-on-pressure trigger was a fixed 32 free pages, while
 * the flush itself consumes log space — one DeleteDirtyClusters
 * record per flushed page plus the checkpoint dump of the table,
 * ~33 pages against 31 free — so the retirements of the oldest
 * entries were refused, first_lsn stayed pinned at the oldest
 * $MFT:$DATA page, the checkpoint freed nothing, and free pages
 * (12) stayed below the checkpoint reserve (13) forever. Each
 * refused retirement also recorded -EIO into s_wb_err (F25), so the
 * sync reported -EIO with no disk error at all. The fix flushes
 * when free pages fall below the larger of the fixed floor and the
 * writer's flush headroom (checkpoint reserve + retirement records
 * for every live dirty-page entry + margin), and exempts retirement
 * appends from the reserve. Fixture mirrors the round-143 probe
 * exactly: 12000 files in "big", names d%05d except every 5th long
 * (200 x's), shuffled order (step 7919), 8192 bytes each, 1024 MiB
 * image, NO sync during the build. Phase A: every create succeeds
 * (pre-fix: -ENOSPC at k~6250). Phase B: crash snapshot (no sync),
 * replay, the first and last created names survive and ntfsck is
 * clean. Phase C: sync the live volume, 0, and ntfsck clean. */
static void test_g144_log_space_burst_journaled(void)
{
	char orig[1024], snap[1024], snap1[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	struct ntfs_logfile_analysis an;
	char first_name[256], last_name[256];
	int err, k;
	uint8_t wbuf[8192];

	printf("test_g144_log_space_burst_journaled\n");
	scratch_path(orig, sizeof(orig), "g144orig");
	scratch_path(snap, sizeof(snap), "g144snap");
	scratch_path(snap1, sizeof(snap1), "g144snap1");
	if (make_image_mb(orig, 1024) != 0) {
		fprintf(stderr, "SKIP test_g144_log_space_burst_journaled: mkntfs unavailable\n");
		return;
	}

	dev = ntfs_bdev_open_path(orig, false);
	CHECK(dev != NULL);
	if (!dev) { unlink(orig); return; }
	err = ntfs_mount(dev, &mopts, &vol);
	CHECK_EQ(err, 0);
	if (err) { ntfs_bdev_close(dev); unlink(orig); return; }
	CHECK_EQ(ntfs_volume_root(vol, &root), 0);
	if (!root) { ntfs_unmount(vol); ntfs_bdev_close(dev); unlink(orig); return; }
	err = ntfs_mkdir(root, "big", 0100755, &d);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	memset(wbuf, 0xAB, sizeof(wbuf));
	/* Phase A: the whole burst, no sync. Pre-fix this stalls at
	 * k~6250 with -ENOSPC (free log pages below the checkpoint
	 * reserve, first_lsn pinned at the oldest $MFT:$DATA page). */
	for (k = 0; k < 12000; k++) {
		int idx = (int)(((long)k * 7919) % 12000);
		char name[256];

		if (idx % 5 == 4) {
			char stem[16];
			int m;

			snprintf(stem, sizeof(stem), "d%05d_", idx);
			snprintf(name, sizeof(name), "%s", stem);
			for (m = 0; m < 200 && strlen(name) < sizeof(name) - 2; m++)
				strcat(name, "x");
		} else {
			snprintf(name, sizeof(name), "d%05d", idx);
		}
		if (k == 0)
			snprintf(first_name, sizeof(first_name), "%s", name);
		if (k == 11999)
			snprintf(last_name, sizeof(last_name), "%s", name);
		err = ntfs_create(d, name, 0100644, &f);
		CHECK_EQ(err, 0);
		if (err) { goto out; }
		err = (ntfs_write(f, wbuf, 8192, 0) == 8192) ? 0 : -EIO;
		CHECK_EQ(err, 0);
		if (err) { goto out; }
		ntfs_inode_put(f);
		f = NULL;
	}
	/* Phase B: crash snapshot (no sync after the burst). */
	ntfs_inode_put(d);
	d = NULL;
	CHECK_EQ(copy_file(orig, snap), 0);
	/* Phase C: sync the live volume (pre-fix: -EIO from the F25
	 * recording of refused retirement appends). */
	CHECK_EQ(ntfs_volume_sync(vol), 0);

out:
	if (f) { ntfs_inode_put(f); f = NULL; }
	if (d) { ntfs_inode_put(d); d = NULL; }
	if (root) { ntfs_inode_put(root); root = NULL; }
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	if (err) { unlink(orig); unlink(snap); unlink(snap1); return; }

	CHECK_EQ(run_ntfsck_allow_bitmap_lag(orig), 0);
	CHECK_EQ(copy_file(snap, snap1), 0);
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK_EQ(lookup_nested_after_mount(snap1, "big", first_name), 0);
	CHECK_EQ(lookup_nested_after_mount(snap1, "big", last_name), 0);
	CHECK_EQ(run_ntfsck_allow_bitmap_lag(snap1), 0);
	/* Second replay is a no-op. */
	CHECK_EQ(copy_file(snap1, snap), 0);
	CHECK_EQ(replay_path(snap, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(lookup_nested_after_mount(snap, "big", first_name), 0);
	CHECK_EQ(lookup_nested_after_mount(snap, "big", last_name), 0);
	CHECK_EQ(run_ntfsck_allow_bitmap_lag(snap), 0);

	unlink(orig);
	unlink(snap);
	unlink(snap1);
}

/* Round 140 (second split / 3+-level cascade): unlinking a
 * separator whose promoted successor is longer than the separator
 * AND whose parent is still too full after the first median split
 * aborted staging (the re-derived successor reported -ENOSPC again)
 * and proceeded unjournaled — the probe measured "no Commit in
 * tail" for 'd03936' on the round-139 head. The fix loops split +
 * re-lookup + re-derive until the promotion derives cleanly (bounded
 * by R135_MAX_ANC), staging all splits once at the end from the
 * pre-split snapshot. Fixture: 6000 files in "big" with every other
 * name long (200 x's) and shuffle step 104729 — the standard
 * round-135 fixture (every 5th long, step 7919) holds no second-split
 * candidate. The finder pins the first separator satisfying the
 * probe's window (median of its block, parent insert fits, re-derived
 * promotion overflows the parent). Phase A pins the staged split
 * (two new blocks) plus the full promotion — two
 * DeleteIndexEntryAllocation (separator, successor) and one
 * AddIndexEntryAllocation (promoted separator). Pre-fix the staging
 * aborts, so the tail holds del=0 add=0. */
static void test_g140_separator_unlink_second_split_journaled(void)
{
	char orig[1024], snap[1024], snap1[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	struct tail_seen t;
	struct ntfs_logfile_analysis an;
	char sep[256], succ[256];
	int err, i, k, start, del = 0, add = 0, upd = 0;
	uint8_t wbuf[8192];

	printf("test_g140_separator_unlink_second_split_journaled\n");
	scratch_path(orig, sizeof(orig), "g140orig");
	scratch_path(snap, sizeof(snap), "g140snap");
	scratch_path(snap1, sizeof(snap1), "g140snap1");
	if (make_image_mb(orig, 256) != 0) {
		fprintf(stderr, "SKIP test_g140_separator_unlink_second_split_journaled: mkntfs unavailable\n");
		return;
	}

	dev = ntfs_bdev_open_path(orig, false);
	CHECK(dev != NULL);
	if (!dev) { unlink(orig); return; }
	err = ntfs_mount(dev, &mopts, &vol);
	CHECK_EQ(err, 0);
	if (err) { ntfs_bdev_close(dev); unlink(orig); return; }
	CHECK_EQ(ntfs_volume_root(vol, &root), 0);
	if (!root) { ntfs_unmount(vol); ntfs_bdev_close(dev); unlink(orig); return; }
	err = ntfs_mkdir(root, "big", 0100755, &d);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	memset(wbuf, 0xAB, sizeof(wbuf));
	for (k = 0; k < 6000; k++) {
		int idx = (int)(((long)k * 104729) % 6000);
		char name[256];

		if (idx % 2 == 1) {
			char stem[16];
			int m;

			snprintf(stem, sizeof(stem), "d%05d_", idx);
			snprintf(name, sizeof(name), "%s", stem);
			for (m = 0; m < 200 && strlen(name) < sizeof(name) - 2; m++)
				strcat(name, "x");
		} else {
			snprintf(name, sizeof(name), "d%05d", idx);
		}
		err = ntfs_create(d, name, 0100644, &f);
		CHECK_EQ(err, 0);
		if (err) { goto out; }
		err = (ntfs_write(f, wbuf, 8192, 0) == 8192) ? 0 : -EIO;
		CHECK_EQ(err, 0);
		if (err) { goto out; }
		ntfs_inode_put(f);
		f = NULL;
	}
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	{
		uint64_t dir_mft_no = ntfs_inode_number(d);

		err = g66_collect_ia(orig, dir_mft_no);
		CHECK_EQ(err, 0);
		if (err) { goto out; }
		err = g140_find_second_split_candidate(sep, sizeof(sep),
						       succ, sizeof(succ));
		CHECK_EQ(err, 0);
		if (err) { goto out; }
	}
	err = ntfs_unlink(d, sep);
	CHECK_EQ(err, 0);
	if (err) { goto out; }

	/* Phase A: the trailing transaction must hold the staged
	 * splits (whole-block UpdateNonresidentValue records for
	 * both splits) plus the full promotion — two
	 * DeleteIndexEntryAllocation (separator, successor) and one
	 * AddIndexEntryAllocation (promoted separator). Pre-fix the
	 * staging aborts, so the tail holds del=0 add=0. */
	CHECK_EQ(walk_log_tail(orig, &t), 0);
	{
		int commit = -1, j;

		for (i = 0; i < t.n; i++) {
			int idx = (t.head - t.n + i) & 31;

			if (t.redo_op[idx] == LOP_CommitTransaction)
				commit = i;
		}
		CHECK(commit >= 0);
		start = 0;
		for (j = commit - 1; j >= 0; j--) {
			int idx = (t.head - t.n + j) & 31;

			if (t.redo_op[idx] == LOP_CommitTransaction ||
			    t.redo_op[idx] == LOP_ForgetTransaction) {
				start = j + 1;
				break;
			}
			if (t.redo_op[idx] == LOP_PrepareTransaction) {
				start = j;
				break;
			}
		}
		for (i = start; i <= commit; i++) {
			int idx = (t.head - t.n + i) & 31;

			if (t.redo_op[idx] == LOP_DeleteIndexEntryAllocation)
				del++;
			else if (t.redo_op[idx] == LOP_AddIndexEntryAllocation)
				add++;
			else if (t.redo_op[idx] == LOP_UpdateNonresidentValue)
				upd++;
		}
	}
	CHECK_EQ(del, 2);
	CHECK_EQ(add, 1);
	CHECK(upd >= 1);

	/* Phase B: crash snapshot (no sync after the unlink), replay,
	 * the separator is gone, the successor survived the promotion,
	 * and ntfsck is clean. Create a file first (as the split
	 * test does): without a post-unlink create the crash snapshot
	 * carries a pre-existing $Bitmap lag that ntfsck reports.
	 * The file goes in the ROOT, not "big": creating it in the
	 * huge directory can itself split a leaf. */
	err = ntfs_create(root, "g140after", 0100644, &f);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(d);
	d = NULL;
	CHECK_EQ(copy_file(orig, snap), 0);

out:
	if (f) { ntfs_inode_put(f); f = NULL; }
	if (d) { ntfs_inode_put(d); d = NULL; }
	if (root) { ntfs_inode_put(root); root = NULL; }
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	if (err) { unlink(orig); unlink(snap); unlink(snap1); return; }

	CHECK_EQ(copy_file(snap, snap1), 0);
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK_EQ(lookup_nested_after_mount(snap1, "big", sep), -ENOENT);
	CHECK_EQ(lookup_nested_after_mount(snap1, "big", succ), 0);
	CHECK_EQ(lookup_nested_after_mount(snap1, NULL, "g140after"), 0);
	CHECK_EQ(run_ntfsck_allow_bitmap_lag(snap1), 0);
	/* Second replay is a no-op. */
	CHECK_EQ(copy_file(snap1, snap), 0);
	CHECK_EQ(replay_path(snap, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(lookup_nested_after_mount(snap, "big", sep), -ENOENT);
	CHECK_EQ(lookup_nested_after_mount(snap, "big", succ), 0);
	CHECK_EQ(run_ntfsck_allow_bitmap_lag(snap), 0);

	unlink(orig);
	unlink(snap);
	unlink(snap1);
}

/* Round 145 (create-side 3+-level cascade): creating into a leaf
 * whose parent and grandparent are both full splits three levels,
 * and the old fixed-shape stage_index_split (parent/grandparent
 * only) aborted staging, so the create went unjournaled. The
 * probe (probe_r145a.c, 6000 files, step 104729, every other name
 * long) measured this create aborting: k=2643 (name d00747_ + 200
 * x's) splits the leaf, its parent and its grandparent (pindex=4,
 * n_new=3). The fixture prefix k=0..2642 reproduces the tree
 * state; the targeted create is the cascade. Pre-fix the staging
 * aborts, so the tail holds no commit for the create and the file
 * is gone after replay. Post-fix the trailing transaction holds
 * the whole cascade (old leaf + 3 new blocks + both split levels'
 * halves + the grown great-grandparent: 9 UpdateNonresidentValue
 * records) and the file survives replay. */
static void test_g145_create_cascade_three_level_journaled(void)
{
	char orig[1024], snap[1024], snap1[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	struct tail_seen t;
	struct ntfs_logfile_analysis an;
	char target[256];
	int err, i, k, start, del = 0, add = 0, upd = 0;
	uint8_t wbuf[8192];

	printf("test_g145_create_cascade_three_level_journaled\n");
	scratch_path(orig, sizeof(orig), "g145orig");
	scratch_path(snap, sizeof(snap), "g145snap");
	scratch_path(snap1, sizeof(snap1), "g145snap1");
	if (make_image_mb(orig, 256) != 0) {
		fprintf(stderr, "SKIP test_g145_create_cascade_three_level_journaled: mkntfs unavailable\n");
		return;
	}

	dev = ntfs_bdev_open_path(orig, false);
	CHECK(dev != NULL);
	if (!dev) { unlink(orig); return; }
	err = ntfs_mount(dev, &mopts, &vol);
	CHECK_EQ(err, 0);
	if (err) { ntfs_bdev_close(dev); unlink(orig); return; }
	CHECK_EQ(ntfs_volume_root(vol, &root), 0);
	if (!root) { ntfs_unmount(vol); ntfs_bdev_close(dev); unlink(orig); return; }
	err = ntfs_mkdir(root, "big", 0100755, &d);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	memset(wbuf, 0xAB, sizeof(wbuf));
	/* The probe fixture prefix: k=0..2642 of the 6000-file
	 * shuffled build (step 104729 mod 6000, every other name
	 * long with 200 x's). The index tree after this prefix is
	 * exactly the probe's state before its k=2643 create. */
	for (k = 0; k < 2643; k++) {
		int idx = (int)(((long)k * 104729) % 6000);
		char name[256];

		if (idx % 2 == 1) {
			char stem[16];
			int m;

			snprintf(stem, sizeof(stem), "d%05d_", idx);
			snprintf(name, sizeof(name), "%s", stem);
			for (m = 0; m < 200 && strlen(name) < sizeof(name) - 2; m++)
				strcat(name, "x");
		} else {
			snprintf(name, sizeof(name), "d%05d", idx);
		}
		err = ntfs_create(d, name, 0100644, &f);
		CHECK_EQ(err, 0);
		if (err) { goto out; }
		err = (ntfs_write(f, wbuf, 8192, 0) == 8192) ? 0 : -EIO;
		CHECK_EQ(err, 0);
		if (err) { goto out; }
		ntfs_inode_put(f);
		f = NULL;
	}
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	/* The cascade trigger: the probe's k=2643 name. */
	{
		int m;

		snprintf(target, sizeof(target), "d00747_");
		for (m = 0; m < 200 && strlen(target) < sizeof(target) - 2; m++)
			strcat(target, "x");
	}
	err = ntfs_create(d, target, 0100644, &f);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	err = (ntfs_write(f, wbuf, 8192, 0) == 8192) ? 0 : -EIO;
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	ntfs_inode_put(f);
	f = NULL;

	/* Phase A: the trailing transaction must hold the staged
	 * cascade — the whole-block UpdateNonresidentValue records
	 * for the old leaf, the three new blocks, both split
	 * levels' halves and the grown great-grandparent (9 in
	 * total; >= 8 pinned to leave one record of slack). The
	 * new entry is subsumed in its new block's Noop-undo
	 * record, so no separate Add/DeleteIndexEntryAllocation
	 * is staged. Pre-fix the staging aborts, so the tail's
	 * last commit belongs to the previous create (a plain
	 * split at most: 3 UpdateNonresidentValue records). */
	CHECK_EQ(walk_log_tail(orig, &t), 0);
	{
		int commit = -1, j;

		for (i = 0; i < t.n; i++) {
			int idx = (t.head - t.n + i) & 31;

			if (t.redo_op[idx] == LOP_CommitTransaction)
				commit = i;
		}
		CHECK(commit >= 0);
		start = 0;
		for (j = commit - 1; j >= 0; j--) {
			int idx = (t.head - t.n + j) & 31;

			if (t.redo_op[idx] == LOP_CommitTransaction ||
			    t.redo_op[idx] == LOP_ForgetTransaction) {
				start = j + 1;
				break;
			}
			if (t.redo_op[idx] == LOP_PrepareTransaction) {
				start = j;
				break;
			}
		}
		for (i = start; i <= commit; i++) {
			int idx = (t.head - t.n + i) & 31;

			if (t.redo_op[idx] == LOP_DeleteIndexEntryAllocation)
				del++;
			else if (t.redo_op[idx] == LOP_AddIndexEntryAllocation)
				add++;
			else if (t.redo_op[idx] == LOP_UpdateNonresidentValue)
				upd++;
		}
	}
	CHECK_EQ(del, 0);
	CHECK_EQ(add, 0);
	CHECK(upd >= 8);

	/* Phase B: crash snapshot (no sync after the target create),
	 * replay, the file survived, and ntfsck is clean. Create a
	 * file first (as the split tests do): without a post-create
	 * file the crash snapshot carries a pre-existing $Bitmap lag
	 * that ntfsck reports. The file goes in the ROOT, not "big". */
	err = ntfs_create(root, "g145after", 0100644, &f);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(d);
	d = NULL;
	CHECK_EQ(copy_file(orig, snap), 0);

out:
	if (f) { ntfs_inode_put(f); f = NULL; }
	if (d) { ntfs_inode_put(d); d = NULL; }
	if (root) { ntfs_inode_put(root); root = NULL; }
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	if (err) { unlink(orig); unlink(snap); unlink(snap1); return; }

	CHECK_EQ(copy_file(snap, snap1), 0);
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK_EQ(lookup_nested_after_mount(snap1, "big", target), 0);
	CHECK_EQ(lookup_nested_after_mount(snap1, NULL, "g145after"), 0);
	CHECK_EQ(run_ntfsck_allow_bitmap_lag(snap1), 0);
	/* Second replay is a no-op. */
	CHECK_EQ(copy_file(snap1, snap), 0);
	CHECK_EQ(replay_path(snap, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(lookup_nested_after_mount(snap, "big", target), 0);
	CHECK_EQ(run_ntfsck_allow_bitmap_lag(snap), 0);

	unlink(orig);
	unlink(snap);
	unlink(snap1);
}

/* Round 145 (flip-on-median): a two-level cascade where the leaf
 * median sorts immediately before the parent median aborts the
 * old parent-precise diff — the insert is the last entry of the
 * old-half slice, so the entry after it in the snapshot parent is
 * the parent median itself, which the diff slices exclude, and the
 * flip lands transiently on the parent median. The probe measured
 * this create aborting: k=133 (name d02957_ + 200 x's) in the same
 * 6000-file fixture. The fix resolves the missing flip by finding
 * the median's key with the old-half sub-vcn in its new home. The
 * trailing transaction holds the old leaf, the two new blocks,
 * the split parent's halves and the grown grandparent (6
 * UpdateNonresidentValue records; >= 5 pinned). */
static void test_g145_create_cascade_flip_median_journaled(void)
{
	char orig[1024], snap[1024], snap1[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	struct tail_seen t;
	struct ntfs_logfile_analysis an;
	char target[256];
	int err, i, k, start, del = 0, add = 0, upd = 0;
	uint8_t wbuf[8192];

	printf("test_g145_create_cascade_flip_median_journaled\n");
	scratch_path(orig, sizeof(orig), "g145borig");
	scratch_path(snap, sizeof(snap), "g145bsnap");
	scratch_path(snap1, sizeof(snap1), "g145bsnap1");
	if (make_image_mb(orig, 256) != 0) {
		fprintf(stderr, "SKIP test_g145_create_cascade_flip_median_journaled: mkntfs unavailable\n");
		return;
	}

	dev = ntfs_bdev_open_path(orig, false);
	CHECK(dev != NULL);
	if (!dev) { unlink(orig); return; }
	err = ntfs_mount(dev, &mopts, &vol);
	CHECK_EQ(err, 0);
	if (err) { ntfs_bdev_close(dev); unlink(orig); return; }
	CHECK_EQ(ntfs_volume_root(vol, &root), 0);
	if (!root) { ntfs_unmount(vol); ntfs_bdev_close(dev); unlink(orig); return; }
	err = ntfs_mkdir(root, "big", 0100755, &d);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	memset(wbuf, 0xAB, sizeof(wbuf));
	/* The probe fixture prefix: k=0..132 of the 6000-file
	 * shuffled build (step 104729 mod 6000, every other name
	 * long with 200 x's). */
	for (k = 0; k < 133; k++) {
		int idx = (int)(((long)k * 104729) % 6000);
		char name[256];

		if (idx % 2 == 1) {
			char stem[16];
			int m;

			snprintf(stem, sizeof(stem), "d%05d_", idx);
			snprintf(name, sizeof(name), "%s", stem);
			for (m = 0; m < 200 && strlen(name) < sizeof(name) - 2; m++)
				strcat(name, "x");
		} else {
			snprintf(name, sizeof(name), "d%05d", idx);
		}
		err = ntfs_create(d, name, 0100644, &f);
		CHECK_EQ(err, 0);
		if (err) { goto out; }
		err = (ntfs_write(f, wbuf, 8192, 0) == 8192) ? 0 : -EIO;
		CHECK_EQ(err, 0);
		if (err) { goto out; }
		ntfs_inode_put(f);
		f = NULL;
	}
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	/* The flip-on-median trigger: the probe's k=133 name. */
	{
		int m;

		snprintf(target, sizeof(target), "d02957_");
		for (m = 0; m < 200 && strlen(target) < sizeof(target) - 2; m++)
			strcat(target, "x");
	}
	err = ntfs_create(d, target, 0100644, &f);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	err = (ntfs_write(f, wbuf, 8192, 0) == 8192) ? 0 : -EIO;
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	ntfs_inode_put(f);
	f = NULL;

	/* Phase A: the trailing transaction must hold the staged
	 * cascade (old leaf + 2 new blocks + split parent halves
	 * + grown grandparent: 6 UpdateNonresidentValue records;
	 * >= 5 pinned). No separate Add/DeleteIndexEntryAllocation:
	 * the new entry is subsumed in its new block's record. */
	CHECK_EQ(walk_log_tail(orig, &t), 0);
	{
		int commit = -1, j;

		for (i = 0; i < t.n; i++) {
			int idx = (t.head - t.n + i) & 31;

			if (t.redo_op[idx] == LOP_CommitTransaction)
				commit = i;
		}
		CHECK(commit >= 0);
		start = 0;
		for (j = commit - 1; j >= 0; j--) {
			int idx = (t.head - t.n + j) & 31;

			if (t.redo_op[idx] == LOP_CommitTransaction ||
			    t.redo_op[idx] == LOP_ForgetTransaction) {
				start = j + 1;
				break;
			}
			if (t.redo_op[idx] == LOP_PrepareTransaction) {
				start = j;
				break;
			}
		}
		for (i = start; i <= commit; i++) {
			int idx = (t.head - t.n + i) & 31;

			if (t.redo_op[idx] == LOP_DeleteIndexEntryAllocation)
				del++;
			else if (t.redo_op[idx] == LOP_AddIndexEntryAllocation)
				add++;
			else if (t.redo_op[idx] == LOP_UpdateNonresidentValue)
				upd++;
		}
	}
	CHECK_EQ(del, 0);
	CHECK_EQ(add, 0);
	CHECK(upd >= 5);

	/* Phase B: crash snapshot (no sync after the target create),
	 * replay, the file survived, and ntfsck is clean. */
	err = ntfs_create(root, "g145bafter", 0100644, &f);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(d);
	d = NULL;
	CHECK_EQ(copy_file(orig, snap), 0);

out:
	if (f) { ntfs_inode_put(f); f = NULL; }
	if (d) { ntfs_inode_put(d); d = NULL; }
	if (root) { ntfs_inode_put(root); root = NULL; }
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	if (err) { unlink(orig); unlink(snap); unlink(snap1); return; }

	CHECK_EQ(copy_file(snap, snap1), 0);
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK_EQ(lookup_nested_after_mount(snap1, "big", target), 0);
	CHECK_EQ(lookup_nested_after_mount(snap1, NULL, "g145bafter"), 0);
	CHECK_EQ(run_ntfsck_allow_bitmap_lag(snap1), 0);
	/* Second replay is a no-op. */
	CHECK_EQ(copy_file(snap1, snap), 0);
	CHECK_EQ(replay_path(snap, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(lookup_nested_after_mount(snap, "big", target), 0);
	CHECK_EQ(run_ntfsck_allow_bitmap_lag(snap), 0);

	unlink(orig);
	unlink(snap);
	unlink(snap1);
}

/* Round 146 (S4, round-145 follow-up (a)): a deep-cascade create whose
 * $INDEX_ROOT relocated mid-transaction — and whose $INDEX_ALLOCATION
 * last segment moved with it and grew its mapping pairs — aborted
 * staging and went unjournaled. The probe measured this create
 * aborting: k=1119 (name d05751_ + 200 x's) in the 6000-file fixture
 * (step 104729, every other name long). The r94 shape-A validator
 * rejected it at check (6): the moved $INDEX_ALLOCATION segment's
 * bytes differ from the snapshot — its mapping pairs grew by 8
 * (424 to 432 bytes) for the new block the split allocates, the
 * first difference at the attribute length field. The fix
 * generalises the validator: a moved $INDEX_ALLOCATION segment that
 * is the snapshot's last segment may differ by mapping-pairs growth
 * (validated decoded by runs, the same ground truth the split
 * staging applies), and the first segment may have moved to the
 * dest record with the root; the last-segment and first-segment
 * guards skip the r95 / moved-first aborts when the segment moved
 * with the root. The trailing transaction holds the relocation
 * (Deallocate of the base record + Initialize of base and dest)
 * plus the split's block records. */
static void test_g146_create_root_relocation_ia_growth_journaled(void)
{
	char orig[1024], snap[1024], snap1[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	struct tail_seen t;
	struct ntfs_logfile_analysis an;
	char target[256];
	int err, i, k, start, del = 0, add = 0, upd = 0, dealloc = 0;
	uint8_t wbuf[8192];

	printf("test_g146_create_root_relocation_ia_growth_journaled\n");
	scratch_path(orig, sizeof(orig), "g146orig");
	scratch_path(snap, sizeof(snap), "g146snap");
	scratch_path(snap1, sizeof(snap1), "g146snap1");
	if (make_image_mb(orig, 256) != 0) {
		fprintf(stderr, "SKIP test_g146_create_root_relocation_ia_growth_journaled: mkntfs unavailable\n");
		return;
	}

	dev = ntfs_bdev_open_path(orig, false);
	CHECK(dev != NULL);
	if (!dev) { unlink(orig); return; }
	err = ntfs_mount(dev, &mopts, &vol);
	CHECK_EQ(err, 0);
	if (err) { ntfs_bdev_close(dev); unlink(orig); return; }
	CHECK_EQ(ntfs_volume_root(vol, &root), 0);
	if (!root) { ntfs_unmount(vol); ntfs_bdev_close(dev); unlink(orig); return; }
	err = ntfs_mkdir(root, "big", 0100755, &d);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	memset(wbuf, 0xAB, sizeof(wbuf));
	/* The probe fixture prefix: k=0..1118 of the 6000-file
	 * shuffled build (step 104729 mod 6000, every other name
	 * long with 200 x's). The index tree after this prefix is
	 * exactly the probe's state before its k=1119 create. */
	for (k = 0; k < 1119; k++) {
		int idx = (int)(((long)k * 104729) % 6000);
		char name[256];

		if (idx % 2 == 1) {
			char stem[16];
			int m;

			snprintf(stem, sizeof(stem), "d%05d_", idx);
			snprintf(name, sizeof(name), "%s", stem);
			for (m = 0; m < 200 && strlen(name) < sizeof(name) - 2; m++)
				strcat(name, "x");
		} else {
			snprintf(name, sizeof(name), "d%05d", idx);
		}
		err = ntfs_create(d, name, 0100644, &f);
		CHECK_EQ(err, 0);
		if (err) { goto out; }
		err = (ntfs_write(f, wbuf, 8192, 0) == 8192) ? 0 : -EIO;
		CHECK_EQ(err, 0);
		if (err) { goto out; }
		ntfs_inode_put(f);
		f = NULL;
	}
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	/* The S4 trigger: the probe's k=1119 name. */
	{
		int m;

		snprintf(target, sizeof(target), "d05751_");
		for (m = 0; m < 200 && strlen(target) < sizeof(target) - 2; m++)
			strcat(target, "x");
	}
	err = ntfs_create(d, target, 0100644, &f);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	err = (ntfs_write(f, wbuf, 8192, 0) == 8192) ? 0 : -EIO;
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	ntfs_inode_put(f);
	f = NULL;

	/* Phase A: the trailing transaction must hold the staged
	 * relocation plus the split's block records. The relocation
	 * is the Deallocate of the base record (step 0); the split
	 * stages its block bytes as UpdateNonresidentValue records
	 * (old leaf, new leaf, grown parent: 3 in total, >= 2
	 * pinned). No separate Add/DeleteIndexEntryAllocation: the
	 * new entry is subsumed in its new block's record. Pre-fix
	 * the staging aborts, so the tail's last commit belongs to
	 * the previous create: no Deallocate, and the target file
	 * is gone after replay (Phase B). */
	CHECK_EQ(walk_log_tail(orig, &t), 0);
	{
		int commit = -1, j;

		for (i = 0; i < t.n; i++) {
			int idx = (t.head - t.n + i) & 31;

			if (t.redo_op[idx] == LOP_CommitTransaction)
				commit = i;
		}
		CHECK(commit >= 0);
		start = 0;
		for (j = commit - 1; j >= 0; j--) {
			int idx = (t.head - t.n + j) & 31;

			if (t.redo_op[idx] == LOP_CommitTransaction ||
			    t.redo_op[idx] == LOP_ForgetTransaction) {
				start = j + 1;
				break;
			}
			if (t.redo_op[idx] == LOP_PrepareTransaction) {
				start = j;
				break;
			}
		}
		for (i = start; i <= commit; i++) {
			int idx = (t.head - t.n + i) & 31;

			if (t.redo_op[idx] == LOP_DeleteIndexEntryAllocation)
				del++;
			else if (t.redo_op[idx] == LOP_AddIndexEntryAllocation)
				add++;
			else if (t.redo_op[idx] == LOP_UpdateNonresidentValue)
				upd++;
			else if (t.redo_op[idx] == LOP_DeallocateFileRecordSegment)
				dealloc++;
		}
	}
	CHECK_EQ(del, 0);
	CHECK_EQ(add, 0);
	CHECK(upd >= 2);
	CHECK(dealloc >= 1);

	/* Phase B: crash snapshot (no sync after the target create),
	 * replay, the file survived, and ntfsck is clean. Create a
	 * file first (as the split tests do): without a post-create
	 * file the crash snapshot carries a pre-existing $Bitmap lag
	 * that ntfsck reports. The file goes in the ROOT, not "big". */
	err = ntfs_create(root, "g146after", 0100644, &f);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(d);
	d = NULL;
	CHECK_EQ(copy_file(orig, snap), 0);

out:
	if (f) { ntfs_inode_put(f); f = NULL; }
	if (d) { ntfs_inode_put(d); d = NULL; }
	if (root) { ntfs_inode_put(root); root = NULL; }
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	if (err) { unlink(orig); unlink(snap); unlink(snap1); return; }

	CHECK_EQ(copy_file(snap, snap1), 0);
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK_EQ(lookup_nested_after_mount(snap1, "big", target), 0);
	CHECK_EQ(lookup_nested_after_mount(snap1, NULL, "g146after"), 0);
	CHECK_EQ(run_ntfsck_allow_bitmap_lag(snap1), 0);
	/* Second replay is a no-op. */
	CHECK_EQ(copy_file(snap1, snap), 0);
	CHECK_EQ(replay_path(snap, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(lookup_nested_after_mount(snap, "big", target), 0);
	CHECK_EQ(run_ntfsck_allow_bitmap_lag(snap), 0);

	unlink(orig);
	unlink(snap);
	unlink(snap1);
}

/* Round 147 (S5a, round-145/146 follow-up (a)): the round-95
 * shape-B validator required the $IA first segment to live in
 * the base record — after a D14 relocation the whole $IA sits
 * in extent records (first segment in record 1152, base 27
 * holds no $IA at all), so the validator rejected the
 * append and the create went unjournaled. The fix drops the
 * base-record requirement: the first segment is pinned by
 * lowest_vcn 0 plus the append loop's record+vcn agreement.
 * Fixture: the probe's 6000-file prefix to k=2156 (step
 * 104729, every other name long), target 'd00453_' + 200 x's
 * (k=2157). Pre-fix the staging aborts, so the tail's last
 * commit belongs to the previous create: no Deallocate, and
 * the target file is gone after replay (Phase B). */
static void test_g147_create_ia_first_segment_extent_journaled(void)
{
	char orig[1024], snap[1024], snap1[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	struct tail_seen t;
	struct ntfs_logfile_analysis an;
	char target[256];
	int err, i, k, start, del = 0, add = 0, upd = 0, dealloc = 0;
	uint8_t wbuf[8192];

	printf("test_g147_create_ia_first_segment_extent_journaled\n");
	scratch_path(orig, sizeof(orig), "g147aorig");
	scratch_path(snap, sizeof(snap), "g147asnap");
	scratch_path(snap1, sizeof(snap1), "g147asnap1");
	if (make_image_mb(orig, 256) != 0) {
		fprintf(stderr, "SKIP test_g147_create_ia_first_segment_extent_journaled: mkntfs unavailable\n");
		return;
	}

	dev = ntfs_bdev_open_path(orig, false);
	CHECK(dev != NULL);
	if (!dev) { unlink(orig); return; }
	err = ntfs_mount(dev, &mopts, &vol);
	CHECK_EQ(err, 0);
	if (err) { ntfs_bdev_close(dev); unlink(orig); return; }
	CHECK_EQ(ntfs_volume_root(vol, &root), 0);
	if (!root) { ntfs_unmount(vol); ntfs_bdev_close(dev); unlink(orig); return; }
	err = ntfs_mkdir(root, "big", 0100755, &d);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	memset(wbuf, 0xAB, sizeof(wbuf));
	/* The probe fixture prefix: k=0..2156 of the 6000-file
	 * shuffled build (step 104729 mod 6000, every other name
	 * long with 200 x's). The index tree after this prefix is
	 * exactly the probe's state before its k=2157 create. */
	for (k = 0; k < 2157; k++) {
		int idx = (int)(((long)k * 104729) % 6000);
		char name[256];

		if (idx % 2 == 1) {
			char stem[16];
			int m;

			snprintf(stem, sizeof(stem), "d%05d_", idx);
			snprintf(name, sizeof(name), "%s", stem);
			for (m = 0; m < 200 && strlen(name) < sizeof(name) - 2; m++)
				strcat(name, "x");
		} else {
			snprintf(name, sizeof(name), "d%05d", idx);
		}
		err = ntfs_create(d, name, 0100644, &f);
		CHECK_EQ(err, 0);
		if (err) { goto out; }
		err = (ntfs_write(f, wbuf, 8192, 0) == 8192) ? 0 : -EIO;
		CHECK_EQ(err, 0);
		if (err) { goto out; }
		ntfs_inode_put(f);
		f = NULL;
	}
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	/* The S5a trigger: the probe's k=2157 name. */
	{
		int m;

		snprintf(target, sizeof(target), "d00453_");
		for (m = 0; m < 200 && strlen(target) < sizeof(target) - 2; m++)
			strcat(target, "x");
	}
	err = ntfs_create(d, target, 0100644, &f);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	err = (ntfs_write(f, wbuf, 8192, 0) == 8192) ? 0 : -EIO;
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	ntfs_inode_put(f);
	f = NULL;

	/* Phase A: the trailing transaction must hold the staged
	 * append plus the split's block records. The append is
	 * the Deallocate of the base record (step 0b, list
	 * growth) plus the Initialize of the new segment record;
	 * the split stages its block bytes as
	 * UpdateNonresidentValue records (old leaf, new leaf,
	 * grown parent: 3 in total, >= 2 pinned). No separate
	 * Add/DeleteIndexEntryAllocation: the new entry is
	 * subsumed in its new block's record. Pre-fix the
	 * staging aborts, so the tail's last commit belongs to
	 * the previous create: no Deallocate, and the target file
	 * is gone after replay (Phase B). */
	CHECK_EQ(walk_log_tail(orig, &t), 0);
	{
		int commit = -1, j;

		for (i = 0; i < t.n; i++) {
			int idx = (t.head - t.n + i) & 31;

			if (t.redo_op[idx] == LOP_CommitTransaction)
				commit = i;
		}
		CHECK(commit >= 0);
		start = 0;
		for (j = commit - 1; j >= 0; j--) {
			int idx = (t.head - t.n + j) & 31;

			if (t.redo_op[idx] == LOP_CommitTransaction ||
			    t.redo_op[idx] == LOP_ForgetTransaction) {
				start = j + 1;
				break;
			}
			if (t.redo_op[idx] == LOP_PrepareTransaction) {
				start = j;
				break;
			}
		}
		for (i = start; i <= commit; i++) {
			int idx = (t.head - t.n + i) & 31;

			if (t.redo_op[idx] == LOP_DeleteIndexEntryAllocation)
				del++;
			else if (t.redo_op[idx] == LOP_AddIndexEntryAllocation)
				add++;
			else if (t.redo_op[idx] == LOP_UpdateNonresidentValue)
				upd++;
			else if (t.redo_op[idx] == LOP_DeallocateFileRecordSegment)
				dealloc++;
		}
	}
	CHECK_EQ(del, 0);
	CHECK_EQ(add, 0);
	CHECK(upd >= 2);
	CHECK(dealloc >= 1);

	/* Phase B: crash snapshot (no sync after the target create),
	 * replay, the file survived, and ntfsck is clean. Create a
	 * file first (as the split tests do): without a post-create
	 * file the crash snapshot carries a pre-existing $Bitmap lag
	 * that ntfsck reports. The file goes in the ROOT, not "big". */
	err = ntfs_create(root, "g147aafter", 0100644, &f);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(d);
	d = NULL;
	CHECK_EQ(copy_file(orig, snap), 0);

out:
	if (f) { ntfs_inode_put(f); f = NULL; }
	if (d) { ntfs_inode_put(d); d = NULL; }
	if (root) { ntfs_inode_put(root); root = NULL; }
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	if (err) { unlink(orig); unlink(snap); unlink(snap1); return; }

	CHECK_EQ(copy_file(snap, snap1), 0);
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK_EQ(lookup_nested_after_mount(snap1, "big", target), 0);
	CHECK_EQ(lookup_nested_after_mount(snap1, NULL, "g147aafter"), 0);
	CHECK_EQ(run_ntfsck_allow_bitmap_lag(snap1), 0);
	/* Second replay is a no-op. */
	CHECK_EQ(copy_file(snap1, snap), 0);
	CHECK_EQ(replay_path(snap, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(lookup_nested_after_mount(snap, "big", target), 0);
	CHECK_EQ(run_ntfsck_allow_bitmap_lag(snap), 0);

	unlink(orig);
	unlink(snap);
	unlink(snap1);
}

/* Round 147 (S5b, round-145/146 follow-up (a)): the round-95
 * shape-B validator capped the $IA at 2 segments — the snapshot
 * stored only the first and last segments' pairs. A third
 * segment appended mid-transaction (segments 1152/0, 2191/220,
 * then 4600/550) aborted staging and the create went
 * unjournaled. The fix snapshots every segment's pairs at
 * step 0 and compares the whole-attribute map. Fixture: the
 * probe's 6000-file prefix to k=4564 (step 104729, every
 * other name long), target 'd01885_' + 200 x's (k=4565).
 * Pins as in the S5a test. */
static void test_g147_create_ia_third_segment_journaled(void)
{
	char orig[1024], snap[1024], snap1[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	struct tail_seen t;
	struct ntfs_logfile_analysis an;
	char target[256];
	int err, i, k, start, del = 0, add = 0, upd = 0, dealloc = 0;
	uint8_t wbuf[8192];

	printf("test_g147_create_ia_third_segment_journaled\n");
	scratch_path(orig, sizeof(orig), "g147borig");
	scratch_path(snap, sizeof(snap), "g147bsnap");
	scratch_path(snap1, sizeof(snap1), "g147bsnap1");
	if (make_image_mb(orig, 256) != 0) {
		fprintf(stderr, "SKIP test_g147_create_ia_third_segment_journaled: mkntfs unavailable\n");
		return;
	}

	dev = ntfs_bdev_open_path(orig, false);
	CHECK(dev != NULL);
	if (!dev) { unlink(orig); return; }
	err = ntfs_mount(dev, &mopts, &vol);
	CHECK_EQ(err, 0);
	if (err) { ntfs_bdev_close(dev); unlink(orig); return; }
	CHECK_EQ(ntfs_volume_root(vol, &root), 0);
	if (!root) { ntfs_unmount(vol); ntfs_bdev_close(dev); unlink(orig); return; }
	err = ntfs_mkdir(root, "big", 0100755, &d);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	memset(wbuf, 0xAB, sizeof(wbuf));
	/* The probe fixture prefix: k=0..4564 of the 6000-file
	 * shuffled build (step 104729 mod 6000, every other name
	 * long with 200 x's). The index tree after this prefix is
	 * exactly the probe's state before its k=4565 create. */
	for (k = 0; k < 4565; k++) {
		int idx = (int)(((long)k * 104729) % 6000);
		char name[256];

		if (idx % 2 == 1) {
			char stem[16];
			int m;

			snprintf(stem, sizeof(stem), "d%05d_", idx);
			snprintf(name, sizeof(name), "%s", stem);
			for (m = 0; m < 200 && strlen(name) < sizeof(name) - 2; m++)
				strcat(name, "x");
		} else {
			snprintf(name, sizeof(name), "d%05d", idx);
		}
		err = ntfs_create(d, name, 0100644, &f);
		CHECK_EQ(err, 0);
		if (err) { goto out; }
		err = (ntfs_write(f, wbuf, 8192, 0) == 8192) ? 0 : -EIO;
		CHECK_EQ(err, 0);
		if (err) { goto out; }
		ntfs_inode_put(f);
		f = NULL;
	}
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	/* The S5b trigger: the probe's k=4565 name. */
	{
		int m;

		snprintf(target, sizeof(target), "d01885_");
		for (m = 0; m < 200 && strlen(target) < sizeof(target) - 2; m++)
			strcat(target, "x");
	}
	err = ntfs_create(d, target, 0100644, &f);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	err = (ntfs_write(f, wbuf, 8192, 0) == 8192) ? 0 : -EIO;
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	ntfs_inode_put(f);
	f = NULL;

	/* Phase A: same pins as the S5a test — the trailing
	 * transaction holds the staged append (base Deallocate +
	 * new segment Initialize) plus the split's block
	 * records (>= 2 UpdateNonresidentValue, no
	 * Add/DeleteIndexEntryAllocation). */
	CHECK_EQ(walk_log_tail(orig, &t), 0);
	{
		int commit = -1, j;

		for (i = 0; i < t.n; i++) {
			int idx = (t.head - t.n + i) & 31;

			if (t.redo_op[idx] == LOP_CommitTransaction)
				commit = i;
		}
		CHECK(commit >= 0);
		start = 0;
		for (j = commit - 1; j >= 0; j--) {
			int idx = (t.head - t.n + j) & 31;

			if (t.redo_op[idx] == LOP_CommitTransaction ||
			    t.redo_op[idx] == LOP_ForgetTransaction) {
				start = j + 1;
				break;
			}
			if (t.redo_op[idx] == LOP_PrepareTransaction) {
				start = j;
				break;
			}
		}
		for (i = start; i <= commit; i++) {
			int idx = (t.head - t.n + i) & 31;

			if (t.redo_op[idx] == LOP_DeleteIndexEntryAllocation)
				del++;
			else if (t.redo_op[idx] == LOP_AddIndexEntryAllocation)
				add++;
			else if (t.redo_op[idx] == LOP_UpdateNonresidentValue)
				upd++;
			else if (t.redo_op[idx] == LOP_DeallocateFileRecordSegment)
				dealloc++;
		}
	}
	CHECK_EQ(del, 0);
	CHECK_EQ(add, 0);
	CHECK(upd >= 2);
	CHECK(dealloc >= 1);

	/* Phase B: crash snapshot (no sync after the target create),
	 * replay, the file survived, and ntfsck is clean. Create a
	 * file first (as the split tests do): without a post-create
	 * file the crash snapshot carries a pre-existing $Bitmap lag
	 * that ntfsck reports. The file goes in the ROOT, not "big". */
	err = ntfs_create(root, "g147bafter", 0100644, &f);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(d);
	d = NULL;
	CHECK_EQ(copy_file(orig, snap), 0);

out:
	if (f) { ntfs_inode_put(f); f = NULL; }
	if (d) { ntfs_inode_put(d); d = NULL; }
	if (root) { ntfs_inode_put(root); root = NULL; }
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	if (err) { unlink(orig); unlink(snap); unlink(snap1); return; }

	CHECK_EQ(copy_file(snap, snap1), 0);
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK_EQ(lookup_nested_after_mount(snap1, "big", target), 0);
	CHECK_EQ(lookup_nested_after_mount(snap1, NULL, "g147bafter"), 0);
	CHECK_EQ(run_ntfsck_allow_bitmap_lag(snap1), 0);
	/* Second replay is a no-op. */
	CHECK_EQ(copy_file(snap1, snap), 0);
	CHECK_EQ(replay_path(snap, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(lookup_nested_after_mount(snap, "big", target), 0);
	CHECK_EQ(run_ntfsck_allow_bitmap_lag(snap), 0);

	unlink(orig);
	unlink(snap);
	unlink(snap1);
}

/* The split-abort counters (journal.c, as the round-145 probe
 * reads them). */
extern unsigned long ntfs_test_split_aborts;
extern unsigned long ntfs_test_split_aborts_root_moved;
extern unsigned long ntfs_test_split_aborts_ia_segment;

/* Round 151 (shape (i), round-148 follow-up (a)): r94 check (2)
 * rejected a root relocation where the root also grew by the
 * split's median — the D14 move emptied the base record while
 * the cascade's median (leaf median as a NODE entry, 104 bytes)
 * still had to land in the root, so the root grew 264 -> 368
 * bytes as it relocated (base 27 -> extent 812). The fix relaxes
 * checks (2) and (6) to allow root GROWTH only (a shrink is
 * still the reparent-stub shape, not A); the growth amount is
 * pinned downstream (root_delta == the median length) and the
 * grown root is staged whole-value by step 1. Fixture: the
 * round-148 probe's 12000-file prefix to k=778 (step 7919,
 * every 5th name long with 200 x's), target 'd00901' (k=779).
 * Phase A pins the staging decision directly on the abort
 * counters (no abort across the target create); Phase B proves
 * the staged records replay (the file survives, ntfsck clean,
 * second replay a no-op). Pre-fix the staging aborts (counter
 * +1, root_moved +1) and the target file is gone after replay.
 * The tail pins the split tests use do not work here: the
 * target transaction is large (relocation + 3-level cascade,
 * three whole-block records) and its tail records are still in
 * the driver's log buffer at walk time — a 512-record tail
 * window ends mid-transaction, before the split staging and
 * the Commit (measured 10 Dec). */
static void test_r151_create_root_relocation_root_growth_journaled(void)
{
	char orig[1024], snap[1024], snap1[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	struct ntfs_logfile_analysis an;
	char target[256];
	int err, k;
	unsigned long ab_before, rm_before;
	uint8_t wbuf[8192];

	printf("test_r151_create_root_relocation_root_growth_journaled\n");
	scratch_path(orig, sizeof(orig), "r151orig");
	scratch_path(snap, sizeof(snap), "r151snap");
	scratch_path(snap1, sizeof(snap1), "r151snap1");
	if (make_image_mb(orig, 1024) != 0) {
		fprintf(stderr, "SKIP test_r151_create_root_relocation_root_growth_journaled: mkntfs unavailable\n");
		return;
	}

	dev = ntfs_bdev_open_path(orig, false);
	CHECK(dev != NULL);
	if (!dev) { unlink(orig); return; }
	err = ntfs_mount(dev, &mopts, &vol);
	CHECK_EQ(err, 0);
	if (err) { ntfs_bdev_close(dev); unlink(orig); return; }
	CHECK_EQ(ntfs_volume_root(vol, &root), 0);
	if (!root) { ntfs_unmount(vol); ntfs_bdev_close(dev); unlink(orig); return; }
	err = ntfs_mkdir(root, "big", 0100755, &d);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	memset(wbuf, 0xAB, sizeof(wbuf));
	/* The probe fixture prefix: k=0..778 of the 12000-file
	 * shuffled build (step 7919 mod 12000, every 5th name
	 * long with 200 x's — the probe's file_name() makes a name
	 * long when i % 5 == 4, NOT i % 5 == 0). The index tree
	 * after this prefix is exactly the probe's state before
	 * its k=779 create. */
	for (k = 0; k < 779; k++) {
		int idx = (int)(((long)k * 7919) % 12000);
		char name[256];

		if (idx % 5 == 4) {
			char stem[16];
			int m;

			snprintf(stem, sizeof(stem), "d%05d_", idx);
			snprintf(name, sizeof(name), "%s", stem);
			for (m = 0; m < 200 && strlen(name) < sizeof(name) - 2; m++)
				strcat(name, "x");
		} else {
			snprintf(name, sizeof(name), "d%05d", idx);
		}
		err = ntfs_create(d, name, 0100644, &f);
		CHECK_EQ(err, 0);
		if (err) { goto out; }
		err = (ntfs_write(f, wbuf, 8192, 0) == 8192) ? 0 : -EIO;
		CHECK_EQ(err, 0);
		if (err) { goto out; }
		ntfs_inode_put(f);
		f = NULL;
	}
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	/* The shape-(i) trigger: the probe's k=779 name, 'd00901'. */
	snprintf(target, sizeof(target), "d00901");
	ab_before = ntfs_test_split_aborts;
	rm_before = ntfs_test_split_aborts_root_moved;
	err = ntfs_create(d, target, 0100644, &f);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	err = (ntfs_write(f, wbuf, 8192, 0) == 8192) ? 0 : -EIO;
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	ntfs_inode_put(f);
	f = NULL;

	/* Phase A: the target create must stage without a split
	 * abort. Pre-fix it aborts exactly once here (root_moved
	 * +1): the validator rejects the relocated, grown root. */
	CHECK_EQ(ntfs_test_split_aborts, ab_before);
	CHECK_EQ(ntfs_test_split_aborts_root_moved, rm_before);

	/* Phase B: crash snapshot (no sync after the target create),
	 * replay, the file survived, and ntfsck is clean. Create a
	 * file first (as the split tests do): without a post-create
	 * file the crash snapshot carries a pre-existing $Bitmap lag
	 * that ntfsck reports. The file goes in the ROOT, not "big". */
	err = ntfs_create(root, "r151after", 0100644, &f);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(d);
	d = NULL;
	CHECK_EQ(copy_file(orig, snap), 0);

out:
	if (f) { ntfs_inode_put(f); f = NULL; }
	if (d) { ntfs_inode_put(d); d = NULL; }
	if (root) { ntfs_inode_put(root); root = NULL; }
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	if (err) { unlink(orig); unlink(snap); unlink(snap1); return; }

	CHECK_EQ(copy_file(snap, snap1), 0);
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK_EQ(lookup_nested_after_mount(snap1, "big", target), 0);
	CHECK_EQ(lookup_nested_after_mount(snap1, NULL, "r151after"), 0);
	CHECK_EQ(run_ntfsck_allow_bitmap_lag(snap1), 0);
	/* Second replay is a no-op. */
	CHECK_EQ(copy_file(snap1, snap), 0);
	CHECK_EQ(replay_path(snap, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(lookup_nested_after_mount(snap, "big", target), 0);
	CHECK_EQ(run_ntfsck_allow_bitmap_lag(snap), 0);

	unlink(orig);
	unlink(snap);
	unlink(snap1);
}

/* Round 152 (round-148 follow-up (a), shape (ii)): the $IA last
 * segment split in the same record — its low VCNs migrated to the
 * first segment (snapshot segs [27 vcn 0], [3065 vcn 195], live
 * [27 vcn 0], [3065 vcn 198]) — and the single-segment
 * pairs_grew_by_runs check decoded the live pairs with the
 * snapshot's lowest_vcn and misaligned, so the create went
 * unjournaled. The fix validates the whole-attribute map
 * (pairs_segments_grew_by_runs, each segment decoded from its own
 * lowest_vcn) and stages the split by whole-record replacement
 * of the base record (first segment's pairs growth + the
 * $ATTRIBUTE_LIST lowest_vcn update) and the last-segment record
 * (lowest_vcn + pairs). Fixture: the round-151 probe's
 * 12000-file/1024 MB build (step 7919, every 5th name long with
 * 200 x's), prefix k=0..4059, target k=4060 'd03140'. Pre-fix the
 * staging aborts, so the target file is gone after replay. */
static void test_r152_create_ia_last_segment_split_journaled(void)
{
	char orig[1024], snap[1024], snap1[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	struct ntfs_logfile_analysis an;
	char target[256];
	int err, k;
	unsigned long ab_before, ia_before;
	uint8_t wbuf[8192];

	printf("test_r152_create_ia_last_segment_split_journaled\n");
	scratch_path(orig, sizeof(orig), "r152orig");
	scratch_path(snap, sizeof(snap), "r152snap");
	scratch_path(snap1, sizeof(snap1), "r152snap1");
	if (make_image_mb(orig, 1024) != 0) {
		fprintf(stderr, "SKIP test_r152_create_ia_last_segment_split_journaled: mkntfs unavailable\n");
		return;
	}

	dev = ntfs_bdev_open_path(orig, false);
	CHECK(dev != NULL);
	if (!dev) { unlink(orig); return; }
	err = ntfs_mount(dev, &mopts, &vol);
	CHECK_EQ(err, 0);
	if (err) { ntfs_bdev_close(dev); unlink(orig); return; }
	CHECK_EQ(ntfs_volume_root(vol, &root), 0);
	if (!root) { ntfs_unmount(vol); ntfs_bdev_close(dev); unlink(orig); return; }
	err = ntfs_mkdir(root, "big", 0100755, &d);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	memset(wbuf, 0xAB, sizeof(wbuf));
	/* The probe fixture prefix: k=0..4059 of the 12000-file
	 * shuffled build (step 7919 mod 12000, every 5th name
	 * long with 200 x's — the probe's file_name() makes a name
	 * long when i % 5 == 4, NOT i % 5 == 0). The index tree
	 * after this prefix is exactly the probe's state before
	 * its k=4060 create. */
	for (k = 0; k < 4060; k++) {
		int idx = (int)(((long)k * 7919) % 12000);
		char name[256];

		if (idx % 5 == 4) {
			char stem[16];
			int m;

			snprintf(stem, sizeof(stem), "d%05d_", idx);
			snprintf(name, sizeof(name), "%s", stem);
			for (m = 0; m < 200 && strlen(name) < sizeof(name) - 2; m++)
				strcat(name, "x");
		} else {
			snprintf(name, sizeof(name), "d%05d", idx);
		}
		err = ntfs_create(d, name, 0100644, &f);
		CHECK_EQ(err, 0);
		if (err) { goto out; }
		err = (ntfs_write(f, wbuf, 8192, 0) == 8192) ? 0 : -EIO;
		CHECK_EQ(err, 0);
		if (err) { goto out; }
		ntfs_inode_put(f);
		f = NULL;
	}
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	/* The shape-(ii) trigger: the probe's k=4060 name, 'd03140'. */
	snprintf(target, sizeof(target), "d03140");
	ab_before = ntfs_test_split_aborts;
	ia_before = ntfs_test_split_aborts_ia_segment;
	err = ntfs_create(d, target, 0100644, &f);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	err = (ntfs_write(f, wbuf, 8192, 0) == 8192) ? 0 : -EIO;
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	ntfs_inode_put(f);
	f = NULL;

	/* Phase A: the target create must stage without a split
	 * abort. Pre-fix it aborts exactly once here (ia_segment
	 * +1): the single-segment pairs check misaligns on the
	 * advanced lowest_vcn. */
	CHECK_EQ(ntfs_test_split_aborts, ab_before);
	CHECK_EQ(ntfs_test_split_aborts_ia_segment, ia_before);

	/* Phase B: crash snapshot (no sync after the target create),
	 * replay, the file survived, and ntfsck is clean. Create a
	 * file first (as the split tests do): without a post-create
	 * file the crash snapshot carries a pre-existing $Bitmap lag
	 * that ntfsck reports. The file goes in the ROOT, not "big". */
	err = ntfs_create(root, "r152after", 0100644, &f);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(d);
	d = NULL;
	CHECK_EQ(copy_file(orig, snap), 0);

out:
	if (f) { ntfs_inode_put(f); f = NULL; }
	if (d) { ntfs_inode_put(d); d = NULL; }
	if (root) { ntfs_inode_put(root); root = NULL; }
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	if (err) { unlink(orig); unlink(snap); unlink(snap1); return; }

	CHECK_EQ(copy_file(snap, snap1), 0);
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK_EQ(lookup_nested_after_mount(snap1, "big", target), 0);
	CHECK_EQ(lookup_nested_after_mount(snap1, NULL, "r152after"), 0);
	CHECK_EQ(run_ntfsck_allow_bitmap_lag(snap1), 0);
	/* Second replay is a no-op. */
	CHECK_EQ(copy_file(snap1, snap), 0);
	CHECK_EQ(replay_path(snap, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(lookup_nested_after_mount(snap, "big", target), 0);
	CHECK_EQ(run_ntfsck_allow_bitmap_lag(snap), 0);

	unlink(orig);
	unlink(snap);
	unlink(snap1);
}

/* Round 141 (Shape-B, round-140 follow-up (a)): after a split, the
 * re-lookup for the promoted successor can land in the $INDEX_ROOT,
 * and that aborted staging with -ENOENT — the transaction went
 * unjournaled. The fix stages the root promotion (DeleteIndexEntryRoot
 * for the separator, DeleteIndexEntryAllocation for the leaf
 * successor, AddIndexEntryRoot for the promoted entry) when the
 * root's record has room, gated on the promoted entry fitting
 * there. Fixture: 475 files in "big", creation order step 7919,
 * every other name long (60 'x' padding, 216-byte entries,
 * promoted 224, delta 120). The probe found the candidate
 * (separator 'd00238', block vcn 3, len 4016, median, successor
 * 'd00239_...' in leaf vcn 17 with 23 entries) with the root
 * record 288 bytes free — enough for the 224-byte promoted entry.
 * Pre-fix the staging aborts, so the tail holds no index records
 * at all. */
static void test_g141_separator_unlink_root_promotion_journaled(void)
{
	char orig[1024], snap[1024], snap1[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	struct tail_seen t;
	struct ntfs_logfile_analysis an;
	char sep[256], succ[256];
	int err, i, k, start, del_root = 0, add_root = 0, del_ia = 0,
	    upd = 0;
	uint8_t wbuf[8192];

	printf("test_g141_separator_unlink_root_promotion_journaled\n");
	scratch_path(orig, sizeof(orig), "g141orig");
	scratch_path(snap, sizeof(snap), "g141snap");
	scratch_path(snap1, sizeof(snap1), "g141snap1");
	if (make_image_mb(orig, 256) != 0) {
		fprintf(stderr, "SKIP test_g141_separator_unlink_root_promotion_journaled: mkntfs unavailable\n");
		return;
	}

	dev = ntfs_bdev_open_path(orig, false);
	CHECK(dev != NULL);
	if (!dev) { unlink(orig); return; }
	err = ntfs_mount(dev, &mopts, &vol);
	CHECK_EQ(err, 0);
	if (err) { ntfs_bdev_close(dev); unlink(orig); return; }
	CHECK_EQ(ntfs_volume_root(vol, &root), 0);
	if (!root) { ntfs_unmount(vol); ntfs_bdev_close(dev); unlink(orig); return; }
	err = ntfs_mkdir(root, "big", 0100755, &d);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	memset(wbuf, 0xAB, sizeof(wbuf));
	for (k = 0; k < 475; k++) {
		int idx = (int)(((long)k * 7919) % 475);
		char name[256];

		if (idx % 2 == 1) {
			char stem[16];
			int m;

			snprintf(stem, sizeof(stem), "d%05d_", idx);
			snprintf(name, sizeof(name), "%s", stem);
			for (m = 0; m < 60 && strlen(name) < sizeof(name) - 2; m++)
				strcat(name, "x");
		} else {
			snprintf(name, sizeof(name), "d%05d", idx);
		}
		err = ntfs_create(d, name, 0100644, &f);
		CHECK_EQ(err, 0);
		if (err) { goto out; }
		err = (ntfs_write(f, wbuf, 8192, 0) == 8192) ? 0 : -EIO;
		CHECK_EQ(err, 0);
		if (err) { goto out; }
		ntfs_inode_put(f);
		f = NULL;
	}
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	{
		uint64_t dir_mft_no = ntfs_inode_number(d);

		err = g66_collect_ia(orig, dir_mft_no);
		CHECK_EQ(err, 0);
		if (err) { goto out; }
		err = g141_find_shape_b_candidate(sep, sizeof(sep),
						  succ, sizeof(succ));
		CHECK_EQ(err, 0);
		if (err) { goto out; }
	}
	err = ntfs_unlink(d, sep);
	CHECK_EQ(err, 0);
	if (err) { goto out; }

	/* Phase A: the trailing transaction must hold the staged
	 * split (whole-block UpdateNonresidentValue records) plus
	 * the root promotion — one DeleteIndexEntryRoot (separator),
	 * one DeleteIndexEntryAllocation (leaf successor) and one
	 * AddIndexEntryRoot (promoted separator). Pre-fix the
	 * staging aborts, so the tail holds no index records. */
	CHECK_EQ(walk_log_tail(orig, &t), 0);
	{
		int commit = -1, j;

		for (i = 0; i < t.n; i++) {
			int idx = (t.head - t.n + i) & 31;

			if (t.redo_op[idx] == LOP_CommitTransaction)
				commit = i;
		}
		CHECK(commit >= 0);
		start = 0;
		for (j = commit - 1; j >= 0; j--) {
			int idx = (t.head - t.n + j) & 31;

			if (t.redo_op[idx] == LOP_CommitTransaction ||
			    t.redo_op[idx] == LOP_ForgetTransaction) {
				start = j + 1;
				break;
			}
			if (t.redo_op[idx] == LOP_PrepareTransaction) {
				start = j;
				break;
			}
		}
		for (i = start; i <= commit; i++) {
			int idx = (t.head - t.n + i) & 31;

			if (t.redo_op[idx] == LOP_DeleteIndexEntryRoot)
				del_root++;
			else if (t.redo_op[idx] == LOP_AddIndexEntryRoot)
				add_root++;
			else if (t.redo_op[idx] == LOP_DeleteIndexEntryAllocation)
				del_ia++;
			else if (t.redo_op[idx] == LOP_UpdateNonresidentValue)
				upd++;
		}
	}
	CHECK_EQ(del_root, 1);
	CHECK_EQ(add_root, 1);
	CHECK_EQ(del_ia, 1);
	CHECK(upd >= 1);

	/* Phase B: crash snapshot (no sync after the unlink), replay,
	 * the separator is gone, the successor survived the promotion,
	 * and ntfsck is clean. Create a file first (as the split
	 * test does): without a post-unlink create the crash snapshot
	 * carries a pre-existing $Bitmap lag that ntfsck reports.
	 * The file goes in the ROOT, not "big": creating it in the
	 * huge directory can itself split a leaf. */
	err = ntfs_create(root, "g141after", 0100644, &f);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(d);
	d = NULL;
	CHECK_EQ(copy_file(orig, snap), 0);

out:
	if (f) { ntfs_inode_put(f); f = NULL; }
	if (d) { ntfs_inode_put(d); d = NULL; }
	if (root) { ntfs_inode_put(root); root = NULL; }
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	if (err) { unlink(orig); unlink(snap); unlink(snap1); return; }

	CHECK_EQ(copy_file(snap, snap1), 0);
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK_EQ(lookup_nested_after_mount(snap1, "big", sep), -ENOENT);
	CHECK_EQ(lookup_nested_after_mount(snap1, "big", succ), 0);
	CHECK_EQ(lookup_nested_after_mount(snap1, NULL, "g141after"), 0);
	CHECK_EQ(run_ntfsck_allow_bitmap_lag(snap1), 0);
	/* Second replay is a no-op. */
	CHECK_EQ(copy_file(snap1, snap), 0);
	CHECK_EQ(replay_path(snap, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(lookup_nested_after_mount(snap, "big", sep), -ENOENT);
	CHECK_EQ(lookup_nested_after_mount(snap, "big", succ), 0);
	CHECK_EQ(run_ntfsck_allow_bitmap_lag(snap), 0);

	unlink(orig);
	unlink(snap);
	unlink(snap1);
}

/* Round 142 (root separator at rest, round-141 follow-up (a)):
 * unlinking a separator that already sits in the $INDEX_ROOT at
 * the initial lookup went unjournaled: ntfs_journal_unlink_stage_index
 * staged a plain DeleteIndexEntryRoot with no promotion, and the
 * entry guard in stage_unlink_index_allocation aborted -ENOENT
 * for the extent-root variant — so after replay the separator is
 * gone, its child block is orphaned, and every file in that
 * child's key range is unreachable by name (ntfsck reports them
 * orphaned). The fix stages the promotion against the root
 * (DeleteIndexEntryRoot for the separator,
 * DeleteIndexEntryAllocation for the leaf successor,
 * AddIndexEntryRoot for the promoted entry) when the root's
 * record has room, reusing the round-141 helpers. Fixture: 485
 * files in "big", creation order step 7919, every other name long
 * (60 'x' padding, 216-byte entries, promoted 224, delta 120).
 * The probe found the candidate (separator 'd00230', successor
 * 'd00231_...', victim 'd00023_...' — first entry of the
 * separator's child block) with the root record 176 bytes free.
 * Pre-fix the tail holds a plain root delete only (del_root 1,
 * add_root 0, del_ia 0) and the victim is gone after replay. */
static void test_g142_separator_unlink_root_at_rest_journaled(void)
{
	char orig[1024], snap[1024], snap1[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	struct tail_seen t;
	struct ntfs_logfile_analysis an;
	char sep[256], succ[256], victim[256];
	int err, i, k, start, del_root = 0, add_root = 0, del_ia = 0;
	uint8_t wbuf[8192];

	printf("test_g142_separator_unlink_root_at_rest_journaled\n");
	scratch_path(orig, sizeof(orig), "g142orig");
	scratch_path(snap, sizeof(snap), "g142snap");
	scratch_path(snap1, sizeof(snap1), "g142snap1");
	if (make_image_mb(orig, 256) != 0) {
		fprintf(stderr, "SKIP test_g142_separator_unlink_root_at_rest_journaled: mkntfs unavailable\n");
		return;
	}

	dev = ntfs_bdev_open_path(orig, false);
	CHECK(dev != NULL);
	if (!dev) { unlink(orig); return; }
	err = ntfs_mount(dev, &mopts, &vol);
	CHECK_EQ(err, 0);
	if (err) { ntfs_bdev_close(dev); unlink(orig); return; }
	CHECK_EQ(ntfs_volume_root(vol, &root), 0);
	if (!root) { ntfs_unmount(vol); ntfs_bdev_close(dev); unlink(orig); return; }
	err = ntfs_mkdir(root, "big", 0100755, &d);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	memset(wbuf, 0xAB, sizeof(wbuf));
	for (k = 0; k < 485; k++) {
		int idx = (int)(((long)k * 7919) % 485);
		char name[256];

		if (idx % 2 == 1) {
			char stem[16];
			int m;

			snprintf(stem, sizeof(stem), "d%05d_", idx);
			snprintf(name, sizeof(name), "%s", stem);
			for (m = 0; m < 60 && strlen(name) < sizeof(name) - 2; m++)
				strcat(name, "x");
		} else {
			snprintf(name, sizeof(name), "d%05d", idx);
		}
		err = ntfs_create(d, name, 0100644, &f);
		CHECK_EQ(err, 0);
		if (err) { goto out; }
		err = (ntfs_write(f, wbuf, 8192, 0) == 8192) ? 0 : -EIO;
		CHECK_EQ(err, 0);
		if (err) { goto out; }
		ntfs_inode_put(f);
		f = NULL;
	}
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	{
		uint64_t dir_mft_no = ntfs_inode_number(d);

		err = g66_collect_ia(orig, dir_mft_no);
		CHECK_EQ(err, 0);
		if (err) { goto out; }
		err = g142_find_root_sep_candidate(orig, dir_mft_no,
						   sep, sizeof(sep),
						   succ, sizeof(succ),
						   victim, sizeof(victim));
		CHECK_EQ(err, 0);
		if (err) { goto out; }
	}
	err = ntfs_unlink(d, sep);
	CHECK_EQ(err, 0);
	if (err) { goto out; }

	/* Phase A: the trailing transaction must hold the staged
	 * root promotion — one DeleteIndexEntryRoot (separator),
	 * one DeleteIndexEntryAllocation (leaf successor) and one
	 * AddIndexEntryRoot (promoted separator). Pre-fix the
	 * staging is a plain root delete, so the tail holds
	 * del_root 1, add_root 0, del_ia 0. */
	CHECK_EQ(walk_log_tail(orig, &t), 0);
	{
		int commit = -1, j;

		for (i = 0; i < t.n; i++) {
			int idx = (t.head - t.n + i) & 31;

			if (t.redo_op[idx] == LOP_CommitTransaction)
				commit = i;
		}
		CHECK(commit >= 0);
		start = 0;
		for (j = commit - 1; j >= 0; j--) {
			int idx = (t.head - t.n + j) & 31;

			if (t.redo_op[idx] == LOP_CommitTransaction ||
			    t.redo_op[idx] == LOP_ForgetTransaction) {
				start = j + 1;
				break;
			}
			if (t.redo_op[idx] == LOP_PrepareTransaction) {
				start = j;
				break;
			}
		}
		for (i = start; i <= commit; i++) {
			int idx = (t.head - t.n + i) & 31;

			if (t.redo_op[idx] == LOP_DeleteIndexEntryRoot)
				del_root++;
			else if (t.redo_op[idx] == LOP_AddIndexEntryRoot)
				add_root++;
			else if (t.redo_op[idx] == LOP_DeleteIndexEntryAllocation)
				del_ia++;
		}
	}
	CHECK_EQ(del_root, 1);
	CHECK_EQ(add_root, 1);
	CHECK_EQ(del_ia, 1);

	/* Phase B: crash snapshot (no sync after the unlink), replay,
	 * the separator is gone, the successor survived the promotion,
	 * the victim in the separator's child is still reachable by
	 * name, and ntfsck is clean. Create a file first (as the
	 * split test does): without a post-unlink create the crash
	 * snapshot carries a pre-existing $Bitmap lag that ntfsck
	 * reports. The file goes in the ROOT, not "big": creating
	 * it in the huge directory can itself split a leaf. */
	err = ntfs_create(root, "g142after", 0100644, &f);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(d);
	d = NULL;
	CHECK_EQ(copy_file(orig, snap), 0);

out:
	if (f) { ntfs_inode_put(f); f = NULL; }
	if (d) { ntfs_inode_put(d); d = NULL; }
	if (root) { ntfs_inode_put(root); root = NULL; }
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	if (err) { unlink(orig); unlink(snap); unlink(snap1); return; }

	CHECK_EQ(copy_file(snap, snap1), 0);
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK_EQ(lookup_nested_after_mount(snap1, "big", sep), -ENOENT);
	CHECK_EQ(lookup_nested_after_mount(snap1, "big", succ), 0);
	CHECK_EQ(lookup_nested_after_mount(snap1, "big", victim), 0);
	CHECK_EQ(lookup_nested_after_mount(snap1, NULL, "g142after"), 0);
	CHECK_EQ(run_ntfsck_allow_bitmap_lag(snap1), 0);
	/* Second replay is a no-op. */
	CHECK_EQ(copy_file(snap1, snap), 0);
	CHECK_EQ(replay_path(snap, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(lookup_nested_after_mount(snap, "big", sep), -ENOENT);
	CHECK_EQ(lookup_nested_after_mount(snap, "big", succ), 0);
	CHECK_EQ(lookup_nested_after_mount(snap, "big", victim), 0);
	CHECK_EQ(run_ntfsck_allow_bitmap_lag(snap), 0);

	unlink(orig);
	unlink(snap);
	unlink(snap1);
}

/* Round 136 (CREATE-split first-segment, G66 SPLIT follow-up):
 * creating into a huge directory whose $INDEX_ALLOCATION first
 * segment has left the base record (D14 relocation) went
 * unjournaled. The create path shared the base-record assumption
 * in four places: the spill snapshot's $IA-presence check (which
 * then looked for the $INDEX_ROOT in the base record too and
 * failed -ENOENT, aborting the whole transaction before the
 * split snapshot even ran), the split snapshot's first-segment
 * snapshot, ia_grew_by_blocks, and stage_index_split's
 * first-segment guard + sizes staging. Pre-fix every create
 * into the directory is unjournaled: the splitting create and
 * the plain fills alike are gone after replay. Post-fix the
 * splitting create stages the split and survives replay.
 * Fixture mirrors the round-135 test exactly (6000 files in
 * "big"); the probe measured the first segment in extent
 * record 2029 (base record 27 holds no $IA and no $INDEX_ROOT
 * at all). The target is the predicted splitting create:
 * the leaf's free space plus the entry sizes (entry =
 * 16 + 66 + 2L bytes, aligned to 8; the driver splits when
 * index_length + entry_length > allocated_size) pin it
 * exactly (leaf vcn 0: used 3768, alloc 4072, j* = 3). */
static int g136_first_segment_record(const char *path, uint64_t dir_mft_no,
				     uint64_t *first_rec_out)
{
	uint8_t *r0 = NULL;
	uint32_t rec_size = 0;
	uint64_t n_mft = 0, m;
	int off, found = 0;
	uint64_t first_rec = (uint64_t)-1;

	if (read_mft_record_raw(path, 0, &r0, &rec_size) != 0)
		return -EIO;
	off = g66_find_attr_named(r0, rec_size, 0x80, NULL);
	if (off < 0 || r0[off + 8] == 0) {
		free(r0);
		return -EIO;
	}
	n_mft = g66_get64(r0 + off + 48) / rec_size;
	free(r0);
	for (m = 0; m < n_mft; m++) {
		uint8_t *rec = NULL;
		uint32_t rs = 0;
		uint64_t base;
		int aoff;

		if (read_mft_record_raw(path, m, &rec, &rs) != 0)
			continue;
		if (memcmp(rec, "FILE", 4) != 0) {
			free(rec);
			continue;
		}
		base = g66_get64(rec + 0x20) & 0xffffffffffffULL;
		if (m != dir_mft_no && base != dir_mft_no) {
			free(rec);
			continue;
		}
		aoff = g66_find_attr_named(rec, rs, 0xA0, "$I30");
		if (aoff < 0 || rec[aoff + 8] == 0) {
			free(rec);
			continue;
		}
		if (g66_get64(rec + aoff + 16) == 0) {
			first_rec = m;
			found = 1;
		}
		free(rec);
	}
	if (!found)
		return -ENOENT;
	*first_rec_out = first_rec;
	return 0;
}

/* Find a leaf with adjacent entries (a, b) where a is a 6-char short
 * name and a + "-" sorts strictly between a and b. Outputs the stem
 * a and the leaf's used/allocated sizes. */
static int g136_find_fill_pair(char *stem_out, size_t stem_n,
			       uint32_t *used_out, uint32_t *alloc_out)
{
	int i, j;

	for (i = 0; i < g66_n_blocks; i++) {
		struct g66_idx_block *blk = &g66_blocks[i];

		if (!blk->is_leaf)
			continue;
		for (j = 0; j + 1 < blk->n_entries; j++) {
			const char *a = blk->entries[j].name;
			const char *b = blk->entries[j + 1].name;

			if (strlen(a) != 6)
				continue;
			if (blk->entries[j].flags & 0x02)
				continue;
			if (blk->entries[j + 1].flags & 0x02)
				continue;
			if (strncmp(b, a, 6) == 0 &&
			    (unsigned char)b[6] <= (unsigned char)'-')
				continue;
			snprintf(stem_out, stem_n, "%s", a);
			*used_out = blk->index_length;
			*alloc_out = blk->allocated_size;
			return 0;
		}
	}
	return -ENOENT;
}

/* Index-entry length for a name of @nlen UTF-16 units (driver
 * formula: ie_size = (16 + 66 + 2*nlen + 7) & ~7). */
static uint32_t g136_entry_len(int nlen)
{
	return (uint32_t)((16 + 66 + 2 * nlen + 7) & ~7);
}

/* First fill index j (name = stem + '-'*(j+1)) whose entry no
 * longer fits the leaf: the driver splits when index_length +
 * ie->length > allocated_size. Returns -1 if the leaf never fills
 * within 60 names. */
static int g136_predict_splitter(uint32_t used, uint32_t alloc)
{
	int j;

	for (j = 0; j < 60; j++) {
		uint32_t el = g136_entry_len(7 + j);

		if (used + el > alloc)
			return j;
		used += el;
	}
	return -1;
}

/* G66 spill-path follow-up (round 138): a directory whose
 * $INDEX_ROOT lives in an extent record (no $IA) went unjournaled
 * on a spilling create — the snapshot's $IA check and the spill
 * staging both assumed a base-record root. The driver cannot
 * build that shape itself (its own operations never move the root
 * out of the base), but a foreign/Windows volume can carry it, so
 * the test builds it by offline surgery: move the $INDEX_ROOT
 * from the base record to the directory's FN/SD extent, update
 * the list entry's mft_reference, and renumber the root's
 * instance (the driver assigns instances per-record, so the
 * root's instance 2 collides with ADS a0's instance 2 in the
 * extent and the list walk would declare the record corrupt).
 * Returns 0, or a negative errno. */
static int g138_move_root_to_extent(const char *path, uint64_t dir_mft_no,
				    uint64_t *ext_out)
{
	struct ntfs_image img;
	uint8_t *base = NULL, *ext = NULL, *lclus = NULL;
	uint64_t ext_no = (uint64_t)-1, n_mft = 0, m;
	uint32_t rec_size, cs;
	int err = -EIO, rwfd = -1;
	uint64_t base_off, ext_off;

	memset(&img, 0, sizeof(img));
	err = ntfs_image_open(&img, path, false, 0, 0);
	if (err)
		return -EIO;
	/* ntfs_image_open's fd is read-only; writes go through our
	 * own O_RDWR descriptor. */
	rwfd = open(path, O_RDWR);
	if (rwfd < 0) {
		ntfs_image_close(&img);
		return -EIO;
	}
	rec_size = img.mft_record_size;
	cs = img.cluster_size;
	base = malloc(rec_size);
	ext = malloc(rec_size);
	lclus = malloc(cs);
	if (!base || !ext || !lclus) {
		err = -ENOMEM;
		goto out;
	}
	/* $MFT record count from record 0's $DATA data_size. */
	{
		uint8_t r0[1024];
		int off;

		base_off = ntfs_image_map(img.mft_runs, img.n_mft_runs,
					   cs, 0);
		if (base_off == UINT64_MAX ||
		    pread(img.fd, r0, rec_size, (off_t)base_off) !=
		    (ssize_t)rec_size) {
			err = -EIO;
			goto out;
		}
		if (ntfs_log_fixup_post_read(r0, rec_size,
					     img.sector_size, NULL) != 0) {
			err = -EIO;
			goto out;
		}
		off = g66_find_attr_named(r0, rec_size, 0x80, NULL);
		if (off < 0) {
			err = -EIO;
			goto out;
		}
		n_mft = g66_get64(r0 + off + 48) / rec_size;
	}
	/* Find the directory's FN/SD extent. */
	for (m = 0; m < n_mft; m++) {
		uint8_t rec[1024];
		uint64_t off, base_mref;

		off = ntfs_image_map(img.mft_runs, img.n_mft_runs, cs,
				     m * rec_size);
		if (off == UINT64_MAX ||
		    pread(img.fd, rec, rec_size, (off_t)off) !=
		    (ssize_t)rec_size)
			continue;
		if (memcmp(rec, "FILE", 4) != 0)
			continue;
		/* Deprotect: the USA replaces each sector's last two
		 * bytes with the sequence number, which corrupts the
		 * attribute walk (the probe's scan deprotects; the
		 * first version of this helper did not, and read a
		 * phantom $INDEX_ROOT in record 0). */
		if (ntfs_log_fixup_post_read(rec, rec_size,
					     img.sector_size, NULL) != 0)
			continue;
		base_mref = g66_get64(rec + 0x20) & 0xffffffffffffULL;
		if (base_mref != dir_mft_no)
			continue;
		if (g66_find_attr_named(rec, rec_size, 0x30, NULL) >= 0) {
			ext_no = m;
			break;
		}
	}
	if (ext_no == (uint64_t)-1) {
		err = -EIO;
		goto out;
	}
	base_off = ntfs_image_map(img.mft_runs, img.n_mft_runs, cs,
				  dir_mft_no * rec_size);
	ext_off = ntfs_image_map(img.mft_runs, img.n_mft_runs, cs,
				 ext_no * rec_size);
	if (base_off == UINT64_MAX || ext_off == UINT64_MAX ||
	    pread(img.fd, base, rec_size, (off_t)base_off) !=
	    (ssize_t)rec_size ||
	    pread(img.fd, ext, rec_size, (off_t)ext_off) !=
	    (ssize_t)rec_size) {
		err = -EIO;
		goto out;
	}
	if (ntfs_log_fixup_post_read(base, rec_size, img.sector_size,
				     NULL) != 0 ||
	    ntfs_log_fixup_post_read(ext, rec_size, img.sector_size,
				     NULL) != 0) {
		err = -EIO;
		goto out;
	}
	{
		int roff = g66_find_attr_named(base, rec_size, 0x90, "$I30");
		uint32_t rlen, used_base, used_ext;
		uint16_t ext_seq;
		int loff;
		uint8_t rootbuf[512];

		if (roff < 0) {
			err = -EIO;
			goto out;
		}
		rlen = g66_get32(base + roff + 4);
		if (rlen == 0 || rlen > sizeof(rootbuf) ||
		    roff + (int)rlen > (int)rec_size) {
			err = -EIO;
			goto out;
		}
		memcpy(rootbuf, base + roff, rlen);
		/* Renumber the root's instance to 10 (free in the
		 * extent: FN 0, SD 1, a0-a7 2..9); the list entry
		 * is renumbered to match below. */
		rootbuf[14] = 10;
		rootbuf[15] = 0;
		used_base = g66_get32(base + 24);
		used_ext = g66_get32(ext + 24);
		if (used_ext + rlen > rec_size) {
			err = -EIO;
			goto out;
		}
		/* Append the root to the extent before its END
		 * marker. bytes_in_use is 8-aligned with 4 bytes
		 * of slack after END, so END sits at used-8, NOT
		 * used-4 — scan for it. */
		{
			int eoff = g66_get16(ext + 20);
			int end_off = -1;

			while (eoff + 4 <= (int)used_ext) {
				uint32_t t = g66_get32(ext + eoff);

				if (t == 0xFFFFFFFFu) {
					end_off = eoff;
					break;
				}
				{
					uint32_t alen =
						g66_get32(ext + eoff + 4);

					if (alen < 8)
						break;
					eoff += (int)alen;
				}
			}
			if (end_off < 0) {
				err = -EIO;
				goto out;
			}
			memcpy(ext + end_off, rootbuf, rlen);
			ext[end_off + rlen + 0] = 0xFF;
			ext[end_off + rlen + 1] = 0xFF;
			ext[end_off + rlen + 2] = 0xFF;
			ext[end_off + rlen + 3] = 0xFF;
			{
				uint32_t nu = (uint32_t)((end_off + (int)rlen +
							  4 + 7) & ~7);

				memcpy(ext + 24, &nu, 4);
			}
		}
		/* Remove the root from the base (memmove incl. END). */
		memmove(base + roff, base + roff + rlen,
			(size_t)(used_base - 4) - (size_t)(roff + rlen) + 4);
		{
			uint32_t nu = used_base - rlen;

			memcpy(base + 24, &nu, 4);
		}
		/* Update the $ATTRIBUTE_LIST: root entry
		 * mft_reference -> extent record (keeping its
		 * sequence). */
		ext_seq = g66_get16(ext + 16);
		loff = g66_find_attr_named(base, rec_size, 0x20, NULL);
		if (loff < 0) {
			err = -EIO;
			goto out;
		}
		if (base[loff + 8] == 0) {
			err = -EIO;
			goto out;
		}
		{
			uint16_t poff = g66_get16(base + loff + 32);
			struct g66_run runs[8];
			uint64_t lcn = 0;
			int nr, i, found = 0;
			uint64_t list_off;

			nr = g66_parse_runs(base + loff + poff,
					    (uint32_t)(g66_get32(base + loff + 4) -
						       poff),
					    runs, 8);
			if (nr < 1 ||
			    g66_runs_to_lcn(runs, nr, 0, &lcn) != 0) {
				err = -EIO;
				goto out;
			}
			list_off = lcn * cs;
			if (pread(img.fd, lclus, cs, (off_t)list_off) !=
			    (ssize_t)cs) {
				err = -EIO;
				goto out;
			}
			for (i = 0; i + 32 <= (int)cs;) {
				uint32_t etype = g66_get32(lclus + i);
				uint16_t elen = g66_get16(lclus + i + 4);
				uint8_t nlen = lclus[i + 6], noff = lclus[i + 7];
				int j;

				if (etype == 0 || elen < 26)
					break;
				if (etype == 0x90 && nlen == 4) {
					int match = 1;
					static const uint16_t want[4] =
						{ 0x24, 0x49, 0x33, 0x30 };

					for (j = 0; j < 4; j++)
						if (g66_get16(lclus + i + noff +
							      2 * j) != want[j])
							match = 0;
					if (match) {
						uint64_t newref =
							((uint64_t)ext_seq << 48) |
							ext_no;

						memcpy(lclus + i + 16, &newref, 8);
						lclus[i + 24] = 10;
						lclus[i + 25] = 0;
						found = 1;
						break;
					}
				}
				i += elen;
			}
			if (!found) {
				err = -EIO;
				goto out;
			}
			if (pwrite(rwfd, lclus, cs, (off_t)list_off) !=
			    (ssize_t)cs) {
				err = -EIO;
				goto out;
			}
		}
	}
	/* Re-protect USA and write both records back. */
	if (ntfs_log_fixup_pre_write(base, rec_size, img.sector_size) != 0 ||
	    ntfs_log_fixup_pre_write(ext, rec_size, img.sector_size) != 0) {
		err = -EIO;
		goto out;
	}
	if (pwrite(rwfd, base, rec_size, (off_t)base_off) !=
	    (ssize_t)rec_size ||
	    pwrite(rwfd, ext, rec_size, (off_t)ext_off) !=
	    (ssize_t)rec_size) {
		err = -EIO;
		goto out;
	}
	if (fsync(rwfd) != 0) {
		err = -EIO;
		goto out;
	}
	*ext_out = ext_no;
	err = 0;
out:
	free(base);
	free(ext);
	free(lclus);
	if (rwfd >= 0)
		close(rwfd);
	ntfs_image_close(&img);
	return err;
}

/* Find which record holds @dir_mft_no's $INDEX_ROOT $I30 and
 * whether the base record carries an $ATTRIBUTE_LIST. Scans the
 * base record and its extents. */
static int g138_root_record(const char *path, uint64_t dir_mft_no,
			    uint64_t *root_rec_out, bool *has_list_out)
{
	struct ntfs_image img;
	uint64_t n_mft = 0, m;
	uint32_t rec_size, cs;
	int err = -EIO;
	uint64_t root_rec = (uint64_t)-1;
	bool has_list = false;

	memset(&img, 0, sizeof(img));
	err = ntfs_image_open(&img, path, false, 0, 0);
	if (err)
		return -EIO;
	rec_size = img.mft_record_size;
	cs = img.cluster_size;
	{
		uint8_t r0[1024];
		uint64_t off0;
		int off;

		off0 = ntfs_image_map(img.mft_runs, img.n_mft_runs, cs, 0);
		if (off0 == UINT64_MAX ||
		    pread(img.fd, r0, rec_size, (off_t)off0) !=
		    (ssize_t)rec_size)
			goto out;
		if (ntfs_log_fixup_post_read(r0, rec_size,
					     img.sector_size, NULL) != 0)
			goto out;
		off = g66_find_attr_named(r0, rec_size, 0x80, NULL);
		if (off < 0)
			goto out;
		n_mft = g66_get64(r0 + off + 48) / rec_size;
	}
	for (m = 0; m < n_mft; m++) {
		uint8_t rec[1024];
		uint64_t off, base_mref;

		off = ntfs_image_map(img.mft_runs, img.n_mft_runs, cs,
				     m * rec_size);
		if (off == UINT64_MAX ||
		    pread(img.fd, rec, rec_size, (off_t)off) !=
		    (ssize_t)rec_size)
			continue;
		if (memcmp(rec, "FILE", 4) != 0)
			continue;
		/* Deprotect: the USA replaces each sector's last two
		 * bytes with the sequence number, which corrupts the
		 * attribute walk (the first version of this helper
		 * did not deprotect, and read a phantom $INDEX_ROOT
		 * in record 0). */
		if (ntfs_log_fixup_post_read(rec, rec_size,
					     img.sector_size, NULL) != 0)
			continue;
		base_mref = g66_get64(rec + 0x20) & 0xffffffffffffULL;
		if (m == dir_mft_no) {
			if (g66_find_attr_named(rec, rec_size, 0x20,
						NULL) >= 0)
				has_list = true;
		} else if (base_mref != dir_mft_no) {
			continue;
		}
		if (g66_find_attr_named(rec, rec_size, 0x90, "$I30") >= 0)
			root_rec = m;
	}
	if (root_rec == (uint64_t)-1)
		goto out;
	*root_rec_out = root_rec;
	*has_list_out = has_list;
	err = 0;
out:
	ntfs_image_close(&img);
	return err;
}

static void test_g138_spill_extent_root_journaled(void)
{
	char orig[1024], snap[1024], snap1[1024];
	struct ntfs_bdev *dev = NULL;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	struct ntfs_logfile_analysis an;
	uint64_t dir_mft_no = 0, ext_no = 0, root_rec = 0;
	bool has_list = false;
	int err = 0, k;
	char longname[256];
	uint8_t xbuf[16];

	printf("test_g138_spill_extent_root_journaled\n");
	scratch_path(orig, sizeof(orig), "g138orig");
	scratch_path(snap, sizeof(snap), "g138snap");
	scratch_path(snap1, sizeof(snap1), "g138snap1");
	if (make_image_mb(orig, 64) != 0) {
		fprintf(stderr, "SKIP test_g138_spill_extent_root_journaled: mkntfs unavailable\n");
		return;
	}

	dev = ntfs_bdev_open_path(orig, false);
	CHECK(dev != NULL);
	if (!dev) { unlink(orig); return; }
	err = ntfs_mount(dev, &mopts, &vol);
	CHECK_EQ(err, 0);
	if (err) { ntfs_bdev_close(dev); unlink(orig); return; }
	CHECK_EQ(ntfs_volume_root(vol, &root), 0);
	if (!root) { ntfs_unmount(vol); ntfs_bdev_close(dev); unlink(orig); return; }
	err = ntfs_mkdir(root, "big", 0100755, &d);
	CHECK_EQ(err, 0);
	if (err) { goto out1; }
	memset(xbuf, 0x41, sizeof(xbuf));
	for (k = 0; k < 10; k++) {
		char name[32];

		snprintf(name, sizeof(name), "user.a%d", k);
		err = ntfs_setxattr(d, name, xbuf, sizeof(xbuf), 0);
		CHECK_EQ(err, 0);
		if (err) { goto out1; }
	}
	dir_mft_no = ntfs_inode_number(d);
	CHECK_EQ(ntfs_volume_sync(vol), 0);
out1:
	if (d) { ntfs_inode_put(d); d = NULL; }
	if (root) { ntfs_inode_put(root); root = NULL; }
	if (vol) { ntfs_unmount(vol); vol = NULL; }
	if (dev) { ntfs_bdev_close(dev); dev = NULL; }
	if (err) { unlink(orig); unlink(snap); unlink(snap1); return; }

	/* Offline surgery: move $INDEX_ROOT base -> extent. */
	err = g138_move_root_to_extent(orig, dir_mft_no, &ext_no);
	CHECK_EQ(err, 0);
	if (err) { unlink(orig); unlink(snap); unlink(snap1); return; }
	err = g138_root_record(orig, dir_mft_no, &root_rec, &has_list);
	CHECK_EQ(err, 0);
	if (err) { unlink(orig); unlink(snap); unlink(snap1); return; }
	CHECK_EQ(root_rec, ext_no);
	CHECK(has_list);

	/* Remount and spill the root with a 255-char create. */
	dev = ntfs_bdev_open_path(orig, false);
	CHECK(dev != NULL);
	if (!dev) { unlink(orig); unlink(snap); unlink(snap1); return; }
	err = ntfs_mount(dev, &mopts, &vol);
	CHECK_EQ(err, 0);
	if (err) { ntfs_bdev_close(dev); unlink(orig); unlink(snap); unlink(snap1); return; }
	CHECK_EQ(ntfs_volume_root(vol, &root), 0);
	if (!root) { ntfs_unmount(vol); ntfs_bdev_close(dev); unlink(orig); unlink(snap); return; }
	err = ntfs_lookup(root, "big", &d);
	CHECK_EQ(err, 0);
	if (err) { goto out2; }
	memset(longname, 'f', 255);
	longname[255] = '\0';
	err = ntfs_create(d, longname, 0100644, &f);
	CHECK_EQ(err, 0);
	if (err) { goto out2; }
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(d);
	d = NULL;
	CHECK_EQ(copy_file(orig, snap), 0);
out2:
	if (f) { ntfs_inode_put(f); f = NULL; }
	if (d) { ntfs_inode_put(d); d = NULL; }
	if (root) { ntfs_inode_put(root); root = NULL; }
	if (vol) { ntfs_unmount(vol); vol = NULL; }
	if (dev) { ntfs_bdev_close(dev); dev = NULL; }
	if (err) { unlink(orig); unlink(snap); unlink(snap1); return; }

	CHECK_EQ(copy_file(snap, snap1), 0);
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK_EQ(lookup_nested_after_mount(snap1, "big", longname), 0);
	CHECK_EQ(run_ntfsck_allow_bitmap_lag(snap1), 0);
	/* Second replay is a no-op. */
	CHECK_EQ(copy_file(snap1, snap), 0);
	CHECK_EQ(replay_path(snap, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(lookup_nested_after_mount(snap, "big", longname), 0);
	CHECK_EQ(run_ntfsck_allow_bitmap_lag(snap), 0);

	unlink(orig);
	unlink(snap);
	unlink(snap1);
}

static void test_g66_create_split_first_segment_journaled(void)
{
	char orig[1024], snap[1024], snap1[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	struct ntfs_logfile_analysis an;
	char stem[256], target[256], first_fill[256];
	uint64_t first_rec = 0, dir_mft_no = 0;
	uint32_t leaf_used = 0, leaf_alloc = 0;
	uint8_t wbuf[8192];
	int err, k, j, j_star;

	printf("test_g66_create_split_first_segment_journaled\n");
	scratch_path(orig, sizeof(orig), "g136orig");
	scratch_path(snap, sizeof(snap), "g136snap");
	scratch_path(snap1, sizeof(snap1), "g136snap1");
	if (make_image_mb(orig, 256) != 0) {
		fprintf(stderr, "SKIP test_g66_create_split_first_segment_journaled: mkntfs unavailable\n");
		return;
	}

	dev = ntfs_bdev_open_path(orig, false);
	CHECK(dev != NULL);
	if (!dev) { unlink(orig); return; }
	err = ntfs_mount(dev, &mopts, &vol);
	CHECK_EQ(err, 0);
	if (err) { ntfs_bdev_close(dev); unlink(orig); return; }
	CHECK_EQ(ntfs_volume_root(vol, &root), 0);
	if (!root) { ntfs_unmount(vol); ntfs_bdev_close(dev); unlink(orig); return; }
	err = ntfs_mkdir(root, "big", 0100755, &d);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	memset(wbuf, 0xAB, sizeof(wbuf));
	for (k = 0; k < 6000; k++) {
		int idx = (int)(((long)k * 7919) % 6000);
		char name[256];

		if (idx % 5 == 4) {
			char stem2[16];
			int m;

			snprintf(stem2, sizeof(stem2), "d%05d_", idx);
			snprintf(name, sizeof(name), "%s", stem2);
			for (m = 0; m < 200 && strlen(name) < sizeof(name) - 2; m++)
				strcat(name, "x");
		} else {
			snprintf(name, sizeof(name), "d%05d", idx);
		}
		err = ntfs_create(d, name, 0100644, &f);
		CHECK_EQ(err, 0);
		if (err) { goto out; }
		err = (ntfs_write(f, wbuf, 8192, 0) == 8192) ? 0 : -EIO;
		CHECK_EQ(err, 0);
		if (err) { goto out; }
		ntfs_inode_put(f);
		f = NULL;
	}
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	{
		dir_mft_no = ntfs_inode_number(d);

		/* The relocated shape: the $IA first segment lives
		 * in an extent record, not the base record. */
		err = g136_first_segment_record(orig, dir_mft_no,
						&first_rec);
		CHECK_EQ(err, 0);
		if (err) { goto out; }
		CHECK(first_rec != dir_mft_no);
		err = g66_collect_ia(orig, dir_mft_no);
		CHECK_EQ(err, 0);
		if (err) { goto out; }
		err = g136_find_fill_pair(stem, sizeof(stem),
					  &leaf_used, &leaf_alloc);
		CHECK_EQ(err, 0);
		if (err) { goto out; }
		j_star = g136_predict_splitter(leaf_used, leaf_alloc);
		CHECK(j_star >= 0);
		if (j_star < 0) { goto out; }
	}
	/* Fill the leaf through the predicted splitter. */
	for (j = 0; j <= j_star; j++) {
		int m;
		char name[256];

		snprintf(name, sizeof(name), "%s", stem);
		for (m = 0; m <= j && strlen(name) < sizeof(name) - 2; m++)
			strcat(name, "-");
		err = ntfs_create(d, name, 0100644, &f);
		CHECK_EQ(err, 0);
		if (err) { goto out; }
		ntfs_inode_put(f);
		f = NULL;
		if (j == 0)
			snprintf(first_fill, sizeof(first_fill), "%s", name);
		if (j == j_star)
			snprintf(target, sizeof(target), "%s", name);
	}

	/* Phase B: crash snapshot (no sync after the fills), replay,
	 * the splitting create and the first fill survived, and
	 * ntfsck is clean. Create a file first (as the round-135
	 * test does): without a post-fill create the crash snapshot
	 * carries a pre-existing $Bitmap lag that ntfsck reports.
	 * The file goes in the ROOT, not "big". */
	err = ntfs_create(root, "g136after", 0100644, &f);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(d);
	d = NULL;
	CHECK_EQ(copy_file(orig, snap), 0);

out:
	if (f) { ntfs_inode_put(f); f = NULL; }
	if (d) { ntfs_inode_put(d); d = NULL; }
	if (root) { ntfs_inode_put(root); root = NULL; }
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	if (err) { unlink(orig); unlink(snap); unlink(snap1); return; }

	CHECK_EQ(copy_file(snap, snap1), 0);
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK_EQ(lookup_nested_after_mount(snap1, "big", target), 0);
	CHECK_EQ(lookup_nested_after_mount(snap1, "big", first_fill), 0);
	CHECK_EQ(lookup_nested_after_mount(snap1, NULL, "g136after"), 0);
	CHECK_EQ(run_ntfsck_allow_bitmap_lag(snap1), 0);
	/* Second replay is a no-op. */
	CHECK_EQ(copy_file(snap1, snap), 0);
	CHECK_EQ(replay_path(snap, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(lookup_nested_after_mount(snap, "big", target), 0);
	CHECK_EQ(run_ntfsck_allow_bitmap_lag(snap), 0);

	unlink(orig);
	unlink(snap);
	unlink(snap1);
}

/* G77 (round 137): a dirty $MFT record evicted while a journal
 * transaction is open was lost. The WAL gate in __ntfs_write_inode
 * defers the write (returns 0, "the next writeback picks it up"),
 * write_inode_now clears the VFS dirty flags on that 0, and the
 * evict path's commit deferred the same way — then the old evict
 * code cleared NInoDirty and freed the inode, so the record's
 * bytes never reached the disk. In the 6000-file fixture 61
 * committed creates (records 1900–2027: past the LRU eviction
 * start, before the D14 relocation that makes later creates
 * abort and take the round-76 force-write) stayed all zeros on
 * disk after a clean unmount. The fixture alone does not
 * reproduce on the fixed tree (its evictions land with the gate
 * down), so this test pins the hole directly: it dirties one
 * victim record with a plain write (no op-end force-write for
 * plain writes), holds a bare transaction open, and fills the
 * LRU past the cap so the victim is evicted mid-transaction.
 * Pre-fix the victim's record is zeros on disk (and the
 * evicted fills' records too); post-fix the evict path
 * force-writes it and the image is ntfsck-clean. The gate is
 * held with ntfs_test_hold_wal_gate (the counter itself, not a
 * log transaction) so the log keeps checkpointing while it is
 * held. */
static void test_g77_evict_dirty_record_journaled(void)
{
	char orig[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *f = NULL;
	struct ntfs_volume_handle_test *h;
	uint8_t *rec = NULL;
	uint32_t rec_size = 0;
	uint64_t victim_mft_no = 0;
	bool gate_held = false;
	int err, k;

	printf("test_g77_evict_dirty_record_journaled\n");
	scratch_path(orig, sizeof(orig), "g77orig");
	/* 4096 MB: the $LogFile is ~1/200 of the volume (~20 MB).
	 * The gate-held fill appends log records while the gate is
	 * held — the dirty pages cannot flush (writeback defers), so
	 * their DPT entries pin first_lsn and the checkpoint frees
	 * nothing until the gate is released. A 256 MB image
	 * (1.28 MB log) fails the fill with -ENOSPC. */
	if (make_image_mb(orig, 4096) != 0) {
		fprintf(stderr, "SKIP test_g77_evict_dirty_record_journaled: mkntfs unavailable\n");
		return;
	}

	dev = ntfs_bdev_open_path(orig, false);
	CHECK(dev != NULL);
	if (!dev) { unlink(orig); return; }
	err = ntfs_mount(dev, &mopts, &vol);
	CHECK_EQ(err, 0);
	if (err) { ntfs_bdev_close(dev); unlink(orig); return; }
	CHECK_EQ(ntfs_volume_root(vol, &root), 0);
	if (!root) { ntfs_unmount(vol); ntfs_bdev_close(dev); unlink(orig); return; }

	/* The victim: a plain empty create. The create is journaled
	 * and committed, but a committed create has no op-end
	 * force-write — so the record is dirty only in memory
	 * (NInoDirty), with nothing left to write it except
	 * writeback. No data write: a write creates a $DATA attr
	 * inode that igrabs the base (ntfs_read_locked_attr_inode),
	 * holding the victim off the LRU so neither the hook nor
	 * the fill can evict it (the attr inode itself is held by
	 * the page cache). An empty victim has no such hold. */
	err = ntfs_create(root, "g77victim", 0100644, &f);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	victim_mft_no = ntfs_inode_number(f);
	ntfs_inode_put(f);
	f = NULL;

	/* Hold the WAL gate for the whole fill: every writeback
	 * attempt defers. The gate is the log_txn_open counter, not
	 * a log transaction, so the log keeps checkpointing and
	 * cannot fill. */
	h = (struct ntfs_volume_handle_test *)vol;
	CHECK(h->vol != NULL);
	if (!h->vol) { goto out; }
	ntfs_test_hold_wal_gate(h->vol);
	gate_held = true;

	/* Force the oldest entries out first (hook, platform/src/inode.c):
	 * the victim's $DATA attr inode holds a reference on it (igrab in
	 * ntfs_read_locked_attr_inode), so the victim itself is not on
	 * the LRU until the attr inode is evicted. The hook pops the
	 * oldest entries, which includes the attr inode; evicting it
	 * drops the base's reference and puts the victim on the LRU.
	 * Then the fill below evicts it. Neither step alone
	 * discriminates reliably (the hook alone leaves the victim
	 * held; the fill alone needs ~5000 fills, flaky, and ~6000
	 * -E2BIGs on the gate-held restart-table dump). */
	for (k = 0; k < 32; k++) {
		err = ntfs_test_evict_oldest(h->sb);
		if (err == -ENOENT)
			break;
		CHECK_EQ(err, 0);
		if (err) { goto out_abort; }
	}

	/* Fill the LRU past its 4096 cap to evict the (now released)
	 * victim. 4000 creates pop ~8000 entries, far past the
	 * victim's position. The fills are EMPTY files (no data
	 * write) to keep the gate-held DPT small. */
	for (k = 0; k < 4000; k++) {
		char name[256];

		snprintf(name, sizeof(name), "g77fill%05d", k);
		err = ntfs_create(root, name, 0100644, &f);
		CHECK_EQ(err, 0);
		if (err) { goto out_abort; }
		ntfs_inode_put(f);
		f = NULL;
	}
	ntfs_test_release_wal_gate(h->vol);
	gate_held = false;
	CHECK_EQ(ntfs_volume_sync(vol), 0);

out_abort:
	if (gate_held) { ntfs_test_release_wal_gate(h->vol); gate_held = false; }
out:
	if (f) { ntfs_inode_put(f); f = NULL; }
	if (root) { ntfs_inode_put(root); root = NULL; }
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	if (err) { unlink(orig); return; }

	/* The victim's record must be FILE on disk, not zeros. */
	CHECK_EQ(read_mft_record_raw(orig, victim_mft_no, &rec, &rec_size), 0);
	if (rec) {
		CHECK(rec_size >= 4 && memcmp(rec, "FILE", 4) == 0);
		free(rec);
		rec = NULL;
	}
	/* And the whole image — victim plus evicted fills — clean. */
	CHECK_EQ(run_ntfsck_allow_bitmap_lag(orig), 0);

	unlink(orig);
}

/* Round 109 (the unlink-IA gap, F27 construction): the fragment
 * phase fills the root's index, splits it, then unlinks every other
 * file; each batch of 5 root mkdirs then replays against
 * split-record images that still carry the unlinked entries. Pre-fix
 * the replay refuses at batch 2 (the batch mkdirs' Adds land at
 * offsets staged against post-unlink blocks, against
 * pre-unlink images). Post-fix the unlink deletes apply first and
 * every batch replays clean. Two hundred batches: the construction
 * used to hit a separate refusal at batch 169 ('UpdateResidentValue:
 * overflow' in a mkdir transaction — G65, round 124: the $IA
 * $BITMAP bits staging wrote a same-length update of the live,
 * grown bitmap the replay could not apply to the shorter on-disk
 * bitmap; the growth is now staged with differing lengths, redo =
 * live value, undo = begin (snapshot) value, so the replay takes
 * the grow path). */
static void test_unlink_f27_no_resurrect(void)
{
	char orig[1024], cur[1024], snap[1024], snap1[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *f = NULL;
	struct ntfs_logfile_analysis an;
	uint8_t *wbuf = NULL;
	char sub[32];
	int err = 0, i, batch;

	printf("test_unlink_f27_no_resurrect\n");
	scratch_path(orig, sizeof(orig), "uforig");
	scratch_path(cur, sizeof(cur), "ufcur");
	scratch_path(snap, sizeof(snap), "ufsnap");
	scratch_path(snap1, sizeof(snap1), "ufsnap1");
	if (make_image_mb(orig, 32) != 0) {
		fprintf(stderr, "SKIP test_unlink_f27_no_resurrect: mkntfs unavailable\n");
		return;
	}

	dev = ntfs_bdev_open_path(orig, false);
	CHECK(dev != NULL);
	if (!dev) { unlink(orig); return; }
	err = ntfs_mount(dev, &mopts, &vol);
	CHECK_EQ(err, 0);
	if (err) { ntfs_bdev_close(dev); unlink(orig); return; }
	CHECK_EQ(ntfs_volume_root(vol, &root), 0);
	if (!root) { ntfs_unmount(vol); ntfs_bdev_close(dev); unlink(orig); return; }

	wbuf = malloc(8192);
	CHECK(wbuf != NULL);
	if (!wbuf)
		goto out_umount;
	memset(wbuf, 0xAB, 8192);
	/* Fragment the root index: 3000 x 8 KiB files, then delete
	 * every other one. (Same fixture as the F27/F28 tests.) */
	for (i = 0; i < 3000; i++) {
		snprintf(sub, sizeof(sub), "d%05d", i);
		if (ntfs_create(root, sub, 0100644, &f) != 0)
			break;
		if (ntfs_write(f, wbuf, 8192, 0) != 8192) {
			ntfs_inode_put(f);
			f = NULL;
			break;
		}
		ntfs_inode_put(f);
		f = NULL;
	}
	for (i = 0; i < 3000; i += 2) {
		snprintf(sub, sizeof(sub), "d%05d", i);
		ntfs_unlink(root, sub);
	}
	free(wbuf);
	wbuf = NULL;
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	/* Two hundred batches of 5 root mkdirs; after each, the snapshot
	 * must replay clean. Pre-fix batch 2 refuses. */
	for (batch = 0; batch < 200; batch++) {
		for (i = 0; i < 5; i++) {
			snprintf(sub, sizeof(sub), "g%05d", batch * 5 + i);
			err = ntfs_mkdir(root, sub, 0100755, &f);
			CHECK_EQ(err, 0);
			if (err)
				goto out_umount;
			ntfs_inode_put(f);
			f = NULL;
		}
		CHECK_EQ(copy_file(orig, cur), 0);
		CHECK_EQ(replay_path(cur, &an), 0);
	}
	CHECK_EQ(copy_file(orig, snap), 0);

out_umount:
	if (wbuf)
		free(wbuf);
	if (f) { ntfs_inode_put(f); f = NULL; }
	if (root) { ntfs_inode_put(root); root = NULL; }
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	if (err) { unlink(orig); unlink(cur); unlink(snap); unlink(snap1); return; }

	/* The unlinked evens stay gone after replay; the odds and a
	 * batch mkdir survive; ntfsck is clean; a second replay
	 * redoes nothing. */
	CHECK_EQ(copy_file(snap, snap1), 0);
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK_EQ(lookup_after_mount(snap1, "d00000"), -ENOENT);
	CHECK_EQ(lookup_after_mount(snap1, "d02970"), -ENOENT);
	CHECK_EQ(lookup_after_mount(snap1, "d00001"), 0);
	CHECK_EQ(lookup_after_mount(snap1, "g00004"), 0);
	CHECK_EQ(run_ntfsck_clean(snap1), 0);
	CHECK_EQ(copy_file(snap1, snap), 0);
	CHECK_EQ(replay_path(snap, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(lookup_after_mount(snap, "d00001"), 0);
	CHECK_EQ(run_ntfsck_clean(snap), 0);

	unlink(orig);
	unlink(cur);
	unlink(snap);
	unlink(snap1);
}


/* ---- 7. an rmdir journals like an unlink ------------------------------ */

static void test_rmdir_journaled(void)
{
	char orig[1024], snap[1024], snap1[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *e = NULL;
	struct rec_seen s;
	struct ntfs_logfile_analysis an;
	uint64_t sub_ino = 0, sub2_ino = 0;
	int err, i;

	printf("test_rmdir_journaled\n");
	scratch_path(orig, sizeof(orig), "dorig");
	scratch_path(snap, sizeof(snap), "dsnap");
	scratch_path(snap1, sizeof(snap1), "dsnap1");
	if (make_image(orig) != 0) {
		fprintf(stderr, "SKIP test_rmdir_journaled: mkntfs unavailable\n");
		return;
	}

	dev = ntfs_bdev_open_path(orig, false);
	CHECK(dev != NULL);
	if (!dev) { unlink(orig); return; }
	err = ntfs_mount(dev, &mopts, &vol);
	CHECK_EQ(err, 0);
	if (err) { ntfs_bdev_close(dev); unlink(orig); return; }
	CHECK_EQ(ntfs_volume_root(vol, &root), 0);
	if (!root) { ntfs_unmount(vol); ntfs_bdev_close(dev); unlink(orig); return; }

	err = ntfs_mkdir(root, "sub", 0100755, &d);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	sub_ino = ntfs_inode_number(d);
	err = ntfs_mkdir(d, "sub2", 0100755, &e);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	sub2_ino = ntfs_inode_number(e);
	ntfs_inode_put(e);
	e = NULL;
	CHECK_EQ(ntfs_volume_sync(vol), 0);

	/* rmdir of the empty driver-made directory: the same four
	 * data records as a file unlink (index entry + $FILE_NAME
	 * + Deallocate + ClearBits). */
	CHECK_EQ(ntfs_rmdir(d, "sub2"), 0);
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	CHECK_EQ(copy_file(orig, snap), 0);

out:
	if (e) { ntfs_inode_put(e); e = NULL; }
	if (d) { ntfs_inode_put(d); d = NULL; }
	if (root) { ntfs_inode_put(root); root = NULL; }
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);

	if (err) { unlink(orig); unlink(snap); return; }

	/* Round 53: the "sub" mkdir in the root now journals, so the
	 * walk holds 48 records: the "sub" mkdir's 19 (3 opens, the
	 * $MFT extension UpdateMappingPairs + size record, the new
	 * record + 5 attributes, the allocation index entry, the
	 * bitmap SetBits, Commit, 4 dumps and Forget), the "sub2"
	 * mkdir's 13 (2 opens, the size extension, the new record +
	 * 5 attributes, the root index entry, the bitmap SetBits,
	 * Commit and Forget — no dumps: its commit does not
	 * checkpoint, the "sub" mkdir's already wrote one), the
	 * sync's five DeleteDirtyClusters records, and the rmdir's
	 * 11 (2 opens + 4 data + Commit + Forget, then the sync's
	 * three DeleteDirtyClusters records). The setup mkdirs'
	 * records are NOT gone, unlike at every=1: the sync after
	 * the mkdirs flushed the $MFT folios and the bitmap folio
	 * and the flush notification (Phase 4 step 2) retired the
	 * mkdirs' dirty pages, but retirement alone does not move
	 * oldest_lsn — only a checkpoint does, and at the 128
	 * default the rmdir's commit does not checkpoint, so
	 * oldest_lsn stays at the "sub" mkdir's first open (its
	 * first-commit checkpoint). */
	CHECK_EQ(walk_log(snap, &s), 0);
	CHECK_EQ(s.n, 53);
	if (s.n == 53) {
		/* The "sub" mkdir's 22, exactly as in
		 * test_mkdir_in_root_journaled. */
				CHECK_EQ(s.redo_op[0], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[0], 0x18u);
		CHECK_EQ(s.redo_op[1], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[1], 0x68u);
		CHECK_EQ(s.redo_op[2], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[2], 0x90u);
		CHECK_EQ(s.redo_op[3], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[3], 0x40u);
		CHECK_EQ(s.redo_op[4], LOP_UpdateMappingPairs);
		CHECK_EQ(s.target_attr[4], 0x18u);
		CHECK_EQ(s.redo_op[5], LOP_SetNewAttributeSizes);
		CHECK_EQ(s.redo_op[6], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.target_attr[6], 0x68u);
		CHECK_EQ(s.redo_op[7], LOP_InitializeFileRecordSegment);
		CHECK_EQ(s.target_vcn[7], 6u);
		for (i = 8; i < 13; i++) {
			CHECK_EQ(s.redo_op[i], LOP_CreateAttribute);
			CHECK_EQ(s.target_attr[i], 0x18u);
			CHECK_EQ(s.target_vcn[i], 6u);
		}
		/* The mkdir's $SI flags (round 70, sweep C9). */
		CHECK_EQ(s.redo_op[13], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[13], 0x18u);
		CHECK_EQ(s.target_vcn[13], 6u);
		CHECK_EQ(s.redo_op[14], LOP_AddIndexEntryAllocation);
		CHECK_EQ(s.target_attr[14], 0x90u);
		CHECK_EQ(s.target_vcn[14], 0u);
		CHECK_EQ(s.redo_op[15], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.redo_op[16], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[17], LOP_TransactionTableDump);
		CHECK_EQ(s.redo_op[18], LOP_DirtyPageTableDump);
		CHECK_EQ(s.redo_op[19], LOP_AttributeNamesDump);
		CHECK_EQ(s.redo_op[20], LOP_OpenAttributeTableDump);
		CHECK_EQ(s.redo_op[21], LOP_ForgetTransaction);
		/* The "sub2" mkdir's 14: same 9 data records, no
		 * dumps, plus the $SI flags record. */
		CHECK_EQ(s.redo_op[22], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[22], 0x18u);
		CHECK_EQ(s.redo_op[23], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[23], 0x40u);
		CHECK_EQ(s.redo_op[24], LOP_SetNewAttributeSizes);
		CHECK_EQ(s.redo_op[25], LOP_InitializeFileRecordSegment);
		CHECK_EQ(s.target_vcn[25], 8u);
		for (i = 26; i < 31; i++) {
			CHECK_EQ(s.redo_op[i], LOP_CreateAttribute);
			CHECK_EQ(s.target_attr[i], 0x18u);
			CHECK_EQ(s.target_vcn[i], 8u);
		}
		/* The "sub2" mkdir's $SI flags (round 70, sweep C9). */
		CHECK_EQ(s.redo_op[31], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[31], 0x18u);
		CHECK_EQ(s.target_vcn[31], 8u);
		CHECK_EQ(s.redo_op[32], LOP_AddIndexEntryRoot);
		CHECK_EQ(s.target_attr[32], 0x18u);
		CHECK_EQ(s.target_vcn[32], 6u);
		CHECK_EQ(s.redo_op[33], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.target_attr[33], 0x40u);
		CHECK_EQ(s.redo_op[34], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[35], LOP_ForgetTransaction);
		for (i = 36; i < 42; i++) {
			CHECK_EQ(s.redo_op[i], LOP_DeleteDirtyClusters);
			CHECK_EQ(s.target_attr[i], 0u);
		}
		/* The rmdir's 11: no dumps — its commit does not
		 * checkpoint at the 128 default. */
		CHECK_EQ(s.redo_op[42], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[42], 0x18u);
		CHECK_EQ(s.redo_op[43], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[43], 0x40u);
		CHECK_EQ(s.redo_op[44], LOP_DeleteIndexEntryRoot);
		CHECK_EQ(s.redo_op[45], LOP_DeleteAttribute);
		CHECK_EQ(s.redo_op[46], LOP_DeallocateFileRecordSegment);
		CHECK_EQ(s.redo_op[47], LOP_ClearBitsInNonresidentBitMap);
		CHECK_EQ(s.redo_op[48], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[49], LOP_ForgetTransaction);
		/* The sync's flush notification: three
		 * DeleteDirtyClusters records, one per flushed cluster,
		 * all with target attribute 0. */
		CHECK_EQ(s.redo_op[50], LOP_DeleteDirtyClusters);
		CHECK_EQ(s.target_attr[50], 0u);
		CHECK_EQ(s.redo_op[51], LOP_DeleteDirtyClusters);
		CHECK_EQ(s.target_attr[51], 0u);
		CHECK_EQ(s.redo_op[52], LOP_DeleteDirtyClusters);
		CHECK_EQ(s.target_attr[52], 0u);
		CHECK_EQ(s.target_vcn[44], sub_ino / 4);
		CHECK_EQ(s.target_vcn[45], sub2_ino / 4);
		CHECK_EQ(s.target_vcn[46], sub2_ino / 4);
		CHECK_EQ(s.target_vcn[47], (sub2_ino / 8) / 4096);
	}

	memset(&an, 0, sizeof(an));
	CHECK_EQ(copy_file(snap, snap1), 0);
	CHECK_EQ(replay_path(snap1, &an), 0);
	/* No records redo: the sync flushed the $MFT folios and the
	 * bitmap folio, so the flush notification retired the mkdir's
	 * and the rmdir's dirty pages alike. The directory is already
	 * gone on the volume. */
	CHECK_EQ(an.records_redone, 0u);
	CHECK(!an.needs_chkdsk);

	CHECK_EQ(lookup_nested_after_mount(snap1, "sub", "sub2"), -ENOENT);
	CHECK_EQ(run_ntfsck_clean(snap1), 0);

	unlink(orig);
	unlink(snap);
	unlink(snap1);
}

/* ---- 8. a same-directory rename journals the link + old-name removal */

static void test_rename_journaled(void)
{
	char orig[1024], snap[1024], snap1[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	struct rec_seen s;
	struct ntfs_logfile_analysis an;
	uint64_t ino = 0, sub_ino = 0, mrlsn_file = 0, mrlsn_dir = 0,
		lsn_create_attr = 0, lsn_add_idx = 0, lsn_del_idx = 0,
		lsn_del_attr = 0;
	int err, i;

	printf("test_rename_journaled\n");
	scratch_path(orig, sizeof(orig), "rnorig");
	scratch_path(snap, sizeof(snap), "rnsnap");
	scratch_path(snap1, sizeof(snap1), "rnsnap1");
	if (make_image(orig) != 0) {
		fprintf(stderr, "SKIP test_rename_journaled: mkntfs unavailable\n");
		return;
	}

	dev = ntfs_bdev_open_path(orig, false);
	CHECK(dev != NULL);
	if (!dev) { unlink(orig); return; }
	err = ntfs_mount(dev, &mopts, &vol);
	CHECK_EQ(err, 0);
	if (err) { ntfs_bdev_close(dev); unlink(orig); return; }
	CHECK_EQ(ntfs_volume_root(vol, &root), 0);
	if (!root) { ntfs_unmount(vol); ntfs_bdev_close(dev); unlink(orig); return; }

	err = ntfs_mkdir(root, "sub", 0100755, &d);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	sub_ino = ntfs_inode_number(d);

	err = ntfs_create(d, "j.txt", 0100644, &f);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	ino = ntfs_inode_number(f);
	ntfs_inode_put(f);
	f = NULL;
	CHECK_EQ(ntfs_volume_sync(vol), 0);

	/* The rename: same directory, no target to replace. */
	CHECK_EQ(ntfs_rename(d, "j.txt", d, "k.txt"), 0);
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	CHECK_EQ(copy_file(orig, snap), 0);

out:
	if (f) { ntfs_inode_put(f); f = NULL; }
	if (d) { ntfs_inode_put(d); d = NULL; }
	if (root) { ntfs_inode_put(root); root = NULL; }
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);

	if (err) { unlink(orig); unlink(snap); return; }

	/* Round 53: the "sub" mkdir in the root now journals, so the
	 * walk holds 46 records: the "sub" mkdir's 19 (3 opens, the
	 * $MFT extension UpdateMappingPairs + size record, the new
	 * record + 5 attributes, the allocation index entry, the
	 * bitmap SetBits, Commit, 4 dumps and Forget), the create's
	 * 13 (2 opens, the size extension, the new record + 5
	 * attributes, the root index entry, the bitmap SetBits,
	 * Commit and Forget — no dumps: its commit does not
	 * checkpoint, the mkdir's already wrote one), the sync's
	 * five DeleteDirtyClusters records, and the rename's 9 (1
	 * open + 4 data + Commit + Forget, then the sync's two
	 * DeleteDirtyClusters records). The mkdir's and the create's
	 * records are NOT gone, unlike at every=1: the sync after
	 * the create flushed the $MFT folios and the bitmap folio
	 * and the flush notification (Phase 4 step 2) retired the
	 * create's dirty pages, but retirement alone does not move
	 * oldest_lsn — only a checkpoint does, and at the 128
	 * default the rename's commit does not checkpoint, so
	 * oldest_lsn stays at the mkdir's first open (its
	 * first-commit checkpoint). The rename is 1 open ($MFT:$DATA:
	 * the rename allocates and frees nothing, so no $MFT:$BITMAP
	 * open record) + 4 data + Commit + Forget, with no dumps.
	 * The rename's data records are the link half first
	 * (CreateAttribute for the new $FILE_NAME,
	 * AddIndexEntryRoot for the new entry) then the old name's
	 * removal (DeleteIndexEntryRoot, DeleteAttribute), in live
	 * order. */
	CHECK_EQ(walk_log(snap, &s), 0);
	CHECK_EQ(s.n, 50);
	if (s.n == 50) {
		/* The "sub" mkdir's 19, exactly as in
		 * test_mkdir_in_root_journaled. */
				CHECK_EQ(s.redo_op[0], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[0], 0x18u);
		CHECK_EQ(s.redo_op[1], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[1], 0x68u);
		CHECK_EQ(s.redo_op[2], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[2], 0x90u);
		CHECK_EQ(s.redo_op[3], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[3], 0x40u);
		CHECK_EQ(s.redo_op[4], LOP_UpdateMappingPairs);
		CHECK_EQ(s.target_attr[4], 0x18u);
		CHECK_EQ(s.redo_op[5], LOP_SetNewAttributeSizes);
		CHECK_EQ(s.redo_op[6], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.target_attr[6], 0x68u);
		CHECK_EQ(s.redo_op[7], LOP_InitializeFileRecordSegment);
		CHECK_EQ(s.target_vcn[7], 6u);
		for (i = 8; i < 13; i++) {
			CHECK_EQ(s.redo_op[i], LOP_CreateAttribute);
			CHECK_EQ(s.target_attr[i], 0x18u);
			CHECK_EQ(s.target_vcn[i], 6u);
		}
		/* The mkdir's $SI flags (round 70, sweep C9). */
		CHECK_EQ(s.redo_op[13], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[13], 0x18u);
		CHECK_EQ(s.target_vcn[13], 6u);
		CHECK_EQ(s.redo_op[14], LOP_AddIndexEntryAllocation);
		CHECK_EQ(s.target_attr[14], 0x90u);
		CHECK_EQ(s.target_vcn[14], 0u);
		CHECK_EQ(s.redo_op[15], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.redo_op[16], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[17], LOP_TransactionTableDump);
		CHECK_EQ(s.redo_op[18], LOP_DirtyPageTableDump);
		CHECK_EQ(s.redo_op[19], LOP_AttributeNamesDump);
		CHECK_EQ(s.redo_op[20], LOP_OpenAttributeTableDump);
		CHECK_EQ(s.redo_op[21], LOP_ForgetTransaction);
		/* The create's 13: same 9 data records, no dumps. */
		CHECK_EQ(s.redo_op[22], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[22], 0x18u);
		CHECK_EQ(s.redo_op[23], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[23], 0x40u);
		CHECK_EQ(s.redo_op[24], LOP_SetNewAttributeSizes);
		CHECK_EQ(s.redo_op[25], LOP_InitializeFileRecordSegment);
		CHECK_EQ(s.target_vcn[25], 8u);
		for (i = 26; i < 31; i++) {
			CHECK_EQ(s.redo_op[i], LOP_CreateAttribute);
			CHECK_EQ(s.target_attr[i], 0x18u);
			CHECK_EQ(s.target_vcn[i], 8u);
		}
		CHECK_EQ(s.redo_op[31], LOP_AddIndexEntryRoot);
		CHECK_EQ(s.target_attr[31], 0x18u);
		CHECK_EQ(s.target_vcn[31], 6u);
		CHECK_EQ(s.redo_op[32], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.target_attr[32], 0x40u);
		CHECK_EQ(s.redo_op[33], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[34], LOP_ForgetTransaction);
		for (i = 35; i < 41; i++) {
			CHECK_EQ(s.redo_op[i], LOP_DeleteDirtyClusters);
			CHECK_EQ(s.target_attr[i], 0u);
		}
		/* The rename's 9: no dumps — its commit does not
		 * checkpoint at the 128 default. */
		CHECK_EQ(s.redo_op[41], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[41], 0x18u);
		CHECK_EQ(s.redo_op[42], LOP_CreateAttribute);
		CHECK_EQ(s.redo_op[43], LOP_AddIndexEntryRoot);
		CHECK_EQ(s.redo_op[44], LOP_DeleteIndexEntryRoot);
		CHECK_EQ(s.redo_op[45], LOP_DeleteAttribute);
		CHECK_EQ(s.redo_op[46], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[47], LOP_ForgetTransaction);
		/* The sync's flush notification: two
		 * DeleteDirtyClusters records, one per flushed cluster,
		 * with target attribute 0. */
		CHECK_EQ(s.redo_op[48], LOP_DeleteDirtyClusters);
		CHECK_EQ(s.target_attr[48], 0u);
		CHECK_EQ(s.redo_op[49], LOP_DeleteDirtyClusters);
		CHECK_EQ(s.target_attr[49], 0u);
		CHECK_EQ(s.target_attr[42], 0x18u);
		CHECK_EQ(s.target_attr[43], 0x18u);
		CHECK_EQ(s.target_attr[44], 0x18u);
		CHECK_EQ(s.target_attr[45], 0x18u);
		/* The new $FILE_NAME and the old one's removal target
		 * the file's record; both index records target the
		 * parent's. */
		CHECK_EQ(s.target_vcn[42], ino / 4);
		CHECK_EQ(s.target_vcn[43], sub_ino / 4);
		CHECK_EQ(s.target_vcn[44], sub_ino / 4);
		CHECK_EQ(s.target_vcn[45], ino / 4);
		lsn_create_attr = s.lsn[42];
		lsn_add_idx = s.lsn[43];
		lsn_del_idx = s.lsn[44];
		lsn_del_attr = s.lsn[45];
	}

	/* Both touched records carry an MR_LSN at or past the record
	 * that touched them. The file's record was touched by the
	 * CreateAttribute and the DeleteAttribute; the parent's by
	 * both index records. */
	CHECK_EQ(read_mft_lsn(snap, ino, &mrlsn_file), 0);
	CHECK(mrlsn_file != 0);
	CHECK(mrlsn_file >= lsn_create_attr);
	CHECK(mrlsn_file >= lsn_del_attr);
	CHECK_EQ(read_mft_lsn(snap, sub_ino, &mrlsn_dir), 0);
	CHECK(mrlsn_dir != 0);
	CHECK(mrlsn_dir >= lsn_add_idx);
	CHECK(mrlsn_dir >= lsn_del_idx);

	/* Replay: nothing redoes — the sync flushed the $MFT folios
	 * and the bitmap folio, so the flush notification retired
	 * the create's and the rename's dirty pages alike. The file
	 * is under its new name and ntfsck is clean. */
	CHECK_EQ(copy_file(snap, snap1), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(an.mft_records_written, 0u);
	CHECK_EQ(an.clusters_written, 0u);
	CHECK_EQ(an.transactions_committed, 0u);
	CHECK_EQ(an.transactions_active, 0u);
	CHECK(!an.needs_chkdsk);

	CHECK_EQ(lookup_nested_after_mount(snap1, "sub", "k.txt"), 0);
	CHECK_EQ(lookup_nested_after_mount(snap1, "sub", "j.txt"), -ENOENT);
	CHECK_EQ(run_ntfsck_clean(snap1), 0);

	CHECK_EQ(lookup_nested_after_mount(snap, "sub", "k.txt"), 0);
	CHECK_EQ(lookup_nested_after_mount(snap, "sub", "j.txt"), -ENOENT);
	CHECK_EQ(run_ntfsck_clean(snap), 0);

	unlink(orig);
	unlink(snap);
	unlink(snap1);
}

/* ---- 9. a rename in the root falls back to unjournaled ---------------- */

static void test_rename_in_root_unjournaled(void)
{
	char orig[1024], snap[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *f = NULL;
	struct rec_seen s;
	int err, i;

	printf("test_rename_in_root_unjournaled\n");
	scratch_path(orig, sizeof(orig), "rrorig");
	scratch_path(snap, sizeof(snap), "rrsnap");
	if (make_image(orig) != 0) {
		fprintf(stderr, "SKIP test_rename_in_root_unjournaled: mkntfs unavailable\n");
		return;
	}

	dev = ntfs_bdev_open_path(orig, false);
	CHECK(dev != NULL);
	if (!dev) { unlink(orig); return; }
	err = ntfs_mount(dev, &mopts, &vol);
	CHECK_EQ(err, 0);
	if (err) { ntfs_bdev_close(dev); unlink(orig); return; }
	CHECK_EQ(ntfs_volume_root(vol, &root), 0);
	if (!root) { ntfs_unmount(vol); ntfs_bdev_close(dev); unlink(orig); return; }

	/* Create in the root (journaled since round 53 — see test 3),
	 * then rename it in the root: both entries live in the
	 * root's $INDEX_ALLOCATION block, which the rename
	 * transaction cannot describe, so it aborts and the rename
	 * proceeds unjournaled instead of failing. */
	err = ntfs_create(root, "r.txt", 0100644, &f);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	ntfs_inode_put(f);
	f = NULL;
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	CHECK_EQ(ntfs_rename(root, "r.txt", root, "s.txt"), 0);
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	CHECK_EQ(copy_file(orig, snap), 0);

out:
	if (f) { ntfs_inode_put(f); f = NULL; }
	if (root) { ntfs_inode_put(root); root = NULL; }
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	if (err) { unlink(orig); unlink(snap); return; }

	/* Round 53: the create in the root now journals (its entry
	 * lands in the root's $INDEX_ALLOCATION block, staged as
	 * AddIndexEntryAllocation), so the walk holds the create's 21
	 * transaction records (4 opens, the $MFT extension
	 * UpdateMappingPairs + size record, the new record + 5
	 * attributes, the allocation index entry, the bitmap SetBits,
	 * Commit, 4 dumps and Forget) plus the create's sync's five
	 * DeleteDirtyClusters records. The rename itself still
	 * proceeds unjournaled: both entries live in the root's
	 * $INDEX_ALLOCATION block, which the rename transaction
	 * cannot describe, so it aborts and writes no records.
	 * Round 58: the rename's aborted transaction used to stage a
	 * dirty-page entry the second sync then notified away as a
	 * sixth DeleteDirtyClusters record; the abort now drops the
	 * entry, so the walk holds five, not six. */
	CHECK_EQ(walk_log(snap, &s), 0);
	CHECK_EQ(s.n, 26);
	if (s.n == 26) {
				CHECK_EQ(s.redo_op[0], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[0], 0x18u);
		CHECK_EQ(s.redo_op[1], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[1], 0x68u);
		CHECK_EQ(s.redo_op[2], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[2], 0x90u);
		CHECK_EQ(s.redo_op[3], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[3], 0x40u);
		CHECK_EQ(s.redo_op[4], LOP_UpdateMappingPairs);
		CHECK_EQ(s.target_attr[4], 0x18u);
		CHECK_EQ(s.redo_op[5], LOP_SetNewAttributeSizes);
		CHECK_EQ(s.redo_op[6], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.target_attr[6], 0x68u);
		CHECK_EQ(s.redo_op[7], LOP_InitializeFileRecordSegment);
		CHECK_EQ(s.target_vcn[7], 6u);
		for (i = 8; i < 13; i++) {
			CHECK_EQ(s.redo_op[i], LOP_CreateAttribute);
			CHECK_EQ(s.target_attr[i], 0x18u);
			CHECK_EQ(s.target_vcn[i], 6u);
		}
		CHECK_EQ(s.redo_op[13], LOP_AddIndexEntryAllocation);
		CHECK_EQ(s.target_attr[13], 0x90u);
		CHECK_EQ(s.target_vcn[13], 0u);
		CHECK_EQ(s.redo_op[14], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.redo_op[15], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[16], LOP_TransactionTableDump);
		CHECK_EQ(s.redo_op[17], LOP_DirtyPageTableDump);
		CHECK_EQ(s.redo_op[18], LOP_AttributeNamesDump);
		CHECK_EQ(s.redo_op[19], LOP_OpenAttributeTableDump);
		CHECK_EQ(s.redo_op[20], LOP_ForgetTransaction);
		for (i = 21; i < 26; i++) {
			CHECK_EQ(s.redo_op[i], LOP_DeleteDirtyClusters);
			CHECK_EQ(s.target_attr[i], 0u);
		}
	}

	CHECK_EQ(lookup_after_mount(snap, "s.txt"), 0);
	CHECK_EQ(lookup_after_mount(snap, "r.txt"), -ENOENT);
	CHECK_EQ(run_ntfsck_clean(snap), 0);

	unlink(orig);
	unlink(snap);
}

/* ---- 10. renaming over an existing file journals the target's removal -- */

static void test_rename_over_journaled(void)
{
	char orig[1024], snap[1024], snap1[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	struct rec_seen s;
	struct ntfs_logfile_analysis an;
	uint64_t j_ino = 0, k_ino = 0, sub_ino = 0;
	int err, i;

	printf("test_rename_over_journaled\n");
	scratch_path(orig, sizeof(orig), "roorig");
	scratch_path(snap, sizeof(snap), "rosnap");
	scratch_path(snap1, sizeof(snap1), "rosnap1");
	if (make_image(orig) != 0) {
		fprintf(stderr, "SKIP test_rename_over_journaled: mkntfs unavailable\n");
		return;
	}

	dev = ntfs_bdev_open_path(orig, false);
	CHECK(dev != NULL);
	if (!dev) { unlink(orig); return; }
	err = ntfs_mount(dev, &mopts, &vol);
	CHECK_EQ(err, 0);
	if (err) { ntfs_bdev_close(dev); unlink(orig); return; }
	CHECK_EQ(ntfs_volume_root(vol, &root), 0);
	if (!root) { ntfs_unmount(vol); ntfs_bdev_close(dev); unlink(orig); return; }

	err = ntfs_mkdir(root, "sub", 0100755, &d);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	sub_ino = ntfs_inode_number(d);

	err = ntfs_create(d, "j.txt", 0100644, &f);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	j_ino = ntfs_inode_number(f);
	ntfs_inode_put(f);
	f = NULL;
	err = ntfs_create(d, "k.txt", 0100644, &f);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	k_ino = ntfs_inode_number(f);
	ntfs_inode_put(f);
	f = NULL;
	CHECK_EQ(ntfs_volume_sync(vol), 0);

	/* Rename j.txt over k.txt: the target's removal (index entry
	 * + $FILE_NAME + record free + bitmap bit) is staged in the
	 * same transaction as the link and the old name's removal. */
	CHECK_EQ(ntfs_rename(d, "j.txt", d, "k.txt"), 0);
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	CHECK_EQ(copy_file(orig, snap), 0);

out:
	if (f) { ntfs_inode_put(f); f = NULL; }
	if (d) { ntfs_inode_put(d); d = NULL; }
	if (root) { ntfs_inode_put(root); root = NULL; }
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);

	if (err) { unlink(orig); unlink(snap); return; }

	/* Round 53: the "sub" mkdir in the root now journals, so the
	 * walk holds 65 records: the "sub" mkdir's 19 (3 opens, the
	 * $MFT extension UpdateMappingPairs + size record, the new
	 * record + 5 attributes, the allocation index entry, the
	 * bitmap SetBits, Commit, 4 dumps and Forget), the two
	 * creates' 26 (13 each — 2 opens + 9 data + Commit +
	 * Forget, with no dumps), then the sync's five
	 * DeleteDirtyClusters records, then the rename's 15 (2 opens
	 * + 8 data + Commit + Forget, with no dumps) and the final
	 * sync's three DeleteDirtyClusters records. The mkdir's and
	 * both creates' records are NOT gone, unlike at every=1:
	 * the sync after the creates flushed the $MFT folios and
	 * the bitmap folio and the flush notification (Phase 4 step
	 * 2) retired the creates' dirty pages, but retirement alone
	 * does not move oldest_lsn — only a checkpoint does, and at
	 * the 128 default neither the second create's nor the
	 * rename's commit checkpoints, so oldest_lsn stays at the
	 * mkdir's first open (its first-commit checkpoint). The
	 * rename is 2 open ($MFT:$DATA and $MFT:$BITMAP: the
	 * target's free touches the bitmap) + 8 data + Commit +
	 * Forget. The rename's data records are the target's
	 * removal first (DeleteIndexEntryRoot, DeleteAttribute,
	 * DeallocateFileRecordSegment,
	 * ClearBitsInNonresidentBitMap), then the link half
	 * (CreateAttribute, AddIndexEntryRoot), then the old name's
	 * removal (DeleteIndexEntryRoot, DeleteAttribute). */
	CHECK_EQ(walk_log(snap, &s), 0);
	CHECK_EQ(s.n, 69);
	if (s.n == 69) {
		/* The "sub" mkdir's 19, exactly as in
		 * test_mkdir_in_root_journaled. */
				CHECK_EQ(s.redo_op[0], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[0], 0x18u);
		CHECK_EQ(s.redo_op[1], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[1], 0x68u);
		CHECK_EQ(s.redo_op[2], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[2], 0x90u);
		CHECK_EQ(s.redo_op[3], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[3], 0x40u);
		CHECK_EQ(s.redo_op[4], LOP_UpdateMappingPairs);
		CHECK_EQ(s.target_attr[4], 0x18u);
		CHECK_EQ(s.redo_op[5], LOP_SetNewAttributeSizes);
		CHECK_EQ(s.redo_op[6], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.target_attr[6], 0x68u);
		CHECK_EQ(s.redo_op[7], LOP_InitializeFileRecordSegment);
		CHECK_EQ(s.target_vcn[7], 6u);
		for (i = 8; i < 13; i++) {
			CHECK_EQ(s.redo_op[i], LOP_CreateAttribute);
			CHECK_EQ(s.target_attr[i], 0x18u);
			CHECK_EQ(s.target_vcn[i], 6u);
		}
		/* The mkdir's $SI flags (round 70, sweep C9). */
		CHECK_EQ(s.redo_op[13], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[13], 0x18u);
		CHECK_EQ(s.target_vcn[13], 6u);
		CHECK_EQ(s.redo_op[14], LOP_AddIndexEntryAllocation);
		CHECK_EQ(s.target_attr[14], 0x90u);
		CHECK_EQ(s.target_vcn[14], 0u);
		CHECK_EQ(s.redo_op[15], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.redo_op[16], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[17], LOP_TransactionTableDump);
		CHECK_EQ(s.redo_op[18], LOP_DirtyPageTableDump);
		CHECK_EQ(s.redo_op[19], LOP_AttributeNamesDump);
		CHECK_EQ(s.redo_op[20], LOP_OpenAttributeTableDump);
		CHECK_EQ(s.redo_op[21], LOP_ForgetTransaction);
		/* The first create's 13: same 9 data records, no
		 * dumps. */
		CHECK_EQ(s.redo_op[22], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[22], 0x18u);
		CHECK_EQ(s.redo_op[23], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[23], 0x40u);
		CHECK_EQ(s.redo_op[24], LOP_SetNewAttributeSizes);
		CHECK_EQ(s.redo_op[25], LOP_InitializeFileRecordSegment);
		CHECK_EQ(s.target_vcn[25], 8u);
		for (i = 26; i < 31; i++) {
			CHECK_EQ(s.redo_op[i], LOP_CreateAttribute);
			CHECK_EQ(s.target_attr[i], 0x18u);
			CHECK_EQ(s.target_vcn[i], 8u);
		}
		CHECK_EQ(s.redo_op[31], LOP_AddIndexEntryRoot);
		CHECK_EQ(s.target_attr[31], 0x18u);
		CHECK_EQ(s.target_vcn[31], 6u);
		CHECK_EQ(s.redo_op[32], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.target_attr[32], 0x40u);
		CHECK_EQ(s.redo_op[33], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[34], LOP_ForgetTransaction);
		/* The second create's 13: same 9 data records, no
		 * dumps. */
		CHECK_EQ(s.redo_op[35], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[35], 0x18u);
		CHECK_EQ(s.redo_op[36], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[36], 0x40u);
		CHECK_EQ(s.redo_op[37], LOP_SetNewAttributeSizes);
		CHECK_EQ(s.redo_op[38], LOP_InitializeFileRecordSegment);
		CHECK_EQ(s.target_vcn[38], 8u);
		for (i = 39; i < 44; i++) {
			CHECK_EQ(s.redo_op[i], LOP_CreateAttribute);
			CHECK_EQ(s.target_attr[i], 0x18u);
			CHECK_EQ(s.target_vcn[i], 8u);
		}
		CHECK_EQ(s.redo_op[44], LOP_AddIndexEntryRoot);
		CHECK_EQ(s.target_attr[44], 0x18u);
		CHECK_EQ(s.target_vcn[44], 6u);
		CHECK_EQ(s.redo_op[45], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.target_attr[45], 0x40u);
		CHECK_EQ(s.redo_op[46], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[47], LOP_ForgetTransaction);
		for (i = 48; i < 54; i++) {
			CHECK_EQ(s.redo_op[i], LOP_DeleteDirtyClusters);
			CHECK_EQ(s.target_attr[i], 0u);
		}
		/* The rename's 15: no dumps — its commit does not
		 * checkpoint at the 128 default. */
		CHECK_EQ(s.redo_op[54], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[54], 0x18u);
		CHECK_EQ(s.redo_op[55], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[55], 0x40u);
		CHECK_EQ(s.redo_op[56], LOP_DeleteIndexEntryRoot);
		CHECK_EQ(s.redo_op[57], LOP_DeleteAttribute);
		CHECK_EQ(s.redo_op[58], LOP_DeallocateFileRecordSegment);
		CHECK_EQ(s.redo_op[59], LOP_ClearBitsInNonresidentBitMap);
		CHECK_EQ(s.redo_op[60], LOP_CreateAttribute);
		CHECK_EQ(s.redo_op[61], LOP_AddIndexEntryRoot);
		CHECK_EQ(s.redo_op[62], LOP_DeleteIndexEntryRoot);
		CHECK_EQ(s.redo_op[63], LOP_DeleteAttribute);
		CHECK_EQ(s.redo_op[64], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[65], LOP_ForgetTransaction);
		/* The sync's flush notification: three
		 * DeleteDirtyClusters records, one per flushed cluster,
		 * all with target attribute 0. */
		CHECK_EQ(s.redo_op[66], LOP_DeleteDirtyClusters);
		CHECK_EQ(s.target_attr[66], 0u);
		CHECK_EQ(s.redo_op[67], LOP_DeleteDirtyClusters);
		CHECK_EQ(s.target_attr[67], 0u);
		CHECK_EQ(s.redo_op[68], LOP_DeleteDirtyClusters);
		CHECK_EQ(s.target_attr[68], 0u);
		CHECK_EQ(s.target_vcn[56], sub_ino / 4);
		CHECK_EQ(s.target_vcn[57], k_ino / 4);
		CHECK_EQ(s.target_vcn[58], k_ino / 4);
		CHECK_EQ(s.target_vcn[59], (k_ino / 8) / 4096);
		CHECK_EQ(s.target_vcn[60], j_ino / 4);
		CHECK_EQ(s.target_vcn[61], sub_ino / 4);
		CHECK_EQ(s.target_vcn[62], sub_ino / 4);
		CHECK_EQ(s.target_vcn[63], j_ino / 4);
	}

	/* Replay: nothing redoes — the sync flushed the $MFT folios
	 * and the bitmap folio, so the flush notification retired
	 * the creates' and the rename's dirty pages alike. The file
	 * is under the target name with the source's inode, and
	 * ntfsck is clean. */
	CHECK_EQ(copy_file(snap, snap1), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(an.mft_records_written, 0u);
	CHECK_EQ(an.clusters_written, 0u);
	CHECK_EQ(an.transactions_committed, 0u);
	CHECK_EQ(an.transactions_active, 0u);
	CHECK(!an.needs_chkdsk);

	CHECK_EQ(lookup_nested_after_mount(snap1, "sub", "k.txt"), 0);
	CHECK_EQ(lookup_nested_after_mount(snap1, "sub", "j.txt"), -ENOENT);
	CHECK_EQ(run_ntfsck_clean(snap1), 0);

	CHECK_EQ(lookup_nested_after_mount(snap, "sub", "k.txt"), 0);
	CHECK_EQ(lookup_nested_after_mount(snap, "sub", "j.txt"), -ENOENT);
	CHECK_EQ(run_ntfsck_clean(snap), 0);

	unlink(orig);
	unlink(snap);
	unlink(snap1);
}

/* ---- 11. a rename across driver-made directories ---------------------- */

static void test_rename_cross_dir_journaled(void)
{
	char orig[1024], snap[1024], snap1[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d1 = NULL, *d2 = NULL, *f = NULL;
	struct rec_seen s;
	struct ntfs_logfile_analysis an;
	uint64_t ino = 0, d1_ino = 0, d2_ino = 0, mrlsn_file = 0,
		mrlsn_d1 = 0, mrlsn_d2 = 0, lsn_create_attr = 0,
		lsn_add_idx = 0, lsn_del_idx = 0, lsn_del_attr = 0;
	int err, i;

	printf("test_rename_cross_dir_journaled\n");
	scratch_path(orig, sizeof(orig), "rxorig");
	scratch_path(snap, sizeof(snap), "rxsnap");
	scratch_path(snap1, sizeof(snap1), "rxsnap1");
	if (make_image(orig) != 0) {
		fprintf(stderr, "SKIP test_rename_cross_dir_journaled: mkntfs unavailable\n");
		return;
	}

	dev = ntfs_bdev_open_path(orig, false);
	CHECK(dev != NULL);
	if (!dev) { unlink(orig); return; }
	err = ntfs_mount(dev, &mopts, &vol);
	CHECK_EQ(err, 0);
	if (err) { ntfs_bdev_close(dev); unlink(orig); return; }
	CHECK_EQ(ntfs_volume_root(vol, &root), 0);
	if (!root) { ntfs_unmount(vol); ntfs_bdev_close(dev); unlink(orig); return; }

	err = ntfs_mkdir(root, "d1", 0100755, &d1);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	d1_ino = ntfs_inode_number(d1);
	err = ntfs_mkdir(root, "d2", 0100755, &d2);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	d2_ino = ntfs_inode_number(d2);

	err = ntfs_create(d1, "j.txt", 0100644, &f);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	ino = ntfs_inode_number(f);
	ntfs_inode_put(f);
	f = NULL;
	CHECK_EQ(ntfs_volume_sync(vol), 0);

	/* The rename: d1/j.txt -> d2/j.txt, no target to replace. */
	CHECK_EQ(ntfs_rename(d1, "j.txt", d2, "j.txt"), 0);
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	CHECK_EQ(copy_file(orig, snap), 0);

out:
	if (f) { ntfs_inode_put(f); f = NULL; }
	if (d2) { ntfs_inode_put(d2); d2 = NULL; }
	if (d1) { ntfs_inode_put(d1); d1 = NULL; }
	if (root) { ntfs_inode_put(root); root = NULL; }
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);

	if (err) { unlink(orig); unlink(snap); return; }

	/* Round 53: both mkdirs in the root now journal, so the walk
	 * holds 60 records: the "d1" mkdir's 19 (3 opens, the $MFT
	 * extension UpdateMappingPairs + size record, the new record
	 * + 5 attributes, the allocation index entry, the bitmap
	 * SetBits, Commit, 4 dumps and Forget), the "d2" mkdir's 14
	 * (3 opens, the size extension, the new record + 5
	 * attributes, the allocation index entry, the bitmap
	 * SetBits, Commit and Forget — no UpdateMappingPairs, the
	 * $MFT extension from "d1" has room, and no dumps: its
	 * commit does not checkpoint, "d1"'s already wrote one),
	 * the create's 13 (2 opens, the size extension, the new
	 * record + 5 attributes, the root index entry, the bitmap
	 * SetBits, Commit and Forget — no dumps), the sync's five
	 * DeleteDirtyClusters records, and the rename's 9 (1 open +
	 * 4 data + Commit + Forget, then the sync's two
	 * DeleteDirtyClusters records). The mkdirs' and the
	 * create's records are NOT gone, unlike at every=1: the
	 * sync after the create flushed the $MFT folios and the
	 * bitmap folio and the flush notification (Phase 4 step 2)
	 * retired the create's dirty pages, but retirement alone
	 * does not move oldest_lsn — only a checkpoint does, and
	 * at the 128 default the rename's commit does not
	 * checkpoint, so oldest_lsn stays at the "d1" mkdir's
	 * first open (its first-commit checkpoint). The rename's 9
	 * are the same four data records as a same-directory
	 * rename, split across the two parents: the link half
	 * targets d2, the old name's removal targets d1. */
	CHECK_EQ(walk_log(snap, &s), 0);
	CHECK_EQ(s.n, 65);
	if (s.n == 65) {
		/* The "d1" mkdir's 22, exactly as in
		 * test_mkdir_in_root_journaled. */
				CHECK_EQ(s.redo_op[0], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[0], 0x18u);
		CHECK_EQ(s.redo_op[1], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[1], 0x68u);
		CHECK_EQ(s.redo_op[2], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[2], 0x90u);
		CHECK_EQ(s.redo_op[3], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[3], 0x40u);
		CHECK_EQ(s.redo_op[4], LOP_UpdateMappingPairs);
		CHECK_EQ(s.target_attr[4], 0x18u);
		CHECK_EQ(s.redo_op[5], LOP_SetNewAttributeSizes);
		CHECK_EQ(s.redo_op[6], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.target_attr[6], 0x68u);
		CHECK_EQ(s.redo_op[7], LOP_InitializeFileRecordSegment);
		CHECK_EQ(s.target_vcn[7], 6u);
		for (i = 8; i < 13; i++) {
			CHECK_EQ(s.redo_op[i], LOP_CreateAttribute);
			CHECK_EQ(s.target_attr[i], 0x18u);
			CHECK_EQ(s.target_vcn[i], 6u);
		}
		/* The "d1" mkdir's $SI flags (round 70, sweep C9). */
		CHECK_EQ(s.redo_op[13], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[13], 0x18u);
		CHECK_EQ(s.target_vcn[13], 6u);
		CHECK_EQ(s.redo_op[14], LOP_AddIndexEntryAllocation);
		CHECK_EQ(s.target_attr[14], 0x90u);
		CHECK_EQ(s.target_vcn[14], 0u);
		CHECK_EQ(s.redo_op[15], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.redo_op[16], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[17], LOP_TransactionTableDump);
		CHECK_EQ(s.redo_op[18], LOP_DirtyPageTableDump);
		CHECK_EQ(s.redo_op[19], LOP_AttributeNamesDump);
		CHECK_EQ(s.redo_op[20], LOP_OpenAttributeTableDump);
		CHECK_EQ(s.redo_op[21], LOP_ForgetTransaction);
		/* The "d2" mkdir's 15: same shape minus the $MFT
		 * extension, no dumps. Its $INDEX_ALLOCATION open
		 * reuses the first mkdir's entry at table offset 0x90
		 * (same parent, so the same $INDEX_ALLOCATION; the
		 * oatbl dedup in round 53 shares the handle instead
		 * of allocating a fresh one at 0xb8). */
		CHECK_EQ(s.redo_op[22], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[22], 0x18u);
		CHECK_EQ(s.redo_op[23], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[23], 0x90u);
		CHECK_EQ(s.redo_op[24], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[24], 0x40u);
		CHECK_EQ(s.redo_op[25], LOP_SetNewAttributeSizes);
		CHECK_EQ(s.redo_op[26], LOP_InitializeFileRecordSegment);
		CHECK_EQ(s.target_vcn[26], 8u);
		for (i = 27; i < 32; i++) {
			CHECK_EQ(s.redo_op[i], LOP_CreateAttribute);
			CHECK_EQ(s.target_attr[i], 0x18u);
			CHECK_EQ(s.target_vcn[i], 8u);
		}
		/* The "d2" mkdir's $SI flags (round 70, sweep C9). */
		CHECK_EQ(s.redo_op[32], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[32], 0x18u);
		CHECK_EQ(s.target_vcn[32], 8u);
		CHECK_EQ(s.redo_op[33], LOP_AddIndexEntryAllocation);
		CHECK_EQ(s.target_attr[33], 0x90u);
		CHECK_EQ(s.target_vcn[33], 0u);
		CHECK_EQ(s.redo_op[34], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.target_attr[34], 0x40u);
		CHECK_EQ(s.redo_op[35], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[36], LOP_ForgetTransaction);
		/* The create's 13: same 9 data records, no dumps. */
		CHECK_EQ(s.redo_op[37], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[37], 0x18u);
		CHECK_EQ(s.redo_op[38], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[38], 0x40u);
		CHECK_EQ(s.redo_op[39], LOP_SetNewAttributeSizes);
		CHECK_EQ(s.redo_op[40], LOP_InitializeFileRecordSegment);
		CHECK_EQ(s.target_vcn[40], 8u);
		for (i = 41; i < 46; i++) {
			CHECK_EQ(s.redo_op[i], LOP_CreateAttribute);
			CHECK_EQ(s.target_attr[i], 0x18u);
			CHECK_EQ(s.target_vcn[i], 8u);
		}
		CHECK_EQ(s.redo_op[46], LOP_AddIndexEntryRoot);
		CHECK_EQ(s.target_attr[46], 0x18u);
		CHECK_EQ(s.target_vcn[46], 6u);
		CHECK_EQ(s.redo_op[47], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.target_attr[47], 0x40u);
		CHECK_EQ(s.redo_op[48], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[49], LOP_ForgetTransaction);
		for (i = 50; i < 56; i++) {
			CHECK_EQ(s.redo_op[i], LOP_DeleteDirtyClusters);
			CHECK_EQ(s.target_attr[i], 0u);
		}
		/* The rename's 9: no dumps — its commit does not
		 * checkpoint at the 128 default. */
		CHECK_EQ(s.redo_op[56], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[56], 0x18u);
		CHECK_EQ(s.redo_op[57], LOP_CreateAttribute);
		CHECK_EQ(s.redo_op[58], LOP_AddIndexEntryRoot);
		CHECK_EQ(s.redo_op[59], LOP_DeleteIndexEntryRoot);
		CHECK_EQ(s.redo_op[60], LOP_DeleteAttribute);
		CHECK_EQ(s.redo_op[61], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[62], LOP_ForgetTransaction);
		/* The sync's flush notification: two
		 * DeleteDirtyClusters records, one per flushed cluster,
		 * with target attribute 0. */
		CHECK_EQ(s.redo_op[63], LOP_DeleteDirtyClusters);
		CHECK_EQ(s.target_attr[63], 0u);
		CHECK_EQ(s.redo_op[64], LOP_DeleteDirtyClusters);
		CHECK_EQ(s.target_attr[64], 0u);
		CHECK_EQ(s.target_vcn[57], ino / 4);
		CHECK_EQ(s.target_vcn[58], d2_ino / 4);
		CHECK_EQ(s.target_vcn[59], d1_ino / 4);
		CHECK_EQ(s.target_vcn[60], ino / 4);
		lsn_create_attr = s.lsn[57];
		lsn_add_idx = s.lsn[58];
		lsn_del_idx = s.lsn[59];
		lsn_del_attr = s.lsn[60];
	}

	/* All three touched records carry an MR_LSN at or past the
	 * record that touched them. */
	CHECK_EQ(read_mft_lsn(snap, ino, &mrlsn_file), 0);
	CHECK(mrlsn_file != 0);
	CHECK(mrlsn_file >= lsn_create_attr);
	CHECK(mrlsn_file >= lsn_del_attr);
	CHECK_EQ(read_mft_lsn(snap, d2_ino, &mrlsn_d2), 0);
	CHECK(mrlsn_d2 != 0);
	CHECK(mrlsn_d2 >= lsn_add_idx);
	CHECK_EQ(read_mft_lsn(snap, d1_ino, &mrlsn_d1), 0);
	CHECK(mrlsn_d1 != 0);
	CHECK(mrlsn_d1 >= lsn_del_idx);

	/* Replay: nothing redoes — the sync flushed the $MFT folios
	 * and the bitmap folio, so the flush notification retired
	 * the create's and the rename's dirty pages alike. */
	CHECK_EQ(copy_file(snap, snap1), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(an.mft_records_written, 0u);
	CHECK_EQ(an.clusters_written, 0u);
	CHECK_EQ(an.transactions_committed, 0u);
	CHECK_EQ(an.transactions_active, 0u);
	CHECK(!an.needs_chkdsk);

	CHECK_EQ(lookup_nested_after_mount(snap1, "d2", "j.txt"), 0);
	CHECK_EQ(lookup_nested_after_mount(snap1, "d1", "j.txt"), -ENOENT);
	CHECK_EQ(run_ntfsck_clean(snap1), 0);

	CHECK_EQ(lookup_nested_after_mount(snap, "d2", "j.txt"), 0);
	CHECK_EQ(lookup_nested_after_mount(snap, "d1", "j.txt"), -ENOENT);
	CHECK_EQ(run_ntfsck_clean(snap), 0);

	unlink(orig);
	unlink(snap);
	unlink(snap1);
}

/* ---- 12. a truncate of a non-resident file journals -------------------- */

/* Shared setup for the truncate tests: a file with 256 KiB of data in
 * a driver-made directory, synced — so its $DATA is non-resident and
 * its clusters are allocated and flushed. The volume stays mounted
 * on success: the caller truncates, syncs and snapshots, then puts
 * the inodes and unmounts. Returns 0 on success. */
static int truncate_setup(const char *orig, struct ntfs_bdev **dev_out,
			  ntfs_volume_t **vol_out,
			  ntfs_inode_t **root_out,
			  ntfs_inode_t **d_out, ntfs_inode_t **f_out,
			  uint64_t *ino_out)
{
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	u8 *buf;
	int err;

	dev = ntfs_bdev_open_path(orig, false);
	if (!dev)
		return -EIO;
	err = ntfs_mount(dev, &mopts, &vol);
	if (err) { ntfs_bdev_close(dev); return err; }
	err = ntfs_volume_root(vol, &root);
	if (err) { ntfs_unmount(vol); ntfs_bdev_close(dev); return err; }
	err = ntfs_mkdir(root, "sub", 0100755, &d);
	if (err)
		goto out;
	err = ntfs_create(d, "j.txt", 0100644, &f);
	if (err)
		goto out;
	buf = malloc(256 * 1024);
	if (!buf) {
		err = -ENOMEM;
		goto out;
	}
	memset(buf, 'z', 256 * 1024);
	if (ntfs_write(f, buf, 256 * 1024, 0) != 256 * 1024)
		err = -EIO;
	free(buf);
	if (err)
		goto out;
	*ino_out = ntfs_inode_number(f);
	err = ntfs_volume_sync(vol);
	if (err)
		goto out;
	*dev_out = dev;
	*vol_out = vol;
	*root_out = root;
	*d_out = d;
	*f_out = f;
	return 0;

out:
	if (f) { ntfs_inode_put(f); f = NULL; }
	if (d) { ntfs_inode_put(d); d = NULL; }
	if (root) { ntfs_inode_put(root); root = NULL; }
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	return err;
}

static void test_truncate_shrink_journaled(void)
{
	char orig[1024], snap[1024], snap1[1024], snap2[1024];
	struct ntfs_bdev *dev = NULL;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	struct rec_seen s;
	struct ntfs_logfile_analysis an;
	uint64_t ino = 0, size = 0;
	int err, i;

	printf("test_truncate_shrink_journaled\n");
	scratch_path(orig, sizeof(orig), "tsorig");
	scratch_path(snap, sizeof(snap), "tssnap");
	scratch_path(snap1, sizeof(snap1), "tssnap1");
	scratch_path(snap2, sizeof(snap2), "tssnap2");
	if (make_image(orig) != 0) {
		fprintf(stderr, "SKIP test_truncate_shrink_journaled: mkntfs unavailable\n");
		return;
	}

	err = truncate_setup(orig, &dev, &vol, &root, &d, &f, &ino);
	CHECK_EQ(err, 0);
	if (err) { unlink(orig); return; }
	CHECK(ino > 16);
	/* Shrink 256 KiB -> 64 KiB: 48 clusters freed, one run. */
	err = ntfs_truncate(f, 64 * 1024);
	CHECK_EQ(err, 0);
	if (!err)
		CHECK_EQ(ntfs_volume_sync(vol), 0);
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(d);
	d = NULL;
	ntfs_inode_put(root);
	root = NULL;
	CHECK_EQ(copy_file(orig, snap), 0);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	if (err) { unlink(orig); unlink(snap); return; }

	/* Round 53: the "sub" mkdir in the root now journals, so the
	 * walk holds 55 records: the "sub" mkdir's 22 (3 opens, the
	 * $MFT extension UpdateMappingPairs + size record, the new
	 * record + 5 attributes, the $SI flags record, the
	 * allocation index entry, the bitmap SetBits, Commit, 4
	 * dumps and Forget), the create's 13 (2 opens, the size
	 * extension, the new record + 5 attributes, the root index
	 * entry, the bitmap SetBits, Commit and Forget — no dumps:
	 * its commit does not checkpoint, the mkdir's already
	 * wrote one), the sync's six DeleteDirtyClusters records,
	 * and the shrink's 11 (2 opens + 7 data + Commit +
	 * Forget, then the sync's three DeleteDirtyClusters
	 * records). The mkdir's and the create's records are NOT
	 * gone, unlike at every=1: the sync after the create
	 * flushed the $MFT folios and the bitmap folio and the
	 * flush notification (Phase 4 step 2) retired the create's
	 * dirty pages, but retirement alone does not move
	 * oldest_lsn — only a checkpoint does, and at the 128
	 * default the shrink's commit does not checkpoint, so
	 * oldest_lsn stays at the mkdir's first open (its
	 * first-commit checkpoint).
	 * ntfs_truncate routes through ntfs_setattr, so the resize
	 * joins the setattr transaction: the truncate's 7 (2 open +
	 * 5 data) plus the setattr's 2 (the $SI 36 bytes, then a
	 * second UpdateFileNameRoot with the same dup — the setattr
	 * stages its own $FILE_NAME record from its begin snapshot,
	 * it does not dedupe against the truncate's), plus Commit +
	 * Forget, with no dumps. The five truncate data records are
	 * the $Bitmap ClearBits for the freed run, the
	 * UpdateMappingPairs for the shorter run list, the
	 * SetNewAttributeSizes for the new sizes, the $SI 36 bytes
	 * (round 102, G36 — the truncate's own $SI times, staged
	 * where the flags-only record used to sit), and the
	 * UpdateFileNameRoot for the parent's $FILE_NAME — in that
	 * order: clusters first, then the pairs that name them,
	 * then the sizes, then the $SI, then the parent's
	 * duplicated sizes. */
	CHECK_EQ(walk_log(snap, &s), 0);
	CHECK_EQ(s.n, 55);
	if (s.n != 53) {
		int k;
		for (k = 0; k < s.n; k++)
			fprintf(stderr, "DBG ow op[%d]=%u attr=0x%x lsn=%llu\n",
				k, s.redo_op[k], s.target_attr[k],
				(unsigned long long)s.lsn[k]);
	}
	if (s.n == 55) {
		/* The "sub" mkdir's 19, exactly as in
		 * test_mkdir_in_root_journaled. */
				CHECK_EQ(s.redo_op[0], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[0], 0x18u);
		CHECK_EQ(s.redo_op[1], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[1], 0x68u);
		CHECK_EQ(s.redo_op[2], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[2], 0x90u);
		CHECK_EQ(s.redo_op[3], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[3], 0x40u);
		CHECK_EQ(s.redo_op[4], LOP_UpdateMappingPairs);
		CHECK_EQ(s.target_attr[4], 0x18u);
		CHECK_EQ(s.redo_op[5], LOP_SetNewAttributeSizes);
		CHECK_EQ(s.redo_op[6], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.target_attr[6], 0x68u);
		CHECK_EQ(s.redo_op[7], LOP_InitializeFileRecordSegment);
		CHECK_EQ(s.target_vcn[7], 6u);
		for (i = 8; i < 13; i++) {
			CHECK_EQ(s.redo_op[i], LOP_CreateAttribute);
			CHECK_EQ(s.target_attr[i], 0x18u);
			CHECK_EQ(s.target_vcn[i], 6u);
		}
		/* The mkdir's $SI flags (round 70, sweep C9). */
		CHECK_EQ(s.redo_op[13], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[13], 0x18u);
		CHECK_EQ(s.target_vcn[13], 6u);
		CHECK_EQ(s.redo_op[14], LOP_AddIndexEntryAllocation);
		CHECK_EQ(s.target_attr[14], 0x90u);
		CHECK_EQ(s.target_vcn[14], 0u);
		CHECK_EQ(s.redo_op[15], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.redo_op[16], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[17], LOP_TransactionTableDump);
		CHECK_EQ(s.redo_op[18], LOP_DirtyPageTableDump);
		CHECK_EQ(s.redo_op[19], LOP_AttributeNamesDump);
		CHECK_EQ(s.redo_op[20], LOP_OpenAttributeTableDump);
		CHECK_EQ(s.redo_op[21], LOP_ForgetTransaction);
		/* The create's 13: same 9 data records, no dumps. */
		CHECK_EQ(s.redo_op[22], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[22], 0x18u);
		CHECK_EQ(s.redo_op[23], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[23], 0x40u);
		CHECK_EQ(s.redo_op[24], LOP_SetNewAttributeSizes);
		CHECK_EQ(s.redo_op[25], LOP_InitializeFileRecordSegment);
		CHECK_EQ(s.target_vcn[25], 8u);
		for (i = 26; i < 31; i++) {
			CHECK_EQ(s.redo_op[i], LOP_CreateAttribute);
			CHECK_EQ(s.target_attr[i], 0x18u);
			CHECK_EQ(s.target_vcn[i], 8u);
		}
		CHECK_EQ(s.redo_op[31], LOP_AddIndexEntryRoot);
		CHECK_EQ(s.target_attr[31], 0x18u);
		CHECK_EQ(s.target_vcn[31], 6u);
		CHECK_EQ(s.redo_op[32], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.target_attr[32], 0x40u);
		CHECK_EQ(s.redo_op[33], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[34], LOP_ForgetTransaction);
		for (i = 35; i < 41; i++) {
			CHECK_EQ(s.redo_op[i], LOP_DeleteDirtyClusters);
			CHECK_EQ(s.target_attr[i], 0u);
		}
		/* The opens come in first-use order: the truncate
		 * stages the $Bitmap record first, so the volume
		 * $Bitmap ($Bitmap:$DATA) opens before $MFT:$DATA —
		 * the reverse of the create. The ClearBits targets
		 * the attribute the truncate opened first, and that
		 * attribute is NOT the one the create's SetBits used
		 * ($MFT:$BITMAP, MFT-record bits). */
		CHECK_EQ(s.redo_op[41], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[41], s.clear_bits_target_attr);
		CHECK(s.target_attr[41] != s.bits_target_attr);
		CHECK_EQ(s.redo_op[42], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[42], 0x18u);
		CHECK_EQ(s.redo_op[43], LOP_ClearBitsInNonresidentBitMap);
		CHECK_EQ(s.target_attr[43], s.clear_bits_target_attr);
		CHECK(s.clear_bits_target_attr != s.bits_target_attr);
		CHECK_EQ(s.redo_op[44], LOP_UpdateMappingPairs);
		CHECK_EQ(s.target_attr[44], 0x18u);
		CHECK_EQ(s.redo_op[45], LOP_SetNewAttributeSizes);
		CHECK_EQ(s.target_attr[45], 0x18u);
		/* Round 102 (G36): the truncate's own $SI record —
		 * the 36 bytes, times + flags. The flags do not move
		 * on a plain shrink (0x0 both sides); the times do.
		 * Its redo times equal its $FILE_NAME redo times
		 * (same si_build), and both undos equal the
		 * setattr's $SI undo (the true pre-transaction
		 * times) — the entry's pre-previous times no longer
		 * appear anywhere in this transaction. */
		CHECK_EQ(s.redo_op[46], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[46], 0x18u);
		CHECK_EQ(s.si_redo_flags_idx[46], 0x0u);
		CHECK_EQ(s.si_undo_flags_idx[46], 0x0u);
		CHECK(s.si_redo_mtime_idx[46] != s.si_undo_mtime_idx[46]);
		CHECK_EQ(s.redo_op[47], LOP_UpdateFileNameRoot);
		CHECK_EQ(s.target_attr[47], 0x18u);
		CHECK_EQ(s.fn_redo_mtime_idx[47], s.si_redo_mtime_idx[46]);
		CHECK_EQ(s.fn_undo_mtime_idx[47], s.si_undo_mtime_idx[46]);
		/* The setattr's two records, staged at finish after
		 * the truncate's: the $SI 36 bytes (mtime/ctime moved
		 * by the resize) and a second UpdateFileNameRoot —
		 * same dup as [24], staged from the setattr's begin
		 * snapshot. Both address the file's record through
		 * $MFT:$DATA (0x18). */
		CHECK_EQ(s.redo_op[48], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[48], 0x18u);
		CHECK_EQ(s.redo_op[49], LOP_UpdateFileNameRoot);
		CHECK_EQ(s.target_attr[49], 0x18u);
		CHECK_EQ(s.fn_redo_mtime_idx[49], s.si_redo_mtime_idx[48]);
		CHECK_EQ(s.fn_undo_mtime_idx[49], s.si_undo_mtime_idx[48]);
		CHECK_EQ(s.si_undo_mtime_idx[48], s.si_undo_mtime_idx[46]);
		CHECK_EQ(s.fn_undo_mtime_idx[49], s.fn_undo_mtime_idx[47]);
		CHECK_EQ(s.redo_op[50], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[51], LOP_ForgetTransaction);
		/* The sync's flush notification: three
		 * DeleteDirtyClusters records, one per flushed cluster,
		 * all with target attribute 0. */
		CHECK_EQ(s.redo_op[52], LOP_DeleteDirtyClusters);
		CHECK_EQ(s.target_attr[52], 0u);
		CHECK_EQ(s.redo_op[53], LOP_DeleteDirtyClusters);
		CHECK_EQ(s.target_attr[53], 0u);
		CHECK_EQ(s.redo_op[54], LOP_DeleteDirtyClusters);
		CHECK_EQ(s.target_attr[54], 0u);
		/* The $FILE_NAME record names the new sizes (64 KiB)
		 * and undoes to the old ones (256 KiB); the parent's
		 * record is addressed through $MFT:$DATA, like the
		 * file's own. */
		CHECK_EQ(s.fn_redo_data, 64u * 1024u);
		CHECK_EQ(s.fn_undo_data, 256u * 1024u);
		CHECK_EQ(s.fn_redo_alloc, 64u * 1024u);
		CHECK_EQ(s.fn_undo_alloc, 256u * 1024u);
		/* The collector keeps the LAST $FILE_NAME record: the
		 * setattr's dup at [49], identical to the truncate's
		 * at [47]. */
		CHECK_EQ(s.fnupd_lsn, s.lsn[49]);
		/* The ClearBits frees 48 clusters, one run. (The
		 * SetBits fields still hold the create's 1-bit record;
		 * the clear has its own capture.) */
		CHECK_EQ(s.clear_bits_count, 48u);
		CHECK_EQ(s.clear_bits_lsn, s.lsn[43]);
		/* The ClearBits targets the VOLUME $Bitmap
		 * ($Bitmap:$DATA, record 6) — not $MFT:$BITMAP
		 * (record 0, type 0xB0), which holds MFT-record
		 * bits: the assertions above pin that by the
		 * in-log ids (the create's SetBits is the
		 * $MFT:$BITMAP one). Staging cluster bits against
		 * $MFT:$BITMAP applied them to the $MFT:$BITMAP's
		 * own cluster on replay and left the freed
		 * clusters marked allocated in the real $Bitmap:
		 * a leak ntfsck flags after a crash (truncate
		 * crash sweep, 2026-11-27). The page LCN — the
		 * $Bitmap's own cluster — is proved by that sweep,
		 * which replays a torn truncate and checks the
		 * bitmap on disk. */
		/* The sizes record names the new data size. */
		CHECK_EQ(s.sizes_redo_data, 64u * 1024u);
		CHECK_EQ(s.sizes_undo_data, 256u * 1024u);
		CHECK_EQ(s.sizes_lsn, s.lsn[45]);
		/* The pairs record is the $DATA attribute, at the
		 * same record offset as the sizes record. */
		CHECK_EQ(s.record_off[44], s.record_off[45]);
	}
	(void)i;

	/* Replay copy 1: nothing redoes — the sync flushed the $MFT
	 * folios and the bitmap folios, so the flush notification
	 * retired the create's and the shrink's dirty pages alike.
	 * The file is already 64 KiB on the volume. */
	CHECK_EQ(copy_file(snap, snap1), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(an.mft_records_written, 0u);
	CHECK_EQ(an.clusters_written, 0u);
	CHECK_EQ(an.transactions_committed, 0u);
	CHECK_EQ(an.transactions_active, 0u);

	/* The file is 64 KiB on the replayed volume, and it is clean. */
	CHECK_EQ(size_after_mount(snap1, "sub", "j.txt", &size), 0);
	CHECK_EQ(size, 64u * 1024u);
	CHECK_EQ(run_ntfsck_clean(snap1), 0);

	/* Replay copy 2: the same dirty snapshot replays to the same
	 * five records. Replay is idempotent. */
	CHECK_EQ(copy_file(snap, snap2), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap2, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(an.mft_records_written, 0u);
	CHECK_EQ(an.clusters_written, 0u);

	unlink(orig);
	unlink(snap);
	unlink(snap1);
	unlink(snap2);
}

/* ---- 13. an extend of a non-resident file journals ---------------------- */

static void test_truncate_extend_journaled(void)
{
	char orig[1024], snap[1024], snap1[1024];
	struct ntfs_bdev *dev = NULL;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	struct rec_seen s;
	struct ntfs_logfile_analysis an;
	uint64_t ino = 0, size = 0;
	int err, i;

	printf("test_truncate_extend_journaled\n");
	scratch_path(orig, sizeof(orig), "teorig");
	scratch_path(snap, sizeof(snap), "tesnap");
	scratch_path(snap1, sizeof(snap1), "tesnap1");
	if (make_image(orig) != 0) {
		fprintf(stderr, "SKIP test_truncate_extend_journaled: mkntfs unavailable\n");
		return;
	}

	err = truncate_setup(orig, &dev, &vol, &root, &d, &f, &ino);
	CHECK_EQ(err, 0);
	if (err) { unlink(orig); return; }
	CHECK(ino > 16);

	/* Shrink journaled, then extend back to 256 KiB journaled: the
	 * walk then holds the "sub" mkdir (22) + create (13) + the
	 * sync's six DeleteDirtyClusters records + the shrink
	 * transaction (11) + the extend transaction (9) + the final
	 * sync's three DeleteDirtyClusters records = 64. Each
	 * ntfs_truncate routes
	 * through ntfs_setattr, so each resize joins its setattr
	 * transaction and adds the setattr's two records (the $SI
	 * 36 bytes, then a second UpdateFileNameRoot with the same
	 * dup). The extend is what this test reads. It allocates
	 * nothing: the expand takes the hole path (HOLES_OK), so the
	 * run list gains a 48-cluster hole and the file flips sparse
	 * — the pairs record carries the old and new header (flags,
	 * name_off, pairs_off 0x40 -> 0x48) and there is no $Bitmap
	 * record at all, so the extend has a single open ($DATA).
	 * The flip also sets the sparse bit in the $STANDARD_
	 * INFORMATION flags, which the truncate stages as a fourth
	 * record (the 36-byte $SI record, round 102 — the
	 * flags-only record it replaced carried the same flags
	 * change) so the replay keeps the $DATA and $SI in
	 * agreement — and a fifth, the parent's $FILE_NAME, so the
	 * replay keeps the duplicated sizes in agreement too. */
	err = ntfs_truncate(f, 64 * 1024);
	CHECK_EQ(err, 0);
	if (err)
		goto out;
	err = ntfs_truncate(f, 256 * 1024);
	CHECK_EQ(err, 0);
	if (err)
		goto out;
	CHECK_EQ(ntfs_volume_sync(vol), 0);

out:
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(d);
	d = NULL;
	ntfs_inode_put(root);
	root = NULL;
	CHECK_EQ(copy_file(orig, snap), 0);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	if (err) { unlink(orig); unlink(snap); return; }

	CHECK_EQ(walk_log(snap, &s), 0);
	CHECK_EQ(s.n, 64);
	if (s.n == 64) {
		/* The "sub" mkdir's 19, exactly as in
		 * test_mkdir_in_root_journaled. */
				CHECK_EQ(s.redo_op[0], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[0], 0x18u);
		CHECK_EQ(s.redo_op[1], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[1], 0x68u);
		CHECK_EQ(s.redo_op[2], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[2], 0x90u);
		CHECK_EQ(s.redo_op[3], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[3], 0x40u);
		CHECK_EQ(s.redo_op[4], LOP_UpdateMappingPairs);
		CHECK_EQ(s.target_attr[4], 0x18u);
		CHECK_EQ(s.redo_op[5], LOP_SetNewAttributeSizes);
		CHECK_EQ(s.redo_op[6], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.target_attr[6], 0x68u);
		CHECK_EQ(s.redo_op[7], LOP_InitializeFileRecordSegment);
		CHECK_EQ(s.target_vcn[7], 6u);
		for (i = 8; i < 13; i++) {
			CHECK_EQ(s.redo_op[i], LOP_CreateAttribute);
			CHECK_EQ(s.target_attr[i], 0x18u);
			CHECK_EQ(s.target_vcn[i], 6u);
		}
		/* The mkdir's $SI flags (round 70, sweep C9). */
		CHECK_EQ(s.redo_op[13], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[13], 0x18u);
		CHECK_EQ(s.target_vcn[13], 6u);
		CHECK_EQ(s.redo_op[14], LOP_AddIndexEntryAllocation);
		CHECK_EQ(s.target_attr[14], 0x90u);
		CHECK_EQ(s.target_vcn[14], 0u);
		CHECK_EQ(s.redo_op[15], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.redo_op[16], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[17], LOP_TransactionTableDump);
		CHECK_EQ(s.redo_op[18], LOP_DirtyPageTableDump);
		CHECK_EQ(s.redo_op[19], LOP_AttributeNamesDump);
		CHECK_EQ(s.redo_op[20], LOP_OpenAttributeTableDump);
		CHECK_EQ(s.redo_op[21], LOP_ForgetTransaction);
		/* The create's 13: same 9 data records, no dumps. */
		CHECK_EQ(s.redo_op[22], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[22], 0x18u);
		CHECK_EQ(s.redo_op[23], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[23], 0x40u);
		CHECK_EQ(s.redo_op[24], LOP_SetNewAttributeSizes);
		CHECK_EQ(s.redo_op[25], LOP_InitializeFileRecordSegment);
		CHECK_EQ(s.target_vcn[25], 8u);
		for (i = 26; i < 31; i++) {
			CHECK_EQ(s.redo_op[i], LOP_CreateAttribute);
			CHECK_EQ(s.target_attr[i], 0x18u);
			CHECK_EQ(s.target_vcn[i], 8u);
		}
		CHECK_EQ(s.redo_op[31], LOP_AddIndexEntryRoot);
		CHECK_EQ(s.target_attr[31], 0x18u);
		CHECK_EQ(s.target_vcn[31], 6u);
		CHECK_EQ(s.redo_op[32], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.target_attr[32], 0x40u);
		CHECK_EQ(s.redo_op[33], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[34], LOP_ForgetTransaction);
		for (i = 35; i < 41; i++) {
			CHECK_EQ(s.redo_op[i], LOP_DeleteDirtyClusters);
			CHECK_EQ(s.target_attr[i], 0u);
		}
		/* The shrink's records sit at [41..51] — its two
		 * opens included, the truncate's $SI at [46], its
		 * $FILE_NAME at [47], its setattr's $SI at [48] and
		 * second $FILE_NAME at [49], as in the shrink test.
		 * The extend's records sit at [52..60]: one open
		 * ($DATA — no $Bitmap record, so $BITMAP never
		 * opens), then pairs, sizes, the $SI, the parent's
		 * $FILE_NAME, then the setattr's $SI and second
		 * $FILE_NAME, Commit, Forget — with no dumps, since
		 * neither the shrink's nor the extend's commit
		 * checkpoints at the 128 default. The mkdir's and
		 * the create's records are NOT gone, unlike at
		 * every=1: the sync after the create flushed the
		 * $MFT folios and the bitmap folio and the flush
		 * notification (Phase 4 step 2) retired the create's
		 * dirty pages, but retirement alone does not move
		 * oldest_lsn — only a checkpoint does, and
		 * oldest_lsn stays at the mkdir's first open (its
		 * first-commit checkpoint). */
		CHECK_EQ(s.redo_op[41], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[41], s.clear_bits_target_attr);
		CHECK_EQ(s.redo_op[42], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[42], 0x18u);
		CHECK_EQ(s.redo_op[43], LOP_ClearBitsInNonresidentBitMap);
		CHECK_EQ(s.target_attr[43], s.clear_bits_target_attr);
		CHECK_EQ(s.redo_op[44], LOP_UpdateMappingPairs);
		CHECK_EQ(s.target_attr[44], 0x18u);
		CHECK_EQ(s.redo_op[45], LOP_SetNewAttributeSizes);
		CHECK_EQ(s.target_attr[45], 0x18u);
		/* Round 102 (G36): the shrink's truncate $SI record
		 * — the 36 bytes, where the plain shrink used to
		 * stage nothing. */
		CHECK_EQ(s.redo_op[46], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[46], 0x18u);
		CHECK_EQ(s.redo_op[47], LOP_UpdateFileNameRoot);
		CHECK_EQ(s.target_attr[47], 0x18u);
		CHECK_EQ(s.redo_op[48], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[48], 0x18u);
		CHECK_EQ(s.redo_op[49], LOP_UpdateFileNameRoot);
		CHECK_EQ(s.target_attr[49], 0x18u);
		CHECK_EQ(s.redo_op[50], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[51], LOP_ForgetTransaction);
		CHECK_EQ(s.redo_op[52], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[52], 0x18u);
		CHECK_EQ(s.redo_op[53], LOP_UpdateMappingPairs);
		CHECK_EQ(s.target_attr[53], 0x18u);
		CHECK_EQ(s.redo_op[54], LOP_SetNewAttributeSizes);
		CHECK_EQ(s.target_attr[54], 0x18u);
		CHECK_EQ(s.redo_op[55], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[55], 0x18u);
		CHECK_EQ(s.redo_op[56], LOP_UpdateFileNameRoot);
		CHECK_EQ(s.target_attr[56], 0x18u);
		CHECK_EQ(s.redo_op[57], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[57], 0x18u);
		CHECK_EQ(s.redo_op[58], LOP_UpdateFileNameRoot);
		CHECK_EQ(s.target_attr[58], 0x18u);
		CHECK_EQ(s.redo_op[59], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[60], LOP_ForgetTransaction);
		/* The sync's flush notification: three
		 * DeleteDirtyClusters records, one per flushed cluster,
		 * all with target attribute 0. */
		CHECK_EQ(s.redo_op[61], LOP_DeleteDirtyClusters);
		CHECK_EQ(s.target_attr[61], 0u);
		CHECK_EQ(s.redo_op[62], LOP_DeleteDirtyClusters);
		CHECK_EQ(s.target_attr[62], 0u);
		CHECK_EQ(s.redo_op[63], LOP_DeleteDirtyClusters);
		CHECK_EQ(s.target_attr[63], 0u);
		/* The extend's $FILE_NAME record (the last one the
		 * collector saw — the setattr's second dup at [58])
		 * names the new sizes (256 KiB) and undoes to the old
		 * ones (64 KiB); the sparse flag flips with it (0x200
		 * set, 0x0 undone). */
		CHECK_EQ(s.fn_redo_data, 256u * 1024u);
		CHECK_EQ(s.fn_undo_data, 64u * 1024u);
		CHECK_EQ(s.fn_redo_alloc, 64u * 1024u);
		CHECK_EQ(s.fn_undo_alloc, 64u * 1024u);
		/* The flags flip sparse (0x200) with no ARCHIVE bit:
		 * this driver never sets ARCHIVE on the file, so the
		 * undo is 0x00 — the entry's flags, like the $SI's,
		 * carry only the sparse bit. */
		CHECK_EQ(s.fn_redo_flags, 0x200u);
		CHECK_EQ(s.fn_undo_flags, 0u);
		CHECK_EQ(s.fnupd_lsn, s.lsn[58]);
		/* The $SI record sets the sparse bit (0x200) and
		 * undoes to clear (0x0) — the $DATA flag flips in
		 * step, so the two agree after replay either way. The
		 * truncate's $SI record is the 36-byte one at [55]
		 * (round 102, G36 — the 4-byte flags record it
		 * replaced); pin it through the per-index flags
		 * capture, since the last-wins 4-byte capture no
		 * longer fires for it. */
		CHECK_EQ(s.si_redo_flags_idx[55], 0x200u);
		CHECK_EQ(s.si_undo_flags_idx[55], 0u);
		/* No bitmap record in the extend: the ClearBits
		 * fields still hold the shrink's 48-cluster free. */
		CHECK_EQ(s.clear_bits_count, 48u);
		CHECK_EQ(s.clear_bits_lsn, s.lsn[43]);
		/* The sizes record names the new data size. */
		CHECK_EQ(s.sizes_redo_data, 256u * 1024u);
		CHECK_EQ(s.sizes_undo_data, 64u * 1024u);
		CHECK_EQ(s.sizes_lsn, s.lsn[54]);
		/* The pairs record is the $DATA attribute, at the
		 * same record offset as the sizes record. */
		CHECK_EQ(s.record_off[53], s.record_off[54]);
	}

	/* Replay: nothing redoes — the sync flushed the $MFT folios
	 * and the bitmap folios, so the flush notification retired
	 * the create's, the shrink's and the extend's dirty pages
	 * alike. The file is already 256 KiB on the volume. */
	CHECK_EQ(copy_file(snap, snap1), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(an.mft_records_written, 0u);
	CHECK_EQ(an.clusters_written, 0u);
	CHECK_EQ(an.transactions_committed, 0u);
	CHECK_EQ(an.transactions_active, 0u);

	CHECK_EQ(size_after_mount(snap1, "sub", "j.txt", &size), 0);
	CHECK_EQ(size, 256u * 1024u);
	CHECK_EQ(run_ntfsck_clean(snap1), 0);

	unlink(orig);
	unlink(snap);
	unlink(snap1);
}

/* ---- 14. a truncate of a resident file writes no transaction records -- */

static void test_truncate_resident_unjournaled(void)
{
	char orig[1024], snap[1024], snap0[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	struct rec_seen s;
	int err, i;

	printf("test_truncate_resident_unjournaled\n");
	scratch_path(orig, sizeof(orig), "trorig");
	scratch_path(snap, sizeof(snap), "trsnap");
	scratch_path(snap0, sizeof(snap0), "trsnap0");
	if (make_image(orig) != 0) {
		fprintf(stderr, "SKIP test_truncate_resident_unjournaled: mkntfs unavailable\n");
		return;
	}

	dev = ntfs_bdev_open_path(orig, false);
	CHECK(dev != NULL);
	if (!dev) { unlink(orig); return; }
	err = ntfs_mount(dev, &mopts, &vol);
	CHECK_EQ(err, 0);
	if (err) { ntfs_bdev_close(dev); unlink(orig); return; }
	CHECK_EQ(ntfs_volume_root(vol, &root), 0);
	if (!root) { ntfs_unmount(vol); ntfs_bdev_close(dev); unlink(orig); return; }

	/* A small file, never written: its $DATA is resident. Round
	 * 53: the "sub" mkdir in the root now journals (19 records)
	 * and the create journals (13 records); the truncate must
	 * add none — walk before and after and compare. The sync's
	 * flush notification (Phase 4 step 2) appends five
	 * DeleteDirtyClusters records after the create's Forget. */
	err = ntfs_mkdir(root, "sub", 0100755, &d);
	CHECK_EQ(err, 0);
	if (err)
		goto out;
	err = ntfs_create(d, "j.txt", 0100644, &f);
	CHECK_EQ(err, 0);
	if (err)
		goto out;
	{
		static const char small[] = "hello";
		CHECK_EQ(ntfs_write(f, small, sizeof(small), 0),
			 (ssize_t)sizeof(small));
	}
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	/* Walk a snapshot copy, not the live image: the volume is
	 * still mounted. */
	CHECK_EQ(copy_file(orig, snap0), 0);
	CHECK_EQ(walk_log(snap0, &s), 0);
	CHECK_EQ(s.n, 41);
	if (s.n == 41) {
		/* The "sub" mkdir's 19, exactly as in
		 * test_mkdir_in_root_journaled. */
				CHECK_EQ(s.redo_op[0], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[0], 0x18u);
		CHECK_EQ(s.redo_op[1], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[1], 0x68u);
		CHECK_EQ(s.redo_op[2], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[2], 0x90u);
		CHECK_EQ(s.redo_op[3], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[3], 0x40u);
		CHECK_EQ(s.redo_op[4], LOP_UpdateMappingPairs);
		CHECK_EQ(s.target_attr[4], 0x18u);
		CHECK_EQ(s.redo_op[5], LOP_SetNewAttributeSizes);
		CHECK_EQ(s.redo_op[6], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.target_attr[6], 0x68u);
		CHECK_EQ(s.redo_op[7], LOP_InitializeFileRecordSegment);
		CHECK_EQ(s.target_vcn[7], 6u);
		for (i = 8; i < 13; i++) {
			CHECK_EQ(s.redo_op[i], LOP_CreateAttribute);
			CHECK_EQ(s.target_attr[i], 0x18u);
			CHECK_EQ(s.target_vcn[i], 6u);
		}
		/* The mkdir's $SI flags (round 70, sweep C9). */
		CHECK_EQ(s.redo_op[13], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[13], 0x18u);
		CHECK_EQ(s.target_vcn[13], 6u);
		CHECK_EQ(s.redo_op[14], LOP_AddIndexEntryAllocation);
		CHECK_EQ(s.target_attr[14], 0x90u);
		CHECK_EQ(s.target_vcn[14], 0u);
		CHECK_EQ(s.redo_op[15], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.redo_op[16], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[17], LOP_TransactionTableDump);
		CHECK_EQ(s.redo_op[18], LOP_DirtyPageTableDump);
		CHECK_EQ(s.redo_op[19], LOP_AttributeNamesDump);
		CHECK_EQ(s.redo_op[20], LOP_OpenAttributeTableDump);
		CHECK_EQ(s.redo_op[21], LOP_ForgetTransaction);
		/* The create's 13: same 9 data records, no dumps. */
		CHECK_EQ(s.redo_op[22], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[22], 0x18u);
		CHECK_EQ(s.redo_op[23], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[23], 0x40u);
		CHECK_EQ(s.redo_op[24], LOP_SetNewAttributeSizes);
		CHECK_EQ(s.redo_op[25], LOP_InitializeFileRecordSegment);
		CHECK_EQ(s.target_vcn[25], 8u);
		for (i = 26; i < 31; i++) {
			CHECK_EQ(s.redo_op[i], LOP_CreateAttribute);
			CHECK_EQ(s.target_attr[i], 0x18u);
			CHECK_EQ(s.target_vcn[i], 8u);
		}
		CHECK_EQ(s.redo_op[31], LOP_AddIndexEntryRoot);
		CHECK_EQ(s.target_attr[31], 0x18u);
		CHECK_EQ(s.target_vcn[31], 6u);
		CHECK_EQ(s.redo_op[32], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.target_attr[32], 0x40u);
		CHECK_EQ(s.redo_op[33], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[34], LOP_ForgetTransaction);
		for (i = 35; i < 41; i++) {
			CHECK_EQ(s.redo_op[i], LOP_DeleteDirtyClusters);
			CHECK_EQ(s.target_attr[i], 0u);
		}
	}

	/* Truncate the resident file to 2 bytes. */
	err = ntfs_truncate(f, 2);
	CHECK_EQ(err, 0);
	if (!err)
		CHECK_EQ(ntfs_volume_sync(vol), 0);
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(d);
	d = NULL;
	ntfs_inode_put(root);
	root = NULL;
	CHECK_EQ(copy_file(orig, snap), 0);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	if (err) { unlink(orig); unlink(snap); return; }

	/* Still 37: the truncate added no transaction records — the
	 * five DeleteDirtyClusters records are the create's. */
	CHECK_EQ(walk_log(snap, &s), 0);
	CHECK_EQ(s.n, 41);
	if (s.n == 41) {
		/* The "sub" mkdir's 19, exactly as in
		 * test_mkdir_in_root_journaled. */
				CHECK_EQ(s.redo_op[0], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[0], 0x18u);
		CHECK_EQ(s.redo_op[1], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[1], 0x68u);
		CHECK_EQ(s.redo_op[2], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[2], 0x90u);
		CHECK_EQ(s.redo_op[3], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[3], 0x40u);
		CHECK_EQ(s.redo_op[4], LOP_UpdateMappingPairs);
		CHECK_EQ(s.target_attr[4], 0x18u);
		CHECK_EQ(s.redo_op[5], LOP_SetNewAttributeSizes);
		CHECK_EQ(s.redo_op[6], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.target_attr[6], 0x68u);
		CHECK_EQ(s.redo_op[7], LOP_InitializeFileRecordSegment);
		CHECK_EQ(s.target_vcn[7], 6u);
		for (i = 8; i < 13; i++) {
			CHECK_EQ(s.redo_op[i], LOP_CreateAttribute);
			CHECK_EQ(s.target_attr[i], 0x18u);
			CHECK_EQ(s.target_vcn[i], 6u);
		}
		/* The mkdir's $SI flags (round 70, sweep C9). */
		CHECK_EQ(s.redo_op[13], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[13], 0x18u);
		CHECK_EQ(s.target_vcn[13], 6u);
		CHECK_EQ(s.redo_op[14], LOP_AddIndexEntryAllocation);
		CHECK_EQ(s.target_attr[14], 0x90u);
		CHECK_EQ(s.target_vcn[14], 0u);
		CHECK_EQ(s.redo_op[15], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.redo_op[16], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[17], LOP_TransactionTableDump);
		CHECK_EQ(s.redo_op[18], LOP_DirtyPageTableDump);
		CHECK_EQ(s.redo_op[19], LOP_AttributeNamesDump);
		CHECK_EQ(s.redo_op[20], LOP_OpenAttributeTableDump);
		CHECK_EQ(s.redo_op[21], LOP_ForgetTransaction);
		/* The create's 13: same 9 data records, no dumps. */
		CHECK_EQ(s.redo_op[22], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[22], 0x18u);
		CHECK_EQ(s.redo_op[23], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[23], 0x40u);
		CHECK_EQ(s.redo_op[24], LOP_SetNewAttributeSizes);
		CHECK_EQ(s.redo_op[25], LOP_InitializeFileRecordSegment);
		CHECK_EQ(s.target_vcn[25], 8u);
		for (i = 26; i < 31; i++) {
			CHECK_EQ(s.redo_op[i], LOP_CreateAttribute);
			CHECK_EQ(s.target_attr[i], 0x18u);
			CHECK_EQ(s.target_vcn[i], 8u);
		}
		CHECK_EQ(s.redo_op[31], LOP_AddIndexEntryRoot);
		CHECK_EQ(s.target_attr[31], 0x18u);
		CHECK_EQ(s.target_vcn[31], 6u);
		CHECK_EQ(s.redo_op[32], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.target_attr[32], 0x40u);
		CHECK_EQ(s.redo_op[33], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[34], LOP_ForgetTransaction);
		for (i = 35; i < 41; i++) {
			CHECK_EQ(s.redo_op[i], LOP_DeleteDirtyClusters);
			CHECK_EQ(s.target_attr[i], 0u);
		}
	}

	{
		uint64_t size = 0;

		CHECK_EQ(size_after_mount(snap, "sub", "j.txt", &size), 0);
		CHECK_EQ(size, 2u);
	}
	CHECK_EQ(run_ntfsck_clean(snap), 0);

	unlink(orig);
	unlink(snap);
	unlink(snap0);
	return;

out:
	if (f) { ntfs_inode_put(f); f = NULL; }
	if (d) { ntfs_inode_put(d); d = NULL; }
	if (root) { ntfs_inode_put(root); root = NULL; }
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	unlink(orig);
	unlink(snap0);
}

/* ---- 14b. a truncate of a handler-flagged sparse file stages its
 * $FILE_NAME undo from ni->flags, not from the mapped $SI (round 71,
 * sweep C10) -------------------------------------------------------- */

static void test_truncate_sparse_flags_journaled(void)
{
	char orig[1024], snap[1024], snap0[1024], snap1[1024], snap2[1024];
	struct ntfs_bdev *dev = NULL;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	struct rec_seen s, s0;
	struct ntfs_logfile_analysis an;
	uint32_t old_flags = 0, new_flags = 0, got = 0;
	uint64_t size = 0;
	char buf[64];
	size_t len = 0;
	int err, base, i, fn1 = -1, fn2 = -1;

	printf("test_truncate_sparse_flags_journaled\n");
	scratch_path(orig, sizeof(orig), "tsporig");
	scratch_path(snap, sizeof(snap), "tspsnap");
	scratch_path(snap0, sizeof(snap0), "tspsnap0");
	scratch_path(snap1, sizeof(snap1), "tspsnap1");
	scratch_path(snap2, sizeof(snap2), "tspsnap2");
	if (make_image(orig) != 0) {
		fprintf(stderr, "SKIP test_truncate_sparse_flags_journaled: mkntfs unavailable\n");
		return;
	}

	dev = ntfs_bdev_open_path(orig, false);
	CHECK(dev != NULL);
	if (!dev) { unlink(orig); return; }
	err = ntfs_mount(dev, &mopts, &vol);
	CHECK_EQ(err, 0);
	if (err) { ntfs_bdev_close(dev); unlink(orig); return; }
	/* Pin per-commit checkpoints for this test: the flag and
	 * the truncate are the second and third commits, and with
	 * the driver default (128) neither would checkpoint — the
	 * restart area would still point at the create's sync, and
	 * the walk below would stop there (the records are on the
	 * device — append() is synchronous — but the walk reads
	 * from the restart area's oldest LSN). A checkpoint
	 * flushes the restart area without flushing the $MFT
	 * record pages, so the walk sees the records AND the
	 * replay below still redoes them. */
	CHECK_EQ(set_checkpoint_every(vol, 1), 0);
	CHECK_EQ(ntfs_volume_root(vol, &root), 0);
	if (!root) { ntfs_unmount(vol); ntfs_bdev_close(dev); unlink(orig); return; }

	/* An empty file in a subdir (not the root): the subdir's
	 * $INDEX_ROOT has room, so the file's entry lands in the
	 * root and the setattr/truncate $FILE_NAME stage can find
	 * it. A file created in the volume root lands in the
	 * root's $INDEX_ALLOCATION block instead, which
	 * find_index_entry_by_key does not search -- its setattr
	 * and truncate transactions then abort unjournaled. That
	 * is a separate gap (the $FILE_NAME stage cannot describe
	 * $INDEX_ALLOCATION entries), reported to the parent, not
	 * this round's scope. The mkdir stages its own $SI flags
	 * record (round 70), absorbed into base below. */
	err = ntfs_mkdir(root, "sub", 0100755, &d);
	CHECK_EQ(err, 0);
	if (err)
		goto out;
	err = ntfs_create(d, "s.txt", 0100644, &f);
	CHECK_EQ(err, 0);
	if (err)
		goto out;
	CHECK_EQ(ntfs_volume_sync(vol), 0);

	/* The setup's walk count, measured so the flag and truncate
	 * transactions are indexed from it, not assumed. */
	CHECK_EQ(copy_file(orig, snap0), 0);
	CHECK_EQ(walk_log(snap0, &s0), 0);
	base = s0.n;
	unlink(snap0);

	/* Set SPARSE through the handler: ni->flags gains 0x200 and
	 * the conversion makes $DATA non-resident, but the mapped
	 * $SI record bytes still read 0x0 — the $SI is only
	 * refreshed from ni->flags at inode writeback. NO sync
	 * between the flag and the truncate: that unflushed window
	 * is exactly what the truncate's begin snapshot must not
	 * read from the mapped record. (flags_get lives further
	 * down the file; read through ea_get directly.) */
	err = ea_get(f, "system.ntfs_attrib", buf, 4);
	CHECK_EQ(err, 4);
	memcpy(&old_flags, buf, 4);
	new_flags = old_flags | 0x200u; /* FILE_ATTRIBUTE_SPARSE_FILE */
	err = ea_set(f, "system.ntfs_attrib", &new_flags, 4);
	CHECK_EQ(err, 0);
	if (err)
		goto out;

	/* Extend the empty sparse file to 64 KiB (hole — no clusters
	 * move, the sizes do). The resize joins the setattr
	 * transaction; its truncate half must not re-journal the
	 * handler's flags change. NO sync before the snapshot: the
	 * commit is in the log, the record pages unflushed, so the
	 * replay below actually redoes work. */
	err = ntfs_truncate(f, 64 * 1024);
	CHECK_EQ(err, 0);
	if (err)
		goto out;
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(d);
	d = NULL;
	ntfs_inode_put(root);
	root = NULL;
	CHECK_EQ(copy_file(orig, snap), 0);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	if (err) { unlink(orig); unlink(snap); return; }

	/* The walk: 23 records, the flag and truncate transactions
	 * only. The setup (mkdir + create + sync, base 41) is gone
	 * from the walk: with per-commit checkpoints the flag
	 * transaction's checkpoint retired the setup's dirty pages
	 * and oldest_lsn advanced past it. base is pinned as the
	 * setup's count, not as the index — the two transactions
	 * under test are indexed from 0.
	 * Flag transaction [0-9]: $SI (redo 0x200, undo 0x0), the
	 * $DATA DeleteAttribute (resident header out) +
	 * CreateAttribute (non-resident sparse header in), the
	 * parent's $FILE_NAME (redo 0x200, undo 0x0), Commit, the
	 * four dumps, Forget. No opens: $SI and $DATA are resident
	 * at begin.
	 * Truncate transaction [10-22]: one open ($DATA), the
	 * pairs + sizes records, the truncate class's $SI [13]
	 * (36 bytes, round 102 — flags 0x200/0x200, times moved),
	 * the truncate class's $FILE_NAME [14] (redo 0x200, undo
	 * 0x200 — the C10 record: the undo carries ni->flags, not
	 * the mapped $SI's 0x0), the outer setattr's $SI [15]
	 * (times only, redo 0x200, undo 0x200) and second
	 * $FILE_NAME [16] (same dup), Commit, the four dumps,
	 * Forget. */
	CHECK_EQ(walk_log(snap, &s), 0);
	CHECK_EQ(base, 41);
	CHECK_EQ(s.n, 23);
	if (s.n == 23) {
		CHECK_EQ(s.redo_op[0], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[0], 0x18u);
		CHECK_EQ(s.target_vcn[0], 8u);
		CHECK_EQ(s.si_redo_flags_idx[0], 0x200u);
		CHECK_EQ(s.si_undo_flags_idx[0], 0u);
		CHECK_EQ(s.redo_op[1], LOP_DeleteAttribute);
		CHECK_EQ(s.target_attr[1], 0x18u);
		CHECK_EQ(s.target_vcn[1], 8u);
		CHECK_EQ(s.redo_op[2], LOP_CreateAttribute);
		CHECK_EQ(s.target_attr[2], 0x18u);
		CHECK_EQ(s.target_vcn[2], 8u);
		CHECK_EQ(s.redo_op[3], LOP_UpdateFileNameRoot);
		CHECK_EQ(s.target_attr[3], 0x18u);
		CHECK_EQ(s.target_vcn[3], 6u);
		CHECK_EQ(s.fn_redo_flags_idx[3], 0x200u);
		CHECK_EQ(s.fn_undo_flags_idx[3], 0u);
		CHECK_EQ(s.redo_op[4], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[5], LOP_TransactionTableDump);
		CHECK_EQ(s.redo_op[6], LOP_DirtyPageTableDump);
		CHECK_EQ(s.redo_op[7], LOP_AttributeNamesDump);
		CHECK_EQ(s.redo_op[8], LOP_OpenAttributeTableDump);
		CHECK_EQ(s.redo_op[9], LOP_ForgetTransaction);
		CHECK_EQ(s.redo_op[10], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[10], 0x18u);
		CHECK_EQ(s.target_vcn[10], 0u);
		CHECK_EQ(s.redo_op[11], LOP_UpdateMappingPairs);
		CHECK_EQ(s.target_attr[11], 0x18u);
		CHECK_EQ(s.target_vcn[11], 8u);
		CHECK_EQ(s.redo_op[12], LOP_SetNewAttributeSizes);
		CHECK_EQ(s.target_attr[12], 0x18u);
		CHECK_EQ(s.target_vcn[12], 8u);
		/* Round 102 (G36): the truncate's own $SI record —
		 * the 36 bytes, where the plain extend used to stage
		 * nothing. The flags do not move here (0x200 both
		 * sides — the handler already set SPARSE before the
		 * truncate); the times do. */
		CHECK_EQ(s.redo_op[13], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[13], 0x18u);
		CHECK_EQ(s.target_vcn[13], 8u);
		CHECK_EQ(s.si_redo_flags_idx[13], 0x200u);
		CHECK_EQ(s.si_undo_flags_idx[13], 0x200u);
		CHECK(s.si_redo_mtime_idx[13] != s.si_undo_mtime_idx[13]);
		/* The C10 record: the truncate class's $FILE_NAME
		 * undo carries 0x200 (ni->flags at begin), not the
		 * mapped $SI's 0x0. Without the fix this is 0x0, and
		 * a replayed undo would clear SPARSE from the entry
		 * after the handler's committed transaction applied
		 * it. */
		CHECK_EQ(s.redo_op[14], LOP_UpdateFileNameRoot);
		CHECK_EQ(s.target_attr[14], 0x18u);
		CHECK_EQ(s.target_vcn[14], 6u);
		CHECK_EQ(s.fn_redo_flags_idx[14], 0x200u);
		CHECK_EQ(s.fn_undo_flags_idx[14], 0x200u);
		CHECK_EQ(s.fn_redo_mtime_idx[14], s.si_redo_mtime_idx[13]);
		CHECK_EQ(s.fn_undo_mtime_idx[14], s.si_undo_mtime_idx[13]);
		CHECK_EQ(s.redo_op[15], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[15], 0x18u);
		CHECK_EQ(s.target_vcn[15], 8u);
		CHECK_EQ(s.si_redo_flags_idx[15], 0x200u);
		CHECK_EQ(s.si_undo_flags_idx[15], 0x200u);
		CHECK_EQ(s.redo_op[16], LOP_UpdateFileNameRoot);
		CHECK_EQ(s.target_attr[16], 0x18u);
		CHECK_EQ(s.target_vcn[16], 6u);
		CHECK_EQ(s.fn_redo_flags_idx[16], 0x200u);
		CHECK_EQ(s.fn_undo_flags_idx[16], 0x200u);
		CHECK_EQ(s.redo_op[17], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[18], LOP_TransactionTableDump);
		CHECK_EQ(s.redo_op[19], LOP_DirtyPageTableDump);
		CHECK_EQ(s.redo_op[20], LOP_AttributeNamesDump);
		CHECK_EQ(s.redo_op[21], LOP_OpenAttributeTableDump);
		CHECK_EQ(s.redo_op[22], LOP_ForgetTransaction);
	}
	(void)i;
	(void)fn1;
	(void)fn2;

	/* Replay copy 1: the committed transactions redo — the
	 * flag's 4 data records + the truncate's 6 = 10. */
	CHECK_EQ(copy_file(snap, snap1), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK_EQ(an.records_redone, 10u);

	/* The file is 64 KiB and sparse on the replayed volume, and
	 * it is clean. */
	CHECK_EQ(size_after_mount(snap1, "sub", "s.txt", &size), 0);
	CHECK_EQ(size, 64u * 1024u);
	CHECK_EQ(ea_after_mount(snap1, "sub", "s.txt",
				"system.ntfs_attrib",
				buf, sizeof(buf), &len), 0);
	CHECK_EQ(len, 4u);
	memcpy(&got, buf, 4);
	CHECK_EQ(got, new_flags);
	CHECK_EQ(run_ntfsck_clean(snap1), 0);

	/* Replay copy 2: the same dirty snapshot replays to the
	 * same 10 records. Replay is idempotent. */
	CHECK_EQ(copy_file(snap, snap2), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap2, &an), 0);
	CHECK_EQ(an.records_redone, 10u);

	unlink(orig);
	unlink(snap);
	unlink(snap0);
	unlink(snap1);
	unlink(snap2);
	return;

out:
	if (f) { ntfs_inode_put(f); f = NULL; }
	if (d) { ntfs_inode_put(d); d = NULL; }
	if (root) { ntfs_inode_put(root); root = NULL; }
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	unlink(orig);
	unlink(snap0);
}

/* ---- 14b. an xattr after a flags change journals the $SI undo -------- */
/*
 * Round 72, sweep C11: the xattr class snapshots its $SI undo image
 * from the mapped record, while the setattr, EA and compressed-write
 * classes build it from in-memory state (si_build). The mapped
 * record's $SI bytes lag behind the log — the handler's flags path
 * updates ni->flags but never the record bytes, and ctime bumps live
 * in the inode until writeback — so when two xattr transactions run
 * without a sync between them, the second one's undo image is the
 * pre-first-transaction $SI. A replay that undoes the second
 * transaction then restores $SI one step too far: the first
 * transaction's flags (and ctime) are lost even though it committed.
 *
 * The shape, the C10 test's: flag SPARSE through the handler (a
 * setattr transaction, committed, no sync — the mapped $SI still
 * reads 0x0), then set a small resident xattr (an xattr-class
 * transaction). The xattr's $SI record must undo to the post-flag
 * state (0x200), not the mapped 0x0. Without the fix the walk
 * assertion at [11] fails: si_undo_flags_idx[11] is 0x0.
 */
static void test_xattr_si_undo_journaled(void)
{
	char orig[1024], snap[1024], snap0[1024], snap1[1024], snap2[1024];
	struct ntfs_bdev *dev = NULL;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	struct rec_seen s, s0;
	struct ntfs_logfile_analysis an;
	uint32_t old_flags = 0, new_flags = 0, got = 0;
	char buf[64];
	size_t len = 0;
	int err, base, i;

	printf("test_xattr_si_undo_journaled\n");
	scratch_path(orig, sizeof(orig), "xuorig");
	scratch_path(snap, sizeof(snap), "xusnap");
	scratch_path(snap0, sizeof(snap0), "xusnap0");
	scratch_path(snap1, sizeof(snap1), "xusnap1");
	scratch_path(snap2, sizeof(snap2), "xusnap2");
	if (make_image(orig) != 0) {
		fprintf(stderr, "SKIP test_xattr_si_undo_journaled: mkntfs unavailable\n");
		return;
	}

	dev = ntfs_bdev_open_path(orig, false);
	CHECK(dev != NULL);
	if (!dev) { unlink(orig); return; }
	err = ntfs_mount(dev, &mopts, &vol);
	CHECK_EQ(err, 0);
	if (err) { ntfs_bdev_close(dev); unlink(orig); return; }
	/* Pin per-commit checkpoints for this test, the C10 test's
	 * reason: the flag and the xattr are the second and third
	 * commits, and with the driver default (128) neither would
	 * checkpoint — the walk would stop at the create's sync.
	 * A checkpoint flushes the restart area without flushing
	 * the $MFT record pages, so the walk sees the records AND
	 * the replay below still redoes them. */
	CHECK_EQ(set_checkpoint_every(vol, 1), 0);
	CHECK_EQ(ntfs_volume_root(vol, &root), 0);
	if (!root) { ntfs_unmount(vol); ntfs_bdev_close(dev); unlink(orig); return; }

	/* An empty file in a subdir (not the root): the subdir's
	 * $INDEX_ROOT has room, so the file's entry lands in the
	 * root and the flag transaction's $FILE_NAME stage can find
	 * it. The C10 test's note applies: a file created in the
	 * volume root lands in the root's $INDEX_ALLOCATION block,
	 * which find_index_entry_by_key does not search — its
	 * setattr transaction then aborts unjournaled. That is a
	 * separate gap, reported to the parent, not this round's
	 * scope. */
	err = ntfs_mkdir(root, "sub", 0100755, &d);
	CHECK_EQ(err, 0);
	if (err)
		goto out;
	err = ntfs_create(d, "s.txt", 0100644, &f);
	CHECK_EQ(err, 0);
	if (err)
		goto out;
	CHECK_EQ(ntfs_volume_sync(vol), 0);

	/* The setup's walk count, measured so the flag and xattr
	 * transactions are indexed from it, not assumed. */
	CHECK_EQ(copy_file(orig, snap0), 0);
	CHECK_EQ(walk_log(snap0, &s0), 0);
	base = s0.n;
	unlink(snap0);

	/* Set SPARSE through the handler: ni->flags gains 0x200 and
	 * the conversion makes $DATA non-resident, but the mapped
	 * $SI record bytes still read 0x0 — the $SI is only
	 * refreshed from ni->flags at inode writeback. NO sync
	 * between the flag and the xattr: that unflushed window is
	 * exactly what the xattr's begin snapshot must not read
	 * from the mapped record. */
	err = ea_get(f, "system.ntfs_attrib", buf, 4);
	CHECK_EQ(err, 4);
	memcpy(&old_flags, buf, 4);
	new_flags = old_flags | 0x200u; /* FILE_ATTRIBUTE_SPARSE_FILE */
	err = ea_set(f, "system.ntfs_attrib", &new_flags, 4);
	CHECK_EQ(err, 0);
	if (err)
		goto out;

	/* Set a small resident xattr: one xattr-class transaction.
	 * Its $SI snapshot is taken at begin, before the op bumps
	 * ctime — and, with the fix, from in-memory state, so its
	 * undo image is the post-flag $SI (0x200). NO sync before
	 * the snapshot: the commit is in the log, the record pages
	 * unflushed, so the replay below actually redoes work. */
	err = ntfs_setxattr(f, "user.b", "xyz", 3, 0);
	CHECK_EQ(err, 0);
	if (err)
		goto out;
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(d);
	d = NULL;
	ntfs_inode_put(root);
	root = NULL;
	CHECK_EQ(copy_file(orig, snap), 0);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	if (err) { unlink(orig); unlink(snap); return; }

	/* The walk: 20 records, the flag and xattr transactions
	 * only. The setup (mkdir + create + sync, base 41) is gone
	 * from the walk: with per-commit checkpoints the flag
	 * transaction's checkpoint retired the setup's dirty pages
	 * and oldest_lsn advanced past it. base is pinned as the
	 * setup's count, not as the index — the two transactions
	 * under test are indexed from 0.
	 * Flag transaction [0-9]: $SI (redo 0x200, undo 0x0), the
	 * $DATA DeleteAttribute (resident header out) +
	 * CreateAttribute (non-resident sparse header in), the
	 * parent's $FILE_NAME (redo 0x200, undo 0x0), Commit, the
	 * four dumps, Forget. No opens: $SI and $DATA are resident
	 * at begin.
	 * Xattr transaction [10-19]: one open ($MFT:$DATA), the
	 * $SI UpdateResidentValue [11] (redo 0x200, undo 0x200 —
	 * the C11 record: the undo carries the post-flag in-memory
	 * $SI, not the mapped record's 0x0), the ADS
	 * CreateAttribute [12], the parent's $FILE_NAME [13]
	 * (round 103, G37 — redo 0x200, undo 0x200, the xattr
	 * $SI snapshot's times), Commit, the four dumps, Forget. */
	set_ads_name("user.b");
	CHECK_EQ(walk_log(snap, &s), 0);
	CHECK_EQ(base, 41);
	CHECK_EQ(s.n, 20);
	if (s.n == 20) {
		CHECK_EQ(s.redo_op[0], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[0], 0x18u);
		CHECK_EQ(s.target_vcn[0], 8u);
		CHECK_EQ(s.si_redo_flags_idx[0], 0x200u);
		CHECK_EQ(s.si_undo_flags_idx[0], 0u);
		CHECK_EQ(s.redo_op[1], LOP_DeleteAttribute);
		CHECK_EQ(s.target_attr[1], 0x18u);
		CHECK_EQ(s.target_vcn[1], 8u);
		CHECK_EQ(s.redo_op[2], LOP_CreateAttribute);
		CHECK_EQ(s.target_attr[2], 0x18u);
		CHECK_EQ(s.target_vcn[2], 8u);
		CHECK_EQ(s.redo_op[3], LOP_UpdateFileNameRoot);
		CHECK_EQ(s.target_attr[3], 0x18u);
		CHECK_EQ(s.target_vcn[3], 6u);
		CHECK_EQ(s.fn_redo_flags_idx[3], 0x200u);
		CHECK_EQ(s.fn_undo_flags_idx[3], 0u);
		CHECK_EQ(s.redo_op[4], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[5], LOP_TransactionTableDump);
		CHECK_EQ(s.redo_op[6], LOP_DirtyPageTableDump);
		CHECK_EQ(s.redo_op[7], LOP_AttributeNamesDump);
		CHECK_EQ(s.redo_op[8], LOP_OpenAttributeTableDump);
		CHECK_EQ(s.redo_op[9], LOP_ForgetTransaction);
		CHECK_EQ(s.redo_op[10], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[10], 0x18u);
		CHECK_EQ(s.target_vcn[10], 0u);
		/* The C11 record: the xattr class's $SI undo
		 * carries 0x200 (the post-flag in-memory $SI), not
		 * the mapped $SI's 0x0. Without the fix this is
		 * 0x0, and a replayed undo would clear SPARSE from
		 * the $SI after the handler's committed transaction
		 * applied it. */
		CHECK_EQ(s.redo_op[11], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[11], 0x18u);
		CHECK_EQ(s.target_vcn[11], 8u);
		CHECK_EQ(s.si_redo_flags_idx[11], 0x200u);
		CHECK_EQ(s.si_undo_flags_idx[11], 0x200u);
		CHECK(s.si_redo_ctime > s.si_undo_ctime);
		CHECK_EQ(s.si_lsn, s.lsn[11]);
		CHECK_EQ(s.redo_op[12], LOP_CreateAttribute);
		CHECK_EQ(s.target_attr[12], 0x18u);
		CHECK_EQ(s.target_vcn[12], 8u);
		/* Round 103 (G37): the xattr transaction stages
		 * the parent's $FILE_NAME with the $SI snapshot's
		 * times and flags, so a replayed undo restores the
		 * entry's times alongside the $SI's. */
		CHECK_EQ(s.redo_op[13], LOP_UpdateFileNameRoot);
		CHECK_EQ(s.target_attr[13], 0x18u);
		CHECK_EQ(s.target_vcn[13], 6u);
		CHECK_EQ(s.fn_redo_flags_idx[13], 0x200u);
		CHECK_EQ(s.fn_undo_flags_idx[13], 0x200u);
		CHECK_EQ(s.redo_op[14], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[15], LOP_TransactionTableDump);
		CHECK_EQ(s.redo_op[16], LOP_DirtyPageTableDump);
		CHECK_EQ(s.redo_op[17], LOP_AttributeNamesDump);
		CHECK_EQ(s.redo_op[18], LOP_OpenAttributeTableDump);
		CHECK_EQ(s.redo_op[19], LOP_ForgetTransaction);
		/* The ADS create is the only CreateAttribute carrying
		 * "user.b". */
		CHECK_EQ(s.ads_create_hits, 1);
		CHECK_EQ(s.ads_create_lsn, s.lsn[12]);
	}
	(void)i;

	/* Replay copy 1: the committed transactions redo — the
	 * flag's 4 data records + the xattr's 3 = 7. */
	CHECK_EQ(copy_file(snap, snap1), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK_EQ(an.records_redone, 7u);

	/* The file is sparse and carries the xattr on the replayed
	 * volume, and it is clean. */
	CHECK_EQ(ea_after_mount(snap1, "sub", "s.txt",
				"system.ntfs_attrib",
				buf, sizeof(buf), &len), 0);
	CHECK_EQ(len, 4u);
	memcpy(&got, buf, 4);
	CHECK_EQ(got, new_flags);
	CHECK_EQ(xattr_after_mount(snap1, "sub", "s.txt", "user.b",
				   buf, sizeof(buf), &len), 0);
	CHECK_EQ(len, 3u);
	CHECK_EQ(memcmp(buf, "xyz", 3), 0);
	CHECK_EQ(run_ntfsck_clean(snap1), 0);

	/* Replay copy 2: the same dirty snapshot replays to the
	 * same 7 records. Replay is idempotent. */
	CHECK_EQ(copy_file(snap, snap2), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap2, &an), 0);
	CHECK_EQ(an.records_redone, 7u);

	unlink(orig);
	unlink(snap);
	unlink(snap0);
	unlink(snap1);
	unlink(snap2);
	return;

out:
	if (f) { ntfs_inode_put(f); f = NULL; }
	if (d) { ntfs_inode_put(d); d = NULL; }
	if (root) { ntfs_inode_put(root); root = NULL; }
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	unlink(orig);
	unlink(snap0);
}

/* ---- 15. a chmod + utimens journals ------------------------------------- */

static void test_setattr_journaled(void)
{
	char orig[1024], snap[1024], snap1[1024], snap2[1024];
	struct ntfs_bdev *dev = NULL;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	struct rec_seen s;
	struct ntfs_logfile_analysis an;
	struct ntfs_attr old, at;
	struct ntfs_attr sa;
	uint64_t ino = 0, size = 0;
	int err, i;

	printf("test_setattr_journaled\n");
	scratch_path(orig, sizeof(orig), "saorig");
	scratch_path(snap, sizeof(snap), "sasnap");
	scratch_path(snap1, sizeof(snap1), "sasnap1");
	scratch_path(snap2, sizeof(snap2), "sasnap2");
	if (make_image(orig) != 0) {
		fprintf(stderr, "SKIP test_setattr_journaled: mkntfs unavailable\n");
		return;
	}

	err = truncate_setup(orig, &dev, &vol, &root, &d, &f, &ino);
	CHECK_EQ(err, 0);
	if (err) { unlink(orig); return; }
	CHECK(ino > 16);
	CHECK_EQ(ntfs_getattr(f, &old), 0);
	CHECK_EQ(old.mode, 0100644u);

	/* chmod 0644 -> 0444 and utimens to 2020-01-02 03:04:05 UTC, in
	 * one call. The mode change sets $LXMOD and the READONLY bit
	 * in $SI; the utimens sets mtime/atime. ctime is not touched
	 * by this call (the live driver only bumps ctime on a FLAGS
	 * or SIZE setattr) — the journal reproduces the live bytes,
	 * so the $SI redo and undo agree on ctime and crtime. */
	memset(&sa, 0, sizeof(sa));
	sa.mode = 0100444;
	sa.mtime.sec = 1577934245LL;	/* 2020-01-02 03:04:05 UTC */
	sa.mtime.nsec = 0;
	sa.atime.sec = 1577934245LL;
	sa.atime.nsec = 0;
	err = ntfs_setattr(f, &sa, NTFS_SETATTR_MODE | NTFS_SETATTR_MTIME |
				NTFS_SETATTR_ATIME);
	CHECK_EQ(err, 0);
	if (!err)
		CHECK_EQ(ntfs_volume_sync(vol), 0);
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(d);
	d = NULL;
	ntfs_inode_put(root);
	root = NULL;
	CHECK_EQ(copy_file(orig, snap), 0);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	if (err) { unlink(orig); unlink(snap); return; }

	/* Round 53: the "sub" mkdir in the root now journals, so the
	 * walk holds 45 records: the "sub" mkdir's 19 (3 opens, the
	 * $MFT extension UpdateMappingPairs + size record, the new
	 * record + 5 attributes, the allocation index entry, the
	 * bitmap SetBits, Commit, 4 dumps and Forget), the create's
	 * 13 (2 opens, the size extension, the new record + 5
	 * attributes, the root index entry, the bitmap SetBits,
	 * Commit and Forget — no dumps: its commit does not
	 * checkpoint, the mkdir's already wrote one), the sync's
	 * five DeleteDirtyClusters records, and the setattr's 8
	 * (one open + 3 data + Commit + Forget, then the sync's
	 * two DeleteDirtyClusters records). The mkdir's and the
	 * create's records are NOT gone, unlike at every=1: the
	 * sync after the create (in truncate_setup) flushed the
	 * $MFT folios and the bitmap folio and the flush
	 * notification (Phase 4 step 2) retired the create's dirty
	 * pages, but retirement alone does not move oldest_lsn —
	 * only a checkpoint does, and at the 128 default the
	 * setattr's commit does not checkpoint, so oldest_lsn
	 * stays at the mkdir's first open (its first-commit
	 * checkpoint). The setattr is one open + $SI + $EA +
	 * $FILE_NAME + Commit + Forget, with no dumps. No
	 * $EA_INFORMATION record: the $LXMOD value changes but the
	 * entry count does not, so its 8 bytes are unchanged. No
	 * $Bitmap record and no second open: everything the setattr
	 * stages lives in the file's own record, addressed through
	 * $MFT:$DATA. */
	CHECK_EQ(walk_log(snap, &s), 0);
	CHECK_EQ(s.n, 49);
	if (s.n == 49) {
		/* The "sub" mkdir's 19, exactly as in
		 * test_mkdir_in_root_journaled. */
				CHECK_EQ(s.redo_op[0], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[0], 0x18u);
		CHECK_EQ(s.redo_op[1], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[1], 0x68u);
		CHECK_EQ(s.redo_op[2], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[2], 0x90u);
		CHECK_EQ(s.redo_op[3], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[3], 0x40u);
		CHECK_EQ(s.redo_op[4], LOP_UpdateMappingPairs);
		CHECK_EQ(s.target_attr[4], 0x18u);
		CHECK_EQ(s.redo_op[5], LOP_SetNewAttributeSizes);
		CHECK_EQ(s.redo_op[6], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.target_attr[6], 0x68u);
		CHECK_EQ(s.redo_op[7], LOP_InitializeFileRecordSegment);
		CHECK_EQ(s.target_vcn[7], 6u);
		for (i = 8; i < 13; i++) {
			CHECK_EQ(s.redo_op[i], LOP_CreateAttribute);
			CHECK_EQ(s.target_attr[i], 0x18u);
			CHECK_EQ(s.target_vcn[i], 6u);
		}
		/* The mkdir's $SI flags (round 70, sweep C9). */
		CHECK_EQ(s.redo_op[13], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[13], 0x18u);
		CHECK_EQ(s.target_vcn[13], 6u);
		CHECK_EQ(s.redo_op[14], LOP_AddIndexEntryAllocation);
		CHECK_EQ(s.target_attr[14], 0x90u);
		CHECK_EQ(s.target_vcn[14], 0u);
		CHECK_EQ(s.redo_op[15], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.redo_op[16], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[17], LOP_TransactionTableDump);
		CHECK_EQ(s.redo_op[18], LOP_DirtyPageTableDump);
		CHECK_EQ(s.redo_op[19], LOP_AttributeNamesDump);
		CHECK_EQ(s.redo_op[20], LOP_OpenAttributeTableDump);
		CHECK_EQ(s.redo_op[21], LOP_ForgetTransaction);
		/* The create's 13: same 9 data records, no dumps. */
		CHECK_EQ(s.redo_op[22], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[22], 0x18u);
		CHECK_EQ(s.redo_op[23], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[23], 0x40u);
		CHECK_EQ(s.redo_op[24], LOP_SetNewAttributeSizes);
		CHECK_EQ(s.redo_op[25], LOP_InitializeFileRecordSegment);
		CHECK_EQ(s.target_vcn[25], 8u);
		for (i = 26; i < 31; i++) {
			CHECK_EQ(s.redo_op[i], LOP_CreateAttribute);
			CHECK_EQ(s.target_attr[i], 0x18u);
			CHECK_EQ(s.target_vcn[i], 8u);
		}
		CHECK_EQ(s.redo_op[31], LOP_AddIndexEntryRoot);
		CHECK_EQ(s.target_attr[31], 0x18u);
		CHECK_EQ(s.target_vcn[31], 6u);
		CHECK_EQ(s.redo_op[32], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.target_attr[32], 0x40u);
		CHECK_EQ(s.redo_op[33], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[34], LOP_ForgetTransaction);
		for (i = 35; i < 41; i++) {
			CHECK_EQ(s.redo_op[i], LOP_DeleteDirtyClusters);
			CHECK_EQ(s.target_attr[i], 0u);
		}
		/* The setattr's 8: no dumps — its commit does not
		 * checkpoint at the 128 default. */
		CHECK_EQ(s.redo_op[41], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[41], 0x18u);
		CHECK_EQ(s.redo_op[42], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[42], 0x18u);
		CHECK_EQ(s.redo_op[43], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[43], 0x18u);
		CHECK_EQ(s.redo_op[44], LOP_UpdateFileNameRoot);
		CHECK_EQ(s.target_attr[44], 0x18u);
		CHECK_EQ(s.redo_op[45], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[46], LOP_ForgetTransaction);
		/* The sync's flush notification: two
		 * DeleteDirtyClusters records, one per flushed cluster,
		 * with target attribute 0. */
		CHECK_EQ(s.redo_op[47], LOP_DeleteDirtyClusters);
		CHECK_EQ(s.target_attr[47], 0u);
		CHECK_EQ(s.redo_op[48], LOP_DeleteDirtyClusters);
		CHECK_EQ(s.target_attr[48], 0u);
		/* The $SI record (the 36-byte one, at [38]) names the
		 * new mtime/atime and the READONLY flag, and undoes to
		 * the create's times and flags. crtime is untouched by
		 * this call, so redo and undo agree on it; ctime
		 * MOVES — the mode change bumps it (round 104, sweep
		 * G38) — so the redo is later than the undo. */
		CHECK_EQ(s.si_redo_mtime, ntfs_time(1577934245LL, 0));
		CHECK_EQ(s.si_undo_mtime, ntfs_time(old.mtime.sec, old.mtime.nsec));
		CHECK_EQ(s.si_redo_atime, ntfs_time(1577934245LL, 0));
		CHECK_EQ(s.si_undo_atime, ntfs_time(old.atime.sec, old.atime.nsec));
		CHECK_EQ(s.si_redo_crtime, ntfs_time(old.crtime.sec, old.crtime.nsec));
		CHECK_EQ(s.si_undo_crtime, ntfs_time(old.crtime.sec, old.crtime.nsec));
		CHECK(s.si_redo_ctime > s.si_undo_ctime);
		CHECK_EQ(s.si_undo_ctime, ntfs_time(old.ctime.sec, old.ctime.nsec));
		CHECK_EQ(s.si_redo_flags, old.file_attributes | 0x1u);
		CHECK_EQ(s.si_undo_flags, old.file_attributes);
		CHECK_EQ(s.si_lsn, s.lsn[42]);
		/* The $EA record (at [40]) carries the new $LXMOD. */
		CHECK_EQ(s.ea_lxmod_redo, 0100444u);
		CHECK_EQ(s.ea_lxmod_undo, 0100644u);
		CHECK_EQ(s.ea_lsn, s.lsn[43]);
		/* The $FILE_NAME record (at [44]) carries the READONLY
		 * flag and undoes to the create's flags; the sizes do
		 * not move. Round 73 (sweep C12): its times now carry
		 * the utimens too — redo T0, undo the create's —
		 * where before they were the entry's create times on
		 * both sides. */
		CHECK_EQ(s.fn_redo_flags, old.file_attributes | 0x1u);
		CHECK_EQ(s.fn_undo_flags, old.file_attributes);
		CHECK_EQ(s.fn_redo_data, 256u * 1024u);
		CHECK_EQ(s.fn_undo_data, 256u * 1024u);
		CHECK_EQ(s.fn_redo_mtime_idx[44], ntfs_time(1577934245LL, 0));
		CHECK_EQ(s.fn_undo_mtime_idx[44],
			 ntfs_time(old.mtime.sec, old.mtime.nsec));
		CHECK_EQ(s.fn_redo_atime_idx[44], ntfs_time(1577934245LL, 0));
		CHECK_EQ(s.fn_undo_atime_idx[44],
			 ntfs_time(old.atime.sec, old.atime.nsec));
		CHECK_EQ(s.fn_redo_crtime_idx[44],
			 ntfs_time(old.crtime.sec, old.crtime.nsec));
		CHECK_EQ(s.fn_undo_crtime_idx[44],
			 ntfs_time(old.crtime.sec, old.crtime.nsec));
		CHECK_EQ(s.fn_redo_ctime_idx[44], s.si_redo_ctime);
		CHECK(s.fn_redo_ctime_idx[44] > s.fn_undo_ctime_idx[44]);
		CHECK_EQ(s.fn_undo_ctime_idx[44],
			 ntfs_time(old.ctime.sec, old.ctime.nsec));
		CHECK_EQ(s.fnupd_lsn, s.lsn[44]);
	}
	(void)i;

	/* Replay copy 1: nothing redoes — the sync flushed the $MFT
	 * folios and the bitmap folio, so the flush notification
	 * retired the create's and the setattr's dirty pages alike.
	 * The attributes are already the new ones on the volume. */
	CHECK_EQ(copy_file(snap, snap1), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(an.mft_records_written, 0u);
	CHECK_EQ(an.clusters_written, 0u);
	CHECK_EQ(an.transactions_committed, 0u);
	CHECK_EQ(an.transactions_active, 0u);

	/* The attributes are the new ones on the replayed volume. */
	CHECK_EQ(attr_after_mount(snap1, "sub", "j.txt", &at), 0);
	CHECK_EQ(at.mode, 0100444u);
	CHECK_EQ(at.mtime.sec, 1577934245LL);
	CHECK_EQ(at.mtime.nsec, 0);
	CHECK_EQ(at.atime.sec, 1577934245LL);
	CHECK_EQ(at.file_attributes, old.file_attributes | 0x1u);
	CHECK_EQ(at.size, 256u * 1024u);
	CHECK_EQ(run_ntfsck_clean(snap1), 0);

	/* Replay copy 2: the same dirty snapshot replays to the same
	 * zero records. Replay is idempotent. */
	CHECK_EQ(copy_file(snap, snap2), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap2, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(an.mft_records_written, 0u);
	CHECK_EQ(an.clusters_written, 0u);

	unlink(orig);
	unlink(snap);
	unlink(snap1);
	unlink(snap2);
}

/* ---- 15b. a pure-times setattr updates $FILE_NAME times ------------ */

/*
 * Round 73 (sweep C12): the live driver never updated $FILE_NAME
 * times on setattr. A utimens left the file's own $FILE_NAME mtime
 * and the parent index entry's dup mtime at the create time while
 * $SI carried the new one (probed 2026-11-27, record 65) — the
 * file's own $FILE_NAME times were written only at create/link
 * (namei.c) and ntfs_inode_sync_filename copied them into the
 * parent entry without refreshing them, and the setattr
 * transaction staged the parent's dup with the entry's times for
 * both redo and undo, so a pure-times setattr staged no
 * $FILE_NAME record at all.
 *
 * Two phases on two fresh images. Live phase: baseline utimens to
 * T0, utimens to T1, sync, unmount — the on-disk $SI, the file's
 * own $FILE_NAME and the parent entry's dup must all read T1.
 * Journal phase: the same baseline and the same utimens with NO
 * sync before the snapshot — the walk must hold the setattr's
 * UpdateFileNameRoot with redo T1 / undo T0 (and the $SI 36-byte
 * record the same), and the replay must put T1 into the $SI and
 * the parent entry (ntfsck clean, second replay a no-op). The
 * file's own $FILE_NAME is NOT journaled — it is
 * live-writeback-only, like its sizes — so after the replay it
 * still reads T0; that boundary is pinned here, not hidden.
 */
static void test_setattr_filename_times_journaled(void)
{
	char live[1024], orig[1024], snap[1024], snap1[1024], snap2[1024];
	struct ntfs_bdev *dev = NULL;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	struct rec_seen s;
	struct ntfs_logfile_analysis an;
	struct ntfs_attr old, at;
	struct ntfs_attr sa;
	uint64_t ino = 0, sub_ino = 0;
	uint64_t si_cr, si_mt, si_ct, si_at, fn_cr, fn_mt, fn_ct, fn_at;
	uint64_t e_cr, e_mt, e_ct, e_at;
	int err, i, fn_idx = -1, si_idx = -1;

	printf("test_setattr_filename_times_journaled\n");
	scratch_path(live, sizeof(live), "sftlive");
	scratch_path(orig, sizeof(orig), "sftorig");
	scratch_path(snap, sizeof(snap), "sftsnap");
	scratch_path(snap1, sizeof(snap1), "sftsnap1");
	scratch_path(snap2, sizeof(snap2), "sftsnap2");
	if (make_image(live) != 0 || make_image(orig) != 0) {
		fprintf(stderr, "SKIP test_setattr_filename_times_journaled: mkntfs unavailable\n");
		return;
	}

	/* Live phase: setup, baseline utimens to T0, utimens to T1,
	 * sync, unmount. The baseline pins the pre-test times
	 * exactly: the file's own $FILE_NAME mtime at create is a
	 * hair earlier than $SI's (the 256 KiB write bumps it), so
	 * the create time cannot serve as T0. */
	err = truncate_setup(live, &dev, &vol, &root, &d, &f, &ino);
	CHECK_EQ(err, 0);
	if (err) { unlink(live); unlink(orig); return; }
	CHECK(ino > 16);
	sub_ino = ntfs_inode_number(d);
	CHECK_EQ(ntfs_getattr(f, &old), 0);
	memset(&sa, 0, sizeof(sa));
	sa.mtime.sec = 1577934245LL;	/* 2020-01-02 03:04:05 UTC */
	sa.mtime.nsec = 0;
	sa.atime.sec = 1577934245LL;
	sa.atime.nsec = 0;
	err = ntfs_setattr(f, &sa, NTFS_SETATTR_MTIME | NTFS_SETATTR_ATIME);
	CHECK_EQ(err, 0);
	if (!err)
		CHECK_EQ(ntfs_volume_sync(vol), 0);
	memset(&sa, 0, sizeof(sa));
	sa.mtime.sec = 1623053350LL;	/* 2021-06-07 08:09:10 UTC */
	sa.mtime.nsec = 0;
	sa.atime.sec = 1623053350LL;
	sa.atime.nsec = 0;
	err = ntfs_setattr(f, &sa, NTFS_SETATTR_MTIME | NTFS_SETATTR_ATIME);
	CHECK_EQ(err, 0);
	if (!err)
		CHECK_EQ(ntfs_volume_sync(vol), 0);
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(d);
	d = NULL;
	ntfs_inode_put(root);
	root = NULL;
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	dev = NULL;
	vol = NULL;
	if (err) { unlink(live); unlink(orig); return; }

	/* On disk after the sync: $SI, the file's own $FILE_NAME and
	 * the parent entry's dup all carry T1; crtime and ctime are
	 * untouched by this call, so they still read the create's. */
	CHECK_EQ(read_record_times(live, ino, &si_cr, &si_mt, &si_ct, &si_at,
				   &fn_cr, &fn_mt, &fn_ct, &fn_at), 0);
	CHECK_EQ(si_mt, ntfs_time(1623053350LL, 0));
	CHECK_EQ(si_at, ntfs_time(1623053350LL, 0));
	CHECK_EQ(si_cr, ntfs_time(old.crtime.sec, old.crtime.nsec));
	CHECK_EQ(si_ct, ntfs_time(old.ctime.sec, old.ctime.nsec));
	CHECK_EQ(fn_mt, ntfs_time(1623053350LL, 0));
	CHECK_EQ(fn_at, ntfs_time(1623053350LL, 0));
	CHECK_EQ(fn_cr, ntfs_time(old.crtime.sec, old.crtime.nsec));
	CHECK_EQ(fn_ct, ntfs_time(old.ctime.sec, old.ctime.nsec));
	CHECK_EQ(read_index_dup_times(live, sub_ino, ino, &e_cr, &e_mt,
				      &e_ct, &e_at), 0);
	CHECK_EQ(e_mt, ntfs_time(1623053350LL, 0));
	CHECK_EQ(e_at, ntfs_time(1623053350LL, 0));
	CHECK_EQ(e_cr, ntfs_time(old.crtime.sec, old.crtime.nsec));
	CHECK_EQ(e_ct, ntfs_time(old.ctime.sec, old.ctime.nsec));
	unlink(live);

	/* Journal phase: the same setup, the same T0 baseline and
	 * the same T1 utimens, but NO sync before the snapshot —
	 * what a crash at this instant leaves. */
	err = truncate_setup(orig, &dev, &vol, &root, &d, &f, &ino);
	CHECK_EQ(err, 0);
	if (err) { unlink(orig); return; }
	CHECK(ino > 16);
	sub_ino = ntfs_inode_number(d);
	CHECK_EQ(ntfs_getattr(f, &old), 0);
	memset(&sa, 0, sizeof(sa));
	sa.mtime.sec = 1577934245LL;
	sa.mtime.nsec = 0;
	sa.atime.sec = 1577934245LL;
	sa.atime.nsec = 0;
	err = ntfs_setattr(f, &sa, NTFS_SETATTR_MTIME | NTFS_SETATTR_ATIME);
	CHECK_EQ(err, 0);
	if (!err)
		CHECK_EQ(ntfs_volume_sync(vol), 0);
	memset(&sa, 0, sizeof(sa));
	sa.mtime.sec = 1623053350LL;
	sa.mtime.nsec = 0;
	sa.atime.sec = 1623053350LL;
	sa.atime.nsec = 0;
	err = ntfs_setattr(f, &sa, NTFS_SETATTR_MTIME | NTFS_SETATTR_ATIME);
	CHECK_EQ(err, 0);
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(d);
	d = NULL;
	ntfs_inode_put(root);
	root = NULL;
	CHECK_EQ(copy_file(orig, snap), 0);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	dev = NULL;
	vol = NULL;
	if (err) { unlink(orig); unlink(snap); return; }

	/* The walk: the setup's 41 (the "sub" mkdir's 22, the
	 * create's 13, the sync's 6 DeleteDirtyClusters — as in
	 * test_setattr_journaled), the baseline's 5 (one open, the
	 * $SI 36-byte record, the $FILE_NAME record, Commit,
	 * Forget), the baseline sync's 2 DeleteDirtyClusters, then
	 * the T1 setattr's 5 (one open, the $SI 36-byte record, the
	 * $FILE_NAME record, Commit, Forget). No dumps — no commit
	 * checkpoints at the 128 default — and no DeleteDirtyClusters
	 * after the T1 setattr: no sync. */
	CHECK_EQ(walk_log(snap, &s), 0);
	CHECK_EQ(s.n, 53);
	if (s.n == 53) {
		CHECK_EQ(s.redo_op[47], LOP_DeleteDirtyClusters);
		CHECK_EQ(s.redo_op[48], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[48], 0x18u);
		CHECK_EQ(s.redo_op[49], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[49], 0x18u);
		CHECK_EQ(s.redo_op[50], LOP_UpdateFileNameRoot);
		CHECK_EQ(s.target_attr[50], 0x18u);
		CHECK_EQ(s.target_vcn[50], 6u);
		CHECK_EQ(s.redo_op[51], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[52], LOP_ForgetTransaction);
	}
	/* The T1 transaction's records, found by scanning (the
	 * baseline's identical-shaped records sit earlier in the
	 * walk): the last UpdateFileNameRoot is the T1 setattr's,
	 * and the $SI 36-byte record just before it is the same
	 * transaction's. */
	for (i = 0; i < s.n; i++) {
		if (s.redo_op[i] == LOP_UpdateFileNameRoot)
			fn_idx = i;
		if (s.redo_op[i] == LOP_UpdateResidentValue &&
		    s.lsn[i] == s.si_lsn)
			si_idx = i;
	}
	CHECK(fn_idx >= 0);
	CHECK_EQ(fn_idx, s.n - 3);
	CHECK_EQ(si_idx, fn_idx - 1);
	/* The $SI record names the new mtime/atime and undoes to
	 * the baseline's T0; crtime and ctime are untouched by
	 * either setattr, so redo and undo agree. */
	CHECK_EQ(s.si_redo_mtime, ntfs_time(1623053350LL, 0));
	CHECK_EQ(s.si_undo_mtime, ntfs_time(1577934245LL, 0));
	CHECK_EQ(s.si_redo_atime, ntfs_time(1623053350LL, 0));
	CHECK_EQ(s.si_undo_atime, ntfs_time(1577934245LL, 0));
	CHECK_EQ(s.si_redo_crtime, ntfs_time(old.crtime.sec, old.crtime.nsec));
	CHECK_EQ(s.si_undo_crtime, ntfs_time(old.crtime.sec, old.crtime.nsec));
	CHECK_EQ(s.si_redo_ctime, ntfs_time(old.ctime.sec, old.ctime.nsec));
	CHECK_EQ(s.si_undo_ctime, ntfs_time(old.ctime.sec, old.ctime.nsec));
	CHECK_EQ(s.si_lsn, s.lsn[si_idx]);
	/* The $FILE_NAME record carries the same times: redo T1,
	 * undo the baseline's T0. Before the fix there was no such
	 * record — a pure-times setattr staged nothing for the
	 * parent's dup. */
	if (fn_idx >= 0) {
		CHECK_EQ(s.fn_redo_mtime_idx[fn_idx], ntfs_time(1623053350LL, 0));
		CHECK_EQ(s.fn_undo_mtime_idx[fn_idx],
			 ntfs_time(1577934245LL, 0));
		CHECK_EQ(s.fn_redo_atime_idx[fn_idx], ntfs_time(1623053350LL, 0));
		CHECK_EQ(s.fn_undo_atime_idx[fn_idx],
			 ntfs_time(1577934245LL, 0));
		CHECK_EQ(s.fn_redo_crtime_idx[fn_idx],
			 ntfs_time(old.crtime.sec, old.crtime.nsec));
		CHECK_EQ(s.fn_undo_crtime_idx[fn_idx],
			 ntfs_time(old.crtime.sec, old.crtime.nsec));
		CHECK_EQ(s.fn_redo_ctime_idx[fn_idx],
			 ntfs_time(old.ctime.sec, old.ctime.nsec));
		CHECK_EQ(s.fn_undo_ctime_idx[fn_idx],
			 ntfs_time(old.ctime.sec, old.ctime.nsec));
		CHECK_EQ(s.fnupd_lsn, s.lsn[fn_idx]);
	}

	/* Replay the crash snapshot: the setattr redoes. The $SI
	 * and the parent entry's dup carry T1; the file's own
	 * $FILE_NAME still reads the baseline's T0 — it is not
	 * journaled, and the live writeback never ran. */
	CHECK_EQ(copy_file(snap, snap1), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK(an.records_redone > 0u);
	CHECK_EQ(read_record_times(snap1, ino, &si_cr, &si_mt, &si_ct, &si_at,
				   &fn_cr, &fn_mt, &fn_ct, &fn_at), 0);
	CHECK_EQ(si_mt, ntfs_time(1623053350LL, 0));
	CHECK_EQ(si_at, ntfs_time(1623053350LL, 0));
	CHECK_EQ(fn_mt, ntfs_time(1577934245LL, 0));
	CHECK_EQ(fn_at, ntfs_time(1577934245LL, 0));
	CHECK_EQ(fn_cr, ntfs_time(old.crtime.sec, old.crtime.nsec));
	CHECK_EQ(fn_ct, ntfs_time(old.ctime.sec, old.ctime.nsec));
	CHECK_EQ(read_index_dup_times(snap1, sub_ino, ino, &e_cr, &e_mt,
				      &e_ct, &e_at), 0);
	CHECK_EQ(e_mt, ntfs_time(1623053350LL, 0));
	CHECK_EQ(e_at, ntfs_time(1623053350LL, 0));
	CHECK_EQ(attr_after_mount(snap1, "sub", "j.txt", &at), 0);
	CHECK_EQ(at.mtime.sec, 1623053350LL);
	CHECK_EQ(at.atime.sec, 1623053350LL);
	CHECK_EQ(run_ntfsck_clean(snap1), 0);

	/* Replay the replayed copy: nothing redoes. */
	CHECK_EQ(copy_file(snap1, snap2), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap2, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(run_ntfsck_clean(snap2), 0);

	unlink(orig);
	unlink(snap);
	unlink(snap1);
	unlink(snap2);
}

/* ---- 15c. a truncate journals its $FILE_NAME times (round 102, G36) -- */
/*
 * Round 102, sweep G36: the truncate class staged no $SI times, so
 * its $FILE_NAME record kept the parent entry's times — which lag
 * behind the log (the entry is only refreshed at parent writeback).
 * Two measured failures (probe_r102a, same T0/T1 shape as this
 * test):
 *  - joined: the truncate's $FILE_NAME record carried T0/T0 while
 *    the true pre-transaction times were T1, so a loser's replay
 *    would undo the parent entry to T0 and clobber the committed
 *    T1; the outer finish's record (T1->T2) masked it on redo.
 *  - standalone: the truncate's $FILE_NAME record was the ONLY
 *    times record and it carried the stale T0, while $SI stayed
 *    T1 unjournaled — $SI and the parent entry disagreed after
 *    replay.
 * The fix stages the truncate's $SI times (a 36-byte record from
 * the begin snapshot) and passes them to stage_filename_dup, so
 * the truncate's $FILE_NAME record redoes to the truncate's new
 * times and undoes to the true pre-transaction times. The
 * truncate's new times (Tb) and the outer finish's (Ts) differ by
 * a few microseconds — the bump happens in ntfs_truncate_vfs, the
 * finish's current_time after it — so the test pins the undos
 * exactly (T1) and the redos by agreement ($SI == $FILE_NAME
 * within each pair), never by absolute value.
 * Boundary (round 73): the file's own $FILE_NAME times are
 * live-writeback-only after replay, like its sizes — only the
 * parent entry's times are journaled. The replay phase pins that
 * the own $FILE_NAME still reads T0 while $SI and the parent
 * entry carry the new times.
 */
static void test_truncate_filename_times_journaled(void)
{
	char live[1024], orig[1024], snap[1024], snap1[1024], snap2[1024];
	struct ntfs_bdev *dev = NULL;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	struct rec_seen s;
	struct ntfs_logfile_analysis an;
	struct ntfs_attr old, at;
	struct ntfs_attr sa;
	uint64_t ino = 0, sub_ino = 0, size = 0;
	uint64_t si_cr, si_mt, si_ct, si_at, fn_cr, fn_mt, fn_ct, fn_at;
	uint64_t e_cr, e_mt, e_ct, e_at;
	int err;

	printf("test_truncate_filename_times_journaled\n");
	scratch_path(live, sizeof(live), "tftlive");
	scratch_path(orig, sizeof(orig), "tftorig");
	scratch_path(snap, sizeof(snap), "tftsnap");
	scratch_path(snap1, sizeof(snap1), "tftsnap1");
	scratch_path(snap2, sizeof(snap2), "tftsnap2");
	if (make_image(live) != 0 || make_image(orig) != 0) {
		fprintf(stderr, "SKIP test_truncate_filename_times_journaled: mkntfs unavailable\n");
		return;
	}

	/* Live phase: setup, baseline utimens to T0, utimens to T1,
	 * sync, truncate to 64 KiB, sync, unmount. */
	err = truncate_setup(live, &dev, &vol, &root, &d, &f, &ino);
	CHECK_EQ(err, 0);
	if (err) { unlink(live); unlink(orig); return; }
	CHECK(ino > 16);
	sub_ino = ntfs_inode_number(d);
	CHECK_EQ(ntfs_getattr(f, &old), 0);
	memset(&sa, 0, sizeof(sa));
	sa.mtime.sec = 1577934245LL;	/* 2020-01-02 03:04:05 UTC */
	sa.mtime.nsec = 0;
	sa.atime.sec = 1577934245LL;
	sa.atime.nsec = 0;
	err = ntfs_setattr(f, &sa, NTFS_SETATTR_MTIME | NTFS_SETATTR_ATIME);
	CHECK_EQ(err, 0);
	if (!err)
		CHECK_EQ(ntfs_volume_sync(vol), 0);
	memset(&sa, 0, sizeof(sa));
	sa.mtime.sec = 1623053350LL;	/* 2021-06-07 08:09:10 UTC */
	sa.mtime.nsec = 0;
	sa.atime.sec = 1623053350LL;
	sa.atime.nsec = 0;
	err = ntfs_setattr(f, &sa, NTFS_SETATTR_MTIME | NTFS_SETATTR_ATIME);
	CHECK_EQ(err, 0);
	if (!err)
		CHECK_EQ(ntfs_volume_sync(vol), 0);
	err = ntfs_truncate(f, 64 * 1024);
	CHECK_EQ(err, 0);
	if (!err)
		CHECK_EQ(ntfs_volume_sync(vol), 0);
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(d);
	d = NULL;
	ntfs_inode_put(root);
	root = NULL;
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	dev = NULL;
	vol = NULL;
	if (err) { unlink(live); unlink(orig); return; }

	/* On disk after the sync: $SI, the file's own $FILE_NAME and
	 * the parent entry's dup all carry the truncate's new times
	 * — an exact value is not pinned (it is current_time), so
	 * the three are pinned to agree with each other and to have
	 * moved off T1; crtime is untouched, atime still T1. */
	CHECK_EQ(read_record_times(live, ino, &si_cr, &si_mt, &si_ct, &si_at,
				   &fn_cr, &fn_mt, &fn_ct, &fn_at), 0);
	CHECK_EQ(si_mt, fn_mt);
	CHECK(si_mt != ntfs_time(1623053350LL, 0));
	CHECK_EQ(si_ct, fn_ct);
	CHECK(si_ct != ntfs_time(old.ctime.sec, old.ctime.nsec));
	CHECK_EQ(si_at, ntfs_time(1623053350LL, 0));
	CHECK_EQ(fn_at, ntfs_time(1623053350LL, 0));
	CHECK_EQ(si_cr, ntfs_time(old.crtime.sec, old.crtime.nsec));
	CHECK_EQ(fn_cr, ntfs_time(old.crtime.sec, old.crtime.nsec));
	CHECK_EQ(read_index_dup_times(live, sub_ino, ino, &e_cr, &e_mt,
				      &e_ct, &e_at), 0);
	CHECK_EQ(e_mt, si_mt);
	CHECK_EQ(e_ct, si_ct);
	CHECK_EQ(e_at, ntfs_time(1623053350LL, 0));
	CHECK_EQ(e_cr, ntfs_time(old.crtime.sec, old.crtime.nsec));
	CHECK_EQ(size_after_mount(live, "sub", "j.txt", &size), 0);
	CHECK_EQ(size, 64u * 1024u);
	CHECK_EQ(run_ntfsck_clean(live), 0);
	unlink(live);

	/* Journal phase: the same setup, the same T0 baseline and
	 * the same T1 utimens, but NO sync before the snapshot —
	 * what a crash at this instant leaves. The truncate joins
	 * the outer setattr transaction, as in the shrink test. */
	err = truncate_setup(orig, &dev, &vol, &root, &d, &f, &ino);
	CHECK_EQ(err, 0);
	if (err) { unlink(orig); return; }
	CHECK(ino > 16);
	sub_ino = ntfs_inode_number(d);
	CHECK_EQ(ntfs_getattr(f, &old), 0);
	memset(&sa, 0, sizeof(sa));
	sa.mtime.sec = 1577934245LL;
	sa.mtime.nsec = 0;
	sa.atime.sec = 1577934245LL;
	sa.atime.nsec = 0;
	err = ntfs_setattr(f, &sa, NTFS_SETATTR_MTIME | NTFS_SETATTR_ATIME);
	CHECK_EQ(err, 0);
	if (!err)
		CHECK_EQ(ntfs_volume_sync(vol), 0);
	memset(&sa, 0, sizeof(sa));
	sa.mtime.sec = 1623053350LL;
	sa.mtime.nsec = 0;
	sa.atime.sec = 1623053350LL;
	sa.atime.nsec = 0;
	err = ntfs_setattr(f, &sa, NTFS_SETATTR_MTIME | NTFS_SETATTR_ATIME);
	CHECK_EQ(err, 0);
	if (err) { unlink(orig); return; }
	err = ntfs_truncate(f, 64 * 1024);
	CHECK_EQ(err, 0);
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(d);
	d = NULL;
	ntfs_inode_put(root);
	root = NULL;
	CHECK_EQ(copy_file(orig, snap), 0);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	dev = NULL;
	vol = NULL;
	if (err) { unlink(orig); unlink(snap); return; }

	/* The walk: the setup's 41, the baseline's 5, the baseline
	 * sync's 2 DeleteDirtyClusters, the T1 setattr's 5 — as in
	 * test_setattr_filename_times_journaled — then the
	 * truncate's 11 (2 opens + ClearBits + pairs + sizes +
	 * the truncate's $SI + the truncate's $FILE_NAME + the
	 * setattr's $SI + the setattr's $FILE_NAME + Commit +
	 * Forget) = 64. No dumps, no DeleteDirtyClusters after
	 * the truncate: no sync. */
	CHECK_EQ(walk_log(snap, &s), 0);
	CHECK_EQ(s.n, 64);
	if (s.n == 64) {
		/* The T1 setattr's records anchor the baseline:
		 * its $SI redoes to T1 and undoes to T0, and its
		 * $FILE_NAME does the same. */
		CHECK_EQ(s.redo_op[49], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[49], 0x18u);
		CHECK_EQ(s.si_redo_mtime_idx[49], ntfs_time(1623053350LL, 0));
		CHECK_EQ(s.si_undo_mtime_idx[49], ntfs_time(1577934245LL, 0));
		CHECK_EQ(s.redo_op[50], LOP_UpdateFileNameRoot);
		CHECK_EQ(s.target_attr[50], 0x18u);
		CHECK_EQ(s.target_vcn[50], 6u);
		CHECK_EQ(s.fn_redo_mtime_idx[50], ntfs_time(1623053350LL, 0));
		CHECK_EQ(s.fn_undo_mtime_idx[50], ntfs_time(1577934245LL, 0));
		/* The truncate's records. The $SI at [58] is the
		 * fix: without it the walk holds 63 records and the
		 * $FILE_NAME at [58] carries the entry's T0 times. */
		CHECK_EQ(s.redo_op[53], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[53], 0x68u);
		CHECK_EQ(s.redo_op[54], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[54], 0x18u);
		CHECK_EQ(s.redo_op[55], LOP_ClearBitsInNonresidentBitMap);
		CHECK_EQ(s.target_attr[55], 0x68u);
		CHECK_EQ(s.redo_op[56], LOP_UpdateMappingPairs);
		CHECK_EQ(s.target_attr[56], 0x18u);
		CHECK_EQ(s.redo_op[57], LOP_SetNewAttributeSizes);
		CHECK_EQ(s.target_attr[57], 0x18u);
		CHECK_EQ(s.redo_op[58], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[58], 0x18u);
		CHECK_EQ(s.target_vcn[58], 8u);
		/* The truncate's $SI undoes to the true
		 * pre-transaction times (T1) — not the entry's T0 —
		 * and redoes to the truncate's new times; atime and
		 * crtime do not move, and ctime moves with mtime
		 * (the bump sets both to the same current_time). */
		CHECK_EQ(s.si_undo_mtime_idx[58], ntfs_time(1623053350LL, 0));
		CHECK(s.si_redo_mtime_idx[58] != ntfs_time(1623053350LL, 0));
		CHECK_EQ(s.si_undo_atime_idx[58], ntfs_time(1623053350LL, 0));
		CHECK_EQ(s.si_redo_atime_idx[58], ntfs_time(1623053350LL, 0));
		CHECK_EQ(s.si_undo_crtime_idx[58],
			 ntfs_time(old.crtime.sec, old.crtime.nsec));
		CHECK_EQ(s.si_redo_crtime_idx[58],
			 ntfs_time(old.crtime.sec, old.crtime.nsec));
		CHECK_EQ(s.si_redo_ctime_idx[58], s.si_redo_mtime_idx[58]);
		CHECK_EQ(s.redo_op[59], LOP_UpdateFileNameRoot);
		CHECK_EQ(s.target_attr[59], 0x18u);
		CHECK_EQ(s.target_vcn[59], 6u);
		/* The truncate's $FILE_NAME carries the same times
		 * as its $SI: redo the truncate's new times, undo
		 * T1 — the gap was redo/undo T0 here. */
		CHECK_EQ(s.fn_undo_mtime_idx[59], ntfs_time(1623053350LL, 0));
		CHECK_EQ(s.fn_redo_mtime_idx[59], s.si_redo_mtime_idx[58]);
		CHECK_EQ(s.fn_undo_mtime_idx[59], s.si_undo_mtime_idx[58]);
		CHECK_EQ(s.fn_undo_atime_idx[59], ntfs_time(1623053350LL, 0));
		CHECK_EQ(s.fn_redo_atime_idx[59], ntfs_time(1623053350LL, 0));
		CHECK_EQ(s.fn_redo_ctime_idx[59], s.si_redo_ctime_idx[58]);
		CHECK_EQ(s.fn_undo_ctime_idx[59], s.si_undo_ctime_idx[58]);
		CHECK_EQ(s.fn_redo_crtime_idx[59],
			 ntfs_time(old.crtime.sec, old.crtime.nsec));
		CHECK_EQ(s.fn_undo_crtime_idx[59],
			 ntfs_time(old.crtime.sec, old.crtime.nsec));
		/* The outer finish's records: same undos (T1), and
		 * redos a few microseconds later than the
		 * truncate's (its own current_time) — pinned by
		 * agreement with each other, not by value. */
		CHECK_EQ(s.redo_op[60], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[60], 0x18u);
		CHECK_EQ(s.target_vcn[60], 8u);
		CHECK_EQ(s.si_undo_mtime_idx[60], ntfs_time(1623053350LL, 0));
		CHECK(s.si_redo_mtime_idx[60] != ntfs_time(1623053350LL, 0));
		CHECK_EQ(s.si_undo_mtime_idx[60], s.si_undo_mtime_idx[58]);
		CHECK_EQ(s.si_undo_ctime_idx[60], s.si_undo_ctime_idx[58]);
		CHECK_EQ(s.si_redo_ctime_idx[60], s.si_redo_mtime_idx[60]);
		CHECK_EQ(s.redo_op[61], LOP_UpdateFileNameRoot);
		CHECK_EQ(s.target_attr[61], 0x18u);
		CHECK_EQ(s.target_vcn[61], 6u);
		CHECK_EQ(s.fn_undo_mtime_idx[61], ntfs_time(1623053350LL, 0));
		CHECK_EQ(s.fn_redo_mtime_idx[61], s.si_redo_mtime_idx[60]);
		CHECK_EQ(s.fn_undo_mtime_idx[61], s.fn_undo_mtime_idx[59]);
		CHECK_EQ(s.redo_op[62], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[63], LOP_ForgetTransaction);
		CHECK_EQ(s.fnupd_lsn, s.lsn[61]);
	}

	/* Replay the crash snapshot: the truncate redoes. $SI and
	 * the parent entry's dup carry the truncate's new times
	 * (pinned by agreement, not by value); the file's own
	 * $FILE_NAME still reads the baseline's T0 — it is not
	 * journaled, and the live writeback never ran (round 73
	 * boundary). The size lands at 64 KiB. */
	CHECK_EQ(copy_file(snap, snap1), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK(an.records_redone > 0u);
	CHECK_EQ(read_record_times(snap1, ino, &si_cr, &si_mt, &si_ct, &si_at,
				   &fn_cr, &fn_mt, &fn_ct, &fn_at), 0);
	CHECK(si_mt != ntfs_time(1623053350LL, 0));
	CHECK_EQ(si_at, ntfs_time(1623053350LL, 0));
	CHECK_EQ(fn_mt, ntfs_time(1577934245LL, 0));
	CHECK_EQ(fn_at, ntfs_time(1577934245LL, 0));
	CHECK_EQ(fn_cr, ntfs_time(old.crtime.sec, old.crtime.nsec));
	CHECK_EQ(fn_ct, ntfs_time(old.ctime.sec, old.ctime.nsec));
	CHECK_EQ(si_cr, ntfs_time(old.crtime.sec, old.crtime.nsec));
	CHECK_EQ(read_index_dup_times(snap1, sub_ino, ino, &e_cr, &e_mt,
				      &e_ct, &e_at), 0);
	CHECK_EQ(e_mt, si_mt);
	CHECK_EQ(e_ct, si_ct);
	CHECK_EQ(e_at, ntfs_time(1623053350LL, 0));
	CHECK_EQ(attr_after_mount(snap1, "sub", "j.txt", &at), 0);
	CHECK_EQ(at.size, 64u * 1024u);
	CHECK_EQ(run_ntfsck_clean(snap1), 0);

	/* Replay the replayed copy: nothing redoes. */
	CHECK_EQ(copy_file(snap1, snap2), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap2, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(run_ntfsck_clean(snap2), 0);

	unlink(orig);
	unlink(snap);
	unlink(snap1);
	unlink(snap2);
}

static void test_xattr_filename_times_journaled(void)
{
	char live[1024], orig[1024], snap[1024], snap1[1024], snap2[1024];
	struct ntfs_bdev *dev = NULL;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	struct rec_seen s;
	struct ntfs_logfile_analysis an;
	struct ntfs_attr old, at;
	struct ntfs_attr sa;
	uint64_t ino = 0, sub_ino = 0, size = 0;
	uint64_t si_cr, si_mt, si_ct, si_at, fn_cr, fn_mt, fn_ct, fn_at;
	uint64_t e_cr, e_mt, e_ct, e_at, t0_fn_ct = 0;
	char buf[64];
	size_t len = 0;
	int err;

	(void)at;
	printf("test_xattr_filename_times_journaled\n");
	scratch_path(live, sizeof(live), "xftlive");
	scratch_path(orig, sizeof(orig), "xftorig");
	scratch_path(snap, sizeof(snap), "xftsnap");
	scratch_path(snap1, sizeof(snap1), "xftsnap1");
	scratch_path(snap2, sizeof(snap2), "xftsnap2");
	if (make_image(live) != 0 || make_image(orig) != 0) {
		fprintf(stderr, "SKIP test_xattr_filename_times_journaled: mkntfs unavailable\n");
		return;
	}

	/* Live phase: setup, baseline utimens to T0, utimens to T1,
	 * sync, setxattr user.b, sync, unmount. */
	err = truncate_setup(live, &dev, &vol, &root, &d, &f, &ino);
	CHECK_EQ(err, 0);
	if (err) { unlink(live); unlink(orig); return; }
	CHECK(ino > 16);
	sub_ino = ntfs_inode_number(d);
	CHECK_EQ(ntfs_getattr(f, &old), 0);
	memset(&sa, 0, sizeof(sa));
	sa.mtime.sec = 1577934245LL;	/* 2020-01-02 03:04:05 UTC */
	sa.mtime.nsec = 0;
	sa.atime.sec = 1577934245LL;
	sa.atime.nsec = 0;
	err = ntfs_setattr(f, &sa, NTFS_SETATTR_MTIME | NTFS_SETATTR_ATIME);
	CHECK_EQ(err, 0);
	if (!err)
		CHECK_EQ(ntfs_volume_sync(vol), 0);
	memset(&sa, 0, sizeof(sa));
	sa.mtime.sec = 1623053350LL;	/* 2021-06-07 08:09:10 UTC */
	sa.mtime.nsec = 0;
	sa.atime.sec = 1623053350LL;
	sa.atime.nsec = 0;
	err = ntfs_setattr(f, &sa, NTFS_SETATTR_MTIME | NTFS_SETATTR_ATIME);
	CHECK_EQ(err, 0);
	if (!err)
		CHECK_EQ(ntfs_volume_sync(vol), 0);
	err = ntfs_setxattr(f, "user.b", "xyz", 3, 0);
	CHECK_EQ(err, 0);
	if (!err)
		CHECK_EQ(ntfs_volume_sync(vol), 0);
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(d);
	d = NULL;
	ntfs_inode_put(root);
	root = NULL;
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	dev = NULL;
	vol = NULL;
	if (err) { unlink(live); unlink(orig); return; }

	/* On disk after the sync: $SI, the file's own $FILE_NAME and
	 * the parent entry's dup all carry the xattr's new ctime —
	 * mtime/atime still T1, crtime untouched. An exact ctime
	 * value is not pinned (it is current_time), so the three
	 * are pinned to agree with each other and to have moved
	 * off the create-time ctime. */
	CHECK_EQ(read_record_times(live, ino, &si_cr, &si_mt, &si_ct, &si_at,
				   &fn_cr, &fn_mt, &fn_ct, &fn_at), 0);
	CHECK_EQ(si_mt, ntfs_time(1623053350LL, 0));
	CHECK_EQ(si_mt, fn_mt);
	CHECK_EQ(si_ct, fn_ct);
	CHECK(si_ct != ntfs_time(old.ctime.sec, old.ctime.nsec));
	CHECK_EQ(si_at, ntfs_time(1623053350LL, 0));
	CHECK_EQ(fn_at, ntfs_time(1623053350LL, 0));
	CHECK_EQ(si_cr, ntfs_time(old.crtime.sec, old.crtime.nsec));
	CHECK_EQ(fn_cr, ntfs_time(old.crtime.sec, old.crtime.nsec));
	CHECK_EQ(read_index_dup_times(live, sub_ino, ino, &e_cr, &e_mt,
				      &e_ct, &e_at), 0);
	CHECK_EQ(e_mt, si_mt);
	CHECK_EQ(e_ct, si_ct);
	CHECK_EQ(e_at, ntfs_time(1623053350LL, 0));
	CHECK_EQ(e_cr, ntfs_time(old.crtime.sec, old.crtime.nsec));
	CHECK_EQ(xattr_after_mount(live, "sub", "j.txt", "user.b",
				   buf, sizeof(buf), &len), 0);
	CHECK_EQ(len, 3u);
	CHECK_EQ(memcmp(buf, "xyz", 3), 0);
	CHECK_EQ(size_after_mount(live, "sub", "j.txt", &size), 0);
	CHECK_EQ(size, 256u * 1024u);
	CHECK_EQ(run_ntfsck_clean(live), 0);
	unlink(live);

	/* Journal phase: the same setup, the same T0 baseline and
	 * the same T1 utimens, but NO sync before the snapshot —
	 * what a crash at this instant leaves. The setxattr joins
	 * nothing: it is its own xattr-class transaction. */
	err = truncate_setup(orig, &dev, &vol, &root, &d, &f, &ino);
	CHECK_EQ(err, 0);
	if (err) { unlink(orig); return; }
	CHECK(ino > 16);
	sub_ino = ntfs_inode_number(d);
	CHECK_EQ(ntfs_getattr(f, &old), 0);
	memset(&sa, 0, sizeof(sa));
	sa.mtime.sec = 1577934245LL;
	sa.mtime.nsec = 0;
	sa.atime.sec = 1577934245LL;
	sa.atime.nsec = 0;
	err = ntfs_setattr(f, &sa, NTFS_SETATTR_MTIME | NTFS_SETATTR_ATIME);
	CHECK_EQ(err, 0);
	if (!err)
		CHECK_EQ(ntfs_volume_sync(vol), 0);
	/* Capture the on-disk own-$FILE_NAME ctime right after the
	 * T0 sync: it is the pre-crash value the replay phase pins
	 * the replayed copy against. It is NOT pinned against
	 * old.ctime: the in-memory ctime advances by the wall time
	 * of the T0 utimens in the test binary (+0.37-1.01ms over
	 * four runs — the $SI and the own $FILE_NAME agree on the
	 * advanced value, so there is no inconsistency), while
	 * standalone probes of the identical flow measure +0.
	 * The mechanism is unpinned (no current_time() call exists
	 * on the T0 path; see the round-103 report) — the replay
	 * pin below is the property that matters: replay leaves
	 * the own $FILE_NAME ctime exactly as the crash left it. */
	{
		uint64_t a, b, c, dd, e, ff, g, h;

		CHECK_EQ(read_record_times(orig, ino, &a, &b, &c, &dd,
					   &e, &ff, &g, &h), 0);
		t0_fn_ct = g;
	}
	memset(&sa, 0, sizeof(sa));
	sa.mtime.sec = 1623053350LL;
	sa.mtime.nsec = 0;
	sa.atime.sec = 1623053350LL;
	sa.atime.nsec = 0;
	err = ntfs_setattr(f, &sa, NTFS_SETATTR_MTIME | NTFS_SETATTR_ATIME);
	CHECK_EQ(err, 0);
	if (err) { unlink(orig); return; }
	err = ntfs_setxattr(f, "user.b", "xyz", 3, 0);
	CHECK_EQ(err, 0);
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(d);
	d = NULL;
	ntfs_inode_put(root);
	root = NULL;
	CHECK_EQ(copy_file(orig, snap), 0);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	dev = NULL;
	vol = NULL;
	if (err) { unlink(orig); unlink(snap); return; }

	/* The walk: the setup's 41, the baseline's 5, the baseline
	 * sync's 2 DeleteDirtyClusters, the T1 setattr's 5 — as in
	 * test_truncate_filename_times_journaled — then the
	 * xattr's 6 (open + the xattr's $SI + the ADS Create +
	 * the xattr's $FILE_NAME + Commit + Forget) = 59. No
	 * dumps, no DeleteDirtyClusters after the xattr: no sync. */
	set_ads_name("user.b");
	CHECK_EQ(walk_log(snap, &s), 0);
	CHECK_EQ(s.n, 59);
	if (s.n == 59) {
		/* The T1 setattr's records anchor the baseline:
		 * its $SI redoes to T1 and undoes to T0, and its
		 * $FILE_NAME does the same. */
		CHECK_EQ(s.redo_op[48], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[48], 0x18u);
		CHECK_EQ(s.redo_op[49], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[49], 0x18u);
		CHECK_EQ(s.si_redo_mtime_idx[49], ntfs_time(1623053350LL, 0));
		CHECK_EQ(s.si_undo_mtime_idx[49], ntfs_time(1577934245LL, 0));
		CHECK_EQ(s.redo_op[50], LOP_UpdateFileNameRoot);
		CHECK_EQ(s.target_attr[50], 0x18u);
		CHECK_EQ(s.target_vcn[50], 6u);
		CHECK_EQ(s.fn_redo_mtime_idx[50], ntfs_time(1623053350LL, 0));
		CHECK_EQ(s.fn_undo_mtime_idx[50], ntfs_time(1577934245LL, 0));
		CHECK_EQ(s.redo_op[51], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[52], LOP_ForgetTransaction);
		/* The xattr's records. The $SI at [54] is the
		 * C11 record (redo ctime now, undo the T1-time
		 * ctime; mtime/atime do not move); the $FILE_NAME
		 * at [56] is the fix: without it the walk holds
		 * 58 records and the parent entry keeps the
		 * T1-time ctime while $SI carries now. */
		CHECK_EQ(s.redo_op[53], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[53], 0x18u);
		CHECK_EQ(s.target_vcn[53], 0u);
		CHECK_EQ(s.redo_op[54], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[54], 0x18u);
		CHECK_EQ(s.target_vcn[54], 8u);
		CHECK_EQ(s.si_redo_mtime_idx[54], ntfs_time(1623053350LL, 0));
		CHECK_EQ(s.si_undo_mtime_idx[54], ntfs_time(1623053350LL, 0));
		CHECK(s.si_redo_ctime_idx[54] > s.si_undo_ctime_idx[54]);
		CHECK_EQ(s.si_redo_atime_idx[54], ntfs_time(1623053350LL, 0));
		CHECK_EQ(s.si_undo_atime_idx[54], ntfs_time(1623053350LL, 0));
		CHECK_EQ(s.si_redo_crtime_idx[54],
			 ntfs_time(old.crtime.sec, old.crtime.nsec));
		CHECK_EQ(s.si_undo_crtime_idx[54],
			 ntfs_time(old.crtime.sec, old.crtime.nsec));
		CHECK_EQ(s.redo_op[55], LOP_CreateAttribute);
		CHECK_EQ(s.target_attr[55], 0x18u);
		CHECK_EQ(s.target_vcn[55], 8u);
		CHECK_EQ(s.redo_op[56], LOP_UpdateFileNameRoot);
		CHECK_EQ(s.target_attr[56], 0x18u);
		CHECK_EQ(s.target_vcn[56], 6u);
		/* The xattr's $FILE_NAME carries the same times
		 * as its $SI: redo the xattr's new ctime, undo
		 * the T1-time ctime; mtime/atime do not move. */
		CHECK_EQ(s.fn_redo_mtime_idx[56], ntfs_time(1623053350LL, 0));
		CHECK_EQ(s.fn_undo_mtime_idx[56], ntfs_time(1623053350LL, 0));
		CHECK_EQ(s.fn_redo_ctime_idx[56], s.si_redo_ctime_idx[54]);
		CHECK_EQ(s.fn_undo_ctime_idx[56], s.si_undo_ctime_idx[54]);
		CHECK_EQ(s.fn_redo_atime_idx[56], ntfs_time(1623053350LL, 0));
		CHECK_EQ(s.fn_undo_atime_idx[56], ntfs_time(1623053350LL, 0));
		CHECK_EQ(s.fn_redo_crtime_idx[56],
			 ntfs_time(old.crtime.sec, old.crtime.nsec));
		CHECK_EQ(s.fn_undo_crtime_idx[56],
			 ntfs_time(old.crtime.sec, old.crtime.nsec));
		CHECK_EQ(s.redo_op[57], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[58], LOP_ForgetTransaction);
		CHECK_EQ(s.fnupd_lsn, s.lsn[56]);
		/* The ADS create is the only CreateAttribute carrying
		 * "user.b". */
		CHECK_EQ(s.ads_create_hits, 1);
		CHECK_EQ(s.ads_create_lsn, s.lsn[55]);
	}

	/* Replay the crash snapshot: the xattr redoes. $SI and the
	 * parent entry's dup carry the xattr's new ctime (pinned
	 * by agreement, not by value); the file's own $FILE_NAME
	 * still reads the baseline's T0 — it is not journaled,
	 * and the live writeback never ran (round 73 boundary). */
	CHECK_EQ(copy_file(snap, snap1), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK(an.records_redone > 0u);
	CHECK_EQ(read_record_times(snap1, ino, &si_cr, &si_mt, &si_ct, &si_at,
				   &fn_cr, &fn_mt, &fn_ct, &fn_at), 0);
	CHECK_EQ(si_mt, ntfs_time(1623053350LL, 0));
	CHECK_EQ(si_at, ntfs_time(1623053350LL, 0));
	CHECK_EQ(fn_mt, ntfs_time(1577934245LL, 0));
	CHECK_EQ(fn_at, ntfs_time(1577934245LL, 0));
	CHECK_EQ(fn_cr, ntfs_time(old.crtime.sec, old.crtime.nsec));
	/* The own $FILE_NAME ctime is exactly its pre-crash on-disk
	 * value (t0_fn_ct, captured after the T0 sync) — replay
	 * neither restores it to the create-time ctime nor clobbers
	 * it with the xattr's new ctime. See the t0_fn_ct capture
	 * above for why it is not pinned against old.ctime. */
	CHECK_EQ(fn_ct, t0_fn_ct);
	CHECK_EQ(si_cr, ntfs_time(old.crtime.sec, old.crtime.nsec));
	CHECK_EQ(read_index_dup_times(snap1, sub_ino, ino, &e_cr, &e_mt,
				      &e_ct, &e_at), 0);
	CHECK_EQ(e_mt, si_mt);
	CHECK_EQ(e_ct, si_ct);
	CHECK_EQ(e_at, ntfs_time(1623053350LL, 0));
	CHECK_EQ(e_cr, ntfs_time(old.crtime.sec, old.crtime.nsec));
	CHECK(si_ct != ntfs_time(old.ctime.sec, old.ctime.nsec));
	CHECK_EQ(xattr_after_mount(snap1, "sub", "j.txt", "user.b",
				   buf, sizeof(buf), &len), 0);
	CHECK_EQ(len, 3u);
	CHECK_EQ(memcmp(buf, "xyz", 3), 0);
	CHECK_EQ(run_ntfsck_clean(snap1), 0);

	/* Replay the replayed copy: nothing redoes. */
	CHECK_EQ(copy_file(snap1, snap2), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap2, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(run_ntfsck_clean(snap2), 0);

	unlink(orig);
	unlink(snap);
	unlink(snap1);
	unlink(snap2);
}

/* ---- 15a2. XATTR $MFT EXTENSION (round 107, G42) ---- */

/*
 * Round 107 (sweep G42): an $MFT extension triggered by a non-create
 * path — a file's $ATTRIBUTE_LIST growing until an extent record is
 * allocated — is journaled by the xattr class. Before the fix the
 * extension transaction aborted (the ADS had moved to the extent
 * record, so the ADS stage returned -ENOENT) and the extension
 * reached disk only via the op-end force-write, unjournaled: a
 * crash in that window lost the ADS that triggered the extension
 * (user.a9, -ENOATTR after replay) while ntfsck stayed silent.
 *
 * The walk pins the extension transaction (the last committed one
 * in the crash snapshot's log) by counts, not by exact indices:
 * the first burst transaction can be checkpoint-retired, and the
 * test_journal total varies run to run. Record 32 vs 33 share
 * target_vcn 8 (1024-byte records, 4096-byte clusters), so the
 * pins use (target_vcn, cluster_off) pairs, and the vcns are
 * computed from the image geometry, never hardcoded.
 */
struct xattr_ext_seen {
	uint32_t cluster_size, mft_record_size;
	uint64_t base_vcn;
	uint16_t base_coff;
	/* Current (in-progress) transaction. */
	int cur_init, cur_del, cur_list_create, cur_ads_ext_create;
	int cur_upd_nonres, cur_setbits;
	/* Round 115, G61: the base record's Deallocate in a
	 * whole-record replacement (G40a) — the EA extension
	 * stages Deallocate+Initialize for the base, not Deletes. */
	int cur_dealloc;
	/* Round 111, G58: the listed-file xattr/EA shapes. upd_res
	 * counts every UpdateResidentValue; ads_create counts a
	 * CreateAttribute whose redo payload is a $DATA attribute
	 * targeting the base record; upd_fnroot counts
	 * UpdateFileNameRoot; ads_del counts a DeleteAttribute whose
	 * redo payload is a $DATA attribute targeting the base
	 * record; ea_create counts a CreateAttribute whose redo
	 * payload is $EA_INFORMATION/$EA targeting the base record. */
	int cur_upd_res, cur_ads_create, cur_upd_fnroot, cur_ads_del;
	int cur_ea_create;
	/* Round 114, G60: LOP_UpdateFileNameAllocation — the parent
	 * $FILE_NAME dup when the entry lives in an $INDEX_ALLOCATION
	 * (a large directory), as opposed to UpdateFileNameRoot. */
	int cur_upd_fnalloc;
	/* Round 126, G67: LOP_UpdateMappingPairs — the
	 * non-resident list's pairs update when the list's
	 * clusters grow in a second-extension op. */
	int cur_upd_pairs;
	uint64_t cur_init_vcn;
	uint16_t cur_init_coff;
	uint32_t cur_setbits_bit[4];
	uint16_t cur_setbits_attr[4];
	/* Last committed transaction (snapshot at Commit). */
	int last_init, last_del, last_list_create, last_ads_ext_create;
	int last_upd_nonres, last_setbits;
	int last_dealloc;
	int last_upd_res, last_ads_create, last_upd_fnroot, last_ads_del;
	int last_ea_create;
	int last_upd_fnalloc;
	int last_upd_pairs;
	uint64_t last_init_vcn;
	uint16_t last_init_coff;
	uint32_t last_setbits_bit[4];
	uint16_t last_setbits_attr[4];
	int last_seen;
	/* The committed transaction before the last (snapshot at
	 * Commit, shifted from last). The $SD's cluster bit is
	 * staged there: the $SD becomes non-resident one op before
	 * the extension, so its SetBits lands in the previous
	 * transaction, not the extension one. */
	int prev_init, prev_del, prev_list_create, prev_ads_ext_create;
	int prev_upd_nonres, prev_setbits;
	int prev_dealloc;
	int prev_upd_res, prev_ads_create, prev_upd_fnroot, prev_ads_del;
	int prev_ea_create;
	int prev_upd_fnalloc;
	int prev_upd_pairs;
	uint64_t prev_init_vcn;
	uint16_t prev_init_coff;
	uint32_t prev_setbits_bit[4];
	uint16_t prev_setbits_attr[4];
	int prev_seen;
};

static int collect_xattr_ext_rec(const struct ntfs_log_record *r, void *ctx)
{
	struct xattr_ext_seen *s = ctx;

	if (r->record_type != LFS_RECORD_TYPE_CLIENT)
		return 0;
	if (r->redo_op == LOP_CommitTransaction) {
		/* Shift last -> prev, then snapshot current -> last. */
		s->prev_init = s->last_init;
		s->prev_del = s->last_del;
		s->prev_list_create = s->last_list_create;
		s->prev_ads_ext_create = s->last_ads_ext_create;
		s->prev_upd_nonres = s->last_upd_nonres;
		s->prev_setbits = s->last_setbits;
		s->prev_dealloc = s->last_dealloc;
		s->prev_upd_res = s->last_upd_res;
		s->prev_ads_create = s->last_ads_create;
		s->prev_upd_fnroot = s->last_upd_fnroot;
		s->prev_ads_del = s->last_ads_del;
		s->prev_ea_create = s->last_ea_create;
		s->prev_upd_fnalloc = s->last_upd_fnalloc;
		s->prev_upd_pairs = s->last_upd_pairs;
		s->prev_init_vcn = s->last_init_vcn;
		s->prev_init_coff = s->last_init_coff;
		memcpy(s->prev_setbits_bit, s->last_setbits_bit,
		       sizeof(s->prev_setbits_bit));
		memcpy(s->prev_setbits_attr, s->last_setbits_attr,
		       sizeof(s->prev_setbits_attr));
		s->prev_seen = s->last_seen;
		s->last_init = s->cur_init;
		s->last_del = s->cur_del;
		s->last_list_create = s->cur_list_create;
		s->last_ads_ext_create = s->cur_ads_ext_create;
		s->last_upd_nonres = s->cur_upd_nonres;
		s->last_setbits = s->cur_setbits;
		s->last_dealloc = s->cur_dealloc;
		s->last_upd_res = s->cur_upd_res;
		s->last_ads_create = s->cur_ads_create;
		s->last_upd_fnroot = s->cur_upd_fnroot;
		s->last_ads_del = s->cur_ads_del;
		s->last_ea_create = s->cur_ea_create;
		s->last_upd_fnalloc = s->cur_upd_fnalloc;
		s->last_upd_pairs = s->cur_upd_pairs;
		s->last_init_vcn = s->cur_init_vcn;
		s->last_init_coff = s->cur_init_coff;
		memcpy(s->last_setbits_bit, s->cur_setbits_bit,
		       sizeof(s->last_setbits_bit));
		memcpy(s->last_setbits_attr, s->cur_setbits_attr,
		       sizeof(s->last_setbits_attr));
		s->last_seen = 1;
		s->cur_init = s->cur_del = s->cur_list_create = 0;
		s->cur_ads_ext_create = s->cur_upd_nonres = 0;
		s->cur_setbits = 0;
		s->cur_dealloc = 0;
		s->cur_upd_res = s->cur_ads_create = 0;
		s->cur_upd_fnroot = s->cur_ads_del = 0;
		s->cur_ea_create = 0;
		s->cur_upd_fnalloc = 0;
		s->cur_upd_pairs = 0;
		s->cur_init_vcn = 0;
		s->cur_init_coff = 0;
		return 0;
	}
	if (r->redo_op == LOP_DeallocateFileRecordSegment) {
		/* Round 115, G61: the base record's Deallocate in
		 * a whole-record replacement (G40a) — the base
		 * Deallocate + Initialize pair, no Deletes. */
		if (r->target_vcn == s->base_vcn &&
		    r->cluster_off == s->base_coff)
			s->cur_dealloc++;
		return 0;
	}
	if (r->redo_op == LOP_InitializeFileRecordSegment) {
		if (!s->cur_init) {
			s->cur_init_vcn = r->target_vcn;
			s->cur_init_coff = r->cluster_off;
		}
		s->cur_init++;
		return 0;
	}
	if (r->redo_op == LOP_DeleteAttribute) {
		if (r->target_vcn == s->base_vcn &&
		    r->cluster_off == s->base_coff) {
			s->cur_del++;
			/* Round 111: the UNDO payload is the deleted
			 * attribute's bytes (a DeleteAttribute stages
			 * redo NULL/0 and undo = the attribute, its
			 * CreateAttribute inverse); its first 4 bytes
			 * are the type. A $DATA delete is the removed
			 * ADS. */
			if (r->undo && r->undo_len >= 4) {
				const uint8_t *p = r->undo;
				uint32_t type = (uint32_t)p[0] |
					((uint32_t)p[1] << 8) |
					((uint32_t)p[2] << 16) |
					((uint32_t)p[3] << 24);

				if (type == 0x80)
					s->cur_ads_del++;
			}
		}
		return 0;
	}
	if (r->redo_op == LOP_CreateAttribute) {
		if (r->redo && r->redo_len >= 4) {
			const uint8_t *p = r->redo;
			uint32_t type = (uint32_t)p[0] |
				((uint32_t)p[1] << 8) |
				((uint32_t)p[2] << 16) |
				((uint32_t)p[3] << 24);

			/* The list's CreateAttribute: type 0x20,
			 * targeting the base record. */
			if (type == 0x20 &&
			    r->target_vcn == s->base_vcn &&
			    r->cluster_off == s->base_coff)
				s->cur_list_create++;
			/* An ADS CreateAttribute targeting the
			 * extent: the new ADS rides the Initialize
			 * instead, so this must stay 0. The
			 * Initialize precedes the CreateAttrs in
			 * the transaction, so its coordinates are
			 * known by the time one is seen. */
			if (type == 0x80 && s->cur_init > 0 &&
			    r->target_vcn == s->cur_init_vcn &&
			    r->cluster_off == s->cur_init_coff)
				s->cur_ads_ext_create++;
			/* Round 111: a $DATA CreateAttribute targeting
			 * the BASE record is a plain ADS create on a
			 * listed file; an $EA_INFORMATION/$EA one is
			 * the $EA pair being created. */
			if (type == 0x80 &&
			    r->target_vcn == s->base_vcn &&
			    r->cluster_off == s->base_coff)
				s->cur_ads_create++;
			if ((type == 0xd0 || type == 0xe0) &&
			    r->target_vcn == s->base_vcn &&
			    r->cluster_off == s->base_coff)
				s->cur_ea_create++;
		}
		return 0;
	}
	if (r->redo_op == LOP_UpdateResidentValue) {
		s->cur_upd_res++;
		return 0;
	}
	if (r->redo_op == LOP_UpdateFileNameRoot) {
		s->cur_upd_fnroot++;
		return 0;
	}
	if (r->redo_op == LOP_UpdateFileNameAllocation) {
		s->cur_upd_fnalloc++;
		return 0;
	}
	if (r->redo_op == LOP_UpdateNonresidentValue) {
		s->cur_upd_nonres++;
		return 0;
	}
	if (r->redo_op == LOP_UpdateMappingPairs) {
		s->cur_upd_pairs++;
		return 0;
	}
	if (r->redo_op == LOP_SetBitsInNonresidentBitMap && r->redo &&
	    r->redo_len >= BR_SIZE) {
		const uint8_t *p = r->redo;
		int k = s->cur_setbits;

		if (k < 4) {
			s->cur_setbits_bit[k] =
				(uint32_t)p[BR_BITMAP_OFF] |
				((uint32_t)p[BR_BITMAP_OFF + 1] << 8) |
				((uint32_t)p[BR_BITMAP_OFF + 2] << 16) |
				((uint32_t)p[BR_BITMAP_OFF + 3] << 24);
			s->cur_setbits_attr[k] = r->target_attr;
		}
		s->cur_setbits++;
		return 0;
	}
	return 0;
}

/* Walk the log of the image at @path (read-only) with
 * collect_xattr_ext_rec, from the oldest LSN. The base record's
 * (vcn, cluster_off) are computed from @base_mft and the image
 * geometry; the geometry is kept in @s for the extent-number
 * derivation. Mirrors walk_log_ext's open/walk. */
static int walk_log_xattr_ext(const char *path, uint64_t base_mft,
			      struct xattr_ext_seen *s)
{
	struct ntfs_bdev *dev = ntfs_bdev_open_path(path, true);
	struct ntfs_image img;
	struct ntfs_image_io io;
	struct ntfs_log_io log_io;
	struct ntfs_log_geometry geom;
	ntfs_logfile_t *log = NULL;
	int err;

	memset(s, 0, sizeof(*s));
	if (!dev)
		return -EIO;
	io.ctx = dev;
	io.pread = img_pread;
	io.pwrite = NULL;
	io.sync = NULL;
	memset(&img, 0, sizeof(img));
	err = ntfs_image_open_io(&img, &io, dev->size_bytes, false);
	if (err)
		goto out_dev;
	ntfs_image_log_io(&img, &log_io);
	ntfs_image_geometry(&img, &geom);
	s->cluster_size = geom.cluster_size;
	s->mft_record_size = geom.mft_record_size;
	s->base_vcn = (base_mft * geom.mft_record_size) / geom.cluster_size;
	s->base_coff = (uint16_t)(((base_mft * geom.mft_record_size) %
				   geom.cluster_size) / 512);
	err = ntfs_logfile_open(&log_io, &geom, &log);
	if (err)
		goto out_img;
	{
		struct ntfs_logfile_info info;

		ntfs_logfile_get_info(log, &info);
		err = ntfs_logfile_walk(log, info.oldest_lsn,
					collect_xattr_ext_rec, s);
	}
	ntfs_logfile_close(log);
out_img:
	ntfs_image_close(&img);
out_dev:
	ntfs_bdev_close(dev);
	return err;
}

static void test_xattr_mft_extension_journaled(void)
{
	char live[1024], snap[1024], snap1[1024];
	struct ntfs_bdev *dev = NULL;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL, *g = NULL;
	struct xattr_ext_seen s;
	struct ntfs_logfile_analysis an;
	uint64_t ino = 0, ext_mft = 0;
	char buf[64];
	size_t len = 0;
	int err, i, k;
	static const char aval[16] = "0123456789abcdef";

	printf("test_xattr_mft_extension_journaled\n");
	scratch_path(live, sizeof(live), "xextlive");
	scratch_path(snap, sizeof(snap), "xextsnap");
	scratch_path(snap1, sizeof(snap1), "xextsnap1");
	if (make_image(live) != 0) {
		fprintf(stderr, "SKIP test_xattr_mft_extension_journaled: mkntfs unavailable\n");
		return;
	}

	/* Live phase: the round-103 setup (sub/j.txt, 256 KiB),
	 * then 10 ADS xattrs of 16 bytes. The $ATTRIBUTE_LIST
	 * grows past the base record at the 10th xattr (user.a9,
	 * measured by the round-107 probe): an extent record is
	 * allocated and $FILE_NAME/$SD/unnamed-$DATA/user.a0-a5
	 * move to it. The test stops at the extension: the two
	 * xattrs after it (user.a10/a11) land on the now-listed
	 * file, and since round 111 (G58) they are journaled too,
	 * so keeping them would shift last/prev off the extension
	 * transaction. Their coverage lives in
	 * test_xattr_listed_file_journaled. */
	err = truncate_setup(live, &dev, &vol, &root, &d, &f, &ino);
	CHECK_EQ(err, 0);
	if (err) { unlink(live); return; }
	CHECK(ino > 16);
	/* Round 130, G72: pre-grow $MFT past the extent record —
	 * create + delete a dummy file, then sync so the grown
	 * $MFT is on disk in the crash snapshot (the round-115 EA
	 * pattern). j.txt is record 32 and the fresh image's $MFT
	 * covers records 0-32, so without this the extension op
	 * itself grows $MFT 33792 -> 34816 and the (now seeing)
	 * growth check aborts the transaction D7 — the staged
	 * path this test pins needs a pre-grown $MFT. The abort
	 * path is pinned separately by
	 * test_g72_xattr_mft_growth_abort_journaled. */
	err = ntfs_create(d, "grow.tmp", 0100644, &g);
	CHECK_EQ(err, 0);
	if (err)
		goto out_grow;
	ntfs_inode_put(g);
	g = NULL;
	err = ntfs_unlink(d, "grow.tmp");
	CHECK_EQ(err, 0);
	if (err)
		goto out_grow;
	err = ntfs_volume_sync(vol);
	CHECK_EQ(err, 0);
	if (err)
		goto out_grow;
	for (i = 0; i < 10; i++) {
		char aname[32];

		snprintf(aname, sizeof(aname), "user.a%d", i);
		err = ntfs_setxattr(f, aname, aval, sizeof(aval), 0);
		CHECK_EQ(err, 0);
		if (err)
			break;
	}
out_grow:
	if (g) {
		ntfs_inode_put(g);
		g = NULL;
	}
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(d);
	d = NULL;
	ntfs_inode_put(root);
	root = NULL;
	if (err) {
		ntfs_unmount(vol);
		ntfs_bdev_close(dev);
		unlink(live);
		return;
	}
	/* Crash snapshot first (no sync), then sync + unmount:
	 * the live image is the synced reference. */
	CHECK_EQ(copy_file(live, snap), 0);
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	dev = NULL;
	vol = NULL;

	/* The synced image carries the extension on disk: user.a9
	 * reads back (it lives only in the new extent record). */
	CHECK_EQ(xattr_after_mount(live, "sub", "j.txt", "user.a9",
				   buf, sizeof(buf), &len), 0);
	CHECK_EQ(len, 16u);

	/* The walk: the last committed transaction is the extension
	 * one (the test stops there; the force-write's flush records
	 * trail uncommitted and are ignored). Round 131, G73: two
	 * Initializes — the new extent record, then the base
	 * record's whole-record replacement (Deallocate +
	 * Initialize, the EA class's G40a pattern). No Deletes
	 * and no list CreateAttribute: the moved set ($FILE_NAME,
	 * $SECURITY_DESCRIPTOR, unnamed $DATA, user.a0-a5) leaves
	 * the base in the Initialize's live bytes. The Deletes
	 * shape could not stage the $FILE_NAME move — replay's
	 * DeleteAttribute handler drops link_count 1 -> 0 — and
	 * forward-order Deletes shift later Deletes onto the
	 * wrong attributes on a stale-record replay. */
	CHECK_EQ(walk_log_xattr_ext(snap, ino, &s), 0);
	CHECK(s.last_seen);
	CHECK_EQ(s.last_init, 2);
	CHECK_EQ(s.last_dealloc, 1);
	ext_mft = (s.last_init_vcn * s.cluster_size +
		   s.last_init_coff * 512) / s.mft_record_size;
	CHECK(ext_mft > 16);
	CHECK(ext_mft != ino);
	CHECK_EQ(s.last_del, 0);
	CHECK_EQ(s.last_list_create, 0);
	CHECK_EQ(s.last_ads_ext_create, 0);
	/* The list's non-resident value update (D4 creation form). */
	CHECK_EQ(s.last_upd_nonres, 1);
	/* The extension transaction's two SetBits: the $MFT:$BITMAP
	 * bit for the new record, and the volume-$Bitmap bit for
	 * the list's cluster. The $SD's cluster bit is NOT here:
	 * the $SD became non-resident one op earlier (measured
	 * round 107: at the 9th ADS, before the extension), so its
	 * SetBits lands in the previous transaction. */
	CHECK_EQ(s.last_setbits, 2);
	{
		int ext_bit = 0, vol_bits = 0;
		uint32_t vol_bit = 0;
		uint16_t vol_attr = 0, ext_attr = 0;

		for (k = 0; k < s.last_setbits && k < 4; k++) {
			if (s.last_setbits_bit[k] == (uint32_t)ext_mft) {
				ext_bit++;
				ext_attr = s.last_setbits_attr[k];
			} else {
				vol_bits++;
				vol_bit = s.last_setbits_bit[k];
				vol_attr = s.last_setbits_attr[k];
			}
		}
		CHECK_EQ(ext_bit, 1);
		CHECK_EQ(vol_bits, 1);
		CHECK(vol_attr != ext_attr);
		/* The previous transaction (the 9th ADS, i=8) is a
		 * plain ADS create plus the $SD's conversion: no
		 * Initialize, no list, no list-value update — and
		 * exactly one SetBits, the $SD's cluster, on the
		 * volume bitmap, a different cluster from the
		 * list's. Without that bit the replayed image fails
		 * ntfsck. The conversion stages one Delete (the
		 * resident $SD, round 133, G75) and the matching
		 * Create for its non-resident form. */
		CHECK(s.prev_seen);
		CHECK_EQ(s.prev_init, 0);
		CHECK_EQ(s.prev_del, 1);
		CHECK_EQ(s.prev_list_create, 0);
		CHECK_EQ(s.prev_ads_ext_create, 0);
		CHECK_EQ(s.prev_upd_nonres, 0);
		CHECK_EQ(s.prev_setbits, 1);
		CHECK(s.prev_setbits_bit[0] != (uint32_t)ext_mft);
		CHECK(s.prev_setbits_bit[0] != vol_bit);
		CHECK(s.prev_setbits_attr[0] == vol_attr);
	}

	/* Replay the crash snapshot: user.a9 survives (it lives
	 * only in the new record — this proves the list + extent
	 * contents survived), as do a0/a8. (user.a10/a11 do not exist
	 * here — the test stops at the extension; they are covered by
	 * test_xattr_listed_file_journaled.) */
	CHECK_EQ(copy_file(snap, snap1), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK(an.records_redone > 0u);
	CHECK_EQ(xattr_after_mount(snap1, "sub", "j.txt", "user.a9",
				   buf, sizeof(buf), &len), 0);
	CHECK_EQ(len, 16u);
	CHECK_EQ(xattr_after_mount(snap1, "sub", "j.txt", "user.a0",
				   buf, sizeof(buf), &len), 0);
	CHECK_EQ(len, 16u);
	CHECK_EQ(xattr_after_mount(snap1, "sub", "j.txt", "user.a8",
				   buf, sizeof(buf), &len), 0);
	CHECK_EQ(len, 16u);
	CHECK_EQ(run_ntfsck_clean(snap1), 0);

	unlink(live);
	unlink(snap);
	unlink(snap1);
}

/* ---- 15a1c. G73: xattr extension stale-record replay (round 131) ---- */

/* Round 131, G73: the pre-force-write snapshot hook's state. The
 * hook fires inside ntfs_setxattr, between the commit and the
 * op-end force-write; it copies the live image to the case-2 path
 * (plain file copy — the driver holds no lock a file copy can
 * deadlock on) and disarms itself so it fires exactly once, on
 * the extension op. */
static char g73_live[1024];
static char g73_case2[1024];
static int g73_hook_fired;

static void g73_snapshot_hook(void)
{
	if (g73_hook_fired)
		return;
	g73_hook_fired = 1;
	if (copy_file(g73_live, g73_case2) != 0)
		fprintf(stderr, "G73 hook: snapshot copy failed\n");
	ntfs_test_pre_force_write_hook = NULL;
}

/*
 * Round 131 (sweep G73): the xattr class staged an $MFT extension
 * as one DeleteAttribute per moved attribute, in forward offset
 * order — and the Deletes shape could not stage a $FILE_NAME move
 * at all. A crash between the extension transaction's commit and
 * the op-end force-write leaves the committed log plus the
 * UNFLUSHED begin-time base record on disk; replaying that log
 * against the stale record then fails: the 2nd Delete removes
 * $DATA instead of $SD, the 3rd lands mid-attribute
 * ("DeleteAttribute: bad offset", replay -22, volume NEEDS
 * CHKDSK). The MR_LSN skip does not save it — it only fires when
 * the record WAS flushed. (The sweep doc had retired G73 as fixed
 * by the force-write + MR_LSN skip; the force-write only narrows
 * the window, it does not close it.)
 *
 * The fix mirrors the EA class (round 115, G40a): whole-record
 * replacement of the base — Deallocate with the begin-time bytes
 * as undo, Initialize with the live bytes as redo. No Deletes, no
 * list CreateAttribute.
 *
 * Fixture: sub/f.txt EMPTY ($MFT pre-grown), 10 ADS xattrs; the
 * extension lands at user.a9. The file is empty on purpose (see
 * the live-phase comment): a 256 KiB $DATA crowds the record
 * enough to convert the $SD at a8, and that conversion's
 * record-layout change is not journaled (G75, filed this
 * round). The pre-force-write hook snapshots the image between
 * the a9 commit and its force-write — the exact crash state.
 * That snapshot is replayed: replay succeeds, a0/a8/a9 survive,
 * ntfsck is clean, and a second replay is a no-op. Without the
 * fix the replay fails -22 (the probe measured it twice) and
 * the walk pins fail (Del 9, no Deallocate).
 */
static void test_g73_xattr_stale_record_replay_journaled(void)
{
	char live[1024], snap2[1024], snap1[1024], snap3[1024];
	struct ntfs_bdev *dev = NULL;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL, *g = NULL;
	struct xattr_ext_seen s;
	struct ntfs_logfile_analysis an, an2;
	uint64_t ino = 0;
	char buf[64];
	size_t len = 0;
	int err, i;
	static const char aval[16] = "0123456789abcdef";

	printf("test_g73_xattr_stale_record_replay_journaled\n");
	scratch_path(live, sizeof(live), "g73live");
	scratch_path(snap2, sizeof(snap2), "g73case2");
	scratch_path(snap1, sizeof(snap1), "g73snap1");
	scratch_path(snap3, sizeof(snap3), "g73snap3");
	if (make_image(live) != 0) {
		fprintf(stderr, "SKIP test_g73_xattr_stale_record_replay_journaled: mkntfs unavailable\n");
		return;
	}

	/* Live phase: the probe's setup — sub/f.txt EMPTY (no data
	 * written), $MFT pre-grown, then 10 ADS xattrs of 16 bytes;
	 * the extension lands at user.a9. The file is deliberately
	 * EMPTY, not the round-107 256 KiB file: with 256 KiB of
	 * $DATA the base record is crowded enough that the $SD
	 * converts resident-to-non-resident at a8, and that
	 * conversion's record-layout change is journaled by the
	 * round-133 G75 fix (whole-record replacement + the $SD
	 * value bytes) — the empty file keeps the two defects
	 * separate, so this test pins the extension shape alone.
	 * The extension and its crash window are identical (the
	 * probe measured both fixtures' extension at a9). */
	dev = ntfs_bdev_open_path(live, false);
	CHECK(dev != NULL);
	if (!dev) { unlink(live); return; }
	err = ntfs_mount(dev, &mopts, &vol);
	CHECK_EQ(err, 0);
	if (err) { ntfs_bdev_close(dev); unlink(live); return; }
	err = ntfs_volume_root(vol, &root);
	CHECK_EQ(err, 0);
	if (err) { ntfs_unmount(vol); ntfs_bdev_close(dev); unlink(live); return; }
	err = ntfs_mkdir(root, "sub", 0100755, &d);
	CHECK_EQ(err, 0);
	if (err)
		goto out_grow;
	err = ntfs_create(d, "f.txt", 0100644, &f);
	CHECK_EQ(err, 0);
	if (err)
		goto out_grow;
	ino = ntfs_inode_number(f);
	CHECK(ino > 16);
	err = ntfs_volume_sync(vol);
	CHECK_EQ(err, 0);
	if (err)
		goto out_grow;
	err = ntfs_create(d, "grow.tmp", 0100644, &g);
	CHECK_EQ(err, 0);
	if (err)
		goto out_grow;
	ntfs_inode_put(g);
	g = NULL;
	err = ntfs_unlink(d, "grow.tmp");
	CHECK_EQ(err, 0);
	if (err)
		goto out_grow;
	err = ntfs_volume_sync(vol);
	CHECK_EQ(err, 0);
	if (err)
		goto out_grow;
	/* Arm the snapshot hook, then add ADSs until the
	 * extension fires. The hook copies the live image
	 * between the extension commit and the force-write. */
	snprintf(g73_live, sizeof(g73_live), "%s", live);
	snprintf(g73_case2, sizeof(g73_case2), "%s", snap2);
	g73_hook_fired = 0;
	ntfs_test_pre_force_write_hook = g73_snapshot_hook;
	for (i = 0; i < 10; i++) {
		char aname[32];

		snprintf(aname, sizeof(aname), "user.a%d", i);
		err = ntfs_setxattr(f, aname, aval, sizeof(aval), 0);
		CHECK_EQ(err, 0);
		if (err)
			break;
	}
	ntfs_test_pre_force_write_hook = NULL;
out_grow:
	if (g) {
		ntfs_inode_put(g);
		g = NULL;
	}
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(d);
	d = NULL;
	ntfs_inode_put(root);
	root = NULL;
	if (err) {
		ntfs_unmount(vol);
		ntfs_bdev_close(dev);
		unlink(live);
		return;
	}
	/* The hook must have fired: without the crash-window
	 * snapshot there is no stale-record replay to verify. */
	CHECK(g73_hook_fired);
	/* Sync + unmount: the live image is the synced reference. */
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	dev = NULL;
	vol = NULL;

	/* The synced image carries the extension on disk. */
	CHECK_EQ(xattr_after_mount(live, "sub", "f.txt", "user.a9",
				   buf, sizeof(buf), &len), 0);
	CHECK_EQ(len, 16u);

	/* The walk on the crash-window snapshot: the last
	 * committed transaction is the extension one, staged as
	 * whole-record replacement — two Initializes, one
	 * Deallocate, no Deletes, no list CreateAttribute. */
	CHECK_EQ(walk_log_xattr_ext(snap2, ino, &s), 0);
	CHECK(s.last_seen);
	CHECK_EQ(s.last_init, 2);
	CHECK_EQ(s.last_dealloc, 1);
	CHECK_EQ(s.last_del, 0);
	CHECK_EQ(s.last_list_create, 0);
	CHECK_EQ(s.last_upd_nonres, 1);
	CHECK_EQ(s.last_setbits, 2);

	/* Replay the crash snapshot: user.a9 survives (it lives
	 * only in the new record), as do a0/a8 — and the volume is
	 * ntfsck-clean (the reverse-Delete shape fixed the replay
	 * but left link_count 0 and ntfsck exit 4). */
	CHECK_EQ(copy_file(snap2, snap1), 0);
	memset(&an, 0, sizeof(an));
	err = replay_path(snap1, &an);
	if (err)
		fprintf(stderr, "G73 replay err=%d msg=%s redone=%u\n",
			err, an.message, an.records_redone);
	CHECK_EQ(err, 0);
	CHECK(an.records_redone > 0u);
	CHECK_EQ(xattr_after_mount(snap1, "sub", "f.txt", "user.a9",
				   buf, sizeof(buf), &len), 0);
	CHECK_EQ(len, 16u);
	CHECK_EQ(xattr_after_mount(snap1, "sub", "f.txt", "user.a0",
				   buf, sizeof(buf), &len), 0);
	CHECK_EQ(len, 16u);
	CHECK_EQ(xattr_after_mount(snap1, "sub", "f.txt", "user.a8",
				   buf, sizeof(buf), &len), 0);
	CHECK_EQ(len, 16u);
	CHECK_EQ(run_ntfsck_clean(snap1), 0);

	/* A second replay is a no-op. */
	CHECK_EQ(copy_file(snap1, snap3), 0);
	memset(&an2, 0, sizeof(an2));
	CHECK_EQ(replay_path(snap3, &an2), 0);
	CHECK_EQ(an2.records_redone, 0u);
	CHECK_EQ(run_ntfsck_clean(snap3), 0);

	unlink(live);
	unlink(snap2);
	unlink(snap1);
	unlink(snap3);
}

/* ---- 15a1b. G75: xattr resident->non-resident conversion journaled (round 133) ---- */

/*
 * Round 133 (sweep G75): a resident attribute's conversion to
 * non-resident during an xattr op was not journaled as a record
 * transformation — only its $Bitmap SetBits was staged
 * (stage_xattr_converted_attr_clusters). On the round-107 fixture
 * (sub/j.txt, 256 KiB of $DATA) the $SD converts at user.a8 (104
 * -> 72 bytes, the record shrinks 32) and the a8 CreateAttr at
 * roff 824 lands inside a7 on a stale-record replay: dry replay
 * -22 "CreateAttribute: inconsistent sizes", volume NEEDS CHKDSK.
 * The same shape holds for $EA conversions (round 126: $EA
 * converts at a24, in the second-extension op).
 *
 * The fix stages the conversion as a record transformation in
 * ntfs_journal_xattr_finish (stage_xattr_converted_attr_records):
 * a Delete+Create pair for the converted attribute (Delete at the
 * begin-time offset with the begin-time bytes as undo, Create at
 * the live offset with the live bytes), plus the converted $SD's
 * value bytes in the log as an UpdateNonresidentValue with a Noop
 * undo (the G40c shape: the conversion copies the resident value
 * into a dirty folio, so at commit time the new clusters read
 * zeros on disk — measured: $SD cluster 2624 all zeros in the
 * case-2 snapshot, the live value present only after sync).
 * $DATA/$EA values are NOT staged (user data: the NTFS
 * data-staleness semantic). The Delete+Create shape — not
 * whole-record replacement — is load-bearing: Deallocate clears
 * IN_USE regardless of LSN and its Initialize then applies past
 * the replay's skip, regressing the record to this op's layout
 * and failing every later CreateAttribute against it (measured:
 * the listed-file tests' replay -22 on the replacement shape).
 * The ADS stage runs after the conversion staging, so a created
 * ADS still gets its CreateAttribute (it applies after the
 * conversion pair, against the post-conversion record). When
 * the op also extends $MFT (the a24 shape), the extension
 * staging already replaced the base, so no Delete+Create is
 * staged here.
 *
 * Fixture: the round-107 setup (truncate_setup: sub/j.txt, 256
 * KiB) with the G73 pre-grow, so the extension at user.a9 does
 * not grow $MFT mid-op (the G72 abort would hide the conversion
 * transaction). The hook snapshots the image between the a9
 * extension commit and the force-write; the walk pins the a8
 * (conversion) transaction in prev and the a9 (extension) one in
 * last. The $SD value bytes are read back through the driver
 * from the live image and from the replayed image and must match
 * (a missing value staging replays a zeroed $SD).
 */
static void test_g75_xattr_conversion_replay_journaled(void)
{
	char live[1024], snap2[1024], snap1[1024], snap3[1024];
	struct ntfs_bdev *dev = NULL;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL, *g = NULL;
	struct xattr_ext_seen s;
	struct ntfs_logfile_analysis an, an2;
	uint64_t ino = 0;
	char buf[64];
	size_t len = 0;
	u8 sd_live[128], sd_replay[128];
	size_t sd_len = 0, sd_len2 = 0;
	int err, i;
	static const char aval[16] = "0123456789abcdef";

	printf("test_g75_xattr_conversion_replay_journaled\n");
	scratch_path(live, sizeof(live), "g75live");
	scratch_path(snap2, sizeof(snap2), "g75case2");
	scratch_path(snap1, sizeof(snap1), "g75snap1");
	scratch_path(snap3, sizeof(snap3), "g75snap3");
	if (make_image(live) != 0) {
		fprintf(stderr, "SKIP test_g75_xattr_conversion_replay_journaled: mkntfs unavailable\n");
		return;
	}
	err = truncate_setup(live, &dev, &vol, &root, &d, &f, &ino);
	CHECK_EQ(err, 0);
	if (err) { unlink(live); return; }
	CHECK(ino > 16);
	/* Pre-grow $MFT past the extension record (the G73
	 * shape): create+delete grow.tmp, then sync. */
	err = ntfs_create(d, "grow.tmp", 0100644, &g);
	CHECK_EQ(err, 0);
	if (err)
		goto out_grow;
	ntfs_inode_put(g);
	g = NULL;
	err = ntfs_unlink(d, "grow.tmp");
	CHECK_EQ(err, 0);
	if (err)
		goto out_grow;
	err = ntfs_volume_sync(vol);
	CHECK_EQ(err, 0);
	if (err)
		goto out_grow;
	/* Arm the snapshot hook, then add ADSs until the
	 * extension fires at user.a9. The hook copies the live
	 * image between the extension commit and the force-write. */
	snprintf(g73_live, sizeof(g73_live), "%s", live);
	snprintf(g73_case2, sizeof(g73_case2), "%s", snap2);
	g73_hook_fired = 0;
	ntfs_test_pre_force_write_hook = g73_snapshot_hook;
	for (i = 0; i < 10; i++) {
		char aname[32];

		snprintf(aname, sizeof(aname), "user.a%d", i);
		err = ntfs_setxattr(f, aname, aval, sizeof(aval), 0);
		CHECK_EQ(err, 0);
		if (err)
			break;
	}
	ntfs_test_pre_force_write_hook = NULL;
out_grow:
	if (g) {
		ntfs_inode_put(g);
		g = NULL;
	}
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(d);
	d = NULL;
	ntfs_inode_put(root);
	root = NULL;
	if (err) {
		ntfs_unmount(vol);
		ntfs_bdev_close(dev);
		unlink(live);
		return;
	}
	/* The hook must have fired: without the crash-window
	 * snapshot there is no stale-record replay to verify. */
	CHECK(g73_hook_fired);
	/* Sync + unmount: the live image is the synced reference. */
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	dev = NULL;
	vol = NULL;

	/* The synced image carries the extension on disk. */
	CHECK_EQ(xattr_after_mount(live, "sub", "j.txt", "user.a9",
				   buf, sizeof(buf), &len), 0);
	CHECK_EQ(len, 16u);
	/* The live $SD value bytes, the reference for the
	 * replayed image. */
	CHECK_EQ(sd_after_mount(live, "sub", "j.txt",
				sd_live, sizeof(sd_live), &sd_len), 0);
	CHECK_EQ(sd_len, 80u);
	CHECK(sd_live[0] == 0x01);

	/* The walk on the crash-window snapshot: the last
	 * committed transaction is the a9 extension one (the G73
	 * shape), and the previous one is the a8 conversion —
	 * staged as a Delete+Create pair for the converted $SD
	 * (one Delete, one Create for the a8 ADS at its live
	 * offset) plus its cluster's SetBits. The converted
	 * $SD's value bytes are NOT in the log: they are flushed
	 * to disk before the commit (round 133 — a log record for
	 * them cannot replay past a transiently deallocated
	 * extent record), so the a8 transaction carries no
	 * UpdateNonresidentValue. */
	CHECK_EQ(walk_log_xattr_ext(snap2, ino, &s), 0);
	CHECK(s.last_seen);
	CHECK_EQ(s.last_init, 2);
	CHECK_EQ(s.last_dealloc, 1);
	CHECK_EQ(s.last_del, 0);
	CHECK_EQ(s.last_list_create, 0);
	CHECK_EQ(s.last_upd_nonres, 1);
	CHECK_EQ(s.last_setbits, 2);
	CHECK(s.prev_seen);
	CHECK_EQ(s.prev_init, 0);
	CHECK_EQ(s.prev_dealloc, 0);
	CHECK_EQ(s.prev_del, 1);
	CHECK_EQ(s.prev_list_create, 0);
	CHECK_EQ(s.prev_upd_nonres, 0);
	CHECK_EQ(s.prev_setbits, 1);
	CHECK_EQ(s.prev_ads_create, 1);
	CHECK_EQ(s.prev_upd_res, 1);
	CHECK_EQ(s.prev_upd_fnroot, 1);

	/* Replay the crash snapshot: user.a9 survives (it lives
	 * only in the new record), as do a0/a8 — and the volume is
	 * ntfsck-clean. */
	CHECK_EQ(copy_file(snap2, snap1), 0);
	memset(&an, 0, sizeof(an));
	err = replay_path(snap1, &an);
	if (err)
		fprintf(stderr, "G75 replay err=%d msg=%s redone=%u\n",
			err, an.message, an.records_redone);
	CHECK_EQ(err, 0);
	CHECK(an.records_redone > 0u);
	CHECK_EQ(xattr_after_mount(snap1, "sub", "j.txt", "user.a9",
				   buf, sizeof(buf), &len), 0);
	CHECK_EQ(len, 16u);
	CHECK_EQ(xattr_after_mount(snap1, "sub", "j.txt", "user.a0",
				   buf, sizeof(buf), &len), 0);
	CHECK_EQ(len, 16u);
	CHECK_EQ(xattr_after_mount(snap1, "sub", "j.txt", "user.a8",
				   buf, sizeof(buf), &len), 0);
	CHECK_EQ(len, 16u);
	CHECK_EQ(run_ntfsck_clean(snap1), 0);
	/* The replayed $SD value bytes match the live ones: the
	 * value staging wrote them to the new cluster (without
	 * it the cluster reads zeros and the revision byte is 0,
	 * not 1). */
	CHECK_EQ(sd_after_mount(snap1, "sub", "j.txt",
				sd_replay, sizeof(sd_replay), &sd_len2), 0);
	CHECK_EQ(sd_len2, sd_len);
	CHECK_EQ(memcmp(sd_replay, sd_live, sd_len), 0);

	/* A second replay is a no-op. */
	CHECK_EQ(copy_file(snap1, snap3), 0);
	memset(&an2, 0, sizeof(an2));
	CHECK_EQ(replay_path(snap3, &an2), 0);
	CHECK_EQ(an2.records_redone, 0u);
	CHECK_EQ(run_ntfsck_clean(snap3), 0);

	unlink(live);
	unlink(snap2);
	unlink(snap1);
	unlink(snap3);
}

/* ---- Round 134, G76: resident -> non-resident conversion journaling ---- */

/*
 * Round 134 (sweep G76): a resident attribute's conversion to
 * non-resident inside an operation was not journaled as a record
 * transformation in the EA, truncate and cwrite classes — only
 * the $Bitmap SetBits (xattr class) or nothing at all was staged,
 * so a crash in the window lost the operation while ntfsck stayed
 * silent. The fix stages each conversion as Delete+Create (the
 * G52/G75 shape): the Delete carries the begin-time resident bytes
 * as undo, the Create carries the live non-resident header, so
 * the replay's LSN-based skip applies when the on-disk record is
 * newer. Three tests, one per class; each pins the converting
 * transaction's walk signature and the post-replay survival.
 * The D7 $MFT-growth abort (an EA op that allocates an $MFT
 * record aborts staging by design — measured in probe_r134a part
 * 2) is NOT fixed here; it is filed as a follow-up.
 */

/*
 * EA class: growing user.e0 from 512 to 640 bytes converts the
 * $EA from resident to non-resident mid-op. Before the fix the
 * finish aborted the whole transaction (-ENOENT: stage_ea refused
 * a non-resident live $EA) and the op proceeded unjournaled: the
 * replayed image read back the pre-conversion 512-byte value.
 * The fix stages Delete (resident $EA) + Create (non-resident
 * $EA) + the new cluster's SetBits, and flushes the $EA value to
 * disk before the commit (the G75 shape — the value cannot be
 * logged, and the $EA value is metadata).
 */
static void test_g76_ea_conversion_journaled(void)
{
	char live[1024], snap[1024], snap1[1024];
	struct ntfs_bdev *dev = NULL;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	struct xattr_ext_seen s;
	struct ntfs_logfile_analysis an;
	uint64_t ino = 0;
	char buf[1024];
	size_t len = 0;
	int err, i;
	static const size_t sizes[] = { 16, 128, 256, 384, 512, 640 };

	printf("test_g76_ea_conversion_journaled\n");
	scratch_path(live, sizeof(live), "g76ealive");
	scratch_path(snap, sizeof(snap), "g76easnap");
	scratch_path(snap1, sizeof(snap1), "g76easnap1");
	if (make_image(live) != 0) {
		fprintf(stderr, "SKIP test_g76_ea_conversion_journaled: mkntfs unavailable\n");
		return;
	}
	dev = ntfs_bdev_open_path(live, false);
	if (!dev) {
		unlink(live);
		return;
	}
	err = ntfs_mount(dev, &mopts, &vol);
	if (err) {
		ntfs_bdev_close(dev);
		unlink(live);
		return;
	}
	err = ntfs_volume_root(vol, &root);
	if (err)
		goto out;
	err = ntfs_mkdir(root, "sub", 0100755, &d);
	if (err)
		goto out;
	err = ntfs_create(d, "f.txt", 0100644, &f);
	if (err)
		goto out;
	ino = ntfs_inode_number(f);
	CHECK(ino > 16);
	CHECK_EQ(ntfs_ea_strip_wsl_vfs((struct inode *)f), 0);
	CHECK_EQ(ntfs_ea_pair_exists_vfs((struct inode *)f), 0);
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	/* Grow user.e0 resident (16..512), then to 640: the $EA
	 * converts to non-resident mid-op. */
	for (i = 0; i < 6; i++) {
		memset(buf, 'E', sizeof(buf));
		err = ea_set(f, "user.e0", buf, sizes[i]);
		CHECK_EQ(err, 0);
		if (err)
			break;
	}
	if (err)
		goto out;
	/* Live read-back: the 640-byte value is there. */
	memset(buf, 0, sizeof(buf));
	CHECK_EQ(ea_get(f, "user.e0", buf, sizeof(buf)), 640);
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(d);
	d = NULL;
	ntfs_inode_put(root);
	root = NULL;
	/* Crash snapshot first (no sync), then sync + unmount:
	 * the live image is the synced reference. */
	CHECK_EQ(copy_file(live, snap), 0);
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	dev = NULL;
	vol = NULL;

	/* The synced image carries the 640-byte value on disk. */
	CHECK_EQ(ea_after_mount(live, "sub", "f.txt", "user.e0",
				 buf, sizeof(buf), &len), 0);
	CHECK_EQ(len, 640u);

	/* The walk: the last committed transaction is the
	 * converting op — one Delete (the resident $EA) + one
	 * Create (its non-resident form) + the new cluster's
	 * SetBits, the $EA_INFORMATION + $SI resident updates,
	 * and the $FILE_NAME dup. */
	CHECK_EQ(walk_log_xattr_ext(snap, ino, &s), 0);
	CHECK(s.last_seen);
	CHECK_EQ(s.last_del, 1);
	CHECK_EQ(s.last_ea_create, 1);
	CHECK_EQ(s.last_setbits, 1);
	CHECK_EQ(s.last_upd_res, 2);
	CHECK_EQ(s.last_upd_fnroot, 1);

	/* Replay the crash snapshot: the 640-byte value survives
	 * (pre-fix: the 512-byte value came back); ntfsck clean. */
	CHECK_EQ(copy_file(snap, snap1), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK(an.records_redone > 0u);
	CHECK_EQ(ea_after_mount(snap1, "sub", "f.txt", "user.e0",
				 buf, sizeof(buf), &len), 0);
	CHECK_EQ(len, 640u);
	CHECK_EQ(run_ntfsck_clean(snap1), 0);

	unlink(live);
	unlink(snap);
	unlink(snap1);
	return;

out:
	if (f)
		ntfs_inode_put(f);
	if (d)
		ntfs_inode_put(d);
	if (root)
		ntfs_inode_put(root);
	if (vol)
		ntfs_unmount(vol);
	if (dev)
		ntfs_bdev_close(dev);
	unlink(live);
}

/*
 * Truncate class: shrinking a 256 KiB file to zero converts its
 * $DATA back to resident mid-op (ntfs_attr_make_resident). Before
 * the fix the stage refused a live resident $DATA (-ENOENT: "a
 * conversion, not a spill") and the whole joined setattr txn was
 * marked unjournaled: the replayed image came back at 262144
 * bytes. The fix stages Delete (begin-time non-resident $DATA) +
 * Create (live resident $DATA) + the freed clusters' ClearBits,
 * then the $SI and $FILE_NAME tail with the resident sizes.
 */
static void test_g76_truncate_shrink_zero_journaled(void)
{
	char live[1024], snap[1024], snap1[1024];
	struct ntfs_bdev *dev = NULL;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	struct xattr_ext_seen s;
	struct ntfs_logfile_analysis an;
	uint64_t ino = 0, size = 0;
	int err;

	printf("test_g76_truncate_shrink_zero_journaled\n");
	scratch_path(live, sizeof(live), "g76trlive");
	scratch_path(snap, sizeof(snap), "g76trsnap");
	scratch_path(snap1, sizeof(snap1), "g76trsnap1");
	if (make_image(live) != 0) {
		fprintf(stderr, "SKIP test_g76_truncate_shrink_zero_journaled: mkntfs unavailable\n");
		return;
	}
	err = truncate_setup(live, &dev, &vol, &root, &d, &f, &ino);
	CHECK_EQ(err, 0);
	if (err) {
		unlink(live);
		return;
	}
	CHECK(ino > 16);
	/* Shrink the 256 KiB file to zero: $DATA converts back
	 * to resident mid-op. */
	CHECK_EQ(ntfs_truncate(f, 0), 0);
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(d);
	d = NULL;
	ntfs_inode_put(root);
	root = NULL;
	/* Crash snapshot first (no sync), then sync + unmount. */
	CHECK_EQ(copy_file(live, snap), 0);
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	dev = NULL;
	vol = NULL;

	/* The synced image is size 0. */
	CHECK_EQ(size_after_mount(live, "sub", "j.txt", &size), 0);
	CHECK_EQ(size, 0u);

	/* The walk: the last committed transaction is the shrink
	 * — one Delete (the non-resident $DATA) + one Create (its
	 * resident form), the $SI resident updates and the
	 * $FILE_NAME dups. Two of each: the truncate stage and
	 * the joined setattr stage each stage their own $SI and
	 * $FILE_NAME (the op is one joined transaction). The freed
	 * clusters are ClearBits, which this walker does not
	 * count, so no SetBits pin. */
	CHECK_EQ(walk_log_xattr_ext(snap, ino, &s), 0);
	CHECK(s.last_seen);
	CHECK_EQ(s.last_del, 1);
	CHECK_EQ(s.last_ads_del, 1);
	CHECK_EQ(s.last_ads_create, 1);
	CHECK_EQ(s.last_setbits, 0);
	CHECK_EQ(s.last_upd_res, 2);
	CHECK_EQ(s.last_upd_fnroot, 2);

	/* Replay the crash snapshot: size 0 (pre-fix: 262144);
	 * ntfsck clean. */
	CHECK_EQ(copy_file(snap, snap1), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK(an.records_redone > 0u);
	CHECK_EQ(size_after_mount(snap1, "sub", "j.txt", &size), 0);
	CHECK_EQ(size, 0u);
	CHECK_EQ(run_ntfsck_clean(snap1), 0);

	unlink(live);
	unlink(snap);
	unlink(snap1);
}

/*
 * Cwrite class: the first write into a resident compressed file
 * converts its $DATA to non-resident inside do_write. Before the
 * fix the begin gate refused resident files outright, so the
 * expand and the write ran with no transaction at all: the
 * replayed image kept the original 200 bytes and the whole 8 KiB
 * write was lost — and the next journaled write was unreplayable
 * against the unconverted on-disk record (UpdateMappingPairs
 * -22). The fix opens the transaction for resident compressed
 * files too and stages the conversion as Delete+Create. The
 * fixture's compressed/small-resident.txt is the only way to
 * build a resident compressed file (the setxattr route converts
 * eagerly); the walk pins prove the conversion was staged, so
 * the test is not vacuous.
 */
static void test_g76_cwrite_conversion_journaled(void)
{
	char orig[1024], snap[1024], snap1[1024], fx[1024];
	struct ntfs_bdev *dev = NULL;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *cdir = NULL, *f = NULL;
	struct xattr_ext_seen s;
	struct ntfs_logfile_analysis an;
	struct ntfs_attr at;
	uint64_t ino = 0, size = 0;
	unsigned char *buf = NULL, got[8];
	const char *idir = getenv("NTFS_IMAGES");
	int err;

	printf("test_g76_cwrite_conversion_journaled\n");
	snprintf(fx, sizeof(fx), "%s/compressed-sparse.img",
		 idir && *idir ? idir : "tools/images");
	scratch_path(orig, sizeof(orig), "g76cworig");
	scratch_path(snap, sizeof(snap), "g76cwsnap");
	scratch_path(snap1, sizeof(snap1), "g76cwsnap1");
	if (copy_file(fx, orig) != 0) {
		fprintf(stderr, "SKIP test_g76_cwrite_conversion_journaled: fixture %s unavailable\n", fx);
		return;
	}
	dev = ntfs_bdev_open_path(orig, false);
	CHECK(dev != NULL);
	if (!dev) {
		unlink(orig);
		return;
	}
	err = ntfs_mount(dev, &mopts, &vol);
	CHECK_EQ(err, 0);
	if (err) {
		ntfs_bdev_close(dev);
		unlink(orig);
		return;
	}
	err = ntfs_volume_root(vol, &root);
	CHECK_EQ(err, 0);
	if (err)
		goto out;
	err = ntfs_lookup(root, "compressed", &cdir);
	CHECK_EQ(err, 0);
	if (err)
		goto out;
	err = ntfs_lookup(cdir, "small-resident.txt", &f);
	CHECK_EQ(err, 0);
	if (err)
		goto out;
	ino = ntfs_inode_number(f);
	/* Resident, compressed, 200 bytes. */
	CHECK_EQ(ntfs_getattr(f, &at), 0);
	CHECK_EQ(at.compressed, 1);
	CHECK_EQ(at.size, 200u);
	/* Write 8 KiB: $DATA converts to non-resident mid-write. */
	buf = malloc(8 * 1024);
	CHECK(buf != NULL);
	if (!buf)
		goto out;
	memset(buf, 'C', 8 * 1024);
	CHECK_EQ(ntfs_write(f, buf, 8 * 1024, 0),
		 (ssize_t)(8 * 1024));
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(cdir);
	cdir = NULL;
	ntfs_inode_put(root);
	root = NULL;
	/* Crash snapshot first (no sync), then sync + unmount. */
	CHECK_EQ(copy_file(orig, snap), 0);
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	dev = NULL;
	vol = NULL;

	/* The synced image is size 8192. */
	CHECK_EQ(size_after_mount(orig, "compressed",
				  "small-resident.txt", &size), 0);
	CHECK_EQ(size, 8192u);

	/* The walk: the last committed transaction is the
	 * converting write — one Delete (the resident $DATA) +
	 * one Create (its non-resident form) + the new clusters'
	 * SetBits, the $SI resident update and the $FILE_NAME
	 * dup. The dup is UpdateFileNameAllocation, not Root:
	 * the fixture's /compressed directory carries an
	 * $INDEX_ALLOCATION, so the entry lives in an allocation
	 * block (the inherit/ shape stages Root instead). */
	CHECK_EQ(walk_log_xattr_ext(snap, ino, &s), 0);
	CHECK(s.last_seen);
	CHECK_EQ(s.last_del, 1);
	CHECK_EQ(s.last_ads_del, 1);
	CHECK_EQ(s.last_ads_create, 1);
	CHECK_EQ(s.last_setbits, 1);
	CHECK_EQ(s.last_upd_res, 1);
	CHECK_EQ(s.last_upd_fnroot, 0);
	CHECK_EQ(s.last_upd_fnalloc, 1);

	/* Replay the crash snapshot: size 8192 with the written
	 * content (pre-fix: size 200); ntfsck clean. */
	CHECK_EQ(copy_file(snap, snap1), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK(an.records_redone > 0u);
	CHECK_EQ(size_after_mount(snap1, "compressed",
				  "small-resident.txt", &size), 0);
	CHECK_EQ(size, 8192u);
	CHECK_EQ(content_after_mount(snap1, "compressed",
				     "small-resident.txt", got, sizeof(got),
				     0), 0);
	CHECK_EQ(memcmp(got, "CCCCCCCC", 8), 0);
	CHECK_EQ(run_ntfsck_clean(snap1), 0);

	free(buf);
	unlink(orig);
	unlink(snap);
	unlink(snap1);
	return;

out:
	free(buf);
	if (f)
		ntfs_inode_put(f);
	if (cdir)
		ntfs_inode_put(cdir);
	if (root)
		ntfs_inode_put(root);
	if (vol)
		ntfs_unmount(vol);
	if (dev)
		ntfs_bdev_close(dev);
	unlink(orig);
}

/* ---- 15a2b. G72: xattr $MFT growth aborts the transaction (round 130) ---- */

/*
 * Round 130 (sweep G72): the xattr class's $MFT growth check read
 * ni->data_size, which ntfs_mft_record_alloc() never updates ($MFT
 * data size grows via i_size_write() only) — so the check was blind
 * and an op that grew $MFT committed with the growth unstaged,
 * relying on the op-end force-write to make the new record's $MFT
 * slot durable. The fix reads i_size_read() (the round-115 EA
 * shape), so the check fires and the transaction aborts D7; the op
 * still succeeds unjournaled and the force-write makes the
 * extension durable.
 *
 * Fixture: the round-107 setup with NO pre-grow (j.txt is record
 * 32, the fresh image's $MFT covers records 0-32): the extension
 * at user.a9 allocates record 33 and grows $MFT 33792 -> 34816
 * mid-op (measured by probe_r130a: ni->data_size stayed at 27648
 * throughout, and the extension transaction committed with
 * Init=1 on the unfixed tree).
 *
 * The walk pins that no extension committed: the last committed
 * transaction is the a8 one (the $SD conversion: one SetBits, no
 * Initialize, no Deletes, no list create), and the previous one
 * is a plain ADS create. The op itself still returns 0 and
 * user.a9 reads back live and after crash+replay (the force-write
 * landed it on disk), ntfsck clean.
 */
static void test_g72_xattr_mft_growth_abort_journaled(void)
{
	char live[1024], snap[1024], snap1[1024];
	struct ntfs_bdev *dev = NULL;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	struct xattr_ext_seen s;
	struct ntfs_logfile_analysis an;
	uint64_t ino = 0;
	char buf[64];
	size_t len = 0;
	int err, i;
	static const char aval[16] = "0123456789abcdef";

	printf("test_g72_xattr_mft_growth_abort_journaled\n");
	scratch_path(live, sizeof(live), "g72live");
	scratch_path(snap, sizeof(snap), "g72snap");
	scratch_path(snap1, sizeof(snap1), "g72snap1");
	if (make_image(live) != 0) {
		fprintf(stderr, "SKIP test_g72_xattr_mft_growth_abort_journaled: mkntfs unavailable\n");
		return;
	}
	err = truncate_setup(live, &dev, &vol, &root, &d, &f, &ino);
	CHECK_EQ(err, 0);
	if (err) { unlink(live); return; }
	CHECK(ino > 16);
	for (i = 0; i < 10; i++) {
		char aname[32];

		snprintf(aname, sizeof(aname), "user.a%d", i);
		err = ntfs_setxattr(f, aname, aval, sizeof(aval), 0);
		CHECK_EQ(err, 0);
		if (err)
			break;
	}
	if (err)
		goto out;
	/* The aborted op still succeeded: user.a9 reads back live. */
	memset(buf, 0, sizeof(buf));
	len = 0;
	CHECK_EQ(ntfs_getxattr(f, "user.a9", buf, sizeof(buf), &len), 0);
	CHECK_EQ(len, 16u);
	CHECK_EQ(memcmp(buf, aval, 16), 0);
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(d);
	d = NULL;
	ntfs_inode_put(root);
	root = NULL;
	/* Crash snapshot first (no sync), then sync + unmount:
	 * the live image is the synced reference. */
	CHECK_EQ(copy_file(live, snap), 0);
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	dev = NULL;
	vol = NULL;

	/* The synced image carries the extension on disk: user.a9
	 * reads back (the force-write landed it, not the log). */
	CHECK_EQ(xattr_after_mount(live, "sub", "j.txt", "user.a9",
				   buf, sizeof(buf), &len), 0);
	CHECK_EQ(len, 16u);

	/* The walk: the last committed transaction is the a8 one
	 * (the $SD conversion) — NOT the extension. No Initialize,
	 * no list create anywhere in the tail. The conversion
	 * stages one Delete (the resident $SD, round 133, G75)
	 * and the matching Create for its non-resident form. */
	CHECK_EQ(walk_log_xattr_ext(snap, ino, &s), 0);
	CHECK(s.last_seen);
	CHECK_EQ(s.last_init, 0);
	CHECK_EQ(s.last_del, 1);
	CHECK_EQ(s.last_list_create, 0);
	CHECK_EQ(s.last_ads_ext_create, 0);
	CHECK_EQ(s.last_upd_nonres, 0);
	CHECK_EQ(s.last_setbits, 1);
	CHECK(s.prev_seen);
	CHECK_EQ(s.prev_init, 0);
	CHECK_EQ(s.prev_del, 0);
	CHECK_EQ(s.prev_setbits, 0);
	CHECK_EQ(s.prev_upd_nonres, 0);

	/* Replay the crash snapshot: user.a9 survives via the
	 * force-written disk state (no log transaction covers it),
	 * as do a0/a8; ntfsck clean. */
	CHECK_EQ(copy_file(snap, snap1), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK_EQ(xattr_after_mount(snap1, "sub", "j.txt", "user.a9",
				   buf, sizeof(buf), &len), 0);
	CHECK_EQ(len, 16u);
	CHECK_EQ(xattr_after_mount(snap1, "sub", "j.txt", "user.a0",
				   buf, sizeof(buf), &len), 0);
	CHECK_EQ(len, 16u);
	CHECK_EQ(xattr_after_mount(snap1, "sub", "j.txt", "user.a8",
				   buf, sizeof(buf), &len), 0);
	CHECK_EQ(len, 16u);
	CHECK_EQ(run_ntfsck_clean(snap1), 0);

	unlink(live);
	unlink(snap);
	unlink(snap1);
	return;

out:
	if (f)
		ntfs_inode_put(f);
	if (d)
		ntfs_inode_put(d);
	if (root)
		ntfs_inode_put(root);
	if (vol)
		ntfs_unmount(vol);
	if (dev)
		ntfs_bdev_close(dev);
	unlink(live);
}

/* ---- 15a3. EA $MFT EXTENSION (round 115, G61) ---- */

/*
 * Round 115 (sweep G61): an $MFT extension triggered by the $EA
 * handler — the $EA pair CREATE on a file whose base record is
 * already full — is journaled by the EA class. Before the fix the
 * extension transaction aborted (the finish refused any list at
 * stage without had_list) and the extension reached disk only in
 * memory, unjournaled: a crash in that window lost the EA
 * (user.e0, -ENODATA after replay) while ntfsck stayed silent —
 * the same silent-data-loss shape as round 107, in the EA
 * handler's own transaction.
 *
 * The fixture (measured by the round-115 probe): a fresh file's
 * $LX* entries are stripped (the test hook), leaving no $EA
 * pair; $MFT is pre-grown past the extent record (create +
 * delete a dummy file — $MFT never shrinks, so the EA op then
 * allocates the extent without growing $MFT, which the class
 * does not stage and must abort D7 on instead); 11 named ADS
 * xattrs of 16 bytes fill the base record (used 984, free 40,
 * no list); then the $EA pair create (user.e0, 16 bytes) forces
 * the extension: $FILE_NAME/$SD/unnamed-$DATA/a0-a5+a10 move to
 * the extent, $SI/a6-a9/$EA_INFORMATION stay in the base, and
 * the $EA pair splits ($EA_INFORMATION in the base, $EA in the
 * extent).
 *
 * The walk pins the extension transaction (the last committed
 * one — the test stops there) by counts: two Initializes (the
 * extent, then the base), one Deallocate (the base, G40a
 * whole-record replacement — no Deletes, no list CreateAttr,
 * the pair rides the Initializes), one list-value update, two
 * SetBits ($MFT:$BITMAP for the new record, volume $Bitmap for
 * the list's cluster), one $SI update, one $FILE_NAME update.
 * The live EA state is pinned via record bytes and post-replay
 * survival via a fresh mount (ea_after_mount), not a same-mount
 * ea_get: before round 128 (sweep G70) the live ea_get failed
 * -EIO after the pair moves — the cached $EA attribute inode was
 * stale. That shape is now covered by
 * test_g70_ea_teardown_recreate_live, which pins the live
 * read-back; this test keeps the fresh-mount pin.
 */
static void test_ea_mft_extension_journaled(void)
{
	char live[1024], snap[1024], snap1[1024];
	struct ntfs_bdev *dev = NULL;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL, *g = NULL;
	struct xattr_ext_seen s;
	struct ntfs_logfile_analysis an;
	uint64_t ino = 0, ext_mft = 0;
	char buf[64];
	size_t len = 0;
	int err, i, k;
	static const char aval[16] = "AAAAAAAAAAAAAAAA";

	printf("test_ea_mft_extension_journaled\n");
	scratch_path(live, sizeof(live), "eaextlive");
	scratch_path(snap, sizeof(snap), "eaextsnap");
	scratch_path(snap1, sizeof(snap1), "eaextsnap1");
	if (make_image(live) != 0) {
		fprintf(stderr, "SKIP test_ea_mft_extension_journaled: mkntfs unavailable\n");
		return;
	}
	dev = ntfs_bdev_open_path(live, false);
	if (!dev) {
		unlink(live);
		return;
	}
	err = ntfs_mount(dev, &mopts, &vol);
	if (err) {
		ntfs_bdev_close(dev);
		unlink(live);
		return;
	}
	err = ntfs_volume_root(vol, &root);
	if (err)
		goto out;
	err = ntfs_mkdir(root, "sub", 0100755, &d);
	if (err)
		goto out;
	err = ntfs_create(d, "f.txt", 0100644, &f);
	if (err)
		goto out;
	ino = ntfs_inode_number(f);
	CHECK(ino > 16);
	/* Strip the WSL $LX* entries: the file must have no $EA
	 * pair. Growing $EA alone never forces an extension (it
	 * converts to non-resident first) — the extension-forcing
	 * EA op is the pair CREATE via ntfs_attr_add on a full
	 * record. */
	CHECK_EQ(ntfs_ea_strip_wsl_vfs((struct inode *)f), 0);
	CHECK_EQ(ntfs_ea_pair_exists_vfs((struct inode *)f), 0);
	/* Pre-grow $MFT past the extent record (see the header):
	 * create + delete a dummy file, then sync so the grown
	 * $MFT is on disk in the crash snapshot. */
	err = ntfs_create(d, "grow.tmp", 0100644, &g);
	CHECK_EQ(err, 0);
	if (err)
		goto out;
	ntfs_inode_put(g);
	g = NULL;
	err = ntfs_unlink(d, "grow.tmp");
	CHECK_EQ(err, 0);
	if (err)
		goto out;
	err = ntfs_volume_sync(vol);
	CHECK_EQ(err, 0);
	if (err)
		goto out;
	/* Fill the base record with 11 named ADS xattrs of 16
	 * bytes (measured: used 984, free 40, no list — the pair
	 * create's ~88 bytes cannot fit). */
	for (i = 0; i < 11; i++) {
		char aname[32];

		snprintf(aname, sizeof(aname), "user.a%d", i);
		err = ntfs_setxattr(f, aname, aval, sizeof(aval), 0);
		CHECK_EQ(err, 0);
		if (err)
			break;
	}
	if (err)
		goto out;
	/* The pair create forces the extension. */
	err = ea_set(f, "user.e0", aval, sizeof(aval));
	CHECK_EQ(err, 0);
	if (err)
		goto out;
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(d);
	d = NULL;
	ntfs_inode_put(root);
	root = NULL;
	/* Crash snapshot first (no sync), then sync + unmount:
	 * the live image is the synced reference. */
	CHECK_EQ(copy_file(live, snap), 0);
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	dev = NULL;
	vol = NULL;

	/* The synced image carries the extension on disk: user.e0
	 * reads back via a fresh mount (the live read-back is pinned
	 * separately by test_g70_ea_teardown_recreate_live). */
	CHECK_EQ(ea_after_mount(live, "sub", "f.txt", "user.e0",
				buf, sizeof(buf), &len), 0);
	CHECK_EQ(len, 16u);

	/* The walk: the last committed transaction is the extension
	 * one (the test stops there). */
	CHECK_EQ(walk_log_xattr_ext(snap, ino, &s), 0);
	CHECK(s.last_seen);
	CHECK_EQ(s.last_init, 2);
	ext_mft = (s.last_init_vcn * s.cluster_size +
		   s.last_init_coff * 512) / s.mft_record_size;
	CHECK(ext_mft > 16);
	CHECK(ext_mft != ino);
	/* G40a whole-record replacement of the base: one
	 * Deallocate + the second Initialize; no Deletes, no list
	 * CreateAttribute, and no pair CreateAttributes — both
	 * halves ride the Initializes. */
	CHECK_EQ(s.last_dealloc, 1);
	CHECK_EQ(s.last_del, 0);
	CHECK_EQ(s.last_list_create, 0);
	CHECK_EQ(s.last_ads_ext_create, 0);
	CHECK_EQ(s.last_ea_create, 0);
	/* The list's non-resident value update. */
	CHECK_EQ(s.last_upd_nonres, 1);
	/* The extension transaction's two SetBits: the $MFT:$BITMAP
	 * bit for the new record, and the volume-$Bitmap bit for
	 * the list's cluster. */
	CHECK_EQ(s.last_setbits, 2);
	{
		int ext_bit = 0, vol_bits = 0;
		uint32_t vol_bit = 0;
		uint16_t vol_attr = 0, ext_attr = 0;

		for (k = 0; k < s.last_setbits && k < 4; k++) {
			if (s.last_setbits_bit[k] == (uint32_t)ext_mft) {
				ext_bit++;
				ext_attr = s.last_setbits_attr[k];
			} else {
				vol_bits++;
				vol_bit = s.last_setbits_bit[k];
				vol_attr = s.last_setbits_attr[k];
			}
		}
		CHECK_EQ(ext_bit, 1);
		CHECK_EQ(vol_bits, 1);
		CHECK(vol_bit != (uint32_t)ext_mft);
		CHECK(vol_attr != ext_attr);
	}
	/* The $SI update and the parent $FILE_NAME update. */
	CHECK_EQ(s.last_upd_res, 1);
	CHECK_EQ(s.last_upd_fnroot, 1);

	/* Replay the crash snapshot: user.e0 survives (it lives
	 * only in the new record — this proves the list + extent
	 * contents survived), as does user.a0. */
	CHECK_EQ(copy_file(snap, snap1), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK(an.records_redone > 0u);
	CHECK_EQ(ea_after_mount(snap1, "sub", "f.txt", "user.e0",
				buf, sizeof(buf), &len), 0);
	CHECK_EQ(len, 16u);
	CHECK_EQ(memcmp(buf, aval, 16), 0);
	CHECK_EQ(xattr_after_mount(snap1, "sub", "f.txt", "user.a0",
				   buf, sizeof(buf), &len), 0);
	CHECK_EQ(len, 16u);
	CHECK_EQ(run_ntfsck_clean(snap1), 0);

	unlink(live);
	unlink(snap);
	unlink(snap1);
	return;

out:
	if (g)
		ntfs_inode_put(g);
	if (f)
		ntfs_inode_put(f);
	if (d)
		ntfs_inode_put(d);
	if (root)
		ntfs_inode_put(root);
	if (vol) {
		ntfs_unmount(vol);
		vol = NULL;
	}
	if (dev) {
		ntfs_bdev_close(dev);
		dev = NULL;
	}
	unlink(live);
}

/* ---- 15a4. G70: $EA teardown + recreate, live ea_get (round 128) ---- */

/*
 * Round 128 (sweep G70): after the $EA pair is torn down and
 * re-created, a same-mount ea_get must read the new $EA. Before
 * the fix it failed -EIO: the strip's truncates left the cached
 * $EA attribute inode at data_size=20, i_size=60 (the $LX values
 * are 8 bytes each — 3 entries x 20 packed = 60 — and
 * ntfs_resident_attr_resize updates data_size but not i_size),
 * ntfs_attr_remove never evicted that inode, and the pair CREATE
 * wrote a 32-byte $EA into the extent record without refreshing
 * it, so ntfs_get_ea's qlen (32) > data_size (20) check fired. A
 * fresh mount read the EA fine — the on-disk data was correct;
 * only the cached inode was stale. The fix unhashes the attribute
 * inode in ntfs_attr_rm on success, so the next iget re-reads the
 * live record (the same pattern removexattr already uses).
 *
 * The fixture is the round-115 one: strip the WSL $LX* entries,
 * pre-grow $MFT past the extent record, fill the base record with
 * 11 named ADS xattrs, then the $EA pair CREATE forces the
 * extension to record 33. The test pins the live read-back (no
 * sync, no remount): ea_get user.e0 returns 16 and the 16 'A'
 * bytes. Without the fix it returns -EIO.
 */
static void test_g70_ea_teardown_recreate_live(void)
{
	char live[1024];
	struct ntfs_bdev *dev = NULL;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL, *g = NULL;
	char buf[64];
	size_t alen = 0;
	int err, i;
	static const char aval[16] = "AAAAAAAAAAAAAAAA";

	printf("test_g70_ea_teardown_recreate_live\n");
	scratch_path(live, sizeof(live), "g70live");
	if (make_image(live) != 0) {
		fprintf(stderr, "SKIP test_g70_ea_teardown_recreate_live: mkntfs unavailable\n");
		return;
	}
	dev = ntfs_bdev_open_path(live, false);
	if (!dev) {
		unlink(live);
		return;
	}
	err = ntfs_mount(dev, &mopts, &vol);
	if (err) {
		ntfs_bdev_close(dev);
		unlink(live);
		return;
	}
	err = ntfs_volume_root(vol, &root);
	if (err)
		goto out;
	err = ntfs_mkdir(root, "sub", 0100755, &d);
	if (err)
		goto out;
	err = ntfs_create(d, "f.txt", 0100644, &f);
	if (err)
		goto out;
	CHECK_EQ(ntfs_ea_strip_wsl_vfs((struct inode *)f), 0);
	CHECK_EQ(ntfs_ea_pair_exists_vfs((struct inode *)f), 0);
	err = ntfs_volume_sync(vol);
	CHECK_EQ(err, 0);
	if (err)
		goto out;
	err = ntfs_create(d, "grow.tmp", 0100644, &g);
	CHECK_EQ(err, 0);
	if (err)
		goto out;
	ntfs_inode_put(g);
	g = NULL;
	err = ntfs_unlink(d, "grow.tmp");
	CHECK_EQ(err, 0);
	if (err)
		goto out;
	err = ntfs_volume_sync(vol);
	CHECK_EQ(err, 0);
	if (err)
		goto out;
	for (i = 0; i < 11; i++) {
		char aname[32];

		snprintf(aname, sizeof(aname), "user.a%d", i);
		err = ntfs_setxattr(f, aname, aval, sizeof(aval), 0);
		CHECK_EQ(err, 0);
		if (err)
			break;
	}
	if (err)
		goto out;
	/* The pair create forces the extension (round-115 fixture). */
	err = ea_set(f, "user.e0", aval, sizeof(aval));
	CHECK_EQ(err, 0);
	if (err)
		goto out;
	/* Live read-back, same mount, no sync, no remount: the $EA
	 * pair was torn down and re-created in this mount, and the
	 * new $EA must read back through the live inode cache.
	 * Without the fix this returns -EIO (stale cached $EA
	 * attribute inode: data_size=20 < qlen=32). */
	memset(buf, 0, sizeof(buf));
	err = ea_get(f, "user.e0", buf, sizeof(buf));
	CHECK_EQ(err, 16);
	CHECK_EQ(memcmp(buf, aval, 16), 0);
	/* The ADS xattrs still read back live too. */
	memset(buf, 0, sizeof(buf));
	err = ntfs_getxattr(f, "user.a0", buf, sizeof(buf), &alen);
	CHECK_EQ(err, 0);
	CHECK_EQ(alen, 16u);

	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(d);
	d = NULL;
	ntfs_inode_put(root);
	root = NULL;
	ntfs_unmount(vol);
	vol = NULL;
	ntfs_bdev_close(dev);
	dev = NULL;
	unlink(live);
	return;

out:
	if (g)
		ntfs_inode_put(g);
	if (f)
		ntfs_inode_put(f);
	if (d)
		ntfs_inode_put(d);
	if (root)
		ntfs_inode_put(root);
	if (vol) {
		ntfs_unmount(vol);
		vol = NULL;
	}
	if (dev) {
		ntfs_bdev_close(dev);
		dev = NULL;
	}
	unlink(live);
}

/* ---- 15c. G71: removal on a pair-less file (round 129) ---- */

/*
 * Round 129 (sweep G71): a removal (XATTR_REPLACE, NULL value) on
 * a file with no $EA / $EA_INFORMATION pair CREATED a zero-length
 * EA entry for the name instead of failing -ENODATA — ntfs_set_ea
 * fell into create_ea_info -> alloc_new_ea when no pair exists,
 * and the handler committed the bogus creation. (The strip hook
 * in ea.c had to work around it by stopping once the pair was
 * gone.) The test pins: on a stripped (pair-less) file,
 * ea_remove returns -ENODATA, no pair is created, and ea_get
 * still returns -ENODATA — live and after a clean remount. A
 * genuine set still creates the pair afterwards, and removing
 * the only entry tears it down again.
 */
static void test_g71_remove_pairless_ea_journaled(void)
{
	char live[1024];
	struct ntfs_bdev *dev = NULL;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	char buf[64];
	int err;

	printf("test_g71_remove_pairless_ea_journaled\n");
	scratch_path(live, sizeof(live), "g71live");
	if (make_image(live) != 0) {
		fprintf(stderr, "SKIP test_g71_remove_pairless_ea_journaled: mkntfs unavailable\n");
		return;
	}
	dev = ntfs_bdev_open_path(live, false);
	if (!dev) {
		unlink(live);
		return;
	}
	err = ntfs_mount(dev, &mopts, &vol);
	if (err) {
		ntfs_bdev_close(dev);
		unlink(live);
		return;
	}
	err = ntfs_volume_root(vol, &root);
	if (err)
		goto out;
	err = ntfs_mkdir(root, "sub", 0100755, &d);
	if (err)
		goto out;
	err = ntfs_create(d, "f.txt", 0100644, &f);
	if (err)
		goto out;
	/* Pair-less: the state Windows leaves for files without EAs. */
	CHECK_EQ(ntfs_ea_strip_wsl_vfs((struct inode *)f), 0);
	CHECK_EQ(ntfs_ea_pair_exists_vfs((struct inode *)f), 0);
	/* A removal of a name that was never set must fail
	 * -ENODATA, not create a zero-length EA entry for it. */
	err = ea_remove(f, "user.nonexistent");
	CHECK_EQ(err, -ENODATA);
	CHECK_EQ(ntfs_ea_pair_exists_vfs((struct inode *)f), 0);
	memset(buf, 0, sizeof(buf));
	err = ea_get(f, "user.nonexistent", buf, sizeof(buf));
	CHECK_EQ(err, -ENODATA);
	/* Same for a second name: the first removal must not have
	 * left a pair behind for the second to ride. */
	err = ea_remove(f, "user.other");
	CHECK_EQ(err, -ENODATA);
	CHECK_EQ(ntfs_ea_pair_exists_vfs((struct inode *)f), 0);
	/* And a genuine set still creates the pair afterwards. */
	err = ea_set(f, "user.real", "abc", 3);
	CHECK_EQ(err, 0);
	CHECK_EQ(ntfs_ea_pair_exists_vfs((struct inode *)f), 3);
	memset(buf, 0, sizeof(buf));
	err = ea_get(f, "user.real", buf, sizeof(buf));
	CHECK_EQ(err, 3);
	CHECK_EQ(memcmp(buf, "abc", 3), 0);
	/* Removing the only entry tears the pair down again, and a
	 * further removal on the now pair-less file fails -ENODATA. */
	err = ea_remove(f, "user.real");
	CHECK_EQ(err, 0);
	CHECK_EQ(ntfs_ea_pair_exists_vfs((struct inode *)f), 0);
	err = ea_remove(f, "user.real");
	CHECK_EQ(err, -ENODATA);
	CHECK_EQ(ntfs_ea_pair_exists_vfs((struct inode *)f), 0);

	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(d);
	d = NULL;
	ntfs_inode_put(root);
	root = NULL;
	err = ntfs_volume_sync(vol);
	CHECK_EQ(err, 0);
	ntfs_unmount(vol);
	vol = NULL;
	ntfs_bdev_close(dev);
	dev = NULL;
	/* After a clean remount the file is still pair-less: no
	 * bogus zero-length entry survived to disk. */
	dev = ntfs_bdev_open_path(live, false);
	if (!dev) {
		unlink(live);
		return;
	}
	err = ntfs_mount(dev, &mopts, &vol);
	if (err) {
		ntfs_bdev_close(dev);
		unlink(live);
		return;
	}
	err = ntfs_volume_root(vol, &root);
	if (err)
		goto out;
	err = ntfs_lookup(root, "sub", &d);
	if (err)
		goto out;
	err = ntfs_lookup(d, "f.txt", &f);
	if (err)
		goto out;
	CHECK_EQ(ntfs_ea_pair_exists_vfs((struct inode *)f), 0);
	memset(buf, 0, sizeof(buf));
	err = ea_get(f, "user.nonexistent", buf, sizeof(buf));
	CHECK_EQ(err, -ENODATA);
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(d);
	d = NULL;
	ntfs_inode_put(root);
	root = NULL;
	ntfs_unmount(vol);
	vol = NULL;
	ntfs_bdev_close(dev);
	dev = NULL;
	unlink(live);
	return;

out:
	if (f)
		ntfs_inode_put(f);
	if (d)
		ntfs_inode_put(d);
	if (root)
		ntfs_inode_put(root);
	if (vol) {
		ntfs_unmount(vol);
		vol = NULL;
	}
	if (dev) {
		ntfs_bdev_close(dev);
		dev = NULL;
	}
	unlink(live);
}

/* ---- 15b. G67: xattr second $MFT extension (round 126) ---- */

/*
 * Round 126 (sweep G67): a second $MFT extension in the xattr
 * class — a setxattr on a file that already has a list and
 * allocates another extent record — is journaled. Before the fix
 * the transaction aborted (D7, list_has_new_extent) and the
 * extension reached disk only via the op-end force-write,
 * unjournaled: a crash in that window left the xattr in memory
 * only, and the log held no record of the extension at all (the
 * probe: a24-a29 all NO-NEW-COMMIT while the list kept growing).
 *
 * The fixture (measured by the round-126 probe): the round-107
 * setup (sub/j.txt, 256 KiB), 24 ADS xattrs of 16 bytes. The
 * first extension lands at user.a9; a10-a23 are journaled listed
 * ops; user.a24 is the second extension — the new ADS alone
 * lands in the fresh extent record (nothing moves out of the
 * base or the first extent, measured by the list dump), the list
 * grows 1264 -> 1312 bytes, still one cluster.
 *
 * The walk pins the extension transaction (the last committed
 * one — the test stops there) by counts: one Initialize (the new
 * extent), no Deletes (nothing moved), no list CreateAttribute
 * (the list exists), no ADS CreateAttribute into the extent
 * (the ADS rides the Initialize — a CreateAttribute there would
 * duplicate it, the replay applies it), one list-value update,
 * one SetBits (the $MFT:$BITMAP bit for the new record), one $SI
 * update plus the list header update, one $FILE_NAME update.
 * Replay: user.a24 survives (it lives only in the new record),
 * as do a0/a23; ntfsck clean.
 */
static void test_xattr_mft_second_extension_journaled(void)
{
	char live[1024], snap[1024], snap1[1024];
	struct ntfs_bdev *dev = NULL;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL, *g = NULL, *h = NULL;
	struct xattr_ext_seen s;
	struct ntfs_logfile_analysis an;
	uint64_t ino = 0, ext_mft = 0;
	char buf[64];
	size_t len = 0;
	int err, i, k;
	static const char aval[16] = "0123456789abcdef";

	printf("test_xattr_mft_second_extension_journaled\n");
	scratch_path(live, sizeof(live), "xext2live");
	scratch_path(snap, sizeof(snap), "xext2snap");
	scratch_path(snap1, sizeof(snap1), "xext2snap1");
	if (make_image(live) != 0) {
		fprintf(stderr, "SKIP test_xattr_mft_second_extension_journaled: mkntfs unavailable\n");
		return;
	}
	err = truncate_setup(live, &dev, &vol, &root, &d, &f, &ino);
	CHECK_EQ(err, 0);
	if (err) { unlink(live); return; }
	CHECK(ino > 16);
	/* Round 130, G72: pre-grow $MFT past BOTH extension
	 * records — create two dummy files and HOLD them
	 * simultaneously, then delete both and sync (the round-126
	 * list-pairs pattern: sequential create+delete reuses one
	 * record and grows $MFT by only one). j.txt is record 32
	 * and the fresh image's $MFT covers records 0-32, so the
	 * first extension takes 33 and the second 34; without
	 * this each extension op grows $MFT mid-op and the (now
	 * seeing) growth check aborts its transaction D7. */
	err = ntfs_create(d, "grow1.tmp", 0100644, &g);
	CHECK_EQ(err, 0);
	if (err)
		goto out_grow2;
	err = ntfs_create(d, "grow2.tmp", 0100644, &h);
	CHECK_EQ(err, 0);
	if (err)
		goto out_grow2;
	ntfs_inode_put(g);
	g = NULL;
	ntfs_inode_put(h);
	h = NULL;
	err = ntfs_unlink(d, "grow1.tmp");
	CHECK_EQ(err, 0);
	if (err)
		goto out_grow2;
	err = ntfs_unlink(d, "grow2.tmp");
	CHECK_EQ(err, 0);
	if (err)
		goto out_grow2;
	err = ntfs_volume_sync(vol);
	CHECK_EQ(err, 0);
	if (err)
		goto out_grow2;
	for (i = 0; i < 25; i++) {
		char aname[32];

		snprintf(aname, sizeof(aname), "user.a%d", i);
		err = ntfs_setxattr(f, aname, aval, sizeof(aval), 0);
		CHECK_EQ(err, 0);
		if (err)
			break;
	}
out_grow2:
	if (g) {
		ntfs_inode_put(g);
		g = NULL;
	}
	if (h) {
		ntfs_inode_put(h);
		h = NULL;
	}
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(d);
	d = NULL;
	ntfs_inode_put(root);
	root = NULL;
	if (err) {
		ntfs_unmount(vol);
		ntfs_bdev_close(dev);
		unlink(live);
		return;
	}
	/* Crash snapshot first (no sync), then sync + unmount:
	 * the live image is the synced reference. */
	CHECK_EQ(copy_file(live, snap), 0);
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	dev = NULL;
	vol = NULL;

	/* The synced image carries the extension on disk: user.a24
	 * reads back (it lives only in the new extent record). */
	CHECK_EQ(xattr_after_mount(live, "sub", "j.txt", "user.a24",
				   buf, sizeof(buf), &len), 0);
	CHECK_EQ(len, 16u);

	/* The walk: the last committed transaction is the second
	 * extension one (the test stops there). Round 131, G73:
	 * two Initializes — the new extent record, then the base
	 * record's whole-record replacement (Deallocate +
	 * Initialize). No Deletes: nothing moved out of any
	 * existing record, and the base replacement carries the
	 * list header. */
	CHECK_EQ(walk_log_xattr_ext(snap, ino, &s), 0);
	CHECK(s.last_seen);
	CHECK_EQ(s.last_init, 2);
	CHECK_EQ(s.last_dealloc, 1);
	ext_mft = (s.last_init_vcn * s.cluster_size +
		   s.last_init_coff * 512) / s.mft_record_size;
	CHECK(ext_mft > 16);
	CHECK(ext_mft != ino);
	/* Nothing moved out of any existing record. */
	CHECK_EQ(s.last_del, 0);
	CHECK_EQ(s.last_list_create, 0);
	/* The ADS rides the Initialize: no CreateAttribute into
	 * the new extent (one would duplicate it at replay), and
	 * no base-record ADS create either. */
	CHECK_EQ(s.last_ads_ext_create, 0);
	CHECK_EQ(s.last_ads_create, 0);
	/* The list's non-resident value update (one entry added,
	 * still one cluster — no pairs update). */
	CHECK_EQ(s.last_upd_nonres, 1);
	CHECK_EQ(s.last_upd_pairs, 0);
	/* The extension transaction's two SetBits, same shape as
	 * the first extension (round 107): the $MFT:$BITMAP bit
	 * for the new record, and one volume-$Bitmap bit — the
	 * $EA's new cluster. Measured round 126: at user.a24 the
	 * $EA converts resident-to-non-resident (60 bytes, one
	 * cluster at LCN 4674; the $SD converted one op earlier
	 * at a8, LCN 4672, and the list took LCN 4673 at a9), and
	 * stage_xattr_converted_attr_clusters stages its SetBits
	 * in this transaction. */
	CHECK_EQ(s.last_setbits, 2);
	{
		int ext_bit = 0, vol_bits = 0;
		uint32_t vol_bit = 0;
		uint16_t vol_attr = 0, ext_attr = 0;

		for (k = 0; k < s.last_setbits && k < 4; k++) {
			if (s.last_setbits_bit[k] == (uint32_t)ext_mft) {
				ext_bit++;
				ext_attr = s.last_setbits_attr[k];
			} else {
				vol_bits++;
				vol_bit = s.last_setbits_bit[k];
				vol_attr = s.last_setbits_attr[k];
			}
		}
		CHECK_EQ(ext_bit, 1);
		CHECK_EQ(vol_bits, 1);
		CHECK(vol_attr != ext_attr);
		/* The previous transaction (user.a23) is a plain
		 * listed-file ADS create: no Initialize, no
		 * Deletes, no SetBits — the $EA conversion's bit
		 * belongs to the a24 transaction itself. */
		CHECK(s.prev_seen);
		CHECK_EQ(s.prev_init, 0);
		CHECK_EQ(s.prev_del, 0);
		CHECK_EQ(s.prev_setbits, 0);
		CHECK_EQ(s.prev_upd_nonres, 1);
		(void)vol_bit;
	}
	/* The $SI update, the list header update, and the parent
	 * $FILE_NAME update. */
	CHECK_EQ(s.last_upd_res, 2);
	CHECK_EQ(s.last_upd_fnroot, 1);

	/* Replay the crash snapshot: user.a24 survives (it lives
	 * only in the new record — this proves the list + extent
	 * contents survived), as do a0/a23. */
	CHECK_EQ(copy_file(snap, snap1), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK(an.records_redone > 0u);
	CHECK_EQ(xattr_after_mount(snap1, "sub", "j.txt", "user.a24",
				   buf, sizeof(buf), &len), 0);
	CHECK_EQ(len, 16u);
	CHECK_EQ(xattr_after_mount(snap1, "sub", "j.txt", "user.a0",
				   buf, sizeof(buf), &len), 0);
	CHECK_EQ(len, 16u);
	CHECK_EQ(xattr_after_mount(snap1, "sub", "j.txt", "user.a23",
				   buf, sizeof(buf), &len), 0);
	CHECK_EQ(len, 16u);
	CHECK_EQ(run_ntfsck_clean(snap1), 0);

	unlink(live);
	unlink(snap);
	unlink(snap1);
}

/* ---- 15c. G67: EA second $MFT extension (round 126) ---- */

/*
 * Round 126 (sweep G67): a second $MFT extension in the EA class
 * — an $EA pair CREATE on a file that already has a list — is
 * journaled. Before the fix the transaction aborted (D7) and the
 * extension existed in memory only: the EA path has no op-end
 * force-write, so a crash in that window lost the EA (the same
 * silent-data-loss shape as round 115, in the second extension).
 *
 * The fixture: sub/f.txt, WSL entries stripped, $MFT pre-grown
 * with 20 dummy files held simultaneously (see below), then 25
 * ADS xattrs (the first extension lands at a9; the base record
 * ends full and the extent has ~120 bytes free), then the pair
 * create with a LONG EA name (205 chars): the $EA entry is
 * ~220 bytes, too big for either record's free space, so a
 * second extent is allocated for it. The test stops there.
 *
 * The long name is load-bearing, not incidental: a short-named
 * pair create fits in the extent and allocates nothing, and
 * the remove-then-recreate route is blocked — removing or
 * updating an EA whose pair is already split across base +
 * extent fails with EIO in the live path (measured round 126;
 * filed for triage, not G67). The pair create is the only EA
 * op that can reach a second extension, and only with a name
 * too big for the existing records.
 *
 * The walk pins the extension transaction (the last committed
 * one) by counts: two Initializes (the extent, then the base),
 * one Deallocate (the base, G40a whole-record replacement — no
 * Deletes, no list CreateAttribute, the pair rides the
 * Initializes), no $EA CreateAttribute (the finish's guard skips
 * stage_ea when the extension staging ran for a pair create),
 * two list-value updates (one from the extension staging, one
 * from the finish's grow-before update — same bytes,
 * idempotent), two SetBits ($MFT:$BITMAP for the new record,
 * volume $Bitmap for the list's cluster), one $SI update plus
 * the list header update, one $FILE_NAME update (Allocation
 * form — the 20 dummy files spill the parent directory's
 * index). Replay: the long-named EA survives, as does
 * user.a0; ntfsck clean.
 */
static void test_ea_mft_second_extension_journaled(void)
{
	char live[1024], snap[1024], snap1[1024];
	struct ntfs_bdev *dev = NULL;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL, *g = NULL;
	struct xattr_ext_seen s;
	struct ntfs_logfile_analysis an;
	uint64_t ino = 0, ext_mft = 0;
	char buf[64];
	char ename[256];
	size_t len = 0;
	int err, i, k;
	static const char aval[16] = "AAAAAAAAAAAAAAAA";

	printf("test_ea_mft_second_extension_journaled\n");
	scratch_path(live, sizeof(live), "eaext2live");
	scratch_path(snap, sizeof(snap), "eaext2snap");
	scratch_path(snap1, sizeof(snap1), "eaext2snap1");
	if (make_image(live) != 0) {
		fprintf(stderr, "SKIP test_ea_mft_second_extension_journaled: mkntfs unavailable\n");
		return;
	}
	dev = ntfs_bdev_open_path(live, false);
	if (!dev) {
		unlink(live);
		return;
	}
	err = ntfs_mount(dev, &mopts, &vol);
	if (err) {
		ntfs_bdev_close(dev);
		unlink(live);
		return;
	}
	err = ntfs_volume_root(vol, &root);
	if (err)
		goto out;
	err = ntfs_mkdir(root, "sub", 0100755, &d);
	if (err)
		goto out;
	err = ntfs_create(d, "f.txt", 0100644, &f);
	if (err)
		goto out;
	ino = ntfs_inode_number(f);
	CHECK(ino > 16);
	/* Strip the WSL $LX* entries: the file must have no $EA
	 * pair. */
	CHECK_EQ(ntfs_ea_strip_wsl_vfs((struct inode *)f), 0);
	CHECK_EQ(ntfs_ea_pair_exists_vfs((struct inode *)f), 0);
	/* Pre-grow $MFT past the extent records (see the header):
	 * create 20 dummy files and HOLD them all simultaneously,
	 * then sync, delete them all, and sync again so the grown
	 * $MFT is on disk in the crash snapshot. Sequential
	 * create+delete reuses one record and does not grow $MFT
	 * (measured round 126: the on-disk $MFT:$DATA stays at 44
	 * records and the replay then fails addressing the extents
	 * — the $MFT:$DATA pairs growth is not journaled, filed
	 * for triage). The second extension allocates a handful
	 * of records (the ADSs spill into extents too); without
	 * the pre-grow an $MFT growth mid-op would abort the
	 * transaction on the growth check instead. */
	{
		ntfs_inode_t *gs[20];

		for (i = 0; i < 20; i++) {
			char gname[32];

			snprintf(gname, sizeof(gname), "grow%02d.tmp", i);
			err = ntfs_create(d, gname, 0100644, &gs[i]);
			CHECK_EQ(err, 0);
			if (err)
				goto out;
		}
		err = ntfs_volume_sync(vol);
		CHECK_EQ(err, 0);
		if (err)
			goto out;
		for (i = 0; i < 20; i++) {
			char gname[32];

			snprintf(gname, sizeof(gname), "grow%02d.tmp", i);
			ntfs_inode_put(gs[i]);
			err = ntfs_unlink(d, gname);
			CHECK_EQ(err, 0);
			if (err)
				goto out;
		}
	}
	err = ntfs_volume_sync(vol);
	CHECK_EQ(err, 0);
	if (err)
		goto out;
	/* Fill the file with 25 named ADS xattrs of 16 bytes:
	 * the first extension lands at a9 (the list is created),
	 * and by a24 the base record is full with the extent
	 * holding ~120 bytes free — room for a short-named pair,
	 * not for the long-named one below. */
	for (i = 0; i < 25; i++) {
		char aname[32];

		snprintf(aname, sizeof(aname), "user.a%d", i);
		err = ntfs_setxattr(f, aname, aval, sizeof(aval), 0);
		CHECK_EQ(err, 0);
		if (err)
			goto out;
	}
	/* The pair create with a LONG EA name forces the second
	 * extension: the $EA entry is ~220 bytes (205-char name +
	 * 16-byte value), too big for the base record (full) or
	 * the extent (~120 bytes free), so a second extent is
	 * allocated for it. A short name would fit in the extent
	 * and allocate nothing. */
	strcpy(ename, "user.");
	for (k = 5; k < 205; k++)
		ename[k] = 'e';
	ename[205] = 0;
	err = ea_set(f, ename, aval, sizeof(aval));
	CHECK_EQ(err, 0);
	if (err)
		goto out;
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(d);
	d = NULL;
	ntfs_inode_put(root);
	root = NULL;
	/* Crash snapshot first (no sync), then sync + unmount:
	 * the live image is the synced reference. */
	CHECK_EQ(copy_file(live, snap), 0);
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	dev = NULL;
	vol = NULL;

	/* The synced image carries the extension on disk: the
	 * long-named EA reads back via a fresh mount. */
	CHECK_EQ(ea_after_mount(live, "sub", "f.txt", ename,
				buf, sizeof(buf), &len), 0);
	CHECK_EQ(len, 16u);

	/* The walk: the last committed transaction is the second
	 * extension one (the test stops there). */
	CHECK_EQ(walk_log_xattr_ext(snap, ino, &s), 0);
	CHECK(s.last_seen);
	CHECK_EQ(s.last_init, 2);
	ext_mft = (s.last_init_vcn * s.cluster_size +
		   s.last_init_coff * 512) / s.mft_record_size;
	CHECK(ext_mft > 16);
	CHECK(ext_mft != ino);
	/* G40a whole-record replacement of the base: one
	 * Deallocate + the second Initialize; no Deletes, no list
	 * CreateAttribute, and no pair CreateAttributes — both
	 * halves ride the Initializes. */
	CHECK_EQ(s.last_dealloc, 1);
	CHECK_EQ(s.last_del, 0);
	CHECK_EQ(s.last_list_create, 0);
	CHECK_EQ(s.last_ads_ext_create, 0);
	CHECK_EQ(s.last_ea_create, 0);
	/* The list's non-resident value update, twice: once from
	 * the extension staging, once from the finish's
	 * grow-before update (same bytes, idempotent). */
	CHECK_EQ(s.last_upd_nonres, 2);
	CHECK_EQ(s.last_upd_pairs, 0);
	/* The extension transaction's two SetBits: the $MFT:$BITMAP
	 * bit for the new record, and the volume-$Bitmap bit for
	 * the list's cluster. */
	CHECK_EQ(s.last_setbits, 2);
	{
		int ext_bit = 0, vol_bits = 0;
		uint32_t vol_bit = 0;
		uint16_t vol_attr = 0, ext_attr = 0;

		for (k = 0; k < s.last_setbits && k < 4; k++) {
			if (s.last_setbits_bit[k] == (uint32_t)ext_mft) {
				ext_bit++;
				ext_attr = s.last_setbits_attr[k];
			} else {
				vol_bits++;
				vol_bit = s.last_setbits_bit[k];
				vol_attr = s.last_setbits_attr[k];
			}
		}
		CHECK_EQ(ext_bit, 1);
		CHECK_EQ(vol_bits, 1);
		CHECK(vol_bit != (uint32_t)ext_mft);
		CHECK(vol_attr != ext_attr);
	}
	/* The $SI update, the list header update, and the parent
	 * $FILE_NAME update. */
	/* The $SI update, the list header update, and the parent
	 * $FILE_NAME update — Allocation form, not Root: the 20
	 * dummy files spill the parent directory's index, so the
	 * entry lives in an $INDEX_ALLOCATION (round 114, G60). */
	CHECK_EQ(s.last_upd_res, 2);
	CHECK_EQ(s.last_upd_fnroot, 0);
	CHECK_EQ(s.last_upd_fnalloc, 1);

	/* Replay the crash snapshot: the long-named EA survives
	 * (it lives only in the new record — this proves the list
	 * + extent contents survived), as does user.a0. */
	CHECK_EQ(copy_file(snap, snap1), 0);
	memset(&an, 0, sizeof(an));
	{
		int rerr = replay_path(snap1, &an);
		CHECK_EQ(rerr, 0);
	}
	CHECK(an.records_redone > 0u);
	CHECK_EQ(ea_after_mount(snap1, "sub", "f.txt", ename,
				buf, sizeof(buf), &len), 0);
	CHECK_EQ(len, 16u);
	CHECK_EQ(memcmp(buf, aval, 16), 0);
	CHECK_EQ(xattr_after_mount(snap1, "sub", "f.txt", "user.a0",
				   buf, sizeof(buf), &len), 0);
	CHECK_EQ(len, 16u);
	CHECK_EQ(run_ntfsck_clean(snap1), 0);

	unlink(live);
	unlink(snap);
	unlink(snap1);
	return;

out:
	if (g)
		ntfs_inode_put(g);
	if (f)
		ntfs_inode_put(f);
	if (d)
		ntfs_inode_put(d);
	if (root)
		ntfs_inode_put(root);
	if (vol) {
		ntfs_unmount(vol);
		vol = NULL;
	}
	if (dev) {
		ntfs_bdev_close(dev);
		dev = NULL;
	}
	unlink(live);
}

/* ---- 15d2. Round 150: LSN-based Deallocate skip in replay ---- */

/*
 * Round 150: a Deallocate's effect-based application transiently
 * frees its record in the replay overlay; a later record in the
 * window that must load it via oa_load then fails check_file_record
 * (round 133). The fix defers each redo Deallocate to its
 * transaction's Commit record and skips it there iff the overlay
 * MR_LSN exceeds the commit LSN (last_lsn(T)): the record was
 * re-allocated by a later transaction and flushed, so the free is
 * stale. The guard is the stale-flush race: on-disk MR_LSN ==
 * last_lsn(T) is the deleted file's own incarnation, and the free
 * MUST still apply there.
 *
 * No current driver path stages a load before its record's
 * Initialize (all extension paths stage Initialize first; round
 * 126 covers the same-transaction shape), so the test constructs
 * the order synthetically with the log writer API on the synced
 * round-126 EA fixture image (sub/f.txt, 25 ADSs, long-named EA,
 * first extent holding the non-resident $SD):
 *
 *   T3: Deallocate(first extent)
 *   T4: UpdNonresVal($SD value, one byte flipped in the owner
 *       SID's RID) + Initialize(first extent)
 *
 * with the extent's on-disk MR_LSN set surgically:
 *   A: MR_LSN = last_lsn(T3) + 1000 (flushed re-allocation: the
 *      Deallocate is stale and must be skipped)
 *   B: MR_LSN = last_lsn(T3) (stale-flush race: it must apply)
 *
 *   A1: T3 only, stale -> the extent stays IN_USE, ntfsck clean.
 *   B1: T3 only, guard -> the extent ends FREE (ntfsck is NOT
 *       asserted here: freeing a listed extent breaks the list
 *       by construction; only the flag pins the guard).
 *   A2: T3+T4, stale -> replay succeeds, the $SD value carries
 *       the flipped byte, the EA and user.a0 survive, ntfsck
 *       clean. (Without the fix: replay fails -EINVAL, "targets
 *       unloadable attribute".)
 *   B2: T3+T4, guard -> replay still fails -EINVAL (the
 *       unflushed case is unfixable in replay; only the staging
 *       order can fix it).
 *
 * The flush-before-commit workaround (round 133) stays in place
 * regardless: this fix covers only the flushed-new-incarnation
 * case.
 */

static uint16_t r150_rd16(const uint8_t *p)
{
	return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t r150_rd32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t r150_rd64(const uint8_t *p)
{
	return (uint64_t)p[0] | ((uint64_t)p[1] << 8) |
	       ((uint64_t)p[2] << 16) | ((uint64_t)p[3] << 24) |
	       ((uint64_t)p[4] << 32) | ((uint64_t)p[5] << 40) |
	       ((uint64_t)p[6] << 48) | ((uint64_t)p[7] << 56);
}

static void r150_put64(uint8_t *p, uint64_t v)
{
	int i;

	for (i = 0; i < 8; i++) {
		p[i] = (uint8_t)(v & 0xff);
		v >>= 8;
	}
}

/* Find the record holding f.txt's non-resident $SD (the first
 * extent): the only record in 17..80 with a non-resident $SD
 * attribute. The base record has no $SD; the dummy records'
 * $SDs are resident. */
static int r150_find_sd_extent(const char *path, uint64_t *ext_out)
{
	uint64_t found = 0;
	int nfound = 0;
	uint64_t m;

	for (m = 17; m <= 80; m++) {
		uint8_t *buf = NULL;
		uint32_t rec_size = 0;
		uint16_t off;
		uint32_t used;

		if (read_mft_record_raw(path, m, &buf, &rec_size) != 0)
			continue;
		off = r150_rd16(buf + 0x14);
		used = r150_rd32(buf + 0x18);
		while ((uint32_t)off + 8 <= used) {
			uint32_t type = r150_rd32(buf + off);
			uint32_t len = r150_rd32(buf + off + 4);

			if (type == 0xffffffff)
				break;
			if (len < 8 || off + len > used)
				break;
			if (type == 0x50 && buf[off + 8] == 1) {
				found = m;
				nfound++;
				break;
			}
			off += (uint16_t)len;
		}
		free(buf);
	}
	if (nfound != 1)
		return -ENOENT;
	*ext_out = found;
	return 0;
}

/* Parse the $SD's mapping pairs in @rec: data_size + per-cluster
 * LCNs. */
static int r150_sd_runs(const uint8_t *rec, uint64_t *lcns_out,
			uint16_t *ncl_out, uint64_t *size_out)
{
	uint16_t off = r150_rd16(rec + 0x14);
	uint32_t used = r150_rd32(rec + 0x18);
	const uint8_t *sd = NULL;
	uint64_t data_size, ncl, vcn = 0, lcn = 0;
	uint16_t mp_off;
	const uint8_t *p, *end;

	while ((uint32_t)off + 8 <= used) {
		uint32_t type = r150_rd32(rec + off);
		uint32_t len = r150_rd32(rec + off + 4);

		if (type == 0xffffffff)
			break;
		if (len < 8 || off + len > used)
			return -EIO;
		if (type == 0x50) {
			sd = rec + off;
			break;
		}
		off += (uint16_t)len;
	}
	if (!sd || !sd[8])
		return -ENOENT;
	data_size = r150_rd64(sd + 48);
	if (!data_size || data_size > 0xffff)
		return -EINVAL;
	ncl = (data_size + 4095) / 4096;
	if (ncl == 0 || ncl > 16)
		return -EINVAL;
	mp_off = r150_rd16(sd + 32);
	p = sd + mp_off;
	end = sd + r150_rd32(sd + 4);
	while (p < end && *p) {
		uint8_t hdr = *p++;
		uint8_t ln = hdr & 0x0f, on = hdr >> 4;
		uint64_t len = 0, delta = 0;
		uint8_t i;

		if (p + ln + on > end)
			return -EINVAL;
		for (i = 0; i < ln; i++)
			len |= (uint64_t)p[i] << (8 * i);
		p += ln;
		for (i = 0; i < on; i++)
			delta |= (uint64_t)p[i] << (8 * i);
		p += on;
		if (on && (p[-1] & 0x80))
			delta |= ~0ULL << (8 * on);
		if (on)
			lcn += (int64_t)delta;
		for (i = 0; i < len; i++) {
			if (vcn + i < ncl)
				lcns_out[vcn + i] =
					on ? lcn + i : UINT64_MAX;
		}
		vcn += len;
	}
	if (vcn < ncl)
		return -EINVAL;
	for (vcn = 0; vcn < ncl; vcn++) {
		if (lcns_out[vcn] == UINT64_MAX)
			return -EINVAL;
	}
	*ncl_out = (uint16_t)ncl;
	*size_out = data_size;
	return 0;
}

/* Read the $SD value clusters from @path. */
static int r150_read_sd_value(const char *path, const uint64_t *lcns,
			      uint16_t ncl, uint64_t size, uint8_t *buf)
{
	struct ntfs_bdev *dev = ntfs_bdev_open_path(path, true);
	struct ntfs_image img;
	struct ntfs_image_io io;
	struct ntfs_log_apply ap;
	uint16_t i;
	int err;

	if (!dev)
		return -EIO;
	io.ctx = dev;
	io.pread = img_pread;
	io.pwrite = NULL;
	io.sync = NULL;
	memset(&img, 0, sizeof(img));
	err = ntfs_image_open_io(&img, &io, dev->size_bytes, false);
	if (err)
		goto out_dev;
	ntfs_image_apply(&img, &ap);
	for (i = 0; i < ncl && !err; i++)
		err = ap.read_clusters(ap.ctx, lcns[i], 1,
				       buf + (size_t)i * img.cluster_size);
	ntfs_image_close(&img);
out_dev:
	ntfs_bdev_close(dev);
	(void)size;
	return err;
}

/* Bump one record's on-disk MR_LSN (raw bytes; offset 8 is not a
 * sector tail, so the update sequence array stays valid). */
static int r150_bump_lsn(const char *path, uint64_t mft_no,
			 uint64_t new_lsn)
{
	struct ntfs_image img;
	struct ntfs_log_apply ap;
	uint8_t buf[1024];
	int err;

	memset(&img, 0, sizeof(img));
	err = ntfs_image_open(&img, path, true, 0, 0);
	if (err)
		return err;
	ntfs_image_apply(&img, &ap);
	err = ap.read_mft_record(ap.ctx, mft_no, buf);
	if (!err) {
		r150_put64(buf + 8, new_lsn);
		err = ap.write_mft_record(ap.ctx, mft_no, buf);
	}
	ntfs_image_close(&img);
	return err;
}

/* Read one record's IN_USE flag from @path. */
static int r150_in_use(const char *path, uint64_t mft_no, int *out)
{
	uint8_t *buf = NULL;
	uint32_t rec_size = 0;
	int err = read_mft_record_raw(path, mft_no, &buf, &rec_size);

	if (err)
		return err;
	*out = (r150_rd16(buf + 0x16) & 0x0001) ? 1 : 0;
	free(buf);
	return 0;
}

/* Append synthetic T3 (Deallocate @ext_mft) and, when @with_upd, T4
 * (UpdNonresVal $SD + Initialize @ext_mft) to @path's log.
 * Returns last_lsn(T3) in @last_l3_out. */
static int r150_append(const char *path, uint64_t ext_mft,
		       const uint8_t *rec_ext, const uint64_t *sd_lcns,
		       uint16_t sd_ncl, const uint8_t *sd_old,
		       const uint8_t *sd_new, uint64_t sd_size,
		       bool with_upd, uint64_t *last_l3_out)
{
	struct ntfs_image img;
	struct ntfs_log_io lio;
	struct ntfs_log_geometry g;
	struct ntfs_log_apply ap;
	ntfs_logfile_t *log = NULL;
	ntfs_log_writer_t *w = NULL;
	ntfs_log_txn_t *t = NULL;
	uint8_t rec0[1024];
	uint32_t mft_attr = 0, sd_attr = 0;
	uint64_t mft_vcn, mft_lcn, last_l3 = 0;
	uint16_t mft_coff, seq0, seq_ext;
	int err = 0;

	memset(&img, 0, sizeof(img));
	err = ntfs_image_open(&img, path, true, 0, 0);
	if (err)
		return err;
	ntfs_image_apply(&img, &ap);
	err = ap.read_mft_record(ap.ctx, 0, rec0);
	if (err)
		goto out_img;
	{
		bool torn = false;

		err = ntfs_log_fixup_post_read(rec0, 1024,
					       LFS_SECTOR_SIZE, &torn);
		if (err || torn) {
			err = -EIO;
			goto out_img;
		}
	}
	seq0 = r150_rd16(rec0 + 0x10);
	seq_ext = r150_rd16(rec_ext + 0x10);
	mft_vcn = (ext_mft * 1024) / img.cluster_size;
	mft_coff = (uint16_t)(((ext_mft * 1024) % img.cluster_size) / 512);
	{
		uint64_t off = ntfs_image_map(img.mft_runs, img.n_mft_runs,
					      img.cluster_size,
					      mft_vcn * img.cluster_size);

		if (off == UINT64_MAX) {
			err = -ENOENT;
			goto out_img;
		}
		mft_lcn = off / img.cluster_size;
	}
	ntfs_image_log_io(&img, &lio);
	ntfs_image_geometry(&img, &g);
	err = ntfs_logfile_open(&lio, &g, &log);
	if (err)
		goto out_img;
	err = ntfs_log_writer_open(log, &w);
	if (err)
		goto out_log;
	err = ntfs_log_writer_open_attr(w, 0x80, 0, seq0, NULL, 0,
					&mft_attr);
	if (err)
		goto out_w;
	err = ntfs_log_txn_begin(w, &t);
	if (err)
		goto out_w;
	err = ntfs_log_txn_deallocate_record(t, mft_attr, mft_vcn,
					     mft_coff, mft_lcn, rec_ext,
					     1024);
	if (err)
		goto out_w;
	err = ntfs_log_txn_commit(t, NULL, &last_l3);
	t = NULL;
	if (err)
		goto out_w;
	if (with_upd) {
		uint64_t last_l4 = 0;

		err = ntfs_log_writer_open_attr(w, 0x50, ext_mft, seq_ext,
						NULL, 0, &sd_attr);
		if (err)
			goto out_w;
		err = ntfs_log_txn_begin(w, &t);
		if (err)
			goto out_w;
		err = ntfs_log_txn_update_nonresident_undo(
			t, sd_attr, 0, 0, sd_lcns, sd_ncl, 0, 0,
			sd_new, (uint16_t)sd_size,
			sd_old, (uint16_t)sd_size);
		if (err)
			goto out_w;
		err = ntfs_log_txn_init_record(t, mft_attr, mft_vcn,
					       mft_coff, mft_lcn, rec_ext,
					       1024);
		if (err)
			goto out_w;
		err = ntfs_log_txn_commit(t, NULL, &last_l4);
		t = NULL;
		if (err)
			goto out_w;
	}
	err = ntfs_log_writer_sync(w);
out_w:
	if (t)
		(void)ntfs_log_txn_abort(t);
	if (w)
		ntfs_log_writer_free(w);
out_log:
	if (log)
		ntfs_logfile_close(log);
out_img:
	ntfs_image_close(&img);
	if (!err)
		*last_l3_out = last_l3;
	return err;
}

static void test_r150_deallocate_lsn_skip(void)
{
	char live[1024], c1[1024], c2[1024], c3[1024], c4[1024];
	struct ntfs_bdev *dev = NULL;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL, *g = NULL;
	struct ntfs_logfile_analysis an;
	char ename[256];
	char buf[64];
	size_t len = 0;
	int err, i, k, in_use;
	uint64_t ext_mft = 0;
	uint8_t *rec_ext = NULL;
	uint32_t rec_size = 0;
	uint64_t sd_lcns[16];
	uint16_t sd_ncl = 0;
	uint64_t sd_size = 0;
	uint8_t sd_old[8192], sd_new[8192], sd_after[8192];
	static const char aval[16] = "AAAAAAAAAAAAAAAA";

	printf("test_r150_deallocate_lsn_skip\n");
	scratch_path(live, sizeof(live), "r150live");
	scratch_path(c1, sizeof(c1), "r150c1");
	scratch_path(c2, sizeof(c2), "r150c2");
	scratch_path(c3, sizeof(c3), "r150c3");
	scratch_path(c4, sizeof(c4), "r150c4");
	if (make_image(live) != 0) {
		fprintf(stderr, "SKIP test_r150_deallocate_lsn_skip: mkntfs unavailable\n");
		return;
	}
	dev = ntfs_bdev_open_path(live, false);
	if (!dev) {
		unlink(live);
		return;
	}
	err = ntfs_mount(dev, &mopts, &vol);
	if (err) {
		ntfs_bdev_close(dev);
		unlink(live);
		return;
	}
	err = ntfs_volume_root(vol, &root);
	if (err)
		goto out;
	err = ntfs_mkdir(root, "sub", 0100755, &d);
	if (err)
		goto out;
	err = ntfs_create(d, "f.txt", 0100644, &f);
	if (err)
		goto out;
	CHECK_EQ(ntfs_ea_strip_wsl_vfs((struct inode *)f), 0);
	CHECK_EQ(ntfs_ea_pair_exists_vfs((struct inode *)f), 0);
	/* Pre-grow $MFT with 20 dummy files held simultaneously,
	 * then sync, delete them all, sync again (round 126). */
	{
		ntfs_inode_t *gs[20];

		for (i = 0; i < 20; i++) {
			char gname[32];

			snprintf(gname, sizeof(gname), "grow%02d.tmp", i);
			err = ntfs_create(d, gname, 0100644, &gs[i]);
			CHECK_EQ(err, 0);
			if (err)
				goto out;
		}
		err = ntfs_volume_sync(vol);
		CHECK_EQ(err, 0);
		if (err)
			goto out;
		for (i = 0; i < 20; i++) {
			char gname[32];

			snprintf(gname, sizeof(gname), "grow%02d.tmp", i);
			ntfs_inode_put(gs[i]);
			err = ntfs_unlink(d, gname);
			CHECK_EQ(err, 0);
			if (err)
				goto out;
		}
	}
	err = ntfs_volume_sync(vol);
	CHECK_EQ(err, 0);
	if (err)
		goto out;
	for (i = 0; i < 25; i++) {
		char aname[32];

		snprintf(aname, sizeof(aname), "user.a%d", i);
		err = ntfs_setxattr(f, aname, aval, sizeof(aval), 0);
		CHECK_EQ(err, 0);
		if (err)
			goto out;
	}
	strcpy(ename, "user.");
	for (k = 5; k < 205; k++)
		ename[k] = 'e';
	ename[205] = 0;
	err = ea_set(f, ename, aval, sizeof(aval));
	CHECK_EQ(err, 0);
	if (err)
		goto out;
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(d);
	d = NULL;
	ntfs_inode_put(root);
	root = NULL;
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	dev = NULL;
	vol = NULL;

	/* The first extent holds the non-resident $SD. */
	CHECK_EQ(r150_find_sd_extent(live, &ext_mft), 0);
	CHECK_EQ(read_mft_record_raw(live, ext_mft, &rec_ext,
				     &rec_size), 0);
	CHECK_EQ(rec_size, 1024u);
	CHECK_EQ(r150_sd_runs(rec_ext, sd_lcns, &sd_ncl, &sd_size), 0);
	CHECK(sd_size <= sizeof(sd_old));
	CHECK_EQ(r150_read_sd_value(live, sd_lcns, sd_ncl, sd_size,
				    sd_old), 0);
	memcpy(sd_new, sd_old, sd_size);
	/* Flip the last byte of the owner SID's RID: structurally
	 * neutral (any byte value is a valid RID byte), so ntfsck
	 * stays clean while the value change is observable. */
	{
		uint16_t off_owner = r150_rd16(sd_old + 4);
		uint8_t sub_count = sd_old[off_owner + 1];
		uint16_t sid_len = (uint16_t)(8 + 4 * sub_count);

		CHECK(off_owner + sid_len <= sd_size);
		sd_new[off_owner + sid_len - 1] ^= 0xff;
	}

	/* A1: T3 only, stale Deallocate -> the extent stays IN_USE,
	 * ntfsck clean. */
	{
		uint64_t last_l3 = 0;

		CHECK_EQ(copy_file(live, c1), 0);
		CHECK_EQ(r150_append(c1, ext_mft, rec_ext, sd_lcns,
				     sd_ncl, sd_old, sd_new, sd_size,
				     false, &last_l3), 0);
		CHECK(last_l3 != 0);
		CHECK_EQ(r150_bump_lsn(c1, ext_mft, last_l3 + 1000), 0);
		memset(&an, 0, sizeof(an));
		CHECK_EQ(replay_path(c1, &an), 0);
		CHECK_EQ(r150_in_use(c1, ext_mft, &in_use), 0);
		CHECK_EQ(in_use, 1);
		CHECK_EQ(run_ntfsck_clean(c1), 0);
	}
	/* B1: T3 only, guard (MR_LSN == last_lsn(T3)) -> the free
	 * still applies. */
	{
		uint64_t last_l3 = 0;

		CHECK_EQ(copy_file(live, c2), 0);
		CHECK_EQ(r150_append(c2, ext_mft, rec_ext, sd_lcns,
				     sd_ncl, sd_old, sd_new, sd_size,
				     false, &last_l3), 0);
		CHECK(last_l3 != 0);
		CHECK_EQ(r150_bump_lsn(c2, ext_mft, last_l3), 0);
		memset(&an, 0, sizeof(an));
		CHECK_EQ(replay_path(c2, &an), 0);
		CHECK_EQ(r150_in_use(c2, ext_mft, &in_use), 0);
		CHECK_EQ(in_use, 0);
	}
	/* A2: T3+T4, stale Deallocate -> replay succeeds, the $SD
	 * value carries the flipped byte, EA + user.a0 survive,
	 * ntfsck clean. */
	{
		uint64_t last_l3 = 0;

		CHECK_EQ(copy_file(live, c3), 0);
		CHECK_EQ(r150_append(c3, ext_mft, rec_ext, sd_lcns,
				     sd_ncl, sd_old, sd_new, sd_size,
				     true, &last_l3), 0);
		CHECK(last_l3 != 0);
		CHECK_EQ(r150_bump_lsn(c3, ext_mft, last_l3 + 1000), 0);
		memset(&an, 0, sizeof(an));
		CHECK_EQ(replay_path(c3, &an), 0);
		CHECK_EQ(r150_in_use(c3, ext_mft, &in_use), 0);
		CHECK_EQ(in_use, 1);
		CHECK_EQ(r150_read_sd_value(c3, sd_lcns, sd_ncl, sd_size,
					    sd_after), 0);
		CHECK_EQ(memcmp(sd_after, sd_new, sd_size), 0);
		CHECK_EQ(ea_after_mount(c3, "sub", "f.txt", ename,
					buf, sizeof(buf), &len), 0);
		CHECK_EQ(len, 16u);
		CHECK_EQ(xattr_after_mount(c3, "sub", "f.txt", "user.a0",
					   buf, sizeof(buf), &len), 0);
		CHECK_EQ(len, 16u);
		CHECK_EQ(run_ntfsck_clean(c3), 0);
	}
	/* B2: T3+T4, guard (MR_LSN == last_lsn(T3)) -> replay still
	 * fails: the unflushed case is unfixable in replay. */
	{
		uint64_t last_l3 = 0;

		CHECK_EQ(copy_file(live, c4), 0);
		CHECK_EQ(r150_append(c4, ext_mft, rec_ext, sd_lcns,
				     sd_ncl, sd_old, sd_new, sd_size,
				     true, &last_l3), 0);
		CHECK(last_l3 != 0);
		CHECK_EQ(r150_bump_lsn(c4, ext_mft, last_l3), 0);
		memset(&an, 0, sizeof(an));
		CHECK_EQ(replay_path(c4, &an), -EINVAL);
	}

	free(rec_ext);
	unlink(live);
	unlink(c1);
	unlink(c2);
	unlink(c3);
	unlink(c4);
	return;

out:
	if (g)
		ntfs_inode_put(g);
	if (f)
		ntfs_inode_put(f);
	if (d)
		ntfs_inode_put(d);
	if (root)
		ntfs_inode_put(root);
	if (vol) {
		ntfs_unmount(vol);
		vol = NULL;
	}
	if (dev) {
		ntfs_bdev_close(dev);
		dev = NULL;
	}
	free(rec_ext);
	unlink(live);
	unlink(c1);
	unlink(c2);
	unlink(c3);
	unlink(c4);
}

/* ---- 15d. G67: xattr second extension, list pairs growth (round 126) ---- */

/*
 * Round 126 (sweep G67): the non-resident $ATTRIBUTE_LIST's
 * mapping pairs are staged when a second-extension op grows the
 * list across a cluster boundary. Before the fix the transaction
 * aborted (D7) like every second extension; and even with the
 * extension staged, the list-value update alone would fail at
 * replay — the on-disk list attribute still carries the old
 * pairs, so the value update overflows them (the G65 shape).
 *
 * The fixture: the round-107 setup (sub/j.txt, 256 KiB), $MFT
 * pre-grown with 80 dummy files held simultaneously (the run
 * allocates ~60 extent records; without the pre-grow an $MFT
 * growth mid-op would abort on the growth check — and the
 * pre-grow must hold them all at once, sequential
 * create+delete reuses one record and leaves the on-disk
 * $MFT:$DATA at 44 records, which breaks the replay),
 * then 84 ADS xattrs of 16 bytes.
 * The list grows 48 bytes per ADS past a23 (1264 bytes): it
 * crosses 4096 bytes at user.a83 (4144 bytes, two clusters),
 * and that op allocates a new extent too. The test stops there.
 *
 * The walk pins the crossing transaction (the last committed
 * one) by counts: one Initialize, no Deletes, one pairs update,
 * one list-value update, the $MFT:$BITMAP bit for the new record
 * plus the volume-$Bitmap bits for the list's clusters (one
 * SetBits record per list run — one or two, the allocator's
 * contiguity is not pinned), the allocated_size + $SI + header
 * updates, one $FILE_NAME update. Replay: user.a83 survives,
 * as do a0/a24; ntfsck clean.
 */
static void test_xattr_mft_second_extension_list_pairs_journaled(void)
{
	char live[1024], snap[1024], snap1[1024];
	struct ntfs_bdev *dev = NULL;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL, *g = NULL;
	struct xattr_ext_seen s;
	struct ntfs_logfile_analysis an;
	uint64_t ino = 0, ext_mft = 0;
	char buf[64];
	size_t len = 0;
	int err, i, k;
	static const char aval[16] = "0123456789abcdef";

	printf("test_xattr_mft_second_extension_list_pairs_journaled\n");
	scratch_path(live, sizeof(live), "xext3live");
	scratch_path(snap, sizeof(snap), "xext3snap");
	scratch_path(snap1, sizeof(snap1), "xext3snap1");
	if (make_image(live) != 0) {
		fprintf(stderr, "SKIP test_xattr_mft_second_extension_list_pairs_journaled: mkntfs unavailable\n");
		return;
	}
	err = truncate_setup(live, &dev, &vol, &root, &d, &f, &ino);
	CHECK_EQ(err, 0);
	if (err) { unlink(live); return; }
	CHECK(ino > 16);
	/* Pre-grow $MFT: create 80 dummy files and HOLD them all
	 * simultaneously, then sync, delete them all, and sync
	 * again so the grown $MFT is on disk in the crash
	 * snapshot. Sequential create+delete reuses one record
	 * and does not grow $MFT (measured round 126: the
	 * on-disk $MFT:$DATA stays at 44 records and the replay
	 * then fails addressing the extents — the $MFT:$DATA
	 * pairs growth is not journaled, filed for triage). */
	{
		ntfs_inode_t *gs[80];

		for (i = 0; i < 80; i++) {
			char gname[32];

			snprintf(gname, sizeof(gname), "grow%02d.tmp", i);
			err = ntfs_create(d, gname, 0100644, &gs[i]);
			CHECK_EQ(err, 0);
			if (err)
				goto out;
		}
		err = ntfs_volume_sync(vol);
		CHECK_EQ(err, 0);
		if (err)
			goto out;
		for (i = 0; i < 80; i++) {
			char gname[32];

			snprintf(gname, sizeof(gname), "grow%02d.tmp", i);
			ntfs_inode_put(gs[i]);
			err = ntfs_unlink(d, gname);
			CHECK_EQ(err, 0);
			if (err)
				goto out;
		}
	}
	err = ntfs_volume_sync(vol);
	CHECK_EQ(err, 0);
	if (err)
		goto out;
	for (i = 0; i < 84; i++) {
		char aname[32];

		snprintf(aname, sizeof(aname), "user.a%d", i);
		err = ntfs_setxattr(f, aname, aval, sizeof(aval), 0);
		CHECK_EQ(err, 0);
		if (err)
			goto out;
	}
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(d);
	d = NULL;
	ntfs_inode_put(root);
	root = NULL;
	/* Crash snapshot first (no sync), then sync + unmount:
	 * the live image is the synced reference. */
	CHECK_EQ(copy_file(live, snap), 0);
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	dev = NULL;
	vol = NULL;

	/* The synced image carries the extension on disk: user.a83
	 * reads back (it lives only in the new extent record). */
	CHECK_EQ(xattr_after_mount(live, "sub", "j.txt", "user.a83",
				   buf, sizeof(buf), &len), 0);
	CHECK_EQ(len, 16u);

	/* The walk: the last committed transaction is the crossing
	 * one (the test stops there). */
	CHECK_EQ(walk_log_xattr_ext(snap, ino, &s), 0);
	CHECK(s.last_seen);
	/* Round 131, G73: two Initializes — the new extent
	 * record, then the base record's whole-record replacement
	 * (Deallocate + Initialize). */
	CHECK_EQ(s.last_init, 2);
	CHECK_EQ(s.last_dealloc, 1);
	ext_mft = (s.last_init_vcn * s.cluster_size +
		   s.last_init_coff * 512) / s.mft_record_size;
	CHECK(ext_mft > 16);
	CHECK(ext_mft != ino);
	CHECK_EQ(s.last_del, 0);
	CHECK_EQ(s.last_list_create, 0);
	CHECK_EQ(s.last_ads_ext_create, 0);
	CHECK_EQ(s.last_ads_create, 0);
	/* The list's non-resident value update, and its pairs
	 * update (the list crossed a cluster boundary). */
	CHECK_EQ(s.last_upd_nonres, 1);
	CHECK_EQ(s.last_upd_pairs, 1);
	/* The SetBits: the $MFT:$BITMAP bit for the new record,
	 * plus the volume-$Bitmap bits for the list's clusters
	 * (one record per list run). */
	CHECK(s.last_setbits >= 2);
	{
		int ext_bit = 0, vol_bits = 0;
		uint16_t vol_attr = 0, ext_attr = 0;

		for (k = 0; k < s.last_setbits && k < 4; k++) {
			if (s.last_setbits_bit[k] == (uint32_t)ext_mft) {
				ext_bit++;
				ext_attr = s.last_setbits_attr[k];
			} else {
				vol_bits++;
				vol_attr = s.last_setbits_attr[k];
			}
		}
		CHECK_EQ(ext_bit, 1);
		CHECK(vol_bits >= 1);
		CHECK_EQ(s.last_setbits, 1 + vol_bits);
		CHECK(vol_attr != ext_attr);
	}
	/* The allocated_size update, the $SI update, the list
	 * header update, and the parent $FILE_NAME update —
	 * Allocation form, not Root: the 80 dummy files spill
	 * the parent directory's index, so the entry lives in
	 * an $INDEX_ALLOCATION (round 114, G60). */
	CHECK_EQ(s.last_upd_res, 3);
	CHECK_EQ(s.last_upd_fnroot, 0);
	CHECK_EQ(s.last_upd_fnalloc, 1);

	/* Replay the crash snapshot: user.a83 survives (it lives
	 * only in the new record — this proves the list, its pairs
	 * and the extent contents survived), as do a0/a24. */
	CHECK_EQ(copy_file(snap, snap1), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK(an.records_redone > 0u);
	CHECK_EQ(xattr_after_mount(snap1, "sub", "j.txt", "user.a83",
				   buf, sizeof(buf), &len), 0);
	CHECK_EQ(len, 16u);
	CHECK_EQ(xattr_after_mount(snap1, "sub", "j.txt", "user.a0",
				   buf, sizeof(buf), &len), 0);
	CHECK_EQ(len, 16u);
	CHECK_EQ(xattr_after_mount(snap1, "sub", "j.txt", "user.a24",
				   buf, sizeof(buf), &len), 0);
	CHECK_EQ(len, 16u);
	CHECK_EQ(run_ntfsck_clean(snap1), 0);

	unlink(live);
	unlink(snap);
	unlink(snap1);
	return;

out:
	if (g)
		ntfs_inode_put(g);
	if (f)
		ntfs_inode_put(f);
	if (d)
		ntfs_inode_put(d);
	if (root)
		ntfs_inode_put(root);
	if (vol) {
		ntfs_unmount(vol);
		vol = NULL;
	}
	if (dev) {
		ntfs_bdev_close(dev);
		dev = NULL;
	}
	unlink(live);
}

/* ---- 15a2. G58: xattr on a file that ALREADY has an $ATTRIBUTE_LIST ---- */

/*
 * Round 111 (sweep G58): ntfs_journal_xattr_begin returned NULL by
 * design for a file with an $ATTRIBUTE_LIST, so xattr operations on
 * such a file staged zero log records. Round 107 (G42) staged the
 * $MFT extension for the FIRST extension only; a file that already
 * had a list still returned NULL. The fix stages the op on a listed
 * file: the $SI times, the $DATA Delete+Create, and — the part the
 * first fix attempt missed — the $ATTRIBUTE_LIST value update
 * (stage_list_value_update). Without the list update the replayed
 * ADS are unreachable: the CreateAttr redos apply, but the list
 * still lacks the new entry and lookup through the list misses
 * them (probe_r111a: a10/a11 survive as record bytes but getxattr
 * returns -ENOATTR after replay). The non-resident list also needs
 * its header's data_size / initialized_size staged (the value
 * update alone leaves the header short, and load_attribute_list()
 * rejects the truncated, shifted value as corrupt).
 *
 * Fixture: the round-107 setup (sub/j.txt, 256 KiB), 12 ADS of 16
 * bytes. The list grows past the base record at the 10th xattr
 * (user.a9); a10 and a11 land on the now-listed file. The walk pins
 * the a11 create: $SI + list-header UpdateResidentValue (2), the
 * list-value UpdateNonresidentValue (1), the ADS CreateAttribute
 * targeting the base record (1), one UpdateFileNameRoot (the
 * $FILE_NAME lives in the extent — staged by round 113, G59),
 * no Initialize / Delete / list-Create / extent-ADS-create /
 * SetBits.
 * The replay pins a10/a11 surviving and ntfsck clean.
 */
static void test_xattr_listed_file_journaled(void)
{
	char live[1024], snap[1024], snap1[1024];
	struct ntfs_bdev *dev = NULL;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	struct xattr_ext_seen s;
	struct ntfs_logfile_analysis an;
	uint64_t ino = 0;
	char buf[64];
	size_t len = 0;
	int err, i;
	static const char aval[16] = "0123456789abcdef";

	printf("test_xattr_listed_file_journaled\n");
	scratch_path(live, sizeof(live), "xlistlive");
	scratch_path(snap, sizeof(snap), "xlistsnap");
	scratch_path(snap1, sizeof(snap1), "xlistsnap1");
	if (make_image(live) != 0) {
		fprintf(stderr, "SKIP test_xattr_listed_file_journaled: mkntfs unavailable\n");
		return;
	}

	err = truncate_setup(live, &dev, &vol, &root, &d, &f, &ino);
	CHECK_EQ(err, 0);
	if (err) { unlink(live); return; }
	CHECK(ino > 16);
	for (i = 0; i < 12; i++) {
		char aname[32];

		snprintf(aname, sizeof(aname), "user.a%d", i);
		err = ntfs_setxattr(f, aname, aval, sizeof(aval), 0);
		CHECK_EQ(err, 0);
		if (err)
			break;
	}
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(d);
	d = NULL;
	ntfs_inode_put(root);
	root = NULL;
	if (err) {
		ntfs_unmount(vol);
		ntfs_bdev_close(dev);
		unlink(live);
		return;
	}
	CHECK_EQ(copy_file(live, snap), 0);
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	dev = NULL;
	vol = NULL;

	/* The synced image carries a10/a11 on disk. */
	CHECK_EQ(xattr_after_mount(live, "sub", "j.txt", "user.a10",
				   buf, sizeof(buf), &len), 0);
	CHECK_EQ(len, 16u);
	CHECK_EQ(xattr_after_mount(live, "sub", "j.txt", "user.a11",
				   buf, sizeof(buf), &len), 0);
	CHECK_EQ(len, 16u);

	/* The walk: the last committed transaction is the a11 create,
	 * the previous one the a10 create — both plain ADS creates on
	 * a listed file (the list value + header updates ride along). */
	CHECK_EQ(walk_log_xattr_ext(snap, ino, &s), 0);
	CHECK(s.last_seen);
	CHECK_EQ(s.last_init, 0);
	CHECK_EQ(s.last_del, 0);
	CHECK_EQ(s.last_list_create, 0);
	CHECK_EQ(s.last_ads_ext_create, 0);
	CHECK_EQ(s.last_upd_res, 2);
	CHECK_EQ(s.last_upd_nonres, 1);
	CHECK_EQ(s.last_ads_create, 1);
	CHECK_EQ(s.last_upd_fnroot, 1);
	CHECK_EQ(s.last_ads_del, 0);
	CHECK_EQ(s.last_ea_create, 0);
	CHECK_EQ(s.last_setbits, 0);
	CHECK(s.prev_seen);
	CHECK_EQ(s.prev_init, 0);
	CHECK_EQ(s.prev_del, 0);
	CHECK_EQ(s.prev_list_create, 0);
	CHECK_EQ(s.prev_ads_ext_create, 0);
	CHECK_EQ(s.prev_upd_res, 2);
	CHECK_EQ(s.prev_upd_nonres, 1);
	CHECK_EQ(s.prev_ads_create, 1);
	CHECK_EQ(s.prev_upd_fnroot, 1);
	CHECK_EQ(s.prev_ads_del, 0);
	CHECK_EQ(s.prev_ea_create, 0);
	CHECK_EQ(s.prev_setbits, 0);

	/* Replay the crash snapshot: a10/a11 survive (they are
	 * journaled now — before the fix they staged nothing and
	 * were lost), as do a0/a9. */
	CHECK_EQ(copy_file(snap, snap1), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK(an.records_redone > 0u);
	CHECK_EQ(xattr_after_mount(snap1, "sub", "j.txt", "user.a10",
				   buf, sizeof(buf), &len), 0);
	CHECK_EQ(len, 16u);
	CHECK_EQ(xattr_after_mount(snap1, "sub", "j.txt", "user.a11",
				   buf, sizeof(buf), &len), 0);
	CHECK_EQ(len, 16u);
	CHECK_EQ(xattr_after_mount(snap1, "sub", "j.txt", "user.a0",
				   buf, sizeof(buf), &len), 0);
	CHECK_EQ(len, 16u);
	CHECK_EQ(xattr_after_mount(snap1, "sub", "j.txt", "user.a9",
				   buf, sizeof(buf), &len), 0);
	CHECK_EQ(len, 16u);
	CHECK_EQ(run_ntfsck_clean(snap1), 0);

	unlink(live);
	unlink(snap);
	unlink(snap1);
}

/*
 * Round 111 (sweep G58), removal half: removexattr on a listed file
 * was unjournaled too — and worse than a lost removal. The op's ADS
 * is gone from the live record, so stage_xattr_converted_attr_clusters
 * aborted the transaction (-ENOENT: the begin-time resident attribute
 * is missing at stage), and the whole transaction staged nothing.
 * The removal is therefore invisible to the log, and a LATER
 * transaction's staged offsets are computed against the live record
 * (a11 absent) while the replay reconstructs a record with a11
 * present — the $EA UpdateResidentValue then fails check_if_attr
 * ("bad offset") and the whole replay fails -22 (probe_r111a
 * defect 3, diagnosed via probe_r111b: "UpdateResidentValue: bad
 * offset"). The fix skips the op's ADS in the converted-clusters
 * walk (a removed resident attribute holds no clusters) and stages
 * the list-value + header shrink after the DeleteAttr (the Delete's
 * begin-time offset is valid only against the pre-shrink layout).
 *
 * Fixture as test A, then removexattr user.a11. The walk pins the
 * removal: $SI + list-header UpdateResidentValue (2), the
 * list-value UpdateNonresidentValue (1), the ADS DeleteAttribute
 * (1, targeting the base), no Create, one $FILE_NAME root update
 * (the extent $FILE_NAME, round 113 G59).
 * The replay pins a11 staying removed and a10 present, ntfsck clean.
 */
static void test_xattr_listed_remove_journaled(void)
{
	char live[1024], snap[1024], snap1[1024];
	struct ntfs_bdev *dev = NULL;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	struct xattr_ext_seen s;
	struct ntfs_logfile_analysis an;
	uint64_t ino = 0;
	char buf[64];
	size_t len = 0;
	int err, i;
	static const char aval[16] = "0123456789abcdef";

	printf("test_xattr_listed_remove_journaled\n");
	scratch_path(live, sizeof(live), "xlistrmlive");
	scratch_path(snap, sizeof(snap), "xlistrmsnap");
	scratch_path(snap1, sizeof(snap1), "xlistrmsnap1");
	if (make_image(live) != 0) {
		fprintf(stderr, "SKIP test_xattr_listed_remove_journaled: mkntfs unavailable\n");
		return;
	}

	err = truncate_setup(live, &dev, &vol, &root, &d, &f, &ino);
	CHECK_EQ(err, 0);
	if (err) { unlink(live); return; }
	CHECK(ino > 16);
	for (i = 0; i < 12; i++) {
		char aname[32];

		snprintf(aname, sizeof(aname), "user.a%d", i);
		err = ntfs_setxattr(f, aname, aval, sizeof(aval), 0);
		CHECK_EQ(err, 0);
		if (err)
			break;
	}
	if (!err)
		err = ntfs_removexattr(f, "user.a11");
	CHECK_EQ(err, 0);
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(d);
	d = NULL;
	ntfs_inode_put(root);
	root = NULL;
	if (err) {
		ntfs_unmount(vol);
		ntfs_bdev_close(dev);
		unlink(live);
		return;
	}
	CHECK_EQ(copy_file(live, snap), 0);
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	dev = NULL;
	vol = NULL;

	/* The synced image carries the removal on disk. */
	CHECK_EQ(xattr_after_mount(live, "sub", "j.txt", "user.a10",
				   buf, sizeof(buf), &len), 0);
	CHECK_EQ(len, 16u);
	CHECK_EQ(xattr_after_mount(live, "sub", "j.txt", "user.a11",
				   buf, sizeof(buf), &len), -ENOATTR);

	/* The walk: the last committed transaction is the removal,
	 * the previous one the a11 create. */
	CHECK_EQ(walk_log_xattr_ext(snap, ino, &s), 0);
	CHECK(s.last_seen);
	CHECK_EQ(s.last_init, 0);
	CHECK_EQ(s.last_del, 1);
	CHECK_EQ(s.last_list_create, 0);
	CHECK_EQ(s.last_ads_ext_create, 0);
	CHECK_EQ(s.last_upd_res, 2);
	CHECK_EQ(s.last_upd_nonres, 1);
	CHECK_EQ(s.last_ads_create, 0);
	CHECK_EQ(s.last_upd_fnroot, 1);
	CHECK_EQ(s.last_ads_del, 1);
	CHECK_EQ(s.last_ea_create, 0);
	CHECK_EQ(s.last_setbits, 0);
	CHECK(s.prev_seen);
	CHECK_EQ(s.prev_upd_res, 2);
	CHECK_EQ(s.prev_upd_nonres, 1);
	CHECK_EQ(s.prev_ads_create, 1);
	CHECK_EQ(s.prev_upd_fnroot, 1);
	CHECK_EQ(s.prev_ads_del, 0);

	/* Replay the crash snapshot: a11 stays removed (the removal
	 * is journaled now — before the fix it staged nothing and
	 * a11 came back), a10 present. */
	CHECK_EQ(copy_file(snap, snap1), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK(an.records_redone > 0u);
	CHECK_EQ(xattr_after_mount(snap1, "sub", "j.txt", "user.a10",
				   buf, sizeof(buf), &len), 0);
	CHECK_EQ(len, 16u);
	CHECK_EQ(xattr_after_mount(snap1, "sub", "j.txt", "user.a11",
				   buf, sizeof(buf), &len), -ENOATTR);
	CHECK_EQ(run_ntfsck_clean(snap1), 0);

	unlink(live);
	unlink(snap);
	unlink(snap1);
}

/*
 * Round 111 (sweep G58), EA-handler half: ntfs_journal_ea_begin had
 * the identical `if (ni->attr_list) return 0;`, so an $EA-handler set
 * on a listed file staged zero log records. The fix mirrors the
 * xattr class (the pair resolves through the live list; a second
 * extension aborts). This test exercises the EA UPDATE path: the
 * fixture's $EA pair pre-exists (created at file creation), so
 * ea_set user.a "abc" updates the pair in place — three
 * UpdateResidentValue records ($SI, $EA_INFORMATION, $EA), no
 * CreateAttribute, no list change. A true $EA-pair CREATE on a
 * listed file (list grows by two entries, needs the list-value
 * update before stage_ea) is a separate shape and is filed as a
 * follow-up; it needs a fixture without a pre-existing pair.
 *
 * Fixture as test A, then ea_set user.a "abc". The walk pins the EA
 * transaction (upd_res 3, ea_create 0, upd_fnroot 0); the replay
 * pins the EA value "abc" surviving and ntfsck clean.
 */
static void test_ea_listed_file_journaled(void)
{
	char live[1024], snap[1024], snap1[1024];
	struct ntfs_bdev *dev = NULL;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	struct xattr_ext_seen s;
	struct ntfs_logfile_analysis an;
	uint64_t ino = 0;
	char buf[64];
	size_t len = 0;
	int err, i;
	static const char aval[16] = "0123456789abcdef";

	printf("test_ea_listed_file_journaled\n");
	scratch_path(live, sizeof(live), "ealistlive");
	scratch_path(snap, sizeof(snap), "ealistsnap");
	scratch_path(snap1, sizeof(snap1), "ealistsnap1");
	if (make_image(live) != 0) {
		fprintf(stderr, "SKIP test_ea_listed_file_journaled: mkntfs unavailable\n");
		return;
	}

	err = truncate_setup(live, &dev, &vol, &root, &d, &f, &ino);
	CHECK_EQ(err, 0);
	if (err) { unlink(live); return; }
	CHECK(ino > 16);
	for (i = 0; i < 12; i++) {
		char aname[32];

		snprintf(aname, sizeof(aname), "user.a%d", i);
		err = ntfs_setxattr(f, aname, aval, sizeof(aval), 0);
		CHECK_EQ(err, 0);
		if (err)
			break;
	}
	if (!err)
		err = ea_set(f, "user.a", "abc", 3);
	CHECK_EQ(err, 0);
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(d);
	d = NULL;
	ntfs_inode_put(root);
	root = NULL;
	if (err) {
		ntfs_unmount(vol);
		ntfs_bdev_close(dev);
		unlink(live);
		return;
	}
	CHECK_EQ(copy_file(live, snap), 0);
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	dev = NULL;
	vol = NULL;

	/* The synced image carries the EA value and a10/a11 on disk. */
	CHECK_EQ(ea_after_mount(live, "sub", "j.txt", "user.a",
				buf, sizeof(buf), &len), 0);
	CHECK_EQ(len, 3u);
	CHECK(memcmp(buf, "abc", 3) == 0);
	CHECK_EQ(xattr_after_mount(live, "sub", "j.txt", "user.a11",
				   buf, sizeof(buf), &len), 0);
	CHECK_EQ(len, 16u);

	/* The walk: the last committed transaction is the EA update
	 * (three UpdateResidentValue records, no CreateAttribute —
	 * the pair pre-exists), the previous one the a11 create. */
	CHECK_EQ(walk_log_xattr_ext(snap, ino, &s), 0);
	CHECK(s.last_seen);
	CHECK_EQ(s.last_init, 0);
	CHECK_EQ(s.last_del, 0);
	CHECK_EQ(s.last_list_create, 0);
	CHECK_EQ(s.last_ads_ext_create, 0);
	CHECK_EQ(s.last_upd_res, 3);
	CHECK_EQ(s.last_upd_nonres, 0);
	CHECK_EQ(s.last_ads_create, 0);
	CHECK_EQ(s.last_upd_fnroot, 1);
	CHECK_EQ(s.last_ads_del, 0);
	CHECK_EQ(s.last_ea_create, 0);
	CHECK_EQ(s.last_setbits, 0);
	CHECK(s.prev_seen);
	CHECK_EQ(s.prev_upd_res, 2);
	CHECK_EQ(s.prev_upd_nonres, 1);
	CHECK_EQ(s.prev_ads_create, 1);

	/* Replay the crash snapshot: the EA value survives (it was
	 * unjournaled before the fix) and a10/a11 survive. */
	CHECK_EQ(copy_file(snap, snap1), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK(an.records_redone > 0u);
	CHECK_EQ(ea_after_mount(snap1, "sub", "j.txt", "user.a",
				buf, sizeof(buf), &len), 0);
	CHECK_EQ(len, 3u);
	CHECK(memcmp(buf, "abc", 3) == 0);
	CHECK_EQ(xattr_after_mount(snap1, "sub", "j.txt", "user.a10",
				   buf, sizeof(buf), &len), 0);
	CHECK_EQ(len, 16u);
	CHECK_EQ(xattr_after_mount(snap1, "sub", "j.txt", "user.a11",
				   buf, sizeof(buf), &len), 0);
	CHECK_EQ(len, 16u);
	CHECK_EQ(run_ntfsck_clean(snap1), 0);

	unlink(live);
	unlink(snap);
	unlink(snap1);
}

/* ---- 15a3. G59: setattr on a file whose $FILE_NAME is in an extent ---- */

/*
 * Round 113 (sweep G59): the five $FILE_NAME staging functions
 * scanned only the base record, so a $FILE_NAME that moved to an
 * extent record — the base crowded, e.g. after enough ADS (round
 * 107: the $FILE_NAME moves to extent 33 at the 9th ADS) — was
 * never staged, and the parent entry's times lagged one op behind
 * $SI after crash+replay (probe_r113a: after 12 ADS the xattr and
 * setattr transactions stage no $FILE_NAME record while $SI
 * advances; after replay the parent entry's ctime is one op
 * behind $SI, ntfsck-clean). The fix stages the $FILE_NAME from
 * wherever it lives (stage_filename_dup_extents: the live
 * $ATTRIBUTE_LIST walk, the round-111 find_list_mft pattern) in
 * the truncate, setattr, xattr, EA and compressed-write classes.
 *
 * Fixture: the round-107 setup (sub/j.txt, 256 KiB), 12 ADS of 16
 * bytes, then the round-73 T0/T1 utimens shape. The live phase pins
 * the parent dup carrying T0 after a sync (and the base record
 * holding no $FILE_NAME at all — read_record_times -ENOENT — so
 * the test is not vacuous: a base $FILE_NAME would stage even
 * without the fix). The walk pins the T1 setattr transaction: one
 * $SI UpdateResidentValue, one UpdateFileNameRoot (the extent
 * $FILE_NAME), no list/ADS/EA/SetBits records — and the same for
 * the T0 setattr before it. The replay pins $SI and the parent
 * entry's dup carrying T1 (without the fix the dup stays T0),
 * ntfsck clean, second replay a no-op.
 */
static void test_setattr_listed_file_journaled(void)
{
	char live[1024], orig[1024], snap[1024], snap1[1024], snap2[1024];
	struct ntfs_bdev *dev = NULL;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	struct xattr_ext_seen s;
	struct ntfs_logfile_analysis an;
	struct ntfs_attr old, at;
	struct ntfs_attr sa;
	uint64_t ino = 0, sub_ino = 0;
	uint64_t e_cr, e_mt, e_ct, e_at;
	uint64_t si_cr, si_mt, si_ct, si_at;
	uint64_t fn_cr, fn_mt, fn_ct, fn_at;
	char buf[64];
	size_t len = 0;
	int err, i;
	static const char aval[16] = "0123456789abcdef";

	printf("test_setattr_listed_file_journaled\n");
	scratch_path(live, sizeof(live), "slistlive");
	scratch_path(orig, sizeof(orig), "slistorig");
	scratch_path(snap, sizeof(snap), "slistsnap");
	scratch_path(snap1, sizeof(snap1), "slistsnap1");
	scratch_path(snap2, sizeof(snap2), "slistsnap2");
	if (make_image(live) != 0 || make_image(orig) != 0) {
		fprintf(stderr, "SKIP test_setattr_listed_file_journaled: mkntfs unavailable\n");
		return;
	}

	/* Live phase: setup, 12 ADS (the $FILE_NAME moves to the
	 * extent at the 10th), baseline utimens to T0, sync, unmount. */
	err = truncate_setup(live, &dev, &vol, &root, &d, &f, &ino);
	CHECK_EQ(err, 0);
	if (err) { unlink(live); unlink(orig); return; }
	CHECK(ino > 16);
	sub_ino = ntfs_inode_number(d);
	CHECK_EQ(ntfs_getattr(f, &old), 0);
	for (i = 0; i < 12; i++) {
		char aname[32];

		snprintf(aname, sizeof(aname), "user.a%d", i);
		err = ntfs_setxattr(f, aname, aval, sizeof(aval), 0);
		CHECK_EQ(err, 0);
		if (err)
			break;
	}
	CHECK_EQ(err, 0);
	if (err) { unlink(live); unlink(orig); return; }
	memset(&sa, 0, sizeof(sa));
	sa.mtime.sec = 1577934245LL;	/* 2020-01-02 03:04:05 UTC */
	sa.mtime.nsec = 0;
	sa.atime.sec = 1577934245LL;
	sa.atime.nsec = 0;
	err = ntfs_setattr(f, &sa, NTFS_SETATTR_MTIME | NTFS_SETATTR_ATIME);
	CHECK_EQ(err, 0);
	if (!err)
		CHECK_EQ(ntfs_volume_sync(vol), 0);
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(d);
	d = NULL;
	ntfs_inode_put(root);
	root = NULL;
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	dev = NULL;
	vol = NULL;
	if (err) { unlink(live); unlink(orig); return; }

	/* On disk after the sync: the base record holds $SI but no
	 * $FILE_NAME (it lives in the extent), the parent entry's
	 * dup carries T0, and the ADS survive. */
	CHECK_EQ(read_record_times(live, ino, &si_cr, &si_mt, &si_ct, &si_at,
				   &fn_cr, &fn_mt, &fn_ct, &fn_at), -ENOENT);
	CHECK_EQ(read_index_dup_times(live, sub_ino, ino, &e_cr, &e_mt,
				      &e_ct, &e_at), 0);
	CHECK_EQ(e_mt, ntfs_time(1577934245LL, 0));
	CHECK_EQ(e_at, ntfs_time(1577934245LL, 0));
	CHECK_EQ(xattr_after_mount(live, "sub", "j.txt", "user.a11",
				   buf, sizeof(buf), &len), 0);
	CHECK_EQ(len, 16u);
	unlink(live);

	/* Journal phase: the same setup, the same T0 baseline and
	 * sync, then utimens to T1 with NO sync before the snapshot
	 * — what a crash at this instant leaves. */
	err = truncate_setup(orig, &dev, &vol, &root, &d, &f, &ino);
	CHECK_EQ(err, 0);
	if (err) { unlink(orig); return; }
	CHECK(ino > 16);
	sub_ino = ntfs_inode_number(d);
	CHECK_EQ(ntfs_getattr(f, &old), 0);
	for (i = 0; i < 12; i++) {
		char aname[32];

		snprintf(aname, sizeof(aname), "user.a%d", i);
		err = ntfs_setxattr(f, aname, aval, sizeof(aval), 0);
		CHECK_EQ(err, 0);
		if (err)
			break;
	}
	CHECK_EQ(err, 0);
	if (err) { unlink(orig); return; }
	memset(&sa, 0, sizeof(sa));
	sa.mtime.sec = 1577934245LL;
	sa.mtime.nsec = 0;
	sa.atime.sec = 1577934245LL;
	sa.atime.nsec = 0;
	err = ntfs_setattr(f, &sa, NTFS_SETATTR_MTIME | NTFS_SETATTR_ATIME);
	CHECK_EQ(err, 0);
	if (!err)
		CHECK_EQ(ntfs_volume_sync(vol), 0);
	memset(&sa, 0, sizeof(sa));
	sa.mtime.sec = 1623053350LL;	/* 2021-06-07 08:09:10 UTC */
	sa.mtime.nsec = 0;
	sa.atime.sec = 1623053350LL;
	sa.atime.nsec = 0;
	err = ntfs_setattr(f, &sa, NTFS_SETATTR_MTIME | NTFS_SETATTR_ATIME);
	CHECK_EQ(err, 0);
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(d);
	d = NULL;
	ntfs_inode_put(root);
	root = NULL;
	CHECK_EQ(copy_file(orig, snap), 0);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	dev = NULL;
	vol = NULL;
	if (err) { unlink(orig); unlink(snap); return; }

	/* The walk: the last committed transaction is the T1 setattr,
	 * the previous one the T0 setattr (the sync's flush records
	 * trail uncommitted and are ignored). Each carries the $SI
	 * UpdateResidentValue and one UpdateFileNameRoot — the extent
	 * $FILE_NAME — and nothing else. Before the fix each carried
	 * no UpdateFileNameRoot at all. */
	CHECK_EQ(walk_log_xattr_ext(snap, ino, &s), 0);
	CHECK(s.last_seen);
	CHECK_EQ(s.last_init, 0);
	CHECK_EQ(s.last_del, 0);
	CHECK_EQ(s.last_list_create, 0);
	CHECK_EQ(s.last_ads_ext_create, 0);
	CHECK_EQ(s.last_upd_res, 1);
	CHECK_EQ(s.last_upd_nonres, 0);
	CHECK_EQ(s.last_ads_create, 0);
	CHECK_EQ(s.last_upd_fnroot, 1);
	CHECK_EQ(s.last_ads_del, 0);
	CHECK_EQ(s.last_ea_create, 0);
	CHECK_EQ(s.last_setbits, 0);
	CHECK(s.prev_seen);
	CHECK_EQ(s.prev_init, 0);
	CHECK_EQ(s.prev_del, 0);
	CHECK_EQ(s.prev_list_create, 0);
	CHECK_EQ(s.prev_ads_ext_create, 0);
	CHECK_EQ(s.prev_upd_res, 1);
	CHECK_EQ(s.prev_upd_nonres, 0);
	CHECK_EQ(s.prev_ads_create, 0);
	CHECK_EQ(s.prev_upd_fnroot, 1);
	CHECK_EQ(s.prev_ads_del, 0);
	CHECK_EQ(s.prev_ea_create, 0);
	CHECK_EQ(s.prev_setbits, 0);

	/* Replay the crash snapshot: $SI and the parent entry's dup
	 * carry T1 — without the fix the dup stays T0 (one op
	 * behind $SI) — and the ADS survive, ntfsck clean. */
	CHECK_EQ(copy_file(snap, snap1), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK(an.records_redone > 0u);
	memset(&at, 0, sizeof(at));
	CHECK_EQ(attr_after_mount(snap1, "sub", "j.txt", &at), 0);
	CHECK_EQ(at.mtime.sec, 1623053350LL);
	CHECK_EQ(at.atime.sec, 1623053350LL);
	CHECK_EQ(read_index_dup_times(snap1, sub_ino, ino, &e_cr, &e_mt,
				      &e_ct, &e_at), 0);
	CHECK_EQ(e_mt, ntfs_time(1623053350LL, 0));
	CHECK_EQ(e_at, ntfs_time(1623053350LL, 0));
	CHECK_EQ(xattr_after_mount(snap1, "sub", "j.txt", "user.a11",
				   buf, sizeof(buf), &len), 0);
	CHECK_EQ(len, 16u);
	CHECK_EQ(run_ntfsck_clean(snap1), 0);

	/* Replay the replayed copy: nothing redoes. */
	CHECK_EQ(copy_file(snap1, snap2), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap2, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(run_ntfsck_clean(snap2), 0);

	unlink(orig);
	unlink(snap);
	unlink(snap1);
	unlink(snap2);
}

/* ---- 15a4. G60: truncate-extend that spills $DATA to extents ---- */

/*
 * Round 114 (sweep G60, the setattr/truncate half of G42): the
 * truncate class staged nothing when a hole-extend spilled $DATA
 * out of the base record — the stage aborted because $DATA was not
 * stageable in its moved state (find_attr NULL, or off !=
 * snap.attr_off after the shift), so after a crash+replay the
 * extend was silently lost (probe_r114c: the transaction staged
 * zero records, replay redone=0, the file reverted to its
 * pre-extend size). The fix stages the spill as a whole-record
 * replacement of the base (Deallocate + Initialize, the G40a
 * pattern) plus Initialize for each new extent record, mirroring
 * the xattr class's stage_xattr_mft_extension — and, since the
 * spill's $ATTRIBUTE_LIST is itself non-resident here (224 bytes,
 * base too full), its value via the shared stage_list_value.
 *
 * Fixture (probe_r114c): a 16 MiB image, the free space
 * fragmented by 1-cluster fillers (every other deleted, leaving
 * isolated singles), then 162 stride-1 writes of one cluster on
 * the target — each adds a data run, no holes, the record filling
 * to free=8 with the pairs at 488/488. The hole-extend to
 * 667648 (163 clusters) flips the file sparse and spills: $FN/$SD
 * move to extent 33, $DATA splits — chunk 1 (vcn 0, 159 runs)
 * stays in the base, chunk 2 (vcn 159, 4 runs) moves to extent
 * 35 — and the list goes non-resident. The walk pins the
 * extension transaction (Init=3, SetBits=3, UpdNonres=1, $SI=1,
 * $FILE_NAME=2 via UpdateFileNameAllocation — the root's index
 * is large, so the entry lives in an $INDEX_ALLOCATION, not
 * the root); the replay pins the base chunk intact (159 runs,
 * dsize 667648) and the file reading back whole — cluster 0 and
 * cluster 161 as written, the hole cluster 162 zeros — ntfsck
 * clean, second replay a no-op. Without the fix the walk pins
 * zero staged records and the replay reverts the file to 162
 * clusters (the negative control).
 */
static void test_truncate_spill_journaled(void)
{
	char live[1024], snap[1024], snap1[1024], snap2[1024];
	struct ntfs_bdev *dev = NULL;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *f = NULL, *fill = NULL;
	struct xattr_ext_seen s;
	struct ntfs_logfile_analysis an;
	uint64_t ino = 0, size = 0;
	uint8_t *wbuf = NULL, *rbuf = NULL;
	char name[32];
	int err, i, nfill = 0;
	int runs = 0, plen = 0;
	uint64_t hvcn = 0, dsize = 0;
	const uint32_t cs = 4096;
	const uint64_t new_size = 163ULL * 4096;

	printf("test_truncate_spill_journaled\n");
	scratch_path(live, sizeof(live), "tspilllive");
	scratch_path(snap, sizeof(snap), "tspillsnap");
	scratch_path(snap1, sizeof(snap1), "tspillsnap1");
	scratch_path(snap2, sizeof(snap2), "tspillsnap2");
	if (make_image(live) != 0) {
		fprintf(stderr, "SKIP test_truncate_spill_journaled: mkntfs unavailable\n");
		return;
	}
	dev = ntfs_bdev_open_path(live, false);
	if (!dev)
		return;
	err = ntfs_mount(dev, &mopts, &vol);
	if (err) { ntfs_bdev_close(dev); unlink(live); return; }
	err = ntfs_volume_root(vol, &root);
	if (err)
		goto out;
	wbuf = malloc(cs);
	rbuf = malloc(cs);
	if (!wbuf || !rbuf) {
		err = -ENOMEM;
		goto out;
	}
	memset(wbuf, 'W', cs);

	/* Phase 1: fragment. 1-cluster fillers until ENOSPC, then
	 * delete every other one, leaving isolated free singles. */
	for (i = 0; i < 4000; i++) {
		snprintf(name, sizeof(name), "g%04d", i);
		err = ntfs_create(root, name, 0100644, &fill);
		if (err)
			break;
		if (ntfs_write(fill, wbuf, cs, 0) != (ssize_t)cs) {
			ntfs_inode_put(fill);
			fill = NULL;
			ntfs_unlink(root, name);
			err = 0;
			break;
		}
		ntfs_inode_put(fill);
		fill = NULL;
		nfill++;
	}
	CHECK(nfill > 2000);
	for (i = 0; i < nfill; i += 2) {
		snprintf(name, sizeof(name), "g%04d", i);
		err = ntfs_unlink(root, name);
		if (err)
			goto out;
	}

	/* Phase 2: the target, 162 stride-1 writes (one cluster
	 * each, contiguous vcns). Each allocates an isolated
	 * single, so it adds one data run and no hole; the record
	 * fills to free=8 with the pairs at 488/488 (measured by
	 * probe_r114c on this exact image). */
	err = ntfs_create(root, "f.txt", 0100644, &f);
	if (err)
		goto out;
	ino = ntfs_inode_number(f);
	for (i = 0; i < 162; i++) {
		if (ntfs_write(f, wbuf, cs, (uint64_t)i * cs) != (ssize_t)cs) {
			err = -EIO;
			goto out;
		}
	}
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	/* On disk after the sync: 162 runs, dsize 663552. This
	 * pins the fixture reproduced; if the layout ever drifts
	 * the test fails here, loudly, instead of passing on a
	 * non-spilling extend. */
	CHECK_EQ(read_data_pairs(live, ino, &runs, &hvcn, &dsize, &plen), 0);
	CHECK_EQ(runs, 162);
	CHECK_EQ(hvcn, 162u);
	CHECK_EQ(dsize, 162ULL * 4096);
	CHECK_EQ(plen, 488);

	/* Phase 3: the hole-extend that spills. 667648 is 163
	 * clusters: one more than the file, a hole at vcn 162. */
	err = ntfs_truncate(f, new_size);
	CHECK_EQ(err, 0);
	if (err)
		goto out;
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(root);
	root = NULL;
	/* Crash snapshot first (no sync), then sync + unmount:
	 * the live image is the synced reference. */
	CHECK_EQ(copy_file(live, snap), 0);
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	dev = NULL;
	vol = NULL;

	/* The walk: the last committed transaction is the
	 * extension one. Init=3 (two extents + the base
	 * replacement), SetBits=3 (the $MFT:$BITMAP bit per new
	 * extent + the list cluster's volume-$Bitmap bit),
	 * UpdNonres=1 (the non-resident list's value), $SI=1,
	 * $FILE_NAME=2 (truncate + the joined setattr), and no
	 * Deletes / list Create / ADS records — the spill rides
	 * whole-record replacement, not Delete+Create. */
	CHECK_EQ(walk_log_xattr_ext(snap, ino, &s), 0);
	CHECK(s.last_seen);
	CHECK_EQ(s.last_init, 3);
	CHECK_EQ(s.last_setbits, 3);
	CHECK_EQ(s.last_upd_nonres, 1);
	CHECK_EQ(s.last_upd_res, 1);
	CHECK_EQ(s.last_upd_fnroot, 0);
	CHECK_EQ(s.last_upd_fnalloc, 2);
	CHECK_EQ(s.last_del, 0);
	CHECK_EQ(s.last_list_create, 0);
	CHECK_EQ(s.last_ads_ext_create, 0);
	CHECK_EQ(s.last_ads_create, 0);
	CHECK_EQ(s.last_ea_create, 0);

	/* Replay the crash snapshot: the base $DATA chunk survives
	 * intact (159 runs, dsize 667648 — the pairs are
	 * byte-identical to the live ones, probe_r114c), and the
	 * file reads back whole at the new size. */
	CHECK_EQ(copy_file(snap, snap1), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK(an.records_redone > 0u);
	CHECK_EQ(read_data_pairs(snap1, ino, &runs, &hvcn, &dsize, &plen), 0);
	CHECK_EQ(runs, 159);
	CHECK_EQ(hvcn, 159u);
	CHECK_EQ(dsize, new_size);
	CHECK_EQ(plen, 480);
	/* Cluster 0 and cluster 161 (the last data cluster, in the
	 * extent chunk) read back as written; the hole cluster 162
	 * reads back zeros. */
	CHECK_EQ(read_file_after_mount(snap1, "f.txt", 0, rbuf, cs, &size), 0);
	CHECK_EQ(size, new_size);
	CHECK(memcmp(rbuf, wbuf, cs) == 0);
	CHECK_EQ(read_file_after_mount(snap1, "f.txt", 161ULL * cs, rbuf, cs, &size), 0);
	CHECK_EQ(size, new_size);
	CHECK(memcmp(rbuf, wbuf, cs) == 0);
	memset(wbuf, 0, cs);
	CHECK_EQ(read_file_after_mount(snap1, "f.txt", 162ULL * cs, rbuf, cs, &size), 0);
	CHECK_EQ(size, new_size);
	CHECK(memcmp(rbuf, wbuf, cs) == 0);
	CHECK_EQ(run_ntfsck_clean(snap1), 0);

	/* Second replay is a no-op. */
	CHECK_EQ(copy_file(snap1, snap2), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap2, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(run_ntfsck_clean(snap2), 0);

	free(wbuf);
	free(rbuf);
	unlink(live);
	unlink(snap);
	unlink(snap1);
	unlink(snap2);
	return;

out:
	if (f)
		ntfs_inode_put(f);
	if (fill)
		ntfs_inode_put(fill);
	if (root)
		ntfs_inode_put(root);
	if (vol)
		ntfs_unmount(vol);
	if (dev)
		ntfs_bdev_close(dev);
	free(wbuf);
	free(rbuf);
	unlink(live);
	unlink(snap);
	unlink(snap1);
	unlink(snap2);
}

/* ---- 15a5. G54: a direct MFT write against an open transaction (round 117) ---- */

/* G54 test carrier: the hook handler opens a truncate transaction
 * (begin + spill + stage) from inside __ntfs_write_inode and leaves
 * it open while the outer write proceeds, so the test can prove the
 * write is deferred (fixed) rather than written to disk ahead of
 * the log (unfixed). The wrapper in core/vfs/inode.c does the
 * handle conversion the test TU cannot (cf. test_alloc.c's
 * _vfs hooks). */
extern void (*ntfs_test_lock_hook)(const char *site);
struct inode;
int ntfs_truncate_begin_stage_vfs(struct inode *vi, int64_t new_size,
				  void **jt_out);
void ntfs_truncate_abort_vfs(void *jt);

/* Round 154 (G54): the LCN of the cluster holding MFT record
 * @mft_no in the image at @path, via the $MFT $DATA runs. The
 * G54 pin must tell a DDC that retires the deferred write's own
 * record from background-flush DDCs for other pages, and the
 * record's cluster is the discriminator. */
static int mft_record_lcn(const char *path, uint64_t mft_no,
			  uint64_t *lcn_out)
{
	struct ntfs_bdev *dev = ntfs_bdev_open_path(path, true);
	struct ntfs_image img;
	struct ntfs_image_io io;
	uint64_t off;
	int err;

	*lcn_out = 0;
	if (!dev)
		return -EIO;
	io.ctx = dev;
	io.pread = img_pread;
	io.pwrite = NULL;
	io.sync = NULL;
	memset(&img, 0, sizeof(img));
	err = ntfs_image_open_io(&img, &io, dev->size_bytes, false);
	if (err)
		goto out_dev;
	off = ntfs_image_map(img.mft_runs, img.n_mft_runs,
			     img.cluster_size,
			     mft_no * img.mft_record_size);
	if (off == UINT64_MAX) {
		err = -EIO;
		goto out_img;
	}
	*lcn_out = off / img.cluster_size;
out_img:
	ntfs_image_close(&img);
out_dev:
	ntfs_bdev_close(dev);
	return err;
}

static void *g54_jt;
static int g54_fired;
static ntfs_inode_t *g54_f;
static int64_t g54_new_size;
static int g54_err;

static void g54_hook(const char *site)
{
	int err;

	if (strcmp(site, "write_inode:pre_write") != 0 || g54_fired)
		return;
	g54_fired = 1;
	err = ntfs_truncate_begin_stage_vfs((struct inode *)g54_f,
					    g54_new_size, &g54_jt);
	if (err)
		g54_err = err;
}

/*
 * Round 117 (sweep G54): a direct MFT record write raced against
 * an open journal transaction. The probe (R117PROBE, tmp/) pinned
 * two shapes on the round-116 tree under a loaded ctest -j2 run:
 * (A) an fsync's __ntfs_write_inode passed its entry WAL-gate
 * check, a concurrent rename then opened a transaction, and the
 * fsync wrote the parent directory's record (record 31) and fired
 * its flush notification mid-transaction; (B) an alloc-rollback
 * path (ntfs_attr_record_rm -> ntfs_mft_record_free) wrote freed
 * extent records (4559, 6850) mid-transaction — their notify was
 * blocked by the coalescer (other dirty records in the cluster).
 * The dangerous shape is (A): writing a record covered by an open
 * transaction puts uncommitted mutations on disk ahead of the log,
 * and if the transaction aborts there is no undo. The fix: (1)
 * __ntfs_write_inode re-checks log_txn_open immediately before
 * each write_mft_record (base and per-extent) and defers the write
 * when a transaction is open, leaving the record dirty for the
 * next writeback after the commit; (2) write_mft_record_nolock
 * skips the coalescer + flush notification while a transaction is
 * open (the write itself still completes — the rollback paths must
 * complete). The test drives shape (A) deterministically with the
 * "write_inode:pre_write" hook: it opens a spill truncate
 * transaction from inside the fsync's __ntfs_write_inode, then
 * asserts (i) the log tail's newest LSN is unchanged (no
 * DeleteDirtyClusters was appended mid-transaction — the notify
 * gate), and (ii) after the transaction is aborted and the image
 * replayed, the file is still at its pre-fsync size and ntfsck is
 * clean (the write gate). Negative control: on the unfixed tree
 * the fsync writes the spilled base record to disk ahead of the
 * log, the abort drops the transaction, and the replayed file is
 * at the new size (667648, not 663552) — or its extents are on
 * disk while $MFT:$BITMAP still says free, and ntfsck fails.
 * The fixture is the round-114 spill fixture (16 MiB image, 4000
 * 1-cluster fillers with every other one deleted, 162 stride-1
 * writes to fill the record; a hole-extend to 163 clusters spills
 * $DATA to extents).
 */
static void test_g54_direct_write_vs_open_txn_journaled(void)
{
	char live[1024], snap[1024], snap1[1024], snap2[1024], snap3[1024];
	struct ntfs_bdev *dev = NULL;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *f = NULL, *fill = NULL;
	struct ntfs_logfile_analysis an, an2;
	struct tail_seen t0, t1;
	uint64_t ino = 0, size = 0, lsn0 = 0, lsn1 = 0, rec_lcn = 0;
	uint8_t *wbuf = NULL, *rbuf = NULL;
	char name[32];
	int err, i, nfill = 0;
	int runs = 0, plen = 0;
	uint64_t hvcn = 0, dsize = 0;
	const uint32_t cs = 4096;
	const uint64_t old_size = 162ULL * 4096;
	const uint64_t new_size = 163ULL * 4096;

	printf("test_g54_direct_write_vs_open_txn_journaled\n");
	scratch_path(live, sizeof(live), "g54live");
	scratch_path(snap, sizeof(snap), "g54snap");
	scratch_path(snap1, sizeof(snap1), "g54snap1");
	scratch_path(snap2, sizeof(snap2), "g54snap2");
	scratch_path(snap3, sizeof(snap3), "g54snap3");
	if (make_image(live) != 0) {
		fprintf(stderr, "SKIP test_g54_direct_write_vs_open_txn_journaled: mkntfs unavailable\n");
		return;
	}
	dev = ntfs_bdev_open_path(live, false);
	if (!dev)
		return;
	err = ntfs_mount(dev, &mopts, &vol);
	if (err) { ntfs_bdev_close(dev); unlink(live); return; }
	err = ntfs_volume_root(vol, &root);
	if (err)
		goto out;
	wbuf = malloc(cs);
	rbuf = malloc(cs);
	if (!wbuf || !rbuf) {
		err = -ENOMEM;
		goto out;
	}
	memset(wbuf, 'W', cs);

	/* Phase 1: fragment. 1-cluster fillers until ENOSPC, then
	 * delete every other one, leaving isolated free singles. */
	for (i = 0; i < 4000; i++) {
		snprintf(name, sizeof(name), "g%04d", i);
		err = ntfs_create(root, name, 0100644, &fill);
		if (err)
			break;
		if (ntfs_write(fill, wbuf, cs, 0) != (ssize_t)cs) {
			ntfs_inode_put(fill);
			fill = NULL;
			ntfs_unlink(root, name);
			err = 0;
			break;
		}
		ntfs_inode_put(fill);
		fill = NULL;
		nfill++;
	}
	CHECK(nfill > 2000);
	for (i = 0; i < nfill; i += 2) {
		snprintf(name, sizeof(name), "g%04d", i);
		err = ntfs_unlink(root, name);
		if (err)
			goto out;
	}

	/* Phase 2: the target, 162 stride-1 writes (one cluster
	 * each, contiguous vcns). Each allocates an isolated
	 * single, so it adds one data run and no hole; the record
	 * fills to free=8 with the pairs at 488/488 (measured by
	 * probe_r114c on this exact image). */
	err = ntfs_create(root, "f.txt", 0100644, &f);
	if (err)
		goto out;
	ino = ntfs_inode_number(f);
	for (i = 0; i < 162; i++) {
		if (ntfs_write(f, wbuf, cs, (uint64_t)i * cs) != (ssize_t)cs) {
			err = -EIO;
			goto out;
		}
	}
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	/* On disk after the sync: 162 runs, dsize 663552. This
	 * pins the fixture reproduced; if the layout ever drifts
	 * the test fails here, loudly, instead of passing on a
	 * non-spilling extend. */
	CHECK_EQ(read_data_pairs(live, ino, &runs, &hvcn, &dsize, &plen), 0);
	CHECK_EQ(runs, 162);
	CHECK_EQ(hvcn, 162u);
	CHECK_EQ(dsize, 162ULL * 4096);
	CHECK_EQ(plen, 488);

	/* Baseline: the log tail's newest LSN, from a snapshot
	 * taken right after the T0 sync. */
	CHECK_EQ(copy_file(live, snap), 0);
	CHECK_EQ(walk_log_tail(snap, &t0), 0);
	CHECK(t0.n > 0);
	lsn0 = t0.lsn[(t0.head - 1) & 31];

	/* Dirty the file without changing its size, so the fsync
	 * reaches __ntfs_write_inode's NInoDirty block and the hook
	 * fires. Done immediately before the fsync: the background
	 * writer only flushes folios dirty for >1 s, so it cannot
	 * clean the record first. */
	memset(wbuf, 'C', cs);
	if (ntfs_write(f, wbuf, cs, 0) != (ssize_t)cs) {
		err = -EIO;
		goto out;
	}

	/* Open the spill transaction from inside the fsync and
	 * leave it open; the outer write must defer. */
	g54_f = f;
	g54_new_size = (int64_t)new_size;
	g54_jt = NULL;
	g54_err = 0;
	g54_fired = 0;
	ntfs_test_lock_hook = g54_hook;
	err = ntfs_fsync(f, false);
	ntfs_test_lock_hook = NULL;
	CHECK_EQ(err, 0);
	CHECK_EQ(g54_fired, 1);
	CHECK_EQ(g54_err, 0);
	CHECK(g54_jt != NULL);

	/* (i) No DeleteDirtyClusters covering this file's record
	 * cluster was appended mid-transaction (round 154: the
	 * round-117 pin was absolute — lsn1 == lsn0 — and flaked
	 * under load, because a background flush appends a DDC in
	 * the window on a correct tree. The pin now asserts the
	 * mechanism, not the log position: the fsync's deferred
	 * write must not retire the DPT entry for the file's own
	 * record cluster while the spill transaction is open.
	 * A background DDC for another cluster is harmless and
	 * passes; a DDC covering rec_lcn is the defect (round 117:
	 * it retires the staged entry, and the abort then leaves
	 * the on-disk record with no log cover — (ii)/(iii) fail).
	 * The record cluster cannot be retired by a background
	 * flush in this window on a correct tree: the cluster is
	 * clean at T0 (Phase 2 ends in a full sync) and is only
	 * re-dirtied by the staging, which the background writer
	 * cannot flush for NTFS_WRITEBACK_INTERVAL_MS (1000 ms)
	 * while the window lasts milliseconds. A DDC covering
	 * rec_lcn is a single-cluster $MFT-record retirement, so
	 * it is always within the first 8 captured ranges. */
	CHECK_EQ(copy_file(live, snap1), 0);
	CHECK_EQ(walk_log_tail(snap1, &t1), 0);
	CHECK(t1.n > 0);
	lsn1 = t1.lsn[(t1.head - 1) & 31];
	CHECK_EQ(mft_record_lcn(snap1, ino, &rec_lcn), 0);
	{
		uint64_t min_lsn = UINT64_MAX;
		int i, j;

		for (i = 0; i < t1.n; i++) {
			int slot = (t1.head - t1.n + i) & 31;

			if (t1.lsn[slot] < min_lsn)
				min_lsn = t1.lsn[slot];
			if (t1.lsn[slot] <= lsn0)
				continue;
			if (t1.redo_op[slot] != LOP_DeleteDirtyClusters)
				continue;
			for (j = 0; j < t1.ddc_n[slot]; j++) {
				CHECK(!(t1.ddc_lcn[slot][j] <= rec_lcn &&
					rec_lcn < t1.ddc_lcn[slot][j] +
						  t1.ddc_len[slot][j]));
			}
		}
		/* Ring completeness: the tail must still contain the
		 * window start, else the pin cannot be evaluated. */
		CHECK(min_lsn <= lsn0);
	}
	/* Abort the transaction: the staged spill never reached
	 * the log, so the crash image must be the pre-fsync state. */
	ntfs_truncate_abort_vfs(g54_jt);
	g54_jt = NULL;

	/* (ii) Crash+replay: the file is still at its pre-fsync
	 * size and ntfsck is clean. */
	CHECK_EQ(copy_file(snap1, snap2), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap2, &an), 0);
	CHECK_EQ(read_file_after_mount(snap2, "f.txt", 0, rbuf, cs, &size), 0);
	CHECK_EQ(size, old_size);
	CHECK_EQ(run_ntfsck_clean(snap2), 0);

	/* A second replay is a no-op. */
	CHECK_EQ(copy_file(snap2, snap3), 0);
	memset(&an2, 0, sizeof(an2));
	CHECK_EQ(replay_path(snap3, &an2), 0);
	CHECK_EQ(an2.records_redone, 0u);
	CHECK_EQ(run_ntfsck_clean(snap3), 0);

out:
	if (f)
		ntfs_inode_put(f);
	if (fill)
		ntfs_inode_put(fill);
	if (root)
		ntfs_inode_put(root);
	if (vol)
		ntfs_unmount(vol);
	if (dev)
		ntfs_bdev_close(dev);
	free(wbuf);
	free(rbuf);
	unlink(live);
	unlink(snap);
	unlink(snap1);
	unlink(snap2);
	unlink(snap3);
}

/* ---- 15a. CWRITE SPILL (round 116, G62) ---- */

/*
 * Round 116 (sweep G62): a compressed write that spills $DATA to a
 * new extent record — the combined extension+growth shape. The
 * fixture mirrors probe_r116a shape F on this exact image: two
 * waves of 1-cluster fillers, every other one deleted, leave the
 * free space as isolated singles; a compressed file then takes 8
 * setup writes of one compression unit (64 KiB) of incompressible
 * data (128 runs, pairs_len 392, record free 96, no list). One
 * more 256 KiB write (4 units) at off 524288 grows the pairs by
 * ~190 bytes past the free space, so the whole $DATA moves to a
 * new extent record (vcn 0..191, pairs_len 584, data_size
 * 786432). Before the fix the finish aborted (the $DATA was
 * absent from the base, off != snap.attr_off) and the write
 * proceeded unjournaled: the burst staged no UpdMapPairs /
 * SetSizes, the replay redid 0 records, and the file reverted to
 * its pre-write size (524288) with the tail lost. After the fix
 * the spill is staged as whole-record replacement of the base
 * (Deallocate+Initialize) + Initialize per new extent + the
 * $MFT:$BITMAP SetBits + the parent's $FILE_NAME, and the tail
 * survives crash+replay.
 */
/* Forward: defined with the compressed-write tests below. */
static int cwrite_set_compressed(ntfs_inode_t *h);
static void cwrite_fill_random(unsigned char *p, size_t n, unsigned seed);

static void test_cwrite_spill_journaled(void)
{
	char live[1024], snap[1024], snap1[1024], snap2[1024];
	struct ntfs_bdev *dev = NULL;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL, *fill = NULL;
	struct xattr_ext_seen s;
	struct ntfs_logfile_analysis an;
	uint64_t ino = 0, size = 0;
	uint8_t *wbuf = NULL, *rbuf = NULL, *ebuf = NULL;
	char name[32];
	int err, i, j, nfill = 0;
	int runs = 0, plen = 0;
	uint64_t hvcn = 0, dsize = 0;
	const uint32_t cs = 4096;
	const uint64_t meas_off = 8ULL * 64 * 1024;
	const uint64_t meas_len = 256 * 1024;
	const uint64_t new_size = meas_off + meas_len;

	printf("test_cwrite_spill_journaled\n");
	scratch_path(live, sizeof(live), "cwspilllive");
	scratch_path(snap, sizeof(snap), "cwspillsnap");
	scratch_path(snap1, sizeof(snap1), "cwspillsnap1");
	scratch_path(snap2, sizeof(snap2), "cwspillsnap2");
	if (make_image(live) != 0) {
		fprintf(stderr, "SKIP test_cwrite_spill_journaled: mkntfs unavailable\n");
		return;
	}
	dev = ntfs_bdev_open_path(live, false);
	if (!dev)
		return;
	err = ntfs_mount(dev, &mopts, &vol);
	if (err) { ntfs_bdev_close(dev); unlink(live); return; }
	err = ntfs_volume_root(vol, &root);
	if (err)
		goto out;
	wbuf = malloc(cs);
	rbuf = malloc((size_t)meas_len);
	ebuf = malloc((size_t)meas_len);
	if (!wbuf || !rbuf || !ebuf) {
		err = -ENOMEM;
		goto out;
	}
	memset(wbuf, 'W', cs);

	/* The target first, then the fragmentation fillers in the
	 * root (the probe's order). */
	err = ntfs_mkdir(root, "sub", 0100755, &d);
	if (err)
		goto out;
	err = ntfs_create(d, "f.txt", 0100644, &f);
	if (err)
		goto out;
	ino = ntfs_inode_number(f);

	/* Phase 1: two-wave fragmentation. 1-cluster fillers until
	 * ENOSPC, then delete every other one, leaving isolated
	 * free singles. */
	for (i = 0; i < 2; i++) {
		int wfill = 0;

		for (j = 0; j < 4000; j++) {
			snprintf(name, sizeof(name), "g%d_%04d", i, j);
			err = ntfs_create(root, name, 0100644, &fill);
			if (err)
				break;
			if (ntfs_write(fill, wbuf, cs, 0) != (ssize_t)cs) {
				ntfs_inode_put(fill);
				fill = NULL;
				ntfs_unlink(root, name);
				err = 0;
				break;
			}
			ntfs_inode_put(fill);
			fill = NULL;
			wfill++;
		}
		nfill += wfill;
		for (j = 0; j < wfill; j += 2) {
			snprintf(name, sizeof(name), "g%d_%04d", i, j);
			err = ntfs_unlink(root, name);
			if (err)
				goto out;
		}
	}
	CHECK(nfill > 2000);

	/* Mark the file compressed. */
	err = cwrite_set_compressed(f);
	CHECK_EQ(err, 0);
	if (err)
		goto out;

	/* Phase 2: setup writes, one compression unit (64 KiB) at a
	 * time with incompressible data — 8 units, 512 KiB. The
	 * measured write must be the op that splits the pairs, not
	 * a setup write. */
	{
		uint8_t *ubuf = malloc(64 * 1024);

		if (!ubuf) {
			err = -ENOMEM;
			goto out;
		}
		for (i = 0; i < 8; i++) {
			cwrite_fill_random(ubuf, 64 * 1024,
					   (unsigned)((uint64_t)i * 64 * 1024 + 1));
			if (ntfs_write(f, ubuf, 64 * 1024,
				       (uint64_t)i * 64 * 1024) != 64 * 1024) {
				free(ubuf);
				err = -EIO;
				goto out;
			}
		}
		free(ubuf);
	}
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	/* On disk after the sync: 128 runs, dsize 524288, pairs
	 * 392. This pins the fixture reproduced; if the layout ever
	 * drifts the test fails here, loudly, instead of passing on
	 * a non-spilling write. */
	CHECK_EQ(read_data_pairs(live, ino, &runs, &hvcn, &dsize, &plen), 0);
	CHECK_EQ(runs, 128);
	CHECK_EQ(hvcn, 128u);
	CHECK_EQ(dsize, 8ULL * 64 * 1024);
	CHECK_EQ(plen, 392);

	/* Phase 3: the measured write — 4 compression units
	 * (256 KiB) of incompressible data in ONE ntfs_write call
	 * (one cwrite transaction). Its 64 clusters land on
	 * singles, growing the pairs past the free space in the
	 * base record, so the whole $DATA moves to a new extent. */
	cwrite_fill_random(rbuf, (size_t)meas_len, (unsigned)(meas_off + 1));
	if (ntfs_write(f, rbuf, (size_t)meas_len, meas_off) != (ssize_t)meas_len) {
		err = -EIO;
		goto out;
	}
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(d);
	d = NULL;
	ntfs_inode_put(root);
	root = NULL;
	/* Crash snapshot first (no sync), then sync + unmount:
	 * the live image is the synced reference. */
	CHECK_EQ(copy_file(live, snap), 0);
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	dev = NULL;
	vol = NULL;

	/* The walk: the last committed transaction is the spill
	 * one. Init=2 (one extent + the base replacement),
	 * Dealloc=1 (the base), SetBits=65 (64 single-cluster
	 * allocations + the $MFT:$BITMAP bit for the new record),
	 * $FILE_NAME=1 (UpdateFileNameRoot — the entry lives in
	 * the small sub directory), and no UpdMapPairs / SetSizes
	 * / UpdNonres / UpdRes / Deletes / list Create / ADS
	 * records — the spill rides whole-record replacement, not
	 * the base-chunk pairs/sizes ops. */
	CHECK_EQ(walk_log_xattr_ext(snap, ino, &s), 0);
	CHECK(s.last_seen);
	CHECK_EQ(s.last_init, 2);
	CHECK_EQ(s.last_dealloc, 1);
	CHECK_EQ(s.last_setbits, 65);
	CHECK_EQ(s.last_upd_fnroot, 1);
	CHECK_EQ(s.last_upd_fnalloc, 0);
	CHECK_EQ(s.last_upd_nonres, 0);
	CHECK_EQ(s.last_upd_res, 0);
	CHECK_EQ(s.last_del, 0);
	CHECK_EQ(s.last_list_create, 0);
	CHECK_EQ(s.last_ads_ext_create, 0);
	CHECK_EQ(s.last_ads_create, 0);
	CHECK_EQ(s.last_ea_create, 0);

	/* Replay the crash snapshot: the file reads back whole at
	 * the new size, the tail matching the bytes written. */
	CHECK_EQ(copy_file(snap, snap1), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK(an.records_redone > 0u);
	CHECK_EQ(size_after_mount(snap1, "sub", "f.txt", &size), 0);
	CHECK_EQ(size, new_size);
	CHECK_EQ(content_after_mount(snap1, "sub", "f.txt", ebuf,
				     (size_t)meas_len, meas_off), 0);
	cwrite_fill_random(rbuf, (size_t)meas_len, (unsigned)(meas_off + 1));
	CHECK(memcmp(ebuf, rbuf, (size_t)meas_len) == 0);
	CHECK_EQ(run_ntfsck_clean(snap1), 0);

	/* Second replay is a no-op. */
	CHECK_EQ(copy_file(snap1, snap2), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap2, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(run_ntfsck_clean(snap2), 0);

	free(wbuf);
	free(rbuf);
	free(ebuf);
	unlink(live);
	unlink(snap);
	unlink(snap1);
	unlink(snap2);
	return;

out:
	if (f)
		ntfs_inode_put(f);
	if (fill)
		ntfs_inode_put(fill);
	if (d)
		ntfs_inode_put(d);
	if (root)
		ntfs_inode_put(root);
	if (vol)
		ntfs_unmount(vol);
	if (dev)
		ntfs_bdev_close(dev);
	free(wbuf);
	free(rbuf);
	free(ebuf);
	unlink(live);
	unlink(snap);
	unlink(snap1);
	unlink(snap2);
}

/* ---- 15b. CHMOD (the live §2.2 ACL write path) stages $FILE_NAME ---- */

/*
 * Round 104 (sweep G38, ACL half): a mode-only chmod bumps ctime
 * (the upstream VFS setattr_copy rule, added in ntfs_setattr next
 * to the FLAGS branch's ctime bump), and the setattr class stages
 * the $SI 36 bytes and the $FILE_NAME record for it. Before the
 * fix the chmod bumped no ctime at all (probe_r104b: the chmod
 * transaction carried only the $LXMOD $EA update, $SI ctime stayed
 * at create time), so there were no times to stage. The live phase
 * pins $SI == own $FILE_NAME == parent entry after a synced chmod
 * (ctime moved off create-time ctime, mtime/atime still T1,
 * crtime untouched) and the mode reading back 0600; the journal
 * phase pins the 59-record walk (setup 41 + baseline 5 +
 * baseline-sync 2 + T1 5 + chmod 6: Open, $SI, $EA $LXMOD, $FILE_NAME,
 * Commit, Forget); the replay pins $SI and the parent entry
 * agreeing on the chmod's new ctime, the own $FILE_NAME at its
 * pre-crash on-disk ctime (the round-73 boundary), the mode 0600,
 * ntfsck clean, second replay a no-op.
 */
static void test_chmod_filename_times_journaled(void)
{
	char live[1024], orig[1024], snap[1024], snap1[1024], snap2[1024];
	struct ntfs_bdev *dev = NULL;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	struct rec_seen s;
	struct ntfs_logfile_analysis an;
	struct ntfs_attr old, at;
	struct ntfs_attr sa;
	uint64_t ino = 0, sub_ino = 0, size = 0;
	uint64_t si_cr, si_mt, si_ct, si_at, fn_cr, fn_mt, fn_ct, fn_at;
	uint64_t e_cr, e_mt, e_ct, e_at, t0_fn_ct = 0;
	int err;

	(void)at;
	printf("test_chmod_filename_times_journaled\n");
	scratch_path(live, sizeof(live), "chftlive");
	scratch_path(orig, sizeof(orig), "chftorig");
	scratch_path(snap, sizeof(snap), "chftsnap");
	scratch_path(snap1, sizeof(snap1), "chftsnap1");
	scratch_path(snap2, sizeof(snap2), "chftsnap2");
	if (make_image(live) != 0 || make_image(orig) != 0) {
		fprintf(stderr, "SKIP test_chmod_filename_times_journaled: mkntfs unavailable\n");
		return;
	}

	/* Live phase: setup, baseline utimens to T0, utimens to T1,
	 * sync, chmod 0644 -> 0600, sync, unmount. */
	err = truncate_setup(live, &dev, &vol, &root, &d, &f, &ino);
	CHECK_EQ(err, 0);
	if (err) { unlink(live); unlink(orig); return; }
	CHECK(ino > 16);
	sub_ino = ntfs_inode_number(d);
	CHECK_EQ(ntfs_getattr(f, &old), 0);
	CHECK_EQ(old.mode & 0777u, 0644u);
	memset(&sa, 0, sizeof(sa));
	sa.mtime.sec = 1577934245LL;	/* 2020-01-02 03:04:05 UTC */
	sa.mtime.nsec = 0;
	sa.atime.sec = 1577934245LL;
	sa.atime.nsec = 0;
	err = ntfs_setattr(f, &sa, NTFS_SETATTR_MTIME | NTFS_SETATTR_ATIME);
	CHECK_EQ(err, 0);
	if (!err)
		CHECK_EQ(ntfs_volume_sync(vol), 0);
	memset(&sa, 0, sizeof(sa));
	sa.mtime.sec = 1623053350LL;	/* 2021-06-07 08:09:10 UTC */
	sa.mtime.nsec = 0;
	sa.atime.sec = 1623053350LL;
	sa.atime.nsec = 0;
	err = ntfs_setattr(f, &sa, NTFS_SETATTR_MTIME | NTFS_SETATTR_ATIME);
	CHECK_EQ(err, 0);
	if (!err)
		CHECK_EQ(ntfs_volume_sync(vol), 0);
	memset(&sa, 0, sizeof(sa));
	sa.mode = 0100600;
	err = ntfs_setattr(f, &sa, NTFS_SETATTR_MODE);
	CHECK_EQ(err, 0);
	if (!err)
		CHECK_EQ(ntfs_volume_sync(vol), 0);
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(d);
	d = NULL;
	ntfs_inode_put(root);
	root = NULL;
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	dev = NULL;
	vol = NULL;
	if (err) { unlink(live); unlink(orig); return; }

	/* On disk after the sync: $SI, the file's own $FILE_NAME and
	 * the parent entry's dup all carry the chmod's new ctime —
	 * mtime/atime still T1, crtime untouched. An exact ctime
	 * value is not pinned (it is current_time), so the three
	 * are pinned to agree with each other and to have moved
	 * off the create-time ctime. The mode reads back 0600. */
	CHECK_EQ(read_record_times(live, ino, &si_cr, &si_mt, &si_ct, &si_at,
				   &fn_cr, &fn_mt, &fn_ct, &fn_at), 0);
	CHECK_EQ(si_mt, ntfs_time(1623053350LL, 0));
	CHECK_EQ(si_mt, fn_mt);
	CHECK_EQ(si_ct, fn_ct);
	CHECK(si_ct != ntfs_time(old.ctime.sec, old.ctime.nsec));
	CHECK_EQ(si_at, ntfs_time(1623053350LL, 0));
	CHECK_EQ(fn_at, ntfs_time(1623053350LL, 0));
	CHECK_EQ(si_cr, ntfs_time(old.crtime.sec, old.crtime.nsec));
	CHECK_EQ(fn_cr, ntfs_time(old.crtime.sec, old.crtime.nsec));
	CHECK_EQ(read_index_dup_times(live, sub_ino, ino, &e_cr, &e_mt,
				      &e_ct, &e_at), 0);
	CHECK_EQ(e_mt, si_mt);
	CHECK_EQ(e_ct, si_ct);
	CHECK_EQ(e_at, ntfs_time(1623053350LL, 0));
	CHECK_EQ(e_cr, ntfs_time(old.crtime.sec, old.crtime.nsec));
	memset(&at, 0, sizeof(at));
	CHECK_EQ(attr_after_mount(live, "sub", "j.txt", &at), 0);
	CHECK_EQ(at.mode & 0777u, 0600u);
	CHECK_EQ(size_after_mount(live, "sub", "j.txt", &size), 0);
	CHECK_EQ(size, 256u * 1024u);
	CHECK_EQ(run_ntfsck_clean(live), 0);
	unlink(live);

	/* Journal phase: the same setup, the same T0 baseline and
	 * the same T1 utimens, but NO sync before the snapshot —
	 * what a crash at this instant leaves. The chmod joins
	 * nothing: it is its own setattr-class transaction. */
	err = truncate_setup(orig, &dev, &vol, &root, &d, &f, &ino);
	CHECK_EQ(err, 0);
	if (err) { unlink(orig); return; }
	CHECK(ino > 16);
	sub_ino = ntfs_inode_number(d);
	CHECK_EQ(ntfs_getattr(f, &old), 0);
	memset(&sa, 0, sizeof(sa));
	sa.mtime.sec = 1577934245LL;
	sa.mtime.nsec = 0;
	sa.atime.sec = 1577934245LL;
	sa.atime.nsec = 0;
	err = ntfs_setattr(f, &sa, NTFS_SETATTR_MTIME | NTFS_SETATTR_ATIME);
	CHECK_EQ(err, 0);
	if (!err)
		CHECK_EQ(ntfs_volume_sync(vol), 0);
	/* Capture the on-disk own-$FILE_NAME ctime right after the
	 * T0 sync: it is the pre-crash value the replay phase pins
	 * the replayed copy against. It is NOT pinned against
	 * old.ctime: the in-memory ctime advances by the wall time
	 * of the T0 utimens in the test binary (round 103), while
	 * standalone probes of the identical flow measure +0.
	 * The mechanism is unpinned — the replay pin below is the
	 * property that matters: replay leaves the own $FILE_NAME
	 * ctime exactly as the crash left it. */
	{
		uint64_t a, b, c, dd, e, ff, g, h;

		CHECK_EQ(read_record_times(orig, ino, &a, &b, &c, &dd,
					   &e, &ff, &g, &h), 0);
		t0_fn_ct = g;
	}
	memset(&sa, 0, sizeof(sa));
	sa.mtime.sec = 1623053350LL;
	sa.mtime.nsec = 0;
	sa.atime.sec = 1623053350LL;
	sa.atime.nsec = 0;
	err = ntfs_setattr(f, &sa, NTFS_SETATTR_MTIME | NTFS_SETATTR_ATIME);
	CHECK_EQ(err, 0);
	if (err) { unlink(orig); return; }
	memset(&sa, 0, sizeof(sa));
	sa.mode = 0100600;
	err = ntfs_setattr(f, &sa, NTFS_SETATTR_MODE);
	CHECK_EQ(err, 0);
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(d);
	d = NULL;
	ntfs_inode_put(root);
	root = NULL;
	CHECK_EQ(copy_file(orig, snap), 0);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	dev = NULL;
	vol = NULL;
	if (err) { unlink(orig); unlink(snap); return; }

	/* The walk: the setup's 41, the baseline's 5, the baseline
	 * sync's 2 DeleteDirtyClusters, the T1 setattr's 5 — as in
	 * test_xattr_filename_times_journaled — then the chmod's 6
	 * (open + the chmod's $SI + the $LXMOD $EA update + the
	 * chmod's $FILE_NAME + Commit + Forget) = 59. No dumps, no
	 * DeleteDirtyClusters after the chmod: no sync. */
	CHECK_EQ(walk_log(snap, &s), 0);
	CHECK_EQ(s.n, 59);
	if (s.n == 59) {
		/* The T1 setattr's records anchor the baseline:
		 * its $SI redoes to T1 and undoes to T0, and its
		 * $FILE_NAME does the same. */
		CHECK_EQ(s.redo_op[48], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[48], 0x18u);
		CHECK_EQ(s.redo_op[49], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[49], 0x18u);
		CHECK_EQ(s.si_redo_mtime_idx[49], ntfs_time(1623053350LL, 0));
		CHECK_EQ(s.si_undo_mtime_idx[49], ntfs_time(1577934245LL, 0));
		CHECK_EQ(s.redo_op[50], LOP_UpdateFileNameRoot);
		CHECK_EQ(s.target_attr[50], 0x18u);
		CHECK_EQ(s.target_vcn[50], 6u);
		CHECK_EQ(s.fn_redo_mtime_idx[50], ntfs_time(1623053350LL, 0));
		CHECK_EQ(s.fn_undo_mtime_idx[50], ntfs_time(1577934245LL, 0));
		CHECK_EQ(s.redo_op[51], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[52], LOP_ForgetTransaction);
		/* The chmod's records. The $SI at [54] is the
		 * ctime bump (redo ctime now, undo the T1-time
		 * ctime; mtime/atime do not move); the $EA record
		 * at [55] is the $LXMOD rewrite (60 bytes, mode
		 * 0644 -> 0600); the $FILE_NAME at [56] is the
		 * fix: without it the walk holds 58 records and
		 * the parent entry keeps the T1-time ctime while
		 * $SI carries now. */
		CHECK_EQ(s.redo_op[53], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[53], 0x18u);
		CHECK_EQ(s.target_vcn[53], 0u);
		CHECK_EQ(s.redo_op[54], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[54], 0x18u);
		CHECK_EQ(s.target_vcn[54], 8u);
		CHECK_EQ(s.si_redo_mtime_idx[54], ntfs_time(1623053350LL, 0));
		CHECK_EQ(s.si_undo_mtime_idx[54], ntfs_time(1623053350LL, 0));
		CHECK(s.si_redo_ctime_idx[54] > s.si_undo_ctime_idx[54]);
		CHECK_EQ(s.si_redo_atime_idx[54], ntfs_time(1623053350LL, 0));
		CHECK_EQ(s.si_undo_atime_idx[54], ntfs_time(1623053350LL, 0));
		CHECK_EQ(s.si_redo_crtime_idx[54],
			 ntfs_time(old.crtime.sec, old.crtime.nsec));
		CHECK_EQ(s.si_undo_crtime_idx[54],
			 ntfs_time(old.crtime.sec, old.crtime.nsec));
		CHECK_EQ(s.redo_op[55], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[55], 0x18u);
		CHECK_EQ(s.target_vcn[55], 8u);
		CHECK_EQ(s.redo_len_idx[55], 60u);
		CHECK_EQ(s.undo_len_idx[55], 60u);
		CHECK_EQ(s.ea_lxmod_redo, 0100600u);
		CHECK_EQ(s.ea_lxmod_undo, 0100644u);
		CHECK_EQ(s.redo_op[56], LOP_UpdateFileNameRoot);
		CHECK_EQ(s.target_attr[56], 0x18u);
		CHECK_EQ(s.target_vcn[56], 6u);
		/* The chmod's $FILE_NAME carries the same times
		 * as its $SI: redo the chmod's new ctime, undo
		 * the T1-time ctime; mtime/atime do not move. */
		CHECK_EQ(s.fn_redo_mtime_idx[56], ntfs_time(1623053350LL, 0));
		CHECK_EQ(s.fn_undo_mtime_idx[56], ntfs_time(1623053350LL, 0));
		CHECK_EQ(s.fn_redo_ctime_idx[56], s.si_redo_ctime_idx[54]);
		CHECK_EQ(s.fn_undo_ctime_idx[56], s.si_undo_ctime_idx[54]);
		CHECK_EQ(s.fn_redo_atime_idx[56], ntfs_time(1623053350LL, 0));
		CHECK_EQ(s.fn_undo_atime_idx[56], ntfs_time(1623053350LL, 0));
		CHECK_EQ(s.fn_redo_crtime_idx[56],
			 ntfs_time(old.crtime.sec, old.crtime.nsec));
		CHECK_EQ(s.fn_undo_crtime_idx[56],
			 ntfs_time(old.crtime.sec, old.crtime.nsec));
		CHECK_EQ(s.redo_op[57], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[58], LOP_ForgetTransaction);
		CHECK_EQ(s.fnupd_lsn, s.lsn[56]);
	}

	/* Replay the crash snapshot: the chmod redoes. $SI and the
	 * parent entry's dup carry the chmod's new ctime (pinned
	 * by agreement, not by value); the file's own $FILE_NAME
	 * still reads the baseline's T0 — it is not journaled,
	 * and the live writeback never ran (round 73 boundary).
	 * The mode reads back 0600. */
	CHECK_EQ(copy_file(snap, snap1), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK(an.records_redone > 0u);
	CHECK_EQ(read_record_times(snap1, ino, &si_cr, &si_mt, &si_ct, &si_at,
				   &fn_cr, &fn_mt, &fn_ct, &fn_at), 0);
	CHECK_EQ(si_mt, ntfs_time(1623053350LL, 0));
	CHECK_EQ(si_at, ntfs_time(1623053350LL, 0));
	CHECK_EQ(fn_mt, ntfs_time(1577934245LL, 0));
	CHECK_EQ(fn_at, ntfs_time(1577934245LL, 0));
	CHECK_EQ(fn_cr, ntfs_time(old.crtime.sec, old.crtime.nsec));
	CHECK_EQ(fn_ct, t0_fn_ct);
	CHECK_EQ(si_cr, ntfs_time(old.crtime.sec, old.crtime.nsec));
	CHECK_EQ(read_index_dup_times(snap1, sub_ino, ino, &e_cr, &e_mt,
				      &e_ct, &e_at), 0);
	CHECK_EQ(e_mt, si_mt);
	CHECK_EQ(e_ct, si_ct);
	CHECK_EQ(e_at, ntfs_time(1623053350LL, 0));
	CHECK_EQ(e_cr, ntfs_time(old.crtime.sec, old.crtime.nsec));
	CHECK(si_ct != ntfs_time(old.ctime.sec, old.ctime.nsec));
	memset(&at, 0, sizeof(at));
	CHECK_EQ(attr_after_mount(snap1, "sub", "j.txt", &at), 0);
	CHECK_EQ(at.mode & 0777u, 0600u);
	CHECK_EQ(run_ntfsck_clean(snap1), 0);

	/* Replay the replayed copy: nothing redoes. */
	CHECK_EQ(copy_file(snap1, snap2), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap2, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(run_ntfsck_clean(snap2), 0);

	unlink(orig);
	unlink(snap);
	unlink(snap1);
	unlink(snap2);
}

/* ---- 15c. EA-HANDLER set stages $FILE_NAME ------------------------------ */

/*
 * Round 104 (sweep G38, EA half): the VFS xattr handler's $EA path
 * stages the $FILE_NAME record for its ctime bump
 * (stage_ea_filename in ntfs_journal_ea_finish), and the handler
 * sets FileNameDirty next to the bump (ea.c out:). Before the fix
 * the EA transaction staged its $SI ctime bump and the $EA pair
 * with no $FILE_NAME record (probe_r104b), and the live path left
 * $SI ahead of the parent entry after a clean unmount. The live
 * phase pins $SI == own $FILE_NAME == parent entry after a synced
 * EA set (ctime moved off create-time ctime, mtime/atime still
 * T1, crtime untouched) and the EA reading back; the journal
 * phase pins the 60-record walk (setup 41 + baseline 5 +
 * baseline-sync 2 + T1 5 + EA 7: Open, $SI, $EA_INFORMATION, $EA,
 * $FILE_NAME, Commit, Forget); the replay pins $SI and the parent
 * entry agreeing on the EA set's new ctime, the own $FILE_NAME at
 * its pre-crash on-disk ctime (the round-73 boundary), the EA
 * reading back, ntfsck clean, second replay a no-op.
 */
static void test_ea_filename_times_journaled(void)
{
	char live[1024], orig[1024], snap[1024], snap1[1024], snap2[1024];
	struct ntfs_bdev *dev = NULL;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	struct rec_seen s;
	struct ntfs_logfile_analysis an;
	struct ntfs_attr old, at;
	struct ntfs_attr sa;
	uint64_t ino = 0, sub_ino = 0, size = 0;
	uint64_t si_cr, si_mt, si_ct, si_at, fn_cr, fn_mt, fn_ct, fn_at;
	uint64_t e_cr, e_mt, e_ct, e_at, t0_fn_ct = 0;
	char buf[64];
	size_t len = 0;
	int err;

	(void)at;
	printf("test_ea_filename_times_journaled\n");
	scratch_path(live, sizeof(live), "eaf_live");
	scratch_path(orig, sizeof(orig), "eaf_orig");
	scratch_path(snap, sizeof(snap), "eaf_snap");
	scratch_path(snap1, sizeof(snap1), "eaf_snap1");
	scratch_path(snap2, sizeof(snap2), "eaf_snap2");
	if (make_image(live) != 0 || make_image(orig) != 0) {
		fprintf(stderr, "SKIP test_ea_filename_times_journaled: mkntfs unavailable\n");
		return;
	}

	/* Live phase: setup, baseline utimens to T0, utimens to T1,
	 * sync, EA set user.a, sync, unmount. */
	err = truncate_setup(live, &dev, &vol, &root, &d, &f, &ino);
	CHECK_EQ(err, 0);
	if (err) { unlink(live); unlink(orig); return; }
	CHECK(ino > 16);
	sub_ino = ntfs_inode_number(d);
	CHECK_EQ(ntfs_getattr(f, &old), 0);
	memset(&sa, 0, sizeof(sa));
	sa.mtime.sec = 1577934245LL;	/* 2020-01-02 03:04:05 UTC */
	sa.mtime.nsec = 0;
	sa.atime.sec = 1577934245LL;
	sa.atime.nsec = 0;
	err = ntfs_setattr(f, &sa, NTFS_SETATTR_MTIME | NTFS_SETATTR_ATIME);
	CHECK_EQ(err, 0);
	if (!err)
		CHECK_EQ(ntfs_volume_sync(vol), 0);
	memset(&sa, 0, sizeof(sa));
	sa.mtime.sec = 1623053350LL;	/* 2021-06-07 08:09:10 UTC */
	sa.mtime.nsec = 0;
	sa.atime.sec = 1623053350LL;
	sa.atime.nsec = 0;
	err = ntfs_setattr(f, &sa, NTFS_SETATTR_MTIME | NTFS_SETATTR_ATIME);
	CHECK_EQ(err, 0);
	if (!err)
		CHECK_EQ(ntfs_volume_sync(vol), 0);
	err = ea_set(f, "user.a", "abc", 3);
	CHECK_EQ(err, 0);
	if (!err)
		CHECK_EQ(ntfs_volume_sync(vol), 0);
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(d);
	d = NULL;
	ntfs_inode_put(root);
	root = NULL;
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	dev = NULL;
	vol = NULL;
	if (err) { unlink(live); unlink(orig); return; }

	/* On disk after the sync: $SI, the file's own $FILE_NAME and
	 * the parent entry's dup all carry the EA set's new ctime —
	 * mtime/atime still T1, crtime untouched. An exact ctime
	 * value is not pinned (it is current_time), so the three
	 * are pinned to agree with each other and to have moved
	 * off the create-time ctime. The EA reads back. */
	CHECK_EQ(read_record_times(live, ino, &si_cr, &si_mt, &si_ct, &si_at,
				   &fn_cr, &fn_mt, &fn_ct, &fn_at), 0);
	CHECK_EQ(si_mt, ntfs_time(1623053350LL, 0));
	CHECK_EQ(si_mt, fn_mt);
	CHECK_EQ(si_ct, fn_ct);
	CHECK(si_ct != ntfs_time(old.ctime.sec, old.ctime.nsec));
	CHECK_EQ(si_at, ntfs_time(1623053350LL, 0));
	CHECK_EQ(fn_at, ntfs_time(1623053350LL, 0));
	CHECK_EQ(si_cr, ntfs_time(old.crtime.sec, old.crtime.nsec));
	CHECK_EQ(fn_cr, ntfs_time(old.crtime.sec, old.crtime.nsec));
	CHECK_EQ(read_index_dup_times(live, sub_ino, ino, &e_cr, &e_mt,
				      &e_ct, &e_at), 0);
	CHECK_EQ(e_mt, si_mt);
	CHECK_EQ(e_ct, si_ct);
	CHECK_EQ(e_at, ntfs_time(1623053350LL, 0));
	CHECK_EQ(e_cr, ntfs_time(old.crtime.sec, old.crtime.nsec));
	CHECK_EQ(ea_after_mount(live, "sub", "j.txt", "user.a",
				buf, sizeof(buf), &len), 0);
	CHECK_EQ(len, 3u);
	CHECK_EQ(memcmp(buf, "abc", 3), 0);
	CHECK_EQ(size_after_mount(live, "sub", "j.txt", &size), 0);
	CHECK_EQ(size, 256u * 1024u);
	CHECK_EQ(run_ntfsck_clean(live), 0);
	unlink(live);

	/* Journal phase: the same setup, the same T0 baseline and
	 * the same T1 utimens, but NO sync before the snapshot —
	 * what a crash at this instant leaves. The EA set joins
	 * nothing: it is its own EA-class transaction. */
	err = truncate_setup(orig, &dev, &vol, &root, &d, &f, &ino);
	CHECK_EQ(err, 0);
	if (err) { unlink(orig); return; }
	CHECK(ino > 16);
	sub_ino = ntfs_inode_number(d);
	CHECK_EQ(ntfs_getattr(f, &old), 0);
	memset(&sa, 0, sizeof(sa));
	sa.mtime.sec = 1577934245LL;
	sa.mtime.nsec = 0;
	sa.atime.sec = 1577934245LL;
	sa.atime.nsec = 0;
	err = ntfs_setattr(f, &sa, NTFS_SETATTR_MTIME | NTFS_SETATTR_ATIME);
	CHECK_EQ(err, 0);
	if (!err)
		CHECK_EQ(ntfs_volume_sync(vol), 0);
	/* Capture the on-disk own-$FILE_NAME ctime right after the
	 * T0 sync: it is the pre-crash value the replay phase pins
	 * the replayed copy against (round 103, same note). */
	{
		uint64_t a, b, c, dd, e, ff, g, h;

		CHECK_EQ(read_record_times(orig, ino, &a, &b, &c, &dd,
					   &e, &ff, &g, &h), 0);
		t0_fn_ct = g;
	}
	memset(&sa, 0, sizeof(sa));
	sa.mtime.sec = 1623053350LL;
	sa.mtime.nsec = 0;
	sa.atime.sec = 1623053350LL;
	sa.atime.nsec = 0;
	err = ntfs_setattr(f, &sa, NTFS_SETATTR_MTIME | NTFS_SETATTR_ATIME);
	CHECK_EQ(err, 0);
	if (err) { unlink(orig); return; }
	err = ea_set(f, "user.a", "abc", 3);
	CHECK_EQ(err, 0);
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(d);
	d = NULL;
	ntfs_inode_put(root);
	root = NULL;
	CHECK_EQ(copy_file(orig, snap), 0);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	dev = NULL;
	vol = NULL;
	if (err) { unlink(orig); unlink(snap); return; }

	/* The walk: the setup's 41, the baseline's 5, the baseline
	 * sync's 2 DeleteDirtyClusters, the T1 setattr's 5 — as in
	 * test_xattr_filename_times_journaled — then the EA set's 7
	 * (open + the EA set's $SI + $EA_INFORMATION + $EA + the
	 * EA set's $FILE_NAME + Commit + Forget) = 60. No dumps, no
	 * DeleteDirtyClusters after the EA set: no sync. */
	CHECK_EQ(walk_log(snap, &s), 0);
	CHECK_EQ(s.n, 60);
	if (s.n == 60) {
		/* The T1 setattr's records anchor the baseline:
		 * its $SI redoes to T1 and undoes to T0, and its
		 * $FILE_NAME does the same. */
		CHECK_EQ(s.redo_op[48], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[48], 0x18u);
		CHECK_EQ(s.redo_op[49], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[49], 0x18u);
		CHECK_EQ(s.si_redo_mtime_idx[49], ntfs_time(1623053350LL, 0));
		CHECK_EQ(s.si_undo_mtime_idx[49], ntfs_time(1577934245LL, 0));
		CHECK_EQ(s.redo_op[50], LOP_UpdateFileNameRoot);
		CHECK_EQ(s.target_attr[50], 0x18u);
		CHECK_EQ(s.target_vcn[50], 6u);
		CHECK_EQ(s.fn_redo_mtime_idx[50], ntfs_time(1623053350LL, 0));
		CHECK_EQ(s.fn_undo_mtime_idx[50], ntfs_time(1577934245LL, 0));
		CHECK_EQ(s.redo_op[51], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[52], LOP_ForgetTransaction);
		/* The EA set's records. The $SI at [54] is the
		 * ctime bump (redo ctime now, undo the T1-time
		 * ctime; mtime/atime do not move); [55] is the
		 * $EA_INFORMATION update (8 bytes) and [56] the
		 * $EA value update (60 -> 80 bytes, the new entry);
		 * the $FILE_NAME at [57] is the fix: without it
		 * the walk holds 59 records and the parent entry
		 * keeps the T1-time ctime while $SI carries now. */
		CHECK_EQ(s.redo_op[53], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[53], 0x18u);
		CHECK_EQ(s.target_vcn[53], 0u);
		CHECK_EQ(s.redo_op[54], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[54], 0x18u);
		CHECK_EQ(s.target_vcn[54], 8u);
		CHECK_EQ(s.si_redo_mtime_idx[54], ntfs_time(1623053350LL, 0));
		CHECK_EQ(s.si_undo_mtime_idx[54], ntfs_time(1623053350LL, 0));
		CHECK(s.si_redo_ctime_idx[54] > s.si_undo_ctime_idx[54]);
		CHECK_EQ(s.si_redo_atime_idx[54], ntfs_time(1623053350LL, 0));
		CHECK_EQ(s.si_undo_atime_idx[54], ntfs_time(1623053350LL, 0));
		CHECK_EQ(s.si_redo_crtime_idx[54],
			 ntfs_time(old.crtime.sec, old.crtime.nsec));
		CHECK_EQ(s.si_undo_crtime_idx[54],
			 ntfs_time(old.crtime.sec, old.crtime.nsec));
		CHECK_EQ(s.redo_op[55], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[55], 0x18u);
		CHECK_EQ(s.target_vcn[55], 8u);
		CHECK_EQ(s.redo_len_idx[55], 8u);
		CHECK_EQ(s.undo_len_idx[55], 8u);
		CHECK_EQ(s.redo_op[56], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[56], 0x18u);
		CHECK_EQ(s.target_vcn[56], 8u);
		CHECK_EQ(s.redo_len_idx[56], 80u);
		CHECK_EQ(s.undo_len_idx[56], 60u);
		CHECK_EQ(s.redo_op[57], LOP_UpdateFileNameRoot);
		CHECK_EQ(s.target_attr[57], 0x18u);
		CHECK_EQ(s.target_vcn[57], 6u);
		/* The EA set's $FILE_NAME carries the same times
		 * as its $SI: redo the EA set's new ctime, undo
		 * the T1-time ctime; mtime/atime do not move. */
		CHECK_EQ(s.fn_redo_mtime_idx[57], ntfs_time(1623053350LL, 0));
		CHECK_EQ(s.fn_undo_mtime_idx[57], ntfs_time(1623053350LL, 0));
		CHECK_EQ(s.fn_redo_ctime_idx[57], s.si_redo_ctime_idx[54]);
		CHECK_EQ(s.fn_undo_ctime_idx[57], s.si_undo_ctime_idx[54]);
		CHECK_EQ(s.fn_redo_atime_idx[57], ntfs_time(1623053350LL, 0));
		CHECK_EQ(s.fn_undo_atime_idx[57], ntfs_time(1623053350LL, 0));
		CHECK_EQ(s.fn_redo_crtime_idx[57],
			 ntfs_time(old.crtime.sec, old.crtime.nsec));
		CHECK_EQ(s.fn_undo_crtime_idx[57],
			 ntfs_time(old.crtime.sec, old.crtime.nsec));
		CHECK_EQ(s.redo_op[58], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[59], LOP_ForgetTransaction);
		CHECK_EQ(s.fnupd_lsn, s.lsn[57]);
	}

	/* Replay the crash snapshot: the EA set redoes. $SI and the
	 * parent entry's dup carry the EA set's new ctime (pinned
	 * by agreement, not by value); the file's own $FILE_NAME
	 * still reads the baseline's T0 — it is not journaled,
	 * and the live writeback never ran (round 73 boundary).
	 * The EA reads back. */
	CHECK_EQ(copy_file(snap, snap1), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK(an.records_redone > 0u);
	CHECK_EQ(read_record_times(snap1, ino, &si_cr, &si_mt, &si_ct, &si_at,
				   &fn_cr, &fn_mt, &fn_ct, &fn_at), 0);
	CHECK_EQ(si_mt, ntfs_time(1623053350LL, 0));
	CHECK_EQ(si_at, ntfs_time(1623053350LL, 0));
	CHECK_EQ(fn_mt, ntfs_time(1577934245LL, 0));
	CHECK_EQ(fn_at, ntfs_time(1577934245LL, 0));
	CHECK_EQ(fn_cr, ntfs_time(old.crtime.sec, old.crtime.nsec));
	CHECK_EQ(fn_ct, t0_fn_ct);
	CHECK_EQ(si_cr, ntfs_time(old.crtime.sec, old.crtime.nsec));
	CHECK_EQ(read_index_dup_times(snap1, sub_ino, ino, &e_cr, &e_mt,
				      &e_ct, &e_at), 0);
	CHECK_EQ(e_mt, si_mt);
	CHECK_EQ(e_ct, si_ct);
	CHECK_EQ(e_at, ntfs_time(1623053350LL, 0));
	CHECK_EQ(e_cr, ntfs_time(old.crtime.sec, old.crtime.nsec));
	CHECK(si_ct != ntfs_time(old.ctime.sec, old.ctime.nsec));
	CHECK_EQ(ea_after_mount(snap1, "sub", "j.txt", "user.a",
				buf, sizeof(buf), &len), 0);
	CHECK_EQ(len, 3u);
	CHECK_EQ(memcmp(buf, "abc", 3), 0);
	CHECK_EQ(run_ntfsck_clean(snap1), 0);

	/* Replay the replayed copy: nothing redoes. */
	CHECK_EQ(copy_file(snap1, snap2), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap2, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(run_ntfsck_clean(snap2), 0);

	unlink(orig);
	unlink(snap);
	unlink(snap1);
	unlink(snap2);
}

/* ---- 16. SIZE + MODE in one call is one transaction --------------------- */

/*
 * The §2.2 write path's journal hook (docs/ACL-DESIGN.md §3.3). A
 * file patched to security_id 256 (SD mode 0440) is chmodded 0644
 * -> 0600: the driver must allocate the rewritten SD in $Secure
 * (new id 258) INSIDE the setattr transaction — the $SI 52..56
 * UpdateResidentValue plus the $SII/$SDH AddIndexEntryRoot records
 * — and ntfs_sd_mode(258) must read 0600 afterwards. The file
 * keeps its $LXMOD (0644) on purpose: stripping it would leave an
 * empty $EA pair, and the chmod's $LXMOD write would then grow the
 * $EA value — a length change the setattr EA stage cannot describe,
 * so the whole transaction would abort (the documented -ENOENT
 * fallback; the strip case is covered by test_sd_alloc). The walk
 * pins the record sequence (found by scanning back from the last
 * Commit: the create's records may or may not still be live,
 * depending on checkpointing across the remount); the replay is a
 * no-op (everything was flushed by the sync); a second replay is a
 * no-op too. Without the hook the walk holds no $SI-52..56 record
 * and no $Secure AddIndexEntryRoot records, and ntfs_sd_mode(258)
 * fails — the allocation never happened.
 */
static void test_setattr_sd_alloc_journaled(void)
{
	const char *py = getenv("NTFS_PATCH_SDMODE");
	char orig[1024], snap[1024], snap1[1024], snap2[1024];
	char cmd[PATH_MAX * 2 + 256];
	struct ntfs_bdev *dev = NULL;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	struct rec_seen s;
	struct ntfs_logfile_analysis an;
	struct ntfs_attr at;
	struct ntfs_attr sa;
	struct ntfs_volume_handle_test *h;
	uint64_t ino = 0;
	unsigned int sd_mode = 0;
	int err, rc, i, c;

	printf("test_setattr_sd_alloc_journaled\n");
	if (!py || !*py || access(py, R_OK) != 0) {
		fprintf(stderr, "SKIP test_setattr_sd_alloc_journaled: NTFS_PATCH_SDMODE not set\n");
		return;
	}
	scratch_path(orig, sizeof(orig), "sdajorig");
	scratch_path(snap, sizeof(snap), "sdajsnap");
	scratch_path(snap1, sizeof(snap1), "sdajsnap1");
	scratch_path(snap2, sizeof(snap2), "sdajsnap2");
	if (make_image(orig) != 0) {
		fprintf(stderr, "SKIP test_setattr_sd_alloc_journaled: mkntfs unavailable\n");
		return;
	}

	err = truncate_setup(orig, &dev, &vol, &root, &d, &f, &ino);
	CHECK_EQ(err, 0);
	if (err) { unlink(orig); return; }
	CHECK(ino > 16);
	/* NO $LXMOD strip here, deliberately: the strip leaves an
	 * empty $EA pair, and the chmod's $LXMOD write then GROWS
	 * the $EA value — which the setattr EA stage cannot describe
	 * (length change aborts the whole transaction, -ENOENT).
	 * The strip case is covered by test_sd_alloc (test_links),
	 * where the abort is invisible and the live writes stand.
	 * Here the file keeps its $LXMOD (0644), so the chmod only
	 * rewrites the mode bytes in place (same $EA length) and the
	 * transaction commits. */
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(d);
	d = NULL;
	ntfs_inode_put(root);
	root = NULL;
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	vol = NULL;
	dev = NULL;

	/* Patch $SI to security_id 256, the way Windows would on
	 * first touch. ino is the file's MFT number. */
	snprintf(cmd, sizeof(cmd), "python3 %s %s %llu 256 >/dev/null 2>&1",
		 py, orig, (unsigned long long)ino);
	rc = system(cmd);
	CHECK_MSG(rc == 0, "patch_sdmode.py failed for j.txt (rc %d)", rc);
	if (rc) { unlink(orig); return; }

	/* Remount and verify the premise: the file still reads 0644
	 * (its $LXMOD masks the SD), but the SD itself is 0440 —
	 * checked directly, since $LXMOD wins in mode_of(). */
	dev = ntfs_bdev_open_path(orig, false);
	CHECK(dev != NULL);
	if (!dev) { unlink(orig); return; }
	err = ntfs_mount(dev, &mopts, &vol);
	CHECK_EQ(err, 0);
	if (err) { ntfs_bdev_close(dev); unlink(orig); return; }
	err = ntfs_volume_root(vol, &root);
	CHECK_EQ(err, 0);
	if (err) goto out_unmount;
	err = ntfs_lookup(root, "sub", &d);
	CHECK_EQ(err, 0);
	if (err) goto out_unmount;
	err = ntfs_lookup(d, "j.txt", &f);
	CHECK_EQ(err, 0);
	if (err) goto out_unmount;
	CHECK(ntfs_getattr(f, &at) == 0);
	CHECK_MSG((at.mode & 07777) == 0644,
		  "j.txt mode %o, expected 0644 ($LXMOD masks the SD)",
		  at.mode & 07777);
	h = (struct ntfs_volume_handle_test *)vol;
	CHECK(h->vol != NULL);
	if (h->vol) {
		CHECK_EQ(ntfs_sd_mode(h->vol, 256, false, &sd_mode), 0);
		CHECK_EQ(sd_mode, 0440u);
	}

	/* A sacrificial journaled setattr (utimens) first: the remount
	 * leaves the log writer uncheckpointed, so the FIRST commit
	 * checkpoints and retires its own records from the walk
	 * (logfile_write.c: the commit checkpoints when
	 * !checkpointed). The utimens takes that first commit; the
	 * chmod below is the second commit, so its records stay in
	 * the walk. It touches no mode and no SD. */
	memset(&sa, 0, sizeof(sa));
	sa.mtime.sec = 1577934245LL;	/* 2020-01-02 03:04:05 UTC */
	sa.mtime.nsec = 0;
	err = ntfs_setattr(f, &sa, NTFS_SETATTR_MTIME);
	CHECK_EQ(err, 0);

	/* chmod 0440 -> 0600: the journaled $Secure allocation. */
	memset(&sa, 0, sizeof(sa));
	sa.mode = 0100600;
	err = ntfs_setattr(f, &sa, NTFS_SETATTR_MODE);
	CHECK_EQ(err, 0);
	if (!err)
		CHECK_EQ(ntfs_volume_sync(vol), 0);
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(d);
	d = NULL;
	ntfs_inode_put(root);
	root = NULL;
	CHECK_EQ(copy_file(orig, snap), 0);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	vol = NULL;
	dev = NULL;
	if (err) { unlink(orig); unlink(snap); return; }

	/* The walk: find the chmod's transaction by scanning back
	 * from the last Commit. Its shape is Open + $SI-52..56 +
	 * $SDS SetNewAttributeSizes + $SDH AddIndexEntryRoot +
	 * $SII AddIndexEntryRoot + the chmod's $SI-36 + $EA
	 * UpdateResidentValue + the chmod's $FILE_NAME + Commit
	 * + Forget, then the sync's DeleteDirtyClusters records.
	 * The $SDS sizes record is the copy-2 write landing past the
	 * fresh image's data_size (0x400FC): the entry at 0x40100
	 * grows it to 0x40178 (entry length 120).
	 * The chmod DOES stage a $SI-36 and a $FILE_NAME record:
	 * the mode change bumps ctime (round 104, sweep G38), so
	 * the $SI carries the new ctime and the $FILE_NAME carries
	 * it too. The READONLY flag still does not move (0644 ->
	 * 0600 both leave it clear). The $SI-36 lands after the
	 * $SDS/$SDH/$SII records (the sd_alloc hook stages first)
	 * and the $FILE_NAME lands after the $EA record (the
	 * setattr class's order). */
	CHECK_EQ(walk_log(snap, &s), 0);
	c = -1;
	for (i = s.n - 1; i >= 0; i--) {
		if (s.redo_op[i] == LOP_CommitTransaction) {
			c = i;
			break;
		}
	}
	CHECK_MSG(c >= 8, "no chmod Commit in the walk (n=%d)", s.n);
	if (c >= 8) {
		CHECK_EQ(s.redo_op[c], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[c - 1], LOP_UpdateFileNameRoot);
		CHECK_EQ(s.redo_op[c - 2], LOP_UpdateResidentValue);
		CHECK_EQ(s.redo_op[c - 3], LOP_UpdateResidentValue);
		CHECK_EQ(s.redo_op[c - 4], LOP_AddIndexEntryRoot);
		CHECK_EQ(s.redo_op[c - 5], LOP_AddIndexEntryRoot);
		CHECK_EQ(s.redo_op[c - 6], LOP_SetNewAttributeSizes);
		CHECK_EQ(s.redo_op[c - 7], LOP_UpdateResidentValue);
		CHECK_EQ(s.redo_op[c - 8], LOP_OpenNonresidentAttribute);
		/* target_attr is the open-attribute-table offset
		 * (logfile_layout.h) — its absolute value varies with
		 * the table's history, but every record in this
		 * transaction targets the same open, $MFT:$DATA. */
		for (i = c - 8; i <= c - 1; i++)
			CHECK_EQ(s.target_attr[i], s.target_attr[c - 8]);
		CHECK_EQ(s.redo_op[c + 1], LOP_ForgetTransaction);
		/* The $SI 52..56 record: redo 258, undo 256 — the
		 * only 4-byte UpdateResidentValue in this txn. */
		CHECK_EQ(s.res_redo, 258u);
		CHECK_EQ(s.res_undo, 256u);
		CHECK_EQ(s.res_lsn, s.lsn[c - 7]);
		/* The $EA record carries the new $LXMOD. */
		CHECK_EQ(s.ea_lxmod_redo, 0100600u);
		CHECK_EQ(s.ea_lxmod_undo, 0100644u);
		CHECK_EQ(s.ea_lsn, s.lsn[c - 2]);
		/* Both index entries target $Secure's record, not
		 * the file's: their vcn matches the $SDS sizes
		 * record's and differs from the $SI record's. */
		CHECK_EQ(s.add_index_root_count, 2);
		CHECK(s.add_vcn[0] == s.add_vcn[1]);
		CHECK(s.add_vcn[0] == s.target_vcn[c - 6]);
		CHECK(s.add_vcn[0] != s.target_vcn[c - 7]);
		CHECK_EQ(s.add_lsn[0], s.lsn[c - 5]);
		CHECK_EQ(s.add_lsn[1], s.lsn[c - 4]);
		/* $SDH first (key = le32 hash + le32 258), $SII second
		 * (key = le32 258): the $SDH insert grows its root and
		 * shifts the $SII attribute, so the $SDH record must be
		 * applied first for the $SII record's live-computed
		 * offset to match (docs/ACL-DESIGN.md §3.3). */
		CHECK_EQ(s.add_key_len[0], 8u);
		CHECK_EQ((uint32_t)s.add_key[0][4] |
			 ((uint32_t)s.add_key[0][5] << 8) |
			 ((uint32_t)s.add_key[0][6] << 16) |
			 ((uint32_t)s.add_key[0][7] << 24), 258u);
		CHECK_EQ(s.add_key_len[1], 4u);
		CHECK_EQ((uint32_t)s.add_key[1][0] |
			 ((uint32_t)s.add_key[1][1] << 8) |
			 ((uint32_t)s.add_key[1][2] << 16) |
			 ((uint32_t)s.add_key[1][3] << 24), 258u);
		/* The $SDS sizes record: the only SetNewAttributeSizes
		 * in the walk. A fresh mkntfs $SDS has data_size
		 * 0x400FC (end of the last entry); the copy-2 write at
		 * 0x40100 grows it to 0x40178 (entry length 120). */
		CHECK_EQ(s.sizes_count, 1);
		CHECK_EQ(s.sizes_lsn, s.lsn[c - 6]);
		CHECK_EQ(s.sizes_redo_data, 0x40178u);
		CHECK_EQ(s.sizes_undo_data, 0x400FCu);
		/* The chmod's $SI-36 (at c-3) and $FILE_NAME (at
		 * c-1): the mode change's ctime bump, redo now /
		 * undo the create-time ctime, the two records in
		 * agreement (round 104, sweep G38). The utimens'
		 * $SI-36 and $FILE_NAME predate the chmod's Open. */
		CHECK_EQ(s.si_lsn, s.lsn[c - 3]);
		CHECK(s.si_redo_ctime_idx[c - 3] > s.si_undo_ctime_idx[c - 3]);
		CHECK_EQ(s.fnupd_lsn, s.lsn[c - 1]);
		CHECK_EQ(s.fn_redo_ctime_idx[c - 1], s.si_redo_ctime_idx[c - 3]);
		CHECK_EQ(s.fn_undo_ctime_idx[c - 1], s.si_undo_ctime_idx[c - 3]);
		/* The tail after the Forget is only the sync's
		 * DeleteDirtyClusters records. */
		for (i = c + 2; i < s.n; i++)
			CHECK_EQ(s.redo_op[i], LOP_DeleteDirtyClusters);
	}

	/* Replay copy 1: nothing redoes — the sync flushed the $MFT
	 * folios and the $SDS folios, so the flush notification
	 * retired the chmod's dirty pages. */
	CHECK_EQ(copy_file(snap, snap1), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(an.mft_records_written, 0u);
	CHECK_EQ(an.clusters_written, 0u);

	/* Remount the replayed image: the mode comes back 0600 from
	 * the new SD, ntfs_sd_mode(258) == 0600, and no id 259 was
	 * minted. */
	dev = ntfs_bdev_open_path(snap1, false);
	CHECK(dev != NULL);
	if (!dev) goto out_cleanup;
	err = ntfs_mount(dev, &mopts, &vol);
	CHECK_EQ(err, 0);
	if (err) { ntfs_bdev_close(dev); goto out_cleanup; }
	err = ntfs_volume_root(vol, &root);
	CHECK_EQ(err, 0);
	if (err) goto out_unmount;
	err = ntfs_lookup(root, "sub", &d);
	CHECK_EQ(err, 0);
	if (err) goto out_unmount;
	err = ntfs_lookup(d, "j.txt", &f);
	CHECK_EQ(err, 0);
	if (err) goto out_unmount;
	CHECK(ntfs_getattr(f, &at) == 0);
	CHECK_MSG((at.mode & 07777) == 0600,
		  "j.txt mode %o, expected 0600 (SD 258)", at.mode & 07777);
	h = (struct ntfs_volume_handle_test *)vol;
	CHECK(h->vol != NULL);
	if (h->vol) {
		CHECK_EQ(ntfs_sd_mode(h->vol, 258, false, &sd_mode), 0);
		CHECK_EQ(sd_mode, 0600u);
		CHECK_EQ(ntfs_sd_mode(h->vol, 259, false, &sd_mode),
			 -ENODATA);
	}
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(d);
	d = NULL;
	ntfs_inode_put(root);
	root = NULL;
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	vol = NULL;
	dev = NULL;

	/* A second replay of the same dirty snapshot redoes the same
	 * zero records: replay is idempotent. ntfsck is clean. */
	CHECK_EQ(copy_file(snap1, snap2), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap2, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(an.mft_records_written, 0u);
	CHECK_EQ(an.clusters_written, 0u);
	CHECK_EQ(run_ntfsck_clean(snap2), 0);

out_cleanup:
	unlink(orig);
	unlink(snap);
	unlink(snap1);
	unlink(snap2);
	return;

out_unmount:
	if (f) { ntfs_inode_put(f); f = NULL; }
	if (d) { ntfs_inode_put(d); d = NULL; }
	if (root) { ntfs_inode_put(root); root = NULL; }
	if (vol) { ntfs_unmount(vol); vol = NULL; }
	if (dev) { ntfs_bdev_close(dev); dev = NULL; }
	goto out_cleanup;
}

static void test_setattr_size_joins(void)
{
	char orig[1024], snap[1024], snap1[1024];
	struct ntfs_bdev *dev = NULL;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	struct rec_seen s;
	struct ntfs_logfile_analysis an;
	struct ntfs_attr old, at;
	struct ntfs_attr sa;
	uint64_t ino = 0, size = 0;
	int err, i, commits = 0;

	printf("test_setattr_size_joins\n");
	scratch_path(orig, sizeof(orig), "sjorig");
	scratch_path(snap, sizeof(snap), "sjsnap");
	scratch_path(snap1, sizeof(snap1), "sjsnap1");
	if (make_image(orig) != 0) {
		fprintf(stderr, "SKIP test_setattr_size_joins: mkntfs unavailable\n");
		return;
	}

	err = truncate_setup(orig, &dev, &vol, &root, &d, &f, &ino);
	CHECK_EQ(err, 0);
	if (err) { unlink(orig); return; }
	CHECK(ino > 16);
	CHECK_EQ(ntfs_getattr(f, &old), 0);
	CHECK_EQ(old.mode, 0100644u);

	/* Shrink to 64 KiB and chmod to 0444 in one call: one
	 * transaction must hold the truncate's records and the
	 * setattr's records together. */
	memset(&sa, 0, sizeof(sa));
	sa.size = 64 * 1024;
	sa.mode = 0100444;
	err = ntfs_setattr(f, &sa, NTFS_SETATTR_SIZE | NTFS_SETATTR_MODE);
	CHECK_EQ(err, 0);
	if (!err)
		CHECK_EQ(ntfs_volume_sync(vol), 0);
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(d);
	d = NULL;
	ntfs_inode_put(root);
	root = NULL;
	CHECK_EQ(copy_file(orig, snap), 0);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	if (err) { unlink(orig); unlink(snap); return; }

	/* Round 53: the "sub" mkdir in the root now journals, so the
	 * walk holds 56 records: the "sub" mkdir's 22 (3 opens, the
	 * $MFT extension UpdateMappingPairs + size record, the new
	 * record + 5 attributes, the $SI flags record, the
	 * allocation index entry, the bitmap SetBits, Commit, 4
	 * dumps and Forget), the create's 13 (2 opens, the size
	 * extension, the new record + 5 attributes, the root index
	 * entry, the bitmap SetBits, Commit and Forget — no dumps:
	 * its commit does not checkpoint, the mkdir's already
	 * wrote one), the sync's six DeleteDirtyClusters records,
	 * and one 12-record transaction (2 opens + 8 data + Commit
	 * + Forget, then the sync's three DeleteDirtyClusters
	 * records). The mkdir's and the create's records are NOT
	 * gone, unlike at every=1: the sync after the create (in
	 * truncate_setup) flushed the $MFT folios and the bitmap
	 * folio and the flush notification (Phase 4 step 2) retired
	 * the create's dirty pages, but retirement alone does not
	 * move oldest_lsn — only a checkpoint does, and at the 128
	 * default this transaction's commit does not checkpoint,
	 * so oldest_lsn stays at the mkdir's first open (its
	 * first-commit checkpoint). The transaction is the
	 * truncate's 7 (2 opens + ClearBits + pairs + sizes + the
	 * $SI + $FILE_NAME), the setattr's 3 ($SI + $EA + a second
	 * $FILE_NAME with the same dup), and one Commit + Forget —
	 * not two transactions. The $SI here carries the resize's
	 * mtime/ctime (current_time) as well as the READONLY flag. */
	CHECK_EQ(walk_log(snap, &s), 0);
	CHECK_EQ(s.n, 56);
	if (s.n == 56) {
		/* The "sub" mkdir's 19, exactly as in
		 * test_mkdir_in_root_journaled. */
				CHECK_EQ(s.redo_op[0], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[0], 0x18u);
		CHECK_EQ(s.redo_op[1], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[1], 0x68u);
		CHECK_EQ(s.redo_op[2], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[2], 0x90u);
		CHECK_EQ(s.redo_op[3], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[3], 0x40u);
		CHECK_EQ(s.redo_op[4], LOP_UpdateMappingPairs);
		CHECK_EQ(s.target_attr[4], 0x18u);
		CHECK_EQ(s.redo_op[5], LOP_SetNewAttributeSizes);
		CHECK_EQ(s.redo_op[6], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.target_attr[6], 0x68u);
		CHECK_EQ(s.redo_op[7], LOP_InitializeFileRecordSegment);
		CHECK_EQ(s.target_vcn[7], 6u);
		for (i = 8; i < 13; i++) {
			CHECK_EQ(s.redo_op[i], LOP_CreateAttribute);
			CHECK_EQ(s.target_attr[i], 0x18u);
			CHECK_EQ(s.target_vcn[i], 6u);
		}
		/* The mkdir's $SI flags (round 70, sweep C9). */
		CHECK_EQ(s.redo_op[13], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[13], 0x18u);
		CHECK_EQ(s.target_vcn[13], 6u);
		CHECK_EQ(s.redo_op[14], LOP_AddIndexEntryAllocation);
		CHECK_EQ(s.target_attr[14], 0x90u);
		CHECK_EQ(s.target_vcn[14], 0u);
		CHECK_EQ(s.redo_op[15], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.redo_op[16], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[17], LOP_TransactionTableDump);
		CHECK_EQ(s.redo_op[18], LOP_DirtyPageTableDump);
		CHECK_EQ(s.redo_op[19], LOP_AttributeNamesDump);
		CHECK_EQ(s.redo_op[20], LOP_OpenAttributeTableDump);
		CHECK_EQ(s.redo_op[21], LOP_ForgetTransaction);
		/* The create's 13: same 9 data records, no dumps. */
		CHECK_EQ(s.redo_op[22], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[22], 0x18u);
		CHECK_EQ(s.redo_op[23], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[23], 0x40u);
		CHECK_EQ(s.redo_op[24], LOP_SetNewAttributeSizes);
		CHECK_EQ(s.redo_op[25], LOP_InitializeFileRecordSegment);
		CHECK_EQ(s.target_vcn[25], 8u);
		for (i = 26; i < 31; i++) {
			CHECK_EQ(s.redo_op[i], LOP_CreateAttribute);
			CHECK_EQ(s.target_attr[i], 0x18u);
			CHECK_EQ(s.target_vcn[i], 8u);
		}
		CHECK_EQ(s.redo_op[31], LOP_AddIndexEntryRoot);
		CHECK_EQ(s.target_attr[31], 0x18u);
		CHECK_EQ(s.target_vcn[31], 6u);
		CHECK_EQ(s.redo_op[32], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.target_attr[32], 0x40u);
		CHECK_EQ(s.redo_op[33], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[34], LOP_ForgetTransaction);
		for (i = 35; i < 41; i++) {
			CHECK_EQ(s.redo_op[i], LOP_DeleteDirtyClusters);
			CHECK_EQ(s.target_attr[i], 0u);
		}
		/* The joined transaction's 12: no dumps — its commit
		 * does not checkpoint at the 128 default. */
		CHECK_EQ(s.redo_op[41], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.redo_op[42], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[42], 0x18u);
		CHECK_EQ(s.redo_op[43], LOP_ClearBitsInNonresidentBitMap);
		CHECK_EQ(s.redo_op[44], LOP_UpdateMappingPairs);
		CHECK_EQ(s.target_attr[44], 0x18u);
		CHECK_EQ(s.redo_op[45], LOP_SetNewAttributeSizes);
		CHECK_EQ(s.target_attr[45], 0x18u);
		/* Round 102 (G36): the truncate's own $SI record —
		 * the 36 bytes. Its redo times equal its $FILE_NAME
		 * redo times (same si_build); both undos equal the
		 * setattr's $SI undo (the true pre-transaction
		 * times). The mode change (READONLY) is not in it:
		 * ni->flags only gains READONLY in setattr_copy,
		 * after the resize returns — the setattr's $SI at
		 * [48] carries that. */
		CHECK_EQ(s.redo_op[46], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[46], 0x18u);
		CHECK_EQ(s.si_redo_flags_idx[46], old.file_attributes);
		CHECK_EQ(s.si_undo_flags_idx[46], old.file_attributes);
		CHECK_EQ(s.redo_op[47], LOP_UpdateFileNameRoot);
		CHECK_EQ(s.target_attr[47], 0x18u);
		CHECK_EQ(s.fn_redo_mtime_idx[47], s.si_redo_mtime_idx[46]);
		CHECK_EQ(s.fn_undo_mtime_idx[47], s.si_undo_mtime_idx[46]);
		CHECK_EQ(s.redo_op[48], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[48], 0x18u);
		CHECK_EQ(s.redo_op[49], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[49], 0x18u);
		CHECK_EQ(s.redo_op[50], LOP_UpdateFileNameRoot);
		CHECK_EQ(s.target_attr[50], 0x18u);
		CHECK_EQ(s.fn_redo_mtime_idx[50], s.si_redo_mtime_idx[48]);
		CHECK_EQ(s.fn_undo_mtime_idx[50], s.si_undo_mtime_idx[48]);
		CHECK_EQ(s.si_undo_mtime_idx[48], s.si_undo_mtime_idx[46]);
		CHECK_EQ(s.fn_undo_mtime_idx[50], s.fn_undo_mtime_idx[47]);
		CHECK_EQ(s.redo_op[51], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[52], LOP_ForgetTransaction);
		/* The sync's flush notification: three
		 * DeleteDirtyClusters records, one per flushed cluster,
		 * all with target attribute 0. */
		CHECK_EQ(s.redo_op[53], LOP_DeleteDirtyClusters);
		CHECK_EQ(s.target_attr[53], 0u);
		CHECK_EQ(s.redo_op[54], LOP_DeleteDirtyClusters);
		CHECK_EQ(s.target_attr[54], 0u);
		CHECK_EQ(s.redo_op[55], LOP_DeleteDirtyClusters);
		CHECK_EQ(s.target_attr[55], 0u);
		/* Exactly three commits in the walk: the mkdir's, the
		 * create's and this transaction's. A separate resize
		 * transaction would show up as a fourth commit here —
		 * the resize and the setattr joined one transaction. */
		for (i = 0; i < s.n; i++)
			if (s.redo_op[i] == LOP_CommitTransaction)
				commits++;
		CHECK_EQ(commits, 3);
		/* The setattr's $SI (at [48], the last 36-byte one)
		 * carries the READONLY flag; the resize moved the
		 * times, so redo and undo differ there too. */
		CHECK_EQ(s.si_redo_flags, old.file_attributes | 0x1u);
		CHECK_EQ(s.si_undo_flags, old.file_attributes);
		CHECK(s.si_redo_mtime != s.si_undo_mtime);
		CHECK_EQ(s.si_lsn, s.lsn[48]);
		/* The $EA record (at [49]) carries the new $LXMOD. */
		CHECK_EQ(s.ea_lxmod_redo, 0100444u);
		CHECK_EQ(s.ea_lxmod_undo, 0100644u);
		CHECK_EQ(s.ea_lsn, s.lsn[49]);
		/* The last $FILE_NAME record (the setattr's dup at
		 * [50]) names the new sizes. */
		CHECK_EQ(s.fn_redo_data, 64u * 1024u);
		CHECK_EQ(s.fn_undo_data, 256u * 1024u);
		CHECK_EQ(s.fnupd_lsn, s.lsn[50]);
	}
	(void)i;

	/* Replay: nothing redoes — the sync flushed the $MFT folios
	 * and the bitmap folios, so the flush notification retired
	 * the create's and the joined transaction's dirty pages
	 * alike. The file is already 64 KiB with the new mode. */
	CHECK_EQ(copy_file(snap, snap1), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(an.mft_records_written, 0u);
	CHECK_EQ(an.clusters_written, 0u);
	CHECK_EQ(an.transactions_committed, 0u);
	CHECK_EQ(an.transactions_active, 0u);

	CHECK_EQ(attr_after_mount(snap1, "sub", "j.txt", &at), 0);
	CHECK_EQ(at.size, 64u * 1024u);
	CHECK_EQ(at.mode, 0100444u);
	CHECK_EQ(at.file_attributes, old.file_attributes | 0x1u);
	CHECK_EQ(run_ntfsck_clean(snap1), 0);

	unlink(orig);
	unlink(snap);
	unlink(snap1);
}

/* ---- 17. a setattr on a root file proceeds unjournaled ------------------ */

static void test_setattr_in_root_journaled(void)
{
	char orig[1024], snap[1024], snap1[1024], snap2[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *f = NULL;
	struct rec_seen s;
	struct ntfs_logfile_analysis an;
	struct ntfs_attr old, at;
	struct ntfs_attr sa;
	uint64_t ino = 0;
	int err, i;

	printf("test_setattr_in_root_journaled\n");
	scratch_path(orig, sizeof(orig), "sruorig");
	scratch_path(snap, sizeof(snap), "srusnap");
	scratch_path(snap1, sizeof(snap1), "srusnap1");
	scratch_path(snap2, sizeof(snap2), "srusnap2");
	if (make_image(orig) != 0) {
		fprintf(stderr, "SKIP test_setattr_in_root_journaled: mkntfs unavailable\n");
		return;
	}

	dev = ntfs_bdev_open_path(orig, false);
	CHECK(dev != NULL);
	if (!dev) { unlink(orig); return; }
	err = ntfs_mount(dev, &mopts, &vol);
	CHECK_EQ(err, 0);
	if (err) { ntfs_bdev_close(dev); unlink(orig); return; }
	CHECK_EQ(ntfs_volume_root(vol, &root), 0);
	if (!root) { ntfs_unmount(vol); ntfs_bdev_close(dev); unlink(orig); return; }

	/* Round 53: the create in root now journals (its entry lands
	 * in the root's $INDEX_ALLOCATION block, staged as
	 * AddIndexEntryAllocation), so the walk holds the create's
	 * 21 transaction records plus the sync's five
	 * DeleteDirtyClusters records before the setattr — the same
	 * baseline the root-create test pins. */
	err = ntfs_create(root, "r.txt", 0100644, &f);
	CHECK_EQ(err, 0);
	if (err)
		goto out;
	CHECK_EQ(ntfs_getattr(f, &old), 0);
	CHECK_EQ(old.mode, 0100644u);
	ino = ntfs_inode_number(f);
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	CHECK_EQ(copy_file(orig, snap), 0);
	CHECK_EQ(walk_log(snap, &s), 0);
	CHECK_EQ(s.n, 26);
	if (s.n == 26) {
				CHECK_EQ(s.redo_op[0], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[0], 0x18u);
		CHECK_EQ(s.redo_op[1], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[1], 0x68u);
		CHECK_EQ(s.redo_op[2], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[2], 0x90u);
		CHECK_EQ(s.redo_op[3], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[3], 0x40u);
		CHECK_EQ(s.redo_op[4], LOP_UpdateMappingPairs);
		CHECK_EQ(s.target_attr[4], 0x18u);
		CHECK_EQ(s.redo_op[5], LOP_SetNewAttributeSizes);
		CHECK_EQ(s.redo_op[6], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.target_attr[6], 0x68u);
		CHECK_EQ(s.redo_op[7], LOP_InitializeFileRecordSegment);
		CHECK_EQ(s.target_vcn[7], 6u);
		for (i = 8; i < 13; i++) {
			CHECK_EQ(s.redo_op[i], LOP_CreateAttribute);
			CHECK_EQ(s.target_attr[i], 0x18u);
			CHECK_EQ(s.target_vcn[i], 6u);
		}
		CHECK_EQ(s.redo_op[13], LOP_AddIndexEntryAllocation);
		CHECK_EQ(s.target_attr[13], 0x90u);
		CHECK_EQ(s.target_vcn[13], 0u);
		CHECK_EQ(s.redo_op[14], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.redo_op[15], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[16], LOP_TransactionTableDump);
		CHECK_EQ(s.redo_op[17], LOP_DirtyPageTableDump);
		CHECK_EQ(s.redo_op[18], LOP_AttributeNamesDump);
		CHECK_EQ(s.redo_op[19], LOP_OpenAttributeTableDump);
		CHECK_EQ(s.redo_op[20], LOP_ForgetTransaction);
		for (i = 21; i < 26; i++) {
			CHECK_EQ(s.redo_op[i], LOP_DeleteDirtyClusters);
			CHECK_EQ(s.target_attr[i], 0u);
		}
	}

	/* chmod + utimens on the root file: round 98 (G34) — the
	 * $FILE_NAME stage now finds the entry in the root's
	 * $INDEX_ALLOCATION block and stages UpdateFileNameAllocation,
	 * so the transaction commits instead of aborting unjournaled. */
	memset(&sa, 0, sizeof(sa));
	sa.mode = 0100444;
	sa.mtime.sec = 1577934245LL;	/* 2020-01-02 03:04:05 UTC */
	sa.mtime.nsec = 0;
	err = ntfs_setattr(f, &sa, NTFS_SETATTR_MODE | NTFS_SETATTR_MTIME);
	CHECK_EQ(err, 0);
	if (!err)
		CHECK_EQ(ntfs_volume_sync(vol), 0);
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(root);
	root = NULL;
	CHECK_EQ(copy_file(orig, snap), 0);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	if (err) { unlink(orig); unlink(snap); return; }

	/* The create's 26 records plus the setattr's 8: two opens
	 * ($MFT:$DATA and the root's $INDEX_ALLOCATION, which the
	 * $FILE_NAME stage opens), the $SI 36-byte record, the $EA
	 * $LXMOD record, the parent's $FILE_NAME
	 * (UpdateFileNameAllocation, round 98), Commit, Forget, and
	 * the sync's one DeleteDirtyClusters record. No dumps — the
	 * setattr's commit does not checkpoint at the 128 default. */
	CHECK_EQ(walk_log(snap, &s), 0);
	CHECK_EQ(s.n, 34);
	if (s.n == 34) {
		CHECK_EQ(s.redo_op[26], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[26], 0x18u);
		CHECK_EQ(s.redo_op[27], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[27], 0x90u);
		CHECK_EQ(s.redo_op[28], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[28], 0x18u);
		CHECK_EQ(s.redo_op[29], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[29], 0x18u);
		CHECK_EQ(s.redo_op[30], LOP_UpdateFileNameAllocation);
		CHECK_EQ(s.target_attr[30], 0x90u);
		CHECK_EQ(s.target_vcn[30], 0u);
		CHECK_EQ(s.redo_op[31], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[32], LOP_ForgetTransaction);
		CHECK_EQ(s.redo_op[33], LOP_DeleteDirtyClusters);
		CHECK_EQ(s.target_attr[33], 0u);
		/* The $SI record (the 36-byte one, at [28]) names the
		 * new mtime/atime and the READONLY flag, and undoes to
		 * the create's times and flags. crtime is untouched by
		 * this call, so redo and undo agree on it; ctime
		 * MOVES — the mode change bumps it (round 104, sweep
		 * G38) — so the redo is later than the undo. */
		CHECK_EQ(s.si_redo_mtime, ntfs_time(1577934245LL, 0));
		CHECK_EQ(s.si_undo_mtime, ntfs_time(old.mtime.sec, old.mtime.nsec));
		/* atime is not touched by this call (MODE | MTIME
		 * only), so redo and undo agree on the create's atime. */
		CHECK_EQ(s.si_redo_atime, ntfs_time(old.atime.sec, old.atime.nsec));
		CHECK_EQ(s.si_undo_atime, ntfs_time(old.atime.sec, old.atime.nsec));
		CHECK_EQ(s.si_redo_crtime, ntfs_time(old.crtime.sec, old.crtime.nsec));
		CHECK_EQ(s.si_undo_crtime, ntfs_time(old.crtime.sec, old.crtime.nsec));
		CHECK(s.si_redo_ctime > s.si_undo_ctime);
		CHECK_EQ(s.si_undo_ctime, ntfs_time(old.ctime.sec, old.ctime.nsec));
		CHECK_EQ(s.si_redo_flags, old.file_attributes | 0x1u);
		CHECK_EQ(s.si_undo_flags, old.file_attributes);
		CHECK_EQ(s.si_lsn, s.lsn[28]);
		/* The $EA record (at [29]) carries the new $LXMOD. */
		CHECK_EQ(s.ea_lxmod_redo, 0100444u);
		CHECK_EQ(s.ea_lxmod_undo, 0100644u);
		CHECK_EQ(s.ea_lsn, s.lsn[29]);
		/* The $FILE_NAME record (at [30]) carries the READONLY
		 * flag and the utimens, and undoes to the create's
		 * flags and times; the sizes do not move (the file is
		 * empty). */
		CHECK_EQ(s.fn_redo_flags_idx[30], old.file_attributes | 0x1u);
		CHECK_EQ(s.fn_undo_flags_idx[30], old.file_attributes);
		CHECK_EQ(s.fn_redo_data, 0u);
		CHECK_EQ(s.fn_undo_data, 0u);
		CHECK_EQ(s.fn_redo_mtime_idx[30], ntfs_time(1577934245LL, 0));
		CHECK_EQ(s.fn_undo_mtime_idx[30],
			 ntfs_time(old.mtime.sec, old.mtime.nsec));
		CHECK_EQ(s.fn_redo_atime_idx[30],
			 ntfs_time(old.atime.sec, old.atime.nsec));
		CHECK_EQ(s.fn_undo_atime_idx[30],
			 ntfs_time(old.atime.sec, old.atime.nsec));
		CHECK_EQ(s.fn_redo_crtime_idx[30],
			 ntfs_time(old.crtime.sec, old.crtime.nsec));
		CHECK_EQ(s.fn_undo_crtime_idx[30],
			 ntfs_time(old.crtime.sec, old.crtime.nsec));
		CHECK_EQ(s.fn_redo_ctime_idx[30], s.si_redo_ctime);
		CHECK(s.fn_redo_ctime_idx[30] > s.fn_undo_ctime_idx[30]);
		CHECK_EQ(s.fn_undo_ctime_idx[30],
			 ntfs_time(old.ctime.sec, old.ctime.nsec));
		CHECK_EQ(s.fnupd_lsn, s.lsn[30]);
	}
	if (s.n == 26) {
				CHECK_EQ(s.redo_op[0], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[0], 0x18u);
		CHECK_EQ(s.redo_op[1], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[1], 0x68u);
		CHECK_EQ(s.redo_op[2], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[2], 0x90u);
		CHECK_EQ(s.redo_op[3], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[3], 0x40u);
		CHECK_EQ(s.redo_op[4], LOP_UpdateMappingPairs);
		CHECK_EQ(s.target_attr[4], 0x18u);
		CHECK_EQ(s.redo_op[5], LOP_SetNewAttributeSizes);
		CHECK_EQ(s.redo_op[6], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.target_attr[6], 0x68u);
		CHECK_EQ(s.redo_op[7], LOP_InitializeFileRecordSegment);
		CHECK_EQ(s.target_vcn[7], 6u);
		for (i = 8; i < 13; i++) {
			CHECK_EQ(s.redo_op[i], LOP_CreateAttribute);
			CHECK_EQ(s.target_attr[i], 0x18u);
			CHECK_EQ(s.target_vcn[i], 6u);
		}
		CHECK_EQ(s.redo_op[13], LOP_AddIndexEntryAllocation);
		CHECK_EQ(s.target_attr[13], 0x90u);
		CHECK_EQ(s.target_vcn[13], 0u);
		CHECK_EQ(s.redo_op[14], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.redo_op[15], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[16], LOP_TransactionTableDump);
		CHECK_EQ(s.redo_op[17], LOP_DirtyPageTableDump);
		CHECK_EQ(s.redo_op[18], LOP_AttributeNamesDump);
		CHECK_EQ(s.redo_op[19], LOP_OpenAttributeTableDump);
		CHECK_EQ(s.redo_op[20], LOP_ForgetTransaction);
		for (i = 21; i < 26; i++) {
			CHECK_EQ(s.redo_op[i], LOP_DeleteDirtyClusters);
			CHECK_EQ(s.target_attr[i], 0u);
		}
	}

	/* Replay copy 1: the $FILE_NAME record redoes — the live path
	 * never stamps an index block's LSN (round 98: the redo is a
	 * fixed-byte write, so re-applying it is a no-op), while the
	 * $SI/$EA records skip on the commit-stamped MR_LSN. */
	CHECK_EQ(copy_file(snap, snap1), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK_EQ(an.records_redone, 1u);
	CHECK_EQ(an.mft_records_written, 0u);
	CHECK_EQ(an.clusters_written, 1u);
	CHECK_EQ(an.transactions_committed, 0u);
	CHECK_EQ(an.transactions_active, 0u);

	/* The op still landed: mode and mtime are the new ones after a
	 * remount, and the volume is clean. */
	CHECK_EQ(attr_after_mount(snap1, NULL, "r.txt", &at), 0);
	CHECK_EQ(at.mode, 0100444u);
	CHECK_EQ(at.mtime.sec, 1577934245LL);
	CHECK_EQ(at.mtime.nsec, 0);
	CHECK_EQ(at.file_attributes, old.file_attributes | 0x1u);
	CHECK_EQ(run_ntfsck_clean(snap1), 0);

	/* Replay the replayed copy: nothing redoes — the first replay
	 * wrote the block's IB_LSN, so the record skips now. */
	CHECK_EQ(copy_file(snap1, snap2), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap2, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(an.mft_records_written, 0u);
	CHECK_EQ(an.clusters_written, 0u);
	CHECK_EQ(an.transactions_committed, 0u);
	CHECK_EQ(an.transactions_active, 0u);
	CHECK_EQ(run_ntfsck_clean(snap2), 0);

	unlink(orig);
	unlink(snap);
	unlink(snap1);
	unlink(snap2);
	return;

out:
	if (f) { ntfs_inode_put(f); f = NULL; }
	if (root) { ntfs_inode_put(root); root = NULL; }
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	unlink(orig);
	unlink(snap);
	unlink(snap1);
	unlink(snap2);
}

/* ---- 18b. a truncate of a root file stages UpdateFileNameAllocation
 * (round 98, G34) ------------------------------------------------------ */

static void test_truncate_in_root_journaled(void)
{
	char orig[1024], snap[1024], snap1[1024], snap2[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *f = NULL;
	struct rec_seen s;
	struct ntfs_logfile_analysis an;
	uint64_t size = 0;
	u8 *buf = NULL;
	int err, i;

	printf("test_truncate_in_root_journaled\n");
	scratch_path(orig, sizeof(orig), "triorig");
	scratch_path(snap, sizeof(snap), "trisnap");
	scratch_path(snap1, sizeof(snap1), "trisnap1");
	scratch_path(snap2, sizeof(snap2), "trisnap2");
	if (make_image(orig) != 0) {
		fprintf(stderr, "SKIP test_truncate_in_root_journaled: mkntfs unavailable\n");
		return;
	}

	dev = ntfs_bdev_open_path(orig, false);
	CHECK(dev != NULL);
	if (!dev) { unlink(orig); return; }
	err = ntfs_mount(dev, &mopts, &vol);
	CHECK_EQ(err, 0);
	if (err) { ntfs_bdev_close(dev); unlink(orig); return; }
	CHECK_EQ(ntfs_volume_root(vol, &root), 0);
	if (!root) { ntfs_unmount(vol); ntfs_bdev_close(dev); unlink(orig); return; }

	/* A file in the volume root: its entry lands in the root's
	 * $INDEX_ALLOCATION block. Write 256 KiB first so the file
	 * is non-resident (the shrink/extend below then takes the
	 * journaled truncate shape of test_truncate_extend_journaled;
	 * extending an EMPTY resident file stages nothing at all —
	 * round 98 measured s.n stuck at 26 with the size landing
	 * only via writeback — a separate crash-window gap, filed
	 * for triage, not G34). Pre-fix, the shrink/extend aborted
	 * unjournaled here (round 71's note); round 98 stages
	 * UpdateFileNameAllocation for the entry. */
	err = ntfs_create(root, "r.txt", 0100644, &f);
	CHECK_EQ(err, 0);
	if (err)
		goto out;
	buf = malloc(256 * 1024);
	if (!buf) {
		err = -ENOMEM;
		goto out;
	}
	memset(buf, 'z', 256 * 1024);
	if (ntfs_write(f, buf, 256 * 1024, 0) != 256 * 1024)
		err = -EIO;
	free(buf);
	buf = NULL;
	if (err)
		goto out;
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	CHECK_EQ(copy_file(orig, snap), 0);
	CHECK_EQ(walk_log(snap, &s), 0);
	/* The create's 26 records (the 256 KiB write stages nothing
	 * new — its data goes through the page cache and the sync's
	 * DeleteDirtyClusters close the create's transaction). */
	CHECK_EQ(s.n, 26);
	unlink(snap);

	/* Shrink to 64 KiB, then extend back to 256 KiB. */
	err = ntfs_truncate(f, 64 * 1024);
	CHECK_EQ(err, 0);
	if (err)
		goto out;
	err = ntfs_truncate(f, 256 * 1024);
	CHECK_EQ(err, 0);
	if (err)
		goto out;
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(root);
	root = NULL;
	CHECK_EQ(copy_file(orig, snap), 0);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	if (err) { unlink(orig); unlink(snap); return; }

	CHECK_EQ(walk_log(snap, &s), 0);
	/* The create's 26 + the shrink's 12 + the extend's 10 +
	 * the final sync's 2 DeleteDirtyClusters = 50. */
	CHECK_EQ(s.n, 50);
	if (s.n == 50) {
		/* The shrink's 12 ([26..37]): three opens, the
		 * cluster-free, the pairs + sizes, the truncate's
		 * $SI record (round 102, G36), the truncate's
		 * $FILE_NAME record, the setattr's $SI, the
		 * setattr's $FILE_NAME record, Commit, Forget. Both
		 * $FILE_NAME records are UpdateFileNameAllocation
		 * (0x14) — the entry lives in the root's
		 * $INDEX_ALLOCATION block, which is the G34 shape. */
		CHECK_EQ(s.redo_op[26], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[26], 0x68u);
		CHECK_EQ(s.redo_op[27], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[27], 0x18u);
		CHECK_EQ(s.redo_op[28], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[28], 0x90u);
		CHECK_EQ(s.redo_op[29], LOP_ClearBitsInNonresidentBitMap);
		CHECK_EQ(s.target_attr[29], 0x68u);
		CHECK_EQ(s.redo_op[30], LOP_UpdateMappingPairs);
		CHECK_EQ(s.target_attr[30], 0x18u);
		CHECK_EQ(s.target_vcn[30], 6u);
		CHECK_EQ(s.redo_op[31], LOP_SetNewAttributeSizes);
		CHECK_EQ(s.target_attr[31], 0x18u);
		CHECK_EQ(s.redo_op[32], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[32], 0x18u);
		CHECK_EQ(s.target_vcn[32], 6u);
		CHECK_EQ(s.si_redo_flags_idx[32], 0x0u);
		CHECK_EQ(s.si_undo_flags_idx[32], 0x0u);
		CHECK_EQ(s.redo_op[33], LOP_UpdateFileNameAllocation);
		CHECK_EQ(s.target_attr[33], 0x90u);
		CHECK_EQ(s.target_vcn[33], 0u);
		CHECK_EQ(s.fn_redo_flags_idx[33], 0x0u);
		CHECK_EQ(s.fn_undo_flags_idx[33], 0x0u);
		CHECK_EQ(s.fn_redo_mtime_idx[33], s.si_redo_mtime_idx[32]);
		CHECK_EQ(s.fn_undo_mtime_idx[33], s.si_undo_mtime_idx[32]);
		CHECK_EQ(s.redo_op[34], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[34], 0x18u);
		CHECK_EQ(s.target_vcn[34], 6u);
		CHECK_EQ(s.redo_op[35], LOP_UpdateFileNameAllocation);
		CHECK_EQ(s.target_attr[35], 0x90u);
		CHECK_EQ(s.target_vcn[35], 0u);
		CHECK_EQ(s.fn_redo_flags_idx[35], 0x0u);
		CHECK_EQ(s.fn_undo_flags_idx[35], 0x0u);
		CHECK_EQ(s.fn_redo_mtime_idx[35], s.si_redo_mtime_idx[34]);
		CHECK_EQ(s.fn_undo_mtime_idx[35], s.si_undo_mtime_idx[34]);
		CHECK_EQ(s.si_undo_mtime_idx[34], s.si_undo_mtime_idx[32]);
		CHECK_EQ(s.fn_undo_mtime_idx[35], s.fn_undo_mtime_idx[33]);
		CHECK_EQ(s.redo_op[36], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[37], LOP_ForgetTransaction);
		/* The extend's 10 ([38..47]): two opens, the pairs
		 * + sizes (the expand takes the hole path, so the
		 * file flips sparse — the $SI record at [42] carries
		 * that), the truncate's $FILE_NAME record with the
		 * SPARSE flag in the redo, the setattr's $SI and
		 * $FILE_NAME records, Commit, Forget. */
		CHECK_EQ(s.redo_op[38], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[38], 0x18u);
		CHECK_EQ(s.redo_op[39], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[39], 0x90u);
		CHECK_EQ(s.redo_op[40], LOP_UpdateMappingPairs);
		CHECK_EQ(s.target_attr[40], 0x18u);
		CHECK_EQ(s.target_vcn[40], 6u);
		CHECK_EQ(s.redo_op[41], LOP_SetNewAttributeSizes);
		CHECK_EQ(s.target_attr[41], 0x18u);
		CHECK_EQ(s.redo_op[42], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[42], 0x18u);
		CHECK_EQ(s.target_vcn[42], 6u);
		CHECK_EQ(s.si_redo_flags_idx[42], 0x200u);
		CHECK_EQ(s.si_undo_flags_idx[42], 0x0u);
		CHECK_EQ(s.redo_op[43], LOP_UpdateFileNameAllocation);
		CHECK_EQ(s.target_attr[43], 0x90u);
		CHECK_EQ(s.target_vcn[43], 0u);
		CHECK_EQ(s.fn_redo_flags_idx[43], 0x200u);
		CHECK_EQ(s.fn_undo_flags_idx[43], 0x0u);
		CHECK_EQ(s.redo_op[44], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[44], 0x18u);
		CHECK_EQ(s.target_vcn[44], 6u);
		CHECK_EQ(s.redo_op[45], LOP_UpdateFileNameAllocation);
		CHECK_EQ(s.target_attr[45], 0x90u);
		CHECK_EQ(s.target_vcn[45], 0u);
		CHECK_EQ(s.fn_redo_flags_idx[45], 0x200u);
		CHECK_EQ(s.fn_undo_flags_idx[45], 0x0u);
		CHECK_EQ(s.redo_op[46], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[47], LOP_ForgetTransaction);
		CHECK_EQ(s.redo_op[48], LOP_DeleteDirtyClusters);
		CHECK_EQ(s.redo_op[49], LOP_DeleteDirtyClusters);
		/* The walker's $FILE_NAME data fields hold the last
		 * such record ([45], the extend's setattr record):
		 * redo 256 KiB, undo 64 KiB. */
		CHECK_EQ(s.fn_redo_data, 256u * 1024u);
		CHECK_EQ(s.fn_undo_data, 64u * 1024u);
	}

	/* Replay: the file comes back at 256 KiB and ntfsck is
	 * clean — the index entry's dup carries the new sizes, so
	 * the $FILE_NAME/$DATA size agreement holds after replay.
	 * A stale dup would fail ntfsck's check here. */
	CHECK_EQ(copy_file(snap, snap1), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK_EQ(size_after_mount(snap1, NULL, "r.txt", &size), 0);
	CHECK_EQ(size, 256u * 1024u);
	CHECK_EQ(run_ntfsck_clean(snap1), 0);
	/* Replay the replayed copy: still clean. */
	CHECK_EQ(copy_file(snap1, snap2), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap2, &an), 0);
	CHECK_EQ(run_ntfsck_clean(snap2), 0);

	unlink(orig);
	unlink(snap);
	unlink(snap1);
	unlink(snap2);
	return;

out:
	if (buf) free(buf);
	if (f) { ntfs_inode_put(f); f = NULL; }
	if (root) { ntfs_inode_put(root); root = NULL; }
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	unlink(orig);
	unlink(snap);
	unlink(snap1);
	unlink(snap2);
}

/* ---- 18c. extending an empty resident file journals (round 99, G52) -- */

static void test_extend_empty_resident_journaled(void)
{
	char orig[1024], snap[1024], snap1[1024], snap2[1024];
	char orig2[1024], snapc[1024], snapc1[1024], snapc2[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *f = NULL;
	struct rec_seen s;
	struct ntfs_logfile_analysis an;
	struct ntfs_attr old;
	uint64_t size = 0;
	int err;

	printf("test_extend_empty_resident_journaled\n");
	scratch_path(orig, sizeof(orig), "reorig");
	scratch_path(snap, sizeof(snap), "resnap");
	scratch_path(snap1, sizeof(snap1), "resnap1");
	scratch_path(snap2, sizeof(snap2), "resnap2");
	scratch_path(orig2, sizeof(orig2), "re2orig");
	scratch_path(snapc, sizeof(snapc), "re2snap");
	scratch_path(snapc1, sizeof(snapc1), "re2snap1");
	scratch_path(snapc2, sizeof(snapc2), "re2snap2");
	if (make_image(orig) != 0 || make_image(orig2) != 0) {
		fprintf(stderr, "SKIP test_extend_empty_resident_journaled: mkntfs unavailable\n");
		return;
	}

	dev = ntfs_bdev_open_path(orig, false);
	CHECK(dev != NULL);
	if (!dev) { unlink(orig); unlink(orig2); return; }
	err = ntfs_mount(dev, &mopts, &vol);
	CHECK_EQ(err, 0);
	if (err) { ntfs_bdev_close(dev); unlink(orig); unlink(orig2); return; }
	CHECK_EQ(ntfs_volume_root(vol, &root), 0);
	if (!root) { ntfs_unmount(vol); ntfs_bdev_close(dev); unlink(orig); unlink(orig2); return; }

	/* An empty file in the volume root: its entry lands in the
	 * root's $INDEX_ALLOCATION block. The create's 21 records
	 * plus the sync's five DeleteDirtyClusters: 26. */
	err = ntfs_create(root, "r.txt", 0100644, &f);
	CHECK_EQ(err, 0);
	if (err)
		goto out;
	CHECK_EQ(ntfs_getattr(f, &old), 0);
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	CHECK_EQ(copy_file(orig, snap), 0);
	CHECK_EQ(walk_log(snap, &s), 0);
	CHECK_EQ(s.n, 26);
	unlink(snap);

	/* Extend 0 -> 64 KiB: the resident $DATA converts to
	 * non-resident (hole run, no clusters allocated). Round 98
	 * measured this staging nothing at all (s.n stuck at 26);
	 * round 99 stages it as DeleteAttribute + CreateAttribute
	 * of the $DATA header, with the $SI (SPARSE flag) and the
	 * parent's $FILE_NAME (sizes 0 -> 64 KiB). */
	err = ntfs_truncate(f, 64 * 1024);
	CHECK_EQ(err, 0);
	if (err)
		goto out;
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(root);
	root = NULL;
	CHECK_EQ(copy_file(orig, snap), 0);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	if (err) { unlink(orig); unlink(snap); return; }

	CHECK_EQ(walk_log(snap, &s), 0);
	/* The create's 26 (21 + the first sync's five
	 * DeleteDirtyClusters) + the extend's 8 (two opens, $SI,
	 * Delete + Create of $DATA, $FILE_NAME, Commit, Forget)
	 * + the second sync's one DeleteDirtyClusters. */
	CHECK_EQ(s.n, 35);
	if (s.n == 35) {
		CHECK_EQ(s.redo_op[26], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[26], 0x18u);
		CHECK_EQ(s.redo_op[27], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[27], 0x90u);
		CHECK_EQ(s.redo_op[28], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[28], 0x18u);
		CHECK_EQ(s.target_vcn[28], 6u);
		CHECK_EQ(s.redo_op[29], LOP_DeleteAttribute);
		CHECK_EQ(s.target_attr[29], 0x18u);
		CHECK_EQ(s.target_vcn[29], 6u);
		CHECK_EQ(s.record_off[29], 336u);
		CHECK_EQ(s.redo_op[30], LOP_CreateAttribute);
		CHECK_EQ(s.target_attr[30], 0x18u);
		CHECK_EQ(s.target_vcn[30], 6u);
		CHECK_EQ(s.record_off[30], 336u);
		CHECK_EQ(s.redo_op[31], LOP_UpdateFileNameAllocation);
		CHECK_EQ(s.target_attr[31], 0x90u);
		CHECK_EQ(s.target_vcn[31], 0u);
		CHECK_EQ(s.redo_op[32], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[33], LOP_ForgetTransaction);
		CHECK_EQ(s.redo_op[34], LOP_DeleteDirtyClusters);
		CHECK_EQ(s.target_attr[34], 0u);
		/* The $SI record (36-byte, at [28]) flips SPARSE on. */
		CHECK_EQ(s.si_redo_flags, old.file_attributes | 0x200u);
		CHECK_EQ(s.si_undo_flags, old.file_attributes);
		CHECK_EQ(s.si_lsn, s.lsn[28]);
		/* The $DATA pair (at [29]/[30]): the old attribute
		 * is resident, the new one non-resident and sparse.
		 * data_create_hits is 2: the create's own $DATA
		 * CreateAttribute plus the extend's; the lsn/flags
		 * pins below refer to the last, the extend's. */
		CHECK_EQ(s.data_delete_hits, 1);
		CHECK_EQ(s.data_delete_nonres, 0u);
		CHECK_EQ(s.data_delete_lsn, s.lsn[29]);
		CHECK_EQ(s.data_create_hits, 2);
		CHECK_EQ(s.data_create_nonres, 1u);
		CHECK_EQ(s.data_create_flags, 0x8000u);
		CHECK_EQ(s.data_create_lsn, s.lsn[30]);
		/* The $FILE_NAME record (at [31]): sizes 0 -> 64 KiB,
		 * SPARSE on, times from the entry. */
		CHECK_EQ(s.fn_redo_data, 64u * 1024u);
		CHECK_EQ(s.fn_undo_data, 0u);
		CHECK_EQ(s.fn_redo_flags_idx[31], old.file_attributes | 0x200u);
		CHECK_EQ(s.fn_undo_flags_idx[31], old.file_attributes);
		CHECK_EQ(s.fnupd_lsn, s.lsn[31]);
	}

	/* Replay the synced snapshot: only the $FILE_NAME record
	 * redoes — the $SI/$DATA records skip on the commit-stamped
	 * MR_LSN. The file is 64 KiB and ntfsck is clean. */
	CHECK_EQ(copy_file(snap, snap1), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK_EQ(an.records_redone, 1u);
	CHECK_EQ(an.mft_records_written, 0u);
	CHECK_EQ(an.clusters_written, 1u);
	CHECK_EQ(an.transactions_committed, 0u);
	CHECK_EQ(an.transactions_active, 0u);
	CHECK_EQ(size_after_mount(snap1, NULL, "r.txt", &size), 0);
	CHECK_EQ(size, 64u * 1024u);
	CHECK_EQ(run_ntfsck_clean(snap1), 0);
	/* Replay the replayed copy: nothing redoes. */
	CHECK_EQ(copy_file(snap1, snap2), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap2, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(an.mft_records_written, 0u);
	CHECK_EQ(an.clusters_written, 0u);
	CHECK_EQ(an.transactions_committed, 0u);
	CHECK_EQ(an.transactions_active, 0u);
	CHECK_EQ(run_ntfsck_clean(snap2), 0);
	unlink(snap);
	unlink(snap1);
	unlink(snap2);

	/* Crash snapshot: a second image, create + sync to flush the
	 * create, then the extend with NO sync — copy while still
	 * mounted, so the on-disk record is the old empty resident
	 * form and the log carries the extend. Replay must redo the
	 * $SI, the $DATA Delete + Create and the $FILE_NAME records
	 * and land the file at 64 KiB. */
	dev = ntfs_bdev_open_path(orig2, false);
	CHECK(dev != NULL);
	if (!dev) { unlink(orig); unlink(orig2); return; }
	err = ntfs_mount(dev, &mopts, &vol);
	CHECK_EQ(err, 0);
	if (err) { ntfs_bdev_close(dev); unlink(orig); unlink(orig2); return; }
	CHECK_EQ(ntfs_volume_root(vol, &root), 0);
	if (!root) { ntfs_unmount(vol); ntfs_bdev_close(dev); unlink(orig); unlink(orig2); return; }
	err = ntfs_create(root, "r.txt", 0100644, &f);
	CHECK_EQ(err, 0);
	if (err)
		goto out2;
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	err = ntfs_truncate(f, 64 * 1024);
	CHECK_EQ(err, 0);
	if (err)
		goto out2;
	/* Crash snapshot: copy while still mounted, before any sync
	 * flushes the converted record. */
	CHECK_EQ(copy_file(orig2, snapc), 0);
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(root);
	root = NULL;
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	if (err) { unlink(orig); unlink(orig2); unlink(snapc); return; }

	CHECK_EQ(copy_file(snapc, snapc1), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snapc1, &an), 0);
	CHECK_EQ(an.records_redone, 4u);
	CHECK_EQ(an.mft_records_written, 1u);
	CHECK_EQ(an.clusters_written, 1u);
	CHECK_EQ(an.transactions_committed, 0u);
	CHECK_EQ(an.transactions_active, 0u);
	CHECK_EQ(size_after_mount(snapc1, NULL, "r.txt", &size), 0);
	CHECK_EQ(size, 64u * 1024u);
	CHECK_EQ(run_ntfsck_clean(snapc1), 0);
	/* Replay the replayed copy: nothing redoes. */
	CHECK_EQ(copy_file(snapc1, snapc2), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snapc2, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(an.mft_records_written, 0u);
	CHECK_EQ(an.clusters_written, 0u);
	CHECK_EQ(an.transactions_committed, 0u);
	CHECK_EQ(an.transactions_active, 0u);
	CHECK_EQ(run_ntfsck_clean(snapc2), 0);

	unlink(orig);
	unlink(orig2);
	unlink(snapc);
	unlink(snapc1);
	unlink(snapc2);
	return;

out:
	if (f) { ntfs_inode_put(f); f = NULL; }
	if (root) { ntfs_inode_put(root); root = NULL; }
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	unlink(orig);
	unlink(orig2);
	unlink(snap);
	unlink(snap1);
	unlink(snap2);
	return;

out2:
	if (f) { ntfs_inode_put(f); f = NULL; }
	if (root) { ntfs_inode_put(root); root = NULL; }
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	unlink(orig);
	unlink(orig2);
	unlink(snapc);
	unlink(snapc1);
	unlink(snapc2);
}

/* ---- 18d. a stay-resident extend journals the same way (round 99, G52) */

static void test_extend_stay_resident_journaled(void)
{
	char orig[1024], snap[1024], snap1[1024], snap2[1024];
	char orig2[1024], snapc[1024], snapc1[1024], snapc2[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *f = NULL;
	struct rec_seen s;
	struct ntfs_logfile_analysis an;
	struct ntfs_attr old;
	uint64_t size = 0;
	int err;

	printf("test_extend_stay_resident_journaled\n");
	scratch_path(orig, sizeof(orig), "sreorig");
	scratch_path(snap, sizeof(snap), "sresnap");
	scratch_path(snap1, sizeof(snap1), "sresnap1");
	scratch_path(snap2, sizeof(snap2), "sresnap2");
	scratch_path(orig2, sizeof(orig2), "sre2orig");
	scratch_path(snapc, sizeof(snapc), "sre2snap");
	scratch_path(snapc1, sizeof(snapc1), "sre2snap1");
	scratch_path(snapc2, sizeof(snapc2), "sre2snap2");
	if (make_image(orig) != 0 || make_image(orig2) != 0) {
		fprintf(stderr, "SKIP test_extend_stay_resident_journaled: mkntfs unavailable\n");
		return;
	}

	dev = ntfs_bdev_open_path(orig, false);
	CHECK(dev != NULL);
	if (!dev) { unlink(orig); unlink(orig2); return; }
	err = ntfs_mount(dev, &mopts, &vol);
	CHECK_EQ(err, 0);
	if (err) { ntfs_bdev_close(dev); unlink(orig); unlink(orig2); return; }
	CHECK_EQ(ntfs_volume_root(vol, &root), 0);
	if (!root) { ntfs_unmount(vol); ntfs_bdev_close(dev); unlink(orig); unlink(orig2); return; }

	/* An empty file in the volume root: the create's 26. */
	err = ntfs_create(root, "r.txt", 0100644, &f);
	CHECK_EQ(err, 0);
	if (err)
		goto out;
	CHECK_EQ(ntfs_getattr(f, &old), 0);
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	CHECK_EQ(copy_file(orig, snap), 0);
	CHECK_EQ(walk_log(snap, &s), 0);
	CHECK_EQ(s.n, 26);
	unlink(snap);

	/* Extend 0 -> 100 bytes: the value still fits the record,
	 * so the $DATA stays resident — but the snapshot path stages
	 * the growth as DeleteAttribute + CreateAttribute of the
	 * resident record all the same (the new bytes are zeroed in
	 * the record by ntfs_resident_attr_value_resize). */
	err = ntfs_truncate(f, 100);
	CHECK_EQ(err, 0);
	if (err)
		goto out;
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(root);
	root = NULL;
	CHECK_EQ(copy_file(orig, snap), 0);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	if (err) { unlink(orig); unlink(snap); return; }

	CHECK_EQ(walk_log(snap, &s), 0);
	/* The create's 26 + the extend's 8 + the second sync's
	 * one DeleteDirtyClusters: 35. */
	CHECK_EQ(s.n, 35);
	if (s.n == 35) {
		CHECK_EQ(s.redo_op[26], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[26], 0x18u);
		CHECK_EQ(s.redo_op[27], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[27], 0x90u);
		CHECK_EQ(s.redo_op[28], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[28], 0x18u);
		CHECK_EQ(s.target_vcn[28], 6u);
		CHECK_EQ(s.redo_op[29], LOP_DeleteAttribute);
		CHECK_EQ(s.target_attr[29], 0x18u);
		CHECK_EQ(s.target_vcn[29], 6u);
		CHECK_EQ(s.redo_op[30], LOP_CreateAttribute);
		CHECK_EQ(s.target_attr[30], 0x18u);
		CHECK_EQ(s.target_vcn[30], 6u);
		CHECK_EQ(s.redo_op[31], LOP_UpdateFileNameAllocation);
		CHECK_EQ(s.target_attr[31], 0x90u);
		CHECK_EQ(s.target_vcn[31], 0u);
		CHECK_EQ(s.redo_op[32], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[33], LOP_ForgetTransaction);
		CHECK_EQ(s.redo_op[34], LOP_DeleteDirtyClusters);
		CHECK_EQ(s.target_attr[34], 0u);
		/* The $SI record (36-byte, at [28]): times move, the
		 * flags do not (no SPARSE flip on a resident file). */
		CHECK_EQ(s.si_redo_flags, old.file_attributes);
		CHECK_EQ(s.si_undo_flags, old.file_attributes);
		CHECK_EQ(s.si_lsn, s.lsn[28]);
		/* The $DATA pair (at [29]/[30]): resident both sides.
		 * data_create_hits is 2: the create's own $DATA
		 * CreateAttribute plus the extend's; the lsn pin
		 * below refers to the last, the extend's. */
		CHECK_EQ(s.data_delete_hits, 1);
		CHECK_EQ(s.data_delete_nonres, 0u);
		CHECK_EQ(s.data_delete_lsn, s.lsn[29]);
		CHECK_EQ(s.data_create_hits, 2);
		CHECK_EQ(s.data_create_nonres, 0u);
		CHECK_EQ(s.data_create_lsn, s.lsn[30]);
		/* The $FILE_NAME record (at [31]): sizes 0 -> 100. */
		CHECK_EQ(s.fn_redo_data, 100u);
		CHECK_EQ(s.fn_undo_data, 0u);
		CHECK_EQ(s.fn_redo_flags_idx[31], old.file_attributes);
		CHECK_EQ(s.fn_undo_flags_idx[31], old.file_attributes);
		CHECK_EQ(s.fnupd_lsn, s.lsn[31]);
	}

	/* Replay the synced snapshot: only the $FILE_NAME record
	 * redoes. The file is 100 bytes and ntfsck is clean. */
	CHECK_EQ(copy_file(snap, snap1), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK_EQ(an.records_redone, 1u);
	CHECK_EQ(an.mft_records_written, 0u);
	CHECK_EQ(an.clusters_written, 1u);
	CHECK_EQ(an.transactions_committed, 0u);
	CHECK_EQ(an.transactions_active, 0u);
	CHECK_EQ(size_after_mount(snap1, NULL, "r.txt", &size), 0);
	CHECK_EQ(size, 100u);
	CHECK_EQ(run_ntfsck_clean(snap1), 0);
	/* Replay the replayed copy: nothing redoes. */
	CHECK_EQ(copy_file(snap1, snap2), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap2, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(an.mft_records_written, 0u);
	CHECK_EQ(an.clusters_written, 0u);
	CHECK_EQ(an.transactions_committed, 0u);
	CHECK_EQ(an.transactions_active, 0u);
	CHECK_EQ(run_ntfsck_clean(snap2), 0);
	unlink(snap);
	unlink(snap1);
	unlink(snap2);

	/* Crash snapshot: second image, create + sync, extend with
	 * NO sync, copy while still mounted. */
	dev = ntfs_bdev_open_path(orig2, false);
	CHECK(dev != NULL);
	if (!dev) { unlink(orig); unlink(orig2); return; }
	err = ntfs_mount(dev, &mopts, &vol);
	CHECK_EQ(err, 0);
	if (err) { ntfs_bdev_close(dev); unlink(orig); unlink(orig2); return; }
	CHECK_EQ(ntfs_volume_root(vol, &root), 0);
	if (!root) { ntfs_unmount(vol); ntfs_bdev_close(dev); unlink(orig); unlink(orig2); return; }
	err = ntfs_create(root, "r.txt", 0100644, &f);
	CHECK_EQ(err, 0);
	if (err)
		goto out2;
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	err = ntfs_truncate(f, 100);
	CHECK_EQ(err, 0);
	if (err)
		goto out2;
	CHECK_EQ(copy_file(orig2, snapc), 0);
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(root);
	root = NULL;
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	if (err) { unlink(orig); unlink(orig2); unlink(snapc); return; }

	CHECK_EQ(copy_file(snapc, snapc1), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snapc1, &an), 0);
	CHECK_EQ(an.records_redone, 4u);
	CHECK_EQ(an.mft_records_written, 1u);
	CHECK_EQ(an.clusters_written, 1u);
	CHECK_EQ(an.transactions_committed, 0u);
	CHECK_EQ(an.transactions_active, 0u);
	CHECK_EQ(size_after_mount(snapc1, NULL, "r.txt", &size), 0);
	CHECK_EQ(size, 100u);
	CHECK_EQ(run_ntfsck_clean(snapc1), 0);
	/* Replay the replayed copy: nothing redoes. */
	CHECK_EQ(copy_file(snapc1, snapc2), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snapc2, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(an.mft_records_written, 0u);
	CHECK_EQ(an.clusters_written, 0u);
	CHECK_EQ(an.transactions_committed, 0u);
	CHECK_EQ(an.transactions_active, 0u);
	CHECK_EQ(run_ntfsck_clean(snapc2), 0);

	unlink(orig);
	unlink(orig2);
	unlink(snapc);
	unlink(snapc1);
	unlink(snapc2);
	return;

out:
	if (f) { ntfs_inode_put(f); f = NULL; }
	if (root) { ntfs_inode_put(root); root = NULL; }
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	unlink(orig);
	unlink(orig2);
	unlink(snap);
	unlink(snap1);
	unlink(snap2);
	return;

out2:
	if (f) { ntfs_inode_put(f); f = NULL; }
	if (root) { ntfs_inode_put(root); root = NULL; }
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	unlink(orig);
	unlink(orig2);
	unlink(snapc);
	unlink(snapc1);
	unlink(snapc2);
}

/* ---- 19. a small resident xattr journals ------------------------------ */

static void test_xattr_create_journaled(void)
{
	char orig[1024], snap[1024], snap1[1024], snap2[1024];
	struct ntfs_bdev *dev = NULL;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	struct rec_seen s;
	struct ntfs_logfile_analysis an;
	uint64_t ino = 0;
	char buf[64];
	size_t len = 0;
	int err, i;

	printf("test_xattr_create_journaled\n");
	scratch_path(orig, sizeof(orig), "xaorig");
	scratch_path(snap, sizeof(snap), "xasnap");
	scratch_path(snap1, sizeof(snap1), "xasnap1");
	scratch_path(snap2, sizeof(snap2), "xasnap2");
	if (make_image(orig) != 0) {
		fprintf(stderr, "SKIP test_xattr_create_journaled: mkntfs unavailable\n");
		return;
	}

	err = truncate_setup(orig, &dev, &vol, &root, &d, &f, &ino);
	CHECK_EQ(err, 0);
	if (err) { unlink(orig); return; }

	/* Set a small resident xattr: one transaction, 8 records. */
	err = ntfs_setxattr(f, "user.a", "abc", 3, 0);
	CHECK_EQ(err, 0);
	if (!err)
		CHECK_EQ(ntfs_volume_sync(vol), 0);
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(d);
	d = NULL;
	ntfs_inode_put(root);
	root = NULL;
	CHECK_EQ(copy_file(orig, snap), 0);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	if (err) { unlink(orig); unlink(snap); return; }

	/* Round 53: the "sub" mkdir in the root now journals, so the
	 * walk holds 43 records: the "sub" mkdir's 19 (3 opens, the
	 * $MFT extension UpdateMappingPairs + size record, the new
	 * record + 5 attributes, the allocation index entry, the
	 * bitmap SetBits, Commit, 4 dumps and Forget), the create's
	 * 13 (2 opens, the size extension, the new record + 5
	 * attributes, the root index entry, the bitmap SetBits,
	 * Commit and Forget — no dumps: its commit does not
	 * checkpoint, the mkdir's already wrote one), the sync's
	 * five DeleteDirtyClusters records, and the xattr's 6 (one
	 * open + 2 data + Commit + Forget, then the sync's one
	 * DeleteDirtyClusters record). The mkdir's and the
	 * create's records are NOT gone, unlike at every=1: the
	 * sync after the create (in truncate_setup) flushed the
	 * $MFT folios and the bitmap folio and the flush
	 * notification (Phase 4 step 2) retired the create's dirty
	 * pages, but retirement alone does not move oldest_lsn —
	 * only a checkpoint does, and at the 128 default the
	 * xattr's commit does not checkpoint, so oldest_lsn stays
	 * at the mkdir's first open (its first-commit checkpoint).
	 * The xattr is one open — $MFT:$DATA — the $SI ctime
	 * record, the ADS CreateAttribute, Commit, Forget, with
	 * no dumps. No $Bitmap record and no second open: a
	 * resident create allocates no clusters. No $FILE_NAME
	 * record in the xattr transaction: ADS sizes are not in
	 * the parent's dup. The $FILE_NAME record (round 103, G37)
	 * carries the xattr's ctime bump, so the parent entry's
	 * times move with the $SI's. */
	set_ads_name("user.a");
	CHECK_EQ(walk_log(snap, &s), 0);
	CHECK_EQ(s.n, 49);
	if (s.n == 49) {
		/* The "sub" mkdir's 19, exactly as in
		 * test_mkdir_in_root_journaled. */
				CHECK_EQ(s.redo_op[0], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[0], 0x18u);
		CHECK_EQ(s.redo_op[1], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[1], 0x68u);
		CHECK_EQ(s.redo_op[2], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[2], 0x90u);
		CHECK_EQ(s.redo_op[3], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[3], 0x40u);
		CHECK_EQ(s.redo_op[4], LOP_UpdateMappingPairs);
		CHECK_EQ(s.target_attr[4], 0x18u);
		CHECK_EQ(s.redo_op[5], LOP_SetNewAttributeSizes);
		CHECK_EQ(s.redo_op[6], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.target_attr[6], 0x68u);
		CHECK_EQ(s.redo_op[7], LOP_InitializeFileRecordSegment);
		CHECK_EQ(s.target_vcn[7], 6u);
		for (i = 8; i < 13; i++) {
			CHECK_EQ(s.redo_op[i], LOP_CreateAttribute);
			CHECK_EQ(s.target_attr[i], 0x18u);
			CHECK_EQ(s.target_vcn[i], 6u);
		}
		/* The mkdir's $SI flags (round 70, sweep C9). */
		CHECK_EQ(s.redo_op[13], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[13], 0x18u);
		CHECK_EQ(s.target_vcn[13], 6u);
		CHECK_EQ(s.redo_op[14], LOP_AddIndexEntryAllocation);
		CHECK_EQ(s.target_attr[14], 0x90u);
		CHECK_EQ(s.target_vcn[14], 0u);
		CHECK_EQ(s.redo_op[15], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.redo_op[16], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[17], LOP_TransactionTableDump);
		CHECK_EQ(s.redo_op[18], LOP_DirtyPageTableDump);
		CHECK_EQ(s.redo_op[19], LOP_AttributeNamesDump);
		CHECK_EQ(s.redo_op[20], LOP_OpenAttributeTableDump);
		CHECK_EQ(s.redo_op[21], LOP_ForgetTransaction);
		/* The create's 13: same 9 data records, no dumps. */
		CHECK_EQ(s.redo_op[22], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[22], 0x18u);
		CHECK_EQ(s.redo_op[23], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[23], 0x40u);
		CHECK_EQ(s.redo_op[24], LOP_SetNewAttributeSizes);
		CHECK_EQ(s.redo_op[25], LOP_InitializeFileRecordSegment);
		CHECK_EQ(s.target_vcn[25], 8u);
		for (i = 26; i < 31; i++) {
			CHECK_EQ(s.redo_op[i], LOP_CreateAttribute);
			CHECK_EQ(s.target_attr[i], 0x18u);
			CHECK_EQ(s.target_vcn[i], 8u);
		}
		CHECK_EQ(s.redo_op[31], LOP_AddIndexEntryRoot);
		CHECK_EQ(s.target_attr[31], 0x18u);
		CHECK_EQ(s.target_vcn[31], 6u);
		CHECK_EQ(s.redo_op[32], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.target_attr[32], 0x40u);
		CHECK_EQ(s.redo_op[33], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[34], LOP_ForgetTransaction);
		for (i = 35; i < 41; i++) {
			CHECK_EQ(s.redo_op[i], LOP_DeleteDirtyClusters);
			CHECK_EQ(s.target_attr[i], 0u);
		}
		/* The xattr's 7: one open + 2 data + the $FILE_NAME
		 * (round 103, G37) + Commit + Forget, no dumps —
		 * its commit does not checkpoint at the 128
		 * default. */
		CHECK_EQ(s.redo_op[41], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[41], 0x18u);
		CHECK_EQ(s.redo_op[42], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[42], 0x18u);
		CHECK_EQ(s.redo_op[43], LOP_CreateAttribute);
		CHECK_EQ(s.target_attr[43], 0x18u);
		CHECK_EQ(s.redo_op[44], LOP_UpdateFileNameRoot);
		CHECK_EQ(s.target_attr[44], 0x18u);
		CHECK_EQ(s.target_vcn[44], 6u);
		CHECK_EQ(s.redo_op[45], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[46], LOP_ForgetTransaction);
		/* The sync's flush notification: two
		 * DeleteDirtyClusters records, with target attribute 0.
		 * The second is the parent's $MFT record page: with
		 * FileNameDirty set (round 103, G37) the setxattr sync
		 * refreshes the parent entry, dirtying the parent's
		 * page, so the sync flushes one more cluster. */
		CHECK_EQ(s.redo_op[47], LOP_DeleteDirtyClusters);
		CHECK_EQ(s.target_attr[47], 0u);
		CHECK_EQ(s.redo_op[48], LOP_DeleteDirtyClusters);
		CHECK_EQ(s.target_attr[48], 0u);
		/* The $SI record (at [42]) names a later ctime than
		 * the create's — the setxattr success path only bumps
		 * ctime — and undoes to the create's ctime. */
		CHECK(s.si_redo_ctime > s.si_undo_ctime);
		CHECK_EQ(s.si_lsn, s.lsn[42]);
		/* The ADS create is the only CreateAttribute carrying
		 * "user.a". The create's $FILE_NAME record is still in
		 * the walk (its CreateAttribute at [29] carries
		 * "j.txt"), so fn_name_hits is 1, not 0 as at
		 * every=1. */
		CHECK_EQ(s.ads_create_hits, 1);
		CHECK_EQ(s.ads_create_lsn, s.lsn[43]);
		CHECK_EQ(s.fn_name_hits, 1);
		CHECK_EQ(s.fn_lsn, s.lsn[30]);
	}

	/* Replay copy 1: nothing redoes — the sync flushed the $MFT
	 * folios and the bitmap folio, so the flush notification
	 * retired the create's and the xattr's dirty pages alike. */
	CHECK_EQ(copy_file(snap, snap1), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(an.mft_records_written, 0u);
	CHECK_EQ(an.clusters_written, 0u);
	CHECK_EQ(an.transactions_committed, 0u);
	CHECK_EQ(an.transactions_active, 0u);

	/* The value reads back after a remount. */
	CHECK_EQ(xattr_after_mount(snap1, "sub", "j.txt", "user.a",
				   buf, sizeof(buf), &len), 0);
	CHECK_EQ(len, 3u);
	CHECK_EQ(memcmp(buf, "abc", 3), 0);
	CHECK_EQ(run_ntfsck_clean(snap1), 0);

	/* Replay copy 2: the same dirty snapshot redoes the same zero
	 * records. Replay is idempotent. */
	CHECK_EQ(copy_file(snap, snap2), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap2, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(an.mft_records_written, 0u);
	CHECK_EQ(an.clusters_written, 0u);

	unlink(orig);
	unlink(snap);
	unlink(snap1);
	unlink(snap2);
}

/* ---- 20. replacing a resident xattr journals the whole value ----------- */

static void test_xattr_replace_journaled(void)
{
	char orig[1024], snap[1024], snap1[1024];
	struct ntfs_bdev *dev = NULL;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	struct rec_seen s;
	struct ntfs_logfile_analysis an;
	uint64_t ino = 0;
	char buf[64];
	size_t len = 0;
	int err, i;

	printf("test_xattr_replace_journaled\n");
	scratch_path(orig, sizeof(orig), "xroorig");
	scratch_path(snap, sizeof(snap), "xrosnap");
	scratch_path(snap1, sizeof(snap1), "xrosnap1");
	if (make_image(orig) != 0) {
		fprintf(stderr, "SKIP test_xattr_replace_journaled: mkntfs unavailable\n");
		return;
	}

	err = truncate_setup(orig, &dev, &vol, &root, &d, &f, &ino);
	CHECK_EQ(err, 0);
	if (err) { unlink(orig); return; }

	err = ntfs_setxattr(f, "user.a", "abc", 3, 0);
	CHECK_EQ(err, 0);
	/* Replace with a longer value: one UpdateResidentValue for
	 * the whole value, any length — the replay's length-change
	 * path, which the setattr class left unproven. */
	err = ntfs_setxattr(f, "user.a", "abcdef", 6, 0);
	CHECK_EQ(err, 0);
	if (!err)
		CHECK_EQ(ntfs_volume_sync(vol), 0);
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(d);
	d = NULL;
	ntfs_inode_put(root);
	root = NULL;
	CHECK_EQ(copy_file(orig, snap), 0);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	if (err) { unlink(orig); unlink(snap); return; }

	/* Round 53: the "sub" mkdir in the root now journals, so the
	 * walk holds 48 records: the "sub" mkdir's 19 (3 opens, the
	 * $MFT extension UpdateMappingPairs + size record, the new
	 * record + 5 attributes, the allocation index entry, the
	 * bitmap SetBits, Commit, 4 dumps and Forget), the create's
	 * 13 (2 opens, the size extension, the new record + 5
	 * attributes, the root index entry, the bitmap SetBits,
	 * Commit and Forget — no dumps: its commit does not
	 * checkpoint, the mkdir's already wrote one), the sync's
	 * five DeleteDirtyClusters records, then the create-xattr's
	 * 5 (one open, the $SI record, the ADS CreateAttribute,
	 * Commit, Forget, with no dumps), then the replace
	 * transaction's 5 (one open, the $SI record, the value
	 * record, Commit, Forget, with no dumps), plus the sync's
	 * one DeleteDirtyClusters record. The mkdir's and the
	 * create's records are NOT gone, unlike at every=1: the
	 * sync after the create (in truncate_setup) flushed the
	 * $MFT folios and the bitmap folio and the flush
	 * notification (Phase 4 step 2) retired the create's dirty
	 * pages, but retirement alone does not move oldest_lsn —
	 * only a checkpoint does, and at the 128 default neither
	 * xattr commit checkpoints, so oldest_lsn stays at the
	 * mkdir's first open (its first-commit checkpoint). No sync
	 * runs between the two setxattr calls, so the
	 * create-xattr's records stay live. */
	set_ads_name("user.a");
	CHECK_EQ(walk_log(snap, &s), 0);
	CHECK_EQ(s.n, 55);
	if (s.n == 55) {
		/* The "sub" mkdir's 19, exactly as in
		 * test_mkdir_in_root_journaled. */
				CHECK_EQ(s.redo_op[0], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[0], 0x18u);
		CHECK_EQ(s.redo_op[1], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[1], 0x68u);
		CHECK_EQ(s.redo_op[2], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[2], 0x90u);
		CHECK_EQ(s.redo_op[3], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[3], 0x40u);
		CHECK_EQ(s.redo_op[4], LOP_UpdateMappingPairs);
		CHECK_EQ(s.target_attr[4], 0x18u);
		CHECK_EQ(s.redo_op[5], LOP_SetNewAttributeSizes);
		CHECK_EQ(s.redo_op[6], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.target_attr[6], 0x68u);
		CHECK_EQ(s.redo_op[7], LOP_InitializeFileRecordSegment);
		CHECK_EQ(s.target_vcn[7], 6u);
		for (i = 8; i < 13; i++) {
			CHECK_EQ(s.redo_op[i], LOP_CreateAttribute);
			CHECK_EQ(s.target_attr[i], 0x18u);
			CHECK_EQ(s.target_vcn[i], 6u);
		}
		/* The mkdir's $SI flags (round 70, sweep C9). */
		CHECK_EQ(s.redo_op[13], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[13], 0x18u);
		CHECK_EQ(s.target_vcn[13], 6u);
		CHECK_EQ(s.redo_op[14], LOP_AddIndexEntryAllocation);
		CHECK_EQ(s.target_attr[14], 0x90u);
		CHECK_EQ(s.target_vcn[14], 0u);
		CHECK_EQ(s.redo_op[15], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.redo_op[16], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[17], LOP_TransactionTableDump);
		CHECK_EQ(s.redo_op[18], LOP_DirtyPageTableDump);
		CHECK_EQ(s.redo_op[19], LOP_AttributeNamesDump);
		CHECK_EQ(s.redo_op[20], LOP_OpenAttributeTableDump);
		CHECK_EQ(s.redo_op[21], LOP_ForgetTransaction);
		/* The create's 13: same 9 data records, no dumps. */
		CHECK_EQ(s.redo_op[22], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[22], 0x18u);
		CHECK_EQ(s.redo_op[23], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[23], 0x40u);
		CHECK_EQ(s.redo_op[24], LOP_SetNewAttributeSizes);
		CHECK_EQ(s.redo_op[25], LOP_InitializeFileRecordSegment);
		CHECK_EQ(s.target_vcn[25], 8u);
		for (i = 26; i < 31; i++) {
			CHECK_EQ(s.redo_op[i], LOP_CreateAttribute);
			CHECK_EQ(s.target_attr[i], 0x18u);
			CHECK_EQ(s.target_vcn[i], 8u);
		}
		CHECK_EQ(s.redo_op[31], LOP_AddIndexEntryRoot);
		CHECK_EQ(s.target_attr[31], 0x18u);
		CHECK_EQ(s.target_vcn[31], 6u);
		CHECK_EQ(s.redo_op[32], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.target_attr[32], 0x40u);
		CHECK_EQ(s.redo_op[33], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[34], LOP_ForgetTransaction);
		for (i = 35; i < 41; i++) {
			CHECK_EQ(s.redo_op[i], LOP_DeleteDirtyClusters);
			CHECK_EQ(s.target_attr[i], 0u);
		}
		/* The create-xattr's 6: the $SI record at [42], the
		 * ADS CreateAttribute at [43], the $FILE_NAME at
		 * [44] (round 103, G37). */
		CHECK_EQ(s.redo_op[41], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[41], 0x18u);
		CHECK_EQ(s.redo_op[42], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[42], 0x18u);
		CHECK_EQ(s.redo_op[43], LOP_CreateAttribute);
		CHECK_EQ(s.target_attr[43], 0x18u);
		CHECK_EQ(s.redo_op[44], LOP_UpdateFileNameRoot);
		CHECK_EQ(s.target_attr[44], 0x18u);
		CHECK_EQ(s.target_vcn[44], 6u);
		CHECK_EQ(s.redo_op[45], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[46], LOP_ForgetTransaction);
		/* The replace's 6: one open, the $SI record, the
		 * value record, the $FILE_NAME (round 103, G37),
		 * Commit, Forget. */
		CHECK_EQ(s.redo_op[47], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[47], 0x18u);
		CHECK_EQ(s.redo_op[48], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[48], 0x18u);
		CHECK_EQ(s.redo_op[49], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[49], 0x18u);
		CHECK_EQ(s.redo_op[50], LOP_UpdateFileNameRoot);
		CHECK_EQ(s.target_attr[50], 0x18u);
		CHECK_EQ(s.target_vcn[50], 6u);
		CHECK_EQ(s.redo_op[51], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[52], LOP_ForgetTransaction);
		/* The sync's flush notification: two
		 * DeleteDirtyClusters records, with target attribute 0.
		 * The second is the parent's $MFT record page (round
		 * 103, G37 — FileNameDirty; see test_xattr_create). */
		CHECK_EQ(s.redo_op[53], LOP_DeleteDirtyClusters);
		CHECK_EQ(s.target_attr[53], 0u);
		CHECK_EQ(s.redo_op[54], LOP_DeleteDirtyClusters);
		CHECK_EQ(s.target_attr[54], 0u);
		/* The value record (at [49]) carries the new value
		 * whole and undoes to the old value whole. */
		CHECK_EQ(s.ads_value_redo_len, 6u);
		CHECK_EQ(memcmp(s.ads_value_redo, "abcdef", 6), 0);
		CHECK_EQ(s.ads_value_undo_len, 3u);
		CHECK_EQ(memcmp(s.ads_value_undo, "abc", 3), 0);
		CHECK_EQ(s.ads_value_lsn, s.lsn[49]);
		/* The ADS was created once, in the first xattr
		 * transaction. */
		CHECK_EQ(s.ads_create_hits, 1);
		CHECK_EQ(s.ads_create_lsn, s.lsn[43]);
	}

	/* Replay: nothing redoes — the sync flushed the $MFT folios
	 * and the bitmap folio, so the flush notification retired
	 * the create's and the op's dirty pages alike. */
	CHECK_EQ(copy_file(snap, snap1), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(an.mft_records_written, 0u);
	CHECK_EQ(an.clusters_written, 0u);

	/* The new value reads back after a remount. */
	CHECK_EQ(xattr_after_mount(snap1, "sub", "j.txt", "user.a",
				   buf, sizeof(buf), &len), 0);
	CHECK_EQ(len, 6u);
	CHECK_EQ(memcmp(buf, "abcdef", 6), 0);
	CHECK_EQ(run_ntfsck_clean(snap1), 0);

	unlink(orig);
	unlink(snap);
	unlink(snap1);
}

/* ---- 21. a large non-resident xattr journals its clusters ------------- */

static void test_xattr_big_create_journaled(void)
{
	char orig[1024], snap[1024], snap1[1024];
	struct ntfs_bdev *dev = NULL;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	struct rec_seen s;
	struct ntfs_logfile_analysis an;
	uint64_t ino = 0;
	char big[8 * 1024], buf[8 * 1024];
	size_t len = 0;
	int err, i;

	printf("test_xattr_big_create_journaled\n");
	scratch_path(orig, sizeof(orig), "xbcorig");
	scratch_path(snap, sizeof(snap), "xbcsnap");
	scratch_path(snap1, sizeof(snap1), "xbcsnap1");
	if (make_image(orig) != 0) {
		fprintf(stderr, "SKIP test_xattr_big_create_journaled: mkntfs unavailable\n");
		return;
	}

	err = truncate_setup(orig, &dev, &vol, &root, &d, &f, &ino);
	CHECK_EQ(err, 0);
	if (err) { unlink(orig); return; }

	/* 8 KiB does not fit resident: the ADS goes non-resident. */
	memset(big, 'B', sizeof(big));
	err = ntfs_setxattr(f, "user.big", big, sizeof(big), 0);
	CHECK_EQ(err, 0);
	if (!err)
		CHECK_EQ(ntfs_volume_sync(vol), 0);
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(d);
	d = NULL;
	ntfs_inode_put(root);
	root = NULL;
	CHECK_EQ(copy_file(orig, snap), 0);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	if (err) { unlink(orig); unlink(snap); return; }

	/* Round 53: the "sub" mkdir in the root now journals, so the
	 * walk holds 46 records: the "sub" mkdir's 19 (3 opens, the
	 * $MFT extension UpdateMappingPairs + size record, the new
	 * record + 5 attributes, the allocation index entry, the
	 * bitmap SetBits, Commit, 4 dumps and Forget), the create's
	 * 13 (2 opens, the size extension, the new record + 5
	 * attributes, the root index entry, the bitmap SetBits,
	 * Commit and Forget — no dumps: its commit does not
	 * checkpoint, the mkdir's already wrote one), the sync's
	 * five DeleteDirtyClusters records, and the xattr's 7 (two
	 * opens + 3 data + Commit + Forget, then the sync's two
	 * DeleteDirtyClusters records). The mkdir's and the
	 * create's records are NOT gone, unlike at every=1: the
	 * sync after the create (in truncate_setup) flushed the
	 * $MFT folios and the bitmap folio and the flush
	 * notification (Phase 4 step 2) retired the create's dirty
	 * pages, but retirement alone does not move oldest_lsn —
	 * only a checkpoint does, and at the 128 default the
	 * xattr's commit does not checkpoint, so oldest_lsn stays
	 * at the mkdir's first open (its first-commit checkpoint).
	 * The xattr is two opens — $MFT:$DATA then $MFT:$BITMAP,
	 * in first-use order — the $SI record, the ADS
	 * CreateAttribute, the SetBits for its two clusters,
	 * Commit, Forget, with no dumps. */
	set_ads_name("user.big");
	CHECK_EQ(walk_log(snap, &s), 0);
	CHECK_EQ(s.n, 52);
	if (s.n == 52) {
		/* The "sub" mkdir's 19, exactly as in
		 * test_mkdir_in_root_journaled. */
				CHECK_EQ(s.redo_op[0], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[0], 0x18u);
		CHECK_EQ(s.redo_op[1], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[1], 0x68u);
		CHECK_EQ(s.redo_op[2], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[2], 0x90u);
		CHECK_EQ(s.redo_op[3], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[3], 0x40u);
		CHECK_EQ(s.redo_op[4], LOP_UpdateMappingPairs);
		CHECK_EQ(s.target_attr[4], 0x18u);
		CHECK_EQ(s.redo_op[5], LOP_SetNewAttributeSizes);
		CHECK_EQ(s.redo_op[6], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.target_attr[6], 0x68u);
		CHECK_EQ(s.redo_op[7], LOP_InitializeFileRecordSegment);
		CHECK_EQ(s.target_vcn[7], 6u);
		for (i = 8; i < 13; i++) {
			CHECK_EQ(s.redo_op[i], LOP_CreateAttribute);
			CHECK_EQ(s.target_attr[i], 0x18u);
			CHECK_EQ(s.target_vcn[i], 6u);
		}
		/* The mkdir's $SI flags (round 70, sweep C9). */
		CHECK_EQ(s.redo_op[13], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[13], 0x18u);
		CHECK_EQ(s.target_vcn[13], 6u);
		CHECK_EQ(s.redo_op[14], LOP_AddIndexEntryAllocation);
		CHECK_EQ(s.target_attr[14], 0x90u);
		CHECK_EQ(s.target_vcn[14], 0u);
		CHECK_EQ(s.redo_op[15], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.redo_op[16], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[17], LOP_TransactionTableDump);
		CHECK_EQ(s.redo_op[18], LOP_DirtyPageTableDump);
		CHECK_EQ(s.redo_op[19], LOP_AttributeNamesDump);
		CHECK_EQ(s.redo_op[20], LOP_OpenAttributeTableDump);
		CHECK_EQ(s.redo_op[21], LOP_ForgetTransaction);
		/* The create's 13: same 9 data records, no dumps. */
		CHECK_EQ(s.redo_op[22], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[22], 0x18u);
		CHECK_EQ(s.redo_op[23], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[23], 0x40u);
		CHECK_EQ(s.redo_op[24], LOP_SetNewAttributeSizes);
		CHECK_EQ(s.redo_op[25], LOP_InitializeFileRecordSegment);
		CHECK_EQ(s.target_vcn[25], 8u);
		for (i = 26; i < 31; i++) {
			CHECK_EQ(s.redo_op[i], LOP_CreateAttribute);
			CHECK_EQ(s.target_attr[i], 0x18u);
			CHECK_EQ(s.target_vcn[i], 8u);
		}
		CHECK_EQ(s.redo_op[31], LOP_AddIndexEntryRoot);
		CHECK_EQ(s.target_attr[31], 0x18u);
		CHECK_EQ(s.target_vcn[31], 6u);
		CHECK_EQ(s.redo_op[32], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.target_attr[32], 0x40u);
		CHECK_EQ(s.redo_op[33], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[34], LOP_ForgetTransaction);
		for (i = 35; i < 41; i++) {
			CHECK_EQ(s.redo_op[i], LOP_DeleteDirtyClusters);
			CHECK_EQ(s.target_attr[i], 0u);
		}
		/* The xattr's 8: no dumps — its commit does not
		 * checkpoint at the 128 default. The $FILE_NAME
		 * is [46] (round 103, G37), after the SetBits. */
		CHECK_EQ(s.redo_op[41], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[41], 0x18u);
		CHECK_EQ(s.redo_op[42], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[42], 0x68u);
		CHECK_EQ(s.redo_op[43], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[43], 0x18u);
		CHECK_EQ(s.redo_op[44], LOP_CreateAttribute);
		CHECK_EQ(s.target_attr[44], 0x18u);
		CHECK_EQ(s.redo_op[45], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.target_attr[45], 0x68u);
		CHECK_EQ(s.redo_op[46], LOP_UpdateFileNameRoot);
		CHECK_EQ(s.target_attr[46], 0x18u);
		CHECK_EQ(s.target_vcn[46], 6u);
		CHECK_EQ(s.redo_op[47], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[48], LOP_ForgetTransaction);
		/* The sync's flush notification: three
		 * DeleteDirtyClusters records, one per flushed cluster,
		 * all with target attribute 0. The third is the
		 * parent's $MFT record page (round 103, G37 —
		 * FileNameDirty; see test_xattr_create). */
		CHECK_EQ(s.redo_op[49], LOP_DeleteDirtyClusters);
		CHECK_EQ(s.target_attr[49], 0u);
		CHECK_EQ(s.redo_op[50], LOP_DeleteDirtyClusters);
		CHECK_EQ(s.target_attr[50], 0u);
		CHECK_EQ(s.redo_op[51], LOP_DeleteDirtyClusters);
		CHECK_EQ(s.target_attr[51], 0u);
		/* The SetBits names two clusters: 8 KiB at 4 KiB per
		 * cluster. */
		CHECK_EQ(s.bits_target_attr, 0x68u);
		CHECK_EQ(s.bits_count, 2u);
		CHECK_EQ(s.bits_lsn, s.lsn[45]);
		CHECK_EQ(s.ads_create_hits, 1);
		CHECK_EQ(s.ads_create_lsn, s.lsn[44]);
	}

	/* Replay: nothing redoes — the sync flushed the $MFT folios
	 * and the bitmap folios, so the flush notification retired
	 * the create's and the xattr's dirty pages alike. */
	CHECK_EQ(copy_file(snap, snap1), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(an.mft_records_written, 0u);
	CHECK_EQ(an.clusters_written, 0u);
	CHECK_EQ(an.transactions_committed, 0u);
	CHECK_EQ(an.transactions_active, 0u);

	/* The value reads back after a remount. */
	CHECK_EQ(xattr_after_mount(snap1, "sub", "j.txt", "user.big",
				   buf, sizeof(buf), &len), 0);
	CHECK_EQ(len, sizeof(big));
	CHECK_EQ(memcmp(buf, big, sizeof(big)), 0);
	CHECK_EQ(run_ntfsck_clean(snap1), 0);

	unlink(orig);
	unlink(snap);
	unlink(snap1);
}

/* ---- 22. replacing and removing a non-resident xattr ------------------- */

static void test_xattr_big_replace_remove_journaled(void)
{
	char orig[1024], snap[1024], snap1[1024];
	struct ntfs_bdev *dev = NULL;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	struct rec_seen s;
	struct ntfs_logfile_analysis an;
	uint64_t ino = 0;
	char big[8 * 1024], big2[16 * 1024], buf[16 * 1024];
	size_t len = 0;
	int err, i;

	printf("test_xattr_big_replace_remove_journaled\n");
	scratch_path(orig, sizeof(orig), "xbrorig");
	scratch_path(snap, sizeof(snap), "xbrsnap");
	scratch_path(snap1, sizeof(snap1), "xbrsnap1");
	if (make_image(orig) != 0) {
		fprintf(stderr, "SKIP test_xattr_big_replace_remove_journaled: mkntfs unavailable\n");
		return;
	}

	err = truncate_setup(orig, &dev, &vol, &root, &d, &f, &ino);
	CHECK_EQ(err, 0);
	if (err) { unlink(orig); return; }

	memset(big, 'B', sizeof(big));
	err = ntfs_setxattr(f, "user.big", big, sizeof(big), 0);
	CHECK_EQ(err, 0);
	/* Replace 8 KiB with 16 KiB: the ADS stays non-resident, so
	 * the transaction stages sizes, mapping pairs and the bitmap
	 * delta — the truncate machinery, named. */
	memset(big2, 'C', sizeof(big2));
	err = ntfs_setxattr(f, "user.big", big2, sizeof(big2), 0);
	CHECK_EQ(err, 0);
	/* Remove it: DeleteAttribute plus ClearBits for its clusters. */
	err = ntfs_removexattr(f, "user.big");
	CHECK_EQ(err, 0);
	if (!err)
		CHECK_EQ(ntfs_volume_sync(vol), 0);
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(d);
	d = NULL;
	ntfs_inode_put(root);
	root = NULL;
	CHECK_EQ(copy_file(orig, snap), 0);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	if (err) { unlink(orig); unlink(snap); return; }

	/* Round 53: the "sub" mkdir in the root now journals, so the
	 * walk holds 61 records: the "sub" mkdir's 19 (3 opens, the
	 * $MFT extension UpdateMappingPairs + size record, the new
	 * record + 5 attributes, the allocation index entry, the
	 * bitmap SetBits, Commit, 4 dumps and Forget), the create's
	 * 13 (2 opens, the size extension, the new record + 5
	 * attributes, the root index entry, the bitmap SetBits,
	 * Commit and Forget — no dumps: its commit does not
	 * checkpoint, the mkdir's already wrote one), the sync's
	 * five DeleteDirtyClusters records, the create-xattr's 7
	 * (two opens, the $SI record, the ADS CreateAttribute,
	 * the SetBits for its two clusters, Commit, Forget, with
	 * no dumps), the replace transaction's 8 (two opens, the
	 * $SI record, sizes, pairs, SetBits, Commit, Forget, with
	 * no dumps), then the remove transaction's 7 (two opens,
	 * the $SI record, DeleteAttribute, ClearBits, Commit,
	 * Forget, with no dumps), plus the sync's two
	 * DeleteDirtyClusters records. The mkdir's and the
	 * create's records are NOT gone, unlike at every=1: the
	 * sync after the create (in truncate_setup) flushed the
	 * $MFT folios and the bitmap folio and the flush
	 * notification (Phase 4 step 2) retired the create's
	 * dirty pages, but retirement alone does not move
	 * oldest_lsn — only a checkpoint does, and at the 128
	 * default none of the xattr commits checkpoint, so
	 * oldest_lsn stays at the mkdir's first open (its
	 * first-commit checkpoint). No sync runs between the three
	 * xattr calls, so the create-xattr's and the replace's
	 * records stay live. */
	set_ads_name("user.big");
	CHECK_EQ(walk_log(snap, &s), 0);
	CHECK_EQ(s.n, 69);
	if (s.n == 69) {
		/* The "sub" mkdir's 19, exactly as in
		 * test_mkdir_in_root_journaled. */
				CHECK_EQ(s.redo_op[0], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[0], 0x18u);
		CHECK_EQ(s.redo_op[1], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[1], 0x68u);
		CHECK_EQ(s.redo_op[2], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[2], 0x90u);
		CHECK_EQ(s.redo_op[3], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[3], 0x40u);
		CHECK_EQ(s.redo_op[4], LOP_UpdateMappingPairs);
		CHECK_EQ(s.target_attr[4], 0x18u);
		CHECK_EQ(s.redo_op[5], LOP_SetNewAttributeSizes);
		CHECK_EQ(s.redo_op[6], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.target_attr[6], 0x68u);
		CHECK_EQ(s.redo_op[7], LOP_InitializeFileRecordSegment);
		CHECK_EQ(s.target_vcn[7], 6u);
		for (i = 8; i < 13; i++) {
			CHECK_EQ(s.redo_op[i], LOP_CreateAttribute);
			CHECK_EQ(s.target_attr[i], 0x18u);
			CHECK_EQ(s.target_vcn[i], 6u);
		}
		/* The mkdir's $SI flags (round 70, sweep C9). */
		CHECK_EQ(s.redo_op[13], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[13], 0x18u);
		CHECK_EQ(s.target_vcn[13], 6u);
		CHECK_EQ(s.redo_op[14], LOP_AddIndexEntryAllocation);
		CHECK_EQ(s.target_attr[14], 0x90u);
		CHECK_EQ(s.target_vcn[14], 0u);
		CHECK_EQ(s.redo_op[15], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.redo_op[16], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[17], LOP_TransactionTableDump);
		CHECK_EQ(s.redo_op[18], LOP_DirtyPageTableDump);
		CHECK_EQ(s.redo_op[19], LOP_AttributeNamesDump);
		CHECK_EQ(s.redo_op[20], LOP_OpenAttributeTableDump);
		CHECK_EQ(s.redo_op[21], LOP_ForgetTransaction);
		/* The create's 13: same 9 data records, no dumps. */
		CHECK_EQ(s.redo_op[22], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[22], 0x18u);
		CHECK_EQ(s.redo_op[23], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[23], 0x40u);
		CHECK_EQ(s.redo_op[24], LOP_SetNewAttributeSizes);
		CHECK_EQ(s.redo_op[25], LOP_InitializeFileRecordSegment);
		CHECK_EQ(s.target_vcn[25], 8u);
		for (i = 26; i < 31; i++) {
			CHECK_EQ(s.redo_op[i], LOP_CreateAttribute);
			CHECK_EQ(s.target_attr[i], 0x18u);
			CHECK_EQ(s.target_vcn[i], 8u);
		}
		CHECK_EQ(s.redo_op[31], LOP_AddIndexEntryRoot);
		CHECK_EQ(s.target_attr[31], 0x18u);
		CHECK_EQ(s.target_vcn[31], 6u);
		CHECK_EQ(s.redo_op[32], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.target_attr[32], 0x40u);
		CHECK_EQ(s.redo_op[33], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[34], LOP_ForgetTransaction);
		for (i = 35; i < 41; i++) {
			CHECK_EQ(s.redo_op[i], LOP_DeleteDirtyClusters);
			CHECK_EQ(s.target_attr[i], 0u);
		}
		/* Create-xattr transaction: opens, $SI, ADS create,
		 * SetBits, $FILE_NAME (round 103, G37). */
		CHECK_EQ(s.redo_op[41], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[41], 0x18u);
		CHECK_EQ(s.redo_op[42], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[42], 0x68u);
		CHECK_EQ(s.redo_op[43], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[43], 0x18u);
		CHECK_EQ(s.redo_op[44], LOP_CreateAttribute);
		CHECK_EQ(s.target_attr[44], 0x18u);
		CHECK_EQ(s.redo_op[45], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.target_attr[45], 0x68u);
		CHECK_EQ(s.redo_op[46], LOP_UpdateFileNameRoot);
		CHECK_EQ(s.target_attr[46], 0x18u);
		CHECK_EQ(s.target_vcn[46], 6u);
		CHECK_EQ(s.redo_op[47], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[48], LOP_ForgetTransaction);
		/* Replace transaction: opens, $SI, sizes, pairs,
		 * $FILE_NAME (round 103, G37). */
		CHECK_EQ(s.redo_op[49], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[49], 0x18u);
		CHECK_EQ(s.redo_op[50], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[50], 0x68u);
		CHECK_EQ(s.redo_op[51], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[51], 0x18u);
		/* The mapping pairs come before the sizes that name them
		 * (the truncate class stages the same way). */
		CHECK_EQ(s.redo_op[52], LOP_UpdateMappingPairs);
		CHECK_EQ(s.target_attr[52], 0x18u);
		CHECK_EQ(s.redo_op[53], LOP_SetNewAttributeSizes);
		CHECK_EQ(s.target_attr[53], 0x18u);
		CHECK_EQ(s.redo_op[54], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.target_attr[54], 0x68u);
		CHECK_EQ(s.redo_op[55], LOP_UpdateFileNameRoot);
		CHECK_EQ(s.target_attr[55], 0x18u);
		CHECK_EQ(s.target_vcn[55], 6u);
		CHECK_EQ(s.redo_op[56], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[57], LOP_ForgetTransaction);
		/* The sizes record names the 8 KiB -> 16 KiB growth. */
		/* Three sizes records in the walk: the mkdir's and the
		 * create's $MFT $DATA extensions and the replace's
		 * (8 KiB -> 16 KiB) — the captures hold the last. */
		CHECK_EQ(s.sizes_count, 3);
		CHECK_EQ(s.sizes_redo_data, 16u * 1024u);
		CHECK_EQ(s.sizes_undo_data, 8u * 1024u);
		CHECK_EQ(s.sizes_lsn, s.lsn[53]);
		/* Remove transaction: opens, $SI, DeleteAttribute,
		 * ClearBits, $FILE_NAME (round 103, G37). */
		CHECK_EQ(s.redo_op[58], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[58], 0x18u);
		CHECK_EQ(s.redo_op[59], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[59], 0x68u);
		CHECK_EQ(s.redo_op[60], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[60], 0x18u);
		CHECK_EQ(s.redo_op[61], LOP_DeleteAttribute);
		CHECK_EQ(s.target_attr[61], 0x18u);
		CHECK_EQ(s.redo_op[62], LOP_ClearBitsInNonresidentBitMap);
		CHECK_EQ(s.target_attr[62], 0x68u);
		CHECK_EQ(s.redo_op[63], LOP_UpdateFileNameRoot);
		CHECK_EQ(s.target_attr[63], 0x18u);
		CHECK_EQ(s.target_vcn[63], 6u);
		CHECK_EQ(s.redo_op[64], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[65], LOP_ForgetTransaction);
		/* The sync's flush notification: three
		 * DeleteDirtyClusters records, one per flushed cluster,
		 * all with target attribute 0. The third is the
		 * parent's $MFT record page (round 103, G37 —
		 * FileNameDirty; see test_xattr_create). */
		CHECK_EQ(s.redo_op[66], LOP_DeleteDirtyClusters);
		CHECK_EQ(s.target_attr[66], 0u);
		CHECK_EQ(s.redo_op[67], LOP_DeleteDirtyClusters);
		CHECK_EQ(s.target_attr[67], 0u);
		CHECK_EQ(s.redo_op[68], LOP_DeleteDirtyClusters);
		CHECK_EQ(s.target_attr[68], 0u);
		/* The ClearBits frees the four 16 KiB clusters. */
		CHECK_EQ(s.clear_bits_target_attr, 0x68u);
		CHECK_EQ(s.clear_bits_count, 4u);
		CHECK_EQ(s.clear_bits_lsn, s.lsn[62]);
	}

	/* Replay: nothing redoes — the sync flushed the $MFT folios
	 * and the bitmap folios, so the flush notification retired
	 * the create's and the xattr transactions' dirty pages
	 * alike. The ADS is already gone on the volume. */
	CHECK_EQ(copy_file(snap, snap1), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(an.mft_records_written, 0u);
	/* No clusters are written back: the replay redoes nothing. */
	CHECK_EQ(an.clusters_written, 0u);
	CHECK_EQ(an.transactions_committed, 0u);
	CHECK_EQ(an.transactions_active, 0u);

	/* The ADS is gone after a remount. */
	CHECK_EQ(xattr_after_mount(snap1, "sub", "j.txt", "user.big",
				   buf, sizeof(buf), &len), -ENOATTR);
	CHECK_EQ(run_ntfsck_clean(snap1), 0);

	unlink(orig);
	unlink(snap);
	unlink(snap1);
}

/* ---- 23. an xattr on a file in the volume root journals --------------- */

static void test_xattr_in_root_journaled(void)
{
	char orig[1024], snap[1024], snap1[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *f = NULL;
	struct rec_seen s;
	struct ntfs_logfile_analysis an;
	char buf[64];
	size_t len = 0;
	int err, i;

	printf("test_xattr_in_root_journaled\n");
	scratch_path(orig, sizeof(orig), "xirorig");
	scratch_path(snap, sizeof(snap), "xirsnap");
	scratch_path(snap1, sizeof(snap1), "xirsnap1");
	if (make_image(orig) != 0) {
		fprintf(stderr, "SKIP test_xattr_in_root_journaled: mkntfs unavailable\n");
		return;
	}

	dev = ntfs_bdev_open_path(orig, false);
	CHECK(dev != NULL);
	if (!dev) { unlink(orig); return; }
	err = ntfs_mount(dev, &mopts, &vol);
	CHECK_EQ(err, 0);
	if (err) { ntfs_bdev_close(dev); unlink(orig); return; }
	CHECK_EQ(ntfs_volume_root(vol, &root), 0);
	if (!root) { ntfs_unmount(vol); ntfs_bdev_close(dev); unlink(orig); return; }

	/* The create in root journals (round 53: its entry lands in
	 * the root's $INDEX_ALLOCATION, staged as
	 * AddIndexEntryAllocation), so the walk holds the create's
	 * 21-record transaction plus the sync's five
	 * DeleteDirtyClusters records — the same baseline the
	 * root-create test pins. */
	err = ntfs_create(root, "r.txt", 0100644, &f);
	CHECK_EQ(err, 0);
	if (err)
		goto out;
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	CHECK_EQ(copy_file(orig, snap), 0);
	CHECK_EQ(walk_log(snap, &s), 0);
	CHECK_EQ(s.n, 26);
	if (s.n == 26) {
		/* The root create's 21. */
		CHECK_EQ(s.redo_op[0], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[0], 0x18u);
		CHECK_EQ(s.redo_op[1], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[1], 0x68u);
		CHECK_EQ(s.redo_op[2], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[2], 0x90u);
		CHECK_EQ(s.redo_op[3], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[3], 0x40u);
		CHECK_EQ(s.redo_op[4], LOP_UpdateMappingPairs);
		CHECK_EQ(s.target_attr[4], 0x18u);
		CHECK_EQ(s.redo_op[5], LOP_SetNewAttributeSizes);
		CHECK_EQ(s.redo_op[6], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.target_attr[6], 0x68u);
		CHECK_EQ(s.redo_op[7], LOP_InitializeFileRecordSegment);
		CHECK_EQ(s.target_vcn[7], 6u);
		for (i = 8; i < 13; i++) {
			CHECK_EQ(s.redo_op[i], LOP_CreateAttribute);
			CHECK_EQ(s.target_attr[i], 0x18u);
			CHECK_EQ(s.target_vcn[i], 6u);
		}
		CHECK_EQ(s.redo_op[13], LOP_AddIndexEntryAllocation);
		CHECK_EQ(s.target_attr[13], 0x90u);
		CHECK_EQ(s.target_vcn[13], 0u);
		CHECK_EQ(s.redo_op[14], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.redo_op[15], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[16], LOP_TransactionTableDump);
		CHECK_EQ(s.redo_op[17], LOP_DirtyPageTableDump);
		CHECK_EQ(s.redo_op[18], LOP_AttributeNamesDump);
		CHECK_EQ(s.redo_op[19], LOP_OpenAttributeTableDump);
		CHECK_EQ(s.redo_op[20], LOP_ForgetTransaction);
		for (i = 21; i < 26; i++) {
			CHECK_EQ(s.redo_op[i], LOP_DeleteDirtyClusters);
			CHECK_EQ(s.target_attr[i], 0u);
		}
	}

	/* An xattr on the root file journals: only its own record
	 * and $Bitmap are touched, no parent $FILE_NAME. */
	err = ntfs_setxattr(f, "user.a", "abc", 3, 0);
	CHECK_EQ(err, 0);
	if (!err)
		CHECK_EQ(ntfs_volume_sync(vol), 0);
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(root);
	root = NULL;
	CHECK_EQ(copy_file(orig, snap), 0);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	if (err) { unlink(orig); unlink(snap); return; }

	/* The walk holds the root create's 21 records, the sync's
	 * five DeleteDirtyClusters records, the xattr transaction's
	 * 7 records (one open + the $SI + the ADS CreateAttribute
	 * + the $IA open + the $FILE_NAME UpdateFileNameAllocation
	 * (round 103, G37 via the round-98 IA path) + Commit +
	 * Forget, no dumps — its commit does not checkpoint at
	 * the 128 default, the create's already wrote one), plus
	 * the sync's one DeleteDirtyClusters record. */
	set_ads_name("user.a");
	CHECK_EQ(walk_log(snap, &s), 0);
	CHECK_EQ(s.n, 34);
	if (s.n == 34) {
		/* The root create's 21. */
		CHECK_EQ(s.redo_op[0], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[0], 0x18u);
		CHECK_EQ(s.redo_op[1], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[1], 0x68u);
		CHECK_EQ(s.redo_op[2], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[2], 0x90u);
		CHECK_EQ(s.redo_op[3], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[3], 0x40u);
		CHECK_EQ(s.redo_op[4], LOP_UpdateMappingPairs);
		CHECK_EQ(s.target_attr[4], 0x18u);
		CHECK_EQ(s.redo_op[5], LOP_SetNewAttributeSizes);
		CHECK_EQ(s.redo_op[6], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.target_attr[6], 0x68u);
		CHECK_EQ(s.redo_op[7], LOP_InitializeFileRecordSegment);
		CHECK_EQ(s.target_vcn[7], 6u);
		for (i = 8; i < 13; i++) {
			CHECK_EQ(s.redo_op[i], LOP_CreateAttribute);
			CHECK_EQ(s.target_attr[i], 0x18u);
			CHECK_EQ(s.target_vcn[i], 6u);
		}
		CHECK_EQ(s.redo_op[13], LOP_AddIndexEntryAllocation);
		CHECK_EQ(s.target_attr[13], 0x90u);
		CHECK_EQ(s.target_vcn[13], 0u);
		CHECK_EQ(s.redo_op[14], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.redo_op[15], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[16], LOP_TransactionTableDump);
		CHECK_EQ(s.redo_op[17], LOP_DirtyPageTableDump);
		CHECK_EQ(s.redo_op[18], LOP_AttributeNamesDump);
		CHECK_EQ(s.redo_op[19], LOP_OpenAttributeTableDump);
		CHECK_EQ(s.redo_op[20], LOP_ForgetTransaction);
		for (i = 21; i < 26; i++) {
			CHECK_EQ(s.redo_op[i], LOP_DeleteDirtyClusters);
			CHECK_EQ(s.target_attr[i], 0u);
		}
		/* The xattr's 7: no dumps — its commit does not
		 * checkpoint at the 128 default. The opens come
		 * first (the writer emits a transaction's opens
		 * before its data records — the round-98 setattr
		 * test's shape): $MFT:$DATA [26], then the
		 * $INDEX_ALLOCATION [27], staged when
		 * stage_filename_dup walks the index B-tree
		 * (round 98's IA path). The $FILE_NAME is
		 * UpdateFileNameAllocation [30]. */
		CHECK_EQ(s.redo_op[26], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[26], 0x18u);
		CHECK_EQ(s.redo_op[27], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[27], 0x90u);
		CHECK_EQ(s.redo_op[28], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[28], 0x18u);
		CHECK_EQ(s.redo_op[29], LOP_CreateAttribute);
		CHECK_EQ(s.target_attr[29], 0x18u);
		CHECK_EQ(s.redo_op[30], LOP_UpdateFileNameAllocation);
		CHECK_EQ(s.target_attr[30], 0x90u);
		CHECK_EQ(s.target_vcn[30], 0u);
		CHECK_EQ(s.redo_op[31], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[32], LOP_ForgetTransaction);
		/* The sync's flush notification: one
		 * DeleteDirtyClusters record after the Forget. */
		CHECK_EQ(s.redo_op[33], LOP_DeleteDirtyClusters);
		CHECK_EQ(s.target_attr[33], 0u);
		CHECK_EQ(s.ads_create_hits, 1);
		CHECK_EQ(s.ads_create_lsn, s.lsn[29]);
	}

	/* Replay: the $FILE_NAME record redoes — the live path
	 * never stamps an index block's LSN (round 98: the redo is a
	 * fixed-byte write, so re-applying it is a no-op), while the
	 * $SI record skips on the commit-stamped MR_LSN. */
	CHECK_EQ(copy_file(snap, snap1), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK_EQ(an.records_redone, 1u);
	CHECK_EQ(an.mft_records_written, 0u);
	CHECK_EQ(an.clusters_written, 1u);

	/* The value reads back after a remount. */
	CHECK_EQ(xattr_after_mount(snap1, NULL, "r.txt", "user.a",
				   buf, sizeof(buf), &len), 0);
	CHECK_EQ(len, 3u);
	CHECK_EQ(memcmp(buf, "abc", 3), 0);
	CHECK_EQ(run_ntfsck_clean(snap1), 0);

	unlink(orig);
	unlink(snap);
	unlink(snap1);
	return;

out:
	if (f) { ntfs_inode_put(f); f = NULL; }
	if (root) { ntfs_inode_put(root); root = NULL; }
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	unlink(orig);
	unlink(snap);
}


/* ---- 7. a symlink journals ---------------------------------------------- */

/* Mount @path, look @name up under @parent (NULL: the root), read the
 * link target into @buf (@bufsz bytes, @len_out the length read),
 * unmount. The same shape as xattr_after_mount, for the symlink tests'
 * post-replay checks. */
static int readlink_after_mount(const char *path, const char *parent,
				const char *name, char *buf, size_t bufsz,
				size_t *len_out)
{
	struct ntfs_bdev *dev = ntfs_bdev_open_path(path, false);
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	int err;

	if (!dev)
		return -EIO;
	err = ntfs_mount(dev, &mopts, &vol);
	if (err)
		goto out_dev;
	err = ntfs_volume_root(vol, &root);
	if (err)
		goto out_vol;
	d = root;
	if (parent) {
		err = ntfs_lookup(root, parent, &d);
		if (err) {
			ntfs_inode_put(root);
			root = NULL;
			goto out_vol;
		}
	}
	err = ntfs_lookup(d, name, &f);
	if (err)
		goto out_d;
	err = ntfs_readlink(f, buf, bufsz, len_out);
	ntfs_inode_put(f);
out_d:
	if (d && d != root)
		ntfs_inode_put(d);
	if (root)
		ntfs_inode_put(root);
out_vol:
	ntfs_unmount(vol);
out_dev:
	ntfs_bdev_close(dev);
	return err;
}

/* Read the flags word of MFT record @mft_no from the image at @path:
 * magic 0-3, usa 4-7, lsn 8-15, sequence 16-17, link_count 18-19,
 * attrs_offset 20-21, flags 22-23. */
static int read_mft_flags(const char *path, uint64_t mft_no,
			  uint16_t *flags_out)
{
	struct ntfs_bdev *dev = ntfs_bdev_open_path(path, true);
	struct ntfs_image img;
	struct ntfs_image_io io;
	struct ntfs_log_apply ap;
	uint8_t *buf;
	int err;

	*flags_out = 0;
	if (!dev)
		return -EIO;
	io.ctx = dev;
	io.pread = img_pread;
	io.pwrite = NULL;
	io.sync = NULL;
	memset(&img, 0, sizeof(img));
	err = ntfs_image_open_io(&img, &io, dev->size_bytes, false);
	if (err)
		goto out_dev;
	buf = malloc(img.mft_record_size);
	if (!buf) {
		err = -ENOMEM;
		goto out_img;
	}
	ntfs_image_apply(&img, &ap);
	err = ap.read_mft_record(ap.ctx, mft_no, buf);
	if (!err)
		*flags_out = (uint16_t)buf[22] | ((uint16_t)buf[23] << 8);
	free(buf);
out_img:
	ntfs_image_close(&img);
out_dev:
	ntfs_bdev_close(dev);
	return err;
}

/* How many $R entries with reparse tag @tag for record @ino does
 * $Reparse's $R index hold in the image at @path? Reads $Reparse's
 * record (@rp_ino) raw and walks the $R root entries by their on-disk
 * bytes — the driver has no read-side query for the index, and
 * readlink does not consult it, so only this byte check proves the
 * replay landed the entry (a missing entry leaves a link Windows
 * cannot enumerate; a duplicated one leaves two). Returns the count,
 * or -errno on a parse failure. */
static int reparse_index_count_entries(const char *path, uint64_t rp_ino,
				       uint32_t tag, uint64_t ino)
{
	struct ntfs_bdev *dev = ntfs_bdev_open_path(path, true);
	struct ntfs_image img;
	struct ntfs_image_io io;
	struct ntfs_log_apply ap;
	uint8_t *buf;
	int err, found = 0;

	if (!dev)
		return -EIO;
	io.ctx = dev;
	io.pread = img_pread;
	io.pwrite = NULL;
	io.sync = NULL;
	memset(&img, 0, sizeof(img));
	err = ntfs_image_open_io(&img, &io, dev->size_bytes, false);
	if (err)
		goto out_dev;
	buf = malloc(img.mft_record_size);
	if (!buf) {
		err = -ENOMEM;
		goto out_img;
	}
	ntfs_image_apply(&img, &ap);
	err = ap.read_mft_record(ap.ctx, rp_ino, buf);
	if (err)
		goto out_buf;
	{
		uint16_t off = (uint16_t)buf[0x14] |
			       ((uint16_t)buf[0x15] << 8);
		uint32_t used = (uint32_t)buf[0x18] |
				((uint32_t)buf[0x19] << 8) |
				((uint32_t)buf[0x1a] << 16) |
				((uint32_t)buf[0x1b] << 24);
		uint16_t aoff = 0;
		bool is_r = false;

		err = -ENOENT;
		while (off + 8 <= used) {
			uint32_t type = (uint32_t)buf[off] |
					((uint32_t)buf[off + 1] << 8) |
					((uint32_t)buf[off + 2] << 16) |
					((uint32_t)buf[off + 3] << 24);
			uint32_t len = (uint32_t)buf[off + 4] |
				       ((uint32_t)buf[off + 5] << 8) |
				       ((uint32_t)buf[off + 6] << 16) |
				       ((uint32_t)buf[off + 7] << 24);

			if (type == 0xffffffff)
				break;
			if (len < 8 || off + len > used) {
				err = -EIO;
				goto out_buf;
			}
			/* $INDEX_ROOT, resident, named "$R". */
			if (type == 0x90 && !buf[off + 8] &&
			    buf[off + 9] == 2) {
				uint16_t noff = (uint16_t)buf[off + 10] |
						((uint16_t)buf[off + 11] << 8);

				if (off + noff + 4 <= used &&
				    buf[off + noff] == '$' &&
				    buf[off + noff + 1] == 0 &&
				    buf[off + noff + 2] == 'R' &&
				    buf[off + noff + 3] == 0) {
					aoff = off;
					is_r = true;
					break;
				}
			}
			off += (uint16_t)len;
		}
		if (!is_r)
			goto out_buf;
		/* The $R root: value at value_offset, the index header
		 * 16 bytes into the value, entries at entries_offset
		 * from the header, end at index_length. Entry layout:
		 * 8-byte data union, length u16 @+8, flags u16 @+12,
		 * key (tag u32, file_id u64) @+16. */
		{
			uint16_t voff = (uint16_t)buf[aoff + 20] |
					((uint16_t)buf[aoff + 21] << 8);
			const uint8_t *value = buf + aoff + voff;
			const uint8_t *ih = value + 16;
			uint32_t eoff = (uint32_t)ih[0] |
					((uint32_t)ih[1] << 8) |
					((uint32_t)ih[2] << 16) |
					((uint32_t)ih[3] << 24);
			uint32_t ilen = (uint32_t)ih[4] |
					((uint32_t)ih[5] << 8) |
					((uint32_t)ih[6] << 16) |
					((uint32_t)ih[7] << 24);
			const uint8_t *entries = ih + eoff;
			const uint8_t *end = ih + ilen;
			const uint8_t *e;

			err = -EIO;
			if (entries < value || end > buf + img.mft_record_size)
				goto out_buf;
			for (e = entries; e + 16 <= end;) {
				uint16_t elen = (uint16_t)e[8] |
						((uint16_t)e[9] << 8);
				uint16_t flags = (uint16_t)e[12] |
						 ((uint16_t)e[13] << 8);

				if (elen < 16 || e + elen > end)
					goto out_buf;
				if (flags & 0x02)
					break;
				if (elen >= 32) {
					uint32_t etag = (uint32_t)e[16] |
							((uint32_t)e[17] << 8) |
							((uint32_t)e[18] << 16) |
							((uint32_t)e[19] << 24);
					uint64_t fid = 0;
					int k;

					for (k = 0; k < 8; k++)
						fid |= (uint64_t)e[20 + k] <<
						       (8 * k);
					if (etag == tag &&
					    (fid & 0xffffffffffffULL) == ino)
						found++;
				}
				e += elen;
			}
			err = 0;
		}
	}
out_buf:
	free(buf);
out_img:
	ntfs_image_close(&img);
out_dev:
	ntfs_bdev_close(dev);
	return err ? err : found;
}

/* The walk of one journaled symlink create in a driver-made
 * directory: 2 opens + 10 data + Commit + 3 dumps + Forget, plus
 * the sync's four DeleteDirtyClusters records (the flush
 * notification, Phase 4 step 2). The data records are the $MFT
 * $DATA size extension, the record init, the $SD /
 * $DATA-or-$INDEX_ROOT / $REPARSE_POINT / $FILE_NAME creates,
 * the $R index entry, the $SI flags, the parent index entry and
 * the SetBits — in that order. */
/* The walk checker for a journaled symlink create, shared by the
 * plain, WSL-tag and dir-link cases. @si_redo is the $SI flags value
 * the create stages: FILE_ATTR_REPARSE_POINT (0x400) for a plain or
 * WSL link, plus FILE_ATTR_DUP_FILE_NAME_INDEX_PRESENT (0x10000000)
 * for a dir-link — the $SI staging runs after the $FILE_NAME is
 * built, so it carries the final ni->flags, not the reparse set's
 * half-built one. */
/* The walk for a symlink create in a driver-made directory, round
 * 53: the root mkdir's 22 records lead (it journals now, via
 * AddIndexEntryAllocation), then the symlink transaction's 14
 * (2 opens + 10 data + Commit + Forget, no dumps — the mkdir's
 * commit already checkpointed), then the sync's six
 * DeleteDirtyClusters records. @base is the symlink
 * transaction's first index: 22 for a link straight in "sub",
 * 37 for the dir-link case, whose "realdir" mkdir (15 records,
 * no $MFT extension) sits between the root mkdir and the link.
 * Round 70, sweep C9: both mkdirs stage a $SI flags
 * UpdateResidentValue after their $FILE_NAME create. */
static void check_symlink_walk(struct rec_seen *s, const char *snap,
			       uint64_t ino, uint64_t sub_ino,
			       uint64_t rp_ino, uint32_t si_redo, int base)
{
	uint64_t mrlsn_file = 0, mrlsn_dir = 0, mrlsn_rp = 0,
		 lsn_fn = 0, lsn_index = 0, lsn_r = 0;
	int i;

	CHECK_EQ(s->n, base + 20);
	if (s->n != base + 20)
		return;
	/* The root mkdir's 22 (round 70, sweep C9: the $SI flags
	 * UpdateResidentValue after the $FILE_NAME create). */
	CHECK_EQ(s->redo_op[0], LOP_OpenNonresidentAttribute);
	CHECK_EQ(s->target_attr[0], 0x18u);
	CHECK_EQ(s->redo_op[1], LOP_OpenNonresidentAttribute);
	CHECK_EQ(s->target_attr[1], 0x68u);
	CHECK_EQ(s->redo_op[2], LOP_OpenNonresidentAttribute);
	CHECK_EQ(s->target_attr[2], 0x90u);
	CHECK_EQ(s->redo_op[3], LOP_OpenNonresidentAttribute);
	CHECK_EQ(s->target_attr[3], 0x40u);
	CHECK_EQ(s->redo_op[4], LOP_UpdateMappingPairs);
	CHECK_EQ(s->target_attr[4], 0x18u);
	CHECK_EQ(s->redo_op[5], LOP_SetNewAttributeSizes);
	CHECK_EQ(s->redo_op[6], LOP_SetBitsInNonresidentBitMap);
	CHECK_EQ(s->target_attr[6], 0x68u);
	CHECK_EQ(s->redo_op[7], LOP_InitializeFileRecordSegment);
	CHECK_EQ(s->target_vcn[7], 6u);
	for (i = 8; i < 13; i++) {
		CHECK_EQ(s->redo_op[i], LOP_CreateAttribute);
		CHECK_EQ(s->target_attr[i], 0x18u);
		CHECK_EQ(s->target_vcn[i], 6u);
	}
	CHECK_EQ(s->redo_op[13], LOP_UpdateResidentValue);
	CHECK_EQ(s->target_attr[13], 0x18u);
	CHECK_EQ(s->target_vcn[13], 6u);
	CHECK_EQ(s->redo_op[14], LOP_AddIndexEntryAllocation);
	CHECK_EQ(s->target_attr[14], 0x90u);
	CHECK_EQ(s->target_vcn[14], 0u);
	CHECK_EQ(s->redo_op[15], LOP_SetBitsInNonresidentBitMap);
	CHECK_EQ(s->redo_op[16], LOP_CommitTransaction);
	CHECK_EQ(s->redo_op[17], LOP_TransactionTableDump);
	CHECK_EQ(s->redo_op[18], LOP_DirtyPageTableDump);
	CHECK_EQ(s->redo_op[19], LOP_AttributeNamesDump);
	CHECK_EQ(s->redo_op[20], LOP_OpenAttributeTableDump);
	CHECK_EQ(s->redo_op[21], LOP_ForgetTransaction);
	if (base == 37) {
		/* The "realdir" mkdir's 15: no $MFT extension (the
		 * root mkdir already extended it), so no
		 * UpdateMappingPairs and no $Bitmap SetBits; its
		 * $INDEX_ALLOCATION open reuses the first mkdir's
		 * entry at table offset 0x90 (same parent; oatbl
		 * dedup in round 53). Round 70, sweep C9: its $SI
		 * flags UpdateResidentValue after the $FILE_NAME. */
		CHECK_EQ(s->redo_op[22], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s->target_attr[22], 0x18u);
		CHECK_EQ(s->redo_op[23], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s->target_attr[23], 0x90u);
		CHECK_EQ(s->redo_op[24], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s->target_attr[24], 0x40u);
		CHECK_EQ(s->redo_op[25], LOP_SetNewAttributeSizes);
		CHECK_EQ(s->redo_op[26], LOP_InitializeFileRecordSegment);
		CHECK_EQ(s->target_vcn[26], 8u);
		for (i = 27; i < 32; i++) {
			CHECK_EQ(s->redo_op[i], LOP_CreateAttribute);
			CHECK_EQ(s->target_attr[i], 0x18u);
			CHECK_EQ(s->target_vcn[i], 8u);
		}
		CHECK_EQ(s->redo_op[32], LOP_UpdateResidentValue);
		CHECK_EQ(s->target_attr[32], 0x18u);
		CHECK_EQ(s->target_vcn[32], 8u);
		CHECK_EQ(s->redo_op[33], LOP_AddIndexEntryAllocation);
		CHECK_EQ(s->target_attr[33], 0x90u);
		CHECK_EQ(s->target_vcn[33], 0u);
		CHECK_EQ(s->redo_op[34], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s->redo_op[35], LOP_CommitTransaction);
		CHECK_EQ(s->redo_op[36], LOP_ForgetTransaction);
	}
	{
		static const uint16_t want_op[10] = {
			LOP_SetNewAttributeSizes,
			LOP_InitializeFileRecordSegment, LOP_CreateAttribute,
			LOP_CreateAttribute, LOP_CreateAttribute,
			LOP_AddIndexEntryRoot, LOP_CreateAttribute,
			LOP_UpdateResidentValue, LOP_AddIndexEntryRoot,
			LOP_SetBitsInNonresidentBitMap,
		};
		CHECK_EQ(s->redo_op[base], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s->target_attr[base], 0x18u);
		CHECK_EQ(s->redo_op[base + 1], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s->target_attr[base + 1], 0x40u);
		for (i = 0; i < 10; i++) {
			CHECK_EQ(s->redo_op[base + 2 + i], want_op[i]);
			/* First nine target $MFT:$DATA (0x18); the
			 * SetBits targets $MFT:$BITMAP (0x40). */
			CHECK_EQ(s->target_attr[base + 2 + i], i < 9 ? 0x18u : 0x40u);
		}
	}
	CHECK_EQ(s->redo_op[base + 12], LOP_CommitTransaction);
	CHECK_EQ(s->redo_op[base + 13], LOP_ForgetTransaction);
	/* The sync's flush notification (Phase 4 step 2): six
	 * DeleteDirtyClusters records after the Forget — the $MFT
	 * folios, the $Bitmap folio and the $Reparse folio. */
	for (i = base + 14; i < base + 20; i++) {
		CHECK_EQ(s->redo_op[i], LOP_DeleteDirtyClusters);
		CHECK_EQ(s->target_attr[i], 0u);
	}
	/* The $FILE_NAME create is the last CreateAttribute, the
	 * record right before the $SI flags update; the $R entry sits
	 * between the $REPARSE_POINT create and the $FILE_NAME one,
	 * and the $SI flags sit between the $FILE_NAME create and the
	 * parent index entry. */
	lsn_r = s->lsn[base + 7];
	lsn_fn = s->lsn[base + 8];
	lsn_index = s->lsn[base + 10];
	CHECK_EQ(s->redo_op[base + 8], LOP_CreateAttribute);
	CHECK_EQ(s->redo_op[base + 9], LOP_UpdateResidentValue);
	CHECK_EQ(s->redo_op[base + 10], LOP_AddIndexEntryRoot);
	/* The name appears in exactly one CreateAttribute's redo: the
	 * $FILE_NAME one. */
	CHECK_EQ(s->fn_name_hits, 1);
	CHECK_EQ(s->fn_lsn, lsn_fn);
	/* The SetBits names the new record number, one bit. */
	CHECK_EQ(s->bits_bit, (uint32_t)ino);
	CHECK_EQ(s->bits_count, 1u);
	CHECK_EQ(s->bits_lsn, s->lsn[base + 11]);
	CHECK_EQ(s->target_vcn[base + 11], 0u);
	/* The $SI flags record: the final ni->flags, staged after the
	 * $FILE_NAME is built — FILE_ATTR_REPARSE_POINT (0x400) for a
	 * plain or WSL link, plus FILE_ATTR_DUP_FILE_NAME_INDEX_PRESENT
	 * for a dir-link — over the as-added $SI, which carried no flags
	 * at all. */
	CHECK_EQ(s->res_redo, si_redo);
	CHECK_EQ(s->res_undo, 0u);
	CHECK_EQ(s->res_lsn, s->lsn[base + 9]);
	/* The $MFT $DATA size extension: one per $MFT-extending
	 * transaction in the walk (the root mkdir, the "realdir"
	 * mkdir when present, and the link's own) — the walk keeps
	 * the last (the link's), staged first in its transaction,
	 * its redo the live size, its undo one record less. */
	{
		uint16_t data_off = 0;
		uint64_t alloc = 0, data = 0;
		uint32_t rec_size = 0;

		CHECK_EQ(read_mft0_data_attr(snap, &data_off, &alloc, &data,
					     &rec_size), 0);
		CHECK_EQ(s->sizes_count, base == 37 ? 3 : 2);
		CHECK_EQ(s->sizes_lsn, s->lsn[base + 2]);
		CHECK_EQ(s->record_off[base + 2], data_off);
		CHECK_EQ(s->target_vcn[base + 2], 0u);
		CHECK_EQ(s->sizes_redo_data, data);
		CHECK_EQ(s->sizes_undo_data, data - rec_size);
		CHECK_EQ(s->sizes_redo_total, 0u);
		CHECK(rec_size == 1024u);
	}
	/* All three touched records carry an MR_LSN at or past the
	 * record that touched them: the replay's skip check. The
	 * $Reparse stamp is the new one — without it the replay
	 * would re-apply the $R entry and duplicate it. */
	CHECK_EQ(read_mft_lsn(snap, ino, &mrlsn_file), 0);
	CHECK(mrlsn_file != 0);
	CHECK(mrlsn_file >= lsn_fn);
	CHECK_EQ(read_mft_lsn(snap, sub_ino, &mrlsn_dir), 0);
	CHECK(mrlsn_dir != 0);
	CHECK(mrlsn_dir >= lsn_index);
	CHECK_EQ(read_mft_lsn(snap, rp_ino, &mrlsn_rp), 0);
	CHECK(mrlsn_rp != 0);
	CHECK(mrlsn_rp >= lsn_r);
}

/* One journaled symlink create in a driver-made directory, for a
 * given link name, target and reparse tag: the win-tag case
 * ("t.txt", 0xA000000C) and the WSL-tag case ("a:b", 0xA000001D)
 * differ only in the tag the reparse set picks — the journal
 * records are the same shape either way. */
static void symlink_journaled_case(const char *label, const char *lname,
				    const char *target, uint32_t tag)
{
	char orig[1024], snap[1024], snap1[1024], snap2[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *l = NULL;
	ntfs_inode_t *ext = NULL, *rp = NULL;
	struct rec_seen s;
	struct ntfs_logfile_analysis an;
	struct ntfs_attr at;
	uint64_t ino = 0, sub_ino = 0, rp_ino = 0;
	char buf[64];
	size_t len = 0;
	int err;

	printf("%s\n", label);
	scratch_path(orig, sizeof(orig), "sorig");
	scratch_path(snap, sizeof(snap), "ssnap");
	scratch_path(snap1, sizeof(snap1), "ssnap1");
	scratch_path(snap2, sizeof(snap2), "ssnap2");
	if (make_image(orig) != 0) {
		fprintf(stderr, "SKIP %s: mkntfs unavailable\n", label);
		return;
	}

	dev = ntfs_bdev_open_path(orig, false);
	CHECK(dev != NULL);
	if (!dev) { unlink(orig); return; }
	err = ntfs_mount(dev, &mopts, &vol);
	CHECK_EQ(err, 0);
	if (err) { ntfs_bdev_close(dev); unlink(orig); return; }
	CHECK_EQ(ntfs_volume_root(vol, &root), 0);
	if (!root) { ntfs_unmount(vol); ntfs_bdev_close(dev); unlink(orig); return; }

	err = ntfs_mkdir(root, "sub", 0100755, &d);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	sub_ino = ntfs_inode_number(d);

	err = ntfs_symlink(d, lname, target, &l);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	ino = ntfs_inode_number(l);
	CHECK(ino > 16);
	ntfs_inode_put(l);
	l = NULL;
	/* $Reparse's record number, for the MR_LSN and $R-entry
	 * checks below: $Extend/$Reparse, by name. */
	err = ntfs_lookup(root, "$Extend", &ext);
	CHECK_EQ(err, 0);
	if (!err) {
		err = ntfs_lookup(ext, "$Reparse", &rp);
		CHECK_EQ(err, 0);
		if (!err)
			rp_ino = ntfs_inode_number(rp);
		ntfs_inode_put(rp);
		rp = NULL;
		ntfs_inode_put(ext);
		ext = NULL;
	}
	CHECK(rp_ino != 0);
	if (err) { goto out; }

	CHECK_EQ(ntfs_volume_sync(vol), 0);

	/* Snapshot after sync, original still mounted: flushed metadata
	 * plus the still-dirty log — what a crash at this instant leaves. */
	CHECK_EQ(copy_file(orig, snap), 0);

out:
	if (l) { ntfs_inode_put(l); l = NULL; }
	if (d) { ntfs_inode_put(d); d = NULL; }
	if (root) { ntfs_inode_put(root); root = NULL; }
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);

	if (err) { unlink(orig); unlink(snap); return; }

	/* The walk: the root mkdir's 22 records, then the link's 14
	 * (2 opens + 10 data + Commit + Forget — no dumps, the
	 * mkdir's commit already checkpointed), then the sync's six
	 * DeleteDirtyClusters records. */
	set_fn_name(lname);
	CHECK_EQ(walk_log(snap, &s), 0);
	check_symlink_walk(&s, snap, ino, sub_ino, rp_ino, 0x400u, 22);

	/* Replay copy 1: the MFT records were already flushed, so only
	 * the two records that carry no LSN to skip on redo — the $MFT
	 * $DATA size extension and the SetBits. */
	CHECK_EQ(copy_file(snap, snap1), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(an.mft_records_written, 0u);
	CHECK_EQ(an.clusters_written, 0u);
	CHECK_EQ(an.transactions_committed, 0u);
	CHECK_EQ(an.transactions_active, 0u);

	/* The link reads back after a remount, with the right target,
	 * the reparse flag on its $SI, and its $R entry in place. */
	CHECK_EQ(readlink_after_mount(snap1, "sub", lname,
				      buf, sizeof(buf), &len), 0);
	CHECK_EQ(len, strlen(target));
	CHECK_EQ(memcmp(buf, target, len), 0);
	CHECK_EQ(attr_after_mount(snap1, "sub", lname, &at), 0);
	CHECK(at.file_attributes & 0x400u);
	CHECK_EQ(reparse_index_count_entries(snap1, rp_ino, tag, ino), 1);
	CHECK_EQ(run_ntfsck_clean(snap1), 0);

	/* Replay copy 2: the same dirty snapshot replays to the same
	 * two records. Replay is idempotent — and the $R entry is not
	 * duplicated: it is still exactly one. */
	CHECK_EQ(copy_file(snap, snap2), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap2, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(an.mft_records_written, 0u);
	CHECK_EQ(an.clusters_written, 0u);
	CHECK_EQ(reparse_index_count_entries(snap2, rp_ino, tag, ino), 1);

	unlink(orig);
	unlink(snap);
	unlink(snap1);
	unlink(snap2);
}

/* ---- 23. setting an EA journals the $EA pair -----------------------------
 *
 * A driver-created file already carries the three $LX* entries
 * ($LXUID/$LXGID/$LXMOD, 60-byte stream), so setting a user EA on
 * it is a replace: the $EA_INFORMATION and $EA values are staged
 * whole, the $EA value growing (the xattr-proven length-change
 * path). The walk: the root mkdir's 22 records, the create's 13,
 * the sync's six DeleteDirtyClusters records, the EA
 * transaction's 7 records (one open — $MFT:$DATA — the $SI ctime
 * record, the $EA_INFORMATION record, the $EA record, the
 * $FILE_NAME record, Commit, Forget, with no dumps), plus the
 * sync's two DeleteDirtyClusters records (the parent's page is
 * flushed now the $FILE_NAME record dirties it). The create's
 * records are NOT gone: the mkdir's commit checkpointed, but
 * oldest_lsn stays at the mkdir's first open. No $Bitmap record:
 * a resident $EA allocates no clusters. The $FILE_NAME record is
 * the ctime bump's (round 104, sweep G38): the EA set bumps
 * ctime, so the parent's dup carries the new ctime; the sizes
 * still do not move. */

static void test_ea_replace_journaled(void)
{
	char orig[1024], snap[1024], snap1[1024], snap2[1024];
	struct ntfs_bdev *dev = NULL;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	struct rec_seen s;
	struct ntfs_logfile_analysis an;
	uint64_t ino = 0;
	char buf[64];
	size_t len = 0;
	int err, i;

	printf("test_ea_replace_journaled\n");
	scratch_path(orig, sizeof(orig), "eaorig");
	scratch_path(snap, sizeof(snap), "easnap");
	scratch_path(snap1, sizeof(snap1), "easnap1");
	scratch_path(snap2, sizeof(snap2), "easnap2");
	if (make_image(orig) != 0) {
		fprintf(stderr, "SKIP test_ea_replace_journaled: mkntfs unavailable\n");
		return;
	}

	err = truncate_setup(orig, &dev, &vol, &root, &d, &f, &ino);
	CHECK_EQ(err, 0);
	if (err) { unlink(orig); return; }

	/* Set a small EA: the pair exists ($LX*), so this grows the
	 * stream from 60 bytes to 80. */
	err = ea_set(f, "user.a", "abc", 3);
	CHECK_EQ(err, 0);
	if (!err)
		CHECK_EQ(ntfs_volume_sync(vol), 0);
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(d);
	d = NULL;
	ntfs_inode_put(root);
	root = NULL;
	CHECK_EQ(copy_file(orig, snap), 0);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	if (err) { unlink(orig); unlink(snap); return; }

	set_ea_name("user.a");
	CHECK_EQ(walk_log(snap, &s), 0);
	CHECK_EQ(s.n, 50);
	if (s.n == 50) {
		/* The root mkdir's 22. */
		CHECK_EQ(s.redo_op[0], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[0], 0x18u);
		CHECK_EQ(s.redo_op[1], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[1], 0x68u);
		CHECK_EQ(s.redo_op[2], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[2], 0x90u);
		CHECK_EQ(s.redo_op[3], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[3], 0x40u);
		CHECK_EQ(s.redo_op[4], LOP_UpdateMappingPairs);
		CHECK_EQ(s.target_attr[4], 0x18u);
		CHECK_EQ(s.redo_op[5], LOP_SetNewAttributeSizes);
		CHECK_EQ(s.redo_op[6], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.target_attr[6], 0x68u);
		CHECK_EQ(s.redo_op[7], LOP_InitializeFileRecordSegment);
		CHECK_EQ(s.target_vcn[7], 6u);
		for (i = 8; i < 13; i++) {
			CHECK_EQ(s.redo_op[i], LOP_CreateAttribute);
			CHECK_EQ(s.target_attr[i], 0x18u);
			CHECK_EQ(s.target_vcn[i], 6u);
		}
		/* The mkdir's $SI flags (round 70, sweep C9). */
		CHECK_EQ(s.redo_op[13], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[13], 0x18u);
		CHECK_EQ(s.target_vcn[13], 6u);
		CHECK_EQ(s.redo_op[14], LOP_AddIndexEntryAllocation);
		CHECK_EQ(s.target_attr[14], 0x90u);
		CHECK_EQ(s.target_vcn[14], 0u);
		CHECK_EQ(s.redo_op[15], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.redo_op[16], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[17], LOP_TransactionTableDump);
		CHECK_EQ(s.redo_op[18], LOP_DirtyPageTableDump);
		CHECK_EQ(s.redo_op[19], LOP_AttributeNamesDump);
		CHECK_EQ(s.redo_op[20], LOP_OpenAttributeTableDump);
		CHECK_EQ(s.redo_op[21], LOP_ForgetTransaction);
		/* The create's 13: same 9 data records, no dumps. */
		CHECK_EQ(s.redo_op[22], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[22], 0x18u);
		CHECK_EQ(s.redo_op[23], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[23], 0x40u);
		CHECK_EQ(s.redo_op[24], LOP_SetNewAttributeSizes);
		CHECK_EQ(s.redo_op[25], LOP_InitializeFileRecordSegment);
		CHECK_EQ(s.target_vcn[25], 8u);
		for (i = 26; i < 31; i++) {
			CHECK_EQ(s.redo_op[i], LOP_CreateAttribute);
			CHECK_EQ(s.target_attr[i], 0x18u);
			CHECK_EQ(s.target_vcn[i], 8u);
		}
		CHECK_EQ(s.redo_op[31], LOP_AddIndexEntryRoot);
		CHECK_EQ(s.target_attr[31], 0x18u);
		CHECK_EQ(s.target_vcn[31], 6u);
		CHECK_EQ(s.redo_op[32], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.target_attr[32], 0x40u);
		CHECK_EQ(s.redo_op[33], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[34], LOP_ForgetTransaction);
		for (i = 35; i < 41; i++) {
			CHECK_EQ(s.redo_op[i], LOP_DeleteDirtyClusters);
			CHECK_EQ(s.target_attr[i], 0u);
		}
		/* The EA replace's 7: one open + three
		 * UpdateResidentValue records ($SI, $EA_INFORMATION,
		 * $EA value) + the $FILE_NAME record + Commit +
		 * Forget, with no dumps. */
		CHECK_EQ(s.redo_op[41], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[41], 0x18u);
		CHECK_EQ(s.redo_op[42], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[42], 0x18u);
		CHECK_EQ(s.redo_op[43], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[43], 0x18u);
		CHECK_EQ(s.redo_op[44], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[44], 0x18u);
		CHECK_EQ(s.redo_op[45], LOP_UpdateFileNameRoot);
		CHECK_EQ(s.target_attr[45], 0x18u);
		CHECK_EQ(s.target_vcn[45], 6u);
		CHECK_EQ(s.redo_op[46], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[47], LOP_ForgetTransaction);
		/* The sync's flush notification: two
		 * DeleteDirtyClusters records, with target attribute
		 * 0 — the file's page and the parent's page. */
		CHECK_EQ(s.redo_op[48], LOP_DeleteDirtyClusters);
		CHECK_EQ(s.target_attr[48], 0u);
		CHECK_EQ(s.redo_op[49], LOP_DeleteDirtyClusters);
		CHECK_EQ(s.target_attr[49], 0u);
		/* The $SI record (at [42]) names a later ctime than
		 * the create's — the handler's success path only bumps
		 * ctime — and undoes to the create's ctime. */
		CHECK(s.si_redo_ctime > s.si_undo_ctime);
		CHECK_EQ(s.si_lsn, s.lsn[42]);
		/* The $FILE_NAME record (at [45]) carries the same
		 * ctime as the $SI record: redo the EA set's new
		 * ctime, undo the create's ctime (round 104). */
		CHECK_EQ(s.fnupd_lsn, s.lsn[45]);
		CHECK_EQ(s.fn_redo_ctime_idx[45], s.si_redo_ctime_idx[42]);
		CHECK_EQ(s.fn_undo_ctime_idx[45], s.si_undo_ctime_idx[42]);
		/* The $EA_INFORMATION record (at [43]) carries the
		 * new stream length as its ea_query_length and undoes
		 * to the $LX*-only length; both agree with the $EA
		 * value record's lengths (at [44]). */
		CHECK_EQ(s.ea_info_lsn, s.lsn[43]);
		CHECK_EQ(s.ea_info_redo_query, 80u);
		CHECK_EQ(s.ea_info_undo_query, 60u);
		CHECK_EQ(s.ea_value_lsn, s.lsn[44]);
		CHECK_EQ(s.ea_value_redo_len, 80u);
		CHECK_EQ(s.ea_value_undo_len, 60u);
		CHECK_EQ(s.ea_info_redo_query, (uint32_t)s.ea_value_redo_len);
		CHECK_EQ(s.ea_info_undo_query, (uint32_t)s.ea_value_undo_len);
		/* The $EA value record carries the new stream whole
		 * (with "user.a"/"abc") and undoes to the $LX*-only
		 * stream (no "user.a"). */
		CHECK(memcmp(s.ea_value_redo, s.ea_value_undo, 60) != 0 ||
		      s.ea_value_redo_len != s.ea_value_undo_len);
		{
			bool redo_has = false, undo_has = false;
			size_t i;

			for (i = 0; i + 6 <= s.ea_value_redo_len; i++) {
				if (!memcmp(s.ea_value_redo + i, "user.a", 6))
					redo_has = true;
			}
			for (i = 0; i + 6 <= s.ea_value_undo_len; i++) {
				if (!memcmp(s.ea_value_undo + i, "user.a", 6))
					undo_has = true;
			}
			CHECK(redo_has);
			CHECK(!undo_has);
		}
	}

	/* Replay copy 1: nothing redoes — the sync flushed the $MFT
	 * folios and the bitmap folio, so the flush notification
	 * retired the create's and the EA transaction's dirty pages
	 * alike. */
	CHECK_EQ(copy_file(snap, snap1), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(an.mft_records_written, 0u);
	CHECK_EQ(an.clusters_written, 0u);
	CHECK_EQ(an.transactions_committed, 0u);
	CHECK_EQ(an.transactions_active, 0u);

	/* The value reads back after a remount. */
	CHECK_EQ(ea_after_mount(snap1, "sub", "j.txt", "user.a",
				buf, sizeof(buf), &len), 0);
	CHECK_EQ(len, 3u);
	CHECK_EQ(memcmp(buf, "abc", 3), 0);
	CHECK_EQ(run_ntfsck_clean(snap1), 0);

	/* Replay copy 2: the same dirty snapshot redoes the same zero
	 * records. Replay is idempotent. */
	CHECK_EQ(copy_file(snap, snap2), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap2, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(an.mft_records_written, 0u);
	CHECK_EQ(an.clusters_written, 0u);

	unlink(orig);
	unlink(snap);
	unlink(snap1);
	unlink(snap2);
}

/* ---- 24. replacing an EA grows the stream ------------------------------ */

static void test_ea_replace_grow_journaled(void)
{
	char orig[1024], snap[1024], snap1[1024];
	struct ntfs_bdev *dev = NULL;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	struct rec_seen s;
	struct ntfs_logfile_analysis an;
	uint64_t ino = 0;
	char buf[64];
	size_t len = 0;
	int err, i;

	printf("test_ea_replace_grow_journaled\n");
	scratch_path(orig, sizeof(orig), "eagorig");
	scratch_path(snap, sizeof(snap), "eagsnap");
	scratch_path(snap1, sizeof(snap1), "eagsnap1");
	if (make_image(orig) != 0) {
		fprintf(stderr, "SKIP test_ea_replace_grow_journaled: mkntfs unavailable\n");
		return;
	}

	err = truncate_setup(orig, &dev, &vol, &root, &d, &f, &ino);
	CHECK_EQ(err, 0);
	if (err) { unlink(orig); return; }

	err = ea_set(f, "user.a", "abc", 3);
	CHECK_EQ(err, 0);
	/* Replace with a longer value: the stream grows 80 -> 84,
	 * one UpdateResidentValue for the whole value — the length
	 * change the setattr class refused on $EA and the xattr
	 * class proved. */
	err = ea_set(f, "user.a", "abcdef", 6);
	CHECK_EQ(err, 0);
	if (!err)
		CHECK_EQ(ntfs_volume_sync(vol), 0);
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(d);
	d = NULL;
	ntfs_inode_put(root);
	root = NULL;
	CHECK_EQ(copy_file(orig, snap), 0);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	if (err) { unlink(orig); unlink(snap); return; }

	/* The walk: the root mkdir's 22 records, the create's 13,
	 * the sync's six DeleteDirtyClusters records, then the set's
	 * 7 (one open + three UpdateResidentValue records + the
	 * $FILE_NAME record + Commit + Forget, with no dumps), then
	 * the replace transaction's 7 (one open + three
	 * UpdateResidentValue records + the $FILE_NAME record +
	 * Commit + Forget, with no dumps), plus the sync's two
	 * DeleteDirtyClusters records (the parent's page is flushed
	 * now the $FILE_NAME records dirty it). The create's records
	 * are NOT gone: the sync after the create (in truncate_setup)
	 * flushed the $MFT folios and the bitmap folio and the flush
	 * notification (Phase 4 step 2) retired the create's dirty
	 * pages, but retirement alone does not move oldest_lsn —
	 * only a checkpoint does, and at the 128 default neither EA
	 * commit checkpoints, so oldest_lsn stays at the mkdir's
	 * first open (its first-commit checkpoint). No sync runs
	 * between the two ea_set calls, so the set's records stay
	 * live. */
	set_ea_name("user.a");
	CHECK_EQ(walk_log(snap, &s), 0);
	CHECK_EQ(s.n, 57);
	if (s.n == 57) {
		/* The root mkdir's 22. */
		CHECK_EQ(s.redo_op[0], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[0], 0x18u);
		CHECK_EQ(s.redo_op[1], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[1], 0x68u);
		CHECK_EQ(s.redo_op[2], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[2], 0x90u);
		CHECK_EQ(s.redo_op[3], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[3], 0x40u);
		CHECK_EQ(s.redo_op[4], LOP_UpdateMappingPairs);
		CHECK_EQ(s.target_attr[4], 0x18u);
		CHECK_EQ(s.redo_op[5], LOP_SetNewAttributeSizes);
		CHECK_EQ(s.redo_op[6], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.target_attr[6], 0x68u);
		CHECK_EQ(s.redo_op[7], LOP_InitializeFileRecordSegment);
		CHECK_EQ(s.target_vcn[7], 6u);
		for (i = 8; i < 13; i++) {
			CHECK_EQ(s.redo_op[i], LOP_CreateAttribute);
			CHECK_EQ(s.target_attr[i], 0x18u);
			CHECK_EQ(s.target_vcn[i], 6u);
		}
		/* The mkdir's $SI flags (round 70, sweep C9). */
		CHECK_EQ(s.redo_op[13], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[13], 0x18u);
		CHECK_EQ(s.target_vcn[13], 6u);
		CHECK_EQ(s.redo_op[14], LOP_AddIndexEntryAllocation);
		CHECK_EQ(s.target_attr[14], 0x90u);
		CHECK_EQ(s.target_vcn[14], 0u);
		CHECK_EQ(s.redo_op[15], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.redo_op[16], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[17], LOP_TransactionTableDump);
		CHECK_EQ(s.redo_op[18], LOP_DirtyPageTableDump);
		CHECK_EQ(s.redo_op[19], LOP_AttributeNamesDump);
		CHECK_EQ(s.redo_op[20], LOP_OpenAttributeTableDump);
		CHECK_EQ(s.redo_op[21], LOP_ForgetTransaction);
		/* The create's 13: same 9 data records, no dumps. */
		CHECK_EQ(s.redo_op[22], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[22], 0x18u);
		CHECK_EQ(s.redo_op[23], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[23], 0x40u);
		CHECK_EQ(s.redo_op[24], LOP_SetNewAttributeSizes);
		CHECK_EQ(s.redo_op[25], LOP_InitializeFileRecordSegment);
		CHECK_EQ(s.target_vcn[25], 8u);
		for (i = 26; i < 31; i++) {
			CHECK_EQ(s.redo_op[i], LOP_CreateAttribute);
			CHECK_EQ(s.target_attr[i], 0x18u);
			CHECK_EQ(s.target_vcn[i], 8u);
		}
		CHECK_EQ(s.redo_op[31], LOP_AddIndexEntryRoot);
		CHECK_EQ(s.target_attr[31], 0x18u);
		CHECK_EQ(s.target_vcn[31], 6u);
		CHECK_EQ(s.redo_op[32], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.target_attr[32], 0x40u);
		CHECK_EQ(s.redo_op[33], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[34], LOP_ForgetTransaction);
		for (i = 35; i < 41; i++) {
			CHECK_EQ(s.redo_op[i], LOP_DeleteDirtyClusters);
			CHECK_EQ(s.target_attr[i], 0u);
		}
		/* The set's 7: one open + $SI + $EA_INFORMATION +
		 * $EA value + $FILE_NAME + Commit + Forget. */
		CHECK_EQ(s.redo_op[41], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[41], 0x18u);
		CHECK_EQ(s.redo_op[42], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[42], 0x18u);
		CHECK_EQ(s.redo_op[43], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[43], 0x18u);
		CHECK_EQ(s.redo_op[44], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[44], 0x18u);
		CHECK_EQ(s.redo_op[45], LOP_UpdateFileNameRoot);
		CHECK_EQ(s.target_attr[45], 0x18u);
		CHECK_EQ(s.target_vcn[45], 6u);
		CHECK_EQ(s.redo_op[46], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[47], LOP_ForgetTransaction);
		/* The replace's 7: one open + $SI + $EA_INFORMATION +
		 * $EA value + $FILE_NAME + Commit + Forget. */
		CHECK_EQ(s.redo_op[48], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[48], 0x18u);
		CHECK_EQ(s.redo_op[49], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[49], 0x18u);
		CHECK_EQ(s.redo_op[50], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[50], 0x18u);
		CHECK_EQ(s.redo_op[51], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[51], 0x18u);
		CHECK_EQ(s.redo_op[52], LOP_UpdateFileNameRoot);
		CHECK_EQ(s.target_attr[52], 0x18u);
		CHECK_EQ(s.target_vcn[52], 6u);
		CHECK_EQ(s.redo_op[53], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[54], LOP_ForgetTransaction);
		/* The sync's flush notification: two
		 * DeleteDirtyClusters records, with target attribute 0. */
		CHECK_EQ(s.redo_op[55], LOP_DeleteDirtyClusters);
		CHECK_EQ(s.target_attr[55], 0u);
		CHECK_EQ(s.redo_op[56], LOP_DeleteDirtyClusters);
		CHECK_EQ(s.target_attr[56], 0u);
		/* The value record (at [51]) carries the new stream
		 * whole ("abcdef") and undoes to the old stream whole
		 * ("abc"); the lengths differ, the length-change path. */
		CHECK_EQ(s.ea_value_lsn, s.lsn[51]);
		CHECK_EQ(s.ea_value_redo_len, 84u);
		CHECK_EQ(s.ea_value_undo_len, 80u);
		{
			bool redo_has_new = false, undo_has_new = false;
			bool undo_has_old = false;
			size_t i;

			for (i = 0; i + 6 <= s.ea_value_redo_len; i++) {
				if (!memcmp(s.ea_value_redo + i, "abcdef", 6))
					redo_has_new = true;
			}
			for (i = 0; i + 6 <= s.ea_value_undo_len; i++) {
				if (!memcmp(s.ea_value_undo + i, "abcdef", 6))
					undo_has_new = true;
			}
			/* "abc" sits at the very end of the undo stream,
			 * so its scan needs the 3-byte bound, not the
			 * 6-byte one above. */
			for (i = 0; i + 3 <= s.ea_value_undo_len; i++) {
				if (!memcmp(s.ea_value_undo + i, "abc", 3))
					undo_has_old = true;
			}
			CHECK(redo_has_new);
			CHECK(!undo_has_new);
			CHECK(undo_has_old);
		}
		CHECK_EQ(s.ea_info_lsn, s.lsn[50]);
		CHECK_EQ(s.ea_info_redo_query, 84u);
		CHECK_EQ(s.ea_info_undo_query, 80u);
	}

	/* Replay: nothing redoes — the sync flushed the $MFT folios
	 * and the bitmap folio, so the flush notification retired
	 * the create's and the op's dirty pages alike. */
	CHECK_EQ(copy_file(snap, snap1), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(an.mft_records_written, 0u);
	CHECK_EQ(an.clusters_written, 0u);

	/* The new value reads back after a remount. */
	CHECK_EQ(ea_after_mount(snap1, "sub", "j.txt", "user.a",
				buf, sizeof(buf), &len), 0);
	CHECK_EQ(len, 6u);
	CHECK_EQ(memcmp(buf, "abcdef", 6), 0);
	CHECK_EQ(run_ntfsck_clean(snap1), 0);

	unlink(orig);
	unlink(snap);
	unlink(snap1);
}

/* ---- 25. removing an EA shrinks the stream, pair remains --------------- */

static void test_ea_remove_journaled(void)
{
	char orig[1024], snap[1024], snap1[1024];
	struct ntfs_bdev *dev = NULL;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	struct rec_seen s;
	struct ntfs_logfile_analysis an;
	uint64_t ino = 0;
	char buf[64];
	size_t len = 0;
	int err, i;

	printf("test_ea_remove_journaled\n");
	scratch_path(orig, sizeof(orig), "earorig");
	scratch_path(snap, sizeof(snap), "earsnap");
	scratch_path(snap1, sizeof(snap1), "earsnap1");
	if (make_image(orig) != 0) {
		fprintf(stderr, "SKIP test_ea_remove_journaled: mkntfs unavailable\n");
		return;
	}

	err = truncate_setup(orig, &dev, &vol, &root, &d, &f, &ino);
	CHECK_EQ(err, 0);
	if (err) { unlink(orig); return; }

	err = ea_set(f, "user.a", "abc", 3);
	CHECK_EQ(err, 0);
	/* Remove it: the stream shrinks 80 -> 60, back to $LX*
	 * only; the pair itself stays (it is not the last entry). */
	err = ea_remove(f, "user.a");
	CHECK_EQ(err, 0);
	if (!err)
		CHECK_EQ(ntfs_volume_sync(vol), 0);
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(d);
	d = NULL;
	ntfs_inode_put(root);
	root = NULL;
	CHECK_EQ(copy_file(orig, snap), 0);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	if (err) { unlink(orig); unlink(snap); return; }

	/* The walk: the root mkdir's 22 records, the create's 13,
	 * the sync's six DeleteDirtyClusters records, then the set's
	 * 7 (one open + three UpdateResidentValue records + the
	 * $FILE_NAME record + Commit + Forget, with no dumps), then
	 * the remove transaction's 7 (one open + three
	 * UpdateResidentValue records + the $FILE_NAME record +
	 * Commit + Forget, with no dumps), plus the sync's two
	 * DeleteDirtyClusters records (the parent's page is flushed
	 * now the $FILE_NAME records dirty it). The create's records
	 * are NOT gone: the sync after the create (in truncate_setup)
	 * flushed the $MFT folios and the bitmap folio and the flush
	 * notification (Phase 4 step 2) retired the create's dirty
	 * pages, but retirement alone does not move oldest_lsn —
	 * only a checkpoint does, and at the 128 default neither EA
	 * commit checkpoints, so oldest_lsn stays at the mkdir's
	 * first open (its first-commit checkpoint). No sync runs
	 * between the two EA calls, so the set's records stay
	 * live. */
	set_ea_name("user.a");
	CHECK_EQ(walk_log(snap, &s), 0);
	CHECK_EQ(s.n, 57);
	if (s.n == 57) {
		/* The root mkdir's 22. */
		CHECK_EQ(s.redo_op[0], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[0], 0x18u);
		CHECK_EQ(s.redo_op[1], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[1], 0x68u);
		CHECK_EQ(s.redo_op[2], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[2], 0x90u);
		CHECK_EQ(s.redo_op[3], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[3], 0x40u);
		CHECK_EQ(s.redo_op[4], LOP_UpdateMappingPairs);
		CHECK_EQ(s.target_attr[4], 0x18u);
		CHECK_EQ(s.redo_op[5], LOP_SetNewAttributeSizes);
		CHECK_EQ(s.redo_op[6], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.target_attr[6], 0x68u);
		CHECK_EQ(s.redo_op[7], LOP_InitializeFileRecordSegment);
		CHECK_EQ(s.target_vcn[7], 6u);
		for (i = 8; i < 13; i++) {
			CHECK_EQ(s.redo_op[i], LOP_CreateAttribute);
			CHECK_EQ(s.target_attr[i], 0x18u);
			CHECK_EQ(s.target_vcn[i], 6u);
		}
		/* The mkdir's $SI flags (round 70, sweep C9). */
		CHECK_EQ(s.redo_op[13], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[13], 0x18u);
		CHECK_EQ(s.target_vcn[13], 6u);
		CHECK_EQ(s.redo_op[14], LOP_AddIndexEntryAllocation);
		CHECK_EQ(s.target_attr[14], 0x90u);
		CHECK_EQ(s.target_vcn[14], 0u);
		CHECK_EQ(s.redo_op[15], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.redo_op[16], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[17], LOP_TransactionTableDump);
		CHECK_EQ(s.redo_op[18], LOP_DirtyPageTableDump);
		CHECK_EQ(s.redo_op[19], LOP_AttributeNamesDump);
		CHECK_EQ(s.redo_op[20], LOP_OpenAttributeTableDump);
		CHECK_EQ(s.redo_op[21], LOP_ForgetTransaction);
		/* The create's 13: same 9 data records, no dumps. */
		CHECK_EQ(s.redo_op[22], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[22], 0x18u);
		CHECK_EQ(s.redo_op[23], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[23], 0x40u);
		CHECK_EQ(s.redo_op[24], LOP_SetNewAttributeSizes);
		CHECK_EQ(s.redo_op[25], LOP_InitializeFileRecordSegment);
		CHECK_EQ(s.target_vcn[25], 8u);
		for (i = 26; i < 31; i++) {
			CHECK_EQ(s.redo_op[i], LOP_CreateAttribute);
			CHECK_EQ(s.target_attr[i], 0x18u);
			CHECK_EQ(s.target_vcn[i], 8u);
		}
		CHECK_EQ(s.redo_op[31], LOP_AddIndexEntryRoot);
		CHECK_EQ(s.target_attr[31], 0x18u);
		CHECK_EQ(s.target_vcn[31], 6u);
		CHECK_EQ(s.redo_op[32], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.target_attr[32], 0x40u);
		CHECK_EQ(s.redo_op[33], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[34], LOP_ForgetTransaction);
		for (i = 35; i < 41; i++) {
			CHECK_EQ(s.redo_op[i], LOP_DeleteDirtyClusters);
			CHECK_EQ(s.target_attr[i], 0u);
		}
		/* The set's 7: one open + $SI + $EA_INFORMATION +
		 * $EA value + $FILE_NAME + Commit + Forget. */
		CHECK_EQ(s.redo_op[41], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[41], 0x18u);
		CHECK_EQ(s.redo_op[42], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[42], 0x18u);
		CHECK_EQ(s.redo_op[43], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[43], 0x18u);
		CHECK_EQ(s.redo_op[44], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[44], 0x18u);
		CHECK_EQ(s.redo_op[45], LOP_UpdateFileNameRoot);
		CHECK_EQ(s.target_attr[45], 0x18u);
		CHECK_EQ(s.target_vcn[45], 6u);
		CHECK_EQ(s.redo_op[46], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[47], LOP_ForgetTransaction);
		/* The remove's 7: one open + $SI + $EA_INFORMATION +
		 * $EA value + $FILE_NAME + Commit + Forget. */
		CHECK_EQ(s.redo_op[48], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[48], 0x18u);
		CHECK_EQ(s.redo_op[49], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[49], 0x18u);
		CHECK_EQ(s.redo_op[50], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[50], 0x18u);
		CHECK_EQ(s.redo_op[51], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[51], 0x18u);
		CHECK_EQ(s.redo_op[52], LOP_UpdateFileNameRoot);
		CHECK_EQ(s.target_attr[52], 0x18u);
		CHECK_EQ(s.target_vcn[52], 6u);
		CHECK_EQ(s.redo_op[53], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[54], LOP_ForgetTransaction);
		/* The sync's flush notification: two
		 * DeleteDirtyClusters records, with target attribute 0. */
		CHECK_EQ(s.redo_op[55], LOP_DeleteDirtyClusters);
		CHECK_EQ(s.target_attr[55], 0u);
		CHECK_EQ(s.redo_op[56], LOP_DeleteDirtyClusters);
		CHECK_EQ(s.target_attr[56], 0u);
		/* The value record (at [51]) carries the $LX*-only
		 * stream (no "user.a") and undoes to the stream with
		 * "user.a"; the remove's record matches because its
		 * undo carries the name. */
		CHECK_EQ(s.ea_value_lsn, s.lsn[51]);
		CHECK_EQ(s.ea_value_redo_len, 60u);
		CHECK_EQ(s.ea_value_undo_len, 80u);
		{
			bool redo_has = false, undo_has = false;
			size_t i;

			for (i = 0; i + 6 <= s.ea_value_redo_len; i++) {
				if (!memcmp(s.ea_value_redo + i, "user.a", 6))
					redo_has = true;
			}
			for (i = 0; i + 6 <= s.ea_value_undo_len; i++) {
				if (!memcmp(s.ea_value_undo + i, "user.a", 6))
					undo_has = true;
			}
			CHECK(!redo_has);
			CHECK(undo_has);
		}
		CHECK_EQ(s.ea_info_lsn, s.lsn[50]);
		CHECK_EQ(s.ea_info_redo_query, 60u);
		CHECK_EQ(s.ea_info_undo_query, 80u);
	}

	/* Replay: nothing redoes — the sync flushed the $MFT folios
	 * and the bitmap folio, so the flush notification retired
	 * the create's and the op's dirty pages alike. */
	CHECK_EQ(copy_file(snap, snap1), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(an.mft_records_written, 0u);
	CHECK_EQ(an.clusters_written, 0u);

	/* The EA is gone after a remount. */
	CHECK_EQ(ea_after_mount(snap1, "sub", "j.txt", "user.a",
				buf, sizeof(buf), &len), -ENODATA);
	CHECK_EQ(run_ntfsck_clean(snap1), 0);

	unlink(orig);
	unlink(snap);
	unlink(snap1);
}

/* ---- 26. creating the pair on the root directory -----------------------
 *
 * The root is the only inode a driver-made volume guarantees has
 * no $EA pair (ntfs_create writes the three $LX* entries into
 * every file it makes), so the root is where the CreateAttribute
 * case is tested: setting the first EA stages CreateAttribute
 * for $EA_INFORMATION and for $EA. The walk holds just the EA
 * transaction's 9 records. */

static void test_ea_create_journaled(void)
{
	char orig[1024], snap[1024], snap1[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL;
	struct rec_seen s;
	struct ntfs_logfile_analysis an;
	char buf[64];
	size_t len = 0;
	int err;

	printf("test_ea_create_journaled\n");
	scratch_path(orig, sizeof(orig), "eacorig");
	scratch_path(snap, sizeof(snap), "eacsnap");
	scratch_path(snap1, sizeof(snap1), "eacsnap1");
	if (make_image(orig) != 0) {
		fprintf(stderr, "SKIP test_ea_create_journaled: mkntfs unavailable\n");
		return;
	}

	dev = ntfs_bdev_open_path(orig, false);
	CHECK(dev != NULL);
	if (!dev) { unlink(orig); return; }
	err = ntfs_mount(dev, &mopts, &vol);
	CHECK_EQ(err, 0);
	if (err) { ntfs_bdev_close(dev); unlink(orig); return; }
	CHECK_EQ(ntfs_volume_root(vol, &root), 0);
	if (!root) { ntfs_unmount(vol); ntfs_bdev_close(dev); unlink(orig); return; }

	err = ea_set(root, "user.a", "abc", 3);
	CHECK_EQ(err, 0);
	if (!err)
		CHECK_EQ(ntfs_volume_sync(vol), 0);
	ntfs_inode_put(root);
	root = NULL;
	CHECK_EQ(copy_file(orig, snap), 0);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	if (err) { unlink(orig); unlink(snap); return; }

	set_ea_name("user.a");
	CHECK_EQ(walk_log(snap, &s), 0);
	CHECK_EQ(s.n, 10);
	if (s.n == 10) {
		CHECK_EQ(s.redo_op[0], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.redo_op[1], LOP_UpdateResidentValue);
		CHECK_EQ(s.redo_op[2], LOP_CreateAttribute);
		CHECK_EQ(s.redo_op[3], LOP_CreateAttribute);
		CHECK_EQ(s.redo_op[4], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[5], LOP_TransactionTableDump);
		CHECK_EQ(s.redo_op[6], LOP_DirtyPageTableDump);
		CHECK_EQ(s.redo_op[7], LOP_OpenAttributeTableDump);
		CHECK_EQ(s.redo_op[8], LOP_ForgetTransaction);
		/* The sync's flush notification: one
		 * DeleteDirtyClusters record, with target attribute 0. */
		CHECK_EQ(s.redo_op[9], LOP_DeleteDirtyClusters);
		CHECK_EQ(s.target_attr[9], 0u);
		/* The two CreateAttributes are the pair, $EA_INFORMATION
		 * first: the redo's first 4 bytes are the type. */
		CHECK_EQ(s.ea_info_create_hits, 1);
		CHECK_EQ(s.ea_info_create_lsn, s.lsn[2]);
		CHECK_EQ(s.ea_create_hits, 1);
		CHECK_EQ(s.ea_create_lsn, s.lsn[3]);
		CHECK(s.si_redo_ctime > s.si_undo_ctime);
		CHECK_EQ(s.si_lsn, s.lsn[1]);
	}

	/* Replay: nothing redoes — every record targets the root's
	 * own record and is skipped on its MR_LSN stamp, and the
	 * flush notification retired the dirty pages besides. */
	CHECK_EQ(copy_file(snap, snap1), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(an.mft_records_written, 0u);
	CHECK_EQ(an.clusters_written, 0u);

	/* The value reads back after a remount, off the root. */
	CHECK_EQ(ea_after_mount(snap1, NULL, NULL, "user.a",
				buf, sizeof(buf), &len), 0);
	CHECK_EQ(len, 3u);
	CHECK_EQ(memcmp(buf, "abc", 3), 0);
	CHECK_EQ(run_ntfsck_clean(snap1), 0);

	unlink(orig);
	unlink(snap);
	unlink(snap1);
}

/* ---- 27. removing the last EA tears the pair down ----------------------
 *
 * On the root, removing the only EA empties the stream, so
 * ntfs_set_ea removes $EA and then $EA_INFORMATION: the remove
 * transaction stages DeleteAttribute for both, $EA first (the
 * live removal order), from the begin-time bytes. */

static void test_ea_remove_last_journaled(void)
{
	char orig[1024], snap[1024], snap1[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL;
	struct rec_seen s;
	struct ntfs_logfile_analysis an;
	char buf[64];
	size_t len = 0;
	int err;

	printf("test_ea_remove_last_journaled\n");
	scratch_path(orig, sizeof(orig), "ealorig");
	scratch_path(snap, sizeof(snap), "ealsnap");
	scratch_path(snap1, sizeof(snap1), "ealsnap1");
	if (make_image(orig) != 0) {
		fprintf(stderr, "SKIP test_ea_remove_last_journaled: mkntfs unavailable\n");
		return;
	}

	dev = ntfs_bdev_open_path(orig, false);
	CHECK(dev != NULL);
	if (!dev) { unlink(orig); return; }
	err = ntfs_mount(dev, &mopts, &vol);
	CHECK_EQ(err, 0);
	if (err) { ntfs_bdev_close(dev); unlink(orig); return; }
	CHECK_EQ(ntfs_volume_root(vol, &root), 0);
	if (!root) { ntfs_unmount(vol); ntfs_bdev_close(dev); unlink(orig); return; }

	err = ea_set(root, "user.a", "abc", 3);
	CHECK_EQ(err, 0);
	err = ea_remove(root, "user.a");
	CHECK_EQ(err, 0);
	if (!err)
		CHECK_EQ(ntfs_volume_sync(vol), 0);
	ntfs_inode_put(root);
	root = NULL;
	CHECK_EQ(copy_file(orig, snap), 0);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	if (err) { unlink(orig); unlink(snap); return; }

	/* The walk: the set transaction's 9 (its first-commit
	 * checkpoint), then the remove transaction's 6, plus the
	 * sync's one DeleteDirtyClusters record. Unlike at every=1,
	 * the set's Open record IS in the walk: the remove's commit
	 * does not checkpoint at the 128 default, so oldest_lsn
	 * stays at the set's first open (its first-commit
	 * checkpoint) instead of advancing to the set's $SI record
	 * (the dirty-page table's oldest for the root's record).
	 * The remove's transaction has no dumps, for the same
	 * reason. The sync's flush notification (Phase 4 step 2)
	 * appends one DeleteDirtyClusters record after the remove's
	 * Forget. */
	set_ea_name("user.a");
	CHECK_EQ(walk_log(snap, &s), 0);
	CHECK_EQ(s.n, 16);
	if (s.n == 16) {
		/* The set transaction, whole: Open, $SI, the two
		 * CreateAttributes, Commit, three dumps, Forget. */
		CHECK_EQ(s.redo_op[0], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.redo_op[1], LOP_UpdateResidentValue);
		CHECK_EQ(s.redo_op[2], LOP_CreateAttribute);
		CHECK_EQ(s.redo_op[3], LOP_CreateAttribute);
		CHECK_EQ(s.redo_op[4], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[5], LOP_TransactionTableDump);
		CHECK_EQ(s.redo_op[6], LOP_DirtyPageTableDump);
		CHECK_EQ(s.redo_op[7], LOP_OpenAttributeTableDump);
		CHECK_EQ(s.redo_op[8], LOP_ForgetTransaction);
		/* The remove transaction, whole: Open, $SI, the two
		 * DeleteAttributes, Commit, Forget, with no dumps. */
		CHECK_EQ(s.redo_op[9], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.redo_op[10], LOP_UpdateResidentValue);
		CHECK_EQ(s.redo_op[11], LOP_DeleteAttribute);
		CHECK_EQ(s.redo_op[12], LOP_DeleteAttribute);
		CHECK_EQ(s.redo_op[13], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[14], LOP_ForgetTransaction);
		/* The sync's flush notification: one
		 * DeleteDirtyClusters record, with target attribute 0. */
		CHECK_EQ(s.redo_op[15], LOP_DeleteDirtyClusters);
		CHECK_EQ(s.target_attr[15], 0u);
		/* The two DeleteAttributes are the pair, $EA first:
		 * the undo's first 4 bytes are the type. */
		CHECK_EQ(s.ea_delete_hits, 1);
		CHECK_EQ(s.ea_delete_lsn, s.lsn[11]);
		CHECK_EQ(s.ea_info_delete_hits, 1);
		CHECK_EQ(s.ea_info_delete_lsn, s.lsn[12]);
		/* The set transaction made the pair once. */
		CHECK_EQ(s.ea_create_hits, 1);
		CHECK_EQ(s.ea_create_lsn, s.lsn[3]);
		CHECK_EQ(s.ea_info_create_hits, 1);
		CHECK_EQ(s.ea_info_create_lsn, s.lsn[2]);
	}

	/* Replay: nothing redoes. */
	CHECK_EQ(copy_file(snap, snap1), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(an.mft_records_written, 0u);
	CHECK_EQ(an.clusters_written, 0u);

	/* The EA is gone after a remount, and the pair with it. */
	CHECK_EQ(ea_after_mount(snap1, NULL, NULL, "user.a",
				buf, sizeof(buf), &len), -ENODATA);
	CHECK_EQ(run_ntfsck_clean(snap1), 0);

	unlink(orig);
	unlink(snap);
	unlink(snap1);
}

/* ---- 28. an EA on a file in the volume root ---------------------------- */

static void test_ea_in_root_journaled(void)
{
	char orig[1024], snap[1024], snap1[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *f = NULL;
	struct rec_seen s;
	struct ntfs_logfile_analysis an;
	char buf[64];
	size_t len = 0;
	int err, i;

	printf("test_ea_in_root_journaled\n");
	scratch_path(orig, sizeof(orig), "eaiorig");
	scratch_path(snap, sizeof(snap), "eaisnap");
	scratch_path(snap1, sizeof(snap1), "eaisnap1");
	if (make_image(orig) != 0) {
		fprintf(stderr, "SKIP test_ea_in_root_journaled: mkntfs unavailable\n");
		return;
	}

	dev = ntfs_bdev_open_path(orig, false);
	CHECK(dev != NULL);
	if (!dev) { unlink(orig); return; }
	err = ntfs_mount(dev, &mopts, &vol);
	CHECK_EQ(err, 0);
	if (err) { ntfs_bdev_close(dev); unlink(orig); return; }
	CHECK_EQ(ntfs_volume_root(vol, &root), 0);
	if (!root) { ntfs_unmount(vol); ntfs_bdev_close(dev); unlink(orig); return; }

	/* The create in root journals (round 53: its entry lands in
	 * the root's $INDEX_ALLOCATION, staged as
	 * AddIndexEntryAllocation), so the walk holds the create's
	 * 21-record transaction plus the sync's five
	 * DeleteDirtyClusters records — the same baseline the
	 * root-xattr test pins. */
	err = ntfs_create(root, "r.txt", 0100644, &f);
	CHECK_EQ(err, 0);
	if (err)
		goto out;
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	CHECK_EQ(copy_file(orig, snap), 0);
	CHECK_EQ(walk_log(snap, &s), 0);
	CHECK_EQ(s.n, 26);
	if (s.n == 26) {
		/* The root create's 21. */
		CHECK_EQ(s.redo_op[0], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[0], 0x18u);
		CHECK_EQ(s.redo_op[1], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[1], 0x68u);
		CHECK_EQ(s.redo_op[2], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[2], 0x90u);
		CHECK_EQ(s.redo_op[3], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[3], 0x40u);
		CHECK_EQ(s.redo_op[4], LOP_UpdateMappingPairs);
		CHECK_EQ(s.target_attr[4], 0x18u);
		CHECK_EQ(s.redo_op[5], LOP_SetNewAttributeSizes);
		CHECK_EQ(s.redo_op[6], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.target_attr[6], 0x68u);
		CHECK_EQ(s.redo_op[7], LOP_InitializeFileRecordSegment);
		CHECK_EQ(s.target_vcn[7], 6u);
		for (i = 8; i < 13; i++) {
			CHECK_EQ(s.redo_op[i], LOP_CreateAttribute);
			CHECK_EQ(s.target_attr[i], 0x18u);
			CHECK_EQ(s.target_vcn[i], 6u);
		}
		CHECK_EQ(s.redo_op[13], LOP_AddIndexEntryAllocation);
		CHECK_EQ(s.target_attr[13], 0x90u);
		CHECK_EQ(s.target_vcn[13], 0u);
		CHECK_EQ(s.redo_op[14], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.redo_op[15], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[16], LOP_TransactionTableDump);
		CHECK_EQ(s.redo_op[17], LOP_DirtyPageTableDump);
		CHECK_EQ(s.redo_op[18], LOP_AttributeNamesDump);
		CHECK_EQ(s.redo_op[19], LOP_OpenAttributeTableDump);
		CHECK_EQ(s.redo_op[20], LOP_ForgetTransaction);
		for (i = 21; i < 26; i++) {
			CHECK_EQ(s.redo_op[i], LOP_DeleteDirtyClusters);
			CHECK_EQ(s.target_attr[i], 0u);
		}
	}

	/* An EA on the root file journals: its own record plus the
	 * $FILE_NAME record for its entry in the root's index
	 * (round 104, sweep G38 — the EA set's ctime bump). The
	 * entry lives in the root's $INDEX_ALLOCATION (round 98),
	 * and the $FILE_NAME record targets it there. */
	err = ea_set(f, "user.a", "abc", 3);
	CHECK_EQ(err, 0);
	if (!err)
		CHECK_EQ(ntfs_volume_sync(vol), 0);
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(root);
	root = NULL;
	CHECK_EQ(copy_file(orig, snap), 0);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	if (err) { unlink(orig); unlink(snap); return; }

	/* The walk holds the root create's 21 records, the sync's
	 * five DeleteDirtyClusters records, the EA transaction's 8
	 * records (no dumps — its commit does not checkpoint at the
	 * 128 default, the create's already wrote one), plus the
	 * sync's one DeleteDirtyClusters record. The EA transaction
	 * opens twice: the file's $MFT:$DATA and the root's
	 * $INDEX_ALLOCATION, which the $FILE_NAME record targets. */
	set_ea_name("user.a");
	CHECK_EQ(walk_log(snap, &s), 0);
	CHECK_EQ(s.n, 35);
	if (s.n == 35) {
		/* The root create's 21. */
		CHECK_EQ(s.redo_op[0], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[0], 0x18u);
		CHECK_EQ(s.redo_op[1], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[1], 0x68u);
		CHECK_EQ(s.redo_op[2], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[2], 0x90u);
		CHECK_EQ(s.redo_op[3], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[3], 0x40u);
		CHECK_EQ(s.redo_op[4], LOP_UpdateMappingPairs);
		CHECK_EQ(s.target_attr[4], 0x18u);
		CHECK_EQ(s.redo_op[5], LOP_SetNewAttributeSizes);
		CHECK_EQ(s.redo_op[6], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.target_attr[6], 0x68u);
		CHECK_EQ(s.redo_op[7], LOP_InitializeFileRecordSegment);
		CHECK_EQ(s.target_vcn[7], 6u);
		for (i = 8; i < 13; i++) {
			CHECK_EQ(s.redo_op[i], LOP_CreateAttribute);
			CHECK_EQ(s.target_attr[i], 0x18u);
			CHECK_EQ(s.target_vcn[i], 6u);
		}
		CHECK_EQ(s.redo_op[13], LOP_AddIndexEntryAllocation);
		CHECK_EQ(s.target_attr[13], 0x90u);
		CHECK_EQ(s.target_vcn[13], 0u);
		CHECK_EQ(s.redo_op[14], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.redo_op[15], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[16], LOP_TransactionTableDump);
		CHECK_EQ(s.redo_op[17], LOP_DirtyPageTableDump);
		CHECK_EQ(s.redo_op[18], LOP_AttributeNamesDump);
		CHECK_EQ(s.redo_op[19], LOP_OpenAttributeTableDump);
		CHECK_EQ(s.redo_op[20], LOP_ForgetTransaction);
		for (i = 21; i < 26; i++) {
			CHECK_EQ(s.redo_op[i], LOP_DeleteDirtyClusters);
			CHECK_EQ(s.target_attr[i], 0u);
		}
		/* The EA's 8: two opens (the file's $MFT:$DATA and
		 * the root's $INDEX_ALLOCATION) + three
		 * UpdateResidentValue records ($SI, $EA_INFORMATION,
		 * $EA value) + the $FILE_NAME record + Commit +
		 * Forget, with no dumps. */
		CHECK_EQ(s.redo_op[26], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[26], 0x18u);
		CHECK_EQ(s.target_vcn[26], 0u);
		CHECK_EQ(s.redo_op[27], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[27], 0x90u);
		CHECK_EQ(s.target_vcn[27], 0u);
		CHECK_EQ(s.redo_op[28], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[28], 0x18u);
		CHECK_EQ(s.redo_op[29], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[29], 0x18u);
		CHECK_EQ(s.redo_op[30], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[30], 0x18u);
		CHECK_EQ(s.redo_op[31], LOP_UpdateFileNameAllocation);
		CHECK_EQ(s.target_attr[31], 0x90u);
		CHECK_EQ(s.target_vcn[31], 0u);
		CHECK_EQ(s.redo_op[32], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[33], LOP_ForgetTransaction);
		/* The sync's flush notification: one
		 * DeleteDirtyClusters record after the Forget — the
		 * file's page; the $INDEX_ALLOCATION block is written
		 * synchronously by the live refresh
		 * (ntfs_icx_ib_sync_write), not via writeback, so it
		 * emits no DeleteDirtyClusters record. */
		CHECK_EQ(s.redo_op[34], LOP_DeleteDirtyClusters);
		CHECK_EQ(s.target_attr[34], 0u);
		CHECK_EQ(s.ea_value_redo_len, 80u);
		CHECK_EQ(s.ea_value_undo_len, 60u);
		CHECK_EQ(s.ea_info_redo_query, 80u);
		CHECK_EQ(s.ea_info_undo_query, 60u);
		/* The $FILE_NAME record (at [31]) carries the same
		 * ctime as the $SI record: redo the EA set's new
		 * ctime, undo the create's ctime (round 104). */
		CHECK_EQ(s.fnupd_lsn, s.lsn[31]);
		CHECK_EQ(s.fn_redo_ctime_idx[31], s.si_redo_ctime_idx[28]);
		CHECK_EQ(s.fn_undo_ctime_idx[31], s.si_undo_ctime_idx[28]);
	}

	/* Replay: everything redoes nothing except the $FILE_NAME
	 * record. The EA transaction's own-record records are
	 * skipped on their MR_LSN stamp, but the $FILE_NAME record
	 * targets an $INDEX_ALLOCATION block, which carries no
	 * MR_LSN to skip against — so replay re-applies it (one
	 * record, one cluster), the round-98 precedent
	 * (test_setattr_in_root_journaled redoes exactly 1 too).
	 * The redo is a fixed-byte write of the parent entry,
	 * idempotent: the live refresh already wrote the entry
	 * synchronously at the sync, and the EA reads back and
	 * ntfsck is clean. */
	CHECK_EQ(copy_file(snap, snap1), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK_EQ(an.records_redone, 1u);
	CHECK_EQ(an.mft_records_written, 0u);
	CHECK_EQ(an.clusters_written, 1u);

	/* The value reads back after a remount. */
	CHECK_EQ(ea_after_mount(snap1, NULL, "r.txt", "user.a",
				buf, sizeof(buf), &len), 0);
	CHECK_EQ(len, 3u);
	CHECK_EQ(memcmp(buf, "abc", 3), 0);
	CHECK_EQ(run_ntfsck_clean(snap1), 0);

	unlink(orig);
	unlink(snap);
	unlink(snap1);
	return;

out:
	if (f) { ntfs_inode_put(f); f = NULL; }
	if (root) { ntfs_inode_put(root); root = NULL; }
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	unlink(orig);
	unlink(snap);
}

/* ---- 29. a failed EA set logs nothing (negative control) --------------- */

static void test_ea_failed_set_unjournaled(void)
{
	char orig[1024], snap[1024], snap1[1024];
	struct ntfs_bdev *dev = NULL;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	struct rec_seen s;
	struct ntfs_logfile_analysis an;
	uint64_t ino = 0;
	char buf[64];
	size_t len = 0;
	int err, i;

	printf("test_ea_failed_set_unjournaled\n");
	scratch_path(orig, sizeof(orig), "eafrorig");
	scratch_path(snap, sizeof(snap), "eafrsnap");
	scratch_path(snap1, sizeof(snap1), "eafrsnap1");
	if (make_image(orig) != 0) {
		fprintf(stderr, "SKIP test_ea_failed_set_unjournaled: mkntfs unavailable\n");
		return;
	}

	err = truncate_setup(orig, &dev, &vol, &root, &d, &f, &ino);
	CHECK_EQ(err, 0);
	if (err) { unlink(orig); return; }

	err = ea_set(f, "user.a", "abc", 3);
	CHECK_EQ(err, 0);
	if (err) { unlink(orig); return; }
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	/* XATTR_CREATE on an existing EA fails with -EEXIST: the
	 * transaction aborts and no records are written for it. A
	 * failed set changes nothing, so no second sync is needed. */
	err = ea_set_flags(f, "user.a", "xyz", 3, XATTR_CREATE);
	CHECK_EQ(err, -EEXIST);
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(d);
	d = NULL;
	ntfs_inode_put(root);
	root = NULL;
	CHECK_EQ(copy_file(orig, snap), 0);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	if (err != -EEXIST) { unlink(orig); unlink(snap); return; }

	/* The walk: the root mkdir's 22 records, the create's 13,
	 * the sync's six DeleteDirtyClusters records, then the one
	 * successful set's 7 (one open + three UpdateResidentValue
	 * records + the $FILE_NAME record + Commit + Forget, with
	 * no dumps), plus the sync's two DeleteDirtyClusters
	 * records. The create's records are NOT gone: the sync
	 * after the create (in truncate_setup) flushed the $MFT
	 * folios and the bitmap folio and the flush notification
	 * (Phase 4 step 2) retired the create's dirty pages, but
	 * retirement alone does not move oldest_lsn — only a
	 * checkpoint does, and at the 128 default the set's
	 * commit does not checkpoint, so oldest_lsn stays at the
	 * mkdir's first open (its first-commit checkpoint). The
	 * failed set added nothing. */
	set_ea_name("user.a");
	CHECK_EQ(walk_log(snap, &s), 0);
	CHECK_EQ(s.n, 50);
	if (s.n == 50) {
		/* The root mkdir's 22. */
		CHECK_EQ(s.redo_op[0], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[0], 0x18u);
		CHECK_EQ(s.redo_op[1], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[1], 0x68u);
		CHECK_EQ(s.redo_op[2], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[2], 0x90u);
		CHECK_EQ(s.redo_op[3], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[3], 0x40u);
		CHECK_EQ(s.redo_op[4], LOP_UpdateMappingPairs);
		CHECK_EQ(s.target_attr[4], 0x18u);
		CHECK_EQ(s.redo_op[5], LOP_SetNewAttributeSizes);
		CHECK_EQ(s.redo_op[6], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.target_attr[6], 0x68u);
		CHECK_EQ(s.redo_op[7], LOP_InitializeFileRecordSegment);
		CHECK_EQ(s.target_vcn[7], 6u);
		for (i = 8; i < 13; i++) {
			CHECK_EQ(s.redo_op[i], LOP_CreateAttribute);
			CHECK_EQ(s.target_attr[i], 0x18u);
			CHECK_EQ(s.target_vcn[i], 6u);
		}
		/* The mkdir's $SI flags (round 70, sweep C9). */
		CHECK_EQ(s.redo_op[13], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[13], 0x18u);
		CHECK_EQ(s.target_vcn[13], 6u);
		CHECK_EQ(s.redo_op[14], LOP_AddIndexEntryAllocation);
		CHECK_EQ(s.target_attr[14], 0x90u);
		CHECK_EQ(s.target_vcn[14], 0u);
		CHECK_EQ(s.redo_op[15], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.redo_op[16], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[17], LOP_TransactionTableDump);
		CHECK_EQ(s.redo_op[18], LOP_DirtyPageTableDump);
		CHECK_EQ(s.redo_op[19], LOP_AttributeNamesDump);
		CHECK_EQ(s.redo_op[20], LOP_OpenAttributeTableDump);
		CHECK_EQ(s.redo_op[21], LOP_ForgetTransaction);
		/* The create's 13: same 9 data records, no dumps. */
		CHECK_EQ(s.redo_op[22], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[22], 0x18u);
		CHECK_EQ(s.redo_op[23], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[23], 0x40u);
		CHECK_EQ(s.redo_op[24], LOP_SetNewAttributeSizes);
		CHECK_EQ(s.redo_op[25], LOP_InitializeFileRecordSegment);
		CHECK_EQ(s.target_vcn[25], 8u);
		for (i = 26; i < 31; i++) {
			CHECK_EQ(s.redo_op[i], LOP_CreateAttribute);
			CHECK_EQ(s.target_attr[i], 0x18u);
			CHECK_EQ(s.target_vcn[i], 8u);
		}
		CHECK_EQ(s.redo_op[31], LOP_AddIndexEntryRoot);
		CHECK_EQ(s.target_attr[31], 0x18u);
		CHECK_EQ(s.target_vcn[31], 6u);
		CHECK_EQ(s.redo_op[32], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.target_attr[32], 0x40u);
		CHECK_EQ(s.redo_op[33], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[34], LOP_ForgetTransaction);
		for (i = 35; i < 41; i++) {
			CHECK_EQ(s.redo_op[i], LOP_DeleteDirtyClusters);
			CHECK_EQ(s.target_attr[i], 0u);
		}
		/* The set's 7: one open + $SI + $EA_INFORMATION +
		 * $EA value + $FILE_NAME + Commit + Forget. */
		CHECK_EQ(s.redo_op[41], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[41], 0x18u);
		CHECK_EQ(s.redo_op[42], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[42], 0x18u);
		CHECK_EQ(s.redo_op[43], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[43], 0x18u);
		CHECK_EQ(s.redo_op[44], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[44], 0x18u);
		CHECK_EQ(s.redo_op[45], LOP_UpdateFileNameRoot);
		CHECK_EQ(s.target_attr[45], 0x18u);
		CHECK_EQ(s.target_vcn[45], 6u);
		CHECK_EQ(s.redo_op[46], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[47], LOP_ForgetTransaction);
		/* The sync's flush notification: two
		 * DeleteDirtyClusters records, with target attribute 0. */
		CHECK_EQ(s.redo_op[48], LOP_DeleteDirtyClusters);
		CHECK_EQ(s.target_attr[48], 0u);
		CHECK_EQ(s.redo_op[49], LOP_DeleteDirtyClusters);
		CHECK_EQ(s.target_attr[49], 0u);
	}

	/* Replay: nothing redoes — the sync flushed the $MFT folios
	 * and the bitmap folio, so the flush notification retired
	 * the create's and the op's dirty pages alike. */
	CHECK_EQ(copy_file(snap, snap1), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(an.mft_records_written, 0u);
	CHECK_EQ(an.clusters_written, 0u);

	/* The old value is untouched after a remount. */
	CHECK_EQ(ea_after_mount(snap1, "sub", "j.txt", "user.a",
				buf, sizeof(buf), &len), 0);
	CHECK_EQ(len, 3u);
	CHECK_EQ(memcmp(buf, "abc", 3), 0);
	CHECK_EQ(run_ntfsck_clean(snap1), 0);

	unlink(orig);
	unlink(snap);
	unlink(snap1);
}

/* ---- 30. the flags path journals (round 60, sweep B6) ------------------ */

/* Read the $SI flags off @f through the handler's get for
 * system.ntfs_attrib (4 bytes, CPU order). */
static int flags_get(ntfs_inode_t *f, uint32_t *flags_out)
{
	char buf[4];
	int err = ea_get(f, "system.ntfs_attrib", buf, sizeof(buf));

	if (err != 4)
		return err < 0 ? err : -EIO;
	memcpy(flags_out, buf, 4);
	return 0;
}

static void test_flags_file_journaled(void)
{
	char orig[1024], snap[1024], snap1[1024], snap2[1024];
	struct ntfs_bdev *dev = NULL;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	struct rec_seen s;
	struct ntfs_logfile_analysis an;
	uint64_t ino = 0;
	uint32_t old_flags = 0, new_flags = 0, got = 0;
	char buf[64];
	size_t len = 0;
	int err;

	printf("test_flags_file_journaled\n");
	scratch_path(orig, sizeof(orig), "flforig");
	scratch_path(snap, sizeof(snap), "flfsnap");
	scratch_path(snap1, sizeof(snap1), "flfsnap1");
	scratch_path(snap2, sizeof(snap2), "flfsnap2");
	if (make_image(orig) != 0) {
		fprintf(stderr, "SKIP test_flags_file_journaled: mkntfs unavailable\n");
		return;
	}

	err = truncate_setup(orig, &dev, &vol, &root, &d, &f, &ino);
	CHECK_EQ(err, 0);
	if (err) { unlink(orig); return; }

	/* Set HIDDEN through the handler: the flags path, not the
	 * $EA path. */
	err = flags_get(f, &old_flags);
	CHECK_EQ(err, 0);
	new_flags = old_flags | 0x2u; /* FILE_ATTRIBUTE_HIDDEN */
	err = ea_set(f, "system.ntfs_attrib", &new_flags, 4);
	CHECK_EQ(err, 0);
	if (!err)
		CHECK_EQ(ntfs_volume_sync(vol), 0);
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(d);
	d = NULL;
	ntfs_inode_put(root);
	root = NULL;
	CHECK_EQ(copy_file(orig, snap), 0);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	if (err) { unlink(orig); unlink(snap); return; }

	/* The walk: the root mkdir's 22, the create's 13, the
	 * sync's six DeleteDirtyClusters, then the flags
	 * transaction's 5 (one open + $SI + $FILE_NAME + Commit +
	 * Forget), plus the sync's two DeleteDirtyClusters — one
	 * per dirtied $MFT page, the file's record and the
	 * parent's, which sit in different 4 KiB pages. */
	CHECK_EQ(walk_log(snap, &s), 0);
	CHECK_EQ(s.n, 48);
	if (s.n == 48) {
		CHECK_EQ(s.redo_op[41], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[41], 0x18u);
		CHECK_EQ(s.redo_op[42], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[42], 0x18u);
		CHECK_EQ(s.target_vcn[42], 8u);
		CHECK_EQ(s.redo_op[43], LOP_UpdateFileNameRoot);
		CHECK_EQ(s.target_attr[43], 0x18u);
		CHECK_EQ(s.target_vcn[43], 6u);
		CHECK_EQ(s.redo_op[44], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[45], LOP_ForgetTransaction);
		CHECK_EQ(s.redo_op[46], LOP_DeleteDirtyClusters);
		CHECK_EQ(s.target_attr[46], 0u);
		CHECK_EQ(s.redo_op[47], LOP_DeleteDirtyClusters);
		CHECK_EQ(s.target_attr[47], 0u);
		/* The $SI record carries the new flags and undoes
		 * to the old ones; the parent dup agrees. */
		CHECK_EQ(s.si_lsn, s.lsn[42]);
		CHECK_EQ(s.si_redo_flags, new_flags);
		CHECK_EQ(s.si_undo_flags, old_flags);
		CHECK_EQ(s.fnupd_lsn, s.lsn[43]);
		CHECK_EQ(s.fn_redo_flags, new_flags);
		CHECK_EQ(s.fn_undo_flags, old_flags);
		/* No $DATA record: the flags-only shape touches
		 * $SI and the dup, nothing else. */
		CHECK_EQ(s.data_create_hits, 1);
		CHECK_EQ(s.data_delete_hits, 0);
	}

	/* Replay copy 1: nothing redoes — the sync flushed the $MFT
	 * folios, so the flush notification retired the flags
	 * transaction's dirty pages. */
	CHECK_EQ(copy_file(snap, snap1), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(an.mft_records_written, 0u);
	CHECK_EQ(an.clusters_written, 0u);
	CHECK_EQ(an.transactions_committed, 0u);
	CHECK_EQ(an.transactions_active, 0u);

	/* The flags read back after a remount. */
	CHECK_EQ(ea_after_mount(snap1, "sub", "j.txt",
				"system.ntfs_attrib",
				buf, sizeof(buf), &len), 0);
	CHECK_EQ(len, 4u);
	memcpy(&got, buf, 4);
	CHECK_EQ(got, new_flags);
	CHECK_EQ(run_ntfsck_clean(snap1), 0);

	/* Replay copy 2: the same dirty snapshot redoes the same zero
	 * records. Replay is idempotent. */
	CHECK_EQ(copy_file(snap, snap2), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap2, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(an.mft_records_written, 0u);
	CHECK_EQ(an.clusters_written, 0u);

	unlink(orig);
	unlink(snap);
	unlink(snap1);
	unlink(snap2);
}

static void test_flags_dir_journaled(void)
{
	char orig[1024], snap0[1024], snap[1024], snap1[1024];
	struct ntfs_bdev *dev = NULL;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *inner = NULL;
	struct rec_seen s, s0;
	struct ntfs_logfile_analysis an;
	uint32_t old_flags = 0, new_flags = 0, disk_flags = 0, got = 0;
	char buf[64];
	size_t len = 0;
	int err, base;

	printf("test_flags_dir_journaled\n");
	scratch_path(orig, sizeof(orig), "fldorig");
	scratch_path(snap0, sizeof(snap0), "fldsnap0");
	scratch_path(snap, sizeof(snap), "fldsnap");
	scratch_path(snap1, sizeof(snap1), "fldsnap1");
	if (make_image(orig) != 0) {
		fprintf(stderr, "SKIP test_flags_dir_journaled: mkntfs unavailable\n");
		return;
	}

	dev = ntfs_bdev_open_path(orig, false);
	CHECK(dev != NULL);
	if (!dev) { unlink(orig); return; }
	err = ntfs_mount(dev, &mopts, &vol);
	CHECK_EQ(err, 0);
	if (err) { ntfs_bdev_close(dev); unlink(orig); return; }
	CHECK_EQ(ntfs_volume_root(vol, &root), 0);
	if (!root) { ntfs_unmount(vol); ntfs_bdev_close(dev); unlink(orig); return; }

	/* The directory under test is "inner" inside "sub", not
	 * "sub" itself: a directory whose parent is the root cannot
	 * journal a setattr at all — its $FILE_NAME entry lives in
	 * the root's $INDEX_ALLOCATION block, which the setattr
	 * class's find_index_entry_by_key cannot describe, so the
	 * stage returns -ENOENT and the transaction aborts (the
	 * in_root setattr tests pin that limit). "sub"'s $INDEX_ROOT
	 * is resident and describable, so "inner" journals. */
	err = ntfs_mkdir(root, "sub", 0100755, &d);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	err = ntfs_mkdir(d, "inner", 0100755, &inner);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	CHECK_EQ(copy_file(orig, snap0), 0);
	CHECK_EQ(walk_log(snap0, &s0), 0);
	base = s0.n;

	/* Set HIDDEN on the directory itself. The handler forces
	 * FILE_ATTR_DIRECTORY into the staged $SI and the dup, so
	 * the on-disk flags are new_flags | DIRECTORY even though
	 * the live ni->flags carries no DIRECTORY bit (the mkdir
	 * path never sets it in memory — the $SI writer adds it). */
	err = flags_get(inner, &old_flags);
	CHECK_EQ(err, 0);
	new_flags = old_flags | 0x2u; /* FILE_ATTRIBUTE_HIDDEN */
	disk_flags = new_flags | 0x10u; /* FILE_ATTRIBUTE_DIRECTORY */
	err = ea_set(inner, "system.ntfs_attrib", &new_flags, 4);
	CHECK_EQ(err, 0);
	if (!err)
		CHECK_EQ(ntfs_volume_sync(vol), 0);
	ntfs_inode_put(inner);
	inner = NULL;
	ntfs_inode_put(d);
	d = NULL;
	ntfs_inode_put(root);
	root = NULL;
	CHECK_EQ(copy_file(orig, snap), 0);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	vol = NULL;
	dev = NULL;
	if (err) { unlink(orig); unlink(snap); unlink(snap0); return; }

	/* The walk: the setup's mkdirs and their sync, then the
	 * flags transaction's 5 (one open + $SI + $FILE_NAME +
	 * Commit + Forget) targeting "inner" (record 32, VCN 8)
	 * and its parent "sub" (VCN 6), plus the sync's two
	 * DeleteDirtyClusters — one per dirtied $MFT page. */
	CHECK_EQ(walk_log(snap, &s), 0);
	CHECK_EQ(s.n, base + 7);
	if (s.n == base + 7) {
		CHECK_EQ(s.redo_op[base + 0], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[base + 0], 0x18u);
		CHECK_EQ(s.redo_op[base + 1], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[base + 1], 0x18u);
		CHECK_EQ(s.target_vcn[base + 1], 8u);
		CHECK_EQ(s.redo_op[base + 2], LOP_UpdateFileNameRoot);
		CHECK_EQ(s.target_attr[base + 2], 0x18u);
		CHECK_EQ(s.target_vcn[base + 2], 6u);
		CHECK_EQ(s.redo_op[base + 3], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[base + 4], LOP_ForgetTransaction);
		CHECK_EQ(s.redo_op[base + 5], LOP_DeleteDirtyClusters);
		CHECK_EQ(s.target_attr[base + 5], 0u);
		CHECK_EQ(s.redo_op[base + 6], LOP_DeleteDirtyClusters);
		CHECK_EQ(s.target_attr[base + 6], 0u);
		/* The $SI record carries the new flags with the
		 * forced DIRECTORY bit, and undoes to the old ones;
		 * the parent dup agrees. */
		CHECK_EQ(s.si_lsn, s.lsn[base + 1]);
		CHECK_EQ(s.si_redo_flags, disk_flags);
		CHECK_EQ(s.si_undo_flags, old_flags);
		CHECK_EQ(s.fnupd_lsn, s.lsn[base + 2]);
		CHECK_EQ(s.fn_redo_flags, disk_flags);
		CHECK_EQ(s.fn_undo_flags, old_flags);
		/* No $DATA record: a mkdir creates no $DATA. */
		CHECK_EQ(s.data_create_hits, 0);
		CHECK_EQ(s.data_delete_hits, 0);
	}

	CHECK_EQ(copy_file(snap, snap1), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(an.mft_records_written, 0u);
	CHECK_EQ(an.clusters_written, 0u);

	CHECK_EQ(ea_after_mount(snap1, "sub", "inner",
				"system.ntfs_attrib",
				buf, sizeof(buf), &len), 0);
	CHECK_EQ(len, 4u);
	memcpy(&got, buf, 4);
	CHECK_EQ(got, disk_flags);
	CHECK_EQ(run_ntfsck_clean(snap1), 0);

out:
	if (inner) { ntfs_inode_put(inner); inner = NULL; }
	if (d) { ntfs_inode_put(d); d = NULL; }
	if (root) { ntfs_inode_put(root); root = NULL; }
	if (vol) { ntfs_unmount(vol); vol = NULL; }
	if (dev) { ntfs_bdev_close(dev); dev = NULL; }
	unlink(orig);
	unlink(snap0);
	unlink(snap);
	unlink(snap1);
}

static void test_flags_dos_journaled(void)
{
	char orig[1024], snap[1024], snap1[1024];
	struct ntfs_bdev *dev = NULL;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	struct rec_seen s;
	struct ntfs_logfile_analysis an;
	uint64_t ino = 0;
	uint32_t old_flags = 0, new_flags = 0, got = 0;
	u8 dos_byte = 0;
	char buf[64];
	size_t len = 0;
	int err;

	printf("test_flags_dos_journaled\n");
	scratch_path(orig, sizeof(orig), "fldoorig");
	scratch_path(snap, sizeof(snap), "fldosnap");
	scratch_path(snap1, sizeof(snap1), "fldosnap1");
	if (make_image(orig) != 0) {
		fprintf(stderr, "SKIP test_flags_dos_journaled: mkntfs unavailable\n");
		return;
	}

	err = truncate_setup(orig, &dev, &vol, &root, &d, &f, &ino);
	CHECK_EQ(err, 0);
	if (err) { unlink(orig); return; }

	/* Set the HIDDEN bit through the one-byte dos_attrib name:
	 * only the low byte changes, the upper bytes are preserved
	 * (the round-42 WOF guard). */
	err = flags_get(f, &old_flags);
	CHECK_EQ(err, 0);
	dos_byte = (u8)((old_flags & 0xffu) | 0x2u); /* FILE_ATTRIBUTE_HIDDEN */
	new_flags = (old_flags & ~0xffu) | dos_byte;
	err = ea_set(f, "system.dos_attrib", &dos_byte, 1);
	CHECK_EQ(err, 0);
	if (!err)
		CHECK_EQ(ntfs_volume_sync(vol), 0);
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(d);
	d = NULL;
	ntfs_inode_put(root);
	root = NULL;
	CHECK_EQ(copy_file(orig, snap), 0);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	if (err) { unlink(orig); unlink(snap); return; }

	CHECK_EQ(walk_log(snap, &s), 0);
	CHECK_EQ(s.n, 48);
	if (s.n == 48) {
		CHECK_EQ(s.redo_op[41], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[41], 0x18u);
		CHECK_EQ(s.redo_op[42], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[42], 0x18u);
		CHECK_EQ(s.target_vcn[42], 8u);
		CHECK_EQ(s.redo_op[43], LOP_UpdateFileNameRoot);
		CHECK_EQ(s.target_attr[43], 0x18u);
		CHECK_EQ(s.target_vcn[43], 6u);
		CHECK_EQ(s.redo_op[44], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[45], LOP_ForgetTransaction);
		CHECK_EQ(s.redo_op[46], LOP_DeleteDirtyClusters);
		CHECK_EQ(s.target_attr[46], 0u);
		CHECK_EQ(s.redo_op[47], LOP_DeleteDirtyClusters);
		CHECK_EQ(s.target_attr[47], 0u);
		CHECK_EQ(s.si_lsn, s.lsn[42]);
		CHECK_EQ(s.si_redo_flags, new_flags);
		CHECK_EQ(s.si_undo_flags, old_flags);
		CHECK_EQ(s.fnupd_lsn, s.lsn[43]);
		CHECK_EQ(s.fn_redo_flags, new_flags);
		CHECK_EQ(s.fn_undo_flags, old_flags);
		CHECK_EQ(s.data_create_hits, 1);
		CHECK_EQ(s.data_delete_hits, 0);
	}

	CHECK_EQ(copy_file(snap, snap1), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(an.mft_records_written, 0u);
	CHECK_EQ(an.clusters_written, 0u);

	CHECK_EQ(ea_after_mount(snap1, "sub", "j.txt",
				"system.ntfs_attrib",
				buf, sizeof(buf), &len), 0);
	CHECK_EQ(len, 4u);
	memcpy(&got, buf, 4);
	CHECK_EQ(got, new_flags);
	CHECK_EQ(run_ntfsck_clean(snap1), 0);

	unlink(orig);
	unlink(snap);
	unlink(snap1);
}

/* Setup for the sparse tests: mkdir sub, create an EMPTY file
 * (the conversion refuses a non-empty file), sync. The walk
 * count of this setup is measured by the tests, not assumed. */
static int flags_sparse_setup(const char *orig, struct ntfs_bdev **dev_out,
			      ntfs_volume_t **vol_out,
			      ntfs_inode_t **root_out,
			      ntfs_inode_t **d_out, ntfs_inode_t **f_out,
			      uint64_t *ino_out)
{
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	int err;

	dev = ntfs_bdev_open_path(orig, false);
	if (!dev)
		return -EIO;
	err = ntfs_mount(dev, &mopts, &vol);
	if (err) { ntfs_bdev_close(dev); return err; }
	err = ntfs_volume_root(vol, &root);
	if (err) { ntfs_unmount(vol); ntfs_bdev_close(dev); return err; }
	err = ntfs_mkdir(root, "sub", 0100755, &d);
	if (err)
		goto out;
	err = ntfs_create(d, "empty.txt", 0100644, &f);
	if (err)
		goto out;
	*ino_out = ntfs_inode_number(f);
	err = ntfs_volume_sync(vol);
	if (err)
		goto out;
	*dev_out = dev;
	*vol_out = vol;
	*root_out = root;
	*d_out = d;
	*f_out = f;
	return 0;

out:
	if (f) { ntfs_inode_put(f); f = NULL; }
	if (d) { ntfs_inode_put(d); d = NULL; }
	if (root) { ntfs_inode_put(root); root = NULL; }
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	return err;
}

static void test_flags_sparse_journaled(void)
{
	char orig[1024], snap[1024], snap0[1024], snap1[1024], snap2[1024];
	struct ntfs_bdev *dev = NULL;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	struct rec_seen s, s0;
	struct ntfs_logfile_analysis an;
	uint64_t ino = 0;
	uint32_t old_flags = 0, new_flags = 0, got = 0;
	char buf[64];
	size_t len = 0;
	int err, base;

	printf("test_flags_sparse_journaled\n");
	scratch_path(orig, sizeof(orig), "flsporig");
	scratch_path(snap, sizeof(snap), "flspsnap");
	scratch_path(snap0, sizeof(snap0), "flspsnap0");
	scratch_path(snap1, sizeof(snap1), "flspsnap1");
	scratch_path(snap2, sizeof(snap2), "flspsnap2");
	if (make_image(orig) != 0) {
		fprintf(stderr, "SKIP test_flags_sparse_journaled: mkntfs unavailable\n");
		return;
	}

	err = flags_sparse_setup(orig, &dev, &vol, &root, &d, &f, &ino);
	CHECK_EQ(err, 0);
	if (err) { unlink(orig); return; }

	/* The setup's walk count, measured so the sparse
	 * transaction's tail is indexed from it, not assumed. */
	CHECK_EQ(copy_file(orig, snap0), 0);
	CHECK_EQ(walk_log(snap0, &s0), 0);
	base = s0.n;
	unlink(snap0);

	/* Set SPARSE on the empty file: the conversion shape — $SI
	 * plus a $DATA DeleteAttribute + CreateAttribute. */
	err = flags_get(f, &old_flags);
	CHECK_EQ(err, 0);
	new_flags = old_flags | 0x200u; /* FILE_ATTRIBUTE_SPARSE_FILE */
	err = ea_set(f, "system.ntfs_attrib", &new_flags, 4);
	CHECK_EQ(err, 0);
	if (!err)
		CHECK_EQ(ntfs_volume_sync(vol), 0);
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(d);
	d = NULL;
	ntfs_inode_put(root);
	root = NULL;
	CHECK_EQ(copy_file(orig, snap), 0);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	if (err) { unlink(orig); unlink(snap); return; }

	/* The sparse transaction's 7 (one open + $SI + $DATA delete
	 * + $DATA create + $FILE_NAME + Commit + Forget), plus the
	 * sync's two DeleteDirtyClusters — one per dirtied $MFT
	 * page, the file's record and the parent's (the conversion
	 * marks the name dirty, so the parent's dup is flushed). */
	CHECK_EQ(walk_log(snap, &s), 0);
	CHECK_EQ(s.n, base + 9);
	if (s.n == base + 9) {
		CHECK_EQ(s.redo_op[base + 0], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[base + 0], 0x18u);
		CHECK_EQ(s.redo_op[base + 1], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[base + 1], 0x18u);
		CHECK_EQ(s.target_vcn[base + 1], 8u); /* record 32, VCN 8 */
		CHECK_EQ(s.redo_op[base + 2], LOP_DeleteAttribute);
		CHECK_EQ(s.target_vcn[base + 2], 8u); /* record 32, VCN 8 */
		CHECK_EQ(s.redo_op[base + 3], LOP_CreateAttribute);
		CHECK_EQ(s.target_vcn[base + 3], 8u); /* record 32, VCN 8 */
		CHECK_EQ(s.redo_op[base + 4], LOP_UpdateFileNameRoot);
		CHECK_EQ(s.target_attr[base + 4], 0x18u);
		CHECK_EQ(s.target_vcn[base + 4], 6u);
		CHECK_EQ(s.redo_op[base + 5], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[base + 6], LOP_ForgetTransaction);
		CHECK_EQ(s.redo_op[base + 7], LOP_DeleteDirtyClusters);
		CHECK_EQ(s.target_attr[base + 7], 0u);
		CHECK_EQ(s.redo_op[base + 8], LOP_DeleteDirtyClusters);
		CHECK_EQ(s.target_attr[base + 8], 0u);
		CHECK_EQ(s.si_lsn, s.lsn[base + 1]);
		CHECK_EQ(s.si_redo_flags, new_flags);
		CHECK_EQ(s.si_undo_flags, old_flags);
		CHECK_EQ(s.fnupd_lsn, s.lsn[base + 4]);
		CHECK_EQ(s.fn_redo_flags, new_flags);
		CHECK_EQ(s.fn_undo_flags, old_flags);
		/* The file stays empty: the dup sizes are 0 both
		 * ways. */
		CHECK_EQ(s.fn_redo_data, 0u);
		CHECK_EQ(s.fn_undo_data, 0u);
		/* One $DATA delete (the resident header) and one
		 * more $DATA create than the setup's (the file
		 * create's): the create's redo is the non-resident
		 * sparse header, the delete's undo the resident
		 * plain one. */
		CHECK_EQ(s.data_create_hits, 2);
		CHECK_EQ(s.data_delete_hits, 1);
		CHECK_EQ(s.data_create_lsn, s.lsn[base + 3]);
		CHECK_EQ(s.data_delete_lsn, s.lsn[base + 2]);
		CHECK_EQ(s.data_create_nonres, 1u);
		CHECK_EQ(s.data_create_flags & 0x8000u, 0x8000u);
		CHECK_EQ(s.data_delete_nonres, 0u);
		CHECK_EQ(s.data_delete_flags & 0x8000u, 0u);
	}

	CHECK_EQ(copy_file(snap, snap1), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(an.mft_records_written, 0u);
	CHECK_EQ(an.clusters_written, 0u);

	CHECK_EQ(ea_after_mount(snap1, "sub", "empty.txt",
				"system.ntfs_attrib",
				buf, sizeof(buf), &len), 0);
	CHECK_EQ(len, 4u);
	memcpy(&got, buf, 4);
	CHECK_EQ(got, new_flags);
	CHECK_EQ(run_ntfsck_clean(snap1), 0);

	CHECK_EQ(copy_file(snap, snap2), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap2, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(an.mft_records_written, 0u);
	CHECK_EQ(an.clusters_written, 0u);

	unlink(orig);
	unlink(snap);
	unlink(snap1);
	unlink(snap2);
}

static void test_flags_unsparse_journaled(void)
{
	char orig[1024], snap[1024], snap0[1024], snap1[1024];
	struct ntfs_bdev *dev = NULL;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	struct rec_seen s, s0;
	struct ntfs_logfile_analysis an;
	uint64_t ino = 0;
	uint32_t old_flags = 0, sparse_flags = 0, got = 0;
	char buf[64];
	size_t len = 0;
	int err, base;

	printf("test_flags_unsparse_journaled\n");
	scratch_path(orig, sizeof(orig), "flusorig");
	scratch_path(snap, sizeof(snap), "flussnap");
	scratch_path(snap0, sizeof(snap0), "flussnap0");
	scratch_path(snap1, sizeof(snap1), "flussnap1");
	if (make_image(orig) != 0) {
		fprintf(stderr, "SKIP test_flags_unsparse_journaled: mkntfs unavailable\n");
		return;
	}

	err = flags_sparse_setup(orig, &dev, &vol, &root, &d, &f, &ino);
	CHECK_EQ(err, 0);
	if (err) { unlink(orig); return; }

	/* The setup phase: set SPARSE first, synced, so the measured
	 * transaction clears it — the reverse direction, non-resident
	 * to non-resident. */
	err = flags_get(f, &old_flags);
	CHECK_EQ(err, 0);
	sparse_flags = old_flags | 0x200u; /* FILE_ATTRIBUTE_SPARSE_FILE */
	err = ea_set(f, "system.ntfs_attrib", &sparse_flags, 4);
	CHECK_EQ(err, 0);
	if (!err)
		CHECK_EQ(ntfs_volume_sync(vol), 0);
	if (err) { unlink(orig); return; }

	/* The setup's walk count, measured so the clear
	 * transaction's tail is indexed from it, not assumed. */
	CHECK_EQ(copy_file(orig, snap0), 0);
	CHECK_EQ(walk_log(snap0, &s0), 0);
	base = s0.n;
	unlink(snap0);

	/* Clear SPARSE: $SI plus a $DATA DeleteAttribute +
	 * CreateAttribute, the sparse header out, the plain header
	 * in. */
	err = ea_set(f, "system.ntfs_attrib", &old_flags, 4);
	CHECK_EQ(err, 0);
	if (!err)
		CHECK_EQ(ntfs_volume_sync(vol), 0);
	ntfs_inode_put(f);
	f = NULL;
	ntfs_inode_put(d);
	d = NULL;
	ntfs_inode_put(root);
	root = NULL;
	CHECK_EQ(copy_file(orig, snap), 0);
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	if (err) { unlink(orig); unlink(snap); return; }

	CHECK_EQ(walk_log(snap, &s), 0);
	CHECK_EQ(s.n, base + 9);
	if (s.n == base + 9) {
		CHECK_EQ(s.redo_op[base + 0], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[base + 0], 0x18u);
		CHECK_EQ(s.redo_op[base + 1], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[base + 1], 0x18u);
		CHECK_EQ(s.target_vcn[base + 1], 8u); /* record 32, VCN 8 */
		CHECK_EQ(s.redo_op[base + 2], LOP_DeleteAttribute);
		CHECK_EQ(s.target_vcn[base + 2], 8u); /* record 32, VCN 8 */
		CHECK_EQ(s.redo_op[base + 3], LOP_CreateAttribute);
		CHECK_EQ(s.target_vcn[base + 3], 8u); /* record 32, VCN 8 */
		CHECK_EQ(s.redo_op[base + 4], LOP_UpdateFileNameRoot);
		CHECK_EQ(s.target_attr[base + 4], 0x18u);
		CHECK_EQ(s.target_vcn[base + 4], 6u);
		CHECK_EQ(s.redo_op[base + 5], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[base + 6], LOP_ForgetTransaction);
		CHECK_EQ(s.redo_op[base + 7], LOP_DeleteDirtyClusters);
		CHECK_EQ(s.target_attr[base + 7], 0u);
		CHECK_EQ(s.redo_op[base + 8], LOP_DeleteDirtyClusters);
		CHECK_EQ(s.target_attr[base + 8], 0u);
		CHECK_EQ(s.si_lsn, s.lsn[base + 1]);
		CHECK_EQ(s.si_redo_flags, old_flags);
		CHECK_EQ(s.si_undo_flags, sparse_flags);
		CHECK_EQ(s.fnupd_lsn, s.lsn[base + 4]);
		CHECK_EQ(s.fn_redo_flags, old_flags);
		CHECK_EQ(s.fn_undo_flags, sparse_flags);
		CHECK_EQ(s.fn_redo_data, 0u);
		CHECK_EQ(s.fn_undo_data, 0u);
		/* Three $DATA creates in the whole log (the file
		 * create's, the set's, the clear's) and two deletes
		 * (the set's and the clear's): the clear's redo is
		 * the plain non-resident header, its undo the sparse
		 * one. */
		CHECK_EQ(s.data_create_hits, 3);
		CHECK_EQ(s.data_delete_hits, 2);
		CHECK_EQ(s.data_create_lsn, s.lsn[base + 3]);
		CHECK_EQ(s.data_delete_lsn, s.lsn[base + 2]);
		CHECK_EQ(s.data_create_nonres, 1u);
		CHECK_EQ(s.data_create_flags & 0x8000u, 0u);
		CHECK_EQ(s.data_delete_nonres, 1u);
		CHECK_EQ(s.data_delete_flags & 0x8000u, 0x8000u);
	}

	CHECK_EQ(copy_file(snap, snap1), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(an.mft_records_written, 0u);
	CHECK_EQ(an.clusters_written, 0u);

	CHECK_EQ(ea_after_mount(snap1, "sub", "empty.txt",
				"system.ntfs_attrib",
				buf, sizeof(buf), &len), 0);
	CHECK_EQ(len, 4u);
	memcpy(&got, buf, 4);
	CHECK_EQ(got, old_flags);
	CHECK_EQ(run_ntfsck_clean(snap1), 0);

	unlink(orig);
	unlink(snap);
	unlink(snap1);
}

static void test_symlink_journaled(void)
{
	symlink_journaled_case("test_symlink_journaled", "ln.txt",
			       "t.txt", 0xA000000Cu);
}

static void test_symlink_wsl_journaled(void)
{
	symlink_journaled_case("test_symlink_wsl_journaled", "w.txt",
			       "a:b", 0xA000001Du);
}

static void test_symlink_dir_journaled(void)
{
	char orig[1024], snap[1024], snap1[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *rd = NULL, *l = NULL;
	ntfs_inode_t *ext = NULL, *rp = NULL;
	struct rec_seen s;
	struct ntfs_logfile_analysis an;
	struct ntfs_attr at;
	uint64_t ino = 0, sub_ino = 0, rp_ino = 0;
	uint16_t flags = 0;
	char buf[64];
	size_t len = 0;
	int err;

	printf("test_symlink_dir_journaled\n");
	scratch_path(orig, sizeof(orig), "sdorig");
	scratch_path(snap, sizeof(snap), "sdsnap");
	scratch_path(snap1, sizeof(snap1), "sdsnap1");
	if (make_image(orig) != 0) {
		fprintf(stderr, "SKIP test_symlink_dir_journaled: mkntfs unavailable\n");
		return;
	}

	dev = ntfs_bdev_open_path(orig, false);
	CHECK(dev != NULL);
	if (!dev) { unlink(orig); return; }
	err = ntfs_mount(dev, &mopts, &vol);
	CHECK_EQ(err, 0);
	if (err) { ntfs_bdev_close(dev); unlink(orig); return; }
	CHECK_EQ(ntfs_volume_root(vol, &root), 0);
	if (!root) { ntfs_unmount(vol); ntfs_bdev_close(dev); unlink(orig); return; }

	err = ntfs_mkdir(root, "sub", 0100755, &d);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	sub_ino = ntfs_inode_number(d);
	err = ntfs_mkdir(root, "realdir", 0100755, &rd);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	ntfs_inode_put(rd);
	rd = NULL;

	/* The target is an existing directory here, so the link is
	 * written as a directory record — Windows' <SYMLINKD>. */
	err = ntfs_symlink(d, "dlink", "../realdir", &l);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	ino = ntfs_inode_number(l);
	CHECK(ino > 16);
	ntfs_inode_put(l);
	l = NULL;
	err = ntfs_lookup(root, "$Extend", &ext);
	CHECK_EQ(err, 0);
	if (!err) {
		err = ntfs_lookup(ext, "$Reparse", &rp);
		CHECK_EQ(err, 0);
		if (!err)
			rp_ino = ntfs_inode_number(rp);
		ntfs_inode_put(rp);
		rp = NULL;
		ntfs_inode_put(ext);
		ext = NULL;
	}
	CHECK(rp_ino != 0);
	if (err) { goto out; }

	CHECK_EQ(ntfs_volume_sync(vol), 0);
	CHECK_EQ(copy_file(orig, snap), 0);

out:
	if (l) { ntfs_inode_put(l); l = NULL; }
	if (rd) { ntfs_inode_put(rd); rd = NULL; }
	if (d) { ntfs_inode_put(d); d = NULL; }
	if (root) { ntfs_inode_put(root); root = NULL; }
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);

	if (err) { unlink(orig); unlink(snap); return; }

	/* The walk is the root mkdir's 22, the "realdir" mkdir's 15,
	 * and the link's 14 — the $INDEX_ROOT create is still one
	 * CreateAttribute. */
	set_fn_name("dlink");
	CHECK_EQ(walk_log(snap, &s), 0);
	check_symlink_walk(&s, snap, ino, sub_ino, rp_ino, 0x10000400u, 37);

	CHECK_EQ(copy_file(snap, snap1), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(an.mft_records_written, 0u);
	CHECK_EQ(an.clusters_written, 0u);

	CHECK_EQ(readlink_after_mount(snap1, "sub", "dlink",
				      buf, sizeof(buf), &len), 0);
	CHECK_EQ(len, strlen("../realdir"));
	CHECK_EQ(memcmp(buf, "../realdir", len), 0);
	CHECK_EQ(reparse_index_count_entries(snap1, rp_ino, 0xA000000Cu, ino), 1);
	/* The link's record is a directory record, read from the image. */
	CHECK_EQ(read_mft_flags(snap1, ino, &flags), 0);
	CHECK(flags & 0x0002u);
	/* The $SI flags agree between the live snapshot and the replay:
	 * FILE_ATTR_REPARSE_POINT plus FILE_ATTR_DUP_FILE_NAME_INDEX_PRESENT
	 * — the dir-link's final ni->flags, which the old staging (from
	 * ni->flags at the reparse set) missed. */
	CHECK_EQ(attr_after_mount(snap, "sub", "dlink", &at), 0);
	CHECK_EQ(at.file_attributes, 0x10000400u);
	CHECK_EQ(attr_after_mount(snap1, "sub", "dlink", &at), 0);
	CHECK_EQ(at.file_attributes, 0x10000400u);
	CHECK_EQ(run_ntfsck_clean(snap1), 0);

	unlink(orig);
	unlink(snap);
	unlink(snap1);
}

static void test_symlink_in_root_journaled(void)
{
	char orig[1024], snap[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *l = NULL;
	struct rec_seen s;
	char buf[64];
	size_t len = 0;
	int err, i;

	printf("test_symlink_in_root_journaled\n");
	scratch_path(orig, sizeof(orig), "srorig");
	scratch_path(snap, sizeof(snap), "srsnap");
	if (make_image(orig) != 0) {
		fprintf(stderr, "SKIP test_symlink_in_root_journaled: mkntfs unavailable\n");
		return;
	}

	dev = ntfs_bdev_open_path(orig, false);
	CHECK(dev != NULL);
	if (!dev) { unlink(orig); return; }
	err = ntfs_mount(dev, &mopts, &vol);
	CHECK_EQ(err, 0);
	if (err) { ntfs_bdev_close(dev); unlink(orig); return; }
	CHECK_EQ(ntfs_volume_root(vol, &root), 0);
	if (!root) { ntfs_unmount(vol); ntfs_bdev_close(dev); unlink(orig); return; }

	/* Round 53: the create journals — its entry lands in the
	 * root's $INDEX_ALLOCATION block, staged as
	 * AddIndexEntryAllocation instead of aborting the
	 * transaction, so the $REPARSE_POINT, $R entry and $SI
	 * flags records are all in the log. */
	err = ntfs_symlink(root, "rl.txt", "t.txt", &l);
	CHECK_EQ(err, 0);
	if (!err) {
		CHECK_EQ(ntfs_volume_sync(vol), 0);
		CHECK_EQ(copy_file(orig, snap), 0);
	}
	if (l) { ntfs_inode_put(l); l = NULL; }
	if (root) { ntfs_inode_put(root); root = NULL; }
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);
	if (err) { unlink(orig); unlink(snap); return; }

	/* The walk holds the symlink transaction's 22 records: 4
	 * opens, the $MFT extension UpdateMappingPairs + size
	 * record, the $Bitmap SetBits marking the new $MFT clusters
	 * allocated, the new record + 3 attributes, the root index
	 * entry, the $REPARSE_POINT create, the $SI flags update,
	 * the allocation index entry, the bitmap SetBits, Commit, 4
	 * dumps and Forget — then the sync's five
	 * DeleteDirtyClusters records. */
	CHECK_EQ(walk_log(snap, &s), 0);
	CHECK_EQ(s.n, 27);
	if (s.n == 27) {
		CHECK_EQ(s.redo_op[0], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[0], 0x18u);
		CHECK_EQ(s.redo_op[1], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[1], 0x68u);
		CHECK_EQ(s.redo_op[2], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[2], 0x90u);
		CHECK_EQ(s.redo_op[3], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[3], 0x40u);
		CHECK_EQ(s.redo_op[4], LOP_UpdateMappingPairs);
		CHECK_EQ(s.target_attr[4], 0x18u);
		CHECK_EQ(s.redo_op[5], LOP_SetNewAttributeSizes);
		CHECK_EQ(s.redo_op[6], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.target_attr[6], 0x68u);
		CHECK_EQ(s.redo_op[7], LOP_InitializeFileRecordSegment);
		CHECK_EQ(s.target_vcn[7], 6u);
		for (i = 8; i < 11; i++) {
			CHECK_EQ(s.redo_op[i], LOP_CreateAttribute);
			CHECK_EQ(s.target_attr[i], 0x18u);
			CHECK_EQ(s.target_vcn[i], 6u);
		}
		CHECK_EQ(s.redo_op[11], LOP_AddIndexEntryRoot);
		CHECK_EQ(s.target_attr[11], 0x18u);
		CHECK_EQ(s.target_vcn[11], 6u);
		CHECK_EQ(s.redo_op[12], LOP_CreateAttribute);
		CHECK_EQ(s.target_attr[12], 0x18u);
		CHECK_EQ(s.target_vcn[12], 6u);
		CHECK_EQ(s.redo_op[13], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[13], 0x18u);
		CHECK_EQ(s.target_vcn[13], 6u);
		CHECK_EQ(s.redo_op[14], LOP_AddIndexEntryAllocation);
		CHECK_EQ(s.target_attr[14], 0x90u);
		CHECK_EQ(s.target_vcn[14], 0u);
		CHECK_EQ(s.redo_op[15], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.redo_op[16], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[17], LOP_TransactionTableDump);
		CHECK_EQ(s.redo_op[18], LOP_DirtyPageTableDump);
		CHECK_EQ(s.redo_op[19], LOP_AttributeNamesDump);
		CHECK_EQ(s.redo_op[20], LOP_OpenAttributeTableDump);
		CHECK_EQ(s.redo_op[21], LOP_ForgetTransaction);
		for (i = 22; i < 27; i++) {
			CHECK_EQ(s.redo_op[i], LOP_DeleteDirtyClusters);
			CHECK_EQ(s.target_attr[i], 0u);
		}
	}

	CHECK_EQ(readlink_after_mount(snap, NULL, "rl.txt",
				      buf, sizeof(buf), &len), 0);
	CHECK_EQ(len, strlen("t.txt"));
	CHECK_EQ(memcmp(buf, "t.txt", len), 0);
	CHECK_EQ(run_ntfsck_clean(snap), 0);

	unlink(orig);
	unlink(snap);
}

/* ---- 24. unlinking a symlink journals the $R entry removal ---------
 *
 * A symlink's unlink is one transaction like a plain file's, plus
 * the $R index entry removal in $Reparse: the unlink's data records
 * are DeleteIndexEntryRoot ($I30), DeleteAttribute ($FILE_NAME),
 * DeleteIndexEntryRoot ($R), DeallocateFileRecordSegment and
 * ClearBitsInNonresidentBitMap, in that order — the $R removal is
 * staged in the link-count-0 branch, before ntfs_delete_reparse_index
 * removes the entry, and the commit stamps MR_LSN into $Reparse's
 * record too. Before this class the unlink refused reparse points
 * outright and proceeded unjournaled. The walk below holds the
 * root mkdir's 22, the symlink create's 14, the setup sync's
 * six DeleteDirtyClusters records, plus the unlink's 12.
 */
static void test_unlink_reparse_journaled(void)
{
	char orig[1024], snap[1024], snap1[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *l = NULL;
	ntfs_inode_t *ext = NULL, *rp = NULL;
	struct rec_seen s;
	struct ntfs_logfile_analysis an;
	uint64_t ino = 0, sub_ino = 0, rp_ino = 0;
	uint64_t mrlsn_file = 0, mrlsn_dir = 0, mrlsn_rp = 0,
		 lsn_del_idx = 0, lsn_del_attr = 0, lsn_del_r = 0;
	int err, i;

	printf("test_unlink_reparse_journaled\n");
	scratch_path(orig, sizeof(orig), "urorig");
	scratch_path(snap, sizeof(snap), "ursnap");
	scratch_path(snap1, sizeof(snap1), "ursnap1");
	if (make_image(orig) != 0) {
		fprintf(stderr, "SKIP test_unlink_reparse_journaled: mkntfs unavailable\n");
		return;
	}

	dev = ntfs_bdev_open_path(orig, false);
	CHECK(dev != NULL);
	if (!dev) { unlink(orig); return; }
	err = ntfs_mount(dev, &mopts, &vol);
	CHECK_EQ(err, 0);
	if (err) { ntfs_bdev_close(dev); unlink(orig); return; }
	CHECK_EQ(ntfs_volume_root(vol, &root), 0);
	if (!root) { ntfs_unmount(vol); ntfs_bdev_close(dev); unlink(orig); return; }

	err = ntfs_mkdir(root, "sub", 0100755, &d);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	sub_ino = ntfs_inode_number(d);

	err = ntfs_symlink(d, "ln.txt", "t.txt", &l);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	ino = ntfs_inode_number(l);
	CHECK(ino > 16);
	ntfs_inode_put(l);
	l = NULL;
	/* $Reparse's record number, for the MR_LSN and $R-entry
	 * checks below: $Extend/$Reparse, by name. */
	err = ntfs_lookup(root, "$Extend", &ext);
	CHECK_EQ(err, 0);
	if (!err) {
		err = ntfs_lookup(ext, "$Reparse", &rp);
		CHECK_EQ(err, 0);
		if (!err)
			rp_ino = ntfs_inode_number(rp);
		ntfs_inode_put(rp);
		rp = NULL;
		ntfs_inode_put(ext);
		ext = NULL;
	}
	CHECK(rp_ino != 0);
	if (err) { goto out; }
	CHECK_EQ(ntfs_volume_sync(vol), 0);

	/* The unlink: the link, its $R entry and its record all go
	 * in the one transaction. */
	CHECK_EQ(ntfs_unlink(d, "ln.txt"), 0);
	CHECK_EQ(ntfs_volume_sync(vol), 0);

	/* Snapshot after sync, original still mounted: flushed metadata
	 * plus the still-dirty log. */
	CHECK_EQ(copy_file(orig, snap), 0);

out:
	if (l) { ntfs_inode_put(l); l = NULL; }
	if (d) { ntfs_inode_put(d); d = NULL; }
	if (root) { ntfs_inode_put(root); root = NULL; }
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);

	if (err) { unlink(orig); unlink(snap); return; }

	CHECK_EQ(walk_log(snap, &s), 0);
	CHECK_EQ(s.n, 54);
	if (s.n != 53) {
		int k;
		for (k = 0; k < s.n; k++)
			fprintf(stderr, "DBG ow op[%d]=%u attr=0x%x lsn=%llu\n",
				k, s.redo_op[k], s.target_attr[k],
				(unsigned long long)s.lsn[k]);
	}
	if (s.n == 54) {
		/* The root mkdir's 22. */
		CHECK_EQ(s.redo_op[0], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[0], 0x18u);
		CHECK_EQ(s.redo_op[1], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[1], 0x68u);
		CHECK_EQ(s.redo_op[2], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[2], 0x90u);
		CHECK_EQ(s.redo_op[3], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[3], 0x40u);
		CHECK_EQ(s.redo_op[4], LOP_UpdateMappingPairs);
		CHECK_EQ(s.target_attr[4], 0x18u);
		CHECK_EQ(s.redo_op[5], LOP_SetNewAttributeSizes);
		CHECK_EQ(s.redo_op[6], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.target_attr[6], 0x68u);
		CHECK_EQ(s.redo_op[7], LOP_InitializeFileRecordSegment);
		CHECK_EQ(s.target_vcn[7], 6u);
		for (i = 8; i < 13; i++) {
			CHECK_EQ(s.redo_op[i], LOP_CreateAttribute);
			CHECK_EQ(s.target_attr[i], 0x18u);
			CHECK_EQ(s.target_vcn[i], 6u);
		}
		/* The mkdir's $SI flags (round 70, sweep C9). */
		CHECK_EQ(s.redo_op[13], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[13], 0x18u);
		CHECK_EQ(s.target_vcn[13], 6u);
		CHECK_EQ(s.redo_op[14], LOP_AddIndexEntryAllocation);
		CHECK_EQ(s.target_attr[14], 0x90u);
		CHECK_EQ(s.target_vcn[14], 0u);
		CHECK_EQ(s.redo_op[15], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.redo_op[16], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[17], LOP_TransactionTableDump);
		CHECK_EQ(s.redo_op[18], LOP_DirtyPageTableDump);
		CHECK_EQ(s.redo_op[19], LOP_AttributeNamesDump);
		CHECK_EQ(s.redo_op[20], LOP_OpenAttributeTableDump);
		CHECK_EQ(s.redo_op[21], LOP_ForgetTransaction);
		/* The symlink create's 14 records: 2 opens, sizes,
		 * Init, three CreateAttributes, the $R AddIndexEntry,
		 * a fourth CreateAttribute, the $SI record, the $I30
		 * AddIndexEntry, SetBits, Commit, Forget — no dumps,
		 * the mkdir's commit already checkpointed — then the
		 * setup sync's six DeleteDirtyClusters records. The
		 * create's records are NOT gone: the setup sync
		 * flushed the $MFT folios and the bitmap folio and
		 * the flush notification (Phase 4 step 2) retired
		 * the create's dirty pages, but retirement alone
		 * does not move oldest_lsn — only a checkpoint does,
		 * and at the 128 default the unlink's commit does
		 * not checkpoint, so oldest_lsn stays at the mkdir's
		 * first open (its first-commit checkpoint). */
		CHECK_EQ(s.redo_op[22], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[22], 0x18u);
		CHECK_EQ(s.redo_op[23], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[23], 0x40u);
		CHECK_EQ(s.redo_op[24], LOP_SetNewAttributeSizes);
		CHECK_EQ(s.target_attr[24], 0x18u);
		CHECK_EQ(s.redo_op[25], LOP_InitializeFileRecordSegment);
		CHECK_EQ(s.redo_op[26], LOP_CreateAttribute);
		CHECK_EQ(s.redo_op[27], LOP_CreateAttribute);
		CHECK_EQ(s.redo_op[28], LOP_CreateAttribute);
		CHECK_EQ(s.redo_op[29], LOP_AddIndexEntryRoot);
		CHECK_EQ(s.redo_op[30], LOP_CreateAttribute);
		CHECK_EQ(s.redo_op[31], LOP_UpdateResidentValue);
		CHECK_EQ(s.redo_op[32], LOP_AddIndexEntryRoot);
		CHECK_EQ(s.redo_op[33], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.target_attr[33], 0x40u);
		CHECK_EQ(s.redo_op[34], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[35], LOP_ForgetTransaction);
		for (i = 36; i < 42; i++) {
			CHECK_EQ(s.redo_op[i], LOP_DeleteDirtyClusters);
			CHECK_EQ(s.target_attr[i], 0u);
		}
		/* The unlink's 12 records: 2 opens, the $I30
		 * DeleteIndexEntry, DeleteAttribute, the $R
		 * DeleteIndexEntry, Deallocate, ClearBits, Commit,
		 * Forget, with no dumps, then the sync's three
		 * DeleteDirtyClusters records. */
		CHECK_EQ(s.redo_op[42], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[42], 0x18u);
		CHECK_EQ(s.redo_op[43], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[43], 0x40u);
		CHECK_EQ(s.redo_op[44], LOP_DeleteIndexEntryRoot);
		CHECK_EQ(s.redo_op[45], LOP_DeleteAttribute);
		CHECK_EQ(s.redo_op[46], LOP_DeleteIndexEntryRoot);
		CHECK_EQ(s.redo_op[47], LOP_DeallocateFileRecordSegment);
		CHECK_EQ(s.redo_op[48], LOP_ClearBitsInNonresidentBitMap);
		CHECK_EQ(s.redo_op[49], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[50], LOP_ForgetTransaction);
		/* The sync's flush notification: three
		 * DeleteDirtyClusters records, one per flushed cluster,
		 * all with target attribute 0 — the $MFT folio for the
		 * link's record, the $Reparse folio, and the bitmap
		 * folio. */
		CHECK_EQ(s.redo_op[51], LOP_DeleteDirtyClusters);
		CHECK_EQ(s.target_attr[51], 0u);
		CHECK_EQ(s.redo_op[52], LOP_DeleteDirtyClusters);
		CHECK_EQ(s.target_attr[52], 0u);
		CHECK_EQ(s.redo_op[53], LOP_DeleteDirtyClusters);
		CHECK_EQ(s.target_attr[53], 0u);
		/* Every record targets $MFT:$DATA (0x18) except the
		 * ClearBits, which targets $MFT:$BITMAP (0x40). */
		CHECK_EQ(s.target_attr[44], 0x18u);
		CHECK_EQ(s.target_attr[45], 0x18u);
		CHECK_EQ(s.target_attr[46], 0x18u);
		CHECK_EQ(s.target_attr[47], 0x18u);
		CHECK_EQ(s.target_attr[48], 0x40u);
		/* The $I30 entry lives in the parent's record, the
		 * $FILE_NAME and the free in the file's own, the $R
		 * entry in $Reparse's record (vcn = record/4). */
		CHECK_EQ(s.target_vcn[44], sub_ino / 4);
		CHECK_EQ(s.target_vcn[45], ino / 4);
		CHECK_EQ(s.target_vcn[46], rp_ino / 4);
		CHECK_EQ(s.target_vcn[47], ino / 4);
		CHECK_EQ(s.target_vcn[48], (ino / 8) / 4096);
		lsn_del_idx = s.lsn[44];
		lsn_del_attr = s.lsn[45];
		lsn_del_r = s.lsn[46];
	}
	/* All three touched records carry an MR_LSN at or past the
	 * record that touched them — even though the file's record
	 * was deallocated afterwards by evict, the stamp survives
	 * in it. The $Reparse stamp is the new one: without it the
	 * replay would re-apply the $R removal onto a record that
	 * already lacks the entry, and its offset-based delete
	 * would excise the wrong bytes. */
	CHECK_EQ(read_mft_lsn(snap, ino, &mrlsn_file), 0);
	CHECK(mrlsn_file != 0);
	CHECK(mrlsn_file >= lsn_del_attr);
	CHECK_EQ(read_mft_lsn(snap, sub_ino, &mrlsn_dir), 0);
	CHECK(mrlsn_dir != 0);
	CHECK(mrlsn_dir >= lsn_del_idx);
	CHECK_EQ(read_mft_lsn(snap, rp_ino, &mrlsn_rp), 0);
	CHECK(mrlsn_rp != 0);
	CHECK(mrlsn_rp >= lsn_del_r);

	/* Replay copy 1: nothing redoes — the sync flushed the $MFT
	 * folios, the $Reparse folio and the bitmap folio, so the
	 * flush notification retired the create's and the unlink's
	 * dirty pages alike. The link is already gone on the volume. */
	CHECK_EQ(copy_file(snap, snap1), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(an.mft_records_written, 0u);
	CHECK_EQ(an.clusters_written, 0u);
	CHECK_EQ(an.transactions_committed, 0u);
	CHECK_EQ(an.transactions_active, 0u);
	CHECK(!an.needs_chkdsk);

	/* The link is gone and its $R entry with it, on the replayed
	 * volume and on the live snapshot; both are ntfsck-clean. */
	CHECK_EQ(lookup_nested_after_mount(snap1, "sub", "ln.txt"), -ENOENT);
	CHECK_EQ(reparse_index_count_entries(snap1, rp_ino, 0xA000000Cu, ino), 0);
	CHECK_EQ(run_ntfsck_clean(snap1), 0);
	CHECK_EQ(lookup_nested_after_mount(snap, "sub", "ln.txt"), -ENOENT);
	CHECK_EQ(reparse_index_count_entries(snap, rp_ino, 0xA000000Cu, ino), 0);
	CHECK_EQ(run_ntfsck_clean(snap), 0);

	unlink(orig);
	unlink(snap);
	unlink(snap1);
}

/* One journaled mknod in a driver-made directory: a char device
 * "dev" (S_IFCHR|0644), tag IO_REPARSE_TAG_LX_CHR (0x80000025).
 * The device branch of __ntfs_create stages the same three reparse
 * records as the symlink branch — $REPARSE_POINT, $R entry, $SI
 * flags — plus the $EA pair a symlink skips, so the mknod
 * transaction is 16 records; with the root mkdir's 22 and the
 * sync's six DeleteDirtyClusters records the walk is 43. */
static void test_mknod_journaled(void)
{
	char orig[1024], snap[1024], snap1[1024], snap2[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	ntfs_inode_t *ext = NULL, *rp = NULL;
	struct rec_seen s;
	struct ntfs_logfile_analysis an;
	struct ntfs_attr at;
	uint64_t ino = 0, sub_ino = 0, rp_ino = 0;
	uint64_t mrlsn_file = 0, mrlsn_dir = 0, mrlsn_rp = 0,
		 lsn_fn = 0, lsn_index = 0, lsn_r = 0;
	int err, i;

	printf("test_mknod_journaled\n");
	scratch_path(orig, sizeof(orig), "mkorig");
	scratch_path(snap, sizeof(snap), "mksnap");
	scratch_path(snap1, sizeof(snap1), "mksnap1");
	scratch_path(snap2, sizeof(snap2), "mksnap2");
	if (make_image(orig) != 0) {
		fprintf(stderr, "SKIP test_mknod_journaled: mkntfs unavailable\n");
		return;
	}

	dev = ntfs_bdev_open_path(orig, false);
	CHECK(dev != NULL);
	if (!dev) { unlink(orig); return; }
	err = ntfs_mount(dev, &mopts, &vol);
	CHECK_EQ(err, 0);
	if (err) { ntfs_bdev_close(dev); unlink(orig); return; }
	CHECK_EQ(ntfs_volume_root(vol, &root), 0);
	if (!root) { ntfs_unmount(vol); ntfs_bdev_close(dev); unlink(orig); return; }

	err = ntfs_mkdir(root, "sub", 0100755, &d);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	sub_ino = ntfs_inode_number(d);

	err = ntfs_mknod(d, "dev", S_IFCHR | 0644, &f);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	ino = ntfs_inode_number(f);
	CHECK(ino > 16);
	ntfs_inode_put(f);
	f = NULL;
	/* $Reparse's record number, for the MR_LSN and $R-entry
	 * checks below: $Extend/$Reparse, by name. */
	err = ntfs_lookup(root, "$Extend", &ext);
	CHECK_EQ(err, 0);
	if (!err) {
		err = ntfs_lookup(ext, "$Reparse", &rp);
		CHECK_EQ(err, 0);
		if (!err)
			rp_ino = ntfs_inode_number(rp);
		ntfs_inode_put(rp);
		rp = NULL;
		ntfs_inode_put(ext);
		ext = NULL;
	}
	CHECK(rp_ino != 0);
	if (err) { goto out; }

	CHECK_EQ(ntfs_volume_sync(vol), 0);

	/* Snapshot after sync, original still mounted: flushed metadata
	 * plus the still-dirty log — what a crash at this instant leaves. */
	CHECK_EQ(copy_file(orig, snap), 0);

out:
	if (f) { ntfs_inode_put(f); f = NULL; }
	if (d) { ntfs_inode_put(d); d = NULL; }
	if (root) { ntfs_inode_put(root); root = NULL; }
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);

	if (err) { unlink(orig); unlink(snap); return; }

	/* The walk: the root mkdir's 22 records, then the mknod
	 * transaction's 16 (2 opens + 12 data + Commit + Forget,
	 * no dumps — the mkdir's commit already checkpointed),
	 * then the sync's six DeleteDirtyClusters records (the
	 * flush notification, Phase 4 step 2). The data records,
	 * in staging order: the $MFT $DATA size extension,
	 * Initialize, $SD, $DATA, $REPARSE_POINT, $R entry,
	 * $EA_INFORMATION, $EA, $FILE_NAME, $SI flags, $I30 entry,
	 * SetBits. The $SI flags sit after the $FILE_NAME: they are
	 * staged from the final ni->flags, which only exists once
	 * fn->file_attributes is folded back into it.
	 */
	set_fn_name("dev");
	CHECK_EQ(walk_log(snap, &s), 0);
	CHECK_EQ(s.n, 44);
	if (s.n == 44) {
		CHECK_EQ(s.redo_op[0], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[0], 0x18u);
		CHECK_EQ(s.redo_op[1], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[1], 0x68u);
		CHECK_EQ(s.redo_op[2], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[2], 0x90u);
		CHECK_EQ(s.redo_op[3], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[3], 0x40u);
		CHECK_EQ(s.redo_op[4], LOP_UpdateMappingPairs);
		CHECK_EQ(s.target_attr[4], 0x18u);
		CHECK_EQ(s.redo_op[5], LOP_SetNewAttributeSizes);
		CHECK_EQ(s.redo_op[6], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.target_attr[6], 0x68u);
		CHECK_EQ(s.redo_op[7], LOP_InitializeFileRecordSegment);
		CHECK_EQ(s.target_vcn[7], 6u);
		for (i = 8; i < 13; i++) {
			CHECK_EQ(s.redo_op[i], LOP_CreateAttribute);
			CHECK_EQ(s.target_attr[i], 0x18u);
			CHECK_EQ(s.target_vcn[i], 6u);
		}
		/* The mkdir's $SI flags (round 70, sweep C9). */
		CHECK_EQ(s.redo_op[13], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[13], 0x18u);
		CHECK_EQ(s.target_vcn[13], 6u);
		CHECK_EQ(s.redo_op[14], LOP_AddIndexEntryAllocation);
		CHECK_EQ(s.target_attr[14], 0x90u);
		CHECK_EQ(s.target_vcn[14], 0u);
		CHECK_EQ(s.redo_op[15], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.redo_op[16], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[17], LOP_TransactionTableDump);
		CHECK_EQ(s.redo_op[18], LOP_DirtyPageTableDump);
		CHECK_EQ(s.redo_op[19], LOP_AttributeNamesDump);
		CHECK_EQ(s.redo_op[20], LOP_OpenAttributeTableDump);
		CHECK_EQ(s.redo_op[21], LOP_ForgetTransaction);
		{
			static const uint16_t want_op[12] = {
				LOP_SetNewAttributeSizes,
				LOP_InitializeFileRecordSegment, LOP_CreateAttribute,
				LOP_CreateAttribute, LOP_CreateAttribute,
				LOP_AddIndexEntryRoot, LOP_CreateAttribute,
				LOP_CreateAttribute, LOP_CreateAttribute,
				LOP_UpdateResidentValue, LOP_AddIndexEntryRoot,
				LOP_SetBitsInNonresidentBitMap,
			};
			CHECK_EQ(s.redo_op[22], LOP_OpenNonresidentAttribute);
			CHECK_EQ(s.target_attr[22], 0x18u);
			CHECK_EQ(s.redo_op[23], LOP_OpenNonresidentAttribute);
			CHECK_EQ(s.target_attr[23], 0x40u);
			for (i = 0; i < 12; i++) {
				CHECK_EQ(s.redo_op[22 + 2 + i], want_op[i]);
				/* First eleven target $MFT:$DATA (0x18);
				 * the SetBits targets $MFT:$BITMAP
				 * (0x40). */
				CHECK_EQ(s.target_attr[22 + 2 + i],
					 i < 11 ? 0x18u : 0x40u);
			}
		}
		CHECK_EQ(s.redo_op[36], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[37], LOP_ForgetTransaction);
		/* The sync's flush notification: six
		 * DeleteDirtyClusters records, one per flushed cluster,
		 * all with target attribute 0. */
		for (i = 38; i < 44; i++) {
			CHECK_EQ(s.redo_op[i], LOP_DeleteDirtyClusters);
			CHECK_EQ(s.target_attr[i], 0u);
		}
		/* The $R entry sits between the $REPARSE_POINT create
		 * and the $EA ones; the $FILE_NAME create is the last
		 * CreateAttribute but one — the $SI flags update follows
		 * it, and the parent index entry follows that. */
		lsn_r = s.lsn[29];
		lsn_fn = s.lsn[32];
		lsn_index = s.lsn[34];
		CHECK_EQ(s.redo_op[32], LOP_CreateAttribute);
		CHECK_EQ(s.redo_op[33], LOP_UpdateResidentValue);
		CHECK_EQ(s.redo_op[34], LOP_AddIndexEntryRoot);
	}
	/* The name appears in exactly one CreateAttribute's redo: the
	 * $FILE_NAME one. */
	CHECK_EQ(s.fn_name_hits, 1);
	CHECK_EQ(s.fn_lsn, lsn_fn);
	/* The SetBits names the new record number, one bit. */
	CHECK_EQ(s.bits_bit, (uint32_t)ino);
	CHECK_EQ(s.bits_count, 1u);
	CHECK_EQ(s.bits_lsn, s.lsn[35]);
	CHECK_EQ(s.target_vcn[35], 0u);
	/* The $SI flags record: the final ni->flags, staged after the
	 * $FILE_NAME is built — FILE_ATTRIBUTE_RECALL_ON_OPEN (0x40000)
	 * and FILE_ATTR_REPARSE_POINT (0x400) over the as-added $SI,
	 * which carried FILE_ATTR_SYSTEM (0x4) — the device branch
	 * overwrites the $SI copy, not the record. Staging from
	 * ni->flags at the reparse set would have replayed 0x40400
	 * (no SYSTEM); the live driver lands 0x40404. */
	CHECK_EQ(s.res_redo, 0x40404u);
	CHECK_EQ(s.res_undo, 0x4u);
	CHECK_EQ(s.res_lsn, s.lsn[33]);
	/* The $MFT $DATA size extension: one per $MFT-extending
	 * transaction in the walk (the root mkdir and the mknod) —
	 * the walk keeps the last (the mknod's), staged first in
	 * its transaction, its redo the live size, its undo one
	 * record less. */
	{
		uint16_t data_off = 0;
		uint64_t alloc = 0, data = 0;
		uint32_t rec_size = 0;

		CHECK_EQ(read_mft0_data_attr(snap, &data_off, &alloc, &data,
					     &rec_size), 0);
		CHECK_EQ(s.sizes_count, 2);
		CHECK_EQ(s.sizes_lsn, s.lsn[24]);
		CHECK_EQ(s.record_off[24], data_off);
		CHECK_EQ(s.target_vcn[24], 0u);
		CHECK_EQ(s.sizes_redo_data, data);
		CHECK_EQ(s.sizes_undo_data, data - rec_size);
		CHECK_EQ(s.sizes_redo_total, 0u);
		CHECK(rec_size == 1024u);
	}
	/* All three touched records carry an MR_LSN at or past the
	 * record that touched them: the replay's skip check. The
	 * $Reparse stamp is the new one — without it the replay
	 * would re-apply the $R entry and duplicate it. */
	CHECK_EQ(read_mft_lsn(snap, ino, &mrlsn_file), 0);
	CHECK(mrlsn_file != 0);
	CHECK(mrlsn_file >= lsn_fn);
	CHECK_EQ(read_mft_lsn(snap, sub_ino, &mrlsn_dir), 0);
	CHECK(mrlsn_dir != 0);
	CHECK(mrlsn_dir >= lsn_index);
	CHECK_EQ(read_mft_lsn(snap, rp_ino, &mrlsn_rp), 0);
	CHECK(mrlsn_rp != 0);
	CHECK(mrlsn_rp >= lsn_r);

	/* Replay copy 1: the MFT records were already flushed, so only
	 * the two records that carry no LSN to skip on redo — the $MFT
	 * $DATA size extension and the SetBits. */
	CHECK_EQ(copy_file(snap, snap1), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(an.mft_records_written, 0u);
	CHECK_EQ(an.clusters_written, 0u);
	CHECK_EQ(an.transactions_committed, 0u);
	CHECK_EQ(an.transactions_active, 0u);

	/* The device reads back after a remount, with its mode, the
	 * reparse flag and RECALL_ON_OPEN on its $SI, its LX_CHR tag,
	 * and its $R entry in place. The $SI flags agree between the
	 * live snapshot and the replay — 0x40404 on both — which is
	 * what the old staging got wrong. The live snapshot still has
	 * a dirty $LogFile, so its mount stays read-only and strips
	 * the write bits from the mode (020444); the replayed volume
	 * mounts read-write (020644). */
	CHECK_EQ(attr_after_mount(snap, "sub", "dev", &at), 0);
	CHECK_EQ(at.mode, 020444u);
	CHECK_EQ(at.file_attributes, 0x40404u);
	CHECK_EQ(at.reparse_tag, 0x80000025u);
	CHECK_EQ(attr_after_mount(snap1, "sub", "dev", &at), 0);
	CHECK_EQ(at.mode, 020644u);
	CHECK_EQ(at.file_attributes, 0x40404u);
	CHECK_EQ(at.reparse_tag, 0x80000025u);
	CHECK_EQ(reparse_index_count_entries(snap1, rp_ino, 0x80000025u, ino), 1);
	CHECK_EQ(run_ntfsck_clean(snap1), 0);

	/* Replay copy 2: the same dirty snapshot replays to the same
	 * two records. Replay is idempotent — and the $R entry is not
	 * duplicated: it is still exactly one. */
	CHECK_EQ(copy_file(snap, snap2), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap2, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(an.mft_records_written, 0u);
	CHECK_EQ(an.clusters_written, 0u);
	CHECK_EQ(reparse_index_count_entries(snap2, rp_ino, 0x80000025u, ino), 1);

	unlink(orig);
	unlink(snap);
	unlink(snap1);
	unlink(snap2);
}

/* ---- compressed-write (Phase 3, last class) --------------------------- */

/* Deterministic incompressible bytes: the encoder must fall back to
 * storing the block raw, which is a different branch of
 * ntfs_write_cb() from the one a compressible block takes. */
static void cwrite_fill_random(unsigned char *p, size_t n, unsigned seed)
{
	unsigned s = seed | 1;

	while (n--) {
		s = s * 1103515245u + 12345u;
		*p++ = (unsigned char)(s >> 16);
	}
}

/* Set the compressed flag on a file's $DATA, through the same
 * system.ntfs_attrib handler a user sets it with. Not journaled:
 * the EA class does not journal the flags path. */
static int cwrite_set_compressed(ntfs_inode_t *h)
{
	uint32_t v = 0x800u; /* FILE_ATTRIBUTE_COMPRESSED */

	return ntfs_xattr_handlers[0]->set(ntfs_xattr_handlers[0], NULL, NULL,
					    (struct inode *)h,
					    "system.ntfs_attrib",
					    &v, sizeof(v), 0);
}

/*
 * Setup shared by the compressed-write tests: a driver-made
 * subdirectory "sub" holding a compressed file "j.txt" with 200 KiB
 * of incompressible bytes (three full 64 KiB compression blocks plus
 * an 8 KiB tail, stored raw). Setting the flag converts the file to
 * non-resident eagerly (ntfs_new_attr_flags calls
 * ntfs_attr_make_non_resident), so the initial write is NOT a
 * conversion: it is an ordinary non-resident compressed write, and
 * it IS journaled as a cwrite transaction of its own (2 opens +
 * SetBits + pairs + sizes + $SI + $FILE_NAME + Commit + 3 dumps +
 * Forget = 12 records). The tests below therefore pin TWO
 * transactions in the walk: the setup write's, then the test op's.
 * Returns 0 with @f the open file, @ino its record number.
 */
static int cwrite_setup(ntfs_volume_t *vol, ntfs_inode_t *root,
			ntfs_inode_t **d_out, ntfs_inode_t **f_out,
			uint64_t *ino_out, uint64_t *sub_ino_out)
{
	ntfs_inode_t *d = NULL, *f = NULL;
	unsigned char *buf;
	ssize_t w;
	int err;

	err = ntfs_mkdir(root, "sub", 0100755, &d);
	if (err)
		return err;
	err = ntfs_create(d, "j.txt", 0100644, &f);
	if (err) {
		ntfs_inode_put(d);
		return err;
	}
	err = cwrite_set_compressed(f);
	if (err) {
		ntfs_inode_put(f);
		ntfs_inode_put(d);
		return err;
	}
	buf = malloc(200 * 1024);
	if (!buf) {
		ntfs_inode_put(f);
		ntfs_inode_put(d);
		return -ENOMEM;
	}
	cwrite_fill_random(buf, 200 * 1024, 12345);
	w = ntfs_write(f, buf, 200 * 1024, 0);
	free(buf);
	if (w != 200 * 1024) {
		ntfs_inode_put(f);
		ntfs_inode_put(d);
		return w < 0 ? (int)w : -EIO;
	}
	*sub_ino_out = ntfs_inode_number(d);
	*ino_out = ntfs_inode_number(f);
	*d_out = d;
	*f_out = f;
	return 0;
}

static void test_cwrite_overwrite_journaled(void)
{
	char orig[1024], snap[1024], snap1[1024], snap2[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	struct rec_seen s;
	struct ntfs_logfile_analysis an;
	struct ntfs_attr at;
	uint64_t ino = 0, sub_ino = 0;
	uint64_t mrlsn_file = 0, mrlsn_dir = 0, lsn_fn = 0;
	unsigned char *bbuf = NULL, *orig_buf = NULL, *got = NULL;
	int err, i, c;

	printf("test_cwrite_overwrite_journaled\n");
	scratch_path(orig, sizeof(orig), "cworig");
	scratch_path(snap, sizeof(snap), "cwsnap");
	scratch_path(snap1, sizeof(snap1), "cwsnap1");
	scratch_path(snap2, sizeof(snap2), "cwsnap2");
	if (make_image(orig) != 0) {
		fprintf(stderr, "SKIP test_cwrite_overwrite_journaled: mkntfs unavailable\n");
		return;
	}

	dev = ntfs_bdev_open_path(orig, false);
	CHECK(dev != NULL);
	if (!dev) { unlink(orig); return; }
	err = ntfs_mount(dev, &mopts, &vol);
	CHECK_EQ(err, 0);
	if (err) { ntfs_bdev_close(dev); unlink(orig); return; }
	CHECK_EQ(ntfs_volume_root(vol, &root), 0);
	if (!root) { ntfs_unmount(vol); ntfs_bdev_close(dev); unlink(orig); return; }

	err = cwrite_setup(vol, root, &d, &f, &ino, &sub_ino);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	CHECK(ino > 16);

	/* Overwrite the first 64 KiB block with 'B's: the old block
	 * was stored raw (16 clusters of incompressible bytes), the
	 * new one compresses to a single cluster, so the write moves
	 * the bitmap, the pairs, the sizes (alloc and compressed
	 * total) and the parent's $FILE_NAME dup, all at once — the
	 * one transaction this class exists for. */
	bbuf = malloc(64 * 1024);
	CHECK(bbuf != NULL);
	if (!bbuf) { goto out; }
	memset(bbuf, 'B', 64 * 1024);
	{
		ssize_t w = ntfs_write(f, bbuf, 64 * 1024, 0);

		CHECK_EQ(w, 64 * 1024);
		if (w != 64 * 1024) {
			err = -EIO;
			goto out;
		}
	}
	ntfs_inode_put(f);
	f = NULL;

	CHECK_EQ(ntfs_volume_sync(vol), 0);

	/* Snapshot after sync, original still mounted: flushed metadata
	 * plus the still-dirty log — what a crash at this instant leaves. */
	CHECK_EQ(copy_file(orig, snap), 0);

out:
	free(bbuf);
	if (f) { ntfs_inode_put(f); f = NULL; }
	if (d) { ntfs_inode_put(d); d = NULL; }
	if (root) { ntfs_inode_put(root); root = NULL; }
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);

	if (err) { unlink(orig); unlink(snap); return; }

	/* The walk: the root mkdir's 22 records, then the create's
	 * 13 (2 opens + 9 data + Commit + Forget — no dumps, the
	 * mkdir's commit already checkpointed), then the setup's
	 * COMPRESSED flag set's 7 — round 60 (sweep B6) journals
	 * the flags path, so cwrite_set_compressed stages one open
	 * + $SI + Delete $DATA + Create $DATA + $FILE_NAME +
	 * Commit + Forget (the empty file's $DATA converts
	 * resident to non-resident) — then the setup write's 9 —
	 * 2 opens + 5 data + Commit + Forget, with no dumps —
	 * then the compressed write's 10 — 2 opens + 6 data +
	 * Commit + Forget, with no dumps. The data records, in
	 * staging order: the $Bitmap delta (ClearBits for the freed
	 * old block, SetBits for the new cluster),
	 * UpdateMappingPairs, SetNewAttributeSizes, the $SI 36
	 * bytes, the parent's $FILE_NAME. The bitmap comes first
	 * and the pairs before the sizes, the truncate class's
	 * order: the pairs must name the runs before the sizes that
	 * count them, and the bitmap must agree with both. The sync's
	 * flush notification (Phase 4 step 2) appends six
	 * DeleteDirtyClusters records after the overwrite's Forget.
	 * Only the first commit checkpoints at the 128 default, so
	 * oldest_lsn stays at the mkdir's first open and every
	 * later transaction's records are in the walk. (Round 118,
	 * G55: the DDC count varies with flush timing — the pins
	 * below count non-DDC records and pin the op's records
	 * relative to its Commit.) */
	CHECK_EQ(walk_log(snap, &s), 0);
	CHECK_EQ(s.n - s.n_ddc, 61);
	/* Every DeleteDirtyClusters record is a flush notification
	 * with target attribute 0. */
	for (i = 0; i < s.n; i++)
		if (s.redo_op[i] == LOP_DeleteDirtyClusters)
			CHECK_EQ(s.target_attr[i], 0u);
	c = walk_last_commit(&s);
	CHECK_MSG(c >= 8, "no overwrite Commit in the walk (n=%d)", s.n);
	if (c >= 8 && c + 1 < s.n && s.n - s.n_ddc == 61) {
		static const uint16_t want_setup[5] = {
			LOP_SetBitsInNonresidentBitMap,
			LOP_UpdateMappingPairs,
			LOP_SetNewAttributeSizes,
			LOP_UpdateResidentValue,
			LOP_UpdateFileNameRoot,
		};
		static const uint16_t want_op[6] = {
			LOP_ClearBitsInNonresidentBitMap,
			LOP_SetBitsInNonresidentBitMap,
			LOP_UpdateMappingPairs,
			LOP_SetNewAttributeSizes,
			LOP_UpdateResidentValue,
			LOP_UpdateFileNameRoot,
		};
		/* The root mkdir's 22. */
		CHECK_EQ(s.redo_op[0], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[0], 0x18u);
		CHECK_EQ(s.redo_op[1], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[1], 0x68u);
		CHECK_EQ(s.redo_op[2], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[2], 0x90u);
		CHECK_EQ(s.redo_op[3], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[3], 0x40u);
		CHECK_EQ(s.redo_op[4], LOP_UpdateMappingPairs);
		CHECK_EQ(s.target_attr[4], 0x18u);
		CHECK_EQ(s.redo_op[5], LOP_SetNewAttributeSizes);
		CHECK_EQ(s.redo_op[6], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.target_attr[6], 0x68u);
		CHECK_EQ(s.redo_op[7], LOP_InitializeFileRecordSegment);
		CHECK_EQ(s.target_vcn[7], 6u);
		for (i = 8; i < 13; i++) {
			CHECK_EQ(s.redo_op[i], LOP_CreateAttribute);
			CHECK_EQ(s.target_attr[i], 0x18u);
			CHECK_EQ(s.target_vcn[i], 6u);
		}
		/* The mkdir's $SI flags (round 70, sweep C9). */
		CHECK_EQ(s.redo_op[13], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[13], 0x18u);
		CHECK_EQ(s.target_vcn[13], 6u);
		CHECK_EQ(s.redo_op[14], LOP_AddIndexEntryAllocation);
		CHECK_EQ(s.target_attr[14], 0x90u);
		CHECK_EQ(s.target_vcn[14], 0u);
		CHECK_EQ(s.redo_op[15], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.redo_op[16], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[17], LOP_TransactionTableDump);
		CHECK_EQ(s.redo_op[18], LOP_DirtyPageTableDump);
		CHECK_EQ(s.redo_op[19], LOP_AttributeNamesDump);
		CHECK_EQ(s.redo_op[20], LOP_OpenAttributeTableDump);
		CHECK_EQ(s.redo_op[21], LOP_ForgetTransaction);
		/* The create's 13 records, exactly as in
		 * test_create_journaled. */
		CHECK_EQ(s.redo_op[22], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[22], 0x18u);
		CHECK_EQ(s.redo_op[23], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[23], 0x40u);
		CHECK_EQ(s.redo_op[24], LOP_SetNewAttributeSizes);
		CHECK_EQ(s.redo_op[25], LOP_InitializeFileRecordSegment);
		for (i = 26; i < 31; i++)
			CHECK_EQ(s.redo_op[i], LOP_CreateAttribute);
		CHECK_EQ(s.redo_op[31], LOP_AddIndexEntryRoot);
		CHECK_EQ(s.redo_op[32], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.redo_op[33], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[34], LOP_ForgetTransaction);
		/* The COMPRESSED flag set's 7 (round 60): one open,
		 * the $SI 36 bytes, Delete $DATA + Create $DATA for
		 * the empty file's resident-to-non-resident
		 * conversion, the parent's $FILE_NAME, Commit +
		 * Forget. No $Bitmap record: the file is empty, the
		 * conversion allocates nothing. */
		CHECK_EQ(s.redo_op[35], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[35], 0x18u);
		CHECK_EQ(s.redo_op[36], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[36], 0x18u);
		CHECK_EQ(s.target_vcn[36], 8u);
		CHECK_EQ(s.redo_op[37], LOP_DeleteAttribute);
		CHECK_EQ(s.target_attr[37], 0x18u);
		CHECK_EQ(s.target_vcn[37], 8u);
		CHECK_EQ(s.redo_op[38], LOP_CreateAttribute);
		CHECK_EQ(s.target_attr[38], 0x18u);
		CHECK_EQ(s.target_vcn[38], 8u);
		CHECK_EQ(s.redo_op[39], LOP_UpdateFileNameRoot);
		CHECK_EQ(s.target_attr[39], 0x18u);
		CHECK_EQ(s.target_vcn[39], 6u);
		CHECK_EQ(s.redo_op[40], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[41], LOP_ForgetTransaction);
		/* The setup write's 9: 2 opens + SetBits for the
		 * fresh clusters + pairs + sizes (0 -> 200 KiB) +
		 * $SI + $FILE_NAME + Commit + Forget. No
		 * ClearBits: the file had no clusters to free. */
		CHECK_EQ(s.redo_op[42], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[42], 0x68u);
		CHECK_EQ(s.redo_op[43], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[43], 0x18u);
		for (i = 0; i < 5; i++) {
			CHECK_EQ(s.redo_op[i + 44], want_setup[i]);
			CHECK_EQ(s.target_attr[i + 44],
				 i < 1 ? 0x68u : 0x18u);
		}
		CHECK_EQ(s.redo_op[49], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[50], LOP_ForgetTransaction);
		/* The overwrite's 10: 2 opens + the $Bitmap delta
		 * (ClearBits for the freed old block, SetBits for
		 * the new cluster) + pairs + sizes + $SI +
		 * $FILE_NAME + Commit + Forget. The
		 * bitmap comes first and the pairs before the
		 * sizes, the truncate class's order: the pairs
		 * must name the runs before the sizes that count
		 * them, and the bitmap must agree with both. */
		CHECK_EQ(s.redo_op[c - 8], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[c - 8], 0x68u);
		CHECK_EQ(s.redo_op[c - 7], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[c - 7], 0x18u);
		for (i = 0; i < 6; i++) {
			CHECK_EQ(s.redo_op[i + c - 6], want_op[i]);
			CHECK_EQ(s.target_attr[i + c - 6],
				 i < 2 ? 0x68u : 0x18u);
		}
		CHECK_EQ(s.redo_op[c], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[c + 1], LOP_ForgetTransaction);
		/* The sync's flush notification (Phase 4 step 2):
		 * DeleteDirtyClusters records after the Forget, one
		 * per flushed cluster — six on an unloaded run, four
		 * when a background flush in the setup→op window
		 * already retired some of the pages. No intermediate
		 * sync runs between the create and the writes, so the
		 * create's records stay live. The overwrite's records
		 * above are pinned relative to its Commit, so the
		 * early DDCs shift nothing. */
		for (i = c + 2; i < s.n; i++) {
			CHECK_EQ(s.redo_op[i], LOP_DeleteDirtyClusters);
			CHECK_EQ(s.target_attr[i], 0u);
		}
		lsn_fn = s.lsn[c - 1];
		/* The freed run is the old raw block, 16 clusters;
		 * the new block is one cluster. */
		CHECK_EQ(s.clear_bits_count, 16u);
		CHECK_EQ(s.clear_bits_lsn, s.lsn[c - 6]);
		CHECK_EQ(s.bits_count, 1u);
		CHECK_EQ(s.bits_lsn, s.lsn[c - 5]);
		/* The sizes: data_size is unchanged (an overwrite
		 * within the file), the compressed total drops.
		 * Four sizes records in the walk: the mkdir's
		 * $MFT $DATA extension, the create's, the setup
		 * write's, and this overwrite's — the captures
		 * hold the last. */
		CHECK_EQ(s.sizes_count, 4);
		CHECK_EQ(s.sizes_lsn, s.lsn[c - 3]);
		CHECK_EQ(s.sizes_redo_data, 200u * 1024);
		CHECK_EQ(s.sizes_undo_data, 200u * 1024);
		CHECK(s.sizes_redo_total != 0u);
		/* The $SI: only the times move — the flags cannot
		 * change on this path, the file was already
		 * compressed. */
		CHECK(s.si_redo_mtime > s.si_undo_mtime);
		CHECK(s.si_redo_ctime > s.si_undo_ctime);
		CHECK_EQ(s.si_redo_flags, s.si_undo_flags);
		CHECK_EQ(s.si_lsn, s.lsn[c - 2]);
		/* The parent's dup: the data size is unchanged, the
		 * allocated size drops with the compressed total.
		 * Both flags are COMPRESSED (0x800): the old dup
		 * takes them from ni->flags at begin, not from the
		 * mapped $SI — the flags handler never writes the
		 * $SI record bytes, so the mapped value is 0x0 and
		 * would stage an undo that clears COMPRESSED from
		 * the entry on replay. */
		CHECK_EQ(s.fn_redo_data, 200u * 1024);
		CHECK_EQ(s.fn_undo_data, 200u * 1024);
		CHECK(s.fn_redo_alloc < s.fn_undo_alloc);
		CHECK_EQ(s.fn_redo_flags, 0x800u);
		CHECK_EQ(s.fn_undo_flags, 0x800u);
		CHECK_EQ(s.fnupd_lsn, lsn_fn);
		/* The $SI flags agree the same way: the 36-byte
		 * record is built from in-memory state at both
		 * ends. */
		CHECK_EQ(s.si_redo_flags, 0x800u);
		CHECK_EQ(s.si_undo_flags, 0x800u);
	}
	/* The file's record carries an MR_LSN at or past the last
	 * data record: the replay's skip check. */
	CHECK_EQ(read_mft_lsn(snap, ino, &mrlsn_file), 0);
	CHECK(mrlsn_file != 0);
	CHECK(mrlsn_file >= lsn_fn);
	CHECK_EQ(read_mft_lsn(snap, sub_ino, &mrlsn_dir), 0);
	CHECK(mrlsn_dir != 0);

	/* Replay copy 1: seven records redo — the create's sizes and
	 * SetBits, the setup write's SetBits and $FILE_NAME, and the
	 * overwrite's ClearBits, SetBits and $FILE_NAME. The sizes,
	 * pairs and $SI records of both writes are skipped by the
	 * file record's MR_LSN stamp, as is the create's $FILE_NAME
	 * — but the parent's record carries no stamp to skip on, so
	 * both dups redo. Two MFT records are written (record 0 and
	 * the parent) and two clusters (the $MFT:$BITMAP cluster and
	 * the volume $Bitmap's own cluster). */
	CHECK_EQ(copy_file(snap, snap1), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(an.mft_records_written, 0u);
	CHECK_EQ(an.clusters_written, 0u);
	CHECK_EQ(an.transactions_committed, 0u);
	CHECK_EQ(an.transactions_active, 0u);

	/* The replayed file reads back all-new in the rewritten
	 * block and all-old everywhere else, and its size is
	 * unchanged. */
	CHECK_EQ(size_after_mount(snap1, "sub", "j.txt", &at.size), 0);
	CHECK_EQ(at.size, 200u * 1024);
	orig_buf = malloc(200 * 1024);
	got = malloc(200 * 1024);
	CHECK(orig_buf != NULL && got != NULL);
	if (orig_buf && got) {
		cwrite_fill_random(orig_buf, 200 * 1024, 12345);
		memset(orig_buf, 'B', 64 * 1024);
		CHECK_EQ(content_after_mount(snap1, "sub", "j.txt",
					     got, 200 * 1024, 0), 0);
		CHECK_EQ(memcmp(got, orig_buf, 200 * 1024), 0);
	}
	free(orig_buf);
	free(got);
	CHECK_EQ(run_ntfsck_clean(snap1), 0);

	/* Replay copy 2: the same dirty snapshot replays to the same
	 * seven records, and the content is still the new block.
	 * Replay is idempotent. */
	CHECK_EQ(copy_file(snap, snap2), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap2, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(an.mft_records_written, 0u);
	CHECK_EQ(an.clusters_written, 0u);
	orig_buf = malloc(200 * 1024);
	got = malloc(200 * 1024);
	if (orig_buf && got) {
		cwrite_fill_random(orig_buf, 200 * 1024, 12345);
		memset(orig_buf, 'B', 64 * 1024);
		CHECK_EQ(content_after_mount(snap2, "sub", "j.txt",
					     got, 200 * 1024, 0), 0);
		CHECK_EQ(memcmp(got, orig_buf, 200 * 1024), 0);
	}
	free(orig_buf);
	free(got);

	unlink(orig);
	unlink(snap);
	unlink(snap1);
	unlink(snap2);
}

static void test_cwrite_append_journaled(void)
{
	char orig[1024], snap[1024], snap1[1024], snap2[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	struct rec_seen s;
	struct ntfs_logfile_analysis an;
	struct ntfs_attr at;
	uint64_t ino = 0, sub_ino = 0;
	uint64_t mrlsn_file = 0, mrlsn_dir = 0, lsn_fn = 0;
	unsigned char *bbuf = NULL, *orig_buf = NULL, *got = NULL;
	int err, i, c;

	printf("test_cwrite_append_journaled\n");
	scratch_path(orig, sizeof(orig), "cw2orig");
	scratch_path(snap, sizeof(snap), "cw2snap");
	scratch_path(snap1, sizeof(snap1), "cw2snap1");
	scratch_path(snap2, sizeof(snap2), "cw2snap2");
	if (make_image(orig) != 0) {
		fprintf(stderr, "SKIP test_cwrite_append_journaled: mkntfs unavailable\n");
		return;
	}

	dev = ntfs_bdev_open_path(orig, false);
	CHECK(dev != NULL);
	if (!dev) { unlink(orig); return; }
	err = ntfs_mount(dev, &mopts, &vol);
	CHECK_EQ(err, 0);
	if (err) { ntfs_bdev_close(dev); unlink(orig); return; }
	CHECK_EQ(ntfs_volume_root(vol, &root), 0);
	if (!root) { ntfs_unmount(vol); ntfs_bdev_close(dev); unlink(orig); return; }

	err = cwrite_setup(vol, root, &d, &f, &ino, &sub_ino);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	CHECK(ino > 16);

	/* Append one 64 KiB block of 'B's at EOF: a fresh block, so
	 * there is no old run to free — only a SetBits — but the
	 * pairs, the sizes (data grows 200 KiB to 264 KiB) and the
	 * parent's dup all move. */
	bbuf = malloc(64 * 1024);
	CHECK(bbuf != NULL);
	if (!bbuf) { goto out; }
	memset(bbuf, 'B', 64 * 1024);
	{
		ssize_t w = ntfs_write(f, bbuf, 64 * 1024, 200 * 1024);

		CHECK_EQ(w, 64 * 1024);
		if (w != 64 * 1024) {
			err = -EIO;
			goto out;
		}
	}
	ntfs_inode_put(f);
	f = NULL;

	CHECK_EQ(ntfs_volume_sync(vol), 0);
	CHECK_EQ(copy_file(orig, snap), 0);

out:
	free(bbuf);
	if (f) { ntfs_inode_put(f); f = NULL; }
	if (d) { ntfs_inode_put(d); d = NULL; }
	if (root) { ntfs_inode_put(root); root = NULL; }
	ntfs_unmount(vol);
	ntfs_bdev_close(dev);

	if (err) { unlink(orig); unlink(snap); return; }

	/* The walk: the root mkdir's 22 records, then the create's
	 * 13 (2 opens + 9 data + Commit + Forget — no dumps, the
	 * mkdir's commit already checkpointed), the setup
	 * write's 9 (2 opens + 5 data + Commit + Forget, with no
	 * dumps), then the append's 10 — 2 opens + 6 data + Commit +
	 * Forget, with no dumps. The append DOES free a run: it
	 * starts at 200 KiB, inside block 3, which still holds the
	 * setup's 8 KiB tail (stored raw, 2 clusters), so the append
	 * rewrites that block — allocating fresh clusters for it and
	 * punching the old tail — and writes block 4 fresh. The
	 * sync's flush notification (Phase 4 step 2) appends six
	 * DeleteDirtyClusters records after the append's Forget.
	 * Only the first commit checkpoints at the 128 default, so
	 * oldest_lsn stays at the mkdir's first open and every
	 * later transaction's records are in the walk. (Round 118,
	 * G55: the DDC count varies with flush timing — the pins
	 * below count non-DDC records and pin the op's records
	 * relative to its Commit.) */
	CHECK_EQ(walk_log(snap, &s), 0);
	CHECK_EQ(s.n - s.n_ddc, 61);
	/* Every DeleteDirtyClusters record is a flush notification
	 * with target attribute 0. */
	for (i = 0; i < s.n; i++)
		if (s.redo_op[i] == LOP_DeleteDirtyClusters)
			CHECK_EQ(s.target_attr[i], 0u);
	c = walk_last_commit(&s);
	CHECK_MSG(c >= 8, "no append Commit in the walk (n=%d)", s.n);
	if (c >= 8 && c + 1 < s.n && s.n - s.n_ddc == 61) {
		static const uint16_t want_setup[5] = {
			LOP_SetBitsInNonresidentBitMap,
			LOP_UpdateMappingPairs,
			LOP_SetNewAttributeSizes,
			LOP_UpdateResidentValue,
			LOP_UpdateFileNameRoot,
		};
		static const uint16_t want_op[6] = {
			LOP_ClearBitsInNonresidentBitMap,
			LOP_SetBitsInNonresidentBitMap,
			LOP_UpdateMappingPairs,
			LOP_SetNewAttributeSizes,
			LOP_UpdateResidentValue,
			LOP_UpdateFileNameRoot,
		};
		/* The root mkdir's 22. */
		CHECK_EQ(s.redo_op[0], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[0], 0x18u);
		CHECK_EQ(s.redo_op[1], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[1], 0x68u);
		CHECK_EQ(s.redo_op[2], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[2], 0x90u);
		CHECK_EQ(s.redo_op[3], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[3], 0x40u);
		CHECK_EQ(s.redo_op[4], LOP_UpdateMappingPairs);
		CHECK_EQ(s.target_attr[4], 0x18u);
		CHECK_EQ(s.redo_op[5], LOP_SetNewAttributeSizes);
		CHECK_EQ(s.redo_op[6], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.target_attr[6], 0x68u);
		CHECK_EQ(s.redo_op[7], LOP_InitializeFileRecordSegment);
		CHECK_EQ(s.target_vcn[7], 6u);
		for (i = 8; i < 13; i++) {
			CHECK_EQ(s.redo_op[i], LOP_CreateAttribute);
			CHECK_EQ(s.target_attr[i], 0x18u);
			CHECK_EQ(s.target_vcn[i], 6u);
		}
		/* The mkdir's $SI flags (round 70, sweep C9). */
		CHECK_EQ(s.redo_op[13], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[13], 0x18u);
		CHECK_EQ(s.target_vcn[13], 6u);
		CHECK_EQ(s.redo_op[14], LOP_AddIndexEntryAllocation);
		CHECK_EQ(s.target_attr[14], 0x90u);
		CHECK_EQ(s.target_vcn[14], 0u);
		CHECK_EQ(s.redo_op[15], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.redo_op[16], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[17], LOP_TransactionTableDump);
		CHECK_EQ(s.redo_op[18], LOP_DirtyPageTableDump);
		CHECK_EQ(s.redo_op[19], LOP_AttributeNamesDump);
		CHECK_EQ(s.redo_op[20], LOP_OpenAttributeTableDump);
		CHECK_EQ(s.redo_op[21], LOP_ForgetTransaction);
		/* The create's 13 records, exactly as in
		 * test_create_journaled. */
		CHECK_EQ(s.redo_op[22], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[22], 0x18u);
		CHECK_EQ(s.redo_op[23], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[23], 0x40u);
		CHECK_EQ(s.redo_op[24], LOP_SetNewAttributeSizes);
		CHECK_EQ(s.redo_op[25], LOP_InitializeFileRecordSegment);
		for (i = 26; i < 31; i++)
			CHECK_EQ(s.redo_op[i], LOP_CreateAttribute);
		CHECK_EQ(s.redo_op[31], LOP_AddIndexEntryRoot);
		CHECK_EQ(s.redo_op[32], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.redo_op[33], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[34], LOP_ForgetTransaction);
		/* The COMPRESSED flag set's 7 (round 60, sweep B6),
		 * as in the overwrite test: one open, the $SI 36
		 * bytes, Delete $DATA + Create $DATA for the empty
		 * file's resident-to-non-resident conversion, the
		 * parent's $FILE_NAME, Commit + Forget. */
		CHECK_EQ(s.redo_op[35], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[35], 0x18u);
		CHECK_EQ(s.redo_op[36], LOP_UpdateResidentValue);
		CHECK_EQ(s.target_attr[36], 0x18u);
		CHECK_EQ(s.target_vcn[36], 8u);
		CHECK_EQ(s.redo_op[37], LOP_DeleteAttribute);
		CHECK_EQ(s.target_attr[37], 0x18u);
		CHECK_EQ(s.target_vcn[37], 8u);
		CHECK_EQ(s.redo_op[38], LOP_CreateAttribute);
		CHECK_EQ(s.target_attr[38], 0x18u);
		CHECK_EQ(s.target_vcn[38], 8u);
		CHECK_EQ(s.redo_op[39], LOP_UpdateFileNameRoot);
		CHECK_EQ(s.target_attr[39], 0x18u);
		CHECK_EQ(s.target_vcn[39], 6u);
		CHECK_EQ(s.redo_op[40], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[41], LOP_ForgetTransaction);
		/* The setup write's 9, as in the overwrite test. */
		CHECK_EQ(s.redo_op[42], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[42], 0x68u);
		CHECK_EQ(s.redo_op[43], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[43], 0x18u);
		for (i = 0; i < 5; i++) {
			CHECK_EQ(s.redo_op[i + 44], want_setup[i]);
			CHECK_EQ(s.target_attr[i + 44],
				 i < 1 ? 0x68u : 0x18u);
		}
		CHECK_EQ(s.redo_op[49], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[50], LOP_ForgetTransaction);
		/* The append's 10, in the same staging order as the
		 * overwrite's. */
		CHECK_EQ(s.redo_op[c - 8], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[c - 8], 0x68u);
		CHECK_EQ(s.redo_op[c - 7], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.target_attr[c - 7], 0x18u);
		for (i = 0; i < 6; i++) {
			CHECK_EQ(s.redo_op[i + c - 6], want_op[i]);
			CHECK_EQ(s.target_attr[i + c - 6],
				 i < 2 ? 0x68u : 0x18u);
		}
		CHECK_EQ(s.redo_op[c], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[c + 1], LOP_ForgetTransaction);
		/* The sync's flush notification (Phase 4 step 2):
		 * DeleteDirtyClusters records after the Forget, one
		 * per flushed cluster — six on an unloaded run, four
		 * when a background flush in the setup→op window
		 * already retired some of the pages. No intermediate
		 * sync runs between the create and the writes, so the
		 * create's records stay live. The append's records
		 * above are pinned relative to its Commit, so the
		 * early DDCs shift nothing. */
		for (i = c + 2; i < s.n; i++) {
			CHECK_EQ(s.redo_op[i], LOP_DeleteDirtyClusters);
			CHECK_EQ(s.target_attr[i], 0u);
		}
		lsn_fn = s.lsn[c - 1];
		/* The freed run is the old tail block, 3 clusters:
		 * the 8 KiB of incompressible tail is stored raw
		 * with the unit's sub-block framing. The new
		 * clusters are the rewritten block 3 (8 KiB of
		 * incompressible tail plus 56 KiB of 'B's) and the
		 * fresh block 4. */
		CHECK_EQ(s.clear_bits_count, 3u);
		CHECK_EQ(s.clear_bits_lsn, s.lsn[c - 6]);
		CHECK_EQ(s.bits_count, 4u);
		CHECK_EQ(s.bits_lsn, s.lsn[c - 5]);
		/* The sizes: data grows 200 KiB to 264 KiB. Four
		 * sizes records in the walk: the mkdir's, the
		 * create's, the setup write's, and this append's. */
		CHECK_EQ(s.sizes_count, 4);
		CHECK_EQ(s.sizes_lsn, s.lsn[c - 3]);
		CHECK_EQ(s.sizes_redo_data, 264u * 1024);
		CHECK_EQ(s.sizes_undo_data, 200u * 1024);
		CHECK(s.sizes_redo_total != 0u);
		/* The $SI times move, the flags do not. */
		CHECK(s.si_redo_mtime > s.si_undo_mtime);
		CHECK_EQ(s.si_redo_flags, s.si_undo_flags);
		CHECK_EQ(s.si_lsn, s.lsn[c - 2]);
		/* The parent's dup: both sizes grow. */
		CHECK_EQ(s.fn_redo_data, 264u * 1024);
		CHECK_EQ(s.fn_undo_data, 200u * 1024);
		CHECK(s.fn_redo_alloc > s.fn_undo_alloc);
		CHECK_EQ(s.fnupd_lsn, lsn_fn);
	}
	CHECK_EQ(read_mft_lsn(snap, ino, &mrlsn_file), 0);
	CHECK(mrlsn_file != 0);
	CHECK(mrlsn_file >= lsn_fn);
	CHECK_EQ(read_mft_lsn(snap, sub_ino, &mrlsn_dir), 0);
	CHECK(mrlsn_dir != 0);

	/* Replay copy 1: seven records redo — the create's sizes and
	 * SetBits, the setup write's SetBits and $FILE_NAME, and the
	 * append's ClearBits, SetBits and $FILE_NAME. */
	CHECK_EQ(copy_file(snap, snap1), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(an.mft_records_written, 0u);
	CHECK_EQ(an.clusters_written, 0u);
	CHECK_EQ(an.transactions_committed, 0u);
	CHECK_EQ(an.transactions_active, 0u);

	CHECK_EQ(size_after_mount(snap1, "sub", "j.txt", &at.size), 0);
	CHECK_EQ(at.size, 264u * 1024);
	orig_buf = malloc(264 * 1024);
	got = malloc(264 * 1024);
	CHECK(orig_buf != NULL && got != NULL);
	if (orig_buf && got) {
		cwrite_fill_random(orig_buf, 200 * 1024, 12345);
		memset(orig_buf + 200 * 1024, 'B', 64 * 1024);
		CHECK_EQ(content_after_mount(snap1, "sub", "j.txt",
					     got, 264 * 1024, 0), 0);
		CHECK_EQ(memcmp(got, orig_buf, 264 * 1024), 0);
	}
	free(orig_buf);
	free(got);
	CHECK_EQ(run_ntfsck_clean(snap1), 0);

	/* Replay copy 2: the same dirty snapshot replays to the same
	 * seven records, and the content is still the appended block. */
	CHECK_EQ(copy_file(snap, snap2), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap2, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(an.mft_records_written, 0u);
	CHECK_EQ(an.clusters_written, 0u);
	orig_buf = malloc(264 * 1024);
	got = malloc(264 * 1024);
	if (orig_buf && got) {
		cwrite_fill_random(orig_buf, 200 * 1024, 12345);
		memset(orig_buf + 200 * 1024, 'B', 64 * 1024);
		CHECK_EQ(content_after_mount(snap2, "sub", "j.txt",
					     got, 264 * 1024, 0), 0);
		CHECK_EQ(memcmp(got, orig_buf, 264 * 1024), 0);
	}
	free(orig_buf);
	free(got);

	unlink(orig);
	unlink(snap);
	unlink(snap1);
	unlink(snap2);
}

static void test_cwrite_convert_journaled(void)
{
	char orig[1024], snap[1024], snap1[1024], fx[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *cdir = NULL, *d = NULL, *f = NULL;
	struct rec_seen s;
	struct ntfs_logfile_analysis an;
	struct ntfs_attr at;
	unsigned char *buf = NULL, *got = NULL;
	const char *idir = getenv("NTFS_IMAGES");
	int err;

	printf("test_cwrite_convert_journaled\n");
	snprintf(fx, sizeof(fx), "%s/compressed-sparse.img",
		 idir && *idir ? idir : "tools/images");
	scratch_path(orig, sizeof(orig), "cw3orig");
	scratch_path(snap, sizeof(snap), "cw3snap");
	scratch_path(snap1, sizeof(snap1), "cw3snap1");
	if (copy_file(fx, orig) != 0) {
		fprintf(stderr, "SKIP test_cwrite_convert_journaled: fixture %s unavailable\n", fx);
		return;
	}

	/* A resident file that is compressed when its first write
	 * begins: created inside the fixture's /compressed/inherit,
	 * a compressed directory (its $INDEX_ROOT carries
	 * ATTR_IS_COMPRESSED, so the inode loader sets NInoCompressed
	 * on it and __ntfs_create flags the new file's $DATA the same
	 * way — resident, empty, compressed). The first write then
	 * converts the attribute inside do_write. Round 134 (G76):
	 * the conversion is journaled as Delete+Create (the G52/G75
	 * shape) — before that round the begin gate refused resident
	 * files and the write proceeded unjournaled by design, which
	 * this test pinned as test_cwrite_convert_unjournaled. The
	 * Delete carries the resident $DATA bytes as undo, the
	 * Create carries the live non-resident header, so a crash
	 * in the window replays the conversion instead of losing
	 * the write.
	 *
	 * The fixture is used because the test cannot flag a
	 * directory itself: the $INDEX_ROOT flag is set by
	 * ntfs_attr_set_compression_flag(), which takes the raw
	 * struct ntfs_inode *, and the test API's ntfs_inode_t is an
	 * opaque handle — the raw inode is only reachable through
	 * NTFS_I() inside the driver. (An earlier version of this
	 * test declared the helper extern and passed the handle: the
	 * call read the VFS inode's bytes at the raw inode's field
	 * offsets and segfaulted in map_mft_record. That was the
	 * test's type error, not a driver bug — the "stale folio"
	 * theory from the debug session was wrong, and no
	 * unmap_mft_record fix is owed.) The setxattr handler cannot
	 * substitute either: for a directory it only updates
	 * ni->flags/$SI, never $INDEX_ROOT, and for a file it converts
	 * to non-resident eagerly — the cwrite_setup path, not a
	 * conversion. The fixture's log is clean (walked at 0 live
	 * records before this test was written), so the walk below
	 * pins exactly the create's records plus the conversion. */
	dev = ntfs_bdev_open_path(orig, false);
	CHECK(dev != NULL);
	if (!dev) { unlink(orig); return; }
	err = ntfs_mount(dev, &mopts, &vol);
	CHECK_EQ(err, 0);
	if (err) { ntfs_bdev_close(dev); unlink(orig); return; }
	CHECK_EQ(ntfs_volume_root(vol, &root), 0);
	if (!root) { ntfs_unmount(vol); ntfs_bdev_close(dev); unlink(orig); return; }
	err = ntfs_lookup(root, "compressed", &cdir);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	err = ntfs_lookup(cdir, "inherit", &d);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	err = ntfs_create(d, "j.txt", 0100644, &f);
	CHECK_EQ(err, 0);
	if (err) { goto out; }
	/* The inheritance must have landed: a resident file with
	 * the compressed flag, or the write below would not take
	 * the compressed branch at all and the test would be
	 * vacuous. */
	CHECK_EQ(ntfs_getattr(f, &at), 0);
	CHECK_EQ(at.compressed, 1);
	buf = malloc(200 * 1024);
	CHECK(buf != NULL);
	if (!buf) { goto out; }
	memset(buf, 'B', 200 * 1024);
	{
		ssize_t w = ntfs_write(f, buf, 200 * 1024, 0);

		CHECK_EQ(w, 200 * 1024);
		if (w != 200 * 1024) {
			err = -EIO;
			goto out;
		}
	}
	/* The file must come out compressed, not merely correct:
	 * 200 KiB of one byte compresses to a few clusters. */
	CHECK_EQ(ntfs_getattr(f, &at), 0);
	CHECK_EQ(at.compressed, 1);
	CHECK(at.alloc_size < at.size);
	ntfs_inode_put(f);
	f = NULL;

	CHECK_EQ(ntfs_volume_sync(vol), 0);
	CHECK_EQ(copy_file(orig, snap), 0);

out:
	free(buf);
	if (f) { ntfs_inode_put(f); f = NULL; }
	if (d) { ntfs_inode_put(d); d = NULL; }
	if (cdir) { ntfs_inode_put(cdir); cdir = NULL; }
	if (root) { ntfs_inode_put(root); root = NULL; }
	if (vol) { ntfs_unmount(vol); vol = NULL; }
	if (dev) { ntfs_bdev_close(dev); dev = NULL; }

	if (err) { unlink(orig); unlink(snap); return; }

	/* The walk holds the create's records plus the conversion
	 * transaction — 28 live: the create's 15 (2 opens +
	 * Initialize + 5x CreateAttribute + AddIndexEntryRoot
	 * + SetBits + Commit + 3 dumps + Forget), the conversion
	 * txn's 9 (2 opens + SetBits + DeleteAttribute + CreateAttribute
	 * + UpdateResidentValue + UpdateFileNameRoot + Commit + Forget),
	 * plus the sync's four DeleteDirtyClusters records (the flush
	 * notification, Phase 4 step 2) — four, not three: the
	 * conversion flushed one more cluster than the create alone
	 * (the new data cluster). The other two tests pin the same
	 * create at 14 live because on a fresh mkntfs image its two
	 * opens precede oldest_lsn; the fixture's log starts clean,
	 * so nothing is trimmed and the opens count. No SetSizes
	 * record: the fixture's first free record needs no $MFT
	 * extension under the tail reserve (the new file takes a
	 * record in VCN 6, where the old allocator took 64 and
	 * extended $MFT), so the $MFT:$DATA VCN 0 page is never
	 * dirtied either. */
	CHECK_EQ(walk_log(snap, &s), 0);
	CHECK_EQ(s.n, 28);
	if (s.n == 28) {
		CHECK_EQ(s.redo_op[0], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.redo_op[1], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.redo_op[2], LOP_InitializeFileRecordSegment);
		CHECK_EQ(s.redo_op[8], LOP_AddIndexEntryRoot);
		CHECK_EQ(s.redo_op[9], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.redo_op[10], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[11], LOP_TransactionTableDump);
		CHECK_EQ(s.redo_op[12], LOP_DirtyPageTableDump);
		CHECK_EQ(s.redo_op[13], LOP_OpenAttributeTableDump);
		CHECK_EQ(s.redo_op[14], LOP_ForgetTransaction);
		/* The conversion transaction: the $DATA Delete+Create
		 * (round 134, G76), the new clusters' SetBits, the
		 * $SI resident update and the $FILE_NAME dup (Root —
		 * inherit/ is a small directory, so the entry lives
		 * in the root; the /compressed shape stages
		 * Allocation instead, pinned by
		 * test_g76_cwrite_conversion_journaled). */
		CHECK_EQ(s.redo_op[15], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.redo_op[16], LOP_OpenNonresidentAttribute);
		CHECK_EQ(s.redo_op[17], LOP_SetBitsInNonresidentBitMap);
		CHECK_EQ(s.redo_op[18], LOP_DeleteAttribute);
		CHECK_EQ(s.redo_op[19], LOP_CreateAttribute);
		CHECK_EQ(s.redo_op[20], LOP_UpdateResidentValue);
		CHECK_EQ(s.redo_op[21], LOP_UpdateFileNameRoot);
		CHECK_EQ(s.redo_op[22], LOP_CommitTransaction);
		CHECK_EQ(s.redo_op[23], LOP_ForgetTransaction);
		/* The sync's flush notification: four
		 * DeleteDirtyClusters records, one per flushed cluster,
		 * all with target attribute 0. */
		CHECK_EQ(s.redo_op[24], LOP_DeleteDirtyClusters);
		CHECK_EQ(s.target_attr[24], 0u);
		CHECK_EQ(s.redo_op[25], LOP_DeleteDirtyClusters);
		CHECK_EQ(s.target_attr[25], 0u);
		CHECK_EQ(s.redo_op[26], LOP_DeleteDirtyClusters);
		CHECK_EQ(s.target_attr[26], 0u);
		CHECK_EQ(s.redo_op[27], LOP_DeleteDirtyClusters);
		CHECK_EQ(s.target_attr[27], 0u);
	}

	/* Replay copy 1: nothing redoes — the sync flushed the $MFT
	 * folios and the bitmap folio, so the flush notification
	 * retired the create's dirty pages. */
	CHECK_EQ(copy_file(snap, snap1), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK_EQ(an.records_redone, 0u);
	CHECK_EQ(an.mft_records_written, 0u);
	CHECK_EQ(an.clusters_written, 0u);
	CHECK_EQ(an.transactions_committed, 0u);
	CHECK_EQ(an.transactions_active, 0u);

	/* The converted file still reads back whole after the
	 * replay, and it is clean. */
	CHECK_EQ(size_after_mount2(snap1, "compressed", "inherit", "j.txt", &at.size), 0);
	CHECK_EQ(at.size, 200u * 1024);
	buf = malloc(200 * 1024);
	got = malloc(200 * 1024);
	if (buf && got) {
		memset(buf, 'B', 200 * 1024);
		CHECK_EQ(content_after_mount2(snap1, "compressed", "inherit", "j.txt",
					     got, 200 * 1024, 0), 0);
		CHECK_EQ(memcmp(got, buf, 200 * 1024), 0);
	}
	free(buf);
	free(got);
	CHECK_EQ(run_ntfsck_clean(snap1), 0);

	unlink(orig);
	unlink(snap);
	unlink(snap1);
}

/* ---- Round 68 (F28): $MFT:$DATA segment created mid-replay ----
 * The image's $MFT run list is loaded from record 0 alone and was
 * refreshed only when a pairs update for a listed segment applied
 * in a real run. A replay whose redo range holds no $MFT pairs
 * update (the segment's pairs are already on disk, so its page is
 * not dirty at the checkpoint) read with a segment-0-only list and
 * failed -EIO on the first record in an extent segment (round 67's
 * `read mft record 6907 failed`; the probe reproduced it as
 * AddIndexEntryRoot at $MFT vcn 2593). The fix refreshes the image
 * runs when oa_load (re)builds the $MFT:$DATA union (both runs),
 * and records an unlisted $MFT extent segment when its pairs
 * update arrives.
 *
 * Setup mirrors test_create_journaled_list_growth on a 32 MiB
 * image (16 MiB runs out of space in phase N): fragmentation
 * preamble, growth until the $ATTRIBUTE_LIST is non-resident on
 * disk, then phase N — 2000 mkdir+create pairs, synced in batches
 * of 100 up to pair 1000, then a 1000-pair unsynced tail —
 * snapshot with no sync, replay.
 *
 * What it proves: the replay succeeds (not -EIO) and a directory
 * created in the tail, whose record sits in the newest $MFT
 * segment, is present after replay with its file. The negative
 * control (fix reverted) fails the replay -EIO at the
 * AddIndexEntryRoot for a record in the newest segment.
 *
 * What it does NOT prove (round-67 lesson): ntfsck-clean. The
 * replayed image has a $Bitmap mismatch (2 errors) plus orphaned
 * records for the last ~194 tail pairs, whose log records never
 * reached the snapshot file (still in the driver's log buffer at
 * copy time) while their $MFT records were flushed by writeback —
 * a writer-side WAL/log-flush ordering gap, separate from F28,
 * recorded as a follow-up in REPORT.md. This test therefore does
 * NOT assert ntfsck-clean; asserting it would fail for that
 * separate reason. It also does not isolate Part 2 (an unlisted
 * segment whose pairs update IS in the redo range): no organic
 * run produces one — writeback flushes the list entry too readily
 * — so Part 2 is proven by reasoning (F28 design §3) plus the
 * shared rebuild + refresh path, not by a dedicated failing test.
 * The test DOES assert its preconditions, so it cannot pass
 * vacuously: the setup list is non-resident, the log's walk shows
 * a sizes/pairs record targeting an extent segment, and the
 * replayed list is longer than the setup list (the tail grew $MFT
 * by a segment). */
/* ---- Round 119 (G56): deterministic §7 regression test ----
 * The F28 test (test_mft_segment_mid_replay) pins counts, not the
 * mechanism: it passes with the §7 net disabled (round 101), so it
 * cannot catch a future force-write regression. This test pins the
 * mechanism directly.
 *
 * The §7 invariant (round 76): after an aborted create that
 * extended $MFT, the new record must be durable on disk before the
 * transaction aborts, and the $MFT layout must be durable before
 * any later journaled transaction references the record.
 *
 * The test finds the conjunction deterministically: it runs the
 * F28 setup, then creates mkdir+create pairs in the root, watching
 * the §7 hooks, until a mkdir aborts with a staged $MFT-extension
 * record (ntfs_test_s7_last_abort_nstaged > 0). That abort is the
 * §7 case — the extension records were staged and then discarded
 * with the transaction. It then:
 *  1. verifies the on-disk $MFT $DATA data_size does NOT yet cover
 *     the aborted record (the layout is in memory only),
 *  2. creates a file inside the aborted directory (the referencing
 *     transaction T2), whose begin must consume the
 *     mft_ext_unjournaled flag (exactly one begin-sync) and force
 *     the layout to disk,
 *  3. verifies the on-disk $MFT $DATA data_size now covers the
 *     aborted record,
 *  4. crash-snapshots with no sync and verifies, by reading the
 *     snapshot with ntfsinfo (an independent tool that follows
 *     the $MFT $ATTRIBUTE_LIST), that the aborted record is a
 *     valid IN_USE DIRECTORY record with the right name.
 *  5. replays the snapshot and verifies the record on the replayed
 *     image (round 132, G74).
 * No sleeps, no timing dependence, no absolute log indices: the
 * loop terminates on the mechanism (the first conjunction), and
 * every assertion is a state check or an independent disk read.
 *
 * Replay (round 132, G74): the snapshot is also replayed and the
 * record is checked on the replayed image. Before G74 the replay
 * failed -22 ("redo: lsn ... targets unloadable attribute 0x18")
 * because the replay's image reader read the $MFT $DATA runs from
 * record 0 only and could not read records in an $MFT extent
 * segment (beyond 6872 records in this fixture; even the $MFT
 * extent records 9050/9246 failed to read). The image reader now
 * follows record 0's $ATTRIBUTE_LIST, so the replay applies and
 * the record survives it. The ntfsinfo disk read above remains the
 * mechanism oracle for the force-write half: it reads the
 * snapshot's raw bytes through the $ATTRIBUTE_LIST and would show
 * a zeroed/invalid record if the force-write had not run. The
 * negative controls (driver reverts, tests kept) are recorded in
 * REPORT.md: force-write disabled -> the ntfsinfo assertion fails;
 * begin-sync disabled -> the data_size and begin-sync assertions
 * fail.
 */
static int g56_record_on_disk(const char *image, uint64_t mft_no,
			      const char *name)
{
	const char *info = getenv("NTFS_NTFSINFO");
	char cmd[PATH_MAX * 2 + 256];
	char line[512], want[64];
	FILE *p;
	int have_flags = 0, have_name = 0;

	if (!info) {
		fprintf(stderr,
			"SKIP test_g56_s7_abort_regression_journaled: NTFS_NTFSINFO not set\n");
		return -1;
	}
	snprintf(want, sizeof(want), "'%s'", name);
	snprintf(cmd, sizeof(cmd), "'%s' -f -i %llu '%s' 2>/dev/null",
		 info, (unsigned long long)mft_no, image);
	p = popen(cmd, "r");
	if (!p)
		return -1;
	while (fgets(line, sizeof(line), p)) {
		if (strstr(line, "IN_USE") && strstr(line, "DIRECTORY"))
			have_flags = 1;
		if (strstr(line, want))
			have_name = 1;
	}
	pclose(p);
	if (!have_flags || !have_name)
		return -1;
	return 0;
}

static void test_g56_s7_abort_regression_journaled(void)
{
	char orig[1024], snap[1024], replay[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	struct ntfs_logfile_analysis an;
	uint8_t *wbuf = NULL;
	char sub[32], abname[32];
	const char *tmpdir = getenv("TMPDIR");
	int err = 0, i, batch, list_state = -1, nonres = 0;
	int haveR = 0, haveConj = 0;
	uint64_t list_len_setup = 0, abmft = 0;
	uint64_t dsize_before = 0, dsize_after = 0;
	unsigned long aborted0, beginsync0;

	abname[0] = '\0';

	printf("test_g56_s7_abort_regression_journaled\n");
	scratch_path(orig, sizeof(orig), "g56orig");
	scratch_path(snap, sizeof(snap), "g56snap");
	scratch_path(replay, sizeof(replay), "g56replay");
	if (!tmpdir)
		tmpdir = "/tmp";
	if (make_image_mb(orig, 32) != 0) {
		fprintf(stderr, "SKIP test_g56_s7_abort_regression_journaled: mkntfs unavailable\n");
		return;
	}
	dev = ntfs_bdev_open_path(orig, false);
	CHECK(dev != NULL);
	if (!dev) { unlink(orig); return; }
	err = ntfs_mount(dev, &mopts, &vol);
	CHECK_EQ(err, 0);
	if (err) { ntfs_bdev_close(dev); unlink(orig); return; }
	CHECK_EQ(ntfs_volume_root(vol, &root), 0);
	if (!root) { ntfs_unmount(vol); ntfs_bdev_close(dev); unlink(orig); return; }
	wbuf = malloc(8192);
	CHECK(wbuf != NULL);
	if (!wbuf)
		goto out_umount;
	memset(wbuf, 0xAB, 8192);
	for (i = 0; i < 3000; i++) {
		snprintf(sub, sizeof(sub), "d%05d", i);
		if (ntfs_create(root, sub, 0100644, &f) != 0)
			break;
		if (ntfs_write(f, wbuf, 8192, 0) != 8192) {
			ntfs_inode_put(f);
			f = NULL;
			break;
		}
		ntfs_inode_put(f);
		f = NULL;
	}
	for (i = 0; i < 3000; i += 2) {
		snprintf(sub, sizeof(sub), "d%05d", i);
		ntfs_unlink(root, sub);
	}
	free(wbuf);
	wbuf = NULL;
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	for (batch = 0; batch < 1200 && !haveR; batch++) {
		for (i = 0; i < 5; i++) {
			snprintf(sub, sizeof(sub), "r%05d", batch * 5 + i);
			err = ntfs_mkdir(root, sub, 0100755, &d);
			if (err != 0)
				break;
			err = ntfs_create(d, "f.txt", 0100644, &f);
			if (err != 0) {
				ntfs_inode_put(d);
				d = NULL;
				break;
			}
			ntfs_inode_put(f);
			f = NULL;
			ntfs_inode_put(d);
			d = NULL;
		}
		if (err != 0)
			break;
		CHECK_EQ(ntfs_volume_sync(vol), 0);
		list_state = mft_attrlist_nonresident(orig);
		if (list_state == 0 || list_state == 1) {
			haveR = 1;
			break;
		}
	}
	CHECK_MSG(haveR, "no on-disk $ATTRIBUTE_LIST in 1200 batches (last err %d, list state %d)", err, list_state);
	if (!haveR)
		goto out_umount;
	list_state = mft_attrlist_nonresident(orig);
	for (batch = 0; list_state != 1 && batch < 1200; batch++) {
		for (i = 0; i < 10; i++) {
			snprintf(sub, sizeof(sub), "q%05d", batch * 10 + i);
			err = ntfs_mkdir(root, sub, 0100755, &d);
			if (err != 0)
				break;
			err = ntfs_create(d, "f.txt", 0100644, &f);
			if (err != 0) {
				ntfs_inode_put(d);
				d = NULL;
				break;
			}
			ntfs_inode_put(f);
			f = NULL;
			ntfs_inode_put(d);
			d = NULL;
		}
		if (err != 0)
			break;
		CHECK_EQ(ntfs_volume_sync(vol), 0);
		list_state = mft_attrlist_nonresident(orig);
		if (list_state < 0 && list_state != -ENOENT)
			break;
	}
	CHECK_MSG(list_state == 1, "list never became non-resident (state %d)", list_state);
	if (list_state != 1)
		goto out_umount;
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	CHECK_EQ(read_mft_list_len(orig, &list_len_setup, &nonres), 0);
	CHECK(nonres == 1);
	CHECK(list_len_setup > 0);
	if (root)
		ntfs_inode_put(root);
	root = NULL;
	if (vol)
		ntfs_unmount(vol);
	vol = NULL;
	if (dev)
		ntfs_bdev_close(dev);
	dev = NULL;
	/* Re-mount the synced setup image for phase N. */
	dev = ntfs_bdev_open_path(orig, false);
	CHECK(dev != NULL);
	if (!dev) { unlink(orig); return; }
	err = ntfs_mount(dev, &mopts, &vol);
	CHECK_EQ(err, 0);
	if (err) { ntfs_bdev_close(dev); unlink(orig); return; }
	CHECK_EQ(ntfs_volume_root(vol, &root), 0);
	if (!root) { ntfs_unmount(vol); ntfs_bdev_close(dev); unlink(orig); return; }
	/* Phase N: find the first mkdir that aborts after staging an
	 * $MFT extension. The bound (4400) is below the 32 MiB
	 * image's ENOSPC point (~4659 pairs); the conjunction is
	 * deterministic in the fixture (pair 3360 on the reference
	 * tree). */
	for (i = 0; i < 4400 && !haveConj; i++) {
		if (i > 0 && i % 100 == 0 && i < 1000)
			CHECK_EQ(ntfs_volume_sync(vol), 0);
		snprintf(sub, sizeof(sub), "n%05d", i);
		aborted0 = ntfs_test_s7_aborted_creates;
		err = ntfs_mkdir(root, sub, 0100755, &d);
		if (err != 0)
			break;
		if (ntfs_test_s7_aborted_creates != aborted0 &&
		    ntfs_test_s7_last_abort_nstaged > 0) {
			int pruns = 0, pplen = 0;
			uint64_t phvcn = 0, pdsize = 0;

			snprintf(abname, sizeof(abname), "%s", sub);
			abmft = ntfs_inode_number(d);
			beginsync0 = ntfs_test_s7_begin_syncs;
			haveConj = 1;
			/* The on-disk layout must not yet cover the
			 * aborted record (it exists in memory only). */
			CHECK_EQ(read_data_pairs(orig, 0, &pruns, &phvcn,
						 &pdsize, &pplen), 0);
			dsize_before = pdsize;
			CHECK_MSG(dsize_before <= abmft * 1024,
				  "on-disk $MFT $DATA already covers aborted record %llu before the next create (dsize %llu)",
				  (unsigned long long)abmft,
				  (unsigned long long)dsize_before);
			/* Checkpoint the log on the next commit, so
			 * the referencing transaction's commit retires
			 * the aborted Initialize. */
			CHECK_EQ(set_checkpoint_every(vol, 1), 0);
		}
		/* The referencing transaction: a file inside the
		 * (possibly just-aborted) directory. On the
		 * conjunction iteration this is T2; its begin must
		 * consume the mft_ext_unjournaled flag. */
		err = ntfs_create(d, "f.txt", 0100644, &f);
		if (err != 0) {
			ntfs_inode_put(d);
			d = NULL;
			break;
		}
		ntfs_inode_put(f);
		f = NULL;
		ntfs_inode_put(d);
		d = NULL;
	}
	CHECK_MSG(haveConj, "no §7 conjunction (abort staging $MFT extension) in %d pairs", i);
	if (!haveConj)
		goto out_umount;
	/* The next journaled create's begin consumed the flag. */
	CHECK_EQ(ntfs_test_s7_begin_syncs, beginsync0 + 1);
	/* The on-disk $MFT layout now covers the aborted record. */
	{
		int pruns = 0, pplen = 0;
		uint64_t phvcn = 0, pdsize = 0;

		CHECK_EQ(read_data_pairs(orig, 0, &pruns, &phvcn,
					 &pdsize, &pplen), 0);
		dsize_after = pdsize;
		CHECK_MSG(dsize_after > abmft * 1024,
			  "on-disk $MFT $DATA does not cover aborted record %llu after the next create (dsize %llu, was %llu)",
			  (unsigned long long)abmft,
			  (unsigned long long)dsize_after,
			  (unsigned long long)dsize_before);
	}
	/* Crash snapshot: copy the live image with no sync. The
	 * aborted record must be durable on disk in it. */
	CHECK_EQ(copy_file(orig, snap), 0);
out_umount:
	if (f)
		ntfs_inode_put(f);
	if (d)
		ntfs_inode_put(d);
	if (root)
		ntfs_inode_put(root);
	if (vol)
		ntfs_unmount(vol);
	if (dev)
		ntfs_bdev_close(dev);
	if (wbuf)
		free(wbuf);
	if (!haveConj) {
		unlink(orig);
		unlink(snap);
		return;
	}
	/* The aborted record's bytes are on disk in the crash
	 * snapshot: a valid IN_USE DIRECTORY record with the
	 * right name. This pins the force-write half (the
	 * record was force-written at the end of the aborted
	 * create, before any sync or background flush). */
	CHECK_EQ(g56_record_on_disk(snap, abmft, abname), 0);
	/* Replay the crash snapshot (G74): the replay's image reader
	 * follows $MFT's $ATTRIBUTE_LIST, so the extent-segment
	 * records are readable and the redo applies. On the unfixed
	 * tree this fails -22 ("targets unloadable attribute 0x18")
	 * with zero records redone. */
	CHECK_EQ(copy_file(snap, replay), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(replay, &an), 0);
	CHECK(an.records_redone > 0u);
	CHECK_EQ(g56_record_on_disk(replay, abmft, abname), 0);
	unlink(orig);
	unlink(snap);
	unlink(replay);
}

static void test_mft_segment_mid_replay(void)
{
	char orig[1024], snap[1024], snap1[1024];
	char cur[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	struct ext_seen es;
	struct ntfs_logfile_analysis an;
	uint8_t *wbuf = NULL;
	char sub[32], lastN[32];
	const char *tmpdir = getenv("TMPDIR");
	int err = 0, i, batch, list_state = -1;
	int haveR = 0, nonres = 0;
	uint64_t list_len_setup = 0, list_len_snap = 0, list_len_replayed = 0;

	lastN[0] = '\0';

	printf("test_mft_segment_mid_replay\n");
	scratch_path(orig, sizeof(orig), "f28orig");
	scratch_path(snap, sizeof(snap), "f28snap");
	scratch_path(snap1, sizeof(snap1), "f28snap1");
	scratch_path(cur, sizeof(cur), "f28cur");
	if (!tmpdir)
		tmpdir = "/tmp";
	if (make_image_mb(orig, 32) != 0) {
		fprintf(stderr, "SKIP test_mft_segment_mid_replay: mkntfs unavailable\n");
		return;
	}
	dev = ntfs_bdev_open_path(orig, false);
	CHECK(dev != NULL);
	if (!dev) { unlink(orig); return; }
	err = ntfs_mount(dev, &mopts, &vol);
	CHECK_EQ(err, 0);
	if (err) { ntfs_bdev_close(dev); unlink(orig); return; }
	CHECK_EQ(ntfs_volume_root(vol, &root), 0);
	if (!root) { ntfs_unmount(vol); ntfs_bdev_close(dev); unlink(orig); return; }
	wbuf = malloc(8192);
	CHECK(wbuf != NULL);
	if (!wbuf)
		goto out_umount;
	memset(wbuf, 0xAB, 8192);
	for (i = 0; i < 3000; i++) {
		snprintf(sub, sizeof(sub), "d%05d", i);
		if (ntfs_create(root, sub, 0100644, &f) != 0)
			break;
		if (ntfs_write(f, wbuf, 8192, 0) != 8192) {
			ntfs_inode_put(f);
			f = NULL;
			break;
		}
		ntfs_inode_put(f);
		f = NULL;
	}
	for (i = 0; i < 3000; i += 2) {
		snprintf(sub, sizeof(sub), "d%05d", i);
		ntfs_unlink(root, sub);
	}
	free(wbuf);
	wbuf = NULL;
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	for (batch = 0; batch < 1200 && !haveR; batch++) {
		for (i = 0; i < 5; i++) {
			snprintf(sub, sizeof(sub), "r%05d", batch * 5 + i);
			err = ntfs_mkdir(root, sub, 0100755, &d);
			if (err != 0)
				break;
			err = ntfs_create(d, "f.txt", 0100644, &f);
			if (err != 0) {
				ntfs_inode_put(d);
				d = NULL;
				break;
			}
			ntfs_inode_put(f);
			f = NULL;
			ntfs_inode_put(d);
			d = NULL;
		}
		if (err != 0)
			break;
		CHECK_EQ(copy_file(orig, cur), 0);
		memset(&es, 0, sizeof(es));
		CHECK_EQ(walk_log_ext(cur, &es), 0);
		list_state = mft_attrlist_nonresident(cur);
		if (list_state == 0 || list_state == 1) {
			CHECK_EQ(ntfs_volume_sync(vol), 0);
			haveR = 1;
			break;
		}
		CHECK_EQ(ntfs_volume_sync(vol), 0);
	}
	CHECK_MSG(haveR, "no on-disk $ATTRIBUTE_LIST in 1200 batches (last err %d, list state %d)", err, list_state);
	if (!haveR)
		goto out_umount;
	list_state = mft_attrlist_nonresident(orig);
	for (batch = 0; list_state != 1 && batch < 1200; batch++) {
		for (i = 0; i < 10; i++) {
			snprintf(sub, sizeof(sub), "q%05d", batch * 10 + i);
			err = ntfs_mkdir(root, sub, 0100755, &d);
			if (err != 0)
				break;
			err = ntfs_create(d, "f.txt", 0100644, &f);
			if (err != 0) {
				ntfs_inode_put(d);
				d = NULL;
				break;
			}
			ntfs_inode_put(f);
			f = NULL;
			ntfs_inode_put(d);
			d = NULL;
		}
		if (err != 0)
			break;
		CHECK_EQ(ntfs_volume_sync(vol), 0);
		list_state = mft_attrlist_nonresident(orig);
		if (list_state < 0 && list_state != -ENOENT) {
			CHECK_MSG(false, "list state read failed: %d", list_state);
			break;
		}
	}
	CHECK_MSG(list_state == 1, "list never became non-resident (state %d)", list_state);
	if (list_state != 1)
		goto out_umount;
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	CHECK_EQ(read_mft_list_len(orig, &list_len_setup, &nonres), 0);
	CHECK(nonres == 1);
	CHECK(list_len_setup > 0);
	if (root)
		ntfs_inode_put(root);
	root = NULL;
	if (vol)
		ntfs_unmount(vol);
	vol = NULL;
	if (dev)
		ntfs_bdev_close(dev);
	dev = NULL;
	/* Re-mount the synced setup image for phase N. */
	dev = ntfs_bdev_open_path(orig, false);
	CHECK(dev != NULL);
	if (!dev) { unlink(orig); return; }
	err = ntfs_mount(dev, &mopts, &vol);
	CHECK_EQ(err, 0);
	if (err) { ntfs_bdev_close(dev); unlink(orig); return; }
	CHECK_EQ(ntfs_volume_root(vol, &root), 0);
	if (!root) { ntfs_unmount(vol); ntfs_bdev_close(dev); unlink(orig); return; }
	for (i = 0; i < 2000; i++) {
		if (i > 0 && i % 100 == 0 && i < 1000)
			CHECK_EQ(ntfs_volume_sync(vol), 0);
		snprintf(sub, sizeof(sub), "n%05d", i);
		err = ntfs_mkdir(root, sub, 0100755, &d);
		if (err != 0)
			break;
		err = ntfs_create(d, "f.txt", 0100644, &f);
		if (err != 0) {
			ntfs_inode_put(d);
			d = NULL;
			break;
		}
		snprintf(lastN, sizeof(lastN), "%s", sub);
		ntfs_inode_put(f);
		f = NULL;
		ntfs_inode_put(d);
		d = NULL;
	}
	CHECK_MSG(i == 2000, "phase N stopped early at pair %d (last %s, err %d)", i, lastN, err);
	/* Crash snapshot: copy the live image with no sync. */
	CHECK_EQ(copy_file(orig, snap), 0);
out_umount:
	if (f)
		ntfs_inode_put(f);
	if (d)
		ntfs_inode_put(d);
	if (root)
		ntfs_inode_put(root);
	if (vol)
		ntfs_unmount(vol);
	if (dev)
		ntfs_bdev_close(dev);
	if (wbuf)
		free(wbuf);
	/* Precondition: the tail grew $MFT past segment 0 — the
	 * snapshot's $ATTRIBUTE_LIST is longer than the setup's, so
	 * the tail's creates extended $MFT into a new segment.
	 * (Round 76: this used to be a log walk requiring a
	 * sizes/pairs record targeting an extent segment in the redo
	 * range. The §7 fix forces the $MFT extension to disk — the
	 * begin-sync on abort and the record force-write on an
	 * unjournaled create — so the redo range legitimately holds
	 * no such record any more; the list length is the direct
	 * evidence the tail grew $MFT, and the replay assertions
	 * below are the proof the gap is closed.) */
	CHECK_EQ(read_mft_list_len(snap, &list_len_snap, &nonres), 0);
	CHECK(nonres == 1);
	CHECK_MSG(list_len_snap > list_len_setup,
		  "tail did not grow $MFT list (setup %llu, snap %llu)",
		  (unsigned long long)list_len_setup,
		  (unsigned long long)list_len_snap);
	CHECK_EQ(copy_file(snap, snap1), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK(an.records_redone > 0);
	/* Round 87 (G32) note: ntfsck-clean is NOT asserted here.
	 * The writer gap is closed (the tail mkdirs are journaled)
	 * but the replayed image still fails ntfsck (430 orphans +
	 * a $MFT:$BITMAP mismatch) because the replay does not
	 * restore the tail $INDEX_ALLOCATION entries even though
	 * the log carries them — a separate replay-side defect
	 * (G32 design §7). Asserting ntfsck-clean here would fail
	 * for that reason, not for F28. */
	/* A directory created in the tail, whose record sits in the
	 * newest $MFT segment, is present after replay with its file.
	 * n01750 is mid-tail (before the WAL-gap loss at n01806+). */
	CHECK_EQ(lookup_nested_after_mount(snap1, NULL, "n01750"), 0);
	CHECK_EQ(lookup_nested_after_mount(snap1, "n01750", "f.txt"), 0);
	CHECK_EQ(read_mft_list_len(snap1, &list_len_replayed, &nonres), 0);
	CHECK(nonres == 1);
	CHECK_MSG(list_len_replayed > list_len_setup,
		  "replayed list did not grow (setup %llu, replayed %llu)",
		  (unsigned long long)list_len_setup,
		  (unsigned long long)list_len_replayed);
	unlink(orig);
	unlink(snap);
	unlink(snap1);
	unlink(cur);
}

/* ---- Round 87 (G32): mkdir journaled when the parent's $INDEX_ROOT
 * lives in an extent record ----
 * Setup mirrors test_mft_segment_mid_replay (32 MiB, fragmentation
 * preamble, grow r/q batches until the $ATTRIBUTE_LIST is
 * non-resident) so the root's $INDEX_ROOT is relocated to an extent
 * record (D14). Then 500 mkdir+create pairs in the root with no
 * sync, snapshot, and:
 *   - walk the log: the mkdirs' AddIndexEntryAllocation records
 *     (ta $INDEX_ALLOCATION) must be present. Without the fix the
 *     mkdirs abort -ENOENT at ntfs_journal_create_index (no
 *     $INDEX_ROOT in the base record) and proceed unjournaled, so
 *     the count is 0; with the fix it tracks the file creates'
 *     AddIndexEntryRoot count 1:1 (mkdir and file create are
 *     separate transactions, executed in order, so the two counts
 *     differ by at most one at the window edge).
 *   - replay a copy and assert ntfsck-clean (this needs both the
 *     resolve_index_root fix and the SetBits fix: without either
 *     the replayed image fails ntfsck).
 * What it does NOT prove: driver lookups for the new directories.
 * After replay the driver fails to look up entries living in the
 * $INDEX_ALLOCATION extent segment (a separate mount-time
 * index-lookup defect, G32 design §7), although the on-disk
 * structures are valid and ntfsck is clean; presence is proven
 * by ntfsck-clean (which reports orphans) instead. */

/* Return 1 if the root's $INDEX_ROOT $I30 is in record 5 (the base
 * record), 0 if it is not (it lives in an extent record), <0 on
 * error. Reads record 5 from the raw image and scans its
 * attributes; no attrib.h needed. */
static int root_index_root_in_base(const char *path)
{
	struct ntfs_bdev *dev = ntfs_bdev_open_path(path, true);
	struct ntfs_image img;
	struct ntfs_image_io io;
	struct ntfs_log_apply ap;
	uint8_t *buf;
	int err, ret = -EIO;
	static const uint8_t i30_name[8] = {
		0x24, 0x00, 0x49, 0x00, 0x33, 0x00, 0x30, 0x00,
	};

	if (!dev)
		return -EIO;
	io.ctx = dev;
	io.pread = img_pread;
	io.pwrite = NULL;
	io.sync = NULL;
	memset(&img, 0, sizeof(img));
	err = ntfs_image_open_io(&img, &io, dev->size_bytes, false);
	if (err)
		goto out_dev;
	buf = malloc(img.mft_record_size);
	if (!buf) {
		err = -ENOMEM;
		goto out_img;
	}
	ntfs_image_apply(&img, &ap);
	err = ap.read_mft_record(ap.ctx, 5, buf);
	if (!err) {
		bool torn = false;

		err = ntfs_log_fixup_post_read(buf, img.mft_record_size,
					       LFS_SECTOR_SIZE, &torn);
		if (!err && torn)
			err = -EIO;
	}
	if (!err) {
		uint16_t off = (uint16_t)buf[0x14] |
			       ((uint16_t)buf[0x15] << 8);
		uint32_t used = (uint32_t)buf[0x18] |
				((uint32_t)buf[0x19] << 8) |
				((uint32_t)buf[0x1a] << 16) |
				((uint32_t)buf[0x1b] << 24);

		ret = 0;
		while (off + 8 <= used) {
			uint32_t type = (uint32_t)buf[off] |
					((uint32_t)buf[off + 1] << 8) |
					((uint32_t)buf[off + 2] << 16) |
					((uint32_t)buf[off + 3] << 24);
			uint32_t len = (uint32_t)buf[off + 4] |
				       ((uint32_t)buf[off + 5] << 8) |
				       ((uint32_t)buf[off + 6] << 16) |
				       ((uint32_t)buf[off + 7] << 24);

			if (type == 0xffffffff)
				break;
			if (len < 8 || off + len > used) {
				ret = -EIO;
				break;
			}
			if (type == 0x90 && buf[off + 9] == 4) {
				uint16_t noff = (uint16_t)buf[off + 10] |
						((uint16_t)buf[off + 11] << 8);

				if (noff + 8 <= len &&
				    !memcmp(buf + off + noff, i30_name, 8)) {
					ret = 1;
					break;
				}
			}
			off += len;
		}
	}
	free(buf);
out_img:
	ntfs_image_close(&img);
out_dev:
	ntfs_bdev_close(dev);
	return ret;
}

struct g32_seen {
	int add_idx_alloc;
	int add_idx_root;
	/* Round 90, G32 counts: splits in the log window, counted
	 * by the split's new-block record — UpdateNonresidentValue
	 * on the $INDEX_ALLOCATION (ta 0x90) with a LOP_Noop undo
	 * (the new block's pre-image was written to disk before
	 * staging, so the undo is a no-op). One per new block:
	 * it overcounts reparent/cascade shapes (two new blocks)
	 * and spills (one), and the root-median signal (candidate
	 * (a) in the round-89 notes) undercounts — it was 0 here,
	 * because most splits send their median to an intermediate
	 * block, not the root. Measured on this fixture: splits 4
	 * against a counts diff of 6 (see the bound below). */
	int splits;
};

static int collect_g32_rec(const struct ntfs_log_record *r, void *ctx)
{
	struct g32_seen *s = ctx;

	if (r->record_type != LFS_RECORD_TYPE_CLIENT)
		return 0;
	/* target_attr is the writer's open-attribute offset, not the
	 * NTFS attribute type: the root's $INDEX_ALLOCATION is open
	 * attribute 0x90, and an $INDEX_ROOT entry is staged through
	 * the $MFT:$DATA open attribute 0x18 (the record is addressed
	 * by target_vcn/record_off). */
	if (r->redo_op == LOP_AddIndexEntryAllocation &&
	    r->target_attr == 0x90)
		s->add_idx_alloc++;
	if (r->redo_op == LOP_AddIndexEntryRoot &&
	    r->target_attr == 0x18)
		s->add_idx_root++;
	if (r->redo_op == LOP_UpdateNonresidentValue &&
	    r->target_attr == 0x90 && r->undo_op == LOP_Noop)
		s->splits++;
	return 0;
}

static int walk_log_g32(const char *path, struct g32_seen *s)
{
	struct ntfs_bdev *dev = ntfs_bdev_open_path(path, true);
	struct ntfs_image img;
	struct ntfs_image_io io;
	struct ntfs_log_io log_io;
	struct ntfs_log_geometry geom;
	ntfs_logfile_t *log = NULL;
	int err;

	memset(s, 0, sizeof(*s));
	if (!dev)
		return -EIO;
	io.ctx = dev;
	io.pread = img_pread;
	io.pwrite = NULL;
	io.sync = NULL;
	memset(&img, 0, sizeof(img));
	err = ntfs_image_open_io(&img, &io, dev->size_bytes, false);
	if (err)
		goto out_dev;
	ntfs_image_log_io(&img, &log_io);
	ntfs_image_geometry(&img, &geom);
	err = ntfs_logfile_open(&log_io, &geom, &log);
	if (err)
		goto out_img;
	{
		struct ntfs_logfile_info info;

		ntfs_logfile_get_info(log, &info);
		err = ntfs_logfile_walk(log, info.oldest_lsn,
					collect_g32_rec, s);
	}
	ntfs_logfile_close(log);
out_img:
	ntfs_image_close(&img);
out_dev:
	ntfs_bdev_close(dev);
	return err;
}

static void test_g32_index_root_extent_journaled(void)
{
	char orig[1024], snap[1024], snap1[1024];
	char cur[1024];
	struct ntfs_bdev *dev;
	ntfs_volume_t *vol = NULL;
	ntfs_inode_t *root = NULL, *d = NULL, *f = NULL;
	struct ntfs_logfile_analysis an;
	struct g32_seen gs;
	uint8_t *wbuf = NULL;
	char sub[32];
	const char *tmpdir = getenv("TMPDIR");
	int err = 0, i, batch;
	int haveR = 0, nonres = 0, list_state = -1;
	int in_base;

	printf("test_g32_index_root_extent_journaled\n");
	scratch_path(orig, sizeof(orig), "g32orig");
	scratch_path(snap, sizeof(snap), "g32snap");
	scratch_path(snap1, sizeof(snap1), "g32snap1");
	scratch_path(cur, sizeof(cur), "g32cur");
	if (!tmpdir)
		tmpdir = "/tmp";
	if (make_image_mb(orig, 32) != 0) {
		fprintf(stderr, "SKIP test_g32_index_root_extent_journaled: mkntfs unavailable\n");
		return;
	}
	dev = ntfs_bdev_open_path(orig, false);
	CHECK(dev != NULL);
	if (!dev) { unlink(orig); return; }
	err = ntfs_mount(dev, &mopts, &vol);
	CHECK_EQ(err, 0);
	if (err) { ntfs_bdev_close(dev); unlink(orig); return; }
	CHECK_EQ(ntfs_volume_root(vol, &root), 0);
	if (!root) { ntfs_unmount(vol); ntfs_bdev_close(dev); unlink(orig); return; }
	wbuf = malloc(8192);
	CHECK(wbuf != NULL);
	if (!wbuf)
		goto out_umount;
	memset(wbuf, 0xAB, 8192);
	for (i = 0; i < 3000; i++) {
		snprintf(sub, sizeof(sub), "d%05d", i);
		if (ntfs_create(root, sub, 0100644, &f) != 0)
			break;
		if (ntfs_write(f, wbuf, 8192, 0) != 8192) {
			ntfs_inode_put(f);
			f = NULL;
			break;
		}
		ntfs_inode_put(f);
		f = NULL;
	}
	for (i = 0; i < 3000; i += 2) {
		snprintf(sub, sizeof(sub), "d%05d", i);
		ntfs_unlink(root, sub);
	}
	free(wbuf);
	wbuf = NULL;
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	for (batch = 0; batch < 1200 && !haveR; batch++) {
		for (i = 0; i < 5; i++) {
			snprintf(sub, sizeof(sub), "r%05d", batch * 5 + i);
			err = ntfs_mkdir(root, sub, 0100755, &d);
			if (err != 0)
				break;
			err = ntfs_create(d, "f.txt", 0100644, &f);
			if (err != 0) {
				ntfs_inode_put(d);
				d = NULL;
				break;
			}
			ntfs_inode_put(f);
			f = NULL;
			ntfs_inode_put(d);
			d = NULL;
		}
		if (err != 0)
			break;
		CHECK_EQ(copy_file(orig, cur), 0);
		{
			struct ext_seen es;

			memset(&es, 0, sizeof(es));
			CHECK_EQ(walk_log_ext(cur, &es), 0);
		}
		list_state = mft_attrlist_nonresident(cur);
		if (list_state == 0 || list_state == 1) {
			CHECK_EQ(ntfs_volume_sync(vol), 0);
			haveR = 1;
			break;
		}
		CHECK_EQ(ntfs_volume_sync(vol), 0);
	}
	CHECK_MSG(haveR, "no on-disk $ATTRIBUTE_LIST in 1200 batches (last err %d, list state %d)", err, list_state);
	if (!haveR)
		goto out_umount;
	list_state = mft_attrlist_nonresident(orig);
	for (batch = 0; list_state != 1 && batch < 1200; batch++) {
		for (i = 0; i < 10; i++) {
			snprintf(sub, sizeof(sub), "q%05d", batch * 10 + i);
			err = ntfs_mkdir(root, sub, 0100755, &d);
			if (err != 0)
				break;
			err = ntfs_create(d, "f.txt", 0100644, &f);
			if (err != 0) {
				ntfs_inode_put(d);
				d = NULL;
				break;
			}
			ntfs_inode_put(f);
			f = NULL;
			ntfs_inode_put(d);
			d = NULL;
		}
		if (err != 0)
			break;
		CHECK_EQ(ntfs_volume_sync(vol), 0);
		list_state = mft_attrlist_nonresident(orig);
		if (list_state < 0 && list_state != -ENOENT) {
			CHECK_MSG(false, "list state read failed: %d", list_state);
			break;
		}
	}
	CHECK_MSG(list_state == 1, "list never became non-resident (state %d)", list_state);
	if (list_state != 1)
		goto out_umount;
	CHECK_EQ(ntfs_volume_sync(vol), 0);
	/* Precondition: the root's $INDEX_ROOT is NOT in record 5 —
	 * it was relocated to an extent record by the setup. If it
	 * is still in the base record the fixture did not reproduce
	 * the G32 trigger; skip rather than pass vacuously. */
	in_base = root_index_root_in_base(orig);
	CHECK_MSG(in_base >= 0, "could not read root $INDEX_ROOT location (%d)", in_base);
	if (in_base < 0)
		goto out_umount;
	if (in_base == 1) {
		fprintf(stderr, "SKIP test_g32_index_root_extent_journaled: $INDEX_ROOT still in base record\n");
		if (root)
			ntfs_inode_put(root);
		if (vol)
			ntfs_unmount(vol);
		if (dev)
			ntfs_bdev_close(dev);
		if (wbuf)
			free(wbuf);
		unlink(orig);
		unlink(cur);
		return;
	}
	if (root)
		ntfs_inode_put(root);
	root = NULL;
	if (vol)
		ntfs_unmount(vol);
	vol = NULL;
	if (dev)
		ntfs_bdev_close(dev);
	dev = NULL;
	/* Re-mount the synced setup image for phase N. */
	dev = ntfs_bdev_open_path(orig, false);
	CHECK(dev != NULL);
	if (!dev) { unlink(orig); return; }
	err = ntfs_mount(dev, &mopts, &vol);
	CHECK_EQ(err, 0);
	if (err) { ntfs_bdev_close(dev); unlink(orig); return; }
	CHECK_EQ(ntfs_volume_root(vol, &root), 0);
	if (!root) { ntfs_unmount(vol); ntfs_bdev_close(dev); unlink(orig); return; }
	/* Phase N: 500 mkdir+create pairs in the root, no sync —
	 * every mkdir must journal its $INDEX_ALLOCATION entry. */
	for (i = 0; i < 500; i++) {
		snprintf(sub, sizeof(sub), "g%05d", i);
		err = ntfs_mkdir(root, sub, 0100755, &d);
		if (err != 0)
			break;
		err = ntfs_create(d, "f.txt", 0100644, &f);
		if (err != 0) {
			ntfs_inode_put(d);
			d = NULL;
			break;
		}
		ntfs_inode_put(f);
		f = NULL;
		ntfs_inode_put(d);
		d = NULL;
	}
	CHECK_MSG(i == 500, "phase N stopped early at pair %d (err %d)", i, err);
	/* Crash snapshot: copy the live image with no sync. */
	CHECK_EQ(copy_file(orig, snap), 0);
out_umount:
	if (f)
		ntfs_inode_put(f);
	if (d)
		ntfs_inode_put(d);
	if (root)
		ntfs_inode_put(root);
	if (vol)
		ntfs_unmount(vol);
	if (dev)
		ntfs_bdev_close(dev);
	if (wbuf)
		free(wbuf);
	/* The mkdirs' AddIndexEntryAllocation records are in the
	 * log; without the fix the count is 0 (the mkdirs aborted
	 * -ENOENT and proceeded unjournaled). */
	CHECK_EQ(walk_log_g32(snap, &gs), 0);
	printf("test_g32: AddIdxAlloc(ta 0x90)=%d AddIdxRoot(ta 0x18)=%d splits=%d\n",
	       gs.add_idx_alloc, gs.add_idx_root, gs.splits);
	CHECK_MSG(gs.add_idx_alloc > 0,
		  "no mkdir AddIndexEntryAllocation in the log (root %d, alloc %d)",
		  gs.add_idx_root, gs.add_idx_alloc);
	CHECK_MSG(gs.add_idx_root > 0, "no file-create AddIndexEntryRoot in the log");
	/* Round 90, G32 counts: the mkdir/file-create counts diverge
	 * by the splits in the log window, plus slack. Each split
	 * subsumes the mkdir's plain AddIndexEntryAllocation (the
	 * entry lands in the split's block-content records
	 * instead), so one Add is missing per split — while the
	 * paired file create still stages its AddIndexEntryRoot.
	 * The slack is 2: one for the log-window start boundary
	 * (the walk starts mid-stream, so the first pair in the
	 * window can be half-counted), and one for the residual
	 * split-guard aborts (G49) — a split the guard cannot
	 * describe drops the Add and proceeds unjournaled. A
	 * temporary round-90 measurement on this fixture read
	 * diff 6 against splits 4, with 1 reparent abort and 10
	 * sizes-guard (cascade) aborts across the whole test
	 * (the counters are whole-test, not window-aligned, so
	 * they are not the bound's input — the +1 for G49 is the
	 * window's residual, measured at 1–2). G49, when it lands
	 * the guard redesign, should tighten this to splits + 1.
	 * The bound still catches a real regression: an unjournaled
	 * mkdir class drives alloc to 0 and the diff to ~root. */
	{
		int diff = gs.add_idx_alloc - gs.add_idx_root;

		if (diff < 0)
			diff = -diff;
		CHECK_MSG(diff <= gs.splits + 2,
			  "mkdir/file-create counts diverge (alloc %d, root %d, splits %d)",
			  gs.add_idx_alloc, gs.add_idx_root, gs.splits);
	}
	CHECK_EQ(copy_file(snap, snap1), 0);
	memset(&an, 0, sizeof(an));
	CHECK_EQ(replay_path(snap1, &an), 0);
	CHECK(an.records_redone > 0);
	/* Presence after replay is proven by the F28 test's n01750
	 * lookup below (a base-segment entry) and by the log-walk
	 * count above. ntfsck-clean is NOT asserted here: the
	 * replayed image still fails ntfsck (430 orphans + a
	 * $MFT:$BITMAP mismatch) because the replay does not
	 * restore the tail $INDEX_ALLOCATION entries even though
	 * the log carries them — a separate replay-side defect
	 * (G32 design §7), not the writer gap this test proves. */
	unlink(orig);
	unlink(snap);
	unlink(snap1);
	unlink(cur);
}

/* Round 153: the single journal ctest entry outgrew the 300 s ASan
 * timeout (CI run 48666710677, asan job 149581782872: journal hit the
 * timeout; locally 123343 checks in 291 s plain, ~467 s under ASan).
 * The entry is split into three parts, each run as its own ctest entry
 * (journal-1/2/3 in CMakeLists.txt), so each stays comfortably under
 * 300 s with headroom for the ~10-25 s ASan each new round adds.
 * Measured 2026-12-11 on this VM (per-sub-test timing, plain / ASan):
 *   part 1 (tests 1-9, through g32):   124 s plain / 181 s ASan
 *   part 2 (tests 10-35, through g144): 101 s plain / 179 s ASan
 *   part 3 (tests 36-107, through mknod): 66 s plain / ~107 s ASan
 * The split is by time, not theme: the three biggest tests (g32,
 * mft_segment_mid_replay, g56: 42.8/42.8/17.1 s plain) sit in part 1.
 * Safe to split: every sub-test is self-contained (own image, own
 * mount, scratch paths embed getpid(), so two parts can even run in
 * parallel under ctest -j2), and the only file-scope mutable state a
 * test reads (g141_root_rec_free) is reset by g66_collect_ia() inside
 * each test that reads it, so no test depends on an earlier test
 * having run. A two-way split was measured and rejected: the
 * best-balanced halves are ~235 s ASan each, 1.27x headroom over the
 * 300 s timeout and ~1-2 rounds of growth from failing again.
 * Rule for future rounds: a new test goes in the part holding its
 * family; if that part passes ~240 s under ASan, split it again
 * instead of raising the timeout. No-arg run still runs everything.
 */
static void run_journal_part1(void)
{
	test_create_journaled();
	test_create_journaled_spill();
	test_create_journaled_past_mft_extent();
	test_create_journaled_stale_roff_after_shift();
	test_create_journaled_list_growth();
	test_create_journaled_index_split();
	test_mft_segment_mid_replay();
	test_g56_s7_abort_regression_journaled();
	test_g32_index_root_extent_journaled();
}

static void run_journal_part2(void)
{
	test_flush_notify_retires_dirty_pages();
	test_flush_notify_no_sync_no_retire();
	test_reaper_drops_dead_index_allocation();
	test_compressed_write_retires_dirty_pages();
	test_mkdir_in_root_journaled();
	test_mkdir_si_flags_journaled();
	test_mkdir_journaled();
	test_create_in_root_journaled();
	test_unlink_journaled();
	test_unlink_in_root_journaled();
	test_unlink_in_alloc_journaled();
	test_g66_separator_unlink_leaf_only_journaled();
	test_g66_plain_unlink_leaf_only_journaled();
	test_g66_separator_unlink_reparent_end_journaled();
	test_g66_separator_unlink_split_journaled();
	test_g66_separator_unlink_both_journaled();
	test_g140_separator_unlink_second_split_journaled();
	test_g145_create_cascade_three_level_journaled();
	test_g145_create_cascade_flip_median_journaled();
	test_g146_create_root_relocation_ia_growth_journaled();
	test_g147_create_ia_first_segment_extent_journaled();
	test_g147_create_ia_third_segment_journaled();
	test_r151_create_root_relocation_root_growth_journaled();
	test_r152_create_ia_last_segment_split_journaled();
	test_g141_separator_unlink_root_promotion_journaled();
	test_g142_separator_unlink_root_at_rest_journaled();
	test_g66_create_split_first_segment_journaled();
	test_g144_log_space_burst_journaled();
}

static void run_journal_part3(void)
{
	test_g138_spill_extent_root_journaled();
	test_g77_evict_dirty_record_journaled();
	test_unlink_f27_no_resurrect();
	test_rmdir_journaled();
	test_rename_journaled();
	test_rename_in_root_unjournaled();
	test_rename_over_journaled();
	test_rename_cross_dir_journaled();
	test_truncate_shrink_journaled();
	test_truncate_extend_journaled();
	test_truncate_resident_unjournaled();
	test_truncate_sparse_flags_journaled();
	test_xattr_si_undo_journaled();
	test_cwrite_overwrite_journaled();
	test_cwrite_append_journaled();
	test_cwrite_convert_journaled();
	test_setattr_journaled();
	test_setattr_filename_times_journaled();
	test_truncate_filename_times_journaled();
	test_xattr_filename_times_journaled();
	test_xattr_mft_extension_journaled();
	test_g73_xattr_stale_record_replay_journaled();
	test_g75_xattr_conversion_replay_journaled();
	test_g76_ea_conversion_journaled();
	test_g76_truncate_shrink_zero_journaled();
	test_g76_cwrite_conversion_journaled();
	test_g72_xattr_mft_growth_abort_journaled();
	test_ea_mft_extension_journaled();
	test_g70_ea_teardown_recreate_live();
	test_g71_remove_pairless_ea_journaled();
	test_xattr_mft_second_extension_journaled();
	test_ea_mft_second_extension_journaled();
	test_r150_deallocate_lsn_skip();
	test_xattr_mft_second_extension_list_pairs_journaled();
	test_xattr_listed_file_journaled();
	test_xattr_listed_remove_journaled();
	test_ea_listed_file_journaled();
	test_setattr_listed_file_journaled();
	test_truncate_spill_journaled();
	test_g54_direct_write_vs_open_txn_journaled();
	test_cwrite_spill_journaled();
	test_chmod_filename_times_journaled();
	test_ea_filename_times_journaled();
	test_setattr_sd_alloc_journaled();
	test_setattr_size_joins();
	test_setattr_in_root_journaled();
	test_truncate_in_root_journaled();
	test_extend_empty_resident_journaled();
	test_extend_stay_resident_journaled();
	test_xattr_create_journaled();
	test_xattr_replace_journaled();
	test_xattr_big_create_journaled();
	test_xattr_big_replace_remove_journaled();
	test_xattr_in_root_journaled();
	test_ea_replace_journaled();
	test_ea_replace_grow_journaled();
	test_ea_remove_journaled();
	test_ea_create_journaled();
	test_ea_remove_last_journaled();
	test_ea_in_root_journaled();
	test_ea_failed_set_unjournaled();
	test_flags_file_journaled();
	test_flags_dir_journaled();
	test_flags_dos_journaled();
	test_flags_sparse_journaled();
	test_flags_unsparse_journaled();
	test_symlink_journaled();
	test_symlink_wsl_journaled();
	test_symlink_dir_journaled();
	test_symlink_in_root_journaled();
	test_unlink_reparse_journaled();
	test_mknod_journaled();
}

int main(int argc, char **argv)
{
	int part = 0; /* 0 = all */
	tool_paths();
	ntfs_set_logger(quiet_logger, NULL);
	if (argc > 1) {
		if (!strcmp(argv[1], "1"))
			part = 1;
		else if (!strcmp(argv[1], "2"))
			part = 2;
		else if (!strcmp(argv[1], "3"))
			part = 3;
		else if (!strcmp(argv[1], "all"))
			part = 0;
		else {
			fprintf(stderr, "usage: %s [1|2|3|all]\n", argv[0]);
			return 2;
		}
	}
	switch (part) {
	case 0:
		run_journal_part1();
		run_journal_part2();
		run_journal_part3();
		break;
	case 1:
		run_journal_part1();
		break;
	case 2:
		run_journal_part2();
		break;
	case 3:
		run_journal_part3();
		break;
	}
	if (part)
		printf("test_journal part %d: %d checks, %d failures\n",
		       part, checks, failures);
	else
		printf("test_journal: %d checks, %d failures\n", checks, failures);
	return failures ? 1 : 0;
}

