#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>

#pragma comment(lib, "Ws2_32.lib")

namespace {
using Clock = std::chrono::steady_clock;
using Milliseconds = std::chrono::milliseconds;
constexpr std::string_view wirePrefix = "MCAST/1 ";
constexpr size_t maxDatagram = 1200;

std::runtime_error socketError(const char* operation, int code = WSAGetLastError()) {
    return std::runtime_error(std::string(operation) + " (Winsock " +
                              std::to_string(code) + ")");
}

class Winsock {
public:
    Winsock() {
        WSADATA data{};
        const int error = WSAStartup(MAKEWORD(2, 2), &data);
        if (error != 0) throw socketError("WSAStartup", error);
    }
    ~Winsock() { WSACleanup(); }
    Winsock(const Winsock&) = delete;
    Winsock& operator=(const Winsock&) = delete;
};

class UdpSocket {
public:
    UdpSocket() : handle_(socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP)) {
        if (handle_ == INVALID_SOCKET) throw socketError("socket");
    }
    ~UdpSocket() { closesocket(handle_); }
    UdpSocket(const UdpSocket&) = delete;
    UdpSocket& operator=(const UdpSocket&) = delete;
    operator SOCKET() const { return handle_; }

    template <typename T>
    void option(int level, int name, const T& value, const char* operation) const {
        if (setsockopt(handle_, level, name, reinterpret_cast<const char*>(&value),
                       static_cast<int>(sizeof(value))) == SOCKET_ERROR) {
            throw socketError(operation);
        }
    }

private:
    SOCKET handle_;
};

unsigned long number(std::wstring_view value, unsigned long minimum, unsigned long maximum,
                     const char* label) {
    if (!value.empty() && value.size() <= 8 && value.find_first_not_of(L"0123456789") == value.npos) {
        const auto parsed = std::stoul(std::wstring(value));
        if (parsed >= minimum && parsed <= maximum) return parsed;
    }
    throw std::runtime_error(std::string(label) + " must be in " + std::to_string(minimum) +
                             ".." + std::to_string(maximum));
}

in_addr parseIp(const wchar_t* text, const char* label) {
    in_addr value{};
    if (InetPtonW(AF_INET, text, &value) != 1) {
        throw std::runtime_error(std::string("Invalid IPv4 ") + label);
    }
    return value;
}

sockaddr_in destination(const wchar_t* group, const wchar_t* port) {
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr = parseIp(group, "group address");
    if (!IN_MULTICAST(ntohl(address.sin_addr.s_addr))) {
        throw std::runtime_error("Group must be an IPv4 multicast address (224.0.0.0/4)");
    }
    address.sin_port = htons(static_cast<u_short>(number(port, 1, 65535, "port")));
    return address;
}

bool controlByte(unsigned char value) { return value < 32 || value == 127; }

std::string textArg(const wchar_t* value, size_t maxBytes, const char* label) {
    const int size = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value, -1,
                                        nullptr, 0, nullptr, nullptr);
    if (size <= 1 || static_cast<size_t>(size - 1) > maxBytes) {
        throw std::runtime_error(std::string(label) + " must contain 1.." +
                                 std::to_string(maxBytes) + " UTF-8 bytes");
    }
    std::string result(static_cast<size_t>(size), '\0');
    if (!WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value, -1, result.data(),
                             size, nullptr, nullptr)) throw std::runtime_error("UTF-8 conversion failed");
    result.pop_back();
    if (std::any_of(result.begin(), result.end(), controlByte)) {
        throw std::runtime_error(std::string(label) + " must be a single line of text");
    }
    return result;
}

std::string endpoint(const sockaddr_in& group) {
    std::array<char, INET_ADDRSTRLEN> address{};
    if (!InetNtopA(AF_INET, &group.sin_addr, address.data(), address.size())) {
        throw socketError("InetNtop");
    }
    return std::string(address.data()) + ":" + std::to_string(ntohs(group.sin_port));
}

void server(const sockaddr_in& group, in_addr interfaceAddress, Milliseconds interval,
            unsigned long count, const std::string& message) {
    const UdpSocket socket;
    socket.option(IPPROTO_IP, IP_MULTICAST_TTL, DWORD{1}, "IP_MULTICAST_TTL");
    if (interfaceAddress.s_addr != INADDR_ANY) {
        socket.option(IPPROTO_IP, IP_MULTICAST_IF, interfaceAddress, "IP_MULTICAST_IF");
    }
    std::cout << "SERVER " << endpoint(group) << " | every " << interval.count()
              << " ms | TTL 1 | PID " << GetCurrentProcessId() << '\n';
    const auto start = Clock::now();
    for (unsigned long long sent = 0; count == 0 || sent < count; ++sent) {
        if (sent != 0) std::this_thread::sleep_for(interval);
        const auto text = "#" + std::to_string(sent + 1) + " " + message;
        const auto datagram = std::string(wirePrefix) + text;
        const int bytes = sendto(socket, datagram.data(), static_cast<int>(datagram.size()), 0,
                                 reinterpret_cast<const sockaddr*>(&group), sizeof(group));
        if (bytes == SOCKET_ERROR) throw socketError("sendto");
        if (bytes != static_cast<int>(datagram.size())) {
            throw std::runtime_error("The UDP datagram was not sent in full");
        }
        const auto elapsed = std::chrono::duration_cast<Milliseconds>(Clock::now() - start);
        std::cout << "SEND +" << elapsed.count() << " ms " << text << '\n';
    }
    std::cout << "DONE: " << count << " sent\n";
}

