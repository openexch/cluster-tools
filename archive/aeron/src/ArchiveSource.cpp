#include "cluster_tools/archive/aeron/ArchiveSource.h"

#include "cluster_tools/archive/TestSeams.h"

#include "aeron_archive_client_error.h"
#include "aeron_client_error.h"
#include "aeronc.h"

// The request half (the proxy) and the response half (the pollers) of the C archive client, which its blocking calls
// are built from: the public API offers only send-and-wait.
extern "C"
{
#include "client/aeron_archive_async_connect.h"
#include "client/aeron_archive_client.h"
}

#include <sys/statvfs.h>

#include <openssl/hmac.h>
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cstdio>
#include <cstring>
#include <stdexcept>

namespace cluster_tools { namespace archive { namespace aeron_archive {

using test_seams::Rule;
using test_seams::disabled;
namespace ac = ::aeron::archive::client;

namespace {

std::uint64_t elapsedMs(std::chrono::steady_clock::time_point since)
{
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - since).count());
}

// The answer of getRecordingPosition for a recording that is not active.
constexpr std::int64_t NOT_ACTIVE = -1;

std::string clientError()
{
    const char *message = aeron_errmsg();
    return nullptr == message ? std::string() : std::string(message);
}

std::optional<std::uint64_t> statvfsFreeBytes(const std::string &directory)
{
    struct statvfs fs{};
    if (0 != ::statvfs(directory.c_str(), &fs))
    {
        return std::nullopt;
    }
    return static_cast<std::uint64_t>(fs.f_bavail) * static_cast<std::uint64_t>(fs.f_frsize);
}

}

std::string udpChannel(const std::string &host, const std::string &port)
{
    const bool v6 = host.find(':') != std::string::npos && host.front() != '[';
    return "aeron:udp?endpoint=" + (v6 ? "[" + host + "]" : host) + ":" + port;
}

void wipe(std::vector<std::uint8_t> &bytes) noexcept
{
    if (!bytes.empty())
    {
        ::explicit_bzero(bytes.data(), bytes.size());
    }
    bytes.clear();
}

namespace {

// The supplier's own copy of the credentials, wiped when the last holder (the archive context's std::function) goes.
struct HeldCredentials
{
    std::vector<std::uint8_t> bytes;
    ~HeldCredentials() { wipe(bytes); }
};

}

ac::CredentialsSupplier credentialsSupplier(const std::vector<std::uint8_t> &credentials)
{
    if (credentials.empty())
    {
        return ac::CredentialsSupplier(); // the wrapper's default: no credentials in the connect request
    }
    // Only the version, class and key id leave in the initial request.
    if (credentials.size() != 38 || credentials[0] != 1)
    {
        return ac::CredentialsSupplier();
    }
    auto held = std::make_shared<HeldCredentials>();
    held->bytes = credentials;
    return ac::CredentialsSupplier(
        [held]() -> std::pair<const char *, std::uint32_t> {
            char *copy = new char[6];
            std::memcpy(copy, held->bytes.data(), 6);
            copy[0] = 2;
            return { copy, 6 };
        },
        [held](std::pair<const char *, std::uint32_t> challenge) -> std::pair<const char *, std::uint32_t> {
            const auto *bytes = challenge.first;
            if (!bytes || challenge.second != 54 || std::memcmp(bytes, "OE-ARCH2", 8) != 0 ||
                bytes[8] != 2 || std::memcmp(bytes + 9, held->bytes.data() + 1, 5) != 0)
            {
                return { nullptr, 0 };
            }
            unsigned int length = 0;
            auto proof = std::make_unique<char[]>(32);
            if (!HMAC(EVP_sha256(), held->bytes.data() + 6, 32,
                    reinterpret_cast<const unsigned char *>(bytes), challenge.second,
                    reinterpret_cast<unsigned char *>(proof.get()), &length) || length != 32)
            {
                ::explicit_bzero(proof.get(), 32);
                return { nullptr, 0 };
            }
            return { proof.release(), length };
        },
        [](std::pair<const char *, std::uint32_t> encoded) {
            if (nullptr != encoded.first)
            {
                ::explicit_bzero(const_cast<char *>(encoded.first), encoded.second);
            }
            delete[] encoded.first;
        });
}

FollowSettings sourceFollowSettings(FollowSettings settings, const ArchiveSourceConfig &config)
{
    if (!config.credentials.empty() && !disabled(Rule::ADAPTER_READER_BACKOFF) &&
        settings.backoff < READER_RECONNECT_BACKOFF)
    {
        settings.backoff = READER_RECONNECT_BACKOFF;
    }
    return settings;
}

ArchiveError classifyArchiveCode(int errorCode, std::string message, bool fatal)
{
    ArchiveError result;
    result.message = std::move(message);
    const int code = errorCode < 0 ? -errorCode : errorCode; // the C client reports some codes negated, some not
    if (fatal)
    {
        result.kind = ArchiveErrorKind::FATAL;
        return result;
    }
    switch (code)
    {
        case AERON_CLIENT_ERROR_DRIVER_TIMEOUT:
        case AERON_CLIENT_ERROR_CLIENT_TIMEOUT:
        case AERON_CLIENT_ERROR_CONDUCTOR_SERVICE_TIMEOUT: result.kind = ArchiveErrorKind::FATAL; return result;
        case AERON_ARCHIVE_ERROR_CODE_INVALID_POSITION: result.kind = ArchiveErrorKind::INVALID_POSITION; return result;
        case AERON_ARCHIVE_ERROR_CODE_UNKNOWN_RECORDING: result.kind = ArchiveErrorKind::UNKNOWN_RECORDING; return result;
        case AERON_ARCHIVE_ERROR_CODE_MAX_REPLAYS: result.kind = ArchiveErrorKind::MAX_REPLAYS; return result;
        case AERON_ARCHIVE_ERROR_CODE_STORAGE_SPACE: result.kind = ArchiveErrorKind::STORAGE_SPACE; return result;
        case ETIMEDOUT: result.kind = ArchiveErrorKind::TIMEOUT; return result;
        case ENOTCONN:
        case AERON_ARCHIVE_CLIENT_ERROR_NOT_CONNECTED: result.kind = ArchiveErrorKind::NOT_CONNECTED; return result;
        default: result.kind = ArchiveErrorKind::GENERIC; return result;
    }
}

ArchiveError classifyArchiveError(const std::exception &error, bool fatal)
{
    const bool dead = fatal || client::aeron_transport::isFatalAeronError(error);
    const auto *sourced = dynamic_cast<const ::aeron::util::SourcedException *>(&error);
    return classifyArchiveCode(nullptr == sourced ? 0 : sourced->errorCode(), error.what(), dead);
}

// The C context of one connection and what its callbacks need. The connect attempt and the connection both work on a
// copy of the context whose callbacks point here, so it lives as long as they do.
struct ArchiveSource::Connection
{
    Connection(ArchiveSource &source, const std::vector<std::uint8_t> &credentials) :
        owner(source), supplier(credentialsSupplier(credentials))
    {
    }

