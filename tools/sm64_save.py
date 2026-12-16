#!/usr/bin/env python3
"""Back up and restore standard 512-byte Super Mario 64 save files (.eep).

The firmware stores the game's 512-byte EEPROM image as the NVS blob
`sm64/eeprom` in the `nvs` partition (offset 0x9000, size 16 KB). This tool
bridges between that blob and a normal 512-byte SM64 save file:

  backup   read the NVS partition over serial (or from a local dump), extract
           the blob, and write it as a raw 512-byte .eep file
  restore  take a raw 512-byte .eep file, build a valid NVS partition image
           containing it as `sm64/eeprom`, and flash it at 0x9000

It shells out to `esptool.py` (or `esptool`) for flash access; everything else
is pure Python. The NVS reader handles both the current V2 layout
(BLOB_INDEX + BLOB_DATA) and the older single-entry BLOB layout.
"""

import argparse
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import zlib

NVS_OFFSET = 0x9000
NVS_SIZE = 0x4000
PAGE_SIZE = 4096
ENTRY_SIZE = 32
ENTRY_COUNT = 126
DATA_OFFSET = 64
SAVE_SIZE = 0x200

NS_INDEX = 0
NS_ANY = 0xFF
TYPE_U8 = 0x01
TYPE_BLOB = 0x41
TYPE_BLOB_DATA = 0x42
TYPE_BLOB_IDX = 0x48
CHUNK_ANY = 0xFF

PAGE_ACTIVE = 0xFFFFFFFE
PAGE_VALID_STATES = {
    0xFFFFFFFE,  # active
    0xFFFFFFFC,  # full
    0xFFFFFFF8,  # freeing
}
ENTRY_EMPTY = 0x3
ENTRY_WRITTEN = 0x2
NVS_VERSION = 0xFE

NAMESPACE = "sm64"
KEY = "eeprom"


class SaveToolError(Exception):
    pass


def _crc32(data: bytes) -> int:
    return zlib.crc32(data, 0xFFFFFFFF) & 0xFFFFFFFF


