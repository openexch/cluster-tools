// LogFloodTest (runtime.log_flood): a flood of log lines hides nothing that matters. The first error of a kind is
// printed in full and the rest are counted exactly; a CRITICAL record is not dropped by a full ring or a busy stderr.
#define DOCTEST_CONFIG_IMPLEMENT
#include "doctest/doctest.h"

#include <fcntl.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "cluster_tools/runtime/LogRing.h"
#include "cluster_tools/runtime/RepeatedErrorLog.h"
#include "cluster_tools/runtime/StatusBoardT.h"
#include "cluster_tools/runtime/Supervisor.h"

using namespace cluster_tools::runtime;

namespace {

using Beats = DutyHeartbeat;

struct Lines
{
    std::vector<std::string> all;
    std::int64_t nowNs = 1;
    RepeatedErrorLog log{ [this](Priority, const std::string &text) { all.push_back(text); }, [this] { return nowNs; }, false };

    unsigned long long counted(const char *containing) const
    {
        unsigned long long sum = 0;
        for (const std::string &line : all)
        {
            const std::size_t at = line.find("the same error ");
            if (std::string::npos != at && std::string::npos != line.find(containing))
            {
                sum += std::stoull(line.substr(at + 15));
            }
        }
        return sum;
    }
};

std::string invalidPosition(std::uint64_t id)
{
    return "(-1) generic error\n[aeron_archive_poll, aeron_archive_client.c:" + std::to_string(100) + "] correlationId=" +
        std::to_string(id) + " invalid position 0";
}

// A pipe nobody reads, full.
struct FullPipe
{
    int fds[2];
    FullPipe()
    {
        REQUIRE(0 == ::pipe(fds));
        ::fcntl(fds[1], F_SETFL, ::fcntl(fds[1], F_GETFL) | O_NONBLOCK);
        char junk[4096];
        std::memset(junk, 'x', sizeof(junk));
        while (::write(fds[1], junk, sizeof(junk)) > 0)
        {
        }
        ::fcntl(fds[1], F_SETFL, ::fcntl(fds[1], F_GETFL) & ~O_NONBLOCK);
    }
    ~FullPipe()
    {
        ::close(fds[0]);
        ::close(fds[1]);
    }
    // Everything in the pipe now, without the junk.
    std::string take()
    {
        ::fcntl(fds[0], F_SETFL, ::fcntl(fds[0], F_GETFL) | O_NONBLOCK);
        std::string out;
        char part[65536];
        for (ssize_t n; (n = ::read(fds[0], part, sizeof(part))) > 0;)
        {
            for (ssize_t i = 0; i < n; i++)
            {
                if ('x' != part[i])
                {
                    out += part[i];
                }
            }
        }
        return out;
    }
};

}

TEST_CASE("LogFlood.aFloodOfOneErrorIsAFewLinesAndTheExactCount")
{
    Lines l;
    const std::uint64_t flood = 650'000;
    for (std::uint64_t i = 1; i <= flood; i++)
    {
        l.nowNs += 30'000'000'000LL / static_cast<std::int64_t>(flood);
        l.log.onError(i, "AeronException", "", invalidPosition(i));
    }
    l.log.printOpenCounts();
    CHECK(l.all.size() <= 5);
    CHECK(l.all.front().find("[aeron_archive_poll") != std::string::npos); // in full
    CHECK(l.counted("invalid position") == flood - 1);
    CHECK(l.all.back().find(std::to_string(flood) + " in all") != std::string::npos);
    CHECK(l.all.back().find("correlationId=" + std::to_string(flood)) != std::string::npos);
    const std::size_t before = l.all.size();
    l.log.printOpenCounts();
    CHECK(l.all.size() == before);
}

TEST_CASE("LogFlood.interleavedKindsAreCountedApartAndANewKindIsPrintedAtOnce")
{
    Lines l;
    for (std::uint64_t i = 0; i < 1000; i++)
    {
        l.log.onError(i, "AeronException", "", invalidPosition(i));
        if (0 == i % 4)
        {
            l.log.onError(i, "AeronException", "", "(-2) no buffer\n[aeron_send, sender.c:7] stream " + std::to_string(i));
        }
    }
    CHECK(l.all.size() == 2);
    l.log.onError(1, "RegistrationException", "", invalidPosition(1)); // another type
    l.log.onError(1, "AeronException", "", "(-1) generic error\n[aeron_archive_connect, aeron_archive_client.c:100] correlationId=1 invalid position 0"); // another place
    CHECK(l.all.size() == 4);
    l.log.printOpenCounts();
    CHECK(l.counted("invalid position") == 999);
    CHECK(l.counted("no buffer") == 249);
}