    ~Connection()
    {
        if (nullptr != connecting)
        {
            aeron_archive_async_connect_delete(connecting);
        }
        if (nullptr != archive)
        {
            aeron_archive_close(archive); // a close-session offer, bounded; closes the control subscription
        }
        if (nullptr != context)
        {
            aeron_archive_context_close(context);
        }
    }

    Connection(const Connection &) = delete;
    Connection &operator=(const Connection &) = delete;

    static aeron_archive_encoded_credentials_t *onEncoded(void *clientd) noexcept
    {
        auto *self = static_cast<Connection *>(clientd);
        const auto encoded = self->supplier.m_encodedCredentials();
        self->encoded = { encoded.first, encoded.second };
        return &self->encoded;
    }

    static aeron_archive_encoded_credentials_t *onChallenge(
        aeron_archive_encoded_credentials_t *challenge, void *clientd) noexcept
    {
        auto *self = static_cast<Connection *>(clientd);
        const auto encoded = self->supplier.m_onChallenge({ challenge->data, challenge->length });
        self->encoded = { encoded.first, encoded.second };
        return &self->encoded;
    }

    static void onFree(aeron_archive_encoded_credentials_t *credentials, void *clientd) noexcept
    {
        static_cast<Connection *>(clientd)->supplier.m_onFree({ credentials->data, credentials->length });
    }

