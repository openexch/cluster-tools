// The market data stream against a real media driver: the session's egress and the stream share one address and port,
// the ladder is built from frames that crossed UDP. The leader is a script on its own Aeron client: it answers the
// connect request, sends heartbeats on the session and market data on the stream, each when the test says so.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest/doctest.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <signal.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <memory>
#include <new>
#include <string>
#include <thread>
#include <vector>

#include "cluster_tools/adapters/sbe/ForwarderCodec.h"
#include "cluster_tools/client/ClusterClient.h"
#include "cluster_tools/client/MarketDataStream.h"
#include "cluster_tools/client/aeron/AeronTransport.h"
#include "cluster_tools/domain/forwarder/BookLadder.h"
#include "cluster_tools/runtime/EmbeddedDriver.h"

#include "com_match_infrastructure_generated/BookDelta.h"
#include "com_match_infrastructure_generated/BookSnapshot.h"
#include "com_match_infrastructure_generated/ClusterHeartbeat.h"
#include "io_aeron_cluster_codecs/SessionConnectRequest.h"
#include "io_aeron_cluster_codecs/SessionEvent.h"
#include "io_aeron_cluster_codecs/SessionMessageHeader.h"

// Every allocation of the calling thread, the C client's and operator new's too (-Wl,--wrap in CMakeLists.txt).
namespace {
// volatile: the compiler takes malloc for a function that reads no variable of ours, and drops the switch around it
thread_local volatile bool t_count = false;
thread_local volatile std::uint64_t t_allocations = 0;
void counted() { t_allocations = t_allocations + (t_count ? 1 : 0); }
}
extern "C" {
void *__real_malloc(std::size_t);
void *__real_calloc(std::size_t, std::size_t);
void *__real_realloc(void *, std::size_t);
void *__wrap_malloc(std::size_t n) { counted(); return __real_malloc(n); }
void *__wrap_calloc(std::size_t n, std::size_t m) { counted(); return __real_calloc(n, m); }
void *__wrap_realloc(void *p, std::size_t n) { counted(); return __real_realloc(p, n); }
}
// The array and sized forms are the default ones, which call these two. Not inlined, or the compiler warns
// about free() on a pointer of operator new.
__attribute__((noinline)) void *operator new(std::size_t n)
{
    void *p = std::malloc(0 == n ? 1 : n);
    if (nullptr == p)
    {
        throw std::bad_alloc();
    }
    return p;
}
__attribute__((noinline)) void operator delete(void *p) noexcept { std::free(p); }
void operator delete(void *p, std::size_t) noexcept { ::operator delete(p); }

namespace {

namespace client = cluster_tools::client;
namespace fwd = cluster_tools::domain::forwarder;
namespace codec = cluster_tools::sbe_adapter::forwarder_codec;
namespace me = com::match::infrastructure::generated;
namespace cc = io::aeron::cluster::codecs;
using Bytes = std::vector<std::uint8_t>;
using Client = client::ClusterClient<client::aeron_transport::AeronTransport>;

constexpr std::int64_t EPOCH = 0x1112131415161718LL;
constexpr std::int64_t M = 1'000'000;
constexpr std::int64_t BID = 1'400 * M;
constexpr std::int64_t ASK = 1'600 * M;
constexpr std::uint8_t BEGIN_FRAGMENT = 0x80;
constexpr std::uint8_t END_FRAGMENT = 0x40;

// ---- the driver, one for the whole program

// The embedded one, or with CT_AERONMD set the aeronmd at that path, as in production.
struct Driver
{
    std::string root;
    std::string dir;
    std::unique_ptr<cluster_tools::runtime::EmbeddedDriver> embedded;
    pid_t aeronmd = -1;

