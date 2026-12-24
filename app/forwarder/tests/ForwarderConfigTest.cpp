// ForwarderConfigTest: strict env: every variable required
// (FWD_INGRESS_CHANNEL included), both credentials FORWARDER, distinct response channels unless both
// use port 0, 0.0.0.0 refused (validate).
// driverModeIsStrict (RED DRIVER_MODE_DEFAULT_EXTERNAL), driverTimeoutUsesTheSharedParser (RED
// TIMEOUT_CONSTANT), instanceIdRange (table-driven), identityIsTheInstanceIdInBothClientNames.
// driverDirsAreCheckedAtTheParse (table-driven, ct-bridge's rule and texts: AERON_DIR an existing
// directory, FWD_DRIVER_DIR an existing writable one; the timeout's raw value, no trimming).
// readmeExampleParses (the repo README's ct-forwarder example and env table against this parser).
#include "doctest/doctest.h"

#include <unistd.h>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "ForwarderConfig.h"
#include "common/RetiredSettings.h"
#include "common/StrictEnvironment.h"

using namespace cluster_tools::app::forwarder;

namespace {

const std::string SECRET(64, '6');

std::map<std::string, std::string> validEnv()
{
    return {
        { "FWD_CORE_INGRESS", "0=10.0.0.1:9002,1=10.0.0.2:9002,2=10.0.0.3:9002" },
        { "FWD_CORE_RESPONSE_CHANNEL", "aeron:udp?endpoint=10.0.0.5:0" },
        { "CORE_AUTH_CREDENTIAL", "6:FORWARDER:" + SECRET },
        { "FWD_ME_INGRESS", "0=10.0.1.1:9002,1=10.0.1.2:9002,2=10.0.1.3:9002" },
        { "FWD_ME_RESPONSE_CHANNEL", "aeron:udp?endpoint=10.0.0.5:0" },
        { "ME_AUTH_CREDENTIAL", "7:FORWARDER:" + SECRET },
        { "FWD_INGRESS_CHANNEL", "aeron:udp?term-length=4m|mtu=8192" },
        { "FWD_DRIVER_MODE", "external" },
        { "AERON_DIR", "/dev/shm/aeron-fwd" },
        { "FWD_DRIVER_TIMEOUT_MS", "5000" },
        { "FWD_INSTANCE_ID", "7" },
        { "FWD_HTTP_BIND", "127.0.0.1:9600" },
    };
}

std::map<std::string, std::string> embeddedEnv()
{
    auto env = validEnv();
    env.erase("AERON_DIR");
    env["FWD_DRIVER_MODE"] = "embedded";
    env["FWD_DRIVER_DIR"] = "/dev/shm/fwd-embedded";
    return env;
}

// Every path is an existing writable directory unless named in `missing` / `readOnly` (the bridge's injected probe).
cluster_tools::runtime::DirProbe fakeDirs(std::set<std::string> missing = {}, std::set<std::string> readOnly = {})
{
    cluster_tools::runtime::DirProbe p;
    p.isDirectory = [missing](const std::string &path) { return 0 == missing.count(path); };
    p.isWritable = [readOnly](const std::string &path) { return 0 == readOnly.count(path); };
    return p;
}

ConfigResult parse(const std::map<std::string, std::string> &env,
    const cluster_tools::runtime::DirProbe &probe = fakeDirs())
{
    return parseForwarderConfig(
        [&env](const char *name) -> const char * {
            const auto it = env.find(name);
            return it == env.end() ? nullptr : it->second.c_str();
        },
        probe);
}

bool mentions(const ConfigResult &r, const std::string &text)
{
    for (const std::string &e : r.errors)
    {
        if (e.find(text) != std::string::npos)
        {
            return true;
        }
    }
    return false;
}

}

