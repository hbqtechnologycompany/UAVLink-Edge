package forwarder

import (
	"math"
	"sync"
	"time"

	"github.com/bluenviron/gomavlib/v3"
	"github.com/bluenviron/gomavlib/v3/pkg/dialects/common"
	"github.com/bluenviron/gomavlib/v3/pkg/message"

	"DroneBridge/companion"
	"DroneBridge/gimbal"
	"DroneBridge/logger"
)

// MAVLink message IDs of the gimbal protocol v2 that the UART gimbal feed owns.
const (
	msgMountOrientation        = 265
	msgGimbalManagerInfo       = 280
	msgGimbalManagerStatus     = 281
	msgGimbalDeviceInfo        = 283
	msgGimbalDeviceAttitudeSts = 285
)

// bootTime is the reference for TIME_BOOT_MS in the gimbal messages.
var bootTime = time.Now()

func bootMs() uint32 { return uint32(time.Since(bootTime).Milliseconds()) }

// gimbalUplink tells where the gimbal state sent to the server comes from. It is
// replaced in tests.
var gimbalUplink = gimbal.CurrentUplink

// gimbalUplinkReplaced reports whether a PX4 gimbal message must not be sent to
// the server. While the UART path is in use the CM5 is the only source, so
// PX4's own gimbal messages (placeholders: PX4 does not know the UART gimbal)
// are withheld, whether or not the gimbal is answering at this moment. With PWM
// or with gimbal management off, PX4's messages pass unchanged.
func gimbalUplinkReplaced(msgID uint32) bool {
	switch msgID {
	case msgMountOrientation, msgGimbalManagerInfo, msgGimbalManagerStatus,
		msgGimbalDeviceInfo, msgGimbalDeviceAttitudeSts:
		return gimbalUplink().Mode == gimbal.PathUART
	}
	return false
}

// gimbalInfoRequested reports whether the server asked for gimbal information
// with MAV_CMD_REQUEST_MESSAGE.
func gimbalInfoRequested(msg interface{}) bool {
	var cmd common.MAV_CMD
	var p1 float32
	switch m := msg.(type) {
	case *common.MessageCommandLong:
		cmd, p1 = m.Command, m.Param1
	case *common.MessageCommandInt:
		cmd, p1 = m.Command, m.Param1
	default:
		return false
	}
	if cmd != common.MAV_CMD_REQUEST_MESSAGE {
		return false
	}
	switch int(p1) {
	case msgMountOrientation, msgGimbalManagerInfo, msgGimbalManagerStatus,
		msgGimbalDeviceInfo, msgGimbalDeviceAttitudeSts:
		return true
	}
	return false
}

// quaternionFromEuler returns w,x,y,z for roll/pitch/yaw in degrees (Z-Y-X, FRD).
func quaternionFromEuler(rollDeg, pitchDeg, yawDeg float64) [4]float32 {
	r, p, y := rollDeg*math.Pi/360, pitchDeg*math.Pi/360, yawDeg*math.Pi/360
	cr, sr := math.Cos(r), math.Sin(r)
	cp, sp := math.Cos(p), math.Sin(p)
	cy, sy := math.Cos(y), math.Sin(y)
	return [4]float32{
		float32(cr*cp*cy + sr*sp*sy),
		float32(sr*cp*cy - cr*sp*sy),
		float32(cr*sp*cy + sr*cp*sy),
		float32(cr*cp*sy - sr*sp*cy),
	}
}

func rad(deg int) float32 { return float32(float64(deg) * math.Pi / 180) }

// gimbalAttitudeStatus builds GIMBAL_DEVICE_ATTITUDE_STATUS from the UART
// reply. Roll and pitch are the camera angles (horizon-locked); yaw is the
// motor angle, which is relative to the airframe.
func gimbalAttitudeStatus(fb gimbal.Feedback) *common.MessageGimbalDeviceAttitudeStatus {
	nan := float32(math.NaN())
	var failure common.GIMBAL_DEVICE_ERROR_FLAGS
	if fb.HWError != 0 {
		failure = common.GIMBAL_DEVICE_ERROR_FLAGS_MOTOR_ERROR
	}
	return &common.MessageGimbalDeviceAttitudeStatus{
		TimeBootMs: bootMs(),
		Flags: common.GIMBAL_DEVICE_FLAGS_ROLL_LOCK | common.GIMBAL_DEVICE_FLAGS_PITCH_LOCK |
			common.GIMBAL_DEVICE_FLAGS_YAW_IN_VEHICLE_FRAME,
		Q:                quaternionFromEuler(fb.Roll, fb.Pitch, fb.MotorYaw),
		AngularVelocityX: nan, AngularVelocityY: nan, AngularVelocityZ: nan,
		FailureFlags: failure,
		DeltaYaw:     nan, DeltaYawVelocity: nan,
	}
}

func gimbalMountOrientation(fb gimbal.Feedback) *common.MessageMountOrientation {
	return &common.MessageMountOrientation{
		TimeBootMs: bootMs(),
		Roll:       float32(fb.Roll), Pitch: float32(fb.Pitch),
		Yaw: float32(fb.MotorYaw), YawAbsolute: float32(fb.Yaw),
	}
}

func gimbalManagerStatus() *common.MessageGimbalManagerStatus {
	return &common.MessageGimbalManagerStatus{
		TimeBootMs: bootMs(),
		Flags: common.GIMBAL_MANAGER_FLAGS(common.GIMBAL_DEVICE_FLAGS_ROLL_LOCK |
			common.GIMBAL_DEVICE_FLAGS_PITCH_LOCK),
		GimbalDeviceId: companion.CompGimbal,
	}
}

