#include <winsock2.h>
#include <ws2tcpip.h>
#include "common.h"
#include "usbmux.h"
#include <msxml6.h>
#include <algorithm>
#include <charconv>

namespace ts {
namespace {
constexpr uint16_t daemonPort = 27015;
constexpr char daemonHost[] = "127.0.0.1";

[[noreturn]] void SocketError(const char* operation, int error = WSAGetLastError()) {
    throw std::runtime_error(std::string(operation) + " (Winsock " + std::to_string(error) + ")");
}
struct Winsock {
    Winsock() {
        WSADATA data;
        if (int e = WSAStartup(MAKEWORD(2,2), &data)) SocketError("WSAStartup", e);
    }
    ~Winsock() { WSACleanup(); }
};
void Transfer(SOCKET s, char* data, size_t len, bool writing) {
    while (len) {
        int n = writing ? send(s, data, int(len), 0) : recv(s, data, int(len), 0);
        if (n == SOCKET_ERROR) SocketError(writing ? "send" : "recv");
        if (!n) throw std::runtime_error("Peer disconnected");
        data += n;
        len -= size_t(n);
    }
}
void Write(SOCKET s, const void* data, size_t len) {
    Transfer(s, const_cast<char*>(static_cast<const char*>(data)), len, true);
}
void Read(SOCKET s, void* data, size_t len) {
    Transfer(s, static_cast<char*>(data), len, false);
}

std::string Plist(std::string body) {
    return "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
        "<plist version=\"1.0\"><dict><key>ClientVersionString</key><string>TS6USBStream/1</string>"
        "<key>ProgName</key><string>ts6usb-sender</string><key>kLibUSBMuxVersion</key><integer>3</integer>"
        "<key>MessageType</key>" + body + "</dict></plist>";
}
// usbmuxd's envelope uses host (little-endian x64) words, unlike the TSUSB tunnel.
std::string Request(SOCKET s, const std::string& xml) {
    struct Envelope { uint32_t length, version, message, tag; };
    static_assert(sizeof(Envelope) == 16);
    Envelope h{uint32_t(xml.size()+16), 1, 8, 1};
    Write(s, &h, sizeof h);
    Write(s, xml.data(), xml.size());
    Read(s, &h, sizeof h);
    if (h.length <= 16 || h.length > MaxPayload || h.tag != 1 || h.version != 1 || h.message != 8)
        throw std::runtime_error("Invalid usbmuxd response");
    std::string result(h.length - 16, '\0');
    Read(s, result.data(), result.size());
    return result;
}

struct BStr {
    BSTR value = nullptr;
    explicit BStr(const wchar_t* s = nullptr) : value(SysAllocString(s)) {}
    ~BStr() { SysFreeString(value); }
    BStr(const BStr&) = delete;
};
ComPtr<IXMLDOMDocument2> Document(std::string xml) {
    // Apple's plist includes an external DTD. Discard it and keep MSXML6's DTD ban.
    auto pos = xml.find("<!DOCTYPE plist");
    if (pos != std::string::npos) {
        auto end = xml.find('>', pos);
        if (end == std::string::npos) throw std::runtime_error("Malformed plist DOCTYPE");
        xml.erase(pos, end-pos+1);
    }
    std::wstring wide(xml.size(), L'\0');
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, xml.data(), int(xml.size()),
                                wide.data(), int(wide.size()));
    if (!n || xml.find('\0') != std::string::npos) throw std::runtime_error("Invalid plist text");
    wide.resize(n);
    ComPtr<IXMLDOMDocument2> doc;
    HR(CoCreateInstance(__uuidof(DOMDocument60), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&doc)));
    HR(doc->put_async(VARIANT_FALSE));
    HR(doc->put_validateOnParse(VARIANT_FALSE));
    HR(doc->put_resolveExternals(VARIANT_FALSE));
    VARIANT_BOOL ok{};
    HR(doc->loadXML(BStr(wide.c_str()).value, &ok));
    if (!ok) throw std::runtime_error("Malformed usbmuxd plist");
    return doc;
}
ComPtr<IXMLDOMNode> Select(IXMLDOMNode* root, const wchar_t* path) {
    ComPtr<IXMLDOMNode> result;
    HR(root->selectSingleNode(BStr(path).value, &result));
    return result;
}
std::string Value(IXMLDOMNode* node, const wchar_t* query) {
    auto field = Select(node, query);
    if (!field) return {};
    BStr b;
    HR(field->get_text(&b.value));
    std::string result(SysStringLen(b.value)*3, '\0');
    result.resize(WideCharToMultiByte(CP_UTF8, 0, b.value, int(SysStringLen(b.value)),
                                     result.data(), int(result.size()), nullptr, nullptr));
    return result;
}
uint32_t Number(const std::string& s) {
    uint32_t v{};
    auto end = s.data() + s.size();
    auto [p, ec] = std::from_chars(s.data(), end, v);
    if (ec != std::errc{} || p != end) throw std::runtime_error("Invalid usbmuxd integer");
    return v;
}
void Option(SOCKET s, int level, int option, int value) {
    if (setsockopt(s, level, option, reinterpret_cast<char*>(&value), sizeof value))
        SocketError("setsockopt");
}
} // namespace

