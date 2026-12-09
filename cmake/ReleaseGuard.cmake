# ReleaseGuard - the test-only switches never reach a release target.
#
# The seams (CT_TEST_SEAMS) and the negative-control and test-corruption presets (CT_<BINARY>_NC_*,
# CT_<BINARY>_TC_*) switch a rule off or corrupt a frame on purpose; they exist for the seamed test targets and the
# never-published ct_*_nc_* / ct_*_tc_* builds only. ct_release_guard(<target>...) walks each release target and
# everything it links, transitively, and refuses the configure (FATAL_ERROR, naming the target, the library and the
# definition) when any compile definition on the way is one of them: a COMPILE_DEFINITIONS or
# INTERFACE_COMPILE_DEFINITIONS of a target, or a directory-level definition of the directory a target was defined in.
# A target that does not exist in this configuration is skipped (the guard runs in every configuration).
#
# scripts/check-release-guard.sh proves the refusal on a scratch project (release_guard.refuses).

set(CT_RELEASE_GUARD_PATTERN "^(CT_TEST_SEAMS|CT_[A-Z0-9_]+_NC_[A-Z0-9_]+|CT_[A-Z0-9_]+_TC_[A-Z0-9_]+)(=.*)?$")

function(_ct_release_guard_check release owner definitions)
    foreach(_def IN LISTS definitions)
        if(_def MATCHES "^\\$<")
            # a generator expression: refused when it can carry a test switch at all
            if(_def MATCHES "CT_TEST_SEAMS|_NC_|_TC_")
                message(FATAL_ERROR "release target ${release}: ${owner} carries the test-only definition '${_def}'; "
                    "a seam or a negative-control / test-corruption preset never reaches a release build")
            endif()
            continue()
        endif()
        if(_def MATCHES "${CT_RELEASE_GUARD_PATTERN}")
            message(FATAL_ERROR "release target ${release}: ${owner} carries the test-only definition '${_def}'; "
                "a seam or a negative-control / test-corruption preset never reaches a release build")
        endif()
    endforeach()
endfunction()

function(ct_release_guard)
    foreach(_release IN LISTS ARGN)
        if(NOT TARGET ${_release})
            continue()
        endif()
        set(_stack ${_release})
        set(_seen "")
        while(_stack)
            list(POP_FRONT _stack _t)
            if(_t MATCHES "^\\$<LINK_ONLY:(.+)>$")
                set(_t "${CMAKE_MATCH_1}")
            endif()
            if(_t MATCHES "^\\$<" OR NOT TARGET ${_t})
                continue() # another generator expression, a plain library name or a link flag: no definitions
            endif()
            get_target_property(_aliased ${_t} ALIASED_TARGET)
            if(_aliased)
                set(_t ${_aliased})
            endif()
            if(_t IN_LIST _seen)
                continue()
            endif()
            list(APPEND _seen ${_t})
            get_target_property(_imported ${_t} IMPORTED)
            foreach(_prop COMPILE_DEFINITIONS INTERFACE_COMPILE_DEFINITIONS)
                get_target_property(_defs ${_t} ${_prop})
                if(_defs)
                    _ct_release_guard_check(${_release} "${_t} (${_prop})" "${_defs}")
                endif()
            endforeach()
            if(NOT _imported)
                get_target_property(_dir ${_t} SOURCE_DIR)
                if(_dir)
                    get_directory_property(_dirdefs DIRECTORY "${_dir}" COMPILE_DEFINITIONS)
                    if(_dirdefs)
                        _ct_release_guard_check(${_release} "${_t} (directory ${_dir})" "${_dirdefs}")
                    endif()
                endif()
            endif()
            foreach(_prop LINK_LIBRARIES INTERFACE_LINK_LIBRARIES)
                get_target_property(_libs ${_t} ${_prop})
                if(_libs)
                    list(APPEND _stack ${_libs})
                endif()
            endforeach()
        endwhile()
    endforeach()
endfunction()
