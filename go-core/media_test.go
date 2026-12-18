package ts6usbcore

import (
	"bytes"
	"net"
	"slices"
	"strings"
	"testing"
	"time"

	"github.com/honeybbq/teamspeak-go/stream"
	"github.com/pion/rtcp"
	"github.com/pion/rtp"
	"github.com/pion/webrtc/v4"
)

func localPeer(t *testing.T) *webrtc.PeerConnection {
	t.Helper()
	var settings webrtc.SettingEngine
	settings.SetNetworkTypes([]webrtc.NetworkType{webrtc.NetworkTypeUDP4})
	settings.SetIncludeLoopbackCandidate(true)
	settings.SetIPFilter(func(ip net.IP) bool { return ip.IsLoopback() })
	api, err := newMediaAPI(settings)
	if err != nil {
		t.Fatal(err)
	}
	pc, err := api.NewPeerConnection(webrtc.Configuration{})
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { _ = pc.Close() })
	return pc
}

func TestMediaNetwork(t *testing.T) {
	// Default mobile/NAT mode: no ICEUDPMux, dual-stack UDP4+UDP6, default STUNs.
	n, err := openMediaNetwork(0, "", nil)
	if err != nil {
		t.Fatal(err)
	}
	defer n.Close()
	if n.mux != nil {
		t.Fatal("expected nil mux in default NAT client mode")
	}
	if !slices.Equal(n.config.ICEServers[0].URLs, defaultICEURLs) {
		t.Fatal(n.config.ICEServers)
	}
	if _, err := newMediaAPI(n.settings); err != nil {
		t.Fatal(err)
	}

	// Explicit advertiseIP mode: uses ICEUDPMux.
	srv, err := openMediaNetwork(0, "1.2.3.4", []string{"stun:stun.qq.com:3478", "turn:alice:secret@turn.example.com:3478"})
	if err != nil {
		t.Fatal(err)
	}
	defer srv.Close()
	if srv.mux == nil || len(srv.mux.GetListenAddresses()) == 0 {
		t.Fatal("missing UDP mux binding for advertiseIP mode")
	}
	if len(srv.config.ICEServers) != 2 || srv.config.ICEServers[1].Username != "alice" || srv.config.ICEServers[1].Credential != "secret" ||
		!slices.Equal(srv.config.ICEServers[1].URLs, []string{"turn:turn.example.com:3478"}) {
		t.Fatalf("unexpected parsed ICE servers: %+v", srv.config.ICEServers)
	}
}

func TestOfferAudioFirst(t *testing.T) {
	for _, withAudio := range []bool{false, true} {
		pc := localPeer(t)
		video, audio, err := newTracks()
		if err != nil {
			t.Fatal(err)
		}
		if video.ID() != "video" || audio.ID() != "audio" || video.StreamID() != "screen" || audio.StreamID() != "screen" {
			t.Fatal("unexpected track IDs")
		}
		if !withAudio {
			audio = nil
		}
		sdp, err := viewerOffer(pc, video, audio, nil)
		if err != nil {
			t.Fatal(err)
		}
		a, v := strings.Index(sdp, "m=audio "), strings.Index(sdp, "m=video ")
		if a < 0 || v <= a {
			t.Fatalf("audio=%v: %s", withAudio, sdp)
		}
		for _, line := range []string{"a=rtpmap:111 opus/48000/2", "a=rtpmap:96 H264/90000", "a=fmtp:96 level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=640c1f",
			"a=rtcp-fb:96 nack", "a=rtcp-fb:96 nack pli", "a=rtcp-fb:96 ccm fir", "a=rtcp-fb:96 goog-remb", "a=rtcp-fb:96 transport-cc"} {
			if !strings.Contains(sdp, line+"\r\n") {
				t.Fatalf("missing %q: %s", line, sdp)
			}
		}
	}
}

