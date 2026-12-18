package ts6usbcore

import (
	"context"
	"errors"
	"fmt"
	"net"
	"strings"
	"sync"
	"time"

	"github.com/honeybbq/teamspeak-go/stream"
	"github.com/pion/ice/v4"
	"github.com/pion/rtcp"
	"github.com/pion/webrtc/v4"
)

type mediaNetwork struct {
	settings webrtc.SettingEngine
	config   webrtc.Configuration
	mux      ice.UDPMux
}

func (n *mediaNetwork) Close() error {
	if n == nil || n.mux == nil {
		return nil
	}
	return n.mux.Close()
}

var defaultICEURLs = []string{
	"stun:stun.miwifi.com:3478",
	"stun:stun.qq.com:3478",
	"stun:turn.teamspeak.com:3478",
	"stun:stun.l.google.com:19302",
}

// parseICEServers parses STUN URLs and optional credentialed TURN URLs such as
// "turn:user:pass@host:3478" or "turns:user:pass@host:5349?transport=tcp".
func parseICEServers(urls []string) []webrtc.ICEServer {
	var servers []webrtc.ICEServer
	var plain []string
	for _, raw := range urls {
		raw = strings.TrimSpace(raw)
		if raw == "" {
			continue
		}
		scheme, rest, ok := strings.Cut(raw, ":")
		if ok && (strings.EqualFold(scheme, "turn") || strings.EqualFold(scheme, "turns")) {
			if at := strings.IndexByte(rest, '@'); at > 0 {
				creds := rest[:at]
				hostPart := rest[at+1:]
				user, pass, _ := strings.Cut(creds, ":")
				servers = append(servers, webrtc.ICEServer{
					URLs:           []string{strings.ToLower(scheme) + ":" + hostPart},
					Username:       user,
					Credential:     pass,
					CredentialType: webrtc.ICECredentialTypePassword,
				})
				continue
			}
		}
		plain = append(plain, raw)
	}
	if len(plain) > 0 {
		servers = append([]webrtc.ICEServer{{URLs: plain}}, servers...)
	}
	return servers
}

func openMediaNetwork(udpPort int, advertiseIP string, iceURLs []string) (*mediaNetwork, error) {
	n := &mediaNetwork{}
	n.settings.SetICEMulticastDNSMode(ice.MulticastDNSModeQueryOnly)
	if udpPort > 0 || advertiseIP != "" {
		// Fixed-port / static-IP server mode: single IPv4 UDP mux.
		socket, err := net.ListenUDP("udp4", &net.UDPAddr{IP: net.IPv4zero, Port: udpPort})
		if err != nil {
			return nil, err
		}
		n.mux = webrtc.NewICEUDPMux(nil, socket)
		n.settings.SetNetworkTypes([]webrtc.NetworkType{webrtc.NetworkTypeUDP4})
		n.settings.SetICEUDPMux(n.mux)
		if advertiseIP != "" {
			n.settings.SetNAT1To1IPs([]string{advertiseIP}, webrtc.ICECandidateTypeHost)
		}
	} else {
		// Mobile / NAT client mode: avoid ICEUDPMux (which splits STUN reflexive
		// ports from the mux port in Pion) and enable IPv4 + IPv6 dual-stack so
		// external viewers can connect directly over public IPv6 or STUN/TURN.
		n.settings.SetNetworkTypes([]webrtc.NetworkType{
			webrtc.NetworkTypeUDP4,
			webrtc.NetworkTypeUDP6,
		})
	}
	if len(iceURLs) == 0 {
		iceURLs = defaultICEURLs
	}
	n.config.ICEServers = parseICEServers(iceURLs)
	return n, nil
}

func opus() webrtc.RTPCodecCapability {
	return webrtc.RTPCodecCapability{MimeType: webrtc.MimeTypeOpus, ClockRate: 48000, Channels: 2,
		SDPFmtpLine: "minptime=10;stereo=1;useinbandfec=1"}
}

func h264() webrtc.RTPCodecCapability {
	// Native TS6 desktop clients reject 42e01f ("Trying to create decoder for unsupported format")
	// and expect High profile-level-id=640c1f (which decodes Baseline/Main/High H.264 bitstreams).
	return webrtc.RTPCodecCapability{MimeType: webrtc.MimeTypeH264, ClockRate: 90000,
		SDPFmtpLine: "level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=640c1f",
		RTCPFeedback: []webrtc.RTCPFeedback{
			{Type: "nack"}, {Type: "nack", Parameter: "pli"}, {Type: "ccm", Parameter: "fir"},
			{Type: "goog-remb"}, {Type: "transport-cc"},
		}}
}

func newMediaAPI(settings webrtc.SettingEngine) (*webrtc.API, error) {
	m := &webrtc.MediaEngine{}
	if err := m.RegisterCodec(webrtc.RTPCodecParameters{RTPCodecCapability: opus(), PayloadType: 111}, webrtc.RTPCodecTypeAudio); err != nil {
		return nil, err
	}
	if err := m.RegisterCodec(webrtc.RTPCodecParameters{RTPCodecCapability: h264(), PayloadType: 96}, webrtc.RTPCodecTypeVideo); err != nil {
		return nil, err
	}
	return webrtc.NewAPI(webrtc.WithSettingEngine(settings), webrtc.WithMediaEngine(m)), nil
}

