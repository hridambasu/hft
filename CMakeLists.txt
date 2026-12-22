cmake_minimum_required(VERSION 3.20)
project(hft VERSION 1.0.0 LANGUAGES CXX
        DESCRIPTION "High-frequency trading system in C++20")

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

option(HFT_NATIVE "Optimise for the build machine's CPU" ON)
option(HFT_BUILD_TESTS "Build the unit tests" ON)
option(HFT_BUILD_BENCH "Build the benchmarks" ON)
option(HFT_WERROR "Treat warnings as errors" OFF)
set(HFT_SANITIZE "" CACHE STRING "Sanitizers to enable, e.g. address,undefined or thread")

find_package(Threads REQUIRED)

add_library(hft INTERFACE)
target_include_directories(hft INTERFACE include)
target_compile_features(hft INTERFACE cxx_std_20)
target_link_libraries(hft INTERFACE Threads::Threads)

add_library(hft_options INTERFACE)
target_compile_options(hft_options INTERFACE
  -Wall -Wextra -Wpedantic -Wshadow -Wconversion
  $<$<BOOL:${HFT_WERROR}>:-Werror>
  $<$<BOOL:${HFT_NATIVE}>:-march=native>)
if(HFT_SANITIZE)
  target_compile_options(hft_options INTERFACE
    -fsanitize=${HFT_SANITIZE} -fno-sanitize-recover=all -fno-omit-frame-pointer)
  target_link_options(hft_options INTERFACE -fsanitize=${HFT_SANITIZE})
endif()

foreach(app exchange trader backtest replay)
  add_executable(hft_${app} apps/${app}.cpp)
  target_link_libraries(hft_${app} PRIVATE hft hft_options)
endforeach()

if(HFT_BUILD_BENCH)
  add_executable(hft_bench bench/bench.cpp)
  target_link_libraries(hft_bench PRIVATE hft hft_options)
endif()

if(HFT_BUILD_TESTS)
  enable_testing()
  find_package(GTest QUIET)
  if(NOT GTest_FOUND)
    include(FetchContent)
    set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
    FetchContent_Declare(googletest
      GIT_REPOSITORY https://github.com/google/googletest.git
      GIT_TAG v1.15.2
      GIT_SHALLOW TRUE)
    FetchContent_MakeAvailable(googletest)
  endif()
  include(GoogleTest)

  add_executable(hft_tests
    tests/core_test.cpp
    tests/matching_test.cpp
    tests/protocol_test.cpp
    tests/trading_test.cpp)
  target_link_libraries(hft_tests PRIVATE hft hft_options GTest::gtest_main)
  gtest_discover_tests(hft_tests DISCOVERY_TIMEOUT 60)

  add_test(NAME live_session
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/scripts/live_test.sh ${CMAKE_CURRENT_BINARY_DIR})
  set_tests_properties(live_session PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE)
endif()
