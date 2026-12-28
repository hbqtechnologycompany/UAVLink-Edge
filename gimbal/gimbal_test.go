package gimbal

import (
	"encoding/binary"
	"encoding/hex"
	"io"
	"math"
	"strings"
	"testing"
	"time"

	"github.com/bluenviron/gomavlib/v3/pkg/dialects/common"
	"github.com/bluenviron/gomavlib/v3/pkg/message"
)

// Example packets from appendix 4 of the protocol document.
func TestPacketsMatchDocument(t *testing.T) {
	got := hex.EncodeToString(buildPacket([3]axis{{lock, ctlAngle, 0}, {lock, ctlRate, 0}, {follow, ctlRate, 0}}))
	want := "a95b2000100000900000800000" + strings.Repeat("00", 25) + "61ba"
	if got != want {
		t.Fatalf("packet = %s, want %s", got, want)
	}
	reply, _ := hex.DecodeString("b59a24001921ffff0000feff09008c35b90152c95f00feff52cd")
	fb, rest := parseReply(append([]byte{0, 0xB5}, reply...))
	if fb == nil || fb.State != 4 || fb.Pitch != 137.08 || fb.Yaw != 4.41 || len(rest) != 0 {
		t.Fatalf("parseReply = %+v, rest %d", fb, len(rest))
	}
	if fb.MotorPitch != -139.98 || fb.MotorRoll != 0.95 || fb.MotorYaw != -0.02 {
		t.Fatalf("motor angles = %+v", fb)
	}
}

func TestTargetFrom(t *testing.T) {
	nan := float32(math.NaN())
	got, ok := targetFrom(&common.MessageCommandLong{Command: common.MAV_CMD_DO_GIMBAL_MANAGER_PITCHYAW, Param1: -30, Param2: 10, Param3: nan, Param4: nan})
	if !ok || got.pitch != -30 || got.yaw != 10 {
		t.Fatalf("pitchyaw = %+v %v", got, ok)
	}
	if _, ok := targetFrom(&common.MessageCommandLong{Command: common.MAV_CMD_COMPONENT_ARM_DISARM}); ok {
		t.Fatal("arm command must be ignored")
	}
}

func TestStaleRateStops(t *testing.T) {
	now := time.Now()
	tg := holdTarget()
	tg.pitchRate, tg.at = 20, now
	rate := func(at time.Time) int16 { return int16(binary.LittleEndian.Uint16(tg.packet(at)[8:])) }
	if rate(now) != 200 || rate(now.Add(2*rateTimeout)) != 0 {
		t.Fatalf("rate fresh=%d stale=%d", rate(now), rate(now.Add(2*rateTimeout)))
	}
}

// fakeGimbal answers every packet while alive.
type fakeGimbal struct {
	alive   bool
	writes  int
	pending []byte
}

func (f *fakeGimbal) Write(p []byte) (int, error) {
	f.writes++
	if f.alive {
		r := make([]byte, rxLen)
		r[0], r[1], r[2], r[4] = 0xB5, 0x9A, 39, 4<<1
		binary.BigEndian.PutUint16(r[rxLen-2:], crc16(r[:rxLen-2]))
		f.pending = r
	}
	return len(p), nil
}

func (f *fakeGimbal) Read(p []byte) (int, error) {
	n := copy(p, f.pending)
	f.pending = nil
	return n, nil
}

func (f *fakeGimbal) Close() error { return nil }

// drive runs the loop on a simulated clock.
func drive(m *Manager, now *time.Time, d time.Duration, px4Alive bool) {
	for end := now.Add(d); now.Before(end); *now = now.Add(tickPeriod) {
		if px4Alive {
			m.hbAt = *now
		}
		m.tick(*now)
	}
}

