#include "genesis/GenesisRunner.h"

#include "cluster_tools/domain/CoreNames.h"

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <iomanip>
#include <sstream>

#include "genesis/AddMarket.h"
#include "genesis/GenesisSeams.h"
#include "genesis/Json.h"
#include "genesis/LedgerRead.h"
#include "genesis/MemberHealth.h"

namespace cluster_tools { namespace app { namespace genesis {

using wire::CoreFrame;

namespace {

// Every verb starts a new session and sends before it receives, and a genesis finds nothing recorded: the generation's
// lowest versions, which an engine accepts in every state.
constexpr domain::MoneyWire MONEY_WIRE = domain::MONEY_WIRE_LOWEST;
constexpr domain::OrderWire ORDER_WIRE = domain::ORDER_WIRE_LOWEST;

constexpr int LEDGER_ROUNDS = 20; // each has only the users that changed during the one before: an exchange at rest needs 2
constexpr int LEDGER_TRIES = 3;   // of one page

// What the core reports before a CoreLimitsSet: version 0, its own times and ring, no bound (0). Only the LIMITS_STEP
// negative control judges against it.
constexpr Limits GENESIS_LIMITS_RECORD{ 0, 60'000, 900'000, 65'536, 0, 0, 0 };

std::string str(std::int64_t v)
{
    return std::to_string(v);
}

bool adminOk(std::uint8_t result, bool adoptedOk)
{
    return wire::ADMIN_ACCEPTED == result || wire::ADMIN_DUPLICATE == result || (adoptedOk && wire::ADMIN_ADOPTED == result);
}

std::string ackText(const CoreFrame &ack)
{
    return wire::adminResultName(ack.result) + " reason " + str(ack.reason) + " " + wire::coreReasonName(ack.reason) +
        wire::pauseNote(ack.reason);
}

void noteMalformed(const CoreFrame &f, std::string &malformed)
{
    if (CoreFrame::Kind::MALFORMED == f.kind)
    {
        malformed = "; a frame of template " + str(f.templateId) + " did not decode: " + f.problem;
    }
}

std::int64_t systemClockMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
        .count();
}

std::string jsonString(const std::string &s)
{
    std::string out = "\"";
    for (char c : s)
    {
        if ('"' == c || '\\' == c)
        {
            out += '\\';
        }
        out += c;
    }
    return out + "\"";
}

}

// ------------------------------------------------------------------ activation record file

ActivationSeen FileActivationStore::read()
{
    ActivationSeen seen;
    std::ifstream in(m_path, std::ios::binary);
    if (!in)
    {
        return seen; // absent
    }
    std::stringstream buffer;
    buffer << in.rdbuf();
    seen.present = true;
    const json::ParseResult parsed = json::parse(buffer.str());
    if (!parsed.ok())
    {
        seen.problem = m_path + ": " + parsed.error;
        seen.present = false;
        return seen;
    }
    const json::Value *id = parsed.value.find("genesisId");
    if (nullptr == id || json::Value::Kind::INT != id->kind)
    {
        seen.problem = m_path + ": no integer genesisId";
        seen.present = false;
        return seen;
    }
    seen.genesisId = id->integer;
    if (const json::Value *gate = parsed.value.find("gate"))
    {
        if (json::Value::Kind::STRING != gate->kind ||
            ("HELD_FOR_GO_LIVE" != gate->text && "OPEN_AT_GENESIS" != gate->text))
        {
            seen.problem = m_path + ": gate is not \"HELD_FOR_GO_LIVE\" or \"OPEN_AT_GENESIS\"";
            seen.present = false;
            return seen;
        }
        seen.gateMode = gate->text;
    }
    return seen;
}

bool FileActivationStore::write(const std::string &text, std::string &error)
{
    const std::string tmp = m_path + ".tmp";
    // Always a new file of our own: a leftover of a run that stopped half way, or a link, is removed and never written.
    ::unlink(tmp.c_str());
    const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
    if (fd < 0)
    {
        error = "cannot create " + tmp;
        return false;
    }
    std::size_t done = 0;
    while (done < text.size())
    {
        const ssize_t n = ::write(fd, text.data() + done, text.size() - done);
        if (n <= 0)
        {
            ::close(fd);
            error = "cannot write " + tmp;
            return false;
        }
        done += static_cast<std::size_t>(n);
    }
    if (0 != ::fsync(fd) || 0 != ::close(fd))
    {
        error = "cannot sync " + tmp;
        return false;
    }
    if (0 != ::rename(tmp.c_str(), m_path.c_str()))
    {
        error = "cannot rename " + tmp + " to " + m_path;
        return false;
    }
    const auto slash = m_path.rfind('/');
    const std::string dir = std::string::npos == slash ? "." : 0 == slash ? "/" : m_path.substr(0, slash);
    const int dfd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd >= 0)
    {
        ::fsync(dfd);
        ::close(dfd);
    }
    return true;
}

// ------------------------------------------------------------------ runner

struct GenesisRunner::Sessions
{
    std::unique_ptr<Link> coreAdmin;
    std::unique_ptr<Link> coreTool;
    std::unique_ptr<Link> meAdmin;
};

GenesisRunner::GenesisRunner(const GenesisPlan &plan, LinkFactory &links, ActivationStore &store, RunnerOptions options,
    std::ostream &out) :
    m_plan(plan),
    m_links(links),
    m_store(store),
    m_options(std::move(options)),
    m_out(out),
    m_sessions(std::make_unique<Sessions>()),
    m_correlation(0x47E0'0000'0000LL + (systemClockMs() & 0xFFFF'FFFFLL))
{
    if (!m_options.limitsStep)
    {
        // LIMITS_STEP off (a test build only): the limits record is not part of the plan, so nothing judges it
        m_plan.limits = GENESIS_LIMITS_RECORD;
    }
    if (!m_options.clockMs)
    {
        m_options.clockMs = systemClockMs;
    }
}

GenesisRunner::~GenesisRunner()
{
    for (auto *s : { &m_sessions->coreAdmin, &m_sessions->coreTool, &m_sessions->meAdmin })
    {
        if (*s)
        {
            (*s)->close();
        }
    }
}

namespace {

Link *opened(std::unique_ptr<Link> &slot, const std::function<std::unique_ptr<Link>()> &make, std::int64_t timeoutMs,
    const char *name, std::string &error)
{
    if (!slot)
    {
        slot = make();
    }
    std::string why;
    if (!slot->open(timeoutMs, why))
    {
        error = std::string("the ") + name + " session did not connect: " + why;
        return nullptr;
    }
    return slot.get();
}

}

Link *GenesisRunner::coreAdmin(std::string &error)
{
    return opened(m_sessions->coreAdmin, [this] { return m_links.coreAdmin(); }, m_options.timeouts.connectMs,
        "core ADMIN", error);
}

Link *GenesisRunner::coreTool(std::string &error)
{
    return opened(m_sessions->coreTool, [this] { return m_links.coreTool(); }, m_options.timeouts.connectMs,
        "core TOOL", error);
}

Link *GenesisRunner::meAdmin(std::string &error)
{
    return opened(m_sessions->meAdmin, [this] { return m_links.meAdmin(); }, m_options.timeouts.connectMs, "ME ADMIN",
        error);
}

bool GenesisRunner::send(Link &link, const wire::Bytes &frame, std::string &error)
{
    if (!link.send(frame, m_options.timeouts.replyMs, error))
    {
        return false;
    }
    if (m_options.afterSend)
    {
        m_options.afterSend();
    }
    return true;
}

bool GenesisRunner::adminCommand(const char *what, std::uint16_t refTemplateId, const wire::Bytes &frame,
    std::int64_t correlationId, CoreFrame &ack, std::string &error)
{
    Link *admin = coreAdmin(error);
    if (nullptr == admin)
    {
        return false;
    }
    std::string why;
    admin->pumpUntil([](const std::uint8_t *, std::size_t) { return false; }, 0, why); // drop what is queued
    if (!send(*admin, frame, error))
    {
        error = std::string(what) + ": " + error;
        return false;
    }
    bool rejected = false;
    std::string malformed; // the last frame of this session that did not decode: named when no answer comes
    const bool got = admin->pumpUntil(
        [&](const std::uint8_t *data, std::size_t length) {
            CoreFrame f = wire::decodeCore(data, length);
            noteMalformed(f, malformed);
            if (CoreFrame::Kind::ADMIN_ACK == f.kind && f.refTemplateId == refTemplateId && f.correlationId == correlationId)
            {
                ack = f;
                return true;
            }
            if (CoreFrame::Kind::ORDER_REJECT == f.kind && f.correlationId == correlationId)
            {
                ack = f;
                rejected = true;
                return true;
            }
            return false;
        },
        m_options.timeouts.replyMs, why);
    if (!got)
    {
        error = std::string(what) + ": no AdminAck within " + str(m_options.timeouts.replyMs) + " ms" +
            (why.empty() ? "" : " (" + why + ")") + malformed;
        return false;
    }
    if (rejected)
    {
        error = std::string(what) + ": refused by the core (OrderReject reason " + str(ack.reason) + " " +
            wire::coreReasonName(ack.reason) + ")" + wire::pauseNote(ack.reason);
        return false;
    }
    return true;
}

bool GenesisRunner::readMe(std::int64_t &meEpoch, std::int64_t timeoutMs, std::int64_t want, std::string &error)
{
    Link *me = meAdmin(error);
    if (nullptr == me)
    {
        return false;
    }
    std::string why;
    const bool got = me->pumpUntil(
        [&](const std::uint8_t *data, std::size_t length) {
            const wire::MeFrame f = wire::decodeMe(data, length);
            if (wire::MeFrame::Kind::HEARTBEAT != f.kind)
            {
                return false;
            }
            meEpoch = f.meEpoch;
            return want < 0 || f.meEpoch == want;
        },
        timeoutMs, why);
    if (!got)
    {
        error = (want < 0 ? std::string("no ME heartbeat") : "no ME heartbeat with meEpoch " + str(want)) + " within " +
            str(timeoutMs) + " ms" + (why.empty() ? "" : " (" + why + ")");
        return false;
    }
    return true;
}

bool GenesisRunner::coreRequest(const wire::Bytes &frame, std::int64_t correlationId, CoreFrame::Kind endKind,
    const std::function<void(const CoreFrame &)> &onRow, CoreFrame &end, std::string &error)
{
    Link *admin = coreAdmin(error);
    if (nullptr == admin)
    {
        return false;
    }
    std::string why;
    admin->pumpUntil([](const std::uint8_t *, std::size_t) { return false; }, 0, why);
    if (!send(*admin, frame, error))
    {
        return false;
    }
    bool rejected = false;
    std::string malformed; // the last frame of this session that did not decode: named when no answer comes
    const bool got = admin->pumpUntil(
        [&](const std::uint8_t *data, std::size_t length) {
            CoreFrame f = wire::decodeCore(data, length);
            noteMalformed(f, malformed);
            if (f.kind == endKind && f.correlationId == correlationId)
            {
                end = std::move(f);
                return true;
            }
            if (CoreFrame::Kind::ORDER_REJECT == f.kind && f.correlationId == correlationId)
            {
                end = std::move(f);
                rejected = true;
                return true;
            }
            if (onRow)
            {
                onRow(f);
            }
            return false;
        },
        m_options.timeouts.replyMs, why);
    if (!got)
    {
        error = "template " + str(wire::templateIdOf(frame.data(), frame.size())) + ": no reply within " +
            str(m_options.timeouts.replyMs) + " ms" + (why.empty() ? "" : " (" + why + ")") + malformed;
        return false;
    }
    if (rejected)
    {
        error = "template " + str(wire::templateIdOf(frame.data(), frame.size())) + " refused by the core (reason " +
            str(end.reason) + " " + wire::coreReasonName(end.reason) + ")" + wire::pauseNote(end.reason);
        return false;
    }
    return true;
}

bool GenesisRunner::readLedger(CoreObserved &core, std::string &error)
{
    LedgerRead ledger;
    int unanswered = 0;
    while (!ledger.whole())
    {
        if (ledger.round() >= LEDGER_ROUNDS)
        {
            error = "RequestLedgerPage: the balances changed faster than they could be read in " + str(LEDGER_ROUNDS) + " rounds";
            return false;
        }
        const std::int64_t corr = nextCorrelation();
        CoreFrame end;
        ledger.asked(corr);
        const bool answered = coreRequest(wire::requestLedgerPage(corr, ledger.request(), MONEY_WIRE), corr,
            CoreFrame::Kind::LEDGER_END, [&](const CoreFrame &f) {
                if (CoreFrame::Kind::LEDGER_ROWS == f.kind)
                {
                    ledger.onPage(f.correlationId, f.ledger);
                }
            }, end, error);
        if (answered)
        {
            ledger.onEnd(corr, end.ledgerEnd);
        }
        if (answered && ledger.take())
        {
            unanswered = 0;
            continue;
        }
        // A leader change loses what the old leader had not sent yet. The question changes nothing: it is asked again.
        if (CoreFrame::Kind::ORDER_REJECT == end.kind || ++unanswered >= LEDGER_TRIES)
        {
            error = "RequestLedgerPage: " + (answered ? std::string("rows of the page are missing") : error);
            return false;
        }
    }
    for (const LedgerBalance &b : ledger.balances())
    {
        if (0 != b.available || 0 != b.locked)
        {
            core.balances[{ b.userId, b.assetId }] = { b.available, b.locked };
        }
    }
    core.holds = ledger.holds().size();
    return true;
}

bool GenesisRunner::readCore(CoreObserved &core, std::string &error)
{
    core = CoreObserved{};
    CoreFrame end;
    std::int64_t corr = nextCorrelation();
    if (!coreRequest(wire::queryFeedPosition(corr, MONEY_WIRE), corr, CoreFrame::Kind::FEED_POSITION, nullptr, end, error))
    {
        error = "QueryFeedPosition: " + error;
        return false;
    }
    core.journalEnabled = end.report.journalEnabled;
    core.lastAppliedTradeId = end.report.lastAppliedTradeId;
    core.feedMeEpoch = end.report.feedMeEpoch;
    core.lastAppliedJournalSeq = end.report.lastAppliedJournalSeq;
    core.feedHalted = end.report.feedHalted;
    core.haltReason = end.report.haltReason;

    corr = nextCorrelation();
    if (!coreRequest(wire::requestCoreConfig(corr, MONEY_WIRE), corr, CoreFrame::Kind::CORE_CONFIG_REPORT, nullptr, end, error))
    {
        error = "RequestCoreConfig: " + error;
        return false;
    }
    const CoreObserved &r = end.report;
    core.configVersion = r.configVersion;
    core.behaviorVersion = r.behaviorVersion;
    core.genesisId = r.genesisId;
    core.limits = r.limits;
    core.gateState = r.gateState;
    core.gateReasons = r.gateReasons;
    core.markets = r.markets;
    core.marketDefs = r.marketDefs;
    core.assets = r.assets;
    core.maxWireVersion = r.maxWireVersion;

    if (!readLedger(core, error))
    {
        return false;
    }

    corr = nextCorrelation();
    if (!coreRequest(wire::requestOrderSnapshot(corr, 0, MONEY_WIRE), corr, CoreFrame::Kind::ORDER_END, nullptr, end, error))
    {
        error = "RequestOrderSnapshot: " + error;
        return false;
    }
    core.orders = static_cast<std::size_t>(end.count < 0 ? 0 : end.count) + (0 != end.nextOrderId ? 1 : 0);
    return true;
}

bool GenesisRunner::readCatalogRisk(CoreObserved &core, std::string &error)
{
    if (!m_options.memberBuilds)
    {
        error = "no member reader for the full risk table";
        return false;
    }
    // CoreConfigReport comes from the leader. Followers can still be applying the last risk change.
    // A missing proof is a read failure, never grounds to tell the operator to wipe a healthy cluster.
    using namespace std::chrono;
    const auto deadline = steady_clock::now() + milliseconds(m_options.timeouts.replyMs);
    for (;;)
    {
        m_observedMembers = m_options.memberBuilds();
        core.riskDigest = commonRiskDigest(m_observedMembers);
        if (!core.riskDigest.empty()) return true;
        if (steady_clock::now() + milliseconds(50) >= deadline)
        {
            error = "the core members did not all report one riskSha256 on /health";
            return false;
        }
        m_sessions->coreAdmin->pause(50); // keep the sessions alive while followers catch up
        m_sessions->meAdmin->pause(1);
    }
}

bool GenesisRunner::readState(Observed &o, std::string &error)
{
    m_observedMembers.clear();
    o = Observed{};
    if (!readMe(o.meEpoch, m_options.timeouts.meEpochMs, -1, error))
    {
        error = "ME: " + error;
        return false;
    }
    if (!readCore(o.core, error))
    {
        error = "core: " + error;
        return false;
    }
    o.activation = m_store.read();
    // The full table is compared once every planned row is recorded. Once this genesis is
    // activated and open, later risk changes are allowed; a record left by an earlier genesis activates nothing.
    const bool activated = o.activation.present && o.activation.genesisId == m_plan.genesisId;
    const auto rows = std::count_if(o.core.markets.begin(), o.core.markets.end(),
        [](const MarketReport &m) { return 0 != m.riskConfigVersion; });
    if (static_cast<std::size_t>(rows) >= m_plan.risk.size() && !(activated && openedBefore(m_plan, o.core)) &&
        !readCatalogRisk(o.core, error))
    {
        return false;
    }
    return !activatedGenesis(m_plan, o) || readMatchConfig(o, error);
}

bool GenesisRunner::readMatchConfig(Observed &o, std::string &error)
{
    if (!m_options.memberBuilds)
    {
        error = "no member reader for the ME's config";
        return false;
    }
    // The core and the ME members are read one after the other, and a listing changes both. A state that does not fit is
    // read again for up to a second before it is judged: two reads of one listing are closer together than that.
    using namespace std::chrono;
    const auto deadline = steady_clock::now() + milliseconds(std::min<std::int64_t>(m_options.timeouts.replyMs, 1'000));
    for (;;)
    {
        if (m_observedMembers.empty()) m_observedMembers = m_options.memberBuilds();
        o.match.clear();
        std::string unread;
        bool any = false;
        for (const MemberBuild &m : m_observedMembers)
        {
            if ("ME" != m.cluster) continue;
            MatchObserved seen{ m.memberId, m.meConfigHash, 0, m.problem };
            const auto version = metricValue(m.metrics, "match_engine_effective_config_version");
            if (seen.problem.empty() && (seen.configHash.empty() || !version))
            {
                seen.problem = std::string("/metrics has no match_engine_effective_config_") +
                    (seen.configHash.empty() ? "hash" : "version");
            }
            seen.configVersion = version.value_or(0);
            if (seen.problem.empty() && 0 == seen.configVersion)
            {
                // The endpoint answers before the member has replayed its log: it holds no rows yet, not other ones.
                seen.problem = "no config recorded yet (match_engine_effective_config_version 0)";
            }
            any = any || seen.problem.empty();
            if (!seen.problem.empty())
            {
                unread += (unread.empty() ? "" : "; ") + std::string("ME member ") + str(m.memberId) + ": " + seen.problem;
            }
            o.match.push_back(seen);
        }
        if (!any)
        {
            error = "no ME member's config could be read: " + (unread.empty() ? "no ME member is named" : unread);
            return false;
        }
        if (matchGrowthIssue(m_plan, o).empty() || steady_clock::now() + milliseconds(50) >= deadline)
        {
            return true;
        }
        m_sessions->coreAdmin->pause(50);
        m_sessions->meAdmin->pause(1);
        const std::string riskDigest = o.core.riskDigest;
        if (!readCore(o.core, error))
        {
            error = "core: " + error;
            return false;
        }
        o.core.riskDigest = riskDigest;
        m_observedMembers.clear();
    }
}

bool GenesisRunner::expectDone(Phase phase, std::string &error)
{
    Observed o;
    if (!readState(o, error))
    {
        error = "the state could not be read back: " + error;
        return false;
    }
    const Assessment a = assess(m_plan, o);
    const PhaseLine &line = a.lines[static_cast<std::size_t>(phase)];
    if (PhaseStatus::DONE != line.status)
    {
        error = std::string("the clusters do not show ") + phaseName(phase) + " complete: " + statusName(line.status) +
            ": " + line.detail;
        return false;
    }
    return true;
}

int GenesisRunner::fail(Phase phase, const std::string &why)
{
    m_out << "ct-genesis: " << phaseName(phase) << " FAILED: " << why << "\n";
    m_out << "ct-genesis: run status to see the state; a phase that did not complete is not a prefix (wipe and redo)\n";
    return EXIT_FAILED;
}

bool GenesisRunner::checkMembers(const char *verb, bool freshMe)
{
    if (m_observedMembers.empty() && m_options.memberBuilds) m_observedMembers = m_options.memberBuilds();
    const auto &builds = m_observedMembers;
    const std::string why = m_options.memberBuilds ? buildRefusal(builds) : "no member build reader";
    if (!why.empty())
    {
        m_out << MIXED_BUILD_REFUSAL << ": " << why << "\n"
              << "recovery: run one build on every member of each cluster (each /health names it), then rerun "
              << verb << "\n";
        return false;
    }
    if (const std::string issue = catalogMemberRefusal(m_plan, builds, freshMe); !issue.empty())
    {
        m_out << "ct-genesis: " << verb << " refused: " << issue << "\n";
        return false;
    }
    for (const MemberBuild &m : builds)
    {
        m_out << "ct-genesis: " << m.cluster << " member " << m.memberId << " build " << m.build << "\n";
    }
    return true;
}

int GenesisRunner::runPhase(Phase phase)
{
    Observed o;
    std::string error;
    if (!readState(o, error))
    {
        m_out << "ct-genesis: " << phaseName(phase) << ": cannot read the clusters: " << error << "\n";
        return EXIT_FAILED;
    }
    const Assessment a = assess(m_plan, o);
    // With no deposits the one possible fund operation is a read-only check of the completed prefix.
    const bool checkOnly = Phase::FUND == phase && m_plan.funding.empty();
    const Refusal refusal = admit(checkOnly ? Phase::VERIFY_FUNDED : phase, a,
        m_options.emptinessCheck, m_options.prefixCheck);
    if (refusal.refused())
    {
        m_out << refusal.line << "\n" << refusal.recovery << "\n";
        return EXIT_REFUSED;
    }
    if (Phase::ME_GENESIS == phase || Phase::CORE_GENESIS == phase)
    {
        // the two that send an engine config, and this build can write only its own versions
        if (const std::string other = otherVersions(m_plan); !other.empty())
        {
            m_out << "genesis refused: " << other << "\nrecovery: nothing was sent\n";
            return EXIT_REFUSED;
        }
    }
    if (m_options.buildCheck && !checkMembers(phaseName(phase), Phase::ME_GENESIS == phase))
    {
        return EXIT_REFUSED;
    }
    m_out << "ct-genesis: " << phaseName(phase) << " genesis " << m_plan.genesisId << " (state " << overallName(a.overall)
          << ")\n";
    int rc = EXIT_FAILED;
    switch (phase)
    {
        case Phase::ME_GENESIS: rc = phaseMeGenesis(); break;
        case Phase::ARM_MONEY_JOURNAL: rc = phaseArmMoneyJournal(); break;
        case Phase::CORE_GENESIS: rc = phaseCoreGenesis(); break;
        case Phase::CONFIGURE_RISK: rc = phaseConfigureRisk(); break;
        case Phase::FUND: rc = phaseFund(o); break;
        case Phase::VERIFY_FUNDED: rc = phaseVerifyFunded(o); break;
        case Phase::ACTIVATE: rc = phaseActivate(); break;
    }
    if (EXIT_OK == rc)
    {
        m_out << "ct-genesis: " << phaseName(phase) << " DONE\n";
    }
    return rc;
}

bool GenesisRunner::readGate(CoreObserved &core, std::string &error)
{
    CoreFrame end;
    const std::int64_t corr = nextCorrelation();
    if (!coreRequest(wire::requestCoreConfig(corr, MONEY_WIRE), corr, CoreFrame::Kind::CORE_CONFIG_REPORT, nullptr, end, error))
    {
        error = "RequestCoreConfig: " + error;
        return false;
    }
    core = end.report;
    return true;
}

std::string GenesisRunner::waitForServices(const char *verb, CoreObserved *gate)
{
    if (!m_options.servicesCheck)
    {
        std::string error;
        return nullptr == gate || readGate(*gate, error) ? std::string() : error;
    }
    if (!m_options.services)
    {
        return "no reader of the core's session table";
    }
    using namespace std::chrono;
    const std::int64_t limit = m_options.timeouts.servicesMs;
    const auto deadline = steady_clock::now() + milliseconds(limit);
    std::string said;
    for (;;)
    {
        const Services s = m_options.services();
        const std::string missing = missingServices(s);
        std::string wait;
        if (!missing.empty())
        {
            wait = missing + " to register with the core";
        }
        else if (nullptr != gate)
        {
            std::string error;
            if (!readGate(*gate, error))
            {
                return "the gate cannot be read: " + error;
            }
            if (noMatching(*gate))
            {
                wait = "the core to lift NO_MATCHING (FORWARDER and BRIDGE are registered)";
            }
        }
        if (wait.empty())
        {
            m_out << "ct-genesis: " << verb << ": FORWARDER and BRIDGE are registered with the core\n";
            return {};
        }
        if (steady_clock::now() >= deadline)
        {
            return (missing.empty() ? std::string("the core did not lift NO_MATCHING") :
                                      "no " + missing + " registered with the core") +
                " within " + str(limit) + " ms (GENESIS_SERVICES_TIMEOUT_MS)" + (s.problem.empty() ? "" : ": " + s.problem);
        }
        if (wait != said)
        {
            m_out << "ct-genesis: " << verb << ": waiting for " << wait << " (up to " << limit << " ms)" << std::endl;
            said = wait;
        }
        if (!missing.empty())
        {
            // The missing ones may run on this tool's media driver, which refuses a publication to the same members with
            // another MTU or term length while ours is there: a wait that keeps its sessions could wait for ever.
            releaseSessions();
            m_options.sleepMs(200);
            continue;
        }
        std::string error;
        Link *core = coreAdmin(error);
        if (nullptr == core)
        {
            return error;
        }
        core->pause(200);
    }
}

void GenesisRunner::releaseSessions()
{
    for (std::unique_ptr<Link> *link : { &m_sessions->coreAdmin, &m_sessions->coreTool, &m_sessions->meAdmin })
    {
        if (*link)
        {
            (*link)->close();
            link->reset();
        }
    }
}

int GenesisRunner::refuseWithoutServices(const char *verb, const std::string &why)
{
    m_out << "ct-genesis: " << verb << " refused: " << why << "\n"
          << "recovery: nothing was sent; start what is missing and run " << verb << " again\n";
    return EXIT_REFUSED;
}

int GenesisRunner::phaseMeGenesis()
{
    std::string error;
    const wire::Bytes frame = wire::engineConfig(m_plan, ORDER_WIRE, error);
    if (frame.empty())
    {
        return fail(Phase::ME_GENESIS, "the EngineConfig does not encode: " + error);
    }
    Link *me = meAdmin(error);
    if (nullptr == me || !send(*me, frame, error))
    {
        return fail(Phase::ME_GENESIS, "EngineConfig FRESH: " + error);
    }
    m_out << "ct-genesis: EngineConfig FRESH offered (behaviour " << m_plan.me.behaviorVersion << ", "
          << m_plan.me.markets.size() << " market(s), genesisId " << m_plan.genesisId << ")\n";
    std::int64_t epoch = 0;
    if (!readMe(epoch, m_options.timeouts.meEpochMs, m_plan.genesisId, error))
    {
        return fail(Phase::ME_GENESIS, error);
    }
    m_out << "ct-genesis: ME epoch " << epoch << "\n";
    if (!expectDone(Phase::ME_GENESIS, error))
    {
        return fail(Phase::ME_GENESIS, error);
    }
    return EXIT_OK;
}

int GenesisRunner::phaseArmMoneyJournal()
{
    std::string error;
    Link *admin = coreAdmin(error);
    if (nullptr == admin || !send(*admin, wire::setMoneyJournal(nextCorrelation(), true, MONEY_WIRE), error))
    {
        return fail(Phase::ARM_MONEY_JOURNAL, "SetMoneyJournal: " + error);
    }
    // SetMoneyJournal has no reply: the feed report is the evidence
    const std::int64_t polls = std::max<std::int64_t>(1, m_options.timeouts.journalArmMs / 100);
    for (std::int64_t i = 0; i < polls; ++i)
    {
        CoreFrame end;
        const std::int64_t corr = nextCorrelation();
        if (!coreRequest(wire::queryFeedPosition(corr, MONEY_WIRE), corr, CoreFrame::Kind::FEED_POSITION, nullptr, end, error))
        {
            return fail(Phase::ARM_MONEY_JOURNAL, "QueryFeedPosition: " + error);
        }
        if (end.report.journalEnabled)
        {
            if (!expectDone(Phase::ARM_MONEY_JOURNAL, error))
            {
                return fail(Phase::ARM_MONEY_JOURNAL, error);
            }
            m_out << "ct-genesis: money journal armed\n";
            return EXIT_OK;
        }
        admin->pause(100);
    }
    return fail(Phase::ARM_MONEY_JOURNAL, "the feed report does not show the money journal armed within " +
        str(m_options.timeouts.journalArmMs) + " ms");
}

int GenesisRunner::phaseCoreGenesis()
{
    std::string error;
    // The core gives a forwarder and a bridge 5 s from its genesis on, then it closes: both are registered before it.
    if (const std::string why = waitForServices(phaseName(Phase::CORE_GENESIS), nullptr); !why.empty())
    {
        return refuseWithoutServices(phaseName(Phase::CORE_GENESIS), why);
    }
    {
        // the genesis record: behaviour 5 ADOPTed directly on the virgin ledger
        CoreFrame ack;
        const std::int64_t corr = nextCorrelation();
        const std::string what = "CoreConfig " + str(CORE_GENESIS_CONFIG_VERSION) + " at behaviour " +
            str(CORE_BEHAVIOR);
        if (!adminCommand(what.c_str(), wire::T_CORE_CONFIG,
                wire::coreConfig(corr, CORE_GENESIS_CONFIG_VERSION, CORE_BEHAVIOR, m_plan, MONEY_WIRE), corr, ack, error))
        {
            return fail(Phase::CORE_GENESIS, error);
        }
        m_out << "ct-genesis: " << what << " " << wire::adminResultName(ack.result) << "\n";
        if (!adminOk(ack.result, true))
        {
            return fail(Phase::CORE_GENESIS, what + " refused: " + ackText(ack));
        }
    }
    if (m_options.limitsStep)
    {
        // The core takes no deposit and no OPEN before its limits are recorded, and it records them after the CoreConfig.
        CoreFrame ack;
        const std::int64_t corr = nextCorrelation();
        if (!adminCommand("CoreLimitsSet", wire::T_CORE_LIMITS_SET, wire::coreLimitsSet(corr, m_plan.limits, MONEY_WIRE), corr, ack,
                error))
        {
            return fail(Phase::CORE_GENESIS, error);
        }
        if (!adminOk(ack.result, false))
        {
            return fail(Phase::CORE_GENESIS, "CoreLimitsSet refused: " + ackText(ack));
        }
        m_out << "ct-genesis: CoreLimitsSet " << limitsText(m_plan.limits) << " " << wire::adminResultName(ack.result) << "\n";
        if (const std::string note = bookNote(m_plan); !note.empty())
        {
            m_out << "ct-genesis: " << note << "\n";
        }
    }
    if (GateMode::HELD_FOR_GO_LIVE == m_plan.gate)
    {
        // nothing opens the gate here: the go-live's open_gate sends the one ADMIN OPEN
        if (!expectDone(Phase::CORE_GENESIS, error))
        {
            return fail(Phase::CORE_GENESIS, error);
        }
        m_out << "ct-genesis: global gate held SUSPENDED/GENESIS for the go-live\n";
        return EXIT_OK;
    }
    {
        // Verify ADOPT and the limits while the gate is still held, before an OPEN_AT_GENESIS can issue the first OPEN.
        Observed recorded;
        if (!readState(recorded, error))
        {
            return fail(Phase::CORE_GENESIS, error);
        }
        GenesisPlan held = m_plan;
        held.gate = GateMode::HELD_FOR_GO_LIVE;
        const Assessment state = assess(held, recorded);
        if (!heldGate(recorded.core) || state.overall != Overall::PREFIX || state.next != Phase::CONFIGURE_RISK)
        {
            return fail(Phase::CORE_GENESIS, "recorded catalog, limits or gate is not the expected prefix: " + state.detail);
        }
    }
    // The global gate opens only once a bridge's bind of the ME epoch is in the log: retried, bounded by the setting
    CoreFrame last;
    CoreObserved gate;
    bool opened = false;
    bool waited = false;
    std::int64_t tries = 0;
    while (!opened && tries < m_options.timeouts.gateOpenRetries)
    {
        if (tries > 0)
        {
            // an ADMIN OPEN clears every reason: what came beside GENESIS since the last try is not opened over
            if (!readGate(gate, error))
            {
                return fail(Phase::CORE_GENESIS, "the gate cannot be read: " + error);
            }
            if (!heldGate(gate))
            {
                return fail(Phase::CORE_GENESIS, "the ADMIN OPEN of the global gate was " + ackText(last) +
                    " and is not sent again: the global gate is " + gateNamed(gate));
            }
        }
        tries++;
        const std::int64_t corr = nextCorrelation();
        if (!adminCommand("OrderEntryGate OPEN", wire::T_ORDER_ENTRY_GATE, wire::orderEntryGateOpen(corr, 0, MONEY_WIRE), corr, last,
                error))
        {
            return fail(Phase::CORE_GENESIS, error);
        }
        opened = adminOk(last.result, false);
        if (!opened && REJECT_NO_MATCHING == last.reason)
        {
            // the core does not keep a refused OPEN: one more, once it says that both are back
            if (waited)
            {
                return fail(Phase::CORE_GENESIS, "the ADMIN OPEN of the global gate was refused again: " + ackText(last));
            }
            waited = true;
            if (const std::string why = waitForServices(phaseName(Phase::CORE_GENESIS), &gate); !why.empty())
            {
                return fail(Phase::CORE_GENESIS, "the ADMIN OPEN of the global gate was " + ackText(last) + ": " + why);
            }
        }
        else if (!opened && wire::coreIsPaused(last.reason) && !seams::disabled(seams::Rule::PAUSE_CHECK))
        {
            return fail(Phase::CORE_GENESIS, "the ADMIN OPEN of the global gate was " + ackText(last)); // no retry opens it
        }
        else if (!opened)
        {
            Link *admin = coreAdmin(error); // a wait for the services has closed the earlier one
            if (nullptr == admin)
            {
                return fail(Phase::CORE_GENESIS, error);
            }
            admin->pause(m_options.timeouts.gateOpenRetryIntervalMs);
        }
    }
    if (!opened)
    {
        return fail(Phase::CORE_GENESIS, "the ADMIN OPEN of the global gate was never accepted in " + str(tries) +
            " tries (GENESIS_GATE_OPEN_RETRIES): last " + ackText(last) + " (is a bridge running and bound to the ME?)");
    }
    // An OPEN inside the core's first 5 s is accepted without the two: done is a gate that is open with both there.
    if (const std::string why = waitForServices(phaseName(Phase::CORE_GENESIS), &gate); !why.empty())
    {
        return fail(Phase::CORE_GENESIS, "the global gate was opened, but " + why);
    }
    if (GATE_OPEN != gate.gateState || 0 != gate.gateReasons)
    {
        return fail(Phase::CORE_GENESIS, "the global gate was opened and reads " + gateNamed(gate));
    }
    m_out << "ct-genesis: global gate OPEN after " << tries << " tr" << (1 == tries ? "y" : "ies") << "\n";
    if (!expectDone(Phase::CORE_GENESIS, error))
    {
        return fail(Phase::CORE_GENESIS, error);
    }
    return EXIT_OK;
}

int GenesisRunner::phaseConfigureRisk()
{
    std::string error;
    for (const RiskRow &row : m_plan.risk)
    {
        CoreFrame ack;
        const std::int64_t corr = nextCorrelation();
        const std::string what = "RiskConfigSet market " + str(row.marketId);
        if (!adminCommand(what.c_str(), wire::T_RISK_CONFIG_SET,
                wire::riskConfigSet(corr, m_plan.riskConfigVersion, row, MONEY_WIRE),
                corr, ack, error))
        {
            return fail(Phase::CONFIGURE_RISK, error);
        }
        if (!adminOk(ack.result, false))
        {
            return fail(Phase::CONFIGURE_RISK, what + " refused: " + ackText(ack));
        }
    }
    m_out << "ct-genesis: " << m_plan.risk.size() << " risk row(s) at version " << m_plan.riskConfigVersion << "\n";
    if (!expectDone(Phase::CONFIGURE_RISK, error))
    {
        return fail(Phase::CONFIGURE_RISK, error);
    }
    return EXIT_OK;
}

int GenesisRunner::phaseFund(const Observed &observed)
{
    if (m_plan.funding.empty())
    {
        if (const std::string why = fundedCheck(m_plan, observed); !why.empty())
        {
            return fail(Phase::FUND, why);
        }
        m_out << "ct-genesis: no funding requested, no balances or holds\n";
        return EXIT_OK;
    }
    std::string error;
    Link *tool = coreTool(error);
    if (nullptr == tool)
    {
        return fail(Phase::FUND, error);
    }
    std::size_t n = 0;
    for (const Funding &row : m_plan.funding)
    {
        n++;
        const std::int64_t corr = nextCorrelation();
        std::string why;
        tool->pumpUntil([](const std::uint8_t *, std::size_t) { return false; }, 0, why);
        if (!send(*tool, wire::deposit(corr, row, MONEY_WIRE), error))
        {
            return fail(Phase::FUND, "deposit " + str(static_cast<std::int64_t>(n)) + ": " + error);
        }
        CoreFrame reply;
        const bool got = tool->pumpUntil(
            [&](const std::uint8_t *data, std::size_t length) {
                CoreFrame f = wire::decodeCore(data, length);
                if ((CoreFrame::Kind::DEPOSIT_ACK == f.kind || CoreFrame::Kind::DEPOSIT_REJECT == f.kind ||
                        CoreFrame::Kind::ORDER_REJECT == f.kind) && f.correlationId == corr)
                {
                    reply = f;
                    return true;
                }
                return false;
            },
            m_options.timeouts.replyMs, why);
        if (!got)
        {
            return fail(Phase::FUND, "deposit " + str(static_cast<std::int64_t>(n)) + ": no DepositAck within " +
                str(m_options.timeouts.replyMs) + " ms" + (why.empty() ? "" : " (" + why + ")"));
        }
        if (CoreFrame::Kind::DEPOSIT_ACK != reply.kind)
        {
            return fail(Phase::FUND, "deposit " + str(static_cast<std::int64_t>(n)) + " (user " + str(row.userId) +
                " asset " + str(row.assetId) + ") rejected: reason " + str(reply.reason) + " " +
                (CoreFrame::Kind::ORDER_REJECT == reply.kind ?
                        wire::coreReasonName(reply.reason) + wire::pauseNote(reply.reason) :
                        wire::depositReasonName(reply.reason) + wire::depositPauseNote(reply.reason)));
        }
    }
    m_out << "ct-genesis: " << n << " deposit(s) acknowledged\n";
    if (!expectDone(Phase::FUND, error))
    {
        return fail(Phase::FUND, error);
    }
    return EXIT_OK;
}

int GenesisRunner::phaseVerifyFunded(const Observed &o)
{
    const std::string why = fundedCheck(m_plan, o);
    if (!why.empty())
    {
        return fail(Phase::VERIFY_FUNDED, why);
    }
    m_out << "ct-genesis: " << o.core.balances.size() << " balance line(s) equal the funding table, no hold, no order, "
          << "journal armed, global gate " << gateText(o.core) << "\n";
    return EXIT_OK;
}

int GenesisRunner::phaseActivate()
{
    std::string error;
    CoreObserved gate;
    if (const std::string why = waitForServices(phaseName(Phase::ACTIVATE), &gate); !why.empty())
    {
        return refuseWithoutServices(phaseName(Phase::ACTIVATE), why);
    }
    Observed o;
    if (!readState(o, error))
    {
        return fail(Phase::ACTIVATE, error);
    }
    // nothing to send: core_genesis ADOPTed the catalog; activate checks the genesis record and the funded state on
    // replicated state and writes the activation record
    if (o.core.configVersion != CORE_GENESIS_CONFIG_VERSION || o.core.behaviorVersion != m_plan.versions.coreBehavior ||
        o.core.genesisId != m_plan.genesisId)
    {
        return fail(Phase::ACTIVATE, "the core does not read the genesis record (config " +
            str(CORE_GENESIS_CONFIG_VERSION) + ", behaviour " + str(m_plan.versions.coreBehavior) + ") of genesis " +
            str(m_plan.genesisId) + ": config " + str(o.core.configVersion) + " behaviour " +
            str(o.core.behaviorVersion) + " genesisId " + str(o.core.genesisId));
    }
    if (const std::string why = fundedCheck(m_plan, o); !why.empty())
    {
        return fail(Phase::ACTIVATE, "the funded state does not hold: " + why);
    }
    {
        const Refusal refusal = admit(Phase::ACTIVATE, assess(m_plan, o));
        if (refusal.refused()) return fail(Phase::ACTIVATE, refusal.line);
    }
    if (m_options.servicesCheck && noMatching(o.core))
    {
        return fail(Phase::ACTIVATE, "the global gate is " + gateNamed(o.core) + ": a forwarder or a bridge was lost");
    }
    if (!m_store.write(activationRecord(o), error))
    {
        return fail(Phase::ACTIVATE, "the activation record: " + error);
    }
    if (!expectDone(Phase::ACTIVATE, error))
    {
        return fail(Phase::ACTIVATE, error);
    }
    m_out << "ct-genesis: activation record written for genesis " << m_plan.genesisId << "\n";
    return EXIT_OK;
}

std::string GenesisRunner::activationRecord(const Observed &o) const
{
    const CoreObserved &c = o.core;
    std::ostringstream j;
    j << "{\n"
      << "  \"schema\": \"ct-genesis-activation/1\",\n"
      << "  \"genesisId\": " << m_plan.genesisId << ",\n"
      << "  \"gate\": \"" << gateModeName(m_plan.gate) << "\",\n"
      << "  \"meEpoch\": " << o.meEpoch << ",\n"
      << "  \"core\": {\"configVersion\": " << c.configVersion << ", \"behaviorVersion\": " << c.behaviorVersion
      << ", \"genesisId\": " << c.genesisId << ", \"gate\": \"" << domain::core_names::gateState(c.gateState)
      << "\", \"journalEnabled\": " << (c.journalEnabled ? "true" : "false") << ", \"feedMeEpoch\": " << c.feedMeEpoch
      << "},\n"
      << "  \"limits\": {\"limitsVersion\": " << c.limits.configVersion << ", \"orderRequestTtlMs\": "
      << c.limits.orderRequestTtlMs << ", \"moneyRequestTtlMs\": " << c.limits.moneyRequestTtlMs
      << ", \"orderEventRingCapacity\": " << c.limits.orderEventRingCapacity << ", \"maxRememberedRequests\": "
      << c.limits.maxRememberedRequests << ", \"maxUsers\": " << c.limits.maxUsers << ", \"maxOpenOrders\": "
      << c.limits.maxOpenOrders << "},\n"
      << "  \"risk\": {\"configVersion\": " << m_plan.riskConfigVersion << ", \"markets\": " << m_plan.risk.size() << "},\n"
      << "  \"funding\": {\"deposits\": " << m_plan.funding.size() << ", \"balanceLines\": " << c.balances.size() << "},\n"
      << "  \"phases\": [\"me_genesis\", \"arm_money_journal\", \"core_genesis\", \"configure_risk\", \"fund\", "
         "\"verify_funded\", \"activate\"],\n"
      << "  \"writtenAtMs\": " << m_options.clockMs() << ",\n"
      << "  \"tool\": {\"name\": \"ct-genesis\", \"sourceSha\": " << jsonString(m_options.sourceSha) << "}\n"
      << "}\n";
    return j.str();
}

void GenesisRunner::printAssessment(const Assessment &a, const Observed &o)
{
    m_out << "genesis " << m_plan.genesisId << "\n";
    for (const PhaseLine &l : a.lines)
    {
        m_out << "  " << std::left << std::setw(19) << phaseName(l.phase) << std::setw(13) << statusName(l.status)
              << l.detail << "\n";
    }
    m_out << "limits: " << limitsText(o.core.limits) << "\n";
    m_out << "config: version " << o.core.configVersion << " behaviour " << o.core.behaviorVersion << " genesisId "
          << o.core.genesisId << ", gate " << domain::core_names::gateState(o.core.gateState) << " reasons 0x"
          << std::hex << o.core.gateReasons << std::dec << "\n";
    m_out << "gate reasons: " << domain::core_names::gateReasons(o.core.gateReasons) << "\n";
    std::string halted;
    for (const MarketReport &m : o.core.markets)
    {
        if (0 != m.haltedBy)
        {
            halted += (halted.empty() ? "" : ", ") + str(m.marketId) + " " + domain::core_names::haltedBy(m.haltedBy);
        }
    }
    m_out << "halted markets: " << (halted.empty() ? "none" : halted) << "\n";
    m_out << "listed: " << listedMarketsJson(m_plan, o.core) << "\n";
    for (const MatchObserved &m : o.match)
    {
        if (!m.problem.empty())
        {
            m_out << "not read: ME member " << m.memberId << ": " << m.problem << "\n";
        }
    }
    m_out << "mode: " << gateModeName(m_plan.gate) << "\n";
    m_out << "activation record: "
          << (!o.activation.problem.empty() ? "unreadable: " + o.activation.problem :
              o.activation.present ? "present, genesis " + str(o.activation.genesisId) + ", gate mode " +
                      (o.activation.gateMode.empty() ? std::string("OPEN_AT_GENESIS (no key)") : o.activation.gateMode) :
                  std::string("absent"))
          << "\n";
    m_out << "last complete phase: " << (a.lastComplete ? phaseName(*a.lastComplete) : "none") << "\n";
    switch (a.overall)
    {
        case Overall::EMPTY:
            m_out << "state: EMPTY (next: me_genesis)\n";
            break;
        case Overall::PREFIX:
            m_out << "state: PREFIX, started, not done (next: " << phaseName(*a.next) << ")\n";
            break;
        case Overall::COMPLETE:
            m_out << "state: COMPLETE\n";
            break;
        case Overall::NOT_A_PREFIX:
            m_out << "state: NOT_A_PREFIX, started, not done: " << a.detail << "\n";
            m_out << (activatedGenesis(m_plan, o) ?
                "recovery: this exchange was activated, so do not wipe it: compare the input with what the engines report\n" :
                "recovery: wipe both clusters and redo the genesis from me_genesis\n");
            break;
    }
}

int GenesisRunner::status()
{
    Observed o;
    std::string error;
    if (!readState(o, error))
    {
        m_out << "ct-genesis: status: cannot read the clusters: " << error << "\n";
        return EXIT_FAILED;
    }
    printAssessment(assess(m_plan, o), o);
    return EXIT_OK;
}

int GenesisRunner::verify()
{
    Observed o;
    std::string error;
    if (!readState(o, error))
    {
        m_out << "ct-genesis: verify: cannot read the clusters: " << error << "\n";
        return EXIT_FAILED;
    }
    const Assessment a = assess(m_plan, o);
    printAssessment(a, o);
    std::string why;
    if (Overall::COMPLETE != a.overall)
    {
        why = std::string("the state is ") + overallName(a.overall) + (a.detail.empty() ? "" : ": " + a.detail);
    }
    else if (const std::string later = changedAfterGenesis(m_plan, o.core); !later.empty())
    {
        why = later + ". verify judges a genesis before anything follows it; `status` reads this exchange";
    }
    else if (const std::string mode = activationModeRule(m_plan, o.activation); !mode.empty())
    {
        why = mode;
    }
    else if (const std::string gate = gateRule(m_plan, o.core); !gate.empty())
    {
        why = gate;
    }
    if (why.empty() && m_options.servicesCheck)
    {
        const Services s = m_options.services ? m_options.services() : Services{ false, false, "no reader of the core's session table" };
        if (const std::string missing = missingServices(s); !missing.empty())
        {
            why = "no " + missing + " registered with the core" + (s.problem.empty() ? "" : ": " + s.problem);
        }
        else if (noMatching(o.core))
        {
            why = "the global gate is " + gateNamed(o.core);
        }
    }
    if (!why.empty())
    {
        m_out << "verify: genesis " << m_plan.genesisId << " NOT DONE: " << why << "\n";
        return EXIT_FAILED;
    }
    if (!checkMembers("verify"))
    {
        return EXIT_FAILED;
    }
    m_out << "verify: genesis " << m_plan.genesisId << " DONE: every phase complete, behaviour "
          << m_plan.versions.coreBehavior << ", limits version " << o.core.limits.configVersion << ", gate " << (GATE_OPEN == o.core.gateState ? "OPEN" : "HELD (SUSPENDED/GENESIS)")
          << ", activation record written\n";
    return EXIT_OK;
}

int GenesisRunner::openGate()
{
    if (GateMode::HELD_FOR_GO_LIVE != m_plan.gate)
    {
        m_out << "open_gate: this genesis opens its gate itself (OPEN_AT_GENESIS)\n";
        return EXIT_REFUSED;
    }
    Observed before;
    std::string error;
    if (!readState(before, error))
    {
        m_out << "open_gate: cannot read the clusters: " << error << "\n";
        return EXIT_FAILED;
    }
    if (const std::string mode = activationModeRule(m_plan, before.activation); !mode.empty())
    {
        m_out << "open_gate: " << mode << "\n";
        return EXIT_REFUSED;
    }
    const Assessment a = assess(m_plan, before);
    if (Overall::COMPLETE != a.overall)
    {
        m_out << "open_gate: the genesis " << m_plan.genesisId << " is not complete: the state is "
              << overallName(a.overall) << (a.detail.empty() ? "" : ": " + a.detail) << "\n";
        return EXIT_REFUSED;
    }
    const std::string was = gateText(before.core);
    const std::string later = changedAfterGenesis(m_plan, before.core);
    if (!later.empty() && !openedGate(before.core))
    {
        m_out << "open_gate: refused: " << later << "; go-live opens only a gate that is held since the genesis\n";
        return EXIT_REFUSED;
    }
    // the members' config is that of the plan only while nothing was added; an open gate needs no send
    if (later.empty() && !checkMembers("open_gate"))
    {
        return EXIT_REFUSED;
    }
    if (heldGate(before.core) || (openedGate(before.core) && noMatching(before.core)))
    {
        // the second: opened earlier and closed again without the two; the core opens it by itself
        if (const std::string why = waitForServices("open_gate", &before.core); !why.empty())
        {
            return refuseWithoutServices("open_gate", why);
        }
    }
    if (GATE_OPEN == before.core.gateState)
    {
        m_out << "open_gate: before " << was << ", after " << gateText(before.core) << "\n";
        m_out << "open_gate: the global gate is already OPEN (nothing sent)\n";
        m_out << "open_gate: global gate OPEN (already OPEN)\n";
        return EXIT_OK;
    }
    if (!heldGate(before.core))
    {
        m_out << "open_gate: before " << was << ", after " << was << "\n";
        m_out << "open_gate: the global gate is " << gateNamed(before.core)
              << "; go-live opens only a gate held for it (0x20: GENESIS)\n";
        return EXIT_REFUSED;
    }
    CoreFrame ack;
    bool refusedByCore = false;
    const auto open = [&] {
        const std::int64_t corr = nextCorrelation();
        const bool answered = adminCommand("OrderEntryGate OPEN", wire::T_ORDER_ENTRY_GATE,
            wire::orderEntryGateOpen(corr, 0, MONEY_WIRE), corr, ack, error);
        refusedByCore = !answered && CoreFrame::Kind::ORDER_REJECT == ack.kind && corr == ack.correlationId;
        return answered;
    };
    using std::chrono::steady_clock;
    const std::int64_t limit = m_options.timeouts.gateOpenRetries;
    std::int64_t tries = 0;
    bool answered = false;
    bool servicesWaited = false;
    steady_clock::time_point unbound{}; // the first refusal for the bridge's bind; the core does not keep a refused OPEN
    for (;;)
    {
        answered = open();
        ++tries;
        const bool refused = answered && wire::ADMIN_REJECTED == ack.result;
        if (refused && REJECT_NO_MATCHING == ack.reason && !servicesWaited)
        {
            // one of the two left between the wait and the OPEN
            servicesWaited = true;
            if (const std::string why = waitForServices("open_gate", &before.core); !why.empty())
            {
                m_out << "open_gate: before " << was << ", after not read\n";
                m_out << "open_gate: the OPEN was refused: " << ackText(ack) << ": " << why << "\n";
                return EXIT_FAILED;
            }
        }
        else if (refused && REJECT_ME_LANE_INACTIVE == ack.reason && tries < limit)
        {
            const std::int64_t pauseMs = m_options.timeouts.gateOpenRetryIntervalMs;
            if (steady_clock::time_point{} == unbound)
            {
                unbound = steady_clock::now();
                m_out << "ct-genesis: open_gate: waiting for the bridge to bind the Match epoch in the core (up to " << limit
                      << " tries, " << pauseMs << " ms apart)" << std::endl;
            }
            Link *admin = coreAdmin(error); // a wait for the services has closed the earlier one
            if (nullptr != admin)
            {
                admin->pause(pauseMs);
            }
            if (nullptr == admin || !readGate(before.core, error))
            {
                m_out << "open_gate: before " << was << ", after not read\n";
                m_out << "open_gate: the OPEN was refused: " << ackText(ack) << ", and is not sent again: the gate cannot be read: "
                      << error << "\n";
                return EXIT_FAILED;
            }
        }
        else
        {
            break;
        }
        if (!heldGate(before.core))
        {
            // an ADMIN OPEN clears every reason: what came beside GENESIS during the wait is not opened over
            m_out << "open_gate: before " << was << ", after " << gateText(before.core) << "\n";
            m_out << "open_gate: the OPEN was refused: " << ackText(ack) << ", and is not sent again: the global gate is "
                  << gateNamed(before.core) << "; go-live opens only a gate held for it (0x20: GENESIS)\n";
            return EXIT_REFUSED;
        }
    }
    if (!answered)
    {
        m_out << "open_gate: before " << was << ", after not read\n";
        if (refusedByCore)
        {
            // an answer: the core refused the command itself (not an AdminAck)
            m_out << "open_gate: the OPEN was refused: OrderReject reason " << str(ack.reason) << " "
                  << wire::coreReasonName(ack.reason) << wire::pauseNote(ack.reason) << "\n";
            return EXIT_FAILED;
        }
        m_out << "open_gate: the OPEN was sent and not answered: " << error
              << "; run open_gate again: it reads the gate first\n";
        return EXIT_FAILED;
    }
    if (wire::ADMIN_ACCEPTED != ack.result && wire::ADMIN_DUPLICATE != ack.result)
    {
        m_out << "open_gate: before " << was << ", after not read\n";
        m_out << "open_gate: the OPEN was refused: " << ackText(ack) << "\n";
        if (REJECT_ME_LANE_INACTIVE == ack.reason)
        {
            m_out << "recovery: the bridge has not bound the Match epoch in the core after " << tries
                  << (1 == tries ? " try" : " tries") << " (GENESIS_GATE_OPEN_RETRIES); run open_gate again\n";
        }
        return EXIT_FAILED;
    }
    if (steady_clock::time_point{} != unbound)
    {
        m_out << "ct-genesis: open_gate: the bridge has bound the Match epoch: accepted at try " << tries << ", "
              << std::chrono::duration_cast<std::chrono::milliseconds>(steady_clock::now() - unbound).count()
              << " ms after the first refusal\n";
    }
    const std::string answer = wire::adminResultName(ack.result);
    Observed after;
    if (!readState(after, error))
    {
        m_out << "open_gate: before " << was << ", after not read\n";
        m_out << "open_gate: the OPEN was " << answer << " but the gate cannot be read back: " << error << "\n";
        return EXIT_FAILED;
    }
    m_out << "open_gate: before " << was << ", after " << gateText(after.core) << "\n";
    if (GATE_OPEN != after.core.gateState)
    {
        m_out << "open_gate: the OPEN was " << answer << " but the gate reads " << gateText(after.core) << "\n";
        return EXIT_FAILED;
    }
    m_out << "open_gate: global gate OPEN (" << answer << ")\n";
    return EXIT_OK;
}

}}}
