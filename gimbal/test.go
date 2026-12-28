package gimbal

import (
	"errors"
	"fmt"
	"io"
	"math"
	"sync"
	"time"

	"github.com/bluenviron/gomavlib/v3/pkg/dialects/common"
	"github.com/bluenviron/gomavlib/v3/pkg/message"

	"DroneBridge/logger"
)

// testIdle ends a forgotten test so it cannot keep the gimbal for ever.
const testIdle = time.Minute

// The CM5 sends PX4 commands as this system/component (the forwarder's listener
// node), so gimbal control has to be claimed for exactly these IDs.
const senderSystem, senderComponent = 255, 190

// TestResult reports what a test could observe.
type TestResult struct {
	OK       bool      `json:"ok"`
	Message  string    `json:"message"`
	Feedback *Feedback `json:"feedback,omitempty"`
}

// Tester moves the gimbal on one chosen path without touching the saved
// settings. The saved path is paused while a test is running.
type Tester struct {
	mu   sync.Mutex
	mgr  *Manager
	wait time.Duration // time given to the gimbal before judging
	sess *session

	// snap mirrors sess for readers that must never wait for a running test
	// (Move holds mu while it waits for the gimbal).
	snapMu sync.RWMutex
	snap   *session
}

type session struct {
	path, port string
	resume     Config // manager settings to restore afterwards
	send       func(message.Message) error
	system     uint8
	idle       *time.Timer

	mu   sync.Mutex // guards the UART fields
	tgt  target
	fb   Feedback
	fbAt time.Time
	err  error
	stop chan struct{}
	done chan struct{}
}

// DefaultTester tests the gimbal managed by Default.
var DefaultTester = NewTester(Default)

// NewTester returns a tester for mgr.
func NewTester(mgr *Manager) *Tester {
	return &Tester{mgr: mgr, wait: 3 * time.Second}
}

// Active reports whether a test currently holds the gimbal.
func (t *Tester) Active() bool {
	t.mu.Lock()
	defer t.mu.Unlock()
	return t.sess != nil
}

// Move points the gimbal to pitch/yaw/roll degrees over path ("uart" or "pwm").
// Roll can only be controlled over UART.
// send and system are used to reach PX4 and are only needed for "pwm".
func (t *Tester) Move(path, port string, pitch, yaw, roll float64, send func(message.Message) error, system uint8) (TestResult, error) {
	t.mu.Lock()
	defer t.mu.Unlock()
	if err := t.prepare(path, port, pitch, yaw, roll, send, system); err != nil {
		return TestResult{}, err
	}
	return t.apply(pitch, yaw, roll)
}

// Live is the continuous test mode: the gimbal follows pitch/yaw/roll as they
// change, so it sends the target and returns at once without waiting for the
// gimbal to arrive. The first call opens the session; Reset ends it.
func (t *Tester) Live(path, port string, pitch, yaw, roll float64, send func(message.Message) error, system uint8) (TestResult, error) {
	t.mu.Lock()
	defer t.mu.Unlock()
	if err := t.prepare(path, port, pitch, yaw, roll, send, system); err != nil {
		return TestResult{}, err
	}
	return t.follow(pitch, yaw, roll)
}

// prepare validates the target and makes sure a session exists on path.
func (t *Tester) prepare(path, port string, pitch, yaw, roll float64, send func(message.Message) error, system uint8) error {
	if !(pitch >= PitchMin && pitch <= PitchMax && yaw >= -YawLimit && yaw <= YawLimit) {
		return fmt.Errorf("giới hạn: pitch %d..%d, yaw %d..%d", PitchMin, PitchMax, -YawLimit, YawLimit)
	}
	if !(roll >= -RollLimit && roll <= RollLimit) {
		return fmt.Errorf("giới hạn: roll %d..%d", -RollLimit, RollLimit)
	}
	if path == PathPWM && roll != 0 {
		return errors.New("roll không điều khiển được qua PWM, chỉ có qua UART")
	}
	if path != PathUART && path != PathPWM {
		return errors.New("đường test phải là uart hoặc pwm")
	}
	if t.sess != nil && (t.sess.path != path || t.sess.port != port) {
		t.end()
	}
	if t.sess == nil {
		if err := t.begin(path, port, send, system); err != nil {
			return err
		}
	}
	t.sess.idle.Reset(testIdle)
	return nil
}

