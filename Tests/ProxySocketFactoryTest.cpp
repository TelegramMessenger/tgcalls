// Host test of a call's SOCKS5 proxy: the handshake against a local server that answers rightly, wrongly, slowly or not
// at all, and that nothing but a connection to the proxy is ever opened.

#include "SocksServer.h"
#include "v2/ProxySocketFactory.h"
#include "v2/RawTcpSocket.h"

#include "api/environment/environment_factory.h"
#include "rtc_base/thread.h"

#include <cstdio>
#include <cstring>
#include <random>

namespace {

int failures = 0;

#define CHECK_TRUE(condition)                                                    \
    do {                                                                         \
        if (!(condition)) {                                                      \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition);     \
            failures++;                                                          \
        }                                                                        \
    } while (0)

using Bytes = LocalServer::Bytes;
using Moment = SocksServer::Moment;

// Sends a greeting that no one asked for, then everything back.
class EchoServer final : public LocalServer {
public:
    EchoServer() { start(); }
    ~EchoServer() override { stop(); }

private:
    void serve(int client) override {
        write(client, reinterpret_cast<const uint8_t *>("relay"), 5);
        uint8_t byte = 0;
        while (read(client, &byte, 1) && write(client, &byte, 1)) {
        }
    }
};

class CountingSocketFactory final : public webrtc::SocketFactory {
public:
    explicit CountingSocketFactory(webrtc::SocketFactory *factory) : _factory(factory) {}

    webrtc::Socket *CreateSocket(int family, int type) override {
        (type == SOCK_STREAM ? streams : others)++;
        lastFamily = family;
        return _factory->CreateSocket(family, type);
    }

    int streams = 0;
    int others = 0;
    int lastFamily = 0;

private:
    webrtc::SocketFactory *_factory;
};

class Log final : public webrtc::LogSink {
public:
    Log() { webrtc::LogMessage::AddLogToStream(this, webrtc::LS_VERBOSE); }
    ~Log() override { webrtc::LogMessage::RemoveLogToStream(this); }

    void OnLogMessage(const std::string &message) override {
        std::lock_guard<std::mutex> lock(_mutex);
        _text += message;
    }

    std::string text() {
        std::lock_guard<std::mutex> lock(_mutex);
        return _text;
    }

private:
    std::mutex _mutex;
    std::string _text;
};

webrtc::Thread *network() {
    static auto *thread = [] {
        auto created = webrtc::Thread::CreateWithSocketServer();
        created->Start();
        return created.release();
    }();
    return thread;
}

class Client {
public:
    Client(const tgcalls::Proxy &proxy, const webrtc::SocketAddress &relay) {
        network()->BlockingCall([&] {
            sockets = std::make_unique<CountingSocketFactory>(network()->socketserver());
            _factory = std::make_unique<tgcalls::ProxySocketFactory>(sockets.get(), proxy);
            socket.reset(_factory->CreateSocket(AF_INET, SOCK_STREAM));
            socket->SubscribeConnectEvent(this, [this](webrtc::Socket *) { connects++; });
            socket->SubscribeCloseEvent(this, [this](webrtc::Socket *, int) { closes++; });
            socket->SubscribeReadEvent(this, [this](webrtc::Socket *) {
                char bytes[4096];
                for (int count = 0; (count = socket->Recv(bytes, sizeof(bytes), nullptr)) > 0;) {
                    received.append(bytes, static_cast<size_t>(count));
                }
            });
            socket->Bind(webrtc::SocketAddress("192.0.2.7", 0));
            CHECK_TRUE(socket->SetOption(webrtc::Socket::OPT_NODELAY, 1) == 0);
            connectResult = socket->Connect(relay);
            CHECK_TRUE(socket->Send("early", 5) == -1);
        });
    }

    ~Client() {
        network()->BlockingCall([&] {
            socket.reset();
            _factory.reset();
            sockets.reset();
        });
    }

