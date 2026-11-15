#!/usr/bin/env python3
"""Let the stock rear AEC use the touched region when face AE is idle.

libaec_algo_rear's ROI luma helper computes the touch luma (centre and
neighbouring stats regions blended with the tuned touch weight), then checks
the face-AE flag. With no face it executes `vmov s16, r1`, where r1 is that
flag, and returns 0, so aec_process_rear drops the touch result and tapping
never changes the exposure. Removing that move returns the touch luma.

Once touch luma is used, the ROI must also be released: aec_set_roi_rear
handles a disabled ROI (enable == 0, sent when the app returns to whole-frame
metering) by clearing only a secondary flag, so the exposure would stay on the
last tap. Its early exit is redirected to the function's own full disable
path, which clears the touch flag and region count.

The site is found by structure, not by file hash: the face check
`movw r0, #0x50d0; ldr r1, [r4, r0]; cmp r1, #0; beq.w` whose target is
`movw r5, #0x27a0; vmov s16, r1; str r1, [r4, r5]`. Exactly one such site is
required; an already patched library is recognised and left unchanged.
"""
from pathlib import Path
import struct
import sys

FACE_CHECK = bytes.fromhex('45f2d000' '2158' '0029')  # movw r0,#0x50d0; ldr r1,[r4,r0]; cmp r1,#0
TARGET_HEAD = bytes.fromhex('42f2a075')               # movw r5, #0x27a0
VMOV_S16_R1 = bytes.fromhex('08ee101a')               # vmov s16, r1
NOPS = bytes.fromhex('00bf00bf')                      # nop; nop
TARGET_TAIL = bytes.fromhex('6151')                   # str r1, [r4, r5]
# aec_set_roi_rear: movw r4,#0x27a4; movs r3,#0; strb r3,[r6,r4]; then a B
EARLY_EXIT = bytes.fromhex('42f2a474' '0023' '3355')
# movw r5,#0x2764; movw r2,#0x273c; movw r1,#0x4f74; strb r3,[r0,r5]; str r3,[r0,r2]; str r3,[r0,r1]
FULL_DISABLE = bytes.fromhex('42f26475' '42f23c72' '44f67471' '4355' '8350' '4350')


def beq_w_target(data, pos):
    """Target offset of a Thumb-2 T3 `beq.w` at pos, or None."""
    hw1, hw2 = struct.unpack_from('<HH', data, pos)
    if hw1 & 0xfbc0 != 0xf000 or hw2 & 0xd000 != 0x8000:
        return None  # not a conditional B.W with cond EQ
    s, imm6 = (hw1 >> 10) & 1, hw1 & 0x3f
    j1, j2, imm11 = (hw2 >> 13) & 1, (hw2 >> 11) & 1, hw2 & 0x7ff
    imm = (s << 20) | (j2 << 19) | (j1 << 18) | (imm6 << 12) | (imm11 << 1)
    if s:
        imm -= 1 << 21
    return pos + 4 + imm


def sites(data):
    """(vmov offset, patched?) for every face check branching onto the target."""
    found = []
    start = 0
    while (pos := data.find(FACE_CHECK, start)) >= 0:
        start = pos + 1
        target = beq_w_target(data, pos + len(FACE_CHECK))
        if target is None or data[target:target + 4] != TARGET_HEAD:
            continue
        body = data[target + 4:target + 8]
        if data[target + 8:target + 10] != TARGET_TAIL or body not in (VMOV_S16_R1, NOPS):
            continue
        found.append((target + 4, body == NOPS))
    return found


def b_t2(pos, target):
    """Thumb `b.n` from pos to target."""
    offset = target - (pos + 4)
    assert -2048 <= offset < 2048 and not offset & 1
    return struct.pack('<H', 0xe000 | ((offset >> 1) & 0x7ff))


def roi_disable_sites(data):
    """(branch offset, full-disable offset, patched?) for the early ROI exit."""
    found = []
    start = 0
    while (pos := data.find(EARLY_EXIT, start)) >= 0:
        start = pos + 1
        branch = pos + len(EARLY_EXIT)
        if data[branch + 1] & 0xf8 != 0xe0:
            continue  # not a b.n
        disable = data.find(FULL_DISABLE, branch, branch + 0x100)
        if disable < 0:
            continue
        found.append((branch, disable, data[branch:branch + 2] == b_t2(branch, disable)))
    return found


def main(path):
    lib = Path(path)
    data = bytearray(lib.read_bytes())
    found = sites(data)
    if len(found) != 1:
        sys.exit('%s: expected one face-AE touch luma site, found %d' % (lib, len(found)))
    releases = roi_disable_sites(data)
    if len(releases) != 1:
        sys.exit('%s: expected one ROI early exit, found %d' % (lib, len(releases)))
    offset, patched = found[0]
    branch, disable, released = releases[0]
    if patched and released:
        print('%s: touch AEC already enabled' % lib)
        return
    data[offset:offset + 4] = NOPS
    data[branch:branch + 2] = b_t2(branch, disable)
    assert sites(data) == [(offset, True)]
    assert roi_disable_sites(data) == [(branch, disable, True)]
    lib.write_bytes(bytes(data))
    print('%s: touch AEC enabled at 0x%x, ROI release at 0x%x' % (lib, offset, branch))


if __name__ == '__main__':
    if len(sys.argv) != 2:
        sys.exit('usage: %s libaec_algo_rear.so' % sys.argv[0])
    main(sys.argv[1])
