#ifndef CLUSTER_TOOLS_APP_GENESIS_ADD_MARKET_RUNNER_H
#define CLUSTER_TOOLS_APP_GENESIS_ADD_MARKET_RUNNER_H

#include <cstdint>
#include <functional>
#include <memory>
#include <ostream>
#include <string>
#include <vector>

#include "cluster_tools/domain/EngineWire.h"
#include "cluster_tools/domain/forwarder/MatchProof.h"
#include "genesis/AddMarket.h"
#include "genesis/GenesisRunner.h"
#include "genesis/GenesisState.h"
#include "genesis/GenesisWire.h"
#include "genesis/SwitchBehaviour.h"

// AddMarketRunner - the five steps of ct-genesis add-market over the core and ME ADMIN sessions.
//
//   prepare sends the ME's PrepareMarket: every member builds the book and the publisher of the row ahead, outside its log,
//           so that AddMarket later only takes them. Before that it judges the row as `core` does and checks that it fits
//           the heap of every member that has not prepared it yet. ACCEPTED when every member shows the row as prepared. It changes no replicated
//           state, so a listing that ends here leaves nothing behind.
//   core    sends the core's AddMarket, and only while every ME member shows exactly this row as prepared. Before that it judges the row by the ME's rules (domain::listingRefusal over the
//           ME's recorded creation values): market ids are dense, so a row that the core takes and the ME refuses would
//           hold its id for good and block every later one. The answer is the core's AdminAck.
//   match   sends the ME's AddMarket with exactly the row the core has recorded; it takes none from the caller. The ME
//           answers no session, so the outcome is read from its members: the config hash covers the new row once it is
//           recorded, and a refusal raises one counter by one on every member. A member that restarted has lost what it
//           prepared: the step then prepares again, and sends AddMarket only when every member is ready.
//   open    removes the gate reason ADMIN of the new market, and nothing else: OrderEntryGate OPEN for exactly that
//           market, never 0 (the whole exchange), never a CircuitBreaker RESET. The core clears every reason of the
//           market it opens, so the tool sends only while ADMIN is the only one, and only when every ME member holds
//           the market. ACCEPTED is what the core reports afterwards, not its answer alone.
//   status  the core's row and gate, and which members of the ME hold that row. Sends no command.
//
// Before each command to the ME, `prepare` and `match` prove that the ME is not older than the core (domain MatchProof).
// An ME that lost the end of its log gives the lost journal numbers out again: with one record lost, the one that
// AddMarket writes would lift its head to the core's cursor, and the forwarder could no longer see the loss.
//
// `core` and `match` read every member twice, at the start and right before the command: its build, and for the ME its
// recorded configVersion and config hash. The members must agree and nothing may have changed between the two reads. The
// ME's AddMarket names that configVersion.
//
// Every command names the wire version that its engine's last frame named (domain::LinkWire).

namespace cluster_tools { namespace app { namespace genesis {

struct AddMarketOptions
{
    Timeouts timeouts;
    std::int64_t pollMs = 200;                            // between two reads of the ME members after the command
    std::function<std::vector<MemberBuild>()> coreMembers; // /health
    std::function<std::vector<MemberBuild>()> meMembers;   // /health and /metrics
    std::function<void()> afterSend;                      // as RunnerOptions::afterSend
    std::function<std::int64_t()> nowMs;                  // monotonic; default steady_clock
    std::function<void()> beforeMatchSend;                // tests: between the proof and the command
};

class AddMarketRunner
{
public:
    AddMarketRunner(LinkFactory &links, AddMarketOptions options, std::ostream &out);
    ~AddMarketRunner();

    // Each returns how the step ended; run() also prints the result line.
    AddMarketReport prepare(const AddMarketCommand &command, const MarketListing &listing);
    AddMarketReport core(const AddMarketCommand &command, const MarketListing &listing);
    AddMarketReport match(const AddMarketCommand &command);
    AddMarketReport open(const AddMarketCommand &command);
    AddMarketReport status(const AddMarketCommand &command);

    // `listing` for the prepare and core steps only. Returns the exit code.
    int run(const AddMarketCommand &command, const MarketListing &listing);

    // ct-genesis switch-behaviour (SwitchBehaviour.h), over the same sessions, answers and proof of the ME. For it both
    // member readers of the options must bring /metrics. ACCEPTED: every member was read and follows the new behaviour.
    AddMarketReport switchBehaviour(const SwitchCommand &command);
    int run(const SwitchCommand &command);

private:
    bool readCore(CoreObserved &core, std::string &error);
    bool readMeEpoch(std::int64_t &meEpoch, std::string &error);
    std::string buildRefusal(const AddMarketCommand &command, std::vector<MatchMember> &match);
    std::string configRefusal(const std::vector<MatchMember> &match);
    std::string changedRefusal(const AddMarketCommand &command, std::vector<MatchMember> &match);
    // Reads the core and judges the input against it and the ME. Nothing = `core` and `recorded` are set and the row can go on.
    std::optional<AddMarketReport> judged(const MarketListing &listing, const std::vector<MatchMember> &members,
        CoreObserved &core, bool &recorded);
    std::optional<AddMarketReport> meIsOf(std::int64_t genesisId);
    // Sends PrepareMarket and waits until every member shows `row`. The caller has just read `members`.
    AddMarketReport prepareAtMatch(const std::vector<MatchMember> &members, std::int64_t genesisId,
        const domain::MarketDef &row);
    std::vector<MatchMember> matchMembers();
    // Is the ME not older than the core? The forwarder's rule (MatchProof): the core's cursor first, then the ME's journal
    // head, both for the ME session and leader of now. Nothing = proved for `proved`, which holds for that leader only.
    std::optional<AddMarketReport> proveMatch(std::int64_t genesisId, std::int64_t deadlineMs, LinkLeader &proved);
    // Every command to the ME: sent only to a leader that is proved. Nothing = sent.
    std::optional<AddMarketReport> commandMatch(const wire::Bytes &frame, const char *name, std::int64_t genesisId);
    // Sends one ADMIN command and waits for the core's answer to it.
    AddMarketReport commandCore(const wire::Bytes &frame, std::int64_t correlationId, std::uint16_t templateId,
        const char *name);
    AddMarketReport awaitMatch(const std::vector<MatchMember> &before, const std::vector<domain::MarketDef> &catalog,
        std::int32_t marketId);
    AddMarketReport awaitSwitch(const SwitchCommand &command, const std::vector<MemberBuild> &before);
    void sending(const char *what);

    LinkFactory &m_links;
    AddMarketOptions m_options;
    std::ostream &m_out;
    const char *m_name = "add-market"; // the verb, before each line it prints
    std::unique_ptr<Link> m_core;
    std::unique_ptr<Link> m_me;
    domain::LinkWire<domain::MoneyWire> m_coreWire;
    domain::LinkWire<domain::OrderWire> m_meWire;
    domain::forwarder::MatchProof m_proof; // one for the run: a late answer never fits a later question
    std::int64_t m_correlation;
};

}}}

#endif
