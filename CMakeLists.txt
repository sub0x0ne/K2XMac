cmake_minimum_required(VERSION 3.25)
project(K2XMac CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_SYSTEM_NAME STREQUAL "Darwin")
  message(FATAL_ERROR "K2XMac targets macOS Apple Silicon (arm64). For Windows, see https://github.com/dodoflump/K2XPC")
endif()

include(cmake/macos.cmake)
