#!/usr/bin/env python3
"""Convert 4 tps-gif-pet GIFs and 8 SVG/PNG AI logos into compact RGB565 LVGL 8 C assets."""

from __future__ import annotations

import ctypes
import struct
import urllib.request
from pathlib import Path

from PIL import Image, ImageSequence

REPO_ROOT = Path(__file__).resolve().parent.parent
GIF_DIR = REPO_ROOT / "assets" / "pets"
LOGO_DIR = REPO_ROOT / "assets" / "logos"
OUT_H = REPO_ROOT / "firmware" / "ui" / "pet_assets.h"
OUT_C = REPO_ROOT / "firmware" / "ui" / "pet_assets.c"

TARGET_W = 92
TARGET_H = 86
LOGO_SIZE = 86
LOGO_INNER_RATIO = 0.68  # 58px inside 86px -> 58*sqrt(2)=82 <= 86 (zero corner clip at 45 deg)
MAX_FRAMES = 16
BG_RGB = (0x11, 0x18, 0x27)  # #111827 card background

BASE_URL = "https://raw.githubusercontent.com/KurekouYuki/tps-gif-pet/main"
GIF_SKINS = [
    ("gemini", "PET_SKIN_GEMINI", f"{BASE_URL}/assets/default.gif"),
    ("deepseek", "PET_SKIN_DEEPSEEK", f"{BASE_URL}/assets/skins/deepseek.gif"),
    ("gpt", "PET_SKIN_GPT", f"{BASE_URL}/assets/skins/gpt.gif"),
    ("glm", "PET_SKIN_GLM", f"{BASE_URL}/assets/skins/glm.gif"),
]

LOGO_SKINS = [
    ("claude", "PET_SKIN_CLAUDE"),
    ("qwen", "PET_SKIN_QWEN"),
    ("kimi", "PET_SKIN_KIMI"),
    ("minimax", "PET_SKIN_MINIMAX"),
    ("grok", "PET_SKIN_GROK"),
    ("doubao", "PET_SKIN_DOUBAO"),
    ("mistral", "PET_SKIN_MISTRAL"),
    ("llama", "PET_SKIN_LLAMA"),
]


class _RsvgRectangle(ctypes.Structure):
    _fields_ = [
        ("x", ctypes.c_double),
        ("y", ctypes.c_double),
        ("width", ctypes.c_double),
        ("height", ctypes.c_double),
    ]