    Driver()
    {
        char name[] = "/dev/shm/ct-market-data-XXXXXX";
        REQUIRE(nullptr != ::mkdtemp(name));
        root = name;
        dir = root + "/driver-1";
        if (const char *binary = std::getenv("CT_AERONMD"))
        {
            const std::string option = "-Daeron.dir=" + dir;
            char *argv[] = { const_cast<char *>(binary), const_cast<char *>(option.c_str()), nullptr };
            REQUIRE(0 == ::posix_spawn(&aeronmd, binary, nullptr, nullptr, argv, environ));
            const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(10);
            while (!std::filesystem::exists(dir + "/cnc.dat"))
            {
                REQUIRE(std::chrono::steady_clock::now() < end);
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            return;
        }
        cluster_tools::runtime::EmbeddedDriverOptions options;
        options.processName = "market-data-test";
        options.dirPrefix = "driver-";
        embedded = std::make_unique<cluster_tools::runtime::EmbeddedDriver>(options, [](const std::string &) {});
        std::string error;
        const bool started = embedded->start(dir, false, error);
        REQUIRE_MESSAGE(started, error);
    }
    ~Driver()
    {
        if (aeronmd > 0)
        {
            ::kill(aeronmd, SIGTERM);
            ::waitpid(aeronmd, nullptr, 0);
        }
        if (embedded)
        {
            embedded->close(5000);
            embedded.reset();
        }
        std::error_code ignored;
        std::filesystem::remove_all(root, ignored);
    }
};

std::shared_ptr<aeron::Aeron> aeronClient()
{
    static Driver driver;
    aeron::Context context;
    context.aeronDir(driver.dir);
    return aeron::Aeron::connect(context);
}

int freePort()
{
    const int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t length = sizeof a;
    REQUIRE(0 == ::bind(fd, reinterpret_cast<sockaddr *>(&a), sizeof a));
    REQUIRE(0 == ::getsockname(fd, reinterpret_cast<sockaddr *>(&a), &length));
    ::close(fd);
    return ntohs(a.sin_port);
}

// ---- frames

template<typename Codec>
Codec &wrap(Codec &c, Bytes &b, std::int64_t term)
{
    c.wrapAndApplyHeader(reinterpret_cast<char *>(b.data()), 0, b.size());
    c.leadershipTermId(term).meEpoch(EPOCH).marketId(1);
    return c;
}

// 20 levels a side: bids below `bid`, asks below `ask`
Bytes snapshot(std::int64_t term, std::int64_t version, std::int64_t bid = BID, std::int64_t ask = ASK)
{
    Bytes b(8 + 44 + 2 * 4 + 40 * 20);
    me::BookSnapshot e;
    wrap(e, b, term).sentAtUs(1).bookVersion(version).clusterTimeUs(1);
    auto &bids = e.bidsCount(20);
    for (int i = 0; i < 20; i++)
    {
        bids.next().price(bid - (i + 1) * M).quantity(100 + i).orderCount(1);
    }
    auto &asks = e.asksCount(20);
    for (int i = 0; i < 20; i++)
    {
        asks.next().price(ask - (20 - i) * M).quantity(200 + i).orderCount(1);
    }
    return b;
}

// The largest delta there is: every level of both sides replaced by a better one, 80 changes
Bytes largestDelta(std::int64_t term, std::int64_t from, std::int64_t to)
{
    Bytes b(8 + 52 + 4 + 80 * 22);
    me::BookDelta e;
    wrap(e, b, term).sentAtUs(1).bookVersion(to).fromVersion(from).clusterTimeUs(1);
    auto &changes = e.changesCount(80);
    for (const bool bid : { true, false })
    {
        const std::int64_t base = bid ? BID : ASK;
        const auto side = bid ? me::OrderSide::BID : me::OrderSide::ASK;
        for (int i = 0; i < 20; i++)
        {
            changes.next().price(bid ? base + i * M : base - (40 - i) * M).quantity(300 + i).orderCount(2).side(side)
                .updateType(me::BookUpdateType::NEW_LEVEL);
        }
        for (int i = 0; i < 20; i++)
        {
            changes.next().price(base - (i + 1) * M).quantity(0).orderCount(0).side(side)
                .updateType(me::BookUpdateType::DELETE_LEVEL);
        }
    }
    return b;
}

// One changed quantity on the best bid
Bytes smallDelta(std::int64_t term, std::int64_t from, std::int64_t to, std::int64_t quantity)
{
    Bytes b(8 + 52 + 4 + 22);
    me::BookDelta e;
    wrap(e, b, term).sentAtUs(1).bookVersion(to).fromVersion(from).clusterTimeUs(1);
    e.changesCount(1).next().price(BID - M).quantity(quantity).orderCount(1).side(me::OrderSide::BID)
        .updateType(me::BookUpdateType::UPDATE_LEVEL);
    return b;
}

// ---- the leader

class Leader
{
public:
    Leader(std::shared_ptr<aeron::Aeron> aeron, int port) : m_aeron(std::move(aeron))
    {
        const std::int64_t id = m_aeron->addSubscription("aeron:udp?endpoint=127.0.0.1:" + std::to_string(port), 101);
        m_ingress = await<aeron::Subscription>([&] { return m_aeron->findSubscription(id); });
    }