TEST_CASE("LogFlood.textsThatVaryAtOnePlaceStayBoundedAndHideNoOtherPlace")
{
    Lines l;
    for (std::uint64_t i = 0; i < 100'000; i++)
    {
        std::string name;
        for (std::uint64_t n = i; n > 0; n /= 26)
        {
            name += static_cast<char>('a' + n % 26);
        }
        l.log.onError(i, "AeronException", "", "(-1) error\n[aeron_uri_parse, uri.c:9] unknown channel " + name);
    }
    CHECK(l.all.size() == RepeatedErrorLog::MAX_TEXTS_PER_PLACE + 1);
    l.log.onError(1, "AeronException", "", "(-1) error\n[aeron_other, uri.c:9] unknown channel");
    CHECK(l.all.size() == RepeatedErrorLog::MAX_TEXTS_PER_PLACE + 2);
    l.log.printOpenCounts();
    CHECK(l.counted("unknown channel") == 100'000 - RepeatedErrorLog::MAX_TEXTS_PER_PLACE - 1);
}

TEST_CASE("LogFlood.theOldestKindMakesRoomAndItsCountIsNotLost")
{
    Lines l;
    l.log.onError(1, "AeronException", "", invalidPosition(1));
    l.log.onError(2, "AeronException", "", invalidPosition(2));
    for (std::size_t i = 0; i < RepeatedErrorLog::MAX_KINDS; i++)
    {
        l.log.onError(3, "AeronException", "place " + std::to_string(i), "x");
    }
    CHECK(l.counted("invalid position") == 1);
}

TEST_CASE("LogFlood.aCountIsPrintedAlsoWhenNoFurtherErrorComes")
{
    std::mutex lock;
    std::vector<std::string> lines;
    std::atomic<std::int64_t> nowNs{ 0 }; // every reading is almost one interval later
    RepeatedErrorLog log([&](Priority, const std::string &text) {
        std::lock_guard<std::mutex> guard(lock);
        lines.push_back(text);
    }, [&nowNs] { return nowNs += RepeatedErrorLog::INTERVAL_NS - 50'000'000LL; }, true);
    log.onError(1, "AeronException", "", invalidPosition(1));
    log.onError(2, "AeronException", "", invalidPosition(2));
    std::size_t seen = 0;
    for (int i = 0; i < 500 && seen < 2; i++)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        std::lock_guard<std::mutex> guard(lock);
        seen = lines.size();
    }
    CHECK(seen == 2);
}

TEST_CASE("LogFlood.aFullRingStillTakesCriticalRecords")
{
    LogRing ring;
    for (std::size_t i = 0; i < 2 * LogRing::CAPACITY; i++)
    {
        ring.push(LogLevel::ERROR, 0, "flood %zu", i);
    }
    CHECK(ring.dropped() > 0);
    const std::uint64_t dropped = ring.dropped();
    for (std::size_t i = 0; i < LogRing::RESERVED; i++)
    {
        CHECK(ring.push(LogLevel::CRITICAL, 0, "critical %zu", i));
    }
    CHECK(ring.dropped() == dropped);
    std::size_t critical = 0;
    ring.drain([&](const LogRecord &r) { critical += LogLevel::CRITICAL == r.level ? 1 : 0; });
    CHECK(critical == LogRing::RESERVED);
}

TEST_CASE("LogFlood.aCriticalRecordWaitsForAStderrThatIsNotWritableNow")
{
    FullPipe pipe;
    NonBlockingLogWriter writer(pipe.fds[1]);
    LogRing ring;
    ring.push(LogLevel::ERROR, 0, "first");
    ring.push(LogLevel::CRITICAL, 0, "the reason");
    ring.push(LogLevel::ERROR, 0, "later");
    const std::int64_t t0 = Supervisor::monotonicNs();
    ring.drain(writer);
    ring.drain(writer);
    CHECK(Supervisor::monotonicNs() - t0 < 500'000'000LL); // main is never held
    CHECK(writer.dropped() == 1); // "first"; the critical one is still in the ring
    pipe.take();
    ring.drain(writer);
    const std::string out = pipe.take();
    CHECK(out.find("the reason") != std::string::npos);
    CHECK(out.find("later") != std::string::npos);
}

// A supervisor whose exit seam returns leaves its duty thread behind, as a real exit does. So it stays in memory for
// the rest of the process.
struct LeftBehind
{
    Beats board;
    LogRing log;
    std::vector<std::string> out;
    int exitCode = 0;
    Supervisor supervisor;

    explicit LeftBehind(Supervisor::LogWriter writer) :
        supervisor(board, log, SupervisorSettings{}, [this](int code, const std::string &why) {
            exitCode = code;
            out.push_back("exit " + std::to_string(code) + ": " + why);
        }, writer ? std::move(writer) : [this](const LogRecord &r) { out.push_back(r.text); return true; })
    {
    }
};

TEST_CASE("LogFlood.theLastLineComesAfterWhatWasHeldBack")
{
    static LeftBehind &p = *new LeftBehind(nullptr);
    p.supervisor.setBeforeLastLine([] { p.out.push_back("open counts"); });
    const int code = p.supervisor.run([]() -> int {
        p.log.push(LogLevel::CRITICAL, 0, "the duty's reason");
        throw std::runtime_error("the duty failed");
    }, nullptr);
    CHECK(code == 70);
    const std::vector<std::string> &out = p.out;
    REQUIRE(out.size() == 5);
    CHECK(out[0] == "the duty's reason");
    CHECK(out[2] == "open counts");
    CHECK(out[3].find("exit 70") != std::string::npos);
    CHECK(out[4].find("exit 70: ") == 0);
}

TEST_CASE("LogFlood.anExitWithAStuckStderrStaysShort")
{
    static FullPipe &pipe = *new FullPipe();
    static NonBlockingLogWriter &writer = *new NonBlockingLogWriter(pipe.fds[1]);
    static LeftBehind &p = *new LeftBehind([](const LogRecord &r) { return writer(r); });
    const std::int64_t t0 = Supervisor::monotonicNs();
    p.supervisor.run([]() -> int { throw std::runtime_error("the duty failed"); }, nullptr);
    CHECK(p.exitCode == 70);
    CHECK(Supervisor::monotonicNs() - t0 < 1'000'000'000LL);
}

int main(int argc, char **argv)
{
    Supervisor::blockSignals(); // before any thread, as a process does
    return doctest::Context(argc, argv).run();
}
