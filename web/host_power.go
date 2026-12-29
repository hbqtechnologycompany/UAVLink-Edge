package web

import (
	"bytes"
	"context"
	"encoding/json"
	"errors"
	"io"
	"log"
	"net/http"
	"os"
	"os/exec"
	"os/user"
	"path/filepath"
	"strings"
	"syscall"
	"time"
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

	if status, err := verifyHostPassword(pw); err != nil {
		w.WriteHeader(status)
		writePowerMessage(w, err.Error())
		return
	}
	if err := runRegistration(pw); err != nil {
		w.WriteHeader(http.StatusBadGateway)
		writePowerMessage(w, "Đăng ký thất bại: "+err.Error())
		return
	}

	json.NewEncoder(w).Encode(map[string]interface{}{
		"success": true,
		"message": "Đăng ký thành công. DroneBridge đang khởi động lại.",
	})
	// Secret mới chỉ được nạp lúc khởi động. Thoát để Docker (restart: unless-stopped)
	// hoặc systemd (Restart=always) chạy lại, sau khi trình duyệt đã nhận phản hồi.
	time.AfterFunc(time.Second, func() { os.Exit(0) })
}

// verifyHostPassword checks the password against sudo on the host.
func verifyHostPassword(pw []byte) (int, error) {
	argv, err := hostSudoArgv("true")
	if err != nil {
		return http.StatusInternalServerError, err
	}
	if out, err := runWithPassword(context.Background(), argv, pw); err != nil {
		log.Printf("[REGISTER] sudo check failed: %v: %s", err, strings.TrimSpace(string(out)))
		return http.StatusUnauthorized, errors.New("Mật khẩu không đúng hoặc user không có quyền sudo.")
	}
	return http.StatusOK, nil
}

// runRegistration runs this same binary with --register. In a container the process is
// already root and must stay inside it; natively sudo is needed to write .drone_secret.
func runRegistration(pw []byte) error {
	exe, err := os.Executable()
	if err != nil {
		return err
	}
	cfgPath, err := filepath.Abs(resolveAppConfigPath())
	if err != nil {
		return err
	}
	argv := []string{exe, "--config", cfgPath, "--register"}
	if !inContainer() {
		if argv, err = hostSudoArgv(argv...); err != nil {
			return err
		}
	}
	ctx, cancel := context.WithTimeout(context.Background(), 45*time.Second)
	defer cancel()
	out, err := runWithPassword(ctx, argv, pw)
	if err == nil {
		return nil
	}
	log.Printf("[REGISTER] failed: %v\n%s", err, out)
	return errors.New(registrationFailure(string(out), err))
}

// registrationFailure picks the reason printed by main.go out of the child's log.
func registrationFailure(out string, err error) string {
	const marker = "Registration failed: "
	if i := strings.LastIndex(out, marker); i >= 0 {
		line, _, _ := strings.Cut(out[i+len(marker):], "\n")
		return strings.TrimSpace(line)
	}
	return err.Error() + " (xem log dronebridge)"
}

func runWithPassword(ctx context.Context, argv []string, pw []byte) ([]byte, error) {
	stdin := append(append([]byte{}, pw...), '\n')
	defer zeroBytes(stdin)
	cmd := exec.CommandContext(ctx, argv[0], argv[1:]...)
	cmd.Stdin = bytes.NewReader(stdin)
	cmd.Env = sudoEnv()
	cmd.SysProcAttr = &syscall.SysProcAttr{Setsid: true}
	return cmd.CombinedOutput()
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

	argv, err := hostSudoArgv("/usr/bin/systemd-run", "--system", "--uid=0", "--gid=0",
		"--no-block", "--collect", "/usr/bin/systemctl", verb)
	if err != nil {
		w.WriteHeader(http.StatusInternalServerError)
		writePowerMessage(w, err.Error())
		return
	}
	cmd := exec.Command(argv[0], argv[1:]...)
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

func inContainer() bool {
	_, err := os.Stat("/.dockerenv")
	return err == nil
}

// hostSudoArgv dựng lệnh sudo đọc mật khẩu từ stdin. Root gọi sudo thì không bị
// hỏi mật khẩu, nên khi đang là root phải hạ xuống user thường trước. Trong
// container (cần pid: host) thì chạy trên máy chủ qua nsenter.
func hostSudoArgv(args ...string) ([]string, error) {
	argv := []string{"sudo", "-S", "-k", "-p", "", "--"}
	if os.Geteuid() == 0 {
		name := os.Getenv("DRONEBRIDGE_SUDO_USER")
		if name == "" {
			if u, err := user.LookupId("1000"); err == nil {
				name = u.Username
			}
		}
		if name == "" || name == "root" {
			return nil, errors.New("Chưa đặt DRONEBRIDGE_SUDO_USER để kiểm tra mật khẩu.")
		}
		argv = append([]string{"runuser", "-u", name, "--"}, argv...)
	}
	if inContainer() {
		argv = append([]string{"nsenter", "-t", "1", "-m", "-u", "-i", "-n", "-p", "--"}, argv...)
	}
	return append(argv, args...), nil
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
