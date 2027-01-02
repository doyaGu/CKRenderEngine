file(MAKE_DIRECTORY "${CKRE_GENERATED_INCLUDE_DIR}")

if (DEFINED CKRE_VERSION_OVERRIDE)
    if (NOT CKRE_VERSION_OVERRIDE MATCHES "^[0-9]+\\.[0-9]+\\.[0-9]+\\.[0-9]+$")
        message(FATAL_ERROR "CKRE_VERSION_OVERRIDE must be a numeric four-part version")
    endif ()
    string(REPLACE "." ";" _ckre_version_parts "${CKRE_VERSION_OVERRIDE}")
    list(GET _ckre_version_parts 0 CKRE_RC_VERSION_MAJOR)
    list(GET _ckre_version_parts 1 CKRE_RC_VERSION_MINOR)
    list(GET _ckre_version_parts 2 CKRE_RC_VERSION_PATCH)
    list(GET _ckre_version_parts 3 CKRE_RC_VERSION_TWEAK)
    set(CKRE_RC_VERSION_STRING "${CKRE_VERSION_OVERRIDE}")
else ()
    set(CKRE_RC_VERSION_MAJOR "${PROJECT_VERSION_MAJOR}")
    set(CKRE_RC_VERSION_MINOR "${PROJECT_VERSION_MINOR}")
    set(CKRE_RC_VERSION_PATCH "${PROJECT_VERSION_PATCH}")
    set(CKRE_RC_VERSION_TWEAK 0)
    set(CKRE_RC_VERSION_STRING "${PROJECT_VERSION}.0")
endif ()

configure_file(Version.h.in "${CKRE_VERSION_HEADER}" @ONLY)

set(CKRE_PUBLIC_HEADERS
        ${CKRE_INCLUDE_DIR}/CKRenderConfiguration.h
        ${CKRE_INCLUDE_DIR}/CKRenderDiagnostics.h
        ${CKRE_VERSION_HEADER}
        ${CKRE_INCLUDE_DIR}/CKRenderEngineTypes.h
        ${CKRE_INCLUDE_DIR}/CKRenderEngineEnums.h

        ${CKRE_INCLUDE_DIR}/CKRasterizer.h
        ${CKRE_INCLUDE_DIR}/CKRasterizerEnums.h
        ${CKRE_INCLUDE_DIR}/CKRasterizerResourceTypes.h
        ${CKRE_INCLUDE_DIR}/CKRasterizerTypes.h

        ${CKRE_INCLUDE_DIR}/MeshAdjacency.h
        ${CKRE_INCLUDE_DIR}/RadixSort.h
        ${CKRE_INCLUDE_DIR}/MeshStriper.h
        ${CKRE_INCLUDE_DIR}/NvStripifier.h
        ${CKRE_INCLUDE_DIR}/VertexCache.h
        ${CKRE_INCLUDE_DIR}/VertexCacheOptimizer.h
        ${CKRE_INCLUDE_DIR}/NearestPointGrid.h
        ${CKRE_INCLUDE_DIR}/PlaceFitter.h

        ${CKRE_INCLUDE_DIR}/RCKRenderManager.h
        ${CKRE_INCLUDE_DIR}/RCKRenderContext.h
        ${CKRE_INCLUDE_DIR}/RCKRasterizerObjectStates.h
        ${CKRE_INCLUDE_DIR}/RCKMaterial.h
        ${CKRE_INCLUDE_DIR}/RCKTexture.h
        ${CKRE_INCLUDE_DIR}/RCKMesh.h
        ${CKRE_INCLUDE_DIR}/RCKPatchMesh.h
        ${CKRE_INCLUDE_DIR}/RCKAnimation.h
        ${CKRE_INCLUDE_DIR}/RCKKeyedAnimation.h
        ${CKRE_INCLUDE_DIR}/RCKObjectAnimation.h
        ${CKRE_INCLUDE_DIR}/RCKKeyframeData.h
        ${CKRE_INCLUDE_DIR}/RCKKinematicChain.h
        ${CKRE_INCLUDE_DIR}/RCKLayer.h
        ${CKRE_INCLUDE_DIR}/RCKRenderObject.h
        ${CKRE_INCLUDE_DIR}/RCK2dEntity.h
        ${CKRE_INCLUDE_DIR}/RCK3dEntity.h
        ${CKRE_INCLUDE_DIR}/RCKCamera.h
        ${CKRE_INCLUDE_DIR}/RCKLight.h
        ${CKRE_INCLUDE_DIR}/RCKCurvePoint.h
        ${CKRE_INCLUDE_DIR}/RCKCurve.h
        ${CKRE_INCLUDE_DIR}/RCK3dObject.h
        ${CKRE_INCLUDE_DIR}/RCKSprite3D.h
        ${CKRE_INCLUDE_DIR}/RCKCharacter.h
        ${CKRE_INCLUDE_DIR}/RCKPlace.h
        ${CKRE_INCLUDE_DIR}/RCKGrid.h
        ${CKRE_INCLUDE_DIR}/RCKBodyPart.h
        ${CKRE_INCLUDE_DIR}/RCKTargetCamera.h
        ${CKRE_INCLUDE_DIR}/RCKTargetLight.h
        ${CKRE_INCLUDE_DIR}/RCKSprite.h
        ${CKRE_INCLUDE_DIR}/RCKSpriteText.h
        ${CKRE_INCLUDE_DIR}/RCKSkin.h

        ${CKRE_INCLUDE_DIR}/CKRenderedScene.h
        ${CKRE_INCLUDE_DIR}/CKSceneGraph.h
        ${CKRE_INCLUDE_DIR}/RCKVertexBuffer.h
)

