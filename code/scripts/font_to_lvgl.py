#!/usr/bin/env python3
"""Rasterise TTF/OTF fonts to LVGL C fonts at the target format, from one manifest.

Regenerate everything:   python3 code/scripts/font_to_lvgl.py --all       (--check = diff only)
Manifest:                code/app/fonts/fonts.toml (font, size, glyph set, format, colours, licence)
Single font (legacy):    font_to_lvgl.py <ttf> <out.c> --size 108 --name font_x --chars " 0123" [--bpp 2]

Formats (manifest `format`):
- a8 / a4 / a2 / a1: LVGL fmt_txt mask fonts (a1 is rendered with FreeType monochrome hinting). a8 is static (no per-glyph decode, blended
  straight from flash); a4/a2/a1 are decoded to A8 per glyph per render band.
- rgb565: glyph ink boxes pre-composited fg over bg, drawn as image glyphs (aw_rfont.c).
  Only valid on a flat `bg` of that exact colour.
- Glyph set: ascii + chars + extra + literals in `strings_from` + `syms` + `alias`.
- strips = H: each char becomes strips H rows tall at 0xE000 + 16*index + strip (see screen_dmm.c).
- tight / pad / digits_pad: narrow '.', '-' advance; tabular digits.
- syms: procedural DC/AC/diode/continuity glyphs (own drawing, no font licence).
- alias: draw U+xxxx from another font under a different code (e.g. LV_SYMBOL_* private-use);
  with `macro` it is kept only if that macro appears in strings_from.
Log: <repo>/tmp/logs/font_to_lvgl.log
"""
import argparse
import logging
import os
import re
import subprocess
import sys
import tomllib
from dataclasses import dataclass, field
from pathlib import Path

from font_emit import (SYM_CODE, c_literals, draw_sym, emit_565, pack, preview, registry,  # noqa: E402
                       sample_cost, sym_header)
FONT_DIRS = ["/usr/share/fonts/google-noto", "/usr/share/fonts/truetype/noto",
             "/usr/share/fonts/noto", "/usr/share/fonts/dejavu-sans-fonts"]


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


def find_ttf(name: str, extra_dirs) -> Path:
    p = Path(name)
    if p.is_absolute() and p.exists():
        return p
    for d in [*extra_dirs, *os.environ.get("AWTO_FONT_DIRS", "").split(":"), *FONT_DIRS]:
        if d and (Path(d) / name).exists():
            return Path(d) / name
    raise SystemExit(f"font {name} not found (set AWTO_FONT_DIRS or manifest font_dirs)")


_CMAPS: dict = {}


def has_glyph(path: Path, cp: int) -> bool:
    if path not in _CMAPS:
        from fontTools.ttLib import TTFont
        _CMAPS[path] = TTFont(str(path), fontNumber=0).getBestCmap()
    return cp in _CMAPS[path]


def parse_cp(s) -> int:
    if isinstance(s, int):
        return s
    s = str(s)
    return int(s[2:], 16) if s.upper().startswith("U+") else ord(s)


@dataclass
class Spec:
    name: str
    ttf: str
    out: str
    size: int = 12
    fmt: str = "a2"
    ascii: bool = False
    chars: str = ""
    extra: str = ""
    strings_from: list = field(default_factory=list)
    syms: list = field(default_factory=list)
    alias: list = field(default_factory=list)      # [{cp, ttf, as}]; `as` = code used in the font
    tight: str = ""
    pad: int = 2
    digits_pad: int = -1
    strips: int = 0
    fg: str = "#ffffff"
    bg: str = "#000000"
    licence: str = ""
    sample: str = ""
    font_dirs: list = field(default_factory=list)

    @property
    def bpp(self) -> int:
        return 16 if self.fmt == "rgb565" else int(self.fmt[1:])


@dataclass
class Glyph:
    cp: int
    adv: int
    w: int = 0
    h: int = 0
    ox: int = 0
    oy: int = 0
    px: list = field(default_factory=list)   # alpha 0..255, row-major w*h
    label: str = ""


