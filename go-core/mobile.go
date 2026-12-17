// Package ts6usbcore bridges TSUSB screen capture to a native TS6 publication.
package ts6usbcore

import (
	"errors"
	"strings"
	"sync"

	"github.com/pion/webrtc/v4"
)

// Config is copied by NewEngine. Empty ServerAddress enables ingest only.
// An empty IdentityPath uses an ephemeral identity. DefaultChannel accepts
// a channel name or decimal ID. StunURLs accepts commas and line breaks.
type Config struct {
	ServerAddress  string
	Nickname       string
	ServerPassword string
	IdentityPath   string
	DefaultChannel string
	StreamName     string
	ListenAddr     string
	IceUDPPort     int
	StunURLs       string
	MaxViewers     int
	EnablePreview  bool
}

// Delegate receives callbacks on Go worker threads. Copy annexB before
// returning if retaining it in Swift. Dispatch UI work to the main queue.
type Delegate interface {
	OnStatusJSON(statusJSON string)
	OnVideoFrame(annexB []byte, keyframe bool, timestampUs int64)
	OnLog(level string, message string)
}

// Engine serializes lifecycle calls separately from ingest and status reads.
type Engine struct {
	cfg          Config
	delegate     Delegate
	video, audio *webrtc.TrackLocalStaticSample

	life sync.Mutex
	run  *session
	pub  *publication

	mu     sync.Mutex
	sender *sender
	status snapshot
}

func NewEngine(cfg *Config, delegate Delegate) (*Engine, error) {
	if cfg == nil {
		return nil, errors.New("missing config")
	}
	c := *cfg
	c.ServerAddress = strings.TrimSpace(c.ServerAddress)
	if c.ListenAddr == "" {
		c.ListenAddr = "127.0.0.1:12345"
	}
	if c.Nickname == "" {
		c.Nickname = "TS6USBStream"
	}
	if c.StreamName == "" {
		c.StreamName = "Screen share"
	}
	if c.MaxViewers == 0 {
		c.MaxViewers = 8
	}
	if c.MaxViewers < 1 || c.MaxViewers > 65535 {
		return nil, errors.New("MaxViewers must be 1..65535")
	}
	if c.IceUDPPort < 0 || c.IceUDPPort > 65535 {
		return nil, errors.New("IceUDPPort must be 0..65535")
	}
	video, audio, err := newTracks()
	if err != nil {
		return nil, err
	}
	return &Engine{cfg: c, delegate: delegate, video: video, audio: audio, status: snapshot{StreamName: c.StreamName}}, nil
}

func (e *Engine) Start() error { return e.control(e.start) }
func (e *Engine) Stop()        { _ = e.control(e.stop) }

// StartPublish uses the audio flag from the current sender's STREAM_CONFIG.
func (e *Engine) StartPublish() error { return e.control(e.startPublish) }
func (e *Engine) StopPublish() error  { return e.control(e.stopPublish) }

// MoveToChannel stops any publication before changing channels.
func (e *Engine) MoveToChannel(channelID string) error {
	return e.control(func() error { return e.move(channelID) })
}

// ListChannelsJSON returns an array of objects with string id and name fields.
func (e *Engine) ListChannelsJSON() string {
	e.life.Lock()
	defer e.life.Unlock()
	return e.channels()
}

func (e *Engine) StatusJSON() string {
	e.mu.Lock()
	status := e.status
	e.mu.Unlock()
	return status.json()
}

func (e *Engine) RequestKeyframe() {
	e.mu.Lock()
	s := e.sender
	e.mu.Unlock()
	if s != nil {
		s.requestKeyframe()
	}
}