func newSim(primary string, g *fakeGimbal) (*Manager, *time.Time) {
	m := NewManager(func(string) (io.ReadWriteCloser, error) { return g, nil })
	m.cfg = Config{Enabled: true, Primary: primary, UARTPort: DefaultPort}
	now := time.Now()
	m.reset(now)
	m.stop = make(chan struct{})
	return m, &now
}

func TestUARTPathReportsFaultWithoutSwitching(t *testing.T) {
	g := &fakeGimbal{alive: true}
	m, now := newSim(PathUART, g)
	drive(m, now, 10*time.Second, true)
	if s := m.Status(); s.Active != PathUART || s.State != "ok" {
		t.Fatalf("healthy: %+v", s)
	}
	g.alive = false
	before := g.writes
	drive(m, now, 3*time.Second, true)
	if s := m.Status(); s.Active != PathUART || s.State != "fault" || g.writes == before {
		t.Fatalf("silent gimbal: %+v", s)
	}
}

func TestPWMPathNeverUsesUART(t *testing.T) {
	g := &fakeGimbal{alive: true}
	m, now := newSim(PathPWM, g)
	drive(m, now, 10*time.Second, true)
	drive(m, now, 6*time.Second, false)
	if s := m.Status(); s.Active != PathPWM || s.State != "fault" || g.writes != 0 {
		t.Fatalf("PX4 lost: %+v, writes = %d", s, g.writes)
	}
	drive(m, now, time.Second, true)
	if s := m.Status(); s.State != "ok" {
		t.Fatalf("PX4 back: %+v", s)
	}
}

func TestDeniedIsNotAPathFault(t *testing.T) {
	m, now := newSim(PathPWM, &fakeGimbal{})
	for i := 0; i < 3; i++ {
		m.ObservePX4(&common.MessageCommandAck{Command: common.MAV_CMD_DO_GIMBAL_MANAGER_PITCHYAW, Result: common.MAV_RESULT_DENIED})
	}
	drive(m, now, 8*time.Second, true)
	if s := m.Status(); s.State != "ok" {
		t.Fatalf("status = %+v", s)
	}
}