std::string ListPlist() { return Plist("<string>ListDevices</string>"); }
std::string ConnectPlist(uint32_t id, uint16_t port) {
    return Plist("<string>Connect</string><key>DeviceID</key><integer>" + std::to_string(id) +
        "</integer><key>PortNumber</key><integer>" + std::to_string(htons(port)) + "</integer>");
}
std::vector<Device> ParseDevices(const std::string& xml) {
    auto doc = Document(xml);
    auto array = Select(doc.Get(), L"/plist/dict/key[.='DeviceList']/following-sibling::*[1][self::array]");
    if (!array) throw std::runtime_error("usbmuxd did not return DeviceList");
    ComPtr<IXMLDOMNodeList> items;
    HR(array->selectNodes(BStr(L"dict").value, &items));
    std::vector<Device> devices;
    ComPtr<IXMLDOMNode> item;
    while (items->nextNode(item.ReleaseAndGetAddressOf()) == S_OK) {
        auto props = Select(item.Get(), L"key[.='Properties']/following-sibling::*[1][self::dict]");
        if (!props || Value(props.Get(), L"key[.='ConnectionType']/following-sibling::*[1]") != "USB") continue;
        auto serial = Value(props.Get(), L"key[.='SerialNumber']/following-sibling::*[1]");
        auto id = Value(item.Get(), L"key[.='DeviceID']/following-sibling::*[1]");
        if (id.empty()) id = Value(props.Get(), L"key[.='DeviceID']/following-sibling::*[1]");
        if (!serial.empty() && !id.empty()) devices.push_back({Number(id), serial});
    }
    return devices;
}

Connection::Connection(const std::string& host, uint16_t port) : socket_(INVALID_SOCKET) {
    static Winsock runtime;
    addrinfo hints{}, *list = nullptr;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    if (int e = getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &list))
        SocketError("getaddrinfo", e);
    std::unique_ptr<addrinfo, decltype(&freeaddrinfo)> guard(list, freeaddrinfo);
    for (auto a = list; a; a = a->ai_next) {
        SOCKET s = socket(a->ai_family, SOCK_STREAM, IPPROTO_TCP);
        if (s == INVALID_SOCKET) continue;
        u_long nonblocking = 1;
        bool connected = false;
        if (!ioctlsocket(s, FIONBIO, &nonblocking)) {
            connected = connect(s, a->ai_addr, int(a->ai_addrlen)) == 0;
            if (!connected && WSAGetLastError() == WSAEWOULDBLOCK) {
                WSAPOLLFD fd{s, POLLWRNORM, 0};
                connected = WSAPoll(&fd, 1, 2000) > 0 && (fd.revents & POLLWRNORM)
                            && !(fd.revents & (POLLERR | POLLHUP | POLLNVAL));
            }
        }
        nonblocking = 0;
        if (!connected || ioctlsocket(s, FIONBIO, &nonblocking)) { closesocket(s); continue; }
        try {
            Option(s, IPPROTO_TCP, TCP_NODELAY, 1);
            Option(s, SOL_SOCKET, SO_SNDBUF, 256*1024);
            Option(s, SOL_SOCKET, SO_RCVBUF, 64*1024);
            Option(s, SOL_SOCKET, SO_SNDTIMEO, 3000);
            Option(s, SOL_SOCKET, SO_RCVTIMEO, 0);
        } catch (...) { closesocket(s); throw; }
        socket_ = s;
        return;
    }
    throw std::runtime_error("Cannot connect to " + host + ":" + std::to_string(port));
}
Connection::~Connection() { closesocket(socket_); }
void Connection::Shutdown() noexcept { shutdown(socket_, SD_BOTH); }

std::vector<Device> ListDevices() {
    Connection c(daemonHost, daemonPort);
    // ListDevices uses its own socket. Connect switches a new socket into raw mode.
    Option(c.socket_, SOL_SOCKET, SO_RCVTIMEO, 3000);
    return ParseDevices(Request(c.socket_, ListPlist()));
}
std::unique_ptr<Connection> Connection::Usb(const std::string& serial, uint16_t port) {
    for (auto& d : ListDevices()) {
        if (!serial.empty() && d.serial != serial) continue;
        auto c = std::make_unique<Connection>(daemonHost, daemonPort);
        Option(c->socket_, SOL_SOCKET, SO_RCVTIMEO, 5000);
        auto doc = Document(Request(c->socket_, ConnectPlist(d.id, port)));
        auto code = Number(Value(doc.Get(), L"/plist/dict/key[.='Number']/following-sibling::*[1]"));
        if (code) throw std::runtime_error("usbmuxd Connect result " + std::to_string(code));
        Option(c->socket_, SOL_SOCKET, SO_RCVTIMEO, 0);
        return c;
    }
    throw std::runtime_error("No matching USB iOS device");
}
void Connection::SendFrame(Type type, uint8_t flags, uint32_t timestamp, View payload) {
    if (payload.size() > MaxPayload) throw std::length_error("TSUSB payload too large");
    auto header = EncodeHeader({type, flags, timestamp, uint32_t(payload.size())});
    std::lock_guard lock(send_);
    Write(socket_, header.data(), header.size());
    Write(socket_, payload.data(), payload.size());
}
Frame Connection::RecvFrame() {
    std::lock_guard lock(recv_);
    std::array<uint8_t,16> raw{};
    Read(socket_, raw.data(), raw.size());
    Frame f{DecodeHeader(raw), {}};
    f.payload.resize(f.header.payload_len);
    Read(socket_, f.payload.data(), f.payload.size());
    return f;
}
} // namespace ts
