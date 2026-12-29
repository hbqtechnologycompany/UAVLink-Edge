package forwarder

import (
	"math"
	"sync"
	"time"

	"DroneBridge/companion"
	"DroneBridge/gimbal"
	"DroneBridge/logger"
	"DroneBridge/mavlink_custom"

	"github.com/bluenviron/gomavlib/v3"
	"github.com/bluenviron/gomavlib/v3/pkg/dialects/common"
)

// QCC camera protocol: the Pilot sends QCC_CAMERA_CONTROL (#42996) and this
// companion answers with QCC_CAMERA_STATUS (#42997) from component 100.
const (
	qccGimbalCamera = 0 // the gimbal is on MainCam
	qccCameras      = 2

	qccActionSetAngles = 1
	qccActionTrack     = 2
	qccActionStop      = 3

	qccCapGimbal   = 1
	qccStateIdle   = 0
	qccResultOK    = 1
	qccResultBad   = 2 // rejected or invalid
	qccResultNone  = 3 // unavailable
	qccResultError = 4

	qccStatusEvery = time.Second
)

// qccLast keeps the newest request and its result per camera, so a repeated
// request is answered again without being carried out twice.
var qccLast struct {
	mu  sync.Mutex
	req [qccCameras]uint32
	res [qccCameras]uint8
}

func finite(v float32) bool { return !math.IsNaN(float64(v)) && !math.IsInf(float64(v), 0) }

// qccDecide checks one command against what the gimbal can do. cmd is the
// standard gimbal command to carry out, or nil when nothing has to move.
func qccDecide(m *mavlink_custom.MessageQccCameraControl, up gimbal.Uplink) (result uint8, cmd *common.MessageCommandLong) {
	if int(m.CameraId) >= qccCameras {
		return qccResultBad, nil
	}
	switch m.Action {
	case qccActionStop:
		return qccResultOK, nil // no tracker runs here, so the camera is already idle
	case qccActionTrack:
		return qccResultNone, nil // no object tracker on this companion
	case qccActionSetAngles:
	default:
		return qccResultBad, nil
	}
	if m.CameraId != qccGimbalCamera || (up.Mode != gimbal.PathUART && up.Mode != gimbal.PathPWM) || up.Testing {
		return qccResultNone, nil
	}
	if !finite(m.PitchDeg) || !finite(m.RollDeg) || !finite(m.YawDeg) ||
		math.Abs(float64(m.PitchDeg)) > 90 || math.Abs(float64(m.RollDeg)) > 180 || math.Abs(float64(m.YawDeg)) > 180 {
		return qccResultBad, nil
	}
	lim := up.Limits
	if lim == (gimbal.Limits{}) {
		lim = gimbal.DefaultLimits()
	}
	clamp := func(v float32, lo, hi int) float32 {
		return float32(math.Max(float64(lo), math.Min(float64(hi), float64(v))))
	}
	return qccResultOK, &common.MessageCommandLong{
		Command: common.MAV_CMD_DO_MOUNT_CONTROL,
		Param1:  clamp(m.PitchDeg, lim.PitchMin, lim.PitchMax),
		Param2:  clamp(m.RollDeg, lim.RollMin, lim.RollMax),
		Param3:  clamp(m.YawDeg, lim.YawMin, lim.YawMax),
		Param7:  float32(common.MAV_MOUNT_MODE_MAVLINK_TARGETING),
	}
}

// qccStatus builds QCC_CAMERA_STATUS. Angles are the measured ones (camera
// roll and pitch, motor yaw relative to the airframe); unknown values are NaN.
func qccStatus(camera uint8, up gimbal.Uplink, req uint32, result uint8) *mavlink_custom.MessageQccCameraStatus {
	nan := float32(math.NaN())
	st := &mavlink_custom.MessageQccCameraStatus{
		RequestId: req, PitchDeg: nan, RollDeg: nan, YawDeg: nan,
		Left: nan, Top: nan, Right: nan, Bottom: nan, Confidence: nan,
		CameraId: camera, State: qccStateIdle, Result: result,
	}
	if camera == qccGimbalCamera && (up.Mode == gimbal.PathUART || up.Mode == gimbal.PathPWM) {
		st.Capabilities = qccCapGimbal
		if fb := up.Feedback; fb != nil && up.Mode == gimbal.PathUART {
			st.PitchDeg, st.RollDeg, st.YawDeg = float32(fb.Pitch), float32(fb.Roll), float32(fb.MotorYaw)
		}
	}
	return st
}

