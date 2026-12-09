# ReleaseGuard - the test-only switches never reach a release target.
#
# The seams (CT_TEST_SEAMS) and the negative-control and test-corruption presets (CT_<BINARY>_NC_*,
# CT_<BINARY>_TC_*) switch a rule off or corrupt a frame on purpose; they exist for the seamed test targets and the
# never-published ct_*_nc_* / ct_*_tc_* builds only. ct_release_guard(<target>...) registers release targets; at the end
# of the top-level directory (cmake_language(DEFER), so a target_link_libraries written after the call is seen too) the
# guard walks each of them and everything it reaches, and refuses the configure (FATAL_ERROR, naming the release target,
# the owner and the text) when a test switch appears in any of:
#   - a target's COMPILE_DEFINITIONS, INTERFACE_COMPILE_DEFINITIONS, COMPILE_OPTIONS, INTERFACE_COMPILE_OPTIONS or
#     COMPILE_FLAGS;
#   - a source file's COMPILE_DEFINITIONS, COMPILE_OPTIONS or COMPILE_FLAGS (as seen from the target's directory);
#   - the COMPILE_DEFINITIONS / COMPILE_OPTIONS of the directory a target was defined in, and that directory's
#     CMAKE_C_FLAGS / CMAKE_CXX_FLAGS for every configuration (plain, DEBUG, RELEASE, RELWITHDEBINFO, MINSIZEREL and
#     any of CMAKE_CONFIGURATION_TYPES / CMAKE_BUILD_TYPE).
# "Everything it reaches" is the link closure: LINK_LIBRARIES, INTERFACE_LINK_LIBRARIES and
# INTERFACE_LINK_LIBRARIES_DIRECT, plus the targets named by SOURCES / INTERFACE_SOURCES ($<TARGET_OBJECTS:...>).
# A generator expression is never skipped: every target named anywhere inside one is walked as if linked, whatever
# condition guards it (conservative: a genex that could select a seamed target refuses the configure).
# A release target that does not exist in this configuration is skipped (the guard runs in every configuration).
#
# scripts/check-release-guard.sh proves every path on a scratch project (release_guard.refuses).

if(CMAKE_VERSION VERSION_LESS 3.19)
    message(FATAL_ERROR "cmake/ReleaseGuard.cmake needs CMake 3.19 or later (cmake_language(DEFER)); this is ${CMAKE_VERSION}")
endif()

# A test switch anywhere in a text: a definition, an option (-DCT_TEST_SEAMS, /DCT_..., SHELL:-D ...), a flag string,
# a generator expression.
set(CT_RELEASE_GUARD_PATTERN
    "(^|[^A-Za-z0-9_]|[-/]D)(CT_TEST_SEAMS|CT_[A-Z0-9_]+_NC_[A-Z0-9_]+|CT_[A-Z0-9_]+_TC_[A-Z0-9_]+)([^A-Za-z0-9_]|$)")

function(_ct_release_guard_check release owner texts)
    foreach(_text IN LISTS texts)
        if(_text MATCHES "${CT_RELEASE_GUARD_PATTERN}")
            message(FATAL_ERROR "release target ${release}: ${owner} carries the test-only switch '${_text}'; "
                "a seam or a negative-control / test-corruption preset never reaches a release build")
        endif()
    endforeach()
endfunction()

# Every target named in `items` (plain names, $<LINK_ONLY:x>, any generator expression, $<TARGET_OBJECTS:x>), into
# the list variable `out`.
function(_ct_release_guard_targets_in items out)
    set(_found "")
    foreach(_item IN LISTS items)
        if(TARGET "${_item}")
            list(APPEND _found "${_item}")
        elseif(_item MATCHES "\\$<")
            string(REGEX MATCHALL "[A-Za-z0-9_.+-]+(::[A-Za-z0-9_.+-]+)*" _tokens "${_item}")
            foreach(_token IN LISTS _tokens)
                if(TARGET "${_token}")
                    list(APPEND _found "${_token}")
                endif()
            endforeach()
        endif()
    endforeach()
    set(${out} "${_found}" PARENT_SCOPE)
endfunction()

