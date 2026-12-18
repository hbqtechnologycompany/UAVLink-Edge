package web

import (
	"encoding/json"
	"fmt"
	"math"
	"net/http"
	"strings"
	"sync"
	"time"

	"github.com/bluenviron/gomavlib/v3/pkg/dialects/common"

	"DroneBridge/gimbal"
)

// Configures PX4 for a gimbal driven over PWM: gimbal driver, pulse outputs and
// pitch limits. Every value is read back from the flight controller.

const (
	readTimeout   = time.Second
	applyDeadline = 12 * time.Second // the HTTP server gives up after 15 s

	funcModeSet = 301 // Peripheral via Actuator Set 1 -> gimbal mode
	funcSensSet = 302 // Peripheral via Actuator Set 2 -> gimbal sensitivity
	funcPitch   = 421
	funcYaw     = 422
)

var gimbalParamMu sync.Mutex

type gimbalParam struct {
	Name   string  `json:"name"`
	Want   float64 `json:"want"`
	Have   float64 `json:"have"`
	State  string  `json:"state"` // ok, differs, changed, failed, missing
	Reboot bool    `json:"-"`     // needs a flight controller reboot to take effect
}

// gimbalPlan lists the parameters for a gimbal on the configured PWM outputs of
// a group: mode, sensitivity, pitch, yaw. Mode and sensitivity are constant
// pulses (the disarmed value of an actuator-set output that nobody commands).
func gimbalPlan(cfg gimbal.Config) ([]gimbalParam, error) {
	cfg, err := cfg.Normalize()
	if err != nil {
		return nil, err
	}
	group, lim := cfg.PWM.Group, cfg.Limits
	yawRange := 2 * math.Max(math.Abs(float64(lim.YawMin)), math.Abs(float64(lim.YawMax)))
	plan := []gimbalParam{
		{Name: "MNT_MODE_IN", Want: 4, Reboot: true},
		{Name: "MNT_MODE_OUT", Want: 0, Reboot: true},
		{Name: "MNT_MIN_PITCH", Want: float64(lim.PitchMin)},
		{Name: "MNT_MAX_PITCH", Want: float64(lim.PitchMax)},
		{Name: "MNT_RANGE_YAW", Want: yawRange},
		{Name: "COM_PREARM_MODE", Want: 2},
	}
	funcs := []float64{funcModeSet, funcSensSet, funcPitch, funcYaw}
	dis := []float64{
		float64(gimbal.PulseUS(cfg.PWM.Mode)), float64(gimbal.PulseUS(cfg.PWM.Sensitivity)), 1500, 1500,
	}
	timers := map[int]bool{}
	for i, ch := range cfg.PWM.Channels {
		plan = append(plan,
			gimbalParam{Name: fmt.Sprintf("PWM_%s_FUNC%d", group, ch), Want: funcs[i], Reboot: true},
			gimbalParam{Name: fmt.Sprintf("PWM_%s_DIS%d", group, ch), Want: dis[i]},
			gimbalParam{Name: fmt.Sprintf("PWM_%s_MIN%d", group, ch), Want: 1000},
			gimbalParam{Name: fmt.Sprintf("PWM_%s_MAX%d", group, ch), Want: 2000},
		)
		timers[pwmTimer(group, ch)] = true
	}
	for tim := 0; tim <= 2; tim++ {
		if timers[tim] {
			plan = append(plan, gimbalParam{Name: fmt.Sprintf("PWM_%s_TIM%d", group, tim), Want: 50, Reboot: true})
		}
	}
	return plan, nil
}

// pwmTimer maps a channel to its rate group on this board (as shown in QGC):
// MAIN 1-2, 3-4, 5-8 and AUX 1-4, 5-6, 7-8.
func pwmTimer(group string, ch int) int {
	if group == "MAIN" {
		switch {
		case ch <= 2:
			return 0
		case ch <= 4:
			return 1
		}
		return 2
	}
	switch {
	case ch <= 4:
		return 0
	case ch <= 6:
		return 1
	}
	return 2
}

