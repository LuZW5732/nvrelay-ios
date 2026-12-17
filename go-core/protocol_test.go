package ts6usbcore

import (
	"bytes"
	"encoding/binary"
	"io"
	"reflect"
	"testing"
	"testing/iotest"
)

func configBytes(t *testing.T, c StreamConfig) []byte {
	t.Helper()
	b, err := c.MarshalBinary()
	if err != nil {
		t.Fatal(err)
	}
	return b
}

func TestWireRoundTrip(t *testing.T) {
	c := StreamConfig{1920, 1080, 60, 8000, 48000}
	b := configBytes(t, c)
	if !bytes.Equal(b, []byte{7, 128, 4, 56, 0, 60, 31, 64, 0, 0, 187, 128}) {
		t.Fatalf("config: %x", b)
	}
	var got StreamConfig
	if err := got.UnmarshalBinary(b); err != nil || got != c {
		t.Fatal(got, err)
	}
	hint, err := SetBitrate(0xfedcba98)
	if err != nil || !bytes.Equal(hint.Payload, []byte{0xfe, 0xdc, 0xba, 0x98}) {
		t.Fatal(hint, err)
	}
	frames := []*Frame{
		{Type: videoH264, Flags: flagKeyframe, TimestampUs: 0xfedcba98, Payload: []byte{0, 0, 0, 1, 0x65}},
		{Type: audioOpus, TimestampUs: 0xffffffff, Payload: []byte{0xf8, 0xff, 0xfe}},
		{Type: streamConfig, Payload: b}, {Type: ping}, ForceIDR(), Pong(), hint,
	}
	var combined bytes.Buffer
	for i, f := range frames {
		data, err := WriteFrame(f)
		if err != nil {
			t.Fatal(err)
		}
		if data[3] != []byte{1, 2, 3, 4, 16, 17, 18}[i] {
			t.Fatalf("frame %d type %x", i, data[3])
		}
		if i == 0 && !bytes.Equal(data, []byte{0x54, 0x53, 1, 1, 1, 0, 0, 0, 0xfe, 0xdc, 0xba, 0x98, 0, 0, 0, 5, 0, 0, 0, 1, 0x65}) {
			t.Fatalf("wire: %x", data)
		}
		got, err := ReadFrame(data)
		if err != nil || !reflect.DeepEqual(f, got) {
			t.Fatalf("roundtrip %#v: %#v %v", f, got, err)
		}
		combined.Write(data)
	}
	r := iotest.OneByteReader(&combined)
	for _, f := range frames {
		got, err := readFrame(r)
		if err != nil || !reflect.DeepEqual(got, f) {
			t.Fatalf("fragmented read: %#v %v", got, err)
		}
	}
	if _, err := readFrame(r); err != io.EOF {
		t.Fatal(err)
	}
}

func TestRejectMalformed(t *testing.T) {
	data, err := WriteFrame(&Frame{Type: videoH264, Payload: []byte{1, 2, 3}})
	if err != nil {
		t.Fatal(err)
	}
	for _, i := range []int{0, 1, 2, 3, 5, 6, 7} {
		b := bytes.Clone(data)
		b[i] ^= 0xff
		if _, err := ReadFrame(b); err == nil {
			t.Fatalf("accepted corruption at %d", i)
		}
	}
	for n := 0; n < len(data); n++ {
		if _, err := ReadFrame(data[:n]); err == nil {
			t.Fatalf("accepted %d bytes", n)
		}
	}
	if _, err := ReadFrame(append(data, 1)); err == nil {
		t.Fatal("accepted trailing data")
	}
	for _, k := range []int{streamConfig, ping, pong, forceIDR, setBitrate} {
		if _, err := WriteFrame(&Frame{Type: k, Payload: []byte{0}}); err == nil {
			t.Fatalf("invalid size for %d", k)
		}
	}
	var c StreamConfig
	if c.UnmarshalBinary(make([]byte, 11)) == nil {
		t.Fatal("short stream config")
	}
	if _, err := SetBitrate(1 << 32); err == nil {
		t.Fatal("overflow")
	}
}

func TestPayloadLimit(t *testing.T) {
	f := &Frame{Type: videoH264, Payload: make([]byte, 8<<20)}
	wire, err := WriteFrame(f)
	if err != nil {
		t.Fatal(err)
	}
	if got, err := ReadFrame(wire); err != nil || len(got.Payload) != 8<<20 {
		t.Fatal("8 MiB rejected", err)
	}
	f.Payload = append(f.Payload, 0)
	if _, err := WriteFrame(f); err == nil {
		t.Fatal("wrote oversized frame")
	}
	for _, n := range []uint32{8<<20 + 1, 0xffffffff} {
		binary.BigEndian.PutUint32(wire[12:], n)
		if _, err := ReadFrame(wire[:16]); err == nil || err == io.EOF || err == io.ErrUnexpectedEOF {
			t.Fatalf("expected rejection before payload read: %v", err)
		}
	}
}