set(CKRE_PRIVATE_HEADERS
        CKException.h
        CKRenderDrawAnnotation.h
        CKRenderPerfStats.h
)

set(CKRE_CONFIG_FILES
        ${CMAKE_CURRENT_SOURCE_DIR}/CK2_3D.ini
)

set(CKRE_SOURCES
        CK2_3D.cpp

        CKRenderManager.cpp
        CKRenderContext.cpp
        CKCallbacksContainer.cpp
        CKRenderDrawAnnotation.cpp

        CKMaterial.cpp
        CKTexture.cpp
        CKMesh.cpp
        CKMeshUtils.cpp
        CKPatchMesh.cpp
        CKAnimation.cpp
        CKKeyedAnimation.cpp
        CKObjectAnimation.cpp
        CKKeyframeData.cpp
        CKKinematicChain.cpp
        CKLayer.cpp
        CKRenderObject.cpp
        CK2dEntity.cpp
        CK3dEntity.cpp
        CKCamera.cpp
        CKLight.cpp
        CKCurvePoint.cpp
        CKCurve.cpp
        CK3dObject.cpp
        CKSprite3D.cpp
        CKCharacter.cpp
        CKPlace.cpp
        CKGrid.cpp
        CKBodyPart.cpp
        CKTargetCamera.cpp
        CKTargetLight.cpp
        CKSprite.cpp
        CKSpriteText.cpp
        CKSkin.cpp

        MeshAdjacency.cpp
        RadixSort.cpp
        MeshStriper.cpp
        NvStripifier.cpp
        VertexCacheOptimizer.cpp
        NearestPointGrid.cpp
        PlaceFitter.cpp

        CKRenderedScene.cpp
        CKSceneGraph.cpp
        CKVertexBuffer.cpp
)

if (WIN32)
    list(APPEND CKRE_SOURCES CK2_3D.rc)
endif ()

if (CKRE_ENABLE_DEBUG_LOGGER)
    list(APPEND CKRE_SOURCES CKException.cpp)
endif ()

