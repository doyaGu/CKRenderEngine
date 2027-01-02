# RESOLVE_AND_STORE and GPU device properties are part of SDL 3.4.
# Metal fence completion and fence ownership are fixed in this release.
find_package(SDL3 3.4.22 CONFIG REQUIRED)

set(CKSDL_GPU_RASTERIZER_SOURCES
    Native/CKSdlGpuCommands.cpp
    Native/CKSdlGpuMipmaps.cpp
    Native/CKSdlGpuNativeShaders.cpp
    Native/CKSdlGpuPipeline.cpp
    Native/CKSdlGpuResources.cpp
    Native/CKSdlGpuShaderPack.cpp
    Native/CKSdlGpuWorker.cpp
    Rasterizer/CKSdlGpuConfiguration.cpp
    Rasterizer/CKSdlGpuFFJitManifest.cpp
    Rasterizer/CKSdlGpuPresentStage.cpp
    Rasterizer/CKSdlGpuRasterizer.cpp
    Rasterizer/CKSdlGpuRasterizerContext.cpp
    Rasterizer/CKSdlGpuRasterizerFFJit.cpp
    Rasterizer/CKSdlGpuRasterizerFrame.cpp
    Rasterizer/CKSdlGpuRasterizerNative.cpp
    Rasterizer/CKSdlGpuRasterizerReadback.cpp
    Rasterizer/CKSdlGpuRasterizerResources.cpp
    Rasterizer/CKSdlGpuRasterizerTargets.cpp
    Rasterizer/CKSdlGpuRasterizerTransfer.cpp
    Rasterizer/CKSdlGpuShaders.cpp
)
set(CKSDL_GPU_RASTERIZER_PUBLIC_HEADERS
    CKSdlGpuRasterizer.h
    CKSdlGpuFFJitSnapshot.h
)
set(CKSDL_GPU_RASTERIZER_HEADERS
    ${CKSDL_GPU_RASTERIZER_PUBLIC_HEADERS}
    Native/CKSdlGpuFFJitStats.h
    Native/CKSdlGpuFFJitUsage.h
    Native/CKSdlGpuInternal.h
    Native/CKSdlGpuNativeShaders.h
    Native/CKSdlGpuShaderJob.h
    Native/CKSdlGpuShaderPack.h
    Native/CKSdlGpuShaderStreams.h
    Native/CKSdlGpuUniformBatch.h
    Native/CKSdlGpuWorker.h
    Rasterizer/CKSdlGpuFFJitManifest.h
    Rasterizer/CKSdlGpuConfiguration.h
    Rasterizer/CKSdlGpuPresentStage.h
    Rasterizer/CKSdlGpuRasterizerContext.h
    Rasterizer/CKSdlGpuShaders.h
)
if (CKRE_INSTALL)
    install(FILES ${CKSDL_GPU_RASTERIZER_PUBLIC_HEADERS}
        DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/CKSdlGpuRasterizer)
endif ()

# The DirectX shader packs embed DXIL, which needs its decoder.
if (CKRE_ENABLE_DIRECTX)
    list(APPEND CKSDL_GPU_RASTERIZER_SOURCES Native/CKSdlGpuDxilCodec.cpp)
    list(APPEND CKSDL_GPU_RASTERIZER_HEADERS Native/CKSdlGpuDxilCodec.h)
endif ()

function(ckre_configure_sdl_gpu_rasterizer TARGET_NAME)
    target_compile_features(${TARGET_NAME} PRIVATE cxx_std_11)
    set_target_properties(${TARGET_NAME} PROPERTIES CXX_STANDARD 11 CXX_STANDARD_REQUIRED YES CXX_EXTENSIONS NO)
    target_include_directories(${TARGET_NAME}
        PUBLIC
            $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>
            $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/CKSdlGpuRasterizer>
        PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/Native
            ${CMAKE_CURRENT_SOURCE_DIR}/Rasterizer
    )
    set(_rasterizer_dep CKRasterizerLib)
    set(_ffp_dep CKFFPLib)
    set(_shader_jit_dep CKShaderJit)
    get_target_property(_rasterizer_type ${TARGET_NAME} TYPE)
    if (_rasterizer_type STREQUAL "SHARED_LIBRARY" AND TARGET CKRasterizerLibShared)
        set(_rasterizer_dep CKRasterizerLibShared)
        set(_ffp_dep CKFFPLibShared)
        set(_shader_jit_dep CKShaderJitShared)
    endif ()
    target_link_libraries(${TARGET_NAME}
        PUBLIC ${_rasterizer_dep}
        PRIVATE ${_ffp_dep} ${_shader_jit_dep} SDL3::SDL3)
    if (CKRE_ENABLE_DIRECTX)
        target_link_libraries(${TARGET_NAME} PRIVATE dxguid)
    endif ()
    ckre_apply_platform_definitions(${TARGET_NAME} PRIVATE)
    set_target_properties(${TARGET_NAME} PROPERTIES
        ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib"
        FOLDER "Rasterizer"
        INTERPROCEDURAL_OPTIMIZATION_RELEASE TRUE
    )
endfunction()

