package ts6usbcore

import (
	"context"
	"errors"
	"fmt"
	"time"

	teamspeak "github.com/honeybbq/teamspeak-go"
	"github.com/honeybbq/teamspeak-go/client"
	"github.com/honeybbq/teamspeak-go/stream"
	"github.com/pion/webrtc/v4"
)

type publication struct {
	handle   *stream.Published
	channel  teamspeak.ChannelID
	hasAudio bool
	cancel   context.CancelFunc
	done     chan struct{}
	stopErr  error // read only after done closes
}

func (e *Engine) startPublish() error {
	if !e.connected() {
		return errors.New("TS6 is not connected")
	}
	if !e.run.streams.Supported() {
		return errors.New("TS6 server does not advertise STREAM_P2P")
	}
	if e.pub != nil {
		select {
		case <-e.pub.done:
			if err := e.stopPublish(); err != nil {
				return err
			}
		default:
			return errors.New("already publishing")
		}
	}
	r := e.run
	e.mu.Lock()
	s := e.sources[e.status.ActiveSource]
	if s == nil || s.config.FPS == 0 {
		e.mu.Unlock()
		return errors.New("waiting for active source STREAM_CONFIG")
	}
	hasAudio := s.config.AudioSampleRate != 0
	e.mu.Unlock()
	channel := r.client.ChannelID()
	if channel == 0 {
		return errors.New("no active channel")
	}
	call, cancel := context.WithTimeout(r.ctx, 10*time.Second)
	defer cancel()
	handle, err := r.streams.Publish(call, stream.PublishOptions{
		Name: e.cfg.StreamName, ViewerLimit: e.cfg.MaxViewers, Audio: hasAudio,
	})
	if err != nil {
		return fmt.Errorf("TS6 publish: %w", err)
	}
	ctx, stop := context.WithCancel(r.ctx)
	p := &publication{handle: handle, channel: channel, hasAudio: hasAudio, cancel: stop, done: make(chan struct{})}
	e.pub = p
	e.mu.Lock()
	e.status.Publishing = true
	e.mu.Unlock()
	go func() {
		defer close(p.done)
		err := e.serveViewers(ctx, r, p)
		stop()
		p.stopErr = p.end()
		e.mu.Lock()
		e.status.Publishing = false
		e.status.Viewers = 0
		if err != nil {
			e.status.LastError = err.Error()
		}
		if p.stopErr != nil {
			e.status.LastError = p.stopErr.Error()
		}
		e.mu.Unlock()
	}()
	return nil
}

func (p *publication) end() error {
	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()
	return p.handle.Stop(ctx, 0)
}

func (e *Engine) stopPublish() error {
	p := e.pub
	if p == nil {
		return nil
	}
	p.cancel()
	<-p.done
	if p.stopErr != nil && !p.handle.Ended() && e.run.ctx.Err() == nil {
		// A failed Stop can leave the server publication active. Keep the
		// handle until a retry succeeds, before publishing or moving again.
		if err := p.end(); err != nil {
			return err
		}
		p.stopErr = nil
	}
	e.pub = nil
	return p.stopErr
}

func allowedViewer(c *client.Client, channel teamspeak.ChannelID, v stream.Viewer) bool {
	if c.Status() != client.StatusConnected || c.ChannelID() != channel || v.ClientID == c.ClientID() || v.UID == "" {
		return false
	}
	current, ok := c.View().Client(v.ClientID)
	return ok && current.ChannelID == channel && current.UID != nil && *current.UID == v.UID
}

type downstream struct {
	viewer   stream.Viewer
	peer     *stream.ViewerPeer
	link     *mediaLink
	cancel   context.CancelFunc
	deadline time.Time
}

func (d *downstream) close(ctx context.Context) {
	d.cancel()
	_ = d.link.pc.Close()
	if ctx.Err() == nil {
		call, cancel := context.WithTimeout(ctx, time.Second)
		defer cancel()
		_ = d.peer.Close(call)
	}
}

func deny(ctx context.Context, req *stream.JoinRequest) {
	call, cancel := context.WithTimeout(ctx, 2*time.Second)
	defer cancel()
	_ = req.Deny(call, "Screen share unavailable or not authorized")
}

