#!/usr/bin/env python3
"""生成 HUD 中心点阵参数表（hud2 规格：第 3 节第 4 层）。

分布规则（见 hud2-spec.md）：
    theta0 ∈ [0, 2π) 均匀
    r0     = sqrt(U(0.08, 1.0)) * 60 px
    s      ∈ [0.7, 1.35]     尺寸档
    b      ∈ [0, 1)          相位
    color  ∈ 0..7            调色板索引

固定随机种子保证表可复现（规格附带的 hud2-dots.csv 未随文档提供）。

每点打包为 6 字节：
    theta10 (0.1°) | r4 (0.25px) | b (0..255) | s (0..255 → 0.7..1.35) | color

用法：
    python scripts/gen_hud_dots.py [输出路径]
默认输出 main/boards/m5stack-core-s3/dottable.inc。
"""
import math
import os
import random
import sys

SEED = 20261130
# 规格写的是 78 点；实机观感偏密，按用户反馈减到 60（2026-12-01）
COUNT = 60
DEFAULT_OUT = os.path.join(
    os.path.dirname(os.path.dirname(os.path.abspath(__file__))),
    "main", "boards", "m5stack-core-s3", "dottable.inc")


def main():
    out = sys.argv[1] if len(sys.argv) > 1 else DEFAULT_OUT
    rng = random.Random(SEED)

    rows = []
    for _ in range(COUNT):
        theta = rng.uniform(0.0, 2.0 * math.pi)
        u = rng.uniform(0.08, 1.0)
        r = math.sqrt(u) * 60.0
        b = rng.random()
        s = rng.uniform(0.7, 1.35)
        color = rng.randrange(8)
        theta10 = int(round(theta * 180.0 / math.pi * 10.0)) % 3600
        r4 = int(round(r * 4.0))
        rows.append((theta10, r4, int(round(b * 255.0)),
                     int(round((s - 0.7) / 0.65 * 255.0)), color))

    lines = [
        "// 自动生成，勿手改：python scripts/gen_hud_dots.py",
        "// 字段：theta10 (0.1deg) | r4 (0.25px) | b (0..255) | s (0..255) | color",
        "static const DotSpec kDotTable[kDotCount] = {",
    ]
    for i, (theta10, r4, b, s, color) in enumerate(rows):
        lines.append("    {%4d, %3d, %3d, %3d, %d},%s" %
                     (theta10, r4, b, s, color,
                      "" if i + 1 < len(rows) else ""))
    lines.append("};")
    lines.append("")

    with open(out, "w", encoding="utf-8", newline="\n") as f:
        f.write("\n".join(lines))
    print("wrote %s (%d dots)" % (out, len(rows)))


if __name__ == "__main__":
    main()
