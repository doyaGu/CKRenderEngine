include_directories(${VXMATH_TOOLS_INCLUDE_DIR})
set(CMAKE_CXX_STANDARD 20)

include(CKRETestEnvironment)
ckre_isolate_test_user_config()

if (NOT TARGET gtest_main)
    include(FetchContent)
    FetchContent_Declare(
        googletest
        GIT_REPOSITORY https://github.com/google/googletest.git
        GIT_TAG v1.18.0
    )
    set(INSTALL_GTEST OFF)
    if (WIN32)
        set(gtest_force_shared_crt ON)
    endif ()
    FetchContent_MakeAvailable(googletest)
endif ()

function(ckre_configure_test_target TARGET_NAME)
    target_include_directories(${TARGET_NAME} PRIVATE
        ${CKRE_INCLUDE_DIR}
    )
    ckre_apply_diagnostic_definitions(${TARGET_NAME} PRIVATE)
    ckre_apply_platform_definitions(${TARGET_NAME} PRIVATE)
    set_target_properties(${TARGET_NAME} PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin
    )
    add_custom_command(TARGET ${TARGET_NAME} POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different
        "${CMAKE_CURRENT_SOURCE_DIR}/../src/CK2_3D.ini"
        "$<TARGET_FILE_DIR:${TARGET_NAME}>/CK2_3D.ini"
        VERBATIM
    )
    ckre_copy_runtime_dependencies(${TARGET_NAME})
endfunction()

set(CKRE_TEST_D3D12_SDK_VERSION "0" CACHE STRING
    "App-local Direct3D 12 SDK version for Windows GPU tests (0 uses the system runtime)")
if (NOT CKRE_TEST_D3D12_SDK_VERSION MATCHES "^(0|[1-9][0-9]*)$")
    message(FATAL_ERROR "CKRE_TEST_D3D12_SDK_VERSION must be an unsigned SDK version")
endif ()
if (CKRE_TEST_D3D12_SDK_VERSION AND NOT WIN32)
    message(FATAL_ERROR "App-local Direct3D 12 SDK selection requires Windows")
endif ()

function(ckre_configure_test_d3d12_sdk TARGET_NAME)
    if (WIN32 AND CKRE_TEST_D3D12_SDK_VERSION AND TARGET ${TARGET_NAME})
        target_sources(${TARGET_NAME} PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/rasterizers/D3D12SDKExports.cpp)
        target_compile_definitions(${TARGET_NAME} PRIVATE
            CKRE_TEST_D3D12_SDK_VERSION=${CKRE_TEST_D3D12_SDK_VERSION})
    endif ()
endfunction()

function(ckre_register_test TARGET_NAME)
    add_test(NAME ${TARGET_NAME} COMMAND $<TARGET_FILE:${TARGET_NAME}>)
    set_tests_properties(${TARGET_NAME} PROPERTIES TIMEOUT 60)
endfunction()

# These tests intentionally inspect the test-owned recording Context.
# Keep its private header unavailable to every other test target.
function(ckre_enable_recording_context_white_box TARGET_NAME)
    target_compile_definitions(${TARGET_NAME} PRIVATE
        CKRE_RECORDING_CONTEXT_WHITE_BOX=1
    )
endfunction()

# The recording backend is test infrastructure, not a production rasterizer.
# Keeping it in a private test library prevents it from becoming an installed
# backend or an accidental fallback implementation.
add_library(ckre_recording_support STATIC
    support/FFPRecordingContext.cpp
    support/FFPRecordingFrame.cpp
    support/FFPRecordingPresentStage.cpp
    support/FFPRecordingReadback.cpp
    support/FFPRecordingResources.cpp
    support/FFPRecordingTargets.cpp
    support/FFPRecordingTransfer.cpp
    support/CKRecordingBackend.cpp
    support/CKRecordingRasterizer.cpp
)
target_include_directories(ckre_recording_support PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/support
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/CKRasterizer/CKRasterizerLib
)
target_link_libraries(ckre_recording_support PUBLIC CKFFPLib)
target_compile_features(ckre_recording_support PRIVATE cxx_std_20)
set_target_properties(ckre_recording_support PROPERTIES FOLDER "Tests/Support")

function(ckre_add_engine_test TARGET_NAME)
    add_executable(${TARGET_NAME} ${ARGN})
    ckre_configure_test_target(${TARGET_NAME})
    target_link_libraries(${TARGET_NAME} PRIVATE CK2_3DStatic)
    ckre_register_test(${TARGET_NAME})
endfunction()

function(ckre_add_rasterizer_library_test TARGET_NAME)
    add_executable(${TARGET_NAME} ${ARGN})
    ckre_configure_test_target(${TARGET_NAME})
    target_link_libraries(${TARGET_NAME} PRIVATE CKRasterizerLib)
    ckre_register_test(${TARGET_NAME})
endfunction()

function(ckre_add_ckff_test TARGET_NAME)
    add_executable(${TARGET_NAME} ${ARGN})
    ckre_configure_test_target(${TARGET_NAME})
    target_link_libraries(${TARGET_NAME} PRIVATE CKFFPLib)
    ckre_register_test(${TARGET_NAME})
endfunction()

# Configuration and manifest-path coverage is CPU-only, with no GPU device.
if (TARGET CKSdlGpuRasterizer)
    ckre_add_ckff_test(SdlGpuConfigurationTest SdlGpuConfigurationTest.cpp
        ../src/CKRasterizer/CKSdlGpuRasterizer/Rasterizer/CKSdlGpuConfiguration.cpp
        ../src/CKRasterizer/CKSdlGpuRasterizer/Rasterizer/CKSdlGpuFFJitManifest.cpp)
    target_include_directories(SdlGpuConfigurationTest PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../src/CKRasterizer/CKSdlGpuRasterizer/Rasterizer)
    target_link_libraries(SdlGpuConfigurationTest PRIVATE gtest_main SDL3::SDL3)
endif ()

# Keep optional diagnostics enabled in a small CPU test and a separate module,
# without changing the engine's compilation policy or invoking GPU tests.
add_library(ckre_diagnostic_context_probe SHARED support/DiagnosticContextProbe.cpp
        ../src/CKRasterizer/CKRasterizerLib/CKRenderFrameCostStats.cpp)
target_link_libraries(ckre_diagnostic_context_probe PRIVATE CKRasterizerLib)
target_compile_features(ckre_diagnostic_context_probe PRIVATE cxx_std_20)
target_compile_definitions(ckre_diagnostic_context_probe PRIVATE
        CKRE_ENABLE_DEBUG_LOGGER=1 CKRE_ENABLE_FRAME_COST_STATS=1)

ckre_add_ckff_test(RenderDiagnosticContextTest RenderDiagnosticContextTest.cpp
        ../src/CKRenderPerfStats.cpp
        ../src/CKRasterizer/CKRasterizerLib/CKRenderPerfClock.cpp
        ../src/CKRasterizer/CKRasterizerLib/CKRenderFrameCostStats.cpp
        ../src/CKRasterizer/CKFFPLib/FixedFunction/CKFFDebug.cpp
        ../src/CKRasterizer/CKFFPLib/FixedFunction/CKFFDrawProbes.cpp
        ../src/CKRasterizer/CKFFPLib/FixedFunction/CKFFPipelineState.cpp
        ../src/CKRasterizer/CKFFPLib/FixedFunction/CKFixedFunctionPipeline.cpp)
get_target_property(_diagnostic_definitions RenderDiagnosticContextTest COMPILE_DEFINITIONS)
list(FILTER _diagnostic_definitions EXCLUDE REGEX "^CKRE_ENABLE_(DEBUG_LOGGER|RENDER_STATS|FRAME_COST_STATS|FFP_DIAGNOSTICS)=")
set_property(TARGET RenderDiagnosticContextTest PROPERTY COMPILE_DEFINITIONS "${_diagnostic_definitions}")
target_compile_definitions(RenderDiagnosticContextTest PRIVATE
        CKRE_ENABLE_DEBUG_LOGGER=1 CKRE_ENABLE_RENDER_STATS=1
        CKRE_ENABLE_FRAME_COST_STATS=1 CKRE_ENABLE_FFP_DIAGNOSTICS=1
        CKRE_DIAGNOSTIC_PROBE="$<TARGET_FILE:ckre_diagnostic_context_probe>")
target_include_directories(RenderDiagnosticContextTest PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src)
target_link_libraries(RenderDiagnosticContextTest PRIVATE gtest_main)
add_dependencies(RenderDiagnosticContextTest ckre_diagnostic_context_probe)

function(ckre_add_recording_white_box_test TARGET_NAME)
    add_executable(${TARGET_NAME} ${ARGN})
    ckre_configure_test_target(${TARGET_NAME})
    ckre_enable_recording_context_white_box(${TARGET_NAME})
    target_link_libraries(${TARGET_NAME} PRIVATE ckre_recording_support)
    ckre_register_test(${TARGET_NAME})
