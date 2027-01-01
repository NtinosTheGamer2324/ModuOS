#!/usr/bin/env python3
"""
guitk_designer.py - visual GUI designer for ModuOS (lib_guitk / guitk.sqrl)

Design a window by clicking, dragging and filling in properties; the tool
generates a ready-to-build C file (md_main + build_ui + callback stubs)
that uses the guitk API.

  python guitk_designer.py                      open the designer
  python guitk_designer.py app.guitk.json       open a project
  python guitk_designer.py app.guitk.json -o app.c    headless export
  python guitk_designer.py --demo demo.guitk.json     write a demo project

Re-exporting is safe: everything you type between
    /* USER CODE BEGIN <name> */ ... /* USER CODE END <name> */
markers (callback bodies, extra includes, globals, init code) is kept when
the file is generated again. Handlers you delete in the designer are parked
in an  #if 0  block at the end of the file instead of being lost.

Text scale: the Window has a "Text scale" (1-8) that becomes
tk_ui_set_text_scale(); every widget with text also has an optional
"Text scale" override (0 = inherit; a panel's value is inherited by its
children) that becomes tk_set_text_scale().

Images: the Image widget shows a BMP or one entry of an .ilib library
(auto-detected from the file contents). "Image file" is the path ON MODUOS that
ends up in the generated tk_image_load() call; "Preview file" is a file on this
PC used only to draw the preview (if empty, "Image file" is tried as a local
path, relative paths are resolved against the project file). BMP (1/4/8/16/24/
32-bit, uncompressed) and ILIB are decoded with the Python standard library
only - no Pillow needed. The widget's auto size is the image size, exactly as
in lib_guitk.

Toolbar: "Toolbar" is a horizontal strip (tk_toolbar, put it first in a VBOX
window/panel). Add "Tool button", "Tool separator" and "Tool spacer" items to it
(select the toolbar first), plus "Tool label" (plain text, tk_toolbar_label). A tool button has optional text, an optional icon
and can be a toggle. "Icon file" is a BMP/ILIB on THIS PC: its pixels are
embedded in the generated C file as a static const uint32_t array (0xAARRGGBB,
max 256x256) and passed to tk_toolbar_icon() / tk_toolbar_toggle().

Other guitk features: "Keyboard focus" (tk_set_focusable), image "Smooth
scaling" (tk_image_set_smooth) and the window's "Idle handler"
(tk_ui_set_idle). Titled group boxes reserve room for their caption in the
layout, like lib_guitk does.

Window frame: View > "Window frame (mdw title bar + border)" draws the title
bar, minimize/maximize/close buttons and 1px border exactly like mdw does for
a focused window (24px bar above the content, 16px buttons, title at x+8).
The design area is still the content size you set in Window.

Preview note: the real text metrics come from the system font on ModuOS.
The preview assumes 8x16 glyphs (CHAR_W / TEXT_H below) - tweak if needed.
"""
from __future__ import annotations

import argparse
import copy
import json
import os
import re
import struct
import sys
import zlib

try:
    import tkinter as tk
    from tkinter import ttk, filedialog, messagebox, colorchooser
    from tkinter import font as tkfont
except Exception:  # headless use (codegen only)
    tk = None

CHAR_W = 8
TEXT_H = 16
SB_W = 12
BOX_SZ = 12
# window chrome drawn by mdw (see draw_window_chrome in userland/mdw.c)
WM_TITLEBAR_H = 24
WM_BTN_SIZE = 16
WM_BTN_MARGIN = 4
WM_BTN_GAP = 4
WM_COL = dict(titlebar="#2f6fe0", border="#2f6fe0", title_text="#f2f5fa",
              close_bg="#e0483f", close_x="#f2f5fa", btn_bg="#3a4152", btn_icon="#f2f5fa")
SLIDER_THUMB = 8
MAX_SCALE = 8

# --------------------------------------------------------------------------
# model
# --------------------------------------------------------------------------

LAYOUTS = ["NONE", "VBOX", "HBOX", "GRID"]
GRID_MAX_COLS = 16
ALIGNS = ["LEFT", "CENTER", "RIGHT"]

KIND_INFO = {            # kind: (label, name prefix)
    "window":   ("Window", "window"),
    "panel":    ("Panel", "panel"),
    "label":    ("Label", "lbl"),
    "button":   ("Button", "btn"),
    "check":    ("Checkbox", "chk"),
    "radio":    ("Radio", "rad"),
    "text":     ("Textbox", "txt"),
    "slider":   ("Slider", "sld"),
    "progress": ("Progress", "prg"),
    "knob":     ("Knob", "knb"),
    "dropdown": ("Dropdown", "ddn"),
    "list":     ("List", "lst"),
    "sep":      ("Separator", "sep"),
    "canvas":   ("Canvas", "cnv"),
    "image":    ("Image", "img"),
    "ibutton":  ("Image button", "ibtn"),
    "toolbar":  ("Toolbar", "tb"),
    "tbutton":  ("Tool button", "tbtn"),
    "tsep":     ("Tool separator", "tsep"),
    "tlabel":   ("Tool label", "tlbl"),
    "tspacer":  ("Tool spacer", "tspc"),
}
PALETTE = ["panel", "label", "button", "check", "radio", "text",
           "slider", "knob", "progress", "list", "dropdown", "sep", "canvas", "image", "ibutton",
           "toolbar", "tbutton", "tsep", "tlabel", "tspacer"]
TOOL_KINDS = ("tbutton", "tsep", "tlabel", "tspacer")

# toolbox layout: (category, [kinds]); glyphs/descriptions are UI-only
TOOLBOX = [
    ("Containers", ["panel", "toolbar"]),
    ("Basic",      ["label", "button", "image", "ibutton"]),
    ("Input",      ["text", "check", "radio", "slider", "knob", "dropdown"]),
    ("Display",    ["list", "progress", "sep", "canvas"]),
    ("Toolbar items", ["tbutton", "tlabel", "tsep", "tspacer"]),
]
KIND_GLYPH = {
    "window": "\u25a3", "panel": "\u25ad", "label": "Aa", "button": "\u25a2", "check": "\u2611",
    "radio": "\u25c9", "text": "\u2336", "slider": "\u2501\u25cf", "knob": "\u25ce",
    "dropdown": "\u25be", "progress": "\u25b0", "list": "\u2630", "sep": "\u2502",
    "canvas": "\u25a6", "image": "\u25a3", "ibutton": "\u25e9", "toolbar": "\u25a4",
    "tbutton": "\u25aa", "tsep": "\u2506", "tlabel": "a", "tspacer": "\u2194",
}
KIND_DESC = {
    "panel": "Container with a layout (VBOX / HBOX / free), optional border and scrolling",
    "toolbar": "Horizontal strip for tool items",
    "label": "Static text",
    "button": "Push button",
    "image": "Picture from a .bmp / .ilib",
    "ibutton": "Clickable picture button",
    "text": "Single-line text box",
    "check": "Check box",
    "radio": "Radio button (grouped by id)",
    "slider": "Horizontal or vertical slider",
    "knob": "Rotary knob, like a volume knob",
    "dropdown": "Drop-down list; items can change at runtime",
    "list": "Scrollable list of items",
    "progress": "Progress bar",
    "sep": "Separator line",
    "canvas": "Custom drawing area with callbacks",
    "tbutton": "Toolbar button (optionally toggle / icon)",
    "tlabel": "Toolbar text",
    "tsep": "Toolbar separator",
    "tspacer": "Flexible gap in a toolbar",
}
# kinds with keyboard focus control (tk_set_focusable) and their lib_guitk default
FOCUS_DEFAULT = {"button": True, "check": True, "radio": True, "text": True,
                 "slider": True, "knob": True, "dropdown": True, "list": True, "canvas": False, "tbutton": False, "ibutton": True}
TB_PADDING, TB_SPACING = 3, 2          # tk_toolbar() defaults
TB_SEP_W = 5                           # tk_toolbar_separator() width
TB_ICON_MAX = 256
IMAGE_MODES = ["CENTER", "TOPLEFT", "STRETCH", "FIT"]

COMMON_DEFAULTS = dict(name="", visible=True, enabled=True,
                       x=0, y=0, w=0, h=0, pref_w=0, pref_h=0, weight=0, colspan=1,
                       fg="", bg="", tscale=0)

KIND_DEFAULTS = {
    "window":   dict(title="My App", width=320, height=240, theme="dark",
                     layout="VBOX", padding=10, spacing=8, cols=2, text_scale=1,
                     btn_close=True, btn_maximize=True, btn_minimize=True, idle=""),
    "panel":    dict(layout="VBOX", padding=0, spacing=0, cols=2, bordered=False, text="", scrollable=False),
    "label":    dict(text="Label", align="LEFT"),
    "button":   dict(text="Button", cb="", focusable=True),
    "check":    dict(text="Checkbox", checked=False, cb="", focusable=True),
    "radio":    dict(text="Radio", group=0, checked=False, cb="", focusable=True),
    "text":     dict(text="", max_len=64, hint="", password=False, cb="", activate="",
                     focusable=True),
    "slider":   dict(min=0, max=100, value=50, vertical=False, cb="", focusable=True),
    "progress": dict(min=0, max=100, value=30),
    "knob":     dict(min=0, max=100, value=50, cb="", focusable=True),
    "dropdown": dict(items="One|Two|Three", selected=0, cb="", focusable=True),
    "list":     dict(items="One|Two|Three", cb="", activate="", focusable=True),
    "sep":      dict(),
    "canvas":   dict(draw="", event="", focusable=False),
    "image":    dict(src="", ilib_id=0, mode="CENTER", colorkey="", preview="", cb="",
                     smooth=False),
    "ibutton":  dict(src="", hover_src="", down_src="", ilib_id=0, mode="CENTER", colorkey="",
                     preview="", cb="", smooth=False, framed=False, scale=1, focusable=True),
    "toolbar":  dict(layout="HBOX", padding=TB_PADDING, spacing=TB_SPACING),
    "tbutton":  dict(text="Tool", icon="", icon_id=0, toggle=False, checked=False,
                     cb="", focusable=False),
    "tsep":     dict(pref_w=TB_SEP_W, pref_h=0),
    "tlabel":   dict(text="Label", align="LEFT"),
    "tspacer":  dict(weight=1),
}

THEMES = {
    "dark": dict(bg=(30, 32, 44), panel=(38, 41, 56), fg=(225, 228, 240),
                 fg_dim=(120, 124, 140), border=(70, 74, 96),
                 border_hi=(110, 150, 240), accent=(60, 110, 230),
                 accent_fg=(255, 255, 255), button=(52, 56, 80),
                 button_hover=(66, 72, 104), button_down=(40, 44, 66),
                 field=(20, 22, 32)),
    "light": dict(bg=(236, 236, 240), panel=(246, 246, 250), fg=(24, 26, 34),
                  fg_dim=(140, 142, 150), border=(170, 172, 184),
                  border_hi=(60, 110, 230), accent=(60, 110, 230),
                  accent_fg=(255, 255, 255), button=(222, 224, 232),
                  button_hover=(208, 214, 230), button_down=(186, 192, 212),
                  field=(255, 255, 255)),
}


def is_container(n):
    return n.kind in ("window", "panel", "toolbar")


def find_toolbar(n):
    """nearest toolbar at or above n, or None"""
    while n is not None:
        if n.kind == "toolbar":
            return n
        n = n.parent
    return None


class Node:
    def __init__(self, kind, **over):
        self.kind = kind
        self.parent = None
        self.children = []
        self.rect = (0, 0, 0, 0)
        self.p = dict(COMMON_DEFAULTS)
        self.p.update(KIND_DEFAULTS[kind])
        self.p.update(over)

    def add(self, child, index=None):
        child.parent = self
        if index is None:
            self.children.append(child)
        else:
            self.children.insert(index, child)
        return child

    def to_dict(self):
        return {"kind": self.kind, "p": self.p,
                "children": [c.to_dict() for c in self.children]}

    @staticmethod
    def from_dict(d):
        n = Node(d["kind"])
        n.p.update(d.get("p", {}))
        if d["kind"] == "window":
            n.p.pop("style", None)        # window styles were removed: Classic is the only look
            if n.p.get("theme") not in THEMES:
                n.p["theme"] = "dark"     # old "standard" theme -> dark (the Classic default)
        for c in d.get("children", []):
            n.add(Node.from_dict(c))
        return n


def walk(n):
    yield n
    for c in n.children:
        yield from walk(c)


class Project:
    def __init__(self):
        self.root = Node("window")
        self.export_path = ""

    def unique_name(self, kind):
        prefix = KIND_INFO[kind][1]
        names = {n.p["name"] for n in walk(self.root)}
        i = 1
        while "%s%d" % (prefix, i) in names:
            i += 1
        return "%s%d" % (prefix, i)

    def new(self, kind, **over):
        over.setdefault("name", self.unique_name(kind))
        n = Node(kind, **over)
        if kind in ("button", "tbutton", "ibutton") and "cb" not in over:
            n.p["cb"] = "on_" + n.p["name"]
        return n

    def to_json(self):
        return json.dumps({"version": 1, "export_path": self.export_path,
                           "root": self.root.to_dict()}, indent=2)

    @staticmethod
    def from_json(text):
        d = json.loads(text)
        pr = Project()
        pr.root = Node.from_dict(d["root"])
        pr.export_path = d.get("export_path", "")
        return pr


def demo_project():
    pr = Project()
    r = pr.root
    r.p.update(title="Login", width=320, height=280)
    r.add(pr.new("label", name="lbl_title", text="Welcome to ModuOS", align="CENTER"))
    r.add(pr.new("text", name="txt_user", hint="Username"))
    r.add(pr.new("text", name="txt_pass", hint="Password", password=True))
    r.add(pr.new("check", name="chk_remember", text="Remember me", checked=True))
    r.add(pr.new("sep", name="sep1"))
    row = r.add(pr.new("panel", name="row_buttons", layout="HBOX", spacing=8))
    row.add(pr.new("button", name="btn_ok", text="Log in", weight=1))
    row.add(pr.new("button", name="btn_cancel", text="Cancel", weight=1))
    r.add(pr.new("progress", name="prg_busy", value=0))
    r.add(pr.new("label", name="lbl_status", text="Not logged in"))
    return pr


# --------------------------------------------------------------------------
# layout simulation (mirrors lib_guitk.c)
# --------------------------------------------------------------------------

def cdiv(a, b):
    q = abs(a) // abs(b)
    return q if (a < 0) == (b < 0) else -q


# --------------------------------------------------------------------------
# images: BMP / ILIB decoding (standard library only) - mirrors lib_guitk.c
# --------------------------------------------------------------------------

IMG_MAX_DIM = 8192
IMG_MAX_PIXELS = 4096 * 4096
PREVIEW_BASE = ""          # directory of the open project (for relative preview paths)


def set_preview_base(project_path):
    global PREVIEW_BASE
    PREVIEW_BASE = os.path.dirname(os.path.abspath(project_path)) if project_path else ""


