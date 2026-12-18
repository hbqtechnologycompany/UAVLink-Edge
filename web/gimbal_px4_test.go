package web

import (
	"math"
	"strings"
	"testing"
	"time"

	"github.com/bluenviron/gomavlib/v3/pkg/dialects/common"
	"github.com/bluenviron/gomavlib/v3/pkg/message"

	"DroneBridge/gimbal"
)

// fakeFC answers PARAM_REQUEST_READ / PARAM_SET like PX4 does (integers are
// sent bit-cast, the type must match the stored one).
func fakeFC(t *testing.T, params map[string]float64, ignoreSet map[string]bool) *MAVLinkBridge {
	b := &MAVLinkBridge{
		pixhawkSysID: 1, connected: true, responseTimeout: time.Second,
		paramCache: map[string]CachedParameter{}, paramSeen: map[string]time.Time{},
		paramValueCh: make(chan *common.MessageParamValue, 100),
	}
	go b.processParamValues()
	reply := func(name string) {
		v, ok := params[name]
		if !ok {
			return
		}
		typ := common.MAV_PARAM_TYPE_INT32
		val := math.Float32frombits(uint32(int32(v)))
		if strings.HasPrefix(name, "MNT_M") && strings.Contains(name, "PITCH") || name == "MNT_RANGE_YAW" {
			typ, val = common.MAV_PARAM_TYPE_REAL32, float32(v)
		}
		b.paramValueCh <- &common.MessageParamValue{ParamId: name, ParamValue: val, ParamType: typ}
	}
	SetPX4CommandWriter(func(msg message.Message) error {
		switch m := msg.(type) {
		case *common.MessageParamRequestRead:
			reply(m.ParamId)
		case *common.MessageParamSet:
			if !ignoreSet[m.ParamId] {
				if m.ParamType == common.MAV_PARAM_TYPE_REAL32 {
					params[m.ParamId] = float64(m.ParamValue)
				} else {
					params[m.ParamId] = float64(int32(math.Float32bits(m.ParamValue)))
				}
			}
			reply(m.ParamId)
		}
		return nil
	})
	preflight.mu.Lock()
	preflight.hbAt, preflight.baseMode = time.Now(), 0
	preflight.mu.Unlock()
	return b
}

func fcWithDefaults() map[string]float64 {
	p := map[string]float64{"MNT_MODE_IN": 0, "MNT_MODE_OUT": 2, "MNT_MIN_PITCH": -45, "MNT_MAX_PITCH": 45,
		"MNT_RANGE_YAW": 360, "COM_PREARM_MODE": 0}
	for _, g := range []string{"MAIN", "AUX"} {
		for ch := 1; ch <= 8; ch++ {
			p[strings.Join([]string{"PWM_", g, "_FUNC"}, "")+string(rune('0'+ch))] = 0
			p["PWM_"+g+"_DIS"+string(rune('0'+ch))] = 1000
			p["PWM_"+g+"_MIN"+string(rune('0'+ch))] = 1000
			p["PWM_"+g+"_MAX"+string(rune('0'+ch))] = 2000
		}
		for tim := 0; tim <= 2; tim++ {
			p["PWM_"+g+"_TIM"+string(rune('0'+tim))] = 400
		}
	}
	return p
}

func gimbalCfg(group string) gimbal.Config {
	c, _ := gimbal.Config{Primary: gimbal.PathPWM, PWM: gimbal.PWMConfig{Group: group}}.Normalize()
	return c
}

