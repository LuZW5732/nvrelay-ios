// Command ts6usb-sim accepts direct TSUSB connections on desktop systems.
package main

import (
	"encoding/json"
	"flag"
	"log"
	"os"
	"os/signal"
	"syscall"
	"time"

	core "ts6usbstream/go-core"
)

type stats struct {
	USB        bool   `json:"usb_connected"`
	Connected  bool   `json:"ts6_connected"`
	Publishing bool   `json:"publishing"`
	Width      int    `json:"width"`
	Height     int    `json:"height"`
	Frames     int64  `json:"video_frames"`
	Bytes      int64  `json:"video_bytes"`
	Keyframes  int64  `json:"keyframes"`
	Viewers    int    `json:"viewers"`
	Error      string `json:"last_error"`
}

func main() {
	var cfg core.Config
	flag.StringVar(&cfg.ListenAddr, "listen", "127.0.0.1:12345", "TSUSB listen address")
	flag.StringVar(&cfg.ServerAddress, "ts6-addr", "", "TeamSpeak server address (empty for ingest only)")
	flag.StringVar(&cfg.Nickname, "nickname", "TS6USBStream", "TS6 nickname")
	flag.StringVar(&cfg.DefaultChannel, "channel", "", "initial TS6 channel name or ID")
	flag.StringVar(&cfg.IdentityPath, "identity", "", "identity file (empty for ephemeral)")
	flag.StringVar(&cfg.StreamName, "stream-name", "Screen share", "TS6 stream name")
	flag.IntVar(&cfg.MaxViewers, "max-viewers", 8, "maximum concurrent viewers")
	flag.IntVar(&cfg.IceUDPPort, "ice-port", 0, "shared ICE UDP port (0 for ephemeral)")
	flag.StringVar(&cfg.StunURLs, "stun", "", "comma-separated STUN URLs")
	flag.Parse()
	cfg.ServerPassword = os.Getenv("TS6_PASSWORD")
	if err := run(&cfg); err != nil {
		log.Fatal(err)
	}
}

func run(cfg *core.Config) error {
	e, err := core.NewEngine(cfg, nil)
	if err != nil {
		return err
	}
	if err := e.Start(); err != nil {
		return err
	}
	defer e.Stop()
	quit := make(chan os.Signal, 1)
	signal.Notify(quit, os.Interrupt, syscall.SIGTERM)
	defer signal.Stop(quit)
	log.Printf("TSUSB listening on %s (TS6 enabled=%t)", cfg.ListenAddr, cfg.ServerAddress != "")
	tick := time.NewTicker(time.Second)
	defer tick.Stop()
	var last stats
	then := time.Now()
	for {
		select {
		case <-quit:
			return nil
		case now := <-tick.C:
			var s stats
			if err := json.Unmarshal([]byte(e.StatusJSON()), &s); err != nil {
				return err
			}
			elapsed := now.Sub(then).Seconds()
			log.Printf("usb=%t %dx%d %.1f fps %.0f kbps keyframes=%d publishing=%t viewers=%d",
				s.USB, s.Width, s.Height, float64(s.Frames-last.Frames)/elapsed,
				float64(s.Bytes-last.Bytes)*8/1000/elapsed, s.Keyframes-last.Keyframes, s.Publishing, s.Viewers)
			if s.Error != "" && s.Error != last.Error {
				log.Printf("engine: %s", s.Error)
			}
			if s.Connected && s.USB && s.Width > 0 && !s.Publishing {
				if err := e.StartPublish(); err != nil {
					return err
				}
			}
			last, then = s, now
		}
	}
}
