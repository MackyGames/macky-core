cmake_minimum_required(VERSION 3.20)

# Minimum macOS = the first with Metal 4 (macOS 26). Without it CMake passes no -mmacosx-version-min and
# the binary asks for the macOS of the Mac that built it (TheSims2.app had minos 27.2 on 2026-12-09, so it
# did not open on macOS 26). CMAKE_OSX_DEPLOYMENT_TARGET only counts before the top project(): macky-core
# alone sets it here; a game that pulls macky-core in with add_subdirectory (its project() already ran)
# gets the flag through macky_core's PUBLIC compile and link options, unless it set its own target.
set(MACKY_MACOS_MIN "26.0")
set(_macky_export_macos_min OFF)
if(NOT CMAKE_OSX_DEPLOYMENT_TARGET AND NOT CMAKE_SYSTEM_NAME STREQUAL "iOS")
    if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
        set(CMAKE_OSX_DEPLOYMENT_TARGET "${MACKY_MACOS_MIN}" CACHE STRING "Versión mínima de macOS (la primera con Metal 4)")
    else()
        set(_macky_export_macos_min ON)
    endif()
endif()

project(macky_core LANGUAGES CXX OBJCXX)

# Without a build type CMake passes no -O flag at all: a whole speed comparison of Sims 2 was lost
# that way (2026-12-02). Only when this is the top project; a game sets its own.
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR AND NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Find SDL2 (Homebrew sdl2-compat / sdl2)
find_package(PkgConfig REQUIRED)
pkg_check_modules(SDL2 REQUIRED IMPORTED_TARGET sdl2)

# macky-core's own Metal shaders, as a .metallib made at build time. The compiler comes only with full Xcode and its Metal Toolchain.
# Without it (Command Line Tools are enough for the rest) the file holds the source text, and macOS compiles it when the game opens
# (metal_library.hpp). A bundle for other people is built with the compiler.
execute_process(COMMAND xcrun -sdk macosx metal --version RESULT_VARIABLE _metal_found OUTPUT_QUIET ERROR_QUIET)
if(_metal_found EQUAL 0)
    set(_metal_default ON)
else()
    set(_metal_default OFF)
endif()
option(MACKY_METAL_COMPILER "Compile macky-core's Metal shaders at build time (needs Xcode's Metal Toolchain)" ${_metal_default})
if(NOT MACKY_METAL_COMPILER)
    message(STATUS "Metal compiler not used: macky-core's own shaders are compiled when the game opens")
endif()

function(macky_metallib source output)
    if(MACKY_METAL_COMPILER)
        add_custom_command(OUTPUT "${output}"
            COMMAND xcrun -sdk macosx metal -c "${source}" -o "${output}.air"
            COMMAND xcrun -sdk macosx metallib "${output}.air" -o "${output}"
            DEPENDS "${source}" COMMENT "Compiling ${source}")
    else()
        add_custom_command(OUTPUT "${output}"
            COMMAND "${CMAKE_COMMAND}" -E copy "${source}" "${output}"
            DEPENDS "${source}" COMMENT "Copying ${source} (no Metal compiler)")
    endif()
endfunction()

set(METALLIB_FILE "${CMAKE_CURRENT_BINARY_DIR}/macky_basic.metallib")
set(DDRAW_METALLIB_FILE "${CMAKE_CURRENT_BINARY_DIR}/macky_ddraw_present.metallib")
macky_metallib("${CMAKE_CURRENT_SOURCE_DIR}/src/render_core/shaders/basic.metal" "${METALLIB_FILE}")
macky_metallib("${CMAKE_CURRENT_SOURCE_DIR}/src/render_core/shaders/ddraw_present.metal" "${DDRAW_METALLIB_FILE}")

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
    src/render_core/drawable_source.mm
    src/render_core/window_layer.mm
    src/render_core/direct_present.cpp
    src/render_core/window_size.mm
    src/render_core/pso_list.cpp
    src/render_core/ddraw_presenter.mm
    src/render_core/shader_aot.mm
    src/render_core/gpu/gpu_metal4.mm
    src/render_core/gpu/tessellator_tables.cpp
    src/render_core/frontends/d3d9/d3d9_to_gpu.cpp
    src/render_core/frontends/dxgi/dxgi_device.cpp
    src/render_core/frontends/dxgi/present_dump.cpp
    src/render_core/frontends/dxgi/dxgi_metal.mm
    src/render_core/frontends/d3d12/d3d12_device.cpp
    src/render_core/frontends/d3d12/d3d12_frame_trace.cpp
    src/render_core/frontends/d3d12/d3d12_root_signature.cpp
    src/render_core/frontends/d3d12/dxil_translator.cpp
    src/render_core/frontends/d3d12/hlsl_compiler_dxc.cpp
    src/render_core/d3d9_device.cpp
    src/render_core/d3d9_shader_translator.cpp
    src/render_core/shader_ir_msl.cpp
    src/render_core/shader_ir_interp.cpp
    src/render_core/d3d9_softraster.cpp
    src/render_core/ddraw_blit.cpp
    src/win32_shims/win32_vfs.cpp
    src/win32_shims/win32_system.cpp
    src/win32_shims/win32_locale_data.cpp
    src/win32_shims/win32_registry.cpp
    src/win32_shims/dsound_coreaudio.cpp
    src/win32_shims/winmm.cpp
    src/win32_shims/host_dialog.cpp
    src/win32_shims/win32_keyboard.cpp
    src/win32_shims/win32_window.cpp
    src/win32_shims/win32_clipboard.mm
    src/win32_shims/host_cursor.cpp
    src/win32_shims/host_dialog.mm
    src/win32_shims/win32_ui_system.cpp
    src/x86_recomp/pe_loader.cpp
    src/x64_recomp/pe64_loader.cpp
    src/x64_recomp/x64_hybrid.cpp
    src/x64_recomp/x64_guest_math.cpp
    src/x64_recomp/x64_guest_modules.cpp
    src/x64_recomp/x64_code_capture.cpp
    src/x64_recomp/x64_lifter.cpp
    src/x64_recomp/x64_native.cpp
    src/x64_recomp/x64_concurrent.cpp
    src/x64_recomp/x64_shims_inline.cpp
    src/x64_recomp/x64_shims_crt.cpp
    src/x64_recomp/x64_shims_monitor_handle.cpp
    src/x64_recomp/x64_shims_imagehlp.cpp
    src/x64_recomp/x64_shims_sysinfo.cpp
    src/x64_recomp/x64_shims_version.cpp
    src/x64_recomp/x64_shims_osversion.cpp
    src/x64_recomp/x64_shims_winmm.cpp
    src/x64_recomp/x64_shims_xinput.cpp
    src/x64_recomp/x64_steam_isolation.cpp
    src/x64_recomp/x64_shims_com.cpp
    src/x64_recomp/x64_shims_wasapi.cpp
    src/audio/host_output_coreaudio.cpp
    src/audio/bed_output.cpp
    src/audio/spatial.cpp
    src/x64_recomp/x64_shims_winrt.cpp
    src/x64_recomp/x64_shims_msxml_sax.cpp
    src/x64_recomp/x64_shims_wic.cpp
    src/x64_recomp/x64_shims_oleaut32.cpp
    src/x64_recomp/x64_shims_bugsplat.cpp
    src/x64_recomp/x64_shims_steam_api.cpp
    src/x64_recomp/x64_shims_shell32.cpp
    src/x64_recomp/x64_shims_iphlpapi.cpp
    src/x64_recomp/x64_shims_ws2_32.cpp
    src/x64_recomp/x64_shims_bcrypt.cpp
    src/x64_recomp/x64_shims_crypt32.cpp
    src/x64_recomp/x64_shims_sspi.cpp
    src/x64_recomp/x64_shims_winhttp.cpp
    src/x64_recomp/x64_shims_wininet.cpp
    src/x64_recomp/x64_shims_win32_ops.cpp
    src/x64_recomp/x64_child_process.cpp
    src/x64_recomp/x64_shims_locale.cpp
    src/x64_recomp/x64_shims_crt_fs.cpp
    src/x64_recomp/x64_shims_crt_env.cpp
    src/x64_recomp/x64_shims_crt_convert.cpp
    src/x64_recomp/x64_shims_crt_errmsg.cpp
    src/x64_recomp/x64_shims_crt_stdio.cpp
    src/x64_recomp/x64_shims_user32_registry.cpp
    src/x64_recomp/x64_nt_registry.cpp
    src/x64_recomp/x64_shims_user32_windows.cpp
    src/x64_recomp/x64_shims_gdi32.cpp
    src/x64_recomp/x64_gdi_text.cpp
    src/x64_recomp/x64_shims_imm32.cpp
    src/x64_recomp/x64_shims_console.cpp
    src/x64_recomp/x64_printf.cpp
    src/x64_recomp/x64_paths.cpp
    src/x64_recomp/x64_files.cpp
    src/x64_recomp/x64_time.cpp
    src/x64_recomp/x64_random.cpp
    src/x64_recomp/x64_shims_msvcp140_locale.cpp
    src/x64_recomp/x64_shims_msvcp140_iostream.cpp
    src/x64_recomp/x64_shims_msvcp140_ppl.cpp
    src/x64_recomp/x64_shims_vcruntime_rtti.cpp
    src/x64_recomp/x64_shims_threadpool.cpp
    src/x64_recomp/x64_shims_fibers.cpp
    src/x64_recomp/x64_shims_win32_sysmisc.cpp
    src/x64_recomp/x64_exceptions.cpp
    src/x64_recomp/x64_d3d12_bridge.cpp
    src/x86_recomp/x86_lifter.cpp
    src/x86_recomp/x86_static_discovery.cpp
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
    src/x86_recomp/x86_shims_time.cpp
    src/x86_recomp/x86_shims_winmm_mmio.cpp
    src/x86_recomp/x86_shims_crt_printf.cpp
    src/x86_recomp/x86_shims_locale.cpp
    src/x86_recomp/x86_shims_dxdiag.cpp
    src/x86_recomp/x86_shims_ui_system.cpp
    src/x86_recomp/x86_guest_modules.cpp
    src/x86_recomp/image_snapshot.cpp
    src/x86_recomp/x86_memory_module.cpp
    src/steam_bridge/steam_bridge.cpp
    src/steam_bridge/steamclient_x86.cpp
    src/steam_bridge/steamclient_fetch.mm
    src/win32_shims/win32_cred.cpp
    src/dev_console/dev_console.cpp
    src/guion/guion.cpp
    src/guion/guion_sdl.cpp
    src/dev_console/probe_x64.cpp
    src/dev_console/dev_console_panel.mm
    src/locale/locale.cpp
    src/game_sources/game_sources.cpp
    src/install/install.cpp
    src/install/step_lines.cpp
    src/install/step_list.cpp
    src/install/copy_check.cpp
    src/install/launcher_helper.cpp
    src/install/app_update.mm
    src/reports/reports.cpp
    src/locale/locale.mm
    src/diag_export/diag_export.cpp
    src/diag_export/diag_export.mm
    src/shared_cache/shared_cache.cpp
    src/shared_cache/shared_cache.mm
    src/shared_cache/seed_update.cpp
    src/game_host/game_launch.cpp
    src/game_host/sdl_cursor.cpp
    src/game_host/close_flow.cpp
    src/game_host/game_guest.cpp
    src/game_host/game_input.cpp
    src/game_host/x86_game_host.cpp
    src/game_host/x64_game_host.cpp
    src/game_host/prepare_screen.cpp
    src/game_host/boot_screen_d3d9.cpp
    src/shared_cache/state.cpp
    src/shared_cache/ed25519.cpp
    src/prepare/prepare.cpp
    src/prepare/job_gate.cpp
    src/prepare/prepare_x64.cpp
    "${LIFTED_RUNTIME_HEADER}"
)