TEST_CASE("ForwarderConfigTest.validEnvironmentParses")
{
    const ConfigResult r = parse(validEnv());
    REQUIRE(r.ok());
    CHECK(r.config.httpHost == "127.0.0.1");
    CHECK(r.config.httpPort == 9600);
    CHECK(r.config.coreCredentials.keyId == 6);
    CHECK(r.config.meCredentials.keyId == 7);
    CHECK(coreClientSettings(r.config).ingressChannel == "aeron:udp?term-length=4m|mtu=8192");
    CHECK(meClientSettings(r.config).credentials.size() == 38);
    CHECK(coreClientSettings(r.config).newLeaderTimeoutNs == 5'000'000'000LL); // above a leader change (2.1 to 2.7 s)
    CHECK(meClientSettings(r.config).newLeaderTimeoutNs == 5'000'000'000LL);
}

TEST_CASE("ForwarderConfigTest.eachVariableMissingRefusesToStart")
{
    for (const auto &[name, value] : validEnv())
    {
        CAPTURE(name);
        auto env = validEnv();
        env.erase(name);
        const ConfigResult r = parse(env);
        CHECK_FALSE(r.ok());
        CHECK(mentions(r, name));
        env[name] = "   ";
        CHECK_FALSE(parse(env).ok()); // blank is missing
    }
}

TEST_CASE("ForwarderConfigTest.retiredNamesAreRefusedNamingTheNewOne")
{
    using cluster_tools::app::common::RETIRED_SETTINGS;
    REQUIRE(parse(validEnv()).ok()); // the control: the new names alone start
    for (const auto &s : RETIRED_SETTINGS)
    {
        CAPTURE(s.retired);
        const std::string line = std::string("the environment variable ") + s.retired + " is retired; it is now " +
            s.replacement;
        for (const std::string &value : { std::string("6:FORWARDER:") + SECRET, std::string() })
        {
            CAPTURE(value);
            auto env = validEnv();
            env[s.retired] = value; // set next to the new name, or empty: present is refused either way
            const ConfigResult r = parse(env);
            const bool refusedWithNewName = !r.ok() && 1 == r.errors.size() && mentions(r, line);
            CHECK(refusedWithNewName); // RETIRED_NAMES_IGNORED RED: the old name is not looked at
        }
    }
    // A deployment written for the old credential name only: refused naming the new one, the old value never read
    auto env = validEnv();
    env["AE_AUTH_CREDENTIAL"] = env.at("CORE_AUTH_CREDENTIAL");
    env.erase("CORE_AUTH_CREDENTIAL");
    const ConfigResult r = parse(env);
    CHECK(r.errors.size() == 1);
    CHECK(mentions(r, "AE_AUTH_CREDENTIAL is retired; it is now CORE_AUTH_CREDENTIAL"));
    CHECK(0 == r.config.coreCredentials.keyId);
}

TEST_CASE("ForwarderConfigTest.aNonForwarderCredentialOnEitherClusterIsRefused")
{
    auto env = validEnv();
    env["CORE_AUTH_CREDENTIAL"] = "3:BRIDGE:" + SECRET;
    ConfigResult r = parse(env);
    CHECK_FALSE(r.ok());
    CHECK(mentions(r, "CORE_AUTH_CREDENTIAL is a BRIDGE credential"));
    env = validEnv();
    env["ME_AUTH_CREDENTIAL"] = "5:GATEWAY:" + SECRET;
    r = parse(env);
    CHECK_FALSE(r.ok());
    CHECK(mentions(r, "ME_AUTH_CREDENTIAL is a GATEWAY credential"));
    env = validEnv();
    env["ME_AUTH_CREDENTIAL"] = "7:FORWARDER:abc";
    CHECK_FALSE(parse(env).ok());
}

TEST_CASE("ForwarderConfigTest.equalResponseChannelsWithFixedPortsAreRefused")
{
    auto env = validEnv();
    env["FWD_CORE_RESPONSE_CHANNEL"] = "aeron:udp?endpoint=10.0.0.5:41000";
    env["FWD_ME_RESPONSE_CHANNEL"] = "aeron:udp?endpoint=10.0.0.5:41000";
    ConfigResult r = parse(env);
    CHECK_FALSE(r.ok());
    CHECK(mentions(r, "name the same endpoint"));
    env["FWD_ME_RESPONSE_CHANNEL"] = "aeron:udp?endpoint=10.0.0.5:41001";
    CHECK(parse(env).ok());
    // both port 0: the driver picks two ports
    CHECK(parse(validEnv()).ok());
}

TEST_CASE("ForwarderConfigTest.unroutableOrMalformedValuesAreRefused")
{
    auto env = validEnv();
    env["FWD_CORE_RESPONSE_CHANNEL"] = "aeron:udp?endpoint=0.0.0.0:0";
    CHECK(mentions(parse(env), "0.0.0.0"));
    env = validEnv();
    env["FWD_ME_INGRESS"] = "0=10.0.1.1";
    CHECK_FALSE(parse(env).ok());
    env = validEnv();
    env["FWD_INGRESS_CHANNEL"] = "aeron:udp?endpoint=1.2.3.4:5";
    CHECK_FALSE(parse(env).ok());
    for (const char *bind : { "9600", "127.0.0.1:", "127.0.0.1:0", "127.0.0.1:70000", "127.0.0.1:96x",
            "0.0.0.0:9600", "10.0.0.9:9600", "example.com:9600" })
    {
        CAPTURE(bind);
        env = validEnv();
        env["FWD_HTTP_BIND"] = bind;
        CHECK(mentions(parse(env), "FWD_HTTP_BIND"));
    }
}

TEST_CASE("ForwarderConfigTest.localhostIsTheLoopbackAddress")
{
    auto env = validEnv();
    env["FWD_HTTP_BIND"] = "localhost:9600";
    const ConfigResult r = parse(env);
    REQUIRE(r.ok());
    CHECK(r.config.httpHost == "127.0.0.1");
    CHECK(r.config.httpPort == 9600);
}

TEST_CASE("ForwarderConfigTest.endpointHelpers")
{
    CHECK(endpointOf("aeron:udp?endpoint=1.2.3.4:5|mtu=8192") == "1.2.3.4:5");
    CHECK(endpointPort("aeron:udp?endpoint=1.2.3.4:5|mtu=8192") == 5);
    CHECK(endpointPort("aeron:udp?endpoint=1.2.3.4:0") == 0);
    CHECK(endpointPort("aeron:udp") == -1);
}

TEST_CASE("ForwarderConfigTest.driverModeIsStrict")
{
    // the two valid shapes
    {
        const ConfigResult external = parse(validEnv());
        REQUIRE(external.ok());
        CHECK(external.config.driverMode == DriverMode::EXTERNAL);
        CHECK(external.config.aeronDir == "/dev/shm/aeron-fwd");
        CHECK(external.config.driverDir.empty());
        const ConfigResult embedded = parse(embeddedEnv());
        REQUIRE(embedded.ok());
        CHECK(embedded.config.driverMode == DriverMode::EMBEDDED);
        CHECK(embedded.config.driverDir == "/dev/shm/fwd-embedded");
        CHECK(embedded.config.aeronDir.empty());
    }
    // the six refusals of 8.2 rule 1, each naming its key
    auto env = validEnv();
    env.erase("FWD_DRIVER_MODE");
    const ConfigResult missing = parse(env);
    const bool missingModeRefused = !missing.ok() && mentions(missing, "FWD_DRIVER_MODE is required");
    CHECK_MESSAGE(missingModeRefused, "missing mode parsed"); // DRIVER_MODE_DEFAULT_EXTERNAL RED
    for (const char *mode : { "Embedded", "external ", "both", "1" })
    {
        CAPTURE(mode);
        env = validEnv();
        env["FWD_DRIVER_MODE"] = mode;
        const ConfigResult r = parse(env);
        // trailing blanks are trimmed like every other key; "external " is therefore valid
        if (std::string(mode) == "external ")
        {
            CHECK(r.ok());
            continue;
        }
        CHECK_FALSE(r.ok());
        CHECK(mentions(r, "FWD_DRIVER_MODE must be exactly embedded or external"));
    }
    env = validEnv();
    env.erase("AERON_DIR");
    CHECK(mentions(parse(env), "AERON_DIR is required with FWD_DRIVER_MODE=external"));
    env = validEnv();
    env["FWD_DRIVER_DIR"] = "/dev/shm/x";
    CHECK(mentions(parse(env), "FWD_DRIVER_DIR is set but FWD_DRIVER_MODE=external"));
    env = embeddedEnv();
    env.erase("FWD_DRIVER_DIR");
    CHECK(mentions(parse(env), "FWD_DRIVER_DIR is required with FWD_DRIVER_MODE=embedded"));
    env = embeddedEnv();
    env["AERON_DIR"] = "/dev/shm/aeron-fwd";
    CHECK(mentions(parse(env), "AERON_DIR is set but FWD_DRIVER_MODE=embedded"));
    env = embeddedEnv();
    env["FWD_DRIVER_DIR"] = "relative/dir";
    CHECK(mentions(parse(env), "FWD_DRIVER_DIR must be an absolute path"));
    // an empty AERON_DIR still counts as set in embedded mode (present is present)
    env = embeddedEnv();
    env["AERON_DIR"] = "";
    CHECK(mentions(parse(env), "AERON_DIR is set"));
}

TEST_CASE("ForwarderConfigTest.driverTimeoutUsesTheSharedParser")
{
    auto env = validEnv();
    env.erase("FWD_DRIVER_TIMEOUT_MS");
    const ConfigResult missing = parse(env);
    const bool missingTimeoutRefused = !missing.ok() && mentions(missing, "FWD_DRIVER_TIMEOUT_MS is required");
    CHECK_MESSAGE(missingTimeoutRefused, "5000 used while the key is missing"); // TIMEOUT_CONSTANT RED
    for (const char *bad : { "2999", "60001", "0", "-3000", "+3000", "3000ms", "3e3", "", " 5000", "5000 ", "\t5000" })
    {
        CAPTURE(bad);
        env = validEnv();
        env["FWD_DRIVER_TIMEOUT_MS"] = bad;
        const ConfigResult r = parse(env);
        CHECK_FALSE(r.ok());
        CHECK(mentions(r, "FWD_DRIVER_TIMEOUT_MS"));
    }
    for (const auto &[text, value] : std::map<std::string, std::int64_t>{ { "3000", 3000 }, { "60000", 60000 }, { "5000", 5000 } })
    {
        CAPTURE(text);
        env = embeddedEnv();
        env["FWD_DRIVER_TIMEOUT_MS"] = text;
        const ConfigResult r = parse(env);
        REQUIRE(r.ok());
        CHECK(r.config.driverTimeoutMs == value);
    }
}

TEST_CASE("ForwarderConfigTest.instanceIdRange")
{
    for (const char *bad : { "0", "-1", "abc", "1.5", "+7", "9223372036854775808", "7 8" })
    {
        for (const bool embedded : { false, true })
        {
            CAPTURE(bad);
            CAPTURE(embedded);
            auto env = embedded ? embeddedEnv() : validEnv();
            env["FWD_INSTANCE_ID"] = bad;
            const ConfigResult r = parse(env);
            CHECK_FALSE(r.ok());
            CHECK(mentions(r, "FWD_INSTANCE_ID must be an integer in 1..9223372036854775807"));
        }
    }
    for (const bool embedded : { false, true })
    {
        auto env = embedded ? embeddedEnv() : validEnv();
        env.erase("FWD_INSTANCE_ID");
        CHECK(mentions(parse(env), "FWD_INSTANCE_ID is required"));
        env["FWD_INSTANCE_ID"] = "9223372036854775807";
        const ConfigResult r = parse(env);
        REQUIRE(r.ok());
        CHECK(r.config.instanceId == std::numeric_limits<std::int64_t>::max());
    }
}

TEST_CASE("ForwarderConfigTest.identityIsTheInstanceIdInBothClientNames")
{
    const ConfigResult r = parse(validEnv());
    REQUIRE(r.ok());
    CHECK(forwarderIdentity(r.config) == 7);
    CHECK(coreClientSettings(r.config).clientName == "ct-forwarder-core identity=7");
    CHECK(meClientSettings(r.config).clientName == "ct-forwarder-me identity=7");
}

TEST_CASE("ForwarderConfigTest.driverDirsAreCheckedAtTheParse")
{
    // external: AERON_DIR must be an existing directory at the parse (ct-bridge: 78 with every other problem)
    {
        const ConfigResult r = parse(validEnv(), fakeDirs({ "/dev/shm/aeron-fwd" }));
        CHECK_FALSE(r.ok());
        CHECK(mentions(r, "AERON_DIR /dev/shm/aeron-fwd is not an existing directory (is the host aeronmd running?)"));
        CHECK(parse(validEnv(), fakeDirs({}, { "/dev/shm/aeron-fwd" })).ok()); // a client needs no write access there
    }
    // embedded: FWD_DRIVER_DIR an existing, writable directory
    {
        const ConfigResult missing = parse(embeddedEnv(), fakeDirs({ "/dev/shm/fwd-embedded" }));
        CHECK_FALSE(missing.ok());
        CHECK(mentions(missing, "FWD_DRIVER_DIR /dev/shm/fwd-embedded is not an existing directory"));
        const ConfigResult readOnly = parse(embeddedEnv(), fakeDirs({}, { "/dev/shm/fwd-embedded" }));
        CHECK_FALSE(readOnly.ok());
        CHECK(mentions(readOnly, "FWD_DRIVER_DIR /dev/shm/fwd-embedded is not writable"));
    }
    // the problem is reported with the others, in one list (not after the http bind as the lock open did)
    {
        auto env = embeddedEnv();
        env["FWD_INSTANCE_ID"] = "0";
        const ConfigResult r = parse(env, fakeDirs({ "/dev/shm/fwd-embedded" }));
        CHECK(mentions(r, "FWD_DRIVER_DIR /dev/shm/fwd-embedded is not an existing directory"));
        CHECK(mentions(r, "FWD_INSTANCE_ID must be an integer"));
    }
    // the real probe (stat / access) on this host: a dir that exists, one that does not
    {
        namespace fs = std::filesystem;
        const std::string base = fs::temp_directory_path().string() + "/ct-fwd-config-" + std::to_string(::getpid());
        fs::remove_all(base);
        fs::create_directories(base + "/there");
        auto env = embeddedEnv();
        env["FWD_DRIVER_DIR"] = base + "/there";
        CHECK(parse(env, cluster_tools::runtime::systemDirProbe()).ok());
        env["FWD_DRIVER_DIR"] = base + "/missing";
        CHECK(mentions(parse(env, cluster_tools::runtime::systemDirProbe()), "is not an existing directory"));
        auto ext = validEnv();
        ext["AERON_DIR"] = base + "/missing";
        CHECK(mentions(parse(ext, cluster_tools::runtime::systemDirProbe()), "is not an existing directory"));
        fs::remove_all(base);
    }
}

namespace {

// The `env K=V ... ct-forwarder` block of the repo README's ct-forwarder section: K=V tokens, '...' quotes removed,
// "<64 hex>" placeholders filled. Empty when the section or the block is missing.
std::map<std::string, std::string> readmeForwarderExample(const std::string &readme, std::string &section)
{
    std::map<std::string, std::string> env;
    const std::size_t start = readme.find("### ct-forwarder");
    if (std::string::npos == start)
    {
        return env;
    }
    const std::size_t end = readme.find("\n### ", start + 1);
    section = readme.substr(start, std::string::npos == end ? std::string::npos : end - start);
    const std::size_t block = section.find("```bash\n");
    const std::size_t blockEnd = std::string::npos == block ? block : section.find("```", block + 8);
    if (std::string::npos == blockEnd)
    {
        return env;
    }
    std::string text = section.substr(block + 8, blockEnd - block - 8);
    for (std::size_t at; std::string::npos != (at = text.find("<64 hex>"));)
    {
        text.replace(at, 8, std::string(64, '6'));
    }
    std::string token;
    bool quoted = false;
    const auto flush = [&] {
        const std::size_t eq = token.find('=');
        if (std::string::npos != eq && eq > 0 && token.substr(0, eq).find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ_0123456789") ==
            std::string::npos)
        {
            env[token.substr(0, eq)] = token.substr(eq + 1);
        }
        token.clear();
    };
    for (const char ch : text)
    {
        if ('\'' == ch)
        {
            quoted = !quoted;
        }
        else if (!quoted && (' ' == ch || '\n' == ch || '\\' == ch))
        {
            flush();
        }
        else
        {
            token += ch;
        }
    }
    flush();
    return env;
}

}

TEST_CASE("ForwarderConfigTest.readmeExampleParses")
{
    std::ifstream in(CT_REPO_README);
    REQUIRE(in.good());
    std::ostringstream all;
    all << in.rdbuf();
    std::string section;
    const auto env = readmeForwarderExample(all.str(), section);
    REQUIRE(!env.empty());
    const ConfigResult r = parse(env); // AERON_DIR of the example is a host path: the injected probe has it
    for (const std::string &e : r.errors)
    {
        MESSAGE("README example: " << e);
    }
    CHECK(r.ok());
    CHECK(r.config.driverMode == DriverMode::EXTERNAL);
    // the env table names every driver key and the embedded tmpfs minimum
    for (const char *key : { "FWD_DRIVER_MODE", "AERON_DIR", "FWD_DRIVER_DIR", "FWD_DRIVER_TIMEOUT_MS", "FWD_INSTANCE_ID",
             "FWD_IDLE_MODE", "FWD_MARKET_COUNT" })
    {
        CAPTURE(key);
        CHECK(section.find(std::string("| `") + key + "`") != std::string::npos);
    }
    CHECK(section.find("64 MB") != std::string::npos);
}

// FWD_IDLE_MODE: unset = backoff (FORWARDER_IDLE, today's policy); exactly busy_spin | backoff | sleep otherwise; an
// unknown or empty value refuses naming the key and the allowed values; FORWARDER_IDLE_MODE (another repo's spelling)
// refuses naming FWD_IDLE_MODE rather than being silently ignored.
TEST_CASE("ForwarderConfigTest.idleModeIsStrict")
{
    using cluster_tools::runtime::IdleMode;
    {
        const ConfigResult r = parse(validEnv());
        REQUIRE(r.ok());
        CHECK(r.config.idleMode == IdleMode::BACKOFF);
        CHECK(forwarderIdlePolicy(r.config) == cluster_tools::runtime::FORWARDER_IDLE);
    }
    const struct
    {
        const char *value;
        IdleMode mode;
    } good[] = { { "busy_spin", IdleMode::BUSY_SPIN }, { "backoff", IdleMode::BACKOFF }, { "sleep", IdleMode::SLEEP },
        { " sleep ", IdleMode::SLEEP } }; // trimmed, as every other key
    for (const auto &g : good)
    {
        CAPTURE(g.value);
        for (auto env : { validEnv(), embeddedEnv() })
        {
            env["FWD_IDLE_MODE"] = g.value;
            const ConfigResult r = parse(env);
            REQUIRE(r.ok());
            CHECK(r.config.idleMode == g.mode);
            CHECK(forwarderIdlePolicy(r.config) ==
                cluster_tools::runtime::idlePolicyFor(g.mode, cluster_tools::runtime::FORWARDER_IDLE));
        }
    }
    {
        auto env = validEnv();
        env["FWD_IDLE_MODE"] = "sleep";
        const cluster_tools::runtime::IdlePolicy p = forwarderIdlePolicy(parse(env).config);
        CHECK(p.spins == 0);
        CHECK(p.yields == 0);
        CHECK(p.parkNs == 1'000'000L);
        env["FWD_IDLE_MODE"] = "busy_spin";
        CHECK(forwarderIdlePolicy(parse(env).config).busySpin);
    }
    for (const char *bad : { "", "   ", "yield", "SLEEP", "busy-spin", "noop" })
    {
        CAPTURE(bad);
        auto env = validEnv();
        env["FWD_IDLE_MODE"] = bad;
        const ConfigResult r = parse(env);
        CHECK_FALSE(r.ok());
        CHECK(r.errors.size() == 1);
        CHECK(mentions(r, "FWD_IDLE_MODE must be exactly busy_spin, backoff or sleep"));
    }
    auto env = validEnv();
    env["FORWARDER_IDLE_MODE"] = "sleep";
    const ConfigResult r = parse(env);
    CHECK_FALSE(r.ok());
    CHECK(mentions(r, "FORWARDER_IDLE_MODE is not a ct-forwarder setting: the idle mode is FWD_IDLE_MODE"));
}

TEST_CASE("ForwarderConfigTest.unknownFwdVariablesAreRefusedNamed")
{
    // every FWD_* name the parser looks up is on the strict list (so a real setting is never refused) ...
    std::set<std::string> asked;
    for (const char *mode : { "external", "embedded" })
    {
        auto env = validEnv();
        env["FWD_DRIVER_MODE"] = mode;
        parseForwarderConfig(
            [&](const char *name) -> const char * {
                asked.insert(name);
                const auto it = env.find(name);
                return it == env.end() ? nullptr : it->second.c_str();
            },
            fakeDirs());
    }
    const std::vector<std::string> &keys = forwarderConfigKeys();
    for (const std::string &name : asked)
    {
        if (0 == name.compare(0, 4, "FWD_"))
        {
            CAPTURE(name);
            CHECK(std::find(keys.begin(), keys.end(), name) != keys.end());
        }
    }
    // ... and the list is exactly what the parser reads and honours (the package manifest's settings come from it):
    // every name it looks up except a retired one and FORWARDER_IDLE_MODE, which are looked up only to be refused
    std::set<std::string> accepted;
    for (const std::string &name : asked)
    {
        if (!cluster_tools::app::common::isRetiredSetting(name) && "FORWARDER_IDLE_MODE" != name)
        {
            accepted.insert(name);
        }
    }
    CHECK(std::set<std::string>(keys.begin(), keys.end()) == accepted);
    CHECK(keys.size() == accepted.size());
    // ... a valid environment has nothing to refuse, other prefixes are not the forwarder's ...
    std::vector<std::string> names;
    for (const auto &kv : validEnv())
    {
        names.push_back(kv.first);
    }
    names.push_back("BRIDGE_TYPO");
    names.push_back("PATH");
    CHECK(unknownForwarderSettings(names).empty());
    // ... and a typo is refused by name, once, sorted; a test build's own key passes only when it says so
    names.push_back("FWD_IDLE_MOD");
    names.push_back("FWD_CAPTURE_DIR");
    names.push_back("FWD_IDLE_MOD");
    const std::vector<std::string> refused = unknownForwarderSettings(names);
    REQUIRE(refused.size() == 2);
    CHECK(refused[0].find("FWD_CAPTURE_DIR is not a ct-forwarder setting") != std::string::npos);
    CHECK(refused[1].find("FWD_IDLE_MOD is not a ct-forwarder setting") != std::string::npos);
    const std::vector<std::string> capture = unknownForwarderSettings(names, { "FWD_CAPTURE_DIR" });
    REQUIRE(capture.size() == 1);
    CHECK(capture[0].find("FWD_IDLE_MOD") != std::string::npos);
}

TEST_CASE("ForwarderConfigTest.marketCountIsBoundedAndDefaultsToTheLegacyCatalog")
{
    auto env = validEnv();
    CHECK(5 == parse(env).config.marketCount);
    for (int count : { 1, 5, 6, 64 })
    {
        env["FWD_MARKET_COUNT"] = std::to_string(count);
        const auto result = parse(env);
        REQUIRE(result.ok());
        CHECK(count == result.config.marketCount);
    }
    for (const char *bad : { "", " ", "0", "-1", " 5", "4.5", "2,3", "65", "2147483648" })
    {
        CAPTURE(bad);
        env["FWD_MARKET_COUNT"] = bad;
        CHECK(mentions(parse(env), "FWD_MARKET_COUNT must be an integer in 1..64"));
    }
}