// Reset returns the gimbal to 0/0, then hands it back to the saved settings.
func (t *Tester) Reset() (TestResult, error) {
	t.mu.Lock()
	defer t.mu.Unlock()
	if t.sess == nil {
		return TestResult{}, errors.New("chưa có phiên test nào")
	}
	res, err := t.apply(0, 0, 0)
	t.end()
	return res, err
}

// Abort ends a test without moving the gimbal, before settings are changed.
func (t *Tester) Abort() {
	t.mu.Lock()
	defer t.mu.Unlock()
	if t.sess != nil {
		t.end()
	}
}

func (t *Tester) begin(path, port string, send func(message.Message) error, system uint8) error {
	s := &session{path: path, port: port, send: send, system: system, resume: t.mgr.Status().Config}
	t.mgr.Close() // UART packets would override PWM, and the port must be free

	switch path {
	case PathUART:
		p, err := t.mgr.open(port)
		if err != nil {
			t.restore(s.resume)
			return fmt.Errorf("không mở được %s: %w", port, err)
		}
		s.tgt, s.stop, s.done = holdTarget(), make(chan struct{}), make(chan struct{})
		go s.run(p)
	case PathPWM:
		if err := s.command(common.MAV_CMD_DO_GIMBAL_MANAGER_CONFIGURE, senderSystem, senderComponent, -1, -1); err != nil {
			t.restore(s.resume)
			return err
		}
	}
	s.idle = time.AfterFunc(testIdle, func() {
		if _, err := t.Reset(); err == nil {
			logger.Info("[GIMBAL] idle test ended")
		}
	})
	t.sess = s
	t.snapMu.Lock()
	t.snap = s
	t.snapMu.Unlock()
	return nil
}

func (t *Tester) end() {
	s := t.sess
	t.sess = nil
	t.snapMu.Lock()
	t.snap = nil
	t.snapMu.Unlock()
	s.idle.Stop()
	switch s.path {
	case PathUART:
		close(s.stop)
		<-s.done
	case PathPWM:
		// -3: give up control if we hold it.
		if err := s.command(common.MAV_CMD_DO_GIMBAL_MANAGER_CONFIGURE, -3, -3, -1, -1); err != nil {
			logger.Warn("[GIMBAL] release control: %v", err)
		}
	}
	t.restore(s.resume)
}

func (t *Tester) restore(cfg Config) {
	if cfg.Enabled {
		if err := t.mgr.Configure(cfg); err != nil {
			logger.Warn("[GIMBAL] restore after test: %v", err)
		}
	}
}

func (s *session) command(cmd common.MAV_CMD, p ...float32) error {
	if s.send == nil {
		return errors.New("chưa có kết nối tới PX4")
	}
	p = append(p, make([]float32, 7-len(p))...)
	return s.send(&common.MessageCommandLong{
		TargetSystem: s.system, TargetComponent: 1, Command: cmd,
		Param1: p[0], Param2: p[1], Param3: p[2], Param4: p[3], Param5: p[4], Param6: p[5], Param7: p[6],
	})
}

