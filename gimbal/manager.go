package gimbal

import (
	"errors"
	"fmt"
	"io"
	"math"
	"strings"
	"sync"
	"time"

	"github.com/bluenviron/gomavlib/v3/pkg/dialects/common"
	"go.bug.st/serial"

	"DroneBridge/logger"
)

const (
	PathUART = "uart"
	PathPWM  = "pwm"

	DefaultPort = "/dev/ttyAMA4"

	tickPeriod   = 20 * time.Millisecond // 50 Hz, the protocol minimum
	replyTimeout = 500 * time.Millisecond
	startGrace   = 5 * time.Second // boot time for the gimbal and links
	settleTime   = 4 * time.Second // time allowed to reach a new angle
	followError  = 5.0             // degrees
	hbTimeout    = 3 * time.Second
	ackTimeout   = 1500 * time.Millisecond
	ackFailLimit = 2
	ackFailKept  = 30 * time.Second // then old failures are forgotten
)

// Config is the gimbal section of config.yaml.
type Config struct {
	Enabled  bool   `yaml:"enabled" json:"enabled"`
	Primary  string `yaml:"primary" json:"primary"` // "uart" or "pwm"; only that path is used
	UARTPort string `yaml:"uart_port" json:"uart_port"`

	PWM    PWMConfig `yaml:"pwm" json:"pwm"`
	Limits Limits    `yaml:"limits" json:"limits"`
}

// PWMConfig is how the gimbal is wired to the flight controller outputs.
type PWMConfig struct {
	Group    string `yaml:"group" json:"group"`       // "MAIN" or "AUX"
	Channels [4]int `yaml:"channels" json:"channels"` // 1-8: mode, sensitivity, pitch, yaw
	// Mode picks one of the gimbal's three common modes (M0/M1/M2) and
	// Sensitivity low/medium/high; both 1..3 (0 = medium).
	Mode        int `yaml:"mode" json:"mode"`
	Sensitivity int `yaml:"sensitivity" json:"sensitivity"`
}

// Limits are the angle limits applied to the gimbal, inside the mechanical range.
type Limits struct {
	PitchMin int `yaml:"pitch_min" json:"pitch_min"`
	PitchMax int `yaml:"pitch_max" json:"pitch_max"`
	YawMin   int `yaml:"yaw_min" json:"yaw_min"`
	YawMax   int `yaml:"yaw_max" json:"yaw_max"`
	// Roll is only controllable on the UART path.
	RollMin int `yaml:"roll_min" json:"roll_min"`
	RollMax int `yaml:"roll_max" json:"roll_max"`
}

// DefaultLimits is the full mechanical range of the C-20T.
func DefaultLimits() Limits {
	return Limits{PitchMin: PitchMin, PitchMax: PitchMax, YawMin: -YawLimit, YawMax: YawLimit, RollMin: -RollLimit, RollMax: RollLimit}
}

// PulseUS is the constant pulse (µs) that selects mode/sensitivity level 1..3.
func PulseUS(level int) int { return [3]int{1000, 1500, 2000}[level-1] }

