#!/bin/bash
set -euo pipefail
# Force SIM7600 QMI for this Pi (USB 1e0e:9001) — never SIM8262/rmnet.
CFG=/opt/dronebridge/config.yaml
if grep -q 'driver: sim8262' "$CFG" 2>/dev/null; then
  sed -i 's/driver: sim8262_pcie/driver: sim7600_qmi/' "$CFG"
fi
systemctl reset-failed dronebridge-4g-init.service || true
systemctl restart dronebridge-4g-init.service
sleep 2
systemctl is-active dronebridge-4g-init.service || true
ip -4 addr show wwan0 || true
python3 /opt/dronebridge/Module_4G/connection_manager.py status || true