func encodeParam(t common.MAV_PARAM_TYPE, v float64) float32 {
	switch t {
	case common.MAV_PARAM_TYPE_REAL32, common.MAV_PARAM_TYPE_REAL64:
		return float32(v)
	}
	return math.Float32frombits(uint32(int32(v)))
}

// awaitParam waits for a PARAM_VALUE for name that arrived after since.
func (b *MAVLinkBridge) awaitParam(name string, since time.Time, timeout time.Duration) (CachedParameter, bool) {
	deadline := time.Now().Add(timeout)
	for time.Now().Before(deadline) {
		b.paramCacheMutex.RLock()
		p, ok := b.paramCache[name]
		seen := b.paramSeen[name]
		b.paramCacheMutex.RUnlock()
		if ok && seen.After(since) {
			return p, true
		}
		time.Sleep(20 * time.Millisecond)
	}
	return CachedParameter{}, false
}

func (b *MAVLinkBridge) readFreshParam(name string, timeout time.Duration) (CachedParameter, bool) {
	b.mutex.RLock()
	sys := b.pixhawkSysID
	b.mutex.RUnlock()
	since := time.Now()
	req := &common.MessageParamRequestRead{TargetSystem: sys, TargetComponent: 1, ParamId: name, ParamIndex: -1}
	if b.writeToPixhawk(req) != nil {
		return CachedParameter{}, false
	}
	return b.awaitParam(name, since, timeout)
}

// writeVerified sets name and returns the value the flight controller reports back.
func (b *MAVLinkBridge) writeVerified(name string, typ int, v float64) (float64, bool) {
	b.mutex.RLock()
	sys := b.pixhawkSysID
	b.mutex.RUnlock()
	since := time.Now()
	set := &common.MessageParamSet{
		TargetSystem: sys, TargetComponent: 1, ParamId: name,
		ParamValue: encodeParam(common.MAV_PARAM_TYPE(typ), v), ParamType: common.MAV_PARAM_TYPE(typ),
	}
	if b.writeToPixhawk(set) != nil {
		return 0, false
	}
	p, ok := b.awaitParam(name, since, 2*time.Second)
	return p.ParamValue, ok
}

func near(a, b float64) bool { return math.Abs(a-b) < 1e-3 }

// px4Armed reports whether PX4 is linked and whether it is armed.
func px4Armed() (linked, armed bool) {
	preflight.mu.Lock()
	hbAt, base := preflight.hbAt, preflight.baseMode
	preflight.mu.Unlock()
	return !hbAt.IsZero() && time.Since(hbAt) <= 3*time.Second, base&modeArmed != 0
}

type px4GimbalResult struct {
	Success bool          `json:"success"`
	Message string        `json:"message"`
	Params  []gimbalParam `json:"params,omitempty"`
	Reboot  bool          `json:"reboot_needed"`
}

