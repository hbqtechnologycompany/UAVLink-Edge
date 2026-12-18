package forwarder

import (
	"testing"

	"github.com/bluenviron/gomavlib/v3/pkg/dialects/common"
)

func TestGimbalCommandKind(t *testing.T) {
	cases := []struct {
		name string
		msg  interface{}
		want string
	}{
		{"mount control", &common.MessageCommandLong{Command: common.MAV_CMD_DO_MOUNT_CONTROL}, "COMMAND_LONG(MAV_CMD_DO_MOUNT_CONTROL)"},
		{"gimbal manager pitchyaw cmd", &common.MessageCommandLong{Command: common.MAV_CMD_DO_GIMBAL_MANAGER_PITCHYAW}, "COMMAND_LONG(MAV_CMD_DO_GIMBAL_MANAGER_PITCHYAW)"},
		{"arm is not gimbal", &common.MessageCommandLong{Command: common.MAV_CMD_COMPONENT_ARM_DISARM}, ""},
		{"take gimbal control", &common.MessageCommandLong{Command: common.MAV_CMD_DO_GIMBAL_MANAGER_CONFIGURE}, "COMMAND_LONG(MAV_CMD_DO_GIMBAL_MANAGER_CONFIGURE)"},
		{"roi as command int", &common.MessageCommandInt{Command: common.MAV_CMD_DO_SET_ROI_LOCATION}, "COMMAND_INT(MAV_CMD_DO_SET_ROI_LOCATION)"},
		{"camera zoom", &common.MessageCommandLong{Command: common.MAV_CMD_SET_CAMERA_ZOOM}, "COMMAND_LONG(MAV_CMD_SET_CAMERA_ZOOM)"},
		{"set pitchyaw", &common.MessageGimbalManagerSetPitchyaw{}, "GIMBAL_MANAGER_SET_PITCHYAW"},
		{"set attitude", &common.MessageGimbalManagerSetAttitude{}, "GIMBAL_MANAGER_SET_ATTITUDE"},
		{"heartbeat is not gimbal", &common.MessageHeartbeat{}, ""},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			if got := gimbalCommandKind(tc.msg); got != tc.want {
				t.Fatalf("gimbalCommandKind() = %q, want %q", got, tc.want)
			}
		})
	}
}

func TestDescribeGimbalCommand(t *testing.T) {
	m := &common.MessageGimbalManagerSetPitchyaw{TargetSystem: 1, TargetComponent: 154, GimbalDeviceId: 0, Pitch: -30, Yaw: 15}
	got := describeGimbalCommand(m)
	want := "target=1/154 device=0 pitch=-30.00 yaw=15.00 pitch_rate=0.00 yaw_rate=0.00"
	if got != want {
		t.Fatalf("describeGimbalCommand() = %q, want %q", got, want)
	}
}
