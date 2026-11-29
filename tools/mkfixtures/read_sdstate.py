#!/usr/bin/env python3
"""Read the §2.2 ACL state off a raw NTFS image, without mounting it.

Why this exists: the §2.2 journal hook's crash contract is about bytes
the driver only reaches through its own $SDS scan — a dangling $SII /
$SDH entry pointing at a zeroed or stale $SDS entry passes ntfsck
(ntfsprogs does no security_id accounting) and passes the driver's
linear $SDS scan too. Only a direct read of the raw bytes catches it:
the file's $SI security_id, the $SDS entry for an id (copy-1 offset
and length), and the $SII / $SDH entry data offsets for that id. The
three must agree: the indexes point at the entry the scan finds.

core/tests/test_crash.c drives it (sweep_setattr_sd_alloc_cut_points).

usage: read_sdstate.py IMG MFTNO
  Prints one key=value per line, -1 where an id or entry is absent:
    si_id=<id, or -1 when the $SI is v1.2 / has no id>
    sds_256_off=<copy-1 offset of id 256 in $SDS, or -1>
    sds_256_len=<entry length, or -1>
    sds_258_off=<...> sds_258_len=<...>
    sii_256_off=<$SII entry data offset for id 256, or -1>
    sii_258_off=<...>
    sdh_256_off=<$SDH entry data offset for id 256, or -1>
    sdh_258_off=<...>
"""
import struct, sys

AT_STANDARD_INFORMATION = 0x10
AT_DATA = 0x80
AT_INDEX_ROOT = 0x90
AT_END = 0xFFFFFFFF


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


class Vol:
    def __init__(self, path):
        self.f = open(path, 'rb')
        bs = self.f.read(512)
        self.bps = u16(bs, 0x0B)
        spc = bs[0x0D]
        self.cs = self.bps * spc
        self.mft_lcn = u64(bs, 0x30)
        cpr = struct.unpack_from('<b', bs, 0x40)[0]
        self.mft_rec = (1 << -cpr) if cpr < 0 else cpr * self.cs
        # runlist of $MFT
        self.mft_runs = self.runlist_of(self.read_mft_raw(0), 0x80)

    def read_mft_raw(self, n):
        if hasattr(self, 'mft_runs'):
            off = self.vcn_to_off(self.mft_runs, n * self.mft_rec)
        else:
            off = self.mft_lcn * self.cs + n * self.mft_rec
        self.f.seek(off)
        return bytearray(self.f.read(self.mft_rec))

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

    def attr(self, rec, atype, name=None):
        for o, t, l in self.attrs(rec):
            if t != atype:
                continue
            if name is not None:
                nlen = rec[o + 9]
                noff = u16(rec, o + 10)
                aname = rec[o + noff:o + noff + 2 * nlen].decode('utf-16-le')
                if aname != name:
                    continue
            return o
        return None

    def runlist_of(self, recoff, atype, name=None, undone=False):
        rec = bytearray(recoff)
        if not undone:
            fixup_undo(rec)
        o = self.attr(rec, atype, name)
        if o is None or not rec[o + 8]:
            raise RuntimeError("no non-resident attr 0x%x" % atype)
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

    def read_runs(self, runs, off, length):
        out = bytearray()
        while length > 0:
            for vcn, lcn, ln in runs:
                lo, hi = vcn * self.cs, (vcn + ln) * self.cs
                if lo <= off < hi:
                    n = min(length, hi - off)
                    self.f.seek(lcn * self.cs + (off - lo))
                    out += self.f.read(n)
                    off += n
                    length -= n
                    break
            else:
                raise RuntimeError("offset not mapped")
        return bytes(out)


