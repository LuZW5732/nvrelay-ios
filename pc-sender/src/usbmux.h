#pragma once
#include "protocol.h"
#include <atomic>
#include <memory>
#include <mutex>
#include <string>

namespace ts {
struct Device { uint32_t id; std::string serial; };
std::string ListPlist();
std::string ConnectPlist(uint32_t id, uint16_t port);
std::vector<Device> ParseDevices(const std::string& xml);
std::vector<Device> ListDevices(const std::atomic_bool* stop = nullptr);

struct Frame { Header header; Bytes payload; };
// Socket lifetime extends past the reader thread. Shutdown interrupts blocking I/O.
class Connection {
    friend std::vector<Device> ListDevices(const std::atomic_bool*);
    uintptr_t socket_;
    const std::atomic_bool* stop_; // Caller owns the flag through connection destruction.
    std::atomic_bool shutdown_{};
    std::mutex send_, recv_;
public:
    Connection(const std::string& host, uint16_t port, const std::atomic_bool* stop = nullptr);
    ~Connection();
    static std::unique_ptr<Connection> Usb(const std::string& serial, uint16_t port, const std::atomic_bool* stop = nullptr);
    void SendFrame(Type type, uint8_t flags, uint32_t timestamp, View payload = {});
    Frame RecvFrame();
    void Shutdown() noexcept;
};
} // namespace ts
