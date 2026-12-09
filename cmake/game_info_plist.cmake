# Info.plist keys every MackyGames game carries, written by macky-core so no game repeats them by hand:
#
#   LSMinimumSystemVersion     MACKY_MACOS_MIN (the first macOS with Metal 4)
#   LSApplicationCategoryType  the game's category (public.app-category.*-games); with it the game is
#                              listed in the Games app and macOS treats it as a game
#   LSSupportsGameMode         true: macOS turns Game Mode on while the game is in native full screen
#
# macky_write_game_info_plist(<src> <out> <category> <macos min>) copies <src> (the game's Info.plist, or
# CMake's MacOSXBundleInfo.plist.in template: ${MACOSX_BUNDLE_*} placeholders are plain strings and stay)
# to <out> with those three keys set (added or replaced) by plutil. <out> is only rewritten when its
# content changes. Works in script mode (cmake -P) too: tests/test_game_info_plist.cmake.

function(macky_write_game_info_plist src out category macos_min)
    if(NOT EXISTS "${src}")
        message(FATAL_ERROR "macky_write_game_info_plist: no existe ${src}")
    endif()
    if(NOT category MATCHES "^public\\.app-category\\.[a-z-]+$")
        message(FATAL_ERROR "macky_write_game_info_plist: categoría inválida '${category}' (p. ej. public.app-category.simulation-games)")
    endif()
    find_program(MACKY_PLUTIL plutil REQUIRED)
    set(_tmp "${out}.tmp")
    file(READ "${src}" _content)
    file(WRITE "${_tmp}" "${_content}")
    foreach(_edit
            "LSMinimumSystemVersion;-string;${macos_min}"
            "LSApplicationCategoryType;-string;${category}"
            "LSSupportsGameMode;-bool;YES")
        list(GET _edit 0 _key)
        list(GET _edit 1 _type)
        list(GET _edit 2 _value)
        execute_process(COMMAND "${MACKY_PLUTIL}" -replace "${_key}" ${_type} "${_value}" "${_tmp}"
            RESULT_VARIABLE _rc ERROR_VARIABLE _err OUTPUT_VARIABLE _err)
        if(NOT _rc EQUAL 0)
            message(FATAL_ERROR "macky_write_game_info_plist: plutil no pudo escribir ${_key} en ${src}: ${_err}")
        endif()
    endforeach()
    file(READ "${_tmp}" _new)
    file(REMOVE "${_tmp}")
    set(_old "")
    if(EXISTS "${out}")
        file(READ "${out}" _old)
    endif()
    if(NOT _new STREQUAL _old)
        file(WRITE "${out}" "${_new}")
    endif()
endfunction()
