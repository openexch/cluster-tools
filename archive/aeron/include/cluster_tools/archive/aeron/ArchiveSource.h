#ifndef CLUSTER_TOOLS_ARCHIVE_AERON_ARCHIVE_SOURCE_H
#define CLUSTER_TOOLS_ARCHIVE_AERON_ARCHIVE_SOURCE_H

// One archive endpoint over the Aeron C archive client's cpp_wrapper:
// the FollowerLoop Port of archive/FollowerLoop.h. Async connect polled one step per iteration
// (the archive Context kept alive with the client), listRecordingsForUri, the 4.3 replay open
// (storage precheck on the driver dir of the aeron::Context in use, the port-0 subscription, its
// resolved endpoint, then startReplay), the recording probe, stopReplay, the async error poll. The connect
// request carries ArchiveSourceConfig::credentials (the reader credential of an authenticated archive).
//
// Every archive control call is bounded by the message timeout (5 s) and goes through one guard:
//   - a re-entrancy flag checked BEFORE calling into C (the C client mutex is not recursive): an
//     archive call made while one is in progress (from the owner's invoker) is a programming error
//     and ends the process with exit 70;
//   - the fatal monitor: once it fired, no Aeron object is touched again (FATAL);
//   - the call duration feeds bridge_archive_call_max_ms.
// Inside the archive wait loop the wrapper yields, then calls the owner's invoker (the only park on
// that path); the invoker is wrapped noexcept so an exception never unwinds through the C frames of
// aeron_archive_context.c, and the frame handler of the controlled poll likewise.

#include "cluster_tools/archive/ArchiveMetrics.h"
#include "cluster_tools/archive/Chain.h"
#include "cluster_tools/archive/Follow.h"
#include "cluster_tools/archive/FollowPolicy.h"
#include "cluster_tools/archive/TestSeams.h"
#include "cluster_tools/client/aeron/FatalErrors.h"

