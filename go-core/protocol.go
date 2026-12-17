package ts6usbcore

import (
	"bytes"
	"encoding/binary"
	"errors"
	"fmt"
	"io"
)

const (
	headerSize   = 16
	maxPayload   = 8 << 20
	videoH264    = 0x01
	audioOpus    = 0x02
	streamConfig = 0x03
	ping         = 0x04
	forceIDR     = 0x10
	pong         = 0x11
	setBitrate   = 0x12
	flagKeyframe = 1
)

// Frame uses signed, bindable fields. TimestampUs is the uint32 wire clock.
type Frame struct {
	Type, Flags int
	TimestampUs int64
	Payload     []byte
}

type StreamConfig struct {
	Width, Height, FPS, VideoBitrateKbps int
	AudioSampleRate                      int64
}

// ReadFrame decodes exactly one frame. Streaming callers use readFrame
// internally so the gomobile API never references io.Reader or io.Writer.
func ReadFrame(data []byte) (*Frame, error) {
	r := bytes.NewReader(data)
	f, err := readFrame(r)
	if err == nil && r.Len() != 0 {
		return nil, errors.New("trailing TSUSB data")
	}
	return f, err
}

func WriteFrame(f *Frame) ([]byte, error) {
	var b bytes.Buffer
	if err := writeFrame(&b, f); err != nil {
		return nil, err
	}
	return b.Bytes(), nil
}

func ForceIDR() *Frame { return &Frame{Type: forceIDR} }
func Pong() *Frame     { return &Frame{Type: pong} }
func SetBitrate(kbps int64) (*Frame, error) {
	if kbps < 0 || kbps > 0xffffffff {
		return nil, errors.New("invalid bitrate")
	}
	return &Frame{Type: setBitrate, Payload: binary.BigEndian.AppendUint32(nil, uint32(kbps))}, nil
}

func validateSize(kind int, n uint32) error {
	if n > maxPayload {
		return fmt.Errorf("TSUSB payload too large: %d", n)
	}
	var want uint32
	switch kind {
	case videoH264, audioOpus:
		if n == 0 {
			return errors.New("empty media payload")
		}
		return nil
	case streamConfig:
		want = 12
	case ping, forceIDR, pong:
	case setBitrate:
		want = 4
	default:
		return fmt.Errorf("unknown TSUSB frame type %#x", kind)
	}
	if n != want {
		return fmt.Errorf("TSUSB type %#x: got %d bytes, want %d", kind, n, want)
	}
	return nil
}

func readFrame(r io.Reader) (*Frame, error) {
	var h [headerSize]byte
	if _, err := io.ReadFull(r, h[:]); err != nil {
		return nil, err
	}
	if binary.BigEndian.Uint16(h[:]) != 0x5453 || h[2] != 1 || h[5]|h[6]|h[7] != 0 {
		return nil, errors.New("invalid TSUSB magic, version or reserved bytes")
	}
	n := binary.BigEndian.Uint32(h[12:])
	if err := validateSize(int(h[3]), n); err != nil {
		return nil, err
	}
	f := &Frame{Type: int(h[3]), Flags: int(h[4]), TimestampUs: int64(binary.BigEndian.Uint32(h[8:]))}
	if n > 0 {
		f.Payload = make([]byte, n)
		if _, err := io.ReadFull(r, f.Payload); err != nil {
			return nil, err
		}
	}
	return f, nil
}

func writeFrame(w io.Writer, f *Frame) error {
	if f == nil || f.Flags < 0 || f.Flags > 255 || f.TimestampUs < 0 || f.TimestampUs > 0xffffffff || len(f.Payload) > maxPayload {
		return errors.New("invalid TSUSB frame")
	}
	if err := validateSize(f.Type, uint32(len(f.Payload))); err != nil {
		return err
	}
	h := [headerSize]byte{0x54, 0x53, 1, byte(f.Type), byte(f.Flags)}
	binary.BigEndian.PutUint32(h[8:], uint32(f.TimestampUs))
	binary.BigEndian.PutUint32(h[12:], uint32(len(f.Payload)))
	for _, part := range [][]byte{h[:], f.Payload} {
		if len(part) == 0 {
			continue
		}
		if n, err := w.Write(part); err != nil {
			return err
		} else if n != len(part) {
			return io.ErrShortWrite
		}
	}
	return nil
}

func (c *StreamConfig) MarshalBinary() ([]byte, error) {
	if c == nil || c.AudioSampleRate < 0 || c.AudioSampleRate > 0xffffffff {
		return nil, errors.New("invalid stream config")
	}
	b := make([]byte, 0, 12)
	for _, v := range []int{c.Width, c.Height, c.FPS, c.VideoBitrateKbps} {
		if v < 0 || v > 65535 {
			return nil, errors.New("stream config value out of range")
		}
		b = binary.BigEndian.AppendUint16(b, uint16(v))
	}
	return binary.BigEndian.AppendUint32(b, uint32(c.AudioSampleRate)), nil
}

func (c *StreamConfig) UnmarshalBinary(b []byte) error {
	if len(b) != 12 {
		return errors.New("expected 12-byte STREAM_CONFIG")
	}
	*c = StreamConfig{
		Width:            int(binary.BigEndian.Uint16(b)),
		Height:           int(binary.BigEndian.Uint16(b[2:])),
		FPS:              int(binary.BigEndian.Uint16(b[4:])),
		VideoBitrateKbps: int(binary.BigEndian.Uint16(b[6:])),
		AudioSampleRate:  int64(binary.BigEndian.Uint32(b[8:])),
	}
	return nil
}
