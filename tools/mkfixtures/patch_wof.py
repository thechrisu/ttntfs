#!/usr/bin/env python3
"""Byte-patch a $REPARSE_POINT attribute into an existing file MFT record,
turning an ordinary file into what Windows leaves on disk for a WOF
(Windows Overlay Filter) system-compressed file.

Why this exists: Windows compresses a file with compact.exe /WOF by adding
a REPARSE_TAG_WOF (0x80000017) reparse point whose 16-byte payload names
the provider (FILE) and the compression format, setting SPARSE |
REPARSE_POINT in $STANDARD_INFORMATION, and leaving the unnamed $DATA a
sparse non-resident stream that holds no data (the chunks live in the
named "WofCompressedData" stream). Nothing on macOS can create one, and
this driver deliberately does not write WOF files. To test the read path
without a Windows round trip, this script turns a driver-made sparse file
into one of those records, byte for byte: it inserts the resident
$REPARSE_POINT in attribute order, sets FILE_ATTR_SPARSE_FILE |
FILE_ATTR_REPARSE_POINT in $STANDARD_INFORMATION, in the record's
$FILE_NAME and in the parent's index entry, puts the tag in the
$FILE_NAME union, and redoes the update-sequence fixups. ntfsinfo
decodes the result and ntfsprogs-plus ntfsck passes it. It does NOT add
the $Extend/$Reparse index entry, which ntfsck does not cross-check,
and it does NOT create the WofCompressedData stream: the detection step
this fixture serves refuses the read before any chunk is looked at, so
the stream is out of scope until the decompressor lands.

With a fifth argument LOGICAL it also creates the WofCompressedData
stream (the decompressor step, round 47): the test driver wrote the
stream bytes (chunk table + chunks) into the file's unnamed $DATA
through the public API, so the unnamed $DATA's data_size is the stream
length and its runlist is the stream's clusters. add_wof_stream()
re-homes those clusters into a new named $DATA attribute -- same
runlist and sizes, verbatim -- and restores the unnamed $DATA as a
sparse hole of LOGICAL bytes. No cluster allocation happens here and
$Bitmap is untouched: the clusters were already allocated and stay
allocated, just under a different attribute. Creating a named $DATA
stream from the test needs ntfs_attr_add(), which lives in
core/ntfs/inode.h, and tests cannot include that header (its struct
ntfs_attr / ntfs_getattr collide with the public ones in ntfscore.h),
so the patcher owns this half of the fixture.

With PROVIDER = resident it creates the same stream as a RESIDENT
named $DATA attribute instead (the resident step, round 48): the
stream bytes come from STREAMFILE (a sixth argument), NOT from the
unnamed $DATA, so the test must NOT write them into the file -- it
only creates the file, makes it sparse and truncates it to LOGICAL
(a hole). add_wof_stream_resident() inserts the resident attribute
(value = the stream bytes) in attribute order and leaves the
unnamed $DATA alone: it is already the sparse hole the reparse
point needs. No cluster is allocated or freed and $Bitmap is
untouched, because the stream never lived in a cluster. A resident
stream must fit the record's free space: a 2-chunk file cannot
(the smallest 2-chunk XPRESS stream is ~1029 bytes), so resident
fixtures are single-chunk only; the resident chunk-table read path
is therefore untestable here and is covered by inspection (the
lookup idiom is shared with ntfs_read_folio_resident in
core/vfs/aops.c).

core/tests/test_wof.c drives it (test_wof_detection, test_wof_decompress).

Emulates what Windows leaves on disk after `compact /c /exe:XPRESS4K`
(or XPRESS8K / XPRESS16K / LZX): the file record keeps its sparse
non-resident $DATA, gains a resident $REPARSE_POINT (0xC0), and
FILE_ATTR_SPARSE_FILE (0x200) | FILE_ATTR_REPARSE_POINT (0x400) is set
in $STANDARD_INFORMATION and $FILE_NAME (with the tag in the $FILE_NAME
dup-info union). The parent's index entry copy is patched too.

usage: patch_wof.py IMG MFTNO FORMAT [PROVIDER] [LOGICAL]
  FORMAT   = xpress4k | xpress8k | xpress16k | lzx | unknown
             (unknown writes format 99, which no decompressor knows)
  PROVIDER = file | wim   (default file; wim writes provider 1, which
             the FILE-only decompressor must refuse, not misread)
  LOGICAL  = the file's logical size in bytes. If given, also create
             the WofCompressedData stream (see add_wof_stream): the
             unnamed $DATA must currently hold the stream bytes, so
             its data_size is the stream length.
usage (resident): patch_wof.py IMG MFTNO FORMAT resident LOGICAL STREAMFILE
  The WofCompressedData stream is a RESIDENT named $DATA whose value
  is the bytes of STREAMFILE; the unnamed $DATA must already be a
  sparse hole of LOGICAL bytes (the test only creates, sparsifies
  and truncates the file, it never writes the stream bytes).
"""
import struct, sys