#include <Aeron.h>
#include <client/archive/AeronArchive.h>

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace cluster_tools { namespace archive { namespace aeron_archive {

using Invoker = std::function<void()>;
using ExitAction = std::function<void(const std::string &message)>;
using FreeBytesProbe = std::function<std::optional<std::uint64_t>(const std::string &directory)>;

inline constexpr std::uint64_t ARCHIVE_MESSAGE_TIMEOUT_NS = 5'000'000'000ULL; // the projector's value

// The archive's replay connect timeout (Aeron's default connect timeout, 5 s): a replay whose subscriber went away
// (a reader cannot stop it) holds its slot until the archive's replay publication times out, at most this long. A
// credentialed source (a reader) backs off at least this long before it reconnects, so a source that faults and
// re-attaches leaves at most one orphan replay behind at a time instead of piling them toward the archive's
// maxConcurrentReplays (20 by default).
inline constexpr std::chrono::milliseconds READER_RECONNECT_BACKOFF{ 5'000 };

struct ArchiveSourceConfig
{
    SourceIdentity identity;
    std::string localHost;              // <prefix>LOCAL_HOST: control responses and the replay come here
    std::int32_t replayStreamId = 0;    // <prefix>REPLAY_STREAM
    std::uint64_t messageTimeoutNs = ARCHIVE_MESSAGE_TIMEOUT_NS;
    bool keyByArchiveId = false;        // list(): the archive id in every recording key (FollowSettings)
    // The encoded credentials of the archive connect request, set by every caller. The ME settlement journal
    // archive admits only a reader presenting the cluster-kit v1 frame (38 bytes) of a GATEWAY key its member
    // names in SETTLEMENT_JOURNAL_READER_KEY_IDS; empty sends none (an archive without an authenticator, such as
    // the core's order journal archive). Non-empty also marks the session as a READER: the archive refuses its
    // StopReplay, so stopReplay() sends nothing and the replay ends when the subscription is closed.
    std::vector<std::uint8_t> credentials;
};

// Test seams of the 9.3 integration run. In a production build (no CT_TEST_SEAMS) the struct is
// empty, so nothing can reroute the replay or replace statvfs.
struct ArchiveSourceSeams
{
#ifdef CT_TEST_SEAMS
    FreeBytesProbe freeBytes;           // storagePrecheckRefusesWithoutRescan: a tmpfs below 3 terms
    std::string advertisedHostOverride; // neverConnected15s: the replay goes to TEST-NET-1
#endif
};

std::string udpChannel(const std::string &host, const std::string &port);
// The connect request's credentials supplier for `credentials` (empty: the wrapper's default, none sent). Each
// connect attempt gets a fresh copy, wiped (explicit_bzero) before it is freed; the supplier's own copy is wiped
// when the archive context that holds it is destroyed.
::aeron::archive::client::CredentialsSupplier credentialsSupplier(const std::vector<std::uint8_t> &credentials);
// The follow settings of a source: a credentialed source (a reader) backs off at least READER_RECONNECT_BACKOFF.
FollowSettings sourceFollowSettings(FollowSettings settings, const ArchiveSourceConfig &config);
// Wipe and clear a credential buffer.
void wipe(std::vector<std::uint8_t> &bytes) noexcept;
ArchiveError classifyArchiveError(const std::exception &error, bool fatal);

class ArchiveSource
{
public:
    ArchiveSource(ArchiveSourceConfig config, std::shared_ptr<::aeron::Aeron> aeron,
        std::shared_ptr<client::aeron_transport::AeronFatalMonitor> monitor, Invoker invoker, ArchiveMetrics *metrics,
        ArchiveSourceSeams seams = {}, ExitAction exit = &client::aeron_transport::AeronFatalMonitor::exitProcess);
    ~ArchiveSource();

    ArchiveSource(const ArchiveSource &) = delete;
    ArchiveSource &operator=(const ArchiveSource &) = delete;

    const ArchiveSourceConfig &config() const noexcept { return m_config; }

    // ---- the FollowerLoop Port
    bool isFatal() const;
    ConnectPoll connectStep();
    void disconnect() noexcept;
    ListResult list();
    SubscriptionResult openSubscription(std::int32_t termBufferLength);
    EndpointPoll pollEndpoint();
    StartResult startReplay(const ReplayRequest &request);
    ImageObservation observeImage();
    AsyncErrorPoll pollAsyncError();
    ProbeResult probe(std::int64_t recordingId);
    // A reader (credentials set) sends no StopReplay: the archive refuses it for readers, and the
    // closeSubscription() that always follows ends the replay. Without credentials the request is sent and its
    // failure is recorded in lastError(), never fatal.
    void stopReplay(std::int64_t replaySessionId) noexcept;
    void closeSubscription() noexcept;

    template<typename H>
    int poll(H &&handler, int fragmentLimit)
    {
        if (!m_subscription || isFatal())
        {
            return 0;
        }
        auto fragment = [&](::aeron::concurrent::AtomicBuffer &buffer, ::aeron::util::index_t offset,
                            ::aeron::util::index_t length, ::aeron::concurrent::logbuffer::Header &header) noexcept
            -> ::aeron::ControlledPollAction {
            try
            {
                const SinkAction action = handler(header.flags(), buffer.buffer() + offset,
                    static_cast<std::size_t>(length < 0 ? 0 : length), header.position());
                switch (action)
                {
                    case SinkAction::CONTINUE:
                    case SinkAction::CONSUME: // FollowerLoop maps it to CONTINUE first (R1)
                        return ::aeron::ControlledPollAction::CONTINUE;
                    case SinkAction::BREAK: return ::aeron::ControlledPollAction::BREAK;
                    case SinkAction::ABORT: return ::aeron::ControlledPollAction::ABORT;
                }
            }
            catch (...)
            {
                m_exit("an exception escaped the replay frame handler");
            }
            return ::aeron::ControlledPollAction::ABORT;
        };
        try
        {
            if (test_seams::disabled(test_seams::Rule::ADAPTER_REPLAY_IMAGE_FILTER))
            {
                return m_subscription->controlledPoll(fragment, fragmentLimit); // RED shape: every image is polled
            }
            // Only the image of this source's replay: a stale image on a reused ephemeral port (an earlier replay's,
            // or anything else that reached the port) is never polled.
            const auto image = replayImage();
            return image ? image->controlledPoll(fragment, fragmentLimit) : 0;
        }
        catch (const std::exception &error)
        {
            m_lastError = error.what();
            return 0;
        }
    }

    // ---- state for tests and the owner
    bool connected() const noexcept { return static_cast<bool>(m_archive); }
    const std::string &lastReplayChannel() const noexcept { return m_lastReplayChannel; }
    const std::string &lastError() const noexcept { return m_lastError; }
    // The image session id of the replay this source started ((int32) replaySessionId), if one is open.
    std::optional<std::int32_t> replayImageSession() const noexcept { return m_replayImageSession; }
    // Every image of the replay subscription, this replay's and any other (tests and diagnostics).
    int subscriptionImageCount() const noexcept { return m_subscription ? m_subscription->imageCount() : 0; }
    std::uint64_t stopReplayRequests() const noexcept { return m_stopReplayRequests; } // StopReplay requests sent
    std::int64_t archiveId();

#ifdef CT_TEST_SEAMS
    // Test seam (ArchiveSourceTest.replayImageFilter): the replay this source would have started.
    void setReplayImageSessionForTest(std::optional<std::int32_t> session) noexcept { m_replayImageSession = session; }
    // Test seam: the subscription a test built, as if openSubscription() and pollEndpoint() had run.
    void setSubscriptionForTest(std::shared_ptr<::aeron::Subscription> subscription) { m_subscription = std::move(subscription); }
    // Test seam (ArchiveSourceTest.reentryFromInvokerExits70): run `body` as if inside an archive
    // call, so an archive call made from it hits the re-entrancy guard.
    void runAsArchiveCallForTest(const std::function<void()> &body);
    // Test seam: the invoker exactly as the archive wait loop calls it.
    void invokeOwnerForTest() noexcept { invokeOwner(); }
#endif

private:
    template<typename F>
    auto guarded(F &&body) -> decltype(body());
    void reentryCheck();
    void invokeOwner() noexcept;
    void dropOrphans() noexcept;
    std::string replayHost(const std::string &resolved) const;
    std::shared_ptr<::aeron::Image> replayImage() const;

    ArchiveSourceConfig m_config;
    std::shared_ptr<::aeron::Aeron> m_aeron;
    std::shared_ptr<client::aeron_transport::AeronFatalMonitor> m_monitor;
    Invoker m_invoker;
    ArchiveMetrics *m_metrics;
    ArchiveSourceSeams m_seams;
    ExitAction m_exit;

    std::unique_ptr<::aeron::archive::client::Context> m_context; // alive as long as the client (3.3)
    std::shared_ptr<::aeron::archive::client::AeronArchive::AsyncConnect> m_async;
    std::shared_ptr<::aeron::archive::client::AeronArchive> m_archive;
    bool m_inCall = false;

    std::int64_t m_subscriptionRegistration = -1;
    std::shared_ptr<::aeron::Subscription> m_subscription;
    std::vector<std::int64_t> m_orphanRegistrations;

    std::optional<std::string> m_asyncError;
    std::string m_lastReplayChannel;
    std::string m_lastError;
    std::uint64_t m_stopReplayRequests = 0;
    std::optional<std::int32_t> m_replayImageSession;
};

}}}

#endif
