// Package gimbal drives the XF C-20T over its private UART protocol (V1.0.4) and
// watches whichever path (UART or PX4 PWM) is configured.
package gimbal

import (
	"bytes"
	"encoding/binary"
	"math"
)

// Mechanical range of the C-20T (manufacturer spec sheet), in degrees.
const (
	PitchMin = -105
	PitchMax = 145
	YawLimit = 160
	// Spec sheet says ±60, but the roll motor stops at ~±50 (camera ±44..49):
	// measured over UART and in GimbalConfig. Keep a safety margin.
	RollLimit = 45
)

const (
	txLen = 40
	rxLen = 26

	cmdManual = 4

	follow    = 0 // work mode: yaw follows the airframe
	lock      = 1 // work mode: hold against the horizon
	ctlAngle  = 0
	ctlRate   = 2
	stateInit = 1
	stateStop = 2
	stateProt = 3
)

type axis struct {
	work, control uint8
	value         int16
}

// Feedback is one decoded reply from the gimbal. Angles are in degrees.
type Feedback struct {
	Firmware float64 `json:"firmware"`
	HWError  uint8   `json:"hw_error"`
	State    uint8   `json:"state"`
	Roll     float64 `json:"roll"`
	Pitch    float64 `json:"pitch"`
	Yaw      float64 `json:"yaw"`
	// Joint angles of the three motors. On this non-orthogonal gimbal they differ
	// from the camera angles above (and use their own sign convention).
	MotorPitch float64 `json:"motor_pitch"`
	MotorRoll  float64 `json:"motor_roll"`
	MotorYaw   float64 `json:"motor_yaw"`
}

// crc16 uses polynomial 0x1021 with initial value 0.
func crc16(data []byte) uint16 {
	var crc uint16
	for _, b := range data {
		crc ^= uint16(b) << 8
		for i := 0; i < 8; i++ {
			if crc&0x8000 != 0 {
				crc = crc<<1 ^ 0x1021
			} else {
				crc <<= 1
			}
		}
	}
	return crc
}

// buildPacket encodes roll, pitch and yaw. Aircraft and camera data are left
// zero (marked invalid).
func buildPacket(axes [3]axis) []byte {
	p := make([]byte, txLen)
	p[0], p[1], p[2] = 0xA9, 0x5B, cmdManual<<3
	for i, a := range axes {
		off := 4 + 3*i
		p[off] = a.control<<6 | a.work<<4
		binary.LittleEndian.PutUint16(p[off+1:], uint16(a.value))
	}
	binary.BigEndian.PutUint16(p[txLen-2:], crc16(p[:txLen-2]))
	return p
}

// scaled converts v to the wire unit, saturating at the int16 range.
func scaled(v, unit float64) int16 {
	return int16(math.Max(math.MinInt16, math.Min(math.MaxInt16, math.Round(v/unit))))
}

// parseReply returns the newest valid frame in buf (nil if none) and the bytes
// still waiting to complete a frame.
func parseReply(buf []byte) (*Feedback, []byte) {
	var fb *Feedback
	for {
		start := bytes.Index(buf, []byte{0xB5, 0x9A})
		if start < 0 {
			if len(buf) > 1 {
				buf = buf[len(buf)-1:]
			}
			return fb, buf
		}
		buf = buf[start:]
		if len(buf) < rxLen {
			return fb, buf
		}
		if crc16(buf[:rxLen-2]) != binary.BigEndian.Uint16(buf[rxLen-2:]) {
			buf = buf[2:]
			continue
		}
		deg := func(off int) float64 { return float64(int16(binary.LittleEndian.Uint16(buf[off:]))) / 100 }
		fb = &Feedback{
			Firmware: float64(buf[2]) / 10, HWError: buf[3], State: buf[4] >> 1 & 7,
			Roll: deg(12), Pitch: deg(14), Yaw: deg(16),
			MotorPitch: deg(18), MotorRoll: deg(20), MotorYaw: deg(22),
		}
		buf = buf[rxLen:]
	}
}
