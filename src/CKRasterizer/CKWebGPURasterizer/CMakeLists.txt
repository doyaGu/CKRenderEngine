find_package(SDL3 3.4.22 CONFIG REQUIRED)
if (EMSCRIPTEN)
    add_library(ckre_webgpu INTERFACE)
    target_compile_options(ckre_webgpu INTERFACE --use-port=emdawnwebgpu)
    target_link_options(ckre_webgpu INTERFACE --use-port=emdawnwebgpu -sASYNCIFY)
    set(_webgpu ckre_webgpu)
elseif (CKRE_WEBGPU_PROVIDER STREQUAL "dawn")
    find_package(Threads REQUIRED)
    find_package(Dawn CONFIG REQUIRED HINTS "${CKRE_WEBGPU_ROOT}")
    set(_webgpu dawn::webgpu_dawn)
elseif (CKRE_WEBGPU_PROVIDER STREQUAL "wgpu-native")
    find_package(WgpuNative REQUIRED)
    set(_webgpu WgpuNative::WgpuNative)
else ()
    message(FATAL_ERROR "Unsupported desktop WebGPU provider: ${CKRE_WEBGPU_PROVIDER}")
endif ()

# Keep provider-specific files out of builds which do not select them.
if (CKRE_WEBGPU_PROVIDER STREQUAL "wgpu-native")
    set(_licenses licenses/wgpu-native-Apache-2.0.txt licenses/wgpu-native-MIT.txt)
else ()
    set(_licenses licenses/Dawn.txt)
endif ()
if (CKRE_INSTALL)
    install(FILES ${_licenses} DESTINATION Licenses/WebGPU COMPONENT Runtime)
endif ()
if (WIN32 AND CKRE_WEBGPU_PROVIDER STREQUAL "dawn")
    # Dawn's D3D12 backend loads DXC beside the application. Use an explicit
    # redistributable directory, or the matching Windows SDK tool directory.
    set(CKRE_WEBGPU_DXC_DIR "" CACHE PATH "Dawn DXC runtime (dxcompiler.dll and dxil.dll)")
    if (CMAKE_SIZEOF_VOID_P EQUAL 8)
        set(_arch x64)
    else ()
        set(_arch x86)
    endif ()
    find_path(_dxc_dir dxcompiler.dll HINTS "${CKRE_WEBGPU_DXC_DIR}" "${CKRE_WEBGPU_ROOT}/bin"
        "$ENV{WindowsSdkDir}/bin/$ENV{WindowsSDKVersion}/${_arch}"
        "$ENV{WindowsSdkDir}/bin/${CMAKE_VS_WINDOWS_TARGET_PLATFORM_VERSION}/${_arch}" NO_DEFAULT_PATH)
    if (_dxc_dir AND EXISTS "${_dxc_dir}/dxil.dll")
        set(_dxc "${_dxc_dir}/dxcompiler.dll" "${_dxc_dir}/dxil.dll")
        set_property(GLOBAL PROPERTY CKRE_WEBGPU_RUNTIME_FILES "${_dxc}")
        add_custom_target(ckre_dawn_runtime
            COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_BINARY_DIR}/bin"
            COMMAND "${CMAKE_COMMAND}" -E copy_if_different ${_dxc} "${CMAKE_BINARY_DIR}/bin"
            VERBATIM)
        if (CKRE_INSTALL)
            install(FILES ${_dxc} DESTINATION Bin COMPONENT Runtime)
        endif ()
    else ()
        message(STATUS "Set CKRE_WEBGPU_DXC_DIR to deploy the D3D12 runtime with Dawn")
    endif ()
endif ()

file(READ "${CMAKE_CURRENT_SOURCE_DIR}/shaders/screen.wgsl" CKWEBGPU_SCREEN)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS shaders/screen.wgsl)
configure_file(shaders/screen.h.in CKWebGPUScreen.h @ONLY)

set(CKWEBGPU_RASTERIZER_SOURCES
    Native/CKWebGPUBindings.cpp
    Native/CKWebGPUCommands.cpp
    Native/CKWebGPUDevice.cpp
    Native/CKWebGPUPipeline.cpp
    Native/CKWebGPURenderPass.cpp
    Native/CKWebGPUTextures.cpp
    Rasterizer/CKWebGPURasterizer.cpp
    Rasterizer/CKWebGPURasterizerContext.cpp
    Rasterizer/CKWebGPURasterizerDraw.cpp
    Rasterizer/CKWebGPURasterizerFrame.cpp
    Rasterizer/CKWebGPURasterizerReadback.cpp
    Rasterizer/CKWebGPURasterizerResources.cpp
    Rasterizer/CKWebGPURasterizerTargets.cpp
    Rasterizer/CKWebGPURasterizerTransfer.cpp
)