// Normalize fills defaults and rejects invalid values.
func (c Config) Normalize() (Config, error) {
	if c.Primary == "" {
		c.Primary = PathUART
	}
	if c.UARTPort == "" {
		c.UARTPort = DefaultPort
	}
	if c.Primary != PathUART && c.Primary != PathPWM {
		return c, fmt.Errorf("primary must be %q or %q", PathUART, PathPWM)
	}
	if c.PWM.Group == "" {
		c.PWM.Group = "MAIN"
	}
	if c.PWM.Group != "MAIN" && c.PWM.Group != "AUX" {
		return c, errors.New("pwm.group must be MAIN or AUX")
	}
	if c.PWM.Channels == [4]int{} {
		c.PWM.Channels = [4]int{1, 2, 3, 4}
	}
	seen := map[int]bool{}
	for _, ch := range c.PWM.Channels {
		if ch < 1 || ch > 8 || seen[ch] {
			return c, errors.New("pwm.channels: 4 distinct channels 1-8 required")
		}
		seen[ch] = true
	}
	if c.PWM.Mode == 0 {
		c.PWM.Mode = 2
	}
	if c.PWM.Sensitivity == 0 {
		c.PWM.Sensitivity = 2
	}
	if c.PWM.Mode < 1 || c.PWM.Mode > 3 || c.PWM.Sensitivity < 1 || c.PWM.Sensitivity > 3 {
		return c, errors.New("pwm.mode and pwm.sensitivity must be 1..3")
	}
	if c.Limits == (Limits{}) {
		c.Limits = DefaultLimits()
	}
	if c.Limits.RollMin == 0 && c.Limits.RollMax == 0 {
		c.Limits.RollMin, c.Limits.RollMax = -RollLimit, RollLimit
	}
	l := c.Limits
	if l.RollMin < -RollLimit || l.RollMax > RollLimit || l.RollMin >= l.RollMax {
		return c, fmt.Errorf("roll limits must be inside %d..%d (min < max)", -RollLimit, RollLimit)
	}
	if l.PitchMin < PitchMin || l.PitchMax > PitchMax || l.PitchMin >= l.PitchMax ||
		l.YawMin < -YawLimit || l.YawMax > YawLimit || l.YawMin >= l.YawMax {
		return c, fmt.Errorf("limits must be inside pitch %d..%d, yaw %d..%d (min < max)", PitchMin, PitchMax, -YawLimit, YawLimit)
	}
	if !strings.HasPrefix(c.UARTPort, "/dev/tty") && !strings.HasPrefix(c.UARTPort, "/dev/serial/") {
		return c, errors.New("uart_port must be a serial device under /dev")
	}
	return c, nil
}

// Status is what the web UI shows.
type Status struct {
	Config   Config    `json:"config"`
	Active   string    `json:"active"` // "uart", "pwm" or "off"
	State    string    `json:"state"`  // "ok", "fault" or "idle"
	Error    string    `json:"error"`
	Feedback *Feedback `json:"feedback,omitempty"` // UART only
}

// Manager drives the configured control path and watches its health. It never
// switches to the other path by itself.
type Manager struct {
	mu   sync.Mutex
	cfg  Config
	stop chan struct{}
	done chan struct{}
	open func(name string) (io.ReadWriteCloser, error)

	port      io.ReadWriteCloser
	rx        []byte
	fb        Feedback
	fbAt      time.Time
	portErr   string
	tgt       target
	angleAt   time.Time // when the pitch angle target last changed
	started   time.Time
	hbAt      time.Time
	fault     string
	statusAt  time.Time // GIMBAL_DEVICE_ATTITUDE_STATUS from PX4
	ackDue    time.Time
	ackFails  int
	ackFailAt time.Time

	ackAt     time.Time // last gimbal COMMAND_ACK, also used by the tester
	ackResult common.MAV_RESULT
	shellOut  []byte // PX4 shell replies, used by the tester to read AUX outputs
}

// Default is the instance used by the forwarder and the web UI.
var Default = NewManager(openSerial)

func openSerial(name string) (io.ReadWriteCloser, error) {
	p, err := serial.Open(name, &serial.Mode{BaudRate: 115200})
	if err != nil {
		return nil, err
	}
	if err := p.SetReadTimeout(time.Millisecond); err != nil {
		p.Close()
		return nil, err
	}
	return p, nil
}

// NewManager creates a stopped manager.
func NewManager(open func(string) (io.ReadWriteCloser, error)) *Manager {
	return &Manager{open: open}
}

// Configure applies cfg, restarting the control loop.
func (m *Manager) Configure(cfg Config) error {
	cfg, err := cfg.Normalize()
	if err != nil {
		return err
	}
	m.Close()

	m.mu.Lock()
	defer m.mu.Unlock()
	m.cfg = cfg
	if !cfg.Enabled {
		return nil
	}
	m.reset(time.Now())
	m.stop, m.done = make(chan struct{}), make(chan struct{})
	go m.run(m.stop, m.done)
	logger.Info("[GIMBAL] enabled: path %s, UART %s", cfg.Primary, cfg.UARTPort)
	return nil
}

func (m *Manager) reset(now time.Time) {
	m.started = now
	m.tgt, m.angleAt = holdTarget(), time.Time{}
	m.rx, m.fbAt, m.portErr, m.fault = nil, time.Time{}, "", ""
	m.ackDue, m.ackFails = time.Time{}, 0
}