    // An error response to another request, read while a listing is awaited (the descriptor poller hands it here).
    static void onError(void *clientd, int, const char *message) noexcept
    {
        ArchiveSource &owner = static_cast<Connection *>(clientd)->owner;
        try
        {
            owner.m_asyncError = message;
        }
        catch (...)
        {
            owner.m_exit("an exception escaped the archive error handler");
        }
    }

    ArchiveSource &owner;
    ac::CredentialsSupplier supplier;
    aeron_archive_encoded_credentials_t encoded{};
    aeron_archive_context_t *context = nullptr;
    aeron_archive_async_connect_t *connecting = nullptr;
    aeron_archive_t *archive = nullptr;
};

ArchiveSource::ArchiveSource(ArchiveSourceConfig config, std::shared_ptr<::aeron::Aeron> aeron,
    std::shared_ptr<client::aeron_transport::AeronFatalMonitor> monitor, ArchiveMetrics *metrics,
    ArchiveSourceSeams seams, ExitAction exit) :
    m_config(std::move(config)), m_aeron(std::move(aeron)), m_monitor(std::move(monitor)),
    m_metrics(metrics), m_seams(std::move(seams)), m_exit(std::move(exit))
{
    if (!m_exit)
    {
        m_exit = &client::aeron_transport::AeronFatalMonitor::exitProcess;
    }
}

ArchiveSource::~ArchiveSource()
{
    disconnect();
    wipe(m_config.credentials);
}

std::shared_ptr<::aeron::Image> ArchiveSource::replayImage() const
{
    if (!m_subscription || !m_replayImageSession)
    {
        return nullptr;
    }
    return m_subscription->imageBySessionId(*m_replayImageSession);
}

bool ArchiveSource::isFatal() const
{
    return m_monitor && m_monitor->isFatal();
}

bool ArchiveSource::connected() const noexcept
{
    return m_connection && nullptr != m_connection->archive;
}

ConnectPoll ArchiveSource::connectStep()
{
    ConnectPoll result;
    if (isFatal())
    {
        result.state = ConnectPoll::State::FAILED;
        result.error = { ArchiveErrorKind::FATAL, "fatal monitor fired" };
        return result;
    }
    const auto failed = [&] {
        result.state = ConnectPoll::State::FAILED;
        result.error = classifyArchiveCode(aeron_errcode(), clientError(), isFatal());
        m_lastError = result.error.message;
        m_connection.reset();
        return result;
    };
    if (!m_connection)
    {
        m_connection = std::make_unique<Connection>(*this,
            disabled(Rule::ADAPTER_CREDENTIALS) ? std::vector<std::uint8_t>{} : m_config.credentials);
        Connection &c = *m_connection;
        const std::string request = "aeron:udp?endpoint=" + m_config.identity.endpoint;
        const std::string response = udpChannel(m_config.localHost, "0");
        if (aeron_archive_context_init(&c.context) < 0 ||
            aeron_archive_context_set_aeron(c.context, m_aeron->aeron()) < 0 ||
            aeron_archive_context_set_owns_aeron_client(c.context, false) < 0 ||
            aeron_archive_context_set_control_request_channel(c.context, request.c_str()) < 0 ||
            aeron_archive_context_set_control_request_stream_id(c.context, m_config.identity.controlStreamId) < 0 ||
            aeron_archive_context_set_control_response_channel(c.context, response.c_str()) < 0 ||
            aeron_archive_context_set_message_timeout_ns(c.context, m_config.messageTimeoutNs) < 0 ||
            aeron_archive_context_set_credentials_supplier(
                c.context, &Connection::onEncoded, &Connection::onChallenge, &Connection::onFree, &c) < 0 ||
            aeron_archive_context_set_error_handler(c.context, &Connection::onError, &c) < 0 ||
            aeron_archive_async_connect(&c.connecting, c.context) < 0)
        {
            return failed();
        }
    }
    const int rc = aeron_archive_async_connect_poll(&m_connection->archive, m_connection->connecting);
    if (0 == rc)
    {
        return result; // PENDING
    }
    m_connection->connecting = nullptr; // connected or failed: the poll freed the attempt
    if (rc < 0)
    {
        m_connection->archive = nullptr;
        return failed();
    }
    result.state = ConnectPoll::State::CONNECTED;
    return result;
}

void ArchiveSource::disconnect() noexcept
{
    try
    {
        m_subscription.reset();
        dropOrphans();
        m_request = Request{};
        if (!isFatal())
        {
            m_connection.reset();
        }
        else
        {
            // The conductor is exiting the process: do not touch Aeron (row 1); leak on purpose.
            (void)m_connection.release();
        }
    }
    catch (...)
    {
    }
    m_asyncError.reset();
}

std::int64_t ArchiveSource::archiveId()
{
    return connected() ? aeron_archive_get_archive_id(m_connection->archive) : -1;
}

// ---- requests: sent once, then the answer is looked for once per call until it is there or the deadline passed

void ArchiveSource::abandonRequest() noexcept
{
    if (RequestKind::NONE != m_request.kind && m_request.sent)
    {
        ignoreAnswer(m_request.correlationId);
    }
    m_request = Request{};
}

void ArchiveSource::ignoreAnswer(std::int64_t correlationId) noexcept
{
    m_ignored[m_nextIgnored] = correlationId;
    m_nextIgnored = (m_nextIgnored + 1) % m_ignored.size();
}

void ArchiveSource::pollResponses()
{
    aeron_archive_t *archive = m_connection->archive;
    if (RequestKind::LIST == m_request.kind && m_request.sent && !m_request.answered)
    {
        aeron_archive_recording_descriptor_poller_t *poller = archive->recording_descriptor_poller;
        const std::int32_t before = poller->remaining_record_count;
        if (aeron_archive_recording_descriptor_poller_poll(poller) < 0)
        {
            m_request.answered = true;
            m_request.error = classifyArchiveCode(aeron_errcode(), clientError(), isFatal());
            return;
        }
        if (poller->is_dispatch_complete)
        {
            m_request.answered = true;
        }
        else if (poller->remaining_record_count != before)
        {
            m_request.deadline = std::chrono::steady_clock::now() + messageTimeout(); // a long listing that progresses
        }
        return;
    }
    aeron_archive_control_response_poller_t *poller = archive->control_response_poller;
    if (aeron_archive_control_response_poller_poll(poller) < 0)
    {
        m_asyncError = clientError();
        return;
    }
    if (!poller->is_poll_complete || !poller->is_control_response ||
        poller->control_session_id != archive->control_session_id)
    {
        return;
    }
    if (RequestKind::NONE != m_request.kind && m_request.sent && poller->correlation_id == m_request.correlationId)
    {
        m_request.answered = true;
        m_request.relevantId = poller->relevant_id;
        if (!poller->is_code_ok)
        {
            const int code = poller->is_code_error
                ? aeron_archive_client_map_archive_to_client_error_code(static_cast<int>(poller->relevant_id))
                : AERON_ARCHIVE_ERROR_CODE_GENERIC;
            m_request.error = classifyArchiveCode(code,
                "archive error " + std::to_string(poller->relevant_id) + ": " + poller->error_message, isFatal());
        }
        return;
    }
    if (poller->is_code_error &&
        std::find(m_ignored.begin(), m_ignored.end(), poller->correlation_id) == m_ignored.end())
    {
        m_asyncError = poller->error_message; // an error of the replay that runs (4.5 row 13)
    }
}

std::chrono::nanoseconds ArchiveSource::messageTimeout() const noexcept
{
    return std::chrono::nanoseconds(m_config.messageTimeoutNs);
}

template<typename Send>
ArchiveSource::Answer ArchiveSource::request(RequestKind kind, std::int64_t subject, Send &&send, ArchiveError &error)
{
    if (isFatal())
    {
        error = { ArchiveErrorKind::FATAL, "fatal monitor fired" }; // 3.3: never touch Aeron again
        return Answer::FAILED;
    }
    if (!connected())
    {
        error = { ArchiveErrorKind::NOT_CONNECTED, "not connected" };
        return Answer::FAILED;
    }
    const auto now = std::chrono::steady_clock::now();
    if (m_request.kind != kind || m_request.subject != subject)
    {
        abandonRequest();
        m_request.kind = kind;
        m_request.subject = subject;
        m_request.correlationId = aeron_archive_next_correlation_id(m_connection->archive);
        m_request.startedAt = now;
        m_request.deadline = now + messageTimeout();
    }
    const auto finish = [&](Answer answer) {
        if (nullptr != m_metrics)
        {
            ArchiveMetrics::raiseMax(m_metrics->archiveCallMaxMs, elapsedMs(m_request.startedAt));
        }
        if (Answer::FAILED == answer)
        {
            m_lastError = error.message;
        }
        return answer;
    };
    if (!m_request.sent)
    {
        if (send(aeron_archive_proxy(m_connection->archive), m_request.correlationId))
        {
            m_request.sent = true;
        }
        else if (ENOTCONN == aeron_errcode())
        {
            error = { ArchiveErrorKind::NOT_CONNECTED, clientError() };
            const Answer answer = finish(Answer::FAILED);
            m_request = Request{};
            return answer;
        }
        // back-pressure: the next call offers it again, until the deadline
    }
    if (m_request.sent && !m_request.answered)
    {
        pollResponses();
    }
    if (m_request.answered)
    {
        error = m_request.error;
        m_answer = m_request.relevantId;
        const Answer answer = finish(ArchiveErrorKind::NONE == error.kind ? Answer::OK : Answer::FAILED);
        m_request = Request{};
        return answer;
    }
    if (!aeron_subscription_is_connected(m_connection->archive->subscription))
    {
        error = { ArchiveErrorKind::NOT_CONNECTED, "the archive control session is not connected" };
    }
    else if (now > m_request.deadline)
    {
        error = { ArchiveErrorKind::TIMEOUT, "no answer from the archive within " +
            std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(messageTimeout()).count()) + " ms" };
    }
    else
    {
        return Answer::PENDING;
    }
    const Answer answer = finish(Answer::FAILED);
    abandonRequest();
    return answer;
}

