#include "genesis/AddMarketRunner.h"

#include <algorithm>
#include <chrono>

#include "cluster_tools/domain/CoreNames.h"
#include "genesis/GenesisSeams.h"

namespace cluster_tools { namespace app { namespace genesis {

using wire::CoreFrame;

namespace {

// One session per engine and per step: a lost one ends the step.
constexpr std::uint64_t CONNECTION = 1;
constexpr std::int64_t PROOF_POLL_MS = 5;

std::string str(std::int64_t v)
{
    return std::to_string(v);
}

AddMarketReport ended(Outcome outcome, std::string detail)
{
    AddMarketReport r;
    r.outcome = outcome;
    r.detail = std::move(detail);
    return r;
}

std::int64_t steadyMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

const CoreMarket *find(const CoreObserved &core, std::int32_t marketId)
{
    const auto it = std::find_if(core.marketDefs.begin(), core.marketDefs.end(),
        [&](const CoreMarket &m) { return m.marketId == marketId; });
    return core.marketDefs.end() == it ? nullptr : &*it;
}

const MarketReport *findReport(const CoreObserved &core, std::int32_t marketId)
{
    const auto it = std::find_if(core.markets.begin(), core.markets.end(),
        [&](const MarketReport &m) { return m.marketId == marketId; });
    return core.markets.end() == it ? nullptr : &*it;
}

bool assetsRecorded(const CoreObserved &core, const std::vector<CoreAsset> &assets)
{
    return std::all_of(assets.begin(), assets.end(), [&](const CoreAsset &a) {
        return core.assets.end() != std::find(core.assets.begin(), core.assets.end(), a);
    });
}

// The ME's judgement of `row` when it holds exactly `recorded`. Empty = every member would take it.
std::string matchRefusal(const std::vector<MatchMember> &members, const std::vector<domain::MarketDef> &recorded,
    std::int64_t genesisId, const domain::MarketDef &row)
{
    for (const MatchMember &m : members)
    {
        const std::string who = "ME member " + str(m.memberId);
        const auto held = recordedRows(m, recorded);
        if (!held)
        {
            return who + " has recorded other markets than the core's first " + str(static_cast<std::int64_t>(recorded.size())) +
                " (config hash " + m.configHash + ")";
        }
        if (*held != recorded.size())
        {
            return who + " holds " + str(static_cast<std::int64_t>(*held)) + " of " +
                str(static_cast<std::int64_t>(recorded.size())) + " markets: market " +
                str(static_cast<std::int64_t>(*held) + 1) + " comes first";
        }
        domain::EngineConfig config = m.created;
        config.configVersion = m.configVersion;
        config.genesisId = genesisId;
        config.behaviorVersion = ME_GENESIS_BEHAVIOR;
        config.commandLedgerCapacity = 1; // recorded and not reported; the judgement does not read it
        config.maxWireVersion = ME_MAX_WIRE_VERSION;
        config.markets = recorded;
        if (const std::string why = domain::listingRefusal(config, row); !why.empty())
        {
            return "the ME would refuse the market: " + why;
        }
    }
    return {};
}

}

AddMarketRunner::AddMarketRunner(LinkFactory &links, AddMarketOptions options, std::ostream &out) :
    m_links(links),
    m_options(std::move(options)),
    m_out(out),
    m_coreWire(domain::MONEY_WIRE_LOWEST, domain::MoneyWire{ CORE_MAX_WIRE_VERSION }),
    m_meWire(domain::ORDER_WIRE_LOWEST, domain::OrderWire{ static_cast<std::uint16_t>(ME_MAX_WIRE_VERSION) }),
    m_correlation(0x47E1'0000'0000LL +
        (std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count() &
            0xFFFF'FFFFLL))
{
    if (!m_options.nowMs)
    {
        m_options.nowMs = steadyMs;
    }
}

AddMarketRunner::~AddMarketRunner()
{
    for (auto *link : { &m_core, &m_me })
    {
        if (*link)
        {
            (*link)->close();
        }
    }
}

bool AddMarketRunner::readCore(CoreObserved &core, std::string &error)
{
    if (!m_core)
    {
        m_core = m_links.coreAdmin();
    }
    std::string why;
    if (!m_core->open(m_options.timeouts.connectMs, why))
    {
        error = "the core ADMIN session did not connect: " + why;
        return false;
    }
    const std::int64_t correlationId = ++m_correlation;
    if (!m_core->send(wire::requestCoreConfig(correlationId, m_coreWire.forConnection(CONNECTION)),
        m_options.timeouts.replyMs, why))
    {
        error = "RequestCoreConfig: " + why;
        return false;
    }
    std::string refused;
    std::string malformed;
    const bool got = m_core->pumpUntil(
        [&](const std::uint8_t *data, std::size_t length) {
            CoreFrame f = wire::decodeCore(data, length);
            if (CoreFrame::Kind::MALFORMED == f.kind)
            {
                malformed = "; a frame of template " + str(f.templateId) + " did not decode: " + f.problem;
                return false;
            }
            if (0 != f.version)
            {
                m_coreWire.onFrame(CONNECTION, f.version);
            }
            if (f.correlationId != correlationId)
            {
                return false;
            }
            if (CoreFrame::Kind::ORDER_REJECT == f.kind)
            {
                refused = wire::coreReasonName(f.reason);
                return true;
            }
            if (CoreFrame::Kind::CORE_CONFIG_REPORT == f.kind)
            {
                core = std::move(f.report);
                return true;
            }
            return false;
        },
        m_options.timeouts.replyMs, why);
    if (!got || !refused.empty())
    {
        error = !refused.empty() ? "RequestCoreConfig: refused by the core (" + refused + ")" :
            "no CoreConfigReport within " + str(m_options.timeouts.replyMs) + " ms" + (why.empty() ? "" : " (" + why + ")") +
                malformed;
        return false;
    }
    return true;
}

bool AddMarketRunner::readMeEpoch(std::int64_t &meEpoch, std::string &error)
{
    m_me = m_links.meAdmin();
    std::string why;
    if (!m_me->open(m_options.timeouts.connectMs, why))
    {
        error = "the ME ADMIN session did not connect: " + why;
        return false;
    }
    if (!m_me->pumpUntil(
            [&](const std::uint8_t *data, std::size_t length) {
                const wire::MeFrame f = wire::decodeMe(data, length);
                if (wire::MeFrame::Kind::HEARTBEAT != f.kind)
                {
                    return false;
                }
                m_meWire.onFrame(CONNECTION, f.version);
                meEpoch = f.meEpoch;
                return true;
            },
            m_options.timeouts.meEpochMs, why))
    {
        error = "no ME heartbeat within " + str(m_options.timeouts.meEpochMs) + " ms" + (why.empty() ? "" : " (" + why + ")");
        return false;
    }
    return true;
}

std::vector<MatchMember> AddMarketRunner::matchMembers()
{
    std::vector<MatchMember> out;
    for (const MemberBuild &m : m_options.meMembers())
    {
        out.push_back(matchMember(m));
    }
    return out;
}

std::string AddMarketRunner::buildRefusal(const AddMarketCommand &command, std::vector<MatchMember> &match)
{
    std::vector<MemberBuild> all = m_options.coreMembers();
    const std::vector<MemberBuild> me = m_options.meMembers();
    all.insert(all.end(), me.begin(), me.end());
    match.clear();
    for (const MemberBuild &m : me)
    {
        match.push_back(matchMember(m));
    }
    if (!seams::disabled(seams::Rule::LISTING_BUILD))
    {
        if (const std::string why = listingBuildRefusal(all, command.coreBuild, command.matchBuild); !why.empty())
        {
            return why;
        }
    }
    for (const MatchMember &m : match)
    {
        if (!m.problem.empty())
        {
            return "ME member " + str(m.memberId) + ": " + m.problem;
        }
    }
    return {};
}

std::string AddMarketRunner::configRefusal(const std::vector<MatchMember> &match)
{
    return seams::disabled(seams::Rule::LISTING_CONFIG) ? std::string() : matchConfigRefusal(match);
}

// Right before a command: the members again. `match` becomes what they report now.
std::string AddMarketRunner::changedRefusal(const AddMarketCommand &command, std::vector<MatchMember> &match)
{
    const MatchMember was = match.front(); // buildRefusal() refuses an ME without members
    if (const std::string why = buildRefusal(command, match); !why.empty())
    {
        return why;
    }
    if (const std::string why = configRefusal(match); !why.empty())
    {
        return why;
    }
    const MatchMember &now = match.front();
    if (!seams::disabled(seams::Rule::LISTING_CONFIG) &&
        (now.configVersion != was.configVersion || now.configHash != was.configHash))
    {
        return "the ME's config changed while this step ran (configVersion " + str(was.configVersion) + ", now " +
            str(now.configVersion) + "): run the step again";
    }
    return {};
}

void AddMarketRunner::sending(const char *what)
{
    m_out << "add-market: sending " << what << std::endl; // flushed: a process that dies after this line may have sent it
}

AddMarketReport AddMarketRunner::commandCore(const wire::Bytes &frame, std::int64_t correlationId,
    std::uint16_t templateId, const char *name)
{
    std::string error;
    sending((std::string(name) + " to the core").c_str());
    if (!m_core->send(frame, m_options.timeouts.replyMs, error))
    {
        return ended(Outcome::FAILED, std::string(name) + " was not sent: " + error);
    }
    if (m_options.afterSend)
    {
        m_options.afterSend();
    }
    CoreFrame answer;
    std::string malformed;
    const bool got = m_core->pumpUntil(
        [&](const std::uint8_t *data, std::size_t length) {
            answer = wire::decodeCore(data, length);
            if (CoreFrame::Kind::MALFORMED == answer.kind)
            {
                malformed = "; a frame of template " + str(answer.templateId) + " did not decode: " + answer.problem;
            }
            return answer.correlationId == correlationId && answer.refTemplateId == templateId &&
                (CoreFrame::Kind::ADMIN_ACK == answer.kind || CoreFrame::Kind::ORDER_REJECT == answer.kind);
        },
        m_options.timeouts.replyMs, error);
    if (!got)
    {
        return ended(Outcome::NO_ANSWER, "no AdminAck within " + str(m_options.timeouts.replyMs) + " ms" +
            (error.empty() ? "" : " (" + error + ")") + malformed + ": it may have been applied, run the step again");
    }
    AddMarketReport r;
    if (CoreFrame::Kind::ORDER_REJECT == answer.kind)
    {
        r.outcome = Outcome::REJECTED;
        r.reason = wire::coreReasonName(answer.reason);
        return r;
    }
    r.configVersion = answer.configVersion;
    switch (answer.result)
    {
        case wire::ADMIN_ACCEPTED: r.outcome = Outcome::ACCEPTED; break;
        case wire::ADMIN_DUPLICATE: r.outcome = Outcome::DUPLICATE; break;
        case wire::ADMIN_STALE: r.outcome = Outcome::STALE; break;
        case wire::ADMIN_REJECTED:
            r.outcome = Outcome::REJECTED;
            r.reason = wire::coreReasonName(answer.reason);
            break;
        default:
            r.outcome = Outcome::NO_ANSWER;
            r.detail = "the core answered with a result this build does not know: " + wire::adminResultName(answer.result);
            break;
    }
    return r;
}

std::optional<AddMarketReport> AddMarketRunner::judged(const MarketListing &listing,
    const std::vector<MatchMember> &members, CoreObserved &core, bool &recorded)
{
    std::string error;
    if (!readCore(core, error))
    {
        return ended(Outcome::FAILED, error);
    }
    if (0 == core.configVersion)
    {
        return ended(Outcome::REFUSED, "the core has no CoreConfig: there is nothing to add a market to");
    }
    if (core.genesisId != listing.genesisId)
    {
        return ended(Outcome::REFUSED,
            "the core's genesis is " + str(core.genesisId) + ", the input names " + str(listing.genesisId));
    }
    const CoreMarket *row = find(core, listing.market.marketId);
    recorded = nullptr != row;
    if (recorded)
    {
        // A repeat: the ME may hold the row already, so there is nothing to judge.
        if (!(*row == listing.market) || !assetsRecorded(core, listing.newAssets))
        {
            return ended(Outcome::REFUSED, "the core has recorded market " + str(row->marketId) + " (" +
                row->symbol + ") with other values");
        }
    }
    else if (!seams::disabled(seams::Rule::LISTING_JUDGEMENT))
    {
        const std::string why = matchRefusal(members, matchRows(core.marketDefs), core.genesisId,
            matchRows({ listing.market }).front());
        if (!why.empty())
        {
            return ended(Outcome::REFUSED, why);
        }
    }
    return std::nullopt;
}

std::optional<AddMarketReport> AddMarketRunner::meIsOf(std::int64_t genesisId)
{
    std::int64_t meEpoch = 0;
    std::string error;
    if (!readMeEpoch(meEpoch, error))
    {
        return ended(Outcome::FAILED, error);
    }
    if (meEpoch != genesisId)
    {
        return ended(Outcome::REFUSED, "the ME's genesis is " + str(meEpoch) + ", the core's is " + str(genesisId));
    }
    return std::nullopt;
}

std::optional<AddMarketReport> AddMarketRunner::proveMatch(std::int64_t genesisId, std::int64_t deadlineMs,
    LinkLeader &proved)
{
    domain::forwarder::MatchProof &proof = m_proof;
    const auto observe = [&] {
        const std::int64_t nowNs = m_options.nowMs() * 1'000'000;
        const LinkLeader core = m_core->leader();
        proof.onCore(core.connected, core.session, core.term, nowNs);
        const LinkLeader me = m_me->leader();
        if (me.connected)
        {
            proof.onMatch({ me.session, me.term, me.changes }, nowNs);
        }
        else
        {
            proof.onMatchGone();
        }
        proof.tick(nowNs);
        return me;
    };
    const auto older = [&] {
        return ended(Outcome::REFUSED, "the ME is older than the core: its journal ends at record " + str(proof.head()) +
            ", the core has read up to record " + str(proof.cursor()) + ". The ME lost the end of its log; nothing was sent");
    };
    std::string why;
    std::string refused;
    for (;;)
    {
        const LinkLeader me = observe();
        if (me.connected && proof.maySend())
        {
            proved = me;
            return std::nullopt;
        }
        if (proof.older())
        {
            return older();
        }
        const std::int64_t leftMs = deadlineMs - m_options.nowMs();
        if (leftMs <= 0 || !refused.empty())
        {
            return ended(Outcome::REFUSED, "it is not proved that the ME has all the core has read (" +
                (!refused.empty() ? "the core refused QueryFeedPosition: " + refused :
                    std::string(domain::forwarder::MatchProof::Step::HEAD == proof.step() ?
                        "the ME did not answer RequestJournalHead" : me.connected ?
                        "the core did not answer QueryFeedPosition, or for another ME" : "no session with an ME leader") +
                    " within " + str(m_options.timeouts.replyMs) + " ms" + (why.empty() ? "" : "; " + why)) +
                "): nothing was sent");
        }
        if (proof.cursorDue() && m_core->send(wire::queryFeedPosition(proof.cursorQuestion(),
                m_coreWire.forConnection(CONNECTION)), leftMs, why))
        {
            proof.onAsked(m_options.nowMs() * 1'000'000);
        }
        else if (proof.headDue() && m_me->sendTo(me, wire::meRequestJournalHead(proof.headQuestion().term,
                proof.headQuestion().timeUs, m_meWire.forConnection(CONNECTION)), leftMs, why))
        {
            proof.onAsked(m_options.nowMs() * 1'000'000);
        }
        m_core->pumpUntil([&](const std::uint8_t *data, std::size_t length) {
            const CoreFrame f = wire::decodeCore(data, length);
            if (CoreFrame::Kind::ORDER_REJECT == f.kind && f.correlationId == proof.cursorQuestion())
            {
                refused = wire::coreReasonName(f.reason);
                return true;
            }
            return CoreFrame::Kind::FEED_POSITION == f.kind && (observe(), proof.onCursor(f.correlationId,
                f.report.lastAppliedJournalSeq, f.report.feedMeEpoch, genesisId));
        }, PROOF_POLL_MS, why);
        m_me->pumpUntil([&](const std::uint8_t *data, std::size_t length) {
            const wire::MeFrame f = wire::decodeMe(data, length);
            // observe() first: an answer of a leader that is gone belongs to a question that is given up
            const LinkLeader now = observe();
            return wire::MeFrame::Kind::JOURNAL_HEAD == f.kind && proof.onHead({ f.checkTerm, f.checkTimeUs }, now.term,
                f.journalHead, m_options.nowMs() * 1'000'000);
        }, PROOF_POLL_MS, why);
        if (!why.empty())
        {
            m_me->pause(PROOF_POLL_MS); // a lost session: its client may come back before the deadline
        }
    }
}

std::optional<AddMarketReport> AddMarketRunner::commandMatch(const wire::Bytes &frame, const char *name,
    std::int64_t genesisId)
{
    const std::int64_t deadline = m_options.nowMs() + m_options.timeouts.replyMs;
    for (;;)
    {
        LinkLeader proved;
        if (seams::disabled(seams::Rule::LISTING_PROOF))
        {
            proved = m_me->leader();
        }
        else if (auto end = proveMatch(genesisId, deadline, proved))
        {
            end->detail = std::string(name) + " was not sent: " + end->detail;
            return end;
        }
        if (m_options.beforeMatchSend)
        {
            m_options.beforeMatchSend();
        }
        if (seams::disabled(seams::Rule::LISTING_PROOF_LEADER))
        {
            proved = m_me->leader();
        }
        std::string error;
        sending((std::string(name) + " to the ME").c_str());
        if (m_me->sendTo(proved, frame, m_options.timeouts.replyMs, error))
        {
            if (m_options.afterSend)
            {
                m_options.afterSend();
            }
            return std::nullopt;
        }
        if (m_me->leader() == proved || m_options.nowMs() >= deadline)
        {
            return ended(Outcome::FAILED, std::string(name) + " was not sent: " + error);
        }
        // another leader: the proof was not for it, and nothing was sent
        m_out << "add-market: " << name << " was not sent: " << error << "; the ME is asked again" << std::endl;
    }
}

AddMarketReport AddMarketRunner::prepareAtMatch(const std::vector<MatchMember> &members, std::int64_t genesisId,
    const domain::MarketDef &row)
{
    std::vector<MatchMember> lacking;
    for (const MatchMember &m : members)
    {
        if (!m.preparedMarket || !m.prepareAttempts || m.preparedHash.empty())
        {
            return ended(Outcome::REFUSED, "ME member " + str(m.memberId) + ": /metrics has no " +
                (!m.preparedMarket ? "match_listing_prepared_market" :
                    m.preparedHash.empty() ? "match_listing_prepared_hash" : "match_listing_prepare_attempts_total"));
        }
        if (!hasPrepared(m, genesisId, row))
        {
            lacking.push_back(m);
        }
    }
    if (!members.empty() && lacking.empty())
    {
        return ended(Outcome::DUPLICATE, "every ME member has prepared market " + str(row.marketId) + ": nothing was sent");
    }
    if (!seams::disabled(seams::Rule::LISTING_ROOM))
    {
        // A member that has the row prepared already gave it the heap, and can show too little room until its next
        // collection.
        if (const std::string why = listingRoomRefusal(lacking, row); !why.empty())
        {
            return ended(Outcome::REFUSED, why);
        }
    }
    if (auto end = commandMatch(wire::mePrepareMarket(genesisId, members.front().configVersion, row,
            m_meWire.forConnection(CONNECTION)), "PrepareMarket", genesisId))
    {
        return *end;
    }
    const std::int64_t deadline = m_options.nowMs() + m_options.timeouts.replyMs;
    for (;;)
    {
        std::string waiting;
        std::size_t ready = 0;
        for (const MatchMember &m : matchMembers())
        {
            if (hasPrepared(m, genesisId, row))
            {
                ++ready;
                continue;
            }
            const auto was = std::find_if(members.begin(), members.end(),
                [&](const MatchMember &b) { return b.memberId == m.memberId; });
            // An older failure stays visible until the member starts to build again, which its attempts show. They differ
            // and need not be higher: a restart sets them back.
            if (m.problem.empty() && m.preparedMarket && *m.preparedMarket < 0 && m.prepareAttempts &&
                members.end() != was && *m.prepareAttempts != *was->prepareAttempts)
            {
                return ended(Outcome::REJECTED, "ME member " + str(m.memberId) + " could not prepare market " +
                    str(row.marketId) + ": the reason is in its log");
            }
            waiting += (waiting.empty() ? "" : "; ") + std::string("ME member ") + str(m.memberId) + ": " +
                (!m.problem.empty() ? m.problem : "match_listing_prepared_market " +
                    (m.preparedMarket ? str(*m.preparedMarket) : std::string("missing")));
        }
        if (waiting.empty() && ready == members.size())
        {
            return ended(Outcome::ACCEPTED, "every ME member has prepared market " + str(row.marketId));
        }
        if (m_options.nowMs() >= deadline)
        {
            return ended(Outcome::NO_ANSWER, "not every ME member has prepared market " + str(row.marketId) + " within " +
                str(m_options.timeouts.replyMs) + " ms (" + waiting + "): run the step again");
        }
        m_me->pause(m_options.pollMs);
    }
}

AddMarketReport AddMarketRunner::prepare(const AddMarketCommand &command, const MarketListing &listing)
{
    std::vector<MatchMember> members;
    if (const std::string why = buildRefusal(command, members); !why.empty())
    {
        return ended(Outcome::REFUSED, why);
    }
    if (const std::string why = configRefusal(members); !why.empty())
    {
        return ended(Outcome::REFUSED, why);
    }
    CoreObserved core;
    bool recorded = false;
    if (auto end = judged(listing, members, core, recorded))
    {
        return *end;
    }
    const domain::MarketDef row = matchRows({ listing.market }).front();
    if (recorded)
    {
        const std::vector<domain::MarketDef> catalog = matchRows(core.marketDefs);
        const auto at = std::find_if(catalog.begin(), catalog.end(),
            [&](const domain::MarketDef &m) { return m.marketId == row.marketId; });
        const std::vector<domain::MarketDef> before(catalog.begin(), at);
        for (const MatchMember &m : members)
        {
            const auto held = recordedRows(m, catalog);
            if (held && *held > before.size())
            {
                return ended(Outcome::DUPLICATE, "the ME has recorded this market: nothing was sent");
            }
        }
        if (!seams::disabled(seams::Rule::LISTING_JUDGEMENT))
        {
            if (const std::string why = matchRefusal(members, before, core.genesisId, row); !why.empty())
            {
                return ended(Outcome::REFUSED, why);
            }
        }
    }
    if (auto end = meIsOf(core.genesisId))
    {
        return *end;
    }
    if (const std::string why = changedRefusal(command, members); !why.empty())
    {
        return ended(Outcome::REFUSED, why);
    }
    return prepareAtMatch(members, core.genesisId, row);
}

AddMarketReport AddMarketRunner::core(const AddMarketCommand &command, const MarketListing &listing)
{
    std::vector<MatchMember> members;
    if (const std::string why = buildRefusal(command, members); !why.empty())
    {
        return ended(Outcome::REFUSED, why);
    }
    if (const std::string why = configRefusal(members); !why.empty())
    {
        return ended(Outcome::REFUSED, why);
    }
    CoreObserved core;
    bool recorded = false;
    if (auto end = judged(listing, members, core, recorded))
    {
        return *end;
    }
    if (const std::string why = changedRefusal(command, members); !why.empty())
    {
        return ended(Outcome::REFUSED, why);
    }
    // From here on the listing can only go forward: the core gives a market id once. A repeat adds nothing.
    if (!recorded && !seams::disabled(seams::Rule::LISTING_PREPARED))
    {
        const domain::MarketDef row = matchRows({ listing.market }).front();
        for (const MatchMember &m : members)
        {
            if (!hasPrepared(m, core.genesisId, row))
            {
                return ended(Outcome::REFUSED, "ME member " + str(m.memberId) + " has not prepared market " +
                    str(row.marketId) + " with these values (match_listing_prepared_market " +
                    (m.preparedMarket ? str(*m.preparedMarket) : std::string("missing")) + "): run add-market prepare first");
            }
        }
    }
    const std::int64_t correlationId = ++m_correlation;
    const wire::Bytes frame = wire::addMarket(correlationId, listing, m_coreWire.forConnection(CONNECTION));
    return commandCore(frame, correlationId, wire::T_ADD_MARKET, "AddMarket");
}

AddMarketReport AddMarketRunner::match(const AddMarketCommand &command)
{
    std::vector<MatchMember> members;
    if (const std::string why = buildRefusal(command, members); !why.empty())
    {
        return ended(Outcome::REFUSED, why);
    }
    CoreObserved core;
    std::string error;
    if (!readCore(core, error))
    {
        return ended(Outcome::FAILED, error);
    }
    const CoreMarket *recorded = find(core, command.marketId);
    const MarketReport *report = findReport(core, command.marketId);
    if (nullptr == recorded || nullptr == report)
    {
        return ended(Outcome::REFUSED, "the core has not recorded market " + str(command.marketId) + ": the core comes first");
    }
    const std::vector<domain::MarketDef> catalog = matchRows(core.marketDefs);
    const auto at = std::find_if(catalog.begin(), catalog.end(),
        [&](const domain::MarketDef &m) { return m.marketId == command.marketId; });
    const domain::MarketDef row = *at;
    const std::vector<domain::MarketDef> before(catalog.begin(), at);
    for (const MatchMember &m : members)
    {
        const auto held = recordedRows(m, catalog);
        if (held && *held > before.size())
        {
            return ended(Outcome::DUPLICATE, "the ME has recorded this market: nothing was sent");
        }
    }
    if (const std::string why = configRefusal(members); !why.empty())
    {
        return ended(Outcome::REFUSED, why);
    }
    if (!seams::disabled(seams::Rule::LISTING_JUDGEMENT))
    {
        if (const std::string why = matchRefusal(members, before, core.genesisId, row); !why.empty())
        {
            return ended(Outcome::REFUSED, why);
        }
    }
    if (0 == (report->gateReasons & GATE_REASON_BOOK_PENDING_BIT))
    {
        // The core has seen the ME's record of this market and the ME's members do not show it: a member may be behind,
        // or the ME lost a part of its log. Neither is a reason to send the row.
        return ended(Outcome::REFUSED, "the core does not wait for the book of market " + str(command.marketId) +
            " (reasons " + domain::core_names::gateReasons(report->gateReasons) + ") and no ME member has recorded it");
    }
    if (auto end = meIsOf(core.genesisId))
    {
        return *end;
    }
    if (const std::string why = changedRefusal(command, members); !why.empty())
    {
        return ended(Outcome::REFUSED, why);
    }
    const auto lacks = [&](const MatchMember &m) { return !hasPrepared(m, core.genesisId, row); };
    if (std::any_of(members.begin(), members.end(), lacks))
    {
        const AddMarketReport again = prepareAtMatch(members, core.genesisId, row);
        if (Outcome::ACCEPTED != again.outcome)
        {
            // The core has the market already, so the listing is not over: the step is run again later.
            return ended(Outcome::FAILED == again.outcome ? Outcome::FAILED : Outcome::REFUSED,
                "AddMarket was not sent, the market is not prepared: " + again.detail);
        }
        if (const std::string why = changedRefusal(command, members); !why.empty())
        {
            return ended(Outcome::REFUSED, why);
        }
        if (const auto lost = std::find_if(members.begin(), members.end(), lacks); members.end() != lost)
        {
            return ended(Outcome::REFUSED, "ME member " + str(lost->memberId) + " lost market " + str(command.marketId) +
                " after it had prepared it: run the step again");
        }
    }
    const wire::Bytes frame = wire::meAddMarket(core.genesisId, members.front().configVersion, row,
        m_meWire.forConnection(CONNECTION));
    if (auto end = commandMatch(frame, "AddMarket", core.genesisId))
    {
        return *end;
    }
    return awaitMatch(members, catalog, command.marketId);
}

AddMarketReport AddMarketRunner::awaitMatch(const std::vector<MatchMember> &before,
    const std::vector<domain::MarketDef> &catalog, std::int32_t marketId)
{
    const std::int64_t deadline = m_options.nowMs() + m_options.timeouts.replyMs;
    const auto wanted = static_cast<std::size_t>(std::count_if(catalog.begin(), catalog.end(),
        [&](const domain::MarketDef &m) { return m.marketId <= marketId; }));
    for (;;)
    {
        const std::vector<MatchMember> now = matchMembers();
        std::size_t stale = 0;
        std::size_t rejected = 0;
        for (const MatchMember &m : now)
        {
            if (!m.problem.empty())
            {
                continue;
            }
            const auto held = recordedRows(m, catalog);
            if (held && *held >= wanted)
            {
                // The state is replicated: what one member has applied, every member applies.
                return ended(Outcome::ACCEPTED, "ME member " + str(m.memberId) + " has recorded the market");
            }
            const auto was = std::find_if(before.begin(), before.end(),
                [&](const MatchMember &b) { return b.memberId == m.memberId; });
            if (before.end() == was || m.configHash != was->configHash || m.accepted != was->accepted ||
                m.duplicates != was->duplicates)
            {
                continue;
            }
            stale += m.stale == was->stale + 1 && m.rejected == was->rejected;
            rejected += m.rejected == was->rejected + 1 && m.stale == was->stale;
        }
        // One member is not enough here: one that replays its log counts old decisions again.
        if (!now.empty() && stale == now.size())
        {
            return ended(Outcome::STALE, "every ME member counts one more stale AddMarket: its configVersion changed after it was read");
        }
        if (!now.empty() && rejected == now.size())
        {
            return ended(Outcome::REJECTED, "every ME member counts one more refused AddMarket: the reason is in its log");
        }
        if (m_options.nowMs() >= deadline)
        {
            return ended(Outcome::NO_ANSWER, "no ME member shows a decision within " + str(m_options.timeouts.replyMs) +
                " ms: the market may be recorded, run the step again");
        }
        m_me->pause(m_options.pollMs);
    }
}

namespace {

// What keeps orders out of a market that has no gate reason ADMIN: a halt, a gate reason, or both. Empty = nothing.
std::string stillHeld(const CoreObserved &core, const MarketReport &report)
{
    std::string held;
    if (0 != report.haltedBy)
    {
        held = "market " + str(report.marketId) + " is still halted (" + domain::core_names::haltedBy(report.haltedBy) +
            "): this step resets no halt";
    }
    if (const std::uint32_t reasons = core.gateReasons | report.gateReasons; 0 != reasons)
    {
        held += (held.empty() ? "" : "; ") + std::string("orders wait for another gate reason: ") + domain::core_names::gateReasons(reasons);
    }
    return held;
}

}

AddMarketReport AddMarketRunner::open(const AddMarketCommand &command)
{
    std::vector<MatchMember> members;
    if (const std::string why = buildRefusal(command, members); !why.empty())
    {
        return ended(Outcome::REFUSED, why);
    }
    // The core is read last: the command follows this report at once.
    CoreObserved core;
    std::string error;
    if (!readCore(core, error))
    {
        return ended(Outcome::FAILED, error);
    }
    const std::string market = "market " + str(command.marketId);
    const CoreMarket *recorded = find(core, command.marketId);
    const MarketReport *report = findReport(core, command.marketId);
    if (nullptr == recorded || nullptr == report)
    {
        return ended(Outcome::REFUSED, "the core has not recorded " + market);
    }
    if (0 == report->gateReasons)
    {
        const std::string held = stillHeld(core, *report);
        return ended(Outcome::DUPLICATE, held.empty() ? market + " is open: nothing was sent" : "nothing was sent: " + held);
    }
    // Some reasons exist only on the gate of the whole exchange (START_CHECK, CORE_BEHIND, MATCH_BEHIND): both count.
    for (const auto &[gate, reasons] : { std::pair(market, report->gateReasons),
             std::pair(std::string("the whole exchange"), core.gateReasons) })
    {
        if (const std::uint32_t others = reasons & ~GATE_REASON_ADMIN_BIT; 0 != others)
        {
            return ended(Outcome::REFUSED, "the gate of " + gate + " is closed for " + domain::core_names::gateReasons(others) +
                ": this step removes ADMIN only");
        }
    }
    const std::vector<domain::MarketDef> catalog = matchRows(core.marketDefs);
    const auto wanted = static_cast<std::size_t>(std::count_if(catalog.begin(), catalog.end(),
        [&](const domain::MarketDef &m) { return m.marketId <= command.marketId; }));
    for (const MatchMember &m : members)
    {
        const auto held = recordedRows(m, catalog);
        if (!held || *held < wanted)
        {
            return ended(Outcome::REFUSED, "ME member " + str(m.memberId) + " does not hold " + market +
                " as the core has recorded it (config hash " + m.configHash + ")");
        }
    }

    const std::int32_t opened = seams::disabled(seams::Rule::OPEN_ONE_MARKET) ? 0 : recorded->marketId;
    const std::int64_t correlationId = ++m_correlation;
    AddMarketReport r = commandCore(wire::orderEntryGateOpen(correlationId, opened, m_coreWire.forConnection(CONNECTION)),
        correlationId, wire::T_ORDER_ENTRY_GATE, "OrderEntryGate OPEN");
    r.configVersion.reset(); // the answer to this command carries none
    if (Outcome::ACCEPTED != r.outcome && Outcome::DUPLICATE != r.outcome)
    {
        return r;
    }
    CoreObserved after;
    if (!readCore(after, error))
    {
        return ended(Outcome::NO_ANSWER, "the core answered " + std::string(outcomeName(r.outcome)) +
            " and its gate cannot be read back: " + error);
    }
    const MarketReport *now = findReport(after, command.marketId);
    if (nullptr == now || 0 != (now->gateReasons & GATE_REASON_ADMIN_BIT))
    {
        return ended(Outcome::NO_ANSWER, "the core answered " + std::string(outcomeName(r.outcome)) + " and reports " + market +
            " closed for " + (nullptr == now ? "an unknown reason" : domain::core_names::gateReasons(now->gateReasons)));
    }
    if (const std::string held = stillHeld(after, *now); !held.empty())
    {
        r.detail = held;
    }
    return r;
}

AddMarketReport AddMarketRunner::status(const AddMarketCommand &command)
{
    const std::vector<MatchMember> members = matchMembers();
    CoreObserved core;
    std::string error;
    if (!readCore(core, error))
    {
        return ended(Outcome::FAILED, error);
    }
    AddMarketReport r;
    r.outcome = Outcome::ACCEPTED;
    r.configVersion = core.configVersion;
    const CoreMarket *row = find(core, command.marketId);
    const MarketReport *report = findReport(core, command.marketId);
    std::string &out = r.status;
    out = "\"core\":{\"genesisId\":" + str(core.genesisId) + ",\"recorded\":" + (nullptr == row ? "false" : "true");
    if (nullptr != row && nullptr != report)
    {
        out += ",\"row\":{\"marketId\":" + str(row->marketId) + ",\"symbol\":" + jsonText(row->symbol) +
            ",\"baseAssetId\":" + str(row->baseAssetId) + ",\"quoteAssetId\":" + str(row->quoteAssetId) +
            ",\"tickSize\":" + str(row->tickSize) + ",\"minPrice\":" + str(row->minPrice) +
            ",\"maxPrice\":" + str(row->maxPrice) + ",\"lotSize\":" + str(row->lotSize) +
            "},\"riskConfigVersion\":" + str(report->riskConfigVersion) +
            ",\"gateState\":" + jsonText(domain::core_names::gateState(report->gateState)) + ",\"gateReasons\":[";
        bool first = true;
        for (std::uint32_t bit = 0; bit < 32; ++bit)
        {
            if (0 != (report->gateReasons & (1u << bit)))
            {
                out += (first ? "" : ",") + jsonText(domain::core_names::gateReason(bit));
                first = false;
            }
        }
        out += "]";
    }
    out += "},\"match\":{\"members\":[";
    const std::vector<domain::MarketDef> catalog = matchRows(core.marketDefs);
    bool first = true;
    for (const MatchMember &m : members)
    {
        out += std::string(first ? "" : ",") + "{\"memberId\":" + str(m.memberId);
        first = false;
        const auto bytes = [](const std::optional<std::int64_t> &v) { return v ? str(*v) : std::string("null"); };
        out += ",\"listingRoomBytes\":" + bytes(m.roomBytes) + ",\"listingCostBytes\":" + bytes(m.costBytes) +
            ",\"preparedMarket\":" + bytes(m.preparedMarket) + ",\"preparedHash\":" +
            (m.preparedHash.empty() ? std::string("null") : jsonText(m.preparedHash));
        const auto held = m.problem.empty() ? recordedRows(m, catalog) : std::nullopt;
        if (!m.problem.empty())
        {
            r.outcome = Outcome::FAILED;
            r.detail = "not every ME member was read";
            out += ",\"market\":\"UNKNOWN\",\"problem\":" + jsonText(m.problem);
        }
        else if (!held)
        {
            out += ",\"market\":\"UNKNOWN\",\"problem\":" +
                jsonText("its recorded markets are not the core's first ones (config hash " + m.configHash + ")");
        }
        else
        {
            // HELD: with exactly the core's symbol, minPrice, maxPrice and tickSize (the hash covers them)
            const bool has = nullptr != row && *held >= static_cast<std::size_t>(std::count_if(catalog.begin(),
                catalog.end(), [&](const domain::MarketDef &d) { return d.marketId <= command.marketId; }));
            out += std::string(",\"market\":\"") + (has ? "HELD" : "MISSING") + "\"";
        }
        out += "}";
    }
    out += "]}";
    return r;
}

int AddMarketRunner::run(const AddMarketCommand &command, const MarketListing &listing)
{
    AddMarketReport report;
    std::int32_t marketId = command.marketId;
    switch (command.step)
    {
        case AddMarketCommand::Step::PREPARE:
            marketId = listing.market.marketId;
            report = prepare(command, listing);
            break;
        case AddMarketCommand::Step::CORE:
            marketId = listing.market.marketId;
            report = core(command, listing);
            break;
        case AddMarketCommand::Step::MATCH: report = match(command); break;
        case AddMarketCommand::Step::OPEN: report = open(command); break;
        case AddMarketCommand::Step::STATUS: report = status(command); break;
    }
    m_out << resultLine(command.step, marketId, report) << std::endl;
    return exitCode(report.outcome);
}

}}}
