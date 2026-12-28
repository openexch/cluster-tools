#ifndef CLUSTER_TOOLS_ARCHIVE_CHAIN_H
#define CLUSTER_TOOLS_ARCHIVE_CHAIN_H

// The recording chain model: source identity, recording key, the chain
// listing and the recording validity table. Pure.

#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

namespace cluster_tools { namespace archive {

// Aeron's NULL_POSITION: the stop position of an active recording.
inline constexpr std::int64_t NULL_POSITION = -1;
inline constexpr std::int64_t FRAME_ALIGNMENT = 32;
inline constexpr std::int64_t NO_END_SEQ = std::numeric_limits<std::int64_t>::max();

// (endpoint, controlStreamId, journalStreamId, channel), ArchiveJournalSource.java:31-32.
struct SourceIdentity
{
    std::string endpoint; // host:port of the archive control channel
    std::int32_t controlStreamId = 0;
    std::int32_t journalStreamId = 0;
    std::string channel;  // the listRecordingsForUri channel fragment

    bool operator==(const SourceIdentity &) const = default;
};

// The archive id of a listing the adapter could not name (never a real archive's id).
inline constexpr std::int64_t ARCHIVE_ID_UNKNOWN = -1;

// CHANGE against Java: startPosition is NOT part of the key. Retention purges the active
// recording's head, and the Java key turned every purge into a memo loss; the start moving
// BACKWARDS is a history change (ResumeMemo, 5.3 row 3). The archive id is part of the key: a wiped
// member whose archive restarts its recording ids can never match an old proof by id alone (the
// startTimestamp and the resume belt are the other two guards).
struct RecordingKey
{
    std::int64_t recordingId = -1;
    std::int64_t startTimestamp = 0;
    std::int32_t initialTermId = 0;
    std::int32_t sessionId = 0;
    std::int32_t termBufferLength = 0;
    std::int32_t mtuLength = 0;
    std::int32_t streamId = 0;
    std::int64_t archiveId = ARCHIVE_ID_UNKNOWN;

    bool operator==(const RecordingKey &) const = default;
};

// The name a journal writer gives its publication (the alias of the recorded channel):
// alias=<journal>.s<start>.g<genesis>, <journal> the profile's recordingAlias (mej.v1 the match engine's journal, coj.v1
// the core's order journal). <start> is the journalSeq of the first record the recording carries, known before that
// record exists.
struct RecordingName
{
    enum class State : std::uint8_t { MISSING, UNREADABLE, NAMED } state = State::MISSING;
    std::int64_t start = 0;   // >= 1 when NAMED
    std::int64_t genesis = 0; // the epoch of the records, 0 = the writer had none yet (then start is 1)

    bool named() const noexcept { return State::NAMED == state; }
    bool operator==(const RecordingName &) const = default;
};

// Reads the name from a recording's original channel. Strict: any other spelling, the name of another journal included,
// is UNREADABLE, never a guess.
RecordingName recordingName(std::string_view originalChannel, std::string_view journal) noexcept;

struct Recording
{
    RecordingKey key;
    std::int64_t startPosition = 0;
    std::int64_t stopPosition = NULL_POSITION;
    RecordingName name{};
    // The first seq this recording may no longer speak for: a newer recording starts there (authoritativeChain).
    std::int64_t endSeq = NO_END_SEQ;

    bool active() const noexcept { return NULL_POSITION == stopPosition; }
    bool operator==(const Recording &) const = default;
};

struct ChainListing
{
    std::vector<Recording> recordings; // recordingId order
    std::uint32_t droppedForeignStream = 0;
};

// listRecordingsForUri(0, INT32_MAX, channel, journalStream) result -> chain: recordingId order,
// a descriptor whose streamId != journalStream dropped and counted (the URI match is a substring
// match, the stream filter is what makes the chain exact).
ChainListing buildChain(std::vector<Recording> listed, std::int32_t journalStreamId);

// Why an archive gives no record at all for now (authoritativeChain).
enum class ArchiveWait : std::uint8_t
{
    NONE,
    NEWEST_STOPPED,     // the writer has not opened its next recording, and nobody knows where that will start
    NAME_MISSING,       // a recording does not say where it starts
    NAME_UNREADABLE,
    NAME_CONTRADICTED,  // a recording holds another first record than its name says, or a record below it
    OLDER_STILL_ACTIVE, // two recordings are running
    GENESIS_MIXED       // recordings of two epochs that do not replace each other
};
const char *archiveWaitName(ArchiveWait wait) noexcept;

struct AuthoritativeChain
{
    ArchiveWait wait = ArchiveWait::NONE;
    RecordingKey key;                  // the recording `wait` is about
    std::vector<Recording> recordings; // empty while waiting
};

// Which recording of ONE archive may speak for which seq. A journal writer that lost the tail of its log starts a new
// recording at an earlier seq than the old one ended: what the old one holds from there on never happened. So for every
// seq the NEWEST recording whose start is <= seq is the only one asked, also when it lacks that seq. A recording that is
// left with no seq is dropped; the others get their endSeq, their starts rise strictly. `chain` is in recordingId order;
// `contradicted` are recordings whose frames did not fit their name.
AuthoritativeChain authoritativeChain(const std::vector<Recording> &chain, const std::vector<RecordingKey> &contradicted);

// The 4.2 validity table, first match. EMPTY and DRAINED come before the MTU row so a recording
// that needs no replay can never refuse a source.
enum class RecordingVerdict : std::uint8_t
{
    MALFORMED_EXTENT, // 1: source fault, never skipped
    EMPTY,            // 2: stopped, stop == start: skipped without a replay
    DRAINED,          // 3: stopped, resume position == stop: no replay opened
    MTU_MISMATCH,     // 4: the source is refused until its chain changes
    FOLLOW_LIVE,      // 5: active, followed live (length INT64_MAX)
    REPLAY_BOUNDED,   // 6: replayed [from, stop)
    RESUME_OUTSIDE    // a resume position outside [start, stop]: POSITION_REJECTED (never a skip)
};

const char *recordingVerdictName(RecordingVerdict verdict) noexcept;

RecordingVerdict classifyRecording(const Recording &recording, std::int64_t from, std::int32_t journalMtu) noexcept;

// Bytes the replay image of a recording needs in the driver directory (4.3 step 2): three terms
// plus 16 MiB of headroom.
std::uint64_t replayStorageRequirement(std::int32_t termBufferLength) noexcept;

std::string describe(const RecordingKey &key);
std::string describe(const Recording &recording);

}}

#endif
