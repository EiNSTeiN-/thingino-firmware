#!/usr/bin/env python3
"""Stage the TC25's own GC4653 calibration and startup exposure table."""

import argparse
from hashlib import sha256
from pathlib import Path
from struct import Struct, unpack_from
import subprocess
from tempfile import NamedTemporaryFile
from zlib import crc32


FLASH_SIZE = 0x1000000
CALIBRATION_OFFSET = 0x070000
CALIBRATION_HEADER = Struct("<4sII")
CALIBRATION_SIZE = 159736
KNOWN_CALIBRATION_CRC = 0xF888642F
JOURNAL_OFFSET = 0x8A0000
SLOT_SIZE = 0x800
SLOT_COUNT = 32
TABLE_OFFSET = 0x6C
TABLE_SIZE = SLOT_SIZE - TABLE_OFFSET
SENSOR_PATH = Path("usr/share/sensor")
CALIBRATION_NAME = "gc4653-t31.bin"
EXPOSURE_NAME = "tc25-startup-ae.bin"


def extract_dump(flash):
    if len(flash) != FLASH_SIZE:
        raise ValueError("expected a full 16 MiB TC25 SPI dump")
    model = flash[0x043000:0x044000]
    if not model.startswith(b"ENVI") or b";ModelNum=1105;" not in model:
        raise ValueError("TC25 ModelNum=1105 missing from the stock ENVI record")

    marker, size, checksum = CALIBRATION_HEADER.unpack_from(flash, CALIBRATION_OFFSET)
    if marker != b"SSET" or size != CALIBRATION_SIZE:
        raise ValueError("invalid GC4653 SSET header")
    start = CALIBRATION_OFFSET + CALIBRATION_HEADER.size
    calibration = flash[start:start + size]
    if crc32(calibration) != checksum:
        raise ValueError("GC4653 calibration failed the stock SSET CRC32 check")

    journal = flash[JOURNAL_OFFSET:JOURNAL_OFFSET + SLOT_COUNT * SLOT_SIZE]
    latest = None
    for index in range(SLOT_COUNT):
        start = index * SLOT_SIZE
        slot = journal[start:start + SLOT_SIZE]
        if slot == b"\xff" * SLOT_SIZE:
            if journal[start:].strip(b"\xff"):
                raise ValueError("stock exposure records continue after an erased slot")
            break
        if (slot[:4] != b"AUTO" or slot[0x68:TABLE_OFFSET] != b"AEND"
                or unpack_from("<2I", slot, 8) != (10, SLOT_SIZE)
                or unpack_from("<2I", slot, 0x1C) != (TABLE_SIZE, index)
                or unpack_from("<I", slot, 0x28)[0] != index + 1):
            raise ValueError(f"invalid stock exposure slot {index}")
        latest = index, slot[TABLE_OFFSET:]
    if latest is None:
        raise ValueError("no complete stock exposure record")
    index, exposure = latest
    print(f"Stock calibration CRC32 {checksum:#010x}, exposure slot {index}")
    return {CALIBRATION_NAME: calibration, EXPOSURE_NAME: exposure}


def read_overlays(overlays):
    files = {}
    for name in (CALIBRATION_NAME, EXPOSURE_NAME):
        for overlay in reversed(overlays):
            source = overlay / SENSOR_PATH / name
            if source.is_file():
                files[name] = source.read_bytes()
                break
        else:
            raise ValueError(f"missing {name}; set TC25_STOCK_DUMP to your original flash dump")
    calibration = files[CALIBRATION_NAME]
    if len(calibration) != CALIBRATION_SIZE or crc32(calibration) != KNOWN_CALIBRATION_CRC:
        raise ValueError(f"unrecognized {CALIBRATION_NAME}; use TC25_STOCK_DUMP to validate its stock CRC")
    if len(files[EXPOSURE_NAME]) != TABLE_SIZE:
        raise ValueError(f"{EXPOSURE_NAME} must contain {TABLE_SIZE} bytes")
    return files


def replace_file(path, data):
    with NamedTemporaryFile(dir=path.parent, delete=False) as temporary:
        target = Path(temporary.name)
        try:
            temporary.write(data)
            temporary.close()
            target.chmod(0o644)
            target.replace(path)
        finally:
            target.unlink(missing_ok=True)


def input_manifest(files):
    return "".join(f"{sha256(data).hexdigest()}  {name}\n" for name, data in files.items()).encode()


def stage_files(stamp, files):
    sensor = stamp.parent / "overlay" / SENSOR_PATH
    sensor.mkdir(parents=True, exist_ok=True)
    changed = False
    for name, data in files.items():
        path = sensor / name
        if not path.is_file() or path.is_symlink() or path.read_bytes() != data:
            replace_file(path, data)
            changed = True
    manifest = input_manifest(files)
    if changed or not stamp.is_file() or stamp.read_bytes() != manifest:
        replace_file(stamp, manifest)


def check_squashfs(stamp, tool, squashfs):
    for line in stamp.read_text().splitlines():
        digest, name = line.split("  ", 1)
        result = subprocess.run([tool, "-no-progress", "-cat", squashfs, SENSOR_PATH / name],
                                capture_output=True, check=False)
        if result.returncode or sha256(result.stdout).hexdigest() != digest:
            raise ValueError(f"SquashFS does not contain the selected {name}; rebuild the rootfs before packing")
        print(f"SquashFS {name} matches the selected stock input")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    stage = commands.add_parser("stage")
    stage.add_argument("stamp", type=Path)
    stage.add_argument("--dump", default="")
    stage.add_argument("--overlay", type=Path, action="append", default=[])
    check = commands.add_parser("check-squashfs")
    check.add_argument("stamp", type=Path)
    check.add_argument("unsquashfs", type=Path)
    check.add_argument("squashfs", type=Path)
    args = parser.parse_args()
    try:
        if args.command == "stage":
            files = extract_dump(Path(args.dump).read_bytes()) if args.dump else read_overlays(args.overlay)
            stage_files(args.stamp, files)
        else:
            check_squashfs(args.stamp, args.unsquashfs, args.squashfs)
    except (OSError, ValueError) as error:
        parser.exit(1, f"TC25 sensor inputs: {error}\n")


if __name__ == "__main__":
    main()
