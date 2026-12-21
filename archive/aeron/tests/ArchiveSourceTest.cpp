// ArchiveSource without an archive: the re-entrancy guard is checked
// before any C call and ends the process with exit 70; an exception escaping the
// owner's invoker ends it with exit 70 too (never 134); archive error codes map to the classes
// the follow policy acts on (4.3 step 6).
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest/doctest.h"

#include "cluster_tools/archive/aeron/ArchiveSource.h"

#include "aeron_archive_client_error.h"

#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <stdexcept>

using namespace cluster_tools::archive;
using namespace cluster_tools::archive::aeron_archive;
using cluster_tools::client::aeron_transport::AeronFatalMonitor;

namespace {

ArchiveSourceConfig config()
{
    ArchiveSourceConfig c;
    c.identity = SourceIdentity{ "127.0.0.1:9010", 4010, 4001, "aeron:ipc" };
    c.localHost = "127.0.0.1";
    c.replayStreamId = 9101;
    return c;
}

int exitStatusOf(const std::function<void()> &child)
{
    const pid_t pid = ::fork();
    REQUIRE(pid >= 0);
    if (0 == pid)
    {
        child();
        std::_Exit(0); // the guard did not end the process
    }
    int status = 0;
    REQUIRE(::waitpid(pid, &status, 0) == pid);
    if (WIFSIGNALED(status))
    {
        return 128 + WTERMSIG(status);
    }
    return WEXITSTATUS(status);
}

}

TEST_CASE("ArchiveSourceTest.reentryFromInvokerExits70")
{
    SUBCASE("injected exit action: the guard fires before any C call")
    {
        std::string exitMessage;
        ArchiveMetrics metrics;
        auto monitor = std::make_shared<AeronFatalMonitor>([](const std::string &) {});
        ArchiveSource source(config(), nullptr, monitor, nullptr, &metrics, {},
            [&](const std::string &message) { exitMessage = message; });
        // An archive call from inside an archive call (what an owner invoker calling the archive does).
        CHECK_THROWS_AS(source.runAsArchiveCallForTest([&] { source.list(); }), std::logic_error);
        CHECK(exitMessage.find("re-entered") != std::string::npos);
        exitMessage.clear();
        CHECK_THROWS_AS(source.runAsArchiveCallForTest([&] { source.probe(1); }), std::logic_error);
        CHECK_FALSE(exitMessage.empty());
        exitMessage.clear();
        source.runAsArchiveCallForTest([&] { source.stopReplay(1); });
        CHECK_FALSE(exitMessage.empty());
        // outside a call the same methods are fine (no archive: a NOT_CONNECTED answer)
        exitMessage.clear();
        CHECK(source.list().error.kind == ArchiveErrorKind::NOT_CONNECTED);
        CHECK(exitMessage.empty());
    }
    SUBCASE("the real exit action: exit status 70")
    {
        const int status = exitStatusOf([] {
            auto monitor = std::make_shared<AeronFatalMonitor>([](const std::string &) {});
            ArchiveSource source(config(), nullptr, monitor, nullptr, nullptr);
            source.runAsArchiveCallForTest([&] { source.list(); });
        });
        CHECK(status == 70);
    }
}

TEST_CASE("ArchiveSourceTest.invokerExceptionExits70NotAbort")
{
    const int status = exitStatusOf([] {
        auto monitor = std::make_shared<AeronFatalMonitor>([](const std::string &) {});
        ArchiveSource source(config(), nullptr, monitor, [] { throw std::runtime_error("owner bug"); }, nullptr);
        source.invokeOwnerForTest(); // exactly as aeron_archive_context_invoke_aeron_client calls it
    });
    CHECK(status == 70);
}

TEST_CASE("ArchiveSourceTest.archiveErrorCodesMapToPolicyClasses")
{
    using aeron::util::ArchiveException;
    auto kind = [](int code, const std::string &message = "x") {
        return classifyArchiveError(ArchiveException(message, SOURCEINFO, code), false).kind;
    };
    CHECK(kind(-AERON_ARCHIVE_ERROR_CODE_INVALID_POSITION) == ArchiveErrorKind::INVALID_POSITION);
    CHECK(kind(-AERON_ARCHIVE_ERROR_CODE_UNKNOWN_RECORDING) == ArchiveErrorKind::UNKNOWN_RECORDING);
    CHECK(kind(-AERON_ARCHIVE_ERROR_CODE_MAX_REPLAYS) == ArchiveErrorKind::MAX_REPLAYS);
    CHECK(kind(-AERON_ARCHIVE_ERROR_CODE_STORAGE_SPACE) == ArchiveErrorKind::STORAGE_SPACE);
    CHECK(kind(ETIMEDOUT) == ArchiveErrorKind::TIMEOUT);
    CHECK(kind(-11, "subscription to archive is not connected") == ArchiveErrorKind::NOT_CONNECTED);
    CHECK(kind(-AERON_ARCHIVE_ERROR_CODE_GENERIC) == ArchiveErrorKind::GENERIC);
    // the fatal monitor wins over any code
    CHECK(classifyArchiveError(ArchiveException("x", SOURCEINFO, ETIMEDOUT), true).kind == ArchiveErrorKind::FATAL);
}

