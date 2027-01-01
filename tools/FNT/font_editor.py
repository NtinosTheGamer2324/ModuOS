#!/usr/bin/env python3
"""
FNT Font Editor  (FNT1 v1 = bitmap only, v2 adds FONTTYPE: BITMAP / VECTOR)
"""

import tkinter as tk
from tkinter import ttk, messagebox, filedialog, colorchooser, font as tkfont
import json
import struct
from PIL import Image, ImageDraw, ImageFont, ImageTk
import io


# ---------------------------------------------------------------------------
# Vector helpers
# ---------------------------------------------------------------------------

def flatten_contour(pts, closed, steps=10):
    """Flatten a TrueType-style quadratic contour into a polyline.
    pts: list of (x, y, on_curve). Returns list of (x, y) floats."""
    n = len(pts)
    if n == 0:
        return []
    if n == 1:
        return [(pts[0][0], pts[0][1])]

    expanded = []
    for i in range(n):
        cur = pts[i]
        nxt = pts[(i + 1) % n]
        expanded.append((cur[0], cur[1], 1 if cur[2] else 0))
        if (not cur[2]) and (not nxt[2]) and (closed or i < n - 1):
            expanded.append(((cur[0] + nxt[0]) / 2.0, (cur[1] + nxt[1]) / 2.0, 1))

    if closed:
        start = next((i for i, p in enumerate(expanded) if p[2]), None)
        if start is None:
            return [(p[0], p[1]) for p in expanded]
        seq = expanded[start:] + expanded[:start]
        seq.append(seq[0])
    else:
        seq = list(expanded)
        if not seq[0][2]:
            seq.insert(0, (seq[0][0], seq[0][1], 1))
        if not seq[-1][2]:
            seq.append((seq[-1][0], seq[-1][1], 1))

    out = [(seq[0][0], seq[0][1])]
    i = 1
    while i < len(seq):
        p = seq[i]
        if p[2]:
            out.append((p[0], p[1]))
            i += 1
        else:
            if i + 1 >= len(seq):
                break
            p0 = out[-1]
            p1 = (p[0], p[1])
            p2 = (seq[i + 1][0], seq[i + 1][1])
            for s in range(1, steps + 1):
                t = s / steps
                u = 1 - t
                out.append((u * u * p0[0] + 2 * u * t * p1[0] + t * t * p2[0],
                            u * u * p0[1] + 2 * u * t * p1[1] + t * t * p2[1]))
            i += 2
    return out


def glyph_polylines(glyph):
    """Return [(flat_points, closed), ...] for a vector glyph dict."""
    result = []
    for c in glyph.get('contours', []):
        flat = flatten_contour(c['points'], c.get('closed', True))
        if len(flat) >= 2:
            result.append((flat, c.get('closed', True)))
    return result



# ---------------------------------------------------------------------------
# Freehand stroke -> vector contour
# ---------------------------------------------------------------------------

def _rdp(pts, eps):
    """Ramer-Douglas-Peucker polyline simplification."""
    if len(pts) < 3:
        return list(pts)
    (x1, y1), (x2, y2) = pts[0], pts[-1]
    dx, dy = x2 - x1, y2 - y1
    L = (dx * dx + dy * dy) ** 0.5
    best_i, best_d = 0, -1.0
    for i in range(1, len(pts) - 1):
        px, py = pts[i]
        if L == 0:
            d = ((px - x1) ** 2 + (py - y1) ** 2) ** 0.5
        else:
            d = abs(dy * px - dx * py + x2 * y1 - y2 * x1) / L
        if d > best_d:
            best_d, best_i = d, i
    if best_d <= eps:
        return [pts[0], pts[-1]]
    left = _rdp(pts[:best_i + 1], eps)
    right = _rdp(pts[best_i:], eps)
    return left[:-1] + right


def fit_stroke(pts, grid_w, grid_h, eps=0.7, corner_deg=55.0):
    """Turn a freehand path (grid-unit floats) into a contour dict, or None.

    Sharp turns become on-curve points; smooth stretches become off-curve
    (quadratic control) points. A path that ends near where it started is closed."""
    import math
    clean = [pts[0]]
    for p in pts[1:]:
        if math.hypot(p[0] - clean[-1][0], p[1] - clean[-1][1]) > 0.05:
            clean.append(p)
    if len(clean) < 2:
        return None

    sm = clean   # RDP tolerance already absorbs hand jitter

    length = sum(math.hypot(sm[i + 1][0] - sm[i][0], sm[i + 1][1] - sm[i][1])
                 for i in range(len(sm) - 1))
    gap = math.hypot(sm[0][0] - sm[-1][0], sm[0][1] - sm[-1][1])
    closed = len(sm) > 4 and length > 3 and gap <= max(2.0, 0.15 * length)

    if closed:
        far = max(range(len(sm)), key=lambda i: math.hypot(sm[i][0] - sm[0][0],
                                                            sm[i][1] - sm[0][1]))
        a = _rdp(sm[:far + 1], eps)
        b = _rdp(sm[far:] + [sm[0]], eps)
        verts = a[:-1] + b[:-1]
        if len(verts) < 3:
            return None
    else:
        verts = _rdp(sm, eps)
        if len(verts) < 2:
            return None

    # collapse clusters of near-duplicate vertices (they make fake tiny curves at corners)
    merged = []
    for i, v in enumerate(verts):
        is_end = (not closed) and i == len(verts) - 1
        if merged and math.hypot(v[0] - merged[-1][0], v[1] - merged[-1][1]) < 2 * eps:
            if is_end:
                merged[-1] = v
            continue
        merged.append(v)
    if closed and len(merged) > 2 and \
            math.hypot(merged[0][0] - merged[-1][0], merged[0][1] - merged[-1][1]) < 2 * eps:
        merged.pop()
    verts = merged
    if len(verts) < (3 if closed else 2):
        return None

    n = len(verts)
    corner = []
    for i in range(n):
        if not closed and (i == 0 or i == n - 1):
            corner.append(True)
            continue
        p, v, q = verts[i - 1], verts[i], verts[(i + 1) % n]
        a1 = math.atan2(v[1] - p[1], v[0] - p[0])
        a2 = math.atan2(q[1] - v[1], q[0] - v[0])
        turn = abs(math.degrees(math.atan2(math.sin(a2 - a1), math.cos(a2 - a1))))
        corner.append(turn > corner_deg)

    out = []
    for i in range(n):
        v = verts[i]
        if corner[i]:
            x, y, on = v[0], v[1], 1
        else:
            p, q = verts[i - 1], verts[(i + 1) % n]
            neighbours_on = corner[i - 1] + corner[(i + 1) % n]
            k = (0.33, 0.6, 1.0)[neighbours_on]
            ox = k * (v[0] - (p[0] + q[0]) / 2.0)
            oy = k * (v[1] - (p[1] + q[1]) / 2.0)
            cap = 0.5 * min(math.hypot(v[0] - p[0], v[1] - p[1]),
                            math.hypot(v[0] - q[0], v[1] - q[1]))
            mag = math.hypot(ox, oy)
            if mag > cap > 0:
                ox, oy = ox * cap / mag, oy * cap / mag
            x, y = v[0] + ox, v[1] + oy
            on = 0
        pt = [max(0, min(grid_w, int(round(x)))), max(0, min(grid_h, int(round(y)))), on]
        if out and out[-1] == pt:
            continue
        out.append(pt)
    if len(out) < 2:
        return None
    return {'closed': closed, 'points': out}


