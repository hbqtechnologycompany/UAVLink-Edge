#!/usr/bin/env python3
"""Bản HDMI của trang web  http://<ip>:8080/dashboard.html#/mavlink  (FRDM-IMX93).

Dựng lại đúng khung dashboard.html (thanh trạng thái) + mavlink.html ở chế độ nhúng.

Board không có trình duyệt, nên app GTK3 này đọc /api/status của dronebridge và
vẽ lại đúng bố cục của web/static/mavlink.html: tiêu đề + trạng thái kết nối,
thẻ System Status, bảng Packet Statistics, Live Logs. Cùng bảng màu và cùng
quy tắc tô màu như JavaScript của trang web.

Chạy:  WAYLAND_DISPLAY=wayland-0 XDG_RUNTIME_DIR=/run python3 hdmi_dashboard.py
"""
import json
import cairo
import os
import subprocess
import sys
import threading
import time
from datetime import datetime
import urllib.request

import gi

gi.require_version("Gtk", "3.0")
gi.require_version("Pango", "1.0")
gi.require_version("PangoCairo", "1.0")
from gi.repository import GLib, Gtk, Gdk, Pango, PangoCairo  # noqa: E402

API = "http://127.0.0.1:8080/api/status"
REFRESH_S = 1.0
PANEL_H = int(os.environ.get("DASH_PANEL_H", "32"))  # thanh panel của Weston ở trên cùng
# Vùng tấm màn thật sự hiển thị (góc trên-trái của khung hình Weston, xem docs/FRDM_IMX93_PORT.md)
VIEW_W = int(os.environ.get("DASH_VIEW_W", "1024"))
VIEW_H = int(os.environ.get("DASH_VIEW_H", "600"))
MODES = os.environ.get("DASH_MODES", "maximize,fullscreen,window").split(",")

# (khóa, nhãn) — cùng thứ tự với thẻ System Status trên web
ITEMS = [
    ("current-ip", "Current IP"), ("auth-status", "Auth Status"),
    ("uptime", "Uptime"), ("session-expiry", "Session Expiry"),
    ("refresh-interval", "Refresh Every"), ("time-remaining", "Time Remaining"),
    ("px4-link", "PX4 link"), ("udp-raw-in", "MAVLink In :14550"),
    ("udp-msg-rate", "UDP Uplink"), ("udp-byte-rate", "UDP Bandwidth"),
]
COLS = ["Type", "Sent", "Failed Unhealthy", "Failed Send", "Total Failed", "Send Loss Rate"]


def screen_size():
    """Kích thước màn hình thật (px)."""
    disp = Gdk.Display.get_default()
    mon = disp.get_primary_monitor() or disp.get_monitor(0)
    g = mon.get_geometry()
    return g.width, g.height


def fetch():
    with urllib.request.urlopen(API, timeout=3) as r:
        return json.load(r)


def format_byte_rate(b):
    b = float(b or 0)
    if b < 1024:
        return f"{b:.0f} B/s"
    if b < 1024 * 1024:
        return f"{b / 1024:.1f} KB/s"
    return f"{b / 1024 / 1024:.2f} MB/s"


def parse_time(s):
    try:
        return datetime.fromisoformat(str(s).replace("Z", "+00:00"))
    except ValueError:
        return None


