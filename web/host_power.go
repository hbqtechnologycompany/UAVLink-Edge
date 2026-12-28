package web

import (
	"bytes"
	"context"
	"encoding/json"
	"io"
	"net/http"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"syscall"
	"time"

	"DroneBridge/logger"
)

func registerHostPowerRoutes() {
	http.HandleFunc("/api/host/power", handleHostPower)
	http.HandleFunc("/api/host/register", handleHostRegister)
}

func handleHostRegister(w http.ResponseWriter, r *http.Request) {
	w.Header().Set("Content-Type", "application/json")
	w.Header().Set("Cache-Control", "no-store")
	if r.Method == http.MethodOptions {
		return
	}
	if r.Method != http.MethodPost {
		w.WriteHeader(http.StatusMethodNotAllowed)
		writePowerMessage(w, "Phương thức không được phép.")
		return
	}

	raw, err := io.ReadAll(http.MaxBytesReader(w, r.Body, 4096))
	if err != nil {
		w.WriteHeader(http.StatusBadRequest)
		writePowerMessage(w, "Yêu cầu không hợp lệ.")
		return
	}
	defer zeroBytes(raw)

	var body struct {
		Password string `json:"password"`
	}
	if err := json.Unmarshal(raw, &body); err != nil {
		w.WriteHeader(http.StatusBadRequest)
		writePowerMessage(w, "Yêu cầu không hợp lệ.")
		return
	}
	pw := []byte(body.Password)
	body.Password = ""
	defer zeroBytes(pw)

	if len(bytes.TrimSpace(pw)) == 0 {
		w.WriteHeader(http.StatusUnauthorized)
		writePowerMessage(w, "Cần mật khẩu hệ thống.")
		return
	}

	stdin := append(append([]byte{}, pw...), '\n')
	defer zeroBytes(stdin)

	// 1. Check the password with a harmless sudo call. The password goes to
	// sudo's stdin only and is wiped afterwards.
	check := exec.Command("sudo", "-S", "-k", "-p", "", "-v")
	check.Stdin = bytes.NewReader(stdin)
	check.Env = sudoEnv()
	check.SysProcAttr = &syscall.SysProcAttr{Setsid: true}
	if out, err := check.CombinedOutput(); err != nil {
		text := strings.ToLower(string(out))
		if strings.Contains(text, "sorry") || strings.Contains(text, "incorrect") || strings.Contains(text, "password") {
			w.WriteHeader(http.StatusUnauthorized)
			writePowerMessage(w, "Mật khẩu không đúng.")
			return
		}
		logger.Warn("[HOST] register: sudo check failed: %v: %s", err, strings.TrimSpace(string(out)))
		w.WriteHeader(http.StatusBadGateway)
		writePowerMessage(w, "Không chạy được sudo: "+strings.TrimSpace(string(out)))
		return
	}

	// 2. Register as the service user (the secret lives next to the binary and
	// is owned by that user, so root is not needed). The service must NOT be
	// stopped from here: this handler runs inside it and systemd would kill the
	// whole process group before registration or the restart ran.
	exe, err := os.Executable()
	if err != nil {
		w.WriteHeader(http.StatusBadGateway)
		writePowerMessage(w, "Không xác định được file chạy: "+err.Error())
		return
	}
	ctx, cancel := context.WithTimeout(r.Context(), 90*time.Second)
	defer cancel()
	reg := exec.CommandContext(ctx, exe, "--config", hostConfigPath(), "--register")
	reg.Dir = filepath.Dir(exe)
	out, err := reg.CombinedOutput()
	tail := lastLines(string(out), 8)
	if err != nil {
		logger.Warn("[HOST] register failed: %v: %s", err, tail)
		w.WriteHeader(http.StatusBadGateway)
		writePowerMessage(w, "Đăng ký thất bại: "+tail)
		return
	}

	json.NewEncoder(w).Encode(map[string]interface{}{
		"success": true,
		"message": "Đăng ký lại thành công. DroneBridge sẽ tự khởi động lại sau vài giây để dùng khóa mới.",
		"output":  tail,
	})
	if f, ok := w.(http.Flusher); ok {
		f.Flush()
	}
	// 3. Restart through systemd (Restart=always) so the new secret is loaded.
	go func() {
		time.Sleep(1500 * time.Millisecond)
		logger.Info("[HOST] re-registered, exiting so systemd restarts with the new secret")
		os.Exit(0)
	}()
}

