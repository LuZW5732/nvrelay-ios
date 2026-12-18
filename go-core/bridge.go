package ts6usbcore

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"net"
	"sync"
	"time"

	"github.com/honeybbq/teamspeak-go/client"
	"github.com/honeybbq/teamspeak-go/stream"
	"github.com/pion/webrtc/v4"
	"github.com/pion/webrtc/v4/pkg/media"
)

type snapshot struct {
	ActiveSource          string `json:"active_source"`
	PCUSBConnected        bool   `json:"pc_usb_connected"`
	DeviceScreenConnected bool   `json:"device_screen_connected"`
	WatchingStreamID      string `json:"watching_stream_id"`
	ServerName            string `json:"server_name"`
	SelfClientID          int    `json:"self_client_id"`
	InputMuted            bool   `json:"input_muted"`
	OutputMuted           bool   `json:"output_muted"`
	Away                  bool   `json:"away"`
	TS6Connected          bool   `json:"ts6_connected"`
	USBConnected          bool   `json:"usb_connected"`
	Publishing            bool   `json:"publishing"`
	ChannelID             string `json:"channel_id"`
	StreamName            string `json:"stream_name"`
	Viewers               int    `json:"viewers"`
	VideoFrames           int64  `json:"video_frames"`
	AudioFrames           int64  `json:"audio_frames"`
	VideoBytes            int64  `json:"video_bytes"`
	Keyframes             int64  `json:"keyframes"`
	Width                 int    `json:"width"`
	Height                int    `json:"height"`
	FPS                   int    `json:"fps"`
	LastError             string `json:"last_error"`
}

func (s snapshot) json() string {
	b, _ := json.Marshal(s)
	return string(b)
}

type session struct {
	ctx            context.Context
	cancel         context.CancelFunc
	listener       net.Listener
	deviceListener net.Listener
	listeners      sync.WaitGroup
	preview        chan previewFrame
	treeChanged    chan struct{}
	messages       chan chatMessage
	talking        map[int]time.Time // guarded by Engine.mu
	selfPending    bool              // local mute settings awaiting the matching view notification
	warning        string
	voice          *client.VoiceReceiver
	client         *client.Client
	streams        *stream.Streams
	network        *mediaNetwork
	api            *webrtc.API
}

type previewFrame struct {
	*Frame
	source     *sender
	generation uint64
}

func (e *Engine) syncSourceLocked() {
	e.status.PCUSBConnected = e.sources[pcUSB] != nil
	e.status.DeviceScreenConnected = e.sources[deviceScreen] != nil
	s := e.sources[e.status.ActiveSource]
	e.status.USBConnected = s != nil
	var cfg StreamConfig
	if s != nil {
		cfg = s.config
	}
	e.status.Width, e.status.Height, e.status.FPS = cfg.Width, cfg.Height, cfg.FPS
}

type sender struct {
	conn    net.Conn
	config  StreamConfig // guarded by Engine.mu
	writeMu sync.Mutex
	lastIDR time.Time
}

func (e *Engine) control(fn func() error) error {
	e.life.Lock()
	err := fn()
	if err != nil {
		e.record(err)
	}
	e.life.Unlock()
	if e.delegate != nil {
		if err != nil {
			e.delegate.OnLog("error", err.Error())
		}
		e.delegate.OnStatusJSON(e.StatusJSON())
	}
	return err
}

func (e *Engine) record(err error) {
	e.mu.Lock()
	e.status.LastError = err.Error()
	e.mu.Unlock()
}