def compute(d):
    """Cùng logic với updateStatus() trong mavlink.html.

    Trả về (connected, {khóa: (chữ, lớp_màu)}, hàng_bảng, log_mới_nhất_trước).
    """
    e = {
        "current_ip": "N/A", "auth_status": "Waiting for auth", "server_reachable": False,
        "disconnect_reason": "status unavailable", "uptime": "0s", "session_expires": None,
        "refresh_interval": 0, "px4_link": "unknown", "udp_raw_in_per_sec": 0,
        "mavlink_uplink_msg_per_sec": 0, "udp_msg_per_sec": 0,
        "mavlink_uplink_bytes_per_sec": 0, "udp_bytes_per_sec": 0,
        "sent_packets": {}, "failed_unhealthy": {}, "failed_send": {}, "logs": [],
    }
    e.update(d or {})
    ok = bool(e["server_reachable"]) or e["auth_status"] == "Authenticated"

    auth = e["auth_status"] or "Waiting for auth"
    if auth == "Reconnecting":
        auth = "Reconnecting..."
    elif auth == "Disconnected" and e["disconnect_reason"]:
        auth = f"Disconnected ({e['disconnect_reason']})"

    v = {
        "current-ip": (e["current_ip"] or "N/A", ""),
        "auth-status": (auth, "status-ok" if ok else "status-warn"),
        "uptime": (str(e["uptime"] or "0s").split(".")[0] + "s", ""),
    }

    exp = parse_time(e["session_expires"]) if e["session_expires"] else None
    if exp and exp.year > 1:
        left = max(0, round((exp - datetime.now(exp.tzinfo)).total_seconds()))
        v["session-expiry"] = (exp.astimezone().strftime("%H:%M:%S"), "")
        v["refresh-interval"] = (f"{e['refresh_interval'] or 0}s", "")
        v["time-remaining"] = (f"{left}s", "status-err" if left < 60 else "status-warn" if left < 120 else "status-ok")
    else:
        v["session-expiry"] = ("N/A", "")
        v["refresh-interval"] = ("N/A", "")
        v["time-remaining"] = ("N/A", "status-warn")

    link = e["px4_link"] or "unknown"
    v["px4-link"] = (link, "status-ok" if link == "ethernet" else "status-warn" if link == "telem2" else "status-err")
    v["udp-raw-in"] = (f"{float(e['udp_raw_in_per_sec'] or 0):.1f} msg/s", "")
    v["udp-msg-rate"] = (f"{float(e['mavlink_uplink_msg_per_sec'] or e['udp_msg_per_sec'] or 0):.1f} msg/s", "")
    v["udp-byte-rate"] = (format_byte_rate(e["mavlink_uplink_bytes_per_sec"] or e["udp_bytes_per_sec"]), "")

    rows = []
    sent_map = e["sent_packets"] or {}
    for key in sorted(sent_map):
        sent = sent_map.get(key) or 0
        fu = (e["failed_unhealthy"] or {}).get(key) or 0
        fs = (e["failed_send"] or {}).get(key) or 0
        total = fu + fs
        loss = f"{fs / (sent + fs) * 100:.1f}" if sent + fs > 0 else "0.0"
        bad = "status-err" if total else ""
        rows.append([(key, ""), (str(sent), ""), (str(fu), "status-err" if fu else ""),
                     (str(fs), "status-err" if fs else ""), (str(total), bad), (f"{loss}%", bad)])

    logs = []
    for lg in reversed(e["logs"] if isinstance(e["logs"], list) else []):
        t = parse_time(lg.get("time"))
        ts = t.astimezone().strftime("%H:%M:%S") if t else "--:--:--"
        logs.append((ts, lg.get("level") or "INFO", lg.get("message") or "No message"))
    return ok, v, rows, logs


def num(x):
    return isinstance(x, (int, float)) and not isinstance(x, bool)


def compute_pills(d):
    """Cùng logic với updateStatusPills()/updateHostPills() trong app-shell.js (chuỗi tiếng Việt).

    Trả về danh sách (nhãn, giá trị, trạng thái, có_chấm). Khi chưa có dữ liệu: giống nhánh lỗi của web.
    """
    if d is None:
        return [("Hệ thống", "Waiting", "warn", True), ("PX4", "—", "", True),
                ("Xác thực", "Waiting for auth", "warn", True), ("Mạng", "N/A", "", False),
                ("MAVLink", "Waiting", "warn", False), ("IP", "N/A", "", False),
                ("Uptime", "N/A", "", False), ("CM5", "—", "", True), ("Quạt", "—", "", True)]
    host = d.get("host") or {}
    auth_ok = bool(d.get("server_reachable")) or d.get("auth_status") == "Authenticated"
    pc, tv = bool(d.get("pixhawk_connected")), bool(d.get("telemetry_valid"))
    auth = ("Reconnecting..." if d.get("auth_status") == "Reconnecting"
            else "OK" if auth_ok else (d.get("auth_status") or "N/A"))
    px4 = (d.get("flight_mode") or "Connected") if pc and tv else ("Heartbeat" if pc else "Offline")
    net = d.get("network_type")
    rate = float(d.get("mavlink_uplink_msg_per_sec") or d.get("udp_msg_per_sec") or 0)
    up = str(d.get("uptime")).split(".")[0] if d.get("uptime") else "N/A"

    t = host.get("cpu_temp_c")
    cm5 = "N/A" if not num(t) else f"{t:.1f}°C"
    cm5s = "" if not num(t) else "err" if t >= 80 else "warn" if t >= 70 else "ok"
    if host.get("undervoltage_now"):
        cm5, cm5s = cm5 + " · sụt áp", "err"
    elif host.get("throttled_now"):
        cm5 += " · hạ xung"
        cm5s = "warn" if cm5s == "ok" else cm5s

    if not num(host.get("fan_level")):
        fan, fans = "N/A", ""
    else:
        pct = host.get("fan_pwm_pct") if num(host.get("fan_pwm_pct")) else None
        rpm = host.get("fan_rpm") if num(host.get("fan_rpm")) else None
        fan = "TỐI ĐA" if host.get("fan_at_max") else f"{host['fan_level']}/{host.get('fan_level_max')}"
        fans = "warn" if host.get("fan_at_max") else "ok"
        if pct is not None:
            fan += f" · {pct}%"
        if pct and pct > 0 and rpm == 0:
            fan, fans = fan + " · không quay", "err"
        elif rpm:
            fan += f" · {rpm} rpm"
    return [
        ("Hệ thống", "Online", "ok", True),
        ("PX4", px4, "ok" if pc and tv else "warn" if pc else "err", True),
        ("Xác thực", auth, "ok" if auth_ok else "err", True),
        ("Mạng", net or "Unknown", "ok" if net in ("WiFi", "Ethernet") else "warn" if net == "4G/LTE" else "", False),
        ("MAVLink", f"{rate:.0f} msg/s" if rate > 0 else "Idle", "ok" if rate > 0 else "err", False),
        ("IP", d.get("current_ip") or "N/A", "", False),
        ("Uptime", up, "", False),
        ("CM5", cm5, cm5s, True),
        ("Quạt", fan, fans, True),
    ]