set_source_files_properties(
    src/render_core/metal_backend.mm
    src/render_core/drawable_source.mm
    src/render_core/window_layer.mm
    src/render_core/window_size.mm
    src/render_core/ddraw_presenter.mm
    src/render_core/shader_aot.mm
    src/render_core/frontends/dxgi/dxgi_metal.mm
    src/dev_console/dev_console_panel.mm
    src/locale/locale.mm
    src/diag_export/diag_export.mm
    src/shared_cache/shared_cache.mm
    src/steam_bridge/steamclient_fetch.mm
    src/win32_shims/host_dialog.mm
    src/win32_shims/win32_clipboard.mm
    PROPERTIES
        COMPILE_FLAGS "-fobjc-arc"
)

set_source_files_properties(
    src/render_core/gpu/gpu_metal4.mm
    src/render_core/gpu/tessellator_tables.cpp
    PROPERTIES
        COMPILE_FLAGS "-fobjc-arc -mmacosx-version-min=26.0"
)

add_dependencies(macky_core macky_shaders)

if(_macky_export_macos_min)
    target_compile_options(macky_core PUBLIC "-mmacosx-version-min=${MACKY_MACOS_MIN}")
    target_link_options(macky_core PUBLIC "-mmacosx-version-min=${MACKY_MACOS_MIN}")
endif()

# Diagnostic export (Help > "Send performance data..."): zip with deflate, build id of macky-core in info.txt.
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
    set_source_files_properties(src/render_core/gpu/tessellator_tables.cpp
        PROPERTIES INCLUDE_DIRECTORIES "${MACKY_METAL_IRCONVERTER_INCLUDE}")
    set_source_files_properties(src/render_core/frontends/d3d12/dxil_translator_msc.cpp
        PROPERTIES INCLUDE_DIRECTORIES "${MACKY_METAL_IRCONVERTER_INCLUDE}")
    set_source_files_properties(src/render_core/frontends/d3d12/dxil_translator.cpp
        PROPERTIES COMPILE_DEFINITIONS MACKY_HAS_METAL_IRCONVERTER=1)
    # Install name @rpath/libmetalirconverter.dylib: CMake adds the build-tree rpath for a library
    # linked by full path (a bundled .app must ship the dylib in Frameworks/ with its own rpath).
    # Weak: an app opens on a Mac without the converter and says that it is missing (dxil_translator.cpp).
    target_link_options(macky_core PUBLIC "SHELL:-Xlinker -weak_library -Xlinker ${MACKY_METAL_IRCONVERTER_LIB}")
    get_filename_component(_irconverter_dir "${MACKY_METAL_IRCONVERTER_LIB}" DIRECTORY)
    target_link_options(macky_core PUBLIC "SHELL:-Xlinker -rpath -Xlinker ${_irconverter_dir}")
else()
    message(STATUS "Metal Shader Converter not found: DXIL translation disabled")
endif()

# Optional: Microsoft's DirectX Shader Compiler (HLSL -> DXIL) for d3dcompiler_47.dll!D3DCompile
# (include/macky/d3d12/hlsl_compiler.hpp). Never linked: libdxcompiler is opened with dlopen at the
# first runtime compile, from $MACKY_DXC_LIB or this path. Build it outside the repo (default search:
# ../.deps/DirectXShaderCompiler/build/lib). Without it D3DCompile stays an unsupported import.
find_library(MACKY_DXC_LIB dxcompiler
    PATHS "${CMAKE_CURRENT_SOURCE_DIR}/../.deps/DirectXShaderCompiler/build/lib" NO_DEFAULT_PATH)
if(MACKY_DXC_LIB)
    message(STATUS "DirectX Shader Compiler (dlopen): ${MACKY_DXC_LIB}")
    set_source_files_properties(src/render_core/frontends/d3d12/hlsl_compiler_dxc.cpp
        PROPERTIES COMPILE_DEFINITIONS "MACKY_DXC_LIB_PATH=\"${MACKY_DXC_LIB}\"")
else()
    message(STATUS "DirectX Shader Compiler not found: D3DCompile needs MACKY_DXC_LIB at runtime")
endif()

# Optional: OpenSSL 3 (Apache 2.0), linked statically, for Schannel DTLS in the x64 SSPI shims
# (src/x64_recomp/x64_shims_sspi.cpp, PlayFab Party). Default: Homebrew's openssl@3. Without it Schannel stays a clear
# SEC_E_SECPKG_NOT_FOUND wall (logged), never a crash.
set(MACKY_OPENSSL_ROOT "/opt/homebrew/opt/openssl@3" CACHE PATH "OpenSSL 3 prefix with lib/libssl.a, lib/libcrypto.a, include/")
find_path(MACKY_OPENSSL_INCLUDE openssl/ssl.h PATHS "${MACKY_OPENSSL_ROOT}/include" NO_DEFAULT_PATH)
find_library(MACKY_OPENSSL_SSL_LIB NAMES libssl.a PATHS "${MACKY_OPENSSL_ROOT}/lib" NO_DEFAULT_PATH)
find_library(MACKY_OPENSSL_CRYPTO_LIB NAMES libcrypto.a PATHS "${MACKY_OPENSSL_ROOT}/lib" NO_DEFAULT_PATH)
if(MACKY_OPENSSL_INCLUDE AND MACKY_OPENSSL_SSL_LIB AND MACKY_OPENSSL_CRYPTO_LIB)
    message(STATUS "OpenSSL 3 (static, Schannel DTLS): ${MACKY_OPENSSL_SSL_LIB}")
    set_source_files_properties(src/x64_recomp/x64_shims_sspi.cpp PROPERTIES
        COMPILE_DEFINITIONS MACKY_HAS_OPENSSL=1 INCLUDE_DIRECTORIES "${MACKY_OPENSSL_INCLUDE}")
    target_link_libraries(macky_core PRIVATE "${MACKY_OPENSSL_SSL_LIB}" "${MACKY_OPENSSL_CRYPTO_LIB}")
