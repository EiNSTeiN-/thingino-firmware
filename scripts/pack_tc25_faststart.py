#!/usr/bin/env python3
"""Build the TC25 read-only fast-start partition from a local SPI NOR dump."""

import argparse
from hashlib import sha256
from pathlib import Path
from struct import unpack_from
from tempfile import NamedTemporaryFile


FLASH_SIZE = 0x1000000
TAG_OFFSET = 0x40000
TAG_END = 0x98000
# Validated TC25 T31ZX/GC4653 tag, RV32 firmware and sensor settings.
TAG_SHA256 = "be0f90bb2675c8a9191796be580c1e10379bd6cf34c2aa13abf9e8c338e3d845"
STOCK_JOURNAL = 0x8A0000
FASTSTART_OFFSET = 0xF80000
FASTSTART_JOURNAL = 0xFF0000
JOURNAL_SIZE = 0x10000
RECORD_SIZE = 0x800


def build_partition(source):
    if source.stat().st_size != FLASH_SIZE:
        raise ValueError("expected the full 16 MiB TC25 SPI NOR dump")
    with source.open("rb") as flash:
        flash.seek(TAG_OFFSET)
        tag = flash.read(TAG_END - TAG_OFFSET)
        flash.seek(STOCK_JOURNAL)
        journal = flash.read(JOURNAL_SIZE)
    if sha256(tag).hexdigest() != TAG_SHA256:
        raise ValueError("the imaging tag and firmware differ from the tested TC25 image")
    if len(journal) != JOURNAL_SIZE:
        raise ValueError("the stock exposure journal is truncated")

    for index, offset in enumerate(range(0, JOURNAL_SIZE, RECORD_SIZE)):
        record = journal[offset:offset + RECORD_SIZE]
        if (
            record[:4] == b"AUTO"
            and record[0x68:0x6C] == b"AEND"
            and unpack_from("<2I", record, 8) == (10, RECORD_SIZE)
            and unpack_from("<2I", record, 0x1C) == (RECORD_SIZE - 0x6C, index)
            and unpack_from("<I", record, 0x28)[0] == index + 1
        ):
            return tag.ljust(FASTSTART_JOURNAL - FASTSTART_OFFSET, b"\xff") + journal
    raise ValueError("the stock exposure journal has no complete TC25 records")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("stock_dump", type=Path)
    parser.add_argument("partition", type=Path)
    args = parser.parse_args()

    try:
        if args.stock_dump.resolve() == args.partition.resolve():
            raise ValueError("choose a separate output file for the fast-start partition")
        payload = build_partition(args.stock_dump)
        with NamedTemporaryFile(dir=args.partition.parent, delete=False) as output:
            path = Path(output.name)
            try:
                output.write(payload)
                output.flush()
                path.replace(args.partition)
            finally:
                path.unlink(missing_ok=True)
    except (OSError, ValueError) as error:
        parser.exit(1, f"TC25 fast-start: {error}\n")


if __name__ == "__main__":
    main()