# ---- Vẽ bằng Cairo: dựng lại dashboard.html + mavlink.html (nhúng) ở kích thước 1:1 theo CSS ----
# Màu lấy từ embed-themes.css và app-shell.css. Mặc định theme "light" như web (DASH_THEME đổi được).
_DARK = dict(text="#f4f4f5", sub="#a1a1aa", mute="#71717a", green="#22c55e", red="#ef4444", yellow="#eab308")
_LIGHT = dict(text="#18181b", sub="#52525b", mute="#71717a", green="#15803d", red="#b91c1c", yellow="#b45309")
THEMES = {
    "light": dict(_LIGHT, bg="#e2e8f0", card="#ffffff", item="#f1f5f9", item_border="#cbd5e1",
                  border="#cbd5e1", accent="#2563eb", strip="#f1f5f9", surface="#ffffff"),
    "sky": dict(_LIGHT, bg="#f0f9ff", card="#ffffff", item="#e0f2fe", item_border="#7dd3fc",
                border="#7dd3fc", accent="#0284c7", strip="#bae6fd", surface="#ffffff"),
    "sand": dict(_LIGHT, bg="#fef3c7", card="#fffbeb", item="#ffedd5", item_border="#fdba74",
                 border="#fdba74", accent="#c2410c", strip="#fed7aa", surface="#fffbeb"),
    "midnight": dict(_DARK, bg="#0f172a", card="#1e293b", item="#252f41", item_border="#252f41",
                     border="#334155", accent="#3b82f6", strip="#0f172a", surface="#1e293b"),
    "graphite": dict(_DARK, bg="#0a0a0a", card="#262626", item="#2c2c2c", item_border="#2c2c2c",
                     border="#404040", accent="#14b8a6", strip="#0a0a0a", surface="#262626"),
}
THEME = THEMES.get(os.environ.get("DASH_THEME", "light"), THEMES["light"])
LOG_BG, LOG_BORDER, LOG_TIME, LOG_INFO = "#0b1220", "#1e293b", "#94a3b8", "#e2e8f0"
COL_FRAC = [0.29, 0.09, 0.19, 0.14, 0.14, 0.15]
SANS, MONO = "Inter,DejaVu Sans", "JetBrains Mono,DejaVu Sans Mono"
_FONTS = {}


def rgb(cr, hexstr, alpha=1.0):
    h = hexstr.lstrip("#")
    cr.set_source_rgba(int(h[0:2], 16) / 255, int(h[2:4], 16) / 255, int(h[4:6], 16) / 255, alpha)


def rrect(cr, x, y, w, h, r):
    cr.new_sub_path()
    cr.arc(x + w - r, y + r, r, -1.5708, 0)
    cr.arc(x + w - r, y + h - r, r, 0, 1.5708)
    cr.arc(x + r, y + h - r, r, 1.5708, 3.1416)
    cr.arc(x + r, y + r, r, 3.1416, 4.7124)
    cr.close_path()


