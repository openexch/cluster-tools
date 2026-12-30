#include "genesis/GenesisSeams.h"

#include <array>
#include <atomic>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace cluster_tools { namespace app { namespace genesis { namespace seams {

const char *ruleName(Rule rule) noexcept
{
    switch (rule)
    {
        case Rule::EMPTINESS_CHECK: return "EMPTINESS_CHECK";
        case Rule::PREFIX_CHECK: return "PREFIX_CHECK";
        case Rule::LIMITS_STEP: return "LIMITS_STEP";
        case Rule::BUILD_CHECK: return "BUILD_CHECK";
        case Rule::SERVICES_CHECK: return "SERVICES_CHECK";
        case Rule::LISTING_BUILD: return "LISTING_BUILD";
        case Rule::LISTING_JUDGEMENT: return "LISTING_JUDGEMENT";
        case Rule::LISTING_CONFIG: return "LISTING_CONFIG";
        case Rule::OPEN_ONE_MARKET: return "OPEN_ONE_MARKET";
        case Rule::LISTING_PREPARED: return "LISTING_PREPARED";
        case Rule::LISTING_ROOM: return "LISTING_ROOM";
        case Rule::GENESIS_ROWS: return "GENESIS_ROWS";
        case Rule::LISTING_PROOF: return "LISTING_PROOF";
        case Rule::LISTING_PROOF_LEADER: return "LISTING_PROOF_LEADER";
        case Rule::PAUSE_CHECK: return "PAUSE_CHECK";
        case Rule::LEDGER_PAGE_COUNTS: return "LEDGER_PAGE_COUNTS";
        case Rule::LEDGER_ONE_MOMENT: return "LEDGER_ONE_MOMENT";
        case Rule::SWITCH_MEMBERS: return "SWITCH_MEMBERS";
        case Rule::SWITCH_FOLLOWED: return "SWITCH_FOLLOWED";
        case Rule::COUNT: break;
    }
    return "?";
}

#ifdef CT_TEST_SEAMS
namespace {
std::array<std::atomic<int>, static_cast<std::size_t>(Rule::COUNT)> g_state{}; // 0 unread, 1 on, 2 off
}

bool disabled(Rule rule) noexcept
{
    auto &slot = g_state[static_cast<std::size_t>(rule)];
    int value = slot.load(std::memory_order_relaxed);
    if (0 == value)
    {
        char name[96];
        std::snprintf(name, sizeof(name), "CT_TEST_DISABLE_%s", ruleName(rule));
        const char *env = std::getenv(name);
        value = (nullptr != env && std::strcmp(env, "1") == 0) ? 2 : 1;
        slot.store(value, std::memory_order_relaxed);
    }
    return 2 == value;
}

void resetForTest() noexcept
{
    for (auto &slot : g_state)
    {
        slot.store(0, std::memory_order_relaxed);
    }
}

std::int64_t exitAfterSends() noexcept
{
    const char *env = std::getenv("CT_GENESIS_TC_EXIT_AFTER_SENDS");
    if (nullptr == env)
    {
        return 0;
    }
    std::int64_t n = 0;
    const auto r = std::from_chars(env, env + std::strlen(env), n);
    return (r.ec == std::errc() && n > 0) ? n : 0;
}
#endif

}}}}
