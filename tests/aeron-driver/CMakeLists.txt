# tests/aeron-driver (WITH_AERON, CT_BUILD_MEDIA_DRIVER, BUILD_TESTING) - the Aeron C media driver as this repository
# builds it: the verified tarball plus the patches dependencies.lock names (aeron_patches, none today;
# cmake/VerifiedDependencies.cmake applies them). The same aeron_driver_static archive is in aeronmd's libaeron_driver.so
# and in every embedded driver.
#
#   ct_aeron_driver_tests            linked against that driver archive -> aeron_driver.elicit_setup_retry
#
# The test was written for a fix this repository carried as a patch to the 1.53.1 C driver. From 1.54.3 the driver
# registers the pending setup whatever the send of the setup-eliciting status message returns, so the pristine tree
# passes and the patch, with its unpatched RED control, is gone. The test stays: a later Aeron that loses the
# behaviour fails it.

add_executable(ct_aeron_driver_tests ElicitSetupRetryTest.cpp)
target_link_libraries(ct_aeron_driver_tests PRIVATE aeron_driver_static)
target_include_directories(ct_aeron_driver_tests PRIVATE "${PROJECT_SOURCE_DIR}/third_party")
target_compile_options(ct_aeron_driver_tests PRIVATE -Wall -Wextra)

add_test(NAME aeron_driver.elicit_setup_retry COMMAND ct_aeron_driver_tests)
set_tests_properties(aeron_driver.elicit_setup_retry PROPERTIES TIMEOUT 120 RUN_SERIAL TRUE)
