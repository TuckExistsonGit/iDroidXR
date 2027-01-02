#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Assembles tools/fwprep/visionstereo/shims.S into the patch lists of tools/fwprep/visionstereo.go.

Needs the NDK's clang (or CLANG=/path/to/clang). `--check` only says whether the file is current.
The addresses are 24N124's: of its shared cache, and of its wakeboardd as offsets in the file.
"""
import hashlib
import os
import pathlib
import struct
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parent.parent
SOURCE = ROOT / "tools/fwprep/visionstereo/shims.S"
OUTPUT = ROOT / "tools/fwprep/visionstereo.go"

# The unused zero bytes each image's code goes to: where, and how many.
WAKEBOARDD = (0x10CD40, 0x32C0)
REALITY_SIMULATION = (0x25F171B30, 0x188)
ARKIT = (0x2B658F650, 0x158)

# The site, the SHA-256 of the instruction there, the shim it calls and what it decides.
WAKEBOARDD_SITES = [
    (0x21E80, "4e0f2bb64707d91929591ad4729253c9610ea6101b3c085413a014c0de632710", "wb_is_mono", "the layers' capabilities: a mono headset or not"),
    (0x21FA8, "dbfc11f29ae14367f424726ee19abbb1f6e04bd0cb90de6b4a3d2d8bf0f7e7b9", "wb_view_size", "the layers' capabilities: a view's size"),
    (0x80C78, "673ec6f8ceac033eadd21c614828dd4a650f220e7f6c1839918df169f1057e73", "wb_tangents", "the field of view"),
    (0x81FC4, "b69e8e820f69a3ee816bee8810d5cc5f92f2981c776c290bb4543d32dd90b61b", "wb_view_count", "a frame's views: its destination"),
    (0x81FDC, "b69e8e820f69a3ee816bee8810d5cc5f92f2981c776c290bb4543d32dd90b61b", "wb_view_count", "a frame's views: its layers"),
    (0x8227C, "b23bfdbe25f3c2476eac1a7b305afaa8e6fb067dce1f07dfe40434414acec19c", "wb_compose", "the frame about to be composited"),
    (0xC6590, "1a8460a8792f677961366802111610aca8280c72b6ee8f7b7242d6cd8d961762", "wb_eyes", "the calibration: where the eyes are"),
]
RS_SITE = (0x25F251DA4, "7d7187058819357da7c54e54bb6943caa04f8bddab57ca5b4cb4c60e0c4c25de")
RS_GIVEN, RS_OWN = 0x25F251DC8, 0x25F251DA8
RS_PAGE = 0x275AFF000  # what the replaced adrp puts in x8
AR_SITE = (0x2B6611D80, "7faff74a75ff1b09d73555c58b28626a8df8b42e4e09605d91e807b675945182")
AR_OWN = 0x2B65B6EC0


def clang():
    if os.environ.get("CLANG"):
        return os.environ["CLANG"]
    sdk = os.environ.get("ANDROID_HOME") or os.path.expanduser("~/dev/env/android-sdk")
    found = sorted(pathlib.Path(sdk).glob("ndk/*/toolchains/llvm/prebuilt/*/bin/clang"))
    if not found:
        sys.exit("no NDK clang: set ANDROID_HOME or CLANG")
    return str(found[-1])


def assemble():
    """The code of .text and its global labels' offsets."""
    with tempfile.TemporaryDirectory() as tmp:
        obj = pathlib.Path(tmp, "shims.o")
        subprocess.run([clang(), "--target=aarch64-linux-android33", "-c", str(SOURCE), "-o", str(obj)], check=True)
        data = obj.read_bytes()
    shoff, = struct.unpack_from("<Q", data, 0x28)
    size, count, _ = struct.unpack_from("<HHH", data, 0x3A)
    # name, type, flags, addr, offset, size, link, info, align, entsize
    sections = [struct.unpack_from("<IIQQQQIIQQ", data, shoff + i * size) for i in range(count)]
    text = next(i for i, s in enumerate(sections) if s[1] == 1 and s[2] & 4)
    if any(s[1] == 4 and s[5] for s in sections):
        sys.exit("shims.S refers to something outside itself")
    symtab = next(s for s in sections if s[1] == 2)
    strings = sections[symtab[6]][4]
    labels = {}
    for at in range(symtab[4], symtab[4] + symtab[5], 24):
        name, info, _, section, value, _ = struct.unpack_from("<IBBHQQ", data, at)
        if info >> 4 == 1 and section == text:
            end = data.index(b"\0", strings + name)
            labels[data[strings + name:end].decode()] = value
    code = data[sections[text][4]:sections[text][4] + sections[text][5]]
    return list(struct.unpack(f"<{len(code) // 4}I", code)), labels