func TestTesterMovesAndRestores(t *testing.T) {
	g := &fakeGimbal{alive: true}
	m := NewManager(func(string) (io.ReadWriteCloser, error) { return g, nil })
	defer m.Close()
	if err := m.Configure(Config{Enabled: true, Primary: PathPWM}); err != nil {
		t.Fatal(err)
	}
	tester := NewTester(m)
	tester.wait = 300 * time.Millisecond

	res, err := tester.Move(PathUART, DefaultPort, 0, 0, 0, nil, 1)
	if err != nil || !res.OK || m.Status().Active != "off" {
		t.Fatalf("uart test: %+v %v, manager %s", res, err, m.Status().Active)
	}
	if _, err := tester.Reset(); err != nil || tester.Active() || m.Status().Active != PathPWM {
		t.Fatalf("reset: %v, manager %s", err, m.Status().Active)
	}

	var sent []*common.MessageCommandLong
	main3, age := "1500", "0.001"
	send := func(msg message.Message) error {
		if sc, ok := msg.(*common.MessageSerialControl); ok {
			var out string
			switch line := string(sc.Data[:sc.Count]); {
			case strings.Contains(line, "PWM_MAIN"):
				out = "x + PWM_MAIN_FUNC3 [1,2] : 421\r\nx + PWM_MAIN_FUNC4 [1,2] : 422\r\n"
			case strings.Contains(line, "PWM_AUX"):
				out = "x   PWM_AUX_FUNC1 [826,1074] : 0\r\n"
			default: // a stale AUX group next to the live MAIN group
				out = "timestamp: 1 (220.69 seconds ago)\n noutputs: 9\n output: [1500, 1500, 1500, 1500]\n" +
					"timestamp: 2 (" + age + " seconds ago)\n noutputs: 8\n output: [1500, 1500, " + main3 + ", 1500, 0]\n"
			}
			for len(out) > 0 {
				reply := &common.MessageSerialControl{Device: common.SERIAL_CONTROL_DEV_SHELL}
				reply.Count = uint8(copy(reply.Data[:], out))
				out = out[reply.Count:]
				m.ObservePX4(reply)
			}
			return nil
		}
		c := msg.(*common.MessageCommandLong)
		sent = append(sent, c)
		if c.Command == common.MAV_CMD_DO_GIMBAL_MANAGER_PITCHYAW {
			go func() {
				time.Sleep(10 * time.Millisecond)
				m.ObservePX4(&common.MessageCommandAck{Command: c.Command, Result: common.MAV_RESULT_ACCEPTED})
			}()
		}
		return nil
	}
	res, err = tester.Move(PathPWM, DefaultPort, -30, 0, 0, send, 1)
	if err != nil || res.OK {
		t.Fatalf("output stuck at neutral must fail: %+v %v", res, err)
	}
	main3, age = "1333", "220.6"
	res, err = tester.Move(PathPWM, DefaultPort, -30, 0, 0, send, 1)
	if err != nil || res.OK {
		t.Fatalf("stale output must fail: %+v %v", res, err)
	}
	age = "0.001"
	res, err = tester.Move(PathPWM, DefaultPort, -30, 0, 0, send, 1)
	if err != nil || !res.OK || !strings.Contains(res.Message, "MAIN3 (pitch) = 1333") {
		t.Fatalf("pwm test: %+v %v", res, err)
	}
	if _, err := tester.Reset(); err != nil {
		t.Fatal(err)
	}
	if first := sent[0]; first.Command != common.MAV_CMD_DO_GIMBAL_MANAGER_CONFIGURE || first.Param1 != 255 || first.Param2 != 190 {
		t.Fatalf("control must be claimed for the CM5 sender IDs: %+v", first)
	}
	zero, last := sent[len(sent)-2], sent[len(sent)-1]
	if zero.Param1 != 0 || zero.Param2 != 0 || last.Command != common.MAV_CMD_DO_GIMBAL_MANAGER_CONFIGURE || last.Param1 != -3 {
		t.Fatalf("reset must send 0/0 then release control: %+v %+v", zero, last)
	}
	if _, err := tester.Move(PathUART, DefaultPort, PitchMax+1, 0, 0, nil, 1); err == nil {
		t.Fatal("out of range pitch accepted")
	}
}

func TestAnglesStayInsideMechanicalRange(t *testing.T) {
	tg := target{pitch: 200, yaw: -300, pitchRate: math.NaN(), yawRate: math.NaN(), at: time.Now()}
	p := tg.packet(time.Now())
	pitch := int16(binary.LittleEndian.Uint16(p[8:]))
	yaw := int16(binary.LittleEndian.Uint16(p[11:]))
	if pitch != PitchMax*100 || yaw != -YawLimit*100 {
		t.Fatalf("pitch %d yaw %d", pitch, yaw)
	}
}