func (e *Engine) start() error {
	if e.run != nil {
		return errors.New("engine already started")
	}
	ln, err := net.Listen("tcp", e.cfg.ListenAddr)
	if err != nil {
		return err
	}
	device, err := net.Listen("tcp", e.cfg.DeviceListenAddr)
	if err != nil {
		_ = ln.Close()
		return fmt.Errorf("device listener: %w", err)
	}
	r := &session{listener: ln, deviceListener: device, treeChanged: make(chan struct{}, 1), messages: make(chan chatMessage, 128), talking: make(map[int]time.Time)}
	r.ctx, r.cancel = context.WithCancel(context.Background())
	if e.cfg.ServerAddress != "" {
		if err := e.connect(r); err != nil {
			r.cancel()
			_ = device.Close()
			_ = ln.Close()
			r.disconnect()
			return err
		}
	}
	e.mu.Lock()
	e.status = snapshot{StreamName: e.cfg.StreamName, ActiveSource: e.status.ActiveSource}
	if e.delegate != nil && e.cfg.EnablePreview {
		r.preview = make(chan previewFrame, 2)
	}
	e.run = r
	e.mu.Unlock()
	e.refreshTS(r)
	r.listeners.Add(2)
	go e.accept(r, pcUSB, ln)
	go e.accept(r, deviceScreen, device)
	go e.observe(r)
	go e.clientEvents(r)
	if r.voice != nil {
		go e.receiveVoice(r)
	}
	r.notifyTree()
	return nil
}

func (e *Engine) stop() error {
	r := e.run
	if r == nil {
		return nil
	}
	r.cancel()
	_ = r.listener.Close()
	_ = r.deviceListener.Close()
	watchErr := e.stopWatch()
	err := e.stopPublish()
	r.listeners.Wait()
	r.disconnect()
	e.mu.Lock()
	e.run = nil
	e.clearTSLocked()
	e.mu.Unlock()
	return errors.Join(err, watchErr)
}

// Keep slow UI work off the media path. A delegate may call back into Stop,
// so shutdown joins the network workers without waiting for the delegate.
func (e *Engine) observe(r *session) {
	tick := time.NewTicker(500 * time.Millisecond)
	defer tick.Stop()
	var lastError string
	for r.ctx.Err() == nil {
		select {
		case <-r.ctx.Done():
			return
		case f := <-r.preview:
			e.mu.Lock()
			current := r.ctx.Err() == nil && f.generation == e.generation && f.source == e.sources[e.status.ActiveSource]
			e.mu.Unlock()
			if current {
				e.delegate.OnVideoFrame(f.Payload, f.Flags&flagKeyframe != 0, f.TimestampUs)
			}
		case <-tick.C:
			// View changes are event-driven. Avoid cloning a large roster
			// on every status tick while the server is idle.
			if r.client != nil && r.client.Status() != client.StatusConnected {
				e.refreshTS(r)
			}
			if e.delegate != nil {
				e.mu.Lock()
				status := e.status
				e.mu.Unlock()
				if status.LastError != "" && status.LastError != lastError {
					e.delegate.OnLog("error", status.LastError)
				}
				lastError = status.LastError
				e.delegate.OnStatusJSON(status.json())
			}
		}
	}
}

func (e *Engine) accept(r *session, mode string, listener net.Listener) {
	defer r.listeners.Done()
	var previous *sender
	var finished chan struct{}
	defer func() {
		if previous != nil {
			_ = previous.conn.Close()
			<-finished
		}
	}()
	for {
		conn, err := listener.Accept()
		if err != nil {
			if r.ctx.Err() == nil {
				e.record(err)
			}
			return
		}
		if err := conn.(*net.TCPConn).SetNoDelay(true); err != nil {
			_ = conn.Close()
			e.record(err)
			continue
		}
		// Join the old reader before changing senders. A delayed old frame
		// must never reach the new stream or overwrite its metadata.
		if previous != nil {
			_ = previous.conn.Close()
			<-finished
		}
		s := &sender{conn: conn}
		e.mu.Lock()
		if r.ctx.Err() != nil {
			e.mu.Unlock()
			_ = conn.Close()
			return
		}
		e.sources[mode] = s
		e.syncSourceLocked()
		e.mu.Unlock()
		previous = s
		finished = make(chan struct{})
		go func(done chan struct{}) {
			defer close(done)
			err := e.ingest(r, s)
			_ = conn.Close()
			e.mu.Lock()
			delete(e.sources, mode)
			e.syncSourceLocked()
			if err != nil && !errors.Is(err, io.EOF) && !errors.Is(err, net.ErrClosed) && r.ctx.Err() == nil {
				e.status.LastError = err.Error()
			}
			e.mu.Unlock()
		}(finished)
	}
}