def box(cr, x, y, w, h, r, fill, border=None, bw=1):
    rrect(cr, x + bw / 2, y + bw / 2, w - bw, h - bw, r)
    rgb(cr, fill)
    if border:
        cr.fill_preserve()
        rgb(cr, border)
        cr.set_line_width(bw)
        cr.stroke()
    else:
        cr.fill()


def text(cr, s, x, y, w, px, color, mono=False, bold=False, medium=False, right=False, spacing=0.0, measure=False):
    """Vẽ (hoặc đo) một dòng chữ; trả về chiều rộng thực (px)."""
    if not measure:  # bỏ qua chữ nằm ngoài vùng đang vẽ (phần đã cuộn đi): tiết kiệm CPU
        _, cy1, _, cy2 = cr.clip_extents()
        if y > cy2 or y + px * 1.7 < cy1:
            return 0
    lay = PangoCairo.create_layout(cr)
    key = (mono, bold, medium, px)
    fd = _FONTS.get(key)
    if fd is None:
        fd = Pango.FontDescription()
        fd.set_family(MONO if mono else SANS)
        fd.set_weight(Pango.Weight.BOLD if bold else Pango.Weight.MEDIUM if medium else Pango.Weight.NORMAL)
        fd.set_absolute_size(px * Pango.SCALE)
        _FONTS[key] = fd
    lay.set_font_description(fd)
    lay.set_text(str(s), -1)
    if spacing:
        al = Pango.AttrList()
        al.insert(Pango.attr_letter_spacing_new(int(spacing * Pango.SCALE)))
        lay.set_attributes(al)
    if measure:
        return lay.get_pixel_size()[0]
    if w:
        lay.set_width(int(max(w, 1) * Pango.SCALE))
        lay.set_ellipsize(Pango.EllipsizeMode.END)
        lay.set_alignment(Pango.Alignment.RIGHT if right else Pango.Alignment.LEFT)
    rgb(cr, color)
    cr.move_to(x, y)
    PangoCairo.show_layout(cr, lay)
    return lay.get_pixel_size()[0]


def scol(cls):
    """lớp trạng thái ('status-ok'/'ok'...) -> màu theme."""
    c = cls.replace("status-", "")
    return {"ok": THEME["green"], "warn": THEME["yellow"], "err": THEME["red"]}.get(c, THEME["text"])


