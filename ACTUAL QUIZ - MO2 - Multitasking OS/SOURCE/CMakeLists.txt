cmake_minimum_required(VERSION 3.16)
project(CSOPESYEmulator LANGUAGES CXX)

find_package(Threads REQUIRED)

add_library(emulator src/scheduler.cpp src/memory.cpp src/program.cpp)
target_compile_features(emulator PUBLIC cxx_std_17)
set_target_properties(emulator PROPERTIES CXX_EXTENSIONS OFF)

add_executable(csopesy src/main.cpp)
target_link_libraries(csopesy PRIVATE emulator Threads::Threads)
if(WIN32)
    target_link_libraries(csopesy PRIVATE winmm)
endif()
set_target_properties(csopesy PROPERTIES CXX_EXTENSIONS OFF)
configure_file(src/config.txt config.txt COPYONLY)

include(CTest)
if(BUILD_TESTING)
    add_executable(scheduler_tests src/scheduler_tests.cpp)
    target_link_libraries(scheduler_tests PRIVATE emulator)
    add_test(NAME scheduler_tests COMMAND scheduler_tests)
endif()
