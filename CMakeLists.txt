cmake_minimum_required(VERSION 3.22)
project(ue4ss_universal_capture VERSION 1.3.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Verified UE4SS ABI adapter profile (default matches stock Release MSVC v143+ /MD RE-UE4SS v3.x & v4.x).
set(UECAP_UE4SS_ABI_PROFILE "ue4ss_v3_msvc143_md" CACHE STRING "Target UE4SS C++ ABI profile")
set(UECAP_ABI_PROFILE_PATH "${CMAKE_SOURCE_DIR}/native/abi_profiles/${UECAP_UE4SS_ABI_PROFILE}.h")
if(NOT EXISTS "${UECAP_ABI_PROFILE_PATH}")
    message(FATAL_ERROR "Unknown UECAP_UE4SS_ABI_PROFILE='${UECAP_UE4SS_ABI_PROFILE}' (missing ${UECAP_ABI_PROFILE_PATH})")
endif()

# Dynamic CRT (/MD) matches UE4SS.dll's exact process-resident MSVCP140/VCRUNTIME140/UCRT heap
# so std::function & FCallbackOptions cross cleanly without cross-CRT allocator mismatch,
# while maintaining ZERO static or delay-load import dependency on UE4SS.dll!
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")

add_compile_definitions(
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    UNICODE
    _UNICODE
    _CRT_SECURE_NO_WARNINGS
    UECAP_ABI_PROFILE_NAME="${UECAP_UE4SS_ABI_PROFILE}"
    UECAP_ABI_PROFILE_HEADER="abi_profiles/${UECAP_UE4SS_ABI_PROFILE}.h"
)

if(MSVC)
    # Strict baseline x64 (SSE2) for all non-AVX2 TUs; any 64-bit reduction loops prone to MSVC 14.51
    # EVEX auto-vectorization carry `#pragma loop(no_vector)`, enforced by verify_pe_and_abi.py (.obj + main.dll)!
    # AVX2 + F16C + FMA kernels are strictly isolated inside native/simd_pack_avx2.cpp behind CPUID+XGETBV gates!
    add_compile_options(/W4 /WX /MP /EHsc /utf-8 /Oi /Ot)
    set_source_files_properties(native/simd_pack_avx2.cpp PROPERTIES COMPILE_OPTIONS "/arch:AVX2")
endif()

add_library(ue_capture_encoding OBJECT
    native/minhook_lite.cpp
    native/simd_pack.cpp
    native/simd_pack_avx2.cpp
    native/gpu_caps.cpp
    native/nvenc_d3d12_zerocopy.cpp
    native/encoder_pipe.cpp
)

# Precompile HLSL cs_5_0 compute shaders to embedded DXBC headers at build time so runtime
# never loads d3dcompiler_47.dll or stalls Present/pipe threads inside D3DCompile.
find_program(UECAP_FXC_EXECUTABLE
    NAMES fxc fxc.exe
    HINTS
        "$ENV{WindowsSdkDir}bin/$ENV{WindowsSDKVersion}x64"
        "$ENV{WindowsSdkDir}bin/$ENV{WindowsSDKVersion}/x64"
    REQUIRED
)
set(UECAP_SHADER_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/native/shaders")
set(UECAP_GENERATED_SHADER_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated_shaders")
file(MAKE_DIRECTORY "${UECAP_GENERATED_SHADER_DIR}")

function(uecap_compile_compute_shader out_list_var hlsl_name entry_point symbol_name out_header)
    set(out_abs "${UECAP_GENERATED_SHADER_DIR}/${out_header}")
    file(RELATIVE_PATH out_rel "${UECAP_SHADER_SOURCE_DIR}" "${out_abs}")
    set(define_args)
    foreach(def IN LISTS ARGN)
        list(APPEND define_args "/D${def}")
    endforeach()
    add_custom_command(
        OUTPUT "${out_abs}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${UECAP_GENERATED_SHADER_DIR}"
        COMMAND "${UECAP_FXC_EXECUTABLE}" /nologo /T cs_5_0 /O3 /Qstrip_debug /Qstrip_reflect /Qstrip_priv
            /E "${entry_point}" /Vn "${symbol_name}" /Fh "${out_rel}" ${define_args} "${hlsl_name}"
        WORKING_DIRECTORY "${UECAP_SHADER_SOURCE_DIR}"
        DEPENDS "${UECAP_SHADER_SOURCE_DIR}/${hlsl_name}"
        COMMENT "Compiling HLSL compute shader ${hlsl_name}:${entry_point}"
        VERBATIM
    )
    list(APPEND ${out_list_var} "${out_abs}")
    set(${out_list_var} "${${out_list_var}}" PARENT_SCOPE)
endfunction()

set(UECAP_GENERATED_SHADER_HEADERS)
uecap_compile_compute_shader(UECAP_GENERATED_SHADER_HEADERS uecap_d3d12_cs.hlsl CS_Convert           g_uecap_cs_convert            uecap_cs_convert.h)
uecap_compile_compute_shader(UECAP_GENERATED_SHADER_HEADERS uecap_d3d12_cs.hlsl CS_ConvertSemiPlanar g_uecap_cs_convert_semi_planar uecap_cs_convert_semi_planar.h SEMIPLANAR_PASS=1)
uecap_compile_compute_shader(UECAP_GENERATED_SHADER_HEADERS uecap_d3d12_cs.hlsl CS_Telemetry64       g_uecap_cs_telemetry64        uecap_cs_telemetry64.h TELEMETRY_PASS=1)
uecap_compile_compute_shader(UECAP_GENERATED_SHADER_HEADERS uecap_d3d11_cs.hlsl CS_Convert11         g_uecap_cs_convert11          uecap_cs_convert11.h ENTRY_CONVERT=1)
uecap_compile_compute_shader(UECAP_GENERATED_SHADER_HEADERS uecap_d3d11_cs.hlsl CS_Telemetry11       g_uecap_cs_telemetry11        uecap_cs_telemetry11.h ENTRY_TELEMETRY=1)

add_library(ue_capture SHARED
    $<TARGET_OBJECTS:ue_capture_encoding>
    ${UECAP_GENERATED_SHADER_HEADERS}
    native/dllmain.cpp
    native/early_observer.cpp
    native/engine_gt_controller.cpp
    native/camera_sequencer_ctl.cpp
    native/ue4ss_bridge.cpp
    native/d3d12_compute.cpp
    native/d3d12_backend.cpp
    native/d3d11_backend.cpp
    native/background_input_guard.cpp
    native/capture_window_session.cpp
    native/window_guard.cpp
    native/process_audio.cpp
    native/wav_master_writer.cpp
    native/deterministic_audio.cpp
    native/capture_manager.cpp
)

target_include_directories(ue_capture PUBLIC native)
target_include_directories(ue_capture PRIVATE "${UECAP_GENERATED_SHADER_DIR}")

# Only link core Windows OS libraries; D3D11/D3D12/DXGI/MMDevAPI/UE4SS.dll are resolved dynamically with ZERO static imports.
target_link_libraries(ue_capture PRIVATE
    kernel32
    user32
    advapi32
    uuid
)

set_target_properties(ue_capture PROPERTIES
    OUTPUT_NAME "main"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_SOURCE_DIR}/Mods/UECapture/dlls"
    RUNTIME_OUTPUT_DIRECTORY_RELEASE "${CMAKE_SOURCE_DIR}/Mods/UECapture/dlls"
    RUNTIME_OUTPUT_DIRECTORY_RELWITHDEBINFO "${CMAKE_SOURCE_DIR}/Mods/UECapture/dlls"
    RUNTIME_OUTPUT_DIRECTORY_DEBUG "${CMAKE_SOURCE_DIR}/Mods/UECapture/dlls"
)
if(MSVC)
    # Generate linker map so verify_pe_and_abi.py can audit EVERY VEX/EVEX instruction inside final main.dll!
    target_link_options(ue_capture PRIVATE "/MAP:${CMAKE_BINARY_DIR}/main.map")
endif()

add_executable(synthetic_swapchain_bench WIN32
    $<TARGET_OBJECTS:ue_capture_encoding>
    tests/nvenc_completion_bench.cpp
    tests/synthetic_swapchain_bench.cpp
)
target_include_directories(synthetic_swapchain_bench PRIVATE native)
if(MSVC)
    target_link_options(synthetic_swapchain_bench PRIVATE /ENTRY:wmainCRTStartup)
endif()
target_link_libraries(synthetic_swapchain_bench PRIVATE
    d3d11
    d3d12
    dxgi
    dxguid
    user32
    gdi32
)
set_target_properties(synthetic_swapchain_bench PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
    RUNTIME_OUTPUT_DIRECTORY_RELEASE "${CMAKE_BINARY_DIR}/bin"
)

# --- Mock UE4SS Host DLLs (5 real /MD host variants passing the UNEXEMPTED production PE/ABI verifier) ---
function(add_mock_ue4ss_host target_name def_file mode_def)
    add_library(${target_name} SHARED
        tests/mock_ue4ss_host.cpp
        ${def_file}
    )
    target_include_directories(${target_name} PRIVATE native tests)
    target_compile_definitions(${target_name} PRIVATE ${mode_def})
    set_target_properties(${target_name} PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
        RUNTIME_OUTPUT_DIRECTORY_RELEASE "${CMAKE_BINARY_DIR}/bin"
    )
endfunction()

add_mock_ue4ss_host(mock_ue4ss_exp      tests/mock_ue4ss_exp.def      MOCK_UE4SS_VARIANT=2)
add_mock_ue4ss_host(mock_ue4ss_v301_dev tests/mock_ue4ss_v301_dev.def MOCK_UE4SS_VARIANT=4)
add_mock_ue4ss_host(mock_ue4ss_v301     tests/mock_ue4ss_v301.def     MOCK_UE4SS_VARIANT=1)
add_mock_ue4ss_host(mock_ue4ss_level1   tests/mock_ue4ss_level1.def   MOCK_UE4SS_VARIANT=3)
add_mock_ue4ss_host(mock_ue4ss_bad_abi  tests/mock_ue4ss_bad_abi.def  MOCK_UE4SS_VARIANT=0)

add_library(mock_transitive_gfx_importer SHARED
    tests/mock_transitive_gfx_importer.cpp
)
target_link_libraries(mock_transitive_gfx_importer PRIVATE d3d11)
set_target_properties(mock_transitive_gfx_importer PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
    RUNTIME_OUTPUT_DIRECTORY_RELEASE "${CMAKE_BINARY_DIR}/bin"
)

add_executable(verify_game_thread_cpp
    tests/verify_game_thread_cpp.cpp
    native/engine_gt_controller.cpp
    native/capture_window_session.cpp
    native/camera_sequencer_ctl.cpp
    native/minhook_lite.cpp
)
target_include_directories(verify_game_thread_cpp PRIVATE native tests)
target_link_libraries(verify_game_thread_cpp PRIVATE kernel32 user32 gdi32 ole32 uuid)
set_target_properties(verify_game_thread_cpp PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
    RUNTIME_OUTPUT_DIRECTORY_RELEASE "${CMAKE_BINARY_DIR}/bin"
)

add_executable(verify_deterministic_audio_cpp
    tests/verify_deterministic_audio_cpp.cpp
    native/wav_master_writer.cpp
)
target_include_directories(verify_deterministic_audio_cpp PRIVATE native tests)
target_link_libraries(verify_deterministic_audio_cpp PRIVATE d3d11 dxgi kernel32 user32 gdi32 ole32 uuid)
set_target_properties(verify_deterministic_audio_cpp PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
    RUNTIME_OUTPUT_DIRECTORY_RELEASE "${CMAKE_BINARY_DIR}/bin"
)
