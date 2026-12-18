package ts6usbcore

import (
	"bytes"
	"context"
	"encoding/json"
	"os"
	"path/filepath"
	"testing"
	"time"

	teamspeak "github.com/honeybbq/teamspeak-go"
	"github.com/honeybbq/teamspeak-go/client"
	"github.com/honeybbq/teamspeak-go/identity"
	"github.com/honeybbq/teamspeak-go/stream"
)

type eventSink struct {
	trees    chan string
	messages chan string
	voice    chan client.VoicePacket
}

func (s *eventSink) OnTreeJSON(v string)        { s.trees <- v }
func (s *eventSink) OnChatMessageJSON(v string) { s.messages <- v }
func (s *eventSink) OnVoicePacket(id int, data []byte, codec, seq int) {
	s.voice <- client.VoicePacket{ClientID: teamspeak.ClientID(id), Data: data, Codec: teamspeak.Codec(codec), Seq: uint16(seq)}
}

func TestTreeAndChatCallbacks(t *testing.T) {
	e := startLocal(t, nil)
	d := &eventSink{trees: make(chan string, 4), messages: make(chan string, 2)}
	e.SetClientDelegate(d)
	defer e.SetClientDelegate(nil)
	raw := await(t, d.trees)
	if raw != e.ServerTreeJSON() || raw != `{"server_name":"","self_client_id":0,"self_uid":"","self_channel_id":"","channels":[],"streams":[]}` {
		t.Fatal(raw)
	}
	m := chatMessage{Scope: "private", SenderID: 2, SenderName: "Anna", SenderUID: "uid", TargetID: 3, Text: "hello", Outgoing: true}
	e.run.enqueue(m)
	e.run.enqueue(m)
	var last string
	for range 2 {
		var got chatMessage
		if err := json.Unmarshal([]byte(await(t, d.messages)), &got); err != nil {
			t.Fatal(err)
		}
		if got.TimestampMS == 0 || got.ID == "" || got.ID == last {
			t.Fatal(got)
		}
		last = got.ID
		got.TimestampMS, got.ID = 0, ""
		if got != m {
			t.Fatal(got)
		}
	}
}

func TestTreeMembershipAndTalking(t *testing.T) {
	now := time.Now()
	yes := true
	uid := teamspeak.UID("peer")
	status := snapshot{ServerName: "Server", SelfClientID: 12, ChannelID: "1", InputMuted: true, Away: true}
	channels := []teamspeak.Channel{{ID: 1, Name: "Lobby"}, {ID: 2, ParentID: 1, Name: "Nested"}, {ID: 3, Order: 1, Name: "Empty"}}
	clients := []teamspeak.ClientEntry{{ID: 12, Nickname: "Luna", ChannelID: 1}, {ID: 42, Nickname: "Peer", ChannelID: 2, UID: &uid, IsOutputMuted: &yes}}
	streams := []stream.Info{{ID: "live", ClientID: 42, Name: "Screen", Audio: true}}
	talking := map[int]time.Time{42: now.Add(-349 * time.Millisecond), 12: now.Add(-350 * time.Millisecond)}
	tree := buildTree(status, "self", channels, clients, streams, talking, now)
	if tree.SelfUID != "self" || tree.ServerName != "Server" || tree.SelfChannelID != "1" || tree.SelfClientID != 12 || len(tree.Channels) != 3 {
		t.Fatal(tree)
	}
	if tree.Channels[0].Clients[0] != (treeClient{ID: 12, UID: "self", Nickname: "Luna", InputMuted: true, Away: true}) {
		t.Fatal(tree)
	}
	if tree.Channels[1].Clients[0] != (treeClient{ID: 42, UID: "peer", Nickname: "Peer", OutputMuted: true, Talking: true, Streaming: true}) {
		t.Fatal(tree)
	}
	if tree.Channels[1].ParentID != "1" || tree.Channels[2].Order != 1 || tree.Channels[2].Clients == nil || tree.Streams[0] != (treeStream{"live", "Screen", 42, "Peer", "2", true}) {
		t.Fatal(tree)
	}
}

