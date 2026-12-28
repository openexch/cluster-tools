// A batch of datagrams the network takes only in part (Aeron issue 2284): the sender position has to move past what went
// out. A driver without that sends the head of the batch again in every duty cycle and never sleeps. It never reaches
// the idle branch in which it notices that the receiver is gone either, so the publication stays connected for good.
//
//   PartialSend.aPublicationWhoseReceiverIsGoneEnds
//       The receiver connects and closes its socket. On one host the kernel answers the next datagram with "connection
//       refused" at once, so sendmmsg takes one datagram of each batch. The publication must send what its window allows
//       and then lose its connection.
//   PartialSend.oneFailingDestinationDoesNotHoldTheOthers
//       Two destinations, as a cluster leader's log has one for each follower. Every send to one of them fails (EPERM,
//       what a local firewall rule gives). The other must get everything, once, and the driver must report the failure.
//   PartialSend.whatWentOutIsNotSentAgain, PartialSend.aResponseIsNotSentAgain
//       The network takes half of each batch. Every datagram has to arrive once: not again, and none left out.
//   PartialSend.theDestinationThatTookMostDecides
//       One of two destinations takes half of each batch. The other took all of it and must not get it again.
//   PartialSend.withoutADestinationThePositionStillMoves
//       The last destination is removed while the publication still counts as connected.
//   PartialSend.aDestinationThatWorksAgainCatchesUp
//       Real receivers, destinations added by hand and by the receivers themselves. One fails while less than half a
//       term is sent. When it works again it asks for what it missed and gets it.
//
// Settings (environment, each with a default; a malformed value fails the test, it is never replaced by the default):
//   CT_PARTIAL_SEND_WAIT_MS       10000     how long a state may take to be reached
//   CT_PARTIAL_SEND_AERON_PARENT  /dev/shm  the parent of the driver's per-run directory
#include "DriverRig.h"

#include <atomic>
#include <map>
#include <set>
#include <vector>

using namespace ct_aeron_driver_test;

namespace {

constexpr std::int32_t STREAM_ID = 1002;
constexpr std::int32_t WINDOW = 32 * 1024;
constexpr std::uint64_t CONNECTION_TIMEOUT_NS = 1'000'000'000ULL;
constexpr const char *MANUAL = "aeron:udp?term-length=256k|mtu=1408|control-mode=manual|control=127.0.0.1:0";
constexpr int MAX_COPIES = 5; // of one datagram: a heartbeat or a setup may repeat, a loop sends thousands

// ---- the seam: what the network does with the sends to one port, or with one stream wherever it goes

std::atomic<std::uint16_t> g_failingPort{0};  // every send fails
std::atomic<std::uint16_t> g_halvingPort{0};  // a batch is taken by half
std::atomic<std::int32_t> g_halvingStream{0}; // the same, by stream: a response goes to a port nobody chose
std::atomic<int> g_failures{0};
std::atomic<int> g_halved{0};
std::atomic<int> g_streamDatagrams{0}; // data of g_halvingStream that went out
std::atomic<int> g_streamRepeats{0};   // of those, how many went out before
std::set<std::int32_t> g_streamOffsets; // touched by the driver's thread only

void resetSeam()
{
    g_failingPort.store(0);
    g_halvingPort.store(0);
    g_halvingStream.store(0);
    g_failures.store(0);
    g_halved.store(0);
    g_streamDatagrams.store(0);
    g_streamRepeats.store(0);
    g_streamOffsets.clear();
}

extern "C" int ctPartialSendInit(void **state, aeron_driver_context_t *, aeron_udp_channel_transport_affinity_t)
{
    *state = nullptr;
    return 0;
}

bool dataFrame(const struct iovec &datagram, aeron_data_header_t *header)
{
    if (datagram.iov_len < sizeof(*header))
    {
        return false;
    }
    std::memcpy(header, datagram.iov_base, sizeof(*header));
    return header->frame_header.type == AERON_HDR_TYPE_DATA && header->frame_header.frame_length > 0;
}

extern "C" int ctPartialSendSend(
    void *, aeron_udp_channel_outgoing_interceptor_t *delegate, aeron_udp_channel_transport_t *transport,
    struct sockaddr_storage *address, struct iovec *iov, size_t iovLength, int64_t *bytesSent)
{
    const std::uint16_t port = (address != nullptr && address->ss_family == AF_INET) ?
        ntohs(reinterpret_cast<const sockaddr_in *>(address)->sin_port) : 0;
    if (port != 0 && port == g_failingPort.load())
    {
        g_failures.fetch_add(1);
        AERON_SET_ERR(EPERM, "%s", "failed to sendmmsg (injected by ct_aeron_driver_tests)");
        return -1;
    }
    aeron_data_header_t header{};
    const bool stream = dataFrame(iov[0], &header) && header.stream_id == g_halvingStream.load();
    if (iovLength > 1 && (stream || (port != 0 && port == g_halvingPort.load())))
    {
        g_halved.fetch_add(1);
        iovLength /= 2;
    }
    if (stream)
    {
        for (size_t i = 0; i < iovLength; ++i)
        {
            if (dataFrame(iov[i], &header))
            {
                g_streamDatagrams.fetch_add(1);
                g_streamRepeats.fetch_add(g_streamOffsets.insert(header.term_offset).second ? 0 : 1);
            }
        }
    }
    return delegate->outgoing_send_func(
        delegate->interceptor_state, delegate->next_interceptor, transport, address, iov, iovLength, bytesSent);
}

// ---- the other side: a socket that takes data and answers a setup frame with its window

struct FakeReceiver
{
    int fd = -1;
    std::uint16_t port = 0;
    std::map<std::int32_t, int> copies; // term offset of a data frame -> how often it came
    std::int64_t bytes = 0;             // of the frames that came for the first time

