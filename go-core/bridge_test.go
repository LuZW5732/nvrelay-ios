package ts6usbcore

import (
	"bytes"
	"context"
	"encoding/json"
	"net"
	"os"
	"path/filepath"
	"testing"
	"time"
)

type previewSink struct {
	frames chan Frame
}

func (*previewSink) OnStatusJSON(string)  {}
func (*previewSink) OnLog(string, string) {}
func (s *previewSink) OnVideoFrame(data []byte, key bool, us int64) {
	f := Frame{Type: videoH264, Payload: data, TimestampUs: us}
	if key {
		f.Flags = flagKeyframe
	}
	s.frames <- f
}

func startLocal(t *testing.T, delegate Delegate) *Engine {
	t.Helper()
	e, err := NewEngine(&Config{ListenAddr: "127.0.0.1:0", DeviceListenAddr: "127.0.0.1:0", EnablePreview: delegate != nil}, delegate)
	if err != nil {
		t.Fatal(err)
	}
	if err := e.Start(); err != nil {
		t.Fatal(err)
	}
	t.Cleanup(e.Stop)
	return e
}

func dialPC(t *testing.T, e *Engine) net.Conn {
	t.Helper()
	return dialSource(t, e.run.listener)
}

func dialSource(t *testing.T, ln net.Listener) net.Conn {
	t.Helper()
	c, err := net.DialTimeout("tcp", ln.Addr().String(), 2*time.Second)
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { _ = c.Close() })
	if err := c.SetDeadline(time.Now().Add(5 * time.Second)); err != nil {
		t.Fatal(err)
	}
	return c
}

func sendPC(t *testing.T, c net.Conn, frames ...*Frame) {
	t.Helper()
	for _, f := range frames {
		if err := writeFrame(c, f); err != nil {
			t.Fatal(err)
		}
	}
}

func expect(t *testing.T, c net.Conn, kind int) *Frame {
	t.Helper()
	f, err := readFrame(c)
	if err != nil || f.Type != kind {
		t.Fatalf("expected %#x, got %#v (%v)", kind, f, err)
	}
	return f
}

func statusOf(t *testing.T, e *Engine) snapshot {
	t.Helper()
	var s snapshot
	if err := json.Unmarshal([]byte(e.StatusJSON()), &s); err != nil {
		t.Fatal(err)
	}
	return s
}

func TestIngest(t *testing.T) {
	sink := &previewSink{frames: make(chan Frame, 1)}
	e := startLocal(t, sink)
	c := dialPC(t, e)
	video := &Frame{Type: videoH264, Flags: 1, TimestampUs: 0xff000001, Payload: []byte{0, 0, 0, 1, 0x67, 0x42, 0xe0, 31, 0, 0, 0, 1, 0x68, 0x44, 0, 0, 0, 1, 0x65, 0x88}}
	sendPC(t, c, &Frame{Type: streamConfig, Payload: configBytes(t, StreamConfig{1920, 1080, 60, 8000, 48000})},
		video, &Frame{Type: audioOpus, TimestampUs: 101, Payload: []byte{0xf8, 0xff, 0xfe}}, &Frame{Type: ping, TimestampUs: 123})
	if f := expect(t, c, pong); f.TimestampUs != 123 {
		t.Fatal("PONG clock", f)
	}
	select {
	case f := <-sink.frames:
		if f.Flags != 1 || f.TimestampUs != video.TimestampUs || !bytes.Equal(f.Payload, video.Payload) {
			t.Fatalf("preview %#v", f)
		}
	case <-time.After(2 * time.Second):
		t.Fatal("missing preview")
	}
	e.RequestKeyframe()
	expect(t, c, forceIDR)
	e.RequestKeyframe()
	sendPC(t, c, &Frame{Type: ping})
	expect(t, c, pong) // second FORCE_IDR would have arrived first
	s := statusOf(t, e)
	if !s.USBConnected || s.TS6Connected || s.Publishing || s.VideoFrames != 1 || s.AudioFrames != 1 ||
		s.Width != 1920 || s.Height != 1080 || s.FPS != 60 || s.Keyframes != 1 || s.VideoBytes != int64(len(video.Payload)) || s.LastError != "" {
		t.Fatalf("stats %+v", s)
	}
	if e.ListChannelsJSON() != "[]" || e.StartPublish() == nil || e.MoveToChannel("1") == nil {
		t.Fatal("offline controls")
	}
	e.Stop()
	if _, err := c.Read(make([]byte, 1)); err == nil {
		t.Fatal("connection still open")
	}
	if statusOf(t, e).USBConnected {
		t.Fatal("still connected")
	}
	if err := e.Start(); err != nil {
		t.Fatal("restart", err)
	}
	if statusOf(t, e).VideoFrames != 0 {
		t.Fatal("stale counters")
	}
}

func TestReplaceSender(t *testing.T) {
	e := startLocal(t, nil)
	first := dialPC(t, e)
	sendPC(t, first, &Frame{Type: streamConfig, Payload: configBytes(t, StreamConfig{640, 480, 30, 1200, 0})}, &Frame{Type: ping})
	expect(t, first, pong)
	e.RequestKeyframe()
	expect(t, first, forceIDR)
	if _, err := first.Write([]byte("TS")); err != nil {
		t.Fatal(err)
	} // blocked inside a partial header
	second := dialPC(t, e)
	sendPC(t, second, &Frame{Type: streamConfig, Payload: configBytes(t, StreamConfig{1280, 720, 60, 4800, 0})}, &Frame{Type: ping})
	expect(t, second, pong)
	if _, err := first.Read(make([]byte, 1)); err == nil {
		t.Fatal("previous sender still open")
	}
	e.RequestKeyframe()
	expect(t, second, forceIDR)
	if s := statusOf(t, e); !s.USBConnected || s.Width != 1280 || s.LastError != "" {
		t.Fatal(s)
	}
}

func TestSampleClock(t *testing.T) {
	var c sampleClock
	for _, v := range []struct {
		us   uint32
		want time.Duration
	}{
		{0xffffffff - 9999, 20 * time.Millisecond}, {10000, 20 * time.Millisecond},
		{10000, time.Millisecond}, {10001, time.Millisecond}, {2000000, 200 * time.Millisecond},
	} {
		if got := c.next(v.us, 20*time.Millisecond); got != v.want {
			t.Fatalf("%d: %v, want %v", v.us, got, v.want)
		}
	}
}

func TestIdentityPersistence(t *testing.T) {
	path := filepath.Join(t.TempDir(), "subdir", "identity")
	a, err := loadIdentity(context.Background(), path)
	if err != nil {
		t.Fatal(err)
	}
	b, err := loadIdentity(context.Background(), path)
	if err != nil || a.SecurityLevel() < 8 || a.PublicKey() != b.PublicKey() {
		t.Fatal("identity mismatch", err)
	}
	if err := os.WriteFile(path, []byte("broken"), 0600); err != nil {
		t.Fatal(err)
	}
	if _, err := loadIdentity(context.Background(), path); err == nil {
		t.Fatal("overwrote corrupt identity")
	}
}
