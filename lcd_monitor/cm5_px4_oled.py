#!/usr/bin/env python3
"""CM5 + PX4 status display for a 128x64 SSD1306 OLED.

Pixel-only renderer: no system fonts, antialiasing, or implicit scaling.

Install (Raspberry Pi OS Bookworm, one-time):
    sudo apt update
    sudo apt install -y python3-venv python3-dev python3-lgpio i2c-tools
    sudo python3 -m venv --system-site-packages /opt/dronebridge/oled-venv
    sudo /opt/dronebridge/oled-venv/bin/pip install -r lcd_monitor/requirements.txt

Hardware setup in /boot/firmware/config.txt (then reboot):
    dtparam=i2c_arm=on
    dtparam=i2c_arm_baudrate=400000
    enable_uart=1
Also disable the serial login console and enable the serial hardware in
`sudo raspi-config` -> Interface Options -> Serial Port. Check that the selected
UART device exists before enabling the service.

From the repository root, copy the script and unit, then:
    sudo install -m 755 lcd_monitor/cm5_px4_oled.py /opt/dronebridge/lcd_monitor/
    sudo install -m 644 etc/systemd/cm5-px4-oled.service /etc/systemd/system/
    sudo systemctl daemon-reload
    sudo systemctl enable --now cm5-px4-oled.service

Defaults match the requested I2C-1 / 400 kHz / 0x3C and /dev/ttyAMA0 / 921600.
Override with OLED_BUS, PX4_UART, PX4_BAUD, OLED_AUTO_CYCLE, OLED_SOURCE,
and DRONEBRIDGE_API environment vars. The source may be `uart` or `bridge`.

Hardware note for the currently inspected CM5: the OLED answered on I2C-3
(GPIO22/23), while /dev/ttyAMA0 was absent and DroneBridge currently owns
/dev/ttyAMA2 at 1500000 baud. CLI defaults remain I2C-1 and ttyAMA0 as requested;
the companion systemd unit is instead preconfigured for this host's I2C-3 and
the existing DroneBridge API. This avoids opening the UART twice. Set
OLED_SOURCE=uart only after wiring/configuring a separate UART device.
"""

from __future__ import annotations

import argparse
import json
import logging
import math
import os
import re
import signal
import socket
import subprocess
import threading
import time
import urllib.error
import urllib.request
from collections import deque
from dataclasses import dataclass
from pathlib import Path
from typing import Any

from PIL import Image, ImageDraw

WIDTH = 128
HEIGHT = 64
I2C_ADDRESS = 0x3C
I2C_BUS = 1
I2C_HZ = 400_000
UART_DEVICE = "/dev/ttyAMA0"
UART_BAUD = 921_600
REFRESH_HZ = 10
LINK_TIMEOUT_S = 2.0

LOG = logging.getLogger("cm5-px4-oled")

# Generic 5x7 pixel glyphs. Each row is exactly five monochrome pixels.
FONT_5X7: dict[str, tuple[str, ...]] = {
    " ": ("00000",) * 7,
    "A": ("01110", "10001", "10001", "11111", "10001", "10001", "10001"),
    "B": ("11110", "10001", "10001", "11110", "10001", "10001", "11110"),
    "C": ("01111", "10000", "10000", "10000", "10000", "10000", "01111"),
    "D": ("11110", "10001", "10001", "10001", "10001", "10001", "11110"),
    "E": ("11111", "10000", "10000", "11110", "10000", "10000", "11111"),
    "F": ("11111", "10000", "10000", "11110", "10000", "10000", "10000"),
    "G": ("01111", "10000", "10000", "10111", "10001", "10001", "01111"),
    "H": ("10001", "10001", "10001", "11111", "10001", "10001", "10001"),
    "I": ("11111", "00100", "00100", "00100", "00100", "00100", "11111"),
    "J": ("00111", "00010", "00010", "00010", "10010", "10010", "01100"),
    "K": ("10001", "10010", "10100", "11000", "10100", "10010", "10001"),
    "L": ("10000", "10000", "10000", "10000", "10000", "10000", "11111"),
    "M": ("10001", "11011", "10101", "10101", "10001", "10001", "10001"),
    "N": ("10001", "11001", "10101", "10011", "10001", "10001", "10001"),
    "O": ("01110", "10001", "10001", "10001", "10001", "10001", "01110"),
    "P": ("11110", "10001", "10001", "11110", "10000", "10000", "10000"),
    "Q": ("01110", "10001", "10001", "10001", "10101", "10010", "01101"),
    "R": ("11110", "10001", "10001", "11110", "10100", "10010", "10001"),
    "S": ("01111", "10000", "10000", "01110", "00001", "00001", "11110"),
    "T": ("11111", "00100", "00100", "00100", "00100", "00100", "00100"),
    "U": ("10001", "10001", "10001", "10001", "10001", "10001", "01110"),
    "V": ("10001", "10001", "10001", "10001", "10001", "01010", "00100"),
    "W": ("10001", "10001", "10001", "10101", "10101", "10101", "01010"),
    "X": ("10001", "10001", "01010", "00100", "01010", "10001", "10001"),
    "Y": ("10001", "10001", "01010", "00100", "00100", "00100", "00100"),
    "Z": ("11111", "00001", "00010", "00100", "01000", "10000", "11111"),
    "0": ("01110", "10001", "10011", "10101", "11001", "10001", "01110"),
    "1": ("00100", "01100", "00100", "00100", "00100", "00100", "01110"),
    "2": ("01110", "10001", "00001", "00010", "00100", "01000", "11111"),
    "3": ("11110", "00001", "00001", "01110", "00001", "00001", "11110"),
    "4": ("00010", "00110", "01010", "10010", "11111", "00010", "00010"),
    "5": ("11111", "10000", "10000", "11110", "00001", "00001", "11110"),
    "6": ("01110", "10000", "10000", "11110", "10001", "10001", "01110"),
    "7": ("11111", "00001", "00010", "00100", "01000", "01000", "01000"),
    "8": ("01110", "10001", "10001", "01110", "10001", "10001", "01110"),
    "9": ("01110", "10001", "10001", "01111", "00001", "00001", "01110"),
    ".": ("00000", "00000", "00000", "00000", "00000", "00110", "00110"),
    ",": ("00000", "00000", "00000", "00000", "00110", "00100", "01000"),
    ":": ("00000", "00110", "00110", "00000", "00110", "00110", "00000"),
    "!": ("00100", "00100", "00100", "00100", "00100", "00000", "00100"),
    "?": ("01110", "10001", "00001", "00010", "00100", "00000", "00100"),
    "%": ("11001", "11010", "00100", "01000", "10110", "00110", "00000"),
    "/": ("00001", "00010", "00010", "00100", "01000", "01000", "10000"),
    "-": ("00000", "00000", "00000", "11111", "00000", "00000", "00000"),
    "+": ("00000", "00100", "00100", "11111", "00100", "00100", "00000"),
    "*": ("00000", "10101", "01110", "11111", "01110", "10101", "00000"),
    "=": ("00000", "11111", "00000", "11111", "00000", "00000", "00000"),
    "_": ("00000", "00000", "00000", "00000", "00000", "00000", "11111"),
    "<": ("00010", "00100", "01000", "10000", "01000", "00100", "00010"),
    ">": ("01000", "00100", "00010", "00001", "00010", "00100", "01000"),
    "°": ("01100", "10010", "10010", "01100", "00000", "00000", "00000"),
}

