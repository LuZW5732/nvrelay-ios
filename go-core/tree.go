package ts6usbcore

import (
	"encoding/json"
	"fmt"
	"maps"
	"time"

	teamspeak "github.com/honeybbq/teamspeak-go"
	"github.com/honeybbq/teamspeak-go/client"
	"github.com/honeybbq/teamspeak-go/stream"
)

type serverTree struct {
	ServerName    string        `json:"server_name"`
	SelfClientID  int           `json:"self_client_id"`
	SelfUID       string        `json:"self_uid"`
	SelfChannelID string        `json:"self_channel_id"`
	Channels      []treeChannel `json:"channels"`
	Streams       []treeStream  `json:"streams"`
}
type treeChannel struct {
	ID       string              `json:"id"`
	ParentID string              `json:"parent_id"`
	Name     string              `json:"name"`
	Order    teamspeak.ChannelID `json:"order"`
	Clients  []treeClient        `json:"clients"`
}
type treeClient struct {
	ID          int    `json:"id"`
	Nickname    string `json:"nickname"`
	UID         string `json:"uid"`
	Talking     bool   `json:"talking"`
	InputMuted  bool   `json:"input_muted"`
	OutputMuted bool   `json:"output_muted"`
	Away        bool   `json:"away"`
	Streaming   bool   `json:"streaming"`
}
type treeStream struct {
	ID            string `json:"id"`
	Name          string `json:"name"`
	PublisherID   int    `json:"publisher_id"`
	PublisherName string `json:"publisher_name"`
	ChannelID     string `json:"channel_id"`
	Audio         bool   `json:"audio"`
}

const talkingWindow = 350 * time.Millisecond

func enabled(b *bool) bool { return b != nil && *b }

func buildTree(status snapshot, uid string, channels []teamspeak.Channel, clients []teamspeak.ClientEntry, streams []stream.Info, talking map[int]time.Time, now time.Time) serverTree {
	tree := serverTree{ServerName: status.ServerName, SelfClientID: status.SelfClientID, SelfUID: uid, SelfChannelID: status.ChannelID, Channels: make([]treeChannel, 0, len(channels)), Streams: make([]treeStream, 0, len(streams))}
	index := make(map[teamspeak.ChannelID]int, len(channels))
	for _, ch := range channels {
		index[ch.ID] = len(tree.Channels)
		tree.Channels = append(tree.Channels, treeChannel{fmt.Sprint(ch.ID), fmt.Sprint(ch.ParentID), ch.Name, ch.Order, []treeClient{}})
	}
	publishers := make(map[teamspeak.ClientID]teamspeak.ClientEntry)
	for _, s := range streams {
		publishers[s.ClientID] = teamspeak.ClientEntry{}
	}
	for _, c := range clients {
		_, streaming := publishers[c.ID]
		if streaming {
			publishers[c.ID] = c
		}
		i, ok := index[c.ChannelID]
		if !ok {
			continue
		}
		id := int(c.ID)
		m := treeClient{ID: id, Nickname: c.Nickname, Streaming: streaming, Talking: now.Sub(talking[id]) < talkingWindow, InputMuted: enabled(c.IsInputMuted), OutputMuted: enabled(c.IsOutputMuted), Away: enabled(c.IsAway)}
		if c.UID != nil {
			m.UID = string(*c.UID)
		}
		if id == status.SelfClientID {
			m.InputMuted, m.OutputMuted, m.Away = status.InputMuted, status.OutputMuted, status.Away
			m.UID = uid
		}
		tree.Channels[i].Clients = append(tree.Channels[i].Clients, m)
	}
	for _, s := range streams {
		c := publishers[s.ClientID]
		tree.Streams = append(tree.Streams, treeStream{string(s.ID), s.Name, int(s.ClientID), c.Nickname, fmt.Sprint(c.ChannelID), s.Audio})
	}
	return tree
}

func (e *Engine) ServerTreeJSON() string {
	e.mu.Lock()
	r, status := e.run, e.status
	var talking map[int]time.Time
	if r != nil {
		talking = maps.Clone(r.talking)
	}
	e.mu.Unlock()
	tree := serverTree{Channels: []treeChannel{}, Streams: []treeStream{}}
	if r != nil && r.client != nil && r.ctx.Err() == nil && r.client.Status() == client.StatusConnected {
		v := r.client.View()
		status.ServerName = v.ServerName()
		status.SelfClientID = int(r.client.ClientID())
		status.ChannelID = fmt.Sprint(r.client.ChannelID())
		tree = buildTree(status, string(r.client.UID()), v.Channels(), v.Clients(), r.streams.List(), talking, time.Now())
	}
	b, _ := json.Marshal(tree)
	return string(b)
}

func (r *session) notifyTree() {
	select {
	case r.treeChanged <- struct{}{}:
	default:
	}
}

// Never block the SDK's event dispatcher on a Swift callback.
func (e *Engine) subscribe(r *session) {
	c := r.client
	c.OnViewChanged(func(client.ViewChangedEvent) { r.notifyTree() })
	c.OnDisconnected(func(client.DisconnectedEvent) { r.notifyTree() })
	r.streams.OnStarted(func(stream.Info) { r.notifyTree() })
	r.streams.OnUpdated(func(stream.Info) { r.notifyTree() })
	r.streams.OnStopped(func(stream.StoppedEvent) { r.notifyTree() })
	c.OnTextMessage(func(ev client.TextMessageEvent) {
		// Successful sends are emitted locally, including private messages that
		// servers may not echo back to the sender.
		if ev.InvokerID == c.ClientID() {
			return
		}
		var scope string
		switch ev.TargetMode {
		case teamspeak.TextMessageTargetClient:
			scope = "private"
		case teamspeak.TextMessageTargetChannel:
			scope = "channel"
		case teamspeak.TextMessageTargetServer:
			scope = "server"
		default:
			return
		}
		r.enqueue(chatMessage{Scope: scope, SenderID: int(ev.InvokerID), SenderName: ev.InvokerName, SenderUID: string(ev.InvokerUID), TargetID: int(ev.TargetID), Text: ev.Message})
	})
	c.OnPoked(func(ev client.PokeEvent) {
		if ev.InvokerID != c.ClientID() {
			r.enqueue(chatMessage{Scope: "poke", SenderID: int(ev.InvokerID), SenderName: ev.InvokerName, SenderUID: string(ev.InvokerUID), TargetID: int(c.ClientID()), Text: ev.Message})
		}
	})
}

func (e *Engine) clientEvents(r *session) {
	if r.warning != "" && e.delegate != nil {
		e.delegate.OnLog("warning", r.warning)
	}
	tick := time.NewTicker(50 * time.Millisecond)
	defer tick.Stop()
	for r.ctx.Err() == nil {
		var msg *chatMessage
		select {
		case <-r.ctx.Done():
			return
		case <-r.treeChanged:
			e.refreshTS(r)
		case m := <-r.messages:
			msg = &m
		case now := <-tick.C:
			e.mu.Lock()
			before := len(r.talking)
			maps.DeleteFunc(r.talking, func(_ int, at time.Time) bool { return now.Sub(at) >= talkingWindow })
			changed := len(r.talking) != before
			e.mu.Unlock()
			if !changed {
				continue
			}
		}
		e.mu.Lock()
		d := e.clientDelegate
		e.mu.Unlock()
		if d == nil || r.ctx.Err() != nil {
			continue
		}
		if msg != nil {
			b, _ := json.Marshal(msg)
			d.OnChatMessageJSON(string(b))
		} else {
			d.OnTreeJSON(e.ServerTreeJSON())
		}
	}
}
