"""Emit helpers for font_to_lvgl.py: bit packing, procedural symbols, RGB565 fonts, registry, previews."""
import logging
import re
from pathlib import Path

SYM_CODE = {"dc": 0xE100, "ac": 0xE101, "diode": 0xE102, "cont": 0xE103}


def pack(values, bpp):
    out, acc, nbits = bytearray(), 0, 0
    for v in values:
        acc = (acc << bpp) | v
        nbits += bpp
        if nbits == 8:
            out.append(acc)
            acc, nbits = 0, 0
    if nbits:
        out.append(acc << (8 - nbits))
    return out


def c_literals(text: str) -> str:
    """Characters of every C string literal in text (escapes decoded, \\xNN as UTF-8 bytes)."""
    chars = []
    for m in re.finditer(r'"((?:\\.|[^"\\\n])*)"', text):
        raw, buf, i = m.group(1), bytearray(), 0
        while i < len(raw):
            c = raw[i]
            if c == "\\" and i + 1 < len(raw):
                e = raw[i + 1]
                if e == "x":
                    j = i + 2
                    while j < len(raw) and j < i + 4 and raw[j] in "0123456789abcdefABCDEF":
                        j += 1
                    buf.append(int(raw[i + 2:j], 16))
                    i = j
                    continue
                buf += {"n": b"\n", "t": b"\t", "\\": b"\\", '"': b'"'}.get(e, e.encode())
                i += 2
                continue
            buf += c.encode()
            i += 1
        chars += [ch for ch in buf.decode("utf-8", "ignore") if ch >= " "]
    return "".join(chars)


