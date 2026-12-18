#!/usr/bin/env python3
"""
Cellular modem init entry point — dispatches to configured driver.

Replaces direct calls to Module_4G/enable_4g_auto.py while keeping that file
as the SIM7600 implementation.
"""

from __future__ import annotations

import os
import sys


def _repo_root() -> str:
    return os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def main() -> int:
    if os.geteuid() != 0:
        print("  ! Cần chạy với sudo/root để init modem")
        print("  → sudo python3 Module_Cellular/modem_init.py")
        return 1

    root = _repo_root()
    if root not in sys.path:
        sys.path.insert(0, root)

    from Module_Cellular.config import load_cellular_config
    from Module_Cellular.registry import get_driver_for_config

    config = load_cellular_config()
    if not config.enabled:
        print("cellular.enabled=false — bỏ qua modem init")
        return 0

    # Bảo vệ: USB SIM7600 (1e0e:*) không được chạy driver SIM8262/rmnet.
    corrected = _correct_driver_for_hardware(config.driver)
    if corrected != config.driver:
        print(f"  ! cellular.driver={config.driver} không khớp phần cứng → dùng {corrected}")
        config.driver = corrected

    driver = get_driver_for_config(config)
    print("=" * 50)
    print(f"  CELLULAR INIT — {driver.label}")
    print(f"  driver={driver.name} iface={config.iface} apn={config.resolved_apn()}")
    print("=" * 50)

    return int(driver.connect(config) or 0)


def _correct_driver_for_hardware(configured: str) -> str:
    """Map driver theo phần cứng thật — tránh init SIM8262 trên modem USB QMI."""
    has_usb_simcom = False
    has_pcie_mhi = os.path.exists("/sys/class/net/mhi_hwip0") or os.path.exists(
        "/dev/wwan0qmi0"
    )
    try:
        for vendor in os.listdir("/sys/bus/usb/devices"):
            vid_path = f"/sys/bus/usb/devices/{vendor}/idVendor"
            try:
                with open(vid_path, encoding="utf-8") as handle:
                    if handle.read().strip().lower() == "1e0e":
                        has_usb_simcom = True
                        break
            except OSError:
                continue
    except OSError:
        pass

    if has_usb_simcom and not has_pcie_mhi:
        return "sim7600_qmi"
    if has_pcie_mhi and configured == "sim7600_qmi":
        return "sim8262_pcie"
    return configured


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except KeyboardInterrupt:
        print("\n  ! Người dùng đã dừng script (Ctrl+C)")
        raise SystemExit(130)