    FakeReceiver()
    {
        fd = boundUdpSocket(0, &port);
        REQUIRE_MESSAGE(fd >= 0, "receiver socket: " << std::strerror(errno));
    }
    ~FakeReceiver() { leave(); }

    void leave()
    {
        if (fd >= 0)
        {
            ::close(fd);
            fd = -1;
        }
    }

    void poll()
    {
        std::uint8_t buffer[8192];
        sockaddr_in from{};
        socklen_t length = sizeof(from);
        for (int i = 0; i < 256; ++i)
        {
            const ssize_t n =
                ::recvfrom(fd, buffer, sizeof(buffer), MSG_DONTWAIT, reinterpret_cast<sockaddr *>(&from), &length);
            if (n < static_cast<ssize_t>(sizeof(aeron_frame_header_t)))
            {
                return;
            }
            aeron_frame_header_t header;
            std::memcpy(&header, buffer, sizeof(header));
            if (header.type == AERON_HDR_TYPE_SETUP)
            {
                aeron_setup_header_t setup;
                std::memcpy(&setup, buffer, sizeof(setup));
                answer(setup, from);
            }
            else if (header.type == AERON_HDR_TYPE_DATA && header.frame_length > 0)
            {
                aeron_data_header_t data;
                std::memcpy(&data, buffer, sizeof(data));
                if (++copies[data.term_offset] == 1)
                {
                    bytes += n;
                }
            }
        }
    }

    void answer(const aeron_setup_header_t &setup, const sockaddr_in &to) const
    {
        aeron_status_message_header_t sm{};
        sm.frame_header.frame_length = sizeof(sm);
        sm.frame_header.version = AERON_FRAME_HEADER_VERSION;
        sm.frame_header.type = AERON_HDR_TYPE_SM;
        sm.session_id = setup.session_id;
        sm.stream_id = setup.stream_id;
        sm.consumption_term_id = setup.active_term_id;
        sm.consumption_term_offset = 0;
        sm.receiver_window = WINDOW;
        sm.receiver_id = port;
        ::sendto(fd, &sm, sizeof(sm), 0, reinterpret_cast<const sockaddr *>(&to), sizeof(to));
    }

