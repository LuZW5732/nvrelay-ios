package ts6usbcore

import (
	"bytes"
	"github.com/pion/rtp"
	"testing"
)

func hPacket(seq uint16, ts uint32, marker bool, data ...byte) *rtp.Packet {
	return &rtp.Packet{Header: rtp.Header{SequenceNumber: seq, Timestamp: ts, Marker: marker}, Payload: data}
}

func TestH264SingleAndSTAP(t *testing.T) {
	var d h264Depacketizer
	p := hPacket(65534, 0xfffffff0, true, 0x41, 1)
	b, key, us := d.push(p)
	p.Payload[1] = 2
	if !bytes.Equal(b, []byte{0, 0, 0, 1, 0x41, 1}) || key || us != 0 {
		t.Fatal(b, key, us)
	}
	// Separate parameter set access unit followed by an IDR, with both
	// the uint16 sequence number and the uint32 timestamp wrapping.
	b, _, _ = d.push(hPacket(65535, 884, true, 0x78, 0, 2, 0x67, 2, 0, 2, 0x68, 3))
	if b != nil {
		t.Fatal("parameter-only frame")
	}
	b, key, us = d.push(hPacket(0, 1784, true, 0x65, 4))
	want := []byte{0, 0, 0, 1, 0x67, 2, 0, 0, 0, 1, 0x68, 3, 0, 0, 0, 1, 0x65, 4}
	if !bytes.Equal(b, want) || !key || us != 20000 {
		t.Fatal(b, key, us)
	}
	b, key, _ = d.push(hPacket(1, 2684, true, 0x78, 0, 2, 0x67, 2, 0, 2, 0x68, 3, 0, 2, 0x65, 4))
	if !bytes.Equal(b, want) || !key {
		t.Fatal(b, key)
	}
	b, key, _ = d.push(hPacket(2, 3584, true, 0x78, 0, 2, 0x67, 2, 0, 2, 0x65, 4))
	if !bytes.Equal(b, want) || !key {
		t.Fatal("cached PPS", b, key)
	}
	b, key, _ = d.push(hPacket(3, 4484, true, 0x41, 9))
	if key || !bytes.Equal(b, []byte{0, 0, 0, 1, 0x41, 9}) {
		t.Fatal("stale keyframe", b, key)
	}
}

func TestH264FragmentedAccessUnit(t *testing.T) {
	var d h264Depacketizer
	for _, p := range []*rtp.Packet{
		hPacket(10, 90, false, 0x78, 0, 2, 0x67, 1, 0, 2, 0x68, 2),
		hPacket(11, 90, false, 0x7c, 0x85, 3, 4),
		hPacket(12, 90, false, 0x7c, 0x05, 5),
		hPacket(12, 90, false, 0x7c, 0x05, 5),
		hPacket(13, 90, false, 0x7c, 0x45, 6),
	} {
		if b, _, _ := d.push(p); b != nil {
			t.Fatal("premature access unit", b)
		}
	}
	b, key, _ := d.push(hPacket(14, 90, true, 0x65, 7))
	want := []byte{0, 0, 0, 1, 0x67, 1, 0, 0, 0, 1, 0x68, 2, 0, 0, 0, 1, 0x65, 3, 4, 5, 6, 0, 0, 0, 1, 0x65, 7}
	if !key || !bytes.Equal(b, want) {
		t.Fatal(b, key)
	}
	d.push(hPacket(15, 180, false, 0x5c, 0x81, 1))
	b, key, _ = d.push(hPacket(16, 180, true, 0x5c, 0x41, 2))
	if key || !bytes.Equal(b, []byte{0, 0, 0, 1, 0x41, 1, 2}) {
		t.Fatal(b, key)
	}
}

func TestH264RejectDamageAndRecover(t *testing.T) {
	for i, bad := range [][]byte{nil, {0x80}, {0x78}, {0x78, 0}, {0x78, 0, 0}, {0x78, 0, 4, 1}, {0x78, 0, 1, 0x78}, {0x7c}, {0x7c, 0x85}, {0x7c, 0xc5, 1}, {0x7c, 0x45, 1}, {0x7c, 0x85, 1}, {0x7c, 0x05, 1}, {0x7d, 1, 1}} {
		var d h264Depacketizer
		if b, _, _ := d.push(hPacket(1, 1, true, bad...)); b != nil {
			t.Fatalf("accepted %d", i)
		}
		if b, key, _ := d.push(hPacket(2, 2, true, 0x65, 1)); b == nil || !key {
			t.Fatalf("recovery %d", i)
		}
	}
	for _, last := range []*rtp.Packet{hPacket(4, 1, true, 0x7c, 0x45, 3), hPacket(3, 2, true, 0x7c, 0x45, 3), hPacket(3, 1, true, 0x7c, 0x41, 3), hPacket(3, 1, true, 0x65, 3)} {
		var d h264Depacketizer
		d.push(hPacket(1, 1, false, 0x41, 1))
		d.push(hPacket(2, 1, false, 0x7c, 0x85, 2))
		if b, _, _ := d.push(last); b != nil {
			t.Fatal("corrupt fragment delivered", b)
		}
	}
}