func TestVoiceCopyMuteAndEnd(t *testing.T) {
	e, err := NewEngine(&Config{}, nil)
	if err != nil {
		t.Fatal(err)
	}
	r := &session{ctx: context.Background(), talking: make(map[int]time.Time), treeChanged: make(chan struct{}, 1)}
	e.run = r
	e.status.TS6Connected = true
	d := &eventSink{voice: make(chan client.VoicePacket, 4)}
	e.SetVoiceDelegate(d)
	pkt := client.VoicePacket{ClientID: 22, Data: []byte{1, 2}, Codec: teamspeak.CodecOpusVoice, Seq: 65535, ReceivedAt: time.Now()}
	e.handleVoice(r, pkt)
	pkt.Data[0] = 3
	got := await(t, d.voice)
	if got.Seq != 65535 || got.ClientID != 22 || got.Codec != pkt.Codec || !bytes.Equal(got.Data, []byte{1, 2}) || r.talking[22] != pkt.ReceivedAt {
		t.Fatal(got)
	}
	e.status.OutputMuted = true
	pkt.Data = nil
	e.handleVoice(r, pkt)
	if len(d.voice) != 0 || len(r.talking) != 0 {
		t.Fatal("muted callback or stale talking flag")
	}
	e.SetVoiceDelegate(nil)
}

func TestOfflineControls(t *testing.T) {
	e := startLocal(t, nil)
	for _, err := range []error{e.SendServerMessage("a"), e.SendChannelMessage("b"), e.SendPrivateMessage(1, "c"), e.PokeClient(1, ""), e.SendPrivateMessage(65536, "d"), e.PokeClient(-1, ""), e.SetSelfState(true, false, true, "away"), e.SetNickname("test"), e.SendVoiceOpus(nil), e.StartWatch("abc"), e.StartWatch("")} {
		if err == nil {
			t.Fatal("offline command accepted")
		}
	}
	e.RequestWatchKeyframe()
	if err := e.StopWatch(); err != nil {
		t.Fatal(err)
	}
}

func TestIdentityImportExport(t *testing.T) {
	key, err := identity.Generate(context.Background(), 8)
	if err != nil {
		t.Fatal(err)
	}
	path := filepath.Join(t.TempDir(), "private", "identity")
	empty, _ := NewEngine(&Config{}, nil)
	if _, err = empty.ExportIdentity(); err == nil || empty.ImportIdentity(key.Export()) == nil {
		t.Fatal("ephemeral identity persisted")
	}
	e, _ := NewEngine(&Config{IdentityPath: path}, nil)
	if _, err = e.ExportIdentity(); err == nil {
		t.Fatal("missing identity")
	}
	if err = e.ImportIdentity(" \n" + key.Export() + "\r\n"); err != nil {
		t.Fatal(err)
	}
	for _, bad := range []string{"", "broken", "AAAA:1", key.Export() + ":bad"} {
		if e.ImportIdentity(bad) == nil {
			t.Fatal("accepted invalid identity")
		}
		if got, err := e.ExportIdentity(); err != nil || got != key.Export() {
			t.Fatal("valid identity overwritten", err)
		}
	}
	replacement, err := identity.Generate(context.Background(), 8)
	if err != nil {
		t.Fatal(err)
	}
	if err = e.ImportIdentity(replacement.Export()); err != nil {
		t.Fatal(err)
	}
	if got, err := loadIdentity(context.Background(), path); err != nil || got.PublicKey() != replacement.PublicKey() {
		t.Fatal("replacement failed", err)
	}
	if err = os.WriteFile(path, []byte("invalid"), 0600); err != nil {
		t.Fatal(err)
	}
	if _, err = e.ExportIdentity(); err == nil {
		t.Fatal("exported corrupt identity")
	}
}