// follow sets the target without waiting for the gimbal.
func (t *Tester) follow(pitch, yaw, roll float64) (TestResult, error) {
	s := t.sess
	if s.path == PathPWM {
		nan := float32(math.NaN())
		flags := float32(common.GIMBAL_MANAGER_FLAGS_ROLL_LOCK | common.GIMBAL_MANAGER_FLAGS_PITCH_LOCK)
		if err := s.command(common.MAV_CMD_DO_GIMBAL_MANAGER_PITCHYAW, float32(pitch), float32(yaw), nan, nan, flags); err != nil {
			return TestResult{}, err
		}
		return TestResult{OK: true, Message: "Đã gửi lệnh xuống PX4"}, nil
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	s.tgt = target{pitch: pitch, yaw: yaw, roll: roll, pitchRate: math.NaN(), yawRate: math.NaN(), at: time.Now()}
	switch {
	case s.err != nil:
		return TestResult{Message: "Lỗi cổng serial: " + s.err.Error()}, nil
	case s.fbAt.IsZero() || time.Since(s.fbAt) > replyTimeout:
		return TestResult{Message: "Gimbal chưa trả lời"}, nil
	}
	fb := s.fb
	return TestResult{OK: true, Message: "Gimbal đang bám theo", Feedback: &fb}, nil
}

func (t *Tester) apply(pitch, yaw, roll float64) (TestResult, error) {
	s := t.sess
	if s.path == PathPWM {
		sent := time.Now()
		nan := float32(math.NaN())
		flags := float32(common.GIMBAL_MANAGER_FLAGS_ROLL_LOCK | common.GIMBAL_MANAGER_FLAGS_PITCH_LOCK)
		if err := s.command(common.MAV_CMD_DO_GIMBAL_MANAGER_PITCHYAW, float32(pitch), float32(yaw), nan, nan, flags); err != nil {
			return TestResult{}, err
		}
		time.Sleep(t.wait)
		result, at := t.mgr.lastGimbalAck()
		switch {
		case at.Before(sent):
			return TestResult{Message: "PX4 không trả lời lệnh"}, nil
		case result != common.MAV_RESULT_ACCEPTED:
			return TestResult{Message: "PX4 từ chối: " + result.String()}, nil
		}
		return t.checkOutputs(pitch, yaw, s.resume.Limits), nil
	}

	s.mu.Lock()
	s.tgt = target{pitch: pitch, yaw: yaw, roll: roll, pitchRate: math.NaN(), yawRate: math.NaN(), at: time.Now()}
	s.mu.Unlock()
	time.Sleep(t.wait)

	s.mu.Lock()
	defer s.mu.Unlock()
	switch {
	case s.err != nil:
		return TestResult{Message: "Lỗi cổng serial: " + s.err.Error()}, nil
	case s.fbAt.IsZero() || time.Since(s.fbAt) > replyTimeout:
		return TestResult{Message: "Gimbal không trả lời. Kiểm tra TX/RX, GND, nguồn và cổng."}, nil
	}
	fb := s.fb
	if math.Abs(fb.Pitch-pitch) > followError {
		return TestResult{Message: fmt.Sprintf("Gimbal trả lời nhưng pitch chưa tới (đặt %.1f°, đo %.1f°)", pitch, fb.Pitch), Feedback: &fb}, nil
	}
	if math.Abs(fb.Roll-roll) > followError {
		return TestResult{Message: fmt.Sprintf("Gimbal trả lời nhưng roll chưa tới (đặt %.1f°, đo %.1f°)", roll, fb.Roll), Feedback: &fb}, nil
	}
	return TestResult{OK: true, Message: "Gimbal đã tới góc yêu cầu", Feedback: &fb}, nil
}

func (s *session) run(p io.ReadWriteCloser) {
	defer close(s.done)
	defer p.Close()
	ticker := time.NewTicker(tickPeriod)
	defer ticker.Stop()
	buf := make([]byte, 256)
	var rx []byte
	for {
		select {
		case <-s.stop:
			return
		case now := <-ticker.C:
			s.mu.Lock()
			packet := s.tgt.packet(now)
			s.mu.Unlock()
			_, err := p.Write(packet)
			n := 0
			if err == nil {
				if n, err = p.Read(buf); errors.Is(err, io.EOF) {
					err = nil
				}
			}
			fb, rest := parseReply(append(rx, buf[:n]...))
			rx = append([]byte(nil), rest...)
			s.mu.Lock()
			s.err = err
			if fb != nil {
				s.fb, s.fbAt = *fb, now
			}
			s.mu.Unlock()
		}
	}
}
