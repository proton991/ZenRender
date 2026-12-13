cmake_minimum_required(VERSION 3.24)
project(ZenRenderScenePipelineTest LANGUAGES CXX)
if(PROJECT_IS_TOP_LEVEL)
    find_package(ZenRender CONFIG REQUIRED COMPONENTS RenderCore)
    include(CTest)
endif()

# Also build this directory directly against an installation. Referencing the
# supplied pipeline links every feature factory without any application library.
add_executable(ZenRenderScenePipelineTest ScenePipelineTest.cpp)
target_link_libraries(ZenRenderScenePipelineTest PRIVATE ZenRender::RenderCore)
add_test(NAME ZenRenderScenePipelineTest COMMAND ZenRenderScenePipelineTest)
set_tests_properties(ZenRenderScenePipelineTest PROPERTIES LABELS unit)