function(_ct_release_guard_directory release target dir)
    foreach(_prop COMPILE_DEFINITIONS COMPILE_OPTIONS)
        get_directory_property(_values DIRECTORY "${dir}" ${_prop})
        if(_values)
            _ct_release_guard_check(${release} "${target} (directory ${dir} ${_prop})" "${_values}")
        endif()
    endforeach()
    set(_suffixes "" _DEBUG _RELEASE _RELWITHDEBINFO _MINSIZEREL)
    get_directory_property(_types DIRECTORY "${dir}" DEFINITION CMAKE_CONFIGURATION_TYPES)
    get_directory_property(_buildType DIRECTORY "${dir}" DEFINITION CMAKE_BUILD_TYPE)
    foreach(_config IN LISTS _types _buildType)
        string(TOUPPER "${_config}" _config)
        list(APPEND _suffixes "_${_config}")
    endforeach()
    list(REMOVE_DUPLICATES _suffixes)
    foreach(_lang C CXX)
        foreach(_suffix IN LISTS _suffixes)
            get_directory_property(_flags DIRECTORY "${dir}" DEFINITION CMAKE_${_lang}_FLAGS${_suffix})
            if(_flags)
                _ct_release_guard_check(${release} "${target} (directory ${dir} CMAKE_${_lang}_FLAGS${_suffix})" "${_flags}")
            endif()
        endforeach()
    endforeach()
endfunction()

function(_ct_release_guard_walk release)
    set(_stack ${release})
    set(_seen "")
    while(_stack)
        list(POP_FRONT _stack _t)
        get_target_property(_aliased ${_t} ALIASED_TARGET)
        if(_aliased)
            set(_t ${_aliased})
        endif()
        if(_t IN_LIST _seen)
            continue()
        endif()
        list(APPEND _seen ${_t})
        foreach(_prop COMPILE_DEFINITIONS INTERFACE_COMPILE_DEFINITIONS COMPILE_OPTIONS INTERFACE_COMPILE_OPTIONS COMPILE_FLAGS)
            get_target_property(_values ${_t} ${_prop})
            if(_values)
                _ct_release_guard_check(${release} "${_t} (${_prop})" "${_values}")
            endif()
        endforeach()
        get_target_property(_imported ${_t} IMPORTED)
        if(NOT _imported)
            get_target_property(_dir ${_t} SOURCE_DIR)
            _ct_release_guard_directory(${release} ${_t} "${_dir}")
            get_target_property(_sources ${_t} SOURCES)
            foreach(_source IN LISTS _sources)
                if(_source MATCHES "\\$<")
                    continue() # a generator expression: the targets it names are walked below
                endif()
                if(NOT IS_ABSOLUTE "${_source}")
                    set(_source "${_dir}/${_source}")
                endif()
                foreach(_prop COMPILE_DEFINITIONS COMPILE_OPTIONS COMPILE_FLAGS)
                    get_source_file_property(_values "${_source}" TARGET_DIRECTORY ${_t} ${_prop})
                    if(_values)
                        _ct_release_guard_check(${release} "${_t} (source ${_source} ${_prop})" "${_values}")
                    endif()
                endforeach()
            endforeach()
        endif()
        foreach(_prop LINK_LIBRARIES INTERFACE_LINK_LIBRARIES INTERFACE_LINK_LIBRARIES_DIRECT SOURCES INTERFACE_SOURCES)
            get_target_property(_items ${_t} ${_prop})
            if(_items)
                _ct_release_guard_targets_in("${_items}" _next)
                list(APPEND _stack ${_next})
            endif()
        endforeach()
    endwhile()
endfunction()

function(_ct_release_guard_run)
    get_property(_releases GLOBAL PROPERTY CT_RELEASE_GUARD_TARGETS)
    list(REMOVE_DUPLICATES _releases)
    foreach(_release IN LISTS _releases)
        if(TARGET ${_release})
            _ct_release_guard_walk(${_release})
        endif()
    endforeach()
endfunction()

function(ct_release_guard)
    set_property(GLOBAL APPEND PROPERTY CT_RELEASE_GUARD_TARGETS ${ARGN})
    get_property(_deferred GLOBAL PROPERTY CT_RELEASE_GUARD_DEFERRED)
    if(NOT _deferred)
        set_property(GLOBAL PROPERTY CT_RELEASE_GUARD_DEFERRED TRUE)
        cmake_language(DEFER DIRECTORY "${CMAKE_SOURCE_DIR}" CALL _ct_release_guard_run)
    endif()
endfunction()
