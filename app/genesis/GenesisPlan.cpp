#include "genesis/GenesisPlan.h"

#include <algorithm>
#include <iterator>
#include <limits>
#include <map>
#include <set>
#include <utility>

#include "genesis/Json.h"

namespace cluster_tools { namespace app { namespace genesis {

namespace {

using json::Value;

// One object's fields: every read is required and range-checked; unknown keys are reported by finish().
class Fields
{
public:
    Fields(const Value &object, std::string where, std::vector<std::string> &errors) :
        m_object(object), m_where(std::move(where)), m_errors(errors)
    {
    }

    bool isObject()
    {
        if (Value::Kind::OBJECT != m_object.kind)
        {
            error(m_where + " must be an object, got " + json::kindName(m_object.kind));
            return false;
        }
        return true;
    }

    const Value *take(const char *key, bool required)
    {
        m_known.insert(key);
        const Value *v = m_object.find(key);
        if (nullptr == v && required)
        {
            error(m_where + "." + key + " is required");
        }
        return v;
    }

    std::int64_t integer(const char *key, std::int64_t min, std::int64_t max)
    {
        const Value *v = take(key, true);
        if (nullptr == v)
        {
            return 0;
        }
        if (Value::Kind::INT != v->kind)
        {
            error(m_where + "." + key + " must be an integer, got " + json::kindName(v->kind));
            return 0;
        }
        if (v->integer < min || v->integer > max)
        {
            error(m_where + "." + key + " must be in [" + std::to_string(min) + ", " + std::to_string(max) + "], got " +
                std::to_string(v->integer));
            return 0;
        }
        return v->integer;
    }

    std::string text(const char *key)
    {
        const Value *v = take(key, true);
        if (nullptr == v)
        {
            return {};
        }
        if (Value::Kind::STRING != v->kind)
        {
            error(m_where + "." + key + " must be a string, got " + json::kindName(v->kind));
            return {};
        }
        return v->text;
    }

    const Value *array(const char *key)
    {
        const Value *v = take(key, true);
        if (nullptr == v)
        {
            return nullptr;
        }
        if (Value::Kind::ARRAY != v->kind)
        {
            error(m_where + "." + key + " must be an array, got " + json::kindName(v->kind));
            return nullptr;
        }
        return v;
    }

    const Value *object(const char *key)
    {
        const Value *v = take(key, true);
        if (nullptr == v)
        {
            return nullptr;
        }
        if (Value::Kind::OBJECT != v->kind)
        {
            error(m_where + "." + key + " must be an object, got " + json::kindName(v->kind));
            return nullptr;
        }
        return v;
    }

    void finish()
    {
        for (const auto &member : m_object.members)
        {
            if (0 == m_known.count(member.first))
            {
                error(m_where + " has an unknown key \"" + member.first + "\"");
            }
        }
    }

