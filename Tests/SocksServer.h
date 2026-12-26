#ifndef TGCALLS_TESTS_SOCKS_SERVER_H
#define TGCALLS_TESTS_SOCKS_SERVER_H

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

// Local servers for the tests of a call's proxy: one blocking thread per connection, on 127.0.0.1.
class LocalServer {
public:
    using Bytes = std::vector<uint8_t>;

    LocalServer() {
        signal(SIGPIPE, SIG_IGN);
        _listener = socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in address = local(0);
        bind(_listener, reinterpret_cast<sockaddr *>(&address), sizeof(address));
        socklen_t size = sizeof(address);
        getsockname(_listener, reinterpret_cast<sockaddr *>(&address), &size);
        port = ntohs(address.sin_port);
        listen(_listener, 64);
    }

    virtual ~LocalServer() { stop(); }

    uint16_t port = 0;
    std::atomic<int> connections{0};

protected:
    virtual void serve(int client) = 0;

    void start() {
        _accepting = std::thread([this] {
            while (!_isStopped) {
                if (!canRead(_listener, 20)) {
                    continue;
                }
                const int client = accept(_listener, nullptr, nullptr);
                if (client < 0) {
                    continue;
                }
                const int one = 1;
                setsockopt(client, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
                connections++;
                std::lock_guard<std::mutex> lock(_mutex);
                _serving.emplace_back([this, client] {
                    serve(client);
                    close(client);
                });
            }
        });
    }

    void stop() {
        if (_listener < 0) {
            return;
        }
        _isStopped = true;
        if (_accepting.joinable()) {
            _accepting.join();
        }
        for (auto &thread : _serving) {
            thread.join();
        }
        close(_listener);
        _listener = -1;
    }

    bool isStopped() const { return _isStopped; }

    static sockaddr_in local(uint16_t port) {
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_port = htons(port);
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        return address;
    }

    static bool canRead(int client, int milliseconds) {
        pollfd wanted{client, POLLIN, 0};
        return poll(&wanted, 1, milliseconds) > 0;
    }

    bool read(int client, uint8_t *bytes, size_t count) {
        while (count > 0) {
            if (_isStopped) {
                return false;
            }
            if (!canRead(client, 20)) {
                continue;
            }
            const auto received = recv(client, bytes, count, 0);
            if (received <= 0) {
                return false;
            }
            bytes += received;
            count -= static_cast<size_t>(received);
        }
        return true;
    }

    bool read(int client, Bytes &bytes, size_t count) {
        bytes.resize(count);
        return read(client, bytes.data(), count);
    }

    static bool write(int client, const uint8_t *bytes, size_t count) {
        while (count > 0) {
            const auto sent = send(client, bytes, count, 0);
            if (sent <= 0) {
                return false;
            }
            bytes += sent;
            count -= static_cast<size_t>(sent);
        }
        return true;
    }

    std::mutex _mutex;

private:
    int _listener = -1;
    std::atomic<bool> _isStopped{false};
    std::thread _accepting;
    std::vector<std::thread> _serving;
};

// Speaks SOCKS5 (RFC 1928, RFC 1929) and leads every connection to one local port, whatever address is asked for.
class SocksServer final : public LocalServer {
public:
    enum class Moment { Never, Greeting, Login, Request };

    struct Behaviour {
        std::string login;
        std::string password;
        uint8_t reply = 0;
        // The address in the reply, with its type in front.
        Bytes bound{1, 0, 0, 0, 0};
        // Answers instead of everything else, one per request of the client.
        std::vector<Bytes> answers;
        bool sendsSingleBytes = false;
        Moment closesAt = Moment::Never;
        Moment hangsAt = Moment::Never;
    };

    SocksServer(uint16_t target, Behaviour behaviour) : _target(target), _behaviour(std::move(behaviour)) { start(); }
    explicit SocksServer(uint16_t target) : SocksServer(target, Behaviour()) {}
    ~SocksServer() override { stop(); }

    // The addresses asked for: "1 203.0.113.5:599", with the type of the address in front.
    std::vector<std::string> asked() {
        std::lock_guard<std::mutex> lock(_mutex);
        return _asked;
    }

