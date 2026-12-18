package forwarder

import (
	"runtime/debug"

	"github.com/bluenviron/gomavlib/v3"

	"DroneBridge/logger"
)

// closeSenderNode closes a sender node at most once. A failed rebuild leaves the
// closed node in f.senderNode, and gomavlib panics if Close is called on it again.
func (f *Forwarder) closeSenderNode(node *gomavlib.Node) {
	f.senderCloseMu.Lock()
	defer f.senderCloseMu.Unlock()
	if node == nil || node == f.closedSender {
		return
	}
	f.closedSender = node
	node.Close()
}

// recoverServerFrame must be deferred. It drops the current server frame on panic
// and keeps the service running.
func recoverServerFrame() {
	if r := recover(); r != nil {
		logger.Error("[SERVER->PIXHAWK] dropped frame after panic: %v\n%s", r, debug.Stack())
	}
}

// autopilotCompID is MAV_COMP_ID_AUTOPILOT1.
const autopilotCompID = 1

// isAutopilotSource reports whether a frame from the PX4 links was sent by the
// flight controller itself, not by a GCS or by a gimbal/camera behind it.
func isAutopilotSource(sysID, compID uint8) bool {
	return sysID != 0 && sysID != 255 && compID == autopilotCompID
}