    int mostCopies() const
    {
        int most = 0;
        for (const auto &[offset, count] : copies)
        {
            most = std::max(most, count);
        }
        return most;
    }
};

struct Run
{
    DriverAndClient process;
    aeron_exclusive_publication_t *publication = nullptr;
    std::chrono::milliseconds wait{setting("CT_PARTIAL_SEND_WAIT_MS", 10000)};

    void start(bool withSeam)
    {
        process.prepare(textSetting("CT_PARTIAL_SEND_AERON_PARENT", "/dev/shm") + "/ct-aeron-partial-" +
            std::to_string(::getpid()));
        aeron_driver_context_set_publication_connection_timeout_ns(process.driverContext, CONNECTION_TIMEOUT_NS);
        if (withSeam)
        {
            aeron_udp_channel_interceptor_bindings_t *bindings = nullptr;
            // freed by aeron_driver_context_close
            REQUIRE(aeron_alloc(reinterpret_cast<void **>(&bindings), sizeof(*bindings)) == 0);
            bindings->outgoing_init_func = ctPartialSendInit;
            bindings->outgoing_send_func = ctPartialSendSend;
            bindings->meta_info.name = "ct-fail-one-destination";
            bindings->meta_info.type = "interceptor";
            REQUIRE(aeron_driver_context_set_udp_channel_outgoing_interceptors(process.driverContext, bindings) == 0);
        }
        process.start();
    }

