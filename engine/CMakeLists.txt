cmake_minimum_required(VERSION 3.20)
project(oj_engine LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(Threads REQUIRED)
find_package(PkgConfig REQUIRED)

pkg_check_modules(SECCOMP REQUIRED libseccomp)
pkg_check_modules(PQXX REQUIRED libpqxx)

add_executable(oj_engine
    src/main.cpp
    src/sandbox.cpp
)

target_include_directories(oj_engine PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${SECCOMP_INCLUDE_DIRS}
    ${PQXX_INCLUDE_DIRS}
)

target_link_directories(oj_engine PRIVATE
    ${SECCOMP_LIBRARY_DIRS}
    ${PQXX_LIBRARY_DIRS}
)

target_compile_options(oj_engine PRIVATE
    -O2
    -Wall
    -Wextra
    ${SECCOMP_CFLAGS_OTHER}
    ${PQXX_CFLAGS_OTHER}
)

target_link_libraries(oj_engine PRIVATE
    ${SECCOMP_LIBRARIES}
    ${PQXX_LIBRARIES}
    Threads::Threads
    pq
)
