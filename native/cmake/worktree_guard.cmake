# worktree_guard.cmake - refuse a per-worktree build tree or third-party copy.
#
# Included at the top of native/CMakeLists.txt, so every configure passes through it: the
# watchdog's host and Android stages, Gradle's externalNativeBuild, a manual `cmake -S -B`, and
# any future script. It acts only in a linked git worktree (its own git dir differs from the
# common git dir). The main tree, prepush's fresh `git clone` and a CI checkout are not linked
# worktrees, so this file never changes their configure.
#
# Rules (native/scripts/WORKTREES.md):
#   1. realpath(CMAKE_BINARY_DIR) is under MAIN/worktree-outputs/<ID>/.
#   2. Every git-ignored entry under native/third_party resolves under MAIN/native/third_party.
# MAIN = parent of the common git dir, ID = basename of the worktree's own git dir.

set(WORKTREE_GUARD_FIX "run `python3 native/scripts/worktree_outputs.py link` in the worktree, then configure with -B <worktree>/native/build (or native/build-android/...); see native/scripts/WORKTREES.md")

get_filename_component(WORKTREE_GUARD_REPOSITORY_ROOT "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)

if(EXISTS "${WORKTREE_GUARD_REPOSITORY_ROOT}/.git")
    execute_process(
        COMMAND git -C "${WORKTREE_GUARD_REPOSITORY_ROOT}" rev-parse --path-format=absolute --git-dir --git-common-dir
        RESULT_VARIABLE WORKTREE_GUARD_GIT_RESULT
        OUTPUT_VARIABLE WORKTREE_GUARD_GIT_OUTPUT
        ERROR_VARIABLE WORKTREE_GUARD_GIT_ERROR
        OUTPUT_STRIP_TRAILING_WHITESPACE)
    if(NOT WORKTREE_GUARD_GIT_RESULT EQUAL 0)
        message(FATAL_ERROR
            "worktree guard: `git rev-parse --git-dir --git-common-dir` failed in ${WORKTREE_GUARD_REPOSITORY_ROOT} "
            "(expected exit 0, got ${WORKTREE_GUARD_GIT_RESULT}): ${WORKTREE_GUARD_GIT_ERROR}")
    endif()
    string(REPLACE "\n" ";" WORKTREE_GUARD_GIT_LINES "${WORKTREE_GUARD_GIT_OUTPUT}")
    list(GET WORKTREE_GUARD_GIT_LINES 0 WORKTREE_GUARD_OWN_GIT_DIR)
    list(GET WORKTREE_GUARD_GIT_LINES 1 WORKTREE_GUARD_COMMON_GIT_DIR)
    get_filename_component(WORKTREE_GUARD_OWN_GIT_DIR "${WORKTREE_GUARD_OWN_GIT_DIR}" REALPATH)
    get_filename_component(WORKTREE_GUARD_COMMON_GIT_DIR "${WORKTREE_GUARD_COMMON_GIT_DIR}" REALPATH)

    if(NOT WORKTREE_GUARD_OWN_GIT_DIR STREQUAL WORKTREE_GUARD_COMMON_GIT_DIR)
        get_filename_component(WORKTREE_GUARD_MAIN_ROOT "${WORKTREE_GUARD_COMMON_GIT_DIR}" DIRECTORY)
        get_filename_component(WORKTREE_GUARD_WORKTREE_ID "${WORKTREE_GUARD_OWN_GIT_DIR}" NAME)
        set(WORKTREE_GUARD_OUTPUT_ROOT "${WORKTREE_GUARD_MAIN_ROOT}/worktree-outputs/${WORKTREE_GUARD_WORKTREE_ID}")

        # ponytail: paths compare lower-cased on every platform (one rule, Windows drive-letter
        # case safe); two Linux paths that differ only in case would wrongly match.
        function(worktree_guard_is_under candidate_path parent_path result_variable)
            get_filename_component(candidate_real "${candidate_path}" REALPATH)
            string(TOLOWER "${candidate_real}/" candidate_lower)
            string(TOLOWER "${parent_path}/" parent_lower)
            string(FIND "${candidate_lower}" "${parent_lower}" prefix_position)
            if(prefix_position EQUAL 0)
                set(${result_variable} TRUE PARENT_SCOPE)
            else()
                set(${result_variable} FALSE PARENT_SCOPE)
            endif()
        endfunction()

        worktree_guard_is_under("${CMAKE_BINARY_DIR}" "${WORKTREE_GUARD_OUTPUT_ROOT}" WORKTREE_GUARD_BINARY_DIR_OK)
        if(NOT WORKTREE_GUARD_BINARY_DIR_OK)
            get_filename_component(WORKTREE_GUARD_BINARY_DIR_REAL "${CMAKE_BINARY_DIR}" REALPATH)
            message(FATAL_ERROR
                "worktree guard: per-worktree build tree refused (linked worktree ${WORKTREE_GUARD_REPOSITORY_ROOT}).\n"
                "  expected: build dir under ${WORKTREE_GUARD_OUTPUT_ROOT}/\n"
                "  actual:   ${WORKTREE_GUARD_BINARY_DIR_REAL}\n"
                "  fix:      ${WORKTREE_GUARD_FIX}\n"
                "  Delete the refused dir ${CMAKE_BINARY_DIR} before linking.")
        endif()

        execute_process(
            COMMAND git -C "${WORKTREE_GUARD_REPOSITORY_ROOT}" ls-files --others --ignored --exclude-standard --directory -- native/third_party
            RESULT_VARIABLE WORKTREE_GUARD_LS_RESULT
            OUTPUT_VARIABLE WORKTREE_GUARD_LS_OUTPUT
            ERROR_VARIABLE WORKTREE_GUARD_LS_ERROR
            OUTPUT_STRIP_TRAILING_WHITESPACE)
        if(NOT WORKTREE_GUARD_LS_RESULT EQUAL 0)
            message(FATAL_ERROR
                "worktree guard: `git ls-files --others --ignored` failed in ${WORKTREE_GUARD_REPOSITORY_ROOT} "
                "(expected exit 0, got ${WORKTREE_GUARD_LS_RESULT}): ${WORKTREE_GUARD_LS_ERROR}")
        endif()
        if(WORKTREE_GUARD_LS_OUTPUT)
            string(REPLACE "\n" ";" WORKTREE_GUARD_IGNORED_ENTRIES "${WORKTREE_GUARD_LS_OUTPUT}")
            foreach(WORKTREE_GUARD_ENTRY IN LISTS WORKTREE_GUARD_IGNORED_ENTRIES)
                string(REGEX REPLACE "/$" "" WORKTREE_GUARD_ENTRY "${WORKTREE_GUARD_ENTRY}")
                worktree_guard_is_under("${WORKTREE_GUARD_REPOSITORY_ROOT}/${WORKTREE_GUARD_ENTRY}"
                                        "${WORKTREE_GUARD_MAIN_ROOT}/native/third_party" WORKTREE_GUARD_ENTRY_OK)
                if(NOT WORKTREE_GUARD_ENTRY_OK)
                    get_filename_component(WORKTREE_GUARD_ENTRY_REAL
                                           "${WORKTREE_GUARD_REPOSITORY_ROOT}/${WORKTREE_GUARD_ENTRY}" REALPATH)
                    message(FATAL_ERROR
                        "worktree guard: per-worktree third-party copy refused.\n"
                        "  expected: ${WORKTREE_GUARD_ENTRY} resolves under ${WORKTREE_GUARD_MAIN_ROOT}/native/third_party/\n"
                        "  actual:   ${WORKTREE_GUARD_ENTRY_REAL}\n"
                        "  fix:      delete that copy, then ${WORKTREE_GUARD_FIX}")
                endif()
            endforeach()
        endif()
    endif()
endif()
