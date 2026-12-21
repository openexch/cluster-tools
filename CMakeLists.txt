cmake_minimum_required(VERSION 3.19)
project(cluster_tools LANGUAGES C CXX)

# C++20 for every runtime component (AGENTS.md); the domain-only build keeps the low
# cmake floor so the fast CI job runs on any runner, the Aeron build needs >= 3.30
# (Aeron 1.54.3's own floor) and checks it below.
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# The hexagon's build seam: domain + ports + the pure client parts (and their tests)
# always build, with no aeron checkout, no java, no generated code. Two opt-in layers sit on
# top: WITH_CODECS (Java only: SBE codegen for the money, order and ME-journal schemas, the
# EngineConfig codec and the codec goldens) and WITH_AERON (everything that links Aeron, which
# implies WITH_CODECS). Every pinned input of the opt-in layers is named in dependencies.lock
# and fetched + verified by scripts/fetch-deps.sh and scripts/fetch-schemas.sh.
option(WITH_CODECS "Generate the SBE codecs (needs java 21 + the pinned sbe-tool/agrona jars and the three wire schemas; no Aeron)" OFF)
option(WITH_AERON "Build the aeron adapter, the cluster client transport and the apps that need it (implies WITH_CODECS)" OFF)
# The C++ settlement bridge's archive side (archive/aeron, ct-journal-tail) on the Aeron C
# archive client built from the verified tarball. Requires WITH_AERON; pins the money and journal
# schemas by EXACT sha256 (cmake/VerifiedDependencies.cmake).
option(WITH_BRIDGE "Build the Aeron C archive client, the bridge archive adapter and ct-journal-tail (requires WITH_AERON)" OFF)
set(AERON_TARBALL "" CACHE FILEPATH
    "Aeron source tarball at the dependencies.lock version and sha256 (scripts/fetch-deps.sh) - required when WITH_AERON=ON; configure verifies and extracts it")
set(SBE_CLASSPATH "" CACHE STRING
    "sbe-tool + agrona jars at the dependencies.lock versions, ':'-separated (scripts/fetch-deps.sh) - required when WITH_CODECS=ON or WITH_AERON=ON")
set(MONEY_SCHEMA "" CACHE FILEPATH
    "core money-schema.xml (scripts/fetch-schemas.sh) - required when WITH_CODECS=ON or WITH_AERON=ON")
set(MATCH_SCHEMA "" CACHE FILEPATH
    "match order-schema.xml (scripts/fetch-schemas.sh) - required when WITH_CODECS=ON or WITH_AERON=ON")
set(ME_JOURNAL_SCHEMA "" CACHE FILEPATH
    "match me-journal-schema.xml, schemaId 4 (scripts/fetch-schemas.sh) - required when WITH_CODECS=ON or WITH_AERON=ON")
option(CT_BUILD_MEDIA_DRIVER "Build aeronmd from the verified Aeron tarball (integration tests and the published artifact need it)" ON)
option(CT_INTEGRATION_TESTS "Register the real-cluster integration test (java + CT_IT_CORE_JAR + CT_IT_MATCH_JAR, see client/it/run-it.sh)" OFF)
# The bridge's negative-control and test-corruption binaries (ct_bridge_nc_*, ct_bridge_negctl, ct_bridge_tc_*).
# Never published: publish.yml refuses them.
option(CT_BRIDGE_TEST_BUILDS "Build the never-published ct_bridge_nc_* / ct_bridge_negctl / ct_bridge_tc_* binaries (integration drills)" OFF)
# The forwarder's negative-control and test-corruption binaries (ct_forwarder_nc_*, ct_forwarder_tc_*).
# Never published: publish.yml refuses a binary list that names them.
# The session stub (ct_session_stub): one GATEWAY session on the exported client, a channel mask from the command line,
# commands from stdin and a poll throttle that leaves doWork() and keepalives running. Test-only: never installed,
# never published (publish.yml refuses it).
option(CT_SESSION_STUB "Build the never-published ct_session_stub (requires WITH_AERON; drill dry runs)" OFF)
option(CT_FORWARDER_TEST_BUILDS "Build the never-published ct_forwarder_nc_* / ct_forwarder_tc_* binaries (T1 negative controls)" OFF)
option(CT_GENESIS_TEST_BUILDS "Build the never-published ct_genesis_tc (the seams and the killed-genesis exit; genesis integration run)" OFF)

