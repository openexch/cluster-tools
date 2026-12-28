#ifndef CLUSTER_TOOLS_ARCHIVE_ATTACH_SET_H
#define CLUSTER_TOOLS_ARCHIVE_ATTACH_SET_H

// Which of the configured sources are attached: the FOLLOWED one, and at most one SCOUT beside it. The owner decides;
// this executes. Pure, so the sequencing the tests drive over simulated archives is the one that ships.
//
//   switchTo(i)   the followed source finishes its replay and disconnects, then source i attaches and is followed
//   scout(i)      source i attaches beside the followed one (the followed one is not touched)
//   adoptScout()  the scout IS the followed source from now on, with its running replay; the old one is released
//   endScout()    the scout is released
//
// A released source is stepped until it has disconnected, and a source that is still being released is attached again
// only after that.
//
// Follower: int doWork(FrameSink &, int fragmentLimit, TimePoint); FollowPolicy &policy();

#include "cluster_tools/archive/FollowPolicy.h"

#include <cstddef>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace cluster_tools { namespace archive {

template<typename Follower>
class AttachSet
{
public:
    void add(Follower &follower) { m_followers.push_back(&follower); }
    std::size_t size() const noexcept { return m_followers.size(); }
    std::size_t current() const noexcept { return m_current; }
    std::optional<std::size_t> scouting() const noexcept { return m_scout; }

    void start(TimePoint now, std::size_t first)
    {
        m_current = first;
        at(first).policy().attach(now);
    }

    // One step of every attached source, the followed one first. Returns what the followed source read; what the others
    // read is othersRead(): the owner's "the feed is empty" must not wait for a scout that is catching up.
    int doWork(FrameSink &sink, int fragmentLimit, TimePoint now)
    {
        const int work = m_followers[m_current]->doWork(sink, fragmentLimit, now);
        m_othersRead = 0;
        for (std::size_t i = 0; i < m_followers.size(); ++i)
        {
            if (i != m_current && !released(i))
            {
                m_othersRead += m_followers[i]->doWork(sink, m_scout == i ? fragmentLimit : 0, now);
            }
        }
        if (m_pending && released(m_current) && released(*m_pending))
        {
            m_current = *std::exchange(m_pending, std::nullopt);
            m_followers[m_current]->policy().attach(now);
        }
        if (m_scoutDue && released(*m_scout))
        {
            m_scoutDue = false;
            m_followers[*m_scout]->policy().attach(now);
        }
        return work;
    }
    int othersRead() const noexcept { return m_othersRead; }

    void switchTo(std::size_t index, TimePoint now)
    {
        (void)at(index);
        if (index == m_current && !m_pending)
        {
            return;
        }
        if (m_scout == index)
        {
            endScout(now);
        }
        m_pending = index;
        m_followers[m_current]->policy().detach(now);
    }

    void reattach(TimePoint now) { m_followers[m_current]->policy().reattach(now); }

    void scout(std::size_t index, TimePoint now)
    {
        (void)at(index);
        endScout(now);
        if (index == m_current || m_pending == index)
        {
            return; // a source is never attached twice
        }
        m_scout = index;
        m_scoutDue = true;
    }

    void reattachScout(TimePoint now)
    {
        if (m_scout && !m_scoutDue)
        {
            m_followers[*m_scout]->policy().reattach(now);
        }
    }

    void endScout(TimePoint now)
    {
        if (m_scout && !m_scoutDue)
        {
            m_followers[*m_scout]->policy().detach(now);
        }
        m_scout.reset();
        m_scoutDue = false;
    }

    void adoptScout(TimePoint now)
    {
        if (!m_scout || m_scoutDue)
        {
            return;
        }
        const std::size_t old = m_current;
        m_current = *std::exchange(m_scout, std::nullopt);
        m_pending.reset();
        m_followers[old]->policy().detach(now);
    }

    void stop(TimePoint now)
    {
        m_pending.reset();
        endScout(now);
        m_followers[m_current]->policy().detach(now);
    }

    // Every source is released.
    bool idle() const
    {
        for (std::size_t i = 0; i < m_followers.size(); ++i)
        {
            if (!m_followers[i]->policy().idle())
            {
                return false;
            }
        }
        return true;
    }

private:
    Follower &at(std::size_t index)
    {
        if (index >= m_followers.size())
        {
            throw std::out_of_range("AttachSet: source " + std::to_string(index));
        }
        return *m_followers[index];
    }

    bool released(std::size_t index) const
    {
        const FollowPolicy &policy = m_followers[index]->policy();
        return policy.idle() && !policy.wantsDisconnect();
    }

    std::vector<Follower *> m_followers;
    std::size_t m_current = 0;
    std::optional<std::size_t> m_pending;
    std::optional<std::size_t> m_scout;
    bool m_scoutDue = false; // asked for, not attached yet (the source may still be being released)
    int m_othersRead = 0;
};

}}

#endif
