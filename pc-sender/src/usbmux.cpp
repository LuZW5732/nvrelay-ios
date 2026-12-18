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
struct Cancellation {
    const std::atomic_bool* stop;
    const std::atomic_bool* closed = nullptr;
    void Check() const {
        if ((stop && *stop) || (closed && *closed)) SocketError("Cancelled", WSA_OPERATION_ABORTED);
    }
};

// Only poll on backpressure or pending input. A stopped session can interrupt
// a partial plist, a full send buffer or a silent control channel.
bool Ready(SOCKET s, SHORT events, int timeout, Cancellation cancel) {
    WSAPOLLFD fd{s, events, 0};
    while (timeout != 0) {
        cancel.Check();
        int slice = timeout < 0 ? 40 : std::min(timeout, 40);
        int result = WSAPoll(&fd, 1, slice);
        if (result == SOCKET_ERROR) SocketError("WSAPoll");
        if (result) return (fd.revents & events) != 0;
        if (timeout > 0) timeout -= slice;
    }
    return false;
}
struct Transport {
    SOCKET socket;
    Cancellation cancel;
    void Transfer(char* data, size_t len, bool writing, int timeout) const {
        while (len) {
            cancel.Check();
            int n = writing ? send(socket, data, int(len), 0) : recv(socket, data, int(len), 0);
            if (n == SOCKET_ERROR) {
                if (WSAGetLastError() != WSAEWOULDBLOCK) SocketError(writing ? "send" : "recv");
                if (!Ready(socket, writing ? POLLWRNORM : POLLRDNORM, timeout, cancel))
                    throw std::runtime_error("Socket timed out or disconnected");
                continue;
            }
            if (!n) throw std::runtime_error("Peer disconnected");
            data += n;
            len -= size_t(n);
        }
    }
    void Write(const void* data, size_t len) const {
        Transfer(const_cast<char*>(static_cast<const char*>(data)), len, true, 3000);
    }
    void Read(void* data, size_t len, int timeout = -1) const {
        Transfer(static_cast<char*>(data), len, false, timeout);
    }
};

