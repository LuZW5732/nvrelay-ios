package ts6usbcore

import (
	"cmp"
	"fmt"
	"slices"
	"strings"

	"github.com/pion/webrtc/v4"
)

// Match the relay's High profile and audio MID support. Only negotiate
// codecs that the mobile delegates can consume, even on multi-codec offers.
func newUpstreamMediaAPI(settings webrtc.SettingEngine) (*webrtc.API, error) {
	m := &webrtc.MediaEngine{}
	if err := m.RegisterCodec(webrtc.RTPCodecParameters{RTPCodecCapability: opus(), PayloadType: 111}, webrtc.RTPCodecTypeAudio); err != nil {
		return nil, err
	}
	for i, profile := range []string{"640c1f", "42e01f", "42001f", "4d001f", "64001f"} {
		for mode := range 2 {
			codec := h264()
			codec.SDPFmtpLine = fmt.Sprintf("level-asymmetry-allowed=1;packetization-mode=%d;profile-level-id=%s", mode, profile)
			if err := m.RegisterCodec(webrtc.RTPCodecParameters{RTPCodecCapability: codec, PayloadType: webrtc.PayloadType(114 + 2*i + mode)}, webrtc.RTPCodecTypeVideo); err != nil {
				return nil, err
			}
		}
	}
	mid := webrtc.RTPHeaderExtensionCapability{URI: "urn:ietf:params:rtp-hdrext:sdes:mid"}
	if err := m.RegisterHeaderExtension(mid, webrtc.RTPCodecTypeAudio); err != nil {
		return nil, err
	}
	return webrtc.NewAPI(webrtc.WithSettingEngine(settings), webrtc.WithMediaEngine(m)), nil
}

func (l *mediaLink) acceptOffer(sdp string) (string, error) {
	if err := l.setRemote(webrtc.SDPTypeOffer, sdp); err != nil {
		return "", err
	}
	answer, err := l.pc.CreateAnswer(nil)
	if err != nil {
		return "", err
	}
	if !strings.Contains(strings.ToLower(answer.SDP), " h264/90000") {
		return "", fmt.Errorf("watch requires H.264 video")
	}
	if err = l.pc.SetLocalDescription(answer); err != nil {
		return "", err
	}
	return normalizeAnswerSDP(answer.SDP), nil
}

// TS6relaybot's native-client answer layout, without relay bitrate limits.
func normalizeAnswerSDP(sdp string) string {
	const (
		fingerprint = "a=fingerprint:"
		extmapMixed = "a=extmap-allow-mixed"
		msidWMS     = "a=msid-semantic: WMS"
	)
	newline := "\r\n"
	if !strings.Contains(sdp, newline) {
		newline = "\n"
	}
	body, trailingNewline := strings.CutSuffix(sdp, newline)
	lines := strings.Split(body, newline)
	firstMedia := slices.IndexFunc(lines, func(line string) bool { return strings.HasPrefix(line, "m=") })
	if firstMedia == -1 {
		firstMedia = len(lines)
	}
	session := make([]string, 0, firstMedia)
	var fingerprints []string
	for _, line := range lines[:firstMedia] {
		switch {
		case strings.HasPrefix(line, "o="):
			fields := strings.Fields(line)
			if len(fields) == 6 {
				line = strings.Join(fields[:2], " ") + " 2 IN IP4 127.0.0.1"
			}
		case strings.HasPrefix(line, "a=msid-semantic:"):
			value := strings.TrimSpace(strings.TrimPrefix(line, "a=msid-semantic:"))
			if value == "WMS" || value == "WMS *" {
				line = msidWMS
			}
		case firstMedia < len(lines) && strings.HasPrefix(line, fingerprint):
			fingerprints = append(fingerprints, line)
			continue
		}
		session = append(session, line)
	}
	if firstMedia < len(lines) {
		if !slices.Contains(session, extmapMixed) {
			session = append(session, extmapMixed)
		}
		if !slices.ContainsFunc(session, func(line string) bool { return strings.HasPrefix(line, "a=msid-semantic:") }) {
			session = append(session, msidWMS)
		}
	}
	orderAnswerLines(session, []string{
		"v=", "o=", "s=", "i=", "u=", "e=", "p=", "c=", "b=", "t=", "r=", "z=", "k=",
		"a=group:", extmapMixed, "a=msid-semantic:",
	})
	result := session
	for remaining := lines[firstMedia:]; len(remaining) > 0; {
		end := 1
		for end < len(remaining) && !strings.HasPrefix(remaining[end], "m=") {
			end++
		}
		media := normalizeAnswerMedia(slices.Clone(remaining[:end]), fingerprints)
		remaining = remaining[end:]
		result = append(result, media...)
	}
	if trailingNewline {
		result = append(result, "")
	}
	return strings.Join(result, newline)
}

