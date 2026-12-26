#ifndef TGCALLS_PROXY_SOCKET_FACTORY_H
#define TGCALLS_PROXY_SOCKET_FACTORY_H

#include "Instance.h"

#include <array>
#include <cerrno>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#if defined(WEBRTC_MAC)
#include <csignal>
#endif

#include "absl/functional/any_invocable.h"
#include "api/async_dns_resolver.h"
#include "api/task_queue/pending_task_safety_flag.h"
#include "api/task_queue/task_queue_base.h"
#include "api/units/time_delta.h"
#include "p2p/base/basic_packet_socket_factory.h"
#include "p2p/base/port_allocator.h"
#include "rtc_base/async_dns_resolver.h"
#include "rtc_base/logging.h"
#include "rtc_base/socket.h"
#include "rtc_base/socket_address.h"
#include "rtc_base/socket_factory.h"

// A call with a SOCKS5 proxy (Descriptor::proxy) reaches its relays through these classes only: TCP connections go
// through the proxy, and nothing else (UDP, a listening socket, a DNS lookup of a relay or of the other side) exists.
// A proxy that refuses or does not answer closes the connection; there is no way back to a direct one.
//
// Header-only, so that every build of tgcalls gets it without a change of its source list.

namespace tgcalls {

// One TCP connection through the proxy (RFC 1928, RFC 1929). Until the proxy has connected to the relay the socket
// stays CS_CONNECTING; afterwards it passes everything on unchanged. Lives on the network thread.
class ProxySocket final : public webrtc::Socket {
public:
    static constexpr webrtc::TimeDelta kTimeLimit = webrtc::TimeDelta::Seconds(10);

    ProxySocket(webrtc::SocketFactory *socketFactory, std::shared_ptr<const Proxy> proxy) :
    _socketFactory(socketFactory),
    _proxy(std::move(proxy)) {
    }

    // The system picks the way to the proxy, which may be on this device, so the address of a network is not bound.
    // It is only remembered: the ports check that their socket belongs to the network they were made for.
    int Bind(const webrtc::SocketAddress &address) override {
        _localAddress = address;
        return 0;
    }

    int Connect(const webrtc::SocketAddress &address) override {
        if (_step != Step::Idle) {
            return refuse(EALREADY);
        }
        const auto &host = address.hostname();
        const bool isNamed = address.family() == AF_UNSPEC;
        if (address.port() == 0 || (isNamed && (host.empty() || host.size() > 255)) || _proxy->host.empty() || _proxy->port == 0
            || _proxy->login.size() > 255 || _proxy->password.size() > 255) {
            _step = Step::Closed;
            return refuse(EINVAL);
        }
#if defined(WEBRTC_MAC)
        // Writing to a connection the proxy has closed must fail instead of ending the program.
        sigset_t signals;
        sigemptyset(&signals);
        sigaddset(&signals, SIGPIPE);
        pthread_sigmask(SIG_BLOCK, &signals, nullptr);
#endif
        _remoteAddress = address;
        _step = Step::Reaching;
        webrtc::TaskQueueBase::Current()->PostDelayedTask(webrtc::SafeTask(_safety.flag(), [this] {
            if (isUnderWay()) {
                fail(ETIMEDOUT, "no answer in time");
            }
        }), kTimeLimit);

        const webrtc::SocketAddress proxyAddress(_proxy->host, _proxy->port);
        if (!proxyAddress.IsUnresolvedIP()) {
            return reach(proxyAddress) ? 0 : -1;
        }
        _resolver = std::make_unique<webrtc::AsyncDnsResolver>();
        _resolver->Start(proxyAddress, [this] {
            webrtc::SocketAddress resolved;
            const auto &result = _resolver->result();
            if (!isUnderWay()) {
                return;
            }
            if (result.GetError() != 0 || !(result.GetResolvedAddress(AF_INET, &resolved) || result.GetResolvedAddress(AF_INET6, &resolved))) {
                fail(EHOSTUNREACH, "its address was not found");
            } else if (!reach(resolved)) {
                NotifyCloseEvent(this, _error);
            }
        });
        return 0;
    }