class FNTFormat:
    """FNT format handler. v1 = bitmap only, v2 adds FONTTYPE (BITMAP / VECTOR)."""

    MAGIC = b'FNT1'
    VERSION = 2
    TYPE_BITMAP = 0
    TYPE_VECTOR = 1
    TYPE_NAMES = {0: 'BITMAP', 1: 'VECTOR'}

    @staticmethod
    def save(font_data, filename):
        """Save font. Bitmap/vector glyph dicts:
           bitmap: {'width': w, 'bitmap': [[0/1,...],...]}
           vector: {'width': w, 'contours': [{'closed': bool, 'points': [(x, y, on_curve), ...]}]}"""
        font_type = font_data.get('font_type', FNTFormat.TYPE_BITMAP)
        with open(filename, 'wb') as f:
            f.write(FNTFormat.MAGIC)
            f.write(struct.pack('<H', FNTFormat.VERSION))
            f.write(struct.pack('<B', font_type))

            name_bytes = font_data['name'].encode('utf-8')
            f.write(struct.pack('<H', len(name_bytes)))
            f.write(name_bytes)

            f.write(struct.pack('<H', font_data['glyph_width']))
            f.write(struct.pack('<H', font_data['glyph_height']))
            f.write(struct.pack('<H', font_data['baseline']))

            glyphs = font_data['glyphs']
            f.write(struct.pack('<I', len(glyphs)))

            for codepoint, g in sorted(glyphs.items()):
                f.write(struct.pack('<I', codepoint))
                f.write(struct.pack('<H', g['width']))

                if font_type == FNTFormat.TYPE_VECTOR:
                    contours = g.get('contours', [])
                    f.write(struct.pack('<H', len(contours)))
                    for c in contours:
                        pts = c['points']
                        f.write(struct.pack('<H', len(pts)))
                        f.write(struct.pack('<B', 1 if c.get('closed', True) else 0))
                        for pt in pts:
                            x, y = int(pt[0]), int(pt[1])
                            on = pt[2] if len(pt) > 2 else 1
                            f.write(struct.pack('<hhB', x, y, 1 if on else 0))
                else:
                    bitmap = g['bitmap']
                    height = len(bitmap)
                    width = len(bitmap[0]) if height > 0 else 0
                    f.write(struct.pack('<H', width))
                    f.write(struct.pack('<H', height))

                    # Continuous bit stream (matches the C loader's (w*h+7)/8)
                    acc, nbits = 0, 0
                    out = bytearray()
                    for row in bitmap:
                        for pixel in row:
                            acc = (acc << 1) | (1 if pixel else 0)
                            nbits += 1
                            if nbits == 8:
                                out.append(acc)
                                acc, nbits = 0, 0
                    if nbits:
                        out.append(acc << (8 - nbits))
                    f.write(bytes(out))

    @staticmethod
    def load(filename):
        """Load FNT v1 (bitmap) or v2 (bitmap/vector)."""
        with open(filename, 'rb') as f:
            if f.read(4) != FNTFormat.MAGIC:
                raise ValueError("Invalid FNT file")

            version = struct.unpack('<H', f.read(2))[0]
            if version < 1 or version > FNTFormat.VERSION:
                raise ValueError(f"Unsupported FNT version: {version}")

            font_type = FNTFormat.TYPE_BITMAP
            if version >= 2:
                font_type = struct.unpack('<B', f.read(1))[0]
                if font_type not in FNTFormat.TYPE_NAMES:
                    raise ValueError(f"Unknown font type: {font_type}")

            name_len = struct.unpack('<H', f.read(2))[0]
            name = f.read(name_len).decode('utf-8')

            glyph_width = struct.unpack('<H', f.read(2))[0]
            glyph_height = struct.unpack('<H', f.read(2))[0]
            baseline = struct.unpack('<H', f.read(2))[0]

            glyph_count = struct.unpack('<I', f.read(4))[0]
            glyphs = {}

            for _ in range(glyph_count):
                codepoint = struct.unpack('<I', f.read(4))[0]
                adv = struct.unpack('<H', f.read(2))[0]

                if font_type == FNTFormat.TYPE_VECTOR:
                    n_contours = struct.unpack('<H', f.read(2))[0]
                    contours = []
                    for _c in range(n_contours):
                        n_pts = struct.unpack('<H', f.read(2))[0]
                        cflags = struct.unpack('<B', f.read(1))[0]
                        pts = []
                        for _p in range(n_pts):
                            x, y, pf = struct.unpack('<hhB', f.read(5))
                            pts.append((x, y, pf & 1))
                        contours.append({'closed': bool(cflags & 1), 'points': pts})
                    glyphs[codepoint] = {'width': adv, 'contours': contours}
                else:
                    width = struct.unpack('<H', f.read(2))[0]
                    height = struct.unpack('<H', f.read(2))[0]
                    nbytes = (width * height + 7) // 8
                    data = f.read(nbytes)
                    bitmap = []
                    for y in range(height):
                        row = []
                        for x in range(width):
                            bit = y * width + x
                            row.append((data[bit >> 3] >> (7 - (bit & 7))) & 1
                                       if (bit >> 3) < len(data) else 0)
                        bitmap.append(row)
                    glyphs[codepoint] = {'width': adv, 'bitmap': bitmap}

            return {
                'name': name,
                'font_type': font_type,
                'glyph_width': glyph_width,
                'glyph_height': glyph_height,
                'baseline': baseline,
                'glyphs': glyphs
            }


class GlyphEditor(tk.Canvas):
    """'Professional' bitmap glyph editor widget with reference character overlay (I tried)"""
    
    def __init__(self, parent, width, height, pixel_size=20):
        self.grid_width = width
        self.grid_height = height
        self.pixel_size = pixel_size
        
        canvas_width = width * pixel_size + 1
        canvas_height = height * pixel_size + 1
        
        super().__init__(parent, width=canvas_width, height=canvas_height, 
                        bg='white', highlightthickness=1, highlightbackground='#cccccc')
        
        self.pixels = [[0 for _ in range(width)] for _ in range(height)]
        self.drawing = False
        self.draw_value = 1
        self.baseline = height // 2
        self.current_char = 'A'
        self.show_reference = tk.BooleanVar(value=True)
        self.reference_opacity = 0.15  # How faded the reference is
        
        self.bind('<Button-1>', self.on_mouse_down)
        self.bind('<B1-Motion>', self.on_mouse_drag)
        self.bind('<ButtonRelease-1>', self.on_mouse_up)
        
        self.draw_grid()
        self.redraw()
    
    def set_current_char(self, char):
        """Set the current character for reference display"""
        self.current_char = char
        self.redraw()
    
    def set_show_reference(self, show):
        """Toggle reference character display"""
        self.show_reference.set(show)
        self.redraw()
    
    def set_baseline(self, baseline):
        """Set the baseline position"""
        self.baseline = baseline
        self.redraw()
    
    def draw_grid(self):
        """Draw the pixel grid"""
        for i in range(self.grid_width + 1):
            x = i * self.pixel_size
            color = '#cccccc' if i % 5 != 0 else '#999999'
            self.create_line(x, 0, x, self.grid_height * self.pixel_size, fill=color)
        
        for i in range(self.grid_height + 1):
            y = i * self.pixel_size
            color = '#cccccc' if i % 5 != 0 else '#999999'
            self.create_line(0, y, self.grid_width * self.pixel_size, y, fill=color)
    
    def draw_reference_character(self):
        """Draw a faded reference character in the background"""
        if not self.show_reference.get():
            return
        
        key = (self.current_char, self.grid_width, self.grid_height, self.pixel_size)
        if getattr(self, '_ref_key', None) == key and getattr(self, 'reference_image', None):
            self.create_image(0, 0, anchor=tk.NW, image=self.reference_image, tags='reference')
            self.tag_lower('reference')
            return
        self._ref_key = key
        
        try:
            # Create an image with the reference character
            img_width = self.grid_width * self.pixel_size
            img_height = self.grid_height * self.pixel_size
            
            # Create image
            img = Image.new('L', (img_width, img_height), 255)
            draw = ImageDraw.Draw(img)
            
            # Try to get a large font
            font_size = min(img_width, img_height) * 2 // 3
            try:
                font = ImageFont.truetype("DejaVuSans.ttf", font_size)
            except:
                try:
                    font = ImageFont.truetype("Arial.ttf", font_size)
                except:
                    try:
                        font = ImageFont.load_default()
                    except:
                        return
            
            # Get text size and center it
            bbox = draw.textbbox((0, 0), self.current_char, font=font)
            text_width = bbox[2] - bbox[0]
            text_height = bbox[3] - bbox[1]
            
            x = (img_width - text_width) // 2 - bbox[0]
            y = (img_height - text_height) // 2 - bbox[1]
            
            # Draw the character
            draw.text((x, y), self.current_char, fill=0, font=font)
            
            # Convert to PhotoImage with opacity
            # Invert colors (black text on white -> white text on black)
            img = Image.eval(img, lambda x: 255 - x)
            
            # Apply opacity
            opacity_value = int(255 * self.reference_opacity)
            img = Image.eval(img, lambda x: int(x * self.reference_opacity) if x > 0 else 0)
            
            # Convert back (now we have faded black on white)
            img = Image.eval(img, lambda x: 255 - x)
            
            # Convert to PhotoImage
            self.reference_image = ImageTk.PhotoImage(img)
            self.create_image(0, 0, anchor=tk.NW, image=self.reference_image, tags='reference')
            
            # Lower reference below grid and pixels
            self.tag_lower('reference')
            
        except Exception as e:
            # If anything fails, just skip the reference character
            pass
    
    def on_mouse_down(self, event):
        """Handle mouse down event"""
        x, y = event.x // self.pixel_size, event.y // self.pixel_size
        if 0 <= x < self.grid_width and 0 <= y < self.grid_height:
            self.drawing = True
            self.draw_value = 0 if self.pixels[y][x] else 1
            self.set_pixel(x, y, self.draw_value)
    
    def on_mouse_drag(self, event):
        """Handle mouse drag event"""
        if self.drawing:
            x, y = event.x // self.pixel_size, event.y // self.pixel_size
            if 0 <= x < self.grid_width and 0 <= y < self.grid_height:
                self.set_pixel(x, y, self.draw_value)
    
    def on_mouse_up(self, event):
        """Handle mouse up event"""
        self.drawing = False
    
    def set_pixel(self, x, y, value):
        """Set a pixel value and redraw"""
        if 0 <= x < self.grid_width and 0 <= y < self.grid_height:
            self.pixels[y][x] = value
            self.redraw_pixel(x, y)
    
    def redraw_pixel(self, x, y):
        """Redraw a single pixel"""
        x1 = x * self.pixel_size + 1
        y1 = y * self.pixel_size + 1
        x2 = x1 + self.pixel_size - 1
        y2 = y1 + self.pixel_size - 1
        
        color = 'black' if self.pixels[y][x] else 'white'
        self.create_rectangle(x1, y1, x2, y2, fill=color, outline='', tags='pixel')
    
    def redraw(self):
        """Redraw all pixels and baseline"""
        self.delete('pixel')
        self.delete('baseline')
        self.delete('reference')
        
        # Draw reference character first (in background)
        self.draw_reference_character()
        
        for y in range(self.grid_height):
            for x in range(self.grid_width):
                self.redraw_pixel(x, y)
        
        # Draw baseline
        baseline_y = self.baseline * self.pixel_size
        self.create_line(0, baseline_y, self.grid_width * self.pixel_size, 
                        baseline_y, fill='red', width=2, tags='baseline')
    
    def clear(self):
        """Clear all pixels"""
        self.pixels = [[0 for _ in range(self.grid_width)] for _ in range(self.grid_height)]
        self.redraw()
    
    def load_bitmap(self, bitmap):
        """Load bitmap data"""
        self.clear()
        for y, row in enumerate(bitmap):
            for x, pixel in enumerate(row):
                if y < self.grid_height and x < self.grid_width:
                    self.pixels[y][x] = pixel
        self.redraw()
    
    def get_bitmap(self):
        """Get current bitmap data"""
        return [row[:] for row in self.pixels]

    # Unified glyph interface (shared with VectorGlyphEditor)
    def load_glyph(self, glyph):
        self.load_bitmap(glyph['bitmap'])

    def get_glyph_data(self):
        return {'bitmap': self.get_bitmap()}