set(_cksdl_targets)
if (CKRE_BUILD_SHARED)
    add_library(CKSdlGpuRasterizer SHARED
        ${CKSDL_GPU_RASTERIZER_SOURCES}
        ${CKSDL_GPU_RASTERIZER_HEADERS}
    )
    ckre_configure_sdl_gpu_rasterizer(CKSdlGpuRasterizer)
    set_target_properties(CKSdlGpuRasterizer PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
        LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib"
    )
    list(APPEND _cksdl_targets CKSdlGpuRasterizer)
    if (CKRE_INSTALL)
        install(TARGETS CKSdlGpuRasterizer
            RUNTIME DESTINATION RenderEngines COMPONENT Runtime
            LIBRARY DESTINATION RenderEngines COMPONENT Runtime
        )
    endif ()
endif ()

if (CKRE_BUILD_STATIC)
    add_library(CKSdlGpuRasterizerStatic STATIC
        ${CKSDL_GPU_RASTERIZER_SOURCES}
        ${CKSDL_GPU_RASTERIZER_HEADERS}
    )
    target_compile_definitions(CKSdlGpuRasterizerStatic
        PUBLIC CKSDL_GPU_RASTERIZER_STATIC=1
        PRIVATE CK_LIB=1)
    if (CKRE_BUILD_TESTS AND BUILD_TESTING)
        target_compile_definitions(CKSdlGpuRasterizerStatic
            PUBLIC CKSDL_GPU_TEST_HOOKS=1)
    endif ()
    ckre_configure_sdl_gpu_rasterizer(CKSdlGpuRasterizerStatic)
    list(APPEND _cksdl_targets CKSdlGpuRasterizerStatic)
    if (NOT TARGET CKSdlGpuRasterizer)
        add_library(CKSdlGpuRasterizer ALIAS CKSdlGpuRasterizerStatic)
    endif ()
endif ()

if (CKRE_BUILD_TESTS AND BUILD_TESTING)
    foreach (_test test_sdl_gpu_rasterizer test_sdl_gpu_pixels)
        add_executable(${_test}
            ${CMAKE_CURRENT_SOURCE_DIR}/../../../tests/rasterizers/${_test}.cpp)
        target_include_directories(${_test} PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}
            ${CMAKE_CURRENT_SOURCE_DIR}/Native
            ${CMAKE_CURRENT_SOURCE_DIR}/Rasterizer
        )
        target_link_libraries(${_test} PRIVATE CKFFPLib SDL3::SDL3)
        ckre_apply_platform_definitions(${_test} PRIVATE)
        if (TARGET CKSdlGpuRasterizerStatic)
            target_link_libraries(${_test} PRIVATE CKSdlGpuRasterizerStatic)
        else ()
            target_sources(${_test} PRIVATE
                ${CKSDL_GPU_RASTERIZER_SOURCES}
                ${CKSDL_GPU_RASTERIZER_HEADERS}
            )
            target_compile_definitions(${_test} PRIVATE CK_LIB=1)
        endif ()
        set_target_properties(${_test} PROPERTIES
            RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
            FOLDER "Tests"
        )
        ckre_copy_runtime_dependencies(${_test})
    endforeach ()
    target_sources(test_sdl_gpu_pixels PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../../../tests/rasterizers/test_sdl_gpu_texture_uploads.cpp)
    include(CKRETestEnvironment)
    ckre_isolate_test_user_config()
    add_test(NAME SdlGpuRasterizerTests COMMAND $<TARGET_FILE:test_sdl_gpu_rasterizer>)
    set_tests_properties(SdlGpuRasterizerTests PROPERTIES TIMEOUT 60)
    add_test(NAME SdlGpuPixelTests COMMAND $<TARGET_FILE:test_sdl_gpu_pixels>)
    set_tests_properties(SdlGpuPixelTests PROPERTIES TIMEOUT 180 RUN_SERIAL TRUE)
endif ()

# Checked-in native payloads are sufficient at runtime and in ordinary builds.
# Verify source/ABI ownership of the embedded formats without invoking a
# shader compiler.
find_package(Python3 3.9 COMPONENTS Interpreter QUIET)
if (Python3_Interpreter_FOUND)
    set(_cksdl_shader_formats spirv)
    if (CKRE_ENABLE_DIRECTX)
        string(APPEND _cksdl_shader_formats ",dxil,dxbc")
    endif ()
    if (CKRE_ENABLE_METAL)
        string(APPEND _cksdl_shader_formats ",msl")
    endif ()
    add_custom_target(CKSdlGpuShaderArtifacts
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/shaders/compile_native_shaders.py --verify
            --formats ${_cksdl_shader_formats}
        VERBATIM
    )
    foreach (_target IN LISTS _cksdl_targets)
        add_dependencies(${_target} CKSdlGpuShaderArtifacts)
    endforeach ()
    if (CKRE_BUILD_TESTS AND BUILD_TESTING)
        add_test(NAME SdlGpuShaderArtifacts
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/shaders/compile_native_shaders.py --verify
                --formats ${_cksdl_shader_formats}
        )
    endif ()
endif ()
