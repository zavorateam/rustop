# SPDX-License-Identifier: Apache-2.0

include(FetchContent)
FetchContent_Declare(
  googletest
  GIT_REPOSITORY https://github.com/google/googletest.git
  GIT_TAG v1.17.0
  FIND_PACKAGE_ARGS NAMES GTest
)
FetchContent_MakeAvailable(googletest)

add_library(libbtop_test)
target_include_directories(libbtop_test PUBLIC ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(libbtop_test PUBLIC libbtop GTest::gtest_main)

add_executable(btop_test cpu_names.cpp tools.cpp)
target_link_libraries(btop_test libbtop_test)

if(BTOP_ENABLE_SANITIZERS)
  target_compile_options(btop_test PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
  target_link_options(btop_test PRIVATE -fsanitize=address,undefined)
endif()
if(BTOP_ENABLE_COVERAGE)
  if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    target_compile_options(btop_test PRIVATE --coverage -O0 -g)
    target_link_options(btop_test PRIVATE --coverage)
  elseif(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    target_compile_options(btop_test PRIVATE -fprofile-instr-generate -fcoverage-mapping -O0 -g)
    target_link_options(btop_test PRIVATE -fprofile-instr-generate -fcoverage-mapping)
  endif()
endif()

include(GoogleTest)
gtest_discover_tests(btop_test)

find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_Interpreter_FOUND AND UNIX)
  add_test(
    NAME btop_cli_smoke
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/smoke/terminal_smoke.py $<TARGET_FILE:btop>
  )
  set_tests_properties(btop_cli_smoke PROPERTIES TIMEOUT 25)
endif()
