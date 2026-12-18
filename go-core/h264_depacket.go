package ts6usbcore

import (
	"bytes"
	"encoding/binary"

	"github.com/pion/rtp"
)

// One depacketizer per H.264 SSRC. The marker ends an access unit, whereas
// the FU end bit ends only a NAL. Never emit a partial unit after loss.
type h264Depacketizer struct {
	started          bool
	seq              uint16
	timestamp        uint32
	ticks            int64
	damaged          bool
	au, fragment     []byte
	sps, pps         []byte
	nextSPS, nextPPS []byte
	spsEnd           int
	key, vcl         bool
}

func (d *h264Depacketizer) resetUnit() {
	d.au, d.fragment = nil, nil
	d.nextSPS, d.nextPPS = nil, nil
	d.spsEnd = 0
	d.key, d.vcl, d.damaged = false, false, false
}

func (d *h264Depacketizer) push(pkt *rtp.Packet) (annexB []byte, key bool, us int64) {
	if d.started {
		delta := int16(pkt.SequenceNumber - d.seq)
		if delta <= 0 {
			return nil, false, 0
		}
		if pkt.Timestamp != d.timestamp {
			d.ticks += int64(int32(pkt.Timestamp - d.timestamp))
			d.resetUnit()
		}
		if delta != 1 {
			d.damaged = true
		}
	}
	d.started = true
	d.timestamp, d.seq = pkt.Timestamp, pkt.SequenceNumber
	if !d.damaged && !d.payload(pkt.Payload) {
		d.damaged = true
	}
	if !pkt.Marker {
		return nil, false, 0
	}
	defer d.resetUnit()
	if d.damaged || len(d.fragment) > 0 {
		return nil, false, 0
	}
	if d.nextSPS != nil {
		d.sps = bytes.Clone(d.nextSPS)
	}
	if d.nextPPS != nil {
		d.pps = bytes.Clone(d.nextPPS)
	}
	if !d.vcl {
		return nil, false, 0
	}

	// Repeat parameter sets on IDR for decoders that just attached or reset.
	if d.key && (d.nextSPS == nil || d.nextPPS == nil) {
		if d.nextSPS == nil && d.sps != nil {
			annexB = appendNAL(annexB, d.sps)
		}
		if d.nextPPS == nil && d.pps != nil {
			if d.nextSPS != nil {
				annexB = append(annexB, d.au[:d.spsEnd]...)
				d.au = d.au[d.spsEnd:]
			}
			annexB = appendNAL(annexB, d.pps)
		}
	}
	if len(annexB)+len(d.au) > maxPayload {
		return nil, false, 0
	}
	if len(annexB) == 0 {
		annexB = d.au
	} else {
		annexB = append(annexB, d.au...)
	}
	return annexB, d.key, d.ticks * 100 / 9
}

func appendNAL(dst, nal []byte) []byte {
	dst = append(dst, 0, 0, 0, 1)
	return append(dst, nal...)
}

func (d *h264Depacketizer) add(nal []byte) bool {
	if len(nal) == 0 || nal[0]&0x80 != 0 || len(d.au)+4+len(nal) > maxPayload {
		return false
	}
	kind := nal[0] & 31
	if kind == 0 || kind >= 24 {
		return false
	}
	d.au = appendNAL(d.au, nal)
	switch kind {
	case 1, 2, 3, 4, 5:
		d.vcl = true
		d.key = d.key || kind == 5
	case 7, 8:
		if len(nal) > 65535 {
			return false
		}
		data := d.au[len(d.au)-len(nal):]
		if kind == 7 {
			d.nextSPS = data
			d.spsEnd = len(d.au)
		} else {
			d.nextPPS = data
		}
	}
	return true
}

func (d *h264Depacketizer) payload(p []byte) bool {
	if len(p) == 0 || p[0]&0x80 != 0 {
		return false
	}
	kind := p[0] & 31
	if kind != 28 && len(d.fragment) != 0 {
		return false
	}
	switch kind {
	case 24: // STAP-A
		p = p[1:]
		if len(p) == 0 {
			return false
		}
		for len(p) > 0 {
			if len(p) < 2 {
				return false
			}
			n := int(binary.BigEndian.Uint16(p))
			p = p[2:]
			if n > len(p) || !d.add(p[:n]) {
				return false
			}
			p = p[n:]
		}
		return true
	case 28: // FU-A
		if len(p) < 3 || p[1]&0x20 != 0 {
			return false
		}
		start, end := p[1]&0x80 != 0, p[1]&0x40 != 0
		header := p[0]&0xe0 | p[1]&31
		if start {
			if end || len(d.fragment) != 0 || header&31 == 0 || header&31 >= 24 {
				return false
			}
			d.fragment = []byte{header}
		} else if len(d.fragment) == 0 || d.fragment[0] != header {
			return false
		}
		if len(d.au)+len(d.fragment)+len(p)-2+4 > maxPayload {
			return false
		}
		d.fragment = append(d.fragment, p[2:]...)
		if !end {
			return true
		}
		nal := d.fragment
		d.fragment = nil
		return d.add(nal)
	default:
		return d.add(p)
	}
}