class _SvgRenderer:
    """Zero-dependency SVG rasterizer backed by system librsvg-2 + libcairo."""

    def __init__(self) -> None:
        self._rsvg = ctypes.CDLL("librsvg-2.so.2")
        self._cairo = ctypes.CDLL("libcairo.so.2")
        self._gobj = ctypes.CDLL("libgobject-2.0.so.0")

        self._rsvg.rsvg_handle_new_from_file.argtypes = [ctypes.c_char_p, ctypes.c_void_p]
        self._rsvg.rsvg_handle_new_from_file.restype = ctypes.c_void_p
        self._rsvg.rsvg_handle_render_document.argtypes = [
            ctypes.c_void_p,
            ctypes.c_void_p,
            ctypes.POINTER(_RsvgRectangle),
            ctypes.c_void_p,
        ]
        self._rsvg.rsvg_handle_render_document.restype = ctypes.c_bool
        self._gobj.g_object_unref.argtypes = [ctypes.c_void_p]

        self._cairo.cairo_image_surface_create.argtypes = [ctypes.c_int, ctypes.c_int, ctypes.c_int]
        self._cairo.cairo_image_surface_create.restype = ctypes.c_void_p
        self._cairo.cairo_create.argtypes = [ctypes.c_void_p]
        self._cairo.cairo_create.restype = ctypes.c_void_p
        self._cairo.cairo_set_source_rgb.argtypes = [
            ctypes.c_void_p,
            ctypes.c_double,
            ctypes.c_double,
            ctypes.c_double,
        ]
        self._cairo.cairo_paint.argtypes = [ctypes.c_void_p]
        self._cairo.cairo_surface_flush.argtypes = [ctypes.c_void_p]
        self._cairo.cairo_image_surface_get_data.argtypes = [ctypes.c_void_p]
        self._cairo.cairo_image_surface_get_data.restype = ctypes.c_void_p
        self._cairo.cairo_image_surface_get_stride.argtypes = [ctypes.c_void_p]
        self._cairo.cairo_image_surface_get_stride.restype = ctypes.c_int
        self._cairo.cairo_destroy.argtypes = [ctypes.c_void_p]
        self._cairo.cairo_surface_destroy.argtypes = [ctypes.c_void_p]

    def render_on_bg(self, svg_path: Path, canvas_size: int, inner_size: int, bg_rgb: tuple[int, int, int]) -> Image.Image:
        # Render at 2x supersampling onto opaque BG_RGB, then LANCZOS-downsample for crisp edges.
        ss = 2
        ss_canvas = canvas_size * ss
        ss_inner = inner_size * ss
        pad = (ss_canvas - ss_inner) / 2.0

        handle = self._rsvg.rsvg_handle_new_from_file(str(svg_path).encode("utf-8"), None)
        if not handle:
            raise RuntimeError(f"librsvg failed to load {svg_path}")

        surf = self._cairo.cairo_image_surface_create(0, ss_canvas, ss_canvas)  # CAIRO_FORMAT_ARGB32
        cr = self._cairo.cairo_create(surf)
        try:
            self._cairo.cairo_set_source_rgb(cr, bg_rgb[0] / 255.0, bg_rgb[1] / 255.0, bg_rgb[2] / 255.0)
            self._cairo.cairo_paint(cr)
            rect = _RsvgRectangle(pad, pad, float(ss_inner), float(ss_inner))
            ok = self._rsvg.rsvg_handle_render_document(handle, cr, ctypes.byref(rect), None)
            if not ok:
                raise RuntimeError(f"librsvg failed to render {svg_path}")
            self._cairo.cairo_surface_flush(surf)
            ptr = self._cairo.cairo_image_surface_get_data(surf)
            stride = self._cairo.cairo_image_surface_get_stride(surf)
            raw = ctypes.string_at(ptr, stride * ss_canvas)
        finally:
            self._cairo.cairo_destroy(cr)
            self._cairo.cairo_surface_destroy(surf)
            self._gobj.g_object_unref(handle)

        # Cairo ARGB32 on little-endian is BGRA (alpha=255 everywhere after opaque paint).
        im = Image.frombuffer("RGBA", (ss_canvas, ss_canvas), raw, "raw", "BGRA", stride, 1).convert("RGB")
        return im.resize((canvas_size, canvas_size), Image.Resampling.LANCZOS)


def _rgb_image_to_rgb565(im: Image.Image) -> bytes:
    w, h = im.size
    pixels = im.getdata()
    buf = bytearray(w * h * 2)
    off = 0
    for r, g, b in pixels:
        c = ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3)
        struct.pack_into("<H", buf, off, c)
        off += 2
    return bytes(buf)


def download_if_missing(name: str, url: str) -> Path:
    GIF_DIR.mkdir(parents=True, exist_ok=True)
    dst = GIF_DIR / f"{name}.gif"
    if dst.exists() and dst.stat().st_size > 1024:
        return dst
    print(f"[download] {name} <- {url}")
    req = urllib.request.Request(url, headers={"User-Agent": "arcs-mini3-herdr/1.0"})
    with urllib.request.urlopen(req, timeout=30) as resp:
        data = resp.read()
    dst.write_bytes(data)
    print(f"[download] saved {dst} ({len(data)} bytes)")
    return dst


