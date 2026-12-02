cmake_minimum_required(VERSION 3.20)
project(macky_core LANGUAGES CXX OBJCXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Find SDL2 (Homebrew sdl2-compat / sdl2)
find_package(PkgConfig REQUIRED)
pkg_check_modules(SDL2 REQUIRED IMPORTED_TARGET sdl2)

# Compile Metal shaders to .metallib at build time via xcrun
set(MSL_SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/src/render_core/shaders/basic.metal")
set(AIR_FILE "${CMAKE_CURRENT_BINARY_DIR}/basic.air")
set(METALLIB_FILE "${CMAKE_CURRENT_BINARY_DIR}/macky_basic.metallib")

add_custom_command(
    OUTPUT "${AIR_FILE}"
    COMMAND xcrun -sdk macosx metal -c "${MSL_SOURCE}" -o "${AIR_FILE}"
    DEPENDS "${MSL_SOURCE}"
    COMMENT "Compiling Metal shader basic.metal"
)

add_custom_command(
    OUTPUT "${METALLIB_FILE}"
    COMMAND xcrun -sdk macosx metallib "${AIR_FILE}" -o "${METALLIB_FILE}"
    DEPENDS "${AIR_FILE}"
    COMMENT "Linking macky_basic.metallib"
)

set(DDRAW_MSL_SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/src/render_core/shaders/ddraw_present.metal")
set(DDRAW_AIR_FILE "${CMAKE_CURRENT_BINARY_DIR}/ddraw_present.air")
set(DDRAW_METALLIB_FILE "${CMAKE_CURRENT_BINARY_DIR}/macky_ddraw_present.metallib")

add_custom_command(
    OUTPUT "${DDRAW_AIR_FILE}"
    COMMAND xcrun -sdk macosx metal -c "${DDRAW_MSL_SOURCE}" -o "${DDRAW_AIR_FILE}"
    DEPENDS "${DDRAW_MSL_SOURCE}"
    COMMENT "Compiling Metal shader ddraw_present.metal"
)

add_custom_command(
    OUTPUT "${DDRAW_METALLIB_FILE}"
    COMMAND xcrun -sdk macosx metallib "${DDRAW_AIR_FILE}" -o "${DDRAW_METALLIB_FILE}"
    DEPENDS "${DDRAW_AIR_FILE}"
    COMMENT "Linking macky_ddraw_present.metallib"
)

add_custom_target(macky_shaders ALL DEPENDS "${METALLIB_FILE}" "${DDRAW_METALLIB_FILE}")

# macky_lifted::X86State for the host side of the lifted-code bridge (x86_hybrid.cpp): the same
# RuntimePrelude() text every lifted module embeds, extracted from x86_lifter.cpp at build time.
set(LIFTED_RUNTIME_HEADER "${CMAKE_CURRENT_BINARY_DIR}/generated/macky/x86_lifted_runtime.hpp")
add_custom_command(
    OUTPUT "${LIFTED_RUNTIME_HEADER}"
    COMMAND "${CMAKE_COMMAND}" -DSRC="${CMAKE_CURRENT_SOURCE_DIR}/src/x86_recomp/x86_lifter.cpp"
            -DOUT="${LIFTED_RUNTIME_HEADER}" -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/extract_lifted_runtime.cmake"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/x86_recomp/x86_lifter.cpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/cmake/extract_lifted_runtime.cmake"
    COMMENT "Extracting macky_lifted runtime prelude"
)

add_library(macky_core STATIC
    src/render_core/metal_backend.mm
    src/render_core/pso_list.cpp
    src/render_core/ddraw_presenter.mm
    src/render_core/shader_aot.mm
    src/render_core/gpu/gpu_metal4.mm
    src/render_core/frontends/d3d9/d3d9_to_gpu.cpp
    src/render_core/frontends/dxgi/dxgi_device.cpp
    src/render_core/frontends/d3d12/d3d12_device.cpp
    src/render_core/frontends/d3d12/d3d12_root_signature.cpp
    src/render_core/frontends/d3d12/dxil_translator.cpp
    src/render_core/d3d9_device.cpp
    src/render_core/d3d9_shader_translator.cpp
    src/render_core/shader_ir_msl.cpp
    src/render_core/shader_ir_interp.cpp
    src/render_core/d3d9_softraster.cpp
    src/render_core/ddraw_blit.cpp
    src/win32_shims/win32_vfs.cpp
    src/win32_shims/win32_system.cpp
    src/win32_shims/dsound_coreaudio.cpp
    src/win32_shims/winmm.cpp
    src/win32_shims/host_dialog.cpp
    src/win32_shims/win32_keyboard.cpp
    src/win32_shims/host_dialog.mm
    src/x86_recomp/pe_loader.cpp
    src/x64_recomp/pe64_loader.cpp
    src/x64_recomp/x64_hybrid.cpp
    src/x64_recomp/x64_shims_crt.cpp
    src/x64_recomp/x64_printf.cpp
    src/x64_recomp/x64_paths.cpp
    src/x64_recomp/x64_time.cpp
    src/x64_recomp/x64_random.cpp
    src/x64_recomp/x64_d3d12_bridge.cpp
    src/x86_recomp/x86_lifter.cpp
    src/x86_recomp/x86_hybrid.cpp
    src/x86_recomp/x86_shims_kernel.cpp
    src/x86_recomp/x86_shims_win32_ui.cpp
    src/x86_recomp/x86_com.cpp
    src/x86_recomp/x86_ddraw.cpp
    src/x86_recomp/x86_dinput8.cpp
    src/x86_recomp/x86_shims_dx.cpp
    src/x86_recomp/x86_d3d9_bridge.cpp
    src/x86_recomp/x86_shims_sync.cpp
    src/x86_recomp/x86_shims_win32_wnd.cpp
    src/x86_recomp/x86_shims_kernel_misc.cpp
    src/x86_recomp/x86_shims_winmm_mmio.cpp
    src/x86_recomp/x86_shims_crt_printf.cpp
    src/x86_recomp/x86_shims_dxdiag.cpp
    src/x86_recomp/x86_guest_modules.cpp
    src/x86_recomp/image_snapshot.cpp
    src/steam_bridge/steam_bridge.cpp
    src/steam_bridge/steamclient_x86.cpp
    src/win32_shims/win32_cred.cpp
    src/dev_console/dev_console.cpp
    src/dev_console/dev_console_panel.mm
    src/locale/locale.cpp
    src/game_sources/game_sources.cpp
    src/locale/locale.mm
    src/diag_export/diag_export.cpp
    src/diag_export/diag_export.mm
    src/shared_cache/shared_cache.cpp
    src/shared_cache/shared_cache.mm
    src/shared_cache/seed_update.cpp
    src/shared_cache/state.cpp
    src/shared_cache/ed25519.cpp
    src/prepare/prepare.cpp
    "${LIFTED_RUNTIME_HEADER}"
)

set_source_files_properties(
    src/render_core/metal_backend.mm
    src/render_core/ddraw_presenter.mm
    src/render_core/shader_aot.mm
    src/dev_console/dev_console_panel.mm
    src/locale/locale.mm
    src/diag_export/diag_export.mm
    src/shared_cache/shared_cache.mm
    src/win32_shims/host_dialog.mm
    PROPERTIES
        COMPILE_FLAGS "-fobjc-arc"
)

set_source_files_properties(
    src/render_core/gpu/gpu_metal4.mm
    PROPERTIES
        COMPILE_FLAGS "-fobjc-arc -mmacosx-version-min=26.0"
)

add_dependencies(macky_core macky_shaders)

# Diagnostic export (Help > "Enviar datos de rendimiento..."): zip with deflate, build id of macky-core in info.txt.
execute_process(COMMAND git -C "${CMAKE_CURRENT_SOURCE_DIR}" rev-parse --short HEAD
    OUTPUT_VARIABLE MACKY_CORE_GIT_HASH OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
if(NOT MACKY_CORE_GIT_HASH)
    set(MACKY_CORE_GIT_HASH "unknown")
endif()
set_source_files_properties(src/diag_export/diag_export.cpp PROPERTIES
    COMPILE_DEFINITIONS "MACKY_CORE_VERSION=\"${MACKY_CORE_GIT_HASH}\"")
find_library(MACKY_ZLIB z REQUIRED)

target_include_directories(macky_core
    PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/include"
    PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
        "${CMAKE_CURRENT_BINARY_DIR}/generated"
)

target_compile_definitions(macky_core
    PRIVATE
        MACKY_METALLIB_PATH="${METALLIB_FILE}"
        MACKY_DDRAW_METALLIB_PATH="${DDRAW_METALLIB_FILE}"
)

target_link_libraries(macky_core
    PUBLIC
        PkgConfig::SDL2
        "-framework Metal"
        "-framework QuartzCore"
        "-framework Cocoa"
        "-framework AudioToolbox"
        "-framework CoreAudio"
        "${MACKY_ZLIB}"
)

# Optional: Apple Metal Shader Converter (DXIL -> Metal IR for the D3D12 path). Without it the
# build keeps the explicit "unavailable" translator (dxil_translator.cpp).
find_library(MACKY_METAL_IRCONVERTER_LIB metalirconverter PATHS /usr/local/lib)
find_path(MACKY_METAL_IRCONVERTER_INCLUDE metal_irconverter/metal_irconverter.h PATHS /usr/local/include)
if(MACKY_METAL_IRCONVERTER_LIB AND MACKY_METAL_IRCONVERTER_INCLUDE)
    message(STATUS "Metal Shader Converter: ${MACKY_METAL_IRCONVERTER_LIB}")
    target_sources(macky_core PRIVATE src/render_core/frontends/d3d12/dxil_translator_msc.cpp)
    set_source_files_properties(src/render_core/frontends/d3d12/dxil_translator_msc.cpp
        PROPERTIES INCLUDE_DIRECTORIES "${MACKY_METAL_IRCONVERTER_INCLUDE}")
    set_source_files_properties(src/render_core/frontends/d3d12/dxil_translator.cpp
        PROPERTIES COMPILE_DEFINITIONS MACKY_HAS_METAL_IRCONVERTER=1)
    # Install name @rpath/libmetalirconverter.dylib: CMake adds the build-tree rpath for a library
    # linked by full path (a bundled .app must ship the dylib in Frameworks/ with its own rpath).
    target_link_libraries(macky_core PUBLIC "${MACKY_METAL_IRCONVERTER_LIB}")
else()
    message(STATUS "Metal Shader Converter not found: DXIL translation disabled")
endif()

add_executable(hello_d3d9_triangle
    examples/hello_d3d9_triangle.cpp
)

target_link_libraries(hello_d3d9_triangle
    PRIVATE
        macky_core
)

add_executable(analyze_pe
    tools/analyze_pe.cpp
)

target_link_libraries(analyze_pe
    PRIVATE
        macky_core
)

add_executable(lift_probe
    tools/lift_probe.cpp
)

target_link_libraries(lift_probe
    PRIVATE
        macky_core
)

# AOT: coverage-guided .text -> chunked C++ -> clang++ -> module .dylib for LoadLiftedModule.
add_executable(macky_recomp
    tools/macky_recomp.cpp
)

target_link_libraries(macky_recomp
    PRIVATE
        macky_core
)

enable_testing()

add_executable(test_win32_vfs
    tests/test_win32_vfs.cpp
)

target_link_libraries(test_win32_vfs
    PRIVATE
        macky_core
)

add_test(NAME win32_vfs COMMAND test_win32_vfs)

# Bench of the game's save sequence on the file shim (not a test): cmake --build . --target bench_save_io
add_executable(bench_save_io EXCLUDE_FROM_ALL tests/bench_save_io.cpp)
target_link_libraries(bench_save_io PRIVATE macky_core)

add_executable(test_x86_recomp
    tests/test_x86_recomp.cpp
)

target_compile_definitions(test_x86_recomp
    PRIVATE
        MACKY_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
)

target_link_libraries(test_x86_recomp
    PRIVATE
        macky_core
)

add_test(NAME x86_recomp COMMAND test_x86_recomp)

add_executable(test_shader_translator
    tests/test_shader_translator.cpp
)

target_link_libraries(test_shader_translator
    PRIVATE
        macky_core
)

add_test(NAME shader_translator COMMAND test_shader_translator)

add_executable(macky_pso_seed tools/pso_seed.cpp)
target_link_libraries(macky_pso_seed PRIVATE macky_core)

add_executable(test_pso_list tests/test_pso_list.cpp)
target_link_libraries(test_pso_list PRIVATE macky_core)
target_compile_options(test_pso_list PRIVATE -UNDEBUG)
add_test(NAME pso_list COMMAND test_pso_list)

add_executable(test_shader_ir tests/test_shader_ir.cpp)
target_link_libraries(test_shader_ir PRIVATE macky_core)
target_compile_options(test_shader_ir PRIVATE -UNDEBUG)
add_test(NAME shader_ir COMMAND test_shader_ir)

add_executable(test_shader_ir_interp tests/test_shader_ir_interp.cpp)
target_link_libraries(test_shader_ir_interp PRIVATE macky_core)
target_compile_options(test_shader_ir_interp PRIVATE -UNDEBUG)
add_test(NAME shader_ir_interp COMMAND test_shader_ir_interp)

add_executable(test_audio_winmm
    tests/test_audio_winmm.cpp
)

target_link_libraries(test_audio_winmm
    PRIVATE
        macky_core
)

add_test(NAME audio_winmm COMMAND test_audio_winmm)

add_executable(test_win32_system
    tests/test_win32_system.cpp
)

target_link_libraries(test_win32_system
    PRIVATE
        macky_core
)

add_test(NAME win32_system COMMAND test_win32_system)

add_executable(test_x86_guest_modules
    tests/test_x86_guest_modules.cpp
)

target_link_libraries(test_x86_guest_modules
    PRIVATE
        macky_core
)

add_test(NAME x86_guest_modules COMMAND test_x86_guest_modules)

add_executable(test_x86_hybrid
    tests/test_x86_hybrid.cpp
)

target_link_libraries(test_x86_hybrid
    PRIVATE
        macky_core
)

add_test(NAME x86_hybrid COMMAND test_x86_hybrid)

# Coverage recorder: differential against the original files, Load/merge, and the steps/s bench.
add_executable(test_coverage_cheap
    tests/test_coverage_cheap.cpp
)

target_link_libraries(test_coverage_cheap
    PRIVATE
        macky_core
)

target_compile_options(test_coverage_cheap PRIVATE -UNDEBUG) # uses assert()
add_test(NAME coverage_cheap COMMAND test_coverage_cheap)

add_executable(test_ddraw_blit
    tests/test_ddraw_blit.cpp
)

target_link_libraries(test_ddraw_blit
    PRIVATE
        macky_core
)

add_test(NAME ddraw_blit COMMAND test_ddraw_blit)

add_executable(test_d3d9_bridge
    tests/test_d3d9_bridge.cpp
)

target_link_libraries(test_d3d9_bridge
    PRIVATE
        macky_core
)

add_test(NAME d3d9_bridge COMMAND test_d3d9_bridge)

add_executable(test_ddraw
    tests/test_ddraw.cpp
)

target_link_libraries(test_ddraw
    PRIVATE
        macky_core
)

add_test(NAME ddraw COMMAND test_ddraw)

add_executable(test_ddraw_presenter
    tests/test_ddraw_presenter.cpp
)

target_link_libraries(test_ddraw_presenter
    PRIVATE
        macky_core
)

add_test(NAME ddraw_presenter COMMAND test_ddraw_presenter)

add_executable(test_shader_aot
    tests/test_shader_aot.cpp
)

target_link_libraries(test_shader_aot
    PRIVATE
        macky_core
)

add_test(NAME shader_aot COMMAND test_shader_aot)

add_executable(test_dinput8
    tests/test_dinput8.cpp
)

target_link_libraries(test_dinput8
    PRIVATE
        macky_core
)

add_test(NAME dinput8 COMMAND test_dinput8)

add_executable(test_d3d9_to_gpu
    tests/test_d3d9_to_gpu.cpp
)

target_include_directories(test_d3d9_to_gpu
    PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
)

target_link_libraries(test_d3d9_to_gpu
    PRIVATE
        macky_core
)

add_test(NAME d3d9_to_gpu COMMAND test_d3d9_to_gpu)

add_executable(test_gpu_metal4
    tests/test_gpu_metal4.cpp
)

target_link_libraries(test_gpu_metal4
    PRIVATE
        macky_core
)

add_test(NAME gpu_metal4 COMMAND test_gpu_metal4)

add_executable(test_d3d9_gpu_vs_ref
    tests/test_d3d9_gpu_vs_ref.cpp
)

target_link_libraries(test_d3d9_gpu_vs_ref
    PRIVATE
        macky_core
)

add_test(NAME d3d9_gpu_vs_ref COMMAND test_d3d9_gpu_vs_ref)

add_executable(test_d3d9_msaa
    tests/test_d3d9_msaa.cpp
)

target_link_libraries(test_d3d9_msaa
    PRIVATE
        macky_core
)

add_test(NAME d3d9_msaa COMMAND test_d3d9_msaa)

add_executable(test_d3d12_metal4
    tests/test_d3d12_metal4.cpp
)

target_link_libraries(test_d3d12_metal4
    PRIVATE
        macky_core
)

target_compile_options(test_d3d12_metal4 PRIVATE -UNDEBUG)

add_test(NAME d3d12_metal4 COMMAND test_d3d12_metal4)

add_executable(test_steam_bridge
    tests/test_steam_bridge.cpp
)

target_link_libraries(test_steam_bridge
    PRIVATE
        macky_core
)

add_test(NAME steam_bridge COMMAND test_steam_bridge)

add_executable(test_pe64_loader
    tests/test_pe64_loader.cpp
)

target_link_libraries(test_pe64_loader
    PRIVATE
        macky_core
)

# Uses assert(), like the tests in the -UNDEBUG loop below.
target_compile_options(test_pe64_loader PRIVATE -UNDEBUG)

add_test(NAME pe64_loader COMMAND test_pe64_loader)

add_executable(test_x64_hybrid
    tests/test_x64_hybrid.cpp
)

target_link_libraries(test_x64_hybrid
    PRIVATE
        macky_core
)

# Uses assert(), like the tests in the -UNDEBUG loop below.
target_compile_options(test_x64_hybrid PRIVATE -UNDEBUG)

add_test(NAME x64_hybrid COMMAND test_x64_hybrid)

add_executable(test_x64_d3d12_bridge
    tests/test_x64_d3d12_bridge.cpp
)

target_link_libraries(test_x64_d3d12_bridge
    PRIVATE
        macky_core
)

target_compile_options(test_x64_d3d12_bridge PRIVATE -UNDEBUG)

add_test(NAME x64_d3d12_bridge COMMAND test_x64_d3d12_bridge)

add_executable(test_win32_cred
    tests/test_win32_cred.cpp
)

target_link_libraries(test_win32_cred
    PRIVATE
        macky_core
)

target_compile_options(test_win32_cred PRIVATE -UNDEBUG)

add_test(NAME win32_cred COMMAND test_win32_cred)

# Tests rely on assert(); keep it active even in Release (-DNDEBUG would compile the
# checks, and the calls inside them, away and every test would pass without running).
foreach(macky_test test_win32_vfs test_x86_recomp test_shader_translator test_audio_winmm test_win32_system test_x86_hybrid test_ddraw_blit test_d3d9_bridge test_ddraw test_ddraw_presenter test_shader_aot test_dinput8 test_d3d9_to_gpu test_gpu_metal4 test_d3d9_gpu_vs_ref test_steam_bridge test_x86_guest_modules)
    target_compile_options(${macky_test} PRIVATE -UNDEBUG)
endforeach()

add_executable(test_softraster
    tests/test_softraster.cpp
)

target_link_libraries(test_softraster
    PRIVATE
        macky_core
)

add_test(NAME softraster COMMAND test_softraster)

# Differential test of the x86 interpreter against Rosetta (see tools/x86_difftest.cpp).
add_executable(x86_difftest tools/x86_difftest.cpp)
target_link_libraries(x86_difftest PRIVATE macky_core)
add_executable(x86_difftest_fp tools/x86_difftest_fp.cpp)
target_link_libraries(x86_difftest_fp PRIVATE macky_core)

# Reproducible D3D9 -> Metal headless draw benchmark (see docs/medicion.md).
add_executable(d3d9_bench tools/d3d9_bench.cpp)
target_link_libraries(d3d9_bench PRIVATE macky_core)

add_executable(test_dev_console
    tests/test_dev_console.cpp
)

target_link_libraries(test_dev_console
    PRIVATE
        macky_core
)
target_compile_definitions(test_dev_console PRIVATE MACKY_CORE_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")

add_test(NAME dev_console COMMAND test_dev_console)

# Localization of MackyGames' own interface (include/macky/locale.hpp). The tables in locale/ are copied into
# each game's bundle by macky_bundle_locale() below.
add_executable(test_locale tests/test_locale.cpp)
target_link_libraries(test_locale PRIVATE macky_core)
target_compile_options(test_locale PRIVATE -UNDEBUG)
target_compile_definitions(test_locale PRIVATE MACKY_CORE_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
add_test(NAME locale COMMAND test_locale)

# macky_bundle_locale(<app target> [GAME_DIR <dir with <code>.strings>]): copies macky-core's tables to
# Resources/locale/macky and the game's to Resources/locale (what macky::locale::Init reads by default).
function(macky_bundle_locale target)
    cmake_parse_arguments(ARG "" "GAME_DIR" "" ${ARGN})
    set(_dest "$<TARGET_BUNDLE_CONTENT_DIR:${target}>/Resources/locale")
    file(GLOB _core_tables CONFIGURE_DEPENDS "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/locale/*.strings")
    add_custom_command(TARGET ${target} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory "${_dest}/macky"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different ${_core_tables} "${_dest}/macky"
        COMMENT "Copying macky-core locale tables into ${target}.app")
    if(ARG_GAME_DIR)
        file(GLOB _game_tables CONFIGURE_DEPENDS "${ARG_GAME_DIR}/*.strings")
        add_custom_command(TARGET ${target} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different ${_game_tables} "${_dest}"
            COMMENT "Copying game locale tables into ${target}.app")
    endif()
endfunction()

add_executable(test_host_dialog
    tests/test_host_dialog.cpp
)

target_link_libraries(test_host_dialog
    PRIVATE
        macky_core
)

target_compile_options(test_host_dialog PRIVATE -UNDEBUG)
add_test(NAME host_dialog COMMAND test_host_dialog)

add_executable(test_close_request
    tests/test_close_request.cpp
)

target_link_libraries(test_close_request
    PRIVATE
        macky_core
)

target_compile_definitions(test_close_request PRIVATE MACKY_CORE_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")

target_compile_options(test_close_request PRIVATE -UNDEBUG)
add_test(NAME close_request COMMAND test_close_request)

add_executable(test_win32_keyboard
    tests/test_win32_keyboard.cpp
)

target_link_libraries(test_win32_keyboard
    PRIVATE
        macky_core
)

target_compile_options(test_win32_keyboard PRIVATE -UNDEBUG)
add_test(NAME win32_keyboard COMMAND test_win32_keyboard)

add_executable(test_diag_export tests/test_diag_export.cpp)
target_link_libraries(test_diag_export PRIVATE macky_core)
target_compile_options(test_diag_export PRIVATE -UNDEBUG)
add_test(NAME diag_export COMMAND test_diag_export)

# Opt-in shared cache + signed seeds (include/macky/shared_cache.hpp, seed_update.hpp, ed25519.hpp).
add_executable(macky_semilla tools/semilla.cpp)
target_link_libraries(macky_semilla PRIVATE macky_core)
# Sources of the user's copy (Steam libraries, bottles, discs, exe protection) + msvcrt printf of the x86 shims.
add_executable(test_game_sources tests/test_game_sources.cpp)
target_link_libraries(test_game_sources PRIVATE macky_core)
target_include_directories(test_game_sources PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_compile_options(test_game_sources PRIVATE -UNDEBUG)
add_test(NAME game_sources COMMAND test_game_sources)

add_executable(test_ed25519 tests/test_ed25519.cpp)
target_link_libraries(test_ed25519 PRIVATE macky_core)
target_compile_options(test_ed25519 PRIVATE -UNDEBUG)
add_test(NAME ed25519 COMMAND test_ed25519)
add_executable(test_shared_cache tests/test_shared_cache.cpp)
target_link_libraries(test_shared_cache PRIVATE macky_core)
target_compile_options(test_shared_cache PRIVATE -UNDEBUG)
add_test(NAME shared_cache COMMAND test_shared_cache)
add_executable(test_seed_update tests/test_seed_update.cpp)
target_link_libraries(test_seed_update PRIVATE macky_core)
target_compile_options(test_seed_update PRIVATE -UNDEBUG)
add_test(NAME seed_update COMMAND test_seed_update)

add_executable(test_prepare tests/test_prepare.cpp)
target_link_libraries(test_prepare PRIVATE macky_core)
target_compile_options(test_prepare PRIVATE -UNDEBUG)
add_test(NAME prepare COMMAND test_prepare)

# "Preparing the game": puts macky_recomp inside <target>.app/Contents/Helpers (signed there) and,
# with COVERAGE_DIR, the coverage maps (addresses and edges only, never game bytes) into
# Resources/coverage/<sha256>/. The module itself is never packaged: it is built on the user's Mac.
function(macky_bundle_recomp target)
    cmake_parse_arguments(ARG "" "COVERAGE_DIR" "" ${ARGN})
    add_dependencies(${target} macky_recomp)
    set(_helpers "$<TARGET_BUNDLE_CONTENT_DIR:${target}>/Helpers")
    add_custom_command(TARGET ${target} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory "${_helpers}"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "$<TARGET_FILE:macky_recomp>" "${_helpers}/macky_recomp"
        COMMAND codesign --force --sign - "${_helpers}/macky_recomp"
        COMMENT "Copying and signing macky_recomp into ${target}.app/Contents/Helpers")
    if(ARG_COVERAGE_DIR AND EXISTS "${ARG_COVERAGE_DIR}")
        add_custom_command(TARGET ${target} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_directory "${ARG_COVERAGE_DIR}"
                    "$<TARGET_BUNDLE_CONTENT_DIR:${target}>/Resources/coverage"
            COMMENT "Copying coverage maps into ${target}.app")
    endif()
endfunction()

# Importer of friends' zips (tools/importar_datos_amigos.py): needs macky_pso_seed to validate pipelines.
find_package(Python3 COMPONENTS Interpreter)
if(Python3_Interpreter_FOUND)
    add_test(NAME importar_datos_amigos
        COMMAND ${Python3_EXECUTABLE} -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_importar_datos_amigos.py"
                "$<TARGET_FILE:macky_pso_seed>")
endif()