type sampleClock struct {
	last    uint32
	started bool
}

func (c *sampleClock) next(us uint32, initial time.Duration) time.Duration {
	d := initial
	if c.started {
		// Subtract before widening: the capture counter wraps every 2^32 us.
		d = time.Duration(us-c.last) * time.Microsecond
	}
	c.started, c.last = true, us
	return min(200*time.Millisecond, max(time.Millisecond, d))
}

func (e *Engine) ingest(r *session, s *sender) error {
	var videoClock, audioClock sampleClock
	var cfg StreamConfig
	for {
		f, err := readFrame(s.conn)
		if err != nil {
			return err
		}
		switch f.Type {
		case ping:
			reply := Pong()
			reply.TimestampUs = f.TimestampUs
			s.writeMu.Lock()
			err = s.send(reply)
			s.writeMu.Unlock()
			if err != nil {
				return err
			}
		case streamConfig:
			if err := cfg.UnmarshalBinary(f.Payload); err != nil {
				return err
			}
			if cfg.Width == 0 || cfg.Height == 0 || cfg.FPS == 0 || (cfg.AudioSampleRate != 0 && cfg.AudioSampleRate != 48000) {
				return errors.New("invalid dimensions, FPS or Opus rate in STREAM_CONFIG")
			}
			e.mu.Lock()
			s.config = cfg
			e.syncSourceLocked()
			e.mu.Unlock()
		case videoH264, audioOpus:
			if cfg.FPS == 0 {
				return errors.New("media before STREAM_CONFIG")
			}
			video := f.Type == videoH264
			var duration time.Duration
			track := e.audio
			if video {
				track = e.video
				duration = videoClock.next(uint32(f.TimestampUs), time.Second/time.Duration(cfg.FPS))
			} else {
				if cfg.AudioSampleRate == 0 {
					return errors.New("Opus received while audio disabled")
				}
				duration = audioClock.next(uint32(f.TimestampUs), 20*time.Millisecond)
			}
			e.route.RLock()
			e.mu.Lock()
			active := e.sources[e.status.ActiveSource] == s
			generation := e.generation
			e.mu.Unlock()
			if !active {
				e.route.RUnlock()
				continue
			}
			// A failed viewer write does not interrupt the remaining bindings.
			if err := track.WriteSample(media.Sample{Data: f.Payload, Duration: duration}); err != nil {
				e.record(err)
			}
			e.mu.Lock()
			if video {
				e.status.VideoFrames++
				e.status.VideoBytes += int64(len(f.Payload))
				if f.Flags&flagKeyframe != 0 {
					e.status.Keyframes++
				}
			} else {
				e.status.AudioFrames++
			}
			e.mu.Unlock()
			if video && r.preview != nil {
				select {
				case r.preview <- previewFrame{f, s, generation}:
				default:
				}
			}
			e.route.RUnlock()
		default:
			return fmt.Errorf("unexpected TSUSB frame %#x", f.Type)
		}
	}
}

// Caller holds writeMu for the entire control frame.
func (s *sender) send(f *Frame) error {
	if err := s.conn.SetWriteDeadline(time.Now().Add(time.Second)); err != nil {
		return err
	}
	return writeFrame(s.conn, f)
}

func (s *sender) requestKeyframe(force bool) {
	s.writeMu.Lock()
	defer s.writeMu.Unlock()
	if !force && time.Since(s.lastIDR) < 500*time.Millisecond {
		return
	}
	if err := s.send(ForceIDR()); err != nil {
		_ = s.conn.Close()
		return
	}
	s.lastIDR = time.Now()
}
