# A project that uses libjpeg itself and builds libuvc without it.
cmake_minimum_required(VERSION 3.21)
project(libuvc_parent C)

find_package(JPEG REQUIRED)
set(DISABLE_JPEG ON)
add_subdirectory(../../.. libuvc)

foreach(target uvc uvc_static)
  get_target_property(libraries ${target} LINK_LIBRARIES)
  if("JPEG::JPEG" IN_LIST libraries)
    message(FATAL_ERROR "${target} links libjpeg although DISABLE_JPEG is ON")
  endif()
endforeach()
file(READ "${CMAKE_CURRENT_BINARY_DIR}/libuvc/libuvc.pc" pkgconfig)
if(pkgconfig MATCHES "-ljpeg")
  message(FATAL_ERROR "libuvc.pc names libjpeg although DISABLE_JPEG is ON")
endif()