def draw(cr, W, st):
    """Vẽ toàn bộ trang, rộng W; trả về tổng chiều cao (để khung cuộn biết kích thước)."""
    th = THEME
    rgb(cr, th["bg"])
    cr.paint()

    # --- Thanh trạng thái (status-strip) ---
    pills = st["pills"]
    sx, avail = 20, W - 40
    widths = []
    for lab, val, state, dot in pills:
        w = 20 + (13 if dot else 0) + text(cr, lab.upper(), 0, 0, 0, 10, "", bold=False, medium=True, spacing=0.4, measure=True) \
            + 6 + text(cr, val, 0, 0, 0, 12, "", mono=True, bold=True, measure=True)
        widths.append(min(w, avail))
    rows, x, rowi = [], 0.0, 0
    pos = []
    for w in widths:
        if x and x + w > avail:
            rowi += 1
            x = 0.0
        pos.append((x, rowi, w))
        x += w + 8
    nrows = rowi + 1
    ph = 26
    strip_h = max(52, 20 + nrows * ph + (nrows - 1) * 8)
    rgb(cr, th["strip"])
    cr.rectangle(0, 0, W, strip_h)
    cr.fill()
    rgb(cr, th["accent"])
    cr.rectangle(0, strip_h - 2, W, 2)
    cr.fill()
    top0 = (strip_h - 2 - (nrows * ph + (nrows - 1) * 8)) / 2
    for (lab, val, state, dot), (px_, ri, w) in zip(pills, pos):
        bx, by = sx + px_, top0 + ri * (ph + 8)
        box(cr, bx, by, w, ph, 6, th["surface"], th["border"])
        cx = bx + 10
        if dot:
            rgb(cr, scol(state) if state else th["mute"])
            cr.arc(cx + 3.5, by + ph / 2, 3.5, 0, 6.2832)
            cr.fill()
            cx += 13
        lw = text(cr, lab.upper(), cx, by + 6, 0, 10, th["mute"], medium=True, spacing=0.4)
        text(cr, val, cx + lw + 6, by + 5, w - (cx - bx) - lw - 6 - 10, 12, scol(state), mono=True, bold=True)

    # --- Nội dung (container: padding 12/16, gap 12) ---
    y, cx0, cw = strip_h + 12, 16, W - 32
    t_h = 17.6 * 1.5

    def card(y, h, title):
        box(cr, cx0, y, cw, h, 12, th["card"], th["border"])
        text(cr, title, cx0 + 24, y + 24, cw - 48, 17.6, th["sub"], medium=True)

    # System Status: lưới 4 cột
    gap, rows_n = 8, 3
    iw = (cw - 48 - 3 * gap) / 4
    ih = 10.4 * 2 + 11 * 1.5 + 18 * 1.5
    c1 = 24 + t_h + 16 + rows_n * ih + (rows_n - 1) * gap + 24
    card(y, c1, "System Status")
    for i, (key, label) in enumerate(ITEMS):
        ix = cx0 + 24 + (i % 4) * (iw + gap)
        iy = y + 24 + t_h + 16 + (i // 4) * (ih + gap)
        box(cr, ix, iy, iw, ih, 6, th["item"], th["item_border"])
        val, cls = st["vals"].get(key, ("Loading...", ""))
        text(cr, label.upper(), ix + 12, iy + 10.4, iw - 24, 11, th["sub"], bold=True, spacing=0.44)
        text(cr, val, ix + 12, iy + 10.4 + 16.5, iw - 24, 18, scol(cls), mono=True, medium=True)
    y += c1 + 12

    # Packet Statistics: bảng đầy đủ
    rows = st["rows"]
    rh = 16 * 1.5 + 24 + 1
    c2 = 24 + t_h + 16 + rh * (1 + max(1, len(rows))) + 24
    card(y, c2, "Packet Statistics")
    tx, tw = cx0 + 24, cw - 48
    xs, acc = [], 0.0
    for f in COL_FRAC:
        xs.append(tx + acc * tw)
        acc += f
    ty = y + 24 + t_h + 16
    for c, name in enumerate(COLS):
        text(cr, name, xs[c] + 12, ty + 12, COL_FRAC[c] * tw - 24, 16, th["sub"], medium=True)
    rgb(cr, th["border"])
    cr.rectangle(tx, ty + rh - 1, tw, 1)
    cr.fill()
    ty += rh
    if not rows:
        text(cr, "Waiting for packet stats", xs[0] + 12, ty + 12, tw - 24, 16, th["text"], mono=True)
    for r, row in enumerate(rows):
        for c, (t, cls) in enumerate(row):
            text(cr, t, xs[c] + 12, ty + r * rh + 12, COL_FRAC[c] * tw - 24, 16, scol(cls), mono=True)
        if r < len(rows) - 1:
            rgb(cr, th["border"], 0.5)
            cr.rectangle(tx, ty + r * rh + rh - 1, tw, 1)
            cr.fill()
    y += c2 + 12

    # Live Logs: min(42vh, 360px) như common-nav.css
    log_h = min(0.42 * (VIEW_H - PANEL_H - strip_h), 360)
    c3 = 24 + t_h + 16 + log_h + 24
    card(y, c3, "Live Logs")
    ly = y + 24 + t_h + 16
    box(cr, tx, ly, tw, log_h, 6, LOG_BG, LOG_BORDER)
    line = 14.4 * 1.5 + 8
    n = max(0, int((log_h - 32 + 8) / line))
    logs = st["logs"] or [("--:--:--", "INFO", "Chưa có nhật ký.")]
    for r, (ts, level, msg) in enumerate(logs[:n]):
        colr = {"WARN": th["yellow"], "ERROR": th["red"]}.get(level, LOG_INFO)
        text(cr, ts, tx + 16, ly + 16 + r * line, 80, 14.4, LOG_TIME, mono=True)
        text(cr, msg, tx + 16 + 96, ly + 16 + r * line, tw - 32 - 96, 14.4, colr, mono=True)
    y += c3 + 16
    return y


def empty_state():
    return {"ok": False, "pills": compute_pills(None), "vals": {}, "rows": [], "logs": []}


class Dashboard(Gtk.Window):
    def __init__(self):
        super().__init__(title="UAVLink-Edge")
        self.state = empty_state()
        self.doc_h = 0
        # Cửa sổ phải ở (0,0) và phủ hết màn hình: Weston tự đặt cửa sổ thường ở vị trí lệch.
        # Khung cuộn chỉ chiếm vùng nhìn thấy VIEW_W x (VIEW_H - top) ở góc trên-trái.
        self.mode = os.environ.get("DASH_MODE", "maximize")
        self.set_decorated(False)
        self.top = 0 if self.mode == "fullscreen" else PANEL_H
        if self.mode == "fullscreen":
            self.fullscreen()
        elif self.mode == "maximize":
            self.set_default_size(VIEW_W, VIEW_H - self.top)
            self.maximize()
        else:
            self.set_default_size(VIEW_W, VIEW_H - self.top)
        print(f"[dashboard] mode={self.mode} view={VIEW_W}x{VIEW_H} top={self.top} theme="
              f"{os.environ.get('DASH_THEME', 'light')}", flush=True)
        self.connect("destroy", Gtk.main_quit)
        if os.environ.get("DASH_HIDE_CURSOR", "1") == "1":
            self.connect("realize", self._hide_cursor)  # kiosk: ẩn con trỏ

        self.area = Gtk.DrawingArea()
        self.area.connect("draw", self._on_draw)
        self.area.set_size_request(VIEW_W, VIEW_H - self.top)
        scroll = Gtk.ScrolledWindow()
        scroll.set_policy(Gtk.PolicyType.NEVER, Gtk.PolicyType.AUTOMATIC)
        scroll.set_min_content_width(VIEW_W)
        scroll.set_min_content_height(VIEW_H - self.top)
        scroll.set_max_content_width(VIEW_W)
        scroll.set_max_content_height(VIEW_H - self.top)
        scroll.set_halign(Gtk.Align.START)
        scroll.set_valign(Gtk.Align.START)
        scroll.set_kinetic_scrolling(True)  # vuốt bằng ngón tay
        scroll.add(self.area)
        self.add(scroll)
        threading.Thread(target=self._poll, daemon=True).start()

    def _hide_cursor(self, _w):
        win = self.get_window()
        if win:
            win.set_cursor(Gdk.Cursor.new_from_name(Gdk.Display.get_default(), "none"))

    def _on_draw(self, area, cr):
        h = int(draw(cr, VIEW_W, self.state)) + 1
        if h != self.doc_h:  # chiều cao nội dung đổi -> báo khung cuộn (không cần lượt đo riêng)
            self.doc_h = h
            GLib.idle_add(self.area.set_size_request, VIEW_W, max(h, VIEW_H - self.top))
        return False

    def _poll(self):
        while True:
            try:
                GLib.idle_add(self._render, fetch(), None)
            except Exception as ex:  # noqa: BLE001
                GLib.idle_add(self._render, None, str(ex))
            time.sleep(REFRESH_S)

    def _render(self, data, err):
        if data is None:  # giống applyFallbackStatus của web
            fb = {"current_ip": "N/A", "auth_status": "Waiting for auth",
                  "disconnect_reason": err or "status unavailable", "px4_link": "unknown"}
            ok, vals, rows, logs = compute(fb)
            logs = [(time.strftime("%H:%M:%S"), "ERROR", f"Không đọc được dronebridge :8080 - {err}")]
            pills = compute_pills(None)
        else:
            ok, vals, rows, logs = compute(data)
            pills = compute_pills(data)
        self.state = {"ok": ok, "pills": pills, "vals": vals, "rows": rows, "logs": logs}
        self.area.queue_draw()
        return False


def run_gui():
    if Gdk.Screen.get_default() is None:
        raise SystemExit("Không mở được màn hình Wayland (kiểm tra WAYLAND_DISPLAY / quyền socket)")
    win = Dashboard()
    win.show_all()
    Gtk.main()


def main():
    """Chạy GUI trong tiến trình con; nếu chế độ cửa sổ làm Weston ngắt kết nối thì thử chế độ kế tiếp."""
    if os.environ.get("DASH_CHILD") == "1" or "DASH_MODE" in os.environ:
        return run_gui()
    i = 0
    while True:
        mode = MODES[i % len(MODES)]
        t0 = time.time()
        subprocess.call([sys.executable, "-I", os.path.abspath(__file__)],
                        env={**os.environ, "DASH_MODE": mode, "DASH_CHILD": "1"})
        if time.time() - t0 > 10:  # đã chạy ổn rồi mới thoát (vd Weston khởi động lại) -> giữ chế độ
            time.sleep(2)
        else:  # chết ngay -> thử chế độ khác
            print(f"[dashboard] mode {mode} thất bại, thử chế độ kế tiếp", flush=True)
            i += 1
            time.sleep(1)


if __name__ == "__main__":
    main()