def read_si_id(vol, mftno):
    rec = vol.read_mft_raw(mftno)
    assert rec[0:4] == b'FILE', "record %d is not FILE" % mftno
    fixup_undo(rec)
    o = vol.attr(rec, AT_STANDARD_INFORMATION)
    if o is None or rec[o + 8]:
        return -1
    value_len = u32(rec, o + 16)
    value_off = u16(rec, o + 20)
    if value_len < 56:
        return -1
    return u32(rec, o + value_off + 52)


def scan_sds(vol, want):
    """Linear scan of $SDS copy 1. Returns {id: (offset, length)}."""
    sec = vol.read_mft_raw(9)
    assert sec[0:4] == b'FILE', "$Secure record is not FILE"
    fixup_undo(sec)
    runs = vol.runlist_of(sec, AT_DATA, "$SDS", undone=True)
    o = vol.attr(sec, AT_DATA, "$SDS")
    data_size = u64(sec, o + 0x30)
    data = vol.read_runs(runs, 0, data_size)
    out = {}
    pos = 0
    while pos + 20 <= len(data):
        if data[pos:pos + 20] == b'\x00' * 20:
            break  # zeroed entry: end of copy (the driver's rule)
        # $SDS entry header (20 bytes): hash, security_id, offset
        # (u64), length. The offset is the entry's own copy-1
        # offset; the length covers header + SD.
        off = u64(data, pos + 8)
        ln = u32(data, pos + 16)
        sid = u32(data, pos + 4)
        if ln < 20 or pos + ln > len(data) or off != pos:
            break
        if sid in want:
            out[sid] = (off, ln)
        pos += (ln + 15) & ~15
    return out


def scan_index(vol, name, want):
    """Walk $Secure's $INDEX_ROOT for @name. Returns {id: dataoff}."""
    sec = vol.read_mft_raw(9)
    assert sec[0:4] == b'FILE', "$Secure record is not FILE"
    fixup_undo(sec)
    o = vol.attr(sec, AT_INDEX_ROOT, name)
    if o is None or sec[o + 8]:
        return {}
    value_off = u16(sec, o + 20)
    value_len = u32(sec, o + 16)
    value = sec[o + value_off:o + value_off + value_len]
    # index_root (16 bytes) then index_header (16 bytes); the entries
    # start at index_header + entries_offset, i.e. value + 16 +
    # entries_offset (the journal's find_secure_index_entry does
    # the same: entries = ih + entries_offset).
    entries_off = u32(value, 16)
    index_len = u32(value, 20)
    out = {}
    p = 16 + entries_off
    end = 16 + index_len
    while p + 16 <= end:
        elen = u16(value, p + 8)
        klen = u16(value, p + 10)
        flags = u16(value, p + 12)
        if elen < 16 or p + elen > end:
            break
        if flags & 0x02:  # INDEX_ENTRY_END
            break
        if klen >= 4 and p + 16 + klen + 20 <= p + elen:
            # $SII key is le32 id; $SDH key is le32 hash + le32 id:
            # in both cases the id is the LAST 4 key bytes.
            sid = u32(value, p + 16 + klen - 4)
            data = p + 16 + klen
            dataoff = u32(value, data + 8) | (u32(value, data + 12) << 32)
            if sid in want:
                out[sid] = dataoff
        p += elen
    return out


def main():
    if len(sys.argv) != 3:
        print(__doc__)
        return 2
    vol = Vol(sys.argv[1])
    mftno = int(sys.argv[2])
    want = (256, 258)
    print("si_id=%d" % read_si_id(vol, mftno))
    sds = scan_sds(vol, want)
    for sid in want:
        off, ln = sds.get(sid, (-1, -1))
        print("sds_%d_off=%d" % (sid, off))
        print("sds_%d_len=%d" % (sid, ln))
    for idx in ("sii", "sdh"):
        entries = scan_index(vol, "$" + idx.upper(), want)
        for sid in want:
            print("%s_%d_off=%d" % (idx, sid, entries.get(sid, -1)))
    vol.f.close()
    return 0


if __name__ == '__main__':
    sys.exit(main())
