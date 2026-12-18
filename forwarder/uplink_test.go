package forwarder

import (
	"net"
	"sync/atomic"
	"testing"
	"time"

	"github.com/bluenviron/gomavlib/v3"
	"github.com/bluenviron/gomavlib/v3/pkg/dialects/common"
	"github.com/bluenviron/gomavlib/v3/pkg/message"

	"DroneBridge/config"
	"DroneBridge/web"
)

var (
	px4Heartbeat = &common.MessageHeartbeat{
		Type: common.MAV_TYPE_QUADROTOR, Autopilot: common.MAV_AUTOPILOT_PX4,
		CustomMode: 3 << 16, MavlinkVersion: 3, // POSCTL
	}
	gimbalHeartbeat = &common.MessageHeartbeat{
		Type: common.MAV_TYPE_GIMBAL, Autopilot: common.MAV_AUTOPILOT_INVALID, MavlinkVersion: 3,
	}
)

// compNode is a MAVLink device with system ID 1 and the given component ID.
func compNode(t *testing.T, addr string, compID uint8) *gomavlib.Node {
	t.Helper()
	n, err := createOutboundNode(gomavlib.EndpointUDPClient{Address: addr}, 1, compID)
	if err != nil {
		t.Fatal(err)
	}
	waitChannel(t, n)
	return n
}

func sendMsg(t *testing.T, n *gomavlib.Node, m message.Message) {
	t.Helper()
	if err := n.WriteMessageAll(m); err != nil {
		t.Fatal(err)
	}
}

func TestIsAutopilotSource(t *testing.T) {
	for _, c := range []struct {
		sys, comp uint8
		want      bool
	}{{1, 1, true}, {1, 154, false}, {1, 100, false}, {255, 1, false}, {0, 1, false}} {
		if got := isAutopilotSource(c.sys, c.comp); got != c.want {
			t.Errorf("isAutopilotSource(%d,%d)=%v", c.sys, c.comp, got)
		}
	}
}

// Startup must not take a gimbal HEARTBEAT for the flight controller.
func TestStartupWaitsForAutopilotHeartbeat(t *testing.T) {
	addr := freeUDPAddr(t)
	cm5 := testNode(t, gomavlib.EndpointUDPServer{Address: addr}, 255)
	defer cm5.Close()
	gimbal := compNode(t, addr, 154)
	defer gimbal.Close()

	sendMsg(t, gimbal, gimbalHeartbeat)
	if _, ok := WaitForListenerHeartbeat(cm5, 300*time.Millisecond); ok {
		t.Fatal("gimbal heartbeat was accepted as the flight controller")
	}

	px4 := compNode(t, addr, 1)
	defer px4.Close()
	sendMsg(t, px4, px4Heartbeat)
	if sys, ok := WaitForListenerHeartbeat(cm5, 3*time.Second); !ok || sys != 1 {
		t.Fatalf("got sys=%d ok=%v", sys, ok)
	}
}

// Real uplink loop: gimbal frames are forwarded but do not change vehicle state.
func TestUplinkGimbalHeartbeatDoesNotChangeVehicleState(t *testing.T) {
	cm5Addr, serverAddr := freeUDPAddr(t), freeUDPAddr(t)

	// EndpointCustom is what marks the Ethernet link in the arbiter.
	la, err := net.ResolveUDPAddr("udp", cm5Addr)
	if err != nil {
		t.Fatal(err)
	}
	pc, err := net.ListenUDP("udp", la)
	if err != nil {
		t.Fatal(err)
	}
	listener := testNode(t, gomavlib.EndpointCustom{ReadWriteCloser: &udpPipe{c: pc}}, 255)
	server := testNode(t, gomavlib.EndpointUDPServer{Address: serverAddr}, 250)
	defer server.Close()
	sender := testNode(t, gomavlib.EndpointUDPClient{Address: serverAddr}, 1)
	defer sender.Close()

	px4Links.mu.Lock()
	oldActive, oldCh := px4Links.snap.active, px4Links.ch[linkEth]
	px4Links.snap.active = linkEth
	px4Links.mu.Unlock()
	defer func() {
		px4Links.mu.Lock()
		px4Links.snap.active, px4Links.ch[linkEth] = oldActive, oldCh
		px4Links.mu.Unlock()
	}()

	f := &Forwarder{
		cfg:              &config.Config{},
		listenerNode:     listener,
		senderNode:       sender,
		isHealthy:        true,
		stopCh:           make(chan struct{}),
		pixhawkConnected: make(chan struct{}),
		lastSeqNum:       map[mavlinkSeqKey]*seqHist{},
		msgInByID:        map[uint32]uint64{},
		msgOutByID:       map[uint32]uint64{},
	}
	done := make(chan struct{})
	go func() { defer close(done); f.receiveAndForward() }()
	defer func() { close(f.stopCh); listener.Close(); <-done }()

	// The pipe replies to the last peer, so each device can connect to it.
	px4 := compNode(t, cm5Addr, 1)
	defer px4.Close()
	gimbal := compNode(t, cm5Addr, 154)
	defer gimbal.Close()

	// forwardedFrom returns once the server has a HEARTBEAT from compID.
	var sent atomic.Int32
	forwardedFrom := func(src *gomavlib.Node, hb *common.MessageHeartbeat, compID uint8) {
		t.Helper()
		deadline := time.After(3 * time.Second)
		for {
			sendMsg(t, src, hb)
			sent.Add(1)
			retry := time.After(100 * time.Millisecond)
		wait:
			for {
				select {
				case ev := <-server.Events():
					if fr, ok := ev.(*gomavlib.EventFrame); ok && fr.ComponentID() == compID {
						return
					}
				case <-retry:
					break wait
				case <-deadline:
					t.Fatalf("comp %d not forwarded", compID)
				}
			}
		}
	}

	forwardedFrom(px4, px4Heartbeat, 1)
	before := web.GetTelemetrySnapshot()
	forwardedFrom(gimbal, gimbalHeartbeat, 154)
	after := web.GetTelemetrySnapshot()

	if before.FlightMode == "" || after.FlightMode != before.FlightMode {
		t.Fatalf("flight mode changed by gimbal: %q -> %q", before.FlightMode, after.FlightMode)
	}
}

// udpPipe adapts an unconnected UDP socket to the ReadWriteCloser of EndpointCustom.
type udpPipe struct {
	c    *net.UDPConn
	peer atomic.Pointer[net.UDPAddr]
}

func (p *udpPipe) Read(b []byte) (int, error) {
	n, addr, err := p.c.ReadFromUDP(b)
	if addr != nil {
		p.peer.Store(addr)
	}
	return n, err
}

func (p *udpPipe) Write(b []byte) (int, error) {
	if addr := p.peer.Load(); addr != nil {
		return p.c.WriteToUDP(b, addr)
	}
	return len(b), nil
}

func (p *udpPipe) Close() error { return p.c.Close() }
