#!/usr/bin/env python3
"""Backup gimbal test: CM5 -> C-20T over the Xianfei private UART protocol V1.0.4.

No PX4 involved. Wiring (3.3 V TTL, 115200 8N1):
    CM5 GPIO12 (TXD4) -> gimbal pin 3 (UART_Rx)
    CM5 GPIO13 (RXD4) <- gimbal pin 4 (UART_Tx)
    GND    -- gimbal pin 2

    sudo dtoverlay uart4-pi5          # enables /dev/ttyAMA4 until reboot
    python3 scripts/gimbal_uart_test.py
    python3 scripts/gimbal_uart_test.py --selftest
"""
import argparse
import struct
import sys
import threading
import time

RATE_HZ = 50                      # the protocol requires >= 50 Hz
TX_LEN, RX_LEN = 40, 26
CMD_MANUAL = 4
FOLLOW, LOCK = 0, 1               # work mode
ANGLE, RATE = 0, 2                # control mode
STATES = {0: "undefined", 1: "initialising", 2: "stopped", 3: "protection",
          4: "manual control", 5: "point to move"}


def crc16(data):
    """CRC16 with polynomial 0x1021, initial value 0."""
    crc = 0
    for byte in data:
        crc ^= byte << 8
        for _ in range(8):
            crc = ((crc << 1) ^ 0x1021 if crc & 0x8000 else crc << 1) & 0xFFFF
    return crc


def build_packet(axes, uav_valid=0, uav=(0, 0, 0, 0, 0, 0)):
    """axes: (work_mode, control_mode, value) for roll, pitch, yaw."""
    body = bytearray([0xA9, 0x5B, CMD_MANUAL << 3, 0])
    for work_mode, control_mode, value in axes:
        body += struct.pack("<Bh", (control_mode << 6) | (work_mode << 4), value)
    body += struct.pack("<B6h", uav_valid << 7, *uav)    # no aircraft data by default
    body += struct.pack("<Iff", 0, 0.0, 0.0)             # no camera zoom / target data
    return bytes(body) + struct.pack(">H", crc16(body))  # CRC is big-endian


def angle_packet(pitch, yaw):
    """Pitch is held against the horizon, yaw is relative to the airframe."""
    return build_packet(((LOCK, ANGLE, 0),
                         (LOCK, ANGLE, round(pitch * 100)),
                         (FOLLOW, ANGLE, round(yaw * 100))))


def parse_reply(buf):
    """Return (status, remaining bytes). status is None until a valid frame is found."""
    status = None
    while True:
        start = buf.find(b"\xB5\x9A")
        if start < 0:
            return status, buf[-1:]
        buf = buf[start:]
        if len(buf) < RX_LEN:
            return status, buf
        frame = buf[:RX_LEN]
        if crc16(frame[:-2]) != struct.unpack(">H", frame[-2:])[0]:
            buf = buf[2:]
            continue
        _, _, fw, hw_err, flags, _ = struct.unpack_from("<6B", frame)
        angles = struct.unpack_from("<9h", frame, 6)
        status = {
            "fw": fw / 10, "hw_err": hw_err, "state": (flags >> 1) & 7,
            "camera": [a / 100 for a in angles[3:6]],  # roll, pitch, yaw
            "motor": [a / 100 for a in angles[6:9]],   # pitch, roll, yaw
        }
        buf = buf[RX_LEN:]


def selftest():
    """Compare against the example packets in appendix 4 of the protocol document."""
    ex1 = build_packet(((LOCK, ANGLE, 0), (LOCK, RATE, 0), (FOLLOW, RATE, 0)))
    assert ex1 == bytes.fromhex("A95B2000100000900000800000" + "00" * 25 + "61BA"), ex1.hex()
    ex2 = build_packet(((LOCK, RATE, 0), (LOCK, RATE, 10), (LOCK, RATE, 0)),
                       1, (500, 500, 500, 10, 10, 10))
    assert ex2 == bytes.fromhex("A95B2000900000900A0090000080F401F401F4010A000A000A00"
                                + "00" * 12 + "98DB"), ex2.hex()
    reply = bytes.fromhex("B59A240019 21 FFFF0000FEFF 0900 8C35 B901 52C9 5F00 FEFF 52CD")
    status, _ = parse_reply(b"\x00\xB5" + reply)
    assert status["state"] == 4 and status["camera"] == [0.09, 137.08, 4.41], status
    print("selftest passed: packets match the protocol document")


class Link:
    """Sends the current target at 50 Hz and keeps the latest gimbal reply."""

    def __init__(self, port):
        self.port = port
        self.packet = angle_packet(0, 0)
        self.status, self.updated, self.error = None, 0.0, None
        self.running = True
        self.thread = threading.Thread(target=self._run, daemon=True)
        self.thread.start()

    def _run(self):
        buf = b""
        next_send = time.monotonic()
        try:
            while self.running:
                self.port.write(self.packet)
                buf += self.port.read(self.port.in_waiting)
                status, buf = parse_reply(buf)
                if status:
                    self.status, self.updated = status, time.monotonic()
                next_send += 1 / RATE_HZ
                time.sleep(max(0.0, next_send - time.monotonic()))
        except OSError as err:
            self.error = err

    def report(self):
        if self.error:
            sys.exit(f"Serial error: {self.error}")
        if not self.status or time.monotonic() - self.updated > 0.5:
            print("  NO REPLY from gimbal (check TX/RX, GND, port, power)")
            return
        s = self.status
        print(f"  firmware V{s['fw']}  state: {STATES.get(s['state'], s['state'])}"
              f"  hw_error: {s['hw_err']}")
        print("  camera angle  roll={:.1f} pitch={:.1f} yaw={:.1f}".format(*s["camera"]))
        print("  motor angle   pitch={:.1f} roll={:.1f} yaw={:.1f}".format(*s["motor"]))


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--port", default="/dev/ttyAMA4", help="serial port wired to the gimbal")
    parser.add_argument("--selftest", action="store_true")
    args = parser.parse_args()
    if args.selftest:
        return selftest()

    import serial
    with serial.Serial(args.port, 115200, timeout=0, write_timeout=1, exclusive=True) as port:
        link = Link(port)
        time.sleep(1)
        link.report()
        print("Enter: <pitch> <yaw> in degrees, e.g. -30 0   (q = quit)")
        while True:
            try:
                text = input("pitch yaw> ").strip()
            except (EOFError, KeyboardInterrupt):
                print()
                break
            if text.lower() in ("q", "quit", "exit"):
                break
            if text:
                try:
                    pitch, yaw = (float(v) for v in text.split())
                except ValueError:
                    print("  need two numbers, e.g. -30 0")
                    continue
                if not (-90 <= pitch <= 45 and -180 <= yaw <= 180):
                    print("  range: pitch -90..45, yaw -180..180")
                    continue
                link.packet = angle_packet(pitch, yaw)
                time.sleep(2)  # let the gimbal get there
            link.report()      # empty line = just show the current angles
        link.running = False
        link.thread.join(timeout=1)


if __name__ == "__main__":
    main()
