// LedgerRead over a model core that answers pages as the core does (users ascending, a page at one position, rows over
// several frames) while the test moves money between the pages, changes the leader and loses frames.
#include "doctest/doctest.h"

#include <cstdint>
#include <functional>
#include <map>
#include <vector>

#include "genesis/LedgerRead.h"

namespace gn = cluster_tools::app::genesis;

namespace {

struct Core
{
    struct User
    {
        std::map<std::int32_t, std::pair<std::int64_t, std::int64_t>> balances;
        std::map<std::int64_t, std::pair<std::int32_t, std::int64_t>> holds; // order -> (asset, remaining)
        std::int64_t changedAt = 0;
    };
    std::map<std::int64_t, User> users; // never erased: a user with nothing left is named with zero rows
    std::int64_t position = 1'000;
    std::size_t rowsPerFrame = 3;

    void set(std::int64_t user, std::int32_t asset, std::int64_t available, std::int64_t locked = 0)
    {
        position += 64;
        User &u = users[user];
        u.changedAt = position;
        0 == available && 0 == locked ? static_cast<void>(u.balances.erase(asset))
                                      : static_cast<void>(u.balances[asset] = { available, locked });
    }
    void hold(std::int64_t order, std::int64_t user, std::int32_t asset, std::int64_t remaining)
    {
        position += 64;
        users[user].changedAt = position;
        0 == remaining ? static_cast<void>(users[user].holds.erase(order))
                       : static_cast<void>(users[user].holds[order] = { asset, remaining });
    }

    struct Answer
    {
        std::vector<gn::LedgerPageRows> frames;
        gn::LedgerPageEnd end;
    };
    Answer answer(const gn::LedgerRead::Request &r)
    {
        position += 64;
        Answer a;
        a.end.asOfLogPosition = position;
        std::int32_t rows = 0;
        std::int64_t last = 0;
        const auto frame = [&]() -> gn::LedgerPageRows & {
            if (a.frames.empty() || a.frames.back().users.size() + a.frames.back().balances.size() +
                    a.frames.back().holds.size() >= rowsPerFrame)
            {
                a.frames.emplace_back();
            }
            return a.frames.back();
        };
        for (const auto &[id, u] : users)
        {
            if (id <= r.afterUserId || u.changedAt <= r.changedSince)
            {
                continue;
            }
            const auto own = static_cast<std::int32_t>(u.balances.size() + u.holds.size());
            if (0 != a.end.users && rows + own + 1 > r.maxRows)
            {
                a.end.nextUserId = last;
                break;
            }
            rows += own + 1;
            last = id;
            ++a.end.users;
            frame().users.push_back({ id, static_cast<std::int32_t>(u.balances.size()),
                static_cast<std::int32_t>(u.holds.size()) });
            for (const auto &[asset, b] : u.balances)
            {
                frame().balances.push_back({ id, asset, b.first, b.second });
                ++a.end.balances;
            }
            for (const auto &[order, h] : u.holds)
            {
                frame().holds.push_back({ order, id, h.first, h.second });
                ++a.end.holds;
            }
        }
        return a;
    }