include(CTest)
include(GNUInstallDirs)

# Cache variables retired by the rename of the engine to core. A configure that still sets one was written for the
# old names: it is refused, naming the new name; the old name is never read (an empty value, the default an older
# build directory carries in its cache, is not a setting). scripts/check-configure-gate.sh pins the refusal.
foreach(_ct_retired IN ITEMS "CT_IT_ASSETS_JAR=CT_IT_CORE_JAR")
    string(REPLACE "=" ";" _ct_pair "${_ct_retired}")
    list(GET _ct_pair 0 _ct_old)
    list(GET _ct_pair 1 _ct_new)
    if(DEFINED ${_ct_old} AND NOT "${${_ct_old}}" STREQUAL "")
        message(FATAL_ERROR "the cache variable ${_ct_old} is retired; it is now ${_ct_new} "
            "(rename the setting; the old name is never read)")
    endif()
endforeach()

if(CT_SESSION_STUB AND NOT (WITH_AERON AND CT_BUILD_MEDIA_DRIVER))
    message(FATAL_ERROR "CT_SESSION_STUB=ON requires WITH_AERON=ON and CT_BUILD_MEDIA_DRIVER=ON (the stub runs in both driver modes)")
endif()
if(WITH_BRIDGE AND NOT WITH_AERON)
    message(FATAL_ERROR "WITH_BRIDGE=ON requires WITH_AERON=ON (the archive client links the verified Aeron tree)")
endif()

file(READ "${CMAKE_CURRENT_SOURCE_DIR}/dependencies.lock" CT_DEPENDENCY_LOCK)

# The ME journal golden fixtures are verified in every configuration (FixtureGuard):
# the pure archive tests read them in the WITH_AERON=OFF job too.
include(cmake/VerifyMeJournalFixtures.cmake)
ct_verify_me_journal_fixtures("${CMAKE_CURRENT_SOURCE_DIR}/archive/tests/fixtures/mejournal"
    "${CMAKE_CURRENT_SOURCE_DIR}/dependencies.lock")
file(GLOB CT_MEJOURNAL_FIXTURE_FILES "${CMAKE_CURRENT_SOURCE_DIR}/archive/tests/fixtures/mejournal/*")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${CT_MEJOURNAL_FIXTURE_FILES}) # an edited .bin re-runs the guard
# The E1 corpus written by the harness (domain/bridge/tests/fixtures/e1) is verified in every
# configuration too: the pure bridge tests read it in the WITH_AERON=OFF job.
include(cmake/VerifyE1Fixtures.cmake)
ct_verify_e1_fixtures("${CMAKE_CURRENT_SOURCE_DIR}/domain/bridge/tests/fixtures/e1"
    "${CMAKE_CURRENT_SOURCE_DIR}/dependencies.lock")
file(GLOB_RECURSE CT_E1_FIXTURE_FILES "${CMAKE_CURRENT_SOURCE_DIR}/domain/bridge/tests/fixtures/e1/*")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${CT_E1_FIXTURE_FILES})

# The binaries' source_sha, rendered as /health.build by ct-forwarder and ct-bridge. Named by -DCT_BUILD_SOURCE_SHA,
# else the git HEAD of this tree at configure time (re-configure after a commit), else "unknown". Never guessed: a malformed
# explicit value is an error (strict mode).
set(CT_BUILD_SOURCE_SHA "" CACHE STRING "40-hex commit of this tree compiled into ct-forwarder/ct-bridge (/health.build); empty = git HEAD at configure")
if(CT_BUILD_SOURCE_SHA STREQUAL "")
    find_package(Git QUIET)
    if(GIT_FOUND)
        execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${CMAKE_CURRENT_SOURCE_DIR}" rev-parse HEAD
            OUTPUT_VARIABLE CT_GIT_HEAD OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET RESULT_VARIABLE CT_GIT_RC)
    endif()
    if(DEFINED CT_GIT_RC AND CT_GIT_RC EQUAL 0)
        set(CT_SOURCE_SHA_EFFECTIVE "${CT_GIT_HEAD}")
    else()
        set(CT_SOURCE_SHA_EFFECTIVE "unknown")
    endif()
