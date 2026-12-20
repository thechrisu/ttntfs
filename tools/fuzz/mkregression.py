#!/usr/bin/env python3
"""Build fuzz regression images for the §5.2 leaks (GAPS.md §5.2).

    tools/fuzz/mkregression.py SEED.img OUT.img [MODE]

MODE "secure" (default): zeroes the "FILE" magic of MFT record 9
($Secure), which is loaded after $Volume, so the mount reads the
volume label and then fails. Regression for the volume-label leak:
ntfs_fill_super() freed the volume with a bare kfree(vol) and the
label leaked (43 bytes per mount attempt).

MODE "logfile-runs": corrupts $LogFile's $DATA run list so the first
pair decodes (allocating the run list) and the next pair is malformed
(header 0x10: zero length). Regression for the run-list leak:
decode_runs() left the half-built list behind on error, and
ntfs_image_parse() never freed the $MFT runs when a later step failed
(192 bytes per mount attempt). ntfs_image_open() also leaked its fd
on a failed parse; same fix, same commit.

MODE "boot-cpr": sets the boot sector's clusters-per-MFT-record byte
to -56. Regression for the shift-overflow UB: ntfs_image_parse()
computed 1u << -cpr with cpr = -56 -- undefined behaviour, caught by
UBSan on the first 600 s fuzz run. The driver's parse_ntfs_boot_sector
has the same unguarded shift (plus a zero sectors-per-cluster path
that wraps ffs(0) - 1 into a huge shift); both are fixed in the same
commit, and the driver's copy is reachable on a read-only mount, where
$LogFile replay does not run first.

MODE "attrdef-size": sets $AttrDef's $DATA data_size to 1073744397,
the exact value from the scheduled Fuzz run 49138553082 OOM (13 Dec
2026). Regression for the unbounded attrdef allocation:
load_and_init_attrdef() trusted the on-disk size up to 2 GiB - 1 and
kvzalloc'd it at mount, so this image mounted with a ~1 GiB $AttrDef
of zero pages instead of being refused. The fix caps $AttrDef at 1 MiB.

MODE "index-noalloc": retypes the root directory's $INDEX_ALLOCATION
attribute as $BITMAP, leaving a large index (child-node entry in the
$INDEX_ROOT) with no allocation attribute. Regression for the mount
deadlock from the scheduled Fuzz run 50605354235 timeout (20 Dec
2026): ntfs_read_locked_index_inode()'s no-allocation path never set
ni->type, so the hibernation lookup's descent read the index folio
through the resident fill, which re-took the base mrec_lock the
lookup already held. Before the fix this image hangs the mount;
after it, the lookup fails cleanly on a zero-filled index block and
the mount is refused.

Run the fuzzer binary (ASan+LSan) over the output with -runs=1: before
the fix it reports a leak, after the fix it exits clean. The plain
standalone runner cannot see the leak (no sanitizer); the CI fuzz job
runs these. (index-noalloc is the exception: the standalone runner
sees the hang directly, as a timeout.)
"""
import struct
import sys


def load_seed(seed_path):
    with open(seed_path, "rb") as f:
        data = bytearray(f.read())
    if len(data) < 512 or data[3:11] != b"NTFS    ":
        raise ValueError(f"{seed_path}: not an NTFS image")
    bps = struct.unpack_from("<H", data, 11)[0]
    spc = data[13]
    mft_lcn = struct.unpack_from("<Q", data, 48)[0]
    rec_size_byte = struct.unpack_from("<b", data, 64)[0]
    if rec_size_byte < 0:
        rec_size = 1 << (-rec_size_byte)
    else:
        rec_size = rec_size_byte * bps * spc
    mft_off = mft_lcn * spc * bps
    return data, mft_off, rec_size


def make_secure(data, mft_off, rec_size):
    secure_off = mft_off + 9 * rec_size
    if data[secure_off:secure_off + 4] != b"FILE":
        raise ValueError("record 9 is not a FILE record")
    # $Secure (record 9) unreadable: mount reads the label from $Volume
    # (record 3) and then fails loading $Secure.
    data[secure_off:secure_off + 4] = b"\x00\x00\x00\x00"
    return "$Secure record magic zeroed"


def make_logfile_runs(data, mft_off, rec_size):
    rec_off = mft_off + 2 * rec_size
    rec = data[rec_off:rec_off + rec_size]
    if rec[:4] != b"FILE":
        raise ValueError("record 2 is not a FILE record")
    o = struct.unpack_from("<H", rec, 0x14)[0]
    while o + 8 <= rec_size:
        typ, ln = struct.unpack_from("<II", rec, o)
        if typ == 0xFFFFFFFF:
            raise ValueError("no $DATA attribute in record 2")
        if typ == 0x80 and rec[o + 8]:  # non-resident $DATA
            mpo = struct.unpack_from("<H", rec, o + 0x20)[0]
            p = o + mpo
            # Walk the pairs to the 0x00 terminator, then break it:
            # 0x10 is a header with zero length, which decode_runs
            # rejects -- but only after the first pair allocated.
            while p < o + ln:
                h = rec[p]
                if h == 0:
                    data[rec_off + p] = 0x10
                    return "$LogFile run-list terminator replaced with a zero-length pair"
                ls, os = h & 0xF, h >> 4
                p += 1 + ls + os
            raise ValueError("$DATA run list has no terminator")
        o += ln
    raise ValueError("record 2 attribute walk ran off the end")