def glyph_set(spec: Spec, base: Path):
    """-> (sorted code points, {code: (ttf path or None, source cp)} for aliased glyphs)."""
    cps = set()
    if spec.ascii:
        cps |= set(range(0x20, 0x7F))
    cps |= {ord(c) for c in spec.chars + spec.extra}
    used = set()
    for pat in spec.strings_from:
        for f in sorted(base.glob(pat)):
            text = f.read_text(encoding="utf-8", errors="ignore")
            cps |= {ord(c) for c in c_literals(text)}
            used |= set(re.findall(r"LV_SYMBOL_\w+", text))
    alias = {}
    for a in spec.alias:
        if spec.strings_from and a.get("macro") and a["macro"] not in used:
            continue
        code = parse_cp(a["as"]) if "as" in a else parse_cp(a["cp"])
        alias[code] = (find_ttf(a["ttf"], spec.font_dirs) if "ttf" in a else None, parse_cp(a["cp"]))
        cps.add(code)
    for s in spec.syms:
        cps.add(SYM_CODE[s])
    return sorted(cps), alias


def render(spec: Spec, base: Path):
    """All glyphs of the spec, plus the font metrics."""
    from PIL import Image, ImageDraw, ImageFont
    ttf = find_ttf(spec.ttf, spec.font_dirs)
    font = ImageFont.truetype(str(ttf), spec.size)
    ascent, descent = font.getmetrics()
    line_h = ascent + descent
    cps, alias = glyph_set(spec, base)
    fonts = {}
    sym_of = {code: kind for kind, code in SYM_CODE.items()}

    def draw(cp):
        if cp in sym_of:
            return draw_sym(sym_of[cp], spec.size, ascent, line_h)
        src_ttf, src_cp = alias.get(cp, (None, cp))
        use = ttf if src_ttf is None else src_ttf
        if not has_glyph(use, src_cp):
            logging.warning("%s: U+%04X not in %s, skipped", spec.name, src_cp, use.name)
            return None
        f = font if use == ttf else fonts.setdefault(use, ImageFont.truetype(str(use), spec.size))
        adv = round(f.getlength(chr(src_cp)))
        img = Image.new("L", (adv + spec.size, line_h), 0)
        dr = ImageDraw.Draw(img)
        if spec.bpp == 1:
            dr.fontmode = "1"   # FreeType monochrome target: hinted outlines snapped to the pixel grid, no AA threshold
        if use == ttf:
            dr.text((0, 0), chr(src_cp), font=f, fill=255)
        else:
            dr.text((0, ascent), chr(src_cp), font=f, fill=255, anchor="ls")
        return img, adv

    drawn = {cp: draw(cp) for cp in cps}
    cps = [cp for cp in cps if drawn[cp] is not None]
    digits = [cp for cp in cps if chr(cp).isdigit() and cp < 0x80]
    dig_w = 0
    for cp in digits:
        bb = drawn[cp][0].getbbox()
        dig_w = max(dig_w, bb[2] - bb[0])
    glyphs, cells = [], {}
    for cp in cps:
        ch = chr(cp)
        img, adv = drawn[cp]
        bbox = img.getbbox()
        if not bbox:
            glyphs.append(Glyph(cp, adv, label=ch))
            continue
        x0, y0, x1, y1 = bbox
        ox = x0
        if ch in spec.tight:
            adv, ox = (x1 - x0) + 2 * spec.pad, spec.pad
        elif cp in digits and spec.digits_pad >= 0:
            adv = dig_w + 2 * spec.digits_pad
            ox = (adv - (x1 - x0)) // 2
        px = [img.getpixel((x, y)) for y in range(y0, y1) for x in range(x0, x1)]
        g = Glyph(cp, adv, x1 - x0, y1 - y0, ox, ascent - y1, px, ch)
        glyphs.append(g)
        cells[cp] = (img, bbox, g)
    if cells:  # line box from the ink actually used, not the TTF's ascent+descent
        up = max(ascent - bb[1] for _, bb, _ in cells.values())
        dn = max(0, max(bb[3] - ascent for _, bb, _ in cells.values()))
        line_h, descent = up + dn, dn
    meta = dict(line_h=line_h, descent=descent, ttf=ttf)
    if spec.strips:
        glyphs, meta = to_strips(spec, glyphs, cells, meta)
    return glyphs, meta