IO_REPARSE_TAG_WOF = 0x80000017
FILE_ATTR_SPARSE_FILE   = 0x200
FILE_ATTR_REPARSE_POINT = 0x400
AT_STANDARD_INFORMATION = 0x10
AT_FILE_NAME            = 0x30
AT_DATA                 = 0x80
AT_REPARSE_POINT        = 0xC0
AT_INDEX_ROOT           = 0x90
AT_INDEX_ALLOCATION     = 0xA0
AT_END                  = 0xFFFFFFFF
ATTR_IS_SPARSE          = 0x8000
WOF_STREAM_NAME = "WofCompressedData".encode('utf-16-le')  # 17 units

FORMATS = {'xpress4k': 0, 'lzx': 1, 'xpress8k': 2, 'xpress16k': 3,
           'unknown': 99}
PROVIDERS = {'wim': 1, 'file': 2}


def u16(b, o): return struct.unpack_from('<H', b, o)[0]
def u32(b, o): return struct.unpack_from('<I', b, o)[0]
def u64(b, o): return struct.unpack_from('<Q', b, o)[0]


def fixup_undo(rec, sector=512):
    usa_ofs, usa_cnt = u16(rec, 4), u16(rec, 6)
    usn = rec[usa_ofs:usa_ofs + 2]
    for i in range(1, usa_cnt):
        pos = i * sector - 2
        assert rec[pos:pos + 2] == usn, "fixup mismatch at %d" % pos
        rec[pos:pos + 2] = rec[usa_ofs + 2 * i:usa_ofs + 2 * i + 2]


def fixup_apply(rec, sector=512, bump=True):
    usa_ofs, usa_cnt = u16(rec, 4), u16(rec, 6)
    usn = u16(rec, usa_ofs)
    if bump:
        usn = (usn + 1) & 0xFFFF
        if usn == 0:
            usn = 1
    struct.pack_into('<H', rec, usa_ofs, usn)
    for i in range(1, usa_cnt):
        pos = i * sector - 2
        rec[usa_ofs + 2 * i:usa_ofs + 2 * i + 2] = rec[pos:pos + 2]
        struct.pack_into('<H', rec, pos, usn)


class Vol:
    def __init__(self, path):
        self.f = open(path, 'r+b')
        bs = self.f.read(512)
        self.bps = u16(bs, 0x0B)
        spc = bs[0x0D]
        self.cs = self.bps * spc
        self.mft_lcn = u64(bs, 0x30)
        cpr = struct.unpack_from('<b', bs, 0x40)[0]
        self.mft_rec = (1 << -cpr) if cpr < 0 else cpr * self.cs
        cpi = struct.unpack_from('<b', bs, 0x44)[0]
        self.idx_blk = (1 << -cpi) if cpi < 0 else cpi * self.cs
        # runlist of $MFT
        self.mft_runs = self.runlist_of(self.read_mft_raw(0), 0x80)

    def read_mft_raw(self, n):
        # only handles the first extent of $MFT for records we care about
        if hasattr(self, 'mft_runs'):
            off = self.vcn_to_off(self.mft_runs, n * self.mft_rec)
        else:
            off = self.mft_lcn * self.cs + n * self.mft_rec
        self.f.seek(off)
        return bytearray(self.f.read(self.mft_rec)), off

    def vcn_to_off(self, runs, byte_off):
        for vcn, lcn, length in runs:
            lo, hi = vcn * self.cs, (vcn + length) * self.cs
            if lo <= byte_off < hi:
                return lcn * self.cs + (byte_off - lo)
        raise RuntimeError("byte offset not mapped")

    def attrs(self, rec):
        o = u16(rec, 0x14)
        while u32(rec, o) != AT_END:
            yield o, u32(rec, o), u32(rec, o + 4)
            o += u32(rec, o + 4)
        yield o, AT_END, 8

    def runlist_of(self, recoff, atype, undone=False):
        rec = bytearray(recoff[0])
        if not undone:
            fixup_undo(rec)
        for o, t, l in self.attrs(rec):
            if t == atype and rec[o + 8]:
                mp = u16(rec, o + 0x20)
                p = o + mp
                runs, vcn, lcn = [], 0, 0
                while rec[p]:
                    h = rec[p]; ls, os_ = h & 15, h >> 4
                    length = int.from_bytes(rec[p + 1:p + 1 + ls], 'little')
                    d = int.from_bytes(rec[p + 1 + ls:p + 1 + ls + os_], 'little', signed=True)
                    lcn += d
                    runs.append((vcn, lcn, length)); vcn += length
                    p += 1 + ls + os_
                return runs
        raise RuntimeError("no non-resident attr 0x%x" % atype)