def make_boot_cpr(data, mft_off, rec_size):
    # Clusters-per-MFT-record byte at boot sector offset 0x40. -56 makes
    # ntfs_image_parse() shift 1u << 56 (undefined behaviour); the fix
    # rejects anything below -16 before shifting.
    if data[0x40] == 0xC8:
        raise ValueError("seed already has cpr -56")
    data[0x40] = 0xC8  # -56
    return "boot sector clusters-per-MFT-record set to -56"


def make_attrdef_size(data, mft_off, rec_size):
    # $AttrDef $DATA data_size set to 1073744397, the exact value from
    # the scheduled Fuzz run 49138553082 OOM (13 Dec 2026). Regression
    # for the unbounded attrdef allocation: load_and_init_attrdef()
    # used to trust the on-disk size up to 2 GiB - 1 and kvzalloc it
    # at mount, so this image mounted with a ~1 GiB $AttrDef of zero
    # pages (peak RSS ~1.5 GB) instead of being refused. The fix caps
    # $AttrDef at 1 MiB, so the mount must now fail cleanly. The
    # allocated/initialized sizes are left alone (the clusters are
    # still allocated); only the claimed data size is absurd.
    rec_off = mft_off + 4 * rec_size
    rec = data[rec_off:rec_off + rec_size]
    if rec[:4] != b"FILE":
        raise ValueError("record 4 is not a FILE record")
    o = struct.unpack_from("<H", rec, 0x14)[0]
    while o + 8 <= rec_size:
        typ, ln = struct.unpack_from("<II", rec, o)
        if typ == 0xFFFFFFFF:
            raise ValueError("no $DATA attribute in record 4")
        if typ == 0x80 and rec[o + 8]:  # non-resident $DATA
            old = struct.unpack_from("<Q", rec, o + 0x30)[0]
            # The patched fields must not sit on a sector-boundary
            # pair (the last 2 bytes of a 512-byte sector), where the
            # USA fixup would overwrite them on load.
            for f in (0x30, 0x38):
                if (o + f) % 512 >= 504:
                    raise ValueError("$DATA size field on a USA boundary")
            struct.pack_into("<Q", data, rec_off + o + 0x30, 1073744397)
            struct.pack_into("<Q", data, rec_off + o + 0x38, 1073744397)
            return ("$AttrDef $DATA data_size %d -> 1073744397" % old)
        o += ln
    raise ValueError("record 4 attribute walk ran off the end")


def make_index_noalloc(data, mft_off, rec_size):
    # Root directory (record 5): retype $INDEX_ALLOCATION (0xa0) as
    # $BITMAP (0xb0). The seed's $INDEX_ROOT already carries the
    # large-index flag and a child-node END entry, so a lookup
    # descends into an allocation that no longer exists -- the exact
    # layout of the run 50605354235 timeout input, whose root record
    # held two $BITMAP attributes and no $INDEX_ALLOCATION.
    rec_off = mft_off + 5 * rec_size
    rec = data[rec_off:rec_off + rec_size]
    if rec[:4] != b"FILE":
        raise ValueError("record 5 is not a FILE record")
    o = struct.unpack_from("<H", rec, 0x14)[0]
    while o + 8 <= rec_size:
        typ, ln = struct.unpack_from("<II", rec, o)
        if typ == 0xFFFFFFFF:
            raise ValueError("no $INDEX_ALLOCATION attribute in record 5")
        if typ == 0xA0:
            if o % 512 >= 508:
                raise ValueError("$INDEX_ALLOCATION type on a USA boundary")
            struct.pack_into("<I", data, rec_off + o, 0xB0)
            return "root $INDEX_ALLOCATION retyped as $BITMAP"
        o += ln
    raise ValueError("record 5 attribute walk ran off the end")


MODES = {"secure": make_secure, "logfile-runs": make_logfile_runs, "boot-cpr": make_boot_cpr, "attrdef-size": make_attrdef_size, "index-noalloc": make_index_noalloc}


def main():
    if len(sys.argv) not in (3, 4):
        print(__doc__)
        return 2
    seed_path, out_path = sys.argv[1], sys.argv[2]
    mode = sys.argv[3] if len(sys.argv) == 4 else "secure"
    if mode not in MODES:
        print(f"unknown mode {mode!r}, want one of {sorted(MODES)}", file=sys.stderr)
        return 2
    try:
        data, mft_off, rec_size = load_seed(seed_path)
        note = MODES[mode](data, mft_off, rec_size)
    except ValueError as e:
        print(str(e), file=sys.stderr)
        return 1
    with open(out_path, "wb") as f:
        f.write(data)
    print(f"{out_path}: {note} (MFT at {mft_off}, record size {rec_size})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