else()
    message(STATUS "OpenSSL 3 not found: Schannel DTLS (SspiCli) disabled")
endif()

# ---- macky::prep: generic "Preparing the game" (include/macky/shader_prep.hpp) ----------------
# The D3D9 translator identity is a hash of its sources, regenerated whenever one of them changes
# (cmake/translator_identity.cmake): cached MSL and pipeline archives are keyed by it instead of a
# version bumped by hand.
set(MACKY_TRANSLATOR_SOURCES
    src/render_core/d3d9_shader_translator.cpp
    src/render_core/shader_ir_msl.cpp
    include/macky/d3d9_shader_translator.hpp
    include/macky/shader_ir.hpp
)
set(MACKY_TRANSLATOR_ID_HEADER "${CMAKE_CURRENT_BINARY_DIR}/generated/macky/translator_identity.hpp")
set(_macky_translator_deps "")
foreach(_f IN LISTS MACKY_TRANSLATOR_SOURCES)
    list(APPEND _macky_translator_deps "${CMAKE_CURRENT_SOURCE_DIR}/${_f}")
endforeach()
string(JOIN "|" _macky_translator_files ${MACKY_TRANSLATOR_SOURCES})
add_custom_command(
    OUTPUT "${MACKY_TRANSLATOR_ID_HEADER}"
    COMMAND "${CMAKE_COMMAND}" -DOUT="${MACKY_TRANSLATOR_ID_HEADER}" -DROOT="${CMAKE_CURRENT_SOURCE_DIR}"
            -DFILES="${_macky_translator_files}" -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/translator_identity.cmake"
    DEPENDS ${_macky_translator_deps} "${CMAKE_CURRENT_SOURCE_DIR}/cmake/translator_identity.cmake"
    COMMENT "Hashing the D3D9 translator sources (translator identity)"
)
target_sources(macky_core PRIVATE
    src/shader_prep/common.cpp
    src/shader_prep/manifest.cpp
    src/shader_prep/compile_guard.cpp
    src/shader_prep/d3d9_prep.cpp
    src/shader_prep/dxil_prep.cpp
    src/shader_prep/metal_compile.mm
    "${MACKY_TRANSLATOR_ID_HEADER}"
)
set_source_files_properties(src/shader_prep/metal_compile.mm PROPERTIES COMPILE_FLAGS "-fobjc-arc")
# ---- D3D12 pipeline list, source store and prepare step (d3d12-msc) ----
target_sources(macky_core PRIVATE src/render_core/frontends/d3d12/d3d12_pso_key.cpp
    src/render_core/frontends/d3d12/d3d12_pso_list.cpp
    src/render_core/frontends/d3d12/dxil_prep_converter.cpp
    src/render_core/frontends/d3d12/graphics_step.cpp)
# ---- end d3d12-msc ----

# Tools and tests: ON only when macky-core is the top-level project. When a game pulls it in with
# add_subdirectory they stay OFF (the game only needs the library, the shaders and
# macky_bundle_locale, which are always defined). Force them with -DMACKY_BUILD_TOOLS=ON/OFF.
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    set(_macky_main_project ON)
else()
    set(_macky_main_project OFF)
endif()
option(MACKY_BUILD_TOOLS "Compilar las herramientas de macky-core (analyze_pe, macky_recomp, d3d9_bench...)" ${_macky_main_project})
option(MACKY_BUILD_TESTS "Compilar y registrar las pruebas de macky-core (ctest)" ${_macky_main_project})
if(MACKY_BUILD_TESTS AND NOT MACKY_BUILD_TOOLS)
    message(FATAL_ERROR "MACKY_BUILD_TESTS=ON exige MACKY_BUILD_TOOLS=ON (las pruebas usan macky_pso_seed)")
endif()

# AOT: coverage-guided .text -> chunked C++ -> clang++ -> module .dylib for LoadLiftedModule.
add_executable(macky_recomp
    tools/macky_recomp.cpp
)

target_link_libraries(macky_recomp
    PRIVATE
        macky_core
)

add_executable(macky_pso_seed tools/pso_seed.cpp)
target_link_libraries(macky_pso_seed PRIVATE macky_core)

add_executable(macky_seed tools/seed.cpp)
target_link_libraries(macky_seed PRIVATE macky_core)

# A game does not build them by default, but can ask for them: cmake --build build --target macky_recomp
if(NOT MACKY_BUILD_TOOLS)
    set_target_properties(macky_recomp macky_pso_seed macky_seed PROPERTIES EXCLUDE_FROM_ALL TRUE)
endif()

if(MACKY_BUILD_TOOLS)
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



    # Differential test of the x86 interpreter against Rosetta (see tools/x86_difftest.cpp).
    add_executable(x86_difftest tools/x86_difftest.cpp)
    target_link_libraries(x86_difftest PRIVATE macky_core)
    add_executable(x86_difftest_fp tools/x86_difftest_fp.cpp)
    target_link_libraries(x86_difftest_fp PRIVATE macky_core)

    # Certifier: generated x86 forms × states, interpreter and lifter against Rosetta (tools/x86_certify.cpp).
    add_executable(x86_certify tools/x86_certify.cpp)
    target_link_libraries(x86_certify PRIVATE macky_core)
    target_compile_options(x86_certify PRIVATE -UNDEBUG)
    add_custom_command(OUTPUT ${CMAKE_BINARY_DIR}/x86_certify_native
        COMMAND ${CMAKE_CXX_COMPILER} -std=c++17 -O1 -arch x86_64 -DCERTIFY_NATIVE
                ${CMAKE_SOURCE_DIR}/tools/x86_certify.cpp -o ${CMAKE_BINARY_DIR}/x86_certify_native
        DEPENDS ${CMAKE_SOURCE_DIR}/tools/x86_certify.cpp
        COMMENT "x86_certify_native (x86_64, corre bajo Rosetta)")
    add_custom_target(x86_certify_native_bin ALL DEPENDS ${CMAKE_BINARY_DIR}/x86_certify_native)
    add_dependencies(x86_certify x86_certify_native_bin)
    # x64 certifier: x86-64 forms (REX, r8-r15) × states, interpreter and native module against Rosetta.
    # Drives a game's own FMOD Studio DLLs without the game (sound on the default output, mixer health).
    add_executable(x64_fmod_probe tools/x64_fmod_probe.cpp)
    target_link_libraries(x64_fmod_probe PRIVATE macky_core)

    add_executable(x64_certify tools/x64_certify.cpp)
    target_link_libraries(x64_certify PRIVATE macky_core)
    target_compile_options(x64_certify PRIVATE -UNDEBUG)
    add_custom_command(OUTPUT ${CMAKE_BINARY_DIR}/x64_certify_native
        COMMAND ${CMAKE_CXX_COMPILER} -std=c++17 -O1 -arch x86_64 -DCERTIFY_NATIVE
                ${CMAKE_SOURCE_DIR}/tools/x64_certify.cpp -o ${CMAKE_BINARY_DIR}/x64_certify_native
        DEPENDS ${CMAKE_SOURCE_DIR}/tools/x64_certify.cpp
        COMMENT "x64_certify_native (x86_64, corre bajo Rosetta)")
    add_custom_target(x64_certify_native_bin ALL DEPENDS ${CMAKE_BINARY_DIR}/x64_certify_native)
    add_dependencies(x64_certify x64_certify_native_bin)

    # Reproducible D3D9 -> Metal headless draw benchmark (see docs/medicion.md).
    add_executable(d3d9_bench tools/d3d9_bench.cpp tools/d3d9_bench_layer.mm)
    set_source_files_properties(tools/d3d9_bench_layer.mm PROPERTIES COMPILE_FLAGS "-fobjc-arc")
    target_link_libraries(d3d9_bench PRIVATE macky_core)

endif()

# --- Reusable formats (macky::formats) and generic boot screen ---
# DBPF (EA .package), BAR v6 + DXBC/hlslc (BANG), macky::boot_screen. The tests and macky_formats
# are registered further down, in the MACKY_BUILD_TOOLS / MACKY_BUILD_TESTS "formats" blocks.
target_sources(macky_core PRIVATE
    src/formats/dbpf.cpp
    src/formats/bar.cpp
    src/formats/dxbc.cpp
    src/boot_screen/boot_screen.mm
    src/boot_screen/stone_screen.mm
    src/boot_screen/loading_overlay.mm
    src/boot_screen/stone_fracture.cpp
    src/boot_screen/preview_window.mm
    src/progress/progress_plan.cpp
)
set_source_files_properties(src/boot_screen/boot_screen.mm src/boot_screen/loading_overlay.mm src/boot_screen/stone_screen.mm src/boot_screen/preview_window.mm
    PROPERTIES COMPILE_FLAGS "-fobjc-arc")
