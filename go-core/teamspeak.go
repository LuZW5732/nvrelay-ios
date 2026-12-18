package ts6usbcore

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"strconv"
	"strings"
	"time"

	teamspeak "github.com/honeybbq/teamspeak-go"
	"github.com/honeybbq/teamspeak-go/client"
	"github.com/honeybbq/teamspeak-go/identity"
	"github.com/honeybbq/teamspeak-go/stream"
)

func loadIdentity(ctx context.Context, path string) (*identity.Identity, error) {
	const level = 8
	if path == "" {
		return identity.Generate(ctx, level)
	}
	data, err := os.ReadFile(path)
	var id *identity.Identity
	newFile := errors.Is(err, os.ErrNotExist)
	switch {
	case newFile:
		id, err = identity.Generate(ctx, level)
	case err != nil:
		return nil, err
	default:
		id, err = identity.Parse(strings.TrimSpace(string(data)))
		if err != nil || id.SecurityLevel() >= level {
			return id, err
		}
		id, err = id.UpgradeToLevel(ctx, level)
	}
	if err != nil {
		return nil, err
	}
	return saveIdentity(path, id, newFile)
}

func saveIdentity(path string, id *identity.Identity, newFile bool) (*identity.Identity, error) {
	dir := filepath.Dir(path)
	if err := os.MkdirAll(dir, 0700); err != nil {
		return nil, err
	}
	tmp, err := os.CreateTemp(dir, ".ts6-identity-*")
	if err != nil {
		return nil, err
	}
	defer os.Remove(tmp.Name())
	_, err = tmp.WriteString(id.Export() + "\n")
	if closeErr := tmp.Close(); err == nil {
		err = closeErr
	}
	if err != nil {
		return nil, err
	}
	if newFile {
		// A concurrent creator wins without losing its private key.
		err = os.Link(tmp.Name(), path)
		if errors.Is(err, os.ErrExist) {
			data, err := os.ReadFile(path)
			if err != nil {
				return nil, err
			}
			return identity.Parse(strings.TrimSpace(string(data)))
		}
	} else {
		err = os.Rename(tmp.Name(), path)
	}
	if err != nil {
		return nil, err
	}
	return id, nil
}

// ExportIdentity returns a private key. Never log the result.
func (e *Engine) ExportIdentity() (string, error) {
	e.life.Lock()
	defer e.life.Unlock()
	if e.cfg.IdentityPath == "" {
		return "", errors.New("IdentityPath is required")
	}
	raw, err := os.ReadFile(e.cfg.IdentityPath)
	if err != nil {
		return "", err
	}
	id, err := identity.Parse(strings.TrimSpace(string(raw)))
	if err != nil {
		return "", identity.ErrInvalidFormat
	}
	return id.Export(), nil
}

// ImportIdentity replaces the file atomically. A connected session keeps its
// current identity, so require it to be stopped before changing keys.
func (e *Engine) ImportIdentity(raw string) error {
	e.life.Lock()
	defer e.life.Unlock()
	if e.cfg.IdentityPath == "" {
		return errors.New("IdentityPath is required")
	}
	if e.run != nil && e.run.client != nil {
		return errors.New("stop TS6 before importing an identity")
	}
	id, err := identity.Parse(strings.TrimSpace(raw))
	if err != nil {
		return identity.ErrInvalidFormat
	}
	_, err = saveIdentity(e.cfg.IdentityPath, id, false)
	return err
}

func (e *Engine) connect(r *session) error {
	ctx, cancel := context.WithTimeout(r.ctx, 30*time.Second)
	defer cancel()
	id, err := loadIdentity(ctx, e.cfg.IdentityPath)
	if err != nil {
		return fmt.Errorf("TS6 identity: %w", err)
	}
	var urls []string
	for _, s := range strings.FieldsFunc(e.cfg.StunURLs, func(c rune) bool { return c == ',' || c == '\n' || c == '\r' }) {
		if u := strings.TrimSpace(s); u != "" {
			urls = append(urls, u)
		}
	}
	r.network, err = openMediaNetwork(e.cfg.IceUDPPort, "", urls)
	if err != nil {
		return err
	}
	r.api, err = newMediaAPI(r.network.settings)
	if err != nil {
		return err
	}
	c, err := client.New(id, e.cfg.ServerAddress, e.cfg.Nickname, client.WithServerPassword(e.cfg.ServerPassword))
	if err != nil {
		return err
	}
	r.client = c
	r.streams = stream.New(c, stream.Options{})
	r.streams.OnError(func(err error) {
		if r.ctx.Err() == nil {
			e.record(fmt.Errorf("TS6 signaling: %w", err))
		}
	})
	e.subscribe(r)
	if err := c.Connect(ctx); err != nil {
		return err
	}

	if err := c.WaitView(ctx); err != nil {
		return err
	}
	if err := waitChannel(ctx, c, 0); err != nil {
		return err
	}
	if target := strings.TrimSpace(e.cfg.DefaultChannel); target != "" {
		for _, entry := range c.View().Channels() {
			if entry.Name == target {
				target = fmt.Sprint(entry.ID)
				break
			}
		}
		if err := changeChannel(ctx, c, target); err != nil {
			return fmt.Errorf("default channel: %w", err)
		}
	}
	sub, stop := context.WithTimeout(ctx, 5*time.Second)
	defer stop()
	if err := c.SubscribeAllChannels(sub); err != nil {
		r.warning = fmt.Sprintf("SubscribeAllChannels: %v", err)
	}
	r.voice, err = c.NewVoiceReceiver(client.VoiceReceiverOptions{})
	return err
}