class ImageError(Exception):
    pass


class Decoded:
    """decoded picture: straight (non-premultiplied) RGBA bytes, top-down"""
    _serial = 0

    def __init__(self, w, h, rgba, fmt):
        Decoded._serial += 1
        self.serial = Decoded._serial
        self.w, self.h, self.rgba, self.fmt = w, h, rgba, fmt
        self.has_alpha = rgba[3::4].count(255) != w * h


def _mask_scale(v, mask):
    if not mask:
        return 0
    sh = (mask & -mask).bit_length() - 1
    bits = (mask >> sh).bit_length()
    mx = (1 << bits) - 1
    return min(255, (((v & mask) >> sh) * 255) // mx)


def decode_bmp(data):
    n = len(data)
    if n < 54 or data[:2] != b"BM":
        raise ImageError("not a BMP file")
    off, dib = struct.unpack_from("<II", data, 10)
    if dib < 40 or 14 + dib > n:
        raise ImageError("unsupported BMP header")
    sw, sh, planes, bpp, comp = struct.unpack_from("<iiHHI", data, 18)
    if planes != 1 or sw <= 0 or sh == 0:
        raise ImageError("invalid BMP header")
    top_down = sh < 0
    w, h = sw, abs(sh)
    if w > IMG_MAX_DIM or h > IMG_MAX_DIM or w * h > IMG_MAX_PIXELS:
        raise ImageError("BMP too large (%dx%d)" % (w, h))

    pal = None
    rm = gm = bm = am = 0
    alpha_opt = False
    if bpp in (1, 4, 8):
        if comp != 0:
            raise ImageError("RLE-compressed BMP is not supported")
        ncol = struct.unpack_from("<I", data, 46)[0]
        if ncol == 0 or ncol > (1 << bpp):
            ncol = 1 << bpp
        if 14 + dib + ncol * 4 > n:
            raise ImageError("truncated BMP palette")
        pal = [(0, 0, 0)] * 256
        for i in range(ncol):
            b_, g_, r_ = data[14 + dib + i * 4: 14 + dib + i * 4 + 3]
            pal[i] = (r_, g_, b_)
    elif bpp in (16, 32):
        if comp == 0:
            if bpp == 16:
                rm, gm, bm, am = 0x7C00, 0x03E0, 0x001F, 0
            else:
                rm, gm, bm, am, alpha_opt = 0x00FF0000, 0x0000FF00, 0x000000FF, 0xFF000000, True
        elif comp in (3, 6):
            if n < 66:
                raise ImageError("truncated BMP")
            rm, gm, bm = struct.unpack_from("<III", data, 54)
            if (dib >= 56 or comp == 6) and n >= 70:
                am = struct.unpack_from("<I", data, 66)[0]
        else:
            raise ImageError("unsupported BMP compression %d" % comp)
    elif bpp == 24:
        if comp != 0:
            raise ImageError("unsupported BMP compression %d" % comp)
    else:
        raise ImageError("unsupported BMP depth %d" % bpp)

    stride = ((w * bpp + 31) // 32) * 4
    if off + stride * h > n:
        raise ImageError("truncated BMP pixel data")

    out = bytearray(w * h * 4)
    std32 = (bpp == 32 and (rm, gm, bm) == (0xFF0000, 0xFF00, 0xFF) and am in (0, 0xFF000000))
    if pal is not None:
        tr = bytes(c[0] for c in pal)
        tg = bytes(c[1] for c in pal)
        tb = bytes(c[2] for c in pal)
    aor = 0
    for y in range(h):
        sy = y if top_down else h - 1 - y
        row = data[off + sy * stride: off + (sy + 1) * stride]
        o = y * w * 4
        seg = out[o:o + w * 4]
        if bpp == 24:
            seg[0::4] = row[2:w * 3:3]
            seg[1::4] = row[1:w * 3:3]
            seg[2::4] = row[0:w * 3:3]
            seg[3::4] = b"\xff" * w
        elif bpp == 32 and std32:
            seg[0::4] = row[2:w * 4:4]
            seg[1::4] = row[1:w * 4:4]
            seg[2::4] = row[0:w * 4:4]
            if am:
                seg[3::4] = row[3:w * 4:4]
                aor |= 1 if any(row[3:w * 4:4]) else 0
            else:
                seg[3::4] = b"\xff" * w
                aor = 1
        elif pal is not None:
            if bpp == 8:
                idx = row[:w]
            elif bpp == 4:
                idx = bytearray(w)
                for x in range(w):
                    idx[x] = (row[x >> 1] >> (0 if x & 1 else 4)) & 15
            else:
                idx = bytearray(w)
                for x in range(w):
                    idx[x] = (row[x >> 3] >> (7 - (x & 7))) & 1
            idx = bytes(idx)
            seg[0::4] = idx.translate(tr)
            seg[1::4] = idx.translate(tg)
            seg[2::4] = idx.translate(tb)
            seg[3::4] = b"\xff" * w
        else:
            fmt, step = ("<H", 2) if bpp == 16 else ("<I", 4)
            for x in range(w):
                v = struct.unpack_from(fmt, row, x * step)[0]
                a = _mask_scale(v, am) if am else 255
                aor |= a
                seg[x * 4:x * 4 + 4] = bytes((_mask_scale(v, rm), _mask_scale(v, gm),
                                              _mask_scale(v, bm), a))
        out[o:o + w * 4] = seg
    if alpha_opt and aor == 0:        # X8R8G8B8: unused alpha byte
        out[3::4] = b"\xff" * (w * h)
    return Decoded(w, h, bytes(out), "BMP %d-bit" % bpp)


def decode_ilib(data, image_id):
    if len(data) < 6 or data[:4] != b"ILIB":
        raise ImageError("not an ILIB file")
    count = struct.unpack_from("<H", data, 4)[0]
    if len(data) < 6 + count * 18:
        raise ImageError("truncated ILIB table")
    found = None
    for i in range(count):
        iid, w, h, raw, cmp_, off = struct.unpack_from("<HHHIII", data, 6 + i * 18)
        if raw != w * h * 4:
            raise ImageError("corrupt ILIB table")
        if iid == image_id and found is None:
            found = (w, h, raw, cmp_, off)
    if found is None:
        raise ImageError("ILIB has no image with id %d (%d entries)" % (image_id, count))
    w, h, raw, cmp_, off = found
    if w == 0 or h == 0:
        raise ImageError("empty ILIB image")
    try:
        px = zlib.decompress(data[off:off + cmp_])
    except zlib.error as e:
        raise ImageError("ILIB data error: %s" % e)
    if len(px) != raw:
        raise ImageError("ILIB size mismatch")
    return Decoded(w, h, px, "ILIB #%d" % image_id)


_IMG_CACHE = {}


def load_image(path, ilib_id=0):
    """decode a BMP or an ILIB entry (cached by path+mtime); raises ImageError"""
    try:
        st = os.stat(path)
        stamp = (st.st_mtime_ns, st.st_size)
        with open(path, "rb") as f:
            magic = f.read(4)
    except OSError as e:
        raise ImageError("cannot read %s: %s" % (os.path.basename(path), e.strerror or e))
    is_ilib = magic == b"ILIB"
    key = (os.path.abspath(path), ilib_id if is_ilib else 0)
    hit = _IMG_CACHE.get(key)
    if hit and hit[0] == stamp:
        if isinstance(hit[1], Exception):
            raise hit[1]
        return hit[1]
    try:
        with open(path, "rb") as f:
            data = f.read()
        res = decode_ilib(data, ilib_id) if is_ilib else decode_bmp(data)
    except ImageError as e:
        _IMG_CACHE[key] = (stamp, e)
        raise
    except (OSError, struct.error) as e:
        err = ImageError("cannot decode image: %s" % e)
        _IMG_CACHE[key] = (stamp, err)
        raise err
    _IMG_CACHE[key] = (stamp, res)
    return res


def resolve_local(p):
    """existing local file for a path typed in the designer (relative paths are
    tried against the project file's directory first), or None"""
    p = os.path.expanduser((p or "").strip())
    if not p:
        return None
    cands = [p]
    if not os.path.isabs(p) and PREVIEW_BASE:
        cands.insert(0, os.path.join(PREVIEW_BASE, p))
    for c in cands:
        if os.path.isfile(c):
            return c
    return None


def resolve_preview(n):
    """local file used to preview an image node, or None"""
    for key in ("preview", "src"):
        c = resolve_local(n.p.get(key))
        if c:
            return c
    return None


def node_icon(n):
    """-> (Decoded | None, message) for a tool button's icon (max 256x256, like
    toolbar_item() in lib_guitk.c; a bigger icon is silently dropped there)"""
    src = (n.p.get("icon") or "").strip()
    if not src:
        return None, ""
    path = resolve_local(src)
    if not path:
        return None, "icon file not found on this PC"
    try:
        img = load_image(path, int(n.p.get("icon_id", 0) or 0))
    except ImageError as e:
        return None, str(e)
    if img.w > TB_ICON_MAX or img.h > TB_ICON_MAX:
        return None, "icon is %dx%d - toolbar icons are max %dx%d" % (img.w, img.h, TB_ICON_MAX, TB_ICON_MAX)
    return img, ""


def node_image(n):
    """-> (Decoded | None, message). message explains why there is no picture"""
    if not ((n.p.get("preview") or "").strip() or (n.p.get("src") or "").strip()):
        return None, "no image set"
    path = resolve_preview(n)
    if not path:
        return None, "file not found on this PC (set 'Preview file')"
    try:
        return load_image(path, int(n.p.get("ilib_id", 0) or 0)), ""
    except ImageError as e:
        return None, str(e)


def image_dest(mode, ax, ay, aw, ah, iw, ih):
    """destination rect of the picture inside the widget (same rules as draw_image)"""
    if mode == "STRETCH":
        return ax, ay, aw, ah
    if mode == "FIT":
        if aw * ih <= ah * iw:
            dw, dh = aw, ih * aw // iw
        else:
            dh, dw = ah, iw * ah // ih
        dw, dh = max(1, dw), max(1, dh)
        return ax + (aw - dw) // 2, ay + (ah - dh) // 2, dw, dh
    if mode == "TOPLEFT":
        return ax, ay, iw, ih
    return ax + cdiv(aw - iw, 2), ay + cdiv(ah - ih, 2), iw, ih


def compose_image(img, rect, mode, under, key, enabled, clip, smooth=False, dim=128):
    """scale (nearest, or bilinear when `smooth` and no color key - exactly like
    scale_nearest / scale_bilinear in lib_guitk.c) + alpha blend over `under`
    (r,g,b) like draw_image. `dim` = alpha multiplier (of 256) when disabled.
    Returns (ppm_bytes, x, y, w, h) for the visible part, or None."""
    ax, ay, aw, ah = rect
    iw, ih = img.w, img.h
    if aw <= 0 or ah <= 0:
        return None
    dx, dy, dw, dh = image_dest(mode, ax, ay, aw, ah, iw, ih)
    if dw <= 0 or dh <= 0:
        return None
    cx, cy, cw, ch = clip
    x0, y0 = max(dx, ax, cx), max(dy, ay, cy)
    x1, y1 = min(dx + dw, ax + aw, cx + cw), min(dy + dh, ay + ah, cy + ch)
    if x0 >= x1 or y0 >= y1:
        return None
    scaled = (dw != iw or dh != ih)
    smooth = bool(smooth) and key is None and scaled
    if smooth:
        cols = []
        for x in range(x0, x1):
            fx = ((((2 * (x - dx) + 1) * iw) << 7) // dw) - 128
            if fx < 0:
                fx = 0
            xa, wx = fx >> 8, fx & 255
            if xa >= iw - 1:
                xa, xb, wx = iw - 1, iw - 1, 0
            else:
                xb = xa + 1
            cols.append((xa * 4, xb * 4, wx))
    else:
        step = (iw << 16) // dw
        idx = [min(((step >> 1) + (x - dx) * step) >> 16, iw - 1) * 4 for x in range(x0, x1)]
    amul = 256 if enabled else dim
    blend = img.has_alpha or key is not None or not enabled
    ur, ug, ub = under
    n = x1 - x0
    rows = []
    for y in range(y0, y1):
        if smooth:
            fy = ((((2 * (y - dy) + 1) * ih) << 7) // dh) - 128
            if fy < 0:
                fy = 0
            ya, wy = fy >> 8, fy & 255
            if ya >= ih - 1:
                ya, yb, wy = ih - 1, ih - 1, 0
            else:
                yb = ya + 1
            r0 = img.rgba[ya * iw * 4:(ya + 1) * iw * 4]
            r1 = img.rgba[yb * iw * 4:(yb + 1) * iw * 4]
            px = bytearray(n * 4)
            o = 0
            for xa, xb, wx in cols:
                w00, w10 = (256 - wx) * (256 - wy), wx * (256 - wy)
                w01, w11 = (256 - wx) * wy, wx * wy
                for c in range(4):
                    v = (r0[xa + c] * w00 + r0[xb + c] * w10 +
                         r1[xa + c] * w01 + r1[xb + c] * w11 + 32768) >> 16
                    px[o + c] = v if v < 255 else 255
                o += 4
            px = bytes(px)
        else:
            sy = min(((y - dy) * ih) // dh, ih - 1)
            srow = img.rgba[sy * iw * 4:(sy + 1) * iw * 4]
            px = b"".join([srow[i:i + 4] for i in idx])
        r, g, b, a = px[0::4], px[1::4], px[2::4], px[3::4]
        if blend:
            al = [((v * amul) >> 8) for v in a]
            if key is not None:
                al = [0 if (rr, gg, bb) == key else v
                      for v, rr, gg, bb in zip(al, r, g, b)]
            r = bytes([(c * v + ur * (255 - v) + 127) // 255 for c, v in zip(r, al)])
            g = bytes([(c * v + ug * (255 - v) + 127) // 255 for c, v in zip(g, al)])
            b = bytes([(c * v + ub * (255 - v) + 127) // 255 for c, v in zip(b, al)])
        out = bytearray(n * 3)
        out[0::3], out[1::3], out[2::3] = r, g, b
        rows.append(bytes(out))
    ppm = b"P6\n%d %d\n255\n" % (n, y1 - y0) + b"".join(rows)
    return ppm, x0, y0, n, y1 - y0


def parse_hex(h):
    m = re.fullmatch(r"#([0-9a-fA-F]{2})([0-9a-fA-F]{2})([0-9a-fA-F]{2})", h or "")
    return tuple(int(g, 16) for g in m.groups()) if m else None


class ImageLayer:
    """caches the composed PhotoImages used by the preview"""

    def __init__(self):
        self.cache = {}

    def trim(self):
        if len(self.cache) > 96:
            self.cache.clear()

    def photo(self, img, rect, mode, under, key, enabled, clip, smooth=False, dim=128):
        """-> (PhotoImage, x, y) or None. A widget that lies completely inside
        the window is composed once at the origin and just offset, so dragging
        it around is cheap."""
        ax, ay, aw, ah = rect
        cx, cy, cw, ch = clip
        inside = ax >= cx and ay >= cy and ax + aw <= cx + cw and ay + ah <= cy + ch
        if inside:
            crect, cclip, ox, oy = (0, 0, aw, ah), (0, 0, aw, ah), ax, ay
        else:
            crect, cclip, ox, oy = rect, clip, 0, 0
        ck = (img.serial, crect, mode, under, key, enabled, cclip, bool(smooth), dim)
        hit = self.cache.get(ck)
        if hit is None:
            res = compose_image(img, crect, mode, under, key, enabled, cclip, smooth, dim)
            if res is None:
                hit = (None, 0, 0)
            else:
                ppm, x, y, _w, _h = res
                hit = (tk.PhotoImage(data=ppm, format="PPM"), x, y)
            self.cache[ck] = hit
        if hit[0] is None:
            return None
        return hit[0], hit[1] + ox, hit[2] + oy




def clamp_scale(v):
    try:
        v = int(v)
    except (TypeError, ValueError):
        return 1
    return max(1, min(MAX_SCALE, v))


def eff_scale(n):
    """effective text scale: nearest node (self/ancestor) with an override,
    else the window's text_scale - same rule as wscale() in lib_guitk.c"""
    t, root = n, n
    while t is not None:
        if t.kind != "window" and int(t.p.get("tscale", 0) or 0) > 0:
            return clamp_scale(t.p["tscale"])
        root = t
        t = t.parent
    return clamp_scale(root.p.get("text_scale", 1))


def top_inset(n):
    """room a titled group box reserves for its caption (panel_top_inset in lib_guitk.c)"""
    if n.kind == "panel" and n.p.get("bordered") and n.p.get("text"):
        return TEXT_H * eff_scale(n)
    return 0


def text_size(s, sc=1):
    lines = (s or "").split("\n")
    return max(len(l) for l in lines) * CHAR_W * sc, len(lines) * TEXT_H * sc


def auto_pref(n):
    p, k = n.p, n.kind
    sc = eff_scale(n)
    tw, th = text_size(p["text"], sc) if "text" in p else (0, TEXT_H * sc)
    if k in ("label", "tlabel"):
        return tw, th
    if k == "button":
        return max(60, tw + 20 * sc), th + 12 * sc
    if k in ("check", "radio"):
        return BOX_SZ * sc + 6 + tw, max(th, BOX_SZ * sc) + 4
    if k == "text":
        return 140, TEXT_H * sc + 8
    if k == "slider":
        return (18, 120) if n.p.get("vertical") else (120, 18)
    if k == "progress":
        return 120, 16
    if k == "knob":
        return 44, 44
    if k == "dropdown":
        return 140, TEXT_H * sc + 8
    if k == "list":
        return 120, 100
    if k == "sep":
        return 1, 1
    if k == "canvas":
        return 64, 64
    if k == "image":
        img, _msg = node_image(n)
        return (img.w, img.h) if img else (64, 64)
    if k == "ibutton":
        img, _msg = node_image(n)
        e = 8 if p.get("framed") else 0
        s_ = max(1, min(8, int(p.get("scale", 1) or 1)))
        iw_, ih_ = (img.w, img.h) if img else (32, 32)
        return iw_ * s_ + e, ih_ * s_ + e
    if k == "tbutton":              # flat toolbar button
        icon, _msg = node_icon(n)
        hasi, hast = icon is not None, bool(p["text"])
        iw_, ih_ = (icon.w, icon.h) if hasi else (0, 0)
        return (iw_ + (6 if hasi and hast else 0) + (tw if hast else 0) + 12 * sc,
                max(th if hast else 0, ih_) + 8 * sc)
    if k == "tsep":
        return 1, 1
    if k == "tspacer":              # an empty label with weight 1
        return 0, TEXT_H * sc
    if k in ("panel", "toolbar"):
        if p["layout"] == "NONE":
            return p["w"], p["h"]
        if p["layout"] == "GRID":
            colw, rowh, _wt, ncu, nr = grid_measure(n)
            sw = sum(colw[:ncu]) + p["spacing"] * max(0, ncu - 1)
            sh = sum(rowh[:nr]) + p["spacing"] * max(0, nr - 1)
            return sw + 2 * p["padding"], sh + 2 * p["padding"] + top_inset(n)
        vert = p["layout"] == "VBOX"
        total = cross = cnt = 0
        for c in n.children:
            if not c.p["visible"]:
                continue
            cw, ch = get_pref(c)
            total += ch if vert else cw
            cross = max(cross, cw if vert else ch)
            cnt += 1
        if cnt > 1:
            total += p["spacing"] * (cnt - 1)
        pad = 2 * p["padding"]
        return (cross if vert else total) + pad, (total if vert else cross) + pad + top_inset(n)
    return 0, 0


def get_pref(n):
    pw, ph = auto_pref(n)
    if n.p["pref_w"] > 0:
        pw = n.p["pref_w"]
    if n.p["pref_h"] > 0:
        ph = n.p["pref_h"]
    return pw, ph


def _span(c, nc):
    return max(1, min(nc, int(c.p.get("colspan", 1) or 1)))


def grid_measure(p):
    """mirrors grid_measure() in lib_guitk.c; sets c.cell = (col, row)"""
    cfg = int(p.p.get("cols", 2))
    if cfg <= 0:                      # auto: as many columns as fit
        vis0 = [c for c in p.children if c.p["visible"]]
        mw = max([get_pref(c)[0] for c in vis0] or [0])
        sp0 = p.p["spacing"]
        width = (p.rect[2] - 2 * p.p["padding"]) if p.rect else 0
        nc = (width + sp0) // (mw + sp0) if width > 0 and mw > 0 else 1
    else:
        nc = cfg
    nc = max(1, min(GRID_MAX_COLS, nc))
    colw, colwt, rowh = [0] * GRID_MAX_COLS, [0] * GRID_MAX_COLS, [0] * 64
    r = col = ncu = 0
    vis = [c for c in p.children if c.p["visible"]]
    for c in vis:
        sp = _span(c, nc)
        if col + sp > nc:
            col = 0
            r += 1
        r = min(r, 63)
        c.cell = (col, r)
        pw, ph = get_pref(c)
        if sp == 1:
            colw[col] = max(colw[col], pw)
            if c.p["weight"] > 0:
                colwt[col] = max(colwt[col], c.p["weight"])
        rowh[r] = max(rowh[r], ph)
        col += sp
        ncu = max(ncu, col)
        if col >= nc:
            col = 0
            r += 1
    nr = min(64, r if col == 0 else r + 1)
    for c in vis:
        sp = _span(c, nc)
        if sp <= 1:
            continue
        pw, _ph = get_pref(c)
        tot = sum(colw[c.cell[0]:c.cell[0] + sp]) + p.p["spacing"] * (sp - 1)
        if tot < pw:
            colw[c.cell[0] + sp - 1] += pw - tot
    return colw, rowh, colwt, ncu, nr


def layout_grid(p):
    ax, ay, aw, ah = p.rect
    pad, sp = p.p["padding"], p.p["spacing"]
    colw, rowh, colwt, ncu, nr = grid_measure(p)
    nc = ncu
    if ncu == 0:
        return
    iw = max(0, aw - 2 * pad)
    free = iw - sp * (ncu - 1) - sum(colw[:ncu])
    totw = sum(colwt[:ncu])
    colx, pos, dist, seen = [], ax + pad, 0, 0
    for i in range(ncu):
        main = colw[i]
        if colwt[i] > 0 and totw > 0 and free > 0:
            seen += colwt[i]
            share = free - dist if seen == totw else cdiv(free * colwt[i], totw)
            dist += share
            main += share
        colw[i] = main
        colx.append(pos)
        pos += main + sp
    rowy, pos = [], ay + pad + top_inset(p)
    for i in range(nr):
        rowy.append(pos)
        pos += rowh[i] + sp
    for c in p.children:
        if not c.p["visible"]:
            continue
        col, row = c.cell
        spn = min(_span(c, nc), ncu - col)
        w = sum(colw[col:col + spn]) + sp * (spn - 1)
        pw_ = c.p["pref_w"]
        cw = pw_ if 0 < pw_ < w else w
        c.rect = (colx[col], rowy[row], max(1, cw), max(1, rowh[row]))
        layout_children(c)


def layout_children(p):
    if not is_container(p):
        return
    lay = p.p["layout"]
    vis = [c for c in p.children if c.p["visible"]]
    ax, ay, aw, ah = p.rect
    if lay == "NONE":
        for c in vis:
            pw, ph = get_pref(c)
            c.rect = (ax + c.p["x"], ay + c.p["y"] + top_inset(p),
                      c.p["w"] if c.p["w"] > 0 else pw,
                      c.p["h"] if c.p["h"] > 0 else ph)
            layout_children(c)
        return
    if not vis:
        return
    if lay == "GRID":
        layout_grid(p)
        return
    vert = lay == "VBOX"
    pad, sp = p.p["padding"], p.p["spacing"]
    top = top_inset(p)
    ix, iy = ax + pad, ay + pad + top
    iw, ih = max(0, aw - 2 * pad), max(0, ah - 2 * pad - top)
    fixed = totw = 0
    for c in vis:
        pw, ph = get_pref(c)
        fixed += ph if vert else pw
        if c.p["weight"] > 0:
            totw += c.p["weight"]
    avail = (ih if vert else iw) - sp * (len(vis) - 1)
    freesp = avail - fixed
    pos = iy if vert else ix
    dist = seen = 0
    for c in vis:
        pw, ph = get_pref(c)
        main = ph if vert else pw
        wgt = c.p["weight"]
        if wgt > 0 and totw > 0:
            seen += wgt
            share = freesp - dist if seen == totw else cdiv(freesp * wgt, totw)
            dist += share
            main += share
        if main < 1:
            main = 1
        cross_avail = iw if vert else ih
        cross_pref = c.p["pref_w"] if vert else c.p["pref_h"]
        if cross_pref <= 0 and vert and c.kind == "slider" and c.p.get("vertical"):
            cross_pref = pw
        cross = cross_pref if 0 < cross_pref < cross_avail else cross_avail
        c.rect = (ix, pos, cross, main) if vert else (pos, iy, main, cross)
        pos += main + sp
        layout_children(c)


def compute_layout(root):
    root.rect = (0, 0, int(root.p["width"]), int(root.p["height"]))
    layout_children(root)


def widget_at(n, x, y):
    if n.kind != "window" and not n.p["visible"]:
        return None
    ax, ay, aw, ah = n.rect
    if not (ax <= x < ax + aw and ay <= y < ay + ah):
        return None
    for c in reversed(n.children):
        r = widget_at(c, x, y)
        if r:
            return r
    return n


# --------------------------------------------------------------------------
# C code generation
# --------------------------------------------------------------------------

C_WORDS = set("""auto break case char const continue default do double else enum
extern float for goto if inline int long register return short signed sizeof
static struct switch typedef union unsigned void volatile while""".split())
RESERVED = {"ui", "root", "th", "argc", "argv", "build_ui", "md_main"} | C_WORDS

USER_RE = re.compile(r"/\* USER CODE BEGIN (\S+) \*/\n(.*?)/\* USER CODE END \1 \*/", re.S)

DEF_CB = "    /* TODO: react to the widget here */\n"
DEF_DRAW = "    win_fill_rect(win, x, y, cw, ch, WIN_RGB(0, 0, 0));\n"
DEF_EVENT = "    return 0;\n"
DEF_IDLE = "    /* TODO: called once per frame from tk_ui_run() */\n"
DEF_BODIES = {DEF_CB.strip(), DEF_DRAW.strip(), DEF_EVENT.strip(), DEF_IDLE.strip()}


def ident(s, fallback="w"):
    s = re.sub(r"[^A-Za-z0-9_]", "_", s or "")
    if not s or s[0].isdigit():
        s = fallback + "_" + s
    return s


def c_str(s):
    out = []
    for b in (s or "").encode("latin-1", "replace"):
        ch = chr(b)
        if ch == "\\":
            out.append("\\\\")
        elif ch == '"':
            out.append('\\"')
        elif ch == "\n":
            out.append("\\n")
        elif ch == "\t":
            out.append("\\t")
        elif ch == "\r":
            out.append("\\r")
        elif 32 <= b < 127:
            out.append(ch)
        else:
            out.append("\\%03o" % b)
    return '"' + "".join(out) + '"'


def c_color(h):
    m = re.fullmatch(r"#([0-9a-fA-F]{2})([0-9a-fA-F]{2})([0-9a-fA-F]{2})", h or "")
    if not m:
        return None
    return "WIN_RGB(%d, %d, %d)" % tuple(int(g, 16) for g in m.groups())


def c_icon_array(sym, img):
    """static const uint32_t array of 0xAARRGGBB pixels (top-down) for a toolbar icon"""
    rgba = img.rgba
    px = ["0x%08X" % ((rgba[i + 3] << 24) | (rgba[i] << 16) | (rgba[i + 1] << 8) | rgba[i + 2])
          for i in range(0, len(rgba), 4)]
    out = ["static const uint32_t %s[%d] = {" % (sym, len(px))]
    for i in range(0, len(px), 8):
        out.append("    " + ", ".join(px[i:i + 8]) + ",")
    out.append("};\n")
    return "\n".join(out)


def extract_user(text):
    d = {}
    for m in USER_RE.finditer(text or ""):
        body = m.group(2).rstrip(" \t")
        d.setdefault(m.group(1), body)
    return d


def assign_vars(nodes):
    used, out = set(RESERVED), {}
    for n in nodes:
        base = ident(n.p["name"], KIND_INFO[n.kind][1])
        if base in RESERVED:
            base += "_w"
        v, i = base, 2
        while v in used:
            v = "%s_%d" % (base, i)
            i += 1
        used.add(v)
        out[id(n)] = v
    return out


def callbacks_of(n, fix=None):
    """list of (kind, name) for a node: kind in cb/draw/event"""
    p, res = n.p, []
    fix = fix or (lambda raw: ident(raw.strip()))
    if n.kind == "canvas":
        if p["draw"].strip():
            res.append(("draw", fix(p["draw"])))
        if p["event"].strip():
            res.append(("event", fix(p["event"])))
    else:
        for key in ("cb", "activate"):
            if p.get(key, "").strip():
                res.append(("cb", fix(p[key])))
    return res


def generate(root, existing=""):
    user = extract_user(existing)
    nodes = [n for n in walk(root)][1:]
    vars_ = assign_vars(nodes)
    # A callback must not share a C name with a widget variable (or ui/build_ui/...),
    # e.g. widget "ok_btn" + handler "ok_btn" -> auto-rename the handler to "on_ok_btn".
    taken = set(vars_.values()) | set(RESERVED)
    renamed = {}                      # new handler name -> name the user typed

    # toolbar icons: embedded as static const arrays named <widget>_icon
    icons = {}                        # id(node) -> (symbol, Decoded)
    for n in nodes:
        if n.kind == "tbutton":
            img, _msg = node_icon(n)
            if img is not None:
                sym = vars_[id(n)] + "_icon"
                while sym in taken:
                    sym += "_"
                taken.add(sym)
                icons[id(n)] = (sym, img)

    def cname(raw):
        orig = ident(raw.strip())
        name = orig
        while name in taken:
            name = name + "_cb" if name.startswith("on_") else "on_" + name
        if name != orig:
            renamed[name] = orig
        return name

    cbs = {}
    for n in nodes:
        for kind, name in callbacks_of(n, cname):
            cbs.setdefault(name, (kind, vars_[id(n)]))

    idle_name = None
    if root.p.get("idle", "").strip():
        idle_name = cname(root.p["idle"])
        cbs.setdefault(idle_name, ("idle", "ui"))

    for new, old in renamed.items():
        if "cb:" + old in user and "cb:" + new not in user:
            user["cb:" + new] = user.pop("cb:" + old)

    def block(name, default, ind="    "):
        body = user.get(name, default)
        if body and not body.endswith("\n"):
            body += "\n"
        return "%s/* USER CODE BEGIN %s */\n%s%s/* USER CODE END %s */\n" % (
            ind, name, body, ind, name)

    def top_block(name):
        return "/* USER CODE BEGIN %s */\n%s/* USER CODE END %s */\n" % (
            name, (user.get(name, "") if user.get(name, "").endswith("\n") or not user.get(name, "") else user[name] + "\n"), name)

    L = []
    L.append("/* Generated by guitk_designer.py - edit only between the USER CODE markers;\n"
             " * anything else is overwritten when the project is exported again.\n"
             " * Project: %s  (guitk.sqrl, depends on libc.sqrl, fnt.sqrl, windows.sqrl) */\n"
             % root.p["title"].replace("*/", "* /"))
    L.append('#include "libc/libc.h"')
    L.append('#include "libc/string.h"')
    L.append('#include "windows.h"')
    L.append('#include "lib_guitk.h"\n')
    L.append(top_block("includes"))
    L.append("static tk_ui_t *ui;")
    for n in nodes:
        L.append("static tk_widget_t *%s;" % vars_[id(n)])
    L.append("")
    L.append(top_block("globals"))

    if icons:
        L.append("/* toolbar icons (0xAARRGGBB, top-down) embedded from the files set in the designer */")
        for sym, img in icons.values():
            L.append(c_icon_array(sym, img))

    for name, (kind, owner) in cbs.items():
        if kind == "cb":
            L.append("static void %s(tk_widget_t *w, void *user)\n{\n    (void)w; (void)user;\n%s}\n"
                     % (name, block("cb:" + name, DEF_CB)))
        elif kind == "idle":
            L.append("static void %s(tk_ui_t *u, void *user)\n{\n    (void)u; (void)user;\n%s}\n"
                     % (name, block("cb:" + name, DEF_IDLE)))
        elif kind == "draw":
            L.append("static void %s(tk_widget_t *w, win_t *win, int x, int y, int cw, int ch, void *user)\n"
                     "{\n    (void)w; (void)win; (void)x; (void)y; (void)cw; (void)ch; (void)user;\n%s}\n"
                     % (name, block("cb:" + name, DEF_DRAW)))
        else:
            L.append("static int %s(tk_widget_t *w, const win_event_t *ev, void *user)\n"
                     "{\n    (void)w; (void)ev; (void)user;\n%s}\n"
                     % (name, block("cb:" + name, DEF_EVENT)))

    # ---- build_ui ----
    B = []

    def cbarg(p, key):
        v = p.get(key, "").strip()
        return cname(v) if v else "NULL"

    def emit(n, pv, parent_layout):
        p, k, v = n.p, n.kind, vars_[id(n)]
        if k == "panel":
            ctor = "tk_panel(%s, TK_LAYOUT_%s)" % (pv, p["layout"])
        elif k == "label":
            ctor = "tk_label(%s, %s)" % (pv, c_str(p["text"]))
        elif k == "button":
            ctor = "tk_button(%s, %s, %s, NULL)" % (pv, c_str(p["text"]), cbarg(p, "cb"))
        elif k == "check":
            ctor = "tk_checkbox(%s, %s, %d, %s, NULL)" % (pv, c_str(p["text"]), int(p["checked"]), cbarg(p, "cb"))
        elif k == "radio":
            ctor = "tk_radio(%s, %s, %d, %d, %s, NULL)" % (pv, c_str(p["text"]), p["group"], int(p["checked"]), cbarg(p, "cb"))
        elif k == "text":
            ctor = "tk_textbox(%s, %s, %d, %s, NULL)" % (pv, c_str(p["text"]), p["max_len"], cbarg(p, "cb"))
        elif k == "slider":
            ctor = "tk_slider(%s, %d, %d, %d, %s, NULL)" % (pv, p["min"], p["max"], p["value"], cbarg(p, "cb"))
        elif k == "knob":
            ctor = "tk_knob(%s, %d, %d, %d, %s, NULL)" % (pv, p["min"], p["max"], p["value"], cbarg(p, "cb"))
        elif k == "dropdown":
            ctor = "tk_dropdown(%s, %s, NULL)" % (pv, cbarg(p, "cb"))
        elif k == "progress":
            ctor = "tk_progress(%s, %d, %d, %d)" % (pv, p["min"], p["max"], p["value"])
        elif k == "list":
            ctor = "tk_list(%s, %s, NULL)" % (pv, cbarg(p, "cb"))
        elif k == "sep":
            ctor = "tk_separator(%s)" % pv
        elif k == "image":
            ctor = "tk_image(%s)" % pv
        elif k == "ibutton":
            ctor = "tk_image_button(%s, %s, NULL)" % (pv, cbarg(p, "cb"))
        elif k == "toolbar":
            ctor = "tk_toolbar(%s)" % pv
        elif k == "tsep":
            ctor = "tk_toolbar_separator(%s)" % pv
        elif k == "tlabel":
            ctor = "tk_toolbar_label(%s, %s)" % (pv, c_str(p["text"]))
        elif k == "tspacer":
            ctor = "tk_toolbar_spacer(%s)" % pv
        elif k == "tbutton":
            ic = icons.get(id(n))
            sym, iw_, ih_ = (ic[0], ic[1].w, ic[1].h) if ic else ("NULL", 0, 0)
            txt = c_str(p["text"]) if p["text"] else "NULL"
            if p["toggle"]:
                ctor = "tk_toolbar_toggle(%s, %s, %s, %d, %d, %d, %s, NULL)" % (
                    pv, txt, sym, iw_, ih_, int(p["checked"]), cbarg(p, "cb"))
            elif ic:
                ctor = "tk_toolbar_icon(%s, %s, %d, %d, %s, %s, NULL)" % (
                    pv, sym, iw_, ih_, txt, cbarg(p, "cb"))
            else:
                ctor = "tk_toolbar_button(%s, %s, %s, NULL)" % (pv, c_str(p["text"]), cbarg(p, "cb"))
        else:
            ctor = "tk_canvas(%s, %s, %s, NULL)" % (pv, cbarg(p, "draw"), cbarg(p, "event"))
        B.append("    %s = %s;" % (v, ctor))
        B.append("    if (%s) {" % v)
        S = []
        if k == "panel":
            if p["padding"] or p["spacing"]:
                S.append("tk_set_layout(%s, TK_LAYOUT_%s, %d, %d);" % (v, p["layout"], p["padding"], p["spacing"]))
            if p["layout"] == "GRID" and int(p.get("cols", 2)) != 2:
                S.append("tk_set_grid_columns(%s, %d);" % (v, int(p["cols"])))
            if p["bordered"]:
                S.append("tk_panel_set_border(%s, 1);" % v)
            if p.get("scrollable"):
                S.append("tk_panel_set_scrollable(%s, 1);" % v)
            if p["text"]:
                S.append("tk_set_text(%s, %s);" % (v, c_str(p["text"])))
        if parent_layout == "NONE" and (p["x"] or p["y"] or p["w"] or p["h"]):
            S.append("tk_set_bounds(%s, %d, %d, %d, %d);" % (v, p["x"], p["y"], p["w"], p["h"]))
        if k == "toolbar" and (p["padding"], p["spacing"]) != (TB_PADDING, TB_SPACING):
            S.append("tk_set_layout(%s, TK_LAYOUT_HBOX, %d, %d);" % (v, p["padding"], p["spacing"]))
        if parent_layout != "NONE":
            # the toolbar constructors already apply their own size/weight defaults
            dpw, dph, dwt = {"tsep": (TB_SEP_W, 0, 0), "tspacer": (0, 0, 1)}.get(k, (0, 0, 0))
            if (p["pref_w"], p["pref_h"]) != (dpw, dph):
                S.append("tk_set_size(%s, %d, %d);" % (v, p["pref_w"], p["pref_h"]))
            if p["weight"] != dwt:
                S.append("tk_set_weight(%s, %d);" % (v, max(0, p["weight"])))
            if parent_layout == "GRID" and int(p.get("colspan", 1) or 1) > 1:
                S.append("tk_set_col_span(%s, %d);" % (v, int(p["colspan"])))
        if k in FOCUS_DEFAULT and bool(p.get("focusable", FOCUS_DEFAULT[k])) != FOCUS_DEFAULT[k]:
            S.append("tk_set_focusable(%s, %d);" % (v, int(bool(p["focusable"]))))
        if not p["visible"]:
            S.append("tk_set_visible(%s, 0);" % v)
        if not p["enabled"]:
            S.append("tk_set_enabled(%s, 0);" % v)
        if int(p.get("tscale", 0) or 0) > 0:
            S.append("tk_set_text_scale(%s, %d);" % (v, clamp_scale(p["tscale"])))
        if k in ("label", "tlabel") and p["align"] != "LEFT":
            S.append("tk_set_align(%s, TK_ALIGN_%s);" % (v, p["align"]))
        for key, fn in (("fg", "tk_set_fg"), ("bg", "tk_set_bg")):
            c = c_color(p[key])
            if c:
                S.append("%s(%s, %s);" % (fn, v, c))
        if k == "text":
            if p["hint"]:
                S.append("tk_textbox_set_hint(%s, %s);" % (v, c_str(p["hint"])))
            if p["password"]:
                S.append("tk_textbox_set_password(%s, 1);" % v)
        if k in ("text", "list") and p["activate"].strip():
            S.append("tk_set_activate(%s, %s);" % (v, cname(p["activate"])))
        if k == "list":
            for it in p["items"].split("|"):
                if it != "":
                    S.append("tk_list_add(%s, %s);" % (v, c_str(it)))
        if k == "slider" and p.get("vertical"):
            S.append("tk_slider_set_vertical(%s, 1);" % v)
        if k == "dropdown":
            _its = [i for i in p["items"].split("|") if i != ""]
            for it in _its:
                S.append("tk_dropdown_add(%s, %s);" % (v, c_str(it)))
            if _its and int(p.get("selected") or 0) > 0:
                S.append("tk_dropdown_select(%s, %d);" % (v, int(p["selected"])))
        if k == "image":
            if p["src"].strip():
                S.append("tk_image_load(%s, %s, %d);" % (v, c_str(p["src"].strip()), int(p["ilib_id"] or 0)))
            if p["mode"] in IMAGE_MODES and p["mode"] != "CENTER":
                S.append("tk_image_set_mode(%s, TK_IMAGE_%s);" % (v, p["mode"]))
            ck = c_color(p["colorkey"])
            if ck:
                S.append("tk_image_set_colorkey(%s, %s);" % (v, ck))
            if p.get("smooth"):
                S.append("tk_image_set_smooth(%s, 1);" % v)
            if p["cb"].strip():
                S.append("tk_set_callback(%s, %s);" % (v, cname(p["cb"])))
        if k == "ibutton":
            if p["src"].strip():
                S.append("tk_image_load(%s, %s, %d);" % (v, c_str(p["src"].strip()), int(p["ilib_id"] or 0)))
            for st, key in (("HOVER", "hover_src"), ("DOWN", "down_src")):
                if p[key].strip():
                    S.append("tk_image_button_load(%s, TK_IBTN_%s, %s, %d);" % (v, st, c_str(p[key].strip()), int(p["ilib_id"] or 0)))
            if p["mode"] in IMAGE_MODES and p["mode"] != "CENTER":
                S.append("tk_image_set_mode(%s, TK_IMAGE_%s);" % (v, p["mode"]))
            ck = c_color(p["colorkey"])
            if ck:
                S.append("tk_image_set_colorkey(%s, %s);" % (v, ck))
            if p.get("smooth"):
                S.append("tk_image_set_smooth(%s, 1);" % v)
            if int(p.get("scale", 1) or 1) > 1:
                S.append("tk_image_button_set_scale(%s, %d);" % (v, min(8, int(p["scale"]))))
            if p.get("framed"):
                S.append("tk_image_button_set_frame(%s, 1);" % v)
        for s in S:
            B.append("        " + s)
        if is_container(n):
            pass
        B.append("    }")
        for c in n.children:
            emit(c, v, p["layout"] if is_container(n) else "NONE")

    L.append("static void build_ui(void)\n{")
    L.append("    tk_widget_t *root = tk_ui_root(ui);")
    L.append("    tk_set_layout(root, TK_LAYOUT_%s, %d, %d);" % (
        root.p["layout"], root.p["padding"], root.p["spacing"]))
    if root.p["layout"] == "GRID":
        L.append("    tk_set_grid_columns(root, %d);" % int(root.p.get("cols", 2)))
    if clamp_scale(root.p.get("text_scale", 1)) != 1:
        L.append("    tk_ui_set_text_scale(ui, %d);" % clamp_scale(root.p["text_scale"]))
    if root.p["theme"] != "dark":
        L.append("    {\n        tk_theme_t th;\n        tk_theme_%s(&th);\n        tk_ui_set_theme(ui, &th);\n    }" % root.p["theme"])
    for c in root.children:
        emit(c, "root", root.p["layout"])
    L.extend(B)
    L.append("}\n")

    L.append("int md_main(long argc, char **argv)\n{")
    L.append("    (void)argc; (void)argv;")
    wflags = []
    if not root.p.get("btn_maximize", True):
        wflags.append("WIN_FLAG_NO_MAXIMIZE")
    if not root.p.get("btn_minimize", True):
        wflags.append("WIN_FLAG_NO_MINIMIZE")
    if not root.p.get("btn_close", True):
        wflags.append("WIN_FLAG_NO_CLOSE")
    if wflags:
        L.append("    ui = tk_ui_create_window_flags(%s, %d, %d, %s);"
                 % (c_str(root.p["title"]), root.p["width"], root.p["height"], " | ".join(wflags)))
    else:
        L.append("    ui = tk_ui_create_window(%s, %d, %d);" % (c_str(root.p["title"]), root.p["width"], root.p["height"]))
    L.append("    if (!ui) return 1;")
    L.append("    build_ui();")
    if idle_name:
        L.append("    tk_ui_set_idle(ui, %s, NULL);" % idle_name)
    L.append(block("init", ""))
    L.append("    tk_ui_run(ui);")
    L.append("    tk_ui_destroy(ui);")
    L.append("    return 0;\n}")

    orphans = [(k, b) for k, b in user.items()
               if k.startswith("cb:") and k[3:] not in cbs and b.strip() and b.strip() not in DEF_BODIES]
    if orphans:
        L.append("\n#if 0 /* handlers no longer used by the designer - your code is parked here */")
        for k, b in orphans:
            if not b.endswith("\n"):
                b += "\n"
            L.append("/* USER CODE BEGIN %s */\n%s/* USER CODE END %s */" % (k, b, k))
        L.append("#endif")
    return "\n".join(L) + "\n"


# --------------------------------------------------------------------------
# GUI
# --------------------------------------------------------------------------

def fields_for(n):
    """property form spec: (key, label, type[, choices])"""
    k = n.kind
    if k == "window":
        return [("title", "Title", "str"), ("width", "Width", "int"), ("height", "Height", "int"),
                ("theme", "Theme", "choice", list(THEMES)),
                ("layout", "Layout", "choice", LAYOUTS),
                ("padding", "Padding", "int"), ("spacing", "Spacing", "int"),
                ("cols", "Grid columns (0=auto)", "int"),
                ("text_scale", "Text scale (1-8)", "int"),
                ("btn_minimize", "Minimize button", "bool"),
                ("btn_maximize", "Maximize button", "bool"),
                ("btn_close", "Close button", "bool"),
                ("idle", "Idle handler (per frame)", "str")]
    f = [("name", "Name", "ident")]
    if k == "tsep":
        return f + [("pref_w", "Width", "int"), ("pref_h", "Pref. height (0=full)", "int"),
                    ("visible", "Visible", "bool")]
    if k == "tspacer":
        return f + [("weight", "Weight", "int"), ("visible", "Visible", "bool")]
    if k == "panel":
        f += [("layout", "Layout", "choice", LAYOUTS), ("padding", "Padding", "int"),
              ("spacing", "Spacing", "int"), ("cols", "Grid columns (0=auto)", "int"),
              ("bordered", "Border", "bool"),
              ("scrollable", "Scrollable (VBOX/GRID/NONE)", "bool"),
              ("text", "Group title", "text")]
    elif k in ("label", "tlabel"):
        f += [("text", "Text", "text"), ("align", "Align", "choice", ALIGNS)]
    elif k == "button":
        f += [("text", "Text", "text"), ("cb", "On click", "str")]
    elif k == "check":
        f += [("text", "Text", "text"), ("checked", "Checked", "bool"), ("cb", "On toggle", "str")]
    elif k == "radio":
        f += [("text", "Text", "text"), ("group", "Group id", "int"),
              ("checked", "Checked", "bool"), ("cb", "On select", "str")]
    elif k == "text":
        f += [("text", "Text", "text"), ("hint", "Hint", "str"), ("max_len", "Max length", "int"),
              ("password", "Password", "bool"), ("cb", "On change", "str"),
              ("activate", "On Enter", "str")]
    elif k == "slider":
        f += [("min", "Min", "int"), ("max", "Max", "int"), ("value", "Value", "int"),
              ("vertical", "Vertical", "bool"), ("cb", "On change", "str")]
    elif k == "knob":
        f += [("min", "Min", "int"), ("max", "Max", "int"), ("value", "Value", "int"),
              ("cb", "On change", "str")]
    elif k == "dropdown":
        f += [("items", "Items (a|b|c)", "str"), ("selected", "Selected index", "int"),
              ("cb", "On select", "str")]
    elif k == "progress":
        f += [("min", "Min", "int"), ("max", "Max", "int"), ("value", "Value", "int")]
    elif k == "list":
        f += [("items", "Items (a|b|c)", "str"), ("cb", "On select", "str"),
              ("activate", "On activate", "str")]
    elif k == "toolbar":
        f += [("padding", "Padding", "int"), ("spacing", "Spacing", "int")]
    elif k == "tbutton":
        f += [("text", "Text", "text"), ("icon", "Icon file (this PC, embedded)", "file"),
              ("icon_id", "Icon ILIB id", "int"), ("toggle", "Toggle", "bool"),
              ("checked", "Checked (toggle)", "bool"), ("cb", "On click", "str")]
    elif k == "ibutton":
        f += [("src", "Image file (on ModuOS)", "str"), ("hover_src", "Hover image (on ModuOS)", "str"),
              ("down_src", "Pressed image (on ModuOS)", "str"), ("ilib_id", "ILIB image id", "int"),
              ("mode", "Mode", "choice", IMAGE_MODES),
              ("colorkey", "Color key (transparent)", "color"),
              ("smooth", "Smooth scaling", "bool"), ("framed", "Button frame", "bool"), ("scale", "Picture scale (1-8)", "int"),
              ("preview", "Preview file (this PC)", "file"), ("cb", "On click", "str")]
    elif k == "canvas":
        f += [("draw", "Draw handler", "str"), ("event", "Event handler", "str")]
    elif k == "image":
        f += [("src", "Image file (on ModuOS)", "str"), ("ilib_id", "ILIB image id", "int"),
              ("mode", "Mode", "choice", IMAGE_MODES),
              ("colorkey", "Color key (transparent)", "color"),
              ("smooth", "Smooth scaling", "bool"),
              ("preview", "Preview file (this PC)", "file"),
              ("cb", "On click", "str")]
    if k in ("panel", "label", "tlabel", "button", "check", "radio", "text", "list", "dropdown", "toolbar", "tbutton"):
        f += [("tscale", "Text scale (0=inherit)", "int")]
    if k in FOCUS_DEFAULT:
        f += [("focusable", "Keyboard focus", "bool")]
    if n.parent and n.parent.p["layout"] == "NONE":
        f += [("x", "X", "int"), ("y", "Y", "int"), ("w", "Width (0=auto)", "int"),
              ("h", "Height (0=auto)", "int")]
    else:
        f += [("pref_w", "Pref. width", "int"), ("pref_h", "Pref. height", "int"),
              ("weight", "Weight", "int")]
        if n.parent and n.parent.p["layout"] == "GRID":
            f += [("colspan", "Column span", "int")]
    f += [("visible", "Visible", "bool"), ("enabled", "Enabled", "bool"),
          ("fg", "Text color", "color"), ("bg", "Background", "color")]
    return f


def hexc(t):
    return "#%02x%02x%02x" % t


class Renderer:
    def __init__(self, cv, fontfn, theme, imgs=None, clip=(0, 0, 1 << 30, 1 << 30)):
        self.cv, self.fontfn, self.t = cv, fontfn, {k: hexc(v) for k, v in theme.items()}
        self.imgs, self.clip = imgs, clip

    def under(self, n):
        """color an image is blended over: nearest ancestor background"""
        a = n.parent
        while a is not None:
            c = parse_hex(a.p.get("bg", "")) if a.kind != "window" else None
            if c:
                return c
            if a.kind == "toolbar" or (a.kind == "panel" and a.p["bordered"]):
                return parse_hex(self.t["panel"])
            a = a.parent
        return parse_hex(self.t["bg"])

    def text(self, x, y, s, color, maxw=None, sc=1):
        if maxw is not None:
            s = s[:max(0, maxw // (CHAR_W * sc))]
        if s:
            self.cv.create_text(x, y, text=s, anchor="nw", fill=color, font=self.fontfn(sc))

    def draw_tbutton(self, n, en, tc, bg, sc):
        """flat toolbar button: no frame unless toggled on (draw_button in lib_guitk.c)"""
        p, t = n.p, self.t
        ax, ay, aw, ah = n.rect
        on = bool(p["toggle"] and p["checked"])
        if on:
            fill = bg or t["button_down"]
            self.box(ax, ay, aw, ah, fill, t["accent"])
        elif bg:
            self.cv.create_rectangle(ax, ay, ax + aw, ay + ah, fill=bg, outline=bg)
            fill = bg
        else:
            fill = None
        icon, _msg = node_icon(n)
        hasi, hast = icon is not None, bool(p["text"])
        tw, th = text_size(p["text"], sc) if hast else (0, 0)
        cw = (icon.w if hasi else 0) + (6 if hasi and hast else 0) + tw
        cx = max(ax + (aw - cw) // 2, ax + 2)
        if hasi and self.imgs is not None:
            under = parse_hex(fill) if fill else self.under(n)
            try:
                shown = self.imgs.photo(icon, (cx, ay + (ah - icon.h) // 2, icon.w, icon.h),
                                        "TOPLEFT", under, None, en, self.clip, False, 110)
            except Exception:
                shown = None
            if shown:
                self.cv.create_image(shown[1], shown[2], anchor="nw", image=shown[0])
            cx += icon.w + (6 if hast else 0)
        if hast:
            self.text(cx, ay + (ah - th) // 2, p["text"], tc, ax + aw - 2 - cx, sc)

    def box(self, x, y, w, h, fill, border):
        self.cv.create_rectangle(x, y, x + w - 1, y + h - 1, fill=fill, outline=border)

    def draw(self, n):
        if n.kind != "window" and not n.p["visible"]:
            return
        p, t, cv = n.p, self.t, self.cv
        ax, ay, aw, ah = n.rect
        en = True
        w = n
        while w:
            en = en and w.p["enabled"]
            w = w.parent
        fg = p["fg"] if re.fullmatch(r"#[0-9a-fA-F]{6}", p["fg"] or "") else t["fg"]
        bg = p["bg"] if re.fullmatch(r"#[0-9a-fA-F]{6}", p["bg"] or "") else None
        tc = fg if en else t["fg_dim"]
        k = n.kind
        sc = eff_scale(n)
        TH, CW, bs, sbw = TEXT_H * sc, CHAR_W * sc, BOX_SZ * sc, SB_W * sc
        if k == "window":
            self.box(ax, ay, aw, ah, t["bg"], t["bg"])
        elif k == "panel":
            if bg:
                cv.create_rectangle(ax, ay, ax + aw, ay + ah, fill=bg, outline=bg)
            if p["bordered"]:
                fill = bg or t["panel"]
                fy = ay + TH // 2 if p["text"] else ay
                fh = ah - TH // 2 if p["text"] else ah
                self.box(ax, fy, aw, fh, fill, t["border"])
                if p["text"]:
                    tw = len(p["text"]) * CW
                    cv.create_rectangle(ax + 6, ay, ax + 12 + tw, ay + TH, fill=fill, outline=fill)
                    self.text(ax + 9, ay, p["text"], fg, aw - 18, sc)
        elif k in ("label", "tlabel"):
            if bg:
                cv.create_rectangle(ax, ay, ax + aw, ay + ah, fill=bg, outline=bg)
            tw, th = text_size(p["text"], sc)
            y = ay + (ah - th) // 2
            x = ax if p["align"] == "LEFT" else (ax + (aw - tw) // 2 if p["align"] == "CENTER" else ax + aw - tw)
            x = max(x, ax)
            for i, line in enumerate(p["text"].split("\n")):
                self.text(x, y + i * TH, line, tc, ax + aw - x, sc)
        elif k == "button":
            self.box(ax, ay, aw, ah, bg or t["button"], t["border"])
            tw, th = text_size(p["text"], sc)
            self.text(max(ax + 2, ax + (aw - tw) // 2), ay + (ah - th) // 2, p["text"], tc, aw - 4, sc)
        elif k in ("check", "radio"):
            by = ay + (ah - bs) // 2
            if k == "check":
                self.box(ax, by, bs, bs, t["field"], t["border"])
                if p["checked"]:
                    c = t["accent"] if en else t["fg_dim"]
                    cv.create_line(ax + 2 * sc, by + 6 * sc, ax + 4 * sc, by + 8 * sc,
                                   ax + 9 * sc, by + 3 * sc, fill=c, width=2 * sc)
            else:
                cv.create_oval(ax, by, ax + bs, by + bs, fill=t["field"], outline=t["border"])
                if p["checked"]:
                    cx, cy, r = ax + bs // 2, by + bs // 2, 3 * sc
                    cv.create_oval(cx - r, cy - r, cx + r, cy + r, fill=t["accent"], outline=t["accent"])
            self.text(ax + bs + 6, ay + (ah - TH) // 2, p["text"], tc, aw - bs - 6, sc)
        elif k == "text":
            self.box(ax, ay, aw, ah, bg or t["field"], t["border"])
            ty = ay + (ah - TH) // 2
            if not p["text"] and p["hint"]:
                self.text(ax + 4, ty, p["hint"], t["fg_dim"], aw - 8, sc)
            else:
                self.text(ax + 4, ty, "*" * len(p["text"]) if p["password"] else p["text"], tc, aw - 8, sc)
        elif k == "slider" and p.get("vertical"):
            cx_ = ax + aw // 2
            rng = p["max"] - p["min"]
            usable = max(1, ah - SLIDER_THUMB)
            ty_ = ay + (((p["max"] - p["value"]) * usable) // rng if rng > 0 else 0)
            self.box(cx_ - 2, ay, 5, ah, t["field"], t["border"])
            cv.create_rectangle(cx_ - 1, ty_ + SLIDER_THUMB // 2, cx_ + 1, ay + ah - 1,
                                fill=t["accent"] if en else t["fg_dim"], outline="")
            tw_ = min(max(4, aw - 4), 16)
            self.box(cx_ - tw_ // 2, ty_, tw_, SLIDER_THUMB, t["button"], t["border"])
        elif k == "slider":
            cy = ay + ah // 2
            rng = p["max"] - p["min"]
            usable = max(1, aw - SLIDER_THUMB)
            tx = ax + (((p["value"] - p["min"]) * usable) // rng if rng > 0 else 0)
            self.box(ax, cy - 2, aw, 5, t["field"], t["border"])
            cv.create_rectangle(ax + 1, cy - 1, tx + SLIDER_THUMB // 2, cy + 1,
                                fill=t["accent"] if en else t["fg_dim"], outline="")
            th = max(4, ah - 4)
            self.box(tx, cy - th // 2, SLIDER_THUMB, th, t["button"], t["border"])
        elif k == "knob":
            import math
            dd_ = min(aw, ah) - 2
            r = dd_ // 2
            kx, ky = ax + aw // 2, ay + ah // 2
            rng = p["max"] - p["min"]
            sweep = (min(max(p["value"] - p["min"], 0), rng) * 270 / rng) if rng > 0 else 0
            if dd_ >= 10:
                for i in range(0, 271, 6):
                    a = math.radians(135 + i)
                    px, py = kx + r * math.cos(a), ky + r * math.sin(a)
                    col = t["accent"] if (i <= sweep and en) else t["border"]
                    cv.create_rectangle(px - 1, py - 1, px + 1, py + 1, fill=col, outline="")
                br = max(3, r - 5)
                cv.create_oval(kx - br, ky - br, kx + br, ky + br, fill=bg or t["button"], outline=t["border"])
                a = math.radians(135 + sweep)
                cv.create_line(kx + (br / 3) * math.cos(a), ky + (br / 3) * math.sin(a),
                               kx + (br - 2) * math.cos(a), ky + (br - 2) * math.sin(a),
                               fill=tc, width=2)
        elif k == "dropdown":
            items = [i for i in p["items"].split("|") if i != ""]
            self.box(ax, ay, aw, ah, bg or t["field"], t["border"])
            bw = max(12, TH + 4)
            cv.create_rectangle(ax + aw - bw - 1, ay + 1, ax + aw - 1, ay + ah - 1, fill=t["button"], outline="")
            mx, my = ax + aw - bw // 2 - 1, ay + ah // 2 - 1
            cv.create_polygon(mx - 3, my, mx + 4, my, mx, my + 4, fill=tc, outline="")
            sel = int(p.get("selected") or 0)
            if 0 <= sel < len(items):
                self.text(ax + 4, ay + (ah - TH) // 2, items[sel], tc, aw - bw - 10, sc)
        elif k == "progress":
            self.box(ax, ay, aw, ah, t["field"], t["border"])
            rng = p["max"] - p["min"]
            if rng > 0:
                fw = (min(max(p["value"] - p["min"], 0), rng) * max(0, aw - 2)) // rng
                if fw > 0:
                    cv.create_rectangle(ax + 1, ay + 1, ax + 1 + fw, ay + ah - 1,
                                        fill=bg or t["accent"], outline="")
        elif k == "list":
            rh = TH + 4
            rows = max(1, (ah - 2) // rh)
            items = [i for i in p["items"].split("|") if i != ""]
            sb = len(items) > rows
            self.box(ax, ay, aw, ah, bg or t["field"], t["border"])
            for r, it in enumerate(items[:rows]):
                self.text(ax + 4, ay + 1 + r * rh + (rh - TH) // 2, it, tc,
                          aw - 2 - (sbw if sb else 0) - 6, sc)
            if sb:
                sx = ax + aw - 1 - sbw
                cv.create_rectangle(sx, ay + 1, sx + sbw, ay + ah - 1, fill=t["panel"], outline=t["border"])
        elif k == "toolbar":
            fill = bg or t["panel"]
            cv.create_rectangle(ax, ay, ax + aw, ay + ah, fill=fill, outline=fill)
            cv.create_line(ax, ay + ah - 1, ax + aw, ay + ah - 1, fill=t["border"])
        elif k == "tbutton":
            self.draw_tbutton(n, en, tc, bg, sc)
        elif k == "tspacer":
            pass
        elif k in ("sep", "tsep"):
            if aw >= ah:
                cv.create_line(ax, ay + ah // 2, ax + aw, ay + ah // 2, fill=t["border"])
            else:
                cv.create_line(ax + aw // 2, ay, ax + aw // 2, ay + ah, fill=t["border"])
        elif k == "canvas":
            self.box(ax, ay, aw, ah, t["field"], t["border"])
            cv.create_rectangle(ax + 2, ay + 2, ax + aw - 3, ay + ah - 3, outline=t["fg_dim"], dash=(3, 3))
            self.text(ax + 6, ay + 4, "canvas", t["fg_dim"], aw - 12)
        elif k in ("image", "ibutton"):
            if k == "ibutton" and p.get("framed"):
                self.box(ax, ay, aw, ah, bg or t["button"], t["border"])
            elif bg:
                cv.create_rectangle(ax, ay, ax + aw, ay + ah, fill=bg, outline=bg)
            img, msg = node_image(n)
            shown = None
            if img is not None and self.imgs is not None:
                try:
                    rect_, mode_ = (ax, ay, aw, ah), p["mode"]
                    s_ = max(1, min(8, int(p.get("scale", 1) or 1))) if k == "ibutton" else 1
                    if s_ > 1:
                        dw_, dh_ = img.w * s_, img.h * s_
                        rect_, mode_ = (ax + (aw - dw_) // 2, ay + (ah - dh_) // 2, dw_, dh_), "STRETCH"
                    shown = self.imgs.photo(img, rect_, mode_,
                                            parse_hex(bg) or self.under(n),
                                            parse_hex(p["colorkey"]), en, self.clip,
                                            bool(p.get("smooth")))
                except Exception as ex:      # never let a bad image kill the designer
                    msg = "preview error: %s" % ex
                    img = None
            if shown:
                cv.create_image(shown[1], shown[2], anchor="nw", image=shown[0])
            elif img is None:
                # design-time placeholder (nothing is drawn on the device in this case)
                cv.create_rectangle(ax, ay, ax + aw - 1, ay + ah - 1, outline=t["fg_dim"], dash=(3, 3))
                cv.create_line(ax, ay, ax + aw - 1, ay + ah - 1, fill=t["fg_dim"])
                cv.create_line(ax + aw - 1, ay, ax, ay + ah - 1, fill=t["fg_dim"])
                self.text(ax + 4, ay + 2, msg, t["fg_dim"], aw - 8)
        for c in n.children:
            self.draw(c)


class App:
    def __init__(self, project=None, path=None):
        self.proj = project or Project()
        self.path = path
        set_preview_base(path)
        self.imgs = ImageLayer()
        self.sel = self.proj.root
        self.code_job = None
        self.drag = None
        self.loading = False
        self.wx, self.wy = 24, 24          # position of the preview window (drag its title bar)

        self.tkroot = r = tk.Tk()
        self.show_frame = tk.BooleanVar(master=r, value=True)
        r.geometry("1280x760")
        self.mono = tkfont.Font(family="Courier", size=-13)
        self._fonts = {}
        self.build_menu()
        self.build_ui()
        self.refresh_all()
        r.protocol("WM_DELETE_WINDOW", r.destroy)

    def font_for(self, sc):
        """preview font for a text scale (13px glyph box per scale step)"""
        f = self._fonts.get(sc)
        if f is None:
            f = self._fonts[sc] = tkfont.Font(family="Courier", size=-13 * sc)
        return f

    # ---- construction ----
    def build_menu(self):
        r = self.tkroot
        m = tk.Menu(r)
        f = tk.Menu(m, tearoff=0)
        f.add_command(label="New", command=self.cmd_new)
        f.add_command(label="Open...", command=self.cmd_open)
        f.add_command(label="Save", accelerator="Ctrl+S", command=self.cmd_save)
        f.add_command(label="Save as...", command=lambda: self.cmd_save(True))
        f.add_separator()
        f.add_command(label="Load demo (login form)", command=lambda: self.set_project(demo_project()))
        f.add_separator()
        f.add_command(label="Export C", accelerator="Ctrl+E", command=self.cmd_export)
        f.add_command(label="Export C as...", command=lambda: self.cmd_export(True))
        f.add_separator()
        f.add_command(label="Quit", command=r.destroy)
        m.add_cascade(label="File", menu=f)
        e = tk.Menu(m, tearoff=0)
        e.add_command(label="Duplicate", command=self.cmd_dup)
        e.add_command(label="Delete", command=self.cmd_delete)
        e.add_command(label="Move up", command=lambda: self.cmd_move(-1))
        e.add_command(label="Move down", command=lambda: self.cmd_move(1))
        m.add_cascade(label="Edit", menu=e)
        v = tk.Menu(m, tearoff=0)
        v.add_checkbutton(label="Window frame (mdw title bar + border)",
                          variable=self.show_frame, command=self.refresh_preview)
        m.add_cascade(label="View", menu=v)
        r.config(menu=m)
        r.bind("<Control-s>", lambda e: self.cmd_save())
        r.bind("<Control-e>", lambda e: self.cmd_export())

    def setup_style(self):
        r = self.tkroot
        st = ttk.Style(r)
        base = tkfont.nametofont("TkDefaultFont")
        self.f_bold = base.copy(); self.f_bold.configure(weight="bold")
        self.f_small = base.copy(); self.f_small.configure(size=max(7, abs(base.cget("size")) - 1))
        self.f_head = base.copy(); self.f_head.configure(weight="bold", size=abs(base.cget("size")) + 1)
        self.c_bg = st.lookup("TFrame", "background") or "#e8e8e8"
        self.c_hover = "#d6e4f7"
        self.c_dim = "#6b6f7a"
        self.c_accent = "#2f6fdd"
        st.configure("Treeview", rowheight=22)
        st.configure("Section.TLabel", font=self.f_bold)
        st.configure("Tool.TButton", padding=(8, 3))
        st.configure("TNotebook.Tab", padding=(14, 4))
        st.configure("Status.TLabel", padding=(8, 2))

    def build_ui(self):
        r = self.tkroot
        self.setup_style()
        self.status = tk.StringVar(value="Ready")
        ttk.Label(r, textvariable=self.status, anchor="w", relief="sunken",
                  style="Status.TLabel").pack(side="bottom", fill="x")
        self.build_toolbar(r)
        pw = ttk.PanedWindow(r, orient="horizontal")
        pw.pack(fill="both", expand=True)

        left = ttk.PanedWindow(pw, orient="vertical", width=270)
        pw.add(left, weight=0)
        self.build_toolbox(left)
        tf = ttk.Frame(left)
        left.add(tf, weight=1)
        ttk.Label(tf, text="Structure", style="Section.TLabel").pack(anchor="w", padx=6, pady=(6, 2))
        tw = ttk.Frame(tf)
        tw.pack(fill="both", expand=True, padx=4, pady=(0, 4))
        self.tree = ttk.Treeview(tw, show="tree", selectmode="browse")
        ts = ttk.Scrollbar(tw, orient="vertical", command=self.tree.yview)
        self.tree.configure(yscrollcommand=ts.set)
        ts.pack(side="right", fill="y")
        self.tree.pack(fill="both", expand=True)
        self.tree.bind("<<TreeviewSelect>>", self.on_tree_select)
        self.tree.bind("<Delete>", lambda e: self.cmd_delete())
        self.tree.bind("<Button-3>", self.on_tree_menu)

        mid = ttk.Notebook(pw)
        pw.add(mid, weight=1)
        pf = ttk.Frame(mid)
        mid.add(pf, text="Design")
        self.cv = tk.Canvas(pf, bg="#808080", highlightthickness=0)
        hs = ttk.Scrollbar(pf, orient="horizontal", command=self.cv.xview)
        vs = ttk.Scrollbar(pf, orient="vertical", command=self.cv.yview)
        self.cv.configure(xscrollcommand=hs.set, yscrollcommand=vs.set)
        hs.pack(side="bottom", fill="x")
        vs.pack(side="right", fill="y")
        self.cv.pack(fill="both", expand=True)
        self.cv.bind("<Button-1>", self.on_down)
        self.cv.bind("<B1-Motion>", self.on_move)
        self.cv.bind("<ButtonRelease-1>", self.on_up)
        self.cv.bind("<Button-3>", self.on_canvas_menu)
        self.cv.bind("<Delete>", lambda e: self.cmd_delete())
        self.cv.bind("<Motion>", self.on_hover)

        cf = ttk.Frame(mid)
        mid.add(cf, text="C code")
        bar = ttk.Frame(cf)
        bar.pack(fill="x")
        ttk.Button(bar, text="Export C", command=self.cmd_export).pack(side="left", padx=4, pady=2)
        ttk.Button(bar, text="Copy", command=self.cmd_copy).pack(side="left", pady=2)
        self.code = tk.Text(cf, font=self.mono, wrap="none", state="disabled")
        cs = ttk.Scrollbar(cf, command=self.code.yview)
        self.code.configure(yscrollcommand=cs.set)
        cs.pack(side="right", fill="y")
        self.code.pack(fill="both", expand=True)

        right = ttk.Frame(pw, width=310)
        pw.add(right, weight=0)
        self.prop_title = ttk.Label(right, text="Properties", style="Section.TLabel")
        self.prop_title.pack(anchor="w", padx=8, pady=(6, 2))
        holder = ttk.Frame(right)
        holder.pack(fill="both", expand=True)
        pc = tk.Canvas(holder, highlightthickness=0, bg=self.c_bg, width=290)
        ps = ttk.Scrollbar(holder, orient="vertical", command=pc.yview)
        pc.configure(yscrollcommand=ps.set)
        ps.pack(side="right", fill="y")
        pc.pack(side="left", fill="both", expand=True)
        self.pf = ttk.Frame(pc)
        win_id = pc.create_window(0, 0, window=self.pf, anchor="nw")
        self.pf.bind("<Configure>", lambda e: pc.configure(scrollregion=pc.bbox("all")))
        pc.bind("<Configure>", lambda e: pc.itemconfigure(win_id, width=e.width))
        self.pf.columnconfigure(1, weight=1)
        self._wheel_target(pc, holder)

        r.bind("<Control-n>", lambda e: self.cmd_new())
        r.bind("<Control-o>", lambda e: self.cmd_open())
        r.bind("<Control-d>", lambda e: self.cmd_dup())

    # ---- toolbar ----
    def build_toolbar(self, parent):
        bar = ttk.Frame(parent)
        bar.pack(side="top", fill="x")
        def btn(text, cmd, tip):
            b = ttk.Button(bar, text=text, command=cmd, style="Tool.TButton", takefocus=False)
            b.pack(side="left", padx=1, pady=3)
            b.bind("<Enter>", lambda e: self.status.set(tip))
            return b
        def sep():
            ttk.Separator(bar, orient="vertical").pack(side="left", fill="y", padx=5, pady=4)
        btn("\u2795 New", self.cmd_new, "New project (Ctrl+N)")
        btn("\U0001F4C2 Open", self.cmd_open, "Open project (Ctrl+O)")
        btn("\U0001F4BE Save", self.cmd_save, "Save project (Ctrl+S)")
        sep()
        btn("\u2699 Export C", self.cmd_export, "Export C source (Ctrl+E)")
        btn("\u2398 Copy C", self.cmd_copy, "Copy the generated C code")
        sep()
        btn("\u29c9 Duplicate", self.cmd_dup, "Duplicate the selected widget (Ctrl+D)")
        btn("\u2716 Delete", self.cmd_delete, "Delete the selected widget (Del)")
        btn("\u25b2", lambda: self.cmd_move(-1), "Move the widget up in its parent")
        btn("\u25bc", lambda: self.cmd_move(1), "Move the widget down in its parent")
        sep()
        ttk.Checkbutton(bar, text="Window frame", variable=self.show_frame, style="Toolbutton",
                        command=self.refresh_preview).pack(side="left", padx=1)
        ttk.Separator(parent, orient="horizontal").pack(side="top", fill="x")

    # ---- mouse wheel helper ----
    def _wheel_target(self, canvas, area):
        def wheel(e):
            d = -1 if (getattr(e, "num", 0) == 4 or getattr(e, "delta", 0) > 0) else 1
            canvas.yview_scroll(d * 2, "units")
        def enter(_e):
            for ev in ("<MouseWheel>", "<Button-4>", "<Button-5>"):
                canvas.bind_all(ev, wheel)
        def leave(_e):
            for ev in ("<MouseWheel>", "<Button-4>", "<Button-5>"):
                canvas.unbind_all(ev)
        area.bind("<Enter>", enter)
        area.bind("<Leave>", leave)

    # ---- toolbox ----
    def build_toolbox(self, parent):
        box = ttk.Frame(parent)
        parent.add(box, weight=1)
        ttk.Label(box, text="Toolbox", style="Section.TLabel").pack(anchor="w", padx=6, pady=(6, 2))
        self.tb_filter = tk.StringVar()
        row = ttk.Frame(box)
        row.pack(fill="x", padx=6, pady=(0, 4))
        e = ttk.Entry(row, textvariable=self.tb_filter)
        e.pack(side="left", fill="x", expand=True)
        ttk.Button(row, text="\u2715", width=2, takefocus=False,
                   command=lambda: self.tb_filter.set("")).pack(side="left", padx=(3, 0))
        self.tb_filter.trace_add("write", lambda *a: self.fill_toolbox())
        e.bind("<Return>", self.tb_first)
        ttk.Label(box, text="Click or drag a widget onto the preview", foreground=self.c_dim,
                  font=self.f_small).pack(anchor="w", padx=8)
        holder = ttk.Frame(box)
        holder.pack(fill="both", expand=True, padx=2, pady=2)
        self.tb_cv = tk.Canvas(holder, highlightthickness=0, bg=self.c_bg)
        sb = ttk.Scrollbar(holder, orient="vertical", command=self.tb_cv.yview)
        self.tb_cv.configure(yscrollcommand=sb.set)
        sb.pack(side="right", fill="y")
        self.tb_cv.pack(side="left", fill="both", expand=True)
        self.tb_in = tk.Frame(self.tb_cv, bg=self.c_bg)
        wid = self.tb_cv.create_window(0, 0, window=self.tb_in, anchor="nw")
        self.tb_in.bind("<Configure>", lambda e: self.tb_cv.configure(scrollregion=self.tb_cv.bbox("all")))
        self.tb_cv.bind("<Configure>", lambda e: self.tb_cv.itemconfigure(wid, width=e.width))
        self._wheel_target(self.tb_cv, holder)
        self.tb_open = {c: True for c, _k in TOOLBOX}
        self.tb_drag = None
        self.fill_toolbox()

    def tb_first(self, _e=None):
        q = self.tb_filter.get().strip().lower()
        for _cat, kinds in TOOLBOX:
            for k in kinds:
                if self.tb_match(k, q):
                    self.cmd_add(k)
                    return

    @staticmethod
    def tb_match(kind, q):
        return (not q) or q in KIND_INFO[kind][0].lower() or q in KIND_DESC.get(kind, "").lower() or q in kind

    def fill_toolbox(self):
        for w in self.tb_in.winfo_children():
            w.destroy()
        q = self.tb_filter.get().strip().lower()
        bg = self.c_bg
        for cat, kinds in TOOLBOX:
            ks = [k for k in kinds if self.tb_match(k, q)]
            if not ks:
                continue
            opened = self.tb_open[cat] or bool(q)
            hdr = tk.Label(self.tb_in, text=("\u25be " if opened else "\u25b8 ") + cat.upper(), anchor="w",
                           bg=bg, fg=self.c_dim, font=self.f_small, cursor="hand2")
            hdr.pack(fill="x", padx=4, pady=(6, 1))
            hdr.bind("<Button-1>", lambda e, c=cat: self.tb_toggle(c))
            if not opened:
                continue
            for k in ks:
                self.tb_row(k)

    def tb_toggle(self, cat):
        self.tb_open[cat] = not self.tb_open[cat]
        self.fill_toolbox()

    def tb_row(self, kind):
        bg = self.c_bg
        row = tk.Frame(self.tb_in, bg=bg, cursor="hand2")
        row.pack(fill="x", padx=2, pady=1)
        g = tk.Label(row, text=KIND_GLYPH.get(kind, "?"), width=4, bg=bg, font=self.f_bold, fg=self.c_accent)
        g.pack(side="left")
        t = tk.Label(row, text=KIND_INFO[kind][0], anchor="w", bg=bg, font=self.f_bold)
        t.pack(side="left", fill="x", expand=True)
        parts = (row, g, t)
        def enter(_e):
            for p in parts:
                p.configure(bg=self.c_hover)
            self.status.set("%s - %s" % (KIND_INFO[kind][0], KIND_DESC.get(kind, "")))
        def leave(_e):
            for p in parts:
                p.configure(bg=bg)
        for p in parts:
            p.bind("<Enter>", enter)
            p.bind("<Leave>", leave)
            p.bind("<ButtonPress-1>", lambda e, k=kind: self.tb_press(e, k))
            p.bind("<B1-Motion>", self.tb_motion)
            p.bind("<ButtonRelease-1>", self.tb_release)

    def tb_press(self, e, kind):
        self.tb_drag = dict(kind=kind, x=e.x_root, y=e.y_root, moved=False, ghost=None)

    def tb_motion(self, e):
        d = self.tb_drag
        if not d:
            return
        if not d["moved"] and abs(e.x_root - d["x"]) + abs(e.y_root - d["y"]) > 6:
            d["moved"] = True
            g = tk.Toplevel(self.tkroot)
            g.overrideredirect(True)
            try:
                g.attributes("-topmost", True)
                g.attributes("-alpha", 0.85)
            except tk.TclError:
                pass
            tk.Label(g, text=" %s %s " % (KIND_GLYPH.get(d["kind"], ""), KIND_INFO[d["kind"]][0]),
                     bg=self.c_accent, fg="white", font=self.f_bold, padx=6, pady=3).pack()
            d["ghost"] = g
            self.tkroot.configure(cursor="plus")
        if d["ghost"]:
            d["ghost"].geometry("+%d+%d" % (e.x_root + 12, e.y_root + 12))

    def tb_release(self, e):
        d, self.tb_drag = self.tb_drag, None
        if not d:
            return
        if d["ghost"]:
            d["ghost"].destroy()
        self.tkroot.configure(cursor="")
        if not d["moved"]:
            self.cmd_add(d["kind"])
            return
        w = self.tkroot.winfo_containing(e.x_root, e.y_root)
        if w is self.cv:
            x = self.cv.canvasx(e.x_root - self.cv.winfo_rootx()) - self.wx
            y = self.cv.canvasy(e.y_root - self.cv.winfo_rooty()) - self.frame_oy()
            hit = widget_at(self.proj.root, x, y) or self.proj.root
            if d["kind"] in TOOL_KINDS:
                if hit.kind == "toolbar" or hit.kind in TOOL_KINDS:
                    self.select(hit)
                self.cmd_add(d["kind"])
            else:
                par = hit if is_container(hit) else hit.parent
                while par is not None and par.kind == "toolbar":
                    par = par.parent
                self.cmd_add(d["kind"], target=par or self.proj.root, pos=(x, y))
        elif w is self.tree:
            self.cmd_add(d["kind"])

    # ---- context menus / hover ----
    def popup_menu(self, e):
        m = tk.Menu(self.tkroot, tearoff=0)
        m.add_command(label="Duplicate", command=self.cmd_dup)
        m.add_command(label="Delete", command=self.cmd_delete)
        m.add_separator()
        m.add_command(label="Move up", command=lambda: self.cmd_move(-1))
        m.add_command(label="Move down", command=lambda: self.cmd_move(1))
        try:
            m.tk_popup(e.x_root, e.y_root)
        finally:
            m.grab_release()

    def on_tree_menu(self, e):
        iid = self.tree.identify_row(e.y)
        if iid in self.byiid:
            self.select(self.byiid[iid])
        self.popup_menu(e)

    def on_canvas_menu(self, e):
        x, y = self.cv.canvasx(e.x) - self.wx, self.cv.canvasy(e.y) - self.frame_oy()
        hit = widget_at(self.proj.root, x, y)
        if hit and hit is not self.sel:
            self.select(hit)
        self.popup_menu(e)

    def on_hover(self, e):
        if self.drag:
            return
        x, y = self.cv.canvasx(e.x) - self.wx, self.cv.canvasy(e.y) - self.frame_oy()
        s = self.sel
        cur = ""
        edge = None if self.widget_handle_hit(x, y) else self.win_edge(x, y)
        if edge:
            cur = {"e": "sb_h_double_arrow", "s": "sb_v_double_arrow", "se": "size_nw_se"}[edge]
        elif self.show_frame.get() and -WM_TITLEBAR_H <= y < 0 and 0 <= x < int(self.proj.root.p["width"]):
            cur = "fleur"
        elif s and s.kind != "window" and s.parent and s.parent.p["layout"] == "NONE":
            sx, sy, sw, sh = s.rect
            if abs(x - (sx + sw)) <= 6 and abs(y - (sy + sh)) <= 6:
                cur = "size_nw_se"
        try:
            self.cv.configure(cursor=cur)
        except tk.TclError:
            self.cv.configure(cursor="")

    # ---- refresh ----
    def refresh_all(self):
        self.refresh_tree()
        self.build_props()
        self.refresh_preview()
        self.schedule_code()

    @staticmethod
    def tree_label(n):
        g = KIND_GLYPH.get(n.kind, "")
        if n.kind == "window":
            return "%s  %s" % (g, n.p["title"])
        return "%s  %s   \u00b7 %s" % (g, n.p["name"], KIND_INFO[n.kind][0])

    def refresh_tree(self):
        self.loading = True
        self.tree.delete(*self.tree.get_children())
        self.byiid = {}

        def add(n, parent):
            label = self.tree_label(n)
            iid = str(id(n))
            self.tree.insert(parent, "end", iid=iid, text=label, open=True)
            self.byiid[iid] = n
            for c in n.children:
                add(c, iid)
        add(self.proj.root, "")
        if self.sel and str(id(self.sel)) in self.byiid:
            self.tree.selection_set(str(id(self.sel)))
        self.loading = False

    def refresh_preview(self):
        root = self.proj.root
        compute_layout(root)
        w, h = int(root.p["width"]), int(root.p["height"])
        oy = WM_TITLEBAR_H if self.show_frame.get() else 0
        self.cv.delete("all")
        self.cv.configure(scrollregion=(0, 0, self.wx + w + 40, self.wy + h + oy + 40))
        self.cv.create_rectangle(0, 0, w, h, fill="#000000", outline="")
        self.imgs.trim()
        Renderer(self.cv, self.font_for, THEMES[root.p["theme"]],
                 self.imgs, (0, 0, w, h)).draw(root)
        s = self.sel
        if s and s.kind in ("image", "ibutton"):
            img, msg = node_image(s)
            self.status.set("%s: %dx%d  (%s)" % (s.p["name"], img.w, img.h, img.fmt) if img
                            else "%s: %s" % (s.p["name"], msg))
        elif s and s.kind == "tbutton" and (s.p.get("icon") or "").strip():
            img, msg = node_icon(s)
            self.status.set("%s: icon %dx%d  (%s) - embedded on export" % (s.p["name"], img.w, img.h, img.fmt)
                            if img else "%s: %s (no icon will be exported)" % (s.p["name"], msg))
        if s and s.kind != "window" and all(a.p["visible"] for a in self.chain(s)):
            x, y, ww, hh = s.rect
            self.cv.create_rectangle(x - 1, y - 1, x + ww, y + hh, outline="#ff9800", width=2)
            if s.parent and s.parent.p["layout"] == "NONE":
                self.cv.create_rectangle(x + ww - 4, y + hh - 4, x + ww + 4, y + hh + 4,
                                         fill="#ff9800", outline="")
        if oy:
            self.cv.move("all", 0, oy)      # content sits below the title bar
            self.draw_frame(root, w, h)
        gs = 4                                  # window resize grips (right, bottom, corner)
        for gx, gy in () if self.sel is not root else ((w, oy + h // 2), (w // 2, oy + h), (w, oy + h)):
            self.cv.create_rectangle(gx - gs, gy - gs, gx + gs, gy + gs,
                                     fill="#ffffff", outline="#2f6fdd", width=2)
        self.cv.move("all", self.wx, self.wy)

    def draw_frame(self, root, w, h):
        """mdw's window chrome (focused look): title bar, 3 buttons, 1px border"""
        cv, c, tb = self.cv, WM_COL, WM_TITLEBAR_H
        cv.create_rectangle(0, 0, w, tb, fill=c["titlebar"], outline=c["titlebar"])
        by = (tb - WM_BTN_SIZE) // 2
        S = WM_BTN_SIZE
        # buttons pack right-to-left (close, maximize, minimize); hidden ones leave no gap
        x = w - WM_BTN_MARGIN
        close_x = max_x = min_x = None
        if root.p.get("btn_close", True):
            x -= S
            close_x = x
            x -= WM_BTN_GAP
        if root.p.get("btn_maximize", True):
            x -= S
            max_x = x
            x -= WM_BTN_GAP
        if root.p.get("btn_minimize", True):
            x -= S
            min_x = x
            x -= WM_BTN_GAP
        if close_x is not None:
            cv.create_rectangle(close_x, by, close_x + S - 1, by + S - 1, fill=c["close_bg"], outline=c["close_bg"])
            cv.create_line(close_x + 2, by + 2, close_x + S - 2, by + S - 2, fill=c["close_x"])
            cv.create_line(close_x + 2, by + S - 3, close_x + S - 2, by + 1, fill=c["close_x"])
        if max_x is not None:
            cv.create_rectangle(max_x, by, max_x + S - 1, by + S - 1, fill=c["btn_bg"], outline=c["btn_bg"])
            cv.create_rectangle(max_x + 3, by + 3, max_x + S - 4, by + S - 4, outline=c["btn_icon"])
        if min_x is not None:
            cv.create_rectangle(min_x, by, min_x + S - 1, by + S - 1, fill=c["btn_bg"], outline=c["btn_bg"])
            cv.create_line(min_x + 3, by + S - 5, min_x + S - 3, by + S - 5, fill=c["btn_icon"])
        left_btn = min(b for b in (min_x, max_x, close_x, w - WM_BTN_MARGIN) if b is not None)
        room = max(0, (left_btn - 6 - 8) // CHAR_W)       # title is clipped left of the buttons
        title = root.p["title"][:room]
        if title:
            cv.create_text(8, (tb - TEXT_H) // 2 + 1, text=title, anchor="nw",
                           fill=c["title_text"], font=self.font_for(1))
        cv.create_rectangle(0, 0, w - 1, tb + h - 1, outline=c["border"])

    @staticmethod
    def chain(n):
        while n and n.kind != "window":
            yield n
            n = n.parent

    def schedule_code(self):
        if self.code_job:
            self.tkroot.after_cancel(self.code_job)
        self.code_job = self.tkroot.after(150, self.refresh_code)

    def read_existing(self):
        p = self.proj.export_path
        if p and os.path.exists(p):
            try:
                with open(p, encoding="latin-1") as f:
                    return f.read()
            except OSError:
                pass
        return ""

    def refresh_code(self):
        self.code_job = None
        try:
            txt = generate(self.proj.root, self.read_existing())
        except Exception as ex:  # keep the UI alive
            txt = "/* codegen error: %s */" % ex
        self.code.configure(state="normal")
        self.code.delete("1.0", "end")
        self.code.insert("1.0", txt)
        self.code.configure(state="disabled")

    def touched(self):
        self.refresh_preview()
        self.schedule_code()

    # ---- properties ----
    def build_props(self):
        for w in self.pf.winfo_children():
            w.destroy()
        n = self.sel
        if not n:
            return
        self.prop_title.configure(text="Properties  \u2014  %s %s" % (KIND_GLYPH.get(n.kind, ""), KIND_INFO[n.kind][0]))
        ttk.Label(self.pf, text=n.p.get("name") or n.p.get("title", ""), font=self.f_head,
                  foreground=self.c_accent).grid(row=0, column=0, columnspan=3, sticky="w", padx=4, pady=(2, 6))
        row = 1
        for spec in fields_for(n):
            key, label, typ = spec[:3]
            ttk.Label(self.pf, text=label).grid(row=row, column=0, sticky="w", padx=(4, 6), pady=2)
            val = n.p.get(key)
            if typ == "bool":
                var = tk.BooleanVar(value=bool(val))
                ttk.Checkbutton(self.pf, variable=var).grid(row=row, column=1, sticky="w")
            elif typ == "choice":
                var = tk.StringVar(value=val)
                ttk.Combobox(self.pf, textvariable=var, values=spec[3], state="readonly").grid(
                    row=row, column=1, sticky="ew")
            else:
                disp = str(val)
                if typ == "text":
                    disp = disp.replace("\n", "\\n")
                var = tk.StringVar(value=disp)
                e = ttk.Entry(self.pf, textvariable=var)
                e.grid(row=row, column=1, sticky="ew")
                if typ == "ident":
                    e.bind("<FocusOut>", lambda ev, n=n, v=var: v.set(n.p["name"]))
                if typ == "color":
                    ttk.Button(self.pf, text="…", width=2,
                               command=lambda v=var: self.pick_color(v)).grid(row=row, column=2, padx=2)
                if typ == "file":
                    ttk.Button(self.pf, text="…", width=2,
                               command=lambda v=var: self.pick_image(v)).grid(row=row, column=2, padx=2)
            var.trace_add("write", lambda *a, n=n, key=key, typ=typ, var=var: self.on_field(n, key, typ, var))
            row += 1

    def pick_image(self, var):
        p = filedialog.askopenfilename(
            title="Preview image",
            filetypes=[("BMP / ILIB", "*.bmp *.ilib"), ("BMP", "*.bmp"),
                       ("ILIB", "*.ilib"), ("all", "*")])
        if p:
            var.set(p)

    def pick_color(self, var):
        c = colorchooser.askcolor(color=var.get() or None)[1]
        if c:
            var.set(c)

    def on_field(self, n, key, typ, var):
        try:
            raw = var.get()
        except tk.TclError:
            return
        if typ == "int":
            try:
                v = int(raw)
            except ValueError:
                return
        elif typ == "bool":
            v = bool(raw)
        elif typ == "ident":
            v = ident(raw, KIND_INFO[n.kind][1])
            if any(o is not n and o.p["name"] == v for o in walk(self.proj.root)):
                return
        elif typ == "color":
            if raw and not re.fullmatch(r"#[0-9a-fA-F]{6}", raw):
                return
            v = raw
        elif typ == "text":
            v = raw.replace("\\n", "\n")
        else:
            v = raw
        n.p[key] = v
        if key in ("name", "title"):
            iid = str(id(n))
            if iid in self.byiid:
                self.tree.item(iid, text=self.tree_label(n))
        self.touched()

    # ---- selection / commands ----
    def select(self, n, from_tree=False):
        self.sel = n
        if not from_tree:
            self.loading = True
            self.tree.selection_set(str(id(n)))
            self.loading = False
        self.build_props()
        self.refresh_preview()

    def on_tree_select(self, _e):
        if self.loading:
            return
        s = self.tree.selection()
        if s and s[0] in self.byiid:
            self.select(self.byiid[s[0]], True)

    def target_parent(self):
        n = self.sel or self.proj.root
        while n.kind == "toolbar" or n.kind in TOOL_KINDS:   # toolbars only hold tool items
            n = n.parent
        return n if is_container(n) else n.parent

    def cmd_add(self, kind, target=None, pos=None):
        index = None
        if kind in TOOL_KINDS:
            par = find_toolbar(self.sel or self.proj.root)
            if par is None:                       # nothing selected inside a toolbar: use the first one
                par = next((c for c in walk(self.proj.root) if c.kind == "toolbar"), None)
            if par is None:
                self.status.set("Add a Toolbar first, then select it to add tool items")
                return
            if self.sel is not None and self.sel.parent is par:     # insert after the selected item
                index = par.children.index(self.sel) + 1
        else:
            par = target if target is not None else self.target_parent()
            if kind == "toolbar" and par.p["layout"] == "VBOX":     # toolbars go on top of a VBOX
                index = 0
        n = self.proj.new(kind)
        if par.p["layout"] == "NONE":
            if pos is not None and par.rect:
                n.p["x"] = max(0, int(round((pos[0] - par.rect[0]) / 4.0)) * 4)
                n.p["y"] = max(0, int(round((pos[1] - par.rect[1]) / 4.0)) * 4)
            else:
                off = 10 + (len(par.children) % 10) * 14
                n.p["x"], n.p["y"] = off, off
        par.add(n, index)
        self.sel = n
        self.refresh_all()
        self.status.set("Added %s to %s" % (n.p["name"], par.p.get("name") or "window"))

    def cmd_delete(self):
        n = self.sel
        if not n or n.kind == "window":
            return
        par = n.parent
        i = par.children.index(n)
        par.children.remove(n)
        self.sel = par.children[min(i, len(par.children) - 1)] if par.children else par
        self.refresh_all()

    def cmd_dup(self):
        n = self.sel
        if not n or n.kind == "window":
            return
        c = Node.from_dict(n.to_dict())
        # attach first so unique_name sees the copy, then rename every node
        par = n.parent
        par.add(c, par.children.index(n) + 1)
        for a, oldname in zip(walk(c), [x.p["name"] for x in walk(n)]):
            a.p["name"] = ""
            a.p["name"] = self.proj.unique_name(a.kind)
            if a.p.get("cb") == "on_" + oldname:
                a.p["cb"] = "on_" + a.p["name"]
        if par.p["layout"] == "NONE":
            c.p["x"] += 12
            c.p["y"] += 12
        self.sel = c
        self.refresh_all()

    def cmd_move(self, d):
        n = self.sel
        if not n or not n.parent:
            return
        ch = n.parent.children
        i = ch.index(n)
        j = i + d
        if 0 <= j < len(ch):
            ch[i], ch[j] = ch[j], ch[i]
            self.refresh_all()

    # ---- canvas mouse ----
    def frame_oy(self):
        return (WM_TITLEBAR_H if self.show_frame.get() else 0) + self.wy

    WIN_GRAB = 6          # px around the window edge that grab for resizing
    WIN_MIN = 48

    def win_edge(self, x, y):
        """which resize edge of the preview window is at (x, y) (window coords), or None"""
        if self.sel is not self.proj.root:      # only resizable while the window is selected
            return None
        w, h = int(self.proj.root.p["width"]), int(self.proj.root.p["height"])
        g = self.WIN_GRAB
        top = -WM_TITLEBAR_H if self.show_frame.get() else 0
        if not (-g <= x <= w + g and top - g <= y <= h + g):
            return None
        r = abs(x - w) <= g and top <= y <= h + g
        b = abs(y - h) <= g and -g <= x <= w + g
        if r and b:
            return "se"
        if r:
            return "e"
        if b:
            return "s"
        return None

    def widget_handle_hit(self, x, y):
        s = self.sel
        if s and s.kind != "window" and s.parent and s.parent.p["layout"] == "NONE":
            sx, sy, sw, sh = s.rect
            return abs(x - (sx + sw)) <= 6 and abs(y - (sy + sh)) <= 6
        return False

    def on_down(self, e):
        self.cv.focus_set()
        x, y = self.cv.canvasx(e.x) - self.wx, self.cv.canvasy(e.y) - self.frame_oy()
        edge = None if self.widget_handle_hit(x, y) else self.win_edge(x, y)
        if edge:                        # resize the window itself from its edge / corner
            self.drag = dict(mode="wres", edge=edge, x=x, y=y,
                             ow=int(self.proj.root.p["width"]), oh=int(self.proj.root.p["height"]))
            return
        if y < 0:                       # title bar: select the window and drag it
            if self.show_frame.get() and 0 <= x < int(self.proj.root.p["width"]) and y >= -WM_TITLEBAR_H:
                if self.sel is not self.proj.root:
                    self.select(self.proj.root)
                self.drag = dict(mode="win", x=e.x, y=e.y, ox=self.wx, oy=self.wy)
                self.cv.configure(cursor="fleur")
            return
        s = self.sel
        mode = None
        if s and s.kind != "window" and s.parent and s.parent.p["layout"] == "NONE":
            sx, sy, sw, sh = s.rect
            if abs(x - (sx + sw)) <= 6 and abs(y - (sy + sh)) <= 6:
                mode = "resize"
        if mode is None:
            hit = widget_at(self.proj.root, x, y)
            if hit and hit is not self.sel:
                self.select(hit)
            s = self.sel
            if s and s.kind != "window" and s.parent and s.parent.p["layout"] == "NONE":
                mode = "move"
        if mode:
            s = self.sel
            self.drag = dict(mode=mode, x=x, y=y, ox=s.p["x"], oy=s.p["y"],
                             ow=s.rect[2], oh=s.rect[3])

    def on_move(self, e):
        d = self.drag
        if not d:
            return
        if d["mode"] == "wres":
            x = self.cv.canvasx(e.x) - self.wx
            y = self.cv.canvasy(e.y) - self.frame_oy()
            q = 1 if (e.state & 1) else 4            # hold Shift for 1px steps
            snap = lambda v: max(self.WIN_MIN, int(round(v / float(q))) * q)
            if "e" in d["edge"]:
                self.proj.root.p["width"] = snap(d["ow"] + x - d["x"])
            if "s" in d["edge"]:
                self.proj.root.p["height"] = snap(d["oh"] + y - d["y"])
            self.refresh_preview()
            self.status.set("Window size: %d x %d   (hold Shift for 1px steps)" % (
                self.proj.root.p["width"], self.proj.root.p["height"]))
            return
        if d["mode"] == "win":
            self.wx = max(0, d["ox"] + e.x - d["x"])
            self.wy = max(0, d["oy"] + e.y - d["y"])
            self.refresh_preview()
            return
        x, y = self.cv.canvasx(e.x) - self.wx, self.cv.canvasy(e.y) - self.frame_oy()
        s = self.sel
        snap = lambda v: int(round(v / 4.0)) * 4
        if d["mode"] == "move":
            s.p["x"] = max(0, snap(d["ox"] + x - d["x"]))
            s.p["y"] = max(0, snap(d["oy"] + y - d["y"]))
        else:
            s.p["w"] = max(8, snap(d["ow"] + x - d["x"]))
            s.p["h"] = max(8, snap(d["oh"] + y - d["y"]))
        self.refresh_preview()

    def on_up(self, e):
        if self.drag:
            was_win = self.drag["mode"] == "win"
            self.drag = None
            self.cv.configure(cursor="")
            if not was_win:
                self.build_props()
                self.schedule_code()

    # ---- file commands ----
    def set_project(self, pr, path=None):
        self.proj, self.path, self.sel = pr, path, pr.root
        set_preview_base(path)
        self.refresh_all()

    def cmd_new(self):
        self.set_project(Project())

    def cmd_open(self):
        p = filedialog.askopenfilename(filetypes=[("guitk project", "*.json"), ("all", "*")])
        if not p:
            return
        try:
            with open(p) as f:
                self.set_project(Project.from_json(f.read()), p)
            self.status.set("Opened " + p)
        except Exception as ex:
            messagebox.showerror("Open failed", str(ex))

    def cmd_save(self, ask=False):
        p = self.path
        if ask or not p:
            p = filedialog.asksaveasfilename(defaultextension=".guitk.json",
                                             filetypes=[("guitk project", "*.json")])
        if not p:
            return
        with open(p, "w") as f:
            f.write(self.proj.to_json())
        self.path = p
        set_preview_base(p)
        self.refresh_preview()
        self.status.set("Saved " + p)

    def cmd_export(self, ask=False):
        p = self.proj.export_path
        if ask or not p:
            init = os.path.splitext(os.path.basename(self.path))[0].replace(".guitk", "") + ".c" if self.path else "app.c"
            p = filedialog.asksaveasfilename(defaultextension=".c", initialfile=init,
                                             filetypes=[("C source", "*.c")])
        if not p:
            return
        self.proj.export_path = p
        txt = generate(self.proj.root, self.read_existing())
        with open(p, "w", encoding="latin-1", errors="replace") as f:
            f.write(txt)
        self.status.set("Exported %s (your USER CODE blocks were kept)" % p)
        self.schedule_code()

    def cmd_copy(self):
        self.tkroot.clipboard_clear()
        self.tkroot.clipboard_append(self.code.get("1.0", "end-1c"))
        self.status.set("C code copied to clipboard")

    def run(self):
        self.tkroot.mainloop()


# --------------------------------------------------------------------------

def main():
    ap = argparse.ArgumentParser(description="guitk designer for ModuOS")
    ap.add_argument("project", nargs="?", help="project file (.guitk.json)")
    ap.add_argument("-o", "--output", help="headless: export C to this file and exit")
    ap.add_argument("--demo", metavar="FILE", help="write a demo project and exit")
    a = ap.parse_args()

    if a.demo:
        with open(a.demo, "w") as f:
            f.write(demo_project().to_json())
        print("wrote", a.demo)
        return 0

    pr = None
    if a.project:
        with open(a.project) as f:
            pr = Project.from_json(f.read())
        set_preview_base(a.project)

    if a.output:
        if pr is None:
            ap.error("-o needs a project file")
        existing = ""
        if os.path.exists(a.output):
            with open(a.output, encoding="latin-1") as f:
                existing = f.read()
        with open(a.output, "w", encoding="latin-1", errors="replace") as f:
            f.write(generate(pr.root, existing))
        print("wrote", a.output)
        return 0

    if tk is None:
        print("tkinter is not available - install python3-tk to use the designer", file=sys.stderr)
        return 1
    App(pr, a.project).run()
    return 0


if __name__ == "__main__":
    sys.exit(main())