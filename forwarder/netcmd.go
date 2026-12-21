package forwarder

import (
	"fmt"
	"os"
	"os/exec"
	"strconv"
	"strings"
)

// Yocto/i.MX images (e.g. FRDM-IMX93) often ship without iproute2 (`ip`) but
// do have net-tools (`ifconfig`). These helpers use `ip` when present and fall
// back to `ifconfig` otherwise. sudo is only used when not already root.

func haveCmd(name string) bool {
	_, err := exec.LookPath(name)
	return err == nil
}

func runPrivileged(name string, args ...string) (string, error) {
	var cmd *exec.Cmd
	if os.Geteuid() == 0 || !haveCmd("sudo") {
		cmd = exec.Command(name, args...)
	} else {
		cmd = exec.Command("sudo", append([]string{name}, args...)...)
	}
	out, err := cmd.CombinedOutput()
	return strings.TrimSpace(string(out)), err
}

// linkUp brings the interface up.
func linkUp(iface string) error {
	var out string
	var err error
	if haveCmd("ip") {
		out, err = runPrivileged("ip", "link", "set", "dev", iface, "up")
	} else {
		out, err = runPrivileged("ifconfig", iface, "up")
	}
	if err != nil {
		return fmt.Errorf("%s: %v", out, err)
	}
	return nil
}

// addrAdd assigns ip/prefix to the interface. An already-present address is
// treated as success.
func addrAdd(iface, ipAddr, prefix string) error {
	if prefix == "" {
		prefix = "24"
	}
	if haveCmd("ip") {
		out, err := runPrivileged("ip", "addr", "add", ipAddr+"/"+prefix, "dev", iface)
		if err != nil {
			if strings.Contains(out, "File exists") {
				return nil
			}
			return fmt.Errorf("failed to add IP: %s - %v", out, err)
		}
		return nil
	}
	// ifconfig fallback: `ifconfig eth1 10.41.10.10 netmask 255.255.255.0`
	n, err := strconv.Atoi(prefix)
	if err != nil || n < 0 || n > 32 {
		return fmt.Errorf("invalid prefix %q", prefix)
	}
	var mask uint32
	if n > 0 {
		mask = uint32(0xffffffff) << (32 - uint(n))
	}
	netmask := fmt.Sprintf("%d.%d.%d.%d", mask>>24&0xff, mask>>16&0xff, mask>>8&0xff, mask&0xff)
	out, err := runPrivileged("ifconfig", iface, ipAddr, "netmask", netmask)
	if err != nil {
		return fmt.Errorf("failed to add IP: %s - %v", out, err)
	}
	return nil
}
