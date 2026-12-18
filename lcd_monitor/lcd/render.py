"""Vẽ hai dashboard gọn cho SSD1306 128×64."""

from __future__ import annotations

from PIL import Image, ImageDraw, ImageFont

from lcd.state import MonitorState


def _font():
    try:
        return ImageFont.load_default()
    except Exception:
        return None


def _uptime_short(seconds: int) -> str:
    seconds = max(0, int(seconds))
    days, rem = divmod(seconds, 86400)
    hours, rem = divmod(rem, 3600)
    minutes, _ = divmod(rem, 60)
    if days:
        return f"{days}d {hours:02d}h"
    if hours:
        return f"{hours}h {minutes:02d}m"
    return f"{minutes}m"


class _Canvas:
    LINE = 11

    def __init__(self, draw: ImageDraw.ImageDraw, font) -> None:
        self._d = draw
        self._font = font

    def _w(self, msg: str) -> int:
        if not msg:
            return 0
        b = self._d.textbbox((0, 0), msg, font=self._font)
        return b[2] - b[0]

    def _fit(self, msg: str, max_w: int) -> str:
        s = msg
        while len(s) > 1 and self._w(s) > max_w:
            s = s[:-1]
        return s

    def text(self, x: int, y: int, msg: str, *, fill: int = 255) -> None:
        self._d.text((x, y), msg, fill=fill, font=self._font)

    def text_right(self, x: int, y: int, msg: str, *, fill: int = 255) -> None:
        self.text(x - self._w(msg), y, msg, fill=fill)

    def text_center(self, x: int, y: int, w: int, msg: str, *, fill: int = 255) -> None:
        self.text(x + max(0, (w - self._w(self._fit(msg, w))) // 2), y, self._fit(msg, w), fill=fill)

    def hline(self, x0: int, y: int, x1: int) -> None:
        self._d.line([(x0, y), (x1, y)], fill=255)

    def dashed(self, x0: int, y: int, x1: int) -> None:
        x = x0
        while x <= x1:
            self._d.line([(x, y), (min(x + 4, x1), y)], fill=255)
            x += 6

    def rect(self, x0: int, y0: int, x1: int, y1: int) -> None:
        self._d.rectangle([x0, y0, x1, y1], outline=255)

    def section(self, y: int, title: str, w: int = 128) -> int:
        self.text(2, y, title)
        self.hline(0, y + 11, w - 1)
        return y + 13

    def grid_cells(
        self,
        x: int,
        y: int,
        cells: list[tuple[str, str]],
        *,
        cols: int = 2,
        cw: int = 61,
        ch: int = 18,
        gap: int = 4,
    ) -> int:
        compact = ch <= 19
        for i, (label, value) in enumerate(cells):
            col = i % cols
            row = i // cols
            cx = x + col * (cw + gap)
            cy = y + row * (ch + gap)
            self.metric_box(cx, cy, cw, ch, label, value, compact=compact)
        rows = (len(cells) + cols - 1) // cols
        return y + rows * ch + (rows - 1) * gap

    def metric_box(
        self,
        x: int,
        y: int,
        w: int,
        h: int,
        label: str,
        value: str,
        *,
        compact: bool = False,
    ) -> None:
        self.rect(x, y, x + w - 1, y + h - 1)
        if compact or h <= 19:
            self.text_center(x, y + 1, w, label)
            self.text_center(x, y + 9, w, value)
        else:
            self.text_center(x, y + 3, w, label)
            self.text_center(x, y + 3 + self.LINE, w, value)

    def signal_bars(self, x: int, y: int, level: int) -> None:
        level = max(0, min(5, level))
        bx = x
        for i in range(5):
            bh = 3 + i
            top = y + 8 - bh
            if i < level:
                self._d.rectangle([bx, top, bx + 2, y + 8], fill=255)
            else:
                self.rect(bx, top, bx + 2, y + 8)
            bx += 4


class CM5SystemScreen:
    W, H = 128, 64

    def render(self, state: MonitorState) -> Image.Image:
        img = Image.new("1", (self.W, self.H), 0)
        c = _Canvas(ImageDraw.Draw(img), _font())
        state.refresh_clock()
        live = state.pixhawk_connected and state.px4_telemetry_valid
        mode = (state.flight_mode or "LINK")[:6].upper() if live else (
            "WAIT" if state.pixhawk_connected else "NO PX4"
        )
        satellites = str(state.satellites) if live and state.satellites > 0 else "--"
        battery = f"{state.battery_pct:.0f}%" if live else "--%"
        header = f"{mode}  GPS {satellites}  BAT {battery}"
        tiny = ImageFont.load_default(size=7)
        c._d.rectangle([0, 0, self.W - 1, 9], fill=255)
        c._d.text((2, 0), header, fill=0, font=tiny)

        c.text(2, 11, "PX4")
        c.text(68, 11, "CM5")
        c._d.line([(63, 10), (63, 46)], fill=255)
        if live:
            c.text(2, 20, c._fit(f"ALT {state.altitude_m:.1f}m", 58))
            c.text(2, 29, c._fit(f"SPD {state.speed_ms:.1f}m/s", 58))
            c.text(2, 38, c._fit(f"GPS {state.gps_lock or satellites}", 58))
        else:
            link = "WAIT DATA" if state.pixhawk_connected else "NO LINK"
            c.text(2, 20, f"PX4 {link}")
            c.text(2, 29, "ALT --")
            c.text(2, 38, "SPD --  GPS --")

        c.text(68, 20, f"CPU {state.cpu_percent}%")
        c.rect(68, 29, 125, 35)
        cpu_width = min(54, max(0, int(state.cpu_percent * 0.54)))
        if cpu_width:
            c._d.rectangle([70, 31, 69 + cpu_width, 33], fill=255)
        temp = f"{state.core_temp_c}C" if state.core_temp_c > 0 else "--C"
        c._d.text((68, 38), f"RAM {state.ram_used_gb:.1f}G T{temp}", fill=255, font=tiny)

        c.hline(0, 47, self.W - 1)
        c._d.text((2, 48), f"SSH {state.ssh_user or 'user'}", fill=255, font=tiny)
        network = state.active_network or "NET"
        ip = state.active_ip or "--"
        c._d.text((2, 56), f"{network} {ip}", fill=255, font=tiny)
        return img


class CM5ResourceScreen:
    W, H = 128, 64

    def render(self, state: MonitorState) -> Image.Image:
        img = Image.new("1", (self.W, self.H), 0)
        c = _Canvas(ImageDraw.Draw(img), _font())
        state.refresh_clock()
        _banner(c, "PI CM5", "2/2")

        c.text(2, 14, f"CPU {state.cpu_percent}%")
        cpu_width = min(63, max(0, int(state.cpu_percent * 0.63)))
        c.rect(58, 14, 125, 22)
        if cpu_width:
            c._d.rectangle([60, 16, min(123, 59 + cpu_width), 20], fill=255)

        if state.ram_total_gb > 0:
            ram = f"RAM {state.ram_used_gb:.1f}/{state.ram_total_gb:.0f}G {state.ram_percent}%"
        else:
            ram = "RAM --"
        c.text(2, 28, c._fit(ram, self.W - 4))
        temp = f"{state.core_temp_c}C" if state.core_temp_c > 0 else "--"
        c.text(2, 41, f"TEMP {temp}")
        c.text(2, 53, f"UP {_uptime_short(state.uptime_seconds)}")
        return img


def _banner(c: _Canvas, title: str, page: str) -> None:
    c._d.rectangle([0, 0, 127, 9], fill=255)
    c.text(2, 0, title, fill=0)
    c.text_right(125, 0, page, fill=0)


class DroneScreen:
    W, H = 128, 64

    def render(self, state: MonitorState) -> Image.Image:
        img = Image.new("1", (self.W, self.H), 0)
        c = _Canvas(ImageDraw.Draw(img), _font())
        state.refresh_clock()

        live = state.pixhawk_connected and state.px4_telemetry_valid
        c.text(2, 0, state.system_time[:8] or "--:--:--")
        c.text_right(self.W - 2, 0, (state.drone_name or "DRONE")[:10])
        c.hline(0, 10, self.W - 1)

        if live:
            mode = state.flight_mode or "--"
            gps = state.gps_lock or f"{state.satellites}SAT"
            c.text(2, 12, c._fit(f"PX4 {mode}  GPS {gps}", self.W - 4))
            c.text(2, 23, c._fit(f"ALT {state.altitude_m:.1f}m SPD {state.speed_ms:.1f}m/s", self.W - 4))
            c.text(2, 34, c._fit(f"BAT {state.battery_pct:.0f}% CLB {state.vertical_speed_ms:+.1f}m/s", self.W - 4))
        else:
            link = "WAIT DATA" if state.pixhawk_connected else "NO PX4 LINK"
            c.text(2, 12, f"PX4 {link}")
            c.text(2, 23, "ALT ---  SPD ---")
            c.text(2, 34, "BAT ---  CLB ---")

        cloud = "UP" if state.server_connected else "DOWN"
        c.text(2, 46, c._fit(f"CLOUD {cloud}  GPS {state.gps_lock or '--'}", self.W - 4))
        return img


# Alias tương thích
DroneServerScreen = DroneScreen
CM5MonitorScreen = CM5SystemScreen
