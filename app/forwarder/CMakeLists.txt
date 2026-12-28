# app/forwarder - ct-forwarder, the production forwarder.
#
# Every configuration (the WITH_AERON=OFF fast job included):
#   ct_forwarder_pure / _seamed  ForwarderConfig (strict env, the driver keys), MetricsRender, the app seams
#                              Links ct_app_common (the retired-settings table) and through it ct_runtime
#                              (HttpServer, Supervisor, LogRing, StatusBoardT: runtime/)
#   ct_forwarder_config_tests  ForwarderConfigTest + MetricsRenderTest + TcCaptureTest + DriverStartTest (+ the pure
#                              REDs, negative-controls-pure.txt; the repo README's ct-forwarder example is parsed)
#   ct_forwarder_main_tests    the watchdog, the 2 s join bound and the stop path against duty stubs
# WITH_AERON (CT_BUILD_MEDIA_DRIVER: the embedded mode links aeron_driver_static):
#   ct-forwarder               the published binary (publish.yml FILES + manifest)
#   ct_forwarder_app_tests     ForwarderAgent over two FakeTransports + the identity test
#   ct_forwarder_main_aeron_tests: startSequenceBothModes, the live-driver refusal, conductorStallExits70 (real
#                              drivers, the real binaries)
# CT_FORWARDER_TEST_BUILDS (never published; publish.yml refuses them):
#   ct_forwarder_nc_noresync / _nc_norelease / _nc_refuse  negative-control presets of 11.4
#   ct_forwarder_tc_corrupt                                 T1-G: a core defect simulated after decode
#   ct_forwarder_tc_conductorstall: SIGUSR2 parks the Aeron client conductor
#   ct_forwarder_tc_capture: every ME frame offered -> FWD_CAPTURE_DIR
#   ct_forwarder_tc_bookdrop: every 40th market-1 BookDelta dropped before the ladder
#
# The domain and app seam flavours are chosen by each final target (production or seamed), never by a library, so a
# binary holds exactly one copy of each.

set(CT_FORWARDER_PURE_SOURCES ForwarderConfig.cpp MetricsRender.cpp AppSeams.cpp)

add_library(ct_forwarder_pure STATIC ${CT_FORWARDER_PURE_SOURCES})
target_include_directories(ct_forwarder_pure PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}"
    "${PROJECT_SOURCE_DIR}/domain/forwarder/include")
target_link_libraries(ct_forwarder_pure PUBLIC ct_app_common ct_client_core ct_domain Threads::Threads)
target_compile_options(ct_forwarder_pure PRIVATE -Wall -Wextra)

# the seamed flavour: the test targets and the nc / tc builds only
add_library(ct_forwarder_pure_seamed STATIC ${CT_FORWARDER_PURE_SOURCES})
target_include_directories(ct_forwarder_pure_seamed PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}"
    "${PROJECT_SOURCE_DIR}/domain/forwarder/include")
target_compile_definitions(ct_forwarder_pure_seamed PUBLIC CT_TEST_SEAMS=1)
target_link_libraries(ct_forwarder_pure_seamed PUBLIC ct_app_common ct_client_core ct_domain Threads::Threads)
target_compile_options(ct_forwarder_pure_seamed PRIVATE -Wall -Wextra)

