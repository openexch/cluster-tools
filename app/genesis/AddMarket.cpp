#include "genesis/AddMarket.h"

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <limits>
#include <set>
#include <sstream>

#include "genesis/Json.h"
#include "genesis/JsonFields.h"
#include "genesis/MemberHealth.h"

namespace cluster_tools { namespace app { namespace genesis {

namespace {

using json::Fields;
using json::Value;

constexpr std::int64_t I32_MAX = std::numeric_limits<std::int32_t>::max();
constexpr std::int64_t I64_MAX = std::numeric_limits<std::int64_t>::max();
// 4294967295 is the null value of the uint32 field on both wires.
constexpr std::int64_t CONFIG_VERSION_MAX = std::numeric_limits<std::uint32_t>::max() - 1LL;

template<typename Int>
bool integerText(std::string_view text, Int &out)
{
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), out);
    return !text.empty() && std::errc() == parsed.ec && text.data() + text.size() == parsed.ptr;
}

// SBE pads a short text with zeros and a longer one is cut or refused by the codec: both are refused here.
std::string code(Fields &f, const char *key, std::size_t maxLength)
{
    const std::string s = f.text(key);
    if (s.empty() || s.size() > maxLength || std::any_of(s.begin(), s.end(), [](char c) { return c <= 0x20 || c >= 0x7f; }))
    {
        f.error(f.where() + "." + key + " must be 1.." + std::to_string(maxLength) + " printable ASCII characters");
    }
    return s;
}

}

ListingResult parseListing(const std::string &text)
{
    ListingResult result;
    std::vector<std::string> &errors = result.errors;
    MarketListing &l = result.listing;
    const json::ParseResult parsed = json::parse(text);
    if (!parsed.ok())
    {
        errors.push_back("the add-market input is not valid JSON: " + parsed.error);
        return result;
    }
    Fields f(parsed.value, "the add-market input", errors);
    if (!f.isObject())
    {
        return result;
    }
    l.genesisId = f.integer("genesisId", 1, I64_MAX);
    l.expectedConfigVersion = static_cast<std::uint32_t>(f.integer("expectedConfigVersion", 1, CONFIG_VERSION_MAX));
    if (const Value *v = f.object("market"))
    {
        Fields m(*v, "market", errors);
        CoreMarket &row = l.market;
        row.marketId = static_cast<std::int32_t>(m.integer("marketId", 1, CATALOG_MAX_MARKETS));
        row.symbol = code(m, "symbol", 16);
        row.baseAssetId = static_cast<std::int32_t>(m.integer("baseAssetId", 0, CATALOG_MAX_ASSETS - 1));
        row.quoteAssetId = static_cast<std::int32_t>(m.integer("quoteAssetId", 0, CATALOG_MAX_ASSETS - 1));
        row.tickSize = m.integer("tickSize", 1, I64_MAX);
        row.minPrice = m.integer("minPrice", 1, I64_MAX);
        row.maxPrice = m.integer("maxPrice", 1, I64_MAX);
        row.lotSize = m.integer("lotSize", 1, I64_MAX);
        m.finish();
    }
    if (const Value *v = f.object("risk"))
    {
        Fields m(*v, "risk", errors);
        RiskRow &row = l.risk;
        row.marketId = l.market.marketId;
        row.minQuantity = m.integer("minQuantity", 1, I64_MAX);
        row.maxQuantity = m.integer("maxQuantity", 1, I64_MAX);
        row.minNotional = m.integer("minNotional", 0, I64_MAX);
        row.maxNotional = m.integer("maxNotional", 0, I64_MAX);
        row.priceCollarBps = static_cast<std::uint32_t>(m.integer("priceCollarBps", 0, MAX_BPS));
        row.maxOrdersPerSec = static_cast<std::int32_t>(m.integer("maxOrdersPerSec", 1, I32_MAX));
        row.maxOrdersPerMin = static_cast<std::int32_t>(m.integer("maxOrdersPerMin", 1, I32_MAX));
        row.maxOpenOrders = static_cast<std::int32_t>(m.integer("maxOpenOrders", 1, I32_MAX));
        row.maxPositionPerMarket = m.integer("maxPositionPerMarket", 1, I64_MAX);
        row.marketBuySlippageBps = static_cast<std::uint32_t>(m.integer("marketBuySlippageBps", 0, MAX_BPS));
        m.finish();
    }
    if (const Value *v = f.object("exampleOrder"))
    {
        Fields m(*v, "exampleOrder", errors);
        l.examplePrice = m.integer("price", 1, I64_MAX);
        l.exampleQuantity = m.integer("quantity", 1, I64_MAX);
        m.finish();
    }
    if (const Value *v = f.array("newAssets"))
    {
        if (v->items.size() > 2)
        {
            f.error("newAssets must hold at most 2 assets");
        }
        for (std::size_t i = 0; i < v->items.size(); ++i)
        {
            Fields a(v->items[i], "newAssets[" + std::to_string(i) + "]", errors);
            if (!a.isObject())
            {
                continue;
            }
            CoreAsset row;
            row.assetId = static_cast<std::int32_t>(a.integer("assetId", 0, CATALOG_MAX_ASSETS - 1));
            row.code = code(a, "code", 8);
            row.scale = static_cast<std::uint8_t>(a.integer("scale", CORE_ASSET_SCALE, CORE_ASSET_SCALE));
            a.finish();
            l.newAssets.push_back(row);
        }
        std::sort(l.newAssets.begin(), l.newAssets.end(),
            [](const CoreAsset &a, const CoreAsset &b) { return a.assetId < b.assetId; });
    }
    f.finish();
    return result;
}

const char *stepName(AddMarketCommand::Step step) noexcept
{
    switch (step)
    {
        case AddMarketCommand::Step::PREPARE: return "prepare";
        case AddMarketCommand::Step::CORE: return "core";
        case AddMarketCommand::Step::MATCH: return "match";
        case AddMarketCommand::Step::OPEN: return "open";
        case AddMarketCommand::Step::STATUS: return "status";
    }
    return "?";
}

AddMarketCommandResult parseAddMarket(const std::vector<std::string> &args)
{
    using Step = AddMarketCommand::Step;
    AddMarketCommandResult r;
    AddMarketCommand &c = r.command;
    if (args.empty() || ("prepare" != args[0] && "core" != args[0] && "match" != args[0] && "open" != args[0] && "status" != args[0]))
    {
        r.error = "add-market needs a step: prepare, core, match, open or status";
        return r;
    }
    c.step = "prepare" == args[0] ? Step::PREPARE : "core" == args[0] ? Step::CORE : "match" == args[0] ? Step::MATCH :
        "open" == args[0] ? Step::OPEN : Step::STATUS;
    std::size_t next = 1;
    const bool takesFile = Step::PREPARE == c.step || Step::CORE == c.step;
    if (takesFile)
    {
        if (args.size() < 2 || args[1].empty() || '-' == args[1].front())
        {
            r.error = "add-market " + args[0] + " needs the input file";
            return r;
        }
        c.file = args[1];
        next = 2;
    }
    std::vector<std::string> required;
    if (!takesFile)
    {
        required.push_back("--market-id");
    }
    if (Step::STATUS != c.step)
    {
        required.insert(required.end(), { "--core-build", "--match-build" });
    }
    std::set<std::string> seen;
    for (; next < args.size(); next += 2)
    {
        const std::string &flag = args[next];
        if (required.end() == std::find(required.begin(), required.end(), flag))
        {
            r.error = "add-market " + args[0] + " does not take '" + flag + "'";
            return r;
        }
        if (!seen.insert(flag).second || next + 1 == args.size() || args[next + 1].empty())
        {
            r.error = flag + " must be given once, with a value";
            return r;
        }
        const std::string &value = args[next + 1];
        bool ok = true;
        if ("--market-id" == flag)
        {
            ok = integerText(value, c.marketId) && c.marketId >= 1 && c.marketId <= CATALOG_MAX_MARKETS;
        }
        else
        {
            ok = "unknown" != value; // what a member without a build record names
            ("--core-build" == flag ? c.coreBuild : c.matchBuild) = value;
        }
        if (!ok)
        {
            r.error = flag + " cannot be '" + value + "'";
            return r;
        }
    }
    for (const std::string &flag : required)
    {
        if (0 == seen.count(flag))
        {
            r.error = "add-market " + args[0] + " needs " + flag;
            return r;
        }
    }
    return r;
}

const char *outcomeName(Outcome outcome) noexcept
{
    switch (outcome)
    {
        case Outcome::ACCEPTED: return "ACCEPTED";
        case Outcome::FAILED: return "FAILED";
        case Outcome::REFUSED: return "REFUSED";
        case Outcome::DUPLICATE: return "DUPLICATE";
        case Outcome::STALE: return "STALE";
        case Outcome::REJECTED: return "REJECTED";
        case Outcome::NO_ANSWER: return "NO_ANSWER";
    }
    return "?";
}

int exitCode(Outcome outcome) noexcept
{
    switch (outcome)
    {
        case Outcome::ACCEPTED: return 0;
        case Outcome::FAILED: return 1;
        case Outcome::REFUSED: return 3;
        case Outcome::DUPLICATE: return 10;
        case Outcome::STALE: return 11;
        case Outcome::REJECTED: return 12;
        case Outcome::NO_ANSWER: return 13;
    }
    return 13;
}

std::optional<std::int64_t> metricValue(const std::string &metrics, const std::string &name)
{
    std::istringstream input(metrics);
    const std::string prefix = name + " ";
    std::string line;
    std::optional<std::int64_t> found;
    while (std::getline(input, line))
    {
        if (!line.starts_with(prefix))
        {
            continue;
        }
        std::int64_t value = 0;
        if (found || !integerText(std::string_view(line).substr(prefix.size()), value))
        {
            return std::nullopt;
        }
        found = value;
    }
    return found;
}

MatchMember matchMember(const MemberBuild &member)
{
    MatchMember m;
    m.memberId = member.memberId;
    m.build = member.build;
    m.problem = member.problem;
    if (!m.problem.empty())
    {
        return m;
    }
    m.configHash = member.meConfigHash;
    m.roomBytes = metricValue(member.metrics, "match_listing_room_bytes");
    m.costBytes = metricValue(member.metrics, "match_listing_cost_bytes");
    m.preparedMarket = metricValue(member.metrics, "match_listing_prepared_market");
    m.preparedHash = unsignedMetric(member.metrics, "match_listing_prepared_hash");
    m.prepareAttempts = metricValue(member.metrics, "match_listing_prepare_attempts_total");
    auto read = [&](const char *name) -> std::int64_t {
        const auto value = metricValue(member.metrics, name);
        if (!value && m.problem.empty())
        {
            m.problem = std::string("/metrics has no ") + name;
        }
        return value.value_or(0);
    };
    const std::int64_t impl = read("match_engine_effective_impl");
    m.created.impl = 0 == impl ? domain::EngineImpl::ARRAY : domain::EngineImpl::UNKNOWN;
    m.created.bookCapacity = read("match_engine_effective_book_capacity");
    m.created.maxMatchesPerOrder = read("match_engine_effective_max_matches_per_order");
    m.created.maxOrdersPerLevel = read("match_engine_effective_max_orders_per_level");
    const std::int64_t configVersion = read("match_engine_effective_config_version");
    m.accepted = read("match_add_market_accepted_total");
    m.duplicates = read("match_add_market_duplicates_total");
    m.stale = read("match_add_market_stale_total");
    m.rejected = read("match_add_market_rejects_total");
    if (m.problem.empty() && m.configHash.empty())
    {
        m.problem = "/metrics has no match_engine_effective_config_hash";
    }
    if (m.problem.empty() && domain::EngineImpl::UNKNOWN == m.created.impl)
    {
        m.problem = "no EngineConfig recorded (match_engine_effective_impl " + std::to_string(impl) + ")";
    }
    if (m.problem.empty() && (configVersion < 1 || configVersion > CONFIG_VERSION_MAX))
    {
        m.problem = 0 == configVersion ? "no genesis recorded (match_engine_effective_config_version 0)" :
            "match_engine_effective_config_version " + std::to_string(configVersion) + " is not a configVersion";
    }
    m.configVersion = m.problem.empty() ? static_cast<std::uint32_t>(configVersion) : 0;
    return m;
}

std::vector<domain::MarketDef> matchRows(const std::vector<CoreMarket> &catalog)
{
    std::vector<domain::MarketDef> rows;
    for (const CoreMarket &m : catalog)
    {
        rows.push_back({ m.marketId, m.symbol, m.minPrice, m.maxPrice, m.tickSize });
    }
    std::sort(rows.begin(), rows.end(),
        [](const domain::MarketDef &a, const domain::MarketDef &b) { return a.marketId < b.marketId; });
    return rows;
}

std::optional<std::size_t> recordedRows(const MatchMember &member, const std::vector<domain::MarketDef> &catalog)
{
    domain::EngineConfig config = member.created;
    config.markets.clear();
    for (std::size_t n = 1; n <= catalog.size(); ++n)
    {
        config.markets.push_back(catalog[n - 1]);
        if (engineConfigHash(config) == member.configHash)
        {
            return n;
        }
    }
    return std::nullopt;
}

std::string listingBuildRefusal(const std::vector<MemberBuild> &members, const std::string &coreBuild,
    const std::string &matchBuild)
{
    std::string wrong;
    bool core = false;
    bool me = false;
    for (const MemberBuild &m : members)
    {
        const bool isCore = "core" == m.cluster;
        (isCore ? core : me) = true;
        const std::string &expected = isCore ? coreBuild : matchBuild;
        std::string why = m.problem;
        if (why.empty() && m.build != expected)
        {
            why = "runs build " + m.build + ", not " + expected;
        }
        if (why.empty() && !isCore && !metricValue(m.metrics, "match_add_market_accepted_total"))
        {
            why = "runs a build without the command (no match_add_market_accepted_total on /metrics)";
        }
        if (!why.empty())
        {
            wrong += (wrong.empty() ? "" : "; ") + m.cluster + " member " + std::to_string(m.memberId) + ": " + why;
        }
    }
    if (!core || !me)
    {
        wrong += (wrong.empty() ? "" : "; ") + std::string("the members of both clusters must be read");
    }
    return wrong;
}

std::string matchConfigRefusal(const std::vector<MatchMember> &members)
{
    for (const MatchMember &m : members)
    {
        const MatchMember &first = members.front();
        if (m.configVersion != first.configVersion || m.configHash != first.configHash)
        {
            const auto config = [](const MatchMember &x) {
                return "ME member " + std::to_string(x.memberId) + " reports configVersion " +
                    std::to_string(x.configVersion) + " (config hash " + x.configHash + ")";
            };
            return "the ME members differ: " + config(first) + ", " + config(m);
        }
    }
    return {};
}

std::string listingRoomRefusal(const std::vector<MatchMember> &members, const domain::MarketDef &row)
{
    if (members.empty())
    {
        return "no ME member was read";
    }
    for (const MatchMember &m : members)
    {
        const std::string who = "ME member " + std::to_string(m.memberId);
        if (!m.problem.empty())
        {
            return who + ": " + m.problem;
        }
        if (!m.roomBytes || !m.costBytes)
        {
            return who + ": /metrics has no " + (!m.roomBytes ? "match_listing_room_bytes" : "match_listing_cost_bytes");
        }
        const std::string gauges = "match_listing_room_bytes " + std::to_string(*m.roomBytes) +
            ", match_listing_cost_bytes " + std::to_string(*m.costBytes);
        if (*m.roomBytes < 0 || *m.costBytes < 0)
        {
            return who + " does not know whether market " + std::to_string(row.marketId) + " fits its heap (" + gauges + ")";
        }
        if (*m.roomBytes < *m.costBytes)
        {
            return who + " has room for " + std::to_string(*m.roomBytes) + " bytes and market " +
                std::to_string(row.marketId) + " needs " + std::to_string(*m.costBytes);
        }
    }
    return {};
}

std::string preparedHash(std::int64_t genesisId, std::uint32_t configVersion, const domain::MarketDef &row)
{
    return shortHash("prepared-market-v1|genesisId=" + std::to_string(genesisId) + "|configVersion=" +
        std::to_string(configVersion) + "|" + std::to_string(row.marketId) + "," + row.symbol + "," +
        std::to_string(row.minPrice) + "," + std::to_string(row.maxPrice) + "," + std::to_string(row.tickSize));
}

bool hasPrepared(const MatchMember &m, std::int64_t genesisId, const domain::MarketDef &row)
{
    return m.problem.empty() && m.preparedMarket && *m.preparedMarket == row.marketId &&
        m.preparedHash == preparedHash(genesisId, m.configVersion, row);
}

std::string jsonText(const std::string &s)
{
    std::string out = "\"";
    for (const char c : s)
    {
        if ('"' == c || '\\' == c)
        {
            out += '\\';
            out += c;
        }
        else if (static_cast<unsigned char>(c) < 0x20)
        {
            char escaped[8];
            std::snprintf(escaped, sizeof(escaped), "\\u%04x", static_cast<unsigned>(c));
            out += escaped;
        }
        else
        {
            out += c;
        }
    }
    return out + "\"";
}

std::string resultLine(AddMarketCommand::Step step, std::int32_t marketId, const AddMarketReport &r)
{
    const bool read = AddMarketCommand::Step::STATUS == step && Outcome::ACCEPTED == r.outcome;
    std::string out = std::string("{\"schema\":\"ct-genesis-add-market/1\",\"step\":\"") + stepName(step) +
        "\",\"marketId\":" + std::to_string(marketId) + ",\"outcome\":\"" + (read ? "READ" : outcomeName(r.outcome)) + "\"";
    if (!r.reason.empty())
    {
        out += ",\"reason\":" + jsonText(r.reason);
    }
    if (r.configVersion)
    {
        out += ",\"configVersion\":" + std::to_string(*r.configVersion);
    }
    if (!r.detail.empty())
    {
        out += ",\"detail\":" + jsonText(r.detail);
    }
    if (!r.status.empty())
    {
        out += "," + r.status;
    }
    return out + "}";
}

}}}