set(CKWEBGPU_RASTERIZER_HEADERS
    CKWebGPURasterizer.h
    Native/CKWebGPUInternal.h
    Rasterizer/CKWebGPURasterizerContext.h
)

if (CKRE_INSTALL)
    install(FILES CKWebGPURasterizer.h DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/CKWebGPURasterizer)
endif ()

function(ckre_configure_webgpu_rasterizer TARGET_NAME)
    if (TARGET ckre_dawn_runtime)
        add_dependencies(${TARGET_NAME} ckre_dawn_runtime)
    endif ()
    if (CKRE_WEBGPU_PROVIDER STREQUAL "wgpu-native")
        target_compile_definitions(${TARGET_NAME} PRIVATE CKWEBGPU_NATIVE=1)
    endif ()
    target_include_directories(${TARGET_NAME} PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
    target_compile_features(${TARGET_NAME} PRIVATE cxx_std_11)
    set_target_properties(${TARGET_NAME} PROPERTIES CXX_STANDARD 11 CXX_STANDARD_REQUIRED YES CXX_EXTENSIONS NO)
    target_compile_definitions(${TARGET_NAME} PRIVATE $<$<PLATFORM_ID:Windows>:NOMINMAX>)
    target_include_directories(${TARGET_NAME}
        PUBLIC
            $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>
            $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/CKWebGPURasterizer>
        PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/Native
            ${CMAKE_CURRENT_SOURCE_DIR}/Rasterizer
    )
    set(_rasterizer_dep CKRasterizerLib)
    set(_ffp_dep CKFFPLib)
    get_target_property(_rasterizer_type ${TARGET_NAME} TYPE)
    if (_rasterizer_type STREQUAL "SHARED_LIBRARY" AND TARGET CKRasterizerLibShared)
        set(_rasterizer_dep CKRasterizerLibShared)
        set(_ffp_dep CKFFPLibShared)
    endif ()
    target_link_libraries(${TARGET_NAME}
        PUBLIC ${_rasterizer_dep} SDL3::SDL3 ${_webgpu}
        PRIVATE ${_ffp_dep})
    ckre_apply_platform_definitions(${TARGET_NAME} PRIVATE)
    set_target_properties(${TARGET_NAME} PROPERTIES
        ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib"
        FOLDER "Rasterizer"
        INTERPROCEDURAL_OPTIMIZATION_RELEASE TRUE
    )
endfunction()

if (CKRE_BUILD_SHARED)
    add_library(CKWebGPURasterizer SHARED
        ${CKWEBGPU_RASTERIZER_SOURCES}
        ${CKWEBGPU_RASTERIZER_HEADERS}
    )
    ckre_configure_webgpu_rasterizer(CKWebGPURasterizer)
    if (WIN32 AND TARGET WgpuNative::WgpuNative)
        ckre_copy_runtime_dependencies(CKWebGPURasterizer)
    endif ()
    set_target_properties(CKWebGPURasterizer PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
        LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib"
    )
    if (CKRE_INSTALL)
        install(TARGETS CKWebGPURasterizer
            RUNTIME DESTINATION RenderEngines COMPONENT Runtime
            LIBRARY DESTINATION RenderEngines COMPONENT Runtime
        )
    endif ()
endif ()

if (CKRE_BUILD_STATIC)
    add_library(CKWebGPURasterizerStatic STATIC
        ${CKWEBGPU_RASTERIZER_SOURCES}
        ${CKWEBGPU_RASTERIZER_HEADERS}
    )
    target_compile_definitions(CKWebGPURasterizerStatic
        PUBLIC CKWEBGPU_RASTERIZER_STATIC=1
        PRIVATE CK_LIB=1)
    ckre_configure_webgpu_rasterizer(CKWebGPURasterizerStatic)
    if (NOT TARGET CKWebGPURasterizer)
        add_library(CKWebGPURasterizer ALIAS CKWebGPURasterizerStatic)
    endif ()
endif ()
