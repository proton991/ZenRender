cmake_minimum_required(VERSION 3.24)
project(ZenRender VERSION 0.2.0 LANGUAGES CXX)
include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

option(ZENRENDER_BUILD_RENDERER "Build the renderer and pipeline definitions" OFF)
option(ZENRENDER_BUILD_SCENE "Expose scene input types" OFF)
option(ZENRENDER_BUILD_FEATURES "Build reusable render features and the renderer" OFF)
option(ZENRENDER_ENABLE_ASYNC_PIPELINES "Use ZenRHI pipeline creation tickets" OFF)
option(ZENRENDER_BUILD_TESTS "Build tests for the enabled modules" OFF)
option(ZENRENDER_BUILD_EXAMPLES "Build standalone Vulkan examples" OFF)
option(ZENRENDER_INSTALL "Install ZenRender and its CMake package" ${PROJECT_IS_TOP_LEVEL})

set(ZENRENDER_RELEASE "${PROJECT_VERSION_MAJOR}.${PROJECT_VERSION_MINOR}")
if(NOT TARGET ZenRHI::Core)
    if(ZEN_RHI_SOURCE_DIR)
        if(ZENRENDER_INSTALL AND NOT DEFINED ZENRHI_INSTALL)
            set(ZENRHI_INSTALL ON)
        endif()
        # An installed Foundation imported only inside the RHI subdirectory is invisible to RDG.
        if(NOT TARGET ZenFoundation::Foundation AND NOT ZEN_FOUNDATION_SOURCE_DIR)
            find_package(ZenFoundation ${ZENRENDER_RELEASE} CONFIG QUIET)
        endif()
        add_subdirectory("${ZEN_RHI_SOURCE_DIR}" "${PROJECT_BINARY_DIR}/ZenRHI")
        get_directory_property(rhi_version DIRECTORY "${ZEN_RHI_SOURCE_DIR}" DEFINITION PROJECT_VERSION)
        string(REGEX MATCH "^[0-9]+\\.[0-9]+" rhi_release "${rhi_version}")
        if(NOT rhi_release STREQUAL ZENRENDER_RELEASE)
            message(FATAL_ERROR "ZenRender ${PROJECT_VERSION} requires ZenRHI ${ZENRENDER_RELEASE}.x, found ${rhi_version}")
        endif()
    else()
        find_package(ZenRHI ${ZENRENDER_RELEASE} CONFIG REQUIRED COMPONENTS Core)
    endif()
endif()
get_target_property(foundation_abi ZenFoundation::Foundation INTERFACE_ZenFoundation_ABI)
if(NOT foundation_abi STREQUAL ZENRENDER_RELEASE)
    message(FATAL_ERROR "ZenRender ${PROJECT_VERSION} requires ZenFoundation ${ZENRENDER_RELEASE}.x, found ABI ${foundation_abi}")
endif()

add_library(ZenRenderRDG STATIC
    src/RDG/RenderGraph.cpp
    src/RDG/RDGPassCompiler.cpp
    src/RDG/RDGContext.cpp
    src/RDG/RenderSubmissionHistory.cpp
    src/RDG/RDGResourceManager.cpp
    src/RDG/RDGMetrics.cpp
    src/RDG/RDGDebugSnapshot.cpp
    src/Pipeline/PipelineCache.cpp
    src/Pipeline/PipelineWarmup.cpp)
add_library(ZenRender::RDG ALIAS ZenRenderRDG)
set_target_properties(ZenRenderRDG PROPERTIES EXPORT_NAME RDG)
target_compile_features(ZenRenderRDG PUBLIC cxx_std_20)
target_include_directories(ZenRenderRDG
    PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include> $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
    PRIVATE src)
target_link_libraries(ZenRenderRDG PUBLIC ZenRHI::Core ZenFoundation::Foundation)
if(ZENRENDER_ENABLE_ASYNC_PIPELINES)
    target_compile_definitions(ZenRenderRDG PUBLIC ZENRENDER_ENABLE_ASYNC_PIPELINES=1)
endif()
zen_add_version(ZenRenderRDG ZenRender "${PROJECT_SOURCE_DIR}" "${PROJECT_VERSION}")

if(ZENRENDER_BUILD_RENDERER OR ZENRENDER_BUILD_FEATURES)
    add_subdirectory(src/Renderer)
endif()
if(ZENRENDER_BUILD_SCENE)
    add_subdirectory(src/Scene)
endif()
if(ZENRENDER_BUILD_FEATURES)
    add_subdirectory(src/Features)
endif()

if(ZENRENDER_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()
if(ZENRENDER_BUILD_EXAMPLES)
    add_subdirectory(examples)
endif()

if(ZENRENDER_INSTALL)
    set(package_dir "${CMAKE_INSTALL_LIBDIR}/cmake/ZenRender")
    foreach(module IN ITEMS RDG Renderer Scene Features)
        if(TARGET ZenRender${module})
            install(TARGETS ZenRender${module} EXPORT ZenRenderTargets)
            install(DIRECTORY include/ZenRender/${module} DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/ZenRender"
                PATTERN "DrawScene.h" EXCLUDE)
        endif()
    endforeach()
    if(ZENRENDER_BUILD_FEATURES AND ZENRENDER_BUILD_SCENE)
        install(FILES include/ZenRender/Features/DrawScene.h DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/ZenRender/Features")
    endif()
    install(DIRECTORY include/ZenRender/TestSupport DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/ZenRender" COMPONENT TestSupport)
    install(FILES "${CMAKE_CURRENT_BINARY_DIR}/generated/ZenRender/Version.h" DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/ZenRender")
    install(EXPORT ZenRenderTargets NAMESPACE ZenRender:: DESTINATION "${package_dir}")
    configure_package_config_file(cmake/ZenRenderConfig.cmake.in "${CMAKE_CURRENT_BINARY_DIR}/ZenRenderConfig.cmake"
        INSTALL_DESTINATION "${package_dir}" PATH_VARS CMAKE_INSTALL_INCLUDEDIR)
    write_basic_package_version_file("${CMAKE_CURRENT_BINARY_DIR}/ZenRenderConfigVersion.cmake" COMPATIBILITY SameMinorVersion)
    install(FILES "${CMAKE_CURRENT_BINARY_DIR}/ZenRenderConfig.cmake" "${CMAKE_CURRENT_BINARY_DIR}/ZenRenderConfigVersion.cmake"
        DESTINATION "${package_dir}")
endif()