// configureGimbalPX4 compares (apply=false) or sets (apply=true) the plan.
func configureGimbalPX4(b *MAVLinkBridge, cfg gimbal.Config, apply bool) px4GimbalResult {
	plan, err := gimbalPlan(cfg)
	if err != nil {
		return px4GimbalResult{Message: err.Error()}
	}
	linked, armed := px4Armed()
	switch {
	case b == nil || !linked:
		return px4GimbalResult{Message: "Chưa kết nối PX4"}
	case apply && armed:
		return px4GimbalResult{Message: "PX4 đang arm, không đổi tham số khi đang arm"}
	}
	gimbalParamMu.Lock()
	defer gimbalParamMu.Unlock()
	deadline := time.Now().Add(applyDeadline)

	types := make([]int, len(plan))
	for i := range plan {
		p, ok := b.readFreshParam(plan[i].Name, readTimeout)
		switch {
		case !ok:
			plan[i].State = "missing"
		case near(p.ParamValue, plan[i].Want):
			plan[i].Have, plan[i].State, types[i] = p.ParamValue, "ok", p.ParamType
		default:
			plan[i].Have, plan[i].State, types[i] = p.ParamValue, "differs", p.ParamType
		}
		if time.Now().After(deadline) {
			return px4GimbalResult{Message: "Hết thời gian đọc tham số, thử lại", Params: plan}
		}
	}

	if apply {
		// Never take over a channel that already drives something else (a motor).
		var conflicts []string
		for i, p := range plan {
			if strings.Contains(p.Name, "_FUNC") && p.State == "differs" && p.Have != 0 {
				conflicts = append(conflicts, fmt.Sprintf("%s đang là %.0f", p.Name, p.Have))
				plan[i].State = "conflict"
			}
		}
		if len(conflicts) > 0 {
			return px4GimbalResult{Message: "Chân PWM đã dùng cho chức năng khác (có thể là motor): " + strings.Join(conflicts, ", ") + ". Chọn kênh khác.", Params: plan}
		}
		for i := range plan {
			if plan[i].State != "differs" {
				continue
			}
			if time.Now().After(deadline) {
				return px4GimbalResult{Message: "Hết thời gian, chạy lại để hoàn tất", Params: plan, Reboot: true}
			}
			got, ok := b.writeVerified(plan[i].Name, types[i], plan[i].Want)
			plan[i].Have = got
			if ok && near(got, plan[i].Want) {
				plan[i].State = "changed"
			} else {
				plan[i].State = "failed"
			}
		}
	}

	var differs, failed, missing int
	var reboot bool
	for _, p := range plan {
		switch p.State {
		case "differs":
			differs++
		case "failed":
			failed++
		case "missing":
			missing++
		case "changed":
			reboot = reboot || p.Reboot
		}
	}
	res := px4GimbalResult{Params: plan, Reboot: reboot}
	switch {
	case failed > 0 || missing > 0:
		res.Message = fmt.Sprintf("%d tham số không đặt được, %d không có trên PX4", failed, missing)
	case !apply && differs > 0:
		res.Message = fmt.Sprintf("%d tham số khác giá trị cần thiết. Bấm Áp dụng để đặt.", differs)
	case reboot:
		res.Success, res.Message = true, "Đã đặt và kiểm tra lại. Cần khởi động lại FC để có hiệu lực."
	default:
		res.Success, res.Message = true, "Cấu hình PX4 đã đúng."
	}
	return res
}

func rebootPX4(b *MAVLinkBridge) (string, bool) {
	linked, armed := px4Armed()
	switch {
	case b == nil || !linked:
		return "Chưa kết nối PX4", false
	case armed:
		return "PX4 đang arm, không khởi động lại", false
	}
	b.mutex.RLock()
	sys := b.pixhawkSysID
	b.mutex.RUnlock()
	err := b.writeToPixhawk(&common.MessageCommandLong{
		TargetSystem: sys, TargetComponent: 1, Command: common.MAV_CMD_PREFLIGHT_REBOOT_SHUTDOWN, Param1: 1,
	})
	if err != nil {
		return err.Error(), false
	}
	return "Đã gửi lệnh khởi động lại. FC sẽ mất kết nối khoảng 15 giây.", true
}

// POST /api/gimbal/px4 {"action":"check"|"apply"|"reboot","config":{...gimbal config...}}
func handleGimbalPX4(w http.ResponseWriter, r *http.Request) {
	w.Header().Set("Content-Type", "application/json")
	w.Header().Set("Cache-Control", "no-cache")
	if r.Method != http.MethodPost {
		w.WriteHeader(http.StatusMethodNotAllowed)
		return
	}
	var req struct {
		Action string        `json:"action"`
		Config gimbal.Config `json:"config"`
	}
	if err := json.NewDecoder(r.Body).Decode(&req); err != nil {
		w.WriteHeader(http.StatusBadRequest)
		json.NewEncoder(w).Encode(map[string]interface{}{"success": false, "message": "Invalid JSON"})
		return
	}
	switch req.Action {
	case "check", "apply":
		json.NewEncoder(w).Encode(configureGimbalPX4(bridge, req.Config, req.Action == "apply"))
	case "reboot":
		msg, ok := rebootPX4(bridge)
		json.NewEncoder(w).Encode(px4GimbalResult{Success: ok, Message: msg})
	default:
		w.WriteHeader(http.StatusBadRequest)
		json.NewEncoder(w).Encode(map[string]interface{}{"success": false, "message": "action phải là check, apply hoặc reboot"})
	}
}