target_link_libraries(macky_core PUBLIC "-framework CoreGraphics" "-framework ImageIO" "-framework CoreText" "-framework Foundation" "-framework SystemConfiguration" "-framework Security" "-framework IOKit" icucore)

if(MACKY_BUILD_TOOLS)
    # Debug CLI: bar list|extract, dxbc info, dbpf list, shaders d3d9|dxil.
    add_executable(macky_formats tools/macky_formats.cpp)
    target_link_libraries(macky_formats PRIVATE macky_core)
    # Time of the D3D12 preparation step with the test fixtures (docs/preparacion-y-cache.md).
    add_executable(macky_prep_bench tools/prep_bench.cpp)
    target_link_libraries(macky_prep_bench PRIVATE macky_core)
    target_compile_definitions(macky_prep_bench PRIVATE
        MACKY_PREP_BENCH_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
    # Audio probe: one beep per channel of a 5.1 (FL FR C LFE Ls Rs) to hear the spatial output.
    add_executable(macky_audio_probe tools/audio_probe.cpp)
    target_link_libraries(macky_audio_probe PRIVATE macky_core)
    # Loading screen of Age of Mythology with controls (progress, stages, Reduce Motion) and its PNG captures.
    add_executable(macky_aom_loading_preview tools/aom_loading_preview.cpp)
    target_link_libraries(macky_aom_loading_preview PRIVATE macky_core)
    # Fullscreen probe: a window like a game's, native fullscreen, and whether macOS shows it
    # Direct or Composited (docs/modo-juego.md). Takes over the screen for a few seconds: manual only.
    add_executable(macky_display_probe tools/display_probe.mm)
    set_source_files_properties(tools/display_probe.mm PROPERTIES COMPILE_FLAGS "-fobjc-arc")
    target_link_libraries(macky_display_probe PRIVATE macky_core)
endif()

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

# macky_game_info_plist(<app target> CATEGORY <public.app-category.*-games>): the app's Info.plist (its
# MACOSX_BUNDLE_INFO_PLIST, or CMake's template) with LSMinimumSystemVersion = MACKY_MACOS_MIN, the
# category and LSSupportsGameMode (macOS Game Mode in native full screen; the window side is
# macky::EnableNativeFullscreen). Written at configure time into the build folder and set as the
# target's MACOSX_BUNDLE_INFO_PLIST, so the bundle has it from the first build, before any signing.
# The game's own Info.plist does not repeat these keys. See cmake/game_info_plist.cmake.
# A game with a version.txt also gets its version and its update address from cmake/app_version.cmake.
include("${CMAKE_CURRENT_LIST_DIR}/cmake/game_info_plist.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/cmake/app_version.cmake")
set_property(GLOBAL PROPERTY MACKY_MACOS_MIN "${MACKY_MACOS_MIN}")
function(macky_game_info_plist target)
    cmake_parse_arguments(ARG "" "CATEGORY" "" ${ARGN})
    if(NOT ARG_CATEGORY)
        message(FATAL_ERROR "macky_game_info_plist(${target}): falta CATEGORY (p. ej. public.app-category.simulation-games)")
    endif()
    get_target_property(_src ${target} MACOSX_BUNDLE_INFO_PLIST)
    if(NOT _src)
        set(_src "${CMAKE_ROOT}/Modules/MacOSXBundleInfo.plist.in")
    elseif(NOT IS_ABSOLUTE "${_src}")
        set(_src "${CMAKE_CURRENT_SOURCE_DIR}/${_src}")
    endif()
    get_property(_min GLOBAL PROPERTY MACKY_MACOS_MIN)
    set(_out "${CMAKE_CURRENT_BINARY_DIR}/${target}.Info.plist")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_src}")
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/version.txt")
        file(READ "${_src}" _plist)
        set(_src "${CMAKE_CURRENT_BINARY_DIR}/${target}.version.plist")
        file(WRITE "${_src}" "${_plist}")
        macky_write_app_version("${_src}" "${CMAKE_CURRENT_SOURCE_DIR}")
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/version.txt")
        if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/resources/update.cfg")
            set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/resources/update.cfg")
        endif()
    endif()
    macky_write_game_info_plist("${_src}" "${_out}" "${ARG_CATEGORY}" "${_min}")
    set_target_properties(${target} PROPERTIES MACOSX_BUNDLE_INFO_PLIST "${_out}")
endfunction()