const gimbalCaps = common.GIMBAL_DEVICE_CAP_FLAGS_HAS_NEUTRAL |
	common.GIMBAL_DEVICE_CAP_FLAGS_HAS_ROLL_AXIS | common.GIMBAL_DEVICE_CAP_FLAGS_HAS_ROLL_LOCK |
	common.GIMBAL_DEVICE_CAP_FLAGS_HAS_PITCH_AXIS | common.GIMBAL_DEVICE_CAP_FLAGS_HAS_PITCH_LOCK |
	common.GIMBAL_DEVICE_CAP_FLAGS_HAS_YAW_AXIS | common.GIMBAL_DEVICE_CAP_FLAGS_HAS_YAW_FOLLOW

func gimbalManagerInformation(lim gimbal.Limits) *common.MessageGimbalManagerInformation {
	return &common.MessageGimbalManagerInformation{
		TimeBootMs:     bootMs(),
		CapFlags:       common.GIMBAL_MANAGER_CAP_FLAGS(gimbalCaps),
		GimbalDeviceId: companion.CompGimbal,
		RollMin:        rad(lim.RollMin), RollMax: rad(lim.RollMax),
		PitchMin: rad(lim.PitchMin), PitchMax: rad(lim.PitchMax),
		YawMin: rad(lim.YawMin), YawMax: rad(lim.YawMax),
	}
}

func gimbalDeviceInformation(fb gimbal.Feedback, lim gimbal.Limits) *common.MessageGimbalDeviceInformation {
	return &common.MessageGimbalDeviceInformation{
		TimeBootMs:      bootMs(),
		VendorName:      "XF Robot",
		ModelName:       "C-20T",
		CustomName:      "C-20T UART",
		FirmwareVersion: uint32(fb.Firmware),
		CapFlags:        gimbalCaps,
		RollMin:         rad(lim.RollMin), RollMax: rad(lim.RollMax),
		PitchMin: rad(lim.PitchMin), PitchMax: rad(lim.PitchMax),
		YawMin: rad(lim.YawMin), YawMax: rad(lim.YawMax),
		GimbalDeviceId: companion.CompGimbal,
	}
}

func (f *Forwarder) initGimbalSender(endpoint gomavlib.EndpointConf) error {
	// Same system as PX4 and MAV_COMP_ID_GIMBAL, like the camera component.
	sys := resolveOutSystemID()
	node, err := createOutboundNode(endpoint, sys, companion.CompGimbal)
	if err != nil {
		return err
	}
	f.gimbalSenderMu.Lock()
	if f.gimbalSenderNode != nil {
		f.gimbalSenderNode.Close()
	}
	f.gimbalSenderNode = node
	f.serveQccOn(node)
	f.gimbalSenderMu.Unlock()
	logger.Info("[CM5][MAVLINK] Gimbal sender sys=%d comp=%d (UART gimbal → server)", sys, companion.CompGimbal)
	return nil
}

// PublishGimbal sends a gimbal message from the CM5 (sys=PX4, comp=154).
func (f *Forwarder) PublishGimbal(msg message.Message) error {
	return f.publishViaNode(&f.gimbalSenderMu, f.gimbalSenderNode, msg)
}

// gimbalUplinkLogOnce logs the first publication only.
var gimbalUplinkLogOnce sync.Once

// startGimbalUplink publishes the real UART gimbal to the server while the UART
// path is in use: attitude at
// 10 Hz, manager status at 1 Hz, and the information messages every 2 s and
// whenever the server asks for them.
func (f *Forwarder) startGimbalUplink() {
	go func() {
		ticker := time.NewTicker(100 * time.Millisecond)
		defer ticker.Stop()
		var n int
		for {
			var asked bool
			select {
			case <-f.stopCh:
				return
			case <-f.gimbalInfoReq:
				asked = true
			case <-ticker.C:
				n++
			}
			u := gimbalUplink()
			if u.Mode != gimbal.PathUART {
				continue // PWM or off: PX4 owns the gimbal messages
			}
			fb, lim := gimbal.Feedback{}, u.Limits
			if u.Feedback != nil {
				fb = *u.Feedback
			}
			gimbalUplinkLogOnce.Do(func() {
				logger.Info("[GIMBAL] UART in use: the CM5 publishes the gimbal (comp=%d); PX4 gimbal messages are withheld", companion.CompGimbal)
			})
			send := func(m message.Message) {
				if err := f.PublishGimbal(m); err != nil {
					logger.Debug("[GIMBAL] uplink: %v", err)
					return
				}
				gimbal.NoteUplink(getMessageTypeName(m))
				if a, ok := m.(*common.MessageGimbalDeviceAttitudeStatus); ok {
					gimbal.NoteUplinkAttitude(fb, a.Q)
				}
			}
			// Angles only while the gimbal answers; a silent gimbal shows no angle
			// rather than a stale or made-up one.
			if !asked && u.Feedback != nil {
				send(gimbalAttitudeStatus(fb))
				if n%5 == 0 {
					send(gimbalMountOrientation(fb))
				}
			}
			if asked || n%10 == 0 {
				send(gimbalManagerStatus())
			}
			if asked || n%20 == 0 {
				send(gimbalManagerInformation(lim))
				send(gimbalDeviceInformation(fb, lim))
			}
		}
	}()
}