    std::int64_t term = 7;
    std::int64_t session = 900;
    std::string channel; // of the last connect request
    std::shared_ptr<aeron::ExclusivePublication> egress;
    std::shared_ptr<aeron::ExclusivePublication> stream;

    void doWork()
    {
        m_ingress->poll(
            [this](aeron::AtomicBuffer &buffer, aeron::util::index_t offset, aeron::util::index_t length, aeron::Header &) {
                onIngress(reinterpret_cast<char *>(buffer.buffer()) + offset, static_cast<std::uint64_t>(length));
            },
            10);
        if (!m_opening)
        {
            return;
        }
        m_opening = false;
        egress = publication(m_responseStream);
        stream = publication(client::MARKET_DATA_STREAM_ID);
        Bytes b(256);
        cc::SessionEvent event;
        event.wrapAndApplyHeader(reinterpret_cast<char *>(b.data()), 0, b.size())
            .clusterSessionId(++session).correlationId(m_correlation).leadershipTermId(term).leaderMemberId(0)
            .code(cc::EventCode::OK).version(0x300).leaderHeartbeatTimeoutNs(1'000'000'000LL);
        event.putDetail(std::string());
        b.resize(8 + event.encodedLength());
        send(*egress, b);
    }

    // A publication to the reader's address, at the MTU of the engine
    std::shared_ptr<aeron::ExclusivePublication> publication(std::int32_t streamId)
    {
        const std::int64_t id = m_aeron->addExclusivePublication(channel + "|mtu=1408|term-length=64k", streamId);
        auto p = await<aeron::ExclusivePublication>([&] { return m_aeron->findExclusivePublication(id); });
        const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (!p->isConnected() && std::chrono::steady_clock::now() < end)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        REQUIRE(p->isConnected());
        return p;
    }

    void heartbeat()
    {
        Bytes b(32 + 8 + 17);
        cc::SessionMessageHeader envelope;
        envelope.wrapAndApplyHeader(reinterpret_cast<char *>(b.data()), 0, b.size())
            .leadershipTermId(term).clusterSessionId(session).timestamp(1);
        me::ClusterHeartbeat h;
        h.wrapAndApplyHeader(reinterpret_cast<char *>(b.data()), 32, b.size()).nodeId(0).sentAtUs(1).meEpoch(EPOCH);
        send(*egress, b);
    }

    static std::int64_t offer(aeron::ExclusivePublication &p, const Bytes &b)
    {
        aeron::AtomicBuffer buffer(const_cast<std::uint8_t *>(b.data()), b.size());
        return p.offer(buffer, 0, static_cast<aeron::util::index_t>(b.size()));
    }
    static void send(aeron::ExclusivePublication &p, const Bytes &b)
    {
        const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (offer(p, b) < 0)
        {
            REQUIRE(std::chrono::steady_clock::now() < end);
            std::this_thread::yield();
        }
    }
    void send(const Bytes &b) { send(*stream, b); }

    // One fragment of a longer message, alone
    static void sendFragment(aeron::ExclusivePublication &p, const std::uint8_t *data, std::size_t length, std::uint8_t flags)
    {
        aeron::concurrent::logbuffer::BufferClaim claim;
        const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (p.tryClaim(static_cast<aeron::util::index_t>(length), claim) < 0)
        {
            REQUIRE(std::chrono::steady_clock::now() < end);
            std::this_thread::yield();
        }
        std::memcpy(claim.buffer().buffer() + claim.offset(), data, length);
        claim.flags(flags);
        claim.commit();
    }

private:
    void onIngress(char *data, std::uint64_t length)
    {
        cc::MessageHeader header(data, length);
        if (cc::SessionConnectRequest::sbeTemplateId() != header.templateId())
        {
            return;
        }
        cc::SessionConnectRequest request(data, 8, length, header.blockLength(), header.version());
        if (request.correlationId() == m_correlation)
        {
            return;
        }
        m_correlation = request.correlationId();
        m_responseStream = request.responseStreamId();
        channel = request.getResponseChannelAsString();
        m_opening = true;
    }

    template<typename T, typename F>
    static std::shared_ptr<T> await(F &&find)
    {
        const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        std::shared_ptr<T> found;
        while (!(found = find()))
        {
            REQUIRE(std::chrono::steady_clock::now() < end);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return found;
    }

    std::shared_ptr<aeron::Aeron> m_aeron;
    std::shared_ptr<aeron::Subscription> m_ingress;
    std::int64_t m_correlation = -1;
    std::int32_t m_responseStream = 0;
    bool m_opening = false;
};

// ---- the reader: the client, the stream and the ladders, joined as the forwarder joins them

client::ClientSettings settingsFor(int ingressPort, int responsePort)
{
    client::ClientSettings s;
    s.ingressEndpoints = "0=127.0.0.1:" + std::to_string(ingressPort);
    s.responseChannel = "aeron:udp?endpoint=127.0.0.1:" + std::to_string(responsePort);
    s.marketDataStreamId = client::MARKET_DATA_STREAM_ID;
    s.allowEmptyCredentials = true;
    return s;
}

struct Reader
{
    client::aeron_transport::AeronTransport transport;
    Client session;
    client::MarketDataStream<Client> stream{ session,
        { .schemaId = codec::MATCH_SCHEMA_ID, .schemaVersion = codec::MATCH_VERSION }, client::AfterUnreadable::RESET_LADDERS };
    fwd::BookStitcher stitcher;
    fwd::BookFrame book;
    int refused = 0;
    std::size_t longest = 0;

    Reader(std::shared_ptr<aeron::Aeron> aeron, int ingressPort, int responsePort) :
        transport(std::move(aeron)), session(transport, settingsFor(ingressPort, responsePort))
    {
        session.connect();
    }

    void onMarketDataTerm(std::int64_t) { stitcher.resetLadders(1); }
    void onMarketDataForeignEpoch(const client::MarketDataFrame &) {}
    void onMarketDataRefused(const client::MarketDataRefused &) { refused++; }
    void onMarketDataFrame(const client::MarketDataFrame &f)
    {
        longest = std::max(longest, f.length);
        const codec::Header h{ f.blockLength, f.templateId, codec::MATCH_SCHEMA_ID, codec::MATCH_VERSION };
        if (codec::T_BOOK_SNAPSHOT == f.templateId)
        {
            codec::decodeBookSnapshot(f.payload, f.length, h, book);
        }
        else
        {
            codec::decodeBookDelta(f.payload, f.length, h, book);
        }
        stitcher.onBookFrame(book, 1);
    }

    void doWork()
    {
        session.doWork();
        session.poll(
            [this](const client::EgressMessage &m) {
                codec::Header h;
                if (codec::readHeader(m.payload, m.length, h) && codec::T_CLUSTER_HEARTBEAT == h.templateId)
                {
                    me::ClusterHeartbeat beat(const_cast<char *>(reinterpret_cast<const char *>(m.payload)), 8, m.length,
                        h.blockLength, h.version);
                    stream.bindEpoch(beat.meEpoch());
                }
            },
            16);
        stream.poll(*this, 64);
    }
    const fwd::BookLadder &ladder() const { return stitcher.ladder(1); }
    bool at(std::int64_t version) const { return fwd::LadderState::OK == ladder().state() && version == ladder().version(); }
};

struct Pair
{
    int port = freePort();
    Leader leader{ aeronClient(), port };
    Reader reader;

    explicit Pair(int responsePort) : reader(aeronClient(), port, responsePort) {}

    bool until(const std::function<bool()> &done, int milliseconds = 10'000)
    {
        const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(milliseconds);
        while (!done())
        {
            if (std::chrono::steady_clock::now() > end)
            {
                return false;
            }
            leader.doWork();
            reader.doWork();
            std::this_thread::yield();
        }
        return true;
    }
    void run(int milliseconds) { until([] { return false; }, milliseconds); }
    void open()
    {
        REQUIRE(until([&] { return reader.session.isConnected() && leader.stream; }));
        leader.heartbeat();
        REQUIRE(until([&] { return reader.stream.live(); }));
    }
};

void requireLargestDeltaApplied(const fwd::BookLadder &l)
{
    REQUIRE(l.bidCount() == 20);
    REQUIRE(l.askCount() == 20);
    for (int i = 0; i < 20; i++)
    {
        CAPTURE(i);
        CHECK(l.bid(i).price == BID + (19 - i) * M);
        CHECK(l.bid(i).quantity == 300 + 19 - i);
        CHECK(l.ask(i).price == ASK - (40 - i) * M);
        CHECK(l.ask(i).quantity == 300 + i);
    }
}

}

TEST_CASE("MarketDataAeronTest.theStreamSharesTheAddressAndPortOfTheSession")
{
    for (const bool fixed : { false, true })
    {
        CAPTURE(fixed);
        const int port = fixed ? freePort() : 0;
        Pair p(port);
        p.open();
        // the leader got one address, without anything of the reader's own driver in it, and reaches both with it
        CHECK(p.leader.channel.starts_with("aeron:udp?endpoint=127.0.0.1:"));
        CHECK(p.leader.channel.find("tags") == std::string::npos);
        CHECK_FALSE(p.leader.channel.ends_with(":0"));
        if (fixed)
        {
            CHECK(p.leader.channel == "aeron:udp?endpoint=127.0.0.1:" + std::to_string(port));
        }
        REQUIRE(p.until([&] { return p.reader.stream.connected(); }));
        p.leader.send(snapshot(7, 100));
        REQUIRE(p.until([&] { return p.reader.at(100); }));
        CHECK(p.reader.ladder().bestBid() == BID - M);
        CHECK(p.reader.ladder().bestAsk() == ASK - 20 * M);
    }
}

TEST_CASE("MarketDataAeronTest.twoReadersOnOneDriverGetOnlyTheirOwnFrames")
{
    // two processes on one host: the same driver, the same configured channel with port 0
    Pair a(0);
    Pair b(0);
    a.open();
    b.open();
    CHECK(a.leader.channel != b.leader.channel);
    const auto both = [&](const std::function<bool()> &done) {
        return a.until([&] {
            b.leader.doWork();
            b.reader.doWork();
            return done();
        });
    };
    a.leader.send(snapshot(7, 100));
    b.leader.send(snapshot(7, 5'000, BID + 50 * M, ASK + 50 * M));
    for (int i = 0; i < 50; i++)
    {
        a.leader.send(smallDelta(7, 100 + i, 101 + i, 700 + i));
        b.leader.send(snapshot(7, 5'001 + i, BID + 50 * M, ASK + 50 * M));
    }
    REQUIRE(both([&] { return a.reader.at(150) && b.reader.at(5'050); }));
    // the next session of the one leaves the other alone
    a.reader.session.close();
    a.reader.doWork();
    a.reader.session.connect();
    REQUIRE(both([&] { return a.reader.session.isConnected() && a.leader.session == 902; }));
    a.leader.heartbeat();
    REQUIRE(both([&] { return a.reader.stream.live(); }));
    a.leader.send(snapshot(7, 200));
    b.leader.send(snapshot(7, 5'100, BID + 50 * M, ASK + 50 * M));
    REQUIRE(both([&] { return a.reader.at(200) && b.reader.at(5'100); }));
    a.run(200);
    b.run(200);
    CHECK(a.reader.stream.counters().frames == 52);
    CHECK(b.reader.stream.counters().frames == 52);
    CHECK(a.reader.ladder().bestBid() == BID - M);
    CHECK(b.reader.ladder().bestBid() == BID + 49 * M);
}

TEST_CASE("MarketDataAeronTest.theLargestDeltaArrivesWhole")
{
    Pair p(0);
    p.open();
    const Bytes delta = largestDelta(7, 100, 180);
    REQUIRE(delta.size() == 1824);
    REQUIRE(delta.size() > static_cast<std::size_t>(p.leader.stream->maxPayloadLength())); // it takes two fragments
    p.leader.send(snapshot(7, 100));
    p.leader.send(delta);
    REQUIRE(p.until([&] { return p.reader.at(180); }));
    CHECK(p.reader.longest == delta.size());
    requireLargestDeltaApplied(p.reader.ladder());
}

TEST_CASE("MarketDataAeronTest.halfAMessageIsNeverHandedOver")
{
    Pair p(0);
    p.open();
    const Bytes delta = largestDelta(7, 100, 180);
    const std::size_t first = static_cast<std::size_t>(p.leader.stream->maxPayloadLength());
    p.leader.send(snapshot(7, 100));
    REQUIRE(p.until([&] { return p.reader.at(100); }));
    const auto &counters = p.reader.stream.counters();
    REQUIRE(counters.frames == 1);

    // the first half, then a whole message of the same leader, then the lost second half
    Leader::sendFragment(*p.leader.stream, delta.data(), first, BEGIN_FRAGMENT);
    p.leader.send(smallDelta(7, 100, 101, 555));
    REQUIRE(p.until([&] { return p.reader.at(101); }));
    CHECK(counters.frames == 2);
    Leader::sendFragment(*p.leader.stream, delta.data() + first, delta.size() - first, END_FRAGMENT);
    p.run(200);
    CHECK(counters.frames == 2);
    CHECK(p.reader.at(101));

    // the first half, then the leader is gone; the next one starts with the second half of a message
    Leader::sendFragment(*p.leader.stream, delta.data(), first, BEGIN_FRAGMENT);
    p.run(200);
    p.leader.stream.reset();
    const auto next = p.leader.publication(client::MARKET_DATA_STREAM_ID);
    Leader::sendFragment(*next, delta.data() + first, delta.size() - first, END_FRAGMENT);
    p.run(200);
    CHECK(counters.frames == 2);
    CHECK(p.reader.refused == 0);
    CHECK(p.reader.at(101));
    Leader::send(*next, snapshot(8, 300));
    Leader::send(*next, largestDelta(8, 300, 380));
    REQUIRE(p.until([&] { return p.reader.at(380); }));
    CHECK(counters.frames == 4);
    requireLargestDeltaApplied(p.reader.ladder());
}

TEST_CASE("MarketDataAeronTest.anOverflowBeforeTheBindEndsInTheRightBook")
{
    // The leader sends as soon as the session exists and the reader is not bound yet. The stream fills up, the leader
    // is back-pressured, drops what it cannot send and stays silent until its next snapshot goes through.
    Pair p(0);
    REQUIRE(p.until([&] { return p.reader.session.isConnected() && p.leader.stream; }));
    std::int64_t version = 100;
    std::int64_t quantity = 0;
    bool owed = false;
    int dropped = 0;
    p.leader.send(snapshot(7, version));
    const auto publish = [&] {
        quantity++;
        const Bytes delta = smallDelta(7, version, version + 1, quantity);
        version++;
        if (owed || Leader::offer(*p.leader.stream, delta) < 0)
        {
            owed = true;
            dropped++;
        }
    };
    // the owed snapshot, retried each turn: the book as it is now, not as it was at the drop
    const auto repair = [&] {
        if (owed)
        {
            Bytes now = snapshot(7, version);
            std::memcpy(now.data() + 8 + 44 + 4 + 8, &quantity, 8); // the best bid's quantity
            owed = Leader::offer(*p.leader.stream, now) < 0;
        }
        return p.reader.at(version);
    };
    for (int i = 0; i < 2'000; i++)
    {
        publish();
        p.leader.doWork();
        p.reader.doWork();
    }
    REQUIRE(dropped > 0);
    CHECK(p.reader.stream.counters().frames == 0); // unbound: nothing was read
    CHECK(p.reader.ladder().state() == fwd::LadderState::EMPTY);

    p.leader.heartbeat();
    REQUIRE(p.until(repair)); // 10 s at most
    CHECK(p.reader.ladder().bid(0).quantity == quantity);
    for (int i = 0; i < 100; i++)
    {
        publish();
        p.leader.doWork();
        p.reader.doWork();
    }
    REQUIRE(p.until(repair));
    CHECK(p.reader.ladder().bid(0).quantity == quantity);
    CHECK(p.reader.refused == 0);
}

TEST_CASE("MarketDataAeronTest.aNewSubscriptionOnTheSameSessionGetsTheStreamAgain")
{
    // The reader closes its market data subscription and adds another one while the leader keeps its publication and
    // goes on sending. The session does not notice.
    for (const bool fixed : { false, true })
    {
        CAPTURE(fixed);
        Pair p(fixed ? freePort() : 0);
        p.open();
        p.leader.send(snapshot(7, 100));
        REQUIRE(p.until([&] { return p.reader.at(100); }));
        const auto stream = p.leader.stream;
        std::int64_t version = 100;
        for (int round = 0; round < 5; round++)
        {
            CAPTURE(round);
            p.leader.send(smallDelta(7, version, version + 1, 500)); // may arrive or not: the ladder starts again
            version++;
            p.reader.stream.renew();
            CHECK_FALSE(p.reader.stream.live());
            REQUIRE(p.until([&] { return p.reader.stream.live() && p.reader.stream.connected(); }));
            CHECK(p.reader.ladder().state() == fwd::LadderState::EMPTY);
            version += 10;
            p.leader.send(snapshot(7, version));
            p.leader.send(smallDelta(7, version, version + 1, 600 + round));
            version++;
            REQUIRE(p.until([&] { return p.reader.at(version); }));
            CHECK(p.reader.ladder().bid(0).quantity == 600 + round);
        }
        p.leader.heartbeat();
        p.run(200);
        CHECK(p.reader.session.isConnected());
        CHECK(p.reader.session.sessionEpoch() == 1);
        CHECK(p.reader.session.counters().sessionsClosed == 0);
        CHECK(p.leader.session == 901);
        CHECK(p.leader.stream == stream);
        CHECK(stream->isConnected());
    }
}

TEST_CASE("MarketDataAeronTest.anOldLeaderOnTheSamePortReachesNoLadder")
{
    // A fixed port: the leader of term 7 was cut off, still holds its publication and goes on sending to the address
    // the new session uses.
    Pair p(freePort());
    p.open();
    p.leader.send(snapshot(7, 100));
    REQUIRE(p.until([&] { return p.reader.at(100); }));
    const auto old = p.leader.stream;
    p.leader.term = 8;
    p.reader.session.close();
    p.reader.doWork();
    p.reader.session.connect();
    REQUIRE(p.until([&] { return p.reader.session.isConnected() && p.leader.session == 902; }));
    p.leader.heartbeat();
    REQUIRE(p.until([&] { return p.reader.stream.live() && old->isConnected(); }));
    REQUIRE(p.reader.stream.currentTerm() == 8);
    // both send, the old one a book that would fit
    const std::uint64_t before = p.reader.stream.counters().staleTermDropped;
    p.leader.send(snapshot(8, 200));
    for (int i = 0; i < 50; i++)
    {
        Leader::send(*old, snapshot(7, 100 + i, BID + 50 * M, ASK + 50 * M));
        p.leader.send(smallDelta(8, 200 + i, 201 + i, 700 + i));
        p.leader.doWork();
        p.reader.doWork();
    }
    REQUIRE(p.until([&] { return p.reader.stream.counters().staleTermDropped == before + 50 && p.reader.at(250); }));
    CHECK(p.reader.ladder().bestBid() == BID - M);
    CHECK(p.reader.ladder().bid(0).quantity == 749);
}

TEST_CASE("MarketDataAeronTest.noAllocationAfterTheWarmUp")
{
    Pair p(0);
    p.open();
    p.leader.send(snapshot(7, 100));
    p.leader.send(largestDelta(7, 100, 180));
    REQUIRE(p.until([&] { return p.reader.at(180); }));
    std::uint64_t allocations = 0;
    std::int64_t version = 180;
    for (int i = 0; i < 2'000; i++)
    {
        p.leader.send(snapshot(7, version + 1));
        p.leader.send(largestDelta(7, version + 1, version + 81));
        version += 81;
        const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (!p.reader.at(version))
        {
            REQUIRE(std::chrono::steady_clock::now() < end);
            t_allocations = 0;
            t_count = true;
            p.reader.doWork();
            t_count = false;
            allocations += t_allocations;
        }
    }
    CHECK(p.reader.stream.counters().accepted == 4'002);
    CHECK(allocations == 0);
    // the counter counts
    t_allocations = 0;
    t_count = true;
    void *volatile probe = std::malloc(100);
    t_count = false;
    std::free(probe);
    CHECK(t_allocations == 1);
}