// Close stops the loop and releases the UART.
func (m *Manager) Close() {
	m.mu.Lock()
	stop, done := m.stop, m.done
	m.stop, m.done = nil, nil
	m.mu.Unlock()
	if stop != nil {
		close(stop)
		<-done
	}
}

func (m *Manager) run(stop <-chan struct{}, done chan<- struct{}) {
	defer close(done)
	ticker := time.NewTicker(tickPeriod)
	defer ticker.Stop()
	for {
		select {
		case <-stop:
			m.mu.Lock()
			m.closePort()
			m.mu.Unlock()
			return
		case now := <-ticker.C:
			m.mu.Lock()
			m.tick(now)
			m.mu.Unlock()
		}
	}
}

// HandleCommand records a gimbal command from the server. The caller still
// forwards it to PX4, which keeps the PWM output up to date. The returned ACK is
// non-nil only when PX4 cannot answer and the UART path carries out the command.
func (m *Manager) HandleCommand(msg interface{}) *common.MessageCommandAck {
	now := time.Now()
	m.mu.Lock()
	defer m.mu.Unlock()
	t, ok := targetFrom(msg)
	if m.stop == nil || !ok {
		return nil
	}
	t.at = now
	if t.pitch != m.tgt.pitch {
		m.angleAt = now
	}
	m.tgt = t

	var cmd common.MAV_CMD
	switch c := msg.(type) {
	case *common.MessageCommandLong:
		cmd = c.Command
	case *common.MessageCommandInt:
		cmd = c.Command
	default:
		return nil // setpoint streams are not acknowledged
	}
	px4Alive := now.Sub(m.hbAt) <= hbTimeout
	if px4Alive {
		if m.ackDue.IsZero() {
			m.ackDue = now.Add(ackTimeout)
		}
		return nil
	}
	if m.cfg.Primary == PathUART && !m.fbAt.IsZero() && now.Sub(m.fbAt) <= replyTimeout {
		return &common.MessageCommandAck{Command: cmd, Result: common.MAV_RESULT_ACCEPTED}
	}
	return nil
}

// ObservePX4 feeds autopilot messages into the PWM path health check.
func (m *Manager) ObservePX4(msg interface{}) {
	now := time.Now()
	m.mu.Lock()
	defer m.mu.Unlock()
	switch v := msg.(type) {
	case *common.MessageHeartbeat:
		m.hbAt = now
	case *common.MessageSerialControl:
		if v.Device == common.SERIAL_CONTROL_DEV_SHELL && int(v.Count) <= len(v.Data) && len(m.shellOut) < 8192 {
			m.shellOut = append(m.shellOut, v.Data[:v.Count]...)
		}
	case *common.MessageGimbalDeviceAttitudeStatus:
		m.statusAt = now
	case *common.MessageCommandAck:
		if v.Command != common.MAV_CMD_DO_GIMBAL_MANAGER_PITCHYAW && v.Command != common.MAV_CMD_DO_MOUNT_CONTROL {
			return
		}
		m.ackDue, m.ackAt, m.ackResult = time.Time{}, now, v.Result
		// DENIED and TEMPORARILY_REJECTED mean someone else holds control, not
		// that the path is broken.
		switch v.Result {
		case common.MAV_RESULT_ACCEPTED:
			m.ackFails = 0
		case common.MAV_RESULT_FAILED, common.MAV_RESULT_UNSUPPORTED:
			m.ackFails, m.ackFailAt = m.ackFails+1, now
		}
	}
}

func (m *Manager) lastGimbalAck() (common.MAV_RESULT, time.Time) {
	m.mu.Lock()
	defer m.mu.Unlock()
	return m.ackResult, m.ackAt
}

// takeShell returns the shell output collected so far and clears it.
func (m *Manager) takeShell() []byte {
	m.mu.Lock()
	defer m.mu.Unlock()
	out := m.shellOut
	m.shellOut = nil
	return out
}

