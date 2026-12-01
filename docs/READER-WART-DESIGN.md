# Reader wart: first-page torn tail (sweep B7)

JOURNAL-DESIGN.md §3.7, noted round 18 (2026-11-26), fixed round B7
(2026-12-01). Scope: the logfile reader only (`core/logfile/`).

## The wart

When the tail scan (`lfs_tail_scan`, `core/logfile/logfile_pages.c`)
stops at its very first page — a torn page the restart area points at —
`last_lsn` stays at the restart area's value and the walk fails
`-EINVAL` instead of truncating the log at that page. The log is still
safe (nothing is replayed from an untrusted tail), but the failure mode
is a refusal rather than a clean truncation.

Reproducer (new test `test_reader_wart_first_page_torn`, confirmed
2026-12-01 on the unfixed tree, 4 failures): a v1 log whose restart
area points AT the last record, that record's page torn, no tail copy
for the page. Walk fails `-EINVAL`, `last_lsn` is the torn record
(`0x20a08`, not the previous record `0x20837`), replay fails `-EINVAL`
with `needs_chkdsk`. The existing `test_tail_copy_and_torn` does NOT
cover this: its restart area lags the torn page, so the scan validates
the earlier pages and `last_lsn` is already correct.

## Why the scan, not the walk

The scan is the only place that knows nothing valid exists past the
torn page: its H4 probe already proves the page after the torn transfer
carries no subsequent sequence. Every consumer bounds itself by
`last_lsn` — the walk (`lfs_next_lsn` stops when the next LSN leaves
`[oldest, last]`), the replay's analysis/redo/undo passes
(`lfs_lsn_in_file`), and the writer reopen (`w->last_lsn`). A truthful
`last_lsn` fixes all of them at once. The writer already assumes this:
its open comment reads "The partial page is unreadable: the scan
already truncated the log before it, so start it fresh"
(`logfile_write.c`, cursor positioning) — the scan simply did not do it
on a first-page stop.

## The fix

In `lfs_tail_scan`, after the H4 probe passes (no `-EINVAL`), when the
scan stopped on its first iteration (`pages_seen == 0`) and the stopped
page is the page holding `current_lsn`
(`stop_cur == (lfs_lsn_to_vbo(log, log->current_lsn) & ~page_mask)`),
walk backward from that page to find the last confirmed record end:

- Each candidate page must read clean (fixups intact), be `RCRD`, and
  carry the sequence expected at its position: the torn page's
  `expected_seq`, or `expected_seq - 1` across the `first_page` wrap.
- It must carry a record end (`LFS_PAGE_LOG_RECORD_END`); its
  `PG_LAST_END_LSN` is the truncation point `P`, which must satisfy
  `oldest_lsn <= P < current_lsn`.
- Step back past pages with no record end (a spanning record's middle
  pages) and past torn pages; bound the walk by `max_pages`.
- Find `P`'s data length by chaining record headers on its page from
  `data_off` (each next record at `LF_ALIGN8(off + header_len +
  data_len)`; the record whose computed LSN equals `PG_LAST_END_LSN`
  is `P`; its header's `LR_THIS_LSN` must match, and the chain must
  land exactly on it — otherwise the page is incoherent and the walk
  steps back further).
- Set `log->last_lsn = P` and correct `RA_LAST_LSN_DATA_LENGTH` in the
  in-memory restart area (`log->ra`) to `P`'s data length, so the
  restart area stays self-consistent for the writer's sync and for
  Windows (the writer copies `log->ra` at open, after the scan).

Untouched, deliberately: `next_page` stays the torn page and
`reuse_tail` stays as the restart area set it (the writer starts that
page fresh — already handled); `seq_num` stays the torn page's sequence
(the writer appends on that page with that sequence);
`current_lsn` stays the restart area's claim (only `last_lsn` bounds
the readable range; no consumer bounds by `current_lsn` — verified
during implementation). The H4 probe is unchanged and still runs
first: if a page after the torn transfer is subsequent, the scan fails
`-EINVAL` as before — real corruption is still a refusal.

If the backward walk finds no valid truncation point (no record end on
any validated page, or `P` outside `[oldest, current_lsn)`), the fix
does nothing: `last_lsn` stays at the restart area's value and the
walk fails `-EINVAL` exactly as today. The fix only converts a refusal
into a truncation when it can prove a valid truncation point.

## What it must not do

- Never silently truncate past a torn page in the MIDDLE of the walk
  range: the fix triggers only on a first-iteration stop, where the
  scan confirmed nothing past the restart area.
- Never use a tail copy for the backward step: the forward scan is the
  only place tail copies are validated (sequence + end checks); the
  backward step reads raw pages and steps past torn ones instead.
  Stepping back is always safe (an older consistent state), just more
  lossy.
- Never change v1/v2 handling: the page fields used
  (`PG_LAST_END_LSN`, `PG_FLAGS`, fixups) are version-independent.

## Tests

- `test_reader_wart_first_page_torn` (new): walk returns 0 with
  `last_lsn` the previous record and 5 records; replay returns 0 with
  `needs_chkdsk` false; writer reopen appends after the truncated
  point on the torn page started fresh, and a reopened walk shows 6
  records ending at the new record. Negative control: the unfixed tree
  fails the walk, `last_lsn`, replay and `needs_chkdsk` checks (4
  failures, confirmed 2026-12-01).
- Spanning-record variant (same test file):
  `test_reader_wart_first_page_torn_spanning` — the page before the torn
  page carries no record end, so the truncation steps back two pages.
  Negative control on the unfixed tree: 6 failures across the two B7
  tests (walk `-EINVAL`, wrong `last_lsn`, replay `-EINVAL`,
  `needs_chkdsk` in the basic test; walk `-EINVAL`, wrong `last_lsn`
  in the spanning test).