endfunction()

function(ckre_add_recording_ckff_test TARGET_NAME)
    add_executable(${TARGET_NAME} ${ARGN})
    ckre_configure_test_target(${TARGET_NAME})
    target_link_libraries(${TARGET_NAME} PRIVATE ckre_recording_support)
    ckre_register_test(${TARGET_NAME})
endfunction()

function(ckre_add_engine_recording_white_box_test TARGET_NAME)
    add_executable(${TARGET_NAME} ${ARGN})
    ckre_configure_test_target(${TARGET_NAME})
    ckre_enable_recording_context_white_box(${TARGET_NAME})
    target_link_libraries(${TARGET_NAME} PRIVATE
        CK2_3DStatic
        ckre_recording_support
    )
    ckre_register_test(${TARGET_NAME})
endfunction()

# CPU program validation and constant packing do not require a GPU device.
add_executable(test_ff_program test_ff_program.cpp)
target_link_libraries(test_ff_program PRIVATE CKFFPLib)
set_target_properties(test_ff_program PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin" FOLDER "Tests")
ckre_copy_runtime_dependencies(test_ff_program)
add_test(NAME FFProgramTests COMMAND $<TARGET_FILE:test_ff_program>)
set_tests_properties(FFProgramTests PROPERTIES TIMEOUT 60)

# The shader compiler is CPU-only as well; CK2 headers serve the harness.
function(ckre_add_shader_jit_test TARGET_NAME TEST_NAME)
    add_executable(${TARGET_NAME} ${ARGN})
    target_link_libraries(${TARGET_NAME} PRIVATE CKShaderJit)
    target_include_directories(${TARGET_NAME} PRIVATE $<TARGET_PROPERTY:CK2,INTERFACE_INCLUDE_DIRECTORIES>)
    set_target_properties(${TARGET_NAME} PROPERTIES
            RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin" FOLDER "Tests")
    ckre_copy_runtime_dependencies(${TARGET_NAME})
    add_test(NAME ${TEST_NAME} COMMAND $<TARGET_FILE:${TARGET_NAME}>)
    set_tests_properties(${TEST_NAME} PROPERTIES TIMEOUT 60)
endfunction()

ckre_add_shader_jit_test(test_shader_jit_ir ShaderJitIRTests test_shader_jit_ir.cpp)
ckre_add_shader_jit_test(test_shader_jit_spirv ShaderJitSpirvTests test_shader_jit_spirv.cpp)
if (CKRE_ENABLE_DIRECTX)
    ckre_add_shader_jit_test(test_shader_jit_dxbc ShaderJitDxbcTests test_shader_jit_dxbc.cpp)
endif ()

# Validation tests run a test target with an output directory, then check
# every shader it writes there: the Vulkan SDK validator the SPIR-V modules,
# D3D12 on WARP the DXBC containers.
find_program(CKRE_SPIRV_VAL spirv-val HINTS "$ENV{VULKAN_SDK}/Bin" "$ENV{VULKAN_SDK}/bin")
if (CKRE_ENABLE_DIRECTX)
    add_executable(shader_jit_dxbc_validator shader_jit_dxbc_validator.cpp)
    target_link_libraries(shader_jit_dxbc_validator PRIVATE CKShaderJit d3d12 dxgi d3dcompiler)
    set_target_properties(shader_jit_dxbc_validator PROPERTIES
            RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin" FOLDER "Tests")
    ckre_copy_runtime_dependencies(shader_jit_dxbc_validator)
endif ()

function(ckre_add_spirv_validation TEST_NAME TARGET_NAME OUT_NAME)
    if (NOT CKRE_SPIRV_VAL)
        return()
    endif ()
    add_test(NAME ${TEST_NAME}
        COMMAND "${CMAKE_COMMAND}"
            -DTEST=$<TARGET_FILE:${TARGET_NAME}>
            -DVALIDATOR=${CKRE_SPIRV_VAL}
            -DOUT_DIR=${CMAKE_CURRENT_BINARY_DIR}/${OUT_NAME}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/shader_jit_spirv_validation.cmake
    )
    set_tests_properties(${TEST_NAME} PROPERTIES TIMEOUT 60)
endfunction()

function(ckre_add_dxbc_validation TEST_NAME TARGET_NAME OUT_NAME)
    if (NOT TARGET shader_jit_dxbc_validator)
        return()
    endif ()
    add_test(NAME ${TEST_NAME}
        COMMAND "${CMAKE_COMMAND}"
            -DTEST=$<TARGET_FILE:${TARGET_NAME}>
            -DVALIDATOR=$<TARGET_FILE:shader_jit_dxbc_validator>
            -DOUT_DIR=${CMAKE_CURRENT_BINARY_DIR}/${OUT_NAME}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/shader_jit_dxbc_validation.cmake
    )
    set_tests_properties(${TEST_NAME} PROPERTIES TIMEOUT 60)
endfunction()

ckre_add_spirv_validation(ShaderJitSpirvValidation test_shader_jit_spirv shader_jit_spirv)
ckre_add_dxbc_validation(ShaderJitDxbcValidation test_shader_jit_dxbc shader_jit_dxbc)

find_package(Python3 3.9 COMPONENTS Interpreter REQUIRED)
if(TARGET ckre_scene_capture AND TARGET VxMath::stb)
    add_executable(scene_capture_image_tests test_scene_capture_image.cpp ../tools/scene_capture/ImageIO.cpp)
    target_include_directories(scene_capture_image_tests PRIVATE ../tools/scene_capture)
    target_link_libraries(scene_capture_image_tests PRIVATE VxMath VxMath::stb)
    target_compile_features(scene_capture_image_tests PRIVATE cxx_std_17)
    ckre_copy_runtime_dependencies(scene_capture_image_tests)
    add_test(NAME SceneCaptureImageIO COMMAND scene_capture_image_tests)
    add_test(NAME SceneCaptureSpritesTextReference
        COMMAND scene_capture_image_tests --sprites-text "${CMAKE_CURRENT_SOURCE_DIR}/reference/frames")
endif()
add_test(NAME RasterizerTraceAccounting
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_rasterizer_trace.py)
add_test(NAME VulkanTraceAccounting
    COMMAND ${Python3_EXECUTABLE} -B ${CMAKE_CURRENT_SOURCE_DIR}/vulkan_trace/test_summary.py)

# White-box conformance tests drive CKRasterizerContext through its public
# methods, then inspect test-owned Context state or recording output.
# They do not link the render engine.
function(ckre_add_recording_context_white_box_executable TARGET_NAME)
    add_executable(${TARGET_NAME} ${ARGN})
    ckre_configure_test_target(${TARGET_NAME})
    ckre_enable_recording_context_white_box(${TARGET_NAME})
    target_link_libraries(${TARGET_NAME} PRIVATE ckre_recording_support)
endfunction()

function(ckre_add_recording_context_white_box_test TARGET_NAME)
    ckre_add_recording_context_white_box_executable(${TARGET_NAME} ${ARGN})
    ckre_register_test(${TARGET_NAME})
endfunction()

add_executable(test_recording_backend test_recording_backend.cpp)
target_link_libraries(test_recording_backend PRIVATE ckre_recording_support)
set_target_properties(test_recording_backend PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
    FOLDER "Tests"
)
ckre_copy_runtime_dependencies(test_recording_backend)
add_test(NAME RecordingBackendTests COMMAND $<TARGET_FILE:test_recording_backend>)
set_tests_properties(RecordingBackendTests PROPERTIES TIMEOUT 60)

ckre_add_recording_context_white_box_test(rasterizer3_interface_tests
    test_rasterizer3_interface.cpp
)

# Recording Context internals (state forwarding into the fixed-function
# pipeline and recording device calls).
ckre_add_recording_context_white_box_test(rasterizer3_translated_tests
    test_rasterizer3_translated.cpp
)

# Deterministic CKFFPLib workload coverage.  The benchmark target is
# intentionally not registered with CTest and is never installed or staged.
ckre_add_recording_context_white_box_test(ffp_benchmark_workload_tests
    test_ffp_benchmark_workload.cpp
)

add_executable(ffp_pipeline_benchmark
    benchmark_ffp_pipeline.cpp
    support/CKBenchmarkBackend.cpp
)
ckre_configure_test_target(ffp_pipeline_benchmark)
ckre_enable_recording_context_white_box(ffp_pipeline_benchmark)
target_link_libraries(ffp_pipeline_benchmark PRIVATE ckre_recording_support)
target_compile_definitions(ffp_pipeline_benchmark PRIVATE
    CKRE_BENCHMARK_RELEASE=$<IF:$<CONFIG:Release>,1,0>
)
set_target_properties(ffp_pipeline_benchmark PROPERTIES
    FOLDER "Benchmarks"
    INTERPROCEDURAL_OPTIMIZATION_RELEASE TRUE
)

# A real SDL_gpu Release-path benchmark. It is intentionally absent from
# CTest, install and stage: it opens a visible window and writes results only
# to stdout when invoked explicitly.
if (TARGET CKSdlGpuRasterizerStatic AND TARGET SDL3::SDL3)
    add_executable(sdl_gpu_pipeline_benchmark
        rasterizers/benchmark_sdl_gpu_pipeline.cpp)
    target_include_directories(sdl_gpu_pipeline_benchmark PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}/../src/CKRasterizer/CKSdlGpuRasterizer
        ${CMAKE_CURRENT_SOURCE_DIR}/../src/CKRasterizer/CKSdlGpuRasterizer/Native
        ${CMAKE_CURRENT_SOURCE_DIR}/../src/CKRasterizer/CKSdlGpuRasterizer/Rasterizer
    )
    target_link_libraries(sdl_gpu_pipeline_benchmark PRIVATE
        CKFFPLib CKSdlGpuRasterizerStatic SDL3::SDL3)
    target_compile_definitions(sdl_gpu_pipeline_benchmark PRIVATE
        CKRE_BENCHMARK_RELEASE=$<IF:$<CONFIG:Release>,1,0>)
    set_target_properties(sdl_gpu_pipeline_benchmark PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
        FOLDER "Benchmarks"
        INTERPROCEDURAL_OPTIMIZATION_RELEASE TRUE)
    ckre_copy_runtime_dependencies(sdl_gpu_pipeline_benchmark)

    add_executable(sdl_gpu_backbuffer_benchmark
        rasterizers/benchmark_sdl_gpu_backbuffer.cpp)
    target_include_directories(sdl_gpu_backbuffer_benchmark PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../src/CKRasterizer/CKSdlGpuRasterizer
        ${CMAKE_CURRENT_SOURCE_DIR}/../src/CKRasterizer/CKSdlGpuRasterizer/Native
        ${CMAKE_CURRENT_SOURCE_DIR}/../src/CKRasterizer/CKSdlGpuRasterizer/Rasterizer
    )
    target_link_libraries(sdl_gpu_backbuffer_benchmark PRIVATE
        CKFFPLib CKSdlGpuRasterizerStatic SDL3::SDL3)
    target_compile_definitions(sdl_gpu_backbuffer_benchmark PRIVATE
        CKRE_BENCHMARK_RELEASE=$<IF:$<CONFIG:Release>,1,0>)
    set_target_properties(sdl_gpu_backbuffer_benchmark PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
        FOLDER "Benchmarks"
        INTERPROCEDURAL_OPTIMIZATION_RELEASE TRUE)
    ckre_copy_runtime_dependencies(sdl_gpu_backbuffer_benchmark)
endif ()

function(ckre_add_dx8_scene_tests backend)
    set(name scene_capture_${backend}_sprites_text_dx8)
    add_test(NAME ${name}
        COMMAND ckre_scene_capture --hidden --scene sprites_text --size 640x480 --frames 5
            --render-engine-dir $<TARGET_FILE_DIR:CK2_3D> --rasterizer ${backend}
            --sprite-text-input ${CMAKE_CURRENT_SOURCE_DIR}/reference/inputs/sprites_text.bgra
            --out ${CMAKE_BINARY_DIR}/${name}
            --compare ${CMAKE_CURRENT_SOURCE_DIR}/reference/frames/oracle
            --require-all --threshold 2 --min-pass 0.995)
    set_tests_properties(${name} PROPERTIES RUN_SERIAL TRUE TIMEOUT 120)

    set(name scene_capture_${backend}_lighting_spotlight_dx8)
    set(spotlight_mask)
    if (APPLE AND backend STREQUAL "opengl")
        list(APPEND spotlight_mask --mask-dir ${CMAKE_CURRENT_SOURCE_DIR}/reference/masks/macos-opengl)
    endif ()
    add_test(NAME ${name}
        COMMAND ckre_scene_capture --hidden --scene lighting_spotlight --size 640x480
            --frames 120 --capture-frames 1,5,30,120
            --render-engine-dir $<TARGET_FILE_DIR:CK2_3D> --rasterizer ${backend}
            --out ${CMAKE_BINARY_DIR}/${name}
            --compare ${CMAKE_CURRENT_SOURCE_DIR}/reference/frames/oracle/checkpoints
            --require-all --threshold 2 --min-pass 1 ${spotlight_mask})
    set_tests_properties(${name} PROPERTIES RUN_SERIAL TRUE TIMEOUT 120)
    if (APPLE AND backend STREQUAL "opengl")
        set_tests_properties(${name} PROPERTIES TIMEOUT 600)
    endif ()
endfunction()

# Keep the actual mixed-filter transition separate from trilinear golden replay.
# Frame 30 covers mixed min/mag near a face edge. Later frames put seams
# against the viewport boundary and the reflective sphere's silhouette.
function(ckre_add_cube_scene_tests backend)
    foreach (size IN ITEMS 640x480 1920x1080)
        foreach (frames IN ITEMS 120 420)
            set(name scene_capture_${backend}_cube_mip_dynamic)
            if (NOT (size STREQUAL "640x480" AND frames EQUAL 120))
                string(APPEND name "_${size}_${frames}")
            endif ()
            if (frames EQUAL 120)
                set(checkpoints 1,5,30,60,90,120)
            elseif (size STREQUAL "640x480")
                set(checkpoints 149,202,383,420)
            else ()
                set(checkpoints 228,355,400,405,413,416,420)
            endif ()
            add_test(NAME ${name}
                COMMAND ckre_scene_capture --hidden --scene cube_mip_dynamic --size ${size}
                    --frames ${frames} --capture-frames ${checkpoints}
                    --render-engine-dir $<TARGET_FILE_DIR:CK2_3D> --rasterizer ${backend}
                    --out ${CMAKE_BINARY_DIR}/${name})
            set_tests_properties(${name} PROPERTIES RUN_SERIAL TRUE TIMEOUT 120)
            if (APPLE AND backend STREQUAL "opengl" AND frames EQUAL 420 AND size STREQUAL "1920x1080")
                # Rosetta software GL takes over five minutes for 120 frames at this size.
                set_tests_properties(${name} PROPERTIES TIMEOUT 1800)
            elseif (frames EQUAL 420 OR (APPLE AND backend STREQUAL "opengl"))
                set_tests_properties(${name} PROPERTIES TIMEOUT 600)
            endif ()
            if (backend STREQUAL "sdlgpu")
                set_tests_properties(${name} PROPERTIES ENVIRONMENT "CKRE_SDL_GPU_FF_JIT_CACHE=0")
                # scene_capture_jit already covers the original 640x480 run.
                if (frames EQUAL 420 OR size STREQUAL "1920x1080")
                    add_test(NAME ${name}_jit
                        COMMAND "${CMAKE_COMMAND}"
                            -DPYTHON=${Python3_EXECUTABLE}
                            -DTOOL=$<TARGET_FILE:ckre_scene_capture>
                            -DENGINE_DIR=$<TARGET_FILE_DIR:CK2_3D>
                            -DOUT_DIR=${CMAKE_BINARY_DIR}/${name}_jit
                            -DCUBE_SIZE=${size} -DCUBE_CHECKPOINTS=${checkpoints}
                            -P ${CMAKE_CURRENT_SOURCE_DIR}/scene_capture_jit.cmake)
                    set_tests_properties(${name}_jit PROPERTIES RUN_SERIAL TRUE TIMEOUT 900)
                endif ()
            elseif (backend STREQUAL "opengl" AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
                set_tests_properties(${name} PROPERTIES
                    ENVIRONMENT "MESA_GL_VERSION_OVERRIDE=3.3;MESA_GLSL_VERSION_OVERRIDE=330")
            endif ()
        endforeach ()
    endforeach ()
endfunction()

# Compare every procedural scene with the frozen renderer baseline. Fonts use
# native platform rasterization, so each platform has its own reference set.
option(CKRE_TEST_GL_RUNTIME "Register OpenGL pixel tests on a desktop GL 3.3+ test host" ON)
if (TARGET ckre_scene_capture AND TARGET CKGLRasterizer AND CKRE_BUILD_SHARED AND CKRE_TEST_GL_RUNTIME)
    ckre_add_dx8_scene_tests(opengl)
    ckre_add_cube_scene_tests(opengl)
    # GL follows SDL_GPU when both providers are installed, otherwise it is driver zero.
    add_test(NAME scene_capture_opengl_driver
        COMMAND ckre_scene_capture --single --hidden --scene opaque_lit
            --render-engine-dir $<TARGET_FILE_DIR:CK2_3D>
            --driver $<TARGET_EXISTS:CKSdlGpuRasterizer>
            --out ${CMAKE_BINARY_DIR}/scene_capture_opengl_driver)
    set_tests_properties(scene_capture_opengl_driver PROPERTIES
        RUN_SERIAL TRUE TIMEOUT 120 PASS_REGULAR_EXPRESSION "driver=opengl.*wrote .*opaque_lit[.]png")
    add_custom_target(scene_capture_opengl_golden DEPENDS ckre_scene_capture CK2_3D CKGLRasterizer)
    add_test(NAME scene_capture_opengl_golden
        COMMAND "${CMAKE_COMMAND}"
            -DTOOL=$<TARGET_FILE:ckre_scene_capture>
            -DENGINE_DIR=$<TARGET_FILE_DIR:CK2_3D>
            -DGOLDEN_ROOT=${CMAKE_CURRENT_SOURCE_DIR}/reference/frames/golden
            -DOUT_DIR=${CMAKE_BINARY_DIR}/scene_capture_opengl_golden
            -P ${CMAKE_CURRENT_SOURCE_DIR}/scene_capture_opengl_golden.cmake)
    set_tests_properties(scene_capture_opengl_golden PROPERTIES RUN_SERIAL TRUE TIMEOUT 1800)
    if (APPLE)
        # Hosted macOS runners may use the Apple Software Renderer.
        set_tests_properties(scene_capture_opengl_golden PROPERTIES TIMEOUT 3600)
    endif ()
    if (CMAKE_SYSTEM_NAME STREQUAL "Linux")
        set_tests_properties(scene_capture_opengl_golden scene_capture_opengl_driver
            scene_capture_opengl_sprites_text_dx8 scene_capture_opengl_lighting_spotlight_dx8
            PROPERTIES
            ENVIRONMENT "MESA_GL_VERSION_OVERRIDE=3.3;MESA_GLSL_VERSION_OVERRIDE=330")
    endif ()
endif ()
if (TARGET ckre_scene_capture AND TARGET CKWebGPURasterizer AND CKRE_BUILD_SHARED AND CKRE_TEST_WEBGPU_RUNTIME)
    ckre_add_cube_scene_tests(webgpu)
    add_custom_target(scene_capture_webgpu_golden DEPENDS ckre_scene_capture CK2_3D CKWebGPURasterizer)
    add_test(NAME scene_capture_webgpu_golden
        COMMAND "${CMAKE_COMMAND}"
            -DTOOL=$<TARGET_FILE:ckre_scene_capture>
            -DENGINE_DIR=$<TARGET_FILE_DIR:CK2_3D>
            -DGOLDEN_ROOT=${CMAKE_CURRENT_SOURCE_DIR}/reference/frames/golden
            -DOUT_DIR=${CMAKE_BINARY_DIR}/scene_capture_webgpu_golden
            -DRASTERIZER=webgpu
            -P ${CMAKE_CURRENT_SOURCE_DIR}/scene_capture_golden.cmake)
    set_tests_properties(scene_capture_webgpu_golden PROPERTIES RUN_SERIAL TRUE TIMEOUT 1800)
endif ()
if (TARGET ckre_scene_capture AND TARGET CKSdlGpuRasterizer AND CKRE_BUILD_SHARED)
    ckre_add_dx8_scene_tests(sdlgpu)
    ckre_add_cube_scene_tests(sdlgpu)
    set_tests_properties(scene_capture_sdlgpu_sprites_text_dx8 scene_capture_sdlgpu_lighting_spotlight_dx8
        PROPERTIES ENVIRONMENT "CKRE_SDL_GPU_FF_JIT_CACHE=0")
    add_test(NAME scene_capture_golden
        COMMAND "${CMAKE_COMMAND}"
            -DTOOL=$<TARGET_FILE:ckre_scene_capture>
            -DENGINE_DIR=$<TARGET_FILE_DIR:CK2_3D>
            -DGOLDEN_ROOT=${CMAKE_CURRENT_SOURCE_DIR}/reference/frames/golden
            -DOUT_DIR=${CMAKE_BINARY_DIR}/scene_capture_golden
            -P ${CMAKE_CURRENT_SOURCE_DIR}/scene_capture_golden.cmake
    )
    # Captures never depend on a compiled program manifest of earlier runs.
    set_tests_properties(scene_capture_golden PROPERTIES
        RUN_SERIAL TRUE
        TIMEOUT 900
        ENVIRONMENT "CKRE_SDL_GPU_FF_JIT_CACHE=0"
    )

    add_test(NAME scene_capture_multiframe
        COMMAND "${CMAKE_COMMAND}"
            -DTOOL=$<TARGET_FILE:ckre_scene_capture>
            -DENGINE_DIR=$<TARGET_FILE_DIR:CK2_3D>
            -DOUT_DIR=${CMAKE_BINARY_DIR}/scene_capture_multiframe
            -P ${CMAKE_CURRENT_SOURCE_DIR}/scene_capture_multiframe.cmake
    )
    set_tests_properties(scene_capture_multiframe PROPERTIES
        RUN_SERIAL TRUE
        TIMEOUT 900
        ENVIRONMENT "CKRE_SDL_GPU_FF_JIT_CACHE=0"
    )
endif ()

ckre_add_engine_test(nvstripifier_tests
    test_nvstripifier.cpp
)

ckre_add_engine_test(meshstriper_tests
    test_meshstriper.cpp
)

ckre_add_engine_test(geometry_regression_tests
    test_geometry_regressions.cpp
)

ckre_add_engine_test(scene_graph_tests
    test_scene_graph.cpp
)

ckre_add_engine_test(serialization_tests
    SerializationTest.cpp
)

# Optional integration with a locally built Grids plugin of the same architecture.
# The regular serialization suite does not require the BuildingBlocks project.
set(CKRE_GRID_TEST_PLUGIN "" CACHE FILEPATH "Grids plugin used by runtime grid serialization tests")
if (CKRE_GRID_TEST_PLUGIN)
    if (TARGET CK2Static)
        message(FATAL_ERROR "Runtime Grids tests require shared CK2. Configure the superproject with CK2_BUILD_STATIC=OFF.")
    endif ()
    add_test(NAME grid_serialization_tests
        COMMAND $<TARGET_FILE:serialization_tests> --grid-plugin "${CKRE_GRID_TEST_PLUGIN}")
    set_tests_properties(grid_serialization_tests PROPERTIES TIMEOUT 60)
endif ()

# Asset corpus is supplied locally, never bundled or required by CTest.
add_executable(serialization_corpus_tests SerializationCorpusTest.cpp)
ckre_configure_test_target(serialization_corpus_tests)
target_link_libraries(serialization_corpus_tests PRIVATE CK2_3DStatic)

ckre_add_engine_test(ck2d_entity_tests
    test_ck2d_entity.cpp
)

ckre_add_engine_test(ckmesh_tests
    test_ckmesh.cpp
)
target_compile_definitions(ckmesh_tests PRIVATE CKRE_ENABLE_TEST_ACCESS=1)

ckre_add_engine_recording_white_box_test(cktexture_tests
    test_cktexture.cpp
)

ckre_add_engine_test(simple_mesh_test
    simple_mesh_test.cpp
)

ckre_add_engine_recording_white_box_test(material_tests
    test_material.cpp
)

ckre_add_ckff_test(draw_state_cache_tests
    test_draw_state_cache.cpp
)

ckre_add_ckff_test(ff_uniform_state_tests
    test_ff_uniform_state.cpp
)

ckre_add_ckff_test(ffp_state_matrix_tests
    test_ffp_state_matrix.cpp
)

# The native fragment JIT against the uber shaders it specializes.
ckre_add_ckff_test(ff_native_fragment_jit_tests
    test_ff_native_fragment_jit.cpp
)
# Compiling and interpreting thousands of shader variants can exceed a minute under Rosetta.
set_tests_properties(ff_native_fragment_jit_tests PROPERTIES TIMEOUT 120)
ckre_add_spirv_validation(FFNativeFragmentJitSpirvValidation ff_native_fragment_jit_tests ff_native_fragment_jit_spirv)
ckre_add_dxbc_validation(FFNativeFragmentJitDxbcValidation ff_native_fragment_jit_tests ff_native_fragment_jit_dxbc)

if (TARGET CKWebGPURasterizer)
    ckre_add_ckff_test(ShaderJitWGSLTest ShaderJitWGSLTest.cpp)
    target_compile_features(ShaderJitWGSLTest PRIVATE cxx_std_20)
endif ()

if (TARGET CKWebGPURasterizerStatic AND TARGET SDL3::SDL3 AND CKRE_TEST_WEBGPU_RUNTIME)
    ckre_add_recording_context_white_box_executable(webgpu_ffp_pixel_tests test_rasterizer3_pixels.cpp)
    target_include_directories(webgpu_ffp_pixel_tests PRIVATE
        ../src/CKRasterizer/CKWebGPURasterizer/Native
        ../src/CKRasterizer/CKWebGPURasterizer/Rasterizer)
    target_compile_definitions(webgpu_ffp_pixel_tests PRIVATE
        CKRE_PIXEL_WEBGPU=1
        $<$<PLATFORM_ID:Windows>:NOMINMAX>)
    target_link_libraries(webgpu_ffp_pixel_tests PRIVATE CKWebGPURasterizerStatic SDL3::SDL3)
    target_compile_features(webgpu_ffp_pixel_tests PRIVATE cxx_std_20)
    if (EMSCRIPTEN)
        target_link_options(webgpu_ffp_pixel_tests PRIVATE -sASYNCIFY_STACK_SIZE=1048576
            -sSTACK_SIZE=4194304 -sALLOW_MEMORY_GROWTH=1 -sEXIT_RUNTIME=1)
        # A browser with a canvas is required. The default Node emulator cannot present.
    else ()
        ckre_register_test(webgpu_ffp_pixel_tests)
        set_tests_properties(webgpu_ffp_pixel_tests PROPERTIES TIMEOUT 1800 RUN_SERIAL TRUE)
        foreach (pixel_case IN ITEMS interop samplers cube clipping readbacks buffers)
            add_test(NAME webgpu_${pixel_case}_pixel_tests COMMAND webgpu_ffp_pixel_tests --${pixel_case})
            set_tests_properties(webgpu_${pixel_case}_pixel_tests PROPERTIES TIMEOUT 1800 RUN_SERIAL TRUE)
        endforeach ()
    endif ()
endif ()

if (TARGET CKGLRasterizerStatic AND TARGET SDL3::SDL3 AND CKRE_TEST_GL_RUNTIME)
    ckre_add_recording_context_white_box_test(opengl_ffp_pixel_tests test_rasterizer3_pixels.cpp)
    target_include_directories(opengl_ffp_pixel_tests PRIVATE
        ../src/CKRasterizer/CKGLRasterizer/Native
        ../src/CKRasterizer/CKGLRasterizer/Rasterizer)
    target_compile_definitions(opengl_ffp_pixel_tests PRIVATE
        CKRE_PIXEL_OPENGL=1
        $<$<PLATFORM_ID:Windows>:NOMINMAX>)
    target_link_libraries(opengl_ffp_pixel_tests PRIVATE CKGLRasterizerStatic SDL3::SDL3)
    set_tests_properties(opengl_ffp_pixel_tests PROPERTIES TIMEOUT 1800 RUN_SERIAL TRUE)
    add_test(NAME opengl_program_cache_tests COMMAND opengl_ffp_pixel_tests --program-cache)
    foreach (pixel_case IN ITEMS samplers cube clipping readbacks buffers interop)
        add_test(NAME opengl_${pixel_case}_pixel_tests COMMAND opengl_ffp_pixel_tests --${pixel_case})
        set_tests_properties(opengl_${pixel_case}_pixel_tests PROPERTIES TIMEOUT 1800 RUN_SERIAL TRUE)
    endforeach ()
    if (CMAKE_SYSTEM_NAME STREQUAL "Linux")
        set_tests_properties(opengl_ffp_pixel_tests opengl_samplers_pixel_tests opengl_cube_pixel_tests
            opengl_clipping_pixel_tests opengl_readbacks_pixel_tests opengl_buffers_pixel_tests opengl_interop_pixel_tests
            PROPERTIES ENVIRONMENT "MESA_GL_VERSION_OVERRIDE=3.3;MESA_GLSL_VERSION_OVERRIDE=330")
    endif ()
endif ()
if (TARGET CKSdlGpuRasterizerStatic AND TARGET SDL3::SDL3)
    ckre_add_recording_context_white_box_executable(sdl_gpu_ffp_pixel_tests test_rasterizer3_pixels.cpp)
    target_include_directories(sdl_gpu_ffp_pixel_tests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../src/CKRasterizer/CKSdlGpuRasterizer/Native
        ${CMAKE_CURRENT_SOURCE_DIR}/../src/CKRasterizer/CKSdlGpuRasterizer/Rasterizer
    )
    target_compile_definitions(sdl_gpu_ffp_pixel_tests PRIVATE CKRE_PIXEL_SDL_GPU=1)
    target_link_libraries(sdl_gpu_ffp_pixel_tests PRIVATE CKSdlGpuRasterizerStatic SDL3::SDL3)
    # Software rasterizers on CI runners (lavapipe, WARP) take several minutes.
    set(ffp_pixel_timeout 1800)
    if (CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64)$")
        # The full pixel gate with lavapipe on Linux ARM64 can take over 30
        # minutes. Leave time for normal runner variation.
        set(ffp_pixel_timeout 2700)
    endif ()
    # The resident-cache stress case creates over a thousand native PSOs. Run
    # it in a fresh process so software Vulkan does not retain the core suite's
    # allocations during the stress case.
    add_test(NAME sdl_gpu_ffp_pixel_tests COMMAND sdl_gpu_ffp_pixel_tests --core)
    add_test(NAME sdl_gpu_ffp_pipeline_cache_tests COMMAND sdl_gpu_ffp_pixel_tests --pipeline-cache)
    set_tests_properties(sdl_gpu_ffp_pixel_tests sdl_gpu_ffp_pipeline_cache_tests PROPERTIES
        TIMEOUT ${ffp_pixel_timeout} RUN_SERIAL TRUE)
    foreach (pixel_case IN ITEMS sampler cube clipping readback)
        if (pixel_case STREQUAL "sampler")
            set(pixel_argument samplers)
        elseif (pixel_case STREQUAL "readback")
            set(pixel_argument readbacks)
        else ()
            set(pixel_argument ${pixel_case})
        endif ()
        add_test(NAME sdl_gpu_${pixel_case}_pixel_tests
            COMMAND sdl_gpu_ffp_pixel_tests --${pixel_argument})
        set_tests_properties(sdl_gpu_${pixel_case}_pixel_tests PROPERTIES TIMEOUT 1800 RUN_SERIAL TRUE)
    endforeach ()
endif ()

foreach (gpu_test IN ITEMS shader_jit_dxbc_validator test_sdl_gpu_pixels
        sdl_gpu_ffp_pixel_tests ckre_scene_capture sdl_gpu_backbuffer_benchmark)
    ckre_configure_test_d3d12_sdk(${gpu_test})
endforeach ()

ckre_add_recording_ckff_test(rasterizer_backend_tests
    test_rasterizer_backend.cpp
)

ckre_add_ckff_test(ff_state_store_tests
    test_ff_state_store.cpp
)

ckre_add_ckff_test(ff_state_resolver_tests
    test_ff_state_resolver.cpp
)

ckre_add_recording_ckff_test(ffp_pipeline_tests
    test_ffp_pipeline.cpp
)

ckre_add_engine_test(draw_annotation_tests
    test_draw_annotation.cpp
)
target_include_directories(draw_annotation_tests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../src
)
target_link_libraries(draw_annotation_tests PRIVATE CKRasterizerLib)

ckre_add_ckff_test(render_settings_tests
    test_render_settings.cpp
)

if (TARGET CK2_3DStatic)
    ckre_add_engine_test(static_rasterizer_registration_tests
        test_static_rasterizer_registration.cpp
    )
    target_compile_definitions(static_rasterizer_registration_tests PRIVATE
        CKRE_EXPECT_WEBGPU=$<BOOL:$<TARGET_EXISTS:CKWebGPURasterizerStatic>>
        CKRE_EXPECT_GL=$<BOOL:$<TARGET_EXISTS:CKGLRasterizerStatic>>
        CKRE_EXPECT_SDL_GPU=$<BOOL:$<TARGET_EXISTS:CKSdlGpuRasterizerStatic>>)

endif ()

if (CKRE_ENABLE_FRAME_COST_STATS)
    ckre_add_rasterizer_library_test(render_frame_cost_stats_tests
        test_render_frame_cost_stats.cpp
    )
endif ()

ckre_add_engine_recording_white_box_test(render_transient_geometry_tests
    test_transient_geometry.cpp
)

add_executable(test_render_profile_disabled test_render_profile_disabled.cpp)
target_include_directories(test_render_profile_disabled PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../src/CKRasterizer/CKRasterizerLib)
target_compile_definitions(test_render_profile_disabled PRIVATE CKRE_ENABLE_PROFILING=0)
set_target_properties(test_render_profile_disabled PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin" FOLDER "Tests")
add_test(NAME RenderProfileDisabled COMMAND $<TARGET_FILE:test_render_profile_disabled>)

if (TARGET gtest_main)
    ckre_add_engine_test(CKFileAnimationBindingTest CKFileAnimationBindingTest.cpp)
    target_link_libraries(CKFileAnimationBindingTest PRIVATE gtest_main)
    foreach (animation_test MaterialEffectDefaultsTest
            MeshChannelTransitionsTest MeshFallbackPrimitivesTest MeshMorphFallbackTest MeshEffectChannelsTest MeshMixedEffectBudgetTest
            MaterialEffectBudgetTest MeshEffectLifecycleTest MeshRenderReentryTest
            MaterialEffectAckTest MeshChannelUnwindTest
            MaterialOwnerAckTest MeshDirectGroupReentryTest
            MaterialSlotBudgetTest MeshSameContextReentryTest
            MeshCallbackStateReentryTest RasterizerCallbackIdentityTest CallbackEntryObservationTest
            CallbackObservationLifetimeTest CallbackObservationDeviceTest
            MeshRenderTest MeshSerializationTest MeshGeometryTest MaterialTextureStageTest
            SkinStorageTest SkinCalculationTest SkinCacheTest SkinEntityIntegrationTest
            KinematicChainLifecycleTest KinematicChainSolveTest KinematicChainMathTest
            VertexBufferStagingTest VertexBufferUploadTest VertexBufferDrawTest
            PatchMeshLifecycleTest PatchMeshSerializationTest PatchMeshTessellationTest PatchMeshTopologyTest PatchMeshDependenciesTest
            PatchMeshModifierTest PatchMeshMaterialTest PatchMeshChannelsTest
            MorphLifecycleTest MorphEvaluationTest MorphStorageTest MorphPackedAngleTest
            LinearPositionLifecycleTest LinearPositionEvaluationTest LinearPositionStorageTest
            LinearRotationLifecycleTest LinearRotationEvaluationTest LinearRotationStorageTest
            LinearScaleLifecycleTest LinearScaleEvaluationTest LinearScaleStorageTest
            LinearScaleAxisLifecycleTest LinearScaleAxisEvaluationTest LinearScaleAxisStorageTest
            TCBPositionLifecycleTest TCBPositionEvaluationTest TCBPositionStorageTest
            TCBRotationLifecycleTest TCBRotationEvaluationTest TCBRotationStorageTest
            TCBScaleLifecycleTest TCBScaleEvaluationTest TCBScaleStorageTest
            TCBScaleAxisLifecycleTest TCBScaleAxisEvaluationTest TCBScaleAxisStorageTest
              BezierPositionLifecycleTest BezierPositionEvaluationTest
              BezierScaleLifecycleTest BezierScaleEvaluationTest BezierStorageTest
              KeyframeControllerTest ControllerQuaternionEvaluationTest
            AnimationAbiTest AnimationClockPredictionTest
            KeyedAnimationAbiTest KeyedAnimationCompositionPrecisionTest KeyedAnimationLifetimeTest
            GridAbiTest GridGeometryTest GridStorageTest GridDisplayTest
            LayerAbiTest LayerCellTest LayerStorageTest
            MeshGeneratedNormalsTest MeshPMGeneratedNormalsTest
            MeshMaterialOwnershipTest MeshMonoPassFallbackTest MeshChannelStateTest MeshTextureStageTest
            MeshRenderGroupsTest MeshHardwareBufferTest MeshGroupSubmissionTest MeshEditingStateTest
            MeshLifetimeMemoryTest MeshPMConsumersTest MeshRenderVisibilityTest MeshVertexFaceTest
            MeshStateAlignmentTest MeshGeometryAlignmentTest MeshSerializationAlignmentTest MeshRenderAlignmentTest
            TextureLifecycleTest TextureImageLifecycleTest TextureSerializationTest TextureCopyTest
            TextureUploadTest TextureContextCopyTest TextureStateTest
            MaterialApplyTest MaterialPipelineTest MaterialLifecycleTest MaterialDependenciesTest
            MaterialBatchTest SpriteBatchStorageTest MaterialSerializationTest MaterialPropertiesTest MaterialStateTest MaterialEffectsStateTest
            MaterialTexGenTest MaterialDP3Test
            Sprite3DDependenciesTest Sprite3DGeometryTest Sprite3DLifecycleTest
            Sprite3DOrientationTest Sprite3DPickThresholdTest Sprite3DRayTest Sprite3DRenderTest Sprite3DSerializationTest
            PlaceLifecycleTest PlaceSceneTest PlacePortalsTest PlaceReferencesTest
            PlaceSerializationTest PlaceDependenciesTest PlaceGeometryTest PlaceLifetimeTest PlaceFitToleranceTest
            CurvePointLifecycleTest CurvePointPropertiesTest CurvePointTransformTest
            CurvePointTangentsTest CurvePointSerializationTest CurvePointDependenciesTest
            CurvePointParentLifetimeTest
            CurveLifecycleTest CurveControlPointsTest CurveGeometryTest CurveTangentsTest
            CurveSerializationTest CurveDependenciesTest CurveMeshTest
            TargetLightLifecycleTest TargetLightSerializationTest TargetLightDependenciesTest
            LightLifecycleTest LightSerializationTest LightDependenciesTest LightStateTest
            TargetCameraLifecycleTest TargetCameraSerializationTest TargetCameraDependenciesTest TargetCameraStateTest
            CameraLifecycleTest CameraCopyTest CameraStateTest CameraSerializationTest CameraGeometryTest CameraProjectionTest
            SpriteTextLifecycleTest SpriteTextCopyTest SpriteTextStateTest SpriteTextSerializationTest SpriteTextRenderTest
            SpriteLifecycleTest SpriteSerializationTest SpriteCopyTest SpriteBitmapTest SpriteVideoMemoryTest SpriteContextCopyTest SpriteDrawTest
            Entity2dLifecycleTest Entity2dHierarchyTest Entity2dLayoutTest Entity2dFlagsTest Entity2dSerializationTest Entity2dDependenciesTest Entity2dRenderTest
        Entity3dFrustumTest Entity3dHierFrustumTest Entity3dRenderTest
            Entity3dLifecycleTest Entity3dHierarchyTest
            Entity3dSerializationTest Entity3dDependenciesTest Entity3dTransformTest Entity3dGeometryTest Entity3dScalePrecisionTest Entity3dParentTransformTest
            RenderManagerLifecycleTest RenderManagerContextTest RenderManagerOptionsTest
            RenderManagerSceneTest RenderManagerCallbacksTest RenderManagerResourcesTest
            RenderManagerConfigurationTest RenderContextReadbackTest RenderContextStateTest
            RenderContextLifecycleTest RenderContextDeviceTest
            RenderContextFrameTest RenderContextCallbackTest
            RenderContextGeometryTest RenderContextPickingTest
            RenderContextTransparencyTest RenderContextTransferTest
            RenderContextWindowCoordinatesTest RenderContextSubmissionTest
            RenderContextStateRestoreTest RenderContextPixelFormatTest
            RenderContextVertexStreamsTest RenderContextStateQueryTest
            RenderContextObjectTest RenderContextOptionsTest
            RenderContextDispatchTest RenderContextDiagnosticTest
            RenderContextAbiTest RenderContextSnapshotStorageTest
            RenderContextCallbackTimingTest RenderContextTraversalTimingTest RenderContextParentWindowTest
            RenderedSceneLifecycleTest RenderedSceneCameraTest RenderedSceneDrawTest RenderedSceneFloatStateTest
            SceneGraphLifecycleTest SceneGraphVisibilityTest SceneGraphTraversalTest
            SceneGraphRootLifecycleTest SceneGraphRootSortTest SceneGraphRootTraversalTest
            CallbacksLifetimeTest CallbacksRegistrationTest CallbacksDispatchTest
            MeshAdjacencyTopologyTest MeshAdjacencyLifetimeTest
            MeshStriperLifecycleTest MeshStriperTraversalTest MeshStriperConnectionTest
            NearestPointGridSearchTest NearestPointGridLifecycleTest
            PlaceFitterMatchingTest PlaceFitterHierarchyTest
            RadixSorterIntegerTest RadixSorterFloatTest
            VertexCacheBehaviorTest VertexCacheLifecycleTest
            VertexCacheOptimizerTopologyTest VertexCacheOptimizerStateTest
            NvStripifierTopologyTest NvStripifierLifetimeTest NvStripifierOptimizationTest
            ProgressiveMeshTopologyTest ProgressiveMeshHeapTest ProgressiveMeshOwnershipTest
            ProgressiveMeshCollapseTest ProgressiveMeshCallbackTest LegacyMeshLoadTest PMChainGeoMorphTest MeshLodBuildTest
            MaterialGroupStorageTest VertexBufferRemapTest MaterialChannelStorageTest VertexPackingTest
            MeshDrawScopeTest MeshDrawDelegationTest MeshSubmissionGuardsTest MeshStateHelpersTest MeshDrawAnnotationTest
            MeshNormalGenerationTest MeshVertexStorageTest MeshRayIntersectionTest
            RenderObjectLifecycleTest RenderObjectContextTest RenderObjectCallbacksTest
            Object3dRegistrationTest Object3dLifecycleTest RenderEngineInitializationTest RenderEnginePluginInfoTest
            AnimationSerializationTest KeyedAnimationLoadTest KeyedAnimationSaveTest
            AnimationDependenciesTest KeyedAnimationDependenciesTest KeyedAnimationListTest KeyedAnimationCompositionTest
            KeyedAnimationPlaybackTest AnimationClockTest AnimationFlagsTest AnimationLifecycleTest
            AnimationFieldsTest KeyedAnimationFieldsTest AnimationInterfaceTest
            CharacterLoadTest CharacterSaveTest BodyPartSerializationTest BodyPartRegistrationTest BodyPartLoadTest
            CharacterOwnershipTest CharacterDependenciesTest SecondaryAnimationStorageTest AnimationClockRoundingTest BodyPartJointTest
            CharacterPrimaryPlaybackTest CharacterSecondaryPlaybackTest CharacterProcessAnimationTest
            CharacterPrimaryMotionTest CharacterSecondaryReverseTest CharacterPrimaryReverseTest
            CharacterTerminalRotationTest CharacterPrimaryMixedTimeTest CharacterPrimaryTypesTest CharacterReverseWarpReadinessTest
            CharacterPlainWarpReadinessTest CharacterSecondaryReturnDirectionTest CharacterWarpRemainderTest
            CharacterSecondaryNaturalQueueTest CharacterSecondaryNaturalDistinctTest CharacterSecondaryNaturalMixedTest
            CharacterSecondaryNaturalTerminalTest CharacterSecondaryExplicitDistinctTest CharacterSecondaryNaturalIdentityTest
            CharacterSecondaryHeldEntryTest CharacterSecondaryHeldClockTest CharacterSecondaryHeldStartTest
            CharacterSecondaryStartHandoverTest CharacterSecondaryPausedReturnTest
            CharacterSecondaryForwardTerminalTest
            CharacterRegistrationTest CharacterGeometryTest CharacterFloorVelocityTest CharacterPlaybackTest)
        ckre_add_engine_test(${animation_test} ${animation_test}.cpp)
        target_link_libraries(${animation_test} PRIVATE gtest_main)
        target_compile_features(${animation_test} PRIVATE cxx_std_17)
        if (animation_test MATCHES "^SpriteText(Lifecycle|Copy)Test$")
            target_sources(${animation_test} PRIVATE FontReleaseObserver.cpp FontReleaseSpriteText.cpp)
        endif ()
    endforeach ()
    target_include_directories(ProgressiveMeshCollapseTest PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../src/CKRasterizer/CKRasterizerLib)
    target_include_directories(LegacyMeshLoadTest PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../src/CKRasterizer/CKRasterizerLib)
    target_include_directories(PMChainGeoMorphTest PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../src/CKRasterizer/CKRasterizerLib)
    target_include_directories(MeshLodBuildTest PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../src/CKRasterizer/CKRasterizerLib)
    target_include_directories(MeshSubmissionGuardsTest PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../src/CKRasterizer/CKRasterizerLib)
    target_include_directories(MeshStateHelpersTest PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../src/CKRasterizer/CKRasterizerLib)
    target_include_directories(MeshDrawAnnotationTest PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../src/CKRasterizer/CKRasterizerLib)
    target_include_directories(RenderEngineInitializationTest PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../src/CKRasterizer/CKRasterizerLib)
    target_include_directories(RenderEnginePluginInfoTest PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../src/CKRasterizer/CKRasterizerLib)
    if (WIN32)
        add_library(ckre_plugin_lifetime_probe SHARED
            support/PluginLifetimeProbe.cpp support/PluginLifetimeProbe.def)
        set_target_properties(ckre_plugin_lifetime_probe PROPERTIES
            OUTPUT_NAME CKREPluginLifetimeProbe
            RUNTIME_OUTPUT_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/lifetime-probe)
        add_dependencies(RenderEnginePluginInfoTest ckre_plugin_lifetime_probe)
        add_custom_command(TARGET RenderEnginePluginInfoTest POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                $<TARGET_FILE:ckre_plugin_lifetime_probe>
                $<TARGET_FILE_DIR:RenderEnginePluginInfoTest>
            VERBATIM)

        # The host and loaded module must share the same core registries.
        if (NOT TARGET CK2Static AND NOT TARGET VxMathStatic)
            add_library(ckre_module_lifetime_engine SHARED
                support/ModuleLifetimeEngine.cpp support/ModuleLifetimeEngine.def)
            target_link_libraries(ckre_module_lifetime_engine PRIVATE CK2_3DStatic)
            target_include_directories(ckre_module_lifetime_engine PRIVATE
                ${CMAKE_CURRENT_SOURCE_DIR}/../src/CKRasterizer/CKRasterizerLib)
            ckre_apply_diagnostic_definitions(ckre_module_lifetime_engine PRIVATE)
            get_target_property(module_lifetime_definitions ckre_module_lifetime_engine COMPILE_DEFINITIONS)
            list(FILTER module_lifetime_definitions EXCLUDE REGEX "^CKRE_ENABLE_FRAME_COST_STATS=")
            set_property(TARGET ckre_module_lifetime_engine PROPERTY COMPILE_DEFINITIONS "${module_lifetime_definitions}")
            target_compile_definitions(ckre_module_lifetime_engine PRIVATE CKRE_ENABLE_FRAME_COST_STATS=0)
            set_target_properties(ckre_module_lifetime_engine PROPERTIES
                OUTPUT_NAME CKREModuleLifetimeEngine
                RUNTIME_OUTPUT_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/lifetime-engine)

            ckre_add_engine_test(RenderEngineModuleLifetimeTest RenderEngineModuleLifetimeTest.cpp)
            target_include_directories(RenderEngineModuleLifetimeTest PRIVATE
                ${CMAKE_CURRENT_SOURCE_DIR}/../src
                ${CMAKE_CURRENT_SOURCE_DIR}/../src/CKRasterizer/CKRasterizerLib)
            target_link_libraries(RenderEngineModuleLifetimeTest PRIVATE gtest_main)
            target_compile_features(RenderEngineModuleLifetimeTest PRIVATE cxx_std_17)
            add_dependencies(RenderEngineModuleLifetimeTest
                ckre_module_lifetime_engine ckre_plugin_lifetime_probe)
            add_custom_command(TARGET RenderEngineModuleLifetimeTest POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    $<TARGET_FILE:ckre_module_lifetime_engine>
                    $<TARGET_FILE_DIR:RenderEngineModuleLifetimeTest>
                COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    $<TARGET_FILE:ckre_plugin_lifetime_probe>
                    $<TARGET_FILE_DIR:RenderEngineModuleLifetimeTest>
                COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    $<TARGET_FILE:ckre_plugin_lifetime_probe>
                    $<TARGET_FILE_DIR:RenderEngineModuleLifetimeTest>/CKREPluginLifetimeProbe2.dll
                VERBATIM)

            add_library(ckre_no_info_lifetime_probe SHARED
                support/PluginLifetimeProbe.cpp support/NoInfoLifetimeProbe.def)
            set_target_properties(ckre_no_info_lifetime_probe PROPERTIES
                OUTPUT_NAME CKRENoInfoLifetimeProbe
                RUNTIME_OUTPUT_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/no-info-probe)
            ckre_add_engine_test(RenderEngineRasterizerRegistrationTest RenderEngineRasterizerRegistrationTest.cpp)
            target_include_directories(RenderEngineRasterizerRegistrationTest PRIVATE
                ${CMAKE_CURRENT_SOURCE_DIR}/../src/CKRasterizer/CKRasterizerLib)
            target_link_libraries(RenderEngineRasterizerRegistrationTest PRIVATE gtest_main)
            target_compile_features(RenderEngineRasterizerRegistrationTest PRIVATE cxx_std_17)
            add_dependencies(RenderEngineRasterizerRegistrationTest
                ckre_module_lifetime_engine ckre_plugin_lifetime_probe ckre_no_info_lifetime_probe)
            add_custom_command(TARGET RenderEngineRasterizerRegistrationTest POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    $<TARGET_FILE:ckre_module_lifetime_engine>
                    $<TARGET_FILE:ckre_plugin_lifetime_probe>
                    $<TARGET_FILE:ckre_no_info_lifetime_probe>
                    $<TARGET_FILE_DIR:RenderEngineRasterizerRegistrationTest>
                VERBATIM)

            add_library(ckre_module_timing_engine SHARED
                support/ModuleLifetimeEngine.cpp support/ModuleLifetimeEngine.def
                ../src/CKRasterizer/CKRasterizerLib/CKRenderFrameCostStats.cpp)
            target_link_libraries(ckre_module_timing_engine PRIVATE CK2_3DStatic)
            target_include_directories(ckre_module_timing_engine PRIVATE
                ${CMAKE_CURRENT_SOURCE_DIR}/../src/CKRasterizer/CKRasterizerLib)
            ckre_apply_diagnostic_definitions(ckre_module_timing_engine PRIVATE)
            get_target_property(module_timing_definitions ckre_module_timing_engine COMPILE_DEFINITIONS)
            list(FILTER module_timing_definitions EXCLUDE REGEX "^CKRE_ENABLE_FRAME_COST_STATS=")
            set_property(TARGET ckre_module_timing_engine PROPERTY COMPILE_DEFINITIONS "${module_timing_definitions}")
            target_compile_definitions(ckre_module_timing_engine PRIVATE CKRE_ENABLE_FRAME_COST_STATS=1)
            set_target_properties(ckre_module_timing_engine PROPERTIES
                OUTPUT_NAME CKREModuleTimingEngine
                RUNTIME_OUTPUT_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/timing-engine)
            ckre_add_engine_test(RenderEngineModuleExportsTest RenderEngineModuleExportsTest.cpp)
            target_include_directories(RenderEngineModuleExportsTest PRIVATE
                ${CMAKE_CURRENT_SOURCE_DIR}/../src/CKRasterizer/CKRasterizerLib)
            target_link_libraries(RenderEngineModuleExportsTest PRIVATE gtest_main)
            target_compile_features(RenderEngineModuleExportsTest PRIVATE cxx_std_17)
            add_dependencies(RenderEngineModuleExportsTest
                ckre_module_lifetime_engine ckre_module_timing_engine ckre_plugin_lifetime_probe)
            add_custom_command(TARGET RenderEngineModuleExportsTest POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    $<TARGET_FILE:ckre_module_lifetime_engine>
                    $<TARGET_FILE:ckre_module_timing_engine>
                    $<TARGET_FILE:ckre_plugin_lifetime_probe>
                    $<TARGET_FILE_DIR:RenderEngineModuleExportsTest>
                VERBATIM)
        endif ()
    endif ()
    target_include_directories(RenderedSceneFloatStateTest PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../src/CKRasterizer/CKRasterizerLib)
    target_include_directories(RenderContextFrameTest PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../src/CKRasterizer/CKRasterizerLib)
    target_include_directories(RenderContextOptionsTest PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../src/CKRasterizer/CKRasterizerLib)
    target_include_directories(RenderContextDispatchTest PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../src/CKRasterizer/CKRasterizerLib)

    # Validate both render-statistics variants independently of the main engine.
    foreach (render_stats_variant Enabled Disabled)
        set(render_stats_target RenderPerfStats${render_stats_variant}Test)
        set(render_stats_sources RenderPerfStatsTest.cpp)
        set(render_stats_enabled 0)
        if (render_stats_variant STREQUAL "Enabled")
            set(render_stats_enabled 1)
            list(APPEND render_stats_sources
                ../src/CKRenderPerfStats.cpp ../src/CKRenderContext.cpp ../src/CKMaterial.cpp
                ../src/CKRasterizer/CKRasterizerLib/CKDebugLogger.cpp
                ../src/CKRasterizer/CKRasterizerLib/CKRenderPerfClock.cpp)
        endif ()
        ckre_add_engine_test(${render_stats_target} ${render_stats_sources})
        get_target_property(render_stats_definitions ${render_stats_target} COMPILE_DEFINITIONS)
        list(FILTER render_stats_definitions EXCLUDE REGEX "^CKRE_ENABLE_(DEBUG_LOGGER|RENDER_STATS)=")
        set_property(TARGET ${render_stats_target} PROPERTY COMPILE_DEFINITIONS "${render_stats_definitions}")
        target_compile_definitions(${render_stats_target} PRIVATE
            CKRE_ENABLE_DEBUG_LOGGER=${render_stats_enabled} CKRE_ENABLE_RENDER_STATS=${render_stats_enabled})
        target_include_directories(${render_stats_target} PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/../src/CKRasterizer/CKRasterizerLib)
        target_link_libraries(${render_stats_target} PRIVATE gtest_main)
        target_compile_features(${render_stats_target} PRIVATE cxx_std_17)
    endforeach ()

    # Keep the logger active in both variants to isolate the scene gates.
    foreach (scene_log_variant Enabled Disabled)
        set(scene_log_target RenderedSceneLogGates${scene_log_variant}Test)
        set(scene_log_enabled 0)
        if (scene_log_variant STREQUAL "Enabled")
            set(scene_log_enabled 1)
        endif ()
        ckre_add_engine_test(${scene_log_target} RenderedSceneLogGatesTest.cpp
            ../src/CKRasterizer/CKRasterizerLib/CKDebugLogger.cpp)
        get_target_property(scene_log_definitions ${scene_log_target} COMPILE_DEFINITIONS)
        list(FILTER scene_log_definitions EXCLUDE REGEX "^CKRE_ENABLE_(DEBUG_LOGGER|FRAME_DIAGNOSTICS)=")
        set_property(TARGET ${scene_log_target} PROPERTY COMPILE_DEFINITIONS "${scene_log_definitions}")
        target_compile_definitions(${scene_log_target} PRIVATE
            CKRE_ENABLE_DEBUG_LOGGER=1 CKRE_ENABLE_FRAME_DIAGNOSTICS=${scene_log_enabled})
        target_include_directories(${scene_log_target} PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/../src/CKRasterizer/CKRasterizerLib)
        target_link_libraries(${scene_log_target} PRIVATE gtest_main)
        target_compile_features(${scene_log_target} PRIVATE cxx_std_17)
    endforeach ()

    if (WIN32)
        # Use the actual Windows filter and DbgHelp session, plus the disabled
        # header implementation, independently of the engine's logger option.
        foreach (exception_variant Enabled Disabled)
            set(exception_target ExceptionHandler${exception_variant}Test)
            set(exception_enabled 0)
            set(exception_sources ExceptionHandlerLifecycleTest.cpp)
            if (exception_variant STREQUAL "Enabled")
                set(exception_enabled 1)
                list(APPEND exception_sources
                    ../src/CKRasterizer/CKRasterizerLib/CKDebugLogger.cpp)
            endif ()
            ckre_add_engine_test(${exception_target} ${exception_sources})
            get_target_property(exception_definitions ${exception_target} COMPILE_DEFINITIONS)
            list(FILTER exception_definitions EXCLUDE REGEX "^CKRE_ENABLE_DEBUG_LOGGER=")
            set_property(TARGET ${exception_target} PROPERTY COMPILE_DEFINITIONS "${exception_definitions}")
            target_compile_definitions(${exception_target} PRIVATE CKRE_ENABLE_DEBUG_LOGGER=${exception_enabled})
            target_include_directories(${exception_target} PRIVATE
                ${CMAKE_CURRENT_SOURCE_DIR}/../src/CKRasterizer/CKRasterizerLib)
            target_link_libraries(${exception_target} PRIVATE gtest_main dbghelp)
            target_compile_features(${exception_target} PRIVATE cxx_std_17)
        endforeach ()
    endif ()

    # Exercise the enabled Context paths even when the regular engine has its
    # optional diagnostics disabled. Direct Context objects precede the archive.
    ckre_add_engine_test(RenderContextLoggingTest
        RenderContextLoggingTest.cpp
        ../src/CKRenderContext.cpp
        ../src/CKRasterizer/CKRasterizerLib/CKDebugLogger.cpp)
    get_target_property(context_logging_definitions RenderContextLoggingTest COMPILE_DEFINITIONS)
    list(FILTER context_logging_definitions EXCLUDE
        REGEX "^CKRE_ENABLE_(DEBUG_LOGGER|FRAME_DIAGNOSTICS)=")
    set_property(TARGET RenderContextLoggingTest PROPERTY
        COMPILE_DEFINITIONS "${context_logging_definitions}")
    target_compile_definitions(RenderContextLoggingTest PRIVATE
        CKRE_ENABLE_DEBUG_LOGGER=1 CKRE_ENABLE_FRAME_DIAGNOSTICS=1)
    target_include_directories(RenderContextLoggingTest PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../src/CKRasterizer/CKRasterizerLib)
    target_link_libraries(RenderContextLoggingTest PRIVATE gtest_main)
    target_compile_features(RenderContextLoggingTest PRIVATE cxx_std_17)
endif ()
