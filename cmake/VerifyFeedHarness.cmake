# The feed harness jar guard. The harness jar (core test scope: the Java reference
# translator, serve, story, t1-*) is the only source of the expected bytes the C++ bridge is graded against, so a
# configure that is given one (CT_FEED_HARNESS_JAR) refuses it unless
#   (a) the money schema sha256 the jar carries (META-INF/feed-harness.properties) equals the lock's money_schema_sha256,
#       and the journal schema sha256 equals me_journal_schema_sha256 (one core, one jar);
#   (b) the core production code the jar carries is the one the lock names, by content: its main_tree_id (sha256 of the
#       sorted "<path> <blob id>" lines of every core <module>/src/main/ file; recomputable from any core commit with
#       git ls-tree) equals feed_harness_main_tree_id, and it was built from a clean tree (core_worktree_dirty=false);
#   (c) the jar's sha256 equals feed_harness_sha256.
# No commit is pinned: the jar is published from a core main commit (core's feed-harness workflow refuses any other),
# and it is addressed by its sha256 (feed_harness_url names the asset).
# The properties are checked before the hash so a tampered or foreign jar names what is wrong with it.
# Also runnable as a script (and from the test):
#   cmake -DCT_FEED_HARNESS_JAR=<jar> -DCT_LOCK_FILE=<dependencies.lock> -P cmake/VerifyFeedHarness.cmake

function(ct_lock_string lock key out)
    string(REGEX MATCH "\"${key}\"[ \t]*:[ \t]*\"([^\"]*)\"" _ "${lock}")
    if("${CMAKE_MATCH_1}" STREQUAL "")
        message(FATAL_ERROR "dependencies.lock: ${key} is missing")
    endif()
    set(${out} "${CMAKE_MATCH_1}" PARENT_SCOPE)
endfunction()

function(ct_jar_property props key out)
    string(REGEX MATCH "(^|\n)${key}=([^\r\n]*)" _ "${props}")
    set(${out} "${CMAKE_MATCH_2}" PARENT_SCOPE)
endfunction()

function(ct_verify_feed_harness jar lock_file work_dir)
    if(NOT EXISTS "${jar}")
        message(FATAL_ERROR "CT_FEED_HARNESS_JAR ${jar} does not exist")
    endif()
    file(READ "${lock_file}" lock)
    ct_lock_string("${lock}" money_schema_sha256 want_money)
    ct_lock_string("${lock}" me_journal_schema_sha256 want_journal)
    ct_lock_string("${lock}" feed_harness_main_tree_id want_tree)
    ct_lock_string("${lock}" feed_harness_sha256 want_jar)
    file(REMOVE_RECURSE "${work_dir}")
    file(MAKE_DIRECTORY "${work_dir}")
    # list first: file(ARCHIVE_EXTRACT) of a missing entry is a bare tar error that names no cause
    execute_process(COMMAND "${CMAKE_COMMAND}" -E tar tf "${jar}" OUTPUT_VARIABLE entries ERROR_QUIET
        RESULT_VARIABLE list_result)
    if(NOT list_result EQUAL 0 OR NOT entries MATCHES "(^|\n)META-INF/feed-harness.properties(\n|$)")
        message(FATAL_ERROR "${jar} carries no META-INF/feed-harness.properties: not a feed harness jar")
    endif()
    file(ARCHIVE_EXTRACT INPUT "${jar}" DESTINATION "${work_dir}" PATTERNS "META-INF/feed-harness.properties")
    if(NOT EXISTS "${work_dir}/META-INF/feed-harness.properties")
        message(FATAL_ERROR "${jar} carries no META-INF/feed-harness.properties: not a feed harness jar")
    endif()
    file(READ "${work_dir}/META-INF/feed-harness.properties" props)
    ct_jar_property("${props}" money_schema_sha256 jar_money)
    ct_jar_property("${props}" me_journal_schema_sha256 jar_journal)
    ct_jar_property("${props}" main_tree_id jar_tree)
    ct_jar_property("${props}" core_worktree_dirty jar_dirty)
    if(NOT jar_money STREQUAL want_money)
        message(FATAL_ERROR "feed harness ${jar}: it was built against money schema sha256 '${jar_money}'; "
            "dependencies.lock money_schema_sha256 is ${want_money} (one core, one jar)")
    endif()
    if(NOT jar_journal STREQUAL want_journal)
        message(FATAL_ERROR "feed harness ${jar}: journal schema sha256 '${jar_journal}'; the lock pins ${want_journal}")
    endif()
    if(NOT jar_tree STREQUAL want_tree)
        message(FATAL_ERROR "feed harness ${jar}: main_tree_id '${jar_tree}'; dependencies.lock feed_harness_main_tree_id "
            "is ${want_tree} (the core production code the harness grades against)")
    endif()
    if(NOT jar_dirty STREQUAL "false")
        message(FATAL_ERROR "feed harness ${jar}: core_worktree_dirty='${jar_dirty}'; only a clean core build is accepted")
    endif()
    file(SHA256 "${jar}" got_jar)
    if(NOT got_jar STREQUAL want_jar)
        message(FATAL_ERROR "feed harness ${jar} has sha256 ${got_jar}; dependencies.lock feed_harness_sha256 is ${want_jar}")
    endif()
    message(STATUS "feed harness ${jar}: money ${jar_money}, main tree ${jar_tree}, sha256 ${got_jar} (verified)")
endfunction()

if(CMAKE_SCRIPT_MODE_FILE AND DEFINED CT_FEED_HARNESS_JAR)
    if(NOT DEFINED CT_LOCK_FILE)
        message(FATAL_ERROR "usage: cmake -DCT_FEED_HARNESS_JAR=<jar> -DCT_LOCK_FILE=<lock> -P VerifyFeedHarness.cmake")
    endif()
    if(NOT DEFINED CT_WORK_DIR)
        set(CT_WORK_DIR "${CMAKE_CURRENT_BINARY_DIR}/ct-feed-harness-guard")
    endif()
    ct_verify_feed_harness("${CT_FEED_HARNESS_JAR}" "${CT_LOCK_FILE}" "${CT_WORK_DIR}")
endif()
