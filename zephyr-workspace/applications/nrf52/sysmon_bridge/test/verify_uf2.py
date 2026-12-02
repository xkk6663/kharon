"""verify_uf2.py — 上板前检查 UF2 是否会被 nice!nano 的 Adafruit bootloader 接受

检查项（任何一项失败都会非 0 退出）：
  1. 每块三个 magic 正确
  2. payloadSize ≤ 476、blockNo 连续、numBlocks 一致
  3. familyID == 0xada52840（nRF52840，nice!nano 出厂 bootloader 只收这个家族）
  4. 首块目标地址落在应用区（0x26000 起），不会去覆盖 bootloader

用法：python verify_uf2.py <path-to-zephyr.uf2>
"""

import struct
import sys

UF2_MAGIC0 = 0x0A324655
UF2_MAGIC1 = 0x9E5D5157
UF2_MAGIC2 = 0x0AB16F30
NRF52840_FAMILY = 0xADA52840
APP_START = 0x00026000


def verify(path: str) -> int:
    with open(path, "rb") as fh:
        data = fh.read()

    if len(data) < 512 or len(data) % 512 != 0:
        print(f"FAIL 文件长度 {len(data)} 不是 512 的整数倍")
        return 1

    blocks = len(data) // 512
    fams, addrs = set(), []
    fail = 0

    for i in range(blocks):
        off = i * 512
        # 真实布局：magic0, magic1, flags, targetAddr, payloadSize, blockNo, numBlocks, familyID, ... magicEnd(末尾)
        m0, m1, flags, addr, psize, bno, nbno, fam = struct.unpack_from("<8I", data, off)
        mend = struct.unpack_from("<I", data, off + 508)[0]
        if (m0, m1, mend) != (UF2_MAGIC0, UF2_MAGIC1, UF2_MAGIC2):
            print(f"FAIL 第 {i} 块 magic 不对 "
                  f"(0x{m0:08X}, 0x{m1:08X}, end=0x{mend:08X})")
            fail += 1
        if psize > 476:
            print(f"FAIL 第 {i} 块 payloadSize={psize}")
            fail += 1
        if bno != i:
            print(f"FAIL 第 {i} 块 blockNo={bno}")
            fail += 1
        if nbno != blocks:
            print(f"FAIL 第 {i} 块 numBlocks={nbno}，实际 {blocks}")
            fail += 1
        if fam == 0 and (flags & 0x00002000):  # familyID present
            print(f"FAIL 第 {i} 块声明有 family 却为 0")
            fail += 1
        fams.add(fam)
        addrs.append(addr)

    if fams != {NRF52840_FAMILY}:
        print(f"FAIL familyID = {[hex(x) for x in fams]}，期望 0x{NRF52840_FAMILY:08X}")
        fail += 1

    if min(addrs) < APP_START:
        print(f"FAIL 最低目标地址 0x{min(addrs):08X} < 0x{APP_START:08X}（会动 bootloader）")
        fail += 1

    print(f"块数 {blocks}，family 0x{NRF52840_FAMILY:08X}，"
          f"地址 0x{min(addrs):08X}..0x{max(addrs) + 476:08X}，总 {len(data)} B")
    print("UF2 可用于 nice!nano（双击复位后拖入 NICENANO 盘）" if not fail else f"FAIL {fail} 项")
    return 1 if fail else 0


if __name__ == "__main__":
    if len(sys.argv) < 2:
        print(__doc__)
        sys.exit(2)
    sys.exit(verify(sys.argv[1]))
