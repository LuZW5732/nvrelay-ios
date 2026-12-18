#include "encoder_mf.h"
#include "audio_wasapi.h"
#include "send_queue.h"
#include "usbmux.h"
#include <chrono>
#include <future>
#include <iostream>
#include <string>

using namespace ts;
namespace {
int assertions = 0;
void Require(bool value, int line) {
    ++assertions;
    if (!value) throw std::runtime_error("Assertion failed at line " + std::to_string(line));
}
#define EXPECT(...) Require((__VA_ARGS__), __LINE__)
template<class F> void Reject(F f, int line) {
    try { f(); }
    catch (const std::exception&) { Require(true, line); return; }
    Require(false, line);
}
#define REJECT(...) Reject([&]{ __VA_ARGS__; }, __LINE__)

void OptionsParsing() {
    const char* args[] = {"sender", "--strict-hw", "--no-audio", "--fps", "120"};
    auto defaults = ParseOptions(1, args);
    EXPECT(!defaults.strictHardware);
    EXPECT(defaults.audioMode == AudioMode::ExcludeApp && defaults.audioTarget == "TeamSpeak.exe");
    auto o = ParseOptions(5, args);
    EXPECT(o.strictHardware && o.audioMode == AudioMode::Off && o.fps == 120);
    const char* invalid[] = {"sender", "--strict-hw=off"};
    REJECT(ParseOptions(2, invalid));

    auto parse = [](std::initializer_list<const char*> argv) {
        return ParseOptions(int(argv.size()), argv.begin());
    };
    o = parse({"sender", "--audio-mode", "include", "--audio-app", "cs2.exe"});
    EXPECT(o.audioMode == AudioMode::IncludeApp && o.audioTarget == "cs2.exe");
    o = parse({"sender", "--audio-app", "123456", "--audio-mode", "exclude"});
    EXPECT(o.audioMode == AudioMode::ExcludeApp && o.audioTarget == "123456");
    EXPECT(parse({"sender", "--audio-mode", "system"}).audioMode == AudioMode::SystemAll);
    EXPECT(parse({"sender", "--audio-mode", "off"}).audioMode == AudioMode::Off);
    EXPECT(parse({"sender", "--list-audio-apps"}).listAudioApps);
    REJECT(parse({"sender", "--audio-mode", "all"}));
    REJECT(parse({"sender", "--audio-mode"}));
    REJECT(parse({"sender", "--audio-app"}));
    REJECT(parse({"sender", "--audio-app", " "}));
    REJECT(parse({"sender", "--audio-app", "0"}));
    REJECT(parse({"sender", "--audio-app", "-1"}));
    REJECT(parse({"sender", "--audio-app", "TeamSpeak.exe "}));
    REJECT(parse({"sender", "--audio-app", "4294967296"}));
    REJECT(parse({"sender", "--audio-app", "--no-audio"}));
    REJECT(parse({"sender", "--list-audio-apps", "--dry-run", "1"}));
    REJECT(parse({"sender", "--list-devices", "--list-audio-apps"}));
}

void AudioTargets() {
    const AudioAppInfo apps[] = {
        {42, "ts3client_win64.exe", "Voice", true},
        {101, "mycs2.exe", "TeamSpeak", true},
        {456, "CS2.exe", "Game", false},
        {123456, "TeamSpeak.exe", "", false}
    };
    EXPECT(MatchAudioTarget("teamspeak.EXE", apps) == 123456);
    EXPECT(MatchAudioTarget("TeamSpeak.exe", std::span(apps).first(3)) == 42);
    EXPECT(MatchAudioTarget(R"(C:\Games\cs2.exe)", apps) == 456);
    EXPECT(MatchAudioTarget("cs2", apps) == 456);
    EXPECT(MatchAudioTarget("yCs", apps) == 101);
    EXPECT(MatchAudioTarget("123456", apps) == 123456);
    EXPECT(!MatchAudioTarget("2", apps));
    EXPECT(!MatchAudioTarget("4294967338", apps));
    EXPECT(!MatchAudioTarget("", apps));
    EXPECT(!MatchAudioTarget("missing", apps));
    EXPECT(!MatchAudioTarget("TeamSpeak.exe", {}));
    Audio off(AudioMode::Off, "", [](const std::string&) {});
    EXPECT(!off.Rate());
    off.Poll([](View, uint32_t) { EXPECT(false); });
}

void QueueOrdering() {
    SendQueue q;
    EXPECT(q.Push(STREAM_CONFIG, 0, 1, Bytes(12)).accepted);
    EXPECT(q.Push(VIDEO_H264, FLAG_KEYFRAME, 2, {42}).accepted);
    EXPECT(q.Push(AUDIO_OPUS, 0, 3, {17}).accepted);
    EXPECT(q.Push(VIDEO_H264, 0, 4).accepted);
    q.Push(PING, 0, 5);
    q.Push(PING, 0, 6);
    EXPECT(q.WaitPop()->header == Header{STREAM_CONFIG, 0, 1, 12});
    EXPECT(q.WaitPop()->header == Header{PING, 0, 6, 0});
    auto key = q.WaitPop();
    EXPECT(key && key->header == Header{VIDEO_H264, FLAG_KEYFRAME, 2, 1} && key->payload == Bytes{42});
    EXPECT(q.WaitPop()->header == Header{AUDIO_OPUS, 0, 3, 1});
    EXPECT(q.WaitPop()->header == Header{VIDEO_H264, 0, 4, 0});

    q.Push(VIDEO_H264, 0, 7);
    q.Push(AUDIO_OPUS, 0, 8);
    q.Push(STREAM_CONFIG, 0, 9, Bytes(12));
    q.Push(STREAM_CONFIG, 0, 10, Bytes(12));
    EXPECT(!q.Push(VIDEO_H264, 0, 11).accepted);
    EXPECT(q.Push(VIDEO_H264, FLAG_KEYFRAME, 12).accepted);
    EXPECT(q.WaitPop()->header.timestamp_us == 10);
    EXPECT(q.WaitPop()->header.timestamp_us == 12);
    auto drops = q.TakeDrops();
    EXPECT(drops.droppedVideo == 2 && drops.droppedAudio == 1);
    REJECT(q.Push(FORCE_IDR, 0, 13));
}

void VideoPressure() {
    SendQueue q;
    q.Push(VIDEO_H264, FLAG_KEYFRAME, 0);
    q.Push(AUDIO_OPUS, 0, 1);
    for (unsigned i = 1; i < SendQueue::MaxVideo; ++i)
        EXPECT(q.Push(VIDEO_H264, 0, i).accepted);
    auto overflow = q.Push(VIDEO_H264, 0, 100);
    EXPECT(!overflow.accepted && overflow.needKeyframe);
    // Async MFT output can still contain deltas after the request.
    auto stale = q.Push(VIDEO_H264, 0, 101);
    EXPECT(!stale.accepted && !stale.needKeyframe);
    EXPECT(q.Push(VIDEO_H264, FLAG_KEYFRAME, 102).accepted);
    EXPECT(q.Push(VIDEO_H264, 0, 103).accepted);
    EXPECT(q.WaitPop()->header.type == AUDIO_OPUS);
    EXPECT(q.WaitPop()->header == Header{VIDEO_H264, FLAG_KEYFRAME, 102, 0});
    EXPECT(q.WaitPop()->header.timestamp_us == 103);
    auto drops = q.TakeDrops();
    EXPECT(drops.droppedVideo == SendQueue::MaxVideo + 2 && !drops.droppedAudio);
    EXPECT(!q.TakeDrops().droppedVideo);

    for (unsigned i = 0; i < SendQueue::MaxVideo; ++i) q.Push(VIDEO_H264, 0, i);
    EXPECT(q.Push(VIDEO_H264, FLAG_KEYFRAME, 104).accepted);
    EXPECT(q.WaitPop()->header.timestamp_us == 104);
    EXPECT(q.TakeDrops().droppedVideo == SendQueue::MaxVideo);
}

void AudioPressure() {
    SendQueue q;
    q.Push(VIDEO_H264, FLAG_KEYFRAME, 0);
    for (unsigned i = 1; i <= SendQueue::MaxAudio + 2; ++i)
        EXPECT(q.Push(AUDIO_OPUS, 0, i).accepted);
    auto drops = q.TakeDrops();
    EXPECT(!drops.droppedVideo && drops.droppedAudio == 2);
    EXPECT(q.WaitPop()->header.type == VIDEO_H264);
    for (unsigned i = 3; i <= SendQueue::MaxAudio + 2; ++i)
        EXPECT(q.WaitPop()->header == Header{AUDIO_OPUS, 0, i, 0});
    EXPECT(!q.TakeDrops().droppedAudio);
}

void QueueShutdown() {
    using namespace std::chrono_literals;
    SendQueue q;
    std::promise<void> started;
    auto writer = std::async(std::launch::async, [&] {
        started.set_value();
        return q.WaitPop();
    });
    started.get_future().wait();
    auto waiting = writer.wait_for(10ms);
    q.Stop();
    EXPECT(waiting == std::future_status::timeout);
    EXPECT(writer.wait_for(1s) == std::future_status::ready);
    EXPECT(!writer.get());
    EXPECT(!q.Push(PING, 0, 0).accepted);
    SendQueue pending;
    pending.Push(PING, 0, 0);
    pending.Stop();
    EXPECT(!pending.WaitPop());
}

void Protocol() {
    Header h{VIDEO_H264, 1, 0x89abcdef, 0x123456};
    std::array<uint8_t,16> wire{0x54,0x53,1,1,1,0,0,0,0x89,0xab,0xcd,0xef,0,0x12,0x34,0x56};
    EXPECT(EncodeHeader(h) == wire);
    EXPECT(DecodeHeader(wire) == h);
    for (int i : {0,1,2,3,4,5,6,7,12}) {
        auto bad = wire;
        bad[i] = 0xff;
        REJECT(DecodeHeader(bad));
    }
    REJECT(DecodeHeader(View(wire).first(15)));
    REJECT(DecodeHeader(Bytes(17)));
    Put32(wire.data()+12, MaxPayload+1);
    REJECT(DecodeHeader(wire));
    REJECT(EncodeHeader({VIDEO_H264,0,0,MaxPayload+1}));
    for (Header f : {Header{VIDEO_H264,0,0xffffffff,MaxPayload}, Header{AUDIO_OPUS,0,0,127},
                     Header{STREAM_CONFIG,0,0,12}, Header{PING,0,0,0}, Header{FORCE_IDR,0,0,0},
                     Header{PONG,0,0,0}, Header{SET_BITRATE,0,0,4}}) {
        EXPECT(DecodeHeader(EncodeHeader(f)) == f);
        if (f.type >= STREAM_CONFIG) {
            auto invalid = EncodeHeader(f);
            invalid[15]++;
            REJECT(DecodeHeader(invalid));
        }
    }
    EXPECT(EncodeHeader({FORCE_IDR,0,0,0})[3] == 0x10);
    EXPECT(EncodeHeader({SET_BITRATE,0,0,4})[3] == 0x12);
    REJECT(EncodeHeader({AUDIO_OPUS,1,0,20}));
    StreamConfigPayload c{1920,1080,60,6000,48000};
    std::array<uint8_t,12> cfg{7,128,4,56,0,60,0x17,0x70,0,0,0xbb,0x80};
    EXPECT(EncodeConfig(c) == cfg);
    EXPECT(DecodeConfig(cfg) == c);
    c.audio_sample_rate = 0;
    EXPECT(DecodeConfig(EncodeConfig(c)) == c);
    REJECT(DecodeConfig(Bytes(11)));
    REJECT(DecodeConfig(Bytes(13)));
}
void Video() {
    ParameterSets cache;
    Bytes idr{0,0,1,0x65,0x88};
    REJECT(cache.Normalize(idr));
    Bytes full{0,0,0,1,0x67,66,0,0,0,1,0x68,4,0,0,0,1,0x65,0x88};
    auto first = cache.Normalize(full);
    EXPECT(first.idr && first.data == full);
    EXPECT(cache.Normalize(idr).data == full);
    EXPECT(cache.Normalize(Bytes{0,0,1,0x68,4,0,0,1,0x65,0x88}).data == full);
    auto delta = cache.Normalize(Bytes{0,0,1,0x41,5,0,0,3,1});
    EXPECT(!delta.idr && delta.data == Bytes{0,0,0,1,0x41,5,0,0,3,1});
    EXPECT(cache.Normalize(Bytes{0,0,0,2,0x65,0x88}).data == full);
    cache.SequenceHeader(Bytes{1,66,0,31,255,225,0,2,0x67,77,1,0,2,0x68,4});
    full[5] = 77;
    EXPECT(cache.Normalize(idr).data == full);
    auto aud = cache.Normalize(Bytes{0,0,1,9,16,0,0,1,0x65,0x88});
    full.insert(full.begin(), {0,0,0,1,9,16});
    EXPECT(aud.data == full);
    REJECT(cache.Normalize(Bytes{0,0,0,9,0x41}));
    REJECT(cache.SequenceHeader(Bytes{1,2,3}));
}
void Mux() {
    EXPECT(ListPlist().find("<string>ListDevices</string>") != std::string::npos);
    auto connect = ConnectPlist(42, 12345);
    EXPECT(connect.find("<string>Connect</string>") != std::string::npos);
    EXPECT(connect.find("<key>DeviceID</key><integer>42</integer>") != std::string::npos);
    EXPECT(connect.find("<key>PortNumber</key><integer>14640</integer>") != std::string::npos);
    EXPECT(ConnectPlist(1, 256).find("<key>PortNumber</key><integer>1</integer>") != std::string::npos);
    auto devices = ParseDevices(R"(<?xml version="1.0"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict><key>DeviceList</key><array>
<dict><key>DeviceID</key><integer>8</integer><key>Properties</key><dict>
<key>ConnectionType</key><string>Network</string><key>SerialNumber</key><string>ignore</string>
</dict></dict>
<dict><key>Properties</key><dict><key>SerialNumber</key><string>A&amp;B</string>
<key>ConnectionType</key><string>USB</string></dict><key>DeviceID</key><integer>123</integer></dict>
<dict><key>Properties</key><dict><key>ConnectionType</key><string>USB</string>
<key>DeviceID</key><integer>456</integer><key>SerialNumber</key><string>C</string></dict></dict>
</array></dict></plist>)");
    EXPECT(devices.size() == 2);
    EXPECT(devices[0].id == 123 && devices[0].serial == "A&B");
    EXPECT(devices[1].id == 456 && devices[1].serial == "C");
    EXPECT(ParseDevices("<plist><dict><key>DeviceList</key><array/></dict></plist>").empty());
    REJECT(ParseDevices("<plist>"));
    REJECT(ParseDevices("<plist><dict/></plist>"));
}
}
int main() {
    if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) return 2;
    int result = 0;
    try {
        OptionsParsing();
        AudioTargets();
        QueueOrdering();
        VideoPressure();
        AudioPressure();
        QueueShutdown();
        Protocol();
        Video();
        Mux();
        std::cout << assertions << " checks passed\n";
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        result = 1;
    }
    CoUninitialize();
    return result;
}
