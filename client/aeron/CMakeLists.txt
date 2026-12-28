# client/aeron (WITH_AERON) - the ClusterClient template, the Aeron transport, fatal-error
# handling and the core session registrar, with their tests.

# Header-only state machine + registrar: needs the generated cluster and money codecs.
add_library(ct_client INTERFACE)
add_library(cluster_tools::client ALIAS ct_client)
set_target_properties(ct_client PROPERTIES EXPORT_NAME client)
# Keep release binaries independent of the host libcrypto shared library.
set(OPENSSL_USE_STATIC_LIBS TRUE)
find_package(OpenSSL REQUIRED COMPONENTS Crypto)
target_link_libraries(ct_client INTERFACE ct_client_core ct_sbe_codecs OpenSSL::Crypto)

# Aeron-linked part.
add_library(ct_client_aeron STATIC src/FatalErrors.cpp)
add_library(cluster_tools::client_aeron ALIAS ct_client_aeron)
set_target_properties(ct_client_aeron PROPERTIES EXPORT_NAME client_aeron)
target_include_directories(ct_client_aeron PUBLIC
    "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>" "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>")
target_link_libraries(ct_client_aeron PUBLIC ct_client aeron_client_wrapper aeron_static Threads::Threads)
target_link_libraries(ct_client_aeron PUBLIC ct_runtime) # FatalErrors.h holds its RepeatedErrorLog
target_compile_options(ct_client_aeron PRIVATE -Wall -Wextra)

if(BUILD_TESTING)
    set(ct_client_test_dir "${CMAKE_CURRENT_SOURCE_DIR}/../tests")

    add_executable(ct_client_tests "${ct_client_test_dir}/ClusterClientTest.cpp")
    target_link_libraries(ct_client_tests PRIVATE ct_client)
    target_include_directories(ct_client_tests PRIVATE "${PROJECT_SOURCE_DIR}/third_party" "${ct_client_test_dir}")
    target_compile_options(ct_client_tests PRIVATE -Wall -Wextra)
    add_test(NAME client.state_machine COMMAND ct_client_tests)

    add_executable(ct_market_data_stream_tests "${ct_client_test_dir}/MarketDataStreamTest.cpp")
    target_link_libraries(ct_market_data_stream_tests PRIVATE ct_client)
    target_include_directories(ct_market_data_stream_tests PRIVATE "${PROJECT_SOURCE_DIR}/third_party" "${ct_client_test_dir}")
    target_compile_definitions(ct_market_data_stream_tests PRIVATE CT_TEST_SEAMS=1)
    target_compile_options(ct_market_data_stream_tests PRIVATE -Wall -Wextra)
    add_test(NAME client.market_data_stream COMMAND ct_market_data_stream_tests)
    add_test(NAME client.market_data_stream_negative_controls
        COMMAND bash "${PROJECT_SOURCE_DIR}/archive/tests/run-negative-controls.sh"
            "$<TARGET_FILE:ct_market_data_stream_tests>" "${ct_client_test_dir}/negative-controls-market-data.txt")
    set_tests_properties(client.market_data_stream_negative_controls PROPERTIES TIMEOUT 300)

    add_executable(ct_registrar_tests "${ct_client_test_dir}/CoreSessionRegistrarTest.cpp")
    target_link_libraries(ct_registrar_tests PRIVATE ct_client)
    target_include_directories(ct_registrar_tests PRIVATE "${PROJECT_SOURCE_DIR}/third_party" "${ct_client_test_dir}")
    target_compile_options(ct_registrar_tests PRIVATE -Wall -Wextra)
    add_test(NAME client.core_registrar COMMAND ct_registrar_tests)

    add_executable(ct_fatal_tests tests/FatalErrorsTest.cpp)
    target_link_libraries(ct_fatal_tests PRIVATE ct_client_aeron)
    target_include_directories(ct_fatal_tests PRIVATE "${PROJECT_SOURCE_DIR}/third_party")
    add_test(NAME client.fatal_errors COMMAND ct_fatal_tests)
endif()

add_subdirectory(../it it)