def build_payload(fmt, provider):
    # wof_reparse_data: version 1, provider, provider_version 1, format.
    data = struct.pack('<IIII', 1, PROVIDERS[provider], 1, FORMATS[fmt])
    return IO_REPARSE_TAG_WOF, struct.pack('<IHH', IO_REPARSE_TAG_WOF,
                                           len(data), 0) + data


def add_wof_stream(vol, mftno, logical):
    """Move the unnamed $DATA's clusters into a new named
    WofCompressedData stream and restore the unnamed $DATA as a
    sparse hole of @logical bytes. Returns the stream length.

    The test driver wrote the stream bytes (chunk table + chunks)
    into the file's unnamed $DATA, so its data_size is the stream
    length and its runlist is the stream's clusters. The named
    stream takes the runlist and sizes verbatim; the unnamed one is
    emptied (data_size = logical, no runlist, SPARSE set back --
    the driver's write cleared it). No cluster allocation happens
    here and $Bitmap is untouched: the clusters were already
    allocated and stay allocated, just under a different attribute.
    The named stream is inserted in attribute order (after the
    unnamed $DATA, before $REPARSE_POINT)."""
    rec, off = vol.read_mft_raw(mftno)
    assert rec[:4] == b'FILE'
    fixup_undo(rec)
    used, alloc = u32(rec, 0x18), u32(rec, 0x1C)
    inst = u16(rec, 0x28)
    data_off = None
    for o, t, l in vol.attrs(rec):
        if t == AT_DATA and rec[o + 9] == 0:  # unnamed $DATA
            data_off = o
            break
    assert data_off is not None, "no unnamed $DATA"
    assert rec[data_off + 8] == 1, "$DATA must be non-resident"
    dlen = u32(rec, data_off + 4)
    mp_ofs = u16(rec, data_off + 0x20)
    mp_bytes = bytes(rec[data_off + mp_ofs:data_off + dlen])
    assert mp_bytes and mp_bytes[0] != 0, "unnamed $DATA has no runlist"
    alloc_size = u64(rec, data_off + 0x28)
    data_size = u64(rec, data_off + 0x30)  # the stream length
    init_size = u64(rec, data_off + 0x38)
    highest_vcn = u64(rec, data_off + 0x18)
    # Build the named $DATA attribute: same runlist and sizes.
    # Non-resident header is 0x40 bytes; the 17-unit name follows,
    # then the mapping pairs (8-aligned).
    name_ofs = 0x40
    mp2_ofs = (name_ofs + len(WOF_STREAM_NAME) + 7) & ~7
    alen = (mp2_ofs + len(mp_bytes) + 7) & ~7
    hdr = struct.pack('<IIBBHHHQQHHIQQQ',
                      AT_DATA, alen, 1, 17, name_ofs, 0, inst,
                      0, highest_vcn, mp2_ofs, 0, 0,
                      alloc_size, data_size, init_size)
    attr = hdr + WOF_STREAM_NAME
    attr += b'\0' * (mp2_ofs - len(attr))
    attr += mp_bytes
    attr += b'\0' * (alen - len(attr))
    assert len(attr) == alen
    # The unnamed $DATA becomes a sparse hole, and a sparse
    # attribute's mapping pairs must start at 0x48, not 0x40:
    # ntfsck reads the on-disk (compressed) size from 0x40 and
    # compares it with the index $FILE_NAME allocated size (0 for
    # a sparse file). If the runlist starts at 0x40 it overlaps
    # that field and ntfsck reads the hole bytes as the size
    # (257/513/769...). The driver-made sparse file has mp_ofs 72
    # and compressed_size 0. So extend the unnamed $DATA by 8
    # bytes (shifting the record tail) and move the pairs to 0x48.
    assert used + 8 + alen <= alloc, "record full (sparse extend)"
    tail = rec[data_off + dlen:used]
    rec[data_off + dlen + 8:data_off + dlen + 8 + len(tail)] = tail
    dlen += 8
    used += 8
    struct.pack_into('<I', rec, data_off + 4, dlen)
    struct.pack_into('<H', rec, data_off + 0x20, 72)  # mp_ofs
    mp_ofs = 72
    # Insert in type order: after the unnamed $DATA (same type,
    # unnamed sorts first), before anything of a higher type.
    insert_at = None
    for o, t, l in vol.attrs(rec):
        if t > AT_DATA:
            insert_at = o
            break
    assert insert_at is not None
    assert used + alen <= alloc, "record full"
    tail = rec[insert_at:used]
    rec[insert_at:insert_at + alen] = attr
    rec[insert_at + alen:insert_at + alen + len(tail)] = tail
    struct.pack_into('<I', rec, 0x18, used + alen)
    struct.pack_into('<H', rec, 0x28, inst + 1)
    # Reset the unnamed $DATA (its offset is before the insertion
    # point, so it did not move): a sparse hole of the logical size.
    # A non-resident attribute with data_size > 0 MUST have a runlist
    # covering it -- an empty runlist is corrupt (ntfsck: "rl_size
    # (0:0)", and the driver refuses the inode at lookup). So write
    # one explicit hole entry for the whole file: header byte low
    # nibble = length size, high nibble = offset size 0 (a hole),
    # then the cluster count, then the terminator. highest_vcn is
    # the last cluster of that hole. The hole sits at 0x48 (see
    # above); 0x40 holds compressed_size = 0 (nothing on disk).
    nclusters = (logical + vol.cs - 1) // vol.cs
    lb = max(1, (nclusters.bit_length() + 7) // 8)
    hole = bytes([lb]) + nclusters.to_bytes(lb, 'little') + b'\x00'
    assert mp_ofs + len(hole) <= dlen, "no room for the hole entry"
    struct.pack_into('<H', rec, data_off + 0x0C,
                     u16(rec, data_off + 0x0C) | ATTR_IS_SPARSE)
    struct.pack_into('<Q', rec, data_off + 0x18, nclusters - 1)
    # allocated_size is the hole range rounded up, NOT 0: a
    # driver-made sparse file records alloc == data_size (the
    # holes count), and libntfs rejects a runlist whose VCN
    # coverage exceeds the allocated size (vcn > num_clusters).
    struct.pack_into('<Q', rec, data_off + 0x28, nclusters * vol.cs)
    struct.pack_into('<Q', rec, data_off + 0x30, logical)  # data_size
    struct.pack_into('<Q', rec, data_off + 0x38, 0)  # initialized_size
    struct.pack_into('<Q', rec, data_off + 0x40, 0)  # compressed_size
    rec[data_off + mp_ofs:data_off + mp_ofs + len(hole)] = hole
    rec[data_off + mp_ofs + len(hole):data_off + dlen] = \
        b'\0' * (dlen - mp_ofs - len(hole))
    fixup_apply(rec)
    vol.f.seek(off); vol.f.write(rec)
    return data_size


def add_wof_stream_resident(vol, mftno, logical, stream):
    """Insert the WofCompressedData stream as a RESIDENT named $DATA
    attribute whose value is @stream, and leave the unnamed $DATA
    alone: the test created the file, made it sparse and truncated
    it to @logical, so the unnamed $DATA is already the sparse hole
    the reparse point needs (data_size = logical, one hole entry,
    compressed_size 0). No cluster is allocated or freed and $Bitmap
    is untouched: the stream never lived in a cluster. The attribute
    is inserted in attribute order (after the unnamed $DATA, before
    $REPARSE_POINT). Returns the stream length."""
    rec, off = vol.read_mft_raw(mftno)
    assert rec[:4] == b'FILE'
    fixup_undo(rec)
    used, alloc = u32(rec, 0x18), u32(rec, 0x1C)
    inst = u16(rec, 0x28)
    data_off = None
    for o, t, l in vol.attrs(rec):
        if t == AT_DATA and rec[o + 9] == 0:  # unnamed $DATA
            data_off = o
            break
    assert data_off is not None, "no unnamed $DATA"
    assert rec[data_off + 8] == 1, "$DATA must be non-resident"
    assert u64(rec, data_off + 0x30) == logical, \
        "unnamed $DATA data_size %d != logical %d" % (
            u64(rec, data_off + 0x30), logical)
    # Build the resident named $DATA attribute: 0x18-byte header,
    # the 17-unit name, then the stream bytes as the value. The
    # value offset MUST be 8-byte aligned (ntfsck: "Value offset
    # badly aligned in attribute"): the name ends at 0x3A, so the
    # value starts at 0x40 with 6 bytes of padding.
    value_ofs = (0x18 + len(WOF_STREAM_NAME) + 7) & ~7
    alen = (value_ofs + len(stream) + 7) & ~7
    hdr = struct.pack('<IIBBHHHIHBB', AT_DATA, alen, 0, 17, 0x18, 0,
                      inst, len(stream), value_ofs, 0, 0)
    attr = hdr + WOF_STREAM_NAME
    attr += b'\0' * (value_ofs - len(attr))
    attr += stream
    attr += b'\0' * (alen - len(attr))
    assert len(attr) == alen
    insert_at = None
    for o, t, l in vol.attrs(rec):
        if t > AT_DATA:
            insert_at = o
            break
    assert insert_at is not None
    assert used + alen <= alloc, \
        "record full (used %d + resident stream %d > alloc %d)" % (
            used, alen, alloc)
    tail = rec[insert_at:used]
    rec[insert_at:insert_at + alen] = attr
    rec[insert_at + alen:insert_at + alen + len(tail)] = tail
    struct.pack_into('<I', rec, 0x18, used + alen)
    struct.pack_into('<H', rec, 0x28, inst + 1)
    fixup_apply(rec)
    vol.f.seek(off); vol.f.write(rec)
    return len(stream)


def patch_record(vol, mftno, tag, value, logical=None):
    rec, off = vol.read_mft_raw(mftno)
    assert rec[:4] == b'FILE'
    fixup_undo(rec)
    assert u16(rec, 0x16) & 3 == 1, "record must be IN_USE and not a directory"
    used, alloc = u32(rec, 0x18), u32(rec, 0x1C)
    inst = u16(rec, 0x28)
    # locate insertion point (attrs sorted by type) and patch SI / FN
    insert_at = None
    fn_name = None
    parent = None
    for o, t, l in vol.attrs(rec):
        vo = u16(rec, o + 0x14)
        if t == AT_STANDARD_INFORMATION:
            fa = u32(rec, o + vo + 0x20) | FILE_ATTR_SPARSE_FILE | FILE_ATTR_REPARSE_POINT
            struct.pack_into('<I', rec, o + vo + 0x20, fa)
        elif t == AT_FILE_NAME:
            fa = u32(rec, o + vo + 0x38) | FILE_ATTR_SPARSE_FILE | FILE_ATTR_REPARSE_POINT
            struct.pack_into('<I', rec, o + vo + 0x38, fa)
            struct.pack_into('<I', rec, o + vo + 0x3C, tag)
            if logical is not None:
                # The unnamed $DATA is a sparse hole now (see
                # add_wof_stream), so the $FILE_NAME sizes must
                # match it: allocated 0, real = the logical size.
                # Without this ntfsck reports the $FILE_NAME and
                # $DATA allocated sizes as different.
                struct.pack_into('<Q', rec, o + vo + 0x28, 0)
                struct.pack_into('<Q', rec, o + vo + 0x30, logical)
            nlen = rec[o + vo + 0x40]
            fn_name = bytes(rec[o + vo + 0x42:o + vo + 0x42 + 2 * nlen])
            parent = u64(rec, o + vo) & 0xFFFFFFFFFFFF
        if insert_at is None and t > AT_REPARSE_POINT:
            insert_at = o
    assert insert_at is not None
    alen = (0x18 + len(value) + 7) & ~7
    hdr = struct.pack('<IIBBHHHIHBB', AT_REPARSE_POINT, alen, 0, 0, 0x18, 0, inst,
                      len(value), 0x18, 0, 0)
    attr = hdr + value + b'\0' * (alen - 0x18 - len(value))
    assert used + alen <= alloc, "record full"
    tail = rec[insert_at:used]
    rec[insert_at:insert_at + alen] = attr
    rec[insert_at + alen:insert_at + alen + len(tail)] = tail
    struct.pack_into('<I', rec, 0x18, used + alen)
    struct.pack_into('<H', rec, 0x28, inst + 1)
    fixup_apply(rec)
    vol.f.seek(off); vol.f.write(rec)
    return fn_name, parent


def patch_index_entry(vol, parent, fn_name, mftno, tag,
                      flag=FILE_ATTR_SPARSE_FILE | FILE_ATTR_REPARSE_POINT,
                      logical=None):
    """Find the parent's index entry for (mftno, name) and set the dup flags.

    @flag is the file-attribute bits to set; @tag is the reparse tag to store
    in the $FILE_NAME union. @logical, when given, also sets the dup
    $FILE_NAME allocated size (0) and real size (the logical size), to
    match the sparse unnamed $DATA (see patch_record)."""
    rec, _ = vol.read_mft_raw(parent)
    fixup_undo(rec)
    def scan_entries(buf, base, end, writeback):
        p = base
        while p < end:
            elen = u16(buf, p + 8)
            klen = u16(buf, p + 10)
            flags = u16(buf, p + 12)
            if flags & 2:  # END
                return False
            mref = u64(buf, p) & 0xFFFFFFFFFFFF
            fn = p + 16
            nlen = buf[fn + 0x40]
            name = bytes(buf[fn + 0x42:fn + 0x42 + 2 * nlen])
            if mref == mftno and name == fn_name:
                fa = u32(buf, fn + 0x38) | flag
                struct.pack_into('<I', buf, fn + 0x38, fa)
                if tag is not None:
                    struct.pack_into('<I', buf, fn + 0x3C, tag)
                if logical is not None:
                    struct.pack_into('<Q', buf, fn + 0x28, 0)
                    struct.pack_into('<Q', buf, fn + 0x30, logical)
                writeback()
                return True
            p += elen
        return False
    for o, t, l in vol.attrs(rec):
        if t == AT_INDEX_ROOT and rec[o + 9] == 4:
            vo = u16(rec, o + 0x14)
            ir = o + vo
            ih = ir + 16
            eo = u32(rec, ih + 0)
            il = u32(rec, ih + 4)
            found = scan_entries(rec, ih + eo, ih + il, lambda: None)
            if found:
                fixup_apply(rec)
                _, off = vol.read_mft_raw(parent)
                vol.f.seek(off); vol.f.write(rec)
                return 'root'
        if t == AT_INDEX_ALLOCATION and rec[o + 9] == 4:
            runs = vol.runlist_of((bytes(rec), 0), AT_INDEX_ALLOCATION, undone=True)
            size = u64(rec, o + 0x30)
            for boff in range(0, size, vol.idx_blk):
                doff = vol.vcn_to_off(runs, boff)
                vol.f.seek(doff)
                blk = bytearray(vol.f.read(vol.idx_blk))
                if blk[:4] != b'INDX':
                    continue
                fixup_undo(blk)
                ih = 0x18
                eo = u32(blk, ih + 0)
                il = u32(blk, ih + 4)
                def wb():
                    fixup_apply(blk)
                    vol.f.seek(doff); vol.f.write(blk)
                if scan_entries(blk, ih + eo, ih + il, wb):
                    return 'block@%d' % boff
    return None


def main():
    img, mftno, fmt = sys.argv[1], int(sys.argv[2]), sys.argv[3]
    provider = sys.argv[4] if len(sys.argv) > 4 else 'file'
    logical = int(sys.argv[5]) if len(sys.argv) > 5 else None
    assert fmt in FORMATS, "unknown format %r" % fmt
    vol = Vol(img)
    tag, value = build_payload(fmt, provider if provider != 'resident'
                               else 'file')
    stream_len = None
    resident = provider == 'resident'
    if resident:
        assert len(sys.argv) > 6, "resident mode needs STREAMFILE"
        assert logical is not None
        with open(sys.argv[6], 'rb') as fh:
            stream = fh.read()
        stream_len = add_wof_stream_resident(vol, mftno, logical, stream)
    else:
        assert provider in PROVIDERS, "unknown provider %r" % provider
        if logical is not None:
            stream_len = add_wof_stream(vol, mftno, logical)
    fn_name, parent = patch_record(vol, mftno, tag, value, logical)
    where = patch_index_entry(vol, parent, fn_name, mftno, tag,
                              logical=logical)
    vol.f.flush()
    print("patched mft %d: tag 0x%08X format=%s provider=%s (%d bytes); index entry: %s"
          % (mftno, tag, fmt, 'resident' if resident else provider,
             len(value), where))
    if stream_len is not None:
        print("  WofCompressedData stream: %d bytes %s, logical size %d"
              % (stream_len, 'resident' if resident else 'non-resident',
                 logical))


if __name__ == '__main__':
    main()
