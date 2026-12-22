# A project that links the installed static library and asks for nothing else.
cmake_minimum_required(VERSION 3.21)
project(libuvc_consumer C)

find_package(libuvc REQUIRED)
add_executable(consumer main.c)
target_link_libraries(consumer PRIVATE LibUVC::UVCStatic)
