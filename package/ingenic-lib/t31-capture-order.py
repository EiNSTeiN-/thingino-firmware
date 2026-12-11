#!/usr/bin/env python3
"""Run the T31 1.1.6 capture worker's AGC stage before its NS stage."""

import argparse
import hashlib
from pathlib import Path
import struct


SDK_SHA256 = "0396be1c561c1adc9449893512230106581dc90a04d4f1940e0d495a6a544299"

# For this exact ELF the executable PT_LOAD maps file offsets at the same
# virtual addresses. Keep both effect loops, their error handling, and the
# HPF, volume and AEC paths at their existing addresses.
EFFECT_ENTRY = 0x0AE678
AGC_EXIT = 0x0AE690
NS_EXIT = 0x0AE6BC
HPF_ENTRY = 0x0AE6D8


def branch_to(word, pc, target):
    displacement = target - (pc + 4)
    if displacement % 4 or not -32768 <= displacement // 4 <= 32767:
        raise ValueError(f"Invalid branch from {pc:#x} to {target:#x}")
    return (word & 0xFFFF0000) | ((displacement // 4) & 0xFFFF)


def patch_capture_order(image):
    digest = hashlib.sha256(image).hexdigest()
    if digest != SDK_SHA256:
        raise ValueError(f"Expected the pinned T31 1.1.6 uClibc libimp.so, got SHA-256 {digest}")

    # _ai_record_thread enters here with t9 set to pthread_mutex_lock.
    # sp+164 is also read by both of the original effect error paths.
    entry = [
        0x27C40178,                                      # addiu a0,s8,376 (AGC mutex)
        0x0320F809,                                      # jalr t9
        0xAFA400A4,                                      # sw a0,164(sp) in delay slot
        0x8FC20168,                                      # lw v0,360(s8) (AGC enabled)
        branch_to(0x14400000, 0x0AE688, 0x0AE8F4),         # bnez v0,AGC loop
        0x8FBC0028,                                      # lw gp,40(sp) in delay slot
        # AGC success, disabled or empty block.
        0x8F998520,                                      # lw t9,pthread_mutex_unlock(gp)
        0x0320F809,                                      # jalr t9
        0x8FA400A4,                                      # lw a0,164(sp) in delay slot
        0x8FBC0028,                                      # lw gp,40(sp)
        0x8F998484,                                      # lw t9,pthread_mutex_lock(gp)
        0x27C401C0,                                      # addiu a0,s8,448 (NS mutex)
        0x0320F809,                                      # jalr t9
        0xAFA400A4,                                      # sw a0,164(sp) in delay slot
        0x8FC20174,                                      # lw v0,372(s8) (NS enabled)
        branch_to(0x14400000, 0x0AE6B4, 0x0AE734),         # bnez v0,NS loop
        0x8FBC0028,                                      # lw gp,40(sp) in delay slot
        # NS success, disabled or empty block.
        0x8F998520,                                      # lw t9,pthread_mutex_unlock(gp)
        0x8FA400A4,                                      # lw a0,164(sp)
        0x0320F809,                                      # jalr t9
        0x27D40190,                                      # addiu s4,s8,400 (HPF mutex)
        0, 0, 0,                                         # padding before the original HPF entry
    ]
    if len(entry) * 4 != HPF_ENTRY - EFFECT_ENTRY:
        raise ValueError("Capture dispatcher does not fit its original code range")
    struct.pack_into(f"<{len(entry)}I", image, EFFECT_ENTRY, *entry)

    for pc, destination in (
        (0x0AE764, NS_EXIT),  # NS loop has no chunks.
        (0x0AEAAC, NS_EXIT),  # NS loop success and register restore.
        (0x0AE924, AGC_EXIT),  # AGC loop has no chunks.
        (0x0AEAD8, AGC_EXIT),  # AGC loop success and register restore.
    ):
        word, = struct.unpack_from("<I", image, pc)
        struct.pack_into("<I", image, pc, branch_to(word, pc, destination))
    return image


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    if args.output.exists() and args.output.samefile(args.source):
        parser.error("the vendor library and the generated library must be separate files")
    try:
        args.output.write_bytes(patch_capture_order(bytearray(args.source.read_bytes())))
    except ValueError as error:
        parser.exit(1, f"{error}\n")


if __name__ == "__main__":
    main()
