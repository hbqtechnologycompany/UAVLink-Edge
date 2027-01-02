"""Run a local P4 bench soak with live, per-hour, and UART evidence."""
import argparse
import collections
import csv
import ctypes
import datetime as dt
import http.client
import json
import os
from pathlib import Path
import re
import socket
import threading
import time

import serial


def timestamp():
    return dt.datetime.now().astimezone().isoformat(timespec="milliseconds")


def write_json(path, obj):
    tmp = path.with_suffix(".tmp")
    tmp.write_text(json.dumps(obj, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    tmp.replace(path)


class Bench:
    def __init__(self, args):
        self.args = args
        self.folder = args.output
        self.folder.mkdir(parents=True, exist_ok=True)
        self.stop = threading.Event()
        self.pause = self.folder / "pause"
        self.lock = threading.Lock()
        self.cookie_lock = threading.Lock()
        self.cookie = ""
        self.live = set()
        self.latest = None
        self.stats = collections.Counter()
        self.start = time.monotonic()
        self.reconnect_at = self.start + 300
        self.rotate = -1
        self.out = (self.folder / "events.jsonl").open("a", encoding="utf-8", buffering=1)

    def event(self, kind, **fields):
        with self.lock:
            self.stats[kind] += 1
            self.out.write(json.dumps({"time": timestamp(), "event": kind, **fields}, ensure_ascii=False) + "\n")

    def waiting(self):
        while self.pause.exists() and not self.stop.is_set():
            self.stop.wait(0.2)
        return not self.stop.is_set()

    def request(self, path, cookie="", body=None):
        conn = http.client.HTTPConnection(self.args.host, timeout=6)
        try:
            headers = {"Cookie": cookie} if cookie else {}
            if body is not None:
                headers["X-UAVLink"] = "1"
            conn.request("POST" if body is not None else "GET", path, body, headers)
            response = conn.getresponse()
            return response.status, response.read(), response.getheader("Set-Cookie", "").split(";")[0]
        finally:
            conn.close()

    def authenticate(self, stale=""):
        with self.cookie_lock:
            if self.cookie and self.cookie != stale:
                return self.cookie
            status, _, cookie = self.request("/api/login", body=self.args.password.encode())
            if status != 200 or not cookie:
                raise OSError(f"login HTTP {status}")
            self.cookie = cookie
            return cookie

    def monitor(self, index):
        reopen_at = None
        while self.waiting():
            conn = http.client.HTTPConnection(self.args.host, timeout=5)
            try:
                cookie = self.authenticate()
                conn.request("GET", "/api/live?f", headers={"Cookie": cookie})
                response = conn.getresponse()
                if response.status == 401:
                    self.authenticate(stale=cookie)
                    continue
                if response.status != 200:
                    raise OSError(f"SSE HTTP {response.status}")
                with self.lock:
                    self.live.add(index)
                self.event("sse_open", channel=index)
                event_type = ""
                while not self.stop.is_set() and not self.pause.exists():
                    if self.rotate == index:
                        reopen_at = time.monotonic()
                        self.rotate = -1
                        break
                    line = response.readline(16384)
                    if not line:
                        raise EOFError("SSE end")
                    if line.startswith(b"event: "):
                        event_type = line[7:].strip()
                    elif line.startswith(b"data: "):
                        if event_type == b"s":
                            state = json.loads(line[6:])
                            if reopen_at is not None:
                                self.event("sse_replace", channel=index,
                                           ms=round((time.monotonic()-reopen_at)*1000))
                                reopen_at = None
                            with self.lock:
                                if self.latest is None or index == 0 or time.monotonic()-self.latest[0] > 2:
                                    self.latest = (time.monotonic(), state)
                                self.stats["sse_state"] += 1
                        elif event_type == b"i":
                            with self.lock:
                                self.stats["sse_imu"] += 1
            except (OSError, ValueError, EOFError, http.client.HTTPException) as error:
                if not self.stop.is_set() and not self.pause.exists() and reopen_at is None:
                    self.event("sse_error", channel=index, detail=str(error))
                self.stop.wait(0.5)
            finally:
                with self.lock:
                    self.live.discard(index)
                if conn.sock is not None:
                    conn.sock.close()
                conn.close()
                if "response" in locals():
                    response.close()
                    del response

    def fifth(self):
        conn = http.client.HTTPConnection(self.args.host, timeout=5)
        try:
            conn.request("GET", "/api/live", headers={"Cookie": self.cookie})
            response = conn.getresponse()
            self.event("sse_fifth", status=response.status)
            response.close()
        except (OSError, http.client.HTTPException) as error:
            self.event("sse_fifth_error", detail=str(error))
        finally:
            conn.close()

    def mavlink(self):
        try:
            with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
                sock.bind(("", self.args.mav_port))
                sock.settimeout(0.5)
                self.event("mav_listener", port=self.args.mav_port)
                while not self.stop.is_set():
                    try:
                        packet, sender = sock.recvfrom(1500)
                    except TimeoutError:
                        continue
                    if sender[0] != self.args.host or len(packet) < 12 or packet[0] != 253:
                        continue
                    msg = int.from_bytes(packet[7:10], "little")
                    if msg in (0, 30):
                        with self.lock:
                            self.stats["mav_hb" if msg == 0 else "mav_attitude"] += 1
        except OSError as error:
            self.event("mav_listener_error", detail=str(error))

    def usb(self):
        profiles = ("rover", "quad", "hex")
        cycle = 0
        next_perf = time.monotonic()
        keep = re.compile(r"^(?:edge (?:timing|queued|event|rover|quad|hex)|IMU[01] processed|"
                          r"work mean/p99/max|wait_us max|I2C (?:IIS2MDC|BMP581|ICP20100)|"
                          r".*(?:task_wdt:|Guru Meditation Error|rst:))")
        with (self.folder / "uart.log").open("a", encoding="utf-8", buffering=1) as log:
            while self.waiting():
                port = serial.Serial(port=None, baudrate=115200, timeout=0.1, write_timeout=1)
                port.dtr = port.rts = False
                port.port = self.args.serial
                try:
                    port.open()
                    self.event("uart_open", port=self.args.serial)
                    next_bench = time.monotonic() + 2
                    status_at = []
                    while not self.stop.is_set() and not self.pause.exists():
                        now = time.monotonic()
                        if now >= next_perf:
                            port.write(b"ekfperf\r")
                            next_perf = now + 300
                        if now >= next_bench:
                            profile = profiles[cycle % len(profiles)]
                            cycle += 1
                            port.write(f"edge bench {profile}\r".encode())
                            self.event("bench_command", profile=profile, cycle=cycle)
                            status_at = [now + 9, now + 13]
                            next_bench = now + 15
                        if status_at and now >= status_at[0]:
                            status_at.pop(0)
                            port.write(b"edge status\r")
                        line = port.readline().decode(errors="replace").strip()
                        if keep.search(line):
                            log.write(f"{timestamp()} {line}\n")
                            if re.search(r"task_wdt:|Guru Meditation Error|rst:|hold reason", line):
                                self.event("uart_alert", detail=line[:220])
                    if port.is_open:
                        port.write(b"edge stop\r")
                        if self.stop.is_set():
                            port.write(b"ekfperf\r")
                            until = time.monotonic() + 0.8
                            while time.monotonic() < until:
                                line = port.readline().decode(errors="replace").strip()
                                if keep.search(line):
                                    log.write(f"{timestamp()} {line}\n")
                except (OSError, serial.SerialException) as error:
                    self.event("uart_error", detail=str(error))
                    self.stop.wait(2)
                finally:
                    port.close()
                    self.event("uart_closed")

    def snapshot(self):
        with self.lock:
            return self.latest, len(self.live), dict(self.stats)

    def run(self):
        if self.args.keep_awake:
            if not ctypes.windll.kernel32.SetThreadExecutionState(0x80000001):
                raise OSError("could not request system-awake state")
        self.authenticate()
        status, body, _ = self.request("/api/state", cookie=self.cookie)
        if status != 200:
            raise OSError(f"initial state HTTP {status}")
        initial = json.loads(body)
        write_json(self.folder / "run.json", {
            "pid": os.getpid(), "started": timestamp(),
            "ends": (dt.datetime.now().astimezone()+dt.timedelta(seconds=self.args.seconds)).isoformat(),
            "seconds": self.args.seconds, "firmware": initial["firmware"], "host": self.args.host,
            "serial": self.args.serial, "state": "running",
        })
        self.start = time.monotonic()
        self.reconnect_at = self.start + 300
        jobs = [threading.Thread(target=self.monitor, args=(i,), daemon=True) for i in range(4)]
        jobs += [threading.Thread(target=self.usb, daemon=True), threading.Thread(target=self.mavlink, daemon=True)]
        for thread in jobs:
            thread.start()
        rows, previous = [], {}
        uptime, old_firmware, absent, check = None, None, False, True
        hour, next_sample = 1, self.start
        try:
            with (self.folder / "metrics.csv").open("w", newline="", encoding="utf-8", buffering=1) as csvfile:
                fields = ("time elapsed_s firmware uptime phase refresh rssi wifi_router_ms wifi_vpn_ms "
                          "sse_viewers sse_local sse_limit mav_hz mav_hb mav_attitude w h video_pushing "
                          "capture_fps encoded_fps sent_fps tx_errors encode_errors imu0_errors imu1_errors "
                          "edge_profile edge_mode edge_replay edge_samples edge_over edge_missed gap_us ram").split()
                writer = csv.DictWriter(csvfile, fieldnames=fields)
                writer.writeheader()
                while True:
                    now = time.monotonic()
                    elapsed = now - self.start
                    latest, live, total = self.snapshot()
                    if latest and now-latest[0] <= 5 and not self.pause.exists():
                        s = latest[1]
                        cam, edge, qos, server = s["cam"], s["edge"], s["wifi_qos"], s["server"]
                        if uptime is not None and s["uptime"]+2 < uptime:
                            self.event("board_reset", before=uptime, after=s["uptime"], firmware=s["firmware"])
                        if old_firmware and old_firmware != s["firmware"]:
                            self.event("firmware_changed", before=old_firmware, after=s["firmware"])
                        uptime, old_firmware, absent = s["uptime"], s["firmware"], False
                        row = dict(zip(fields, [
                            timestamp(), round(elapsed, 2), s["firmware"], uptime, server["phase"], server["refresh_count"],
                            s["wifi"]["rssi"], qos["router_ms"], qos["vpn_ms"], s["viewers"], live, s["max_viewers"],
                            s["mav"]["sensor_hz"], total.get("mav_hb", 0), total.get("mav_attitude", 0),
                            cam["w"], cam["h"], cam["pushing"], cam["cap"], cam["encoded_fps"], cam["fps"],
                            cam["tx_errors"], cam["encode_errors"], *s["imu_errors"], edge["profile"], edge["mode"],
                            edge["replay"], edge["samples"], edge["over"], edge["missed"], edge["max_gap_us"], s["ram"],
                        ]))
                        writer.writerow(row)
                        rows.append(row)
                    elif elapsed > 8 and not absent and not self.pause.exists():
                        self.event("no_state")
                        absent = True
                    if live == 4 and (check or now >= self.reconnect_at) and not self.pause.exists():
                        if check:
                            self.fifth()
                        else:
                            self.rotate = int(elapsed // 300) % 4
                        self.reconnect_at = now + 300
                        check = False
                    if elapsed >= min(hour * 3600, self.args.seconds):
                        _, _, total = self.snapshot()
                        self.report(hour, rows, total, previous, elapsed)
                        if elapsed >= self.args.seconds:
                            break
                        previous, rows, hour, check = total, [], hour + 1, True
                    next_sample += 1
                    if next_sample < time.monotonic():
                        next_sample = time.monotonic()
                    self.stop.wait(next_sample-time.monotonic())
        finally:
            self.stop.set()
            for thread in jobs:
                thread.join(timeout=7)
            self.out.close()
            path = self.folder / "run.json"
            meta = json.loads(path.read_text(encoding="utf-8"))
            meta.update(state="completed" if time.monotonic()-self.start >= self.args.seconds else "interrupted",
                        finished=timestamp())
            write_json(path, meta)
            if self.args.keep_awake:
                ctypes.windll.kernel32.SetThreadExecutionState(0x80000000)

    def report(self, hour, rows, total, previous, elapsed):
        fps = [row["sent_fps"] for row in rows]
        online = sum(row["phase"] == "online" for row in rows)
        failed = max((row["edge_missed"] for row in rows), default=0)
        report = {
            "time": timestamp(), "elapsed_s": round(elapsed, 2), "samples": len(rows), "online_samples": online,
            "all_four_actual": sum(row["sse_local"] == 4 for row in rows),
            "hd_samples": sum(row["w"] == 1280 and row["h"] == 720 for row in rows),
            "below_20fps": sum(value < 20 for value in fps),
            "fps_avg": round(sum(fps)/len(fps), 2) if fps else None,
            "fps_min": min(fps, default=None), "max_edge_missed_in_a_replay": failed,
            "max_edge_gap_us": max((row["gap_us"] for row in rows), default=0),
            "ram_min": min((row["ram"] for row in rows), default=None),
            "counts": {key: value-previous.get(key, 0) for key, value in total.items()},
            "first": rows[0] if rows else None, "last": rows[-1] if rows else None,
        }
        write_json(self.folder / f"hour-{hour:02d}.json", report)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("host")
    parser.add_argument("--serial", default="COM20")
    parser.add_argument("--mav-port", type=int, default=14550)
    parser.add_argument("--seconds", type=int, default=14400)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--keep-awake", action="store_true")
    parser.add_argument("--password-env", default="UAVLINK_WEB_PASSWORD")
    args = parser.parse_args()
    args.password = os.environ.get(args.password_env, "123456")
    if args.seconds < 1:
        parser.error("--seconds must be positive")
    Bench(args).run()


if __name__ == "__main__":
    main()
