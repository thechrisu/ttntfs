#!/usr/bin/env python3
"""Shorten the first $SDH index entry in $Secure's root, on disk.

Why this exists: upstream 5b76487f94da (fs/ntfs3) fixes ntfs_insert_security()
reading e->sec_hdr.size past a crafted $SDH entry shorter than a full
NTFS_DE_SDH at the tail of an index buffer (KASAN slab-out-of-bounds,
triggerable by unprivileged setxattr on a crafted image). The fork has no
ntfs_insert_security: its $SDH insert walks the index with ntfs_ie_lookup(),
which hands each entry's key to ntfs_collate() -- 8 bytes for $SDH -- without
checking the key fits inside the entry. A crafted entry with length 16 and
key_length 8 makes that read run past the entry (and, at the tail of a full
index block, past the block).

The patcher rewrites the $SDH root's entries to:
  [short entry: length 16, key_length 8, flags 0]
  [entry whose data union is all 0xFF: length 48, key_length 8]
  [END entry: length 16, key_length 0, flags INDEX_ENTRY_END]
and sets index_length to cover exactly those three. The short entry is
first, so the walk hits it on the first iteration whatever the search key
is; without the fix the collation reads the next entry's data union
(0xFFFFFFFF, 0xFFFFFFFF) as the key, the search key collates before it,
and the lookup returns -ENOENT -- so the chmod succeeds and the new $SDH
entry lands. With the fix the lookup refuses the short entry with
-ERANGE and the allocation fails open (no $SDH entry for the new id).
No fsck_clean on the test: the image is deliberately corrupt.

usage: patch_short_sdh.py IMG
  Prints: sdh_attr_off index_length allocated_size
"""
import struct
import sys

sys.path.insert(0, __import__('os').path.dirname(__import__('os').path.abspath(__file__)))
from patch_reparse import Vol, fixup_undo, fixup_apply, u16, u32

AT_INDEX_ROOT = 0x90
AT_END = 0xFFFFFFFF
SECURE_MFTNO = 9
INDEX_ENTRY_END = 0x2


def put16(b, o, v):
    struct.pack_into('<H', b, o, v)


def put32(b, o, v):
    struct.pack_into('<I', b, o, v)


def main():
    img = sys.argv[1]

    vol = Vol(img)
    rec, off = vol.read_mft_raw(SECURE_MFTNO)
    rec = bytearray(rec)
    fixup_undo(rec, vol.bps)
    assert rec[:4] == b"FILE", "record %d is not FILE" % SECURE_MFTNO

    sdh_off = None
    for o, t, l in vol.attrs(rec):
        if t == AT_END:
            break
        if t != AT_INDEX_ROOT:
            continue
        name_len = rec[o + 0x09]
        name_off = u16(rec, o + 0x0A)
        name = bytes(rec[o + name_off:o + name_off + name_len * 2])
        if name == "$SDH".encode('utf-16-le'):
            sdh_off = o
            break
    assert sdh_off is not None, "no $SDH $INDEX_ROOT in record %d" % SECURE_MFTNO

    val_off = u16(rec, sdh_off + 0x14)
    base = sdh_off + val_off
    ih = base + 16  # index_root header is 16 bytes; index_header follows
    entries_off = u32(rec, ih)
    index_len = u32(rec, ih + 4)
    alloc_size = u32(rec, ih + 8)
    assert entries_off == 16, \
        "$SDH entries_offset %d, expected 16" % entries_off
    assert alloc_size >= 96, \
        "$SDH allocated_size %d, need >= 96" % alloc_size
    assert index_len >= 96, \
        "$SDH index_length %d, need >= 96" % index_len

    p = ih + entries_off
    # Short entry: 16 bytes. Its key would start at p+16, i.e. in the
    # next entry -- the read the fix refuses.
    rec[p:p + 8] = b"\x00" * 8          # data union
    put16(rec, p + 8, 16)               # length
    put16(rec, p + 10, 8)               # key_length
    put16(rec, p + 12, 0)               # flags
    put16(rec, p + 14, 0)               # reserved
    # Max-data entry: 48 bytes. Its data union (the first 8 bytes) is
    # what the unfixed walk reads as the short entry's key.
    q = p + 16
    rec[q:q + 8] = b"\xff" * 8          # data union: hash/id 0xFFFFFFFF
    put16(rec, q + 8, 48)               # length
    put16(rec, q + 10, 8)               # key_length
    put16(rec, q + 12, 0)               # flags
    put16(rec, q + 14, 0)               # reserved
    put32(rec, q + 16, 0)               # key.hash
    put32(rec, q + 20, 0)               # key.security_id
    rec[q + 24:q + 44] = b"\x00" * 20   # data (hash, securid, offs, size)
    put32(rec, q + 44, 0)               # fill
    # END entry: 16 bytes.
    r = q + 48
    rec[r:r + 8] = b"\x00" * 8          # data union
    put16(rec, r + 8, 16)               # length
    put16(rec, r + 10, 0)               # key_length
    put16(rec, r + 12, INDEX_ENTRY_END)  # flags
    put16(rec, r + 14, 0)               # reserved
    put32(rec, ih + 4, 96)              # index_length = 16 + 16+48+16

    fixup_apply(rec, vol.bps)
    vol.f.seek(off)
    vol.f.write(rec)
    vol.f.close()

    print("%d %d %d" % (sdh_off, 96, alloc_size))


if __name__ == '__main__':
    main()