func (r *session) disconnect() {
	if r.voice != nil {
		_ = r.voice.Close()
	}
	if r.streams != nil {
		call, cancel := context.WithTimeout(context.Background(), 5*time.Second)
		_ = r.streams.Close(call)
		cancel()
	}
	if r.client != nil {
		call, cancel := context.WithTimeout(context.Background(), 3*time.Second)
		_ = r.client.Disconnect(call)
		cancel()
	}
	if r.network != nil {
		_ = r.network.mux.Close()
	}
}

func (e *Engine) clearTSLocked() {
	e.status.TS6Connected = false
	e.status.ServerName, e.status.ChannelID = "", ""
	e.status.SelfClientID = 0
	e.status.InputMuted, e.status.OutputMuted, e.status.Away = false, false, false
}

func (e *Engine) refreshTS(r *session) {
	if r.client == nil {
		return
	}
	c := r.client
	view := c.View()
	e.mu.Lock()
	defer e.mu.Unlock()
	if r != e.run || r.ctx.Err() != nil {
		return
	}
	if c.Status() != client.StatusConnected {
		if e.status.TS6Connected {
			e.status.LastError = "disconnected from TS6"
		}
		e.clearTSLocked()
		clear(r.talking)
		if e.watch != nil {
			e.watch.cancel()
		}
		return
	}
	e.status.TS6Connected = true
	e.status.ChannelID = fmt.Sprint(c.ChannelID())
	e.status.ServerName = view.ServerName()
	e.status.SelfClientID = int(c.ClientID())
	if self := view.Self; self != nil {
		input, output, away := enabled(self.IsInputMuted), enabled(self.IsOutputMuted), enabled(self.IsAway)
		if r.selfPending && (e.status.InputMuted != input || e.status.OutputMuted != output || e.status.Away != away) {
			return
		}
		r.selfPending = false
		e.status.InputMuted, e.status.OutputMuted, e.status.Away = input, output, away
	}
}

func (e *Engine) connected() bool {
	return e.run != nil && e.run.client != nil && e.run.client.Status() == client.StatusConnected
}

func (e *Engine) channels() string {
	if !e.connected() {
		return "[]"
	}
	type channel struct {
		ID   string `json:"id"`
		Name string `json:"name"`
	}
	out := make([]channel, 0)
	for _, c := range e.run.client.View().Channels() {
		out = append(out, channel{fmt.Sprint(c.ID), c.Name})
	}
	b, _ := json.Marshal(out)
	return string(b)
}

func waitChannel(ctx context.Context, c *client.Client, id teamspeak.ChannelID) error {
	tick := time.NewTicker(50 * time.Millisecond)
	defer tick.Stop()
	for {
		if c.Status() != client.StatusConnected {
			return errors.New("TS6 disconnected")
		}
		if current := c.ChannelID(); current != 0 && (id == 0 || current == id) {
			return nil
		}
		select {
		case <-ctx.Done():
			return ctx.Err()
		case <-tick.C:
		}
	}
}

func channelID(c *client.Client, target string) (teamspeak.ChannelID, error) {
	n, err := strconv.ParseUint(strings.TrimSpace(target), 10, 64)
	id := teamspeak.ChannelID(n)
	if err != nil || id == 0 {
		return 0, errors.New("invalid channel ID")
	}
	if _, ok := c.View().Channel(id); !ok {
		return 0, errors.New("unknown TS6 channel")
	}
	return id, nil
}

func changeChannel(ctx context.Context, c *client.Client, target string) error {
	id, err := channelID(c, target)
	if err != nil || c.ChannelID() == id {
		return err
	}
	if err := c.MoveClient(ctx, c.ClientID(), id, teamspeak.ClientMoveOptions{}); err != nil {
		return err
	}
	return waitChannel(ctx, c, id)
}

func (e *Engine) move(target string) error {
	if !e.connected() {
		return errors.New("TS6 is not connected")
	}
	r := e.run
	id, err := channelID(r.client, target)
	if err != nil || r.client.ChannelID() == id {
		return err
	}
	if err := e.stopWatch(); err != nil {
		return err
	}
	if err := e.stopPublish(); err != nil {
		return err
	}
	ctx, cancel := context.WithTimeout(r.ctx, 8*time.Second)
	defer cancel()
	err = changeChannel(ctx, r.client, target)
	e.refreshTS(r)
	return err
}
