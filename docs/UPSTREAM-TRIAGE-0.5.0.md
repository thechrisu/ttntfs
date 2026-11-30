# Upstream triage: fork 0.4.2 → upstream 0.5.0 (dr-kbadawi/ttntfs)

Triage of every commit between the merge base `f61228f` (upstream 0.4.2)
and upstream main `92cc6267` (release 0.5.0, 2026-11-26). **38 commits.**
The fork is ahead 120 / behind 38 from that base. This is the §5.3 pin
move: the pin stays at Linux v7.1 until this triage's "port" items land.

## Verdicts

- **port** — the fork's code contains the same bug and the fix applies.
  12 items as triaged; all 12 landed in rounds 35–36, 0 remain.
  These were the next rounds' work, in the priority order of
  §"Porting order" below.
- **landed** — ported onto main, CI green. 19 items + 1 landed (partial)
  (`552f962`, round 36; `0e89ccc`, `2f9e578`, `8dc8f08`, round 39).
- **with** — a test/docs companion that rides with its fix commit; ported
  as part of that item, not separately. 10 items as triaged; 0 remain.
  The other 10 were adjudicated: 3 landed with their fixes (`9ef95bf`,
  `84a62a6`, `845c8e0`), 2 landed in round 36 (`552f962` partial,
  `c445b4f`), 3 already-covered in round 37 (`9379a53`, `cba67a4`,
  `74ec94a`), 2 landed in round 39 (`2f9e578`, `8dc8f08`, companions
  of `0e89ccc`).
- **already-covered** — the fork already contains the fix's substance
  (ported 2026-11-26 in the v7.1→v7.3 queue). 3 items as triaged,
  6 now: the 3 adjudicated in round 37 (`9379a53`, `cba67a4`,
  `74ec94a`) join them.
- **needs-work** — a feature or fix that needs a design decision first.
  5 items (macOS 27 items, deferred to §4.3). The 6th was the `0e89ccc`
  safety-policy feature, decided 29 Nov 2026, landed in round 39.
