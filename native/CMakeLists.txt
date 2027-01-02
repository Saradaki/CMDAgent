cmake_minimum_required(VERSION 3.20)
project(CMDAgentNative VERSION 0.5.1 LANGUAGES CXX)

# 仅支持 64 位（x64）：已彻底舍弃 32 位构建。
if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR
        "CMDAgent 仅支持 64 位（x64）构建，已彻底舍弃 32 位。"
        "请使用 x64 工具链/生成器（MSVC 加 -A x64；MinGW/zig 用 x86_64 目标）。")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(CMDAGENT_SOURCES
    src/common.cpp
    src/config.cpp
    src/reasoning.cpp
    src/skills.cpp
    src/permissions.cpp
    src/safety.cpp
    src/executor.cpp
    src/client.cpp
    src/agent.cpp
    src/session.cpp
    src/cli.cpp
    src/bootstrap.cpp
    src/prompts.cpp
    src/roles.cpp
    src/mcp.cpp
    src/http.cpp
    src/search.cpp
    src/update.cpp
)

add_library(cmdagent_native_lib ${CMDAGENT_SOURCES})
target_include_directories(cmdagent_native_lib PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party
)
target_link_libraries(cmdagent_native_lib PUBLIC winhttp ws2_32)
if(MSVC)
    target_compile_options(cmdagent_native_lib PUBLIC /W4 /permissive- /utf-8)
else()
    target_compile_options(cmdagent_native_lib PUBLIC -Wall -Wextra -Wpedantic)
endif()

add_executable(CMDAgent src/main.cpp)
target_link_libraries(CMDAgent PRIVATE cmdagent_native_lib)
if(MSVC)
    target_link_options(CMDAgent PRIVATE /ENTRY:wmainCRTStartup)
else()
    target_link_options(CMDAgent PRIVATE -municode)
endif()
set_target_properties(CMDAgent PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

enable_testing()
add_executable(cmdagent_native_tests tests/native_tests.cpp)
target_link_libraries(cmdagent_native_tests PRIVATE cmdagent_native_lib)
if(WIN32)
    target_link_libraries(cmdagent_native_tests PRIVATE ws2_32)
endif()
add_test(NAME cmdagent_native_tests COMMAND cmdagent_native_tests)
