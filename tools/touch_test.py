#!/usr/bin/env python3
import math
import os

os.environ.setdefault("GSK_RENDERER", "cairo")

import gi
gi.require_version("Gtk", "4.0")
gi.require_version("Gdk", "4.0")
from gi.repository import Gtk, Gdk, GLib

GRID_COLS = 12   # 480 / 12 = 40 px
GRID_ROWS = 20   # 800 / 20 = 40 px

COLORS = [
    (0.15, 0.90, 1.00),  # cyan
    (1.00, 0.85, 0.15),  # yellow
    (1.00, 0.30, 0.85),  # magenta
    (1.00, 0.50, 0.15),  # orange
    (0.40, 1.00, 0.35),  # lime
]


class TouchTestWindow(Gtk.ApplicationWindow):
    def __init__(self, app):
        super().__init__(application=app, title="Touch Test")
        self.set_decorated(False)
        self.set_default_size(480, 800)

        self.cells = [[False] * GRID_COLS for _ in range(GRID_ROWS)]
        self.active = {}      # key -> (x, y, color_idx)
        self.trails = []      # list of (color_idx, [(x, y), ...])
        self.cur_trail = None
        self.drag_start = (0.0, 0.0)
        self.next_color = 0
        self.cur_color = 0

        self.min_x = None
        self.max_x = None
        self.min_y = None
        self.max_y = None
        self.last_xy = None
        self.event_count = 0

        self.area = Gtk.DrawingArea()
        self.area.set_hexpand(True)
        self.area.set_vexpand(True)
        self.area.set_draw_func(self.on_draw)

        drag = Gtk.GestureDrag()
        drag.set_button(0)  # accept touch + any mouse button
        drag.connect("drag-begin", self.on_drag_begin)
        drag.connect("drag-update", self.on_drag_update)
        drag.connect("drag-end", self.on_drag_end)
        self.area.add_controller(drag)

        key_ctrl = Gtk.EventControllerKey()
        key_ctrl.connect("key-pressed", self.on_key_pressed)
        self.add_controller(key_ctrl)

        self.set_child(self.area)

        # Clear / Exit button rectangles (placed away from screen edges/corners)
        self.btn_clear = (120, 96, 110, 42)  # x, y, w, h
        self.btn_exit = (250, 96, 110, 42)

    def _in_rect(self, x, y, r):
        rx, ry, rw, rh = r
        return rx <= x <= rx + rw and ry <= y <= ry + rh

    def _clear(self):
        self.cells = [[False] * GRID_COLS for _ in range(GRID_ROWS)]
        self.trails.clear()
        self.cur_trail = None
        self.active.clear()
        self.min_x = self.max_x = self.min_y = self.max_y = None
        self.last_xy = None
        self.event_count = 0
        self.area.queue_draw()

    def _record_point(self, x, y, is_begin):
        w = max(self.area.get_width(), 1)
        h = max(self.area.get_height(), 1)
        ix, iy = int(round(x)), int(round(y))
        self.last_xy = (ix, iy)
        self.event_count += 1

        self.min_x = ix if self.min_x is None else min(self.min_x, ix)
        self.max_x = ix if self.max_x is None else max(self.max_x, ix)
        self.min_y = iy if self.min_y is None else min(self.min_y, iy)
        self.max_y = iy if self.max_y is None else max(self.max_y, iy)

        col = min(max(int(x * GRID_COLS / w), 0), GRID_COLS - 1)
        row = min(max(int(y * GRID_ROWS / h), 0), GRID_ROWS - 1)
        self.cells[row][col] = True

        if is_begin or self.cur_trail is None:
            self.cur_color = self.next_color % len(COLORS)
            self.next_color += 1
            self.cur_trail = [(x, y)]
            self.trails.append((self.cur_color, self.cur_trail))
            if len(self.trails) > 300:
                self.trails.pop(0)
        else:
            if not self.cur_trail or math.hypot(x - self.cur_trail[-1][0], y - self.cur_trail[-1][1]) >= 1.5:
                self.cur_trail.append((x, y))

        self.active[0] = (x, y, self.cur_color)
        self.area.queue_draw()

    def on_drag_begin(self, gesture, x, y):
        self.drag_start = (x, y)
        if self._in_rect(x, y, self.btn_clear):
            self._clear()
            return
        if self._in_rect(x, y, self.btn_exit):
            self.close()
            return
        self._record_point(x, y, True)

    def on_drag_update(self, gesture, dx, dy):
        x = self.drag_start[0] + dx
        y = self.drag_start[1] + dy
        self._record_point(x, y, False)

    def on_drag_end(self, gesture, dx, dy):
        self.active.clear()
        self.cur_trail = None
        self.area.queue_draw()

    def on_key_pressed(self, ctrl, keyval, keycode, state):
        if keyval in (Gdk.KEY_Escape, Gdk.KEY_q, Gdk.KEY_Q):
            self.close()
            return True
        if keyval in (Gdk.KEY_c, Gdk.KEY_C, Gdk.KEY_space):
            self._clear()
            return True
        return False

    def on_draw(self, area, cr, w, h):
        # Background
        cr.set_source_rgb(0.08, 0.09, 0.11)
        cr.rectangle(0, 0, w, h)
        cr.fill()

        cw = w / GRID_COLS
        ch = h / GRID_ROWS

        # Covered cells
        covered = 0
        for r in range(GRID_ROWS):
            for c in range(GRID_COLS):
                if self.cells[r][c]:
                    covered += 1
                    cr.set_source_rgba(0.18, 0.78, 0.38, 0.38)
                    cr.rectangle(c * cw + 1, r * ch + 1, cw - 2, ch - 2)
                    cr.fill()

        # Grid lines
        cr.set_source_rgba(1, 1, 1, 0.14)
        cr.set_line_width(1.0)
        for c in range(GRID_COLS + 1):
            x = c * cw
            cr.move_to(x, 0)
            cr.line_to(x, h)
        for r in range(GRID_ROWS + 1):
            y = r * ch
            cr.move_to(0, y)
            cr.line_to(w, y)
        cr.stroke()

        # Edge highlight frame
        cr.set_source_rgba(0.4, 0.7, 1.0, 0.5)
        cr.set_line_width(2.0)
        cr.rectangle(1, 1, w - 2, h - 2)
        cr.stroke()

        # Trails
        cr.set_line_width(3.0)
        cr.set_line_cap(1)
        cr.set_line_join(1)
        for cidx, pts in self.trails:
            if len(pts) < 2:
                continue
            r, g, b = COLORS[cidx]
            cr.set_source_rgba(r, g, b, 0.9)
            cr.move_to(pts[0][0], pts[0][1])
            for px, py in pts[1:]:
                cr.line_to(px, py)
            cr.stroke()

        # Active finger crosshair & circle
        for x, y, cidx in self.active.values():
            r, g, b = COLORS[cidx]
            cr.set_source_rgba(r, g, b, 0.55)
            cr.set_line_width(1.0)
            cr.move_to(0, y); cr.line_to(w, y)
            cr.move_to(x, 0); cr.line_to(x, h)
            cr.stroke()

            cr.set_source_rgba(r, g, b, 1.0)
            cr.set_line_width(2.5)
            cr.arc(x, y, 22, 0, 2 * math.pi)
            cr.stroke()

        # HUD panel
        cr.set_source_rgba(0.0, 0.0, 0.0, 0.65)
        cr.rectangle(40, 28, w - 80, 60)
        cr.fill()

        cr.set_source_rgb(1, 1, 1)
        cr.select_font_face("Sans", 0, 1)
        cr.set_font_size(14)
        total = GRID_COLS * GRID_ROWS
        pct = int(round(covered * 100 / total))
        xy_str = f"({self.last_xy[0]}, {self.last_xy[1]})" if self.last_xy else "(-, -)"
        cr.move_to(52, 50)
        cr.show_text(f"Touch: {xy_str}  Grid: {covered}/{total} ({pct}%)")

        rng_x = f"{self.min_x}..{self.max_x}" if self.min_x is not None else "-"
        rng_y = f"{self.min_y}..{self.max_y}" if self.min_y is not None else "-"
        cr.set_font_size(13)
        cr.move_to(52, 74)
        cr.show_text(f"Size: {w}x{h}   X:[{rng_x}]   Y:[{rng_y}]   Ev:{self.event_count}")

        # Buttons: CLEAR / EXIT
        for rect, label, col in (
            (self.btn_clear, "CLEAR", (0.20, 0.45, 0.75)),
            (self.btn_exit, "EXIT", (0.75, 0.25, 0.25)),
        ):
            rx, ry, rw, rh = rect
            cr.set_source_rgba(col[0], col[1], col[2], 0.85)
            cr.rectangle(rx, ry, rw, rh)
            cr.fill()
            cr.set_source_rgb(1, 1, 1)
            cr.set_font_size(15)
            ext = cr.text_extents(label)
            cr.move_to(rx + (rw - ext.width) / 2, ry + (rh + ext.height) / 2)
            cr.show_text(label)


class TouchTestApp(Gtk.Application):
    def __init__(self):
        super().__init__(application_id="org.axs15260.TouchTest")

    def do_activate(self):
        win = TouchTestWindow(self)
        win.present()
        win.fullscreen()
        GLib.timeout_add(300, lambda: (win.fullscreen(), False)[1])


if __name__ == "__main__":
    app = TouchTestApp()
    app.run(None)
