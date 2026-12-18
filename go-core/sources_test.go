package ts6usbcore

import (
	"encoding/json"
	"net"
	"strings"
	"testing"
	"time"
)

func TestDualSourceRouting(t *testing.T) {
	sink := &previewSink{frames: make(chan Frame, 10)}
	e := startLocal(t, sink)
	pc := dialPC(t, e)
	device := dialSource(t, e.run.deviceListener)
	syncSender := func(c net.Conn, frames ...*Frame) {
		t.Helper()
		sendPC(t, c, append(frames, &Frame{Type: ping})...)
		expect(t, c, pong) // barrier, also rejects any stray FORCE_IDR
	}
	configure := func(c net.Conn, w int) {
		syncSender(c, &Frame{Type: streamConfig, Payload: configBytes(t, StreamConfig{w, 720, 30, 1200, 48000})})
	}
	media := func(c net.Conn, ts int64) {
		syncSender(c, &Frame{Type: videoH264, TimestampUs: ts, Payload: []byte{0, 0, 0, 1, 0x65, byte(ts)}, Flags: flagKeyframe}, &Frame{Type: audioOpus, TimestampUs: ts, Payload: []byte{0xf8, 0xff, 0xfe}})
	}
	configure(pc, 1280)
	configure(device, 960)
	check := func(mode string, width int, n int64) {
		t.Helper()
		s := statusOf(t, e)
		if !s.USBConnected || !s.PCUSBConnected || !s.DeviceScreenConnected || s.ActiveSource != mode || s.Width != width || s.VideoFrames != n || s.AudioFrames != n || s.Keyframes != n || s.VideoBytes != 6*n || s.LastError != "" {
			t.Fatalf("status %+v", s)
		}
	}
	media(device, 1)
	media(pc, 2)
	if f := await(t, sink.frames); f.TimestampUs != 2 {
		t.Fatal("inactive preview", f)
	}
	check(pcUSB, 1280, 1)
	e.RequestKeyframe()
	expect(t, pc, forceIDR)
	syncSender(device)
	if err := e.SetActiveSource("unknown"); err == nil {
		t.Fatal("invalid source")
	}
	check(pcUSB, 1280, 1)
	if err := e.SetActiveSource(deviceScreen); err != nil {
		t.Fatal(err)
	}
	expect(t, device, forceIDR)
	check(deviceScreen, 960, 1)
	media(pc, 3)
	media(device, 4)
	if f := await(t, sink.frames); f.TimestampUs != 4 {
		t.Fatal("wrong preview", f)
	}
	check(deviceScreen, 960, 2)
	// Fast round trip must bypass the standard 500 ms suppression window.
	if err := e.SetActiveSource(pcUSB); err != nil {
		t.Fatal(err)
	}
	expect(t, pc, forceIDR)
	if err := e.SetActiveSource(deviceScreen); err != nil {
		t.Fatal(err)
	}
	expect(t, device, forceIDR)
	if err := e.SetActiveSource(deviceScreen); err != nil {
		t.Fatal(err)
	}
	syncSender(device)
	time.Sleep(510 * time.Millisecond)
	e.RequestKeyframe()
	expect(t, device, forceIDR)
	syncSender(pc)
	_ = device.Close()
	deadline := time.Now().Add(2 * time.Second)
	for statusOf(t, e).DeviceScreenConnected && time.Now().Before(deadline) {
		time.Sleep(time.Millisecond)
	}
	if s := statusOf(t, e); s.USBConnected || !s.PCUSBConnected || s.Width != 0 || s.DeviceScreenConnected {
		t.Fatal(s)
	}
	e.RequestKeyframe()
	syncSender(pc)
	if err := e.SetActiveSource(pcUSB); err != nil {
		t.Fatal(err)
	}
	expect(t, pc, forceIDR)
	if s := statusOf(t, e); !s.USBConnected || s.Width != 1280 {
		t.Fatal(s)
	}
}