def _entry_state(page: bytes, index: int) -> int:
    byte = page[ENTRY_SIZE + index // 4]
    return (byte >> (2 * (index % 4))) & 0x3


def _entry_crc(raw: bytes) -> int:
    # Item CRC covers nsIndex..chunkIndex, key[16] and data[8], skipping the
    # stored crc32 field itself.
    return _crc32(raw[0:4] + raw[8:32])


def _parse_page(page: bytes):
    """Return (seq, items) for a valid written NVS page, or None."""
    if all(b == 0xFF for b in page):
        return None
    state = struct.unpack_from("<I", page, 0)[0]
    if state not in PAGE_VALID_STATES:
        return None
    seq = struct.unpack_from("<I", page, 4)[0]
    version = page[8]
    stored_crc = struct.unpack_from("<I", page, 28)[0]
    if version < NVS_VERSION or _crc32(page[4:28]) != stored_crc:
        return None

    items = []
    i = 0
    while i < ENTRY_COUNT:
        if _entry_state(page, i) != ENTRY_WRITTEN:
            i += 1
            continue
        raw = page[DATA_OFFSET + i * ENTRY_SIZE:
                   DATA_OFFSET + (i + 1) * ENTRY_SIZE]
        if _entry_crc(raw) != struct.unpack_from("<I", raw, 4)[0]:
            i += 1
            continue

        ns = raw[0]
        datatype = raw[1]
        span = raw[2]
        chunk_index = raw[3]
        key = raw[8:24].split(b"\x00", 1)[0].decode("ascii", "replace")
        if span == 0 or span == 0xFF or i + span > ENTRY_COUNT:
            i += 1
            continue

        item = {
            "seq": seq,
            "index": i,
            "ns": ns,
            "type": datatype,
            "key": key,
            "chunk_index": chunk_index,
            "span": span,
            "raw": raw,
            "data": None,
        }

        if datatype in (TYPE_BLOB, TYPE_BLOB_DATA):
            data_size = struct.unpack_from("<H", raw, 24)[0]
            data_crc = struct.unpack_from("<I", raw, 28)[0]
            expected_span = 1 + (data_size + ENTRY_SIZE - 1) // ENTRY_SIZE
            if span == expected_span:
                chunks = bytearray()
                for j in range(1, span):
                    child = page[DATA_OFFSET + (i + j) * ENTRY_SIZE:
                                 DATA_OFFSET + (i + j + 1) * ENTRY_SIZE]
                    chunks += child
                data = bytes(chunks[:data_size])
                if _crc32(data) == data_crc:
                    item["data"] = data
                    items.append(item)
        elif datatype == TYPE_BLOB_IDX:
            data = raw[24:32]
            data_size, chunk_count, chunk_start, _reserved = struct.unpack(
                "<IBBH", data)
            item["blob_data_size"] = data_size
            item["chunk_count"] = chunk_count
            item["chunk_start"] = chunk_start
            item["data"] = data
            items.append(item)
        elif datatype == TYPE_U8:
            item["data"] = raw[24:25]
            items.append(item)
        else:
            items.append(item)

        i += span
    return seq, items


def _collect_items(partition: bytes):
    if len(partition) % PAGE_SIZE != 0:
        raise SaveToolError(
            f"NVS image size {len(partition)} is not a multiple of {PAGE_SIZE}")
    items = []
    for off in range(0, len(partition), PAGE_SIZE):
        parsed = _parse_page(partition[off:off + PAGE_SIZE])
        if parsed is not None:
            items.extend(parsed[1])
    return items


def _newest(items):
    return max(items, key=lambda it: (it["seq"], it["index"]))


def extract_save_from_nvs(partition: bytes) -> bytes:
    items = _collect_items(partition)
    if not items:
        raise SaveToolError("no valid NVS pages found")

    ns_entries = [
        it for it in items
        if it["ns"] == NS_INDEX and it["type"] == TYPE_U8
        and it["key"] == NAMESPACE and it["data"] is not None
    ]
    if not ns_entries:
        raise SaveToolError(f"namespace '{NAMESPACE}' not found in NVS")
    ns_index = _newest(ns_entries)["data"][0]

    # Current V2 layout: BLOB_INDEX + one or more BLOB_DATA chunks.
    idx_entries = [
        it for it in items
        if it["ns"] == ns_index and it["type"] == TYPE_BLOB_IDX
        and it["key"] == KEY
    ]
    if idx_entries:
        idx = _newest(idx_entries)
        data_size = idx["blob_data_size"]
        count = idx["chunk_count"]
        start = idx["chunk_start"]
        blob = bytearray()
        for n in range(count):
            chunk_idx = (start + n) & 0xFF
            candidates = [
                it for it in items
                if it["ns"] == ns_index and it["type"] == TYPE_BLOB_DATA
                and it["key"] == KEY and it["chunk_index"] == chunk_idx
                and it["data"] is not None
            ]
            if not candidates:
                raise SaveToolError(
                    f"missing BLOB_DATA chunk {chunk_idx} for '{NAMESPACE}/{KEY}'")
            blob += _newest(candidates)["data"]
        if len(blob) != data_size:
            raise SaveToolError(
                f"blob length mismatch: got {len(blob)}, index says {data_size}")
        save = bytes(blob)
    else:
        # Legacy single-entry BLOB layout.
        legacy = [
            it for it in items
            if it["ns"] == ns_index and it["type"] == TYPE_BLOB
            and it["key"] == KEY and it["data"] is not None
        ]
        if not legacy:
            raise SaveToolError(f"'{NAMESPACE}/{KEY}' not found in NVS")
        save = _newest(legacy)["data"]

    if len(save) != SAVE_SIZE:
        raise SaveToolError(
            f"stored save is {len(save)} bytes, expected {SAVE_SIZE}")
    return save


def _make_item(ns: int, datatype: int, span: int, key: str,
               data8: bytes, chunk_index: int = CHUNK_ANY) -> bytes:
    key_bytes = key.encode("ascii")
    if len(key_bytes) > 15:
        raise SaveToolError(f"NVS key too long: {key!r}")
    raw = bytearray(b"\xff" * ENTRY_SIZE)
    raw[0] = ns
    raw[1] = datatype
    raw[2] = span
    raw[3] = chunk_index
    raw[8:24] = key_bytes.ljust(16, b"\x00")
    raw[24:32] = data8
    struct.pack_into("<I", raw, 4, _entry_crc(bytes(raw)))
    return bytes(raw)


def build_nvs_for_save(save: bytes) -> bytes:
    if len(save) != SAVE_SIZE:
        raise SaveToolError(
            f"save file is {len(save)} bytes, expected {SAVE_SIZE}")

    entries = []
    ns_index = 1

    # Namespace entry (namespace index 0, key "sm64", value = namespace index).
    entries.append(_make_item(
        NS_INDEX, TYPE_U8, 1, NAMESPACE,
        bytes([ns_index]) + b"\xff" * 7,
    ))

    # BLOB_DATA entry holding the whole 512-byte save in one chunk, then its
    # 16 raw data entries. This is what nvs_set_blob() writes in NVS V2.
    data_span = 1 + (len(save) + ENTRY_SIZE - 1) // ENTRY_SIZE
    data8 = struct.pack("<HH", len(save), 0xFFFF) + struct.pack(
        "<I", _crc32(save))
    entries.append(_make_item(
        ns_index, TYPE_BLOB_DATA, data_span, KEY, data8, chunk_index=0,
    ))
    padded = save + b"\xff" * (-len(save) % ENTRY_SIZE)
    for off in range(0, len(padded), ENTRY_SIZE):
        entries.append(padded[off:off + ENTRY_SIZE])

    # BLOB_INDEX entry describing the chunk.
    idx_data = struct.pack("<IBBH", len(save), 1, 0, 0xFFFF)
    entries.append(_make_item(
        ns_index, TYPE_BLOB_IDX, 1, KEY, idx_data, chunk_index=CHUNK_ANY,
    ))

    if len(entries) > ENTRY_COUNT:
        raise SaveToolError("save does not fit in one NVS page")

    page = bytearray(b"\xff" * PAGE_SIZE)
    # Page header: active state, seq 0, NVS version 2, reserved 0xFF, CRC.
    struct.pack_into("<II", page, 0, PAGE_ACTIVE, 0)
    page[8] = NVS_VERSION
    struct.pack_into("<I", page, 28, _crc32(bytes(page[4:28])))

    # Entry state bitmap: mark every entry written (2), leave the rest empty (3).
    bitmap = bytearray(b"\xff" * 32)
    for i in range(len(entries)):
        pos = i // 4
        shift = 2 * (i % 4)
        bitmap[pos] = (bitmap[pos] & ~(3 << shift)) | (ENTRY_WRITTEN << shift)
    page[32:64] = bitmap

    for i, entry in enumerate(entries):
        off = DATA_OFFSET + i * ENTRY_SIZE
        page[off:off + ENTRY_SIZE] = entry

    image = bytearray(b"\xff" * NVS_SIZE)
    image[0:PAGE_SIZE] = page
    return bytes(image)


def _find_esptool():
    for name in ("esptool.py", "esptool"):
        path = shutil.which(name)
        if path:
            return path
    raise SaveToolError("esptool.py / esptool not found on PATH")


def _read_nvs_from_board(port: str, baud: int) -> bytes:
    esptool = _find_esptool()
    with tempfile.TemporaryDirectory(prefix="sm64-save-") as tmpdir:
        dump = os.path.join(tmpdir, "nvs.bin")
        cmd = [
            esptool, "--chip", "esp32s3", "--port", port, "--baud", str(baud),
            "read_flash", hex(NVS_OFFSET), hex(NVS_SIZE), dump,
        ]
        result = subprocess.run(cmd)
        if result.returncode != 0:
            raise SaveToolError("esptool read_flash failed")
        with open(dump, "rb") as f:
            return f.read()


def _write_nvs_to_board(port: str, baud: int, image: bytes) -> None:
    esptool = _find_esptool()
    with tempfile.TemporaryDirectory(prefix="sm64-save-") as tmpdir:
        path = os.path.join(tmpdir, "nvs.bin")
        with open(path, "wb") as f:
            f.write(image)
        cmd = [
            esptool, "--chip", "esp32s3", "--port", port, "--baud", str(baud),
            "write_flash", hex(NVS_OFFSET), path,
        ]
        result = subprocess.run(cmd)
        if result.returncode != 0:
            raise SaveToolError("esptool write_flash failed")


def cmd_backup(args) -> int:
    if args.from_nvs:
        with open(args.from_nvs, "rb") as f:
            partition = f.read()
    else:
        partition = _read_nvs_from_board(args.port, args.baud)
    save = extract_save_from_nvs(partition)
    with open(args.file, "wb") as f:
        f.write(save)
    print(f"backed up {len(save)}-byte save to {args.file}")
    return 0


def cmd_restore(args) -> int:
    with open(args.file, "rb") as f:
        save = f.read()
    image = build_nvs_for_save(save)
    if args.to_nvs:
        with open(args.to_nvs, "wb") as f:
            f.write(image)
        print(f"wrote {len(image)}-byte NVS image to {args.to_nvs}")
    else:
        _write_nvs_to_board(args.port, args.baud, image)
        print(f"restored {len(save)}-byte save from {args.file}")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(
        description="Back up or restore a standard 512-byte SM64 save file.")
    sub = parser.add_subparsers(dest="command", required=True)

    common = argparse.ArgumentParser(add_help=False)
    common.add_argument("-p", "--port", default="/dev/ttyACM0",
                        help="serial port (default: /dev/ttyACM0)")
    common.add_argument("-b", "--baud", type=int, default=460800,
                        help="esptool baud rate (default: 460800)")

    backup = sub.add_parser(
        "backup", parents=[common], help="extract save from the board to a .eep")
    backup.add_argument("file", help="output 512-byte .eep file")
    backup.add_argument("--from-nvs", metavar="NVS_BIN",
                        help="read a local 16 KB NVS partition dump instead of the board")
    backup.set_defaults(func=cmd_backup)

    restore = sub.add_parser(
        "restore", parents=[common], help="write a .eep save to the board")
    restore.add_argument("file", help="input 512-byte .eep file")
    restore.add_argument("--to-nvs", metavar="NVS_BIN",
                         help="write a local NVS partition image instead of flashing")
    restore.set_defaults(func=cmd_restore)

    args = parser.parse_args()
    try:
        return args.func(args)
    except (SaveToolError, OSError) as e:
        print(f"error: {e}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