else()
    set(CT_SOURCE_SHA_EFFECTIVE "${CT_BUILD_SOURCE_SHA}")
endif()
if(NOT CT_SOURCE_SHA_EFFECTIVE MATCHES "^([0-9a-f]+|unknown)$")
    message(FATAL_ERROR "CT_BUILD_SOURCE_SHA '${CT_SOURCE_SHA_EFFECTIVE}' is neither lowercase hex nor 'unknown'")
endif()
message(STATUS "source_sha (/health.build): ${CT_SOURCE_SHA_EFFECTIVE}")

add_subdirectory(domain)
add_subdirectory(domain/forwarder) # The forwarder's pure core (every configuration)
add_subdirectory(ports)
add_subdirectory(client)          # the pure parts build everywhere; the transport parts need WITH_AERON
add_subdirectory(archive)         # pure archive core everywhere; archive/aeron with WITH_BRIDGE
add_subdirectory(domain/bridge)   # The bridge domain (pure, every configuration; needs ct_archive_core)

# The external media driver's properties ship in the artifact set (publish.yml): driver.properties
# at the lock's pin, sha256-verified, and the deploy/media-driver overlays, key-checked. The gate's
# refusals are proven in every configuration (bash, git and python3 only).
if(BUILD_TESTING)
    add_test(NAME driver_properties.stage_gate
        COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/scripts/check-stage-driver-properties.sh")

    # The feed harness pin's refusals (cmake/VerifyFeedHarness.cmake: jar sha256, schema sha256s, main_tree_id, clean
    # build, missing entries; scripts/check-harness-on-main.sh: a branch commit) on fake jars and a fake core
    # repository. Every configuration (bash, git, python3 and cmake only).
    add_test(NAME feed_harness.pin_gate
        COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/scripts/check-feed-harness-guard.sh" "${CMAKE_COMMAND}")

    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    # The package manifest (contract 2): provides equal the code constants, interfaces.json agrees with the decoders'
    # floors and ceilings, settings are the processes' strict settings tables, and package.py's refusals. Every
    # configuration (python3 only).
    add_test(NAME package.manifest COMMAND Python3::Interpreter -I
        "${PROJECT_SOURCE_DIR}/.github/scripts/test_package.py")
    # One SBE schema id names one wire schema: sbe-schema-ids.txt lists every id in use (the same file in every
    # repo). The lock's schema ids, the hand-written id constants and, when given, the fetched schemas must
    # equal it; a new constant has to be mapped below. Every configuration (python3 only).
    set(_ct_sbe_ids_args
        --root "${CMAKE_CURRENT_SOURCE_DIR}" --owner cluster-tools
        --lock-key "dependencies.lock:money_schema_id=com.openexchange.core.infrastructure.generated"
        --lock-key "dependencies.lock:match_schema_id=com.match.infrastructure.generated"
        --lock-key "dependencies.lock:me_journal_schema_id=com.match.infrastructure.mejournal.generated"
        --constant "MONEY_SCHEMA_ID=com.openexchange.core.infrastructure.generated"
        --constant "MATCH_SCHEMA_ID=com.match.infrastructure.generated"
        --constant "JOURNAL_SCHEMA_ID=com.match.infrastructure.mejournal.generated"
        --constant "CORE_ORDER_JOURNAL_SCHEMA_ID=com.openexchange.core.infrastructure.orderjournal.generated")
    foreach(_schema IN ITEMS "${MONEY_SCHEMA}" "${MATCH_SCHEMA}" "${ME_JOURNAL_SCHEMA}")
        if(_schema)
            list(APPEND _ct_sbe_ids_args --copy "${_schema}")
        endif()
    endforeach()
    add_test(NAME sbe_schema_ids
        COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/scripts/check-sbe-schema-ids.py" ${_ct_sbe_ids_args})
    add_test(NAME sbe_schema_ids.negative_controls
        COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/scripts/check-sbe-schema-ids.py" --self-test)

    # Every shipped ELF finds its libraries through RUNPATH $ORIGIN alone (the host gives no LD_LIBRARY_PATH): the
    # checker's refusals (absolute or cwd-relative RUNPATH, DT_RPATH, no RUNPATH, a loaded library without one, a
    # library the set does not ship) on ELF files built here with the C compiler. Every configuration (python3,
    # readelf and cc only). media_driver.runpath below holds the real media driver to it, publish.yml the stripped set.
    add_test(NAME elf_runpath.negative_controls
        COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/scripts/check-elf-runpath.py" --self-test
            --cc "${CMAKE_C_COMPILER}")
endif()
find_package(Threads REQUIRED)

if(WITH_AERON)
    set(WITH_CODECS ON)
endif()

# A feed harness jar given to any build must carry the lock's money schema and the pinned core's
# production tree, and hash as the lock pins. It is MANDATORY under WITH_BRIDGE (the bridge's translation and
# real-core graders, take their expected bytes only from it); a WITH_CODECS build without it skips
# the differential and oracle tests (they are listed as not built in the configure log).
if(DEFINED CT_FEED_HARNESS_JAR AND NOT CT_FEED_HARNESS_JAR STREQUAL "")
    include(cmake/VerifyFeedHarness.cmake)
    ct_verify_feed_harness("${CT_FEED_HARNESS_JAR}" "${CMAKE_CURRENT_SOURCE_DIR}/dependencies.lock"
        "${CMAKE_CURRENT_BINARY_DIR}/ct-feed-harness-guard")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CT_FEED_HARNESS_JAR}")
    set(CT_HAVE_FEED_HARNESS ON)
elseif(WITH_BRIDGE)
    message(FATAL_ERROR "WITH_BRIDGE=ON: CT_FEED_HARNESS_JAR is required (the feed harness jar pinned by "
        "feed_harness_sha256; scripts/fetch-deps.sh <cache> --harness prints the argument)")
else()
    set(CT_HAVE_FEED_HARNESS OFF)
endif()

if(WITH_CODECS)
    include(cmake/VerifiedDependencies.cmake)
    add_subdirectory(adapters/sbe)
endif()

if(WITH_AERON)
    add_subdirectory(client/aeron)
endif()
add_subdirectory(runtime)       # The process machinery of a C++ cluster process (pure; ConductorWatch and the embedded driver with WITH_AERON)
add_subdirectory(app/common)    # What ct-forwarder and ct-bridge share beyond the runtime (the retired-settings table)
add_subdirectory(app/forwarder) # Pure parts everywhere, ct-forwarder and its agent tests with WITH_AERON

if(WITH_BRIDGE)
    include(cmake/AeronArchive.cmake)
    add_subdirectory(archive/aeron)
    add_subdirectory(app/journal-tail)
endif()
add_subdirectory(app/bridge) # ct_bridge_pure everywhere; ct-bridge and its app tests with WITH_AERON AND WITH_BRIDGE
add_subdirectory(app/genesis) # ct_genesis_pure everywhere; the runner WITH_CODECS; ct-genesis WITH_AERON

# The installed package another repository links (cmake/Package.cmake): the client library and the runtime, by
# component; and the session stub, a test-only program on the exported client (never installed or published).
include(cmake/Package.cmake)
# The test-only switches (CT_TEST_SEAMS, CT_*_NC_*, CT_*_TC_*) never reach a release target: the published binaries,
# the production tools and every installed package library, with everything they reach (cmake/ReleaseGuard.cmake;
# the walk runs deferred, at the end of this directory, so links added below are seen too).
include(cmake/ReleaseGuard.cmake)
ct_release_guard(ct-forwarder ct-bridge ct-genesis ct-journal-tail ${CT_PACKAGE_TARGETS})
if(BUILD_TESTING)
    add_test(NAME release_guard.refuses
        COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/scripts/check-release-guard.sh" "${CMAKE_COMMAND}")
    if(TARGET ct-forwarder AND TARGET ct-bridge AND TARGET ct-genesis)
        add_test(NAME app.strict_start
            COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/scripts/check-strict-start.sh"
                "$<TARGET_FILE:ct-forwarder>" "$<TARGET_FILE:ct-bridge>" "$<TARGET_FILE:ct-genesis>")
    endif()
endif()
if(WITH_AERON AND CT_BUILD_MEDIA_DRIVER AND BUILD_TESTING)
    add_subdirectory(tests/aeron-driver) # The Aeron C media driver as built here: aeron_driver.elicit_setup_retry
    # The media driver as it ships (cmake/VerifiedDependencies.cmake builds the three files into one directory with
    # RUNPATH $ORIGIN): the checker passes on it, and aeronmd starts with nothing in its environment but AERON_DIR.
    add_test(NAME media_driver.runpath
        COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/scripts/check-elf-runpath.py"
            "$<TARGET_FILE:aeronmd>" "$<TARGET_FILE:aeron_driver>" "$<TARGET_FILE:aeron>")
    add_test(NAME media_driver.bare_start
        COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/scripts/check-bare-start.sh" "$<TARGET_FILE:aeronmd>")
    set_tests_properties(media_driver.bare_start PROPERTIES TIMEOUT 60)
endif()
if(BUILD_TESTING AND TARGET ct-forwarder AND TARGET ct-bridge AND TARGET ct-genesis)
    # The published tools carry no absolute RUNPATH either (they link Aeron statically and need only system libraries)
    add_test(NAME release_tools.runpath
        COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/scripts/check-elf-runpath.py"
            "$<TARGET_FILE:ct-forwarder>" "$<TARGET_FILE:ct-bridge>" "$<TARGET_FILE:ct-genesis>")
endif()
if(CT_SESSION_STUB)
    add_subdirectory(app/session-stub)
endif()
if(BUILD_TESTING)
    # A separate CMake project configures against the INSTALLED package and links it (tests/package-consumer).
    add_test(NAME package.consumer
        COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/tests/package-consumer/check-package.sh"
            "${CMAKE_COMMAND}" "${CMAKE_CURRENT_BINARY_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/package-consumer")
    set_tests_properties(package.consumer PROPERTIES TIMEOUT 900 RUN_SERIAL TRUE)
    # The archive follow library from the INSTALLED package (tests/package-archive-consumer); with an aeron-all jar
    # (CT_IT_AERON_ALL_JAR, WITH_BRIDGE) it also tails a core order journal from a real archive through the package.
    set(CT_PACKAGE_ARCHIVE_JAR "")
    if(WITH_BRIDGE AND CT_IT_AERON_ALL_JAR)
        set(CT_PACKAGE_ARCHIVE_JAR "${CT_IT_AERON_ALL_JAR}")
    endif()
    add_test(NAME package.archive_consumer
        COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/tests/package-archive-consumer/check-archive-package.sh"
            "${CMAKE_COMMAND}" "${CMAKE_CURRENT_BINARY_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/package-archive-consumer"
            ${CT_PACKAGE_ARCHIVE_JAR})
    set_tests_properties(package.archive_consumer PROPERTIES TIMEOUT 900 RUN_SERIAL TRUE)
    # What a market data service links from the INSTALLED package (tests/package-marketdata-consumer): the forwarder
    # domain and codec, the ME journal record 1 decode and the stall verdicts. The codecs are WITH_AERON components.
    if(WITH_AERON)
        add_test(NAME package.marketdata_consumer
            COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/tests/package-marketdata-consumer/check-marketdata-package.sh"
                "${CMAKE_COMMAND}" "${CMAKE_CURRENT_BINARY_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/package-marketdata-consumer")
        set_tests_properties(package.marketdata_consumer PROPERTIES TIMEOUT 900 RUN_SERIAL TRUE)
    endif()
endif()