    bool wait(const std::function<bool()> &isDone, int milliseconds = 5000) {
        for (int elapsed = 0; elapsed < milliseconds; elapsed += 5) {
            if (network()->BlockingCall([&] { return isDone(); })) {
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return false;
    }

    bool opens() {
        return wait([&] { return connects == 1; }) && network()->BlockingCall([&] { return closes == 0 && socket->GetState() == webrtc::Socket::CS_CONNECTED; });
    }

    // Closed once, never connected, and nothing was tried in place of the proxy.
    bool fails(int milliseconds = 5000) {
        const bool isClosed = wait([&] { return closes > 0 || connectResult != 0; }, milliseconds);
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        return isClosed && network()->BlockingCall([&] {
            return connects == 0 && closes == (connectResult == 0 ? 1 : 0) && sockets->streams <= 1 && sockets->others == 0
                && socket->GetState() == webrtc::Socket::CS_CLOSED && socket->Send("late", 4) == -1;
        });
    }

    void send(const std::string &bytes) {
        network()->BlockingCall([&] { CHECK_TRUE(socket->Send(bytes.data(), bytes.size()) == static_cast<int>(bytes.size())); });
    }

    std::unique_ptr<CountingSocketFactory> sockets;
    std::unique_ptr<webrtc::Socket> socket;
    std::string received;
    int connectResult = 0;
    int connects = 0;
    int closes = 0;

private:
    std::unique_ptr<tgcalls::ProxySocketFactory> _factory;
};

const webrtc::SocketAddress kRelay("203.0.113.5", 599);

tgcalls::Proxy at(const SocksServer &server, const std::string &login = "", const std::string &password = "") {
    return {.host = "127.0.0.1", .port = server.port, .login = login, .password = password};
}

void testEveryKindOfAddressReachesTheProxyAndBytesArriveUnchanged() {
    EchoServer relay;
    const std::string longName(255, 'r');
    const std::vector<std::pair<webrtc::SocketAddress, std::string>> cases = {
        {kRelay, "1 203.0.113.5:599"},
        {webrtc::SocketAddress("2001:db8::5", 443), "4 2001:db8::5:443"},
        {webrtc::SocketAddress("relay.example", 65535), "3 relay.example:65535"},
        {webrtc::SocketAddress(longName, 1), "3 " + longName + ":1"},
    };
    for (const auto &item : cases) {
        SocksServer server(relay.port);
        Client client(at(server), item.first);
        CHECK_TRUE(client.opens());
        CHECK_TRUE(server.asked() == std::vector<std::string>{item.second});
        CHECK_TRUE(server.greetings() == std::vector<Bytes>{{0}});
        std::string sent;
        for (int i = 0; i < 20000; i++) {
            sent.push_back(static_cast<char>(i * 7));
        }
        client.send(sent);
        CHECK_TRUE(client.wait([&] { return client.received == "relay" + sent; }));
        network()->BlockingCall([&] {
            CHECK_TRUE(client.socket->GetRemoteAddress() == item.first);
            CHECK_TRUE(client.socket->GetLocalAddress().ipaddr() == webrtc::SocketAddress("192.0.2.7", 0).ipaddr());
            CHECK_TRUE(client.sockets->streams == 1 && client.sockets->others == 0);
        });
        CHECK_TRUE(server.connections == 1 && relay.connections > 0);
    }
}

void testTheProxyMayHaveAName() {
    EchoServer relay;
    SocksServer server(relay.port);
    auto proxy = at(server);
    proxy.host = "localhost";
    Client client(proxy, kRelay);
    CHECK_TRUE(client.opens());
    CHECK_TRUE(client.wait([&] { return client.received == "relay"; }));

    proxy.host = "no-such-proxy.invalid";
    CHECK_TRUE(Client(proxy, kRelay).fails(10500));
}

void testLogins() {
    EchoServer relay;
    const std::string secret = "a password with \xff and more";
    Log log;
    {
        SocksServer server(relay.port, {.login = "user", .password = secret});
        CHECK_TRUE(Client(at(server, "user", secret), kRelay).opens());
        CHECK_TRUE((server.greetings() == std::vector<Bytes>{{0, 2}}));
        CHECK_TRUE(Client(at(server, "user", secret + "!"), kRelay).fails());
        CHECK_TRUE(Client(at(server, "other", secret), kRelay).fails());
        CHECK_TRUE(Client(at(server), kRelay).fails());
        CHECK_TRUE(server.asked().size() == 1);
    }
    {
        SocksServer open(relay.port);
        CHECK_TRUE(Client(at(open, "user", secret), kRelay).opens());
    }
    {
        const std::string longest(255, 'x');
        SocksServer server(relay.port, {.login = longest, .password = longest});
        CHECK_TRUE(Client(at(server, longest, longest), kRelay).opens());
        CHECK_TRUE(Client(at(server, longest, longest + "x"), kRelay).fails());
        CHECK_TRUE(Client(at(server, longest + "x", longest), kRelay).fails());
        CHECK_TRUE(server.connections == 1);
    }
    CHECK_TRUE(log.text().find("refused the login") != std::string::npos);
    CHECK_TRUE(log.text().find(secret) == std::string::npos);
}

void testRefusals() {
    EchoServer relay;
    for (const int reply : {1, 2, 5, 8, 255}) {
        SocksServer server(relay.port, {.reply = static_cast<uint8_t>(reply)});
        CHECK_TRUE(Client(at(server), kRelay).fails());
    }
    CHECK_TRUE(relay.connections == 0);
}

void testAnswersInSingleBytesAndEveryBoundAddress() {
    EchoServer relay;
    Bytes name(2 + 255, 'b');
    name[0] = 3;
    name[1] = 255;
    Bytes six(1 + 16, 6);
    six[0] = 4;
    for (const auto &bound : {Bytes{1, 9, 9, 9, 9}, six, name, Bytes{3, 0}}) {
        for (const bool sendsSingleBytes : {false, true}) {
            SocksServer server(relay.port, {.login = "user", .password = "p", .bound = bound, .sendsSingleBytes = sendsSingleBytes});
            Client client(at(server, "user", "p"), kRelay);
            CHECK_TRUE(client.opens());
            CHECK_TRUE(client.wait([&] { return client.received == "relay"; }));
        }
    }
}

void testBrokenAnswers() {
    EchoServer relay;
    const std::vector<std::vector<Bytes>> cases = {
        {{4, 0}}, {{5, 1}}, {{5, 2}}, {{5, 255}}, {{0, 0}},
        {{5, 0}, {4, 0, 0, 1, 0, 0, 0, 0, 0, 0}},
        {{5, 0}, {5, 0, 0, 0, 0, 0, 0, 0, 0, 0}},
        {{5, 0}, {5, 0, 0, 2, 0, 0, 0, 0, 0, 0}},
        {{5, 0}, {5, 0, 0, 255, 255, 0, 0, 0, 0, 0}},
        {{'H', 'T', 'T', 'P', '/', '1', '.', '1'}},
    };
    for (const auto &answers : cases) {
        SocksServer server(relay.port, {.answers = answers});
        CHECK_TRUE(Client(at(server), kRelay).fails());
    }
}

void testRandomAnswersNeverOpenWithoutASuccess() {
    EchoServer relay;
    std::mt19937 random(7);
    for (int round = 0; round < 300; round++) {
        std::vector<Bytes> answers = {{5, 0}, {}};
        for (auto count = random() % 300; count > 0; count--) {
            answers[1].push_back(static_cast<uint8_t>(random() % 6));
        }
        if (random() % 4 == 0) {
            answers.erase(answers.begin());
        }
        SocksServer server(relay.port, {.answers = answers, .closesAt = random() % 2 ? Moment::Never : Moment::Request});
        const auto &last = answers.back();
        const bool maySucceed = answers.size() == 2 && last.size() >= 7 && last[0] == 5 && last[1] == 0;
        Client client(at(server), kRelay);
        client.wait([&] { return client.connects > 0 || client.closes > 0; }, 60);
        network()->BlockingCall([&] { CHECK_TRUE(client.connects == 0 || maySucceed); });
    }
}

void testConnectionsThatCloseInTheHandshake() {
    EchoServer relay;
    for (const auto moment : {Moment::Greeting, Moment::Login, Moment::Request}) {
        SocksServer server(relay.port, {.login = "user", .password = "p", .closesAt = moment});
        CHECK_TRUE(Client(at(server, "user", "p"), kRelay).fails());
    }
    uint16_t closedPort = 0;
    {
        SocksServer server(relay.port);
        closedPort = server.port;
    }
    CHECK_TRUE(Client({.host = "127.0.0.1", .port = closedPort}, kRelay).fails());
}

void testAHangEndsInTime() {
    EchoServer relay;
    std::vector<std::thread> waiting;
    for (const auto moment : {Moment::Greeting, Moment::Login, Moment::Request}) {
        waiting.emplace_back([&relay, moment] {
            SocksServer server(relay.port, {.login = "user", .password = "p", .hangsAt = moment});
            const auto start = std::chrono::steady_clock::now();
            CHECK_TRUE(Client(at(server, "user", "p"), kRelay).fails(12000));
            const auto seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
            CHECK_TRUE(seconds > 9.9 && seconds < 11.5);
        });
    }
    for (auto &thread : waiting) {
        thread.join();
    }
}

void testUnusableAddressesOpenNothing() {
    EchoServer relay;
    SocksServer server(relay.port);
    for (const auto &address : {webrtc::SocketAddress("203.0.113.5", 0), webrtc::SocketAddress(std::string(256, 'r'), 1), webrtc::SocketAddress("", 1)}) {
        CHECK_TRUE(Client(at(server), address).fails());
    }
    CHECK_TRUE(Client({.host = "", .port = server.port}, kRelay).fails());
    CHECK_TRUE(Client({.host = "127.0.0.1", .port = 0}, kRelay).fails());
    CHECK_TRUE(server.connections == 0);
}

void testAConnectionTheProxyClosesLaterDoesNotEndTheProgram() {
    signal(SIGPIPE, SIG_DFL);
    EchoServer relay;
    auto server = std::make_unique<SocksServer>(relay.port);
    signal(SIGPIPE, SIG_DFL);
    Client client(at(*server), kRelay);
    CHECK_TRUE(client.opens());
    server.reset();
    network()->BlockingCall([&] {
        for (int i = 0; i < 50; i++) {
            client.socket->Send("bytes", 5);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    });
    CHECK_TRUE(client.wait([&] { return client.closes == 1; }));
    signal(SIGPIPE, SIG_IGN);
}

void testNothingButTheProxyIsOpened() {
    EchoServer relay;
    SocksServer server(relay.port);
    network()->BlockingCall([&] {
        CountingSocketFactory sockets(network()->socketserver());
        tgcalls::ProxySocketFactory factory(&sockets, at(server));
        tgcalls::ProxyPacketSocketFactory packets(&factory);
        const auto env = webrtc::CreateEnvironment();
        const webrtc::SocketAddress any("127.0.0.1", 0);
        CHECK_TRUE(factory.CreateSocket(AF_INET, SOCK_DGRAM) == nullptr);
        CHECK_TRUE(packets.CreateUdpSocket(env, any, 0, 0) == nullptr);
        CHECK_TRUE(packets.CreateClientUdpSocket(env, any, kRelay, 0, 0, {}) == nullptr);
        packets.CreateServerTcpSocket(env, any, 0, 0, 0);
        CHECK_TRUE(sockets.streams == 0 && sockets.others == 0);
    });
    bool isAnswered = false;
    std::unique_ptr<webrtc::AsyncDnsResolverInterface> resolver;
    network()->BlockingCall([&] {
        tgcalls::ProxyDnsResolverFactory factory;
        resolver = factory.CreateAndResolve(webrtc::SocketAddress("localhost", 1), [&] { isAnswered = true; });
        CHECK_TRUE(!isAnswered);
    });
    network()->BlockingCall([&] {
        webrtc::SocketAddress address;
        CHECK_TRUE(isAnswered && resolver->result().GetError() != 0 && !resolver->result().GetResolvedAddress(AF_INET, &address));
        resolver.reset();
    });
}

// The relay's own framing, which only connections over TCP use.
class RawServer final : public LocalServer {
public:
    explicit RawServer(Bytes bytes) : _bytes(std::move(bytes)) { start(); }
    ~RawServer() override { stop(); }

private:
    void serve(int client) override {
        write(client, _bytes.data(), _bytes.size());
        uint8_t byte = 0;
        while (read(client, &byte, 1)) {
        }
        closed++;
    }

    const Bytes _bytes;

public:
    std::atomic<int> closed{0};
};

void testABrokenPacketLengthClosesTheConnection() {
    for (const uint32_t length : {0xffffffffu, 0xfffffffcu, 0x80000000u, 65537u}) {
        Bytes bytes = {4, 0, 0, 0, 'g', 'o', 'o', 'd'};
        for (int shift = 0; shift < 32; shift += 8) {
            bytes.push_back(static_cast<uint8_t>(length >> shift));
        }
        bytes.resize(bytes.size() + 64, 1);
        RawServer relay(bytes);
        SocksServer server(relay.port);
        std::vector<std::string> packets;
        std::unique_ptr<tgcalls::ProxySocketFactory> factory;
        std::unique_ptr<webrtc::RawTcpSocket> socket;
        network()->BlockingCall([&] {
            factory = std::make_unique<tgcalls::ProxySocketFactory>(network()->socketserver(), at(server));
            auto connection = factory->Create(AF_INET, SOCK_STREAM);
            CHECK_TRUE(connection->Connect(kRelay) == 0);
            socket = std::make_unique<webrtc::RawTcpSocket>(std::move(connection));
            socket->RegisterReceivedPacketCallback([&](webrtc::AsyncPacketSocket *, const webrtc::ReceivedIpPacket &packet) {
                packets.emplace_back(packet.payload().begin(), packet.payload().end());
            });
        });
        for (int i = 0; i < 400 && relay.closed == 0; i++) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        CHECK_TRUE(relay.closed == 1);
        network()->BlockingCall([&] {
            CHECK_TRUE(packets == std::vector<std::string>{"good"});
            CHECK_TRUE(socket->GetState() == webrtc::AsyncPacketSocket::STATE_CLOSED);
            socket.reset();
            factory.reset();
        });
    }
}

} // namespace

int main() {
    testEveryKindOfAddressReachesTheProxyAndBytesArriveUnchanged();
    testTheProxyMayHaveAName();
    testLogins();
    testRefusals();
    testAnswersInSingleBytesAndEveryBoundAddress();
    testBrokenAnswers();
    testRandomAnswersNeverOpenWithoutASuccess();
    testConnectionsThatCloseInTheHandshake();
    testAHangEndsInTime();
    testUnusableAddressesOpenNothing();
    testAConnectionTheProxyClosesLaterDoesNotEndTheProgram();
    testNothingButTheProxyIsOpened();
    testABrokenPacketLengthClosesTheConnection();
    if (failures != 0) {
        std::printf("%d failure(s)\n", failures);
        return 1;
    }
    std::printf("All proxy socket tests passed\n");
}
