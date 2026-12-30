# The version of a game's app and where it looks for a newer one (macky/app_update.hpp), written into its Info.plist.
# The game keeps two files:
#   version.txt            0.1.0
#   resources/update.cfg   url=https://.../   (ends in "/")
#                          key=<64 hex>       public key of the updates; empty = the app looks for nothing
#
# CFBundleVersion, the number the updater compares, comes from the version: major*1000000 + minor*1000 + patch.
#   macky_write_app_version(<plist> <game folder>)
#   cmake -DPLIST=<plist> -DGAME=<game folder> -P app_version.cmake

function(macky_write_app_version plist game)
    file(READ "${game}/version.txt" _version)
    string(STRIP "${_version}" _version)
    if(NOT _version MATCHES "^(0|[1-9][0-9]?[0-9]?)\\.(0|[1-9][0-9]?[0-9]?)\\.(0|[1-9][0-9]?[0-9]?)$")
        message(FATAL_ERROR "${game}/version.txt: '${_version}' is not X.Y.Z with numbers below 1000")
    endif()
    math(EXPR _build "${CMAKE_MATCH_1} * 1000000 + ${CMAKE_MATCH_2} * 1000 + ${CMAKE_MATCH_3}")
    if(_build EQUAL 0)
        message(FATAL_ERROR "${game}/version.txt: 0.0.0 is not a version")
    endif()
    set(_keys "CFBundleShortVersionString;${_version}" "CFBundleVersion;${_build}")

    set(_url "")
    set(_key "")
    if(EXISTS "${game}/resources/update.cfg")
        file(STRINGS "${game}/resources/update.cfg" _lines REGEX "^(url|key)=")
        foreach(_line IN LISTS _lines)
            string(REGEX MATCH "^(url|key)=(.*)$" _ "${_line}")
            string(STRIP "${CMAKE_MATCH_2}" _${CMAKE_MATCH_1})
        endforeach()
    endif()
    if(NOT _key STREQUAL "")
        string(LENGTH "${_key}" _length)
        if(NOT _length EQUAL 64 OR NOT _key MATCHES "^[0-9a-f]+$")
            message(FATAL_ERROR "${game}/resources/update.cfg: key is not a public key (64 hex, macky_seed public-key)")
        endif()
        if(NOT _url MATCHES "^https://.+/$" AND NOT _url MATCHES "^http://127\\.0\\.0\\.1(:[0-9]+)?/.*$")
            message(FATAL_ERROR "${game}/resources/update.cfg: url must be https and end in /")
        endif()
        list(APPEND _keys "MackyUpdateURL;${_url}" "MackyUpdateKey;${_key}")
    endif()

    find_program(MACKY_PLUTIL plutil REQUIRED)
    foreach(_edit IN LISTS _keys)
        if(NOT _name)
            set(_name "${_edit}")
            continue()
        endif()
        execute_process(COMMAND "${MACKY_PLUTIL}" -replace "${_name}" -string "${_edit}" "${plist}" RESULT_VARIABLE _rc OUTPUT_VARIABLE _err ERROR_VARIABLE _err)
        if(NOT _rc EQUAL 0)
            message(FATAL_ERROR "plutil could not write ${_name} in ${plist}: ${_err}")
        endif()
        set(_name "")
    endforeach()
endfunction()

if(CMAKE_SCRIPT_MODE_FILE STREQUAL CMAKE_CURRENT_LIST_FILE)
    macky_write_app_version("${PLIST}" "${GAME}")
endif()
