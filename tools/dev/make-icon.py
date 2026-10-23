#!/usr/bin/env python3
"""按尺寸逐个渲染 sp-gui 的图标，写出 .ico（多帧）与 .png（母图）。

为什么不用"画一张 256 再缩小"：
  实测（2026-10-23）：256 母图是"白圆角方块 + 中间小三角"，直接缩放出来的 16×16
  在标题栏里是一团糊（白底和标题栏融在一起、三角只剩几像素）——用户报的"左上角没图标"
  看起来就像没修。图标的标准做法是**小尺寸单独画**：形状更满、边线更硬。

画法（每个尺寸都按同一套比例，只是像素数不同）：
  · 白色圆角方块（圆角半径 ≈ 22% 边长），1 px 灰边 —— 深色任务栏上也看得见；
  · 居中的深灰播放三角，占可画区域的 ~58%，光学中心略微右移（三角看起来才不偏左）。
"""
import io
import struct
import sys
from pathlib import Path

from PIL import Image, ImageDraw

SIZES = [16, 20, 24, 32, 40, 48, 64, 128, 256]

TRIANGLE = (0x3A, 0x3A, 0x3A)
BORDER = (0xB4, 0xB4, 0xB4)


def rounded_tile(size: int, ss: int = 8) -> Image.Image:
    """白底圆角方块，带 1 px 灰边。ss = 超采样倍数（小尺寸上圆角才不毛）。"""
    n = size * ss
    img = Image.new("RGBA", (n, n), (0, 0, 0, 0))
    d = ImageDraw.Draw(img)
    radius = max(2 * ss, int(round(n * 0.22)))
    d.rounded_rectangle([0, 0, n - 1, n - 1], radius=radius, fill=(255, 255, 255, 255),
                        outline=BORDER + (255,), width=max(1, ss // 4))
    return img.resize((size, size), Image.LANCZOS)


def draw_icon(size: int) -> Image.Image:
    img = rounded_tile(size)
    d = ImageDraw.Draw(img)
    # ★ 小图标要"裁掉四周空白、放大主体"（用户口径 2026-10-23）★
    #   16 px 里三角如果只占 58%，四周白边会把主体压成一小团；主体占 ~72% 才认得出。
    #   注意别占到 80%：三角尖端会顶到边缘，反而在 16 px 上留一条"尾巴"。
    #   白底只留 1~2 px 的作用是让深色任务栏上看得见（不是留白装饰）。
    w = size * 0.72
    h = min(size * 0.86, w * 1.30)      # 高一点尖端才不尖（尖端角度 ~2*atan(h/2/w)）
    cx = size * 0.51            # 光学中心略微右移（三角看起来才不偏左）
    cy = size * 0.5
    left = cx - w / 2 + size * 0.02
    top = cy - h / 2
    pts = [(left, top), (left, top + h), (left + w, cy)]
    d.polygon(pts, fill=TRIANGLE + (255,))
    if size <= 32:
        # ★ 小尺寸不要抗锯齿 ★ 8× 超采样再缩小时，尖端会留下半透明的"幽灵尾巴"
        #   （实测 16 px：尖端变成一条 2~3 px 宽的细刺）。小图标就该是硬像素块。
        img.putdata([(r, g, b, 255 if a >= 128 else 0) for (r, g, b, a) in img.getdata()])
    return img


def write_ico(path: Path, frames: dict[int, Image.Image]) -> None:
    """手写 ICO 容器：每帧独立 PNG 载荷。

    为什么不用 `img.save(..., sizes=[...])`：Pillow 会**忽略**你准备好的多帧，只用基底图缩放，
    小尺寸又变回糊的（2026-10-22 已经在这上面栽过一次）。自己写容器才能保证每帧是**单独渲染**的。
    格式：ICONDIR(6) + n×ICONDIRENTRY(16) + 各帧数据。Windows Vista+ 支持 PNG 载荷。
    """
    blobs: list[bytes] = []
    for s in sorted(frames):
        buf = io.BytesIO()
        frames[s].save(buf, format="PNG")
        blobs.append(buf.getvalue())

    n = len(blobs)
    out = bytearray()
    out += struct.pack("<HHH", 0, 1, n)          # reserved, type=icon, count
    offset = 6 + 16 * n
    for s, blob in zip(sorted(frames), blobs):
        w = 0 if s >= 256 else s                  # 256 在目录里写 0
        h = w
        out += struct.pack("<BBBBHHII", w, h, 0, 0, 1, 32, len(blob), offset)
        offset += len(blob)
    for blob in blobs:
        out += blob
    path.write_bytes(bytes(out))


def main() -> int:
    out_dir = Path(__file__).resolve().parents[2] / "tools" / "gui"
    frames = {s: draw_icon(s) for s in SIZES}
    ico_path = out_dir / "sp-icon.ico"
    write_ico(ico_path, frames)
    with Image.open(ico_path) as chk:
        got = sorted(chk.ico.sizes())
    want = sorted((s, s) for s in SIZES)
    print("ico frames:", [f"{w}x{h}" for w, h in got])
    if got != want:
        print("ERROR: frame set mismatch, want", want, file=sys.stderr)
        return 1
    frames[256].save(out_dir / "sp-icon.png", format="PNG")
    print("wrote", ico_path, "and sp-icon.png")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