# Hard monochrome 3x5 glyphs derived by nearest-neighbour sampling of 5x7.
# This keeps the small font crisp and gives it an exact 3x5 pixel footprint.
FONT_3X5: dict[str, tuple[str, ...]] = {
    char: tuple("".join(FONT_5X7[char][row][col] for col in (0, 2, 4)) for row in (0, 1, 3, 5, 6))
    for char in FONT_5X7
}


@dataclass
class RuntimeState:
    # PX4 telemetry
    link: bool = False
    mode: str = "----"
    armed: bool | None = None
    voltage_v: float | None = None
    battery_pct: int | None = None
    altitude_m: float | None = None
    satellites: int | None = None
    ekf_ok: bool = False
    mav_hz: int = 0

    # CM5 system telemetry
    cpu_total: int = 0
    cpu_cores: tuple[int, int, int, int] = (0, 0, 0, 0)
    temperature_c: int = 0
    fan_pct: int | None = None
    ram_used_gb: float = 0.0
    ram_total_gb: float = 0.0
    disk_pct: int = 0
    ip_address: str = ""
    wifi_ip: str = "--"
    four_g_info: str = "--"
    vpn_info: str = "--"
    px4_ip: str = "--"
    network_uplink: str = "--"
    uplink_signal_dbm: int | None = None
    uptime_s: int = 0
    undervoltage: bool = False
    throttled: bool = False
    dds_ok: bool = False


class SharedState:
    """Lock-protected value map shared by the independent reader threads."""

    def __init__(self) -> None:
        self._lock = threading.Lock()
        self._values = RuntimeState()

    def update(self, **values: Any) -> None:
        with self._lock:
            for name, value in values.items():
                setattr(self._values, name, value)

    def snapshot(self) -> RuntimeState:
        with self._lock:
            from dataclasses import replace
            return replace(self._values)


