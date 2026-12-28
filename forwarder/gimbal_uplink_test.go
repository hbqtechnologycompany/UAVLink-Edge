package forwarder

import (
	"math"
	"testing"

	"github.com/bluenviron/gomavlib/v3/pkg/dialects/common"

	"DroneBridge/gimbal"
)

func TestQuaternionFromEuler(t *testing.T) {
	q := quaternionFromEuler(0, 0, 0)
	if q != [4]float32{1, 0, 0, 0} {
		t.Fatalf("identity: %v", q)
	}
	// Pitch 90 deg (nose up): w = x... = cos45, y = sin45.
	q = quaternionFromEuler(0, 90, 0)
	if math.Abs(float64(q[0])-math.Sqrt2/2) > 1e-6 || math.Abs(float64(q[2])-math.Sqrt2/2) > 1e-6 || q[1] != 0 || math.Abs(float64(q[3])) > 1e-6 {
		t.Fatalf("pitch 90: %v", q)
	}
	// Any attitude is a unit quaternion.
	q = quaternionFromEuler(-30, 120, -77)
	var n float64
	for _, v := range q {
		n += float64(v) * float64(v)
	}
	if math.Abs(n-1) > 1e-5 {
		t.Fatalf("not unit: %v (%f)", q, n)
	}
}

func TestGimbalAttitudeStatusUsesRealAngles(t *testing.T) {
	fb := gimbal.Feedback{Roll: 10, Pitch: -30, Yaw: -37, MotorYaw: 20}
	m := gimbalAttitudeStatus(fb)
	want := quaternionFromEuler(10, -30, 20) // yaw is the motor angle, in the vehicle frame
	if m.Q != want {
		t.Fatalf("q = %v, want %v", m.Q, want)
	}
	if m.Flags&common.GIMBAL_DEVICE_FLAGS_YAW_IN_VEHICLE_FRAME == 0 {
		t.Fatal("yaw must be flagged as vehicle frame")
	}
	if m.FailureFlags != 0 {
		t.Fatal("no failure expected")
	}
	if gimbalAttitudeStatus(gimbal.Feedback{HWError: 1}).FailureFlags == 0 {
		t.Fatal("hardware error must be reported")
	}
}

func TestGimbalInformationLimits(t *testing.T) {
	lim := gimbal.DefaultLimits()
	mi := gimbalManagerInformation(lim)
	if math.Abs(float64(mi.PitchMin)+105*math.Pi/180) > 1e-5 || math.Abs(float64(mi.PitchMax)-145*math.Pi/180) > 1e-5 ||
		math.Abs(float64(mi.RollMax)-45*math.Pi/180) > 1e-5 || math.Abs(float64(mi.YawMin)+160*math.Pi/180) > 1e-5 {
		t.Fatalf("limits not in radians: %+v", mi)
	}
	if mi.GimbalDeviceId != 154 || gimbalManagerStatus().GimbalDeviceId != 154 {
		t.Fatal("device id must be the gimbal component")
	}
	di := gimbalDeviceInformation(gimbal.Feedback{Firmware: 7}, lim)
	if di.ModelName != "C-20T" || di.FirmwareVersion != 7 {
		t.Fatalf("device info: %+v", di)
	}
}

func TestPX4GimbalMessagesReplacedOnlyWhileUARTIsInUse(t *testing.T) {
	old := gimbalUplink
	defer func() { gimbalUplink = old }()
	ids := []uint32{msgGimbalDeviceAttitudeSts, msgGimbalManagerStatus, msgGimbalManagerInfo, msgGimbalDeviceInfo, msgMountOrientation}

	// UART in use: PX4's messages are withheld, with or without a fresh reply.
	for _, fb := range []*gimbal.Feedback{{}, nil} {
		gimbalUplink = func() gimbal.Uplink { return gimbal.Uplink{Mode: gimbal.PathUART, Feedback: fb} }
		for _, id := range ids {
			if !gimbalUplinkReplaced(id) {
				t.Fatalf("UART in use (feedback %v): PX4 message %d must be withheld", fb != nil, id)
			}
		}
	}
	// PWM or gimbal management off: PX4 owns every gimbal message.
	for _, mode := range []string{gimbal.PathPWM, "off"} {
		gimbalUplink = func() gimbal.Uplink { return gimbal.Uplink{Mode: mode} }
		for _, id := range ids {
			if gimbalUplinkReplaced(id) {
				t.Fatalf("mode %s: PX4 message %d must pass", mode, id)
			}
		}
	}
	gimbalUplink = func() gimbal.Uplink { return gimbal.Uplink{Mode: gimbal.PathUART} }
	if gimbalUplinkReplaced(30) { // ATTITUDE is never touched
		t.Fatal("unrelated message withheld")
	}
}

func TestGimbalInfoRequest(t *testing.T) {
	req := func(id float32) *common.MessageCommandLong {
		return &common.MessageCommandLong{Command: common.MAV_CMD_REQUEST_MESSAGE, Param1: id}
	}
	if !gimbalInfoRequested(req(280)) || !gimbalInfoRequested(req(283)) {
		t.Fatal("information request not recognised")
	}
	if gimbalInfoRequested(req(148)) { // AUTOPILOT_VERSION
		t.Fatal("unrelated request matched")
	}
	if gimbalInfoRequested(&common.MessageCommandLong{Command: common.MAV_CMD_DO_MOUNT_CONTROL, Param1: 280}) {
		t.Fatal("other command matched")
	}
}

// The server takes a HEARTBEAT from the vehicle's system as the vehicle's own
// and showed "UNKNOWN" for the flight mode, so the gimbal component must not send one.
func TestGimbalUplinkSendsNoHeartbeat(t *testing.T) {
	for _, m := range []interface{}{
		gimbalAttitudeStatus(gimbal.Feedback{}), gimbalMountOrientation(gimbal.Feedback{}),
		gimbalManagerStatus(), gimbalManagerInformation(gimbal.DefaultLimits()),
		gimbalDeviceInformation(gimbal.Feedback{}, gimbal.DefaultLimits()),
	} {
		if _, ok := m.(*common.MessageHeartbeat); ok {
			t.Fatal("gimbal uplink must not send a HEARTBEAT")
		}
	}
}
