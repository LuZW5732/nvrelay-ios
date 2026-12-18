package ts6usbcore

import (
	"bytes"
	"context"
	"net"
	"strings"
	"testing"

	"github.com/pion/webrtc/v4"
)

type watchSink struct {
	video chan Frame
	audio chan []byte
}

func (s *watchSink) OnWatchVideoFrame(b []byte, key bool, ts int64) {
	f := Frame{Payload: b, TimestampUs: ts}
	if key {
		f.Flags = flagKeyframe
	}
	s.video <- f
}
func (s *watchSink) OnWatchAudioOpus(data []byte)    { s.audio <- data }
func (*watchSink) OnWatchState(string, bool, string) {}

// Test the watch media path against a real publisher over loopback ICE,
// including normalized SDP, FU-A reassembly, source switching and PLI.
func TestWatchLoopback(t *testing.T) {
	e := startLocal(t, nil)
	from := localPeer(t)
	var settings webrtc.SettingEngine
	settings.SetNetworkTypes([]webrtc.NetworkType{webrtc.NetworkTypeUDP4})
	settings.SetIncludeLoopbackCandidate(true)
	settings.SetIPFilter(func(ip net.IP) bool { return ip.IsLoopback() })
	api, err := newUpstreamMediaAPI(settings)
	if err != nil {
		t.Fatal(err)
	}
	to, err := api.NewPeerConnection(webrtc.Configuration{})
	if err != nil {
		t.Fatal(err)
	}
	defer to.Close()
	link := newMediaLink(to)
	ctx, cancel := context.WithCancel(context.Background())
	w := &watchSession{ctx: ctx, pc: to}
	e.mu.Lock()
	e.watch = w
	e.mu.Unlock()
	defer func() {
		cancel()
		e.mu.Lock()
		e.watch = nil
		e.mu.Unlock()
	}()
	sink := &watchSink{video: make(chan Frame, 4), audio: make(chan []byte, 4)}
	e.SetWatchDelegate(sink)
	seen := make(chan struct{}, 1)
	to.OnTrack(func(track *webrtc.TrackRemote, _ *webrtc.RTPReceiver) { _ = e.readWatchTrack(w, track, seen) })
	connected := make(chan struct{}, 1)
	from.OnConnectionStateChange(func(s webrtc.PeerConnectionState) {
		if s == webrtc.PeerConnectionStateConnected {
			select {
			case connected <- struct{}{}:
			default:
			}
		}
	})
	gathered := webrtc.GatheringCompletePromise(from)
	if _, err = viewerOffer(from, e.video, e.audio, e.RequestKeyframe); err != nil {
		t.Fatal(err)
	}
	await(t, gathered)
	gathered = webrtc.GatheringCompletePromise(to)
	answer, err := link.acceptOffer(from.LocalDescription().SDP)
	if err != nil {
		t.Fatal(err)
	}
	for _, s := range []string{"a=extmap-allow-mixed", "a=msid-semantic: WMS", "a=ice-options:trickle", "a=rtcp-rsize", "profile-level-id=640c1f", "a=rtpmap:111 opus/48000/2"} {
		if !strings.Contains(answer, s) {
			t.Fatalf("missing %s in %s", s, answer)
		}
	}
	await(t, gathered)
	if err = from.SetRemoteDescription(webrtc.SessionDescription{Type: webrtc.SDPTypeAnswer, SDP: answer}); err != nil {
		t.Fatal(err)
	}
	c := await(t, link.local)
	if err = from.AddICECandidate(webrtc.ICECandidateInit{Candidate: c.Candidate, SDPMid: c.SDPMid, SDPMLineIndex: c.SDPMLineIndex}); err != nil {
		t.Fatal(err)
	}
	await(t, connected)
	pc := dialPC(t, e)
	device := dialSource(t, e.run.deviceListener)
	config := &Frame{Type: streamConfig, Payload: configBytes(t, StreamConfig{1920, 1080, 60, 8000, 48000})}
	for _, c := range []net.Conn{pc, device} {
		sendPC(t, c, config, &Frame{Type: ping})
		expect(t, c, pong)
	}
	send := func(c net.Conn, id byte) {
		video := append([]byte{0, 0, 0, 1, 0x65}, bytes.Repeat([]byte{id}, 4000)...)
		audio := []byte{0xf8, 0xff, id}
		sendPC(t, c, &Frame{Type: videoH264, Payload: video}, &Frame{Type: audioOpus, Payload: audio})
	}
	send(device, 1)
	sendPC(t, device, &Frame{Type: ping})
	expect(t, device, pong)
	send(pc, 2)
	check := func(id byte) {
		t.Helper()
		f := await(t, sink.video)
		if f.Flags != 1 || len(f.Payload) != 4005 || !bytes.Equal(f.Payload[5:], bytes.Repeat([]byte{id}, 4000)) {
			t.Fatal("incorrect watch video", len(f.Payload))
		}
		if data := await(t, sink.audio); !bytes.Equal(data, []byte{0xf8, 0xff, id}) {
			t.Fatal("incorrect watch audio", data)
		}
	}
	check(2)
	await(t, seen)
	expect(t, pc, forceIDR)
	if err := e.SetActiveSource(deviceScreen); err != nil {
		t.Fatal(err)
	}
	expect(t, device, forceIDR)
	send(pc, 3)
	send(device, 4)
	check(4)
}
