cmake_minimum_required(VERSION 3.25)

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    project(tiny-lua VERSION 0.1.0 LANGUAGES CXX)
    include(CTest)
endif()

add_library(tiny_lua STATIC src/tiny-lua.cpp)
target_include_directories(tiny_lua PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_compile_features(tiny_lua PUBLIC cxx_std_20)

include("${CMAKE_CURRENT_SOURCE_DIR}/src/cmake/embed.cmake")

if(BUILD_TESTING)
    add_executable(tiny_lua_tests tests/tiny-lua_tests.cpp)
    target_link_libraries(tiny_lua_tests PRIVATE tiny_lua)
    add_test(NAME tiny-lua.runtime COMMAND tiny_lua_tests)
endif()