def to_strips(spec, glyphs, cells, meta):
    H = spec.strips
    top = min(b[1] for _, b, _ in cells.values())
    bot = max(b[3] for _, b, _ in cells.values())
    n = -(-(bot - top) // H)
    chars = "".join(chr(g.cp) for g in glyphs)
    out = []
    for ci, g in enumerate(glyphs):
        cell = cells.get(g.cp)
        for k in range(n):
            cp = 0xE000 + 16 * ci + k
            label = f"{chr(g.cp)}{k}"
            if cell is None:
                out.append(Glyph(cp, g.adv, label=label))
                continue
            img, (x0, _, _, _), gg = cell
            r0 = top + k * H
            sl = img.crop((0, r0, img.width, r0 + H))
            sb = sl.getbbox()
            if not sb:
                out.append(Glyph(cp, gg.adv, label=label))
                continue
            sx0, sy0, sx1, sy1 = sb
            px = [sl.getpixel((x, y)) for y in range(sy0, sy1) for x in range(sx0, sx1)]
            out.append(Glyph(cp, gg.adv, sx1 - sx0, sy1 - sy0, gg.ox + sx0 - x0, H - sy1, px, label))
    meta = dict(meta, line_h=H, descent=0, strip_chars=chars, strip_n=n, strip_ink=bot - top)
    return out, meta


def emit(spec: Spec, glyphs, meta):
    """-> (C source text, flash bytes)."""
    label = "rgb565" if spec.fmt == "rgb565" else f"{spec.bpp} bpp"
    hdr = (f"/* Generated by code/scripts/font_to_lvgl.py from {meta['ttf'].name}, {spec.size} px, "
           f"{label}; do not edit. */\n")
    if spec.licence:
        hdr += f"/* Source font licence: {spec.licence} */\n"
    if spec.fmt == "rgb565":
        return emit_565(spec, glyphs, meta, hdr)
    bpp, cps = spec.bpp, [g.cp for g in glyphs]
    bitmap, dscs = bytearray(), []
    for g in glyphs:
        dscs.append((len(bitmap), g))
        if g.h:
            bitmap += pack([v >> (8 - bpp) for v in g.px], bpp)
    rows = [", ".join(f"0x{b:02x}" for b in bitmap[i:i + 16]) for i in range(0, len(bitmap), 16)]
    gl = "\n".join(f"    {{.bitmap_index = {bi}, .adv_w = {g.adv * 16}, .box_w = {g.w}, .box_h = {g.h}, "
                   f".ofs_x = {g.ox}, .ofs_y = {g.oy}}}, /* {g.label!r} */" for bi, g in dscs)
    stride = ", .stride = 1" if bpp == 8 else ""
    extra = ""
    if spec.strips:
        extra = (f'\nconst char {spec.name}_chars[] = "{meta["strip_chars"]}";\n'
                 f"const uint8_t {spec.name}_strips = {meta['strip_n']};\n"
                 f"const uint8_t {spec.name}_ink_h = {meta['strip_ink']};\n")
    n = len(cps)
    nbytes = len(bitmap) + (n + 1) * 12 + n * 2 + 44 + 24 + 20
    text = (hdr + "#include <lvgl.h>\n\n"
            "static const uint8_t glyph_bitmap[] = {\n    " + ",\n    ".join(rows) + "\n};\n\n"
            "static const lv_font_fmt_txt_glyph_dsc_t glyph_dsc[] = {\n"
            "    {.bitmap_index = 0, .adv_w = 0, .box_w = 0, .box_h = 0, .ofs_x = 0, .ofs_y = 0},\n"
            f"{gl}\n}};\n\n"
            "static const uint16_t unicode_list[] = {"
            + ", ".join(str(c - cps[0]) for c in cps) + "};\n\n"
            "static const lv_font_fmt_txt_cmap_t cmaps[] = {\n"
            f"    {{.range_start = {cps[0]}, .range_length = {cps[-1] - cps[0] + 1}, .glyph_id_start = 1,\n"
            f"     .unicode_list = unicode_list, .glyph_id_ofs_list = NULL, .list_length = {n},\n"
            "     .type = LV_FONT_FMT_TXT_CMAP_SPARSE_TINY},\n};\n\n"
            "static const lv_font_fmt_txt_dsc_t font_dsc = {\n"
            "    .glyph_bitmap = glyph_bitmap, .glyph_dsc = glyph_dsc, .cmaps = cmaps,\n"
            f"    .kern_dsc = NULL, .kern_scale = 0, .cmap_num = 1, .bpp = {bpp}{stride},\n"
            "    .kern_classes = 0, .bitmap_format = 0,\n};\n\n"
            f"const lv_font_t {spec.name} = {{\n"
            "    .get_glyph_dsc = lv_font_get_glyph_dsc_fmt_txt,\n"
            "    .get_glyph_bitmap = lv_font_get_bitmap_fmt_txt,\n"
            f"    .line_height = {meta['line_h']},\n    .base_line = {meta['descent']},\n"
            "    .subpx = LV_FONT_SUBPX_NONE,\n"
            "    .underline_position = 0,\n    .underline_thickness = 0,\n"
            "    .static_bitmap = 1,\n    .dsc = &font_dsc,\n    .fallback = NULL,\n"
            "    .user_data = NULL,\n};\n" + extra)
    return text, nbytes


def build(spec, base, prev=None):
    glyphs, meta = render(spec, base)
    text, nbytes = emit(spec, glyphs, meta)
    logging.info("%s: %s %d px, %d glyphs, %d B flash, ink boxes %d px, line %d px",
                 spec.name, spec.fmt, spec.size, len(glyphs), nbytes,
                 sum(g.w * g.h for g in glyphs), meta["line_h"])
    sample_cost(spec, glyphs)
    if prev:
        preview(spec, glyphs, prev)
    return text, nbytes


def write_or_check(path: Path, text: str, check: bool) -> int:
    if check:
        same = path.exists() and path.read_text() == text
        if not same:
            logging.error("out of date: %s", path)
        return 0 if same else 1
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text)
    return 0


