find_package(SDL3 3.4.22 CONFIG REQUIRED)
find_package(Python3 3.9 REQUIRED COMPONENTS Interpreter)

set(_model "${CMAKE_CURRENT_SOURCE_DIR}/../CKFFPLib/ShaderModel")
file(GLOB _shader_inputs CONFIGURE_DEPENDS "${_model}/shaders/*.sc" "${_model}/shaders/*.sh")
set(_glsl "${CMAKE_CURRENT_BINARY_DIR}/CKGLShaders.h")
add_custom_command(OUTPUT "${_glsl}"
    COMMAND Python3::Interpreter -B "${CMAKE_CURRENT_SOURCE_DIR}/shaders/generate.py" "${_glsl}"
    DEPENDS shaders/generate.py shaders/cube.glsl shaders/clip.glsl "${_model}/shader_abi_codegen.py"
            "${_model}/CKFFSamplerLayout.def" ${_shader_inputs}
    VERBATIM)
add_custom_target(ckgl_shaders DEPENDS "${_glsl}")

set(CKGL_RASTERIZER_SOURCES
    Native/CKGLCommands.cpp
    Native/CKGLDevice.cpp
    Native/CKGLPrograms.cpp
    Native/CKGLRenderPass.cpp
    Native/CKGLState.cpp
    Native/CKGLTextures.cpp
    Rasterizer/CKGLRasterizer.cpp
    Rasterizer/CKGLRasterizerContext.cpp
    Rasterizer/CKGLRasterizerDraw.cpp
    Rasterizer/CKGLRasterizerFrame.cpp
    Rasterizer/CKGLRasterizerReadback.cpp
    Rasterizer/CKGLRasterizerResources.cpp
    Rasterizer/CKGLRasterizerTargets.cpp
    Rasterizer/CKGLRasterizerTransfer.cpp
)

set(CKGL_RASTERIZER_HEADERS
    CKGLRasterizer.h
    Native/CKGLFunctions.h
    Native/CKGLInternal.h
    Native/CKGLProgramCache.h
    Native/CKGLState.h
    Rasterizer/CKGLRasterizerContext.h
)

if (CKRE_INSTALL)
    install(FILES CKGLRasterizer.h DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/CKGLRasterizer)
endif ()

function(ckre_configure_gl_rasterizer TARGET_NAME)
    add_dependencies(${TARGET_NAME} ckgl_shaders)
    target_include_directories(${TARGET_NAME} PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
    target_compile_features(${TARGET_NAME} PRIVATE cxx_std_11)
    set_target_properties(${TARGET_NAME} PROPERTIES CXX_STANDARD 11 CXX_STANDARD_REQUIRED YES CXX_EXTENSIONS NO)
    # VxAtomic.h can include Windows.h before SDL_opengl.h defines NOMINMAX.
    target_compile_definitions(${TARGET_NAME} PRIVATE $<$<PLATFORM_ID:Windows>:NOMINMAX>)
    target_include_directories(${TARGET_NAME}
        PUBLIC
            $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>
            $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/CKGLRasterizer>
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
        PUBLIC ${_rasterizer_dep} SDL3::SDL3
        PRIVATE ${_ffp_dep})
    ckre_apply_platform_definitions(${TARGET_NAME} PRIVATE)
    set_target_properties(${TARGET_NAME} PROPERTIES
        ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib"
        FOLDER "Rasterizer"
        INTERPROCEDURAL_OPTIMIZATION_RELEASE TRUE
    )
endfunction()

if (CKRE_BUILD_SHARED)
    add_library(CKGLRasterizer SHARED
        ${CKGL_RASTERIZER_SOURCES}
        ${CKGL_RASTERIZER_HEADERS}
    )
    ckre_configure_gl_rasterizer(CKGLRasterizer)
    set_target_properties(CKGLRasterizer PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
        LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib"
    )
    if (CKRE_INSTALL)
        install(TARGETS CKGLRasterizer
            RUNTIME DESTINATION RenderEngines COMPONENT Runtime
            LIBRARY DESTINATION RenderEngines COMPONENT Runtime
        )
    endif ()
endif ()

if (CKRE_BUILD_STATIC)
    add_library(CKGLRasterizerStatic STATIC
        ${CKGL_RASTERIZER_SOURCES}
        ${CKGL_RASTERIZER_HEADERS}
    )
    target_compile_definitions(CKGLRasterizerStatic
        PUBLIC CKGL_RASTERIZER_STATIC=1
        PRIVATE CK_LIB=1)
    ckre_configure_gl_rasterizer(CKGLRasterizerStatic)
    if (NOT TARGET CKGLRasterizer)
        add_library(CKGLRasterizer ALIAS CKGLRasterizerStatic)
    endif ()
endif ()
