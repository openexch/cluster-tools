# tests/aeron-driver (WITH_AERON, CT_BUILD_MEDIA_DRIVER, BUILD_TESTING) - the Aeron C media driver as this repository
# builds it: the verified tarball plus the patches dependencies.lock names (aeron_patches;
# cmake/VerifiedDependencies.cmake applies them). The same aeron_driver_static archive is in aeronmd's libaeron_driver.so
# and in every embedded driver.
#
#   ct_aeron_driver_tests            linked against that driver archive -> aeron_driver.elicit_setup_retry,
#                                    aeron_driver.partial_send
#
# elicit_setup_retry was written for a fix this repository carried as a patch to the 1.53.1 C driver. From 1.54.3 the
# pristine tree passes. The test stays: a later Aeron that loses the behaviour fails it.
#
# partial_send needs the patches 0001 and 0002. Its RED control, partial_send_unpatched_control, is the same test with
# the patched files compiled from the pristine tarball and linked ahead of the archive.

add_executable(ct_aeron_driver_tests main.cpp ElicitSetupRetryTest.cpp PartialSendTest.cpp)
target_link_libraries(ct_aeron_driver_tests PRIVATE aeron_driver_static)
target_include_directories(ct_aeron_driver_tests PRIVATE "${PROJECT_SOURCE_DIR}/third_party")
target_compile_options(ct_aeron_driver_tests PRIVATE -Wall -Wextra)

add_test(NAME aeron_driver.elicit_setup_retry COMMAND ct_aeron_driver_tests --test-case=ElicitSetupRetry.*)
set_tests_properties(aeron_driver.elicit_setup_retry PROPERTIES TIMEOUT 120 RUN_SERIAL TRUE)
add_test(NAME aeron_driver.partial_send COMMAND ct_aeron_driver_tests --test-case=PartialSend.*)
set_tests_properties(aeron_driver.partial_send PROPERTIES TIMEOUT 120 RUN_SERIAL TRUE)

set(CT_AERON_PRISTINE_DIR "${CMAKE_CURRENT_BINARY_DIR}/pristine")
set(CT_AERON_PATCHED_FILES
    aeron_network_publication.c media/aeron_send_channel_endpoint.c media/aeron_udp_destination_tracker.c)
set(CT_AERON_PRISTINE_SOURCES)
file(REMOVE_RECURSE "${CT_AERON_PRISTINE_DIR}")
foreach(file IN LISTS CT_AERON_PATCHED_FILES)
    set(rel "aeron-driver/src/main/c/${file}")
    file(ARCHIVE_EXTRACT INPUT "${AERON_TARBALL}" DESTINATION "${CT_AERON_PRISTINE_DIR}" PATTERNS "*/${rel}")
    file(GLOB pristine "${CT_AERON_PRISTINE_DIR}/*/${rel}")
    if(NOT EXISTS "${pristine}")
        message(FATAL_ERROR "tests/aeron-driver: ${rel} is not in ${AERON_TARBALL}")
    endif()
    file(SHA256 "${pristine}" pristine_sha)
    file(SHA256 "${AERON_SRC}/${rel}" patched_sha)
    if(pristine_sha STREQUAL patched_sha)
        message(FATAL_ERROR "tests/aeron-driver: no patch changes ${rel}, so the control would prove nothing")
    endif()
    list(APPEND CT_AERON_PRISTINE_SOURCES "${pristine}")
endforeach()
add_library(ct_aeron_pristine OBJECT ${CT_AERON_PRISTINE_SOURCES})
target_compile_definitions(ct_aeron_pristine PRIVATE "$<TARGET_PROPERTY:aeron_driver_static,COMPILE_DEFINITIONS>")
target_include_directories(ct_aeron_pristine PRIVATE "${AERON_SRC}/aeron-driver/src/main/c/media"
    "$<TARGET_PROPERTY:aeron_driver_static,INCLUDE_DIRECTORIES>")
set_target_properties(ct_aeron_pristine PROPERTIES C_STANDARD 11)
add_executable(ct_aeron_driver_unpatched_tests main.cpp PartialSendTest.cpp $<TARGET_OBJECTS:ct_aeron_pristine>)
target_link_libraries(ct_aeron_driver_unpatched_tests PRIVATE aeron_driver_static)
target_include_directories(ct_aeron_driver_unpatched_tests PRIVATE "${PROJECT_SOURCE_DIR}/third_party")
target_compile_options(ct_aeron_driver_unpatched_tests PRIVATE -Wall -Wextra)
add_test(NAME aeron_driver.partial_send_unpatched_control
    COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/check-unpatched-control.sh"
        "$<TARGET_FILE:ct_aeron_driver_unpatched_tests>"
        "still counts the receiver that is gone as connected" "the same datagram was sent")
# its cases fail by waiting, so they wait less than in the test itself
set_tests_properties(aeron_driver.partial_send_unpatched_control PROPERTIES TIMEOUT 120 RUN_SERIAL TRUE
    ENVIRONMENT "CT_PARTIAL_SEND_WAIT_MS=3000")