func (f *Forwarder) publishQccStatus(camera uint8, up gimbal.Uplink) {
	qccLast.mu.Lock()
	req, res := qccLast.req[camera], qccLast.res[camera]
	qccLast.mu.Unlock()
	if err := f.PublishCamera(qccStatus(camera, up, req, res)); err != nil {
		logger.Debug("[QCC] status camera %d: %v", camera, err)
	}
}

// handleQccCameraControl carries out one #42996 and answers at once with #42997.
func (f *Forwarder) handleQccCameraControl(m *mavlink_custom.MessageQccCameraControl) {
	if m.TargetComponent != companion.CompCamera || (m.TargetSystem != 0 && m.TargetSystem != resolveOutSystemID()) {
		logger.Info("[QCC] #42996 ignored: target %d/%d, this drone is %d/%d",
			m.TargetSystem, m.TargetComponent, resolveOutSystemID(), companion.CompCamera)
		return
	}
	if m.RequestId == 0 || int(m.CameraId) >= qccCameras {
		logger.Info("[QCC] #42996 invalid: request_id=%d camera=%d", m.RequestId, m.CameraId)
		return
	}
	up := gimbal.CurrentUplink()
	qccLast.mu.Lock()
	dup := qccLast.req[m.CameraId] == m.RequestId
	qccLast.mu.Unlock()
	if !dup {
		result, cmd := qccDecide(m, up)
		if cmd != nil {
			cmd.TargetSystem, cmd.TargetComponent = resolveOutSystemID(), companion.CompGimbal
			gimbal.Default.HandleCommand(cmd)
			// On the PWM path PX4 produces the output, so it gets the command too.
			if up.Mode == gimbal.PathPWM {
				if err := writeToActivePX4(f.listenerNode, cmd); err != nil {
					logger.Warn("[QCC] forward to PX4 failed: %v", err)
					result = qccResultError
				}
			}
			logger.Info("[QCC] camera %d set angles pitch=%.1f roll=%.1f yaw=%.1f (%s) request=%d",
				m.CameraId, cmd.Param1, cmd.Param2, cmd.Param3, up.Mode, m.RequestId)
		} else {
			logger.Info("[QCC] camera %d action %d -> result %d request=%d", m.CameraId, m.Action, result, m.RequestId)
		}
		qccLast.mu.Lock()
		qccLast.req[m.CameraId], qccLast.res[m.CameraId] = m.RequestId, result
		qccLast.mu.Unlock()
	}
	f.publishQccStatus(m.CameraId, up)
}

// startQccCameraStatus reports every camera once a second, so the Pilot knows
// what it can control and keeps the result of the last request.
func (f *Forwarder) startQccCameraStatus() {
	go func() {
		t := time.NewTicker(qccStatusEvery)
		defer t.Stop()
		for range t.C {
			up := gimbal.CurrentUplink()
			for c := uint8(0); c < qccCameras; c++ {
				f.publishQccStatus(c, up)
			}
		}
	}()
}

// serveQccOn lets an outbound node (camera or gimbal socket) also receive
// QCC_CAMERA_CONTROL. The router sends commands to the address it last saw for
// this drone, which can be any of our sockets; a socket nobody reads would
// swallow the command. Repeats are harmless: a request_id is carried out once.
func (f *Forwarder) serveQccOn(node *gomavlib.Node) {
	go func() {
		for ev := range node.Events() {
			fr, ok := ev.(*gomavlib.EventFrame)
			if !ok {
				continue
			}
			if m, ok := fr.Message().(*mavlink_custom.MessageQccCameraControl); ok {
				func() {
					defer recoverServerFrame()
					f.handleQccCameraControl(m)
				}()
			}
		}
	}()
}