TEST_CASE("ArchiveSourceTest.channelsCarryTheLocalHost")
{
    CHECK(udpChannel("10.0.0.9", "0") == "aeron:udp?endpoint=10.0.0.9:0");
    CHECK(udpChannel("fd00::9", "0") == "aeron:udp?endpoint=[fd00::9]:0");
}

TEST_CASE("ArchiveSourceTest.archiveHelloAndProof")
{
    std::vector<std::uint8_t> frame = { 1, 1, 11, 0, 0, 0 };
    frame.insert(frame.end(), 32, 0xc1);
    auto supplier = credentialsSupplier(frame);
    const auto first = supplier.m_encodedCredentials();
    const auto second = supplier.m_encodedCredentials();
    const unsigned char hello[] = { 2, 1, 11, 0, 0, 0 };
    REQUIRE(first.second == 6);
    REQUIRE(second.second == 6);
    CHECK(first.first != second.first);
    CHECK(0 == std::memcmp(first.first, hello, 6));
    CHECK(0 == std::memcmp(second.first, hello, 6));
    char challenge[54] = "OE-ARCH2";
    std::memcpy(challenge + 8, hello, 6);
    const auto proof = supplier.m_onChallenge({ challenge, 54 });
    const unsigned char expected[] = { 36, 109, 3, 12, 55, 147, 93, 233, 160, 122, 165, 54, 148, 99, 61, 117, 236, 11, 22, 60, 237, 154, 181, 172, 130, 78, 124, 114, 91, 87, 68, 7 };
    REQUIRE(proof.second == 32);
    CHECK(0 == std::memcmp(proof.first, expected, 32));
    supplier.m_onFree(proof);
    challenge[9] = 4;
    CHECK(supplier.m_onChallenge({ challenge, 54 }).second == 0);
    challenge[9] = 1;
    std::memcpy(challenge, "OE-AUTH2", 8);
    CHECK(supplier.m_onChallenge({ challenge, 54 }).second == 0);
    supplier.m_onFree(first);
    supplier.m_onFree(second);
    const auto challenged = supplier.m_onChallenge({ "x", 1 });
    CHECK(challenged.first == nullptr);
    CHECK(challenged.second == 0);

    const auto none = credentialsSupplier({}).m_encodedCredentials();
    CHECK(none.first == nullptr);
    CHECK(none.second == 0);
}

// A reader never sends StopReplay, connected or not; without credentials the call is the old request (nothing to
// stop when not connected). Without an archive only the not-connected path is reachable here; the connected reader
// path is the integration scenario authenticatedReaderFollowsWithoutStopReplay.
TEST_CASE("ArchiveSourceTest.stopReplayWithoutArchiveSendsNothing")
{
    ArchiveMetrics metrics;
    auto monitor = std::make_shared<AeronFatalMonitor>([](const std::string &) {});
    ArchiveSourceConfig c = config();
    c.credentials.assign(38, 0xc1);
    ArchiveSource reader(c, nullptr, monitor, nullptr, &metrics, {}, [](const std::string &) {});
    reader.stopReplay(7);
    CHECK(reader.stopReplayRequests() == 0);
    CHECK(reader.config().credentials.size() == 38);
}

// A credentialed source (a reader) backs off at least READER_RECONNECT_BACKOFF (the archive's replay connect
// timeout) before it reconnects; an uncredentialed one keeps its setting; a longer setting is kept.
TEST_CASE("ArchiveSourceTest.readerBackoffCoversTheReplayConnectTimeout")
{
    FollowSettings settings; // backoff 1 s
    ArchiveSourceConfig reader = config();
    reader.credentials.assign(38, 0xc1);
    CHECK(sourceFollowSettings(settings, reader).backoff == READER_RECONNECT_BACKOFF);
    CHECK(READER_RECONNECT_BACKOFF >= std::chrono::milliseconds(5'000));
    CHECK(sourceFollowSettings(settings, config()).backoff == std::chrono::milliseconds(1'000));
    settings.backoff = std::chrono::milliseconds(7'000);
    CHECK(sourceFollowSettings(settings, reader).backoff == std::chrono::milliseconds(7'000));
}

TEST_CASE("ArchiveSourceTest.wipeClearsTheBytes")
{
    std::vector<std::uint8_t> bytes(38, 0xc1);
    const std::uint8_t *data = bytes.data();
    wipe(bytes);
    CHECK(bytes.empty());
    CHECK(bytes.capacity() >= 38);
    CHECK(data[0] == 0); // the buffer is still owned (clear keeps the capacity) and now zero
    CHECK(data[37] == 0);
}
