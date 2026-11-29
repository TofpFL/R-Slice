#!/usr/bin/env python3
"""Patch playerNotes/opponentNotes in a .raid file's meta section.

The encoder historically wrote per-side EVENT counts into the meta JSON,
but consumers (note_total -> HUD/tallies) need STACK-WEIGHTED note counts
(one press hits a whole stack). This rewrites just the meta section:
decompress -> patch JSON -> crc trailer -> recompress -> shift the
pattern/chunk offsets recorded in the header and chunk index.

Usage: patch_raid_meta.py <file.raid> <playerNotes> <opponentNotes> [--check]
"""
import re
import struct
import sys
import zlib

K_HEADER = 128
K_INDEX_ENTRY = 56


def u64(b, o):
    return struct.unpack_from("<Q", b, o)[0]


def w64(b, o, v):
    struct.pack_into("<Q", b, o, v)


def patch(path, player_notes, opponent_notes, check_only=False):
    data = bytearray(open(path, "rb").read())
    if data[:4] != b"RAID":
        sys.exit("not a raid file")

    # header fields (see raid.cpp writeRaidDone / Reader::readHeader)
    index_off = u64(data, 44)
    index_size = u64(data, 52)
    meta_off = u64(data, 60)
    meta_stored = u64(data, 68)   # compressed size, or 0 = stored raw
    meta_raw = u64(data, 76)      # raw payload size (json + 4B crc)
    pat_off = u64(data, 84)
    pat_stored = u64(data, 92)
    pat_raw = u64(data, 100)

    if meta_raw == 0:
        sys.exit("no meta section")

    # --- decompress / read meta payload ---
    if meta_stored:
        payload = zlib.decompress(bytes(data[meta_off:meta_off + meta_stored]))
        assert len(payload) == meta_raw, f"meta raw size mismatch {len(payload)} != {meta_raw}"
    else:
        payload = bytes(data[meta_off:meta_off + meta_raw])
    assert len(payload) >= 4
    js = payload[:-4]
    crc = struct.unpack("<I", payload[-4:])[0]
    assert zlib.crc32(js) & 0xFFFFFFFF == crc, "meta crc mismatch"
    # operate on bytes: some metas carry non-UTF8 (surrogate-encoded) titles
    text = js

    old_p = re.search(rb'"playerNotes"\s*:\s*(\d+)', text)
    old_o = re.search(rb'"opponentNotes"\s*:\s*(\d+)', text)
    assert old_p and old_o, "playerNotes/opponentNotes not found in meta JSON"
    print(f"{path}:")
    print(f"  playerNotes   {old_p.group(1).decode()} -> {player_notes}")
    print(f"  opponentNotes {old_o.group(1).decode()} -> {opponent_notes}")
    if check_only:
        return

    text = text[:old_p.start(1)] + str(player_notes).encode() + text[old_p.end(1):]
    old_o = re.search(rb'"opponentNotes"\s*:\s*(\d+)', text)
    text = text[:old_o.start(1)] + str(opponent_notes).encode() + text[old_o.end(1):]

    new_js = bytes(text)
    new_payload = new_js + struct.pack("<I", zlib.crc32(new_js) & 0xFFFFFFFF)

    comp = zlib.compress(new_payload, 9)
    if len(comp) < len(new_payload):
        new_meta = comp
        new_stored_field = len(comp)          # nonzero => compressed
    else:
        new_meta = new_payload
        new_stored_field = 0                  # 0 => stored raw
    old_meta_len = meta_stored if meta_stored else meta_raw
    delta = len(new_meta) - old_meta_len

    # --- rebuild file ---
    new_pat_off = pat_off + delta
    out = bytearray()
    out += data[:meta_off]                     # header + index (patched below)
    out += new_meta
    out += data[pat_off:]                      # patterns + chunks + trailer verbatim

    # patch header fields
    w64(out, 68, new_stored_field)
    w64(out, 76, len(new_payload))
    w64(out, 84, new_pat_off)
    # header crc: zero bytes 108..111 then crc32
    out[108:112] = b"\x00" * 4
    hcrc = zlib.crc32(bytes(out[:128])) & 0xFFFFFFFF
    struct.pack_into("<I", out, 108, hcrc)

    # patch chunk index offsets (coff at entry+24) — everything after meta
    # shifted by delta
    if delta:
        for i in range(u64(data, 28)):  # chunkCount
            e = index_off + i * K_INDEX_ENTRY
            coff = u64(out, e + 24)
            w64(out, e + 24, coff + delta)

    open(path, "wb").write(bytes(out))
    print(f"  meta {old_meta_len} -> {len(new_meta)} bytes (delta {delta:+d}), "
          f"patOff {pat_off} -> {new_pat_off}, wrote {len(out)} bytes")


if __name__ == "__main__":
    if len(sys.argv) < 4:
        sys.exit(__doc__)
    patch(sys.argv[1], int(sys.argv[2]), int(sys.argv[3]),
          check_only="--check" in sys.argv)
