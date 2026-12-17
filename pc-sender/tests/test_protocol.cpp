#include "encoder_mf.h"
#include "usbmux.h"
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