class SystemReader(threading.Thread):
    def __init__(self, state: SharedState, stop: threading.Event, interval: float = 0.75) -> None:
        super().__init__(name="cm5-metrics", daemon=True)
        self.state = state
        self.stop = stop
        self.interval = interval
        self._boot_time: float | None = None
        self._throttle_check = 0.0
        self._throttle_flags = 0
        self._dds_check = 0.0
        self._dds_ok = False

    @staticmethod
    def _temperature() -> int:
        try:
            raw = Path("/sys/class/thermal/thermal_zone0/temp").read_text().strip()
            return int(int(raw) / 1000)
        except (OSError, ValueError):
            return 0

    @staticmethod
    def _fan_percent() -> int | None:
        for hwmon in Path("/sys/class/hwmon").glob("hwmon*"):
            for pwm in hwmon.glob("pwm[1-9]"):
                try:
                    value = int(pwm.read_text().strip())
                    max_path = pwm.with_name(pwm.name + "_max")
                    maximum = int(max_path.read_text().strip()) if max_path.exists() else 255
                    if maximum > 0:
                        return max(0, min(100, round(value * 100 / maximum)))
                except (OSError, ValueError):
                    continue
            for fan in hwmon.glob("fan[1-9]_input"):
                target = fan.with_name(fan.name.replace("_input", "_target"))
                try:
                    rpm = int(fan.read_text().strip())
                    if target.exists():
                        target_rpm = int(target.read_text().strip())
                        if target_rpm > 0:
                            return max(0, min(100, round(rpm * 100 / target_rpm)))
                except (OSError, ValueError):
                    continue
        return None

    @staticmethod
    def _ip_address() -> str:
        # UDP connect selects the default route without sending an application packet.
        try:
            with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
                sock.settimeout(0.25)
                sock.connect(("192.0.2.1", 9))
                addr = sock.getsockname()[0]
                if addr and not addr.startswith("127."):
                    return addr
        except OSError:
            pass
        try:
            import psutil
            for name, entries in psutil.net_if_addrs().items():
                if name == "lo" or name.startswith(("docker", "br-", "veth")):
                    continue
                for item in entries:
                    if item.family == socket.AF_INET and not item.address.startswith("127."):
                        return item.address
        except Exception:
            pass
        return ""

    @staticmethod
    def _read_throttle_flags() -> int:
        try:
            result = subprocess.run(
                ["vcgencmd", "get_throttled"], capture_output=True, text=True, timeout=1.0, check=False
            )
            value = result.stdout.strip().split("=", 1)[-1]
            return int(value, 16) if result.returncode == 0 else 0
        except (OSError, subprocess.SubprocessError, ValueError):
            return 0

    @staticmethod
    def _dds_running() -> bool:
        try:
            import psutil
            for proc in psutil.process_iter(["name", "cmdline"]):
                try:
                    name = (proc.info.get("name") or "").lower()
                    cmdline = " ".join(proc.info.get("cmdline") or []).lower()
                    if "microxrceagent" in name or "microxrceagent" in cmdline:
                        return True
                except (psutil.NoSuchProcess, psutil.AccessDenied, psutil.ZombieProcess):
                    continue
        except Exception:
            pass
        return False

    def run(self) -> None:
        try:
            import psutil
        except ImportError:
            LOG.exception("psutil missing; install dependencies from the module docstring")
            return

        self._boot_time = psutil.boot_time()

        while not self.stop.is_set():
            try:
                per_cpu = psutil.cpu_percent(interval=None, percpu=True)
                cores = tuple(int(round(v)) for v in (per_cpu + [0, 0, 0, 0])[:4])
                ram = psutil.virtual_memory()
                disk = psutil.disk_usage("/")
                now = time.monotonic()
                if now - self._throttle_check >= 2.0:
                    self._throttle_flags = self._read_throttle_flags()
                    self._throttle_check = now
                if now - self._dds_check >= 2.0:
                    self._dds_ok = self._dds_running()
                    self._dds_check = now
                flags = self._throttle_flags
                self.state.update(
                    cpu_total=int(round(psutil.cpu_percent(interval=None))),
                    cpu_cores=cores,
                    temperature_c=self._temperature(),
                    fan_pct=self._fan_percent(),
                    ram_used_gb=round(ram.used / (1024 ** 3), 1),
                    ram_total_gb=round(ram.total / (1024 ** 3), 1),
                    disk_pct=int(round(disk.percent)),
                    ip_address=self._ip_address(),
                    uptime_s=max(0, int(time.time() - (self._boot_time or time.time()))),
                    undervoltage=bool(flags & (1 << 0)),
                    throttled=bool(flags & ((1 << 2) | (1 << 3))),
                    dds_ok=self._dds_ok,
                )
            except Exception:
                LOG.exception("CM5 metrics update failed")
            self.stop.wait(self.interval)


def _short_mode(name: str) -> str:
    value = name.upper().replace("PX4_", "").replace("AUTO.", "AUTO_")
    table = {
        "OFFBOARD": "OFFB", "OFFB": "OFFB",
        "HOLD": "HOLD", "AUTO_LOITER": "HOLD", "LOITER": "HOLD",
        "POSCTL": "POSC", "POSC": "POSC", "POSITION": "POSC",
        "MANUAL": "MANU", "MANU": "MANU", "STABILIZED": "STAB", "STAB": "STAB",
        "AUTO_MISSION": "MISS", "MISSION": "MISS", "AUTO_RTL": "RTL ", "RTL": "RTL ",
        "AUTO_LAND": "LAND", "LAND": "LAND",
    }
    return table.get(value, value[:4].ljust(4))