    int Send(const void *data, size_t size) override {
        if (_step != Step::Open) {
            return refuse(isUnderWay() ? EWOULDBLOCK : ENOTCONN);
        }
        return passed(_socket->Send(data, size));
    }

    int Recv(void *data, size_t size, int64_t *timestamp) override {
        if (_step != Step::Open) {
            return refuse(isUnderWay() ? EWOULDBLOCK : ENOTCONN);
        }
        return passed(_socket->Recv(data, size, timestamp));
    }

    int SendTo(const void *, size_t, const webrtc::SocketAddress &) override { return refuse(ENOTCONN); }
    using webrtc::Socket::RecvFrom;
    int RecvFrom(void *, size_t, webrtc::SocketAddress *, int64_t *) override { return refuse(ENOTCONN); }
    int Listen(int) override { return refuse(EACCES); }
    webrtc::Socket *Accept(webrtc::SocketAddress *) override { return nullptr; }

    int Close() override {
        _step = Step::Closed;
        return _socket ? _socket->Close() : 0;
    }

    webrtc::SocketAddress GetLocalAddress() const override { return _localAddress; }
    webrtc::SocketAddress GetRemoteAddress() const override { return _step == Step::Closed ? webrtc::SocketAddress() : _remoteAddress; }
    int GetError() const override { return _error; }
    void SetError(int error) override { _error = error; }

    ConnState GetState() const override {
        return _step == Step::Open ? CS_CONNECTED : isUnderWay() ? CS_CONNECTING : CS_CLOSED;
    }

    int GetOption(Option option, int *value) override {
        return _socket ? passed(_socket->GetOption(option, value)) : refuse(ENOTCONN);
    }

    int SetOption(Option option, int value) override {
        if (_socket) {
            return passed(_socket->SetOption(option, value));
        }
        _options.emplace_back(option, value);
        return 0;
    }

private:
    enum class Step { Idle, Reaching, Method, Login, Reply, Open, Closed };

    bool isUnderWay() const { return _step != Step::Idle && _step != Step::Open && _step != Step::Closed; }

    int refuse(int error) {
        _error = error;
        return -1;
    }

    int passed(int result) {
        _error = _socket->GetError();
        return result;
    }

    bool reach(const webrtc::SocketAddress &proxyAddress) {
        _error = ENOTCONN;
        _socket = _socketFactory->Create(proxyAddress.family(), SOCK_STREAM);
        if (_socket) {
            for (const auto &option : _options) {
                _socket->SetOption(option.first, option.second);
            }
            _socket->SubscribeConnectEvent(this, [this](webrtc::Socket *) { greet(); });
            _socket->SubscribeReadEvent(this, [this](webrtc::Socket *) { read(); });
            _socket->SubscribeWriteEvent(this, [this](webrtc::Socket *) { write(); });
            _socket->SubscribeCloseEvent(this, [this](webrtc::Socket *, int error) { closed(error); });
            if (_socket->Connect(proxyAddress) == 0) {
                if (_socket->GetState() == CS_CONNECTED) {
                    greet();
                }
                return true;
            }
            _error = _socket->GetError();
        }
        Close();
        return false;
    }

    void greet() {
        if (_step != Step::Reaching) {
            return;
        }
        const bool hasLogin = !_proxy->login.empty() || !_proxy->password.empty();
        ask(Step::Method, 2, hasLogin ? std::vector<uint8_t>{5, 2, 0, 2} : std::vector<uint8_t>{5, 1, 0});
    }

    void logIn() {
        std::vector<uint8_t> request{1};
        for (const auto *text : {&_proxy->login, &_proxy->password}) {
            request.push_back(static_cast<uint8_t>(text->size()));
            request.insert(request.end(), text->begin(), text->end());
        }
        ask(Step::Login, 2, std::move(request));
    }

