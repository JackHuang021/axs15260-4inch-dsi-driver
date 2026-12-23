#!/usr/bin/env python3
"""
Fullscreen 5-point multi-touch visual tester for AXS15260 / Linux evdev MT-B.

Reads raw Multi-Touch Protocol B events directly from /dev/input/event*
(auto-detecting 'axs15260-touch' by default) and renders live per-slot
circles, crosshairs, trails, coordinates, report rate, and active/max touch
counters in a fullscreen SDL2/pygame Wayland window.

Controls:
  - Tap [CLEAR] button (top-right) to clear trails and reset max count
  - Tap [EXIT]  button (top-left)  or press Esc / q to quit
"""

import argparse
import collections
import fcntl
import glob
import os
import signal
import struct
import sys
import threading
import time

os.environ.setdefault("PYGAME_HIDE_SUPPORT_PROMPT", "1")
import pygame

# Linux input_event constants
EV_SYN = 0x00
EV_KEY = 0x01
EV_ABS = 0x03

SYN_REPORT = 0x00

ABS_MT_SLOT = 0x2F
ABS_MT_TOUCH_MAJOR = 0x30
ABS_MT_POSITION_X = 0x35
ABS_MT_POSITION_Y = 0x36
ABS_MT_TRACKING_ID = 0x39
ABS_MT_PRESSURE = 0x3A

# _IOW('E', 0x90, int)
EVIOCGRAB = 0x40044590


# _IOR('E', 0x40 + abs_code, struct input_absinfo) -> 6 x int32 = 24 bytes
def EVIOCGABS(code):
    return 0x80184540 + code


EVENT_STRUCT = struct.Struct("llHHi")

SLOT_COLORS = [
    (46, 184, 255),   # Slot 0: Sky Blue
    (255, 86, 86),    # Slot 1: Coral Red
    (62, 224, 122),   # Slot 2: Emerald Green
    (255, 198, 42),   # Slot 3: Amber Yellow
    (204, 108, 255),  # Slot 4: Violet
    (255, 128, 204),  # Slot 5+: Pink
    (52, 230, 230),   # Cyan
    (255, 140, 52),   # Orange
]


def find_touch_device(preferred_name="axs15260"):
    candidates = []
    for ev_path in sorted(glob.glob("/dev/input/event*")):
        ev_name = os.path.basename(ev_path)
        name_file = f"/sys/class/input/{ev_name}/device/name"
        try:
            dev_name = open(name_file, "r", encoding="utf-8").read().strip()
        except OSError:
            continue
        if preferred_name.lower() in dev_name.lower():
            return ev_path, dev_name
        if "touch" in dev_name.lower():
            candidates.append((ev_path, dev_name))
    if candidates:
        return candidates[0]
    raise RuntimeError(
        f"No touchscreen input device matching '{preferred_name}' found in /dev/input/event*"
    )


def get_abs_range(fd, code, default_min=0, default_max=479):
    buf = bytearray(24)
    try:
        fcntl.ioctl(fd, EVIOCGABS(code), buf)
        _val, minimum, maximum, _fuzz, _flat, _res = struct.unpack("iiiiii", buf)
        if maximum > minimum:
            return minimum, maximum
    except OSError:
        pass
    return default_min, default_max


class SlotState:
    __slots__ = ("slot", "tracking_id", "x", "y", "pressure", "major", "active", "trail")

    def __init__(self, slot):
        self.slot = slot
        self.tracking_id = -1
        self.x = 0
        self.y = 0
        self.pressure = 0
        self.major = 0
        self.active = False
        self.trail = collections.deque(maxlen=250)