void client(const sockaddr_in& group, in_addr interfaceAddress, const std::string& label,
            unsigned long count, DWORD timeout) {
    const UdpSocket socket;
    socket.option(SOL_SOCKET, SO_REUSEADDR, BOOL{TRUE}, "SO_REUSEADDR");
    socket.option(SOL_SOCKET, SO_RCVTIMEO, timeout, "SO_RCVTIMEO");
    socket.option(IPPROTO_IP, IP_MULTICAST_LOOP, DWORD{1}, "IP_MULTICAST_LOOP");

    sockaddr_in local{};
    local.sin_family = AF_INET;
    local.sin_addr.s_addr = INADDR_ANY;
    local.sin_port = group.sin_port;
    if (bind(socket, reinterpret_cast<const sockaddr*>(&local), sizeof(local)) == SOCKET_ERROR) {
        throw socketError("bind");
    }
    const ip_mreq membership{group.sin_addr, interfaceAddress};
    socket.option(IPPROTO_IP, IP_ADD_MEMBERSHIP, membership, "IP_ADD_MEMBERSHIP");
    std::cout << "JOIN " << label << " | " << endpoint(group) << " | PID "
              << GetCurrentProcessId() << '\n';
    std::array<char, maxDatagram> packet{};
    unsigned long long received = 0;
    while (count == 0 || received < count) {
        const int bytes = recv(socket, packet.data(), static_cast<int>(packet.size()), 0);
        if (bytes == SOCKET_ERROR) {
            const int error = WSAGetLastError();
            if (error == WSAEMSGSIZE) continue;
            if (error == WSAETIMEDOUT) {
                throw std::runtime_error("Receive timeout after " + std::to_string(received) +
                                         (count == 0 ? "" : "/" + std::to_string(count)) + " messages");
            }
            throw socketError("recv", error);
        }
        const std::string_view data(packet.data(), static_cast<size_t>(bytes));
        if (data.size() <= wirePrefix.size() || data.substr(0, wirePrefix.size()) != wirePrefix) continue;
        std::string text(data.substr(wirePrefix.size()));
        std::replace_if(text.begin(), text.end(), controlByte, '?');
        std::cout << "RECV " << label << " " << text << '\n';
        ++received;
    }
    socket.option(IPPROTO_IP, IP_DROP_MEMBERSHIP, membership, "IP_DROP_MEMBERSHIP");
    std::cout << "DONE: " << received << " received\n";
}

void usage() {
    std::cout << "Usage:\n"
              << "  multicast.exe server GROUP PORT INTERVAL_MS COUNT [TEXT] [INTERFACE_IP]\n"
              << "  multicast.exe client GROUP PORT LABEL COUNT [TIMEOUT_MS] [INTERFACE_IP]\n"
              << "  COUNT=0 runs continuously. Client TIMEOUT_MS=0 waits indefinitely.\n";
}
}  // namespace

int wmain(int argc, wchar_t** argv) {
    SetConsoleOutputCP(CP_UTF8);
    std::cout << std::unitbuf;
    if (argc == 2 && std::wstring_view(argv[1]) == L"--help") {
        usage();
        return 0;
    }
    const std::wstring_view mode = argc > 1 ? argv[1] : L"";
    if (argc < 6 || argc > 8 || (mode != L"server" && mode != L"client")) {
        usage();
        return 1;
    }
    try {
        const Winsock winsock;
        const auto group = destination(argv[2], argv[3]);
        const auto count = number(argv[5], 0, 1000000, "count");
        const auto interfaceAddress = argc == 8 ? parseIp(argv[7], "interface address") : in_addr{};
        if (mode == L"server") {
            const auto interval = Milliseconds(number(argv[4], 50, 3600000, "interval-ms"));
            const auto message = argc >= 7 ? textArg(argv[6], 1000, "message") : u8"Сервер обновлён";
            server(group, interfaceAddress, interval, count, message);
        } else {
            const auto label = textArg(argv[4], 40, "label");
            const DWORD timeout = argc >= 7 ? number(argv[6], 0, 3600000, "timeout-ms")
                                            : (count == 0 ? 0 : 15000);
            client(group, interfaceAddress, label, count, timeout);
        }
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "Error: " << error.what() << '\n';
        return 1;
    }
}
