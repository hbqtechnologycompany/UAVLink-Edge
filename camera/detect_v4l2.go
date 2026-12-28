package camera

import (
	"os/exec"
	"path/filepath"
	"regexp"
)

// Board không có rpicam/libcamera (vd. FRDM-IMX93): đọc cảm biến từ media graph.
var (
	// vd. "- entity 28: ov5647 2-0036 (1 pad, 1 link, 0 routes)"
	mediaSensorRe = regexp.MustCompile(`(?m)^- entity \d+: ([a-z]+\d+) \d+-[0-9a-f]{4} \(`)
	cropBoundsRe  = regexp.MustCompile(`crop\.bounds:\([^)]*\)/(\d+x\d+)`)
)

// HasRpicam reports whether the Raspberry Pi camera tools are installed.
func HasRpicam() bool {
	_, err := cameraBinary()
	return err == nil
}

func parseMediaCtlList() ([]ConnectedCamera, error) {
	devices, err := filepath.Glob("/dev/media*")
	if err != nil {
		return nil, err
	}
	reg, _ := LoadRegistry()
	var cams []ConnectedCamera
	for _, dev := range devices {
		out, err := exec.Command("media-ctl", "-d", dev, "-p").Output()
		if err != nil {
			continue
		}
		cams = append(cams, parseMediaTopology(reg, string(out), len(cams))...)
	}
	return cams, nil
}

// parseMediaTopology gán cảm biến lần lượt vào cam0, cam1 (FRDM-IMX93 chỉ có một cổng CSI).
func parseMediaTopology(reg *Registry, topology string, first int) []ConnectedCamera {
	var cams []ConnectedCamera
	for _, m := range mediaSensorRe.FindAllStringSubmatchIndex(topology, -1) {
		index := first + len(cams)
		if index > 1 {
			break
		}
		sensor := topology[m[2]:m[3]]
		i2c := []string{"88000", "70000"}[index]
		port := i2cToPort[i2c]
		resolution := ""
		if r := cropBoundsRe.FindStringSubmatch(topology[m[1]:]); r != nil {
			resolution = r[1]
		}
		cams = append(cams, ConnectedCamera{
			LibcameraIndex: index,
			Sensor:         sensor,
			SensorName:     sensorDisplayName(reg, sensor),
			PhysicalPort:   port.port,
			Connector:      port.conn,
			I2CBus:         i2c,
			Resolution:     resolution,
			Status:         "ok",
		})
	}
	return cams
}