def branch(at, to, link=False):
    delta = to - at
    assert delta % 4 == 0 and -(1 << 27) <= delta < 1 << 27
    return (0x94000000 if link else 0x14000000) | (delta >> 2) & 0x3FFFFFF


def adrp(at, page, reg):
    pages = (page >> 12) - (at >> 12)
    assert page % 4096 == 0 and -(1 << 20) <= pages < 1 << 20
    return 0x90000000 | (pages & 3) << 29 | (pages >> 2 & 0x7FFFF) << 5 | reg


def entry(addr, digest, words, what):
    lines = [f"\t// {what}"]
    body = ", ".join(f"0x{w:08X}" for w in words[:8])
    if len(words) <= 8:
        return lines + [f'\t{{addr: 0x{addr:X}, sum: "{digest}", words: []uint32{{{body}}}}},']
    lines.append(f'\t{{addr: 0x{addr:X}, sum: "{digest}", words: []uint32{{')
    for i in range(0, len(words), 8):
        lines.append("\t\t" + ", ".join(f"0x{w:08X}" for w in words[i:i + 8]) + ",")
    return lines + ["\t}},"]


def cave(place, words, what):
    addr, room = place
    assert 4 * len(words) <= room, f"{what}: {4 * len(words)} bytes for {room}"
    return entry(addr, hashlib.sha256(bytes(4 * len(words))).hexdigest(), words, what)


def generate():
    code, labels = assemble()

    def part(first, last):
        return code[labels[first] // 4:labels[last] // 4 if last else None]

    at = WAKEBOARDD[0]
    display = cave(WAKEBOARDD, part("wb_is_mono", "rs_pose"), "the code, in zero bytes after the image's last section")
    for site, digest, shim, what in WAKEBOARDD_SITES:
        display += entry(site, digest, [branch(site, at + labels[shim] - labels["wb_is_mono"], True)], what)

    at = REALITY_SIMULATION[0]
    words = part("rs_pose", "ar_pose")
    given = (labels["rs_pose_to_given"] - labels["rs_pose"]) // 4
    own = (labels["rs_pose_to_own"] - labels["rs_pose"]) // 4
    words[given] = branch(at + 4 * given, RS_GIVEN)
    words[own] = adrp(at + 4 * own, RS_PAGE, 8)
    words[own + 1] = branch(at + 4 * own + 4, RS_OWN)
    shared = cave(REALITY_SIMULATION, words, "RealitySimulation: the headset's head pose, in its header's padding")
    shared += entry(*RS_SITE, [branch(RS_SITE[0], at)], "-[RSSimulatedHeadset getPose:atTime:updateInternalState:]")

    at = ARKIT[0]
    words = part("ar_pose", "ar_pose_end")
    own = (labels["ar_pose_to_own"] - labels["ar_pose"]) // 4
    words[own] = branch(at + 4 * own, AR_OWN)
    shared += cave(ARKIT, words, "ARKit: the same pose as a matrix, in its header's padding")
    shared += entry(*AR_SITE, [branch(AR_SITE[0], at, True)], "ar_world_tracking_provider_query_device_anchor_at_timestamp")

    return "\n".join([
        "// SPDX-License-Identifier: GPL-3.0-or-later",
        "",
        "// Code generated by tools/gen_vision_stereo.py from visionstereo/shims.S. DO NOT EDIT.",
        "",
        "package main",
        "",
        "// visionOS in a headset: the head's pose where the firmware takes a simulated one. Of the",
        "// shared cache, after visionCodePatches.",
        "var visionHeadPatches = []codePatch{",
        *shared,
        "}",
        "",
        "// A view for each eye, in wakeboardd. Offsets in the file, after visionDisplayPatches.",
        "var visionStereoPatches = []codePatch{",
        *display,
        "}",
        "",
    ])


def main():
    text = generate()
    if "--check" in sys.argv[1:]:
        if OUTPUT.read_text() != text:
            sys.exit(f"{OUTPUT.relative_to(ROOT)} is not what {SOURCE.relative_to(ROOT)} makes: run tools/gen_vision_stereo.py")
        return
    OUTPUT.write_text(text)


if __name__ == "__main__":
    main()
