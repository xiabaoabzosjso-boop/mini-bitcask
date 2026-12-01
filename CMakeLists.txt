cmake_minimum_required(VERSION 3.16)

project(mini_bitcask LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(Threads REQUIRED)

add_library(bitcask_core STATIC
    src/crc32.cpp
    src/record.cpp
    src/db.cpp
    src/resp.cpp
)

target_include_directories(bitcask_core
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_link_libraries(bitcask_core PUBLIC Threads::Threads)

target_compile_features(bitcask_core PUBLIC cxx_std_17)

if(MSVC)
    target_compile_options(bitcask_core PRIVATE /W4)
else()
    target_compile_options(bitcask_core PRIVATE -Wall -Wextra)
endif()

add_executable(bitcask_cli
    src/main.cpp
)

target_link_libraries(bitcask_cli PRIVATE bitcask_core)

if(MSVC)
    target_compile_options(bitcask_cli PRIVATE /W4)
else()
    target_compile_options(bitcask_cli PRIVATE -Wall -Wextra)
endif()

add_executable(bitcask_server
    src/server.cpp
    src/server_main.cpp
)

target_link_libraries(bitcask_server PRIVATE bitcask_core)

if(WIN32)
    target_link_libraries(bitcask_server PRIVATE ws2_32)
else()
    target_link_libraries(bitcask_server PRIVATE Threads::Threads)
endif()

if(MSVC)
    target_compile_options(bitcask_server PRIVATE /W4)
else()
    target_compile_options(bitcask_server PRIVATE -Wall -Wextra)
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

add_executable(test_db
    tests/test_db.cpp
)

target_link_libraries(test_db PRIVATE bitcask_core)

if(MSVC)
    target_compile_options(test_db PRIVATE /W4)
else()
    target_compile_options(test_db PRIVATE -Wall -Wextra)
endif()

add_test(NAME test_db COMMAND test_db)

add_executable(test_compaction
    tests/test_compaction.cpp
)

target_link_libraries(test_compaction PRIVATE bitcask_core)

if(MSVC)
    target_compile_options(test_compaction PRIVATE /W4)
else()
    target_compile_options(test_compaction PRIVATE -Wall -Wextra)
endif()

add_test(NAME test_compaction COMMAND test_compaction)

add_executable(test_hint
    tests/test_hint.cpp
)

target_link_libraries(test_hint PRIVATE bitcask_core)

if(MSVC)
    target_compile_options(test_hint PRIVATE /W4)
else()
    target_compile_options(test_hint PRIVATE -Wall -Wextra)
endif()

add_test(NAME test_hint COMMAND test_hint)

add_executable(test_concurrency
    tests/test_concurrency.cpp
)

target_link_libraries(test_concurrency PRIVATE bitcask_core Threads::Threads)

if(MSVC)
    target_compile_options(test_concurrency PRIVATE /W4)
else()
    target_compile_options(test_concurrency PRIVATE -Wall -Wextra)
endif()

add_test(NAME test_concurrency COMMAND test_concurrency)

add_executable(test_batch
    tests/test_batch.cpp
)

target_link_libraries(test_batch PRIVATE bitcask_core)

if(MSVC)
    target_compile_options(test_batch PRIVATE /W4)
else()
    target_compile_options(test_batch PRIVATE -Wall -Wextra)
endif()

add_test(NAME test_batch COMMAND test_batch)

add_executable(test_resp
    tests/test_resp.cpp
)

target_link_libraries(test_resp PRIVATE bitcask_core)

if(MSVC)
    target_compile_options(test_resp PRIVATE /W4)
else()
    target_compile_options(test_resp PRIVATE -Wall -Wextra)
endif()

add_test(NAME test_resp COMMAND test_resp)
