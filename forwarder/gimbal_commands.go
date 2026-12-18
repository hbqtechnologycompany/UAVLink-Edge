package forwarder

import (
	"fmt"
	"time"

	"github.com/bluenviron/gomavlib/v3/pkg/dialects/common"
)

// isGimbalCommandID reports whether cmd controls a gimbal or its camera.
func isGimbalCommandID(cmd common.MAV_CMD) bool {
	switch cmd {
	case common.MAV_CMD_DO_MOUNT_CONFIGURE,
		common.MAV_CMD_DO_MOUNT_CONTROL,
		common.MAV_CMD_DO_MOUNT_CONTROL_QUAT,
		common.MAV_CMD_DO_GIMBAL_MANAGER_PITCHYAW,
		common.MAV_CMD_DO_GIMBAL_MANAGER_CONFIGURE,
		common.MAV_CMD_DO_SET_ROI,
		common.MAV_CMD_DO_SET_ROI_LOCATION,
		common.MAV_CMD_DO_SET_ROI_WPNEXT_OFFSET,
		common.MAV_CMD_DO_SET_ROI_NONE,
		common.MAV_CMD_DO_DIGICAM_CONTROL,
		common.MAV_CMD_SET_CAMERA_ZOOM,
		common.MAV_CMD_SET_CAMERA_FOCUS,
		common.MAV_CMD_IMAGE_START_CAPTURE,
		common.MAV_CMD_IMAGE_STOP_CAPTURE,
		common.MAV_CMD_VIDEO_START_CAPTURE,
		common.MAV_CMD_VIDEO_STOP_CAPTURE:
		return true
	}
	return false
}

// gimbalCommandKind classifies a server message as a standard MAVLink gimbal or
// camera control message. It returns "" for anything else.
//
// It is used for logging only; every message is forwarded the same way, with its
// fields unchanged and the CM5's own source IDs.
func gimbalCommandKind(msg interface{}) string {
	switch m := msg.(type) {
	case *common.MessageCommandLong:
		if isGimbalCommandID(m.Command) {
			return fmt.Sprintf("COMMAND_LONG(%s)", m.Command.String())
		}
	case *common.MessageCommandInt:
		if isGimbalCommandID(m.Command) {
			return fmt.Sprintf("COMMAND_INT(%s)", m.Command.String())
		}
	case *common.MessageGimbalManagerSetPitchyaw:
		return "GIMBAL_MANAGER_SET_PITCHYAW"
	case *common.MessageGimbalManagerSetAttitude:
		return "GIMBAL_MANAGER_SET_ATTITUDE"
	}
	return ""
}

// describeGimbalCommand returns a one-line summary of a gimbal control message for logs.
func describeGimbalCommand(msg interface{}) string {
	switch m := msg.(type) {
	case *common.MessageCommandLong:
		return fmt.Sprintf("target=%d/%d cmd=%s p1=%.2f p2=%.2f p3=%.2f p4=%.2f p5=%.2f p6=%.2f p7=%.2f",
			m.TargetSystem, m.TargetComponent, m.Command.String(),
			m.Param1, m.Param2, m.Param3, m.Param4, m.Param5, m.Param6, m.Param7)
	case *common.MessageCommandInt:
		return fmt.Sprintf("target=%d/%d cmd=%s p1=%.2f p2=%.2f p3=%.2f p4=%.2f x=%d y=%d z=%.2f",
			m.TargetSystem, m.TargetComponent, m.Command.String(),
			m.Param1, m.Param2, m.Param3, m.Param4, m.X, m.Y, m.Z)
	case *common.MessageGimbalManagerSetPitchyaw:
		return fmt.Sprintf("target=%d/%d device=%d pitch=%.2f yaw=%.2f pitch_rate=%.2f yaw_rate=%.2f",
			m.TargetSystem, m.TargetComponent, m.GimbalDeviceId,
			m.Pitch, m.Yaw, m.PitchRate, m.YawRate)
	case *common.MessageGimbalManagerSetAttitude:
		return fmt.Sprintf("target=%d/%d device=%d",
			m.TargetSystem, m.TargetComponent, m.GimbalDeviceId)
	}
	return ""
}

// logThrottle limits how often each kind of message is logged, because gimbal
// setpoints can arrive at a high rate. It only affects logging, never forwarding.
// Not safe for concurrent use.
type logThrottle struct {
	interval time.Duration
	last     map[string]time.Time
	skipped  map[string]int
}

func newLogThrottle(interval time.Duration) *logThrottle {
	return &logThrottle{interval: interval, last: map[string]time.Time{}, skipped: map[string]int{}}
}

// allow reports whether key may be logged now and how many were skipped since the last log.
func (t *logThrottle) allow(key string, now time.Time) (bool, int) {
	if last, ok := t.last[key]; ok && now.Sub(last) < t.interval {
		t.skipped[key]++
		return false, 0
	}
	n := t.skipped[key]
	t.last[key], t.skipped[key] = now, 0
	return true, n
}
