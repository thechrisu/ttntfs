# G39 — stale-copy `ntfs_ia_open` at `ntfs_index_rm_node` / `ntfs_index_next`, and the missing dirty-mark in `ntfs_index_rm`

Round 105. Status: landed (see REPORT.md round-105 entry).

## 1. The defect (G39, filed round 74)

Round 74 proved each `struct ntfs_inode` carries its own folio/mrec copy
of its record, the index code mutates through the base copy
(`ntfs_attr_add` resolves attribute inodes to their base), but
`ntfs_attr_exist()` / `ntfs_attr_readall()` / `ntfs_attr_iget()` do NOT
resolve, so they read the attribute inode's stale copy. It added
`ntfs_icx_base_ni()` and applied it at five reparent/bitmap sites, and
deliberately left two `ntfs_ia_open(icx, icx->idx_ni)` sites unchanged:

- `ntfs_index_rm_node` (`core/ntfs/index.c`, was line 2018)
- the lazy IA open in `ntfs_index_next`'s walk-down (was line 2345)

A third site, `dir.c:945` (readdir), is directory-only, where `idx_ni`
IS the base inode, so it is safe by construction and is not changed.

## 2. How the stale copy bites (measured, probe_r105a)

`ntfs_ia_open` → `ntfs_index_iget` → `ntfs_read_locked_index_inode`
maps the MFT record for the passed inode and looks up
AT_INDEX_ALLOCATION in that copy. On the stale attribute copy the lookup
returns -ENOENT, which is treated as "no index allocation" (size 0, NOT
an error) — so `ia_open` returns a non-NULL zero-size IA inode, and the
caller's `ntfs_ib_read` fails: `rm_node` returns -1, `ntfs_index_next`
returns `ERR_PTR(-EIO)`.

The stale read only bites when the IA inode is NOT already in the inode
cache: `ntfs_ia_add` opens the IA inode right after adding it, caching
it, and later `ia_open` calls hit the cache via `iget5_locked` (keyed on
mft_no/type/name, so base vs attr makes no difference). `iput` on last
ref parks inodes on an LRU, evicted only when the LRU exceeds
`NTFS_INODE_CACHE_MAX` (4096). So the defect needs: spill through the
base copy (unflushed) + IA inode evicted from the LRU + a fresh rm/next
with `ia_ni == NULL`.

Probe (`probe_r105a.c`, scratch copy of `basic-4k.img`, $Quota $O index,
SIDs S-1-5-21-111-222-N): 125 inserts spill $O to a 3-level tree, the
root holding two real NODE separators (medians RID 41 and RID 83) plus
the END|NODE stub. Discriminator after the spill: base copy
AT_INDEX_ALLOCATION exist=1, attr copy exist=0.

| mode | next from median1 | rm of median1 |
|---|---|---|
| cached (IA inode in cache) | ok | rc=0 |
| evicted (8000 files created, LRU capped at 4096) | `ERR_PTR(-EIO)` | rc=-1 |

Both failures are exactly the predicted mechanism; `ntfsck -n` clean
after both (failed rm mutates nothing; next is read-only). The LRU
count caps at 4096, so the probe's `>5000` stop never fires — the loop
runs to its 8000 cap; the IA inode was within the first 9 LRU entries,
so it was evicted within the first ~4096 creates, and the failures
themselves confirm it.

## 3. The fix (2 lines, mirroring round 74 fix 2)

```c
/* ntfs_index_rm_node */
icx->ia_ni = ntfs_ia_open(icx, ntfs_icx_base_ni(icx));
/* ntfs_index_next walk-down */
ictx->ia_ni = ntfs_ia_open(ictx, ntfs_icx_base_ni(ictx));
```

`ntfs_icx_base_ni()` returns `ni->ext.base_ntfs_ino` when `NInoAttr(ni)`,
else `ni` itself (a no-op for directory indexes). `icx->idx_ni` itself
is unchanged (`ntfs_ir_truncate` needs the attribute inode — round 74's
note stands).

After the fix, probe_r105a evicted mode: next ok, rm rc=0, ntfsck clean.
Cached mode unchanged.

## 4. The second fix this round found: `ntfs_index_rm` never marked the record dirty

While building the regression test, the remount phase failed: an `rm`
performed after 5000 file creates did not survive a remount — the
separator reappeared (probe_r105b: rm of median2 before the creates
persisted, rm of median1 after them did not; without the creates both
persisted).

Root cause: `ntfs_index_rm` is the low-level remove; its only in-tree
caller that marked the record dirty was the directory wrapper
`ntfs_index_remove()`. Direct callers — the $O quota index, the $O
object-id index (`object_id.c`), the $R reparse index (`reparse.c`) —
got no dirty-mark, so the remove was lost if the record had been flushed
clean since it was last dirtied (a checkpoint during heavy creates).
`ntfs_ie_add` marks dirty internally; `ntfs_index_rm` did not.

Fix (in `ntfs_index_rm`, on the success path only):

```c
if (icx->actx)
    mark_mft_record_dirty(icx->actx->ntfs_ino);
```

The extra mark in `ntfs_index_remove()` is harmless (idempotent).
Confirmed by probe_r105b with the driver fix alone (probe-side marks
removed): both rms persist across remount, successors RID 42 and RID 84
correctly promoted to root separators, no keys lost, ntfsck clean.

## 5. Regression test

`test_quota_o_g39_stale_ia_open` (`core/tests/test_links.c`, after
`test_quota_o_sid_collation`):

- Phase A: spill $O to two real medians (125 SIDs); pin the
  discriminator (base=1, attr=0); save both median keys by walking the
  root (self-calibrating, no hardcoded RIDs).
- Phase B (cached): next from median1 walks into median2's child; rm of
  median2 succeeds. Passes on the unfixed tree too ("safe by luck").
- Phase C (evicted): fresh ctx (`ia_ni` NULL); confirm the IA inode is
  cached, create 5000 files in the root (LRU caps at 4096, the IA inode
  entered it first), assert `ilookup5_nowait` finds no IA inode, then
  next from median1 and rm of median1. Discriminating.
- Phase D: remount; both medians gone entirely (`-ENOENT`), successors
  RID 42/84 are the new root NODE separators, last inserted SID still
  found; ntfsck clean.

Note: `rm_node` replaces the removed separator with its successor and
deletes the successor from the leaf, so the removed key is gone
entirely — it does NOT survive as a leaf data entry (an earlier draft
of phase D asserted the opposite and was corrected by the probe
evidence).

Negative control (fix reverted, test kept): `test_links` 1240 checks,
3 failures, all in the new test and all exactly on the gap —
`ntfs_index_next (evicted)` `ERR_PTR(-EIO)`, `ntfs_index_rm median1
(evicted)` `-1`, plus the knock-on remount failure (the failed rm logs
`ntfs_error`, which takes the volume read-only under
errors=remount-ro, so the RW remount fails). With the fix:
`test_links` 1250 checks, 0 failures.

## 6. Honest limitations

- The dirty-mark fix covers `ntfs_index_rm`'s three success paths
  (rm_node, root inline delete, rm_leaf). The `-EAGAIN` retry path
  still relies on the caller's mark (as `ntfs_index_remove` does).
- No dedicated crash test exercises a G39 rm/next + crash; the
  journaling of $O index rms is the same unjournaled low-level path
  as the round-74 inserts (a separate item, not this round).
- `dir.c:945` (readdir) is unchanged and safe by construction; if a
  non-directory index ever reaches it, `ntfs_icx_base_ni` would be
  the same one-line fix.
