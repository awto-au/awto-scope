#!/usr/bin/env python3
"""Rasterise a TTF to an LVGL fmt_txt font C file, using PIL/FreeType.

- --chars limits the glyph set (sparse cmap), e.g. a big digits-only readout font.
- --tight CHARS: those glyphs get advance = ink width + 2 x --pad (e.g. a narrow ".").
- --digits-pad N: 0-9 share advance = widest digit ink + 2N, centred (tabular, no slack).
- Advance rounded to whole pixels. Bitmaps plain (bitmap_format 0), packed at --bpp.
- --strips H: each char becomes horizontal strips H rows tall, codepoint 0xE000 + 16*index + strip,
  tiled from the topmost ink row; line_height = H. LVGL decodes a whole glyph in every render band
  it crosses, so short strips are decoded about once. Emits <name>_chars/_strips/_ink_h.

Usage: font_to_lvgl.py <ttf> <out.c> --size 108 --name font_dmm_108 --chars " -.0123456789OL" [--bpp 2]
Log: <repo>/tmp/logs/font_to_lvgl.log
"""
import argparse
import logging
import os
import subprocess
import sys
from pathlib import Path


def repo_root() -> Path:
    env = os.environ.get("AWTO_SCOPE_REPO")
    if env:
        return Path(env)
    try:
        out = subprocess.run(["git", "rev-parse", "--show-toplevel"], cwd=Path(__file__).parent,
                             capture_output=True, text=True, check=True).stdout.strip()
        return Path(out)
    except (subprocess.CalledProcessError, FileNotFoundError):
        return Path(__file__).resolve().parents[2]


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


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("ttf", type=Path)
    ap.add_argument("out", type=Path)
    ap.add_argument("--size", type=int, default=12)
    ap.add_argument("--name", default="font_mono_12")
    ap.add_argument("--bpp", type=int, default=2, choices=(1, 2, 4, 8))
    ap.add_argument("--chars", default="".join(chr(c) for c in range(0x20, 0x7F)))
    ap.add_argument("--tight", default="")
    ap.add_argument("--pad", type=int, default=2)
    ap.add_argument("--digits-pad", type=int, default=-1)
    ap.add_argument("--strips", type=int, default=0)
    args = ap.parse_args()

    log_dir = repo_root() / "tmp" / "logs"
    log_dir.mkdir(parents=True, exist_ok=True)
    logging.basicConfig(level=logging.INFO, format="%(asctime)s %(message)s",
                        handlers=[logging.FileHandler(log_dir / "font_to_lvgl.log"),
                                  logging.StreamHandler(sys.stdout)])

    from PIL import Image, ImageDraw, ImageFont

    font = ImageFont.truetype(str(args.ttf), args.size)
    ascent, descent = font.getmetrics()
    line_h = ascent + descent
    shift = 8 - args.bpp
    bitmap, dscs, advs, cells = bytearray(), [], set(), []
    cps = sorted({ord(c) for c in args.chars})

    def ink(ch):
        img = Image.new("L", (args.size * 2, line_h), 0)
        ImageDraw.Draw(img).text((0, 0), ch, font=font, fill=255)
        return img.getbbox()
    dig_w = max(ink(c)[2] - ink(c)[0] for c in "0123456789")
    for cp in cps:
        ch = chr(cp)
        adv = round(font.getlength(ch))
        advs.add(adv)
        img = Image.new("L", (adv + args.size, line_h), 0)
        ImageDraw.Draw(img).text((0, 0), ch, font=font, fill=255)
        bbox = img.getbbox()
        if not bbox:
            dscs.append((len(bitmap), adv, 0, 0, 0, 0, ch))
            continue
        x0, y0, x1, y1 = bbox
        px = [img.getpixel((x, y)) >> shift for y in range(y0, y1) for x in range(x0, x1)]
        ox = x0
        if ch in args.tight:
            adv, ox = (x1 - x0) + 2 * args.pad, args.pad
            advs.add(adv)
        elif ch.isdigit() and args.digits_pad >= 0:
            adv = dig_w + 2 * args.digits_pad
            ox = (adv - (x1 - x0)) // 2
            advs.add(adv)
        if args.strips:
            cells.append((ch, img, bbox, adv, ox))
            continue
        dscs.append((len(bitmap), adv, x1 - x0, y1 - y0, ox, ascent - y1, ch))
        bitmap += pack(px, args.bpp)
    strip_extra = ""
    if args.strips:
        H = args.strips
        top = min(b[1] for _, _, b, _, _ in cells)
        bot = max(b[3] for _, _, b, _, _ in cells)
        n = -(-(bot - top) // H)
        chars = "".join(chr(c) for c in cps)
        dscs, cps = [], []
        for ci, ch in enumerate(chars):
            cell = next((c for c in cells if c[0] == ch), None)
            for k in range(n):
                cps.append(0xE000 + 16 * ci + k)
                if cell is None:   # blank char (space)
                    dscs.append((len(bitmap), round(font.getlength(ch)), 0, 0, 0, 0, f"{ch}{k}"))
                    continue
                _, img, (x0, _, _, _), adv, ox = cell
                r0 = top + k * H
                sl = img.crop((0, r0, img.width, r0 + H))
                sb = sl.getbbox()
                if not sb:
                    dscs.append((len(bitmap), adv, 0, 0, 0, 0, f"{ch}{k}"))
                    continue
                sx0, sy0, sx1, sy1 = sb
                px = [sl.getpixel((x, y)) >> shift for y in range(sy0, sy1) for x in range(sx0, sx1)]
                dscs.append((len(bitmap), adv, sx1 - sx0, sy1 - sy0, ox + sx0 - x0, H - sy1, f"{ch}{k}"))
                bitmap += pack(px, args.bpp)
        line_h, descent = H, 0
        strip_extra = (f"\nconst char {args.name}_chars[] = {chars!r};\n".replace("'", '"')
                       + f"const uint8_t {args.name}_strips = {n};\n"
                       + f"const uint8_t {args.name}_ink_h = {bot - top};\n")
        logging.info("strips: %d x %d rows, ink %d rows", n, H, bot - top)

    rows = [", ".join(f"0x{b:02x}" for b in bitmap[i:i + 16]) for i in range(0, len(bitmap), 16)]
    glyphs = "\n".join(
        f"    {{.bitmap_index = {bi}, .adv_w = {a * 16}, .box_w = {w}, .box_h = {h}, "
        f".ofs_x = {ox}, .ofs_y = {oy}}}, /* {ch!r} */" for bi, a, w, h, ox, oy, ch in dscs)
    args.out.write_text(
        f"/* Generated by code/scripts/font_to_lvgl.py from {args.ttf.name}, {args.size} px, "
        f"{args.bpp} bpp; do not edit. */\n"
        "#include <lvgl.h>\n\n"
        "static const uint8_t glyph_bitmap[] = {\n    " + ",\n    ".join(rows) + "\n};\n\n"
        "static const lv_font_fmt_txt_glyph_dsc_t glyph_dsc[] = {\n"
        "    {.bitmap_index = 0, .adv_w = 0, .box_w = 0, .box_h = 0, .ofs_x = 0, .ofs_y = 0},\n"
        f"{glyphs}\n}};\n\n"
        "static const uint16_t unicode_list[] = {"
        + ", ".join(str(c - cps[0]) for c in cps) + "};\n\n"
        "static const lv_font_fmt_txt_cmap_t cmaps[] = {\n"
        f"    {{.range_start = {cps[0]}, .range_length = {cps[-1] - cps[0] + 1}, .glyph_id_start = 1,\n"
        f"     .unicode_list = unicode_list, .glyph_id_ofs_list = NULL, .list_length = {len(cps)},\n"
        "     .type = LV_FONT_FMT_TXT_CMAP_SPARSE_TINY},\n};\n\n"
        "static const lv_font_fmt_txt_dsc_t font_dsc = {\n"
        "    .glyph_bitmap = glyph_bitmap, .glyph_dsc = glyph_dsc, .cmaps = cmaps,\n"
        f"    .kern_dsc = NULL, .kern_scale = 0, .cmap_num = 1, .bpp = {args.bpp},\n"
        "    .kern_classes = 0, .bitmap_format = 0,\n};\n\n"
        f"const lv_font_t {args.name} = {{\n"
        "    .get_glyph_dsc = lv_font_get_glyph_dsc_fmt_txt,\n"
        "    .get_glyph_bitmap = lv_font_get_bitmap_fmt_txt,\n"
        f"    .line_height = {line_h},\n    .base_line = {descent},\n"
        "    .subpx = LV_FONT_SUBPX_NONE,\n"
        "    .underline_position = 0,\n    .underline_thickness = 0,\n"
        "    .static_bitmap = 1,\n    .dsc = &font_dsc,\n    .fallback = NULL,\n"
        "    .user_data = NULL,\n};\n" + strip_extra)
    top = min(line_h - descent - (oy + h) for _, _, w, h, _, oy, _ in dscs if h)
    logging.info("wrote %s: line %d px, base %d, ink top %d px below line top, advances %s, "
                 "bitmap %d B", args.out, line_h, descent, top, sorted(advs), len(bitmap))
    adv_of = {ch: a for _, a, *_r, ch in dscs}
    for sample in ("0.000", "-0.000", "0L"):
        if all(c in adv_of for c in sample):
            logging.info("width %r = %d px", sample, sum(adv_of[c] for c in sample))
    return 0


if __name__ == "__main__":
    sys.exit(main())
