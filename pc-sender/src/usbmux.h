#pragma once
#include "protocol.h"
#include <memory>
#include <mutex>
#include <string>

namespace ts {
struct Device { uint32_t id; std::string serial; };
std::string ListPlist();
std::string ConnectPlist(uint32_t id, uint16_t port);
std::vector<Device> ParseDevices(const std::string& xml);
std::vector<Device> ListDevices();

struct Frame { Header header; Bytes payload; };
// Socket lifetime extends past the reader thread. Shutdown interrupts blocking I/O.
class Connection {
    friend std::vector<Device> ListDevices();
    uintptr_t socket_;
    std::mutex send_, recv_;
public:
    Connection(const std::string& host, uint16_t port);
    ~Connection();
    static std::unique_ptr<Connection> Usb(const std::string& serial, uint16_t port);
    void SendFrame(Type type, uint8_t flags, uint32_t timestamp, View payload = {});
    Frame RecvFrame();
    void Shutdown() noexcept;
};
} // namespace ts