func newTracks() (video, audio *webrtc.TrackLocalStaticSample, err error) {
	video, err = webrtc.NewTrackLocalStaticSample(h264(), "video", "screen")
	if err == nil {
		audio, err = webrtc.NewTrackLocalStaticSample(opus(), "audio", "screen")
	}
	return
}

func viewerOffer(pc *webrtc.PeerConnection, video, audio *webrtc.TrackLocalStaticSample, keyframe func()) (string, error) {
	sendOnly := webrtc.RTPTransceiverInit{Direction: webrtc.RTPTransceiverDirectionSendonly}
	// Native TS6 viewers require the first m-line to be audio even for silent capture.
	var sound *webrtc.RTPTransceiver
	var err error
	if audio == nil {
		sound, err = pc.AddTransceiverFromKind(webrtc.RTPCodecTypeAudio, sendOnly)
	} else {
		sound, err = pc.AddTransceiverFromTrack(audio, sendOnly)
	}
	if err != nil {
		return "", err
	}
	tx, err := pc.AddTransceiverFromTrack(video, sendOnly)
	if err != nil {
		return "", err
	}
	offer, err := pc.CreateOffer(nil)
	if err != nil {
		return "", err
	}
	if err = pc.SetLocalDescription(offer); err != nil {
		return "", err
	}
	go drainRTCP(sound.Sender(), nil)
	go drainRTCP(tx.Sender(), keyframe)
	return offer.SDP, nil
}

func drainRTCP(sender *webrtc.RTPSender, requestKeyframe func()) {
	for {
		packets, _, err := sender.ReadRTCP()
		if err != nil {
			return
		}
		for _, p := range packets {
			switch p.(type) {
			case *rtcp.PictureLossIndication, *rtcp.FullIntraRequest:
				if requestKeyframe != nil {
					requestKeyframe()
				}
			}
		}
	}
}

type mediaLink struct {
	pc     *webrtc.PeerConnection
	local  chan stream.IceCandidate
	fault  chan error
	mu     sync.Mutex
	remote []webrtc.ICECandidateInit
	ufrags map[string]bool
}

func newMediaLink(pc *webrtc.PeerConnection) *mediaLink {
	l := &mediaLink{pc: pc, local: make(chan stream.IceCandidate, 64), fault: make(chan error, 1)}
	pc.OnICECandidate(func(c *webrtc.ICECandidate) {
		if c == nil {
			return
		}
		v := c.ToJSON()
		if v.SDPMid != nil && *v.SDPMid == "" {
			v.SDPMid = nil
		}
		select {
		case l.local <- stream.IceCandidate{Candidate: v.Candidate, SDPMid: v.SDPMid, SDPMLineIndex: v.SDPMLineIndex}:
		default:
			l.fail(errors.New("local ICE candidate queue full"))
		}
	})
	pc.OnConnectionStateChange(func(state webrtc.PeerConnectionState) {
		if state == webrtc.PeerConnectionStateClosed || state == webrtc.PeerConnectionStateFailed {
			l.fail(fmt.Errorf("WebRTC connection %s", state))
		}
	})
	return l
}

func (l *mediaLink) fail(err error) {
	select {
	case l.fault <- err:
	default:
	}
}

func (l *mediaLink) setRemote(kind webrtc.SDPType, sdp string) error {
	l.mu.Lock()
	defer l.mu.Unlock()
	if err := l.pc.SetRemoteDescription(webrtc.SessionDescription{Type: kind, SDP: sdp}); err != nil {
		return err
	}
	l.ufrags = make(map[string]bool)
	for line := range strings.Lines(sdp) {
		if u, ok := strings.CutPrefix(strings.TrimSpace(line), "a=ice-ufrag:"); ok {
			l.ufrags[u] = true
		}
	}
	for _, c := range l.remote {
		// One unusable native/mDNS candidate must not abort the remaining pairs.
		_ = l.addRemote(c)
	}
	l.remote = nil
	return nil
}

func (l *mediaLink) onCandidate(c stream.IceCandidate) {
	l.mu.Lock()
	defer l.mu.Unlock()
	v := webrtc.ICECandidateInit{Candidate: c.Candidate, SDPMid: c.SDPMid, SDPMLineIndex: c.SDPMLineIndex}
	if l.ufrags != nil && l.addRemote(v) == nil {
		return
	}
	if len(l.remote) == 128 {
		l.remote = l.remote[1:]
	}
	l.remote = append(l.remote, v)
}

func (l *mediaLink) addRemote(c webrtc.ICECandidateInit) error {
	// Pion can silently drop candidates belonging to a different ICE generation.
	if v, err := ice.UnmarshalCandidate(strings.TrimPrefix(c.Candidate, "candidate:")); err == nil {
		if u, ok := v.GetExtension("ufrag"); ok && !l.ufrags[u.Value] {
			return errors.New("ICE ufrag absent from remote SDP")
		}
	}
	return l.pc.AddICECandidate(c)
}

func (l *mediaLink) signal(ctx context.Context, peer *stream.Peer) {
	for {
		select {
		case <-ctx.Done():
			return
		case c := <-l.local:
			call, cancel := context.WithTimeout(ctx, 5*time.Second)
			err := peer.SendCandidate(call, c)
			cancel()
			if err != nil {
				l.fail(err)
				return
			}
		}
	}
}