func (e *Engine) serveViewers(ctx context.Context, r *session, p *publication) error {
	requests := make(chan *stream.JoinRequest, 32)
	ended := make(chan stream.EndedEvent, 1)
	removeRequest := p.handle.OnRequest(func(req *stream.JoinRequest) {
		select {
		case <-ctx.Done():
		case requests <- req:
		default:
			deny(ctx, req)
		}
	})
	defer removeRequest()
	removeEnded := p.handle.OnEnded(func(ev stream.EndedEvent) { ended <- ev })
	defer removeEnded()
	peers := make(map[teamspeak.ClientID]*downstream)
	defer func() {
		// Published.Stop tears down TS6 signaling for all remaining peers.
		for _, d := range peers {
			d.cancel()
			_ = d.link.pc.Close()
		}
	}()
	updateCount := func() {
		e.mu.Lock()
		e.status.Viewers = len(peers)
		e.mu.Unlock()
	}
	tick := time.NewTicker(250 * time.Millisecond)
	defer tick.Stop()
	for {
		select {
		case <-ctx.Done():
			return nil
		case ev := <-ended:
			return fmt.Errorf("TS6 publication ended: %v", ev.Cause)
		case req := <-requests:
			v := req.Viewer()
			if len(peers) >= e.cfg.MaxViewers || peers[v.ClientID] != nil || !allowedViewer(r.client, p.channel, v) {
				deny(ctx, req)
				continue
			}
			d, err := e.openViewer(ctx, r, req, p.hasAudio)
			if err != nil {
				if ctx.Err() == nil {
					e.record(fmt.Errorf("viewer setup: %w", err))
				}
				deny(ctx, req)
				continue
			}
			if !allowedViewer(r.client, p.channel, v) {
				d.close(ctx)
				continue
			}
			peers[v.ClientID] = d
			updateCount()
		case now := <-tick.C:
			if r.client.Status() != client.StatusConnected || r.client.ChannelID() != p.channel {
				return errors.New("TS6 publisher left its channel")
			}
			e.mu.Lock()
			s := e.sources[e.status.ActiveSource]
			changed := s != nil && s.config.FPS != 0 && (s.config.AudioSampleRate != 0) != p.hasAudio
			e.mu.Unlock()
			if changed {
				return errors.New("audio configuration changed, restart publication")
			}
			for id, d := range peers {
				var fault error
				select {
				case fault = <-d.link.fault:
				default:
				}
				if fault != nil || !allowedViewer(r.client, p.channel, d.viewer) || (!d.deadline.IsZero() && now.After(d.deadline)) {
					d.close(ctx)
					delete(peers, id)
					updateCount()
				} else if !d.deadline.IsZero() && d.link.pc.ConnectionState() == webrtc.PeerConnectionStateConnected {
					d.deadline = time.Time{}
					e.RequestKeyframe()
				}
			}
		}
	}
}

func (e *Engine) openViewer(ctx context.Context, r *session, req *stream.JoinRequest, hasAudio bool) (*downstream, error) {
	pc, err := r.api.NewPeerConnection(r.network.config)
	if err != nil {
		return nil, err
	}
	link := newMediaLink(pc)
	viewerID := req.Viewer().ClientID
	pc.OnICEConnectionStateChange(func(state webrtc.ICEConnectionState) {
		if e.delegate != nil {
			e.delegate.OnLog("info", fmt.Sprintf("viewer %d ICE %s", viewerID, state.String()))
		}
	})
	var audio *webrtc.TrackLocalStaticSample
	if hasAudio {
		audio = e.audio
	}
	offer, err := viewerOffer(pc, e.video, audio, e.RequestKeyframe)
	if err != nil {
		_ = pc.Close()
		return nil, err
	}
	call, cancel := context.WithTimeout(ctx, 5*time.Second)
	defer cancel()
	peer, err := req.Accept(call, offer, "TS6USBStream")
	if err != nil {
		_ = pc.Close()
		return nil, err
	}
	peer.OnAnswer(func(sdp string) {
		if err := link.setRemote(webrtc.SDPTypeAnswer, sdp); err != nil {
			link.fail(err)
		}
	})
	peer.OnCandidate(link.onCandidate)
	peer.OnClosed(func(stream.PeerClosedEvent) { link.fail(errors.New("viewer left")) })
	peer.OnOffer(func(string) { link.fail(errors.New("unexpected viewer renegotiation")) })
	peerCtx, stop := context.WithCancel(ctx)
	go link.signal(peerCtx, peer.Peer)
	return &downstream{viewer: req.Viewer(), peer: peer, link: link, cancel: stop, deadline: time.Now().Add(15 * time.Second)}, nil
}
