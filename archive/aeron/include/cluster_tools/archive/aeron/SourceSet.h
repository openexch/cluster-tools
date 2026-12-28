#ifndef CLUSTER_TOOLS_ARCHIVE_AERON_SOURCE_SET_H
#define CLUSTER_TOOLS_ARCHIVE_AERON_SOURCE_SET_H

// The configured archive sources in failover order: a ChainFollower per source, one ResumeMemo with a memo per
// source, and the AttachSet that says which of them are attached (the followed one and at most one scout). The owner
// decides failover; SourceSet executes it. With no owner verdict a faulted source
// backs off 1 s and re-attaches itself (cpp: P3 parity).

#include "cluster_tools/archive/ArchiveSettings.h"
#include "cluster_tools/archive/AttachSet.h"
#include "cluster_tools/archive/aeron/ChainFollower.h"

#include <memory>
#include <vector>

namespace cluster_tools { namespace archive { namespace aeron_archive {

class SourceSet
{
public:
    SourceSet(const ArchiveSettings &settings, std::shared_ptr<::aeron::Aeron> aeron,
        std::shared_ptr<client::aeron_transport::AeronFatalMonitor> monitor, ArchiveMetrics &metrics,
        FollowObserver *observer, ArchiveSourceSeams seams = {}, FollowSettings followOverrides = {},
        ExitAction exit = &client::aeron_transport::AeronFatalMonitor::exitProcess);

    std::size_t size() const noexcept { return m_followers.size(); }
    std::size_t current() const noexcept { return m_attached.current(); }

    void start(TimePoint now, std::size_t first = 0);
    // 3.2 step 3: at most `fragmentLimit` fragments of the followed source and of the scout. Returns the followed one's.
    int doWork(FrameSink &sink, int fragmentLimit, TimePoint now);

    // 5.4 step 2: every FeedPositionReport.
    void onReport(std::int64_t epoch, std::int64_t lastAppliedJournalSeq) { m_memo.onReport(epoch, lastAppliedJournalSeq); }
    void switchTo(std::size_t index, TimePoint now);
    void reattach(TimePoint now); // rewind the current source to its memo (fence, hole verification)
    int othersRead() const noexcept { return m_attached.othersRead(); }
    void scout(std::size_t index, TimePoint now) { m_attached.scout(index, now); }
    void reattachScout(TimePoint now) { m_attached.reattachScout(now); }
    void endScout(TimePoint now) { m_attached.endScout(now); }
    void adoptScout(TimePoint now) { m_attached.adoptScout(now); }
    void stop(TimePoint now);     // shutdown: finish the replays and disconnect
    bool idle() const { return m_attached.idle(); }
    // The expected-epoch filter of every source (FollowPolicy::expectEpoch); throws below 1.
    void expectEpoch(std::int64_t epoch, TimePoint now);
    // The reader checkpoint value of the attached source at the owner's logical sequence.
    ReaderCheckpoint readerCheckpoint(std::int64_t logicalSeq) const { return m_memo.readerCheckpoint(m_attached.current(), logicalSeq); }

    // Section 7 row C2: every configured source refused for MTU_MISMATCH.
    bool allRefusedForMtu() const;

    ResumeMemo &memo() noexcept { return m_memo; }
    ChainFollower &follower(std::size_t index) { return *m_followers.at(index); }

private:
    ArchiveMetrics &m_metrics;
    ResumeMemo m_memo;
    std::vector<std::unique_ptr<ChainFollower>> m_followers;
    AttachSet<ChainFollower> m_attached;
};

}}}

#endif
