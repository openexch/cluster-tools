#include "cluster_tools/archive/Chain.h"

#include "cluster_tools/archive/TestSeams.h"

#include <algorithm>
#include <limits>

namespace cluster_tools { namespace archive {

using test_seams::Rule;
using test_seams::disabled;

ChainListing buildChain(std::vector<Recording> listed, std::int32_t journalStreamId)
{
    ChainListing listing;
    listing.recordings.reserve(listed.size());
    for (auto &recording : listed)
    {
        if (recording.key.streamId != journalStreamId && !disabled(Rule::CHAIN_STREAM_FILTER))
        {
            ++listing.droppedForeignStream;
            continue;
        }
        listing.recordings.push_back(recording);
    }
    std::stable_sort(listing.recordings.begin(), listing.recordings.end(),
        [](const Recording &a, const Recording &b) { return a.key.recordingId < b.key.recordingId; });
    return listing;
}

namespace {

// An unsigned decimal without a leading zero that fits an int64; advances `text` past it.
bool takeNumber(std::string_view &text, std::int64_t &value) noexcept
{
    std::size_t digits = 0;
    std::int64_t v = 0;
    while (digits < text.size() && text[digits] >= '0' && text[digits] <= '9')
    {
        const int d = text[digits] - '0';
        if (v > (std::numeric_limits<std::int64_t>::max() - d) / 10)
        {
            return false;
        }
        v = 10 * v + d;
        ++digits;
    }
    if (0 == digits || (digits > 1 && '0' == text[0]))
    {
        return false;
    }
    text.remove_prefix(digits);
    value = v;
    return true;
}

bool takeText(std::string_view &text, std::string_view expected) noexcept
{
    if (!text.starts_with(expected))
    {
        return false;
    }
    text.remove_prefix(expected.size());
    return true;
}

}

RecordingName recordingName(std::string_view originalChannel, std::string_view journal) noexcept
{
    RecordingName name;
    const std::size_t query = originalChannel.find('?');
    if (std::string_view::npos == query)
    {
        return name;
    }
    std::string_view rest = originalChannel.substr(query + 1);
    std::string_view alias;
    int aliases = 0;
    for (;;)
    {
        const std::size_t bar = rest.find('|');
        std::string_view param = rest.substr(0, bar);
        if (takeText(param, "alias="))
        {
            alias = param; // by name: the archive writes the parameters back in any order
            ++aliases;
        }
        if (std::string_view::npos == bar)
        {
            break;
        }
        rest.remove_prefix(bar + 1);
    }
    if (0 == aliases)
    {
        return name;
    }
    name.state = RecordingName::State::UNREADABLE;
    std::int64_t start = 0, genesis = 0;
    if (1 != aliases || journal.empty() || !takeText(alias, journal) || !takeText(alias, ".s") || !takeNumber(alias, start) || !takeText(alias, ".g") ||
        !takeNumber(alias, genesis) || !alias.empty() || start < 1 || start == NO_END_SEQ || (0 == genesis && 1 != start))
    {
        return name;
    }
    return RecordingName{ RecordingName::State::NAMED, start, genesis };
}

const char *archiveWaitName(ArchiveWait wait) noexcept
{
    switch (wait)
    {
        case ArchiveWait::NONE: return "none";
        case ArchiveWait::NEWEST_STOPPED: return "newest_stopped";
        case ArchiveWait::NAME_MISSING: return "name_missing";
        case ArchiveWait::NAME_UNREADABLE: return "name_unreadable";
        case ArchiveWait::NAME_CONTRADICTED: return "name_contradicted";
        case ArchiveWait::OLDER_STILL_ACTIVE: return "older_still_active";
        case ArchiveWait::GENESIS_MIXED: return "genesis_mixed";
    }
    return "?";
}

AuthoritativeChain authoritativeChain(const std::vector<Recording> &chain, const std::vector<RecordingKey> &contradicted)
{
    AuthoritativeChain out;
    std::int64_t end = NO_END_SEQ;
    std::int64_t genesis = 0;
    for (std::size_t i = chain.size(); i-- > 0;)
    {
        Recording r = chain[i];
        const bool newest = i + 1 == chain.size();
        const auto refuse = [&](ArchiveWait why) {
            out.wait = why;
            out.key = r.key;
            out.recordings.clear();
            return out;
        };
        if (newest && !r.active() && !disabled(Rule::AUTHORITY_NEWEST_MUST_RUN))
        {
            return refuse(ArchiveWait::NEWEST_STOPPED);
        }
        if (!r.name.named())
        {
            return refuse(RecordingName::State::MISSING == r.name.state ? ArchiveWait::NAME_MISSING
                                                                        : ArchiveWait::NAME_UNREADABLE);
        }
        if (disabled(Rule::AUTHORITY_END_SEQ))
        {
            out.recordings.push_back(r); // RED shape: every recording is read to its end
            continue;
        }
        if (r.name.start >= end)
        {
            continue; // a newer recording starts at or before this one: nothing is left to it
        }
        if (std::find(contradicted.begin(), contradicted.end(), r.key) != contradicted.end())
        {
            return refuse(ArchiveWait::NAME_CONTRADICTED);
        }
        if (!newest && r.active())
        {
            return refuse(ArchiveWait::OLDER_STILL_ACTIVE);
        }
        if (0 != genesis && 0 != r.name.genesis && genesis != r.name.genesis)
        {
            return refuse(ArchiveWait::GENESIS_MIXED);
        }
        genesis = 0 != genesis ? genesis : r.name.genesis;
        r.endSeq = end;
        end = r.name.start;
        out.recordings.push_back(r);
        if (1 == end)
        {
            break; // nothing older can speak any more, whatever it is
        }
    }
    std::reverse(out.recordings.begin(), out.recordings.end());
    return out;
}

const char *recordingVerdictName(RecordingVerdict verdict) noexcept
{
    switch (verdict)
    {
        case RecordingVerdict::MALFORMED_EXTENT: return "MALFORMED_EXTENT";
        case RecordingVerdict::EMPTY: return "EMPTY";
        case RecordingVerdict::DRAINED: return "DRAINED";
        case RecordingVerdict::MTU_MISMATCH: return "MTU_MISMATCH";
        case RecordingVerdict::FOLLOW_LIVE: return "FOLLOW_LIVE";
        case RecordingVerdict::REPLAY_BOUNDED: return "REPLAY_BOUNDED";
        case RecordingVerdict::RESUME_OUTSIDE: return "RESUME_OUTSIDE";
    }
    return "?";
}

RecordingVerdict classifyRecording(const Recording &r, std::int64_t from, std::int32_t journalMtu) noexcept
{
    const bool mtuMismatch = r.key.mtuLength != journalMtu;
    if (disabled(Rule::CHAIN_MTU_FIRST) && mtuMismatch && !disabled(Rule::CHAIN_MTU_ROW))
    {
        return RecordingVerdict::MTU_MISMATCH;
    }
    // Row 1: a malformed extent is a source fault, never "empty".
    const bool malformed = r.startPosition < 0 || (!r.active() && r.stopPosition < r.startPosition) ||
        r.key.termBufferLength <= 0 || r.key.mtuLength <= 0;
    if (malformed && !disabled(Rule::CHAIN_MALFORMED_ROW))
    {
        return RecordingVerdict::MALFORMED_EXTENT;
    }
    // Row 2: empty stopped recording (09-02 bug C: the archive refuses a [s, s) replay).
    const bool empty = disabled(Rule::CHAIN_EMPTY_WIDENED)
        ? (!r.active() && r.stopPosition >= r.startPosition)
        : (!r.active() && r.stopPosition == r.startPosition);
    if (empty && !disabled(Rule::CHAIN_EMPTY_ROW))
    {
        return RecordingVerdict::EMPTY;
    }
    // Row 3: proven stopped EOF needs no replay (a zero-length bounded replay is refused).
    if (!r.active() && from == r.stopPosition && !disabled(Rule::CHAIN_DRAINED_ROW))
    {
        return RecordingVerdict::DRAINED;
    }
    // Row 4: only a recording that needs a replay is compared to the journal MTU.
    if (mtuMismatch && !disabled(Rule::CHAIN_MTU_ROW))
    {
        return RecordingVerdict::MTU_MISMATCH;
    }
    if (from < r.startPosition || (!r.active() && from > r.stopPosition))
    {
        return RecordingVerdict::RESUME_OUTSIDE;
    }
    // Row 5: active, followed live, never skipped.
    if (r.active())
    {
        return RecordingVerdict::FOLLOW_LIVE;
    }
    // Row 6.
    return RecordingVerdict::REPLAY_BOUNDED;
}

std::uint64_t replayStorageRequirement(std::int32_t termBufferLength) noexcept
{
    const std::uint64_t term = termBufferLength > 0 ? static_cast<std::uint64_t>(termBufferLength) : 0;
    return 3 * term + 16ULL * 1024 * 1024;
}

std::string describe(const RecordingKey &key)
{
    return "recording " + std::to_string(key.recordingId) + " (startTimestamp " + std::to_string(key.startTimestamp) +
        ", initialTermId " + std::to_string(key.initialTermId) + ", sessionId " + std::to_string(key.sessionId) +
        ", termLength " + std::to_string(key.termBufferLength) + ", mtu " + std::to_string(key.mtuLength) +
        ", stream " + std::to_string(key.streamId) +
        (ARCHIVE_ID_UNKNOWN == key.archiveId ? std::string() : ", archive " + std::to_string(key.archiveId)) + ")";
}

std::string describe(const Recording &recording)
{
    return describe(recording.key) + " [" + std::to_string(recording.startPosition) + ", " +
        (recording.active() ? std::string("active") : std::to_string(recording.stopPosition)) + ")";
}

}}