    std::vector<Bytes> greetings() {
        std::lock_guard<std::mutex> lock(_mutex);
        return _greetings;
    }

private:
    bool pass(int client, Moment moment) {
        while (_behaviour.hangsAt == moment && !isStopped()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return _behaviour.closesAt != moment;
    }

    bool answer(int client, Bytes bytes, size_t number) {
        if (!_behaviour.answers.empty()) {
            if (number >= _behaviour.answers.size()) {
                return false;
            }
            bytes = _behaviour.answers[number];
        }
        if (!_behaviour.sendsSingleBytes) {
            return write(client, bytes.data(), bytes.size());
        }
        for (const auto byte : bytes) {
            if (!write(client, &byte, 1)) {
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        return true;
    }

    void serve(int client) override {
        Bytes head, methods, login, password, address, port;
        size_t number = 0;
        if (!read(client, head, 2) || !read(client, methods, head[1])) {
            return;
        }
        {
            std::lock_guard<std::mutex> lock(_mutex);
            _greetings.push_back(methods);
        }
        if (!pass(client, Moment::Greeting)) {
            return;
        }
        const uint8_t method = _behaviour.login.empty() ? 0 : 2;
        const bool isOffered = std::find(methods.begin(), methods.end(), method) != methods.end();
        if (!answer(client, {5, isOffered ? method : uint8_t(255)}, number++) || !isOffered) {
            return;
        }
        if (method == 2) {
            if (!read(client, head, 2) || !read(client, login, head[1]) || !read(client, head, 1) || !read(client, password, head[0]) || !pass(client, Moment::Login)) {
                return;
            }
            const bool isRight = std::string(login.begin(), login.end()) == _behaviour.login && std::string(password.begin(), password.end()) == _behaviour.password;
            if (!answer(client, {1, uint8_t(isRight ? 0 : 1)}, number++) || !isRight) {
                return;
            }
        }
        if (!read(client, head, 4)) {
            return;
        }
        const uint8_t type = head[3];
        uint8_t size = type == 1 ? 4 : 16;
        if ((type == 3 && !read(client, &size, 1)) || !read(client, address, size) || !read(client, port, 2)) {
            return;
        }
        char text[INET6_ADDRSTRLEN] = {};
        if (type != 3) {
            inet_ntop(type == 1 ? AF_INET : AF_INET6, address.data(), text, sizeof(text));
        }
        {
            std::lock_guard<std::mutex> lock(_mutex);
            _asked.push_back(std::to_string(type) + " " + (type == 3 ? std::string(address.begin(), address.end()) : std::string(text)) + ":" + std::to_string(port[0] * 256 + port[1]));
        }
        if (!pass(client, Moment::Request)) {
            return;
        }
        Bytes reply{5, _behaviour.reply, 0};
        reply.insert(reply.end(), _behaviour.bound.begin(), _behaviour.bound.end());
        reply.insert(reply.end(), {0, 0});
        if (!answer(client, reply, number++) || _behaviour.reply != 0) {
            return;
        }
        const int target = socket(AF_INET, SOCK_STREAM, 0);
        const auto local = LocalServer::local(_target);
        if (::connect(target, reinterpret_cast<const sockaddr *>(&local), sizeof(local)) == 0) {
            const int one = 1;
            setsockopt(target, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
            carry(client, target);
        }
        close(target);
    }

    void carry(int client, int target) {
        std::vector<uint8_t> bytes(65536);
        while (!isStopped()) {
            pollfd wanted[2] = {{client, POLLIN, 0}, {target, POLLIN, 0}};
            if (poll(wanted, 2, 20) <= 0) {
                continue;
            }
            for (int side = 0; side < 2; side++) {
                if (wanted[side].revents == 0) {
                    continue;
                }
                const auto count = recv(side == 0 ? client : target, bytes.data(), bytes.size(), 0);
                if (count <= 0 || !write(side == 0 ? target : client, bytes.data(), static_cast<size_t>(count))) {
                    return;
                }
            }
        }
    }

    const uint16_t _target;
    const Behaviour _behaviour;
    std::vector<std::string> _asked;
    std::vector<Bytes> _greetings;
};

#endif
