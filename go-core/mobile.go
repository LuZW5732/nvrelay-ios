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
	ServerAddress    string
	Nickname         string
	ServerPassword   string
	IdentityPath     string
	DefaultChannel   string
	StreamName       string
	ListenAddr       string
	IceUDPPort       int
	StunURLs         string
	MaxViewers       int
	EnablePreview    bool
	DeviceListenAddr string // ReplayKit TSUSB endpoint, defaults to 127.0.0.1:12346.
	ActiveSource     string // pc_usb (default) or device_screen.
}

// Delegate receives callbacks on Go worker threads. Copy annexB before
// returning if retaining it in Swift. Dispatch UI work to the main queue.
type Delegate interface {
	OnStatusJSON(statusJSON string)
	OnVideoFrame(annexB []byte, keyframe bool, timestampUs int64)
	OnLog(level string, message string)
}

// Optional delegates run on Go workers. Copy byte slices before retaining
// them in Swift and dispatch UI updates to the main queue.
type ClientDelegate interface {
	OnTreeJSON(treeJSON string)
	OnChatMessageJSON(messageJSON string)
}

type VoiceDelegate interface {
	OnVoicePacket(clientID int, opus []byte, codec int, seq int)
}

type WatchDelegate interface {
	OnWatchVideoFrame(annexB []byte, keyframe bool, timestampUs int64)
	OnWatchAudioOpus(opus []byte)
	OnWatchState(streamID string, active bool, errMsg string)
}

const (
	pcUSB        = "pc_usb"
	deviceScreen = "device_screen"
)

// Engine serializes lifecycle calls separately from ingest and status reads.
type Engine struct {
	cfg          Config
	delegate     Delegate
	video, audio *webrtc.TrackLocalStaticSample

	life sync.Mutex
	run  *session // writes require life and mu, reads require either
	pub  *publication

	mu             sync.Mutex
	sources        map[string]*sender
	generation     uint64
	clientDelegate ClientDelegate
	voiceDelegate  VoiceDelegate
	watchDelegate  WatchDelegate
	watch          *watchSession
	watchStateDone chan struct{}
	route          sync.RWMutex // serialize switches with media writes and IDR routing
	status         snapshot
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
	if c.DeviceListenAddr == "" {
		c.DeviceListenAddr = "127.0.0.1:12346"
	}
	if c.ActiveSource == "" {
		c.ActiveSource = pcUSB
	}
	if c.ActiveSource != pcUSB && c.ActiveSource != deviceScreen {
		return nil, errors.New("invalid active source")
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
	return &Engine{cfg: c, delegate: delegate, video: video, audio: audio, sources: make(map[string]*sender), status: snapshot{StreamName: c.StreamName, ActiveSource: c.ActiveSource}}, nil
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
	e.route.RLock()
	defer e.route.RUnlock()
	e.mu.Lock()
	s := e.sources[e.status.ActiveSource]
	e.mu.Unlock()
	if s != nil {
		s.requestKeyframe(false)
	}
}

func (e *Engine) SetActiveSource(mode string) error {
	if mode != pcUSB && mode != deviceScreen {
		return errors.New("invalid active source")
	}
	e.route.Lock()
	defer e.route.Unlock()
	e.mu.Lock()
	if e.status.ActiveSource == mode {
		e.mu.Unlock()
		return nil
	}
	e.status.ActiveSource = mode
	e.generation++
	// Discard queued old frames to leave room for the new source's IDR.
	// route excludes concurrent producers, but observe can still drain.
	if r := e.run; r != nil {
		for range len(r.preview) {
			select {
			case <-r.preview:
			default:
			}
		}
	}
	e.syncSourceLocked()
	s := e.sources[mode]
	e.mu.Unlock()
	if s != nil {
		s.requestKeyframe(true)
	}
	return nil
}

func (e *Engine) SetClientDelegate(d ClientDelegate) {
	e.mu.Lock()
	defer e.mu.Unlock()
	e.clientDelegate = d
	if e.run != nil {
		e.run.notifyTree()
	}
}

func (e *Engine) SetVoiceDelegate(d VoiceDelegate) {
	e.mu.Lock()
	defer e.mu.Unlock()
	e.voiceDelegate = d
}

func (e *Engine) SetWatchDelegate(d WatchDelegate) {
	e.mu.Lock()
	defer e.mu.Unlock()
	e.watchDelegate = d
}