// hostConfigPath returns the --config path this process was started with.
func hostConfigPath() string {
	args := os.Args
	for i, a := range args {
		switch {
		case (a == "--config" || a == "-config") && i+1 < len(args):
			return args[i+1]
		case strings.HasPrefix(a, "--config="):
			return strings.TrimPrefix(a, "--config=")
		case strings.HasPrefix(a, "-config="):
			return strings.TrimPrefix(a, "-config=")
		}
	}
	return "/opt/dronebridge/config.yaml"
}

func lastLines(s string, n int) string {
	lines := strings.Split(strings.TrimSpace(s), "\n")
	if len(lines) > n {
		lines = lines[len(lines)-n:]
	}
	return strings.Join(lines, "\n")
}

// handleHostPower runs reboot or poweroff. The password stays in the POST body
// and is written only to sudo stdin, then wiped.
func handleHostPower(w http.ResponseWriter, r *http.Request) {
	w.Header().Set("Content-Type", "application/json")
	w.Header().Set("Cache-Control", "no-store")
	if r.Method == http.MethodOptions {
		return
	}
	if r.Method != http.MethodPost {
		w.WriteHeader(http.StatusMethodNotAllowed)
		writePowerMessage(w, "Phương thức không được phép.")
		return
	}

	raw, err := io.ReadAll(http.MaxBytesReader(w, r.Body, 4096))
	if err != nil {
		w.WriteHeader(http.StatusBadRequest)
		writePowerMessage(w, "Yêu cầu không hợp lệ.")
		return
	}
	defer zeroBytes(raw)

	var body struct {
		Action   string `json:"action"`
		Password string `json:"password"`
	}
	if err := json.Unmarshal(raw, &body); err != nil {
		w.WriteHeader(http.StatusBadRequest)
		writePowerMessage(w, "Yêu cầu không hợp lệ.")
		return
	}
	action := body.Action
	pw := []byte(body.Password)
	body.Password = ""
	defer zeroBytes(pw)

	// One sudo. --system keeps the unit on the system manager as root.
	// Without it, a leftover user session bus makes logind ask Polkit again.
	verb := ""
	switch action {
	case "reboot", "poweroff":
		verb = action
	default:
		w.WriteHeader(http.StatusBadRequest)
		writePowerMessage(w, "Hành động không hợp lệ.")
		return
	}
	if len(bytes.TrimSpace(pw)) == 0 {
		w.WriteHeader(http.StatusUnauthorized)
		writePowerMessage(w, "Cần mật khẩu hệ thống.")
		return
	}

	stdin := append(append([]byte{}, pw...), '\n')
	defer zeroBytes(stdin)

	cmd := exec.Command("sudo", "-S", "-k", "-p", "", "--",
		"/usr/bin/systemd-run", "--system", "--uid=0", "--gid=0", "--no-block", "--collect",
		"/usr/bin/systemctl", verb)
	cmd.Stdin = bytes.NewReader(stdin)
	cmd.Env = sudoEnv()
	cmd.SysProcAttr = &syscall.SysProcAttr{Setsid: true}
	out, err := cmd.CombinedOutput()
	defer zeroBytes(out)
	if err != nil {
		text := strings.ToLower(string(out))
		if strings.Contains(text, "sorry") || strings.Contains(text, "password") {
			w.WriteHeader(http.StatusUnauthorized)
			writePowerMessage(w, "Mật khẩu không đúng.")
			return
		}
		w.WriteHeader(http.StatusBadGateway)
		writePowerMessage(w, "Không thực hiện được lệnh nguồn.")
		return
	}

	msg := "CM5 sẽ khởi động lại."
	if action == "poweroff" {
		msg = "CM5 sẽ tắt nguồn."
	}
	json.NewEncoder(w).Encode(map[string]interface{}{"success": true, "message": msg})
}

func sudoEnv() []string {
	env := make([]string, 0, 16)
	for _, e := range os.Environ() {
		if strings.HasPrefix(e, "DBUS_SESSION_BUS_ADDRESS=") ||
			strings.HasPrefix(e, "XDG_RUNTIME_DIR=") ||
			strings.HasPrefix(e, "XDG_SESSION_ID=") ||
			strings.HasPrefix(e, "XDG_SESSION_TYPE=") {
			continue
		}
		env = append(env, e)
	}
	return env
}

func writePowerMessage(w http.ResponseWriter, msg string) {
	_ = json.NewEncoder(w).Encode(map[string]string{"message": msg})
}

func zeroBytes(b []byte) {
	for i := range b {
		b[i] = 0
	}
}