if(MACKY_BUILD_TESTS)
    enable_testing()

    # macky_game_info_plist: the three keys land in a game's plist and in CMake's template (cmake -P).
    add_test(NAME game_info_plist COMMAND ${CMAKE_COMMAND}
        -DMACKY_CORE_DIR=${CMAKE_CURRENT_SOURCE_DIR} -DMACKY_MACOS_MIN=${MACKY_MACOS_MIN}
        -DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/test_game_info_plist
        -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_game_info_plist.cmake)
    add_test(NAME app_version COMMAND ${CMAKE_COMMAND} -DMACKY_CORE_DIR=${CMAKE_CURRENT_SOURCE_DIR}
        -DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/test_app_version -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_app_version.cmake)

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

    # Bench of small ReadFile + SetFilePointer on a read-only handle (not a test): cmake --build . --target bench_read_io
    add_executable(bench_read_io EXCLUDE_FROM_ALL tests/bench_read_io.cpp)
    target_link_libraries(bench_read_io PRIVATE macky_core)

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

    if(MACKY_METAL_COMPILER)
        add_test(NAME shader_translator COMMAND test_shader_translator)
    endif()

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
    set_tests_properties(audio_winmm PROPERTIES TIMEOUT 120)

    add_executable(test_win32_system
        tests/test_win32_system.cpp
    )

    target_link_libraries(test_win32_system
        PRIVATE
            macky_core
    )

    add_test(NAME win32_system COMMAND test_win32_system)

    add_executable(test_x86_guest_modules tests/test_x86_guest_modules.cpp)
    target_link_libraries(test_x86_guest_modules PRIVATE macky_core)
    add_test(NAME x86_guest_modules COMMAND test_x86_guest_modules $<TARGET_FILE:macky_recomp>)

    add_executable(test_x86_hybrid
        tests/test_x86_hybrid.cpp
    )

    target_link_libraries(test_x86_hybrid
        PRIVATE
            macky_core
    )
    # macky/x86_lifted_runtime.hpp (X86State) for the hand-written lifted module of the unwind test.
    target_include_directories(test_x86_hybrid PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated")

    add_test(NAME x86_hybrid COMMAND test_x86_hybrid)
    # Generated x86 forms × 16 states against Rosetta, interpreter and lifter; 77 = no Rosetta (skipped).
    add_test(NAME x86_certify COMMAND x86_certify --known ${CMAKE_SOURCE_DIR}/tools/x86_certify_known.txt
             --work ${CMAKE_BINARY_DIR}/x86_certify_work)
    set_tests_properties(x86_certify PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 600)
    # x86-64 forms × 16 states against Rosetta: x64 interpreter and X64Lifter module (docs/x64-aot.md).
    add_test(NAME x64_certify COMMAND x64_certify --work ${CMAKE_BINARY_DIR}/x64_certify_work)
    set_tests_properties(x64_certify PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 600)

    # Coverage recorder: differential against the original files, Load/merge, and the steps/s bench.
    add_executable(test_coverage_cheap tests/test_coverage_cheap.cpp)
    target_link_libraries(test_coverage_cheap PRIVATE macky_core)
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

    # macky::prep (shader_prep.hpp): runner, manifest, negative cache, crash memory, D3D9 and DXIL paths.
    add_executable(test_macky_prep tests/test_shader_prep.cpp)
    target_link_libraries(test_macky_prep PRIVATE macky_core)
    target_compile_options(test_macky_prep PRIVATE -UNDEBUG)
    add_test(NAME macky_prep COMMAND test_macky_prep)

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

    add_executable(test_dxgi_present_dump tests/test_dxgi_present_dump.cpp)
    target_link_libraries(test_dxgi_present_dump PRIVATE macky_core)
    target_compile_options(test_dxgi_present_dump PRIVATE -UNDEBUG)
    add_test(NAME dxgi_present_dump COMMAND test_dxgi_present_dump)
    set_tests_properties(dxgi_present_dump PROPERTIES TIMEOUT 60)

    add_executable(test_d3d12_queues tests/test_d3d12_queues.cpp)
    target_link_libraries(test_d3d12_queues PRIVATE macky_core)
    target_compile_options(test_d3d12_queues PRIVATE -UNDEBUG)
    add_test(NAME d3d12_queues COMMAND test_d3d12_queues)
    set_tests_properties(d3d12_queues PROPERTIES TIMEOUT 60)

    add_executable(test_d3d12_resources
        tests/test_d3d12_resources.cpp
    )

    target_link_libraries(test_d3d12_resources
        PRIVATE
            macky_core
    )

    target_compile_options(test_d3d12_resources PRIVATE -UNDEBUG)

    add_test(NAME d3d12_resources COMMAND test_d3d12_resources)

    add_executable(test_d3d12_views
        tests/test_d3d12_views.cpp
    )

    target_link_libraries(test_d3d12_views
        PRIVATE
            macky_core
    )

    target_compile_options(test_d3d12_views PRIVATE -UNDEBUG)

    add_test(NAME d3d12_views COMMAND test_d3d12_views)

    add_executable(test_d3d12_uav_clear tests/test_d3d12_uav_clear.cpp)
    target_link_libraries(test_d3d12_uav_clear PRIVATE macky_core)
    target_compile_options(test_d3d12_uav_clear PRIVATE -UNDEBUG)
    add_test(NAME d3d12_uav_clear COMMAND test_d3d12_uav_clear)
    set_tests_properties(d3d12_uav_clear PROPERTIES TIMEOUT 60)

    # ---- d3d12-msc: pipeline list, archive store, converter threads, formats ----
    # Compile guard tests: a small metallib stands in for converted shaders (no game files).
    # Without the Metal compiler it is source text, which these two tests cannot use: they are built but not registered.
    set(D3D12_GUARD_TEST_METALLIB "${CMAKE_CURRENT_BINARY_DIR}/d3d12_guard_test.metallib")
    macky_metallib("${CMAKE_CURRENT_SOURCE_DIR}/tests/d3d12_guard_test.metal" "${D3D12_GUARD_TEST_METALLIB}")
    add_executable(test_d3d12_msc tests/test_d3d12_msc.cpp "${D3D12_GUARD_TEST_METALLIB}")
    target_link_libraries(test_d3d12_msc PRIVATE macky_core)
    target_compile_options(test_d3d12_msc PRIVATE -UNDEBUG)
    target_compile_definitions(test_d3d12_msc PRIVATE MACKY_D3D12_GUARD_METALLIB="${D3D12_GUARD_TEST_METALLIB}"
        MACKY_D3D12_ROOT_BINDING_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/d3d12_root_binding")
    if(MACKY_METAL_COMPILER)
        add_test(NAME d3d12_msc COMMAND test_d3d12_msc)
    endif()
    # ---- end d3d12-msc ----

    # ---- d3d12-compute: compute, ExecuteIndirect, StartInstance (batch 4) ----
    add_executable(test_d3d12_compute tests/test_d3d12_compute.cpp)
    target_link_libraries(test_d3d12_compute PRIVATE macky_core)
    target_compile_options(test_d3d12_compute PRIVATE -UNDEBUG)
    target_compile_definitions(test_d3d12_compute PRIVATE
        MACKY_D3D12_COMPUTE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/d3d12_compute")
    add_test(NAME d3d12_compute COMMAND test_d3d12_compute)
    # ---- end d3d12-compute ----

    # ---- prep-dxil: PrepareDxil in process, pipeline refusals, compute in the prepare step ----
    add_executable(test_prep_dxil tests/test_prep_dxil.cpp "${D3D12_GUARD_TEST_METALLIB}")
    target_link_libraries(test_prep_dxil PRIVATE macky_core)
    target_compile_options(test_prep_dxil PRIVATE -UNDEBUG)
    target_compile_definitions(test_prep_dxil PRIVATE MACKY_PREP_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures"
        MACKY_D3D12_GUARD_METALLIB="${D3D12_GUARD_TEST_METALLIB}")
    if(MACKY_METAL_COMPILER)
        add_test(NAME prep_dxil COMMAND test_prep_dxil)
    endif()
    # ---- end prep-dxil ----
    add_executable(test_d3d12_concurrent_lists tests/test_d3d12_concurrent_lists.cpp)
    target_link_libraries(test_d3d12_concurrent_lists PRIVATE macky_core)
    target_compile_options(test_d3d12_concurrent_lists PRIVATE -UNDEBUG)
    target_compile_definitions(test_d3d12_concurrent_lists PRIVATE
        MACKY_D3D12_COMPUTE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/d3d12_compute")
    add_test(NAME d3d12_concurrent_lists COMMAND test_d3d12_concurrent_lists)
    set_tests_properties(d3d12_concurrent_lists PROPERTIES TIMEOUT 90)

    add_executable(test_steam_bridge
        tests/test_steam_bridge.cpp
    )

    target_link_libraries(test_steam_bridge
        PRIVATE
            macky_core
    )

    add_test(NAME steam_bridge COMMAND test_steam_bridge)

    add_executable(test_steamclient_fetch
        tests/test_steamclient_fetch.cpp
    )

    target_link_libraries(test_steamclient_fetch
        PRIVATE
            macky_core
    )
    target_compile_options(test_steamclient_fetch PRIVATE -UNDEBUG)

    add_test(NAME steamclient_fetch COMMAND test_steamclient_fetch)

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

    # X64Lifter roots (DIR64 relocation targets), decrypted-code snapshots and macky_recomp --explain on a PE32+.
    add_executable(test_x64_lifter_roots
        tests/test_x64_lifter_roots.cpp
    )
    target_link_libraries(test_x64_lifter_roots
        PRIVATE
            macky_core
    )
    target_compile_options(test_x64_lifter_roots PRIVATE -UNDEBUG)
    add_dependencies(test_x64_lifter_roots macky_recomp)
    add_test(NAME x64_lifter_roots COMMAND test_x64_lifter_roots $<TARGET_FILE:macky_recomp>)

    # x86 memory ordering of the native modules' accesses (compiles the module prelude with clang++ at run time).
    add_executable(test_x64_memory_order tests/test_x64_memory_order.cpp)
    target_link_libraries(test_x64_memory_order PRIVATE macky_core)
    target_compile_definitions(test_x64_memory_order PRIVATE MACKY_X64_RECOMP_SRC="${CMAKE_SOURCE_DIR}/src/x64_recomp")
    add_test(NAME x64_memory_order COMMAND test_x64_memory_order)
    set_tests_properties(x64_memory_order PROPERTIES RUN_SERIAL TRUE)

    # Guest threads in parallel (MACKY_THREADS=concurrent), translated with macky_recomp and interpreted.
    add_executable(test_x64_concurrent tests/test_x64_concurrent.cpp)
    target_link_libraries(test_x64_concurrent PRIVATE macky_core)
    add_dependencies(test_x64_concurrent macky_recomp)
    add_test(NAME x64_concurrent COMMAND test_x64_concurrent $<TARGET_FILE:macky_recomp>)
    set_tests_properties(x64_concurrent PROPERTIES RUN_SERIAL TRUE TIMEOUT 300)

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
    # AoMRT_s.exe real-binary cases (~60 s): `ctest -LE slow` skips them.
    add_test(NAME x64_hybrid_aom COMMAND test_x64_hybrid aom)
    set_tests_properties(x64_hybrid_aom PROPERTIES LABELS slow)

    add_executable(test_x64_d3d12_bridge
        tests/test_x64_d3d12_bridge.cpp
    )

    target_link_libraries(test_x64_d3d12_bridge
        PRIVATE
            macky_core
    )

    target_compile_options(test_x64_d3d12_bridge PRIVATE -UNDEBUG)
    target_compile_definitions(test_x64_d3d12_bridge PRIVATE
        MACKY_D3D12_ROOT_BINDING_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/d3d12_root_binding")

    add_test(NAME x64_d3d12_bridge COMMAND test_x64_d3d12_bridge)

    add_executable(test_x64_monitor_handle
        tests/test_x64_monitor_handle.cpp
    )

    target_link_libraries(test_x64_monitor_handle
        PRIVATE
            macky_core
    )

    target_compile_options(test_x64_monitor_handle PRIVATE -UNDEBUG)

    add_test(NAME x64_monitor_handle COMMAND test_x64_monitor_handle)

    add_executable(test_x64_msvcp140_locale tests/test_x64_msvcp140_locale.cpp)
    target_link_libraries(test_x64_msvcp140_locale PRIVATE macky_core)
    target_compile_options(test_x64_msvcp140_locale PRIVATE -UNDEBUG)
    add_test(NAME x64_msvcp140_locale COMMAND test_x64_msvcp140_locale)

    add_executable(test_x64_msvcp140_iostream tests/test_x64_msvcp140_iostream.cpp)
    target_link_libraries(test_x64_msvcp140_iostream PRIVATE macky_core)
    target_compile_options(test_x64_msvcp140_iostream PRIVATE -UNDEBUG)
    add_test(NAME x64_msvcp140_iostream COMMAND test_x64_msvcp140_iostream)

    add_executable(test_x64_threadpool tests/test_x64_threadpool.cpp)
    target_link_libraries(test_x64_threadpool PRIVATE macky_core)
    target_compile_options(test_x64_threadpool PRIVATE -UNDEBUG)
    add_test(NAME x64_threadpool COMMAND test_x64_threadpool)

    add_executable(test_x64_msvcp140_ppl tests/test_x64_msvcp140_ppl.cpp)
    target_link_libraries(test_x64_msvcp140_ppl PRIVATE macky_core)
    target_compile_options(test_x64_msvcp140_ppl PRIVATE -UNDEBUG)
    add_test(NAME x64_msvcp140_ppl COMMAND test_x64_msvcp140_ppl)

    add_executable(test_x64_fibers tests/test_x64_fibers.cpp)
    target_link_libraries(test_x64_fibers PRIVATE macky_core)
    target_compile_options(test_x64_fibers PRIVATE -UNDEBUG)
    add_test(NAME x64_fibers COMMAND test_x64_fibers)

    add_executable(test_x64_vcruntime_rtti tests/test_x64_vcruntime_rtti.cpp)
    target_link_libraries(test_x64_vcruntime_rtti PRIVATE macky_core)
    target_compile_options(test_x64_vcruntime_rtti PRIVATE -UNDEBUG)
    add_test(NAME x64_vcruntime_rtti COMMAND test_x64_vcruntime_rtti)

    add_executable(test_x64_crt_fs tests/test_x64_crt_fs.cpp)
    target_link_libraries(test_x64_crt_fs PRIVATE macky_core)
    target_compile_options(test_x64_crt_fs PRIVATE -UNDEBUG)
    add_test(NAME x64_crt_fs COMMAND test_x64_crt_fs)
    add_executable(test_x64_crt_env tests/test_x64_crt_env.cpp)
    target_link_libraries(test_x64_crt_env PRIVATE macky_core)
    target_compile_options(test_x64_crt_env PRIVATE -UNDEBUG)
    add_test(NAME x64_crt_env COMMAND test_x64_crt_env)
    add_executable(test_x64_crt_convert tests/test_x64_crt_convert.cpp)
    target_link_libraries(test_x64_crt_convert PRIVATE macky_core)
    target_compile_options(test_x64_crt_convert PRIVATE -UNDEBUG)
    add_test(NAME x64_crt_convert COMMAND test_x64_crt_convert)
    add_executable(test_x64_crt_stdio tests/test_x64_crt_stdio.cpp)
    target_link_libraries(test_x64_crt_stdio PRIVATE macky_core)
    target_compile_options(test_x64_crt_stdio PRIVATE -UNDEBUG)
    add_test(NAME x64_crt_stdio COMMAND test_x64_crt_stdio)

    add_executable(test_x64_version tests/test_x64_version.cpp)
    target_link_libraries(test_x64_version PRIVATE macky_core)
    target_compile_options(test_x64_version PRIVATE -UNDEBUG)
    add_test(NAME x64_version COMMAND test_x64_version)

    add_executable(test_x64_win32_sysmisc tests/test_x64_win32_sysmisc.cpp)
    target_link_libraries(test_x64_win32_sysmisc PRIVATE macky_core)
    target_compile_options(test_x64_win32_sysmisc PRIVATE -UNDEBUG)
    add_test(NAME x64_win32_sysmisc COMMAND test_x64_win32_sysmisc)

    add_executable(test_x64_osversion tests/test_x64_osversion.cpp)
    target_link_libraries(test_x64_osversion PRIVATE macky_core)
    target_compile_options(test_x64_osversion PRIVATE -UNDEBUG)
    add_test(NAME x64_osversion COMMAND test_x64_osversion)
    add_executable(test_x64_winmm tests/test_x64_winmm.cpp)
    target_link_libraries(test_x64_winmm PRIVATE macky_core)
    target_compile_options(test_x64_winmm PRIVATE -UNDEBUG)
    add_test(NAME x64_winmm COMMAND test_x64_winmm)
    add_executable(test_x64_xinput tests/test_x64_xinput.cpp)
    target_link_libraries(test_x64_xinput PRIVATE macky_core)
    target_compile_options(test_x64_xinput PRIVATE -UNDEBUG)
    add_test(NAME x64_xinput COMMAND test_x64_xinput)

    add_executable(test_x64_com tests/test_x64_com.cpp)
    target_link_libraries(test_x64_com PRIVATE macky_core)
    target_compile_options(test_x64_com PRIVATE -UNDEBUG)
    add_test(NAME x64_com COMMAND test_x64_com)

    add_executable(test_x64_wasapi tests/test_x64_wasapi.cpp)
    target_link_libraries(test_x64_wasapi PRIVATE macky_core)
    target_compile_options(test_x64_wasapi PRIVATE -UNDEBUG)
    add_test(NAME x64_wasapi COMMAND test_x64_wasapi)
    add_executable(test_x64_winrt tests/test_x64_winrt.cpp)
    target_link_libraries(test_x64_winrt PRIVATE macky_core)
    target_compile_options(test_x64_winrt PRIVATE -UNDEBUG)
    add_test(NAME x64_winrt COMMAND test_x64_winrt)

    add_executable(test_x64_ws2_32 tests/test_x64_ws2_32.cpp)
    target_link_libraries(test_x64_ws2_32 PRIVATE macky_core)
    target_compile_options(test_x64_ws2_32 PRIVATE -UNDEBUG)
    add_test(NAME x64_ws2_32 COMMAND test_x64_ws2_32)
    add_test(NAME x64_ws2_32_concurrent COMMAND test_x64_ws2_32)
    set_tests_properties(x64_ws2_32_concurrent PROPERTIES ENVIRONMENT MACKY_THREADS=concurrent)

    add_executable(test_x64_bcrypt tests/test_x64_bcrypt.cpp)
    target_link_libraries(test_x64_bcrypt PRIVATE macky_core)
    target_compile_options(test_x64_bcrypt PRIVATE -UNDEBUG)
    add_test(NAME x64_bcrypt COMMAND test_x64_bcrypt)

    add_executable(test_x64_crypt32 tests/test_x64_crypt32.cpp)
    target_link_libraries(test_x64_crypt32 PRIVATE macky_core)
    target_compile_options(test_x64_crypt32 PRIVATE -UNDEBUG)
    add_test(NAME x64_crypt32 COMMAND test_x64_crypt32)
    add_executable(test_x64_sspi tests/test_x64_sspi.cpp)
    target_link_libraries(test_x64_sspi PRIVATE macky_core)
    target_compile_options(test_x64_sspi PRIVATE -UNDEBUG)
    add_test(NAME x64_sspi COMMAND test_x64_sspi)

    add_executable(test_x64_winhttp tests/test_x64_winhttp.cpp)
    target_link_libraries(test_x64_winhttp PRIVATE macky_core)
    target_compile_options(test_x64_winhttp PRIVATE -UNDEBUG)
    add_test(NAME x64_winhttp COMMAND test_x64_winhttp)

    add_executable(test_x64_wininet tests/test_x64_wininet.cpp)
    target_link_libraries(test_x64_wininet PRIVATE macky_core)
    target_compile_options(test_x64_wininet PRIVATE -UNDEBUG)
    add_test(NAME x64_wininet COMMAND test_x64_wininet)

    add_executable(test_x64_win32_ops tests/test_x64_win32_ops.cpp)
    target_link_libraries(test_x64_win32_ops PRIVATE macky_core)
    target_compile_options(test_x64_win32_ops PRIVATE -UNDEBUG)
    add_test(NAME x64_win32_ops COMMAND test_x64_win32_ops)
    add_executable(test_x64_child_process tests/test_x64_child_process.cpp)
    target_link_libraries(test_x64_child_process PRIVATE macky_core)
    add_test(NAME x64_child_process COMMAND test_x64_child_process)
    set_tests_properties(x64_child_process PROPERTIES TIMEOUT 120)

    add_executable(test_x64_guest_math tests/test_x64_guest_math.cpp)
    target_link_libraries(test_x64_guest_math PRIVATE macky_core)
    target_compile_options(test_x64_guest_math PRIVATE -UNDEBUG)
    add_dependencies(test_x64_guest_math macky_recomp)
    add_test(NAME x64_guest_math COMMAND test_x64_guest_math $<TARGET_FILE:macky_recomp>)
    set_tests_properties(x64_guest_math PROPERTIES SKIP_RETURN_CODE 77)
    add_executable(test_x64_guest_modules tests/test_x64_guest_modules.cpp)
    target_link_libraries(test_x64_guest_modules PRIVATE macky_core)
    target_compile_options(test_x64_guest_modules PRIVATE -UNDEBUG)
    add_dependencies(test_x64_guest_modules macky_recomp)
    add_test(NAME x64_guest_modules COMMAND test_x64_guest_modules $<TARGET_FILE:macky_recomp>)

    add_executable(test_x64_msxml_sax tests/test_x64_msxml_sax.cpp)
    target_link_libraries(test_x64_msxml_sax PRIVATE macky_core)
    target_compile_options(test_x64_msxml_sax PRIVATE -UNDEBUG)
    add_test(NAME x64_msxml_sax COMMAND test_x64_msxml_sax)

    add_executable(test_x64_wic tests/test_x64_wic.cpp)
    target_link_libraries(test_x64_wic PRIVATE macky_core)
    target_compile_options(test_x64_wic PRIVATE -UNDEBUG)
    add_test(NAME x64_wic COMMAND test_x64_wic)

    add_executable(test_x64_oleaut32 tests/test_x64_oleaut32.cpp)
    target_link_libraries(test_x64_oleaut32 PRIVATE macky_core)
    target_compile_options(test_x64_oleaut32 PRIVATE -UNDEBUG)
    add_test(NAME x64_oleaut32 COMMAND test_x64_oleaut32)

    add_executable(test_x64_bugsplat tests/test_x64_bugsplat.cpp)
    target_link_libraries(test_x64_bugsplat PRIVATE macky_core)
    target_compile_options(test_x64_bugsplat PRIVATE -UNDEBUG)
    add_test(NAME x64_bugsplat COMMAND test_x64_bugsplat)

    add_executable(test_x64_steam_api tests/test_x64_steam_api.cpp)
    target_link_libraries(test_x64_steam_api PRIVATE macky_core)
    target_compile_options(test_x64_steam_api PRIVATE -UNDEBUG)
    add_test(NAME x64_steam_api COMMAND test_x64_steam_api)
    add_executable(test_x64_steam_isolation tests/test_x64_steam_isolation.cpp)
    target_link_libraries(test_x64_steam_isolation PRIVATE macky_core)
    target_compile_options(test_x64_steam_isolation PRIVATE -UNDEBUG)
    add_test(NAME x64_steam_isolation COMMAND test_x64_steam_isolation)

    add_executable(test_x64_shell32 tests/test_x64_shell32.cpp)
    target_link_libraries(test_x64_shell32 PRIVATE macky_core)
    target_compile_options(test_x64_shell32 PRIVATE -UNDEBUG)
    add_test(NAME x64_shell32 COMMAND test_x64_shell32)

    add_executable(test_x64_createfile tests/test_x64_createfile.cpp)
    target_link_libraries(test_x64_createfile PRIVATE macky_core)
    target_compile_options(test_x64_createfile PRIVATE -UNDEBUG)
    add_test(NAME x64_createfile COMMAND test_x64_createfile)
    add_executable(test_x64_core_file tests/test_x64_core_file.cpp)
    target_link_libraries(test_x64_core_file PRIVATE macky_core)
    target_compile_options(test_x64_core_file PRIVATE -UNDEBUG)
    add_test(NAME x64_core_file COMMAND test_x64_core_file)

    add_executable(test_x64_user32_registry
        tests/test_x64_user32_registry.cpp
    )

    target_link_libraries(test_x64_user32_registry
        PRIVATE
            macky_core
    )

    target_compile_options(test_x64_user32_registry PRIVATE -UNDEBUG)

    add_test(NAME x64_user32_registry COMMAND test_x64_user32_registry)

    add_executable(test_x64_user32_windows
        tests/test_x64_user32_windows.cpp
    )

    target_link_libraries(test_x64_user32_windows
        PRIVATE
            macky_core
    )

    target_compile_options(test_x64_user32_windows PRIVATE -UNDEBUG)

    add_test(NAME x64_user32_windows COMMAND test_x64_user32_windows)

    add_executable(test_x64_gdi_text
        tests/test_x64_gdi_text.cpp
    )

    target_link_libraries(test_x64_gdi_text
        PRIVATE
            macky_core
    )

    target_compile_options(test_x64_gdi_text PRIVATE -UNDEBUG)

    add_test(NAME x64_gdi_text COMMAND test_x64_gdi_text)

    add_executable(test_x64_imm32
        tests/test_x64_imm32.cpp
    )

    target_link_libraries(test_x64_imm32
        PRIVATE
            macky_core
    )

    target_compile_options(test_x64_imm32 PRIVATE -UNDEBUG)

    add_test(NAME x64_imm32 COMMAND test_x64_imm32)

    add_executable(test_x64_console
        tests/test_x64_console.cpp
    )

    target_link_libraries(test_x64_console
        PRIVATE
            macky_core
    )

    target_compile_options(test_x64_console PRIVATE -UNDEBUG)

    add_test(NAME x64_console COMMAND test_x64_console)

    add_executable(test_win32_cred
        tests/test_win32_cred.cpp
    )

    target_link_libraries(test_win32_cred
        PRIVATE
            macky_core
    )

    target_compile_options(test_win32_cred PRIVATE -UNDEBUG)

    add_test(NAME win32_cred COMMAND test_win32_cred)

    # ---- shims-k1 ----
    # Lots K1 (Fls/Tls per thread, GetFileType, FlushFileBuffers, ExitProcess) and L2 (FILETIME/SYSTEMTIME,
    # time zone, process and file times), driven by guest x86 code.
    add_executable(test_x86_shims_k1 tests/test_x86_shims_k1.cpp)
    target_link_libraries(test_x86_shims_k1 PRIVATE macky_core)
    target_compile_options(test_x86_shims_k1 PRIVATE -UNDEBUG)
    add_test(NAME x86_shims_k1 COMMAND test_x86_shims_k1)

    # ---- shims-w ----
    add_executable(test_x86_shims_wnd tests/test_x86_shims_wnd.cpp)
    target_link_libraries(test_x86_shims_wnd PRIVATE macky_core)
    target_compile_options(test_x86_shims_wnd PRIVATE -UNDEBUG)
    add_test(NAME x86_shims_wnd COMMAND test_x86_shims_wnd)

    # Tests rely on assert(); keep it active even in Release (-DNDEBUG would compile the
    # checks, and the calls inside them, away and every test would pass without running).
    # ---- shims-u1 ----
    add_executable(test_x86_shims_ui
        tests/test_x86_shims_ui.cpp
    )
    target_link_libraries(test_x86_shims_ui
        PRIVATE
            macky_core
    )
    target_include_directories(test_x86_shims_ui PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_compile_options(test_x86_shims_ui PRIVATE -UNDEBUG)
    add_test(NAME x86_shims_ui COMMAND test_x86_shims_ui)

    # ---- shims-l1 ----
    # NLS shims of the 32-bit guest (locale info, collation, code pages, date/time formats).
    add_executable(test_x86_shims_locale
        tests/test_x86_shims_locale.cpp
    )

    target_link_libraries(test_x86_shims_locale
        PRIVATE
            macky_core
    )

    target_compile_options(test_x86_shims_locale PRIVATE -UNDEBUG)

    add_test(NAME x86_shims_locale COMMAND test_x86_shims_locale)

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

    add_executable(test_dev_console
        tests/test_dev_console.cpp
    )

    target_link_libraries(test_dev_console
        PRIVATE
            macky_core
    )
    target_compile_definitions(test_dev_console PRIVATE MACKY_CORE_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")

    add_test(NAME dev_console COMMAND test_dev_console)

    # In-game test scripts (include/macky/guion.hpp): synthetic scripts with fake clocks and hooks.
    add_executable(test_guion tests/test_guion.cpp)
    target_link_libraries(test_guion PRIVATE macky_core)
    target_compile_options(test_guion PRIVATE -UNDEBUG)
    add_test(NAME guion COMMAND test_guion)

    # Localization of MackyGames' own interface (include/macky/locale.hpp). The tables in locale/ are copied into
    # each game's bundle by macky_bundle_locale() below.
    add_executable(test_locale tests/test_locale.cpp)
    target_link_libraries(test_locale PRIVATE macky_core)
    target_compile_options(test_locale PRIVATE -UNDEBUG)
    target_compile_definitions(test_locale PRIVATE MACKY_CORE_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
    add_test(NAME locale COMMAND test_locale)

    add_executable(test_host_dialog
        tests/test_host_dialog.cpp
    )

    target_link_libraries(test_host_dialog
        PRIVATE
            macky_core
    )

    target_compile_options(test_host_dialog PRIVATE -UNDEBUG)
    add_test(NAME host_dialog COMMAND test_host_dialog)

    add_executable(test_close_request tests/test_close_request.cpp)
    target_link_libraries(test_close_request PRIVATE macky_core)
    target_compile_definitions(test_close_request PRIVATE MACKY_CORE_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
    target_compile_options(test_close_request PRIVATE -UNDEBUG)
    add_test(NAME close_request COMMAND test_close_request)

    # Game host glue taken from sims2-mac (launch.cfg, per-exe names, atomic writes, input mapping).
    add_executable(test_game_host tests/test_game_host.cpp)
    target_link_libraries(test_game_host PRIVATE macky_core)
    target_compile_options(test_game_host PRIVATE -UNDEBUG)
    add_test(NAME game_host COMMAND test_game_host)

    # Guest adapters (x86 and x64) and the close flow with injected hooks: no window, no game.
    add_executable(test_close_flow tests/test_close_flow.cpp)
    target_link_libraries(test_close_flow PRIVATE macky_core)
    target_compile_options(test_close_flow PRIVATE -UNDEBUG)
    add_test(NAME close_flow COMMAND test_close_flow)

    add_executable(test_window_layer tests/test_window_layer.mm)
    set_source_files_properties(tests/test_window_layer.mm PROPERTIES COMPILE_FLAGS "-fobjc-arc")
    target_link_libraries(test_window_layer PRIVATE macky_core)
    target_compile_options(test_window_layer PRIVATE -UNDEBUG)
    add_test(NAME window_layer COMMAND test_window_layer)

    add_executable(test_window_size tests/test_window_size.cpp)
    target_link_libraries(test_window_size PRIVATE macky_core)
    target_compile_options(test_window_size PRIVATE -UNDEBUG)
    add_test(NAME window_size COMMAND test_window_size)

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

    # Sources of the user's copy (Steam libraries, bottles, discs, exe protection) + msvcrt printf of the x86 shims.
    add_executable(test_game_sources tests/test_game_sources.cpp)
    target_link_libraries(test_game_sources PRIVATE macky_core)
    target_include_directories(test_game_sources PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_compile_options(test_game_sources PRIVATE -UNDEBUG)
    add_test(NAME game_sources COMMAND test_game_sources)

    # Copying the player's game: resume, cancel, what is refused and uninstall, over synthetic folders.
    add_executable(test_install tests/test_install.cpp)
    target_link_libraries(test_install PRIVATE macky_core)
    target_compile_options(test_install PRIVATE -UNDEBUG)
    add_test(NAME install COMMAND test_install)
    add_executable(test_step_lines tests/test_step_lines.cpp)
    target_link_libraries(test_step_lines PRIVATE macky_core)
    target_compile_options(test_step_lines PRIVATE -UNDEBUG)
    add_test(NAME step_lines COMMAND test_step_lines)

    # The preparation as one list of steps: a synthetic game goes through it, stopped and killed in every step.
    add_executable(test_step_list tests/test_step_list.cpp)
    target_link_libraries(test_step_list PRIVATE macky_core)
    target_compile_options(test_step_list PRIVATE -UNDEBUG)
    add_dependencies(test_step_list macky_recomp)
    add_test(NAME step_list COMMAND test_step_list $<TARGET_FILE:macky_recomp>)

    add_executable(test_copy_check tests/test_copy_check.cpp)
    target_link_libraries(test_copy_check PRIVATE macky_core)
    target_compile_options(test_copy_check PRIVATE -UNDEBUG)
    add_test(NAME copy_check COMMAND test_copy_check)

    add_executable(test_launcher_helper tests/test_launcher_helper.cpp)
    target_link_libraries(test_launcher_helper PRIVATE macky_core)
    target_compile_options(test_launcher_helper PRIVATE -UNDEBUG)
    add_test(NAME launcher_helper COMMAND test_launcher_helper)
    add_executable(test_reports tests/test_reports.cpp)
    target_link_libraries(test_reports PRIVATE macky_core)
    target_compile_options(test_reports PRIVATE -UNDEBUG)
    add_test(NAME reports COMMAND test_reports)
    # The wizard's logic (launcher/LauncherPrepare.swift) against a pretend helper.
    find_program(MACKY_SWIFTC swiftc)
    if(MACKY_SWIFTC)
        file(GLOB MACKY_LAUNCHER_SWIFT CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/launcher/*.swift")
        add_custom_command(OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/test_launcher_wizard"
            COMMAND ${MACKY_SWIFTC} -swift-version 6 -parse-as-library -target arm64-apple-macosx26.0 ${MACKY_LAUNCHER_SWIFT}
                    "${CMAKE_CURRENT_SOURCE_DIR}/tests/launcher/test_prepare.swift" -o "${CMAKE_CURRENT_BINARY_DIR}/test_launcher_wizard"
            DEPENDS ${MACKY_LAUNCHER_SWIFT} "${CMAKE_CURRENT_SOURCE_DIR}/tests/launcher/test_prepare.swift" VERBATIM)
        add_custom_target(build_test_launcher_wizard ALL DEPENDS "${CMAKE_CURRENT_BINARY_DIR}/test_launcher_wizard")
        add_test(NAME launcher_wizard COMMAND "${CMAKE_CURRENT_BINARY_DIR}/test_launcher_wizard")
        # Download of a Steam game without Steam's client (launcher/LauncherSteamDownload.swift): parser, command, hash, a pretend tool.
        add_custom_command(OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/test_steam_download"
            COMMAND ${MACKY_SWIFTC} -swift-version 6 -parse-as-library -target arm64-apple-macosx26.0 ${MACKY_LAUNCHER_SWIFT}
                    "${CMAKE_CURRENT_SOURCE_DIR}/tests/launcher/test_steam_download.swift" -o "${CMAKE_CURRENT_BINARY_DIR}/test_steam_download"
            DEPENDS ${MACKY_LAUNCHER_SWIFT} "${CMAKE_CURRENT_SOURCE_DIR}/tests/launcher/test_steam_download.swift" VERBATIM)
        add_custom_target(build_test_steam_download ALL DEPENDS "${CMAKE_CURRENT_BINARY_DIR}/test_steam_download")
        add_test(NAME steam_download COMMAND "${CMAKE_CURRENT_BINARY_DIR}/test_steam_download")
    endif()
    add_executable(test_app_update tests/test_app_update.cpp)
    target_link_libraries(test_app_update PRIVATE macky_core)
    target_compile_options(test_app_update PRIVATE -UNDEBUG)
    add_test(NAME app_update COMMAND test_app_update)

    add_executable(test_prepare tests/test_prepare.cpp)
    target_link_libraries(test_prepare PRIVATE macky_core)
    target_compile_options(test_prepare PRIVATE -UNDEBUG)
    add_test(NAME prepare COMMAND test_prepare)

    # Formats: DBPF, BAR/DXBC/hlslc and boot screen (synthetic data only).
    foreach(_fmt_test dbpf formats_bar_dxbc boot_screen progress_plan stone_fracture)
        add_executable(test_${_fmt_test} tests/test_${_fmt_test}.cpp)
        target_link_libraries(test_${_fmt_test} PRIVATE macky_core)
        target_compile_options(test_${_fmt_test} PRIVATE -UNDEBUG)
        add_test(NAME ${_fmt_test} COMMAND test_${_fmt_test})
    endforeach()

    # Importer of friends' zips (tools/import_friend_data): needs macky_pso_seed to validate pipelines.
    find_package(Python3 COMPONENTS Interpreter)
    if(Python3_Interpreter_FOUND)
        add_test(NAME import_friend_data
            COMMAND ${Python3_EXECUTABLE} -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_import_friend_data.py"
                    "$<TARGET_FILE:macky_pso_seed>")
    endif()

    # Python tests of the tools (registered only if the file exists).
    if(Python3_Interpreter_FOUND)
        foreach(_py test_import_reports test_externas test_macky_cli test_ghidra_tools test_repo_kit test_release)
            if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/${_py}.py")
                string(REPLACE "test_" "" _py_name ${_py})
                add_test(NAME ${_py_name}
                    COMMAND ${Python3_EXECUTABLE} -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/${_py}.py"
                    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}")
            endif()
        endforeach()
    endif()
endif()

# ---- d3d12-msc: embedded Info.plist for unbundled binaries that compile Metal pipelines ----
# Metal keys its on-disk shader cache by bundle identifier; a process without a bundle shares one
# cache folder with every other unbundled process (VIvid gives its tools their own identifier;
# docs/vivid-estudio.md §8, item 7). Each target gets com.mackygames.tool.<target> in
# __TEXT,__info_plist. Only these tool/test targets, and only when they exist.
foreach(_macky_tool d3d9_bench test_gpu_metal4 test_d3d12_metal4 test_d3d12_resources test_d3d12_views test_d3d12_msc test_x64_d3d12_bridge
                    test_d3d9_to_gpu test_d3d9_gpu_vs_ref test_d3d9_msaa test_shader_aot
                    macky_prep_bench test_prep_dxil)
    if(TARGET ${_macky_tool})
        set(_macky_plist "${CMAKE_CURRENT_BINARY_DIR}/info_plist/${_macky_tool}.plist")
        file(CONFIGURE OUTPUT "${_macky_plist}" CONTENT [[<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>CFBundleIdentifier</key>
    <string>com.mackygames.tool.@_macky_tool@</string>
    <key>CFBundleName</key>
    <string>@_macky_tool@</string>
    <key>CFBundleInfoDictionaryVersion</key>
    <string>6.0</string>
</dict>
</plist>
]] @ONLY)
        target_link_options(${_macky_tool} PRIVATE "LINKER:-sectcreate,__TEXT,__info_plist,${_macky_plist}")
        set_property(TARGET ${_macky_tool} APPEND PROPERTY LINK_DEPENDS "${_macky_plist}")
    endif()
endforeach()
# ---- end d3d12-msc ----