class MavlinkReader(threading.Thread):
    def __init__(self, state: SharedState, stop: threading.Event, port: str, baud: int) -> None:
        super().__init__(name="px4-mavlink", daemon=True)
        self.state = state
        self.stop = stop
        self.port = port
        self.baud = baud
        self._packets: deque[float] = deque()
        self._last_heartbeat = 0.0
        self._voltage: float | None = None
        self._battery: int | None = None
        self._altitude: float | None = None
        self._satellites: int | None = None
        self._ekf_ok = False
        self._mode = "----"
        self._armed = False

    def _handle(self, msg: Any, now: float, mavutil: Any) -> None:
        kind = msg.get_type()
        if kind == "BAD_DATA":
            return
        self._packets.append(now)
        while self._packets and now - self._packets[0] > 1.0:
            self._packets.popleft()

        if kind == "HEARTBEAT":
            self._last_heartbeat = now
            self._mode = _short_mode(mavutil.mode_string_v10(msg))
            armed_flag = getattr(mavutil.mavlink, "MAV_MODE_FLAG_SAFETY_ARMED", 128)
            self._armed = bool(msg.base_mode & armed_flag)
        elif kind == "SYS_STATUS":
            mv = int(getattr(msg, "voltage_battery", 0) or 0)
            raw_remaining = getattr(msg, "battery_remaining", -1)
            remaining = int(raw_remaining) if raw_remaining is not None else -1
            if 0 < mv < 0xFFFF:
                self._voltage = mv / 1000.0
            if 0 <= remaining <= 100:
                self._battery = remaining
        elif kind == "BATTERY_STATUS":
            values = []
            for value in (getattr(msg, "voltages", []) or []):
                try:
                    mv = int(value)
                    if 0 < mv < 0xFFFF:
                        values.append(mv)
                except (TypeError, ValueError):
                    continue
            if values:
                self._voltage = sum(values) / 1000.0
            raw_remaining = getattr(msg, "battery_remaining", -1)
            remaining = int(raw_remaining) if raw_remaining is not None else -1
            if 0 <= remaining <= 100:
                self._battery = remaining
        elif kind == "GLOBAL_POSITION_INT":
            raw = int(getattr(msg, "relative_alt", 0))
            self._altitude = raw / 1000.0
        elif kind in ("GPS_RAW_INT", "GPS2_RAW"):
            visible = int(getattr(msg, "satellites_visible", 255))
            if visible != 255:
                self._satellites = visible
        elif kind in ("ESTIMATOR_STATUS", "EKF_STATUS_REPORT"):
            flags = int(getattr(msg, "flags", 0))
            attitude = bool(flags & (1 << 0))
            velocity = bool(flags & (1 << 1))
            healthy = attitude and velocity
            for field in ("vel_ratio", "pos_horiz_ratio", "pos_vert_ratio"):
                ratio = getattr(msg, field, None)
                if ratio is not None and math.isfinite(float(ratio)) and float(ratio) > 1.0:
                    healthy = False
            self._ekf_ok = healthy

    def run(self) -> None:
        try:
            from pymavlink import mavutil
        except ImportError:
            LOG.exception("pymavlink missing; install dependencies from the module docstring")
            return

        while not self.stop.is_set():
            connection = None
            try:
                LOG.info("Connecting MAVLink UART %s at %d baud", self.port, self.baud)
                connection = mavutil.mavlink_connection(self.port, baud=self.baud, autoreconnect=True)
                while not self.stop.is_set():
                    msg = connection.recv_match(blocking=True, timeout=0.25)
                    now = time.monotonic()
                    if msg is not None:
                        self._handle(msg, now, mavutil)
                    connected = self._last_heartbeat > 0 and now - self._last_heartbeat <= LINK_TIMEOUT_S
                    while self._packets and now - self._packets[0] > 1.0:
                        self._packets.popleft()
                    self.state.update(
                        link=connected,
                        mode=self._mode if connected else "----",
                        armed=self._armed if connected else False,
                        voltage_v=self._voltage,
                        battery_pct=self._battery,
                        altitude_m=self._altitude,
                        satellites=self._satellites,
                        ekf_ok=self._ekf_ok if connected else False,
                        mav_hz=min(99, len(self._packets)) if connected else 0,
                    )
            except Exception:
                LOG.exception("MAVLink UART disconnected; retrying")
            finally:
                if connection is not None:
                    try:
                        connection.close()
                    except Exception:
                        pass
                self.state.update(link=False, mode="----", armed=False, mav_hz=0)
            self.stop.wait(1.0)