func TestCandidateBuffer(t *testing.T) {
	pc := localPeer(t)
	link := newMediaLink(pc)
	remote := localPeer(t)
	video, _, err := newTracks()
	if err != nil {
		t.Fatal(err)
	}
	offer, err := viewerOffer(remote, video, nil, nil)
	if err != nil {
		t.Fatal(err)
	}
	_, after, _ := strings.Cut(offer, "a=ice-ufrag:")
	ufrag, _, _ := strings.Cut(after, "\r\n")
	candidate := func(u string) stream.IceCandidate {
		return stream.IceCandidate{Candidate: "candidate:1 1 udp 2130706431 127.0.0.1 50000 typ host ufrag " + u}
	}
	for range 130 {
		link.onCandidate(candidate("stale"))
	}
	link.onCandidate(candidate(ufrag))
	if len(link.remote) != 128 {
		t.Fatalf("unbounded queue: %d", len(link.remote))
	}
	if err := link.setRemote(webrtc.SDPTypeOffer, offer); err != nil {
		t.Fatal(err)
	}
	if len(link.remote) != 0 {
		t.Fatal("queue not flushed")
	}
	link.onCandidate(candidate(ufrag))
	if len(link.remote) != 0 {
		t.Fatal("matching candidate buffered")
	}
	link.onCandidate(candidate("next-generation"))
	if len(link.remote) != 1 {
		t.Fatal("mismatched ufrag not buffered")
	}
}

func await[T any](t *testing.T, ch <-chan T) T {
	t.Helper()
	select {
	case v := <-ch:
		return v
	case <-time.After(5 * time.Second):
		t.Fatal("timed out waiting for WebRTC")
	}
	var zero T
	return zero
}

// Exercise real packetization, local ICE/DTLS/SRTP transport and RTCP with no
// TS6 server, external network, STUN, or platform capture devices.
func TestLoopbackMediaAndFeedback(t *testing.T) {
	e := startLocal(t, nil)
	from, to := localPeer(t), localPeer(t)
	received := make(chan *rtp.Packet, 2)
	to.OnTrack(func(track *webrtc.TrackRemote, _ *webrtc.RTPReceiver) {
		if p, _, err := track.ReadRTP(); err == nil {
			received <- p
		}
	})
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
	if _, err := viewerOffer(from, e.video, e.audio, e.RequestKeyframe); err != nil {
		t.Fatal(err)
	}
	await(t, gathered)
	if err := to.SetRemoteDescription(*from.LocalDescription()); err != nil {
		t.Fatal(err)
	}
	answer, err := to.CreateAnswer(nil)
	if err != nil {
		t.Fatal(err)
	}
	gathered = webrtc.GatheringCompletePromise(to)
	if err = to.SetLocalDescription(answer); err != nil {
		t.Fatal(err)
	}
	await(t, gathered)
	if err = from.SetRemoteDescription(*to.LocalDescription()); err != nil {
		t.Fatal(err)
	}
	await(t, connected)
	c := dialPC(t, e)
	video := []byte{0, 0, 0, 1, 0x65, 0x88, 0x80}
	audio := []byte{0xf8, 0xff, 0xfe}
	sendPC(t, c, &Frame{Type: streamConfig, Payload: configBytes(t, StreamConfig{1280, 720, 60, 6000, 48000})},
		&Frame{Type: videoH264, Payload: video}, &Frame{Type: audioOpus, Payload: audio})
	packets := map[uint8]*rtp.Packet{}
	for range 2 {
		p := await(t, received)
		packets[p.PayloadType] = p
	}
	if packets[96] == nil || packets[111] == nil || !bytes.Equal(packets[96].Payload, video[4:]) || !bytes.Equal(packets[111].Payload, audio) {
		t.Fatalf("unexpected RTP payloads: %v", packets)
	}
	ssrc := packets[96].SSRC
	if err := to.WriteRTCP([]rtcp.Packet{&rtcp.PictureLossIndication{MediaSSRC: ssrc}}); err != nil {
		t.Fatal(err)
	}
	expect(t, c, forceIDR)
	time.Sleep(525 * time.Millisecond)
	if err := to.WriteRTCP([]rtcp.Packet{&rtcp.FullIntraRequest{MediaSSRC: ssrc, FIR: []rtcp.FIREntry{{SSRC: ssrc, SequenceNumber: 1}}}}); err != nil {
		t.Fatal(err)
	}
	expect(t, c, forceIDR)
}
