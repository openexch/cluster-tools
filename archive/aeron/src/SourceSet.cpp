#include "cluster_tools/archive/aeron/SourceSet.h"

#include <stdexcept>

namespace cluster_tools { namespace archive { namespace aeron_archive {

SourceSet::SourceSet(const ArchiveSettings &settings, std::shared_ptr<::aeron::Aeron> aeron,
    std::shared_ptr<client::aeron_transport::AeronFatalMonitor> monitor, ArchiveMetrics &metrics,
    FollowObserver *observer, ArchiveSourceSeams seams, FollowSettings followOverrides, ExitAction exit) :
    m_metrics(metrics), m_memo(settings.archives.size(), &metrics)
{
    if (settings.archives.empty() || settings.archives.size() > MAX_SOURCES)
    {
        throw std::invalid_argument("SourceSet: 1.." + std::to_string(MAX_SOURCES) + " archives");
    }
    FollowSettings follow = followOverrides;
    follow.journalMtu = settings.journalMtu;
    follow.journalStreamId = settings.journalStreamId;
    for (std::size_t i = 0; i < settings.archives.size(); ++i)
    {
        ArchiveSourceConfig config;
        config.identity.endpoint = settings.archives[i].text();
        config.identity.controlStreamId = settings.controlStreamId;
        config.identity.journalStreamId = settings.journalStreamId;
        config.identity.channel = settings.journalChannel;
        config.localHost = settings.localHost;
        config.replayStreamId = settings.replayStreamId;
        config.keyByArchiveId = follow.keyByArchiveId;
        config.credentials = settings.credentials;
        m_followers.push_back(std::make_unique<ChainFollower>(
            i, config, follow, m_memo, aeron, monitor, &metrics, observer, seams, exit));
        m_attached.add(*m_followers.back());
    }
}

void SourceSet::start(TimePoint now, std::size_t first)
{
    m_attached.start(now, first);
}

int SourceSet::doWork(FrameSink &sink, int fragmentLimit, TimePoint now)
{
    return m_attached.doWork(sink, fragmentLimit, now);
}

void SourceSet::switchTo(std::size_t index, TimePoint now)
{
    m_attached.switchTo(index, now);
}

void SourceSet::reattach(TimePoint now)
{
    m_attached.reattach(now);
}

void SourceSet::stop(TimePoint now)
{
    m_attached.stop(now);
}

void SourceSet::expectEpoch(std::int64_t epoch, TimePoint now)
{
    for (auto &follower : m_followers)
    {
        follower->policy().expectEpoch(epoch, now); // an idle follower only records it
    }
}

bool SourceSet::allRefusedForMtu() const
{
    for (std::size_t i = 0; i < m_followers.size(); ++i)
    {
        if (0 == m_metrics.sourceRefusedMtu[i].load(std::memory_order_relaxed))
        {
            return false;
        }
    }
    return true;
}

}}}
