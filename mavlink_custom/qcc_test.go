package mavlink_custom

import (
	"bytes"
	"encoding/hex"
	"math"
	"strings"
	"testing"

	"github.com/bluenviron/gomavlib/v3/pkg/dialect"
	"github.com/bluenviron/gomavlib/v3/pkg/frame"
	"github.com/bluenviron/gomavlib/v3/pkg/message"
)

func encode(t *testing.T, sys, comp byte, msg message.Message) string {
	t.Helper()
	rw := &dialect.ReadWriter{Dialect: GetCombinedDialect()}
	if err := rw.Initialize(); err != nil {
		t.Fatal(err)
	}
	var buf bytes.Buffer
	w := &frame.Writer{ByteWriter: &buf, DialectRW: rw, OutVersion: frame.V2,
		OutSystemID: sys, OutComponentID: comp}
	if err := w.Initialize(); err != nil {
		t.Fatal(err)
	}
	if err := w.WriteMessage(msg); err != nil {
		t.Fatal(err)
	}
	return strings.ToUpper(hex.EncodeToString(buf.Bytes()))
}

func compact(s string) string { return strings.ToUpper(strings.Join(strings.Fields(s), "")) }

// Frames from the server's integration guide (Hybrid Router encoder).
func TestQccFramesMatchServerSamples(t *testing.T) {
	control := encode(t, 255, 173, &MessageQccCameraControl{
		RequestId: 42, X: 0.25, Y: 0.75, TargetSystem: 17, TargetComponent: 100, CameraId: 0, Action: 2})
	want := compact("FD 1C 00 00 00 FF AD F4 A7 00 2A 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 80 3E 00 00 40 3F 11 64 00 02 CC 5E")
	if control != want {
		t.Fatalf("#42996\n got %s\nwant %s", control, want)
	}
	status := encode(t, 17, 100, &MessageQccCameraStatus{
		RequestId: 42, PitchDeg: -12.5, YawDeg: 24, Left: 0.25, Top: 0.25, Right: 0.75, Bottom: 0.75,
		Confidence: 0.875, CameraId: 0, Capabilities: 3, State: 2, Result: 1})
	want = compact("FD 28 00 00 00 11 64 F5 A7 00 2A 00 00 00 00 00 48 C1 00 00 00 00 00 00 C0 41 00 00 80 3E 00 00 80 3E 00 00 40 3F 00 00 40 3F 00 00 60 3F 00 03 02 01 FF C9")
	if status != want {
		t.Fatalf("#42997\n got %s\nwant %s", status, want)
	}
	_ = math.NaN
}