// Full mechanical range over PWM: one plain angle command, and a read-back that
// flags PX4 folding the pitch (yaw pin leaving 1500 us while yaw is 0).
func TestPWMFullPitchRange(t *testing.T) {
	m := NewManager(func(string) (io.ReadWriteCloser, error) { return &fakeGimbal{}, nil })
	defer m.Close()
	tester := NewTester(m)
	tester.wait = 200 * time.Millisecond

	pitchUS, yawUS := "1983", "1500"
	var cmds []*common.MessageCommandLong
	send := func(msg message.Message) error {
		if sc, ok := msg.(*common.MessageSerialControl); ok {
			var out string
			if strings.Contains(string(sc.Data[:sc.Count]), "PWM_") {
				out = "x + PWM_MAIN_FUNC3 [1,2] : 421\r\nx + PWM_MAIN_FUNC4 [1,2] : 422\r\n"
			} else {
				out = "timestamp: 2 (0.001 seconds ago)\n noutputs: 8\n output: [1500, 1500, " + pitchUS + ", " + yawUS + ", 0]\n"
			}
			for len(out) > 0 {
				reply := &common.MessageSerialControl{Device: common.SERIAL_CONTROL_DEV_SHELL}
				reply.Count = uint8(copy(reply.Data[:], out))
				out = out[reply.Count:]
				m.ObservePX4(reply)
			}
			return nil
		}
		c := msg.(*common.MessageCommandLong)
		cmds = append(cmds, c)
		if c.Command == common.MAV_CMD_DO_GIMBAL_MANAGER_PITCHYAW {
			go func() {
				time.Sleep(5 * time.Millisecond)
				m.ObservePX4(&common.MessageCommandAck{Command: c.Command, Result: common.MAV_RESULT_ACCEPTED})
			}()
		}
		return nil
	}

	res, err := tester.Move(PathPWM, DefaultPort, 140, 0, 0, send, 1)
	if err != nil || !res.OK || !strings.Contains(res.Message, "MAIN3 (pitch) = 1983") {
		t.Fatalf("pitch 140: %+v %v", res, err)
	}
	var pitchCmds int
	for _, c := range cmds {
		if c.Command == common.MAV_CMD_DO_GIMBAL_MANAGER_PITCHYAW {
			pitchCmds++
			if c.Param1 != 140 || c.Param2 != 0 {
				t.Errorf("expected pitch 140 / yaw 0, got %v / %v", c.Param1, c.Param2)
			}
		}
	}
	if pitchCmds != 1 {
		t.Fatalf("want one angle command, got %d", pitchCmds)
	}

	pitchUS, yawUS = "1638", "2000" // what the old firmware produced
	res, err = tester.Move(PathPWM, DefaultPort, 140, 0, 0, send, 1)
	if err != nil || res.OK || !strings.Contains(res.Message, "yaw phải là 1500") {
		t.Fatalf("folded output not detected: %+v %v", res, err)
	}
	tester.Abort()
}

func TestRollOverUART(t *testing.T) {
	nan := math.NaN()
	tg := target{pitch: 10, yaw: 20, roll: 45, pitchRate: nan, yawRate: nan, at: time.Now()}
	p := tg.packet(time.Now())
	if roll := int16(binary.LittleEndian.Uint16(p[5:])); roll != 4500 {
		t.Fatalf("roll = %d, want 4500", roll)
	}
	tg.roll = 90 // beyond the mechanical range
	if roll := int16(binary.LittleEndian.Uint16(tg.packet(time.Now())[5:])); roll != RollLimit*100 {
		t.Fatalf("roll not clamped: %d", roll)
	}
	tg.roll = nan // unspecified -> level
	if roll := int16(binary.LittleEndian.Uint16(tg.packet(time.Now())[5:])); roll != 0 {
		t.Fatalf("unspecified roll = %d", roll)
	}

	cmd := &common.MessageCommandLong{Command: common.MAV_CMD_DO_MOUNT_CONTROL, Param1: 5, Param2: -30, Param3: 15}
	got, ok := targetFrom(cmd)
	if !ok || got.pitch != 5 || got.roll != -30 || got.yaw != 15 {
		t.Fatalf("mount control: %+v %v", got, ok)
	}

	c, err := Config{Primary: PathUART}.Normalize()
	if err != nil || c.Limits.RollMin != -RollLimit || c.Limits.RollMax != RollLimit {
		t.Fatalf("default roll limits: %+v %v", c.Limits, err)
	}
	if _, err := (Config{Limits: Limits{PitchMin: -105, PitchMax: 145, YawMin: -160, YawMax: 160, RollMin: -90, RollMax: 90}}).Normalize(); err == nil {
		t.Fatal("roll limit beyond the mechanical range accepted")
	}

	tester := NewTester(NewManager(func(string) (io.ReadWriteCloser, error) { return &fakeGimbal{}, nil }))
	if _, err := tester.Move(PathPWM, DefaultPort, 0, 0, 10, nil, 1); err == nil {
		t.Fatal("roll accepted on the PWM path")
	}
	if _, err := tester.Move(PathUART, DefaultPort, 0, 0, RollLimit+1, nil, 1); err == nil {
		t.Fatal("roll beyond range accepted")
	}
}

