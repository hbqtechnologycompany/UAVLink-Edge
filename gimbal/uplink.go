package gimbal

import (
	"sync"
	"time"
)

// Uplink says where the gimbal state sent to the server must come from.
//
// Mode is "uart" whenever the UART path is the one in use, either as the saved
// path or in a running UART test. Then the CM5 is the only source: the server
// gets the gimbal messages from the CM5 and PX4's own gimbal messages are
// withheld, even while the gimbal is briefly silent. Any other mode ("pwm" or
// "off") leaves everything to PX4.
type Uplink struct {
	Mode     string
	Feedback *Feedback // nil when the gimbal has not replied recently
	Limits   Limits
	Testing  bool // a test session owns the gimbal, so server commands must wait
}

// CurrentUplink returns the uplink source for the default manager and tester.
func CurrentUplink() Uplink { return DefaultTester.uplink(Default) }

func (t *Tester) uplink(mgr *Manager) Uplink {
	t.snapMu.RLock()
	s := t.snap
	t.snapMu.RUnlock()
	if s != nil && s.path == PathUART {
		u := Uplink{Mode: PathUART, Limits: s.resume.Limits, Testing: true}
		if u.Limits == (Limits{}) {
			u.Limits = DefaultLimits()
		}
		s.mu.Lock()
		if !s.fbAt.IsZero() && time.Since(s.fbAt) <= replyTimeout {
			fb := s.fb
			u.Feedback = &fb
		}
		s.mu.Unlock()
		return u
	}
	st := mgr.Status()
	return Uplink{Mode: st.Active, Feedback: st.Feedback, Limits: st.Config.Limits}
}

// UplinkReport is what the CM5 last sent to the server, for diagnosis.
type UplinkReport struct {
	Source string            `json:"source"` // "uart" = CM5 publishes, otherwise PX4
	At     time.Time         `json:"at"`     // last attitude message
	Roll   float64           `json:"roll_deg"`
	Pitch  float64           `json:"pitch_deg"`
	Yaw    float64           `json:"yaw_deg"` // motor yaw, relative to the airframe
	CamYaw float64           `json:"camera_yaw_deg"`
	Q      [4]float32        `json:"q"` // w, x, y, z as sent
	Sent   map[string]uint64 `json:"sent"`
}

var uplinkLog struct {
	mu sync.Mutex
	r  UplinkReport
}

// NoteUplink records one message published to the server.
func NoteUplink(name string) {
	uplinkLog.mu.Lock()
	defer uplinkLog.mu.Unlock()
	if uplinkLog.r.Sent == nil {
		uplinkLog.r.Sent = map[string]uint64{}
	}
	uplinkLog.r.Sent[name]++
}

// NoteUplinkAttitude records the attitude that was just published.
func NoteUplinkAttitude(fb Feedback, q [4]float32) {
	uplinkLog.mu.Lock()
	defer uplinkLog.mu.Unlock()
	uplinkLog.r.At = time.Now()
	uplinkLog.r.Roll, uplinkLog.r.Pitch, uplinkLog.r.Yaw, uplinkLog.r.CamYaw = fb.Roll, fb.Pitch, fb.MotorYaw, fb.Yaw
	uplinkLog.r.Q = q
}

// LastUplink returns the report, with the current source.
func LastUplink() UplinkReport {
	src := CurrentUplink().Mode
	uplinkLog.mu.Lock()
	defer uplinkLog.mu.Unlock()
	r := uplinkLog.r
	r.Source = src
	r.Sent = make(map[string]uint64, len(uplinkLog.r.Sent))
	for k, v := range uplinkLog.r.Sent {
		r.Sent[k] = v
	}
	return r
}
