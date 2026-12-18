package ts6usbcore

import (
	"bytes"
	"context"
	"errors"
	"fmt"
	"strings"
	"time"

	teamspeak "github.com/honeybbq/teamspeak-go"
	"github.com/honeybbq/teamspeak-go/stream"
	"github.com/pion/rtcp"
	"github.com/pion/webrtc/v4"
)

type watchSession struct {
	id        string
	ctx       context.Context
	cancel    context.CancelFunc
	ready     chan error
	done      chan struct{}
	leaveErr  error // read after done
	pc        *webrtc.PeerConnection
	videoSSRC uint32 // guarded by Engine.mu
}

// StartWatch waits for approval and the initial answer. StopWatch and Stop
// can cancel a pending request. OnWatchState reports actual media arrival.
func (e *Engine) StartWatch(streamID string) error {
	id := strings.TrimSpace(streamID)
	if id == "" {
		return errors.New("empty stream ID")
	}
	e.life.Lock()
	if !e.connected() {
		e.life.Unlock()
		return teamspeak.ErrNotConnected
	}
	r := e.run
	e.mu.Lock()
	if e.watch != nil {
		e.mu.Unlock()
		e.life.Unlock()
		return errors.New("already watching or joining a stream")
	}
	ctx, cancel := context.WithCancel(r.ctx)
	w := &watchSession{id: id, ctx: ctx, cancel: cancel, ready: make(chan error, 1), done: make(chan struct{})}
	e.watch = w
	e.mu.Unlock()
	e.life.Unlock()
	go e.runWatch(r, w)
	return <-w.ready
}

func (e *Engine) StopWatch() error { return e.control(e.stopWatch) }

func (e *Engine) stopWatch() error {
	e.mu.Lock()
	w := e.watch
	e.mu.Unlock()
	if w == nil {
		return nil
	}
	w.cancel()
	<-w.done
	return w.leaveErr
}

func (e *Engine) RequestWatchKeyframe() {
	e.mu.Lock()
	w := e.watch
	if w == nil || w.videoSSRC == 0 || w.ctx.Err() != nil {
		e.mu.Unlock()
		return
	}
	pc, ssrc := w.pc, w.videoSSRC
	e.mu.Unlock()
	_ = pc.WriteRTCP([]rtcp.Packet{&rtcp.PictureLossIndication{MediaSSRC: ssrc}})
}

// Order state callbacks across rapid stop/restart without waiting for Swift
// while holding a lock. A delegate may call StopWatch from a callback.
func (e *Engine) watchStateLocked(w *watchSession, active bool, msg string) {
	d := e.watchDelegate
	if d == nil {
		return
	}
	prev, done := e.watchStateDone, make(chan struct{})
	e.watchStateDone = done
	go func() {
		defer close(done)
		if prev != nil {
			<-prev
		}
		d.OnWatchState(w.id, active, msg)
	}()
}

func (e *Engine) runWatch(r *session, w *watchSession) {
	err := e.watchPeer(r, w)
	if w.ctx.Err() != nil {
		err = nil
	}
	w.cancel()
	if err == nil {
		err = w.leaveErr
	}
	e.mu.Lock()
	e.watch = nil
	e.status.WatchingStreamID = ""
	msg := ""
	if err != nil {
		msg = err.Error()
		e.status.LastError = msg
	}
	e.watchStateLocked(w, false, msg)
	close(w.done)
	e.mu.Unlock()
	if err == nil {
		err = context.Canceled
	}
	select {
	case w.ready <- err:
	default:
	}
}