// Status returns a snapshot for the web UI.
func (m *Manager) Status() Status {
	m.mu.Lock()
	defer m.mu.Unlock()
	s := Status{Config: m.cfg, Active: "off", State: "idle"}
	if m.stop == nil {
		return s
	}
	s.Active, s.State, s.Error = m.cfg.Primary, "ok", m.fault
	if m.fault != "" {
		s.State = "fault"
	}
	if !m.fbAt.IsZero() && time.Since(m.fbAt) <= replyTimeout {
		fb := m.fb
		s.Feedback = &fb
	}
	return s
}

func (m *Manager) closePort() {
	if m.port != nil {
		m.port.Close()
		m.port = nil
	}
}

func (m *Manager) exchange(now time.Time) {
	if m.port == nil {
		p, err := m.open(m.cfg.UARTPort)
		if err != nil {
			m.portErr = err.Error()
			return
		}
		m.port, m.rx, m.portErr = p, nil, ""
	}
	if _, err := m.port.Write(m.tgt.packet(now)); err != nil {
		m.portErr = err.Error()
		m.closePort()
		return
	}
	buf := make([]byte, 256)
	n, err := m.port.Read(buf)
	if err != nil && !errors.Is(err, io.EOF) {
		m.portErr = err.Error()
		m.closePort()
		return
	}
	fb, rest := parseReply(append(m.rx, buf[:n]...))
	m.rx = append([]byte(nil), rest...)
	if fb != nil {
		m.fb, m.fbAt = *fb, now
	}
}

// uartFault returns why the UART path is not working, or "" when it is.
func (m *Manager) uartFault(now time.Time) string {
	switch {
	case m.portErr != "":
		return "không mở/ghi được cổng: " + m.portErr
	case m.fbAt.IsZero() || now.Sub(m.fbAt) > replyTimeout:
		return "gimbal không trả lời"
	case m.fb.HWError != 0:
		return fmt.Sprintf("gimbal báo lỗi phần cứng %d", m.fb.HWError)
	case m.fb.State == stateStop || m.fb.State == stateProt || m.fb.State == stateInit:
		return fmt.Sprintf("gimbal chưa sẵn sàng (trạng thái %d)", m.fb.State)
	case !math.IsNaN(m.tgt.pitch) && !m.angleAt.IsZero() && now.Sub(m.angleAt) > settleTime &&
		math.Abs(m.fb.Pitch-math.Max(PitchMin, math.Min(PitchMax, m.tgt.pitch))) > followError:
		return fmt.Sprintf("gimbal không bám góc pitch (đặt %.1f, đo %.1f)", m.tgt.pitch, m.fb.Pitch)
	}
	return ""
}

// pwmFault covers what the CM5 can observe. The PWM wires give no feedback, so a
// broken signal wire cannot be detected.
func (m *Manager) pwmFault(now time.Time) string {
	if !m.ackDue.IsZero() && now.After(m.ackDue) {
		m.ackDue = time.Time{}
		m.ackFails, m.ackFailAt = m.ackFails+1, now
	}
	if m.ackFails > 0 && now.Sub(m.ackFailAt) > ackFailKept {
		m.ackFails = 0
	}
	switch {
	case now.Sub(m.hbAt) > hbTimeout:
		return "mất heartbeat PX4"
	case !m.statusAt.IsZero() && now.Sub(m.statusAt) > hbTimeout:
		return "driver gimbal PX4 ngừng báo trạng thái"
	case m.ackFails >= ackFailLimit:
		return "PX4 từ chối hoặc không trả lời lệnh gimbal"
	}
	return ""
}

// tick sends on UART when that is the chosen path, then judges the path's health.
// UART packets override PWM inside the gimbal, so PWM mode sends none.
func (m *Manager) tick(now time.Time) {
	uart := m.cfg.Primary == PathUART
	if uart {
		m.exchange(now)
	}
	if now.Sub(m.started) < startGrace {
		return
	}
	why := ""
	if uart {
		why = m.uartFault(now)
	} else {
		why = m.pwmFault(now)
	}
	if why != m.fault {
		if why != "" {
			logger.Warn("[GIMBAL] %s: %s", m.cfg.Primary, why)
		} else {
			logger.Info("[GIMBAL] %s: ok", m.cfg.Primary)
		}
		m.fault = why
	}
}
