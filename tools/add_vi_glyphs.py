#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Inject full Vietnamese diacritic glyphs into main/generated/mp_fonts_data.c
and fonts/extra_chars.txt without disturbing existing ASCII/CJK glyphs."""
from __future__ import annotations

import re
from pathlib import Path
from PIL import Image, ImageDraw, ImageFont

ROOT = Path(__file__).resolve().parent.parent
FONT_C = ROOT / "main" / "generated" / "mp_fonts_data.c"
EXTRA_CHARS = ROOT / "fonts" / "extra_chars.txt"

VI_CHARS = (
    "ÀÁÂÃÈÉÊÌÍÒÓÔÕÙÚÝàáâãèéêìíòóôõùúý"
    "ĂăĐđĨĩŨũƠơƯư"
    "ẠạẢảẤấẦầẨẩẪẫẬậẮắẰằẲẳẴẵẶặ"
    "ẸẹẺẻẼẽẾếỀềỂểỄễỆệ"
    "ỈỉỊị"
    "ỌọỎỏỐốỒồỔổỖỗỘộỚớỜờỞởỠỡỢợ"
    "ỤụỦủỨứỪừỬửỮữỰự"
    "ỲỳỴỵỶỷỸỹ"
)

FONT_CANDIDATES = [
    Path("/System/Library/Fonts/SFNS.ttf"),
    Path("/System/Library/Fonts/Supplemental/Arial.ttf"),
]

FACE_CONFIG = {
    "sm": (18, 18),
    "body": (24, 24),
    "lg": (30, 30),
}


def pick_font() -> Path:
    for p in FONT_CANDIDATES:
        if p.is_file():
            return p
    raise SystemExit("No Vietnamese-capable TTF font found on host")


def encode_rows(data: bytes, stride: int) -> bytes:
    out = bytearray()
    for start in range(0, len(data), stride):
        i = start
        while i < start + stride:
            b = data[i]
            count = 1
            if b in (0, 255):
                end = min(i + 8, start + stride)
                while i + count < end and data[i + count] == b:
                    count += 1
            if count > 1:
                out.append(0x70 | (b & 8) | (count - 1))
            else:
                if b >> 4 == 7:
                    out.append(0x70)
                out.append(b)
            i += count
    return bytes(out)


def rasterize_char(font: ImageFont.FreeTypeFont, ch: str, size: int, ascent: int):
    bbox = font.getbbox(ch, anchor="ls")
    adv = int(round(font.getlength(ch)))
    if adv <= 0:
        adv = max(1, size // 2)
    if bbox is None:
        return 0, 0, 0, 0, adv, b""
    x0, y0, x1, y1 = bbox
    gw = max(0, x1 - x0)
    gh = max(0, y1 - y0)
    if gw == 0 or gh == 0:
        return 0, 0, 0, 0, adv, b""
    img = Image.new("L", (gw, gh), 0)
    draw = ImageDraw.Draw(img)
    draw.text((-x0, -y0), ch, fill=255, font=font, anchor="ls")
    raw = img.tobytes()
    stride = (gw + 1) // 2
    packed = bytearray(stride * gh)
    for row in range(gh):
        rbase = row * gw
        pbase = row * stride
        for col in range(gw):
            v = raw[rbase + col]
            a4 = min(15, (v + 8) >> 4)
            if col & 1:
                packed[pbase + (col >> 1)] |= a4
            else:
                packed[pbase + (col >> 1)] = a4 << 4
    xoff = max(-128, min(127, x0))
    yoff = max(-128, min(127, ascent + y0))
    return gw, gh, xoff, yoff, min(255, adv), bytes(packed)


def main() -> None:
    font_path = pick_font()
    src = FONT_C.read_text(encoding="utf-8")

    # Update fonts/extra_chars.txt idempotently
    existing_extra = EXTRA_CHARS.read_text(encoding="utf-8") if EXTRA_CHARS.is_file() else ""
    missing_extra = "".join(ch for ch in sorted(set(VI_CHARS)) if ch not in existing_extra)
    if missing_extra:
        with EXTRA_CHARS.open("a", encoding="utf-8") as f:
            if existing_extra and not existing_extra.endswith("\n"):
                f.write("\n")
            f.write(missing_extra + "\n")

    total_added = 0
    for name, (size, ascent) in FACE_CONFIG.items():
        bmp_re = re.compile(
            rf"(static const uint8_t s_bmp_{name}\[)(\d+)(\]\s*=\s*\{{)(.*?)(\n\}};)",
            re.S,
        )
        gl_re = re.compile(
            rf"(static const mp_glyph_t s_gl_{name}\[)(\d+)(\]\s*=\s*\{{)(.*?)(\n\}};)",
            re.S,
        )
        m_bmp = bmp_re.search(src)
        m_gl = gl_re.search(src)
        if not m_bmp or not m_gl:
            raise SystemExit(f"Could not locate face {name} in {FONT_C}")

        bmp_bytes = bytearray(int(x, 16) for x in re.findall(r"0x[0-9A-Fa-f]{2}", m_bmp.group(4)))
        gl_entries = []
        existing_cps = set()
        raw_records = []
        for m in re.finditer(
            r"\{0x([0-9A-Fa-f]+)u,\s*(\d+)u,\s*(\d+)u,\s*(\d+)u,\s*(-?\d+),\s*(-?\d+),\s*(\d+)u,\s*(\d+)u\}",
            m_gl.group(4),
        ):
            cp = int(m.group(1), 16)
            off = int(m.group(2))
            gw = int(m.group(3))
            gh = int(m.group(4))
            xoff = int(m.group(5))
            yoff = int(m.group(6))
            adv = int(m.group(7))
            rle = int(m.group(8))
            byte_len = rle if rle else (((gw + 1) // 2) * gh)
            slice_bytes = bytes(bmp_bytes[off:off + byte_len])
            existing_cps.add(cp)
            raw_records.append((cp, gw, gh, xoff, yoff, adv, rle, slice_bytes))

        ft = ImageFont.truetype(str(font_path), size)
        added = 0
        for ch in sorted(set(VI_CHARS)):
            cp = ord(ch)
            if cp in existing_cps:
                continue
            gw, gh, xoff, yoff, adv, data = rasterize_char(ft, ch, size, ascent)
            packed = encode_rows(data, (gw + 1) // 2) if data else data
            rle_size = len(packed) if len(packed) < len(data) else 0
            slice_bytes = bytes(packed if rle_size else data)
            raw_records.append((cp, gw, gh, xoff, yoff, adv, rle_size, slice_bytes))
            existing_cps.add(cp)
            added += 1

        if added == 0:
            print(f"[{name}] already contains all Vietnamese glyphs")
            continue

        raw_records.sort(key=lambda e: e[0])
        new_bmp = bytearray()
        for cp, gw, gh, xoff, yoff, adv, rle, slice_bytes in raw_records:
            off = len(new_bmp)
            new_bmp.extend(slice_bytes)
            gl_entries.append((cp, off, gw, gh, xoff, yoff, adv, rle))
        bmp_bytes = new_bmp
        bmp_lines = []
        for i in range(0, len(bmp_bytes), 16):
            chunk = ", ".join(f"0x{b:02X}" for b in bmp_bytes[i:i + 16])
            bmp_lines.append(f"    {chunk},")
        new_bmp_block = f"{m_bmp.group(1)}{len(bmp_bytes)}{m_bmp.group(3)}\n" + "\n".join(bmp_lines) + m_bmp.group(5)

        gl_lines = [
            f"    {{0x{cp:04X}u, {off}u, {gw}u, {gh}u, {xoff}, {yoff}, {adv}u, {rle}u}},"
            for cp, off, gw, gh, xoff, yoff, adv, rle in gl_entries
        ]
        new_gl_block = f"{m_gl.group(1)}{len(gl_entries)}{m_gl.group(3)}\n" + "\n".join(gl_lines) + m_gl.group(5)

        src = src[:m_bmp.start()] + new_bmp_block + src[m_bmp.end():]
        m_gl = gl_re.search(src)
        src = src[:m_gl.start()] + new_gl_block + src[m_gl.end():]

        # Update glyph_count in g_mp_fonts[MP_FONT_*]
        old_cnt = int(m_gl.group(2))
        src = re.sub(
            rf"(\{{(?:\d+u,\s*){{2}}){old_cnt}u(,\s*s_gl_{name},\s*s_bmp_{name}\}})",
            rf"\g<1>{len(gl_entries)}u\g<2>",
            src,
        )
        total_added += added
        print(f"[{name}] +{added} Vietnamese glyphs -> total {len(gl_entries)} glyphs, {len(bmp_bytes)} bmp bytes")

    FONT_C.write_text(src, encoding="utf-8")
    print(f"Done. Added {total_added} glyph records across sm/body/lg using {font_path.name}.")


if __name__ == "__main__":
    main()