    void error(const std::string &text) { m_errors.push_back(text); }
    const std::string &where() const { return m_where; }

private:
    const Value &m_object;
    std::string m_where;
    std::vector<std::string> &m_errors;
    std::set<std::string> m_known;
};

constexpr std::int64_t I32_MAX = std::numeric_limits<std::int32_t>::max();
constexpr std::int64_t U32_MAX = std::numeric_limits<std::uint32_t>::max();
constexpr std::int64_t I64_MAX = std::numeric_limits<std::int64_t>::max();
constexpr std::int64_t I64_MIN = std::numeric_limits<std::int64_t>::min();
// Every configVersion stops one below U32_MAX: 4294967295 is the SBE uint32 null value of the field on each wire
// (EngineConfig, RiskConfigSet, CoreLimitsSet), and an engine that recorded it could never take a later version.
constexpr std::int64_t CONFIG_VERSION_MAX = U32_MAX - 1;

bool printableSymbol(const std::string &s, std::size_t maxLength)
{
    if (s.empty() || s.size() > maxLength)
    {
        return false;
    }
    return std::all_of(s.begin(), s.end(), [](char c) { return c > 0x20 && c < 0x7f; });
}

void parseMe(const Value &v, GenesisPlan &plan, std::vector<std::string> &errors)
{
    Fields f(v, "me", errors);
    if (!f.isObject())
    {
        return;
    }
    domain::EngineConfig &me = plan.me;
    me.configVersion = f.integer("configVersion", 1, CONFIG_VERSION_MAX);
    const std::string impl = f.text("impl");
    me.impl = "array" == impl ? domain::EngineImpl::ARRAY : "direct" == impl ? domain::EngineImpl::DIRECT :
        domain::EngineImpl::UNKNOWN;
    if (domain::EngineImpl::UNKNOWN == me.impl && nullptr != v.find("impl"))
    {
        f.error("me.impl must be \"array\" or \"direct\", got \"" + impl + "\"");
    }
    me.bookCapacity = f.integer("bookCapacity", 0, U32_MAX);
    me.maxMatchesPerOrder = f.integer("maxMatchesPerOrder", 0, U32_MAX);
    me.maxOrdersPerLevel = f.integer("maxOrdersPerLevel", 0, U32_MAX);
    me.behaviorVersion = f.integer("behaviorVersion", ME_GENESIS_BEHAVIOR, ME_GENESIS_BEHAVIOR);
    // the ME caps the uint32 wire field to Integer.MAX_VALUE (match EngineConfigState.java:186)
    me.commandLedgerCapacity = f.integer("commandLedgerCapacity", 1, I32_MAX);
    me.maxWireVersion = f.integer("maxWireVersion", ME_MAX_WIRE_VERSION, ME_MAX_WIRE_VERSION);
    if (nullptr != v.find("genesisId"))
    {
        f.take("genesisId", false);
        f.error("me.genesisId is not read: the document's top-level genesisId is the ME epoch (remove it)");
    }
    if (const Value *markets = f.array("markets"))
    {
        for (std::size_t i = 0; i < markets->items.size(); ++i)
        {
            Fields m(markets->items[i], "me.markets[" + std::to_string(i) + "]", errors);
            if (!m.isObject())
            {
                continue;
            }
            domain::MarketDef def;
            def.marketId = static_cast<std::int32_t>(m.integer("marketId", 1, plan.maxMarketId()));
            def.symbol = m.text("symbol");
            def.minPrice = m.integer("minPrice", 1, I64_MAX);
            def.maxPrice = m.integer("maxPrice", 1, I64_MAX);
            def.tickSize = m.integer("tickSize", 1, I64_MAX);
            m.finish();
            me.markets.push_back(def);
        }
    }
    f.finish();
}

void parseCore(const Value &v, GenesisPlan &plan, std::vector<std::string> &errors)
{
    Fields f(v, "core", errors);
    if (!f.isObject())
    {
        return;
    }
    if (const Value *markets = f.array("markets"))
    {
        for (std::size_t i = 0; i < markets->items.size(); ++i)
        {
            Fields m(markets->items[i], "core.markets[" + std::to_string(i) + "]", errors);
            if (!m.isObject())
            {
                continue;
            }
            CoreMarket row;
            row.marketId = static_cast<std::int32_t>(m.integer("marketId", 1, plan.maxMarketId()));
            row.symbol = m.text("symbol");
            if (!row.symbol.empty() && !printableSymbol(row.symbol, 16))
            {
                m.error(m.where() + ".symbol must be 1..16 printable ASCII characters, got \"" + row.symbol + "\"");
            }
            row.baseAssetId = static_cast<std::int32_t>(m.integer("baseAssetId", 0, I32_MAX));
            row.quoteAssetId = static_cast<std::int32_t>(m.integer("quoteAssetId", 0, I32_MAX));
            row.tickSize = m.integer("tickSize", 1, I64_MAX);
            row.minPrice = m.integer("minPrice", 1, I64_MAX);
            row.maxPrice = m.integer("maxPrice", 1, I64_MAX);
            row.lotSize = m.integer("lotSize", plan.catalog ? 1 : 0, I64_MAX);
            m.finish();
            plan.markets.push_back(row);
        }
    }
    if (const Value *assets = f.array("assets"))
    {
        for (std::size_t i = 0; i < assets->items.size(); ++i)
        {
            Fields a(assets->items[i], "core.assets[" + std::to_string(i) + "]", errors);
            if (!a.isObject())
            {
                continue;
            }
            CoreAsset row;
            row.assetId = static_cast<std::int32_t>(a.integer("assetId", 0, plan.catalog ? CATALOG_MAX_ASSETS - 1 : I32_MAX));
            row.code = a.text("code");
            if (!row.code.empty() && !printableSymbol(row.code, 8))
            {
                a.error(a.where() + ".code must be 1..8 printable ASCII characters, got \"" + row.code + "\"");
            }
            row.scale = static_cast<std::uint8_t>(a.integer("scale", CORE_ASSET_SCALE, CORE_ASSET_SCALE));
            a.finish();
            plan.assets.push_back(row);
        }
    }
    f.finish();
}

void parseRisk(const Value &v, GenesisPlan &plan, std::vector<std::string> &errors)
{
    Fields f(v, "risk", errors);
    if (!f.isObject())
    {
        return;
    }
    plan.riskConfigVersion = static_cast<std::uint32_t>(f.integer("configVersion", 1, CONFIG_VERSION_MAX));
    if (const Value *markets = f.array("markets"))
    {
        for (std::size_t i = 0; i < markets->items.size(); ++i)
        {
            Fields m(markets->items[i], "risk.markets[" + std::to_string(i) + "]", errors);
            if (!m.isObject())
            {
                continue;
            }
            RiskRow row;
            row.marketId = static_cast<std::int32_t>(m.integer("marketId", 1, plan.maxMarketId()));
            // The core's rule (core MarketRisk.valid): quantities, rates, open orders and position at least 1,
            // maxOrdersPerMin at least maxOrdersPerSec (crossCheck), the collar and the slippage at most MAX_BPS.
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
            plan.risk.push_back(row);
        }
    }
    f.finish();
}

void parseLimits(const Value &v, GenesisPlan &plan, std::vector<std::string> &errors)
{
    Fields f(v, "limits", errors);
    if (!f.isObject())
    {
        return;
    }
    Limits &l = plan.limits;
    l.configVersion = static_cast<std::uint32_t>(f.integer("configVersion", 1, CONFIG_VERSION_MAX));
    l.requestTtlMs = f.integer("requestTtlMs", 1, I64_MAX);
    l.requestPerUserCap = static_cast<std::int32_t>(f.integer("requestPerUserCap", 1, I32_MAX));
    l.orderEventRingCapacity = static_cast<std::int32_t>(
        f.integer("orderEventRingCapacity", 0, MAX_ORDER_EVENT_RING_CAPACITY));
    f.finish();
}

void parseFunding(const Value &v, GenesisPlan &plan, std::vector<std::string> &errors)
{
    for (std::size_t i = 0; i < v.items.size(); ++i)
    {
        Fields d(v.items[i], "funding[" + std::to_string(i) + "]", errors);
        if (!d.isObject())
        {
            continue;
        }
        Funding row;
        row.userId = d.integer("userId", 1, I64_MAX);
        row.assetId = static_cast<std::int32_t>(d.integer("assetId", 0, I32_MAX));
        row.amount = d.integer("amount", 1, I64_MAX);
        row.requestIdHigh = d.integer("requestIdHigh", I64_MIN, I64_MAX);
        row.requestIdLow = d.integer("requestIdLow", I64_MIN, I64_MAX);
        d.finish();
        plan.funding.push_back(row);
    }
}

void checkCompiledTables(const GenesisPlan &plan, std::vector<std::string> &errors)
{
    // The core's compiled tables (CORE_COMPILED_MARKETS, CORE_COMPILED_ASSETS): carried exactly, else the core ADOPTs
    // the config and then halts every node on its cross-check.
    constexpr std::size_t compiledMarkets = sizeof(CORE_COMPILED_MARKETS) / sizeof(CORE_COMPILED_MARKETS[0]);
    constexpr std::size_t compiledAssets = sizeof(CORE_COMPILED_ASSETS) / sizeof(CORE_COMPILED_ASSETS[0]);
    if (plan.markets.size() != compiledMarkets)
    {
        errors.push_back("core.markets must be the core's " + std::to_string(compiledMarkets) + " compiled markets, got " +
            std::to_string(plan.markets.size()));
    }
    for (const CompiledMarket &c : CORE_COMPILED_MARKETS)
    {
        const auto it = std::find_if(plan.markets.begin(), plan.markets.end(),
            [&](const CoreMarket &m) { return m.marketId == c.marketId; });
        const std::string compiled = std::string(c.symbol) + " with baseAssetId " + std::to_string(c.baseAssetId) +
            " and quoteAssetId " + std::to_string(c.quoteAssetId);
        if (plan.markets.end() == it)
        {
            errors.push_back("core.markets lacks market " + std::to_string(c.marketId) + " (" + compiled +
                "), which the core compiles");
        }
        else if (it->symbol != c.symbol || it->baseAssetId != c.baseAssetId || it->quoteAssetId != c.quoteAssetId)
        {
            errors.push_back("core market " + std::to_string(c.marketId) + " must be " + compiled +
                " as the core compiles it, got " + it->symbol + " with baseAssetId " + std::to_string(it->baseAssetId) +
                " and quoteAssetId " + std::to_string(it->quoteAssetId));
        }
    }
    if (plan.assets.size() != compiledAssets)
    {
        errors.push_back("core.assets must be the core's " + std::to_string(compiledAssets) + " compiled assets, got " +
            std::to_string(plan.assets.size()));
    }
    for (const CompiledAsset &c : CORE_COMPILED_ASSETS)
    {
        const auto it = std::find_if(plan.assets.begin(), plan.assets.end(),
            [&](const CoreAsset &a) { return a.assetId == c.assetId; });
        if (plan.assets.end() == it)
        {
            errors.push_back("core.assets lacks asset " + std::to_string(c.assetId) + " (" + c.code +
                "), which the core compiles");
        }
        else if (it->code != c.code)
        {
            errors.push_back("core asset " + std::to_string(c.assetId) + " must be " + c.code +
                " as the core compiles it, got \"" + it->code + "\"");
        }
    }
    for (const CoreAsset &a : plan.assets)
    {
        if (std::none_of(std::begin(CORE_COMPILED_ASSETS), std::end(CORE_COMPILED_ASSETS),
                [&](const CompiledAsset &c) { return c.assetId == a.assetId; }))
        {
            errors.push_back("core asset " + std::to_string(a.assetId) + " (" + a.code + ") is not one the core compiles");
        }
    }
}

// Behaviour 5 builds its tables from the recorded rows, with contiguous IDs for the account and risk slots.
// Validate after sorting so the input order never changes the mapping.
void checkCatalog(const GenesisPlan &plan, std::vector<std::string> &errors)
{
    if (plan.assets.size() < 2 || plan.assets.size() > CATALOG_MAX_ASSETS)
    {
        errors.push_back("core.assets must hold 2..64 assets");
    }
    std::set<std::string> codes;
    for (std::size_t i = 0; i < plan.assets.size(); ++i)
    {
        const CoreAsset &asset = plan.assets[i];
        if (static_cast<std::size_t>(asset.assetId) != i)
        {
            errors.push_back("core.assets: expected consecutive assetId " + std::to_string(i));
        }
        if (asset.code.empty() || asset.code.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789") != std::string::npos)
        {
            errors.push_back("core asset " + std::to_string(asset.assetId) + ": code must match [A-Z0-9]{1,8}");
        }
        if (!codes.insert(asset.code).second)
        {
            errors.push_back("core.assets: duplicate code " + asset.code);
        }
    }
    std::set<std::string> symbols;
    for (std::size_t i = 0; i < plan.markets.size(); ++i)
    {
        const CoreMarket &m = plan.markets[i];
        if (static_cast<std::size_t>(m.marketId) != i + 1)
        {
            errors.push_back("core.markets: expected consecutive marketId " + std::to_string(i + 1));
        }
        if (!symbols.insert(m.symbol).second)
        {
            errors.push_back("core.markets: duplicate symbol " + m.symbol);
        }
        if (static_cast<std::size_t>(m.baseAssetId) < plan.assets.size() &&
            static_cast<std::size_t>(m.quoteAssetId) < plan.assets.size())
        {
            const std::string expected = plan.assets[m.baseAssetId].code + "-" + plan.assets[m.quoteAssetId].code;
            if (m.symbol != expected)
            {
                errors.push_back("core market " + std::to_string(m.marketId) + ": symbol must be " + expected);
            }
        }
    }
}

// Cross-field rules, after the shape is read.
void crossCheck(GenesisPlan &plan, std::vector<std::string> &errors)
{
    plan.me.genesisId = plan.genesisId;
    plan.me = domain::normalized(plan.me);
    if (const std::string why = domain::invalidReason(plan.me); !why.empty())
    {
        errors.push_back("me: " + why);
    }

    std::sort(plan.markets.begin(), plan.markets.end(),
        [](const CoreMarket &a, const CoreMarket &b) { return a.marketId < b.marketId; });
    std::sort(plan.assets.begin(), plan.assets.end(),
        [](const CoreAsset &a, const CoreAsset &b) { return a.assetId < b.assetId; });
    std::sort(plan.risk.begin(), plan.risk.end(), [](const RiskRow &a, const RiskRow &b) { return a.marketId < b.marketId; });

    if (plan.markets.empty())
    {
        errors.push_back("core.markets must hold at least one market");
    }
    if (plan.assets.empty())
    {
        errors.push_back("core.assets must hold at least one asset");
    }
    std::set<std::int32_t> assetIds;
    for (std::size_t i = 0; i < plan.assets.size(); ++i)
    {
        if (!assetIds.insert(plan.assets[i].assetId).second)
        {
            errors.push_back("core.assets: assetId " + std::to_string(plan.assets[i].assetId) + " appears twice");
        }
    }
    std::set<std::int32_t> marketIds;
    for (const CoreMarket &m : plan.markets)
    {
        const std::string name = "core market " + std::to_string(m.marketId);
        if (!marketIds.insert(m.marketId).second)
        {
            errors.push_back("core.markets: marketId " + std::to_string(m.marketId) + " appears twice");
        }
        if (0 == assetIds.count(m.baseAssetId) || 0 == assetIds.count(m.quoteAssetId))
        {
            errors.push_back(name + " names an asset that core.assets does not list");
        }
        if (m.baseAssetId == m.quoteAssetId)
        {
            errors.push_back(name + " has the same base and quote asset");
        }
        if (m.maxPrice <= m.minPrice)
        {
            errors.push_back(name + ": maxPrice must be above minPrice");
        }
        // the core's tick/band check (core CoreConfigStateMachine.java:276-277): both band edges sit on the tick grid
        if (0 != m.minPrice % m.tickSize)
        {
            errors.push_back(name + ": minPrice " + std::to_string(m.minPrice) + " is not a multiple of tickSize " +
                std::to_string(m.tickSize));
        }
        if (0 != m.maxPrice % m.tickSize)
        {
            errors.push_back(name + ": maxPrice " + std::to_string(m.maxPrice) + " is not a multiple of tickSize " +
                std::to_string(m.tickSize));
        }
    }
    if (plan.catalog)
    {
        checkCatalog(plan, errors);
    }
    else
    {
        checkCompiledTables(plan, errors);
    }

    // ME market against core market: one ladder. The price is one unit on both sides: the core's MeDispatch price is
    // the ME order price as is (the forwarder copies it, adapters/sbe ForwarderCodec). Every core market has exactly
    // one ME market and every ME market exactly one core market, with the same id and symbol; the ME tick equals the
    // core tick, the ME band [minPrice, maxPrice] equals the core band exactly, and the ME minPrice sits on the tick.
    std::set<std::int32_t> meIds;
    for (const domain::MarketDef &def : plan.me.markets)
    {
        const std::string name = "ME market " + std::to_string(def.marketId);
        if (!meIds.insert(def.marketId).second)
        {
            errors.push_back("me.markets: marketId " + std::to_string(def.marketId) + " appears twice");
        }
        if (0 != def.minPrice % def.tickSize)
        {
            errors.push_back(name + ": minPrice " + std::to_string(def.minPrice) + " is not a multiple of tickSize " +
                std::to_string(def.tickSize));
        }
        const auto it = std::find_if(plan.markets.begin(), plan.markets.end(),
            [&](const CoreMarket &m) { return m.marketId == def.marketId; });
        if (plan.markets.end() == it)
        {
            errors.push_back(name + " is not a core market");
            continue;
        }
        if (it->symbol != def.symbol)
        {
            errors.push_back(name + " is \"" + def.symbol + "\" at the ME and \"" + it->symbol + "\" at the core");
        }
        if (def.tickSize != it->tickSize)
        {
            errors.push_back(name + ": tickSize " + std::to_string(def.tickSize) + " at the ME and " +
                std::to_string(it->tickSize) + " at the core (one price unit on both sides: the ticks must be equal)");
        }
        if (def.minPrice != it->minPrice || def.maxPrice != it->maxPrice)
        {
            errors.push_back(name + ": band [" + std::to_string(def.minPrice) + ", " + std::to_string(def.maxPrice) +
                "] at the ME is not the core band [" + std::to_string(it->minPrice) + ", " +
                std::to_string(it->maxPrice) + "] (one ladder: the bands must be equal)");
        }
    }
    for (const CoreMarket &m : plan.markets)
    {
        if (0 == meIds.count(m.marketId))
        {
            errors.push_back("core market " + std::to_string(m.marketId) + " (" + m.symbol +
                ") has no ME market: every core market needs exactly one in me.markets");
        }
    }
    if (plan.risk.empty())
    {
        errors.push_back("risk.markets must hold at least one row");
    }
    std::set<std::int32_t> riskIds;
    for (const RiskRow &r : plan.risk)
    {
        const std::string name = "risk row of market " + std::to_string(r.marketId);
        if (!riskIds.insert(r.marketId).second)
        {
            errors.push_back("risk.markets: marketId " + std::to_string(r.marketId) + " appears twice");
        }
        if (0 == marketIds.count(r.marketId))
        {
            errors.push_back(name + ": not a core market");
        }
        if (r.minQuantity > r.maxQuantity)
        {
            errors.push_back(name + ": minQuantity above maxQuantity");
        }
        if (r.minNotional > r.maxNotional)
        {
            errors.push_back(name + ": minNotional above maxNotional");
        }
        if (r.maxOrdersPerMin < r.maxOrdersPerSec)
        {
            errors.push_back(name + ": maxOrdersPerMin below maxOrdersPerSec");
        }
    }
    if (plan.catalog)
    {
        for (std::int32_t id : marketIds)
        {
            if (0 == riskIds.count(id))
            {
                errors.push_back("core market " + std::to_string(id) + " has no risk row");
            }
        }
    }
    std::map<std::pair<std::int64_t, std::int32_t>, std::int64_t> totals;
    std::set<std::pair<std::int64_t, std::int64_t>> requests;
    for (std::size_t i = 0; i < plan.funding.size(); ++i)
    {
        const Funding &d = plan.funding[i];
        const std::string name = "funding[" + std::to_string(i) + "]";
        if (0 == assetIds.count(d.assetId))
        {
            errors.push_back(name + ": assetId " + std::to_string(d.assetId) + " is not a core asset");
        }
        auto &balance = totals[{ d.userId, d.assetId }];
        if (balance > I64_MAX - d.amount)
        {
            errors.push_back(name + ": total funding for this user and asset would overflow");
        }
        else
        {
            balance += d.amount;
        }
        if (0 == d.requestIdHigh && 0 == d.requestIdLow)
        {
            errors.push_back(name + ": requestId 0/0 is MISSING_REQUEST_ID at the core");
        }
        if (!requests.insert({ d.requestIdHigh, d.requestIdLow }).second)
        {
            errors.push_back(name + ": requestId " + std::to_string(d.requestIdHigh) + "/" + std::to_string(d.requestIdLow) +
                " appears twice");
        }
    }
}

}

const char *gateModeName(GateMode mode) noexcept
{
    return GateMode::HELD_FOR_GO_LIVE == mode ? "HELD_FOR_GO_LIVE" : "OPEN_AT_GENESIS";
}

PlanResult parsePlan(const std::string &text)
{
    PlanResult result;
    json::ParseResult parsed = json::parse(text);
    if (!parsed.ok())
    {
        result.errors.push_back("the genesis input is not valid JSON: " + parsed.error);
        return result;
    }
    const Value &root = parsed.value;
    std::vector<std::string> &errors = result.errors;
    GenesisPlan &plan = result.plan;
    Fields f(root, "the genesis input", errors);
    if (!f.isObject())
    {
        return result;
    }
    plan.genesisId = f.integer("genesisId", 1, I64_MAX);
    if (nullptr != root.find("catalogVersion"))
    {
        plan.catalog =
            GENESIS_INPUT_VERSION == f.integer("catalogVersion", GENESIS_INPUT_VERSION, GENESIS_INPUT_VERSION);
    }
    if (const Value *gate = f.take("gate", true))
    {
        if (Value::Kind::STRING == gate->kind && "HELD_FOR_GO_LIVE" == gate->text)
        {
            plan.gate = GateMode::HELD_FOR_GO_LIVE;
        }
        else if (Value::Kind::STRING == gate->kind && "OPEN_AT_GENESIS" == gate->text)
        {
            plan.gate = GateMode::OPEN_AT_GENESIS;
        }
        else
        {
            f.error("the genesis input.gate must be \"HELD_FOR_GO_LIVE\" or \"OPEN_AT_GENESIS\", got " +
                (Value::Kind::STRING == gate->kind ? "\"" + gate->text + "\"" : std::string(json::kindName(gate->kind))));
        }
    }
    if (const Value *me = f.object("me"))
    {
        parseMe(*me, plan, errors);
    }
    if (const Value *core = f.object("core"))
    {
        parseCore(*core, plan, errors);
    }
    if (const Value *risk = f.object("risk"))
    {
        parseRisk(*risk, plan, errors);
    }
    if (const Value *limits = f.object("limits"))
    {
        parseLimits(*limits, plan, errors);
    }
    if (const Value *funding = f.array("funding"))
    {
        parseFunding(*funding, plan, errors);
    }
    f.finish();
    if (errors.empty())
    {
        crossCheck(plan, errors);
    }
    return result;
}

}}}