    void askForRelay() {
        std::vector<uint8_t> request{5, 1, 0};
        const auto address = _remoteAddress.ipaddr();
        if (address.family() == AF_INET) {
            const auto ip = address.ipv4_address();
            const auto *bytes = reinterpret_cast<const uint8_t *>(&ip);
            request.push_back(1);
            request.insert(request.end(), bytes, bytes + sizeof(ip));
        } else if (address.family() == AF_INET6) {
            const auto ip = address.ipv6_address();
            const auto *bytes = reinterpret_cast<const uint8_t *>(&ip);
            request.push_back(4);
            request.insert(request.end(), bytes, bytes + sizeof(ip));
        } else {
            const auto &host = _remoteAddress.hostname();
            request.push_back(3);
            request.push_back(static_cast<uint8_t>(host.size()));
            request.insert(request.end(), host.begin(), host.end());
        }
        request.push_back(static_cast<uint8_t>(_remoteAddress.port() >> 8));
        request.push_back(static_cast<uint8_t>(_remoteAddress.port() & 0xff));
        ask(Step::Reply, 5, std::move(request));
    }

    void ask(Step step, size_t answerSize, std::vector<uint8_t> request) {
        _step = step;
        _answerSize = 0;
        _expectedSize = answerSize;
        _request = std::move(request);
        write();
    }

    void write() {
        if (_step == Step::Open) {
            NotifyWriteEvent(this);
            return;
        }
        while (isUnderWay() && !_request.empty()) {
            const int sent = _socket->Send(_request.data(), _request.size());
            if (sent <= 0) {
                if (!_socket->IsBlocking()) {
                    fail(_socket->GetError(), "it closed the connection");
                }
                return;
            }
            _request.erase(_request.begin(), _request.begin() + sent);
        }
    }

    // Asks the socket for no more than the part of the answer that is still missing: what comes after the last answer
    // belongs to the relay and stays in the socket.
    void read() {
        const auto flag = _safety.flag();
        while (flag->alive() && (_step == Step::Method || _step == Step::Login || _step == Step::Reply)) {
            const int received = _socket->Recv(_answer.data() + _answerSize, _expectedSize - _answerSize, nullptr);
            if (received <= 0) {
                if (!_socket->IsBlocking()) {
                    fail(_socket->GetError(), "it closed the connection");
                }
                return;
            }
            _answerSize += static_cast<size_t>(received);
            if (_answerSize == _expectedSize) {
                understand();
            }
        }
        if (flag->alive() && _step == Step::Open) {
            NotifyReadEvent(this);
        }
    }

    void understand() {
        if (_step == Step::Method) {
            if (_answer[0] == 5 && _answer[1] == 0) {
                askForRelay();
            } else if (_answer[0] == 5 && _answer[1] == 2 && !(_proxy->login.empty() && _proxy->password.empty())) {
                logIn();
            } else {
                fail(EACCES, "it accepts none of the ways to log in");
            }
        } else if (_step == Step::Login) {
            if (_answer[0] == 1 && _answer[1] == 0) {
                askForRelay();
            } else {
                fail(EACCES, "it refused the login");
            }
        } else if (_answer[0] != 5 || _answer[1] != 0) {
            fail(ECONNREFUSED, "it refused the relay");
        } else if (_expectedSize == 5) {
            // The address the proxy uses follows, and its first byte is here already: 4 bytes, 16, or a name with its length.
            switch (_answer[3]) {
                case 1: _expectedSize = 4 + 4 + 2; break;
                case 4: _expectedSize = 4 + 16 + 2; break;
                case 3: _expectedSize = 4 + 1 + size_t(_answer[4]) + 2; break;
                default: fail(EPROTO, "its answer is broken");
            }
        } else {
            _step = Step::Open;
            NotifyConnectEvent(this);
        }
    }

    void closed(int error) {
        if (isUnderWay()) {
            fail(error, "it closed the connection");
        } else if (_step == Step::Open) {
            _step = Step::Closed;
            NotifyCloseEvent(this, error);
        }
    }

    void fail(int error, const char *reason) {
        RTC_LOG(LS_ERROR) << "SOCKS5 proxy: " << reason << " (" << error << ")";
        Close();
        _error = error;
        NotifyCloseEvent(this, error);
    }