def gif_to_rgb565_frames(path: Path) -> tuple[list[bytes], int]:
    im = Image.open(path)
    raw_frames: list[Image.Image] = []
    durations: list[int] = []

    for frame in ImageSequence.Iterator(im):
        rgba = frame.convert("RGBA")
        bg = Image.new("RGBA", rgba.size, BG_RGB + (255,))
        composited = Image.alpha_composite(bg, rgba).convert("RGB")
        scale = min(TARGET_W / composited.width, TARGET_H / composited.height)
        new_w = max(1, int(round(composited.width * scale)))
        new_h = max(1, int(round(composited.height * scale)))
        resized = composited.resize((new_w, new_h), Image.Resampling.LANCZOS)
        canvas = Image.new("RGB", (TARGET_W, TARGET_H), BG_RGB)
        canvas.paste(resized, ((TARGET_W - new_w) // 2, (TARGET_H - new_h) // 2))
        raw_frames.append(canvas)
        dur = int(frame.info.get("duration") or im.info.get("duration") or 70)
        durations.append(max(20, dur))

    total_ms = sum(durations)
    if len(raw_frames) > MAX_FRAMES:
        idxs = [int(round(i * (len(raw_frames) - 1) / (MAX_FRAMES - 1))) for i in range(MAX_FRAMES)]
        selected = [raw_frames[i] for i in idxs]
    else:
        selected = raw_frames

    base_delay_ms = max(20, int(round(total_ms / max(1, len(selected)))))
    rgb565_frames = [_rgb_image_to_rgb565(canvas) for canvas in selected]
    return rgb565_frames, base_delay_ms


def logo_to_rgb565_frame(name: str, renderer: _SvgRenderer) -> bytes:
    svg_path = LOGO_DIR / f"{name}.svg"
    png_path = LOGO_DIR / f"{name}.png"
    inner = max(1, int(round(LOGO_SIZE * LOGO_INNER_RATIO)))
    if svg_path.exists():
        canvas = renderer.render_on_bg(svg_path, LOGO_SIZE, inner, BG_RGB)
    elif png_path.exists():
        rgba = Image.open(png_path).convert("RGBA")
        bg = Image.new("RGBA", rgba.size, BG_RGB + (255,))
        composited = Image.alpha_composite(bg, rgba).convert("RGB")
        scale = min(inner / composited.width, inner / composited.height)
        new_w = max(1, int(round(composited.width * scale)))
        new_h = max(1, int(round(composited.height * scale)))
        resized = composited.resize((new_w, new_h), Image.Resampling.LANCZOS)
        canvas = Image.new("RGB", (LOGO_SIZE, LOGO_SIZE), BG_RGB)
        canvas.paste(resized, ((LOGO_SIZE - new_w) // 2, (LOGO_SIZE - new_h) // 2))
    else:
        raise FileNotFoundError(f"Missing logo asset for {name}: expected {svg_path} or {png_path}")
    return _rgb_image_to_rgb565(canvas)


def write_header() -> None:
    enum_lines = []
    idx = 0
    for _name, enum_name, _url in GIF_SKINS:
        enum_lines.append(f"    {enum_name} = {idx},")
        idx += 1
    for _name, enum_name in LOGO_SKINS:
        enum_lines.append(f"    {enum_name} = {idx},")
        idx += 1
    enum_lines.append(f"    PET_SKIN_COUNT = {idx},")

    content = f"""#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "lvgl.h"

#define PET_FRAME_W {TARGET_W}U
#define PET_FRAME_H {TARGET_H}U
#define PET_LOGO_SIZE {LOGO_SIZE}U

typedef enum {{
{chr(10).join(enum_lines)}
}} pet_skin_t;

const lv_img_dsc_t *pet_assets_get_frame(pet_skin_t skin, uint16_t frame_idx);
uint16_t pet_assets_frame_count(pet_skin_t skin);
uint16_t pet_assets_base_delay_ms(pet_skin_t skin);
bool pet_assets_is_logo(pet_skin_t skin);
pet_skin_t pet_assets_parse_skin(const char *str);
"""
    OUT_H.write_text(content, encoding="utf-8")


def write_source(skin_data: list[tuple[str, str, int, int, list[bytes], int, bool]]) -> int:
    total_bytes = 0
    lines: list[str] = [
        "/* Auto-generated by tools/gen_pet_assets.py — do not edit by hand. */",
        "#include <stdbool.h>",
        "#include <string.h>",
        '#include "pet_assets.h"',
        "",
    ]

    for name, _enum, w, h, frames, _delay, _is_logo in skin_data:
        for fi, raw in enumerate(frames):
            total_bytes += len(raw)
            lines.append(f"static const uint8_t s_{name}_f{fi}_data[{len(raw)}] = {{")
            for pos in range(0, len(raw), 24):
                chunk = raw[pos : pos + 24]
                lines.append("    " + ", ".join(f"0x{b:02x}" for b in chunk) + ",")
            lines.append("};")
            lines.append("")

        lines.append(f"static const lv_img_dsc_t s_{name}_frames[{len(frames)}] = {{")
        for fi, raw in enumerate(frames):
            lines.append("    {")
            lines.append(
                f"        .header = {{ .cf = LV_IMG_CF_TRUE_COLOR, .always_zero = 0, .reserved = 0, .w = {w}U, .h = {h}U }},"
            )
            lines.append(f"        .data_size = {len(raw)}U,")
            lines.append(f"        .data = s_{name}_f{fi}_data,")
            lines.append("    },")
        lines.append("};")
        lines.append("")

    lines.append("typedef struct {")
    lines.append("    const lv_img_dsc_t *frames;")
    lines.append("    uint16_t count;")
    lines.append("    uint16_t base_delay_ms;")
    lines.append("    bool is_logo;")
    lines.append("} pet_skin_entry_t;")
    lines.append("")
    lines.append("static const pet_skin_entry_t s_skins[PET_SKIN_COUNT] = {")
    for name, enum_name, _w, _h, frames, delay, is_logo in skin_data:
        logo_lit = "true" if is_logo else "false"
        lines.append(
            f"    [{enum_name}] = {{ .frames = s_{name}_frames, .count = {len(frames)}U, .base_delay_ms = {delay}U, .is_logo = {logo_lit} }},"
        )
    lines.append("};")
    lines.append("")
    lines.append(
        """const lv_img_dsc_t *pet_assets_get_frame(pet_skin_t skin, uint16_t frame_idx)
{
    if ((uint32_t)skin >= PET_SKIN_COUNT) {
        skin = PET_SKIN_GEMINI;
    }
    const pet_skin_entry_t *e = &s_skins[skin];
    if (!e->frames || e->count == 0U) {
        return NULL;
    }
    return &e->frames[frame_idx % e->count];
}

uint16_t pet_assets_frame_count(pet_skin_t skin)
{
    if ((uint32_t)skin >= PET_SKIN_COUNT) {
        skin = PET_SKIN_GEMINI;
    }
    return s_skins[skin].count;
}

uint16_t pet_assets_base_delay_ms(pet_skin_t skin)
{
    if ((uint32_t)skin >= PET_SKIN_COUNT) {
        skin = PET_SKIN_GEMINI;
    }
    return s_skins[skin].base_delay_ms;
}

bool pet_assets_is_logo(pet_skin_t skin)
{
    if ((uint32_t)skin >= PET_SKIN_COUNT) {
        return false;
    }
    return s_skins[skin].is_logo;
}

pet_skin_t pet_assets_parse_skin(const char *str)
{
    if (!str) return PET_SKIN_GEMINI;
    if (strcmp(str, "deepseek") == 0 || strcmp(str, "ds") == 0) return PET_SKIN_DEEPSEEK;
    if (strcmp(str, "gpt") == 0 || strcmp(str, "codex") == 0) return PET_SKIN_GPT;
    if (strcmp(str, "glm") == 0) return PET_SKIN_GLM;
    if (strcmp(str, "claude") == 0) return PET_SKIN_CLAUDE;
    if (strcmp(str, "qwen") == 0) return PET_SKIN_QWEN;
    if (strcmp(str, "kimi") == 0) return PET_SKIN_KIMI;
    if (strcmp(str, "minimax") == 0) return PET_SKIN_MINIMAX;
    if (strcmp(str, "grok") == 0) return PET_SKIN_GROK;
    if (strcmp(str, "doubao") == 0) return PET_SKIN_DOUBAO;
    if (strcmp(str, "mistral") == 0) return PET_SKIN_MISTRAL;
    if (strcmp(str, "llama") == 0) return PET_SKIN_LLAMA;
    return PET_SKIN_GEMINI;
}
"""
    )
    OUT_C.write_text("\n".join(lines), encoding="utf-8")
    return total_bytes


def main() -> None:
    skin_data: list[tuple[str, str, int, int, list[bytes], int, bool]] = []
    for name, enum_name, url in GIF_SKINS:
        gif_path = download_if_missing(name, url)
        frames, delay = gif_to_rgb565_frames(gif_path)
        print(
            f"[convert] gif  {name}: {len(frames)} frames ({TARGET_W}x{TARGET_H}), "
            f"base_delay={delay} ms, {len(frames) * len(frames[0]) / 1024:.1f} KB"
        )
        skin_data.append((name, enum_name, TARGET_W, TARGET_H, frames, delay, False))

    renderer = _SvgRenderer()
    for name, enum_name in LOGO_SKINS:
        raw = logo_to_rgb565_frame(name, renderer)
        print(f"[convert] logo {name}: 1 frame ({LOGO_SIZE}x{LOGO_SIZE}), {len(raw) / 1024:.1f} KB")
        skin_data.append((name, enum_name, LOGO_SIZE, LOGO_SIZE, [raw], 33, True))

    write_header()
    total_bytes = write_source(skin_data)
    print(f"[done] total pixel data = {total_bytes} bytes ({total_bytes / 1024:.1f} KB) -> {OUT_C}")


if __name__ == "__main__":
    main()