ListResult ArchiveSource::list()
{
    ListResult result;
    const Answer answer = request(RequestKind::LIST, 0, [&](aeron_archive_proxy_t *proxy, std::int64_t correlationId) {
        m_listed.clear();
        m_listingFailed = false;
        aeron_archive_recording_descriptor_poller_reset(m_connection->archive->recording_descriptor_poller,
            correlationId, INT32_MAX, &ArchiveSource::onDescriptor, this);
        return aeron_archive_proxy_list_recordings_for_uri(proxy, correlationId, 0, INT32_MAX,
            m_config.identity.channel.c_str(), m_config.identity.journalStreamId);
    }, result.error);
    result.pending = Answer::PENDING == answer;
    if (Answer::OK == answer)
    {
        if (m_listingFailed)
        {
            result.error = { ArchiveErrorKind::GENERIC, "out of memory while listing" };
            return result;
        }
        result.ok = true;
        result.recordings = std::move(m_listed);
        m_listed.clear();
    }
    return result;
}

void ArchiveSource::onDescriptor(aeron_archive_recording_descriptor_t *d, void *clientd) noexcept
{
    auto *self = static_cast<ArchiveSource *>(clientd);
    try
    {
        Recording r;
        r.key.recordingId = d->recording_id;
        r.key.startTimestamp = d->start_timestamp;
        r.key.initialTermId = d->initial_term_id;
        r.key.sessionId = d->session_id;
        r.key.termBufferLength = d->term_buffer_length;
        r.key.mtuLength = d->mtu_length;
        r.key.streamId = d->stream_id;
        r.key.archiveId = self->m_config.keyByArchiveId ? self->archiveId() : ARCHIVE_ID_UNKNOWN; // learned at connect
        r.startPosition = d->start_position;
        r.stopPosition = d->stop_position;
        if (nullptr != d->original_channel)
        {
            r.name = recordingName(d->original_channel, self->m_config.recordingAlias);
        }
        self->m_listed.push_back(r);
    }
    catch (...)
    {
        self->m_listingFailed = true; // never unwind through the C poll
    }
}