if(BUILD_TESTING)
    add_executable(ct_forwarder_config_tests
        tests/PureTestMain.cpp
        tests/ForwarderConfigTest.cpp
        tests/MetricsRenderTest.cpp
        tests/TcCaptureTest.cpp
        tests/DriverStartTest.cpp)
    target_link_libraries(ct_forwarder_config_tests PRIVATE ct_forwarder_pure_seamed ct_forwarder_domain)
    target_include_directories(ct_forwarder_config_tests PRIVATE "${PROJECT_SOURCE_DIR}/third_party")
    target_compile_definitions(ct_forwarder_config_tests PRIVATE
        CT_FORWARDER_GOLDEN_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/golden"
        CT_FORWARDER_ALERTS_FILE="${CMAKE_CURRENT_SOURCE_DIR}/alerts.yml"
        CT_REPO_README="${PROJECT_SOURCE_DIR}/README.md")
    target_compile_options(ct_forwarder_config_tests PRIVATE -Wall -Wextra)
    add_test(NAME forwarder.config COMMAND ct_forwarder_config_tests)
    add_test(NAME forwarder.config_negative_controls
        COMMAND bash "${PROJECT_SOURCE_DIR}/archive/tests/run-negative-controls.sh" "$<TARGET_FILE:ct_forwarder_config_tests>"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/negative-controls-pure.txt")
    set_tests_properties(forwarder.config_negative_controls PROPERTIES TIMEOUT 300)

    add_executable(ct_forwarder_main_tests tests/MainTest.cpp)
    target_link_libraries(ct_forwarder_main_tests PRIVATE ct_forwarder_pure ct_forwarder_domain)
    target_include_directories(ct_forwarder_main_tests PRIVATE "${PROJECT_SOURCE_DIR}/third_party")
    target_compile_options(ct_forwarder_main_tests PRIVATE -Wall -Wextra)
    add_test(NAME forwarder.main COMMAND ct_forwarder_main_tests)
    set_tests_properties(forwarder.main PROPERTIES TIMEOUT 120 RUN_SERIAL TRUE)
endif()

if(WITH_AERON)
    if(NOT CT_BUILD_MEDIA_DRIVER)
        message(FATAL_ERROR "ct-forwarder (WITH_AERON) needs CT_BUILD_MEDIA_DRIVER=ON: the embedded driver mode links aeron_driver_static")
    endif()
    # The embedded driver is the runtime library's (runtime/src/EmbeddedDriver.cpp): aeron_driver_static is linked first,
    # as in ct-bridge, so the client symbols resolve from it and nothing of aeron_static is pulled twice. The seam flavour
    # follows the domain flavour: a seamed domain means a test build, which takes the seamed app layer too.
    function(ct_forwarder_binary name domain)
        add_executable(${name} main.cpp ${CT_EMBEDDED_DRIVER_SOURCE})
        if(domain STREQUAL "ct_forwarder_domain")
            set(pure ct_forwarder_pure)
        else()
            set(pure ct_forwarder_pure_seamed)
        endif()
        target_link_libraries(${name} PRIVATE aeron_driver_static ${pure} ct_runtime_aeron ct_forwarder_codec ${domain}
            ct_client_aeron ct_sbe_codecs)
        target_compile_options(${name} PRIVATE -Wall -Wextra)
        target_compile_definitions(${name} PRIVATE CT_BUILD_SOURCE_SHA="${CT_SOURCE_SHA_EFFECTIVE}")
        if(DEFINED CT_FORWARDER_VERSION_STRING)
            target_compile_definitions(${name} PRIVATE CT_FORWARDER_VERSION="${CT_FORWARDER_VERSION_STRING}")
        endif()
    endfunction()
    ct_forwarder_binary(ct-forwarder ct_forwarder_domain)

    if(BUILD_TESTING)
        add_executable(ct_forwarder_app_tests tests/AppTestMain.cpp tests/ForwarderAgentTest.cpp tests/MatchOlderTest.cpp tests/ZeroAllocTest.cpp
            tests/IdentityTest.cpp tests/StorageStarvationTest.cpp)
        target_link_libraries(ct_forwarder_app_tests PRIVATE ct_forwarder_pure_seamed ct_forwarder_codec ct_forwarder_domain_seamed
            ct_client ct_sbe_codecs)
        target_include_directories(ct_forwarder_app_tests PRIVATE "${PROJECT_SOURCE_DIR}/third_party"
            "${PROJECT_SOURCE_DIR}/client/tests" "${PROJECT_SOURCE_DIR}/adapters/sbe/tests")
        target_compile_options(ct_forwarder_app_tests PRIVATE -Wall -Wextra)
        add_test(NAME forwarder.app COMMAND ct_forwarder_app_tests)

        add_test(NAME forwarder.app_negative_controls
            COMMAND bash "${PROJECT_SOURCE_DIR}/archive/tests/run-negative-controls.sh" "$<TARGET_FILE:ct_forwarder_app_tests>"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/negative-controls.txt")
        set_tests_properties(forwarder.app_negative_controls PROPERTIES TIMEOUT 900)

        # The ME market data stream and its ladder over a real media driver, with every allocation of the reader counted
        add_executable(ct_forwarder_market_data_aeron_tests tests/MarketDataAeronTest.cpp ${CT_EMBEDDED_DRIVER_SOURCE})
        target_link_libraries(ct_forwarder_market_data_aeron_tests PRIVATE aeron_driver_static ct_runtime_aeron
            ct_forwarder_codec ct_forwarder_domain_seamed ct_client_aeron ct_sbe_codecs)
        target_include_directories(ct_forwarder_market_data_aeron_tests PRIVATE "${PROJECT_SOURCE_DIR}/third_party")
        target_compile_options(ct_forwarder_market_data_aeron_tests PRIVATE -Wall -Wextra)
        target_link_options(ct_forwarder_market_data_aeron_tests PRIVATE
            "-Wl,--wrap=malloc,--wrap=calloc,--wrap=realloc")
        add_test(NAME forwarder.market_data_aeron COMMAND ct_forwarder_market_data_aeron_tests)
        # the same against the aeronmd binary, and the RED shape (a tag shared by two sessions)
        add_dependencies(ct_forwarder_market_data_aeron_tests aeronmd)
        add_test(NAME forwarder.market_data_aeronmd COMMAND ct_forwarder_market_data_aeron_tests)
        set_tests_properties(forwarder.market_data_aeronmd PROPERTIES ENVIRONMENT "CT_AERONMD=$<TARGET_FILE:aeronmd>")
        add_test(NAME forwarder.market_data_aeron_negative_controls
            COMMAND bash "${PROJECT_SOURCE_DIR}/archive/tests/run-negative-controls.sh"
                "$<TARGET_FILE:ct_forwarder_market_data_aeron_tests>"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/negative-controls-market-data-aeron.txt")
        set_tests_properties(forwarder.market_data_aeron forwarder.market_data_aeronmd
            forwarder.market_data_aeron_negative_controls PROPERTIES TIMEOUT 180 RUN_SERIAL TRUE)

        # The start sequence in both driver modes and the conductor stall, against the real binaries
        add_executable(ct_forwarder_main_aeron_tests tests/MainAeronTest.cpp ${CT_EMBEDDED_DRIVER_SOURCE})
        target_link_libraries(ct_forwarder_main_aeron_tests PRIVATE aeron_driver_static ct_forwarder_pure_seamed
            ct_runtime_aeron ct_client_aeron)
        target_include_directories(ct_forwarder_main_aeron_tests PRIVATE "${PROJECT_SOURCE_DIR}/third_party")
        target_compile_definitions(ct_forwarder_main_aeron_tests PRIVATE
            CT_FORWARDER_BINARY="$<TARGET_FILE:ct-forwarder>"
            CT_AERONMD_BINARY="$<TARGET_FILE:aeronmd>")
        add_dependencies(ct_forwarder_main_aeron_tests ct-forwarder aeronmd)
        if(CT_FORWARDER_TEST_BUILDS)
            target_compile_definitions(ct_forwarder_main_aeron_tests PRIVATE
                CT_FORWARDER_TC_CONDUCTORSTALL_BINARY="$<TARGET_FILE:ct_forwarder_tc_conductorstall>")
            add_dependencies(ct_forwarder_main_aeron_tests ct_forwarder_tc_conductorstall)
        endif()
        target_compile_options(ct_forwarder_main_aeron_tests PRIVATE -Wall -Wextra)
        # MainAeronTest.conductorStallExits70 spawns ct_forwarder_tc_conductorstall, a CT_FORWARDER_TEST_BUILDS binary. A build
        # without it (publish.yml: test builds never enter the publish tree) excludes that one case and its RED row, by
        # name (a configure STATUS line, a SKIP line of the runner); invoked without the binary, the case still FAILs.
        if(CT_FORWARDER_TEST_BUILDS)
            set(CT_FORWARDER_MAIN_AERON_ARGS "")
            set(CT_FORWARDER_MAIN_AERON_NC_EXCLUDE "")
        else()
            message(STATUS "forwarder.main_aeron: MainAeronTest.conductorStallExits70 excluded (CT_FORWARDER_TEST_BUILDS=OFF)")
            set(CT_FORWARDER_MAIN_AERON_ARGS "--test-case-exclude=MainAeronTest.conductorStallExits70")
            set(CT_FORWARDER_MAIN_AERON_NC_EXCLUDE "^MainAeronTest[.]conductorStallExits70[|]")
        endif()
        add_test(NAME forwarder.main_aeron COMMAND ct_forwarder_main_aeron_tests ${CT_FORWARDER_MAIN_AERON_ARGS})
        set_tests_properties(forwarder.main_aeron PROPERTIES TIMEOUT 300 RUN_SERIAL TRUE)
        add_test(NAME forwarder.main_aeron_negative_controls
            COMMAND bash "${PROJECT_SOURCE_DIR}/archive/tests/run-negative-controls.sh"
                "$<TARGET_FILE:ct_forwarder_main_aeron_tests>" "${CMAKE_CURRENT_SOURCE_DIR}/tests/negative-controls-main-aeron.txt"
                "." "${CT_FORWARDER_MAIN_AERON_NC_EXCLUDE}")
        set_tests_properties(forwarder.main_aeron_negative_controls PROPERTIES TIMEOUT 900 RUN_SERIAL TRUE)
    endif()

    # The integration run: 3 core + 3 ME + the bridge + 2 forwarders on this host, serial. Needs the match jar with the epoch
    # hello (a busy ME otherwise never shows a new session its epoch) and the negative-control binaries.
    set(CT_IT_FORWARDER_MATCH_JAR "" CACHE FILEPATH "match-cluster.jar with the ME epoch hello (the forwarder integration run)")
    if(CT_INTEGRATION_TESTS AND CT_FORWARDER_TEST_BUILDS AND WITH_BRIDGE AND EXISTS "${CT_IT_FORWARDER_MATCH_JAR}")
        add_test(NAME forwarder.integration
            COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/it/run-forwarder-it.sh" "${CMAKE_BINARY_DIR}" "${CT_IT_CORE_JAR}"
                "${CT_IT_FORWARDER_MATCH_JAR}")
        set_tests_properties(forwarder.integration PROPERTIES TIMEOUT 2400 RUN_SERIAL TRUE)
    endif()

    if(CT_FORWARDER_TEST_BUILDS)
        ct_forwarder_binary(ct_forwarder_nc_noresync ct_forwarder_domain_seamed)
        target_compile_definitions(ct_forwarder_nc_noresync PRIVATE CT_TEST_SEAMS=1 CT_FORWARDER_NC_PRESET="RESYNC_ALL_TRIGGERS")
        ct_forwarder_binary(ct_forwarder_nc_norelease ct_forwarder_domain_seamed)
        target_compile_definitions(ct_forwarder_nc_norelease PRIVATE CT_TEST_SEAMS=1 CT_FORWARDER_NC_PRESET="AGENT_RELEASE_RELAY")
        ct_forwarder_binary(ct_forwarder_nc_refuse ct_forwarder_domain_seamed)
        target_compile_definitions(ct_forwarder_nc_refuse PRIVATE CT_TEST_SEAMS=1 CT_FORWARDER_NC_PRESET="AGENT_SEND_INVALID")
        ct_forwarder_binary(ct_forwarder_tc_corrupt ct_forwarder_domain_seamed)
        target_compile_definitions(ct_forwarder_tc_corrupt PRIVATE CT_TEST_SEAMS=1 CT_FORWARDER_TC_CORRUPT=1)
        # The test capture for the T1-F re-send drill: fwdA writes every template 9 / 10 frame it offers to the ME to
        # FWD_CAPTURE_DIR/<n>.bin plus a sidecar line with its SHA-256 (TcCapture.h)
        ct_forwarder_binary(ct_forwarder_tc_capture ct_forwarder_domain_seamed)
        target_compile_definitions(ct_forwarder_tc_capture PRIVATE CT_TEST_SEAMS=1 CT_FORWARDER_TC_CAPTURE=1)
        # The T1-G negative control: nc_refuse needs corrupted input to refuse, so the T1-G RED runs the
        # refusal preset over the test corruption (never published: the publish guard refuses _nc_ and _tc_ names)
        ct_forwarder_binary(ct_forwarder_nc_refuse_tc ct_forwarder_domain_seamed)
        target_compile_definitions(ct_forwarder_nc_refuse_tc PRIVATE CT_TEST_SEAMS=1 CT_FORWARDER_NC_PRESET="AGENT_SEND_INVALID"
            CT_FORWARDER_TC_CORRUPT=1)
        # MainAeronTest.conductorStallExits70 (and its CONDUCTOR_WATCH_OFF RED through the env seam)
        ct_forwarder_binary(ct_forwarder_tc_conductorstall ct_forwarder_domain_seamed)
        target_compile_definitions(ct_forwarder_tc_conductorstall PRIVATE CT_TEST_SEAMS=1 CT_FORWARDER_TC_CONDUCTORSTALL=1)
        # Integration row TK-D: every 40th BookDelta of market 1 is dropped before the ladder (case B)
        ct_forwarder_binary(ct_forwarder_tc_bookdrop ct_forwarder_domain_seamed)
        target_compile_definitions(ct_forwarder_tc_bookdrop PRIVATE CT_TEST_SEAMS=1 CT_FORWARDER_TC_BOOKDROP=1)
        # The storage-starved-nc RED of run-forwarder-it.sh (storage starvation never ends the process)
        ct_forwarder_binary(ct_forwarder_nc_storagekeep ct_forwarder_domain_seamed)
        target_compile_definitions(ct_forwarder_nc_storagekeep PRIVATE CT_TEST_SEAMS=1
            CT_FORWARDER_NC_PRESET="STORAGE_STARVED_EXIT_OFF")
    endif()
endif()