    template <typename F> bool until(F done) const
    {
        const auto end = Clock::now() + wait;
        while (!done())
        {
            if (Clock::now() > end)
            {
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return true;
    }

    void publish(const std::string &channel, std::int32_t streamId = STREAM_ID)
    {
        aeron_async_add_exclusive_publication_t *adding = nullptr;
        REQUIRE(aeron_async_add_exclusive_publication(&adding, process.client, channel.c_str(), streamId) == 0);
        int added = 0;
        REQUIRE(until([&] { return (added = aeron_async_add_exclusive_publication_poll(&publication, adding)) != 0; }));
        REQUIRE_MESSAGE(added == 1, "publication " << channel << ": " << aeron_errmsg());
    }

    void addDestination(std::uint16_t port)
    {
        const std::string channel = "aeron:udp?endpoint=127.0.0.1:" + std::to_string(port);
        aeron_async_destination_t *adding = nullptr;
        REQUIRE(aeron_exclusive_publication_async_add_destination(&adding, process.client, publication, channel.c_str()) == 0);
        int added = 0;
        REQUIRE(until([&] { return (added = aeron_exclusive_publication_async_destination_poll(adding)) != 0; }));
        REQUIRE_MESSAGE(added == 1, "destination " << channel << ": " << aeron_errmsg());
    }

    void removeDestination(std::uint16_t port)
    {
        const std::string channel = "aeron:udp?endpoint=127.0.0.1:" + std::to_string(port);
        aeron_async_destination_t *removing = nullptr;
        REQUIRE(aeron_exclusive_publication_async_remove_destination(&removing, process.client, publication, channel.c_str()) == 0);
        int removed = 0;
        REQUIRE(until([&] { return (removed = aeron_exclusive_publication_async_destination_poll(removing)) != 0; }));
        REQUIRE_MESSAGE(removed == 1, "destination " << channel << ": " << aeron_errmsg());
    }

    aeron_subscription_t *subscribe(const std::string &channel, std::int32_t streamId)
    {
        aeron_async_add_subscription_t *adding = nullptr;
        REQUIRE(aeron_async_add_subscription(
            &adding, process.client, channel.c_str(), streamId, nullptr, nullptr, nullptr, nullptr) == 0);
        aeron_subscription_t *subscription = nullptr;
        int added = 0;
        REQUIRE(until([&] { return (added = aeron_async_add_subscription_poll(&subscription, adding)) != 0; }));
        REQUIRE_MESSAGE(added == 1, "subscription " << channel << ": " << aeron_errmsg());
        return subscription;
    }

    bool connected() const { return aeron_exclusive_publication_is_connected(publication); }

    // One message of many datagrams, so that the driver finds a batch.
    std::int64_t offer(size_t length = 16 * 1024)
    {
        const std::vector<std::uint8_t> message(length, 7);
        std::int64_t position = 0;
        REQUIRE_MESSAGE(until([&] {
            position = aeron_exclusive_publication_offer(publication, message.data(), message.size(), nullptr, nullptr);
            return position > 0; }), "offer: " << position);
        return position;
    }

    std::int64_t counter(std::int32_t id) const
    {
        return *aeron_counters_reader_addr(aeron_counters_reader(process.client), id);
    }

    std::int64_t shortSends() const { return counter(AERON_SYSTEM_COUNTER_ID_SHORT_SENDS); }

    std::int64_t senderPosition() const
    {
        aeron_publication_constants_t constants{};
        REQUIRE(aeron_exclusive_publication_constants(publication, &constants) == 0);
        const std::int32_t id = aeron_counters_reader_find_by_type_id_and_registration_id(
            aeron_counters_reader(process.client), AERON_COUNTER_SENDER_POSITION_TYPE_ID, constants.registration_id);
        REQUIRE(id != AERON_NULL_COUNTER_ID);
        return counter(id);
    }
};

// A real subscription and the bytes of the log it got, headers included, in order as Aeron gives them.
struct RealReceiver
{
    aeron_subscription_t *subscription = nullptr;
    std::int64_t position = 0;

    static void onFragment(void *self, const std::uint8_t *, size_t, aeron_header_t *header)
    {
        static_cast<RealReceiver *>(self)->position = aeron_header_position(header);
    }

    void poll()
    {
        while (aeron_subscription_poll(subscription, onFragment, this, 64) > 0)
        {
        }
    }
};

}  // namespace

TEST_CASE("PartialSend.aPublicationWhoseReceiverIsGoneEnds")
{
    Run run;
    run.start(false);
    FakeReceiver receiver;
    run.publish("aeron:udp?term-length=256k|mtu=1408|endpoint=127.0.0.1:" + std::to_string(receiver.port));
    REQUIRE_MESSAGE(run.until([&] { receiver.poll(); return run.connected(); }), "the publication never connected");

    receiver.leave();
    run.offer();
    const bool ended = run.until([&] { return !run.connected(); });
    const std::int64_t before = run.shortSends();
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    const std::int64_t after = run.shortSends();
    MESSAGE("short sends " << before << ", 200 ms later " << after);
    // without a short send the case would prove nothing
    REQUIRE_MESSAGE(before > 0, "no batch was taken in part: the kernel did not refuse a datagram");
    CHECK_MESSAGE(ended, "the publication still counts the receiver that is gone as connected after "
        << run.wait.count() << " ms");
    CHECK_MESSAGE(after == before, "the driver goes on sending to nobody: " << after - before << " short sends in 200 ms");
}

TEST_CASE("PartialSend.oneFailingDestinationDoesNotHoldTheOthers")
{
    FakeReceiver good;
    FakeReceiver bad;
    resetSeam();
    g_failingPort.store(bad.port);
    Run run;
    run.start(true);
    run.publish(MANUAL);
    run.addDestination(good.port);
    run.addDestination(bad.port);
    REQUIRE_MESSAGE(run.until([&] { good.poll(); return run.connected(); }), "the publication never connected");

    const std::int64_t position = run.offer();
    const bool complete = run.until([&] { good.poll(); return good.bytes >= position; });
    const auto quiet = Clock::now() + std::chrono::milliseconds(200);
    while (Clock::now() < quiet)
    {
        good.poll();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    const std::int64_t reported = run.counter(AERON_SYSTEM_COUNTER_ID_ERRORS);
    MESSAGE("failed sends " << g_failures.load() << ", got " << good.bytes << " of " << position
        << " bytes, one datagram at most " << good.mostCopies() << " times");
    REQUIRE_MESSAGE(g_failures.load() > 0, "the seam never fired: no send went to the failing destination");
    CHECK_MESSAGE(complete, "the good destination got " << good.bytes << " of " << position << " bytes");
    CHECK_MESSAGE(good.mostCopies() <= MAX_COPIES, "the same datagram was sent " << good.mostCopies() << " times");
    CHECK_MESSAGE(reported > 0, "sends fail and the driver's error counter stands at 0");
}

TEST_CASE("PartialSend.whatWentOutIsNotSentAgain")
{
    FakeReceiver receiver;
    resetSeam();
    g_halvingPort.store(receiver.port);
    Run run;
    run.start(true);
    run.publish("aeron:udp?term-length=256k|mtu=1408|endpoint=127.0.0.1:" + std::to_string(receiver.port));
    REQUIRE_MESSAGE(run.until([&] { receiver.poll(); return run.connected(); }), "the publication never connected");

    const std::int64_t position = run.offer();
    const bool complete = run.until([&] { receiver.poll(); return receiver.bytes >= position; });
    REQUIRE_MESSAGE(g_halved.load() > 0, "the seam never fired: no batch was taken by half");
    CHECK_MESSAGE(complete, "datagrams were left out: " << receiver.bytes << " of " << position << " bytes came");
    CHECK_MESSAGE(receiver.mostCopies() == 1, "a datagram that went out came " << receiver.mostCopies() << " times");
}

TEST_CASE("PartialSend.aResponseIsNotSentAgain")
{
    constexpr std::int32_t RESPONSE_STREAM_ID = 1003;
    std::uint16_t requestPort = 0;
    std::uint16_t controlPort = 0;
    const int first = boundUdpSocket(0, &requestPort);
    const int second = boundUdpSocket(0, &controlPort);
    ::close(first);
    ::close(second);
    const std::string control = "|control=127.0.0.1:" + std::to_string(controlPort);
    const std::string request = "aeron:udp?endpoint=127.0.0.1:" + std::to_string(requestPort);

    resetSeam();
    g_halvingStream.store(RESPONSE_STREAM_ID);
    Run run;
    run.start(true);
    aeron_subscription_t *requests = run.subscribe(request, STREAM_ID);
    RealReceiver responses;
    responses.subscription = run.subscribe("aeron:udp?control-mode=response" + control, RESPONSE_STREAM_ID);
    aeron_subscription_constants_t subscribed{};
    REQUIRE(aeron_subscription_constants(responses.subscription, &subscribed) == 0);
    run.publish(request + "|term-length=64k|response-correlation-id=" + std::to_string(subscribed.registration_id));
    REQUIRE_MESSAGE(run.until([&] { return aeron_subscription_image_count(requests) == 1; }), "the request never arrived");
    aeron_image_t *image = aeron_subscription_image_at_index(requests, 0);
    aeron_image_constants_t arrived{};
    REQUIRE(aeron_image_constants(image, &arrived) == 0);
    aeron_subscription_image_release(requests, image);
    run.publish("aeron:udp?term-length=256k|mtu=1408|control-mode=response" + control + "|response-correlation-id=" +
        std::to_string(arrived.correlation_id), RESPONSE_STREAM_ID);
    REQUIRE_MESSAGE(run.until([&] { return run.connected(); }), "the response never connected");

    const std::int64_t position = run.offer();
    const bool complete = run.until([&] { responses.poll(); return responses.position >= position; });
    MESSAGE("batches taken by half " << g_halved.load() << ", datagrams " << g_streamDatagrams.load() << ", sent before "
        << g_streamRepeats.load());
    REQUIRE_MESSAGE(g_halved.load() > 0, "the seam never fired: no batch was taken by half");
    CHECK_MESSAGE(complete, "the response stands at " << responses.position << " of " << position);
    CHECK_MESSAGE(g_streamRepeats.load() == 0, g_streamRepeats.load() << " datagrams of the response went out again");
}

TEST_CASE("PartialSend.theDestinationThatTookMostDecides")
{
    FakeReceiver whole;
    FakeReceiver half;
    resetSeam();
    g_halvingPort.store(half.port);
    Run run;
    run.start(true);
    run.publish(MANUAL);
    run.addDestination(whole.port);
    run.addDestination(half.port);
    REQUIRE_MESSAGE(run.until([&] { whole.poll(); half.poll(); return run.connected(); }), "the publication never connected");

    // The driver starts each batch at the next destination in turn, so several batches see both orders.
    bool complete = true;
    for (int i = 0; i < 6 && complete; ++i)
    {
        const std::int64_t position = run.offer(4 * 1024);
        complete = run.until([&] { whole.poll(); half.poll(); return whole.bytes >= position; });
    }
    REQUIRE_MESSAGE(g_halved.load() > 1, "the seam fired " << g_halved.load() << " times");
    CHECK_MESSAGE(complete, "the destination that takes everything did not get everything");
    CHECK_MESSAGE(whole.mostCopies() == 1, "it got a datagram " << whole.mostCopies() << " times because of the other one");
}

TEST_CASE("PartialSend.withoutADestinationThePositionStillMoves")
{
    FakeReceiver receiver;
    resetSeam();
    Run run;
    run.start(true);
    run.publish(MANUAL);
    run.addDestination(receiver.port);
    REQUIRE_MESSAGE(run.until([&] { receiver.poll(); return run.connected(); }), "the publication never connected");

    run.removeDestination(receiver.port);
    const std::int64_t position = run.offer();
    CHECK_MESSAGE(run.until([&] { return run.senderPosition() >= position; }),
        "without a destination the sender stands at " << run.senderPosition() << " of " << position);
}

TEST_CASE("PartialSend.aDestinationThatWorksAgainCatchesUp")
{
    bool dynamic = false;
    SUBCASE("added by hand") { dynamic = false; }
    SUBCASE("added by the receivers") { dynamic = true; }
    std::uint16_t ports[3] = {};
    int sockets[3];
    for (int i = 0; i < 3; ++i)
    {
        sockets[i] = boundUdpSocket(0, &ports[i]);
    }
    for (const int fd : sockets)
    {
        ::close(fd);
    }
    const std::string control = "|control=127.0.0.1:" + std::to_string(ports[2]) + "|control-mode=dynamic";

    resetSeam();
    Run run;
    run.start(true);
    RealReceiver receivers[2];
    for (int i = 0; i < 2; ++i)
    {
        receivers[i].subscription = run.subscribe(
            "aeron:udp?endpoint=127.0.0.1:" + std::to_string(ports[i]) + (dynamic ? control : ""), STREAM_ID);
    }
    run.publish(dynamic ? "aeron:udp?term-length=256k|mtu=1408" + control : std::string(MANUAL));
    if (!dynamic)
    {
        run.addDestination(ports[0]);
        run.addDestination(ports[1]);
    }
    const auto pollBoth = [&] { receivers[0].poll(); receivers[1].poll(); };
    REQUIRE_MESSAGE(run.until([&] { return aeron_subscription_image_count(receivers[0].subscription) == 1 &&
        aeron_subscription_image_count(receivers[1].subscription) == 1; }), "the receivers never connected");

    g_failingPort.store(ports[1]);
    std::int64_t position = 0;
    for (int i = 0; i < 4; ++i)
    {
        position = run.offer();
        REQUIRE_MESSAGE(run.until([&] { pollBoth(); return receivers[0].position >= position; }),
            "while the other one fails, the good receiver stands at " << receivers[0].position << " of " << position);
    }
    REQUIRE_MESSAGE(g_failures.load() > 0, "the seam never fired: no send went to the failing destination");
    REQUIRE_MESSAGE(receivers[1].position == 0, "the failing destination got data");
    g_failingPort.store(0);
    CHECK_MESSAGE(run.until([&] { pollBoth(); return receivers[1].position >= position; }),
        "the destination that works again stands at " << receivers[1].position << " of " << position);
}