void ArchiveSource::dropOrphans() noexcept
{
    for (auto it = m_orphanRegistrations.begin(); it != m_orphanRegistrations.end();)
    {
        try
        {
            auto sub = m_aeron->findSubscription(*it);
            if (sub)
            {
                it = m_orphanRegistrations.erase(it); // found: dropping the shared_ptr closes it
                continue;
            }
            ++it;
        }
        catch (...)
        {
            it = m_orphanRegistrations.erase(it); // the add failed: nothing to close
        }
    }
}

SubscriptionResult ArchiveSource::openSubscription(std::int32_t termBufferLength)
{
    SubscriptionResult result;
    dropOrphans();
    if (isFatal())
    {
        result.state = SubscriptionResult::State::FAILED;
        result.error = { ArchiveErrorKind::FATAL, "fatal monitor fired" };
        return result;
    }
    // 4.3 step 2: the driver directory of the aeron::Context actually in use, not a setting.
    const std::string driverDir = aeron_context_get_dir(aeron_context(m_aeron->aeron()));
    result.requiredBytes = replayStorageRequirement(termBufferLength);
#ifdef CT_TEST_SEAMS
    const auto free = m_seams.freeBytes ? m_seams.freeBytes(driverDir) : statvfsFreeBytes(driverDir);
#else
    const auto free = statvfsFreeBytes(driverDir);
#endif
    result.freeBytes = free.value_or(0);
    if ((!free || *free < result.requiredBytes) && !disabled(Rule::ADAPTER_STORAGE_PRECHECK))
    {
        result.state = SubscriptionResult::State::STORAGE_REFUSED;
        return result;
    }
    try
    {
        m_subscription.reset();
        m_replayImageSession.reset();
        m_subscriptionRegistration =
            m_aeron->addSubscription(udpChannel(m_config.localHost, "0"), m_config.replayStreamId);
        result.state = SubscriptionResult::State::ADDED;
    }
    catch (const std::exception &error)
    {
        result.state = SubscriptionResult::State::FAILED;
        result.error = classifyArchiveError(error, isFatal());
        m_lastError = result.error.message;
    }
    return result;
}