if (CKRE_ENABLE_RENDER_STATS)
    list(APPEND CKRE_SOURCES CKRenderPerfStats.cpp)
endif ()

# Add the dependency layers before their plugin compositions.
if (CKRE_BUILD_SHARED OR CKRE_BUILD_STATIC)
    add_subdirectory(CKRasterizer)
endif ()

# Function to configure common target settings
function(ckre_configure_target TARGET_NAME)
    target_compile_features(${TARGET_NAME} PRIVATE cxx_std_11)
    set_target_properties(${TARGET_NAME} PROPERTIES CXX_STANDARD 11 CXX_STANDARD_REQUIRED YES CXX_EXTENSIONS NO)
    target_include_directories(${TARGET_NAME} PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/CKRasterizer/CKRasterizerLib
    )

    target_include_directories(${TARGET_NAME}
            PUBLIC
            $<BUILD_INTERFACE:${CKRE_GENERATED_INCLUDE_DIR}>
            $<BUILD_INTERFACE:${CKRE_INCLUDE_DIR}>
            $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
            PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}
    )

    get_target_property(_ckre_type ${TARGET_NAME} TYPE)
    if (_ckre_type STREQUAL "STATIC_LIBRARY")
        set(_ckre_ck2_dep CK2)
        if (TARGET CK2Static)
            set(_ckre_ck2_dep CK2Static)
        endif ()
        set(_ckre_vxmath_dep VxMath)
        if (TARGET VxMathStatic)
            set(_ckre_vxmath_dep VxMathStatic)
        endif ()
        target_link_libraries(${TARGET_NAME} PUBLIC ${_ckre_ck2_dep} ${_ckre_vxmath_dep})
    else ()
        target_link_libraries(${TARGET_NAME} PRIVATE CK2 VxMath)
    endif ()

    if (WIN32)
        target_link_libraries(${TARGET_NAME} PRIVATE dbghelp)
    endif ()

    if (NOT _ckre_type STREQUAL "STATIC_LIBRARY" AND TARGET CKRasterizerLibShared)
        target_link_libraries(${TARGET_NAME} PRIVATE CKRasterizerLibShared)
    else ()
        target_link_libraries(${TARGET_NAME} PRIVATE CKRasterizerLib)
    endif ()

    ckre_apply_diagnostic_definitions(${TARGET_NAME} PRIVATE)
    target_link_libraries(${TARGET_NAME} PRIVATE SDL3::SDL3)
    if (CMAKE_DL_LIBS)
        target_link_libraries(${TARGET_NAME} PRIVATE ${CMAKE_DL_LIBS})
    endif ()

    set_target_properties(${TARGET_NAME} PROPERTIES
            VERSION ${PROJECT_VERSION}
            SOVERSION ${PROJECT_VERSION_MAJOR}
            INTERPROCEDURAL_OPTIMIZATION_RELEASE TRUE
    )
endfunction()

# Track created targets for export
set(CKRE_TARGETS)

if (CKRE_BUILD_SHARED)
    add_library(CK2_3D SHARED ${CKRE_SOURCES} ${CKRE_PUBLIC_HEADERS} ${CKRE_PRIVATE_HEADERS} ${CKRE_CONFIG_FILES})
    target_compile_definitions(CK2_3D PRIVATE CKRE_DYNAMIC_RENDER_ENGINE=1)
    if (ANDROID AND TARGET CKSdlGpuRasterizer)
        target_compile_definitions(CK2_3D PRIVATE
                CKRE_ANDROID_RASTERIZER="$<TARGET_FILE_NAME:CKSdlGpuRasterizer>")
        add_dependencies(CK2_3D CKSdlGpuRasterizer)
    endif ()
    ckre_configure_target(CK2_3D)

    # Shared library specific settings
    set_target_properties(CK2_3D PROPERTIES
            RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
            LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib"
            ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib"
    )


    add_custom_command(TARGET CK2_3D POST_BUILD
            COMMAND "${CMAKE_COMMAND}" -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/CK2_3D.ini"
            "$<TARGET_FILE_DIR:CK2_3D>/CK2_3D.ini"
            VERBATIM
    )

    list(APPEND CKRE_TARGETS CK2_3D)