class MultiTouchApp:
    def __init__(self, dev_path, dev_name, grab=True):
        self.dev_path = dev_path
        self.dev_name = dev_name
        self.grab = grab

        self.fd = os.open(dev_path, os.O_RDONLY)
        self.min_x, self.max_x = get_abs_range(self.fd, ABS_MT_POSITION_X, 0, 479)
        self.min_y, self.max_y = get_abs_range(self.fd, ABS_MT_POSITION_Y, 0, 799)

        if self.grab:
            try:
                fcntl.ioctl(self.fd, EVIOCGRAB, 1)
            except OSError as e:
                print(f"Warning: EVIOCGRAB failed: {e}", file=sys.stderr)
                self.grab = False

        self.lock = threading.Lock()
        self.slots = {i: SlotState(i) for i in range(10)}
        self.current_slot = 0
        self.max_simultaneous = 0
        self.frame_times = collections.deque(maxlen=80)
        self.completed_trails = collections.deque(maxlen=30)
        self.running = True
        self.width = 480
        self.height = 800
        self.btn_exit = pygame.Rect(12, 10, 96, 42)
        self.btn_clear = pygame.Rect(self.width - 108, 10, 96, 42)

        self.reader_thread = threading.Thread(target=self._read_loop, daemon=True)

    def _map_to_screen(self, raw_x, raw_y):
        sx = int(round((raw_x - self.min_x) * (self.width - 1) / max(1, self.max_x - self.min_x)))
        sy = int(round((raw_y - self.min_y) * (self.height - 1) / max(1, self.max_y - self.min_y)))
        return max(0, min(self.width - 1, sx)), max(0, min(self.height - 1, sy))

    def _clear(self):
        with self.lock:
            self.completed_trails.clear()
            for st in self.slots.values():
                st.trail.clear()
            self.max_simultaneous = sum(1 for s in self.slots.values() if s.active)

    def _handle_button_tap(self, raw_x, raw_y):
        sx, sy = self._map_to_screen(raw_x, raw_y)
        if self.btn_exit.collidepoint(sx, sy):
            self.running = False
            return True
        if self.btn_clear.collidepoint(sx, sy):
            self._clear()
            return True
        return False

    def _read_loop(self):
        pending_taps = []
        while self.running:
            try:
                data = os.read(self.fd, EVENT_STRUCT.size * 64)
            except OSError:
                break
            if not data:
                break

            n = len(data) // EVENT_STRUCT.size
            for idx in range(n):
                _sec, _usec, ev_type, code, value = EVENT_STRUCT.unpack_from(
                    data, idx * EVENT_STRUCT.size
                )
                taps_to_check = []
                with self.lock:
                    if ev_type == EV_ABS:
                        if code == ABS_MT_SLOT:
                            self.current_slot = value
                            if value not in self.slots:
                                self.slots[value] = SlotState(value)
                        elif code == ABS_MT_TRACKING_ID:
                            st = self.slots[self.current_slot]
                            if value == -1:
                                if st.active and len(st.trail) > 1:
                                    self.completed_trails.append((st.slot, list(st.trail)))
                                st.active = False
                                st.tracking_id = -1
                                st.trail.clear()
                            else:
                                st.active = True
                                st.tracking_id = value
                                st.trail.clear()
                                pending_taps.append(self.current_slot)
                        elif code == ABS_MT_POSITION_X:
                            self.slots[self.current_slot].x = value
                        elif code == ABS_MT_POSITION_Y:
                            self.slots[self.current_slot].y = value
                        elif code == ABS_MT_PRESSURE:
                            self.slots[self.current_slot].pressure = value
                        elif code == ABS_MT_TOUCH_MAJOR:
                            self.slots[self.current_slot].major = value
                    elif ev_type == EV_SYN and code == SYN_REPORT:
                        now = time.monotonic()
                        self.frame_times.append(now)

                        active_count = 0
                        for st in self.slots.values():
                            if st.active:
                                active_count += 1
                                if not st.trail or st.trail[-1] != (st.x, st.y):
                                    st.trail.append((st.x, st.y))
                        if active_count > self.max_simultaneous:
                            self.max_simultaneous = active_count

                        if pending_taps:
                            for slot_id in pending_taps:
                                st = self.slots.get(slot_id)
                                if st and st.active:
                                    taps_to_check.append((st.x, st.y))
                            pending_taps.clear()

                for rx, ry in taps_to_check:
                    self._handle_button_tap(rx, ry)

    def _compute_hz(self):
        now = time.monotonic()
        while self.frame_times and now - self.frame_times[0] > 1.0:
            self.frame_times.popleft()
        if len(self.frame_times) < 2:
            return 0.0
        dt = self.frame_times[-1] - self.frame_times[0]
        return (len(self.frame_times) - 1) / dt if dt > 0 else 0.0

    def run(self):
        if os.environ.get("WAYLAND_DISPLAY") and not os.environ.get("SDL_VIDEODRIVER"):
            os.environ["SDL_VIDEODRIVER"] = "wayland"

        pygame.init()
        pygame.mouse.set_visible(False)
        screen = pygame.display.set_mode((0, 0), pygame.FULLSCREEN)
        self.width, self.height = screen.get_size()
        self.btn_exit = pygame.Rect(12, 10, 96, 42)
        self.btn_clear = pygame.Rect(self.width - 108, 10, 96, 42)

        font_title = pygame.font.SysFont("dejavusans", 20, bold=True)
        font_btn = pygame.font.SysFont("dejavusans", 16, bold=True)
        font_mono = pygame.font.SysFont("dejavusansmono", 13)
        font_label = pygame.font.SysFont("dejavusans", 15, bold=True)

        # Pre-render static background + grid for crisp 60fps redraw
        bg = pygame.Surface((self.width, self.height))
        bg.fill((18, 21, 28))
        for gx in range(40, self.width, 40):
            pygame.draw.line(bg, (32, 37, 48), (gx, 0), (gx, self.height), 1)
        for gy in range(40, self.height, 40):
            pygame.draw.line(bg, (32, 37, 48), (0, gy), (self.width, gy), 1)

        # Reusable alpha overlay for translucent finger halos
        halo_surf = pygame.Surface((self.width, self.height), pygame.SRCALPHA)

        self.reader_thread.start()
        clock = pygame.time.Clock()

        try:
            while self.running:
                for ev in pygame.event.get():
                    if ev.type == pygame.QUIT:
                        self.running = False
                    elif ev.type == pygame.KEYDOWN:
                        if ev.key in (pygame.K_ESCAPE, pygame.K_q):
                            self.running = False
                        elif ev.key in (pygame.K_c, pygame.K_SPACE):
                            self._clear()

                screen.blit(bg, (0, 0))
                halo_surf.fill((0, 0, 0, 0))

                with self.lock:
                    active_slots = [
                        (st.slot, st.tracking_id, st.x, st.y, st.pressure, st.major, list(st.trail))
                        for st in self.slots.values()
                        if st.active
                    ]
                    old_trails = list(self.completed_trails)
                    max_sim = self.max_simultaneous
                    hz = self._compute_hz()

                # Draw completed trails (faded)
                for slot_id, pts in old_trails:
                    if len(pts) < 2:
                        continue
                    c = SLOT_COLORS[slot_id % len(SLOT_COLORS)]
                    faded = (c[0] // 3, c[1] // 3, c[2] // 3)
                    spts = [self._map_to_screen(px, py) for px, py in pts]
                    pygame.draw.lines(screen, faded, False, spts, 3)

                # Draw active trails, crosshairs, halos, and labels
                for slot_id, _tid, rx, ry, _pres, _major, pts in active_slots:
                    c = SLOT_COLORS[slot_id % len(SLOT_COLORS)]
                    sx, sy = self._map_to_screen(rx, ry)

                    if len(pts) >= 2:
                        spts = [self._map_to_screen(px, py) for px, py in pts]
                        pygame.draw.lines(screen, c, False, spts, 4)

                    # Crosshairs
                    cross_c = (c[0] // 2, c[1] // 2, c[2] // 2)
                    pygame.draw.line(screen, cross_c, (0, sy), (self.width, sy), 1)
                    pygame.draw.line(screen, cross_c, (sx, 0), (sx, self.height), 1)

                    # Translucent fill + crisp ring + center dot
                    radius = 38
                    pygame.draw.circle(halo_surf, (c[0], c[1], c[2], 60), (sx, sy), radius)
                    pygame.draw.circle(screen, c, (sx, sy), radius, 3)
                    pygame.draw.circle(screen, (255, 255, 255), (sx, sy), 6)

                    # Coordinate label next to finger
                    lbl = font_label.render(f"S{slot_id} ({rx},{ry})", True, (255, 255, 255))
                    lx = max(8, min(self.width - lbl.get_width() - 8, sx - lbl.get_width() // 2))
                    ly = sy - radius - 26 if sy > 140 else sy + radius + 10
                    screen.blit(lbl, (lx, ly))

                screen.blit(halo_surf, (0, 0))

                # Header bar
                pygame.draw.rect(screen, (26, 31, 43), (0, 0, self.width, 108))
                pygame.draw.line(screen, (55, 65, 85), (0, 108), (self.width, 108), 1)

                # Buttons
                self._draw_button(screen, self.btn_exit, "EXIT", (198, 56, 62), font_btn)
                self._draw_button(screen, self.btn_clear, "CLEAR", (52, 122, 198), font_btn)

                # Title: active / max simultaneous finger count
                title = font_title.render(
                    f"Fingers: {len(active_slots)}   Max: {max_sim}", True, (242, 247, 255)
                )
                screen.blit(title, ((self.width - title.get_width()) // 2, 18))

                # Device + report rate
                info = font_mono.render(
                    f"{self.dev_name} ({os.path.basename(self.dev_path)})  {hz:5.1f} Hz",
                    True,
                    (172, 192, 218),
                )
                screen.blit(info, ((self.width - info.get_width()) // 2, 58))

                # Per-slot summary line
                if active_slots:
                    parts = [f"S{s}:({x},{y})" for s, _, x, y, _, _, _ in sorted(active_slots)]
                    detail_txt = " ".join(parts)
                else:
                    detail_txt = "Touch with 1 to 5 fingers to test multi-touch"
                detail = font_mono.render(detail_txt, True, (220, 230, 245))
                screen.blit(detail, (max(8, (self.width - detail.get_width()) // 2), 82))

                pygame.display.flip()
                clock.tick(60)
        finally:
            self.cleanup()
            pygame.quit()

    def _draw_button(self, surface, rect, text, color, font):
        pygame.draw.rect(surface, color, rect, border_radius=6)
        pygame.draw.rect(surface, (220, 230, 245), rect, 2, border_radius=6)
        lbl = font.render(text, True, (255, 255, 255))
        surface.blit(
            lbl,
            (
                rect.x + (rect.width - lbl.get_width()) // 2,
                rect.y + (rect.height - lbl.get_height()) // 2,
            ),
        )

    def cleanup(self):
        self.running = False
        if self.fd >= 0:
            if self.grab:
                try:
                    fcntl.ioctl(self.fd, EVIOCGRAB, 0)
                except OSError:
                    pass
            try:
                os.close(self.fd)
            except OSError:
                pass
            self.fd = -1


def main():
    parser = argparse.ArgumentParser(description="5-point multi-touch visual tester")
    parser.add_argument("-d", "--device", help="Path to /dev/input/eventX")
    parser.add_argument("-n", "--name", default="axs15260", help="Input device name substring")
    parser.add_argument(
        "--no-grab",
        action="store_true",
        help="Do not exclusively grab input device (default: grab while testing)",
    )
    args = parser.parse_args()

    if args.device:
        dev_path = args.device
        dev_name = os.path.basename(dev_path)
    else:
        dev_path, dev_name = find_touch_device(args.name)

    print(f"Opening {dev_path} ({dev_name}) ...", flush=True)
    app = MultiTouchApp(dev_path, dev_name, grab=not args.no_grab)

    def _stop(_sig, _frame):
        app.running = False

    signal.signal(signal.SIGINT, _stop)
    signal.signal(signal.SIGTERM, _stop)
    app.run()


if __name__ == "__main__":
    main()