func TestGimbalPX4CustomChannelsModeAndLimits(t *testing.T) {
	params := fcWithDefaults()
	b := fakeFC(t, params, nil)
	cfg, err := gimbal.Config{Primary: gimbal.PathPWM, PWM: gimbal.PWMConfig{
		Group: "MAIN", Channels: [4]int{5, 6, 7, 8}, Mode: 3, Sensitivity: 1},
		Limits: gimbal.Limits{PitchMin: -90, PitchMax: 45, YawMin: -100, YawMax: 150}}.Normalize()
	if err != nil {
		t.Fatal(err)
	}
	if res := configureGimbalPX4(b, cfg, true); !res.Success {
		t.Fatalf("apply: %+v", res)
	}
	want := map[string]float64{"PWM_MAIN_FUNC5": 301, "PWM_MAIN_FUNC6": 302, "PWM_MAIN_FUNC7": 421, "PWM_MAIN_FUNC8": 422,
		"PWM_MAIN_DIS5": 2000, "PWM_MAIN_DIS6": 1000, "PWM_MAIN_DIS7": 1500, "PWM_MAIN_TIM2": 50,
		"MNT_MIN_PITCH": -90, "MNT_MAX_PITCH": 45, "MNT_RANGE_YAW": 300, "PWM_MAIN_FUNC1": 0}
	for name, v := range want {
		if params[name] != v {
			t.Errorf("%s = %v, want %v", name, params[name], v)
		}
	}
	if _, err := (gimbal.Config{PWM: gimbal.PWMConfig{Channels: [4]int{1, 1, 2, 3}}}).Normalize(); err == nil {
		t.Error("duplicate channels accepted")
	}
	if _, err := (gimbal.Config{Limits: gimbal.Limits{PitchMin: -120, PitchMax: 10, YawMin: -10, YawMax: 10}}).Normalize(); err == nil {
		t.Error("limits beyond the mechanical range accepted")
	}
}

func TestGimbalPX4ApplyAndVerify(t *testing.T) {
	params := fcWithDefaults()
	b := fakeFC(t, params, nil)

	check := configureGimbalPX4(b, gimbalCfg("MAIN"), false)
	if check.Success || params["PWM_MAIN_FUNC3"] != 0 {
		t.Fatalf("check must not change anything: %+v", check)
	}
	res := configureGimbalPX4(b, gimbalCfg("MAIN"), true)
	if !res.Success || !res.Reboot {
		t.Fatalf("apply: %+v", res)
	}
	want := map[string]float64{"PWM_MAIN_FUNC1": 301, "PWM_MAIN_FUNC2": 302, "PWM_MAIN_FUNC3": 421, "PWM_MAIN_FUNC4": 422,
		"PWM_MAIN_DIS3": 1500, "PWM_MAIN_TIM0": 50, "PWM_MAIN_TIM1": 50, "PWM_MAIN_TIM2": 400,
		"MNT_MODE_IN": 4, "MNT_MODE_OUT": 0, "MNT_MIN_PITCH": -105, "MNT_MAX_PITCH": 145, "MNT_RANGE_YAW": 320, "PWM_AUX_FUNC1": 0}
	for name, v := range want {
		if params[name] != v {
			t.Errorf("%s = %v, want %v", name, params[name], v)
		}
	}
	if again := configureGimbalPX4(b, gimbalCfg("MAIN"), true); !again.Success || again.Reboot {
		t.Fatalf("second apply must be a no-op: %+v", again)
	}
}

func TestGimbalPX4RefusesBusyChannelAndArmed(t *testing.T) {
	params := fcWithDefaults()
	params["PWM_MAIN_FUNC3"] = 102 // a motor
	b := fakeFC(t, params, nil)
	if res := configureGimbalPX4(b, gimbalCfg("MAIN"), true); res.Success || !strings.Contains(res.Message, "PWM_MAIN_FUNC3") || params["PWM_MAIN_FUNC1"] != 0 {
		t.Fatalf("busy channel: %+v, FUNC1 = %v", res, params["PWM_MAIN_FUNC1"])
	}
	preflight.mu.Lock()
	preflight.baseMode = modeArmed
	preflight.mu.Unlock()
	if res := configureGimbalPX4(b, gimbalCfg("AUX"), true); res.Success || !strings.Contains(res.Message, "arm") {
		t.Fatalf("armed: %+v", res)
	}
	if msg, ok := rebootPX4(b); ok {
		t.Fatalf("reboot while armed: %s", msg)
	}
}

func TestGimbalPX4ReportsRejectedParam(t *testing.T) {
	params := fcWithDefaults()
	b := fakeFC(t, params, map[string]bool{"MNT_MAX_PITCH": true}) // FC keeps its old value
	res := configureGimbalPX4(b, gimbalCfg("AUX"), true)
	if res.Success || !strings.Contains(res.Message, "không đặt được") {
		t.Fatalf("rejected value must fail: %+v", res)
	}
}
