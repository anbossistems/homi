"""Генератор шрифтов LVGL 9 (lv_font_fmt_txt) без сжатия — замена lv_font_conv, которому нужен Node.js.

Растеризация FreeType (как у lv_font_conv), 4 бита на пиксель, bitmap_format = PLAIN:
несжатые буквы рисуются быстрее, и не нужен CONFIG_LV_USE_FONT_COMPRESSED.

Запуск (нужен freetype-py, он есть в C:\\espvenv):
    C:\\espvenv\\Scripts\\python.exe tools\\gen_font.py
"""
import os
import sys

import freetype

HERE = os.path.dirname(os.path.abspath(__file__))
MAIN = os.path.join(HERE, "..", "main")
# Noto Sans (Google Fonts, OFL). Путь можно задать переменной HOMI_FONT.
FONT = os.environ.get("HOMI_FONT") or os.path.expanduser(
    r"~\Documents\Codex\2026-11-28\rfe\work\google-fonts\ofl\notosans\NotoSans[wdth,wght].ttf")

# Непрерывные диапазоны символов: латиница, кириллица и типографские знаки интерфейса.
RANGES = [
    (0x20, 0x7E),      # ASCII
    (0xB0, 0xB0),      # °
    (0xB7, 0xB7),      # ·
    (0x400, 0x4FF),    # кириллица
    (0x2013, 0x2014),  # – —
    (0x2026, 0x2026),  # …
    (0x2116, 0x2116),  # №
]
SIZES = [14, 18, 32]
# Крупные часы заставки: только цифры и двоеточие — 88 px на весь алфавит заняли бы сотни КБ.
CLOCK = ("homi_font_clock", 88, [(0x2D, 0x2D), (0x30, 0x3A)])  # «--:--», пока нет времени


def render(face, code):
    face.load_char(chr(code), freetype.FT_LOAD_RENDER | freetype.FT_LOAD_TARGET_LIGHT)
    g = face.glyph
    bm = g.bitmap
    w, h = bm.width, bm.rows
    px = [[bm.buffer[y * bm.pitch + x] for x in range(w)] for y in range(h)]
    ofs_x, top = g.bitmap_left, g.bitmap_top
    # 8 бит -> 4 бита, затем обрезаем пустые края (как lv_font_conv)
    px = [[(v + 8) // 17 for v in row] for row in px]
    while px and not any(px[0]):
        px.pop(0); top -= 1
    while px and not any(px[-1]):
        px.pop()
    if px:
        while not any(r[0] for r in px):
            px = [r[1:] for r in px]; ofs_x += 1
        while not any(r[-1] for r in px):
            px = [r[:-1] for r in px]
    h = len(px)
    w = len(px[0]) if px else 0
    if w == 0 or h == 0:
        px, w, h, ofs_x, ofs_y = [], 0, 0, 0, 0
    else:
        ofs_y = top - h  # низ рамки относительно базовой линии
    adv = round(g.advance.x / 64 * 16)  # в 1/16 пикселя
    return dict(px=px, w=w, h=h, ofs_x=ofs_x, ofs_y=ofs_y, adv=adv)


def pack(px):
    """Сплошной поток 4-битных значений без выравнивания строк, добивка до байта в конце буквы."""
    nib = [v for row in px for v in row]
    if len(nib) % 2:
        nib.append(0)
    return [(nib[i] << 4) | nib[i + 1] for i in range(0, len(nib), 2)]


def generate(size, name=None, ranges=RANGES):
    name = name or f"homi_font_{size}"
    face = freetype.Face(FONT)
    face.set_pixel_sizes(0, size)

    glyphs, cmaps, bitmap = [], [], []
    gid = 1
    for a, b in ranges:
        cmaps.append((a, b - a + 1, gid))
        for code in range(a, b + 1):
            if face.get_char_index(code) == 0:
                sys.exit(f"В шрифте нет символа U+{code:04X}")
            g = render(face, code)
            g["code"] = code
            g["index"] = len(bitmap)
            bitmap += pack(g["px"])
            glyphs.append(g)
            gid += 1

    y_max = max(g["ofs_y"] + g["h"] for g in glyphs if g["h"])
    y_min = min(g["ofs_y"] for g in glyphs if g["h"])
    line_height, base_line = y_max - y_min, -y_min

    out = []
    w = out.append
    w("/* Сгенерировано tools/gen_font.py — не править руками.")
    w(f" * Noto Sans, {size} px, 4 bpp, без сжатия. Диапазоны: "
      + ", ".join(f"U+{a:04X}-U+{b:04X}" for a, b in ranges) + " */")
    w('#include "lvgl.h"\n')
    w("static const uint8_t glyph_bitmap[] = {")
    for i in range(0, len(bitmap), 16):
        w("    " + ", ".join(f"0x{v:02x}" for v in bitmap[i:i + 16]) + ",")
    w("};\n")
    w("static const lv_font_fmt_txt_glyph_dsc_t glyph_dsc[] = {")
    w("    {.bitmap_index = 0, .adv_w = 0, .box_w = 0, .box_h = 0, .ofs_x = 0, .ofs_y = 0},")
    for g in glyphs:
        w(f"    {{.bitmap_index = {g['index']}, .adv_w = {g['adv']}, .box_w = {g['w']}, .box_h = {g['h']}, "
          f".ofs_x = {g['ofs_x']}, .ofs_y = {g['ofs_y']}}}, /* U+{g['code']:04X} */")
    w("};\n")
    w("static const lv_font_fmt_txt_cmap_t cmaps[] = {")
    for start, length, first in cmaps:
        w(f"    {{.range_start = {start}, .range_length = {length}, .glyph_id_start = {first}, "
          ".unicode_list = NULL, .glyph_id_ofs_list = NULL, .list_length = 0, "
          ".type = LV_FONT_FMT_TXT_CMAP_FORMAT0_TINY},")
    w("};\n")
    w("static const lv_font_fmt_txt_dsc_t font_dsc = {")
    w("    .glyph_bitmap = glyph_bitmap,")
    w("    .glyph_dsc = glyph_dsc,")
    w("    .cmaps = cmaps,")
    w("    .kern_dsc = NULL,")
    w("    .kern_scale = 0,")
    w(f"    .cmap_num = {len(cmaps)},")
    w("    .bpp = 4,")
    w("    .kern_classes = 0,")
    w("    .bitmap_format = LV_FONT_FMT_TXT_PLAIN,")
    w("};\n")
    w(f"const lv_font_t {name} = {{")
    w("    .get_glyph_dsc = lv_font_get_glyph_dsc_fmt_txt,")
    w("    .get_glyph_bitmap = lv_font_get_bitmap_fmt_txt,")
    w(f"    .line_height = {line_height},")
    w(f"    .base_line = {base_line},")
    w("    .subpx = LV_FONT_SUBPX_NONE,")
    w("    .underline_position = -2,")
    w("    .underline_thickness = 1,")
    w("    .dsc = &font_dsc,")
    w("    .fallback = NULL,")
    w("    .user_data = NULL,")
    w("};")

    path = os.path.join(MAIN, f"{name}.c")
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        f.write("\n".join(out) + "\n")
    print(f"{name}: {len(glyphs)} символов, {len(bitmap)} байт, line_height={line_height} base_line={base_line}")


if __name__ == "__main__":
    only_clock = "--clock" in sys.argv
    if not only_clock:
        for s in SIZES:
            generate(s)
    generate(CLOCK[1], CLOCK[0], CLOCK[2])