class BridgeReader(threading.Thread):
    """Read only telemetry already collected by DroneBridge; never opens its UART."""

    def __init__(self, state: SharedState, stop: threading.Event, api_base: str,
                 interval: float = 0.5) -> None:
        super().__init__(name="dronebridge-api", daemon=True)
        self.state = state
        self.stop = stop
        self.api_base = api_base.rstrip("/")
        self.interval = interval

    def _get_json(self, path: str) -> dict[str, Any] | None:
        try:
            req = urllib.request.Request(
                self.api_base + path,
                headers={"Accept": "application/json", "Cache-Control": "no-cache"},
            )
            with urllib.request.urlopen(req, timeout=1.0) as response:
                return json.loads(response.read().decode("utf-8"))
        except (urllib.error.URLError, TimeoutError, OSError, json.JSONDecodeError):
            return None

    @staticmethod
    def _number(data: dict[str, Any], key: str) -> float | None:
        try:
            value = data.get(key)
            if value is None:
                return None
            number = float(value)
            return number if math.isfinite(number) else None
        except (TypeError, ValueError):
            return None

    @staticmethod
    def _vpn_ip() -> str:
        """Return an address only for an active VPN interface."""
        try:
            import psutil
            addresses = psutil.net_if_addrs()
            stats = psutil.net_if_stats()
            names = ("tailscale0", "wg0", "wireguard0", "tun0", "tap0")
            for name in names:
                if name not in addresses or not stats.get(name) or not stats[name].isup:
                    continue
                for address in addresses[name]:
                    if address.family == socket.AF_INET and not address.address.startswith(("127.", "169.254.")):
                        return address.address
        except Exception:
            LOG.debug("Could not inspect local VPN interfaces", exc_info=True)
        return ""

    def _network_fields(self, network: dict[str, Any] | None) -> dict[str, Any]:
        if not network:
            return {
                "wifi_ip": "--", "four_g_info": "--", "vpn_info": "--",
                "px4_ip": "--", "network_uplink": "--", "uplink_signal_dbm": None,
            }

        wifi = network.get("wifi") or {}
        four_g = network.get("4g") or network.get("cellular") or {}
        ethernet = network.get("ethernet") or (network.get("planes") or {}).get("eth_pixhawk") or {}
        wifi_status = str(wifi.get("status", "")).lower()
        wifi_online = bool(wifi.get("online")) or wifi_status in {"connected", "available"}
        four_g_status = str(four_g.get("status", "")).lower()
        four_g_online = bool(four_g.get("online")) or four_g_status in {"connected", "available"}

        wifi_ip = str(wifi.get("ip") or network.get("physical_egress_ip") or "--") if wifi_online else "NO LINK"
        four_g_ip = str(four_g.get("ip") or "") if four_g_online else ""
        if not four_g_ip and four_g_online:
            four_g_ip = "CONNECTED"

        tailscale = network.get("tailscale") or {}
        vpn_ip = ""
        if tailscale.get("online"):
            vpn_ip = str(tailscale.get("ip") or "")
        vpn_ip = vpn_ip or self._vpn_ip()

        uplink = str(network.get("network_type") or network.get("physical_egress_iface") or "--")
        signal = self._number(network, "cloud_signal_dbm")
        if signal is None:
            signal = self._number(wifi, "signal_dbm") if uplink.lower() in {"wifi", "wlan0"} else None
        try:
            signal_value = int(round(signal)) if signal is not None else None
        except (TypeError, ValueError):
            signal_value = None

        px4_ip = str(ethernet.get("ip") or "NO LINK")
        return {
            "wifi_ip": wifi_ip,
            "four_g_info": four_g_ip or "NO LINK",
            "vpn_info": vpn_ip or "OFF",
            "px4_ip": px4_ip,
            "network_uplink": uplink,
            "uplink_signal_dbm": signal_value,
        }

    def run(self) -> None:
        while not self.stop.is_set():
            status = self._get_json("/api/status")
            preflight = self._get_json("/api/preflight")
            network = self._get_json("/api/network/status")
            self.state.update(**self._network_fields(network))
            if status is None:
                self.state.update(link=False, mode="----", armed=None, mav_hz=0)
                self.stop.wait(self.interval)
                continue

            vpn_state = str(status.get("vpn_state") or "").upper()
            vpn_ip = str(status.get("vpn_ip") or "")
            if vpn_state:
                vpn_info = f"{vpn_state} {vpn_ip}".strip() if vpn_ip else vpn_state
                self.state.update(vpn_info=vpn_info)

            host = status.get("host") or {}
            fan_value = self._number(host, "fan_pwm_pct") if isinstance(host, dict) else None
            if fan_value is not None:
                self.state.update(fan_pct=max(0, min(100, int(round(fan_value)))))

            checks = {
                str(item.get("id")): str(item.get("state", "unknown"))
                for item in (preflight or {}).get("checks", [])
                if isinstance(item, dict)
            }
            diagnostics = status.get("mavlink_diagnostics") or {}
            hb_age = self._number(status, "px4_link_hb_age_ms")
            link = bool(status.get("pixhawk_connected"))
            if hb_age is not None and hb_age > LINK_TIMEOUT_S * 1000:
                link = False

            telemetry_valid = bool(status.get("telemetry_valid"))
            mode_name = str((preflight or {}).get("mode") or status.get("flight_mode") or "")
            armed_raw = (preflight or {}).get("armed")
            armed = armed_raw if isinstance(armed_raw, bool) else None

            battery = None
            battery_value = self._number(status, "battery_pct")
            battery_state = checks.get("battery")
            battery_detail = next(
                (str(item.get("detail", "")) for item in (preflight or {}).get("checks", [])
                 if isinstance(item, dict) and item.get("id") == "battery"),
                "",
            )
            battery_percent = re.search(r"\b(\d{1,3})\s*%", battery_detail)
            battery_voltage = re.search(r"\b(\d+(?:\.\d+)?)\s*V\b", battery_detail, re.IGNORECASE)
            if battery_percent and battery_state and battery_state.lower() not in {
                "unknown", "unavailable", "missing", "not_available"
            }:
                battery = max(0, min(100, int(battery_percent.group(1))))
            if battery_state is not None and battery_state.lower() not in {
                "unknown", "unavailable", "missing", "not_available"
            } and battery is None and battery_value is not None and battery_value > 0:
                battery = max(0, min(100, int(round(battery_value))))
            voltage = float(battery_voltage.group(1)) if battery_voltage else None

            gps_streaming = bool(diagnostics.get("px4_gps_streaming"))
            satellites = None
            if gps_streaming:
                raw_sats = diagnostics.get("gps_satellites", status.get("satellites"))
                try:
                    satellites = max(0, min(99, int(raw_sats)))
                except (TypeError, ValueError):
                    pass

            hz = self._number(status, "mavlink_uplink_msg_per_sec")
            if hz is None:
                hz = self._number(status, "udp_msg_per_sec")

            self.state.update(
                link=link,
                mode=_short_mode(mode_name) if link else "----",
                armed=armed if link else None,
                voltage_v=voltage,
                battery_pct=battery if link else None,
                altitude_m=self._number(status, "altitude_m") if link and telemetry_valid else None,
                satellites=satellites if link else None,
                ekf_ok=checks.get("ekf") == "ok" if link else False,
                # Existing API rate is UDP MAVLink packets/s, an approximation of stream Hz.
                mav_hz=max(0, min(99, int(round(hz or 0)))) if link else 0,
            )
            self.stop.wait(self.interval)