def draw_sym(kind: str, size: int, ascent: int, line_h: int):
    """Procedural symbol on an (adv, line_h) canvas, supersampled; ink between baseline and cap height."""
    import math
    from PIL import Image, ImageDraw
    k = 4
    adv = round(size * (0.62 if kind in ("dc", "ac") else 0.9))
    img = Image.new("L", (adv * k, line_h * k), 0)
    d = ImageDraw.Draw(img)
    cap = round(size * 0.72)
    base, top = ascent * k, (ascent - cap) * k
    t = max(1, round(size / 10)) * k
    x0, x1 = round(adv * 0.08) * k, (adv - round(adv * 0.08)) * k
    mid = (top + base) // 2
    if kind == "dc":
        d.rectangle((x0, mid - t * 2, x1, mid - t * 2 + t - 1), fill=255)
        seg = (x1 - x0) / 5
        for i in range(3):
            xa = x0 + i * 2 * seg
            d.rectangle((xa, mid + t, xa + seg, mid + 2 * t - 1), fill=255)
    elif kind == "ac":
        pts = [(x0 + (x1 - x0) * i / 40, mid - math.sin(2 * math.pi * i / 40) * cap * k / 3.2)
               for i in range(41)]
        d.line(pts, fill=255, width=t, joint="curve")
    elif kind == "diode":
        xa, xb = x0 + (x1 - x0) * 0.25, x0 + (x1 - x0) * 0.72
        d.line((x0, mid, xa, mid), fill=255, width=t)
        d.polygon([(xa, top), (xa, base), (xb, mid)], fill=255)
        d.line((xb, top, xb, base), fill=255, width=t)
        d.line((xb, mid, x1, mid), fill=255, width=t)
    elif kind == "cont":
        r = max(2, size // 12) * k
        cx = x0 + r
        d.ellipse((cx - r, mid - r, cx + r, mid + r), fill=255)
        for i in (1, 2):
            rr = r + i * (x1 - x0 - 2 * r) // 3
            d.arc((cx - rr, mid - rr, cx + rr, mid + rr), -50, 50, fill=255, width=t)
    return img.resize((adv, line_h), Image.LANCZOS), adv


def rgb565(spec, a):
    f = [int(spec.fg[i:i + 2], 16) for i in (1, 3, 5)]
    b = [int(spec.bg[i:i + 2], 16) for i in (1, 3, 5)]
    c = [b[i] + (f[i] - b[i]) * a // 255 for i in range(3)]
    return ((c[0] >> 3) << 11) | ((c[1] >> 2) << 5) | (c[2] >> 3)


def emit_565(spec, glyphs, meta, hdr):
    if spec.strips:
        raise SystemExit(f"{spec.name}: strips not supported for rgb565")
    nbytes, arrs, descs = 0, [], []
    for i, g in enumerate(glyphs):
        if g.h:
            words = [rgb565(spec, a) for a in g.px]
            arrs.append(f"static const uint16_t g{i}[] = {{"
                        + ", ".join(f"0x{w:04x}" for w in words) + "};\n")
            nbytes += len(words) * 2
        data = f"(const uint8_t *)g{i}" if g.h else "NULL"
        descs.append(
            f"    {{.cp = {g.cp}, .ox = {g.ox}, .oy = {g.oy}, .adv = {g.adv},\n"
            f"     .img = {{.header = {{.magic = LV_IMAGE_HEADER_MAGIC, .cf = LV_COLOR_FORMAT_RGB565, "
            f".w = {g.w}, .h = {g.h}, .stride = {g.w * 2}}},\n"
            f"             .data_size = {g.w * g.h * 2}, .data = {data}}}}}, /* {g.label!r} */")
    nbytes += len(glyphs) * 40 + 24
    text = (hdr + '#include "fonts/aw_rfont.h"\n\n' + "".join(arrs) +
            "\nstatic const aw_rglyph_t glyphs[] = {\n" + "\n".join(descs) + "\n};\n\n"
            f"static const aw_rfont_t rfont = {{.glyphs = glyphs, .n = {len(glyphs)}}};\n\n"
            f"const lv_font_t {spec.name} = {{\n"
            "    .get_glyph_dsc = aw_rfont_get_glyph_dsc,\n"
            "    .get_glyph_bitmap = aw_rfont_get_glyph_bitmap,\n"
            f"    .line_height = {meta['line_h']},\n    .base_line = {meta['descent']},\n"
            "    .subpx = LV_FONT_SUBPX_NONE,\n    .static_bitmap = 1,\n"
            "    .dsc = &rfont,\n};\n")
    return text, nbytes


def registry(specs, sizes):
    """aw_fonts_gen.c: one row per generated font for the diag Fonts page."""
    lines = ["/* Generated by code/scripts/font_to_lvgl.py --all; do not edit. */",
             '#include "fonts/aw_fonts.h"', ""]
    lines += [f"extern const lv_font_t {s.name};" for s in specs]
    lines += ["", "const aw_font_info_t aw_fonts[] = {"]
    for s in specs:
        sample = s.sample.replace("\\", "\\\\").replace('"', '\\"')
        lines.append(f'    {{"{s.name}", &{s.name}, {s.size}, {s.bpp}, {sizes[s.name]}, "{sample}"}},')
    lines += ["};", f"const unsigned int aw_fonts_n = {len(specs)};", ""]
    return "\n".join(lines)


def sym_header():
    lines = ["/* Generated by code/scripts/font_to_lvgl.py --all; do not edit. */",
             "#ifndef AW_FONT_SYMS_H", "#define AW_FONT_SYMS_H", ""]
    for kind, code in SYM_CODE.items():
        enc = "".join(f"\\x{x:02x}" for x in chr(code).encode())
        lines.append(f'#define AW_SYM_{kind.upper()} "{enc}"')
    lines += ['#define AW_SYM_OHM "\\xce\\xa9"', '#define AW_SYM_MICRO "\\xc2\\xb5"',
              '#define AW_SYM_DEG "\\xc2\\xb0"', "", "#endif", ""]
    return "\n".join(lines)


def sample_cost(spec, glyphs):
    """Derived work per sample line: ink-box px and the path LVGL takes (counts, not cycles)."""
    if not spec.sample or spec.strips:
        return
    by = {g.cp: g for g in glyphs}
    px = sum(by[ord(c)].w * by[ord(c)].h for c in spec.sample if ord(c) in by)
    path = {8: "A8 raw blend, no decode", 16: "RGB565 image copy, no blend"}.get(
        spec.bpp, "decode to A8 per glyph, then blend")
    logging.info("%s: sample %r = %d ink-box px, %s", spec.name, spec.sample, px, path)


def preview(spec, glyphs, out_dir: Path):
    """Contact sheet of our rendered glyphs (x3), strips fonts skipped."""
    from PIL import Image
    if spec.strips:
        return
    cell = max(max((g.w for g in glyphs), default=1), spec.size) + 2
    rowh = max(max((g.h for g in glyphs), default=1), spec.size) + 2
    cols = 24
    rows = -(-len(glyphs) // cols)
    img = Image.new("RGB", (cols * cell, rows * rowh), (0, 0, 0))
    fg = tuple(int(spec.fg[i:i + 2], 16) for i in (1, 3, 5))
    for i, g in enumerate(glyphs):
        for k, a in enumerate(g.px):
            img.putpixel(((i % cols) * cell + 1 + k % g.w, (i // cols) * rowh + 1 + k // g.w),
                         tuple(a * c // 255 for c in fg))
    out_dir.mkdir(parents=True, exist_ok=True)
    img.resize((img.width * 3, img.height * 3), Image.NEAREST).save(out_dir / f"{spec.name}.png")
