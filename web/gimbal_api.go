package web

import (
	"encoding/json"
	"errors"
	"net/http"
	"path/filepath"
	"sort"
	"strings"
	"sync"

	"github.com/bluenviron/gomavlib/v3/pkg/message"

	"DroneBridge/config"
	"DroneBridge/gimbal"
)

var gimbalSaveMu sync.Mutex

// registerGimbalHandlers serves the gimbal hardware settings and status.
func registerGimbalHandlers() {
	http.HandleFunc("/api/gimbal", handleGimbal)
	http.HandleFunc("/api/gimbal/ports", handleGimbalPorts)
	http.HandleFunc("/api/gimbal/test", handleGimbalTest)
	http.HandleFunc("/api/gimbal/px4", handleGimbalPX4)
}

type serialPortInfo struct {
	Path  string `json:"path"`
	Label string `json:"label"`
	Busy  string `json:"busy,omitempty"` // why it cannot be used for the gimbal
}

var cm5UARTs = map[string]string{
	"/dev/ttyAMA0": "UART0 · GPIO14/15", "/dev/ttyAMA2": "UART2 · GPIO4/5",
	"/dev/ttyAMA3": "UART3 · GPIO8/9", "/dev/ttyAMA4": "UART4 · GPIO12/13",
	"/dev/ttyAMA10": "Cổng debug",
}

// portBusy returns why a serial device must not be used for the gimbal.
func portBusy(cfg *config.Config, path, usbName string) string {
	n := cfg.Network
	for _, used := range []string{n.SerialPort, n.Telem2Port, n.Telem3Port} {
		if path == used {
			return "đang dùng cho MAVLink PX4"
		}
	}
	switch {
	case path == "/dev/ttyAMA10":
		return "dành cho debug"
	case strings.Contains(usbName, "SimTech") || strings.Contains(usbName, "Quectel"):
		return "modem 4G"
	}
	return ""
}

func usbNames() map[string]string {
	names := map[string]string{}
	links, _ := filepath.Glob("/dev/serial/by-id/*")
	for _, link := range links {
		if dev, err := filepath.EvalSymlinks(link); err == nil {
			names[dev] = strings.TrimPrefix(filepath.Base(link), "usb-")
		}
	}
	return names
}

func scanSerialPorts(cfg *config.Config) []serialPortInfo {
	names := usbNames()
	ports := []serialPortInfo{}
	for _, pattern := range []string{"/dev/ttyAMA*", "/dev/ttyUSB*", "/dev/ttyACM*"} {
		found, _ := filepath.Glob(pattern)
		sort.Strings(found)
		for _, path := range found {
			label := cm5UARTs[path]
			if label == "" {
				label = names[path]
			}
			ports = append(ports, serialPortInfo{Path: path, Label: label, Busy: portBusy(cfg, path, names[path])})
		}
	}
	return ports
}

func checkGimbalPort(cfg *config.Config, path string) error {
	dev := path
	if resolved, err := filepath.EvalSymlinks(path); err == nil {
		dev = resolved
	}
	if why := portBusy(cfg, dev, usbNames()[dev]); why != "" {
		return errors.New(path + " " + why)
	}
	return nil
}

func handleGimbalPorts(w http.ResponseWriter, r *http.Request) {
	w.Header().Set("Content-Type", "application/json")
	w.Header().Set("Cache-Control", "no-cache")
	cfg, err := loadAppConfig()
	if err != nil {
		w.WriteHeader(http.StatusInternalServerError)
		json.NewEncoder(w).Encode(map[string]interface{}{"success": false, "message": err.Error()})
		return
	}
	json.NewEncoder(w).Encode(map[string]interface{}{"success": true, "ports": scanSerialPorts(cfg)})
}

