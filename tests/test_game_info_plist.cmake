# ctest game_info_plist: macky_write_game_info_plist (cmake/game_info_plist.cmake) writes
# LSMinimumSystemVersion, LSApplicationCategoryType and LSSupportsGameMode into a game's Info.plist
# (replacing stale values, keeping the rest) and into CMake's own template, and leaves the output
# untouched when nothing changes. Run: cmake -DMACKY_CORE_DIR=.. -DMACKY_MACOS_MIN=26.0 -DWORK_DIR=.. -P

include("${MACKY_CORE_DIR}/cmake/game_info_plist.cmake")
file(REMOVE_RECURSE "${WORK_DIR}")
file(MAKE_DIRECTORY "${WORK_DIR}")

function(expect_key plist key expected)
    execute_process(COMMAND plutil -extract "${key}" raw -o - "${plist}"
        RESULT_VARIABLE rc OUTPUT_VARIABLE value OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
    if(NOT rc EQUAL 0 OR NOT value STREQUAL "${expected}")
        message(FATAL_ERROR "[test_game_info_plist] ${plist}: ${key} = '${value}' (rc ${rc}), se esperaba '${expected}'")
    endif()
endfunction()

# A game's plist with a stale minimum and no category or Game Mode.
set(game "${WORK_DIR}/game.plist")
file(WRITE "${game}" [=[<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>CFBundleExecutable</key>
    <string>Game</string>
    <key>CFBundleIdentifier</key>
    <string>com.mackygames.prueba</string>
    <key>LSMinimumSystemVersion</key>
    <string>14.0</string>
</dict>
</plist>
]=])
set(out "${WORK_DIR}/game.Info.plist")
macky_write_game_info_plist("${game}" "${out}" "public.app-category.simulation-games" "${MACKY_MACOS_MIN}")
expect_key("${out}" LSMinimumSystemVersion "${MACKY_MACOS_MIN}")
expect_key("${out}" LSApplicationCategoryType "public.app-category.simulation-games")
expect_key("${out}" LSSupportsGameMode "true")
expect_key("${out}" CFBundleIdentifier "com.mackygames.prueba")
expect_key("${out}" CFBundleExecutable "Game")
execute_process(COMMAND plutil -lint "${out}" RESULT_VARIABLE rc OUTPUT_QUIET)
if(NOT rc EQUAL 0)
    message(FATAL_ERROR "[test_game_info_plist] ${out} no es un plist válido")
endif()

# Same input again: the output is not rewritten (no needless relink of the bundle).
execute_process(COMMAND touch -t 202001010000 "${out}")
file(TIMESTAMP "${out}" stamp_old "%Y")
macky_write_game_info_plist("${game}" "${out}" "public.app-category.simulation-games" "${MACKY_MACOS_MIN}")
file(TIMESTAMP "${out}" stamp_new "%Y")
if(NOT stamp_new STREQUAL stamp_old)
    message(FATAL_ERROR "[test_game_info_plist] la misma entrada reescribió ${out}")
endif()

# CMake's default template: the ${MACOSX_BUNDLE_*} placeholders survive as strings.
set(tpl_out "${WORK_DIR}/template.Info.plist")
macky_write_game_info_plist("${CMAKE_ROOT}/Modules/MacOSXBundleInfo.plist.in" "${tpl_out}"
    "public.app-category.action-games" "${MACKY_MACOS_MIN}")
expect_key("${tpl_out}" LSApplicationCategoryType "public.app-category.action-games")
expect_key("${tpl_out}" LSSupportsGameMode "true")
expect_key("${tpl_out}" CFBundleExecutable "\${MACOSX_BUNDLE_EXECUTABLE_NAME}")

message(STATUS "[test_game_info_plist] LSMinimumSystemVersion ${MACKY_MACOS_MIN}, categoría y LSSupportsGameMode en el plist del juego y en la plantilla de CMake OK.")
