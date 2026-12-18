#!/usr/bin/env python3
"""Manual gimbal test: type angles on the CM5, PX4 moves the gimbal over MAVLink.

Stop the forwarder first (it owns the serial port):
    sudo systemctl stop dronebridge
    python3 scripts/gimbal_test.py
    sudo systemctl start dronebridge
"""
import argparse
import re
import sys
import time

from pymavlink import mavutil

MY_SYSID, MY_COMPID = 255, 190
# Pitch/roll are held relative to the horizon, yaw follows the vehicle.
FLAGS = (mavutil.mavlink.GIMBAL_MANAGER_FLAGS_ROLL_LOCK
         | mavutil.mavlink.GIMBAL_MANAGER_FLAGS_PITCH_LOCK)
NAN = float("nan")


def command(link, cmd, *params):
    """Send COMMAND_LONG to the autopilot and return the ACK result as text."""
    params = list(params) + [0] * (7 - len(params))
    while link.recv_match(blocking=False):  # drop stale messages
        pass
    link.mav.command_long_send(link.target_system, 1, cmd, 0, *params)
    end = time.time() + 2
    while time.time() < end:
        ack = link.recv_match(type="COMMAND_ACK", blocking=True, timeout=0.5)
        if ack and ack.command == cmd and ack.get_srcComponent() == 1:
            return mavutil.mavlink.enums["MAV_RESULT"][ack.result].name
    return "NO ACK"


def shell(link, line, seconds=1.0):
    """Run one command in the PX4 shell (SERIAL_CONTROL) and return its output."""
    shell_dev = mavutil.mavlink.SERIAL_CONTROL_DEV_SHELL
    flags = (mavutil.mavlink.SERIAL_CONTROL_FLAG_RESPOND
             | mavutil.mavlink.SERIAL_CONTROL_FLAG_EXCLUSIVE)
    data = (line + "\n").encode()
    link.mav.serial_control_send(shell_dev, flags, 0, 0, len(data),
                                 list(data.ljust(70, b"\0")))
    out = b""
    end = time.time() + seconds
    while time.time() < end:
        msg = link.recv_match(type="SERIAL_CONTROL", blocking=True, timeout=0.2)
        if msg and msg.device == shell_dev:
            out += bytes(msg.data[:msg.count])
    return out.decode(errors="replace")


def show_outputs(link):
    """Print what the gimbal driver and the AUX outputs are doing inside PX4."""
    time.sleep(1)  # let the driver's output filter settle
    found = re.search(r"control: \[([^\]]*)\]", shell(link, "listener gimbal_controls -n 1"))
    print("  gimbal driver [roll, pitch, yaw]:", found.group(1) if found else "(no data)")
    found = re.search(r"output: \[([^\]]*)\]", shell(link, "listener actuator_outputs -i 1 -n 1"))
    values = found.group(1).split(",") if found else []
    if len(values) >= 8:
        print(f"  AUX7 (pitch) = {float(values[6]):.0f} us   AUX8 (yaw) = {float(values[7]):.0f} us")
    else:
        print("  AUX outputs: (no data)")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", default="/dev/ttyAMA3")
    parser.add_argument("--baud", type=int, default=1500000)
    args = parser.parse_args()

    link = mavutil.mavlink_connection(args.port, baud=args.baud,
                                      source_system=MY_SYSID, source_component=MY_COMPID)
    print(f"Waiting for PX4 heartbeat on {args.port} ...")
    end = time.time() + 10
    while True:
        hb = link.recv_match(type="HEARTBEAT", blocking=True, timeout=1)
        if hb and hb.get_srcComponent() == 1:
            link.target_system = hb.get_srcSystem()
            break
        if time.time() > end:
            sys.exit("No heartbeat. Is dronebridge stopped, and the port/baud right?")
    print(f"Connected to system {link.target_system}")

    print("Take control:", command(link, mavutil.mavlink.MAV_CMD_DO_GIMBAL_MANAGER_CONFIGURE,
                                   MY_SYSID, MY_COMPID, -1, -1))
    print("Enter: <pitch> <yaw> in degrees, e.g. -30 0   (q = quit)")
    while True:
        try:
            text = input("pitch yaw> ").strip()
        except (EOFError, KeyboardInterrupt):
            print()
            break
        if text.lower() in ("q", "quit", "exit"):
            break
        try:
            pitch, yaw = (float(v) for v in text.split())
        except ValueError:
            print("  need two numbers, e.g. -30 0")
            continue
        if not (-90 <= pitch <= 45 and -180 <= yaw <= 180):
            print("  range: pitch -90..45, yaw -180..180")
            continue
        print("  ACK:", command(link, mavutil.mavlink.MAV_CMD_DO_GIMBAL_MANAGER_PITCHYAW,
                                pitch, yaw, NAN, NAN, FLAGS, 0, 0))
        show_outputs(link)

    command(link, mavutil.mavlink.MAV_CMD_DO_GIMBAL_MANAGER_CONFIGURE, -3, -3, -1, -1)


if __name__ == "__main__":
    main()
