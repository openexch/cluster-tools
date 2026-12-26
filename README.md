# cluster-tools

C++20 processes and tools that speak the Aeron Cluster protocol of the Open Exchange engines.

Status: nightly prerelease (v1.0.0-nightly.20261105). Not for production.

User documentation (architecture, configuration, operations): https://openexchange.dev/docs

## Cluster session authentication

Normal cluster connections require a server using cluster-kit's v2 session authenticator.
The client sends version, role and key id, then answers the server challenge with
HMAC-SHA256 using OpenSSL libcrypto. Install the OpenSSL development package with
static libcrypto for Aeron builds. The credential settings are unchanged. Roll out
compatible clients and cluster members together. There is no fallback to sending a
secret in a normal session connect request. Archive readers answer the same kind of challenge.

## Where it fits in v1

v1 is two Java Aeron clusters plus the processes around them:

- [match](https://github.com/openexch/match): the matching engine (ME).
- [core](https://github.com/openexch/core): the order and ledger core (order lifecycle, risk, holds,
  ledger). Called "the core" below.
- [cluster-kit](https://github.com/openexch/cluster-kit): cluster machinery shared by both engines.
- cluster-tools (this repo): the C++ cluster client and the processes that connect the two clusters.
- [tools](https://github.com/openexch/tools): probe and test tooling.

Aeron ships a cluster client only for Java. The cluster session protocol is SBE-defined, so this repo
implements it in C++ on top of the official Aeron C/C++ client.

| Binary | Role |
|---|---|
| `ct-forwarder` | Sends every pending core order dispatch to the ME (`DurableOrderCommand` 9, `ReleaseCommandIds` 10) and turns the ME's book egress into `MarketTick` 60 messages for the core. Stateless. |
| `ct-bridge` | The settlement bridge: reads the ME journal (schema 4) from the ME archives and feeds every record to the core exactly once and in order, or halts. Stateless. |
| `ct-journal-tail` | Read-only operator tool: prints ME journal records from an archive. |
| `ct-genesis` | Operator tool: the genesis of an empty ME and core pair, one verb per phase, plus `status` and `verify`. |

## Layout

Ports and adapters. The domain is pure (no Aeron, no SBE, no I/O) and builds and tests with no
infrastructure.

```
domain/              EngineConfig validation
domain/forwarder/    forwarder core: classification, send ring, resync machine, book ladder, tick emitter
domain/bridge/       bridge core: cursor table, rotation, halt machine, staging, translation
archive/             bridge archive side: frame admission gate, recording chain model, resume memo
archive/aeron/       Aeron C archive client sources (WITH_BRIDGE)
client/              cluster client: async connect, follower redirect, leader-change follow, keepalive
client/aeron/        Aeron transport for the client
ports/               seams (header-only)
adapters/sbe/        SBE codegen wiring, codecs, Java-encoder goldens
runtime/             process machinery of a C++ cluster process (supervisor, HTTP, log ring, idle, embedded driver)
app/common/          what ct-forwarder and ct-bridge share beyond the runtime (the retired-settings table)
app/session-stub/    ct_session_stub, a test-only program on the exported client (never published)
tests/package-consumer/  a separate CMake project that links the installed package
app/forwarder/       ct-forwarder
app/bridge/          ct-bridge
app/journal-tail/    ct-journal-tail
app/genesis/         ct-genesis
third_party/doctest/ vendored test framework (MIT)
```

## Build and test

The five-minute PR job runs `make test` with `WITH_AERON=OFF` and samples 20 property cases. Use `make full FULL_DIR=build-full` after configuring the full build below. A second quick job builds the codecs and runs their tests. Pushes to main run the same two jobs. The daily and manual runs add the full property seeds, the negative controls and the Aeron build. Add `full-ci` before the next PR push to request them. A release or an Edge package needs successful daily or manual `ci` and `aeron` runs on its main commit. A red daily run opens an issue, and the next green one closes it.

Every pinned input is in `dependencies.lock` (Aeron 1.54.3, sbe-tool 1.40.1, agrona 2.5.0, the three wire
schemas: the money schema by content, its git blob id and sha256; the match schemas by commit and sha256).
`scripts/fetch-deps.sh` downloads and verifies the jars and the Aeron tarball; `scripts/fetch-schemas.sh`
extracts the schemas and verifies their sha256: the money schema from a core clone with main's history (the blob
must have been `money_schema_path` on core main; `git clone --filter=blob:none` is enough), the match schemas
from a match checkout at `match_schema_ref`. Configure re-verifies everything.

SBE schema ids are unique across the repos: `sbe-schema-ids.txt` lists every id in use (the same file in core,
match, cluster-tools, gateway and tools). The `sbe_schema_ids` test (every configuration, python3 only) holds the
lock's schema ids, every hand-written `*_SCHEMA_ID` constant and, when configured, the fetched schemas to it; a
new constant has to be mapped to its schema in `CMakeLists.txt`.

| Configuration | Needs | Builds | CI |
|---|---|---|---|
| `-DWITH_AERON=OFF` (default) | cmake >= 3.19, a C++20 compiler | domain, ports, pure client, archive, forwarder and bridge cores, their tests | `ci.yml` job `domain` |
| `-DWITH_CODECS=ON` | cmake >= 3.21, java 21, the pinned jars and schemas | SBE codegen, EngineConfig codec, codec goldens | `ci.yml` job `codecs` |
| `-DWITH_AERON=ON` | cmake >= 3.30 | adds Aeron client and `aeronmd` from the verified tarball, `ct-forwarder`, `ct-genesis` | |
| `-DWITH_AERON=ON -DWITH_BRIDGE=ON` | adds the pinned feed harness jar (`fetch-deps.sh --harness`) | adds the Aeron archive client, `ct-bridge`, `ct-journal-tail` | `aeron.yml`, `publish.yml` |

```bash
# pure build: no Aeron, no Java
cmake -S . -B build -DWITH_AERON=OFF
cmake --build build -j
ctest --test-dir build --output-on-failure

# full build (what aeron.yml runs). The harness jar comes from the core releases,
# or from a local build named by CT_FEED_HARNESS_JAR (its sha256 must match the lock).
CT_ARTIFACT_BASE_URL=https://github.com/openexch/core \
    scripts/fetch-deps.sh ~/.cache/ct-deps --harness > deps.args
scripts/fetch-schemas.sh ~/.cache/ct-schemas /path/to/core /path/to/match > schemas.args
cmake -S . -B build-full -DWITH_AERON=ON -DWITH_BRIDGE=ON \
    -DCT_BRIDGE_TEST_BUILDS=ON -DCT_FORWARDER_TEST_BUILDS=ON $(cat deps.args schemas.args)
cmake --build build-full -j
ctest --test-dir build-full --output-on-failure
```

`-DCT_BRIDGE_TEST_BUILDS=ON` and `-DCT_FORWARDER_TEST_BUILDS=ON` add negative-control binaries that some
tests need; they are never published. `scripts/check-configure-gate.sh` checks that configure refuses bad
inputs.

Integration runs are local (they need engine jars built at the pinned commits):

```bash
client/it/run-it.sh <build> <core-cluster.jar> <match-cluster.jar>                    # cluster client
scripts/fetch-deps.sh ~/.cache/ct-deps --it                                            # prints -DCT_IT_AERON_ALL_JAR=...
archive/it/run-it.sh <build> <aeron-all.jar> [scenario...]                             # archive side, real Java archive
app/forwarder/it/run-forwarder-it.sh <build> <core-cluster.jar> <match-cluster.jar>    # 3 core + 3 ME + bridge + 2 forwarders
app/bridge/it/run-bridge-it.sh <build> <core-cluster.jar> <harness.jar> <drill|all>    # bridge drills
```

Every run that starts a core or match member passes it the settings from `scripts/engine-env.sh`
(the cluster-kit lifecycle bounds, retention floor, journal retention, archive and port stride; the core's role and
driver settings; the key a member presents to its peers; the CPU of its HTTP endpoint): the processes have no default
for them and refuse the start of a member that leaves one unset, or serve no `/ready`. That file is the one place their
values live.

The Java settlement bridge is gone from core at the pinned money schema (its jar keeps only the `dump` and
`set-money-journal` commands), so the `bridge.parity` check that mapped every Java bridge test to a C++ test, and
its two `PARITY.md` tables, are retired. The tables are in this repository's history.

## Using the client library from another repository

`cmake --install <build> --prefix <dir>` installs the cluster client and the process machinery as a CMake package.
Another C++20 repository pins this repository by commit sha and source tarball sha256, builds it with the same
verified inputs (and its own money schema, which configure checks against the lock's floor and templates), installs
it, and links it. The package records the source sha from git at configure time; a build from the source tarball
has no `.git`, so it must pass `-DCT_BUILD_SOURCE_SHA=<the pinned 40-hex sha>` (configure warns when the sha is
`unknown`, and a consumer's pin check refuses such a package).

```cmake
find_package(cluster_tools CONFIG REQUIRED COMPONENTS client_core runtime client client_aeron runtime_aeron
    runtime_embedded_driver)
target_link_libraries(my-process PRIVATE cluster_tools::runtime_embedded_driver   # first: see runtime/CMakeLists.txt
    cluster_tools::runtime_aeron cluster_tools::client_aeron cluster_tools::client)
```

| Component | Configuration | Content |
|---|---|---|
| `client_core` | every | endpoints, credentials, backoff, client settings, protocol vocabulary |
| `runtime` | every | Supervisor, HttpServer, LogRing, JournalLine, StatusBoardT, IdleStrategy, DriverTimeout, DirProbe, StorageStarvation |
| `client` | `WITH_AERON` | the `ClusterClient` state machine and `CoreSessionRegistrar` (header-only) |
| `client_aeron` | `WITH_AERON` | the Aeron transport and the fatal-error policy |
| `runtime_aeron` | `WITH_AERON` | ConductorWatch |
| `runtime_embedded_driver` | `WITH_AERON`, `CT_BUILD_MEDIA_DRIVER` | the embedded media driver; link it only from a final executable, first in the list, never from a library (it compiles into whatever links it, so a static library would carry the driver object and lose the link order). The installed driver links `uuid`, so the consumer host needs libuuid |
| `sbe_codecs` | `WITH_AERON` | the generated cluster-protocol and money-schema codecs and `cluster_tools/build_info.h` |
| `archive_core` | every | the journal-neutral archive follow library: frame admission by journal profile, recording chain, resume memo, follow policy |
| `archive_aeron`, `aeron_archive_client` | `WITH_BRIDGE` | the Aeron archive source set over the C archive client |

The package config sets `cluster_tools_SOURCE_SHA`, `cluster_tools_MONEY_SCHEMA_VERSION` and
`cluster_tools_MONEY_SCHEMA_SHA256`; a consumer compares them with its own lock. A component the build did not make
fails `find_package` by name. Binaries, test builds and the session stub are never installed. `package.consumer`
(`tests/package-consumer/check-package.sh`) proves all of this in every configuration.

### Archive follow library

`archive/` is journal-neutral. `FollowSettings::profile` picks the journal: `ME_JOURNAL` (schema 4, the bridge's default) or `CORE_ORDER_JOURNAL` (schema 5, stream 4102 by setting, one 240-byte record (schema 5 v2) per order event, head `journalSeq`, `epoch` and core log position).

- Settings take a key prefix: `parseArchiveSettings(lookup, scope, ArchiveSettingsKeys::withPrefix("<PREFIX>_", CORE_ORDER_JOURNAL))` reads `<PREFIX>_JOURNAL_ARCHIVES`, `_JOURNAL_CONTROL_STREAM`, `_JOURNAL_STREAM`, `_JOURNAL_CHANNEL`, `_REPLAY_STREAM`, `_LOCAL_HOST`, `_JOURNAL_MTU` and `_DRIVER_DIR`. The bridge keeps its `BRIDGE_` names.
- An owner that stores its memo rows may hand them back with `ResumeMemo::seed()` after `onReport()`. A seed is checked against the next listing (key, extent, epoch, cursor) and is used only through the resume belt.
- `FollowSettings::expectedEpoch` (at least 1, given by the owner, or `SourceSet::expectEpoch`) skips recordings of another epoch and counts them in `foreignEpochRecordings`.
- `relistInterval` (0 by default, so the bridge is unchanged) finds a successor while the old recording still reads ACTIVE.
- `SourceSet::readerCheckpoint(logicalSeq)` reports the attached source's own recording and position.
- Archive credentials are explicit per source: `ArchiveSourceConfig::credentials` (and `ArchiveSettings::credentials`, which `SourceSet` copies to every source) are the 38-byte local frame of the reader's key; the connect request carries only the version, class and key id, and the secret is not sent. A reader of the ME settlement journal archive sets the frame of its `GATEWAY` reader key (`client::parseMeJournalReaderCredential` reads `ME_JOURNAL_READER_CREDENTIAL`; `parseArchiveSettings` does not read it, so `archive_core` stays free of the client library); a reader of the core's order journal sets the frame of its own `GATEWAY` key. A source with credentials is a reader: it never sends `StopReplay` (the journal archive refuses it for readers) and ends a replay by closing its subscription.
- `keyByArchiveId` puts the archive id in recording keys. Enable it only when the archives have a configured, stable `aeron.archive.id`; Aeron's default id changes on every archive start.

## Session stub (test-only)

`-DCT_SESSION_STUB=ON` (needs `WITH_AERON`) builds `ct_session_stub`: one GATEWAY core session on the exported client,
registered with the channel mask given on the command line, driven by a script on stdin, with a poll throttle that
leaves `doWork()` and the keepalives running, so a slow consumer can be produced on purpose. It is never installed
and never published. Options and commands are documented in `app/session-stub/StubOptions.h` and `StubCommands.h`.

```bash
printf 'await registered 10000\nthrottle 500 1\nsleep 60000\nstatus\nquit\n' | \
  CORE_AUTH_CREDENTIAL=<keyId>:gateway:<secretHex> ct_session_stub --driver-mode external --aeron-dir /dev/shm/aeron \
  --instance-id 7 --ingress-endpoints 0=10.0.0.1:9302,1=10.0.0.2:9302,2=10.0.0.3:9302 \
  --ingress-channel 'aeron:udp?term-length=4m|mtu=8192' --response-channel 'aeron:udp?endpoint=10.0.0.9:0|term-length=4m|mtu=8192' \
  --channels acks,orders,balances,control
```

## Binaries

Both processes take their whole configuration from the environment. Every key is required and has no
default: a missing or malformed key exits 78 with every problem listed. The environment is strict: a variable
under the process's own prefix (`FWD_`, `BRIDGE_`; `GENESIS_` for ct-genesis) that the binary does not read, a
typo or a setting of another build, also exits 78, naming the variable. Neither takes a command-line argument:
any argument exits 64. Both offer GET `/health`, `/ready`
(503 names each failing condition) and `/metrics` (Prometheus); alert rules are in `app/forwarder/alerts.yml`
and `app/bridge/alerts.yml`.

Exit codes, both processes: 0 on SIGTERM/SIGINT; 70 process health (dead or stale media driver, wedged
client conductor, duty watchdog, escaped exception, storage starvation for 30 s); 75 a restartable refusal;
78 configuration or an observed refusal; 64 a command-line argument. Run them with `RestartPreventExitStatus=78` and
`RestartSec >= 2s`.

Egress is read exactly. A frame of a template the process acts on must carry the schema's version, the schema's
block length for that version, the schema's entry block in each group and nothing after its last group; anything
else is malformed and is never read (a dispatch or admission frame starts a resync, a book frame breaks the
ladder). A frame of another schema, or of a template the process neither reads nor lists as known, stops the
process with exit 78 and `F11_UNKNOWN_FRAME`. The line names the egress, the frame's ordinal on it, the session,
the leadership term and the cluster timestamp, and the frame's schema, template, version, block and length
(egress frames carry no log position). The templates each process receives but does not act on are listed by
id and checked to their exact shape too; one off its shape also stops with F11:

| Process | Egress | Known and not acted on |
|---|---|---|
| ct-forwarder | core | 12 `BalanceUpdate`, 22 `BalanceUpdateBatch`, 13 `SettlementApplied`, 24 `SettlementAppliedBatch`, 21 `SettleFault` (sent before the session's class mask applies), 112 `ConfigApplied`, 113 `OrderFault` (CONTROL), 110 `AdminAck` the registration did not take, 119 `ReferencePriceAck` (never sent to it) |
| ct-forwarder | ME | 23 `TradesBatch`, 24 `OrderStatusBatch`, 27 `OpenOrdersSnapshot` |
| ct-bridge | core | 12 `BalanceUpdate`, 22 `BalanceUpdateBatch` (before the class mask applies), 21 `SettleFault`, 24 `SettlementAppliedBatch` (SETTLEMENTS), 109 `AdmissionState` (the reply to its registration), 119 `ReferencePriceAck`, 120 `StartCheckState` (never sent to it) |

The version check is exact as well: a frame of the money schema (core) or the order schema (ME) at any other
version stops the process (exit 78: F9_MONEY_VERSION / F9_ME_VERSION in ct-forwarder, F10_WRONG_CORE_VERSION in
ct-bridge); a version above the one the binary was built with is refused the same way and never answered in.

What the binaries send names, in its header, the version the engine itself writes: the version of the last frame
received on that connection, 14 until the first one arrives and again after a reconnect. The core link and the ME
link are separate. `RegisterSession` and everything `ct-genesis` sends always name 14.

There is no mixed-version window: a money-schema or order-schema version bump is a coordinated
roll. Install ct-forwarder and ct-bridge built at the new pin first; they refuse the engines' old-version frames
and stay stopped (78, no restart) while the engines roll; start them again once the engines run the new version.
Rolling an engine first stops the old ct binaries the same way, with the new frames already flowing. The pinned schemas are also checked in CI (`adapters.sbe_schema_coverage`): every template in them is either
read, known-ignored or listed as never sent to that process with the reason, so a new engine template fails the
cluster-tools build, not production.

A release build never carries a test seam: configure refuses (`cmake/ReleaseGuard.cmake`) when a shipped binary
or an installed library reaches anything compiled with `CT_TEST_SEAMS` or a negative-control or test-corruption
preset: through any link (a generator expression included), object library, compile definition or option (target,
source file or directory) or `CMAKE_C/CXX_FLAGS` of any configuration. It runs at the end of the top-level directory.

Driver modes: `external` uses the host `aeronmd` (production); `embedded` starts a driver in the process
(dev and demo only).

Idle modes (`FWD_IDLE_MODE`, `BRIDGE_IDLE_MODE`; the same words as the engines' `TRANSPORT_IDLE_MODE`):
`busy_spin` never yields or sleeps; `backoff` (the default) is each process's own policy; `sleep` parks 1 ms after
an iteration without work. In `embedded` mode the driver follows the same mode on every agent: `busy_spin` is
Aeron's `spin`, `sleep` is `sleep-ns` with `1ms`, `backoff` leaves Aeron's default `backoff`. An external driver
takes it from `driver-idle-<mode>.properties` (below).

### ct-forwarder

One resumable FORWARDER session on the core and one on the ME. Every pending core `MeDispatch` becomes the
ME's `DurableOrderCommand` 9 or `ReleaseCommandIds` 10 with the values the core minted, the time limit of an immediate
order (`executeBeforeUs`) included: only the ME judges it. A dispatch the ME
would drop unjournaled travels as the INVALID carrier, so only the ME ends an order. It resyncs from the core
(`RequestPendingDispatch`, plus a head probe every 10 s) after anything that may have lost a frame:
registration, a new leader on either cluster, a gap, an admission change, or an overflow.
Without a usable command session at the ME for 6 s (an ME leader change takes less than 3 s) it ends its core session, and
registers again once it has one: a registered forwarder tells the core that orders reach the ME. Five seconds without
a registered forwarder or without a registered bridge, the core closes order entry (gate reason `NO_MATCHING`), and
opens it again by itself when both are registered. So it closes about 11 s after the whole match engine is stopped, and
about 17 s after it is killed: the forwarder then needs about 5 s more to see that nobody is there.
Before the first command to an ME session or a new ME leader it asks the core how far it has read the ME's journal
(`QueryFeedPosition`) and then the ME for its journal head (`RequestJournalHead`). While the head is below the core's
number, Match is older than Core: no command, release or tick is sent, the 6 s above run as if there were no ME, and both
are asked again every second. While the core has a start check open the forwarder stays registered and goes on reporting
the head. `forwarder_match_older` and the alert `ForwarderMatchOlderThanCore` show it; putting the newer Match disks
back ends it without another step.
A core leader change asks nothing again, unless the core's start check names Match as older (`StartCheckState`): a core
that came back with newer disks can have read more than was compared.

Release notes for this rule:

- Restore no Match member from older disks before the last copy of the forwarder runs a release with this rule. During a
  rolling update a copy without it still sends to an older Match.
- The rule protects only together with the bridge's half, that no record of a journal Match has lost reaches the core. A
  bridge that was behind at the loss and reads an old recording moves the core on past the point that was compared.
- `ct-genesis` waits for a forwarder and a bridge before `core_genesis`, so whatever runs its phases starts both before
  that phase, not after `activate`.

It also answers the ME's part of the core's start check, which keeps order entry closed after a leader change:
while `StartCheckState` shows an open check, it asks the ME for its journal head (`RequestJournalHead`) and
reports the answer to the core (`StartCheckReport`), every second. Only an answer to a question asked for the
newest check is reported. A check open for over 5 s is logged once; `forwarder_start_check_open` shows it.
Operators can request a manual resync with `SIGHUP`. Nothing is written to disk. A restart is a cold start.

```bash
env FWD_DRIVER_MODE=external AERON_DIR=/dev/shm/aeron FWD_DRIVER_TIMEOUT_MS=5000 FWD_INSTANCE_ID=1 \
    FWD_CORE_INGRESS=0=10.0.0.1:9002,1=10.0.0.2:9002,2=10.0.0.3:9002 \
    FWD_CORE_RESPONSE_CHANNEL='aeron:udp?endpoint=10.0.0.9:0' CORE_AUTH_CREDENTIAL=6:FORWARDER:<64 hex> \
    FWD_ME_INGRESS=0=10.0.1.1:9002,1=10.0.1.2:9002,2=10.0.1.3:9002 \
    FWD_ME_RESPONSE_CHANNEL='aeron:udp?endpoint=10.0.0.9:0' ME_AUTH_CREDENTIAL=7:FORWARDER:<64 hex> \
    FWD_INGRESS_CHANNEL='aeron:udp?term-length=4m|mtu=8192' FWD_HTTP_BIND=127.0.0.1:9600 \
    ct-forwarder
```

| Variable | Rule |
|---|---|
| `FWD_DRIVER_MODE` | `external` or `embedded` |
| `AERON_DIR` | `external` only: an existing directory, the host driver's |
| `FWD_DRIVER_DIR` | `embedded` only: an absolute, existing, writable directory; the driver runs in `<dir>/ct-forwarder-<FWD_INSTANCE_ID>` under a lock file, so a second instance with the same id exits 78; a live driver in the dir exits 78; a stale dir is reclaimed |
| `FWD_DRIVER_TIMEOUT_MS` | 3000..60000: start-up connect wait, driver liveness check and conductor heartbeat threshold |
| `FWD_INSTANCE_ID` | 1..INT64_MAX: the identity on both cluster sessions; keep it fixed per forwarder |
| `FWD_MARKET_COUNT` | Set to the number of markets in the catalog, 1..64. Defaults to 5. |
| `FWD_IDLE_MODE` | optional: `busy_spin`, `backoff` (unset: spin 100, yield 100, park 100 us) or `sleep` (park 1 ms); the duty thread and the embedded driver follow it; any other value exits 78; `forwarder_idle_mode` shows it |
| `FWD_CORE_INGRESS`, `FWD_ME_INGRESS` | `id=host:port,...` of each cluster's members |
| `FWD_CORE_RESPONSE_CHANNEL`, `FWD_ME_RESPONSE_CHANNEL` | `aeron:udp?endpoint=host:port` (port 0 = driver-assigned), never `0.0.0.0`; two equal fixed ports exit 78 |
| `CORE_AUTH_CREDENTIAL`, `ME_AUTH_CREDENTIAL` | `keyId:FORWARDER:secretHex` |
| `FWD_INGRESS_CHANNEL` | the base ingress channel of both clusters |
| `FWD_HTTP_BIND` | `127.0.0.1:port` for the local agent; `localhost` resolves to the same fixed address, another host and port 0 are refused |

`embedded` needs `FWD_DRIVER_DIR` on a tmpfs of at least 64 MB per forwarder (measured: 49.3 MB used at the
peak of a load with both clusters' 4m ingress terms). Below that the forwarder reports `storage_starved`
on `/ready` and exits 70 after 30 s.

Market ticks: per market a top-20 ladder (`LADDER_LEVELS`) is stitched from the ME's `BookSnapshot` 22 and
`BookDelta` 25. A ladder that cannot prove it equals the ME's book is BROKEN and emits nothing until the next
snapshot. Ticks are offered on the core session, stamped with the bound ME epoch. A broken or stale book
clears `forwarder_ticks_ready` and alerts, but it is not a `/ready` condition, so a market-data defect never
stops order dispatch.

### ct-bridge

One resumable BRIDGE session on the core and one ME journal archive attached at a time (the configured
archives in failover order). Every journal record is fed to the core exactly once and in order (money schema
v14 templates 61 to 64, 67 and 68; trades batched up to 64 per 62), or the bridge halts with a FeedHalt. The
core's `lastAppliedJournalSeq` is the only cursor; nothing is written to disk.

```bash
env BRIDGE_DRIVER_MODE=external AERON_DIR=/dev/shm/aeron BRIDGE_DRIVER_TIMEOUT_MS=5000 \
    BRIDGE_ME_JOURNAL_ARCHIVES=10.0.1.1:9010,10.0.1.2:9110,10.0.1.3:9210 BRIDGE_JOURNAL_CONTROL_STREAM=4010 \
    BRIDGE_JOURNAL_STREAM=4001 BRIDGE_JOURNAL_CHANNEL=aeron:ipc BRIDGE_REPLAY_STREAM=9101 BRIDGE_JOURNAL_MTU=1408 \
    BRIDGE_LOCAL_HOST=10.0.0.9 BRIDGE_CORE_CLUSTER_ADDRESSES=10.0.0.1,10.0.0.2,10.0.0.3 BRIDGE_CORE_PORT_BASE=9000 \
    CLUSTER_PORT_STRIDE=100 BRIDGE_CORE_EGRESS_ENDPOINT=10.0.0.9:0 CORE_AUTH_CREDENTIAL=3:BRIDGE:<64 hex> \
    ME_JOURNAL_READER_CREDENTIAL=11:GATEWAY:<64 hex> BRIDGE_INSTANCE_ID=1 BRIDGE_HTTP_BIND=127.0.0.1:9600 ct-bridge
```

| Variable | Rule |
|---|---|
| `BRIDGE_DRIVER_MODE` | `external` or `embedded` |
| `AERON_DIR` | `external` only: the host driver's directory |
| `BRIDGE_DRIVER_DIR` | `embedded` only: a writable directory; the driver runs in `<dir>/ct-bridge-<BRIDGE_INSTANCE_ID>` under a lock file |
| `BRIDGE_DRIVER_TIMEOUT_MS` | 3000..60000 |
| `BRIDGE_IDLE_MODE` | optional: `busy_spin`, `backoff` (unset: yield 10, park 1 ms) or `sleep` (park 1 ms, no yield); the duty thread and the embedded driver follow it; any other value exits 78; `bridge_idle_mode` shows it |
| `BRIDGE_ME_JOURNAL_ARCHIVES` | `host:port` list in failover order |
| `BRIDGE_JOURNAL_CONTROL_STREAM`, `BRIDGE_JOURNAL_STREAM`, `BRIDGE_JOURNAL_CHANNEL`, `BRIDGE_REPLAY_STREAM` | the ME archive's streams and channel |
| `BRIDGE_JOURNAL_MTU` | multiple of 32, 1144..65504; must match the recording |
| `BRIDGE_LOCAL_HOST` | this host's address for replays (loopback only with loopback archives) |
| `BRIDGE_CORE_CLUSTER_ADDRESSES`, `BRIDGE_CORE_PORT_BASE`, `CLUSTER_PORT_STRIDE` | core member hosts (1..16); ingress port is `base + i * stride + 2` |
| `BRIDGE_CORE_EGRESS_ENDPOINT` | `host:port` (port 0 = driver-assigned), never `0.0.0.0` |
| `CORE_AUTH_CREDENTIAL` | `keyId:BRIDGE:secretHex` |
| `ME_JOURNAL_READER_CREDENTIAL` | `keyId:GATEWAY:secretHex`, required, no default: a `GATEWAY` key of the ME members' `ME_AUTH_KEYS` that each member names in `SETTLEMENT_JOURNAL_READER_KEY_IDS`. Every source presents it at archive connect; unset, malformed or another class exits 78 (the message names the key id, never the secret) |
| `BRIDGE_INSTANCE_ID` | 1..INT64_MAX |
| `BRIDGE_HTTP_BIND` | `127.0.0.1:port` for the local agent. `localhost` resolves to the same fixed address. |
| `BRIDGE_HALT_ON_GAP` | refused if present (the core enforces density) |

`embedded` needs `BRIDGE_DRIVER_DIR` on a tmpfs of at least 256 MB (smallest passing size of the
`tmpfs-min` drill with a 64m-term journal). In `external` mode the host driver's directory must hold the
replay image (3 x the ME journal term) plus the 4m ingress and egress terms.

Halts, from `/health` and `/ready`:

1. `GAP`: the bridge re-scans every 60 s and resumes by itself when a source delivers the next record.
2. `SOURCE_SCHEMA`: read `bridge_source_bad_total` and the per-source verdict log, fix the source, restart.
3. `EPOCH_MISMATCH`: the bridge stays parked until the core is re-genesised.
4. `CORE_REFUSED`: check every source at `bridge_core_cursor + 1` with `ct-journal-tail`, then restart.
5. `CORE_BEHIND`: the core lost a part of its log that its match engine or its money database still has. Only the core
   sets and clears this halt. The bridge offers nothing, sends no FeedHalt, stays up and asks the core every 5 s; a
   restart does not help. Recover the core; the bridge resumes by itself when the core reports the feed free.
6. `bridge_source_refused{reason="mtu"} == 1`: fix the recording MTU or `BRIDGE_JOURNAL_MTU`, then restart.

ME journal archive access. Each ME member's settlement journal archive authenticates every control session: a remote
reader sends a hello with the class and key id of a `GATEWAY` key named in that member's `SETTLEMENT_JOURNAL_READER_KEY_IDS` and answers the archive's challenge with HMAC-SHA256, so the secret is not sent; any
other key, class or secret is rejected at connect, and the source faults and retries every second (the archive's
answer is in the source fault's detail). A reader may list, query and replay; it may not stop a replay, so the
bridge never sends `StopReplay`: closing its replay subscription ends the replay on the archive. The archive frees
that replay's slot once it sees the subscriber gone (its replay connect timeout, about 5 s), not at once, so a
credentialed source backs off at least 5 s (`READER_RECONNECT_BACKOFF`) before it reconnects after a fault: at most
one orphan replay per source is left, never a pile toward the archive's `maxConcurrentReplays` (20 by default).
Only the image of the source's own replay (session id = the replay session id, as int32) is polled and observed;
another image on the reused ephemeral replay port is ignored. The credential bytes are wiped (`explicit_bzero`)
after each connect request is sent and when the source is destroyed.

### ct-journal-tail

Reads ME journal records from the configured archives and prints them. It writes nothing and contacts no core.

```bash
ME_JOURNAL_READER_CREDENTIAL=11:GATEWAY:<64 hex> \
ct-journal-tail --aeron-dir /dev/shm/aeron --archive 10.0.0.1:9010 --control-stream 4010 \
    --journal-stream 4001 --channel aeron:ipc --replay-stream 9101 --local-host 10.0.0.9 \
    --journal-mtu 1408 --from-seq 1234 --to-seq 1234 --hex
```

`--profile me|core-order` picks the journal (default `me`); a core order journal frame prints `log=` for the core log position.
With `--profile me` the tail presents `ME_JOURNAL_READER_CREDENTIAL` (`keyId:GATEWAY:secretHex`, as for ct-bridge;
environment only, never a flag) and exits 78 when it is unset, malformed or of another class; with `--profile core-order`
the variable is not read and no credential is presented. Each admitted frame prints as `FRAME seq=... template=... epoch=...`; a refused frame prints as
`REFUSED <reason> ...` and the tail continues. `--cursor C --epoch E` seeds the resume memo. Exit 0 after
`--to-seq`, 75 on `--timeout-ms`, 78 on a usage error, 70 on a fatal error.

### ct-genesis

The genesis of an empty ME and core pair from one input file (`app/genesis/genesis.example.json`), one phase
per invocation, so the operator (or the console) starts processes between the phases:

```bash
ct-genesis <verb> genesis.json
```

Use `ct-genesis validate genesis.json` to check the complete file offline. This reads no cluster
settings or credentials and starts no driver. It exits 0 for a valid plan or 78 for invalid input.

The top-level `"catalogVersion": 1` is required, as in
[the catalog example](app/genesis/genesis.catalog.example.json). The genesis records core behaviour 5, the only one
the core supports. One ME serves the entire catalog. The money feed
has one epoch and one cursor, so the plan cannot split markets between MEs.

* Give 2..64 assets consecutive IDs starting at 0. Codes are unique uppercase ASCII letters and
  digits, 1..8 characters, with scale 8.
* Give 1..64 markets consecutive IDs starting at 1. Each symbol must equal `BASE-QUOTE`, unique
  and at most 16 characters. Use two distinct declared assets and a positive lot. All prices and
  quantities use integer units at scale 8. Use the same market IDs and ladders in both sections.
  The minimum and maximum must be positive tick multiples with minimum below maximum and at most
  2,147,483,647 price levels per ladder.
* Supply every risk row and every limit. The funding table is required. An explicit `"funding": []`
  makes `fund` a read-only check after risk and limits. It requires no TOOL credential and refuses
  unexpected balances, holds or orders.
* Each core member must expose `riskSha256` on `/health`. Before configuration it reports `none`.
  After `configure_risk`, the tool compares the full risk table on every member with the plan,
  including the collar, order rates, open orders, position limit and market-buy slippage absent
  from the config report. This check continues while the activated gate is held.
* Set `FWD_MARKET_COUNT` to the market count on each forwarder. Configure the market-data gateway
  to expect the same IDs.

| Verb | Sends | Done when the clusters show |
|---|---|---|
| `me_genesis` | ME `EngineConfig` FRESH (ADMIN): behaviour 2, `maxWireVersion` 14 | the ME epoch equals the input's `genesisId` |
| `arm_money_journal` | `SetMoneyJournal` on (ADMIN) | the feed report says the journal is armed |
| `core_genesis` | `CoreConfig` 1 at behaviour 5 (ADOPTed directly on the virgin ledger, wire ceiling 14), then, with `"gate": "OPEN_AT_GENESIS"`, the ADMIN OPEN of the global gate, retried until a bridge's bind of the ME epoch is in the log | config 1, behaviour 5, the input's `genesisId`, gate OPEN with a forwarder and a bridge registered (with `"gate": "HELD_FOR_GO_LIVE"`: gate SUSPENDED for GENESIS) |
| `configure_risk` | a `RiskConfigSet` per input row, then `CoreLimitsSet` (the input's `limits` block: required, every key) | every risk row and the limits record equal to the input |
| `fund` | the TOOL deposits | the balances equal the funding table, no hold |
| `verify_funded` | nothing (a check) | the funded balances, no hold, no order, the journal armed, the gate OPEN (or held) |
| `activate` | nothing to the clusters: the activation record file, written from replicated state | the genesis record (config 1, behaviour 5) and a record naming this `genesisId` |
| `status` | nothing | prints every phase, the last complete one and the next, the gate's reasons and the input's gate mode |
| `verify` | nothing | exit 0 only for a complete genesis: every phase, behaviour 5, the request cap, the gate OPEN (or held), the record |
| `open_gate` | the ADMIN OPEN of the global gate, repeated only while the core refuses it, for an input with `"gate": "HELD_FOR_GO_LIVE"` | the gate reads OPEN after it |

The input's required `"gate"` key says who opens the core's global order-entry gate. `"OPEN_AT_GENESIS"`:
`core_genesis` opens it, and the pair trades once the gateway set runs. `"HELD_FOR_GO_LIVE"`: nothing in the
genesis opens it (orders are refused, deposits, withdrawals and queries flow), and `open_gate` sends the one ADMIN
OPEN later, at a go-live. `open_gate` runs only on a complete genesis of a held input (else exit 3, nothing sent);
it reads the gate first and sends nothing when it is already OPEN (exit 0) or when any reason other than GENESIS and
NO_MATCHING holds it (exit 3); after the OPEN it reads the gate back and prints both readings
(`open_gate: before <gate>, after <gate>`); a refused OPEN, an OPEN not answered, or an answer without the gate
reading OPEN is exit 1 (a refusal keeps the core's reason, an AdminAck or an OrderReject), and a rerun reads the
gate first, so it never opens twice. A refusal for another reason names the reason bits (`SUSPENDED (reasons
0x30: ME_CAPACITY, GENESIS)`). The activation record names the input's gate mode, and `status` prints it; `verify`
and `open_gate` refuse an input whose mode is not the one the genesis ran with (a record written before the key is
read as `OPEN_AT_GENESIS`). A held `core_genesis` judged with an `OPEN_AT_GENESIS` input reads PARTIAL, like an open
one killed between its CoreConfig and its OPEN: no verb continues from it, so a recomposed input never opens a held
gate.

The order between the phases: `me_genesis`, `arm_money_journal`, start the money projector, the bridges and the
forwarders, `core_genesis`, `configure_risk`, `fund`, `verify_funded`, `activate`, then the gateway set.

The core opens its order entry only with a forwarder and a bridge registered. From 5 s after `core_genesis` on, a
missing one closes the gate with NO_MATCHING (reason bit 0x2000) and an ADMIN OPEN is refused with reason 50; once both
are registered the core lifts that reason by itself. So `core_genesis` (before it sends anything), `activate` and
`open_gate` wait until every core member's `/metrics` shows a FORWARDER and a BRIDGE session (`core_sessions`), and name
what is missing: `ct-genesis: <verb>: waiting for FORWARDER to register with the core (up to 60000 ms)`. The limit is
`GENESIS_SERVICES_TIMEOUT_MS`; when it ends before anything was sent the exit is 3
(`ct-genesis: <verb> refused: no FORWARDER registered with the core within 60000 ms ...`) and the same verb can be run
again, no wipe. The tool holds no cluster session while it waits, so a bridge or a forwarder on the same media driver
can connect. An OPEN refused with reason 50 is sent once more, after the core lifted the reason; when that does not
happen the exit is 1. The core also refuses the first OPEN with reason 41 until the bridge has bound the Match epoch in its
log, which takes some seconds after both are registered. `core_genesis` and `open_gate` repeat the OPEN for that, up to
`GENESIS_GATE_OPEN_RETRIES` times, and `open_gate` reads the gate again before each try; at the end of the tries the exit
is 1 and the same verb can be run again. An OPEN clears every reason, so none is sent again once another reason than GENESIS and NO_MATCHING
holds the gate: it is named and stays. `verify` does not wait: with one missing it is exit 1, NOT DONE. NO_MATCHING beside GENESIS is still
a held gate, and NO_MATCHING alone is a gate that was opened: both services can stop between two phases and the genesis
goes on from the next one.

Every online verb first reads the replicated state (never a log position): the ME epoch, the core's feed report,
config report and balance, hold and order snapshots. `me_genesis` runs only on an empty pair, else
`cluster is not empty: genesis refused`. Every other verb runs only when the state is the exact prefix of
the phases before it, else `genesis state is not a prefix of the plan: <detail>`. A genesis that stopped in
the middle of a phase is not a prefix: wipe both clusters and start again (before the gate OPEN nothing
outside the clusters has seen it). A stop between two phases is a prefix: run the next verb.

A genesis is run by members of a single build per cluster. Every phase verb, `verify_funded` and `open_gate` included, reads `/health` on the
node endpoint of every member of both clusters first (`GENESIS_CORE_NODE_ENDPOINTS`, `GENESIS_ME_NODE_ENDPOINTS`)
and refuses, before it sends anything, unless every member of each cluster answers 200 and names the same known
`build=`: `the members do not run one build: genesis refused: <every member and its build or problem>` (exit 3).

Every member must also be able to run what the genesis records: the core wire 14, behaviour 5 and snapshot layout
12, the ME wire 14 and behaviour 2. After ME genesis, each member's effective configuration
hash at `/metrics` must match the plan before the journal can be armed or subsequent phases run.
Genesis checks the recorded core catalog against the plan before opening the gate.

Settings (environment): `GENESIS_DRIVER_MODE` (`embedded` or `external`, required), `AERON_DIR` (external)
or `GENESIS_DRIVER_DIR` (embedded, with `GENESIS_INSTANCE_ID`, default 1), `GENESIS_CORE_INGRESS`,
`GENESIS_ME_INGRESS`, `GENESIS_CORE_NODE_ENDPOINTS`, `GENESIS_ME_NODE_ENDPOINTS` (`id=host:port,...`, the members
of the ingress lists), `GENESIS_RESPONSE_CHANNEL`, `GENESIS_CORE_ADMIN_CREDENTIAL`,
`GENESIS_CORE_TOOL_CREDENTIAL` (only for deposits during `fund`), `GENESIS_ME_ADMIN_CREDENTIAL`, `GENESIS_ACTIVATION_RECORD` (all
required); waits with defaults: `GENESIS_CONNECT_TIMEOUT_MS` 60000, `GENESIS_REPLY_TIMEOUT_MS` 30000,
`GENESIS_ME_EPOCH_TIMEOUT_MS` 30000, `GENESIS_JOURNAL_ARM_TIMEOUT_MS` 30000, `GENESIS_GATE_OPEN_RETRIES` 600,
`GENESIS_GATE_OPEN_RETRY_INTERVAL_MS` 100, `GENESIS_SERVICES_TIMEOUT_MS` 60000, `GENESIS_NODE_ENDPOINT_TIMEOUT_MS` 5000, `GENESIS_DRIVER_TIMEOUT_MS`
10000, `GENESIS_INGRESS_CHANNEL` `aeron:udp`. Any other `GENESIS_` variable is refused (78), naming it. Exit 0 done, 1 the phase did not complete (or `verify`: not done), 3 refused before anything
was sent, 64 usage, 78 configuration or input, 70 a fatal Aeron error.

## Aeron patches

The Aeron C tree is built from the pinned tarball plus the patches `dependencies.lock` lists under `aeron_patches`, each pinned by sha256. Configure applies them in order and refuses a patch that is missing, edited without a lock change, or no longer applies exactly. The applied list is printed (`Aeron patches:`) and compiled into `build_info::AERON_PATCHES`.

The list is empty for Aeron 1.54.3. The 1.53.1 C driver needed `0001-elicit-setup-keeps-pending-setup-on-send-failure.patch`: when the status message that asks a source for a setup frame failed to send (for example EPERM from a local firewall rule), the driver ignored that session until a restart. From 1.54.3 the driver registers the pending setup whatever the send returns and asks again after the pending-setup timeout, so the patch is gone. `aeron_driver.elicit_setup_retry` still runs on every Aeron build and fails a driver that loses the behaviour. `scripts/check-configure-gate.sh` proves the patch refusals on a probe patch it writes into a copy of the tree.

## Wire schema pins

`dependencies.lock` pins money-schema v14 (core), order-schema v14 and ME journal schema 4 v2 (match), and the
ME journal golden fixtures in `archive/tests/fixtures/mejournal` (match's `MeJournalFixtureDump` output at
`me_journal_fixture_source_commit`).

The core pins are content ids, never a commit: nothing in core has to stay on a branch or a tag for them to resolve.
- Money schema: `money_schema_blob` (`git hash-object core-common/src/main/resources/sbe/money-schema.xml`) and
  `money_schema_sha256`. The blob must have been on core main; it is read from main's history. Take a newer schema
  once it is merged to core main: set both ids from the file on main.
- Feed harness: `feed_harness_sha256` (the jar's bytes), `feed_harness_url` (its asset in core's `feed-harness`
  release, published only from core main commits) and `feed_harness_main_tree_id`, the core production code the jar
  carries: the sha256 of the sorted `<path> <blob id>` lines of every core `<module>/src/main/` file, recomputable
  from the jar's `core_commit` with `git ls-tree -r`. It covers core's `src/main` only (the production code the
  harness grades against); the harness's own test-scope code, its dependencies and its build are pinned by
  `feed_harness_sha256`. `cmake/VerifyFeedHarness.cmake` checks all three, that the jar was built from a clean tree
  and that its money schema sha256 is `money_schema_sha256`; CI also checks that the jar's `core_commit` is on core
  main (`scripts/check-harness-on-main.sh`). `feed_harness.pin_gate` proves the refusals.

A core change that does not touch `money-schema.xml` moves no pin here. To take a newer schema or harness, bump the
pins; the codec goldens then fail until `adapters/sbe/tests/golden/regen.sh` is re-run with a core jar that carries
the pinned money schema (checked by sha256) and a match jar built at `match_schema_ref` (checked by `Build-Sha`). A
harness bump's regen run rewrites `domain/bridge/tests/fixtures/e1/`, whose `SHA256SUMS` hash is
`me_journal_e1_fixtures_sha256sums_sha256`.

## Artifacts

Every package carries a `manifest.json` (contract 2) that `.github/scripts/package.py manifest` writes from the built
commit, never from a hand-kept list:

- `provides`: the interface versions the package serves, each read from the one line of code that defines it
  (`aeron-protocol` from `AERON_PROTOCOL_VERSION`, `genesis-input` from `GENESIS_INPUT_VERSION`, `genesis-activation`
  from the activation record's `ct-genesis-activation/<n>`), and `market-catalog` from the build record that the
  stripped `ct-genesis` and `ct-forwarder` on every architecture must carry (staging reads it; a package without it, or
  with a mixture of records or revisions, is refused).
- `requires`: the inclusive `[min, max]` range of each interface the package reads or speaks to, from
  `interfaces.json`. `package.manifest` holds each range equal to the decoders' versions in code and the
  `dependencies.lock` floors; package.py refuses an unknown interface name or a range with min above max.
- `moneySchemaSha256`: the sha256 of the money schema the build was made with (the lock's pin).
- `settings`: every environment variable `ct-forwarder`, `ct-bridge` and `ct-genesis` accept, read from their strict
  settings tables; each process's config test holds its table equal to the names its reader accepts.

`publish.yml` builds on arm64 Linux, runs the tests, and publishes `ct-forwarder`,
`ct-bridge`, `ct-genesis`, `aeronmd`, `libaeron_driver.so`, `libaeron.so`, the external media driver's `driver.properties`,
`driver-dev.properties`, `driver-prod.properties`, the idle overlays `driver-idle-busy_spin.properties`,
`driver-idle-backoff.properties` and `driver-idle-sleep.properties`, and a `manifest.json` with per-file sha256 under
the commit sha (or the tag). Every ELF file carries RUNPATH `$ORIGIN` (no absolute path), so the set runs from any one directory with no
`LD_LIBRARY_PATH` (`scripts/check-elf-runpath.py` refuses a set that would need one); run a driver as
`aeronmd driver.properties driver-<dev|prod>.properties [driver-idle-<mode>.properties]` (a later file wins: the
profile overlay sets the threading, the idle overlay the idle strategies; `deploy/bin/aeronmd-launch` adds it from
`AERON_DRIVER_IDLE_MODE`).

`driver.properties` is match's `deploy/media-driver/driver.properties` at the commit `dependencies.lock`
pins (`driver_properties_ref`), verified against `driver_properties_sha256` by
`scripts/stage-driver-properties.sh`; it is never copied into this repo. The two overlays live in
`deploy/media-driver/` and may set only the threading mode and idle strategies (dev: SHARED + backoff,
prod: DEDICATED + noop). The three idle overlays set only the idle strategy (and init args) of the conductor,
sender, receiver, shared and sharednetwork agents: `spin`, `backoff`, or `sleep-ns` with `1ms`. Take a newer
`driver.properties` by bumping the ref and sha256 in the lock.
`scripts/check-stage-driver-properties.sh` (ctest `driver_properties.stage_gate`) proves every refusal.

## License

Apache License 2.0, see [LICENSE](LICENSE).
