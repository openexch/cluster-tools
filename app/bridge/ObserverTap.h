#ifndef CLUSTER_TOOLS_APP_BRIDGE_OBSERVER_TAP_H
#define CLUSTER_TOOLS_APP_BRIDGE_OBSERVER_TAP_H

#include <array>
#include <cstdint>
#include <cstdio>

#include "cluster_tools/archive/ArchiveMetrics.h"
#include "cluster_tools/archive/Follow.h"

#include "AppSeams.h"
#include "BridgeSnapshot.h"

// ObserverTap - the FollowObserver given to the SourceSet: it counts every onFault
// by FaultKind (bridge_source_faults_total{kind}) and forwards EVERY call to the domain unchanged and in order. It
// also remembers each source's last fault (the stop path detaches a dead source without stopReplay). It is
// built before the SourceSet (which needs the observer at construction) and bound to the domain by the agent; no call
// reaches it before the first sources.start().

namespace cluster_tools { namespace app { namespace bridge {

static_assert(static_cast<std::size_t>(archive::FaultKind::ARCHIVE_ERROR) + 1 == FAULT_KINDS);

class ObserverTap final : public archive::FollowObserver
{
public:
    void bind(archive::FollowObserver *target) noexcept { m_target = target; }

    void onFault(const archive::SourceFault &fault) noexcept override
    {
        const std::size_t kind = static_cast<std::size_t>(fault.kind);
        if (kind < FAULT_KINDS)
        {
            m_faults[kind]++;
        }
        if (fault.source < m_lastFault.size())
        {
            m_lastFault[fault.source] = fault.kind;
            m_slotsFull[fault.source] = archive::FaultKind::REPLAY_OPEN == fault.kind &&
                static_cast<std::uint8_t>(archive::OpenFailure::MAX_REPLAYS) == fault.openFailure;
        }
        noteRefusal(fault);
        if (app_seams::disabled(app_seams::Rule::TAP_SWALLOWS))
        {
            return; // RED shape: counted but not forwarded
        }
        if (nullptr != m_target)
        {
            m_target->onFault(fault);
        }
    }
    void onAttached(const archive::AttachInfo &info) noexcept override
    {
        if (info.source < m_lastFault.size())
        {
            m_lastFault[info.source] = archive::FaultKind::NONE;
            m_slotsFull[info.source] = false;
            for (RefusalNote &note : m_refusals[info.source])
            {
                note.opened = note.count > 0;
            }
        }
        if (nullptr != m_target)
        {
            m_target->onAttached(info);
        }
    }
    void onRecordingEnded(std::size_t source, const archive::Recording &recording) noexcept override
    {
        if (nullptr != m_target)
        {
            m_target->onRecordingEnded(source, recording);
        }
    }
    void onChainEmpty(std::size_t source) noexcept override
    {
        if (nullptr != m_target)
        {
            m_target->onChainEmpty(source);
        }
    }
    void onChainExhausted(std::size_t source) noexcept override
    {
        if (nullptr != m_target)
        {
            m_target->onChainExhausted(source);
        }
    }
    void onSourceRefused(std::size_t source, const archive::Recording &recording) noexcept override
    {
        if (nullptr != m_target)
        {
            m_target->onSourceRefused(source, recording);
        }
    }
    void onArchiveWait(std::size_t source, archive::ArchiveWait wait, const archive::RecordingKey &key) noexcept override
    {
        if (source < m_waits.size())
        {
            m_waits[source] = { wait, key.recordingId, true };
        }
        if (nullptr != m_target)
        {
            m_target->onArchiveWait(source, wait, key);
        }
    }

    struct WaitNote
    {
        archive::ArchiveWait wait = archive::ArchiveWait::NONE;
        std::int64_t recordingId = -1;
        bool fresh = false; // not logged yet
    };
    // One source's replays that did not open, for one reason.
    struct RefusalNote
    {
        std::uint64_t count = 0; // since the beginning was logged; 0 = none
        bool logged = false;     // the beginning
        bool opened = false;     // a replay has opened since the last one
        std::int64_t openedNs = -1; // seen by the agent
        char detail[140] = {};   // the first one's
    };
    using Refusals = std::array<RefusalNote, static_cast<std::size_t>(archive::OpenFailure::COUNT)>;
    // The last thing its archive said: every replay slot is taken.
    bool slotsFull(std::size_t source) const noexcept { return m_slotsFull[source]; } // source < MAX_SOURCES
    Refusals &refusals(std::size_t source) noexcept { return m_refusals[source]; } // source < MAX_SOURCES

    WaitNote &waitNote(std::size_t source) noexcept { return m_waits[source]; } // source < MAX_SOURCES

    const std::array<std::uint64_t, FAULT_KINDS> &faults() const noexcept { return m_faults; }
    archive::FaultKind lastFault(std::size_t source) const noexcept
    {
        return source < m_lastFault.size() ? m_lastFault[source] : archive::FaultKind::NONE;
    }
    // Nothing to stop on a source whose archive is gone or never answered.
    bool sourceIsDead(std::size_t source) const noexcept
    {
        const archive::FaultKind k = lastFault(source);
        return archive::FaultKind::ARCHIVE_GONE == k || archive::FaultKind::CONNECT_FAILED == k ||
            archive::FaultKind::NEVER_CONNECTED == k;
    }

private:
    void noteRefusal(const archive::SourceFault &fault) noexcept
    {
        const bool open = archive::FaultKind::REPLAY_OPEN == fault.kind || archive::FaultKind::REPLAY_STORAGE == fault.kind ||
            archive::FaultKind::REPLAY_ENDPOINT_UNRESOLVED == fault.kind || archive::FaultKind::POSITION_REJECTED == fault.kind;
        if (!open || fault.source >= m_refusals.size() || fault.openFailure >= m_refusals[fault.source].size())
        {
            return;
        }
        RefusalNote &note = m_refusals[fault.source][fault.openFailure];
        if (0 == note.count++)
        {
            std::snprintf(note.detail, sizeof(note.detail), "%s", fault.detail.c_str());
        }
        note.opened = false;
        note.openedNs = -1;
    }

    archive::FollowObserver *m_target = nullptr;
    std::array<std::uint64_t, FAULT_KINDS> m_faults{};
    std::array<WaitNote, archive::MAX_SOURCES> m_waits{};
    std::array<Refusals, archive::MAX_SOURCES> m_refusals{};
    std::array<bool, archive::MAX_SOURCES> m_slotsFull{};
    std::array<archive::FaultKind, archive::MAX_SOURCES> m_lastFault{};
};

}}}

#endif