func TestSourceDefaultsAndStatusContract(t *testing.T) {
	if _, err := NewEngine(&Config{ActiveSource: "phone"}, nil); err == nil {
		t.Fatal("invalid config")
	}
	e, err := NewEngine(&Config{}, nil)
	if err != nil {
		t.Fatal(err)
	}
	if e.cfg.ListenAddr != "127.0.0.1:12345" || e.cfg.DeviceListenAddr != "127.0.0.1:12346" || statusOf(t, e).ActiveSource != "pc_usb" {
		t.Fatal(e.cfg)
	}
	var fields map[string]any
	if err := json.Unmarshal([]byte(e.StatusJSON()), &fields); err != nil {
		t.Fatal(err)
	}
	for _, k := range strings.Fields("ts6_connected usb_connected publishing channel_id stream_name viewers video_frames audio_frames video_bytes keyframes width height fps last_error active_source pc_usb_connected device_screen_connected watching_stream_id server_name self_client_id input_muted output_muted away") {
		if _, ok := fields[k]; !ok {
			t.Errorf("missing %s", k)
		}
	}
	e, err = NewEngine(&Config{ActiveSource: deviceScreen, ListenAddr: "127.0.0.1:0", DeviceListenAddr: "127.0.0.1:0"}, nil)
	if err != nil {
		t.Fatal(err)
	}
	if err = e.Start(); err != nil {
		t.Fatal(err)
	}
	defer e.Stop()
	pc := dialPC(t, e)
	sendPC(t, pc, &Frame{Type: ping})
	expect(t, pc, pong)
	if s := statusOf(t, e); s.ActiveSource != deviceScreen || s.USBConnected || !s.PCUSBConnected {
		t.Fatal(s)
	}
	e.Stop()
	if s := statusOf(t, e); s.USBConnected || s.PCUSBConnected || s.DeviceScreenConnected {
		t.Fatal(s)
	}
}

func TestSecondListenerFailureRollsBack(t *testing.T) {
	busy, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	defer busy.Close()
	e, err := NewEngine(&Config{ListenAddr: "127.0.0.1:0", DeviceListenAddr: busy.Addr().String()}, nil)
	if err != nil {
		t.Fatal(err)
	}
	if err = e.Start(); err == nil || e.run != nil {
		t.Fatal("overlapping listener accepted")
	}
	_ = busy.Close()
	if err = e.Start(); err != nil {
		t.Fatal(err)
	}
	e.Stop()
}

type slowPreview struct {
	previewSink
	release chan struct{}
}

func (s *slowPreview) OnVideoFrame(data []byte, key bool, ts int64) {
	s.previewSink.OnVideoFrame(data, key, ts)
	if ts == 1 {
		<-s.release
	}
}

func TestSwitchWithQueuedPreview(t *testing.T) {
	sink := &slowPreview{previewSink{frames: make(chan Frame, 5)}, make(chan struct{})}
	e := startLocal(t, sink)
	pc := dialPC(t, e)
	device := dialSource(t, e.run.deviceListener)
	config := &Frame{Type: streamConfig, Payload: configBytes(t, StreamConfig{640, 360, 30, 1000, 0})}
	video := func(ts int64) *Frame {
		return &Frame{Type: videoH264, Flags: flagKeyframe, TimestampUs: ts, Payload: []byte{0, 0, 0, 1, 0x65, 1}}
	}
	sendPC(t, pc, config, video(1))
	if f := await(t, sink.frames); f.TimestampUs != 1 {
		t.Fatal(f)
	}
	sendPC(t, pc, video(2), video(3), &Frame{Type: ping})
	expect(t, pc, pong)
	sendPC(t, device, config, &Frame{Type: ping})
	expect(t, device, pong)
	if err := e.SetActiveSource(deviceScreen); err != nil {
		t.Fatal(err)
	}
	expect(t, device, forceIDR)
	sendPC(t, device, video(4), &Frame{Type: ping})
	expect(t, device, pong)
	close(sink.release)
	if f := await(t, sink.frames); f.TimestampUs != 4 {
		t.Fatal("stale preview", f)
	}
}