// handleGimbalTest moves the gimbal without saving anything.
// Body: {"action":"move"|"live"|"reset","path":"uart"|"pwm","port":"...","pitch":0,"yaw":0}
func handleGimbalTest(w http.ResponseWriter, r *http.Request) {
	w.Header().Set("Content-Type", "application/json")
	w.Header().Set("Cache-Control", "no-cache")
	fail := func(code int, msg string) {
		w.WriteHeader(code)
		json.NewEncoder(w).Encode(map[string]interface{}{"success": false, "message": msg})
	}
	if r.Method != http.MethodPost {
		fail(http.StatusMethodNotAllowed, "Method not allowed")
		return
	}
	var req struct {
		Action string  `json:"action"`
		Path   string  `json:"path"`
		Port   string  `json:"port"`
		Pitch  float64 `json:"pitch"`
		Yaw    float64 `json:"yaw"`
		Roll   float64 `json:"roll"`
	}
	if err := json.NewDecoder(r.Body).Decode(&req); err != nil {
		fail(http.StatusBadRequest, "Invalid JSON")
		return
	}

	var res gimbal.TestResult
	var err error
	switch req.Action {
	case "reset":
		res, err = gimbal.DefaultTester.Reset()
	case "move", "live":
		if req.Path == gimbal.PathUART {
			cfg, loadErr := loadAppConfig()
			if loadErr != nil {
				fail(http.StatusInternalServerError, loadErr.Error())
				return
			}
			if _, err := (gimbal.Config{UARTPort: req.Port}).Normalize(); err != nil || req.Port == "" {
				fail(http.StatusBadRequest, "chưa chọn cổng UART hợp lệ")
				return
			}
			if err := checkGimbalPort(cfg, req.Port); err != nil {
				fail(http.StatusBadRequest, err.Error())
				return
			}
		}
		var send func(message.Message) error
		if bridge != nil {
			send = bridge.writeToPixhawk
		}
		system := GetPixhawkSystemID()
		if system == 0 {
			system = 1
		}
		if req.Action == "live" {
			res, err = gimbal.DefaultTester.Live(req.Path, req.Port, req.Pitch, req.Yaw, req.Roll, send, system)
		} else {
			res, err = gimbal.DefaultTester.Move(req.Path, req.Port, req.Pitch, req.Yaw, req.Roll, send, system)
		}
	default:
		fail(http.StatusBadRequest, "action phải là move, live hoặc reset")
		return
	}
	if err != nil {
		fail(http.StatusBadRequest, err.Error())
		return
	}
	json.NewEncoder(w).Encode(map[string]interface{}{"success": true, "result": res})
}

func handleGimbal(w http.ResponseWriter, r *http.Request) {
	w.Header().Set("Content-Type", "application/json")
	w.Header().Set("Cache-Control", "no-cache")
	reply := func(code int, body map[string]interface{}) {
		w.WriteHeader(code)
		json.NewEncoder(w).Encode(body)
	}
	fail := func(code int, msg string) { reply(code, map[string]interface{}{"success": false, "message": msg}) }

	switch r.Method {
	case http.MethodGet:
		cfg, err := loadAppConfig()
		if err != nil {
			fail(http.StatusInternalServerError, err.Error())
			return
		}
		saved, _ := cfg.Gimbal.Normalize()
		reply(http.StatusOK, map[string]interface{}{"success": true, "config": saved, "status": gimbal.Default.Status(),
			"uplink": gimbal.LastUplink(),
			"limits": map[string][2]int{
				"pitch": {gimbal.PitchMin, gimbal.PitchMax},
				"yaw":   {-gimbal.YawLimit, gimbal.YawLimit},
				"roll":  {-gimbal.RollLimit, gimbal.RollLimit},
			},
		})
	case http.MethodPost:
		var req gimbal.Config
		if err := json.NewDecoder(r.Body).Decode(&req); err != nil {
			fail(http.StatusBadRequest, "Invalid JSON")
			return
		}
		req, err := req.Normalize()
		if err != nil {
			fail(http.StatusBadRequest, err.Error())
			return
		}
		gimbalSaveMu.Lock()
		defer gimbalSaveMu.Unlock()
		cfg, err := loadAppConfig()
		if err != nil {
			fail(http.StatusInternalServerError, err.Error())
			return
		}
		if err := checkGimbalPort(cfg, req.UARTPort); err != nil {
			fail(http.StatusBadRequest, err.Error())
			return
		}
		gimbal.DefaultTester.Abort()
		cfg.Gimbal = req
		if err := saveAppConfig(cfg); err != nil {
			fail(http.StatusInternalServerError, err.Error())
			return
		}
		if err := gimbal.Default.Configure(req); err != nil {
			fail(http.StatusInternalServerError, err.Error())
			return
		}
		reply(http.StatusOK, map[string]interface{}{"success": true, "message": "Đã lưu và áp dụng"})
	default:
		fail(http.StatusMethodNotAllowed, "Method not allowed")
	}
}