- **queued** — decided and designed, port scheduled for a named round.
  0 items (`0e89ccc` landed in round 39; its companions land in the
  same round's commits 2–3).
- **not-applicable** — upstream app marketing, release mechanics, or
  trivial labels with no driver effect; the fork's `fskit/` stays
  byte-identical to upstream v0.4.2 by stance. 7 items.

## Method

Each commit's patch was read from a local fetch of upstream main
(`git fetch upstream main`, 2026-11-28) and checked against the fork
tree at `fb37640c` (Phase 4 complete). A first pass matched the
changed files and hunks against the fork files; every commit was then
classified by hand from the patch and the fork code at the cited lines.
Coverage check: all 38 commits appear exactly once below.

Note on the fork's test layout: upstream 0.5.0 added a new test
target, `core/tests/test_alloc.c` (commit `4d50b7d`), which never
existed in the fork — the fork's suite has no `alloc` target. Porting
the allocator items means creating that target, adapted to the fork's
harness. Upstream's test files are otherwise the same harness shapes
(`make_image`, `mount_rw`, `RW_OPTS`) as the fork's.

## Porting order (the 12 "port" items, highest first)

1. **Crash/corruption, allocator first.** `4d50b7d` (U13/U14: zone
   search restart + contiguous single run), `085e3eb` + `7dab337`
   (finding 29: zero a hole's new clusters, give back a failed write's
   clusters), `31eac87` (U20: roll back an allocation whose mapping
   pairs fail — after finding 29, whose `api.c` it builds on).
2. **Full-volume handling.** `dbde2ff` (finding 26: ENOSPC, not EPERM
   / remount-ro), `bfd3eb1` (finding 28: freed MFT records on a full
   volume), `b17eabb` (finding 27: failed create must evict its
   attribute inodes or the next file given the record is corrupted).
3. **Compressed writes.** `cb9995b` (U18/finding 30: write a block to
   every run), `ab78590` (U21/finding 32: keep the block when its
   rewrite fails), `d437eed` (U22: swap runs in one mapping-pairs
   update). All three touch `core/ntfs/compress.c`, which the fork's
   Phase 3 compressed-write journal code also touches (`do_write`
   hook) — adapt, do not apply blindly; the journal carrier snapshots
   sizes/pairs/runlist at begin, so a change to how runs are swapped
   must keep the staged undo consistent.
4. **Mount/unmount.** `4523d27` (finding 33/U23: write nothing to a
   read-only volume at unmount; persist the dirty flag while errors
   are set — the fork already has the `0e4c83990541` clear-guard in
   `ntfs_sync_fs`, the set-on-errors half and the teardown half are
   the gap), `3b43db9` (finding 34: stay read-only when discarding
   hibernation fails — the fork restores the errors flag but never
   switches the volume back itself).

## Table

| commit | subject | verdict | note |
|---|---|---|---|
| `dbde2ff` | fix: report a full volume as ENOSPC and keep it writable (finding 26) | **landed** | U10: `ntfs_enlarge_attribute()` drops `-ENOSPC` to `-1` → EPERM on create; fork `core/vfs/inode.c` still has it. U11: `ntfs_error()` on MFT bitmap/data allocation failure remounts the volume read-only; fork `core/ntfs/mft.c:1338,1770` still calls it — and a third site the first port pass missed: `ntfs_mft_record_alloc()`'s caller of `ntfs_mft_data_extend_allocation_nolock()` also reports `-ENOSPC` via `ntfs_error()` (caught by `test_enospc_names`'s mft variant, 2026-11-28: volume went read-only, ro_reason 7; upstream guards it with `if (err != -ENOSPC)`). Backport of upstream `5cd6692db272` + the ENOSPC bypass. Test `test_enospc_names` in `core/tests/test_faults.c`. Landed on main in round 36 (commit 53b4703d3174). |
| `b17eabb` | fix: stop a failed create from losing the next file given its record (finding 27) | **landed** | U12: a failed `__ntfs_create` leaves `$EA`/`$EA_INFORMATION`/`$SECURITY_DESCRIPTOR`/`$DATA` attribute inodes cached, holding a reference on the freed record; the next sync writes the freed copy over the next file given the record. Fork `core/vfs/namei.c` `err_out` (line 860) has the journal abort + rollbacks but no eviction block. The eviction goes after `ntfs_delete_reparse_index(ni)`, before `ntfs_mft_record_free`. Test in `core/tests/test_faults.c`. Landed on main in round 36 (commit fc3d76cbed84). |
| `9379a53` | test, docs: rebuild finding 26's test on genuinely full volumes | **already-covered** | Adjudicated round 37: the test rebuild is already in — the fork's `enospc_names()` is byte-identical to upstream's rebuilt version (copied verbatim from upstream main `92cc626` with the finding-26 port, round 36; test_faults 423/0, with the rebuilt table numbers: 277 names at the index wall, 11 at the $MFT wall). The `mft.c` 2^32-limit comment is identical too. The U11/Finding-26 ledger hunks have no fork counterpart (the fork's BUGS table covers U1–U9 only), and the TESTING.md hunk does not apply (the fork's faults count is 423, fork-specific). Still open, recorded here: a new folder on a disk with no free cluster still sets the volume read-only, through `ntfs_ir_make_space()` reporting a failed `ntfs_ir_reparent()` via `ntfs_error()` — on purpose, until upstream `0bb508fb` (PR #8) resizes first. The commit's allocator note is moot for the fork: it has `18d4d2a3ce75` (U13/U14, round 36). |
| `bfd3eb1` | fix: give out freed MFT records on a full volume (finding 28) | **landed** | `ntfs_mft_bitmap_find_and_alloc_free_rec_nolock()` does not reuse records freed earlier in the same pass; fork `core/ntfs/mft.c` has no `mft_end` handling. Test in `core/tests/test_faults.c`. Landed on main in round 36 (commit fc3d76cbed84). |
| `4d50b7d` | fix: backport upstream's two cluster allocator fixes (U13, U14) | **landed** | U13: restart the zone search (pass, zone end, `has_guess`) when the allocation hint fails — fork `core/ntfs/lcnalloc.c` keeps the stale state and can fail `-ENOSPC` with clusters free (846 names on a 2 MB root vs 1076 with the fix). U14: a contiguous request gets a single run, not a second one from the zone position. Backports of mainline `18d4d2a3ce75` + `b05a67615b98`. New test target `core/tests/test_alloc.c` (810 lines) — does not exist in the fork; create it. Landed on main in round 36 (commit 8966cbf01498). |
| `2254d30` | fix: bound the cluster bitmap scan to the volume (U15) | **already-covered** | Ported 2026-11-26 (round 10, with `fea9e4488f38`): fork `core/ntfs/lcnalloc.c:316` clamps `i_size`, `core/ntfs/runlist.c:914` rejects `lcn >= nr_clusters`. |
| `70e4666` | fix: count only the clusters actually freed (U16) | **already-covered** | Ported 2026-11-26: fork `core/ntfs/lcnalloc.c:66` only adds a run to `nr_freed` on success. Upstream's discriminating test (`test_free_with_unreadable_bitmap`) was not ported — the triage note records no public-harness route to it; porting it is a follow-up, not a gap in the fix. |
| `07a869a` | fix: do not count a failed rollback as freed clusters (U17) | **already-covered** | Ported 2026-11-26: fork `core/ntfs/lcnalloc.c:1069` decrements only when the rollback succeeded. No test reaches it (upstream says so too). |
| `cba67a4` | test: U11 is in; say what the names wall did before it | **already-covered** | Adjudicated round 37: the fork's `test_alloc.c` names-wall comment already has the new wording verbatim ("before U11, in finding 26, that failure also set the volume read-only") — it landed with the U13/U14 backport, round 36. |
| `085e3eb` | fix: zero a hole's new clusters around a write into it (finding 29) | **landed** | A write into a hole reads back a deleted file's data: `alloc_range()` fills the hole with new clusters but never zeroes the edges the write does not cover. Adds `zero_cluster()` + `zero_new_edges()` in `core/vfs/api.c`, exports `ntfs_vfs_map_vcn()` from `core/vfs/aops.c` (`static` in the fork). Tests in `core/tests/test_geometry.c`. Landed on branch `upstream-0.5.0-prep` (stream F). |
| `cb9995b` | fix: write a compression block to every run it was given (U18, finding 30) | **landed** | `ntfs_write_cb()` writes a block in one bio from the first allocated cluster, so a block spanning two runs is written short. Adds `ntfs_write_cb_runs()` in `core/ntfs/compress.c`. Fork has `cb_is_allocated()` and the `eb67671cd814` ordering fix but no per-run writer. Tests in `core/tests/test_compress.c`. Landed on branch `upstream-0.5.0-prep` (stream F). Fork adaptation: the fork already punches the old block last, so the new runs are collected in a run list of the block's own (U21's `new_rl` shape) and written from there, not merged into the attribute's run list before the punch. |
| `7dab337` | fix: give back a failed write's clusters in holes (finding 29) | **landed** | A failed write into a hole leaks the clusters `alloc_range()` took; the hole reads back the deleted file's data on the same mount. Builds on `085e3eb`'s `api.c` shape — port after it. Tests in `core/tests/test_geometry.c` + `core/tests/test_faults.c`. |
| `31eac87` | fix: roll back a cluster allocation whose mapping pairs fail (U20) | **landed** | `ntfs_attr_map_cluster()` leaks the allocation when the mapping-pairs update fails. Backport of mainline `91709ba5d6d7`. Note the U14 interaction, recorded in the patch: without U14 the allocator can return a second run after the reported one, so the rollback frees `alloc_count` (all runs), not just the reported run — port U13/U14 first. Builds on finding 29's `api.c` comment shape — port after `085e3eb`. Test in `core/tests/test_faults.c`. |
| `9ef95bf` | test: let the U20 case remount read-only (finding 33) | **landed** | Test companion of U20. Landed on branch `upstream-0.5.0-prep` (stream F) with finding 33: `mount_rw_or_ro()` in `core/tests/test_faults.c`, and the torn-volume check reworked — finding 33 rewrites $Volume's record whole at unmount, so the check now pins dirty + whole + ntfsck-clean instead of torn-survives. |
| `552f962` | docs, test: say what U18 and U13 changed where notes still said otherwise | **landed (partial)** | Docs/test companion of U18 + U13. Adjudicated round 36: only the test_compress.c fill comment needed porting (landed on main as its own commit); the test_alloc.c header already said U18 (already-covered); the TESTING.md faults count is fork-specific (423, already correct — upstream's 417 not applicable); the UPSTREAM-BUGS.md item is covered by the fork's Finding 30 FIXED section. |
| `ab78590` | fix: keep a compressed block when its rewrite fails (U21, finding 32) | **landed** | A failed rewrite of a compressed block loses the old block: `ntfs_write_cb_runs()` takes the run list instead of the attribute, so the old clusters are not the fallback. Reworks `cb9995b`'s helper signature — port after U18. Tests in `core/tests/test_compress.c` (12 checks fail without it). Landed on branch `upstream-0.5.0-prep` (stream F). Fork: the code halves were already in place (punch-last order via `eb67671cd814`, the run list of the block's own via U18, the page handling in `ntfs_compress_write`'s release path), so this commit lands the tests + the Finding 32 docs + `PORT:` comments; the behaviour is proven by reverting each half in a scratch copy (order revert: 12 failures in the two tests; page revert: 4). |
| `d437eed` | fix: swap a compressed block's runs in one mapping-pairs update (U22) | **landed** | Punch-then-merge writes the mapping pairs twice; a failure between them leaves a hole where the block was (reads back zeroes, and the next mapping-pairs write puts the hole on disk). Adds `ntfs_write_cb_swap()` — swap in memory, write once, restore from a copy on failure. Same shape as mainline's `ntfs_attr_map_cluster()` since `91709ba5d6d7` (U20). Port after U18/U21. Tests in `core/tests/test_compress.c` (12 checks fail without it). Landed on branch `upstream-0.5.0-prep` (stream F). Fork: the call sites are hand-applied to the fork's workspace/`outbuf` shape; the U7 zero-block punch goes through the swap too, and a compressed named stream is refused before anything is allocated. The fork's unmount sync (teardown calls `sync_filesystem()` unconditionally) matches the doc text; the read-only-sync issue itself is finding 33, not fixed here. |
| `74ec94a` | test: accept a read-only remount after a failed U22 rewrite | **already-covered** | Adjudicated round 37: the fork's `mount_scratch_ro()` + the `r->read_only` gate in `rewrite_refused()` cover the same three update_fails cases (test_compress 847/0). The fork's helper is stricter than upstream's `mount_scratch_after()`: it requires the remount to come up read-only (pinning finding 33) rather than merely accepting it when the reason is dirty alone, so upstream's `ro_reason == NTFS_RO_DIRTY` check has no counterpart to port. |
| `c445b4f` | test: say what U13 changed in fill_volume()'s comment | **landed** | Test-comment companion of U13. Ported round 36 as its own commit on main: fill_volume()'s comment now says what U13 changed. |
| `4523d27` | fix: write nothing to a read-only volume at unmount (finding 33, U23) | **landed** | Two halves. (a) Teardown: unmount of a read-only volume clears `VOLUME_IS_DIRTY`, so Windows never runs chkdsk on it; the fix writes nothing once teardown begins (`core/vfs/super_glue.c`, `platform/src/inode.c` evict change). Fork has neither. (b) Sync: mainline no longer clears the flag in a sync at all and persists it while errors are set; the fork already has the clear-guard (`0e4c83990541`, `core/ntfs/super.c:2003`) — the set-on-errors half is the gap. Tests in `core/tests/test_mount.c` (691 lines). Landed on branch `upstream-0.5.0-prep` (stream F). Fork: teardown adapted — skip the platform sync on a read-only super block (it does not return early, unlike Linux's), re-test read-only after the sync, `ntfs_glue_stop_writes()` writes $Volume's record alone and sets shutdown; plus a journal adaptation the upstream patch has no counterpart for: `ntfs_journal_notify_flushed()` retires nothing once the volume is shut down or read-only, or the $Volume write itself would append a DeleteDirtyClusters record to the log. |
| `3b43db9` | fix: stay read-only when discarding hibernation fails (finding 34) | **landed** | On `ntfs_glue_zero_hiberfil()` failure the fork restores the errors flag and relies on "the decision below" to keep the volume read-only — but that decision does not switch it back itself, so the volume can go read-write while still hibernated. Fix: set the errors flag back *and* the volume read-only. `core/vfs/super_glue.c`. Tests in `core/tests/test_mount.c`. Landed on branch `upstream-0.5.0-prep` (stream F): `sb->s_flags |= SB_RDONLY` on the zeroing failure, `test_failed_discard_stays_read_only` (mount 226 → 266 checks; 11 failures without the fix, exactly as documented). The patch's "12 device writes" after the refused write is 16 in the fork, measured. The fork's BUGS table covers U1–U9 only, so the U23-row hunk has no fork counterpart; the TESTING.md count was hand-set to the measured 266. |
| `0e89ccc` | core+app: Mount Read-Write Anyway for a disk marked dirty | **landed** | New mount flag: clear `VOLUME_IS_DIRTY` and mount read-write when that flag is the one thing keeping the volume read-only, on an explicit user override. This is a safety-policy change, not a bug fix: writing before chkdsk can make existing damage worse, and clearing the flag stops Windows checking the volume. Decided by the user 29 Nov 2026 (21:51 GMT): port it. Design recorded in `docs/CLEAR-DIRTY-DESIGN.md` (replay before clearing, the dirty flag checked last, cleared in memory only and written only once read-write; every upstream premise verified against the fork's code at `aaf78148`). Landed in round 39 as the first of three commits (`2f9e578` and `8dc8f08` followed in the same round). Swift UI + `core/vfs/super_glue.c` + `core/include/ntfscore.h`. |
| `84a62a6` | docs: record what stays open after findings 33 and 34 | **landed** | Docs companion of findings 33 + 34. Landed on branch `upstream-0.5.0-prep` (stream F) with finding 34: the "writes after an error" item now records the user's 2026-11-26 decision to leave it as in 0.4.2 on purpose (with the `test_write_fail_midtransfer` evidence), the inode-cache shrink bullet names `NTFS_INODE_CACHE_MAX`, and three still-open items are added — the shrink deadlock (measured on main, deferred after 0.5.0 per the user's 2026-11-26 decision) and, under finding 34, the un-withdrawn discard request and the menu offering the discard where it cannot succeed. |
| `845c8e0` | docs: what finding 33 changed for the notes about U22 | **landed** | Docs companion of finding 33 + U22. Landed on branch `upstream-0.5.0-prep` (stream F) with finding 33: the `ntfs_write_cb_swap()` comment, the Finding 32 section (12 checks on its own, 7 with finding 33 in), and the still-open unmount-sync item, now fixed as finding 33. The fork's BUGS table covers U1–U9 only, so no U22 row to update; the fork's TESTING.md never had the superseded unmount-writes trap paragraph, so nothing to remove there. The U22 tests' remount itself is fixed in `core/tests/test_compress.c` (`mount_scratch_ro()`), which has no upstream counterpart. |
| `2f9e578` | test: skip the override's cases when there is no fixture | **landed** | Test companion of the RW-anyway override. Landed in round 39 as the second of three commits: `have_fixture("empty.img")` guards the three fixture-preparing tests, so they skip (like every other fixture test) when CI runs ctest before building the fixtures, instead of failing with `!"prepare the fixture"`. Commit 1's CI run failed on exactly this: 8 failures, all in `test_mount`. |
| `28ce712` | app: one quiet request for a GitHub star, and a link in Settings | **not-applicable** | Upstream app marketing; no driver effect. |
| `152f2cf` | site, README: a Star on GitHub button, and one line asking for a star | **not-applicable** | Upstream site marketing; no driver effect. |
| `c067d86` | repo: a social preview card, drawn from the app icon | **not-applicable** | Upstream repo marketing; no driver effect. |
| `60086c0` | fix: let the app turn the extension on itself on macOS 27 | **needs-work** | macOS 27 system-extension enabling. The fork targets macOS 26 (§4.3 covers below-26, not 27). Deferred to §4.3 macOS-version work; not a driver fix. |
| `681b049` | fix: keep the menu's enable state current after a change in System Settings | **needs-work** | macOS 27 enabling follow-up. Deferred to §4.3. |
| `34c3020` | fix: say plainly when the module list has an unknown format | **needs-work** | macOS 27 enabling follow-up. Deferred to §4.3. |
| `cf18a3d` | test: pin the macOS 27 enabling rules with unit tests | **needs-work** | macOS 27 enabling tests. Deferred to §4.3. |
| `c28f86c` | app: a once-a-day check for new versions, with a switch to turn it off | **not-applicable** | Upstream app feature; no driver effect. The fork does not ship an update channel. |
| `faa4bfa` | docs: test counts for 0.5.0 | **not-applicable** | Upstream release bookkeeping. |
| `99f49fd` | docs, site: macOS 27 tries the app's own route first | **needs-work** | macOS 27 enabling docs. Deferred to §4.3. |
| `8dc8f08` | app: a label that fits for the dirty-disk action | **landed** | Label companion of the RW-anyway override. Landed in round 39 as the third of three commits: "Mount Read-Write Anyway" → "Mount R/W Anyway" in the menu button, the reason-3 text, and the docs (PORTING, TESTING, UPSTREAM-BUGS), with the MountStatusTests assertion following the reason text. One fork-only follow-on in the same commit: the clear-dirty section comment in `core/tests/test_mount.c` quoted the old button label, so it now quotes the new one. |
| `63a05c3` | app: no ellipsis in button labels | **not-applicable** | Upstream UI polish; no driver effect. |
| `92cc626` | release: 0.5.0 | **not-applicable** | Upstream release mechanics; the fork versions separately. |

## What the pin move needs

The 12 "port" items, in the order above. The 3 "already-covered"
items need nothing. The 5 "needs-work" items need decisions/designs
(the macOS 27 items belong to §4.3). The 7 "not-applicable" items are
dropped. When the 12 land, the fork has absorbed the whole 0.5.0
delta and the merge is done.
Status 2026-11-29 (round 39): the 12 have landed (rounds 35–36);
`0e89ccc` landed in round 39 (commit 1 of 3), its design is recorded
in `docs/CLEAR-DIRTY-DESIGN.md`, and `2f9e578` landed as commit 2 of 3
and `8dc8f08` as commit 3 of 3, closing the round.
Tally over 38: 19 landed + 1 landed (partial), 6 already-covered,
5 needs-work, 7 not-applicable, 0 port, 0 with, 0 queued.
Note: this does not move the Linux pin in `upstream/UPSTREAM.md` —
the pin tracks torvalds/linux `fs/ntfs`, and this delta is the
maintainer's own findings on top of v0.4.2, not Linux drift. The pin
stays at v7.1 until the Linux drift is triaged separately.