def _pixel_text(draw: ImageDraw.ImageDraw, text: str, x: int, y: int, *, small: bool = False,
                scale: int = 1, fill: int = 1) -> int:
    font = FONT_3X5 if small else FONT_5X7
    rows = 5 if small else 7
    glyph_width = 3 if small else 5
    step = (4 if small else 6) * scale
    cursor = x
    for char in str(text).upper():
        glyph = font.get(char, font.get("?"))
        for ry in range(rows):
            for rx in range(glyph_width):
                if glyph[ry][rx] == "1":
                    x0, y0 = cursor + rx * scale, y + ry * scale
                    draw.rectangle((x0, y0, x0 + scale - 1, y0 + scale - 1), fill=fill)
        cursor += step
    return cursor - x - (scale if text else 0)


def _right_text(draw: ImageDraw.ImageDraw, text: str, right: int, y: int, *, small: bool = False, fill: int = 1) -> None:
    step = 4 if small else 6
    width = max(0, len(text) * step - 1)
    _pixel_text(draw, text, right - width + 1, y, small=small, fill=fill)


def _center_text(draw: ImageDraw.ImageDraw, text: str, left: int, right: int, y: int,
                 *, small: bool = False, fill: int = 1) -> None:
    step = 4 if small else 6
    width = max(0, len(text) * step - 1)
    _pixel_text(draw, text, left + max(0, (right - left + 1 - width) // 2), y,
                small=small, fill=fill)


def _inverted_label(draw: ImageDraw.ImageDraw, text: str, box: tuple[int, int, int, int], *, small: bool) -> None:
    x0, y0, x1, y1 = box
    draw.rectangle(box, fill=1)
    step = 4 if small else 6
    width = len(text) * step - 1
    _center_text(draw, text, x0 + 1, x1 - 1, y0 + max(0, (y1 - y0 - (4 if small else 6)) // 2),
                 small=small, fill=0)


def _dotted_vertical(draw: ImageDraw.ImageDraw, x: int, y0: int, y1: int) -> None:
    for y in range(y0, y1 + 1, 3):
        draw.point((x, y), fill=1)


def _header(draw: ImageDraw.ImageDraw, title: str, page: int) -> None:
    _pixel_text(draw, title, 2, 4)
    _right_text(draw, f"{page}/2", 126, 4, small=True)
    draw.line((0, 14, 127, 14), fill=1)


def _satellite_icon(draw: ImageDraw.ImageDraw, x: int, y: int) -> None:
    # 7x7 pixel satellite: diagonal body, solar panels and short antenna.
    draw.rectangle((x + 2, y + 2, x + 4, y + 4), fill=1)
    draw.line((x + 1, y + 1, x + 5, y + 5), fill=1)
    draw.line((x + 0, y + 0, x + 2, y + 0), fill=1)
    draw.line((x + 0, y + 0, x + 0, y + 2), fill=1)
    draw.line((x + 5, y + 5, x + 6, y + 6), fill=1)
    draw.point((x + 6, y + 4), fill=1)


def _battery_icon(draw: ImageDraw.ImageDraw, x: int, y: int, pct: int | None, blink: bool) -> None:
    if pct is not None and pct < 20 and not blink:
        return
    draw.rectangle((x, y + 1, x + 12, y + 7), outline=1)
    draw.rectangle((x + 13, y + 3, x + 14, y + 5), fill=1)
    if pct is not None and (pct >= 20 or blink):
        fill_width = max(0, min(10, round(10 * pct / 100)))
        if fill_width:
            draw.rectangle((x + 2, y + 3, x + 1 + fill_width, y + 5), fill=1)


def _thermometer_icon(draw: ImageDraw.ImageDraw, x: int, y: int) -> None:
    draw.rectangle((x + 1, y, x + 3, y + 4), outline=1)
    draw.line((x + 2, y + 2, x + 2, y + 5), fill=1)
    draw.point((x + 2, y + 6), fill=1)


def _chip_icon(draw: ImageDraw.ImageDraw, x: int, y: int) -> None:
    draw.rectangle((x + 1, y + 1, x + 5, y + 5), outline=1)
    draw.point((x + 3, y + 3), fill=1)
    for i in range(2, 6, 2):
        draw.line((x + i, y, x + i, y + 1), fill=1)
        draw.line((x + i, y + 5, x + i, y + 6), fill=1)
        draw.line((x, y + i, x + 1, y + i), fill=1)
        draw.line((x + 5, y + i, x + 6, y + i), fill=1)


def _progress(draw: ImageDraw.ImageDraw, x: int, y: int, width: int, height: int, pct: int) -> None:
    draw.rectangle((x, y, x + width - 1, y + height - 1), outline=1)
    inner = max(0, min(width - 2, round((width - 2) * max(0, min(100, pct)) / 100)))
    if inner:
        draw.rectangle((x + 1, y + 1, x + inner, y + height - 2), fill=1)


def _page_indicator(draw: ImageDraw.ImageDraw, page: int) -> None:
    segments = ((51, 69), (76, 94))
    selected = segments[page]
    draw.rectangle((selected[0], 62, selected[1], 63), fill=1)
    other = segments[1 - page]
    for x in range(other[0], other[1] + 1, 3):
        draw.point((x, 62), fill=1)


def render_screen_1(s: RuntimeState, blink: bool, page: int = 0) -> Image.Image:
    image = Image.new("1", (WIDTH, HEIGHT), 0)
    d = ImageDraw.Draw(image)

    # Yellow band is a fixed physical region on the two-colour OLED module.
    mode = s.mode if s.link else "----"
    _inverted_label(d, mode[:4].ljust(4), (1, 2, 27, 12), small=False)
    if s.link and s.armed is True:
        d.rectangle((31, 2, 53, 12), outline=1)
        _center_text(d, "ARM", 32, 52, 4)
    elif s.link and s.armed is False:
        _pixel_text(d, "DIS", 34, 4)
    else:
        _pixel_text(d, "--", 34, 4)

    _satellite_icon(d, 58, 4)
    sat = f"{s.satellites:02d}" if s.link and s.satellites is not None else "--"
    _pixel_text(d, sat, 67, 4, small=True)
    _battery_icon(d, 91, 4, s.battery_pct, blink=((time.monotonic() % 1.0) < 0.5))
    _right_text(d, f"{s.battery_pct}%" if s.link and s.battery_pct is not None else "--%", 127, 4)
    d.line((0, 14, 127, 14), fill=1)

    _dotted_vertical(d, 64, 17, 59)
    _pixel_text(d, "PX4", 2, 18, small=True)
    if s.link and s.ekf_ok:
        _pixel_text(d, "EKF OK", 34, 18, small=True)
    else:
        _inverted_label(d, "!EKF!", (34, 17, 62, 24), small=True)

    voltage = f"{s.voltage_v:.1f}" if s.link and s.voltage_v is not None else "--.-"
    _pixel_text(d, voltage, 2, 26, scale=2)
    _pixel_text(d, "V", 51, 33)

    _inverted_label(d, "RALT", (1, 42, 29, 51), small=False)
    alt = f"{s.altitude_m:.1f}M" if s.link and s.altitude_m is not None else "--.-M"
    _right_text(d, alt, 61, 43)
    _inverted_label(d, "MAV", (1, 51, 23, 60), small=False)
    if not s.link or s.mav_hz <= 0:
        _inverted_label(d, "LOST", (32, 51, 62, 60), small=False)
    else:
        hz = f"{s.mav_hz:02d}/S"
        _right_text(d, ("*" if blink else "") + hz, 61, 52)

    _pixel_text(d, "CM5", 68, 18, small=True)
    if s.dds_ok:
        _right_text(d, "DDS OK", 126, 18, small=True)
    else:
        _inverted_label(d, "NO DDS", (98, 17, 127, 24), small=True)

    _pixel_text(d, "CPU", 68, 26)
    _right_text(d, f"{s.cpu_total}%", 126, 26)
    _progress(d, 68, 35, 59, 5, s.cpu_total)

    _thermometer_icon(d, 68, 43)
    temp = f"{s.temperature_c}°C" if s.temperature_c else "--°C"
    if s.temperature_c >= 75:
        _inverted_label(d, temp, (75, 42, 99, 51), small=False)
    else:
        _pixel_text(d, temp, 75, 43)
    fan = "THR!" if s.throttled else (f"FAN{s.fan_pct}%" if s.fan_pct is not None else "FAN--%")
    _right_text(d, fan, 126, 43, small=True)

    _pixel_text(d, "RAM", 68, 52, small=True)
    ram = f"{s.ram_used_gb:.1f}/{s.ram_total_gb:.0f}G" if s.ram_total_gb else "--/--G"
    _right_text(d, ram, 126, 52, small=True)
    _page_indicator(d, page)
    return image


def render_screen_2(s: RuntimeState, page: int = 1) -> Image.Image:
    image = Image.new("1", (WIDTH, HEIGHT), 0)
    d = ImageDraw.Draw(image)
    _pixel_text(d, "NETWORK", 2, 4)
    uplink = s.network_uplink.upper() if s.network_uplink else "--"
    signal = f"{s.uplink_signal_dbm}DBM" if s.uplink_signal_dbm is not None else ""
    _right_text(d, f"{uplink} {signal}".strip(), 127, 5, small=True)
    d.line((0, 14, 127, 14), fill=1)

    rows = (
        ("WIFI", s.wifi_ip or "--"),
        ("4G", s.four_g_info or "--"),
        ("VPN", s.vpn_info or "--"),
        ("PX4", s.px4_ip or "--"),
    )
    for index, (label, value) in enumerate(rows):
        y = 18 + index * 11
        _inverted_label(d, label, (1, y - 1, 30, y + 9), small=False)
        # IPv4 addresses are at most 15 chars and fit in the remaining 93 px.
        _pixel_text(d, value[:15], 35, y, small=False)

    _page_indicator(d, page)
    return image


class PageSelector:
    def __init__(self) -> None:
        self._lock = threading.Lock()
        self._page = 0

    def get(self) -> int:
        with self._lock:
            return self._page

    def cycle(self) -> None:
        with self._lock:
            self._page = 1 - self._page


def _make_device(bus: int, address: int, frequency: int) -> Any:
    from luma.core.interface.serial import i2c
    from luma.oled.device import ssd1306

    # luma.core's I2C adapter does not expose a bus_speed_hz argument; Linux
    # configures the clock through dtparam=i2c_arm_baudrate in config.txt.
    if frequency != 400_000:
        LOG.warning("I2C speed is configured by the OS/device tree, not luma.core")
    serial = i2c(port=bus, address=address)
    return ssd1306(serial, width=WIDTH, height=HEIGHT, rotate=0)


def main() -> int:
    parser = argparse.ArgumentParser(description="CM5 + PX4 SSD1306 128x64")
    parser.add_argument("--bus", type=int, default=int(os.getenv("OLED_BUS", I2C_BUS)))
    parser.add_argument(
        "--address",
        type=lambda value: int(value, 0),
        default=int(os.getenv("OLED_ADDRESS", hex(I2C_ADDRESS)), 0),
    )
    parser.add_argument("--i2c-hz", type=int, default=int(os.getenv("OLED_I2C_HZ", I2C_HZ)))
    parser.add_argument("--source", choices=("uart", "bridge"), default=os.getenv("OLED_SOURCE", "uart"))
    parser.add_argument("--api-base", default=os.getenv("DRONEBRIDGE_API", "http://127.0.0.1:8080"))
    parser.add_argument("--uart", default=os.getenv("PX4_UART", UART_DEVICE))
    parser.add_argument("--baud", type=int, default=int(os.getenv("PX4_BAUD", UART_BAUD)))
    parser.add_argument("--gpio", type=int, default=17)
    parser.add_argument("--auto-cycle", type=float, default=float(os.getenv("OLED_AUTO_CYCLE", "0")))
    parser.add_argument("--refresh-hz", type=float, default=REFRESH_HZ)
    parser.add_argument("--log-level", default=os.getenv("LOG_LEVEL", "INFO"))
    args = parser.parse_args()

    logging.basicConfig(level=getattr(logging, args.log_level.upper(), logging.INFO),
                        format="%(asctime)s %(levelname)s %(threadName)s: %(message)s")
    stop = threading.Event()
    state = SharedState()
    selector = PageSelector()
    system_reader = SystemReader(state, stop)
    telemetry_reader: threading.Thread
    if args.source == "bridge":
        telemetry_reader = BridgeReader(state, stop, args.api_base)
    else:
        telemetry_reader = MavlinkReader(state, stop, args.uart, args.baud)
    system_reader.start()
    telemetry_reader.start()

    button = None
    try:
        from gpiozero import Button
        button = Button(args.gpio, pull_up=True, bounce_time=0.150)
        button.when_pressed = selector.cycle
        LOG.info("Page button ready on GPIO%d", args.gpio)
    except Exception as exc:
        LOG.warning("GPIO button unavailable (%s); use --auto-cycle to change pages", exc)

    device = None
    try:
        device = _make_device(args.bus, args.address, args.i2c_hz)
        device.clear()
        LOG.info("SSD1306 ready: bus=%d address=0x%02X i2c=%dHz", args.bus, args.address, args.i2c_hz)
    except Exception:
        LOG.exception("Cannot open SSD1306 (bus=%d, address=0x%02X)", args.bus, args.address)
        stop.set()
        if button is not None:
            button.close()
        return 2

    def request_stop(*_args: Any) -> None:
        stop.set()

    signal.signal(signal.SIGINT, request_stop)
    signal.signal(signal.SIGTERM, request_stop)
    interval = 1.0 / max(1.0, args.refresh_hz)
    next_cycle = time.monotonic() + args.auto_cycle if args.auto_cycle > 0 else math.inf

    try:
        while not stop.is_set():
            now = time.monotonic()
            if args.auto_cycle > 0 and now >= next_cycle:
                selector.cycle()
                next_cycle = now + args.auto_cycle
            snap = state.snapshot()
            page = selector.get()
            image = render_screen_1(snap, blink=bool(int(now * 2) % 2), page=page) if page == 0 else render_screen_2(snap, page=page)
            device.display(image)
            stop.wait(interval)
    except Exception:
        LOG.exception("OLED update failed")
        return 3
    finally:
        stop.set()
        if button is not None:
            button.close()
        try:
            device.clear()
            device.cleanup()
        except Exception:
            LOG.exception("OLED cleanup failed")
        system_reader.join(timeout=2.0)
        telemetry_reader.join(timeout=2.0)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
