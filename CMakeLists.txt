cmake_minimum_required(VERSION 3.16)
project(saimotv-downloader LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(PkgConfig REQUIRED)
pkg_check_modules(GTK3 REQUIRED IMPORTED_TARGET gtk+-3.0)
pkg_check_modules(CURL REQUIRED IMPORTED_TARGET libcurl)

add_executable(saimotv-downloader src/main.cpp)
target_link_libraries(saimotv-downloader PRIVATE PkgConfig::GTK3 PkgConfig::CURL)
target_compile_options(saimotv-downloader PRIVATE -O2 -Wall -Wextra)

if(WIN32)
    target_link_options(saimotv-downloader PRIVATE -mwindows)
endif()
