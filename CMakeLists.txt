cmake_minimum_required(VERSION 3.24)
project(T1mer VERSION 1.0.0 DESCRIPTION "Header-only periodic timer"
        LANGUAGES CXX)

option(T1MER_BUILD_TESTS "Build the Catch2 unit tests" OFF)
option(T1MER_BUILD_SMOKE "Build the t1mer_smoke CSV executable" OFF)

if(PROJECT_IS_TOP_LEVEL)
  set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
endif()

add_library(T1mer INTERFACE)
add_library(T1mer::T1mer ALIAS T1mer)
target_include_directories(
  T1mer INTERFACE $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>)
target_compile_features(T1mer INTERFACE cxx_std_20)

if(T1MER_BUILD_SMOKE)
  add_executable(t1mer_smoke smoke/t1mer_smoke.cpp)
  target_link_libraries(t1mer_smoke PRIVATE T1mer::T1mer)
endif()

if(T1MER_BUILD_TESTS)
  include(FetchContent)
  FetchContent_Declare(
    Catch2
    GIT_REPOSITORY https://github.com/catchorg/Catch2.git
    GIT_TAG v3.8.1
    GIT_SHALLOW TRUE
    FIND_PACKAGE_ARGS 3) # an installed Catch2 3.x skips the build
  FetchContent_MakeAvailable(Catch2)
  find_package(Threads REQUIRED)

  enable_testing()
  add_executable(t1mer_tests tests/test_t1mer.cpp)
  target_link_libraries(t1mer_tests PRIVATE T1mer::T1mer Catch2::Catch2WithMain
                                            Threads::Threads)
  add_test(NAME t1mer_tests COMMAND t1mer_tests)
endif()