endif ()

if (CKRE_BUILD_STATIC)
    set(CKRE_STATIC_SOURCES ${CKRE_SOURCES})
    list(FILTER CKRE_STATIC_SOURCES EXCLUDE REGEX "\\.rc$")

    add_library(CK2_3DStatic STATIC ${CKRE_STATIC_SOURCES} ${CKRE_PUBLIC_HEADERS} ${CKRE_PRIVATE_HEADERS})
    target_compile_definitions(CK2_3DStatic PRIVATE CKRE_STATIC_RENDER_ENGINE=1)
    ckre_configure_target(CK2_3DStatic)

    if (TARGET CKGLRasterizerStatic)
        target_compile_definitions(CK2_3DStatic PRIVATE CKRE_STATIC_GL_RASTERIZER=1)
        target_link_libraries(CK2_3DStatic PRIVATE $<BUILD_INTERFACE:CKGLRasterizerStatic>)
    endif ()
    if (TARGET CKWebGPURasterizerStatic)
        target_compile_definitions(CK2_3DStatic PRIVATE CKRE_STATIC_WEBGPU_RASTERIZER=1)
        target_link_libraries(CK2_3DStatic PRIVATE $<BUILD_INTERFACE:CKWebGPURasterizerStatic>)
    endif ()
    if (TARGET CKSdlGpuRasterizerStatic)
        target_compile_definitions(CK2_3DStatic PRIVATE CKRE_STATIC_SDL_GPU_RASTERIZER=1)
        target_link_libraries(CK2_3DStatic PRIVATE $<BUILD_INTERFACE:CKSdlGpuRasterizerStatic>)
    endif ()

    # Static library specific settings
    set_target_properties(CK2_3DStatic PROPERTIES
            ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib"
    )

    list(APPEND CKRE_TARGETS CK2_3DStatic)

    if (NOT TARGET CK2_3D)
        add_library(CK2_3D ALIAS CK2_3DStatic)
    endif ()
endif ()

# =============================================================================
# Installation
# =============================================================================
if (CKRE_INSTALL)
    # RCK* implementation classes are not part of the Virtools SDK surface.
    # Building-block authors that need them add include/NeMo2/private.
    set(_ckre_sdk_headers ${CKRE_PUBLIC_HEADERS})
    set(_ckre_implementation_headers ${CKRE_PUBLIC_HEADERS})
    list(FILTER _ckre_sdk_headers EXCLUDE REGEX "/RCK[^/]*$")
    list(FILTER _ckre_implementation_headers INCLUDE REGEX "/RCK[^/]*$")
    install(FILES ${_ckre_sdk_headers}
            DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
            COMPONENT Development
    )
    install(FILES ${_ckre_implementation_headers}
            DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/NeMo2/private
            COMPONENT Development
    )

    # Install CK2_3D to RenderEngines directory (shared) or lib directory (static)
    if (CKRE_BUILD_SHARED AND TARGET CK2_3D)
        install(TARGETS CK2_3D
                EXPORT CKRenderEngineTargets
                RUNTIME DESTINATION RenderEngines COMPONENT Runtime
                LIBRARY DESTINATION RenderEngines COMPONENT Runtime
                ARCHIVE DESTINATION lib COMPONENT Development
        )

        install(FILES ${CKRE_CONFIG_FILES}
                DESTINATION RenderEngines
                COMPONENT Runtime
        )
    endif ()

    if (TARGET CK2_3DStatic)
        install(TARGETS CK2_3DStatic
                EXPORT CKRenderEngineTargets
                ARCHIVE DESTINATION lib COMPONENT Development
        )
    endif ()
endif ()
