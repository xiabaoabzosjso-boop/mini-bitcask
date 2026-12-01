cmake_minimum_required(VERSION 3.16)

project(mini_bitcask LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(bitcask_core STATIC
    src/crc32.cpp
    src/record.cpp
)

target_include_directories(bitcask_core
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_compile_features(bitcask_core PUBLIC cxx_std_17)

if(MSVC)
    target_compile_options(bitcask_core PRIVATE /W4)
else()
    target_compile_options(bitcask_core PRIVATE -Wall -Wextra)
endif()

enable_testing()

add_executable(test_record
    tests/test_record.cpp
)

target_link_libraries(test_record PRIVATE bitcask_core)

if(MSVC)
    target_compile_options(test_record PRIVATE /W4)
else()
    target_compile_options(test_record PRIVATE -Wall -Wextra)
endif()

add_test(NAME test_record COMMAND test_record)
