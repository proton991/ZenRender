cmake_minimum_required(VERSION 3.24)
project(ZenRenderShaderTools LANGUAGES NONE)

enable_testing()
find_package(Python3 3.10 REQUIRED COMPONENTS Interpreter)
find_program(GLSL_VALIDATOR glslangValidator REQUIRED HINTS "$ENV{VULKAN_SDK}/Bin")
add_test(NAME ShaderArtifacts
    COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/test_compile_shader.py" -v)
set_tests_properties(ShaderArtifacts PROPERTIES LABELS unit ENVIRONMENT "GLSL_VALIDATOR=${GLSL_VALIDATOR}")