func (e *Engine) watchPeer(r *session, w *watchSession) error {
	setup, cancel := context.WithTimeout(w.ctx, 25*time.Second)
	defer cancel()
	view, err := r.streams.Watch(setup, stream.ID(w.id), stream.WatchOptions{})
	if err != nil {
		return fmt.Errorf("watch stream: %w", err)
	}
	defer func() {
		ctx, cancel := context.WithTimeout(context.Background(), 3*time.Second)
		defer cancel()
		if err := view.Leave(ctx); err != nil && !errors.Is(err, teamspeak.ErrNotConnected) {
			w.leaveErr = err
		}
	}()
	api, err := newUpstreamMediaAPI(r.network.settings)
	if err != nil {
		return err
	}
	pc, err := api.NewPeerConnection(r.network.config)
	if err != nil {
		return err
	}
	defer pc.Close()
	w.pc = pc
	link := newMediaLink(pc)
	offers := make(chan string, 8)
	defer view.OnCandidate(link.onCandidate)()
	defer view.OnClosed(func(stream.PeerClosedEvent) { link.fail(errors.New("watched stream closed")) })()
	defer view.OnOffer(func(sdp string) {
		select {
		case offers <- sdp:
		default:
			link.fail(errors.New("watch offer queue full"))
		}
	})()
	videoReady := make(chan struct{}, 1)
	pc.OnTrack(func(track *webrtc.TrackRemote, _ *webrtc.RTPReceiver) {
		if err := e.readWatchTrack(w, track, videoReady); err != nil && w.ctx.Err() == nil {
			link.fail(fmt.Errorf("watch track: %w", err))
		}
	})
	// Serialize answers and trickle ICE, including ICE restarts. The native
	// peer installs its remote description asynchronously after Answer.
	answer := func(ctx context.Context, offer string) error {
		sdp, err := link.acceptOffer(offer)
		if err != nil {
			return err
		}
		if err = view.Answer(ctx, sdp); err != nil {
			return err
		}
		select {
		case <-ctx.Done():
			return ctx.Err()
		case <-time.After(50 * time.Millisecond):
			return nil
		}
	}
	if err = answer(setup, view.Offer()); err != nil {
		return fmt.Errorf("answer watch: %w", err)
	}
	cancel()
	e.mu.Lock()
	if w.ctx.Err() != nil {
		e.mu.Unlock()
		return w.ctx.Err()
	}
	e.status.WatchingStreamID = w.id
	e.mu.Unlock()
	w.ready <- nil
	timeout := time.NewTimer(15 * time.Second)
	defer timeout.Stop()
	active := false
	for {
		select {
		case <-w.ctx.Done():
			return nil
		case err := <-link.fault:
			return err
		case <-timeout.C:
			return errors.New("timed out waiting for watch video")
		case <-videoReady:
			if !active {
				timeout.Stop()
				active = true
				e.mu.Lock()
				if w.ctx.Err() == nil {
					e.watchStateLocked(w, true, "")
				}
				e.mu.Unlock()
			}
		case offer := <-offers:
			call, stop := context.WithTimeout(w.ctx, 5*time.Second)
			err = answer(call, offer)
			stop()
			if err != nil {
				return fmt.Errorf("renegotiate watch: %w", err)
			}
		case c := <-link.local:
			call, stop := context.WithTimeout(w.ctx, 5*time.Second)
			err = view.SendCandidate(call, c)
			stop()
			if err != nil {
				return fmt.Errorf("watch ICE: %w", err)
			}
		}
	}
}

func (e *Engine) readWatchTrack(w *watchSession, track *webrtc.TrackRemote, ready chan<- struct{}) error {
	mime := track.Codec().MimeType
	video := strings.EqualFold(mime, webrtc.MimeTypeH264)
	if video {
		e.mu.Lock()
		w.videoSSRC = uint32(track.SSRC())
		e.mu.Unlock()
		e.RequestWatchKeyframe()
	} else if !strings.EqualFold(mime, webrtc.MimeTypeOpus) {
		return fmt.Errorf("unsupported codec %s", mime)
	}
	var dep h264Depacketizer
	first := true
	for w.ctx.Err() == nil {
		pkt, _, err := track.ReadRTP()
		if err != nil {
			return err
		}
		var frame []byte
		var key bool
		var us int64
		if video {
			frame, key, us = dep.push(pkt)
			if frame == nil {
				continue
			}
			if first {
				first = false
				select {
				case ready <- struct{}{}:
				default:
				}
			}
		}
		e.mu.Lock()
		d, current := e.watchDelegate, e.watch == w && w.ctx.Err() == nil
		e.mu.Unlock()
		if !current {
			return nil
		}
		if d == nil {
			continue
		}
		if video {
			d.OnWatchVideoFrame(frame, key, us)
		} else if len(pkt.Payload) > 0 {
			d.OnWatchAudioOpus(bytes.Clone(pkt.Payload))
		}
	}
	return nil
}