    std::vector<gn::LedgerBalance> balances() const
    {
        std::vector<gn::LedgerBalance> all;
        for (const auto &[id, u] : users)
            for (const auto &[asset, b] : u.balances) all.push_back({ id, asset, b.first, b.second });
        return all;
    }
    std::vector<gn::LedgerHold> holds() const
    {
        std::vector<gn::LedgerHold> all;
        for (const auto &[id, u] : users)
            for (const auto &[order, h] : u.holds) all.push_back({ order, id, h.first, h.second });
        return all;
    }
    std::int64_t total() const
    {
        std::int64_t sum = 0;
        for (const auto &b : balances()) sum += b.available + b.locked;
        return sum;
    }
};

std::int64_t sum(const std::vector<gn::LedgerBalance> &all)
{
    std::int64_t s = 0;
    for (const auto &b : all) s += b.available + b.locked;
    return s;
}

void deliver(gn::LedgerRead &read, std::int64_t corr, const Core::Answer &a)
{
    for (const auto &f : a.frames)
    {
        read.onPage(corr, f);
    }
    read.onEnd(corr, a.end);
}

// Reads to the end; `between(n)` runs after the n-th page was taken. The number of pages, or -1 when it did not end.
int readAll(gn::LedgerRead &read, Core &core, const std::function<void(int)> &between = [](int) {})
{
    std::int64_t corr = 700;
    for (int n = 1; n <= 200; ++n)
    {
        read.asked(++corr);
        deliver(read, corr, core.answer(read.request()));
        if (!read.take())
        {
            return -1;
        }
        if (read.whole())
        {
            return n;
        }
        between(n);
    }
    return -1;
}

Core filled(int users)
{
    Core core;
    for (int u = 1; u <= users; ++u)
    {
        core.set(u, 0, 1'000 + u);
        core.set(u, 1, 10 * u, u);
        core.hold(9'000 + u, u, 1, u);
    }
    return core;
}

const std::array<std::int32_t, 4> CHANGED{ 40, 40, 80, 160 };

}

TEST_CASE("a quiet ledger in one page is whole at that page's position")
{
    Core core = filled(3);
    gn::LedgerRead read;
    CHECK(gn::LedgerRead::PAGE_ROWS == read.request().maxRows);
    CHECK(1 == readAll(read, core));
    CHECK(core.position == read.asOfLogPosition());
    CHECK(core.balances() == read.balances());
    CHECK(core.holds() == read.holds());
}

TEST_CASE("an empty ledger is whole and empty")
{
    Core core;
    gn::LedgerRead read;
    CHECK(1 == readAll(read, core));
    CHECK((read.balances().empty() && read.holds().empty()));
}

TEST_CASE("an account that changes while pages are read is read again and no money is counted twice")
{
    Core core = filled(20);
    const std::int64_t money = core.total();
    gn::LedgerRead read(12, CHANGED); // 3 users a page
    const int pages = readAll(read, core, [&](int n) {
        if (n <= 5)
        {
            // user 1, already read, pays user 20, not read yet: the pages alone would hold the 100 twice
            core.set(1, 0, core.users[1].balances[0].first - 100);
            core.set(20, 0, core.users[20].balances[0].first + 100);
        }
    });
    CHECK(pages > 7);
    REQUIRE(read.whole());
    CHECK_MESSAGE(money == sum(read.balances()), "money of two moments was added up");
    CHECK(core.balances() == read.balances());
    CHECK(core.holds() == read.holds());
}

TEST_CASE("a user with nothing left goes, and one that arrives during the read is there")
{
    Core core = filled(10);
    gn::LedgerRead read(12, CHANGED);
    readAll(read, core, [&](int n) {
        if (2 == n)
        {
            core.set(1, 0, 0);
            core.set(1, 1, 0);
            core.hold(9'001, 1, 1, 0);
            core.set(77, 0, 5);
        }
    });
    REQUIRE(read.whole());
    CHECK(core.balances() == read.balances());
    CHECK(core.holds() == read.holds());
    CHECK(read.balances().front().userId == 2);
    CHECK(read.balances().back().userId == 77);
}

TEST_CASE("money that never rests never gives a whole ledger, and each round may take more rows")
{
    Core core = filled(40);
    gn::LedgerRead read(12, { 8, 8, 12, 16 });
    std::vector<std::int32_t> asked;
    const int pages = readAll(read, core, [&](int) {
        asked.push_back(read.request().maxRows);
        for (int u = 1; u <= 40; ++u)
        {
            core.set(u, 0, core.users[u].balances[0].first + 1);
        }
    });
    CHECK(-1 == pages);
    CHECK_FALSE(read.whole());
    CHECK(read.anyPage());
    CHECK(12 == asked.front());
    CHECK(16 == asked.back());
}

TEST_CASE("a leader change between two pages: the page is asked for again and the read goes on")
{
    Core core = filled(20);
    gn::LedgerRead read(12, CHANGED);
    read.asked(1);
    deliver(read, 1, core.answer(read.request()));
    REQUIRE(read.take());
    const auto second = read.request();

    // the old leader sent the first frame of page 2 and died
    read.asked(2);
    const Core::Answer lost = core.answer(second);
    REQUIRE(lost.frames.size() > 1);
    read.onPage(2, lost.frames.front());
    CHECK_FALSE(read.answered());
    CHECK_FALSE(read.take());
    CHECK((second.afterUserId == read.request().afterUserId && second.changedSince == read.request().changedSince));

    // money moved under the new leader before the page was asked for again; the rest of the old answer comes late
    core.set(1, 0, 1);
    core.set(4, 0, 2);
    read.asked(3);
    for (std::size_t f = 1; f < lost.frames.size(); ++f)
    {
        read.onPage(2, lost.frames[f]);
    }
    read.onEnd(2, lost.end);
    CHECK_FALSE_MESSAGE(read.answered(), "the end of an older request ended this one");
    deliver(read, 3, core.answer(read.request()));
    REQUIRE(read.take());
    REQUIRE(readAll(read, core) > 0);
    CHECK(core.balances() == read.balances());
    CHECK(core.holds() == read.holds());
}

TEST_CASE("a page with its end or any one frame lost is not taken")
{
    Core core = filled(4);
    gn::LedgerRead read;
    const Core::Answer a = core.answer(read.request());
    REQUIRE(a.frames.size() > 3);
    std::int64_t corr = 0;
    read.asked(++corr);
    for (const auto &f : a.frames)
    {
        read.onPage(corr, f);
    }
    CHECK_FALSE_MESSAGE(read.take(), "a page without its end was taken");
    for (std::size_t lost = 0; lost < a.frames.size(); ++lost)
    {
        read.asked(++corr);
        for (std::size_t f = 0; f < a.frames.size(); ++f)
        {
            if (f != lost)
            {
                read.onPage(corr, a.frames[f]);
            }
        }
        read.onEnd(corr, a.end);
        CHECK_FALSE_MESSAGE(read.take(), "a page without frame ", lost, " was taken");
    }
    CHECK_FALSE(read.anyPage());
    read.asked(++corr);
    deliver(read, corr, a);
    CHECK(read.take());
    CHECK(read.whole());
    CHECK_FALSE_MESSAGE(read.take(), "an answer was taken twice");
    CHECK(core.balances() == read.balances());
}

TEST_CASE("more pages than fit one frame, and more frames than fit one page")
{
    Core core = filled(500);
    for (const std::size_t rowsPerFrame : { std::size_t{ 1 }, std::size_t{ 7 }, std::size_t{ 100'000 } })
    {
        core.rowsPerFrame = rowsPerFrame;
        gn::LedgerRead read(100, CHANGED);
        CHECK(21 == readAll(read, core)); // 20 pages of 25 users, then one answer that names nobody
        CHECK(core.balances() == read.balances());
        CHECK(core.holds() == read.holds());
    }
}
