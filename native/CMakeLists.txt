cmake_minimum_required(VERSION 3.20)
project(ipa_runner LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Third-party sources live outside the source tree (see native/README.md).
set(IPA_DEPS_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../.build/native-deps" CACHE PATH "dynarmic, boost and miniz")
set(IPA_DYNARMIC_DIR "${IPA_DEPS_DIR}/dynarmic-a41c380" CACHE PATH "")
set(IPA_BOOST_DIR "${IPA_DEPS_DIR}/boost_1_86_0" CACHE PATH "")
set(IPA_MINIZ_DIR "${IPA_DEPS_DIR}/miniz" CACHE PATH "")

if (MSVC)
    # Symbols for --profile and crash dumps; code generation is unchanged.
    add_compile_options(/Zi)
    add_link_options(/DEBUG /OPT:REF /OPT:ICF)
endif()

# dynarmic: A64 frontend only, bundled externals, header-only Boost.
set(DYNARMIC_FRONTENDS "A64" CACHE STRING "" FORCE)
set(DYNARMIC_TESTS OFF CACHE BOOL "" FORCE)
set(DYNARMIC_USE_BUNDLED_EXTERNALS ON CACHE BOOL "" FORCE)
set(DYNARMIC_WARNINGS_AS_ERRORS OFF CACHE BOOL "" FORCE)
set(DYNARMIC_USE_PRECOMPILED_HEADERS OFF CACHE BOOL "" FORCE)
set(Boost_INCLUDE_DIR "${IPA_BOOST_DIR}" CACHE PATH "" FORCE)
set(BOOST_ROOT "${IPA_BOOST_DIR}" CACHE PATH "" FORCE)
add_subdirectory("${IPA_DYNARMIC_DIR}" dynarmic EXCLUDE_FROM_ALL)

add_library(ipa_miniz STATIC "${IPA_MINIZ_DIR}/miniz.c")
target_include_directories(ipa_miniz PUBLIC "${IPA_MINIZ_DIR}")
target_compile_definitions(ipa_miniz PUBLIC MINIZ_NO_ZLIB_COMPATIBLE_NAMES _CRT_SECURE_NO_WARNINGS)

add_executable(ipa-runner
    src/main.cpp
    src/guest_memory.cpp
    src/file_page.cpp
    src/data_file.cpp
    src/macho.cpp
    src/bundle.cpp
    src/loader.cpp
    src/hle.cpp
    src/heap.cpp
    src/cpu.cpp
    src/profiler.cpp
    src/translations.cpp
    src/guest_process.cpp
    src/libsystem.cpp
    src/dyld_cache.cpp
    src/shared_cache.cpp
    src/kernel.cpp
    src/launchd_domain.cpp
    src/mig.cpp
    src/iosurface.cpp
    src/surface_memory.cpp
    src/bsd.cpp
    src/ulock.cpp
    src/wait_set.cpp
    src/psynch_condition.cpp
    src/psynch_rwlock.cpp
    src/workqueue.cpp
    src/kqueue.cpp
    src/exec.cpp
    src/kernel_files.cpp
    src/data_volume.cpp
    src/file_locks.cpp
    src/file_poll.cpp
    src/network_calls.cpp
    src/signals.cpp
    src/process_calls.cpp
    src/network_control.cpp
    src/local_stream.cpp
    src/local_socket_calls.cpp
    src/dns_service.cpp
    src/host_network.cpp
    src/network_interfaces.cpp
    src/necp_network.cpp
    src/thread_switch.cpp
    src/host_calendar.cpp
    src/necp_client.cpp
    src/root_volume.cpp
    src/bridge.cpp
    src/display_settings.cpp
    src/dyld_pager.cpp
    src/code_signature.cpp
    src/entitlements.cpp
    src/cms_agility.cpp
)
target_link_libraries(ipa-runner PRIVATE dynarmic ipa_miniz)
set(IPA_RUNNER_OUTPUT_NAME "ipa-runner" CACHE STRING "Runner filename for staged builds")
set_target_properties(ipa-runner PROPERTIES OUTPUT_NAME "${IPA_RUNNER_OUTPUT_NAME}")
if (WIN32)
    foreach(sdk_file D3D12Core.dll d3d12SDKLayers.dll LICENSE.txt LICENSE-CODE.txt)
        configure_file("${IPA_DEPS_DIR}/agility-1.614.1/${sdk_file}" "D3D12/${sdk_file}" COPYONLY)
    endforeach()
    foreach(warp_file d3d10warp.dll LICENSE.TXT "distributable files.txt")
        configure_file("${IPA_DEPS_DIR}/warp-1.0.23/${warp_file}" "WARP/${warp_file}" COPYONLY)
    endforeach()
    target_sources(ipa-runner PRIVATE src/d3d12_sdk.cpp)
    target_sources(ipa-runner PRIVATE src/render_window.cpp src/vendor_identifier.cpp src/device_identity.cpp src/keychain.cpp src/certificate_trust.cpp src/process_clock.cpp src/task_statistics.cpp src/vm_queries.cpp src/audio_output.cpp)
    set(IPA_PVR_DIR "${IPA_DEPS_DIR}/powervr-63f0098")
    set(detex_dir "${IPA_DEPS_DIR}/detex-cab1158")
    add_library(ipa_etc STATIC src/etc.cpp "${detex_dir}/decompress-eac.c" "${detex_dir}/decompress-etc.c" "${detex_dir}/clamp.c")
    target_include_directories(ipa_etc PRIVATE "${detex_dir}")
    if(MSVC AND NOT CMAKE_C_COMPILER_ID MATCHES "Clang")
        target_compile_options(ipa_etc PRIVATE "/FI${CMAKE_CURRENT_SOURCE_DIR}/src/detex_msvc.h")
    endif()
    add_library(ipa_d3d12 STATIC src/d3d12_surface.cpp src/d3d12_overlay.cpp src/d3d12_metal.cpp src/d3d12_pipeline.cpp src/d3d12_draw.cpp src/d3d12_texture.cpp src/astc.cpp "${IPA_PVR_DIR}/PVRTDecompress.cpp")
    set(IPA_ASTC_DIR "${IPA_DEPS_DIR}/astc-encoder-5.3.0")
    file(GLOB astc_sources CONFIGURE_DEPENDS "${IPA_ASTC_DIR}/*.cpp")
    add_library(ipa_astc STATIC ${astc_sources})
    target_include_directories(ipa_astc PUBLIC "${IPA_ASTC_DIR}")
    target_compile_definitions(ipa_astc PUBLIC ASTCENC_DECOMPRESS_ONLY PRIVATE ASTCENC_SSE=41 ASTCENC_AVX=0 ASTCENC_POPCNT=1 ASTCENC_F16C=0 ASTCENC_NEON=0 ASTCENC_SVE=0)
    target_link_libraries(ipa_d3d12 PRIVATE ipa_astc ipa_etc)
    target_include_directories(ipa_d3d12 PRIVATE "${IPA_PVR_DIR}")
    target_include_directories(ipa_d3d12 PUBLIC src)
    target_link_libraries(ipa_d3d12 PUBLIC d3d12 dxgi d3dcompiler bcrypt)
    add_executable(d3d12-surface-probe ../samples/host/d3d12_surface.cpp src/guest_memory.cpp src/file_page.cpp)
    target_sources(d3d12-surface-probe PRIVATE src/d3d12_sdk.cpp)
    target_link_libraries(d3d12-surface-probe PRIVATE onecore)
    target_link_libraries(d3d12-surface-probe PRIVATE ipa_d3d12)
    target_link_libraries(ipa-runner PRIVATE bcrypt crypt32 winsqlite3 onecore ipa_d3d12 dbghelp winmm avrt ole32 ws2_32 iphlpapi dnsapi)
    add_executable(trust-cache-probe ../samples/host/trust_cache.cpp src/code_signature.cpp src/cms_agility.cpp
                   src/entitlements.cpp src/macho.cpp)
    target_include_directories(trust-cache-probe PRIVATE src "${IPA_BOOST_DIR}")
    target_compile_options(trust-cache-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    target_compile_definitions(trust-cache-probe PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX)
    target_link_libraries(trust-cache-probe PRIVATE bcrypt crypt32)
    add_executable(sparse-vm-probe ../samples/host/sparse_vm.cpp src/guest_memory.cpp src/file_page.cpp)
    target_include_directories(sparse-vm-probe PRIVATE src)
    target_compile_options(sparse-vm-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    target_compile_definitions(sparse-vm-probe PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX)
    target_link_libraries(sparse-vm-probe PRIVATE psapi onecore)
    add_executable(jit-placement-probe ../samples/host/jit_placement.cpp src/guest_memory.cpp src/file_page.cpp)
    target_include_directories(jit-placement-probe PRIVATE src)
    target_compile_options(jit-placement-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    target_compile_definitions(jit-placement-probe PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX)
    target_link_libraries(jit-placement-probe PRIVATE psapi onecore)
    add_executable(memory-entry-probe ../samples/host/memory_entry.cpp src/guest_memory.cpp src/file_page.cpp)
    target_include_directories(memory-entry-probe PRIVATE src)
    target_compile_options(memory-entry-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    target_compile_definitions(memory-entry-probe PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX)
    target_link_libraries(memory-entry-probe PRIVATE psapi onecore)
    add_executable(surface-cache-probe ../samples/host/surface_cache.cpp src/surface_memory.cpp src/guest_memory.cpp src/file_page.cpp)
    target_include_directories(surface-cache-probe PRIVATE src)
    target_compile_options(surface-cache-probe PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    target_compile_definitions(surface-cache-probe PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX)
    target_link_libraries(surface-cache-probe PRIVATE psapi onecore)
    # Precompiled Metal shaders (AIR bitcode) to DXIL.
    set(air_sources src/air_module.cpp src/air_module.h src/air_stitch.cpp src/air_stitch.h src/air_to_dxil.cpp src/air_to_dxil.h src/dxil_assembler.cpp)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${air_sources})
    set(air_digest "")
    foreach(air_source ${air_sources})
        file(SHA256 "${CMAKE_CURRENT_SOURCE_DIR}/${air_source}" digest)
        string(APPEND air_digest "${digest}")
    endforeach()
    string(SHA256 air_digest "${air_digest}")
    add_library(ipa_air STATIC src/air_module.cpp src/air_stitch.cpp src/air_to_dxil.cpp src/dxil_assembler.cpp src/metallib.cpp)
    target_include_directories(ipa_air PUBLIC src)
    target_compile_options(ipa_air PUBLIC /W3 /utf-8 /permissive- /Zc:__cplusplus)
    target_compile_definitions(ipa_air PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX)
    target_sources(ipa-runner PRIVATE src/metal_library.cpp src/metal_air.cpp)
    set_source_files_properties(src/metal_air.cpp PROPERTIES COMPILE_DEFINITIONS "IPA_AIR_TRANSLATOR=\"${air_digest}\"")
    target_link_libraries(ipa-runner PRIVATE ipa_air)
    add_executable(metallib-tool tools/metallib_tool.cpp)
    target_link_libraries(metallib-tool PRIVATE ipa_air ole32)
    target_compile_definitions(metallib-tool PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX)
else()
    find_package(OpenSSL REQUIRED COMPONENTS Crypto)
    find_package(SQLite3 REQUIRED)
    target_link_libraries(ipa-runner PRIVATE OpenSSL::Crypto SQLite::SQLite3)
endif()
target_include_directories(ipa-runner PRIVATE src "${IPA_BOOST_DIR}")
set(profile_catalog "${CMAKE_CURRENT_SOURCE_DIR}/../src/display_profiles.json")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${profile_catalog}")
file(READ "${profile_catalog}" DISPLAY_PROFILES)
get_filename_component(DEV_LIBRARY_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../app" ABSOLUTE)
configure_file(src/display_profiles.h.in display_profiles.h @ONLY)
target_include_directories(ipa-runner PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
if (MSVC AND CMAKE_GENERATOR MATCHES "Ninja")
    # On localized Windows, cl /showIncludes can emit CP936 while Ninja's
    # manifest is UTF-8. Ninja then records zero header dependencies and can
    # link mutually incompatible Process/Kernel layouts after a header edit.
    file(GLOB runtime_headers CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/*.h"
         "${CMAKE_CURRENT_SOURCE_DIR}/guest/shim/*.h")
    file(GLOB runtime_sources CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp"
         "${CMAKE_CURRENT_SOURCE_DIR}/tools/*.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/../samples/host/*.cpp")
    set_property(SOURCE ${runtime_sources} APPEND PROPERTY OBJECT_DEPENDS "${runtime_headers}")
    set_property(SOURCE src/display_settings.cpp APPEND PROPERTY OBJECT_DEPENDS "${CMAKE_CURRENT_BINARY_DIR}/display_profiles.h")
endif()
if (MSVC)
    target_compile_options(ipa-runner PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    target_compile_definitions(ipa-runner PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX)
    # Guest code needs the 512 GiB reservation; large address aware is the x64 default.
else()
    target_compile_options(ipa-runner PRIVATE -Wall)
endif()

# Shared-cache inspection and dynarmic coverage scanner (route B research).
add_executable(dyld-cache-tool tools/cache_tool.cpp src/dyld_cache.cpp src/macho.cpp)
target_link_libraries(dyld-cache-tool PRIVATE dynarmic merry::mcl fmt::fmt tsl::robin_map)
target_include_directories(dyld-cache-tool PRIVATE src "${IPA_DYNARMIC_DIR}/src" "${IPA_BOOST_DIR}")
if (MSVC)
    target_compile_options(dyld-cache-tool PRIVATE /W3 /utf-8 /permissive- /Zc:__cplusplus)
    target_compile_definitions(dyld-cache-tool PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX)
endif()
