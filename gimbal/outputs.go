package gimbal

import (
	"fmt"
	"math"
	"regexp"
	"strconv"
	"strings"
	"time"

	"github.com/bluenviron/gomavlib/v3/pkg/dialects/common"
)

const (
	neutralUS    = 1500
	maxOutputAge = 2.0 // seconds; an older sample means PX4 stopped driving the group

	funcGimbalPitch = "421"
	funcGimbalYaw   = "422"
)

// outputPin is where a gimbal function is assigned, e.g. MAIN3.
type outputPin struct {
	group   string
	channel int // 1-based
}

func (p outputPin) String() string { return fmt.Sprintf("%s%d", p.group, p.channel) }

// noutputs identifies the group in `listener actuator_outputs`: the IO
// processor (MAIN) has 8 outputs, the FMU (AUX) has 9.
var groupSize = map[string]string{"MAIN": "8", "AUX": "9"}

var (
	ansiCodes   = regexp.MustCompile("\x1b\\[[0-9;]*[A-Za-z]")
	funcParam   = regexp.MustCompile(`PWM_(MAIN|AUX)_FUNC(\d+)\s.*:\s*(\d+)`)
	outputBlock = regexp.MustCompile(`\(([0-9.]+) seconds ago\)\s*noutputs: (\d+)\s*output: \[([^\]]*)\]`)
)

// gimbalPins finds the pins assigned to gimbal pitch and yaw in `param show` output.
func gimbalPins(params string) (pitch, yaw *outputPin) {
	for _, m := range funcParam.FindAllStringSubmatch(params, -1) {
		channel, _ := strconv.Atoi(m[2])
		switch m[3] {
		case funcGimbalPitch:
			pitch = &outputPin{m[1], channel}
		case funcGimbalYaw:
			yaw = &outputPin{m[1], channel}
		}
	}
	return pitch, yaw
}

// pinValue returns the pulse width of pin from a current listener sample.
func pinValue(listing string, pin outputPin) (float64, bool) {
	for _, m := range outputBlock.FindAllStringSubmatch(listing, -1) {
		age, err := strconv.ParseFloat(m[1], 64)
		if err != nil || age > maxOutputAge || m[2] != groupSize[pin.group] {
			continue
		}
		values := strings.Split(m[3], ",")
		if pin.channel < 1 || pin.channel > len(values) {
			return 0, false
		}
		us, err := strconv.ParseFloat(strings.TrimSpace(values[pin.channel-1]), 64)
		return us, err == nil
	}
	return 0, false
}

// shell runs one command in the PX4 shell and returns what it printed.
func (t *Tester) shell(line string, wait time.Duration) string {
	msg := &common.MessageSerialControl{
		Device: common.SERIAL_CONTROL_DEV_SHELL,
		Flags:  common.SERIAL_CONTROL_FLAG_RESPOND | common.SERIAL_CONTROL_FLAG_EXCLUSIVE,
	}
	msg.Count = uint8(copy(msg.Data[:], line+"\n"))
	msg.TargetSystem, msg.TargetComponent = t.sess.system, 1
	t.mgr.takeShell()
	if err := t.sess.send(msg); err != nil {
		return ""
	}
	time.Sleep(wait)
	return ansiCodes.ReplaceAllString(string(t.mgr.takeShell()), "")
}

// checkOutputs reads back the pins PX4 assigned to the gimbal and judges
// whether they follow the requested angles.
func (t *Tester) checkOutputs(pitch, yaw float64, lim Limits) TestResult {
	params := t.shell("param show PWM_MAIN_FUNC*", t.wait/6) + t.shell("param show PWM_AUX_FUNC*", t.wait/6)
	if !strings.Contains(params, "_FUNC") {
		return TestResult{OK: true, Message: "PX4 đã nhận lệnh, không đọc lại được PWM. Hãy nhìn gimbal."}
	}
	pitchPin, yawPin := gimbalPins(params)
	if pitchPin == nil && yawPin == nil {
		return TestResult{Message: "PX4 chưa gán Gimbal Pitch/Yaw cho chân PWM nào (QGC → Actuators)."}
	}
	listing := t.shell("listener actuator_outputs", t.wait/3)

	ok, lines := true, []string{}
	check := func(name string, pin *outputPin, angle float64) {
		if pin == nil {
			if angle != 0 {
				ok = false
			}
			lines = append(lines, name+": chưa gán chân")
			return
		}
		us, found := pinValue(listing, *pin)
		if !found {
			ok = false
			lines = append(lines, fmt.Sprintf("%s (%s): FC không xuất PWM hoặc không đọc được", pin, name))
			return
		}
		note := ""
		if angle >= 5 || angle <= -5 {
			if us > neutralUS-10 && us < neutralUS+10 {
				ok = false
			}
		} else if name == "yaw" && math.Abs(us-neutralUS) > 20 {
			ok = false
			note = " ← yaw phải là 1500 µs: PX4 đang gấp góc pitch"
		}
		if name == "pitch" {
			span := float64(lim.PitchMax)
			if angle < 0 {
				span = -float64(lim.PitchMin)
			}
			want := neutralUS + 500*math.Max(-1, math.Min(1, angle/span))
			note = fmt.Sprintf(" (mong đợi ≈ %.0f)", want)
			if math.Abs(angle) >= 5 && math.Abs(us-want) > 40 {
				ok = false
				note += " ← lệch"
			}
		}
		lines = append(lines, fmt.Sprintf("%s (%s) = %.0f µs%s", pin, name, us, note))
	}
	check("pitch", pitchPin, pitch)
	check("yaw", yawPin, yaw)

	head := "PX4 đã xuất PWM. Hãy nhìn gimbal để xác nhận góc."
	if !ok {
		head = "PX4 nhận lệnh nhưng PWM không như mong đợi."
	}
	return TestResult{OK: ok, Message: head + "\n" + strings.Join(lines, "\n")}
}