std::string ArchiveSource::replayHost(const std::string &resolved) const
{
#ifdef CT_TEST_SEAMS
    if (!m_seams.advertisedHostOverride.empty())
    {
        const auto colon = resolved.rfind(':');
        return m_seams.advertisedHostOverride + (colon == std::string::npos ? std::string() : resolved.substr(colon));
    }
#endif
    return resolved;
}

EndpointPoll ArchiveSource::pollEndpoint()
{
    EndpointPoll result;
    try
    {
        if (!m_subscription)
        {
            m_subscription = m_aeron->findSubscription(m_subscriptionRegistration);
            if (!m_subscription)
            {
                return result; // PENDING
            }
        }
        if (disabled(Rule::ADAPTER_RESOLVE_ENDPOINT))
        {
            // RED shape: the port-0 endpoint goes to the archive unresolved
            result.state = EndpointPoll::State::RESOLVED;
            result.endpoint = (m_config.localHost.find(':') != std::string::npos ? "[" + m_config.localHost + "]"
                                                                                   : m_config.localHost) + ":0";
            return result;
        }
        const std::string resolved = m_subscription->resolvedEndpoint();
        if (resolved.empty())
        {
            return result;
        }
        result.state = EndpointPoll::State::RESOLVED;
        result.endpoint = replayHost(resolved);
    }
    catch (const std::exception &error)
    {
        result.state = EndpointPoll::State::FAILED;
        result.error = classifyArchiveError(error, isFatal());
        m_lastError = result.error.message;
    }
    return result;
}

StartResult ArchiveSource::startReplay(const ReplayRequest &replay)
{
    StartResult result;
    const Answer answer = request(RequestKind::START_REPLAY, replay.recordingId,
        [&](aeron_archive_proxy_t *proxy, std::int64_t correlationId) {
            // The C aeron_archive_replay helper is not used: it sends the channel verbatim and a port-0
            // endpoint reaches the archive unresolved (cHelperSendsPortZeroUnresolved).
            m_lastReplayChannel = "aeron:udp?endpoint=" + replay.endpoint;
            aeron_archive_replay_params_t params;
            aeron_archive_replay_params_init(&params);
            params.position = replay.from;
            params.length = replay.length;
            return aeron_archive_proxy_replay(proxy, correlationId, replay.recordingId, m_lastReplayChannel.c_str(),
                m_config.replayStreamId, &params);
        }, result.error);
    result.pending = Answer::PENDING == answer;
    if (Answer::OK == answer)
    {
        result.ok = true;
        result.replaySessionId = m_answer;
        m_replayImageSession = static_cast<std::int32_t>(m_answer); // the replay image's session id
    }
    return result;
}

