package ts6usbcore

import (
	"bytes"
	"context"
	"errors"
	"strconv"
	"strings"
	"sync/atomic"
	"time"

	teamspeak "github.com/honeybbq/teamspeak-go"
	"github.com/honeybbq/teamspeak-go/client"
)

type chatMessage struct {
	ID          string `json:"id"`
	Scope       string `json:"scope"`
	SenderID    int    `json:"sender_id"`
	SenderName  string `json:"sender_name"`
	SenderUID   string `json:"sender_uid"`
	TargetID    int    `json:"target_id"`
	Text        string `json:"text"`
	TimestampMS int64  `json:"timestamp_ms"`
	Outgoing    bool   `json:"outgoing"`
}

var messageSequence atomic.Uint64

func (r *session) enqueue(m chatMessage) {
	m.TimestampMS = time.Now().UnixMilli()
	m.ID = strconv.FormatInt(m.TimestampMS, 10) + "-" + strconv.FormatUint(messageSequence.Add(1), 10)
	select {
	case r.messages <- m:
	default:
	}
}

func (e *Engine) command(fn func(context.Context, *session) error) error {
	return e.control(func() error {
		if !e.connected() {
			return teamspeak.ErrNotConnected
		}
		ctx, cancel := context.WithTimeout(e.run.ctx, 8*time.Second)
		defer cancel()
		return fn(ctx, e.run)
	})
}

func (e *Engine) SendChannelMessage(text string) error { return e.sendMessage("channel", 0, text) }
func (e *Engine) SendServerMessage(text string) error  { return e.sendMessage("server", 0, text) }
func (e *Engine) SendPrivateMessage(targetClientID int, text string) error {
	return e.sendMessage("private", targetClientID, text)
}
func (e *Engine) PokeClient(targetClientID int, message string) error {
	return e.sendMessage("poke", targetClientID, message)
}

func (e *Engine) sendMessage(scope string, target int, text string) error {
	if (scope == "private" || scope == "poke") && (target <= 0 || target > 65535) {
		return errors.New("invalid TS6 client ID")
	}
	if scope != "poke" && strings.TrimSpace(text) == "" {
		return errors.New("empty message")
	}
	return e.command(func(ctx context.Context, r *session) error {
		c := r.client
		var err error
		switch scope {
		case "channel":
			err = c.SendChannelMessage(ctx, text)
		case "server":
			err = c.SendServerMessage(ctx, text)
		case "private":
			err = c.SendPrivateMessage(ctx, teamspeak.ClientID(target), text)
		case "poke":
			err = c.PokeClient(ctx, teamspeak.ClientID(target), text)
		default:
			return errors.New("unknown message scope")
		}
		if err != nil {
			return err
		}
		name := e.cfg.Nickname
		if self := c.View().Self; self != nil {
			name = self.Nickname
		}
		r.enqueue(chatMessage{Scope: scope, SenderID: int(c.ClientID()), SenderName: name, SenderUID: string(c.UID()), TargetID: target, Text: text, Outgoing: true})
		return nil
	})
}

func (e *Engine) SetSelfState(inputMuted bool, outputMuted bool, away bool, awayMessage string) error {
	return e.command(func(ctx context.Context, r *session) error {
		if !away {
			awayMessage = ""
		}
		err := r.client.UpdateClient(ctx, teamspeak.ClientUpdateOptions{IsInputMuted: &inputMuted, IsOutputMuted: &outputMuted, IsAway: &away, AwayMessage: &awayMessage})
		if err != nil {
			return err
		}
		e.mu.Lock()
		r.selfPending = true
		e.status.InputMuted, e.status.OutputMuted, e.status.Away = inputMuted, outputMuted, away
		e.mu.Unlock()
		r.notifyTree()
		return nil
	})
}

func (e *Engine) SetNickname(name string) error {
	name = strings.TrimSpace(name)
	if name == "" {
		return errors.New("empty nickname")
	}
	return e.command(func(ctx context.Context, r *session) error {
		if err := r.client.UpdateClient(ctx, teamspeak.ClientUpdateOptions{Nickname: &name}); err != nil {
			return err
		}
		e.cfg.Nickname = name
		r.notifyTree()
		return nil
	})
}

// Voice is independent of the lifecycle lock so signaling cannot stall a
// realtime microphone callback. Empty packets mark the end of speech.
func (e *Engine) SendVoiceOpus(opus []byte) error {
	e.mu.Lock()
	r, muted := e.run, e.status.InputMuted
	e.mu.Unlock()
	if r == nil || r.client == nil || r.ctx.Err() != nil || r.client.Status() != client.StatusConnected {
		return teamspeak.ErrNotConnected
	}
	if muted {
		return errors.New("voice input muted")
	}
	if err := r.client.SendVoice(opus, teamspeak.CodecOpusVoice, client.VoiceOptions{}); err != nil {
		return err
	}
	e.mu.Lock()
	if e.run == r {
		r.markTalking(int(r.client.ClientID()), len(opus) > 0, time.Now())
	}
	e.mu.Unlock()
	return nil
}

// Called under Engine.mu. Only transitions need to redraw the tree.
func (r *session) markTalking(id int, active bool, now time.Time) {
	_, was := r.talking[id]
	if active {
		r.talking[id] = now
	} else {
		delete(r.talking, id)
	}
	if active != was {
		r.notifyTree()
	}
}

func (e *Engine) receiveVoice(r *session) {
	var pkt client.VoicePacket
	for r.voice.Read(r.ctx, &pkt) == nil {
		e.handleVoice(r, pkt)
	}
}

func (e *Engine) handleVoice(r *session, pkt client.VoicePacket) {
	e.mu.Lock()
	if e.run != r || r.ctx.Err() != nil || !e.status.TS6Connected {
		e.mu.Unlock()
		return
	}
	r.markTalking(int(pkt.ClientID), len(pkt.Data) > 0, pkt.ReceivedAt)
	d, muted := e.voiceDelegate, e.status.OutputMuted
	e.mu.Unlock()
	if d != nil && !muted {
		d.OnVoicePacket(int(pkt.ClientID), bytes.Clone(pkt.Data), int(pkt.Codec), int(pkt.Seq))
	}
}
