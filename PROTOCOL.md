# TSUSB v1 Wire Protocol Specification

All multi-byte integers are **Big-Endian (network byte order)**.
Transport is a single bidirectional TCP connection (typically tunneled over Apple `usbmuxd` from PC to iOS `127.0.0.1:12345`, or direct LAN/loopback TCP for testing).

## 1. Frame Header (16 bytes fixed)

| Offset | Size | Type   | Field         | Description |
|-------:|-----:|--------|---------------|-------------|
| 0      | 2    | uint16 | `magic`       | Fixed `0x5453` (`"TS"`) |
| 2      | 1    | uint8  | `version`     | Fixed `0x01` |
| 3      | 1    | uint8  | `type`        | Frame type (see below) |
| 4      | 1    | uint8  | `flags`       | Bitmask (see below) |
| 5      | 3    | uint8[3] | `reserved`  | Must be `0x00, 0x00, 0x00` |
| 8      | 4    | uint32 | `timestamp_us`| Monotonic capture timestamp in microseconds (wraps every ~71 min; receivers compute deltas) |
| 12     | 4    | uint32 | `payload_len` | Payload length in bytes (`0 .. 8_388_608`, max 8 MiB) |

## 2. Frame Types (`type`)

### PC -> iOS
- `0x01` `VIDEO_H264`: One complete H.264 Annex-B Access Unit (start-code prefixed NALUs `00 00 00 01 ...`).
  - `flags & 0x01` (`FLAG_KEYFRAME`): Set if this Access Unit contains an IDR frame (and MUST include SPS + PPS NALUs ahead of the IDR slice).
- `0x02` `AUDIO_OPUS`: One raw Opus packet (48kHz stereo, 20ms frame duration).
- `0x03` `STREAM_CONFIG`: Stream metadata announced on connect or resolution/FPS change (12-byte payload):
  - `width` (uint16), `height` (uint16), `fps` (uint16), `video_bitrate_kbps` (uint16), `audio_sample_rate` (uint32, e.g. `48000`; `0` if audio disabled).
- `0x04` `PING`: Keepalive (0-byte payload).

### iOS -> PC
- `0x10` `FORCE_IDR`: Request an immediate H.264 IDR keyframe from the PC encoder (0-byte payload). Sent when a new TS6 viewer joins or sends RTCP PLI/FIR.
- `0x11` `PONG`: Keepalive response (0-byte payload).
- `0x12` `SET_BITRATE`: Optional dynamic bitrate hint (4-byte payload: `uint32 bitrate_kbps`).

## 3. Connection Lifecycle

1. iOS listens on TCP `127.0.0.1:12345` (configurable).
2. PC connects (via `usbmuxd` Connect request to port `12345`, or direct TCP in test mode) and sets `TCP_NODELAY = 1`.
3. PC immediately sends `STREAM_CONFIG` (`0x03`), followed by a keyframe `VIDEO_H264` (`0x01`, `FLAG_KEYFRAME`) containing SPS + PPS + IDR.
4. PC streams `VIDEO_H264` and `AUDIO_OPUS` frames continuously and reads back-channel control frames (`FORCE_IDR`, `PONG`, `SET_BITRATE`) concurrently.
5. If a new PC connection arrives while an old one is active, iOS replaces the old connection cleanly.