ImageObservation ArchiveSource::observeImage()
{
    ImageObservation o;
    if (!m_subscription)
    {
        o.subscriptionClosed = true;
        return o;
    }
    try
    {
        o.subscriptionClosed = m_subscription->isClosed();
        if (disabled(Rule::ADAPTER_REPLAY_IMAGE_FILTER))
        {
            o.imageCount = m_subscription->imageCount(); // RED shape: any image counts, the first is observed
            if (o.imageCount > 0)
            {
                auto image = m_subscription->imageByIndex(0);
                o.endOfStream = image->isEndOfStream();
                o.imageClosed = image->isClosed();
                o.position = image->position();
            }
            return o;
        }
        // Only the image of this source's replay counts: a stale image on a reused ephemeral port is not this
        // replay's connection, end of stream or position.
        const auto image = replayImage();
        o.imageCount = image ? 1 : 0;
        if (image)
        {
            o.endOfStream = image->isEndOfStream();
            o.imageClosed = image->isClosed();
            o.position = image->position();
        }
    }
    catch (const std::exception &error)
    {
        m_lastError = error.what();
        o.imageCount = 0;
    }
    return o;
}

AsyncErrorPoll ArchiveSource::pollAsyncError()
{
    AsyncErrorPoll result;
    if (isFatal())
    {
        return result; // the loop sees the monitor on its next check; Aeron is not touched
    }
    if (!connected())
    {
        result.state = AsyncErrorPoll::State::DISCONNECTED;
        return result;
    }
    if (!m_asyncError)
    {
        pollResponses(); // the answer of a request in flight is kept for it
    }
    if (m_asyncError)
    {
        result.state = AsyncErrorPoll::State::ERROR;
        result.message = *m_asyncError;
        m_asyncError.reset();
    }
    return result;
}

ProbeResult ArchiveSource::probe(std::int64_t recordingId)
{
    ProbeResult result;
    if (RequestKind::STOP_POSITION != m_request.kind || m_request.subject != recordingId)
    {
        const Answer answer = request(RequestKind::RECORDING_POSITION, recordingId,
            [&](aeron_archive_proxy_t *proxy, std::int64_t correlationId) {
                return aeron_archive_proxy_get_recording_position(proxy, correlationId, recordingId);
            }, result.error);
        if (Answer::OK != answer)
        {
            result.state = Answer::PENDING == answer ? ProbeResult::State::PENDING : ProbeResult::State::FAILED;
            return result;
        }
        if (NOT_ACTIVE != m_answer)
        {
            result.state = ProbeResult::State::ACTIVE;
            result.position = m_answer;
            return result;
        }
    }
    const Answer answer = request(RequestKind::STOP_POSITION, recordingId,
        [&](aeron_archive_proxy_t *proxy, std::int64_t correlationId) {
            return aeron_archive_proxy_get_stop_position(proxy, correlationId, recordingId);
        }, result.error);
    result.state = Answer::PENDING == answer ? ProbeResult::State::PENDING
        : Answer::OK == answer               ? ProbeResult::State::STOPPED
                                             : ProbeResult::State::FAILED;
    result.position = Answer::OK == answer ? m_answer : 0;
    return result;
}

void ArchiveSource::stopReplay(std::int64_t replaySessionId) noexcept
{
    if (!connected() || isFatal())
    {
        return;
    }
    if (!m_config.credentials.empty() && !disabled(Rule::ADAPTER_READER_NO_STOP_REPLAY))
    {
        return; // a reader: the archive refuses StopReplay; the closeSubscription() that follows ends the replay
    }
    // Sent, not awaited: a replay the archive already ended, a refused or a lost request all end the same way, by the
    // subscription close that follows.
    ++m_stopReplayRequests;
    const std::int64_t correlationId = aeron_archive_next_correlation_id(m_connection->archive);
    ignoreAnswer(correlationId);
    if (!aeron_archive_proxy_stop_replay(aeron_archive_proxy(m_connection->archive), correlationId, replaySessionId))
    {
        try
        {
            m_lastError = clientError();
        }
        catch (...)
        {
        }
    }
}

void ArchiveSource::closeSubscription() noexcept
{
    abandonRequest(); // a request of the read that ends here must not answer the next one
    try
    {
        if (!m_subscription && m_subscriptionRegistration >= 0)
        {
            m_orphanRegistrations.push_back(m_subscriptionRegistration); // the add is still in flight
        }
        m_subscription.reset();
        m_subscriptionRegistration = -1;
        m_replayImageSession.reset();
        dropOrphans();
    }
    catch (...)
    {
    }
}

}}}