def run_manifest(path: Path, check: bool, prev=None) -> int:
    root = repo_root()
    cfg = tomllib.loads(path.read_text())
    base = root / cfg.pop("base", "code/app")
    gen_dir = base / cfg.pop("gen_dir", "src/fonts")
    fonts = cfg.pop("font")
    specs, sizes, bad, listed = [], {}, 0, []
    for f in fonts:
        listed.append(f.pop("diag", True))
        f["fmt"] = f.pop("format")
        spec = Spec(**{**cfg, **f})
        text, nbytes = build(spec, base, prev)
        sizes[spec.name] = nbytes
        specs.append(spec)
        bad += write_or_check(base / spec.out, text, check)
    reg = [s for s, on in zip(specs, listed) if on]
    bad += write_or_check(gen_dir / "aw_fonts_gen.c", registry(reg, sizes), check)
    bad += write_or_check(gen_dir / "aw_font_syms.h", sym_header(), check)
    return 1 if bad else 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("ttf", nargs="?")
    ap.add_argument("out", nargs="?", type=Path)
    ap.add_argument("--all", action="store_true", help="regenerate every font in the manifest")
    ap.add_argument("--check", action="store_true", help="fail if generated files differ (implies --all)")
    ap.add_argument("--manifest", type=Path)
    ap.add_argument("--preview", type=Path, help="with --all: write glyph contact sheets (PNG) here")
    ap.add_argument("--size", type=int, default=12)
    ap.add_argument("--name", default="font_mono_12")
    ap.add_argument("--bpp", type=int, default=2, choices=(1, 2, 4, 8))
    ap.add_argument("--chars", default="".join(chr(c) for c in range(0x20, 0x7F)))
    ap.add_argument("--tight", default="")
    ap.add_argument("--pad", type=int, default=2)
    ap.add_argument("--digits-pad", type=int, default=-1)
    ap.add_argument("--strips", type=int, default=0)
    args = ap.parse_args()

    root = repo_root()
    log_dir = root / "tmp" / "logs"
    log_dir.mkdir(parents=True, exist_ok=True)
    logging.basicConfig(level=logging.INFO, format="%(asctime)s %(message)s",
                        handlers=[logging.FileHandler(log_dir / "font_to_lvgl.log"),
                                  logging.StreamHandler(sys.stdout)])
    if args.all or args.check or args.manifest:
        return run_manifest(args.manifest or root / "code/app/fonts/fonts.toml", args.check, args.preview)
    if not (args.ttf and args.out):
        ap.error("give <ttf> <out.c>, or --all")
    spec = Spec(name=args.name, ttf=args.ttf, out=str(args.out), size=args.size, fmt=f"a{args.bpp}",
                chars=args.chars, tight=args.tight, pad=args.pad, digits_pad=args.digits_pad,
                strips=args.strips)
    text, _ = build(spec, root)
    args.out.write_text(text)
    return 0


if __name__ == "__main__":
    sys.exit(main())
