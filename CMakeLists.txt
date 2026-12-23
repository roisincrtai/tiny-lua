cmake_minimum_required(VERSION 3.25)

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    project(tiny-lua VERSION 0.1.0 LANGUAGES CXX)
    include(CTest)
endif()

add_library(swift_pal_lua STATIC src/tiny-lua.cpp)
target_include_directories(swift_pal_lua PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_compile_features(swift_pal_lua PUBLIC cxx_std_20)

include("${CMAKE_CURRENT_SOURCE_DIR}/src/cmake/embed.cmake")

if(BUILD_TESTING AND TARGET swift_pal_resource)
    add_executable(lua_tests src/tests/lua_tests.cpp)
    target_link_libraries(lua_tests PRIVATE swift_pal_lua swift_pal_resource)
    add_test(NAME lua.runtime COMMAND lua_tests "${PROJECT_SOURCE_DIR}/share/game/pal2")
endif()