func normalizeAnswerMedia(media, fingerprints []string) []string {
	m := strings.Fields(media[0])
	isRTP := len(m) >= 4 && (m[0] == "m=audio" || m[0] == "m=video")
	if isRTP && m[1] != "0" {
		if !slices.ContainsFunc(media, func(line string) bool { return strings.HasPrefix(line, "a=rtcp:") }) {
			media = append(media, "a=rtcp:9 IN IP4 0.0.0.0")
		}
		if !slices.Contains(media, "a=rtcp-rsize") {
			media = append(media, "a=rtcp-rsize")
		}
	}
	const iceOptions = "a=ice-options:"
	if i := slices.IndexFunc(media, func(line string) bool { return strings.HasPrefix(line, iceOptions) }); i == -1 {
		media = append(media, iceOptions+"trickle")
	} else if !slices.Contains(strings.Fields(strings.TrimPrefix(media[i], iceOptions)), "trickle") {
		media[i] += " trickle"
	}
	if !slices.ContainsFunc(media, func(line string) bool { return strings.HasPrefix(line, "a=fingerprint:") }) {
		media = append(media, fingerprints...)
	}
	if isRTP && m[0] == "m=audio" {
		const opusFmtp = "a=fmtp:111 "
		for i, line := range media {
			if value, ok := strings.CutPrefix(line, opusFmtp); ok {
				params := strings.Split(value, ";")
				for j, param := range params {
					params[j] = strings.TrimSpace(param)
				}
				if slices.Contains(params, "minptime=10") && slices.Contains(params, "stereo=1") {
					media[i] = opusFmtp + "minptime=10;stereo=1;useinbandfec=1"
				}
			}
		}
	}
	order := []string{
		"m=", "i=", "c=", "b=", "k=", "a=rtcp:", "a=ice-ufrag:", "a=ice-pwd:", iceOptions,
		"a=fingerprint:", "a=setup:", "a=mid:", "a=extmap:",
		"a=recvonly", "a=sendonly", "a=sendrecv", "a=inactive", "a=rtcp-mux", "a=rtcp-rsize",
	}
	if isRTP {
		for _, pt := range m[3:] {
			order = append(order, "a=rtpmap:"+pt, "a=rtcp-fb:"+pt, "a=fmtp:"+pt)
		}
		order = append(order, "a=rtcp-fb:*")
	}
	orderAnswerLines(media, order)
	return media
}

func orderAnswerLines(lines, order []string) {
	ranks := make(map[string]int, len(order))
	for i, key := range order {
		ranks[key] = i + 1
	}
	rank := func(line string) int {
		key := line
		if name, value, ok := strings.Cut(line, ":"); ok && strings.HasPrefix(line, "a=") {
			key = name + ":"
			switch name {
			case "a=rtpmap", "a=rtcp-fb", "a=fmtp":
				pt, _, _ := strings.Cut(value, " ")
				key += pt
			}
		} else if len(line) >= 2 && !strings.HasPrefix(line, "a=") {
			key = line[:2]
		}
		if index := ranks[key]; index > 0 {
			return index
		}
		return len(order) + 1
	}
	slices.SortStableFunc(lines, func(a, b string) int { return cmp.Compare(rank(a), rank(b)) })
}