func TestLiveFollowsWithoutWaiting(t *testing.T) {
	g := &fakeGimbal{alive: true}
	m := NewManager(func(string) (io.ReadWriteCloser, error) { return g, nil })
	defer m.Close()
	tester := NewTester(m)
	tester.wait = 5 * time.Second // a normal test would block this long

	start := time.Now()
	if _, err := tester.Live(PathUART, DefaultPort, 10, 20, 5, nil, 1); err != nil {
		t.Fatal(err)
	}
	time.Sleep(200 * time.Millisecond)
	res, err := tester.Live(PathUART, DefaultPort, 30, -40, -5, nil, 1)
	if err != nil || !res.OK || res.Feedback == nil {
		t.Fatalf("live: %+v %v", res, err)
	}
	if time.Since(start) > 2*time.Second || !tester.Active() {
		t.Fatalf("live must not wait for the gimbal (took %v, active %v)", time.Since(start), tester.Active())
	}
	tester.wait = 300 * time.Millisecond
	if _, err := tester.Reset(); err != nil || tester.Active() {
		t.Fatalf("leaving live mode must end the session: %v", err)
	}
	if _, err := tester.Live(PathUART, DefaultPort, PitchMax+1, 0, 0, nil, 1); err == nil {
		t.Fatal("out of range live target accepted")
	}
	if _, err := tester.Live(PathPWM, DefaultPort, 0, 0, 5, nil, 1); err == nil {
		t.Fatal("roll over PWM accepted")
	}
}

func TestUplinkSource(t *testing.T) {
	g := &fakeGimbal{alive: true}
	m := NewManager(func(string) (io.ReadWriteCloser, error) { return g, nil })
	defer m.Close()
	tester := NewTester(m)
	tester.wait = 200 * time.Millisecond

	if u := tester.uplink(m); u.Mode != "off" {
		t.Fatalf("management off: %+v", u)
	}
	if err := m.Configure(Config{Enabled: true, Primary: PathPWM}); err != nil {
		t.Fatal(err)
	}
	if u := tester.uplink(m); u.Mode != PathPWM {
		t.Fatalf("pwm: %+v", u)
	}
	// UART saved: the CM5 is the source even before the gimbal has answered.
	if err := m.Configure(Config{Enabled: true, Primary: PathUART}); err != nil {
		t.Fatal(err)
	}
	if u := tester.uplink(m); u.Mode != PathUART {
		t.Fatalf("uart: %+v", u)
	}
	time.Sleep(300 * time.Millisecond)
	if u := tester.uplink(m); u.Mode != PathUART || u.Feedback == nil {
		t.Fatalf("uart with replies: %+v", u)
	}

	// A UART test pauses the saved path; the CM5 still owns the gimbal messages.
	if err := m.Configure(Config{Enabled: true, Primary: PathPWM}); err != nil {
		t.Fatal(err)
	}
	if _, err := tester.Live(PathUART, DefaultPort, 5, 0, 0, nil, 1); err != nil {
		t.Fatal(err)
	}
	time.Sleep(300 * time.Millisecond)
	if u := tester.uplink(m); u.Mode != PathUART || u.Feedback == nil {
		t.Fatalf("uart test: %+v", u)
	}
	if _, err := tester.Reset(); err != nil {
		t.Fatal(err)
	}
	if u := tester.uplink(m); u.Mode != PathPWM {
		t.Fatalf("after the test the saved PWM path owns the messages again: %+v", u)
	}
}