class VectorGlyphEditor(GlyphEditor):
    """Vector glyph editor: contours of on-curve / off-curve (quadratic) points.

    Drag on empty space      : FREEHAND - draw a shape, it becomes points automatically
    Click empty space        : add a single point
    Ctrl+click               : add the opposite kind of point (on <-> off-curve)
    Shift+click on a line    : insert a point into that segment
    Drag a point             : move it
    Double-click a point     : toggle on-curve / off-curve
    Right-click a point      : delete it
    Arrow keys / Delete      : nudge / delete the selected point
    Ctrl+Z / Ctrl+Y          : undo / redo
    """

    HIT_RADIUS = 9
    MAX_UNDO = 100

    def __init__(self, parent, width, height, pixel_size=20):
        self.contours = []          # [{'closed': bool, 'points': [[x, y, on], ...]}]
        self.active = 0
        self.selected = None        # (contour index, point index)
        self.hover = None
        self.offcurve_mode = False
        self.show_fill = True
        self.drag_target = None
        self.drag_moved = False
        self.draw_mode = True       # freehand: drag to draw, auto-converted to points
        self.stroke = None
        self.undo_stack = []
        self.redo_stack = []
        self.on_status = None       # optional callback(str)
        self.on_change = None       # optional callback()
        super().__init__(parent, width, height, pixel_size)
        self.configure(takefocus=True, cursor='crosshair')
        self.bind('<Button-3>', self.on_right_click)
        self.bind('<Motion>', self.on_motion)
        self.bind('<Leave>', self.on_leave)
        self.bind('<Double-Button-1>', self.on_double_click)
        self.bind('<Control-z>', lambda e: self.undo())
        self.bind('<Control-y>', lambda e: self.redo())
        self.bind('<Control-Shift-Z>', lambda e: self.redo())
        self.bind('<Delete>', lambda e: self.delete_selected())
        self.bind('<BackSpace>', lambda e: self.delete_selected())
        for key, (dx, dy) in {'Left': (-1, 0), 'Right': (1, 0),
                              'Up': (0, -1), 'Down': (0, 1)}.items():
            self.bind('<%s>' % key, lambda e, dx=dx, dy=dy: self.nudge(dx, dy))

    # ---- history ----
    def _snapshot(self):
        return ([{'closed': c['closed'], 'points': [p[:] for p in c['points']]}
                 for c in self.contours], self.active)

    def _restore(self, snap):
        contours, active = snap
        self.contours = [{'closed': c['closed'], 'points': [p[:] for p in c['points']]}
                         for c in contours]
        self.active = active
        self.selected = None
        self.redraw()
        self._changed()

    def push_undo(self):
        self.undo_stack.append(self._snapshot())
        if len(self.undo_stack) > self.MAX_UNDO:
            self.undo_stack.pop(0)
        self.redo_stack.clear()

    def undo(self):
        if not self.undo_stack:
            return 'break'
        self.redo_stack.append(self._snapshot())
        self._restore(self.undo_stack.pop())
        return 'break'

    def redo(self):
        if not self.redo_stack:
            return 'break'
        self.undo_stack.append(self._snapshot())
        self._restore(self.redo_stack.pop())
        return 'break'

    def _changed(self):
        if self.on_change:
            self.on_change()

    def _status(self, text):
        if self.on_status:
            self.on_status(text)

    # ---- helpers ----
    def _to_grid(self, event):
        gx = int(round(event.x / self.pixel_size))
        gy = int(round(event.y / self.pixel_size))
        return max(0, min(self.grid_width, gx)), max(0, min(self.grid_height, gy))

    def _find_point(self, event):
        best, best_d = None, self.HIT_RADIUS * self.HIT_RADIUS
        # iterate active contour last so it wins ties
        order = [i for i in range(len(self.contours)) if i != self.active]
        if self.contours:
            order.append(min(self.active, len(self.contours) - 1))
        for ci in order:
            for pi, pt in enumerate(self.contours[ci]['points']):
                dx = pt[0] * self.pixel_size - event.x
                dy = pt[1] * self.pixel_size - event.y
                d = dx * dx + dy * dy
                if d <= best_d:
                    best_d, best = d, (ci, pi)
        return best

    def _find_segment(self, event):
        """Nearest control-polygon segment of the active contour -> (index to insert at)."""
        if not self.contours:
            return None
        c = self.contours[self.active]
        pts, n = c['points'], len(c['points'])
        if n < 2:
            return None
        ps = self.pixel_size
        best, best_d = None, (self.HIT_RADIUS + 3) ** 2
        last = n if c['closed'] else n - 1
        for i in range(last):
            a, b = pts[i], pts[(i + 1) % n]
            ax, ay, bx, by = a[0] * ps, a[1] * ps, b[0] * ps, b[1] * ps
            vx, vy = bx - ax, by - ay
            L = vx * vx + vy * vy
            t = 0 if L == 0 else max(0, min(1, ((event.x - ax) * vx + (event.y - ay) * vy) / L))
            qx, qy = ax + t * vx, ay + t * vy
            d = (event.x - qx) ** 2 + (event.y - qy) ** 2
            if d <= best_d:
                best_d, best = d, i + 1
        return best

    def _ensure_contour(self):
        if not self.contours:
            self.contours.append({'closed': True, 'points': []})
            self.active = 0
        self.active = max(0, min(self.active, len(self.contours) - 1))

    # ---- mouse ----
    def on_mouse_down(self, event):
        self.focus_set()
        hit = self._find_point(event)
        if hit:
            self.push_undo()
            self.drag_target = hit
            self.drag_moved = False
            self.active = hit[0]
            self.selected = hit
        elif self.draw_mode and not (event.state & 0x5):
            self.stroke = [(event.x, event.y)]      # start a freehand stroke
            self.drag_target = None
            return
        else:
            self.push_undo()
            self._ensure_contour()
            gx, gy = self._to_grid(event)
            on = 0 if self.offcurve_mode else 1
            if event.state & 0x4:           # Ctrl: flip the current mode
                on = 1 - on
            c = self.contours[self.active]
            seg = self._find_segment(event) if (event.state & 0x1) else None  # Shift
            if seg is not None:
                c['points'].insert(seg, [gx, gy, on])
                self.selected = (self.active, seg)
            else:
                c['points'].append([gx, gy, on])
                self.selected = (self.active, len(c['points']) - 1)
            self.drag_target = self.selected   # let the new point be dragged immediately
            self.drag_moved = True
            self._changed()
        self.redraw()

    def on_mouse_drag(self, event):
        if self.stroke is not None:
            self.stroke.append((event.x, event.y))
            self.delete('stroke')
            if len(self.stroke) >= 2:
                coords = [c for p in self.stroke for c in p]
                self.create_line(*coords, fill='#cc3300', width=2, tags='stroke')
            return
        if self.drag_target:
            ci, pi = self.drag_target
            gx, gy = self._to_grid(event)
            pt = self.contours[ci]['points'][pi]
            if pt[0] != gx or pt[1] != gy:
                pt[0], pt[1] = gx, gy
                self.drag_moved = True
                self.redraw()
                self._status('Point (%d, %d)' % (gx, gy))

    def _finish_stroke(self, event):
        import math
        raw, self.stroke = self.stroke, None
        self.delete('stroke')
        ps = self.pixel_size
        travelled = sum(math.hypot(raw[i + 1][0] - raw[i][0], raw[i + 1][1] - raw[i][1])
                        for i in range(len(raw) - 1))
        if travelled < 6:
            # tiny movement = a plain click: add a single point
            self.push_undo()
            self._ensure_contour()
            gx, gy = self._to_grid(event)
            self.contours[self.active]['points'].append(
                [gx, gy, 0 if self.offcurve_mode else 1])
            self.selected = (self.active, len(self.contours[self.active]['points']) - 1)
            self.redraw()
            self._changed()
            return
        eps = max(0.5, 3.5 / ps)        # ~3.5 screen pixels of tolerance
        contour = fit_stroke([(x / ps, y / ps) for x, y in raw],
                             self.grid_width, self.grid_height, eps=eps)
        if contour is None:
            return
        self.push_undo()
        self.contours.append(contour)
        self.active = len(self.contours) - 1
        self.selected = None
        self.redraw()
        self._changed()
        self._status('Drew %d points%s' % (len(contour['points']),
                                           '' if contour['closed'] else ' (open stroke)'))

    def set_draw_mode(self, value):
        self.draw_mode = bool(value)

    def on_mouse_up(self, event):
        if self.stroke is not None:
            self._finish_stroke(event)
            return
        if self.drag_target and not self.drag_moved and self.undo_stack:
            self.undo_stack.pop()           # plain click on a point: nothing changed
        elif self.drag_target:
            self._changed()
        self.drag_target = None

    def on_double_click(self, event):
        hit = self._find_point(event)
        if hit:
            ci, pi = hit
            pt = self.contours[ci]['points'][pi]
            self.push_undo()
            pt[2] = 0 if pt[2] else 1
            self.redraw()
            self._changed()
        return 'break'

    def on_right_click(self, event):
        hit = self._find_point(event)
        if hit:
            self.push_undo()
            self._delete_point(*hit)

    def on_motion(self, event):
        hit = self._find_point(event)
        if hit != self.hover:
            self.hover = hit
            self.redraw()
        gx, gy = self._to_grid(event)
        self._status('Grid (%d, %d)' % (gx, gy))

    def on_leave(self, event):
        if self.hover is not None:
            self.hover = None
            self.redraw()

    def _delete_point(self, ci, pi):
        del self.contours[ci]['points'][pi]
        if not self.contours[ci]['points']:
            del self.contours[ci]
        self.active = max(0, min(self.active, len(self.contours) - 1))
        self.selected = None
        self.hover = None
        self.redraw()
        self._changed()

    def delete_selected(self):
        if self.selected:
            ci, pi = self.selected
            if ci < len(self.contours) and pi < len(self.contours[ci]['points']):
                self.push_undo()
                self._delete_point(ci, pi)
        return 'break'

    def nudge(self, dx, dy):
        if not self.selected:
            return 'break'
        ci, pi = self.selected
        pt = self.contours[ci]['points'][pi]
        self.push_undo()
        pt[0] = max(0, min(self.grid_width, pt[0] + dx))
        pt[1] = max(0, min(self.grid_height, pt[1] + dy))
        self.redraw()
        self._changed()
        return 'break'

    # ---- tools ----
    def set_offcurve_mode(self, value):
        self.offcurve_mode = bool(value)

    def set_show_fill(self, value):
        self.show_fill = bool(value)
        self.redraw()

    def new_contour(self):
        if self.contours and not self.contours[-1]['points']:
            return
        self.push_undo()
        self.contours.append({'closed': True, 'points': []})
        self.active = len(self.contours) - 1
        self.selected = None
        self.redraw()

    def delete_contour(self):
        if self.contours:
            self.push_undo()
            del self.contours[self.active]
            self.active = max(0, min(self.active, len(self.contours) - 1))
            self.selected = None
            self.redraw()
            self._changed()

    def next_contour(self):
        if self.contours:
            self.active = (self.active + 1) % len(self.contours)
            self.selected = None
            self.redraw()

    def toggle_closed(self):
        if self.contours:
            self.push_undo()
            c = self.contours[self.active]
            c['closed'] = not c['closed']
            self.redraw()
            self._changed()

    def undo_point(self):
        self.undo()

    # ---- drawing ----
    def _fill_image(self):
        """Even-odd filled preview of all closed contours (holes work)."""
        W, H = self.grid_width * self.pixel_size, self.grid_height * self.pixel_size
        ps = self.pixel_size
        mask = Image.new('1', (W, H), 0)
        any_poly = False
        for c in self.contours:
            if not c['closed'] or len(c['points']) < 3:
                continue
            flat = flatten_contour(c['points'], True)
            if len(flat) < 3:
                continue
            layer = Image.new('1', (W, H), 0)
            ImageDraw.Draw(layer).polygon([(x * ps, y * ps) for x, y in flat], fill=1)
            mask = _xor_masks(mask, layer)
            any_poly = True
        if not any_poly:
            return None
        rgba = Image.new('RGBA', (W, H), (40, 90, 200, 0))
        alpha = mask.convert('L').point(lambda v: 70 if v else 0)
        rgba.putalpha(alpha)
        return ImageTk.PhotoImage(rgba)

    def redraw(self):
        self.delete('pixel')
        self.delete('baseline')
        self.delete('reference')
        self.delete('vec')
        self.delete('fill')

        self.draw_reference_character()

        ps = self.pixel_size
        if self.show_fill:
            try:
                self.fill_image = self._fill_image()
                if self.fill_image is not None:
                    self.create_image(0, 0, anchor=tk.NW, image=self.fill_image, tags='fill')
            except Exception:
                self.fill_image = None

        for ci, c in enumerate(self.contours):
            pts = c['points']
            is_active = (ci == self.active)
            color = 'black' if is_active else '#666666'

            # control handles (dashed) from off-curve points to their neighbours
            n = len(pts)
            for i, pt in enumerate(pts):
                if pt[2]:
                    continue
                for j in (i - 1, i + 1):
                    if 0 <= j < n or c['closed']:
                        q = pts[j % n]
                        self.create_line(pt[0] * ps, pt[1] * ps, q[0] * ps, q[1] * ps,
                                         fill='#9bbbe8', dash=(3, 3), tags='vec')

            if n >= 2:
                flat = flatten_contour(pts, c['closed'])
                if c['closed'] and len(flat) >= 3:
                    flat = flat + [flat[0]]
                coords = []
                for (x, y) in flat:
                    coords.extend([x * ps, y * ps])
                if len(coords) >= 4:
                    self.create_line(*coords, fill=color, width=2 if is_active else 1,
                                     tags='vec')

            for pi, pt in enumerate(pts):
                x, y = pt[0] * ps, pt[1] * ps
                sel = (self.selected == (ci, pi))
                hov = (self.hover == (ci, pi))
                if pt[2]:
                    fill = '#e08a00' if sel else ('#cc0000' if hov else
                                                  ('#1a9a3a' if pi == 0 else color))
                    r = 4 if (sel or hov) else 3
                    self.create_rectangle(x - r, y - r, x + r, y + r,
                                          fill=fill, outline='white', tags='vec')
                else:
                    outline = '#e08a00' if sel else ('#cc0000' if hov else '#0066cc')
                    r = 5 if (sel or hov) else 4
                    self.create_oval(x - r, y - r, x + r, y + r, fill='white',
                                     outline=outline, width=2, tags='vec')

        baseline_y = self.baseline * ps
        self.create_line(0, baseline_y, self.grid_width * ps,
                         baseline_y, fill='red', width=2, tags='baseline')

    def clear(self):
        self.contours = []
        self.active = 0
        self.selected = None
        self.hover = None
        self.undo_stack.clear()
        self.redo_stack.clear()
        self.redraw()

    # ---- unified glyph interface ----
    def load_glyph(self, glyph):
        self.contours = [
            {'closed': bool(c.get('closed', True)),
             'points': [[p[0], p[1], 1 if (len(p) < 3 or p[2]) else 0] for p in c['points']]}
            for c in glyph.get('contours', [])
        ]
        self.active = max(0, len(self.contours) - 1)
        self.selected = None
        self.hover = None
        self.undo_stack.clear()
        self.redo_stack.clear()
        self.redraw()

    def get_glyph_data(self):
        return {'contours': [
            {'closed': c['closed'], 'points': [(p[0], p[1], p[2]) for p in c['points']]}
            for c in self.contours if c['points']
        ]}