std::string Plist(std::string body) {
    return "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
        "<plist version=\"1.0\"><dict><key>ClientVersionString</key><string>TS6USBStream/1</string>"
        "<key>ProgName</key><string>ts6usb-sender</string><key>kLibUSBMuxVersion</key><integer>3</integer>"
        "<key>MessageType</key>" + body + "</dict></plist>";
}
// usbmuxd's envelope uses host (little-endian x64) words, unlike the TSUSB tunnel.
std::string Request(Transport io, const std::string& xml, int timeout) {
    struct Envelope { uint32_t length, version, message, tag; };
    static_assert(sizeof(Envelope) == 16);
    Envelope h{uint32_t(xml.size()+16), 1, 8, 1};
    io.Write(&h, sizeof h);
    io.Write(xml.data(), xml.size());
    io.Read(&h, sizeof h, timeout);
    if (h.length <= 16 || h.length > MaxPayload || h.tag != 1 || h.version != 1 || h.message != 8)
        throw std::runtime_error("Invalid usbmuxd response");
    std::string result(h.length - 16, '\0');
    io.Read(result.data(), result.size(), timeout);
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

Connection::Connection(const std::string& host, uint16_t port, const std::atomic_bool* stop)
    : socket_(INVALID_SOCKET), stop_(stop) {
    static Winsock runtime;
    Cancellation cancel{stop};
    cancel.Check();
    std::wstring address(host.size(), L'\0');
    int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, host.data(), int(host.size()),
                                     address.data(), int(address.size()));
    if (!length) throw std::invalid_argument("Invalid TCP host");
    address.resize(length);
    ADDRINFOEXW hints{}, *list = nullptr;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    OVERLAPPED request{};
    request.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!request.hEvent) throw std::runtime_error("Cannot create DNS event");
    HANDLE lookup{};
    auto service = std::to_wstring(port);
    int error = GetAddrInfoExW(address.c_str(), service.c_str(), NS_ALL, nullptr, &hints,
                               &list, nullptr, &request, nullptr, &lookup);
    if (error == WSA_IO_PENDING) {
        while (WaitForSingleObject(request.hEvent, 40) == WAIT_TIMEOUT) {
            if (stop && *stop) {
                GetAddrInfoExCancel(&lookup);
                // The resolver owns references to request and list until completion.
                WaitForSingleObject(request.hEvent, INFINITE);
                break;
            }
        }
        error = GetAddrInfoExOverlappedResult(&request);
    }
    CloseHandle(request.hEvent);
    std::unique_ptr<ADDRINFOEXW, decltype(&FreeAddrInfoExW)> guard(list, FreeAddrInfoExW);
    if (error) SocketError("getaddrinfo", error);
    for (auto a = list; a; a = a->ai_next) {
        cancel.Check();
        SOCKET s = socket(a->ai_family, SOCK_STREAM, IPPROTO_TCP);
        if (s == INVALID_SOCKET) continue;
        try {
            u_long nonblocking = 1;
            if (ioctlsocket(s, FIONBIO, &nonblocking)) SocketError("ioctlsocket");
            if (connect(s, a->ai_addr, int(a->ai_addrlen))) {
                int failure = 0, size = sizeof failure;
                if (WSAGetLastError() != WSAEWOULDBLOCK || !Ready(s, POLLWRNORM, 2000, cancel) ||
                    getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&failure), &size) || failure) {
                    closesocket(s);
                    continue;
                }
            }
            Option(s, IPPROTO_TCP, TCP_NODELAY, 1);
            Option(s, SOL_SOCKET, SO_SNDBUF, 256*1024);
            Option(s, SOL_SOCKET, SO_RCVBUF, 64*1024);
        } catch (...) { closesocket(s); throw; }
        socket_ = s;
        return;
    }
    throw std::runtime_error("Cannot connect to " + host + ":" + std::to_string(port));
}
Connection::~Connection() { closesocket(socket_); }
void Connection::Shutdown() noexcept { shutdown_ = true; shutdown(socket_, SD_BOTH); }

std::vector<Device> ListDevices(const std::atomic_bool* stop) {
    Connection c(daemonHost, daemonPort, stop);
    // ListDevices uses its own socket. Connect switches a new socket into raw mode.
    return ParseDevices(Request({c.socket_, {stop}}, ListPlist(), 3000));
}
std::unique_ptr<Connection> Connection::Usb(const std::string& serial, uint16_t port,
                                             const std::atomic_bool* stop) {
    for (auto& d : ListDevices(stop)) {
        if (!serial.empty() && d.serial != serial) continue;
        auto c = std::make_unique<Connection>(daemonHost, daemonPort, stop);
        auto doc = Document(Request({c->socket_, {stop}}, ConnectPlist(d.id, port), 5000));
        auto code = Number(Value(doc.Get(), L"/plist/dict/key[.='Number']/following-sibling::*[1]"));
        if (code) throw std::runtime_error("usbmuxd Connect result " + std::to_string(code));
        return c;
    }
    throw std::runtime_error("No matching USB iOS device");
}
void Connection::SendFrame(Type type, uint8_t flags, uint32_t timestamp, View payload) {
    if (payload.size() > MaxPayload) throw std::length_error("TSUSB payload too large");
    auto header = EncodeHeader({type, flags, timestamp, uint32_t(payload.size())});
    std::lock_guard lock(send_);
    Transport io{socket_, {stop_, &shutdown_}};
    io.Write(header.data(), header.size());
    io.Write(payload.data(), payload.size());
}
Frame Connection::RecvFrame() {
    std::lock_guard lock(recv_);
    Transport io{socket_, {stop_, &shutdown_}};
    std::array<uint8_t,16> raw{};
    io.Read(raw.data(), raw.size());
    Frame f{DecodeHeader(raw), {}};
    f.payload.resize(f.header.payload_len);
    io.Read(f.payload.data(), f.payload.size());
    return f;
}
} // namespace ts