    webrtc::SocketFactory *_socketFactory = nullptr;
    std::shared_ptr<const Proxy> _proxy;
    webrtc::SocketAddress _localAddress;
    webrtc::SocketAddress _remoteAddress;
    std::vector<std::pair<Option, int>> _options;
    Step _step = Step::Idle;
    int _error = 0;
    std::vector<uint8_t> _request;
    // The longest answer: 4 bytes, a name of 255 with its length, and the port.
    std::array<uint8_t, 4 + 1 + 255 + 2> _answer{};
    size_t _answerSize = 0;
    size_t _expectedSize = 0;
    std::unique_ptr<webrtc::AsyncDnsResolver> _resolver;
    std::unique_ptr<webrtc::Socket> _socket;
    webrtc::ScopedTaskSafetyDetached _safety;
};

class ProxySocketFactory final : public webrtc::SocketFactory {
public:
    ProxySocketFactory(webrtc::SocketFactory *socketFactory, const Proxy &proxy) :
    _socketFactory(socketFactory),
    _proxy(std::make_shared<const Proxy>(proxy)) {
    }

    webrtc::Socket *CreateSocket(int, int type) override {
        return type == SOCK_STREAM ? new ProxySocket(_socketFactory, _proxy) : nullptr;
    }

private:
    webrtc::SocketFactory *_socketFactory = nullptr;
    std::shared_ptr<const Proxy> _proxy;
};

// Finds no address. A relay given by its name is then connected to by that name, which the proxy looks up.
class ProxyDnsResolver final : public webrtc::AsyncDnsResolverInterface {
public:
    void Start(const webrtc::SocketAddress &, absl::AnyInvocable<void()> callback) override {
        webrtc::TaskQueueBase::Current()->PostTask(webrtc::SafeTask(_safety.flag(), std::move(callback)));
    }

    void Start(const webrtc::SocketAddress &address, int, absl::AnyInvocable<void()> callback) override {
        Start(address, std::move(callback));
    }

    const webrtc::AsyncDnsResolverResult &result() const override { return _result; }

private:
    class Result final : public webrtc::AsyncDnsResolverResult {
    public:
        bool GetResolvedAddress(int, webrtc::SocketAddress *) const override { return false; }
        int GetError() const override { return -1; }
    };

    Result _result;
    webrtc::ScopedTaskSafetyDetached _safety;
};

class ProxyDnsResolverFactory final : public webrtc::AsyncDnsResolverFactoryInterface {
public:
    std::unique_ptr<webrtc::AsyncDnsResolverInterface> CreateAndResolve(const webrtc::SocketAddress &address, absl::AnyInvocable<void()> callback) override {
        auto resolver = Create();
        resolver->Start(address, std::move(callback));
        return resolver;
    }

    std::unique_ptr<webrtc::AsyncDnsResolverInterface> CreateAndResolve(const webrtc::SocketAddress &address, int, absl::AnyInvocable<void()> callback) override {
        return CreateAndResolve(address, std::move(callback));
    }

    std::unique_ptr<webrtc::AsyncDnsResolverInterface> Create() override { return std::make_unique<ProxyDnsResolver>(); }
};

class ProxyPacketSocketFactory final : public webrtc::BasicPacketSocketFactory {
public:
    using webrtc::BasicPacketSocketFactory::BasicPacketSocketFactory;

    std::unique_ptr<webrtc::AsyncDnsResolverInterface> CreateAsyncDnsResolver() override { return std::make_unique<ProxyDnsResolver>(); }
};

// The parts of WebRTC's port allocator that a call with a proxy goes without.
constexpr uint32_t kProxyPortAllocatorFlags = webrtc::PORTALLOCATOR_DISABLE_UDP | webrtc::PORTALLOCATOR_DISABLE_UDP_RELAY
    | webrtc::PORTALLOCATOR_DISABLE_STUN | webrtc::PORTALLOCATOR_DISABLE_TCP;

} // namespace tgcalls

#endif
