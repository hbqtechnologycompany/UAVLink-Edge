package forwarder

import (
	"net"
	"testing"
	"time"

	"github.com/bluenviron/gomavlib/v3"
	"github.com/bluenviron/gomavlib/v3/pkg/dialects/common"
	"github.com/bluenviron/gomavlib/v3/pkg/message"

	"DroneBridge/config"
	"DroneBridge/mavlink_custom"
)

func freeUDPAddr(t *testing.T) string {
	t.Helper()
	c, err := net.ListenPacket("udp", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	defer c.Close()
	return c.LocalAddr().String()
}

func testNode(t *testing.T, ep gomavlib.EndpointConf, sysID uint8) *gomavlib.Node {
	t.Helper()
	n, err := gomavlib.NewNode(gomavlib.NodeConf{
		Endpoints:        []gomavlib.EndpointConf{ep},
		Dialect:          mavlink_custom.GetCombinedDialect(),
		OutVersion:       gomavlib.V2,
		OutSystemID:      sysID,
		HeartbeatDisable: true,
	})
	if err != nil {
		t.Fatal(err)
	}
	return n
}

func waitFrame(t *testing.T, n *gomavlib.Node) *gomavlib.EventFrame {
	t.Helper()
	deadline := time.After(3 * time.Second)
	for {
		select {
		case ev := <-n.Events():
			if fr, ok := ev.(*gomavlib.EventFrame); ok {
				return fr
			}
		case <-deadline:
			t.Fatal("no frame received")
			return nil
		}
	}
}

func waitChannel(t *testing.T, n *gomavlib.Node) *gomavlib.Channel {
	t.Helper()
	select {
	case ev := <-n.Events():
		if open, ok := ev.(*gomavlib.EventChannelOpen); ok {
			return open.Channel
		}
		t.Fatalf("unexpected event %T", ev)
	case <-time.After(3 * time.Second):
		t.Fatal("channel did not open")
	}
	return nil
}

// Server -> CM5 receiveFromServer -> active PX4 link, over real UDP sockets.
func TestDownlinkForwardsGimbalCommandsAndSurvivesRebuild(t *testing.T) {
	px4Addr, cm5Addr := freeUDPAddr(t), freeUDPAddr(t)

	px4 := testNode(t, gomavlib.EndpointUDPServer{Address: px4Addr}, 1)
	defer px4.Close()
	listener := testNode(t, gomavlib.EndpointUDPClient{Address: px4Addr}, 1)
	defer listener.Close()
	ch := waitChannel(t, listener)

	px4Links.mu.Lock()
	oldActive, oldCh := px4Links.snap.active, px4Links.ch[linkEth]
	px4Links.snap.active, px4Links.ch[linkEth] = linkEth, ch
	px4Links.mu.Unlock()
	defer func() {
		px4Links.mu.Lock()
		px4Links.snap.active, px4Links.ch[linkEth] = oldActive, oldCh
		px4Links.mu.Unlock()
	}()

	sender := testNode(t, gomavlib.EndpointUDPServer{Address: cm5Addr}, 1)
	f := &Forwarder{
		cfg:             &config.Config{},
		listenerNode:    listener,
		senderNode:      sender,
		stopCh:          make(chan struct{}),
		senderRebuildCh: make(chan struct{}, 1),
		msgSrvInByID:    map[uint32]uint64{},
		msgSrvOutByID:   map[uint32]uint64{},
	}
	done := make(chan struct{})
	go func() { defer close(done); f.receiveFromServer() }()

	server := testNode(t, gomavlib.EndpointUDPClient{Address: cm5Addr}, 255)
	defer server.Close()
	waitChannel(t, server)

	send := func(m message.Message) {
		t.Helper()
		if err := server.WriteMessageAll(m); err != nil {
			t.Fatal(err)
		}
	}
	cmd := &common.MessageCommandLong{
		TargetSystem: 1, TargetComponent: 154,
		Command: common.MAV_CMD_DO_GIMBAL_MANAGER_PITCHYAW, Param1: -30, Param2: 15,
	}

	// A telemetry echo must be dropped, so the first frame at PX4 is the command.
	send(&common.MessageHeartbeat{})
	send(cmd)
	got, ok := waitFrame(t, px4).Message().(*common.MessageCommandLong)
	if !ok || *got != *cmd {
		t.Fatalf("PX4 got %#v, want %#v", got, cmd)
	}

	pitchYaw := &common.MessageGimbalManagerSetPitchyaw{TargetSystem: 1, TargetComponent: 154, Pitch: -0.5, Yaw: 0.25}
	send(pitchYaw)
	gotPY, ok := waitFrame(t, px4).Message().(*common.MessageGimbalManagerSetPitchyaw)
	if !ok || *gotPY != *pitchYaw {
		t.Fatalf("PX4 got %#v, want %#v", gotPY, pitchYaw)
	}

	// Close the sender twice (failed rebuild followed by another): no panic.
	f.closeSenderNode(sender)
	f.closeSenderNode(sender)

	// Then a successful rebuild must resume forwarding.
	rebuilt := testNode(t, gomavlib.EndpointUDPServer{Address: cm5Addr}, 1)
	f.senderMu.Lock()
	f.senderNode = rebuilt
	f.senderMu.Unlock()
	f.senderRebuildCh <- struct{}{}

	deadline := time.After(3 * time.Second)
	for resumed := false; !resumed; {
		send(cmd)
		select {
		case ev := <-px4.Events():
			_, resumed = ev.(*gomavlib.EventFrame)
		case <-time.After(100 * time.Millisecond):
		case <-deadline:
			t.Fatal("forwarding did not resume after rebuild")
		}
	}

	close(f.stopCh)
	<-done
	f.closeSenderNode(rebuilt)
}

func TestLogThrottle(t *testing.T) {
	th, t0 := newLogThrottle(time.Second), time.Unix(100, 0)
	if ok, _ := th.allow("a", t0); !ok {
		t.Fatal("first message must be logged")
	}
	if ok, _ := th.allow("a", t0.Add(500*time.Millisecond)); ok {
		t.Fatal("message inside the interval must be skipped")
	}
	if ok, _ := th.allow("b", t0); !ok {
		t.Fatal("kinds are throttled independently")
	}
	if ok, n := th.allow("a", t0.Add(time.Second)); !ok || n != 1 {
		t.Fatalf("got ok=%v skipped=%d, want true 1", ok, n)
	}
}
