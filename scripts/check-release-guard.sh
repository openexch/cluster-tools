#!/bin/bash
# Proves cmake/ReleaseGuard.cmake: a release target that links, directly or transitively, anything compiled with a
# test-only switch (CT_TEST_SEAMS, CT_<BINARY>_NC_*, CT_<BINARY>_TC_*) refuses the configure, naming the definition;
# a clean release target configures. Each case is a scratch project in a temporary directory (configure only, no
# build). Registered as the ctest release_guard.refuses in every configuration; runnable by hand too.
#
# Usage: scripts/check-release-guard.sh <cmake>
set -euo pipefail

if [ $# -ne 1 ]; then
    echo "usage: $0 <cmake>" >&2
    exit 64
fi
CMAKE=$1
HERE=$(cd "$(dirname "$0")/.." && pwd)
WORK=$(mktemp -d -t ct-release-guard.XXXXXX)
trap 'rm -rf "$WORK"' EXIT

FAILED=0
pass() { echo "PASS $1"; }
fail() { echo "FAIL $1"; FAILED=$((FAILED + 1)); }

project() { # name body
    local dir="$WORK/$1"
    mkdir -p "$dir"
    printf 'int main(void) { return 0; }\n' > "$dir/main.c"
    printf 'int lib(void) { return 0; }\n' > "$dir/lib.c"
    {
        echo 'cmake_minimum_required(VERSION 3.16)'
        echo 'project(release_guard_case LANGUAGES C)'
        echo "include(\"$HERE/cmake/ReleaseGuard.cmake\")"
        echo "$2"
    } > "$dir/CMakeLists.txt"
    echo "$dir"
}

expect() { # name want(ok|refused) needle body
    local name=$1 want=$2 needle=$3 body=$4
    local src
    src=$(project "$name" "$body")
    local log="$WORK/$name.log"
    if "$CMAKE" -S "$src" -B "$src/build" > "$log" 2>&1; then
        if [ "$want" = ok ]; then pass "$name: configures"; else fail "$name: configured, must be refused"; fi
    elif [ "$want" = ok ]; then
        fail "$name: refused, must configure:"
        tail -5 "$log"
    elif tr -s ' \n' ' ' < "$log" | grep -qF -- "$needle"; then # cmake wraps its messages
        pass "$name: refused ($needle)"
    else
        fail "$name: refused for another reason:"
        tail -5 "$log"
    fi
}

expect clean ok "" '
add_library(core STATIC lib.c)
target_compile_definitions(core PUBLIC CT_BUILD_SOURCE_SHA="abc")
add_executable(ct-app main.c)
target_link_libraries(ct-app PRIVATE core)
ct_release_guard(ct-app missing-target)'

expect seam_direct refused "carries the test-only definition 'CT_TEST_SEAMS=1'" '
add_executable(ct-app main.c)
target_compile_definitions(ct-app PRIVATE CT_TEST_SEAMS=1)
ct_release_guard(ct-app)'

expect seam_transitive refused "core_seamed (COMPILE_DEFINITIONS) carries the test-only definition 'CT_TEST_SEAMS=1'" '
add_library(core_seamed STATIC lib.c)
target_compile_definitions(core_seamed PUBLIC CT_TEST_SEAMS=1)
add_library(middle INTERFACE)
target_link_libraries(middle INTERFACE core_seamed)
add_library(upper STATIC lib.c)
target_link_libraries(upper PRIVATE middle)
add_executable(ct-app main.c)
target_link_libraries(ct-app PRIVATE upper)
ct_release_guard(ct-app)'

expect seam_private_library refused "core_seamed (COMPILE_DEFINITIONS) carries the test-only definition 'CT_TEST_SEAMS=1'" '
add_library(core_seamed STATIC lib.c)
target_compile_definitions(core_seamed PRIVATE CT_TEST_SEAMS=1)
add_executable(ct-app main.c)
target_link_libraries(ct-app PRIVATE core_seamed)
ct_release_guard(ct-app)'

expect nc_preset refused "CT_FORWARDER_NC_PRESET=\"AGENT_SEND_INVALID\"" '
add_executable(ct-app main.c)
target_compile_definitions(ct-app PRIVATE CT_FORWARDER_NC_PRESET="AGENT_SEND_INVALID")
ct_release_guard(ct-app)'

expect tc_build refused "CT_BRIDGE_TC_DRIVERSTALL=1" '
add_executable(ct-app main.c)
target_compile_definitions(ct-app PRIVATE CT_BRIDGE_TC_DRIVERSTALL=1)
ct_release_guard(ct-app)'

expect directory_definition refused "carries the test-only definition 'CT_TEST_SEAMS'" '
add_compile_definitions(CT_TEST_SEAMS)
add_executable(ct-app main.c)
ct_release_guard(ct-app)'

echo
if [ "$FAILED" -eq 0 ]; then
    echo "RELEASE GUARD PASS"
else
    echo "RELEASE GUARD FAIL: $FAILED case(s)"
    exit 1
fi