def _xor_masks(a, b):
    from PIL import ImageChops
    return ImageChops.logical_xor(a, b)


class FontEditorApp:
    """Main font editor application"""
    
    def __init__(self, root):
        self.root = root
        self.root.title("FNT Font Editor")
        self.root.geometry("1400x800")
        
        # Font data
        self.font_name = "New Font"
        self.font_type = FNTFormat.TYPE_BITMAP
        self.glyph_width = 16
        self.glyph_height = 24
        self.baseline = 18
        self.glyphs = {}
        self.current_codepoint = ord('A')
        self.current_file = None
        self.glyph_editor = None
        
        self.setup_ui()
        self.update_glyph_editor()
        
    def setup_ui(self):
        """Setup the user interface"""
        # Menu bar
        menubar = tk.Menu(self.root)
        self.root.config(menu=menubar)
        
        file_menu = tk.Menu(menubar, tearoff=0)
        menubar.add_cascade(label="File", menu=file_menu)
        file_menu.add_command(label="New Font", command=self.new_font, accelerator="Ctrl+N")
        file_menu.add_command(label="Open FNT...", command=self.open_font, accelerator="Ctrl+O")
        file_menu.add_command(label="Save FNT", command=self.save_font, accelerator="Ctrl+S")
        file_menu.add_command(label="Save FNT As...", command=self.save_font_as, accelerator="Ctrl+Shift+S")
        file_menu.add_separator()
        file_menu.add_command(label="Export Preview Image...", command=self.export_preview)
        file_menu.add_separator()
        file_menu.add_command(label="Exit", command=self.root.quit)
        
        edit_menu = tk.Menu(menubar, tearoff=0)
        menubar.add_cascade(label="Edit", menu=edit_menu)
        edit_menu.add_command(label="Clear Glyph", command=self.clear_glyph, accelerator="Ctrl+D")
        edit_menu.add_command(label="Copy Glyph", command=self.copy_glyph, accelerator="Ctrl+C")
        edit_menu.add_command(label="Paste Glyph", command=self.paste_glyph, accelerator="Ctrl+V")
        
        view_menu = tk.Menu(menubar, tearoff=0)
        menubar.add_cascade(label="View", menu=view_menu)
        
        # Keyboard shortcuts
        self.root.bind('<Control-n>', lambda e: self.new_font())
        self.root.bind('<Control-o>', lambda e: self.open_font())
        self.root.bind('<Control-s>', lambda e: self.save_font())
        self.root.bind('<Control-Shift-S>', lambda e: self.save_font_as())
        self.root.bind('<Control-d>', lambda e: self.clear_glyph())
        self.root.bind('<Control-c>', lambda e: self.copy_glyph())
        self.root.bind('<Control-v>', lambda e: self.paste_glyph())
        
        # Main container
        main_frame = ttk.Frame(self.root, padding=10)
        main_frame.pack(fill=tk.BOTH, expand=True)
        
        # Left panel - Font properties
        left_panel = ttk.LabelFrame(main_frame, text="Font Properties", padding=10)
        left_panel.pack(side=tk.LEFT, fill=tk.Y, padx=(0, 10))
        
        ttk.Label(left_panel, text="Font Name:").pack(anchor=tk.W)
        self.font_name_entry = ttk.Entry(left_panel, width=25)
        self.font_name_entry.insert(0, self.font_name)
        self.font_name_entry.pack(fill=tk.X, pady=(0, 10))
        self.font_name_entry.bind('<KeyRelease>', lambda e: self.update_font_name())
        
        ttk.Label(left_panel, text="Font Type:").pack(anchor=tk.W)
        self.font_type_combo = ttk.Combobox(left_panel, values=['BITMAP', 'VECTOR'],
                                            state='readonly', width=22)
        self.font_type_combo.set(FNTFormat.TYPE_NAMES[self.font_type])
        self.font_type_combo.pack(fill=tk.X, pady=(0, 10))
        self.font_type_combo.bind('<<ComboboxSelected>>', lambda e: self.on_font_type_changed())
        
        ttk.Label(left_panel, text="Glyph Dimensions:").pack(anchor=tk.W, pady=(10, 0))
        
        dim_frame = ttk.Frame(left_panel)
        dim_frame.pack(fill=tk.X, pady=5)
        
        ttk.Label(dim_frame, text="W:").pack(side=tk.LEFT)
        self.width_spinbox = ttk.Spinbox(dim_frame, from_=4, to=128, width=6)
        self.width_spinbox.set(self.glyph_width)
        self.width_spinbox.pack(side=tk.LEFT, padx=5)
        
        ttk.Label(dim_frame, text="H:").pack(side=tk.LEFT, padx=(10, 0))
        self.height_spinbox = ttk.Spinbox(dim_frame, from_=4, to=128, width=6)
        self.height_spinbox.set(self.glyph_height)
        self.height_spinbox.pack(side=tk.LEFT, padx=5)
        
        ttk.Button(left_panel, text="Apply Dimensions", 
                  command=self.apply_dimensions).pack(fill=tk.X, pady=5)
        
        ttk.Separator(left_panel, orient=tk.HORIZONTAL).pack(fill=tk.X, pady=10)
        
        ttk.Label(left_panel, text="Baseline:").pack(anchor=tk.W)
        self.baseline_scale = ttk.Scale(left_panel, from_=0, to=self.glyph_height-1,
                                       orient=tk.HORIZONTAL, command=self.update_baseline)
        self.baseline_scale.set(self.baseline)
        self.baseline_scale.pack(fill=tk.X, pady=5)
        
        self.baseline_label = ttk.Label(left_panel, text=f"Position: {self.baseline}")
        self.baseline_label.pack(anchor=tk.W)
        
        ttk.Separator(left_panel, orient=tk.HORIZONTAL).pack(fill=tk.X, pady=10)
        
        # Reference character toggle
        ttk.Label(left_panel, text="Reference Guide:").pack(anchor=tk.W, pady=(10, 5))
        self.show_reference_var = tk.BooleanVar(value=True)
        self.show_reference_check = ttk.Checkbutton(left_panel, text="Show reference character",
                                                    variable=self.show_reference_var,
                                                    command=self.toggle_reference)
        self.show_reference_check.pack(anchor=tk.W)
        
        ttk.Separator(left_panel, orient=tk.HORIZONTAL).pack(fill=tk.X, pady=10)
        
        ttk.Label(left_panel, text="Font Statistics:").pack(anchor=tk.W, pady=(10, 5))
        self.stats_label = ttk.Label(left_panel, text="Glyphs: 0", font=('', 9))
        self.stats_label.pack(anchor=tk.W)
        
        # Center panel - Glyph editor
        center_panel = ttk.LabelFrame(main_frame, text="Glyph Editor", padding=10)
        center_panel.pack(side=tk.LEFT, fill=tk.BOTH, expand=True, padx=(0, 10))
        
        # Character selector
        char_frame = ttk.Frame(center_panel)
        char_frame.pack(fill=tk.X, pady=(0, 10))
        
        ttk.Label(char_frame, text="Character:").pack(side=tk.LEFT)
        
        self.char_entry = ttk.Entry(char_frame, width=5)
        self.char_entry.insert(0, chr(self.current_codepoint))
        self.char_entry.pack(side=tk.LEFT, padx=5)
        self.char_entry.bind('<Return>', lambda e: self.change_character())
        
        ttk.Button(char_frame, text="Go", command=self.change_character).pack(side=tk.LEFT)
        
        ttk.Label(char_frame, text="Unicode:").pack(side=tk.LEFT, padx=(20, 5))
        self.unicode_entry = ttk.Entry(char_frame, width=8)
        self.unicode_entry.insert(0, f"U+{self.current_codepoint:04X}")
        self.unicode_entry.pack(side=tk.LEFT, padx=5)
        self.unicode_entry.bind('<Return>', lambda e: self.change_unicode())
        
        ttk.Button(char_frame, text="Go", command=self.change_unicode).pack(side=tk.LEFT)
        
        # Navigation buttons
        nav_frame = ttk.Frame(center_panel)
        nav_frame.pack(fill=tk.X, pady=(0, 10))
        
        ttk.Button(nav_frame, text="◄◄ Prev", command=self.prev_char).pack(side=tk.LEFT, padx=2)
        ttk.Button(nav_frame, text="Next ►►", command=self.next_char).pack(side=tk.LEFT, padx=2)
        
        ttk.Separator(nav_frame, orient=tk.VERTICAL).pack(side=tk.LEFT, fill=tk.Y, padx=10)
        
        ttk.Button(nav_frame, text="Clear", command=self.clear_glyph).pack(side=tk.LEFT, padx=2)
        ttk.Button(nav_frame, text="Copy", command=self.copy_glyph).pack(side=tk.LEFT, padx=2)
        ttk.Button(nav_frame, text="Paste", command=self.paste_glyph).pack(side=tk.LEFT, padx=2)
        
        # Glyph editor canvas
        self.editor_container = ttk.Frame(center_panel)
        self.editor_container.pack(fill=tk.BOTH, expand=True)
        
        # Vector tools (only shown for VECTOR fonts)
        self.vector_frame = ttk.Frame(center_panel)
        row1 = ttk.Frame(self.vector_frame)
        row1.pack(fill=tk.X)
        row2 = ttk.Frame(self.vector_frame)
        row2.pack(fill=tk.X, pady=(4, 0))
        ttk.Button(row1, text="New Contour",
                   command=lambda: self.glyph_editor.new_contour()).pack(side=tk.LEFT, padx=2)
        ttk.Button(row1, text="Next Contour",
                   command=lambda: self.glyph_editor.next_contour()).pack(side=tk.LEFT, padx=2)
        ttk.Button(row1, text="Delete Contour",
                   command=lambda: self.glyph_editor.delete_contour()).pack(side=tk.LEFT, padx=2)
        ttk.Button(row1, text="Open/Close",
                   command=lambda: self.glyph_editor.toggle_closed()).pack(side=tk.LEFT, padx=2)
        ttk.Button(row1, text="Undo",
                   command=lambda: self.glyph_editor.undo()).pack(side=tk.LEFT, padx=(10, 2))
        ttk.Button(row1, text="Redo",
                   command=lambda: self.glyph_editor.redo()).pack(side=tk.LEFT, padx=2)
        self.offcurve_var = tk.BooleanVar(value=False)
        ttk.Checkbutton(row2, text="Off-curve points",
                        variable=self.offcurve_var,
                        command=self.toggle_offcurve).pack(side=tk.LEFT, padx=4)
        self.draw_var = tk.BooleanVar(value=True)
        ttk.Checkbutton(row2, text="Freehand draw", variable=self.draw_var,
                        command=self.toggle_draw).pack(side=tk.LEFT, padx=4)
        self.fill_var = tk.BooleanVar(value=True)
        ttk.Checkbutton(row2, text="Fill preview", variable=self.fill_var,
                        command=self.toggle_fill).pack(side=tk.LEFT, padx=4)
        ttk.Label(row2, foreground='#555555',
                  text="Drag to draw (auto points) | Click add | Shift+click on line insert | Ctrl+click opposite type | "
                       "Drag move | Dbl-click toggle on/off | Right-click/Del delete | "
                       "Arrows nudge | Ctrl+Z/Y").pack(side=tk.LEFT, padx=8)
        
        self.create_glyph_editor()
        
        # Right panel - Character sets and preview
        right_panel = ttk.Frame(main_frame)
        right_panel.pack(side=tk.LEFT, fill=tk.BOTH)
        
        # Quick character sets with scrolling
        sets_frame = ttk.LabelFrame(right_panel, text="Quick Sets", padding=10)
        sets_frame.pack(fill=tk.BOTH, expand=True, pady=(0, 10))
        
        # Create scrollable frame for character sets
        sets_canvas = tk.Canvas(sets_frame, height=400, width=180)
        sets_scrollbar = ttk.Scrollbar(sets_frame, orient="vertical", command=sets_canvas.yview)
        sets_scrollable = ttk.Frame(sets_canvas)
        
        sets_scrollable.bind(
            "<Configure>",
            lambda e: sets_canvas.configure(scrollregion=sets_canvas.bbox("all"))
        )
        
        sets_canvas.create_window((0, 0), window=sets_scrollable, anchor="nw")
        sets_canvas.configure(yscrollcommand=sets_scrollbar.set)
        
        sets_canvas.pack(side="left", fill="both", expand=True)
        sets_scrollbar.pack(side="right", fill="y")
        
        # Basic Latin
        ttk.Label(sets_scrollable, text="Basic Latin:", font=('', 9, 'bold')).pack(anchor=tk.W, pady=(5, 2))
        ttk.Button(sets_scrollable, text="A-Z", width=15,
                  command=lambda: self.load_character_set(range(ord('A'), ord('Z')+1))).pack(pady=1)
        ttk.Button(sets_scrollable, text="a-z", width=15,
                  command=lambda: self.load_character_set(range(ord('a'), ord('z')+1))).pack(pady=1)
        ttk.Button(sets_scrollable, text="0-9", width=15,
                  command=lambda: self.load_character_set(range(ord('0'), ord('9')+1))).pack(pady=1)
        ttk.Button(sets_scrollable, text="Punctuation", width=15,
                  command=lambda: self.load_character_set(list(range(33, 48)) + list(range(58, 65)) + 
                                                         list(range(91, 97)) + list(range(123, 127)))).pack(pady=1)
        ttk.Button(sets_scrollable, text="ASCII (32-126)", width=15,
                  command=lambda: self.load_character_set(range(32, 127))).pack(pady=1)
        ttk.Button(sets_scrollable, text="Extended ASCII", width=15,
                  command=lambda: self.load_character_set(range(128, 256))).pack(pady=1)
        
        # Greek
        ttk.Label(sets_scrollable, text="Greek:", font=('', 9, 'bold')).pack(anchor=tk.W, pady=(10, 2))
        ttk.Button(sets_scrollable, text="Greek Uppercase", width=15,
                  command=lambda: self.load_character_set(range(0x0391, 0x03A9+1))).pack(pady=1)
        ttk.Button(sets_scrollable, text="Greek Lowercase", width=15,
                  command=lambda: self.load_character_set(range(0x03B1, 0x03C9+1))).pack(pady=1)
        ttk.Button(sets_scrollable, text="Greek Full", width=15,
                  command=lambda: self.load_character_set(range(0x0370, 0x03FF+1))).pack(pady=1)
        
        # Cyrillic
        ttk.Label(sets_scrollable, text="Cyrillic:", font=('', 9, 'bold')).pack(anchor=tk.W, pady=(10, 2))
        ttk.Button(sets_scrollable, text="Cyrillic Uppercase", width=15,
                  command=lambda: self.load_character_set(range(0x0410, 0x042F+1))).pack(pady=1)
        ttk.Button(sets_scrollable, text="Cyrillic Lowercase", width=15,
                  command=lambda: self.load_character_set(range(0x0430, 0x044F+1))).pack(pady=1)
        ttk.Button(sets_scrollable, text="Cyrillic Full", width=15,
                  command=lambda: self.load_character_set(range(0x0400, 0x04FF+1))).pack(pady=1)
        
        # Extended Latin
        ttk.Label(sets_scrollable, text="Extended Latin:", font=('', 9, 'bold')).pack(anchor=tk.W, pady=(10, 2))
        ttk.Button(sets_scrollable, text="Latin-1 Suppl.", width=15,
                  command=lambda: self.load_character_set(range(0x00A0, 0x00FF+1))).pack(pady=1)
        ttk.Button(sets_scrollable, text="Latin Extended-A", width=15,
                  command=lambda: self.load_character_set(range(0x0100, 0x017F+1))).pack(pady=1)
        ttk.Button(sets_scrollable, text="Latin Extended-B", width=15,
                  command=lambda: self.load_character_set(range(0x0180, 0x024F+1))).pack(pady=1)
        
        # Symbols and Special
        ttk.Label(sets_scrollable, text="Symbols:", font=('', 9, 'bold')).pack(anchor=tk.W, pady=(10, 2))
        ttk.Button(sets_scrollable, text="Math Operators", width=15,
                  command=lambda: self.load_character_set(range(0x2200, 0x22FF+1))).pack(pady=1)
        ttk.Button(sets_scrollable, text="Arrows", width=15,
                  command=lambda: self.load_character_set(range(0x2190, 0x21FF+1))).pack(pady=1)
        ttk.Button(sets_scrollable, text="Box Drawing", width=15,
                  command=lambda: self.load_character_set(range(0x2500, 0x257F+1))).pack(pady=1)
        ttk.Button(sets_scrollable, text="Block Elements", width=15,
                  command=lambda: self.load_character_set(range(0x2580, 0x259F+1))).pack(pady=1)
        ttk.Button(sets_scrollable, text="Geometric Shapes", width=15,
                  command=lambda: self.load_character_set(range(0x25A0, 0x25FF+1))).pack(pady=1)
        ttk.Button(sets_scrollable, text="Misc Symbols", width=15,
                  command=lambda: self.load_character_set(range(0x2600, 0x26FF+1))).pack(pady=1)
        ttk.Button(sets_scrollable, text="Dingbats", width=15,
                  command=lambda: self.load_character_set(range(0x2700, 0x27BF+1))).pack(pady=1)
        
        # Currency
        ttk.Label(sets_scrollable, text="Currency:", font=('', 9, 'bold')).pack(anchor=tk.W, pady=(10, 2))
        ttk.Button(sets_scrollable, text="Currency Symbols", width=15,
                  command=lambda: self.load_character_set(range(0x20A0, 0x20CF+1))).pack(pady=1)
        
        # Asian Scripts
        ttk.Label(sets_scrollable, text="Asian:", font=('', 9, 'bold')).pack(anchor=tk.W, pady=(10, 2))
        ttk.Button(sets_scrollable, text="Hiragana", width=15,
                  command=lambda: self.load_character_set(range(0x3040, 0x309F+1))).pack(pady=1)
        ttk.Button(sets_scrollable, text="Katakana", width=15,
                  command=lambda: self.load_character_set(range(0x30A0, 0x30FF+1))).pack(pady=1)
        ttk.Button(sets_scrollable, text="Hangul Jamo", width=15,
                  command=lambda: self.load_character_set(range(0x1100, 0x11FF+1))).pack(pady=1)
        ttk.Button(sets_scrollable, text="CJK Unified", width=15,
                  command=lambda: self.load_character_set(range(0x4E00, 0x4F00))).pack(pady=1)
        
        # Other Scripts
        ttk.Label(sets_scrollable, text="Other Scripts:", font=('', 9, 'bold')).pack(anchor=tk.W, pady=(10, 2))
        ttk.Button(sets_scrollable, text="Hebrew", width=15,
                  command=lambda: self.load_character_set(range(0x0590, 0x05FF+1))).pack(pady=1)
        ttk.Button(sets_scrollable, text="Arabic", width=15,
                  command=lambda: self.load_character_set(range(0x0600, 0x06FF+1))).pack(pady=1)
        ttk.Button(sets_scrollable, text="Devanagari", width=15,
                  command=lambda: self.load_character_set(range(0x0900, 0x097F+1))).pack(pady=1)
        ttk.Button(sets_scrollable, text="Thai", width=15,
                  command=lambda: self.load_character_set(range(0x0E00, 0x0E7F+1))).pack(pady=1)
        ttk.Button(sets_scrollable, text="Tibetan", width=15,
                  command=lambda: self.load_character_set(range(0x0F00, 0x0FFF+1))).pack(pady=1)
        ttk.Button(sets_scrollable, text="Armenian", width=15,
                  command=lambda: self.load_character_set(range(0x0530, 0x058F+1))).pack(pady=1)
        ttk.Button(sets_scrollable, text="Georgian", width=15,
                  command=lambda: self.load_character_set(range(0x10A0, 0x10FF+1))).pack(pady=1)
        
        # Emojis (Basic)
        ttk.Label(sets_scrollable, text="Emojis:", font=('', 9, 'bold')).pack(anchor=tk.W, pady=(10, 2))
        ttk.Button(sets_scrollable, text="Emoticons", width=15,
                  command=lambda: self.load_character_set(range(0x1F600, 0x1F64F+1))).pack(pady=1)
        ttk.Button(sets_scrollable, text="Misc Symbols", width=15,
                  command=lambda: self.load_character_set(range(0x1F300, 0x1F5FF+1))).pack(pady=1)
        ttk.Button(sets_scrollable, text="Transport", width=15,
                  command=lambda: self.load_character_set(range(0x1F680, 0x1F6FF+1))).pack(pady=1)
        
        # Preview
        preview_frame = ttk.LabelFrame(right_panel, text="Preview", padding=10)
        preview_frame.pack(fill=tk.BOTH, expand=True)
        
        ttk.Label(preview_frame, text="Sample Text:").pack(anchor=tk.W)
        self.preview_text = ttk.Entry(preview_frame)
        self.preview_text.insert(0, "The quick brown fox")
        self.preview_text.pack(fill=tk.X, pady=(0, 10))
        self.preview_text.bind('<KeyRelease>', lambda e: self.update_preview())
        
        preview_canvas_frame = ttk.Frame(preview_frame, relief=tk.SUNKEN, borderwidth=1)
        preview_canvas_frame.pack(fill=tk.BOTH, expand=True)
        
        self.preview_canvas = tk.Canvas(preview_canvas_frame, bg='white', height=100)
        self.preview_canvas.pack(fill=tk.BOTH, expand=True)
        
        ttk.Button(preview_frame, text="Update Preview", 
                  command=self.update_preview).pack(fill=tk.X, pady=(10, 0))
        
        # Status bar
        self.status_var = tk.StringVar(value="Ready")
        status_bar = ttk.Label(self.root, textvariable=self.status_var, 
                              relief=tk.SUNKEN, anchor=tk.W)
        status_bar.pack(side=tk.BOTTOM, fill=tk.X)
        
        self.clipboard_glyph = None
    
    # ------------------------------------------------------------------
    # Editor widget management
    # ------------------------------------------------------------------
    def is_vector(self):
        return self.font_type == FNTFormat.TYPE_VECTOR
    
    def create_glyph_editor(self):
        """(Re)create the glyph editor widget for the current font type/dimensions"""
        if self.glyph_editor is not None:
            self.glyph_editor.destroy()
        
        cls = VectorGlyphEditor if self.is_vector() else GlyphEditor
        ps = max(6, min(20, 560 // max(1, self.glyph_height)))
        self.glyph_editor = cls(self.editor_container, self.glyph_width,
                                self.glyph_height, pixel_size=ps)
        self.glyph_editor.pack()
        self.glyph_editor.baseline = self.baseline
        self.glyph_editor.show_reference.set(self.show_reference_var.get())
        
        if self.is_vector():
            self.glyph_editor.set_offcurve_mode(self.offcurve_var.get())
            self.glyph_editor.set_show_fill(self.fill_var.get())
            self.glyph_editor.set_draw_mode(self.draw_var.get())
            self.glyph_editor.on_status = self.status_var.set
            self.vector_frame.pack(fill=tk.X, pady=(10, 0))
        else:
            self.vector_frame.pack_forget()
        
        self.glyph_editor.redraw()
    
    def toggle_offcurve(self):
        if self.is_vector():
            self.glyph_editor.set_offcurve_mode(self.offcurve_var.get())
    
    def toggle_draw(self):
        if self.is_vector():
            self.glyph_editor.set_draw_mode(self.draw_var.get())
    
    def toggle_fill(self):
        if self.is_vector():
            self.glyph_editor.set_show_fill(self.fill_var.get())
    
    def on_font_type_changed(self):
        """User picked a different font type in the combobox"""
        new_type = FNTFormat.TYPE_VECTOR if self.font_type_combo.get() == 'VECTOR' \
                   else FNTFormat.TYPE_BITMAP
        if new_type == self.font_type:
            return
        
        if self.glyphs and not messagebox.askyesno(
                "Change Font Type",
                "Changing the font type will clear all glyphs. Continue?"):
            self.font_type_combo.set(FNTFormat.TYPE_NAMES[self.font_type])
            return
        
        self.font_type = new_type
        self.glyphs = {}
        if new_type == FNTFormat.TYPE_VECTOR and (self.glyph_width, self.glyph_height) == (16, 24):
            self.glyph_width, self.glyph_height = 64, 96
            self.baseline = 72
            for sb, val in ((self.width_spinbox, self.glyph_width),
                            (self.height_spinbox, self.glyph_height)):
                sb.delete(0, tk.END)
                sb.insert(0, str(val))
            self.baseline_scale.config(to=self.glyph_height - 1)
            self.baseline_scale.set(self.baseline)
        self.create_glyph_editor()
        self.update_glyph_editor()
        self.update_stats()
        self.status_var.set(f"Font type: {FNTFormat.TYPE_NAMES[self.font_type]}")
    
    def toggle_reference(self):
        """Toggle reference character display"""
        self.glyph_editor.set_show_reference(self.show_reference_var.get())
        self.glyph_editor.redraw()
    
    def update_font_name(self):
        """Update font name from entry"""
        self.font_name = self.font_name_entry.get()
    
    def apply_dimensions(self):
        """Apply new glyph dimensions"""
        try:
            new_width = int(self.width_spinbox.get())
            new_height = int(self.height_spinbox.get())
            
            if new_width < 4 or new_height < 4:
                messagebox.showerror("Error", "Dimensions must be at least 4x4")
                return
            
            if messagebox.askyesno("Confirm", 
                                  "Changing dimensions will clear all glyphs. Continue?"):
                self.glyph_width = new_width
                self.glyph_height = new_height
                self.baseline = new_height // 2
                self.glyphs = {}
                
                # Recreate editor
                self.create_glyph_editor()
                
                self.baseline_scale.config(to=self.glyph_height-1)
                self.baseline_scale.set(self.baseline)
                self.update_baseline(self.baseline)
                self.update_stats()
                self.status_var.set("Dimensions updated")
        except ValueError:
            messagebox.showerror("Error", "Invalid dimensions")
    
    def update_baseline(self, value):
        """Update baseline position"""
        self.baseline = int(float(value))
        self.baseline_label.config(text=f"Position: {self.baseline}")
        if self.glyph_editor is not None:
            self.glyph_editor.set_baseline(self.baseline)
    
    def save_current_glyph(self):
        """Save current glyph to font data"""
        data = self.glyph_editor.get_glyph_data()
        
        if self.is_vector():
            xs = [p[0] for c in data['contours'] for p in c['points']]
            actual_width = (max(xs) + 1) if xs else 0
        else:
            # Calculate actual width (trim right whitespace)
            actual_width = 0
            for row in data['bitmap']:
                for x in range(len(row)-1, -1, -1):
                    if row[x]:
                        actual_width = max(actual_width, x + 1)
                        break
        
        if actual_width == 0:
            actual_width = self.glyph_width // 4  # Minimum width for empty glyphs
        
        data['width'] = actual_width
        self.glyphs[self.current_codepoint] = data
        self.update_stats()
    
    def update_glyph_editor(self):
        """Update glyph editor with current character"""
        if self.current_codepoint in self.glyphs:
            self.glyph_editor.load_glyph(self.glyphs[self.current_codepoint])
        else:
            self.glyph_editor.clear()
        
        # Update reference character - handle special cases
        try:
            char = chr(self.current_codepoint)
            # For control characters and other non-printable, don't show reference
            if self.current_codepoint < 32 or self.current_codepoint == 127:
                self.glyph_editor.set_current_char('□')
            elif 128 <= self.current_codepoint <= 159:
                # C1 control characters (extended ASCII control range)
                self.glyph_editor.set_current_char('□')
            else:
                self.glyph_editor.set_current_char(char)
        except:
            self.glyph_editor.set_current_char('?')
        
        self.char_entry.delete(0, tk.END)
        try:
            char = chr(self.current_codepoint)
            # Show printable characters in the entry
            if self.current_codepoint >= 32 and self.current_codepoint != 127:
                if not (128 <= self.current_codepoint <= 159):  # Skip C1 controls
                    self.char_entry.insert(0, char)
                else:
                    self.char_entry.insert(0, f"[{self.current_codepoint}]")
            else:
                self.char_entry.insert(0, f"[{self.current_codepoint}]")
        except:
            self.char_entry.insert(0, "?")
        
        self.unicode_entry.delete(0, tk.END)
        self.unicode_entry.insert(0, f"U+{self.current_codepoint:04X}")
        
        # Get character description
        char_desc = self.get_char_description(self.current_codepoint)
        glyph_exists = "Exists" if self.current_codepoint in self.glyphs else "New"
        self.status_var.set(f"Editing U+{self.current_codepoint:04X} ({char_desc}) - {glyph_exists}")
    
    def get_char_description(self, codepoint):
        """Get a description for a character codepoint"""
        if codepoint < 32:
            control_names = {
                0: "NULL", 9: "TAB", 10: "LF", 13: "CR", 27: "ESC"
            }
            return control_names.get(codepoint, f"Control-{codepoint}")
        elif codepoint == 127:
            return "DEL"
        elif 128 <= codepoint <= 159:
            return f"C1-Control-{codepoint}"
        else:
            try:
                return chr(codepoint)
            except:
                return "?"
    
    def change_character(self):
        """Change current character from char entry"""
        self.save_current_glyph()
        char = self.char_entry.get()
        if char:
            self.current_codepoint = ord(char[0])
            self.update_glyph_editor()
    
    def change_unicode(self):
        """Change current character from unicode entry"""
        self.save_current_glyph()
        unicode_str = self.unicode_entry.get().strip()
        try:
            if unicode_str.startswith('U+') or unicode_str.startswith('u+'):
                unicode_str = unicode_str[2:]
            self.current_codepoint = int(unicode_str, 16)
            self.update_glyph_editor()
        except ValueError:
            messagebox.showerror("Error", "Invalid Unicode value")
    
    def prev_char(self):
        """Go to previous character"""
        self.save_current_glyph()
        self.current_codepoint = max(0, self.current_codepoint - 1)
        self.update_glyph_editor()
    
    def next_char(self):
        """Go to next character"""
        self.save_current_glyph()
        self.current_codepoint = min(0x10FFFF, self.current_codepoint + 1)
        self.update_glyph_editor()
    
    def clear_glyph(self):
        """Clear current glyph"""
        self.glyph_editor.clear()
        if self.current_codepoint in self.glyphs:
            del self.glyphs[self.current_codepoint]
            self.update_stats()
        self.status_var.set("Glyph cleared")
    
    def copy_glyph(self):
        """Copy current glyph to clipboard"""
        self.clipboard_glyph = self.glyph_editor.get_glyph_data()
        self.status_var.set("Glyph copied")
    
    def paste_glyph(self):
        """Paste glyph from clipboard"""
        if self.clipboard_glyph:
            try:
                self.glyph_editor.load_glyph(self.clipboard_glyph)
                self.status_var.set("Glyph pasted")
            except KeyError:
                messagebox.showinfo("Info", "Clipboard glyph is from a different font type")
        else:
            messagebox.showinfo("Info", "No glyph in clipboard")
    
    def load_character_set(self, char_range):
        """Start editing a character set"""
        self.save_current_glyph()
        char_list = list(char_range)
        self.current_codepoint = char_list[0]
        self.update_glyph_editor()
        messagebox.showinfo("Character Set", 
                          f"Loaded character set. Use Next/Prev to navigate.\n"
                          f"Range: U+{min(char_list):04X} to U+{max(char_list):04X}\n"
                          f"Total characters: {len(char_list)}")
    
    def update_preview(self):
        """Update font preview"""
        self.save_current_glyph()
        
        text = self.preview_text.get()
        if not text or not self.glyphs:
            self.preview_canvas.delete('all')
            return
        
        # Create preview image
        margin = 5
        x = margin
        y = margin
        
        self.preview_canvas.delete('all')
        
        for char in text:
            codepoint = ord(char)
            if codepoint in self.glyphs:
                glyph = self.glyphs[codepoint]
                
                if self.is_vector():
                    for flat, closed in glyph_polylines(glyph):
                        pts = list(flat)
                        if closed and len(pts) >= 3:
                            pts.append(pts[0])
                        coords = []
                        for (px, py) in pts:
                            coords.extend([x + px * 2, y + py * 2])
                        if len(coords) >= 4:
                            self.preview_canvas.create_line(*coords, fill='black', width=2)
                else:
                    bitmap = glyph['bitmap']
                    # Draw glyph
                    for gy, row in enumerate(bitmap):
                        for gx, pixel in enumerate(row):
                            if pixel:
                                self.preview_canvas.create_rectangle(
                                    x + gx * 2, y + gy * 2,
                                    x + gx * 2 + 2, y + gy * 2 + 2,
                                    fill='black', outline=''
                                )
                
                x += glyph['width'] * 2 + 2
            else:
                # Unknown character - draw box
                self.preview_canvas.create_rectangle(
                    x, y, x + self.glyph_width * 2, y + self.glyph_height * 2,
                    outline='red'
                )
                x += self.glyph_width * 2 + 2
    
    def update_stats(self):
        """Update font statistics display"""
        self.stats_label.config(text=f"Glyphs: {len(self.glyphs)}")
    
    def new_font(self):
        """Create a new font"""
        if messagebox.askyesno("New Font", "Create new font? Unsaved changes will be lost."):
            self.font_name = "New Font"
            self.glyphs = {}
            self.current_file = None
            self.font_name_entry.delete(0, tk.END)
            self.font_name_entry.insert(0, self.font_name)
            self.update_glyph_editor()
            self.update_stats()
            self.status_var.set("New font created")
    
    def open_font(self):
        """Open an existing FNT file (v1 or v2)"""
        filename = filedialog.askopenfilename(
            title="Open Font",
            filetypes=[("FNT Files", "*.fnt"), ("All Files", "*.*")]
        )
        
        if filename:
            try:
                font_data = FNTFormat.load(filename)
                
                self.font_name = font_data['name']
                self.font_type = font_data['font_type']
                self.glyph_width = font_data['glyph_width']
                self.glyph_height = font_data['glyph_height']
                self.baseline = font_data['baseline']
                self.glyphs = font_data['glyphs']
                self.current_file = filename
                
                # Update UI
                self.font_name_entry.delete(0, tk.END)
                self.font_name_entry.insert(0, self.font_name)
                self.font_type_combo.set(FNTFormat.TYPE_NAMES[self.font_type])
                
                self.width_spinbox.set(self.glyph_width)
                self.height_spinbox.set(self.glyph_height)
                self.baseline_scale.config(to=self.glyph_height-1)
                self.baseline_scale.set(self.baseline)
                
                # Recreate editor
                self.create_glyph_editor()
                
                self.update_glyph_editor()
                self.update_stats()
                self.status_var.set(f"Loaded: {filename}")
                
            except Exception as e:
                messagebox.showerror("Error", f"Failed to load font:\n{str(e)}")
    
    def save_font(self):
        """Save font to current file"""
        if self.current_file:
            self.save_font_to(self.current_file)
        else:
            self.save_font_as()
    
    def save_font_as(self):
        """Save font to new file"""
        filename = filedialog.asksaveasfilename(
            title="Save Font As",
            defaultextension=".fnt",
            filetypes=[("FNT Files", "*.fnt"), ("All Files", "*.*")]
        )
        
        if filename:
            self.current_file = filename
            self.save_font_to(filename)
    
    def save_font_to(self, filename):
        """Save font to specified file"""
        self.save_current_glyph()
        self.update_font_name()
        
        try:
            font_data = {
                'name': self.font_name,
                'font_type': self.font_type,
                'glyph_width': self.glyph_width,
                'glyph_height': self.glyph_height,
                'baseline': self.baseline,
                'glyphs': self.glyphs
            }
            
            FNTFormat.save(font_data, filename)
            self.status_var.set(f"Saved: {filename}")
            messagebox.showinfo("Success", f"Font saved successfully!\n{len(self.glyphs)} glyphs "
                                           f"({FNTFormat.TYPE_NAMES[self.font_type]})")
            
        except Exception as e:
            messagebox.showerror("Error", f"Failed to save font:\n{str(e)}")
    
    def export_preview(self):
        """Export preview image of the font"""
        filename = filedialog.asksaveasfilename(
            title="Export Preview",
            defaultextension=".png",
            filetypes=[("PNG Image", "*.png"), ("All Files", "*.*")]
        )
        
        if filename:
            self.save_current_glyph()
            
            try:
                # Create preview of all glyphs
                chars_per_row = 16
                rows = (len(self.glyphs) + chars_per_row - 1) // chars_per_row
                
                img_width = chars_per_row * (self.glyph_width + 4)
                img_height = max(1, rows) * (self.glyph_height + 4)
                
                img = Image.new('RGB', (img_width, img_height), 'white')
                draw = ImageDraw.Draw(img)
                
                sorted_glyphs = sorted(self.glyphs.items())
                
                for idx, (codepoint, glyph) in enumerate(sorted_glyphs):
                    row = idx // chars_per_row
                    col = idx % chars_per_row
                    
                    x_offset = col * (self.glyph_width + 4) + 2
                    y_offset = row * (self.glyph_height + 4) + 2
                    
                    if self.is_vector():
                        for flat, closed in glyph_polylines(glyph):
                            pts = [(x_offset + px, y_offset + py) for (px, py) in flat]
                            if closed and len(pts) >= 3:
                                pts.append(pts[0])
                            draw.line(pts, fill='black', width=1)
                    else:
                        bitmap = glyph['bitmap']
                        for y, brow in enumerate(bitmap):
                            for x, pixel in enumerate(brow):
                                if pixel:
                                    draw.point((x_offset + x, y_offset + y), fill='black')
                
                img.save(filename)
                self.status_var.set(f"Preview exported: {filename}")
                messagebox.showinfo("Success", "Preview image exported successfully!")
                
            except Exception as e:
                messagebox.showerror("Error", f"Failed to export preview:\n{str(e)}")


def main():
    """Main application entry point"""
    root = tk.Tk()
    app = FontEditorApp(root)
    root.mainloop()


if __name__ == '__main__':
    main()