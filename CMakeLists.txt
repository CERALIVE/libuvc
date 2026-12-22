cmake_minimum_required(VERSION 3.1)
project(libuvc
  VERSION 0.0.7
  LANGUAGES C
)

# Additional search scripts path for libusb-1.0, libjpeg, OpenCV
list(APPEND CMAKE_MODULE_PATH ${CMAKE_CURRENT_LIST_DIR}/cmake)

# Xcode and Visual Studio do not using CMAKE_BUILD_TYPE cache variable
# so we use Release build type only with single configuration generators.
if (NOT CMAKE_CONFIGURATION_TYPES)
  if(NOT CMAKE_BUILD_TYPE)
    message(STATUS "No build type selected, default to Release")
    set(CMAKE_BUILD_TYPE "Release" CACHE STRING "" FORCE)
  endif()
endif()

if(NOT CMAKE_BUILD_TARGET)
    message(STATUS "No target type selected, default to both shared and static library")
    set(CMAKE_BUILD_TARGET "Both" CACHE STRING "" FORCE)
endif()

option(BUILD_EXAMPLE "Build example program" ON)
option(BUILD_TEST "Build test program" OFF)
option(BUILD_TESTING "Build hardware-independent regression tests" OFF)
include(CTest)
option(ENABLE_UVC_DEBUGGING "Enable UVC debugging" OFF)
option(LIBUVC_AUTO_DETACH_KERNEL_DRIVER
  "Auto-detach the kernel driver (e.g. uvcvideo) when claiming UVC interfaces (CeraLive)"
  ON)
option(LIBUVC_REATTACH_GUARD
  "Fork a helper that reattaches the kernel driver if this process dies without closing (Linux only, CeraLive)"
  ON)
set(LIBUVC_SANITIZE "" CACHE STRING
  "Sanitizer to build library and tests with: thread, address, undefined, or empty (CeraLive)")
set_property(CACHE LIBUVC_SANITIZE PROPERTY STRINGS "" thread address undefined)

if(LIBUVC_SANITIZE)
  if(NOT CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    message(FATAL_ERROR "LIBUVC_SANITIZE requires a GNU-compatible compiler")
  endif()
  # Instrumentation has to reach the library, not just the test executable:
  # the races being hunted live in src/device.c, on the libusb event thread.
  # An undefined-behavior report only prints by default; make it fail the test.
  add_compile_options(-fsanitize=${LIBUVC_SANITIZE} -fno-sanitize-recover=undefined
    -fno-omit-frame-pointer -g)
  # Not add_link_options(): that needs CMake 3.13 and this project declares 3.1.
  foreach(linker_flags
      CMAKE_EXE_LINKER_FLAGS
      CMAKE_SHARED_LINKER_FLAGS)
    set(${linker_flags} "${${linker_flags}} -fsanitize=${LIBUVC_SANITIZE}")
  endforeach()
  message(STATUS "Building with -fsanitize=${LIBUVC_SANITIZE}")
endif()

set(libuvc_DESCRIPTION "A cross-platform library for USB video devices")
set(libuvc_URL "https://github.com/libuvc/libuvc")

set(SOURCES 
  src/ctrl.c
  src/ctrl-gen.c
  src/device.c
  src/diag.c
  src/frame.c
  src/init.c
  src/reattach_guard.c
  src/stream.c
  src/misc.c
)

find_package(LibUSB)

# JpegPkg name to differ from shipped with CMake
find_package(JpegPkg QUIET)
if(JPEG_FOUND)
  message(STATUS "Building libuvc with JPEG support.")
  set(LIBUVC_HAS_JPEG TRUE)
  list(APPEND SOURCES src/frame-mjpeg.c)
else()
  message(WARNING "JPEG not found. libuvc will not support JPEG decoding.")
endif()

if(UNIX AND NOT APPLE)
  set(CMAKE_THREAD_PREFER_PTHREAD TRUE)
  set(THREADS_PREFER_PTHREAD_FLAG TRUE)
  find_package(Threads REQUIRED)
  set(threads Threads::Threads)
endif()

if(${CMAKE_BUILD_TARGET} MATCHES "Shared")
  set(BUILD_UVC_SHARED TRUE)
elseif(${CMAKE_BUILD_TARGET} MATCHES "Static")
  set(BUILD_UVC_STATIC TRUE)
elseif(${CMAKE_BUILD_TARGET} MATCHES "Both")
  set(BUILD_UVC_SHARED TRUE)
  set(BUILD_UVC_STATIC TRUE)
else()
  message(FATAL_ERROR "Invalid build type ${CMAKE_BUILD_TARGET}" )
endif()

if(BUILD_UVC_SHARED)
  add_library(uvc SHARED ${SOURCES})
  set_target_properties(uvc PROPERTIES
    VERSION ${libuvc_VERSION}
    SOVERSION ${libuvc_VERSION_MAJOR}
    # Exported name of target within namespace LibUVC
    EXPORT_NAME UVCShared
  )
  list(APPEND UVC_TARGETS uvc)
  if(NOT LibUVC_STATIC)  
    add_library(LibUVC::UVC ALIAS uvc)
  endif()
  # Aliases defined here available only if project included 
  # via addsubdirectory
  add_library(LibUVC::UVCShared ALIAS uvc)
endif()

if(BUILD_UVC_STATIC)
  add_library(uvc_static STATIC ${SOURCES})
  set_target_properties(uvc_static PROPERTIES
    OUTPUT_NAME uvc
    # Exported name of target within namespace LibUVC
    EXPORT_NAME UVCStatic
  )
  list(APPEND UVC_TARGETS uvc_static)
  add_library(LibUVC::UVCStatic ALIAS uvc_static)
  if(LibUVC_STATIC)
    add_library(LibUVC::UVC ALIAS uvc_static)
  endif()
endif()

configure_file(include/libuvc/libuvc_config.h.in
  include/libuvc/libuvc_config.h
  @ONLY
)

foreach(target_name IN LISTS UVC_TARGETS)
  target_include_directories(${target_name}
    PUBLIC
      # Different paths for includes for build and install phase supported 
      # via INSTALL_INTERFACE and BUILD_INTERFACE generator expressions.
      $<BUILD_INTERFACE:${CMAKE_CURRENT_LIST_DIR}/include>
      $<BUILD_INTERFACE:${CMAKE_CURRENT_BINARY_DIR}/include>
      $<INSTALL_INTERFACE:include>
  )
  target_link_libraries(${target_name}
    # libusb-1.0 used internally so we link to it privately.
    PRIVATE LibUSB::LibUSB ${threads}
  )
  if(JPEG_FOUND)
    target_link_libraries(${target_name}
      PRIVATE JPEG::JPEG
    )
  endif()
  set_target_properties(${target_name} PROPERTIES
      PUBLIC_HEADER "include/libuvc/libuvc.h;${CMAKE_CURRENT_BINARY_DIR}/include/libuvc/libuvc_config.h"
  )
  if(ENABLE_UVC_DEBUGGING)
    target_compile_definitions(${target_name}
      PRIVATE
        UVC_DEBUGGING
    )
    find_library(
            log-lib
            log
    )
    target_link_libraries(
            ${target_name}
            PRIVATE
            ${log-lib}
    )
  endif()
endforeach()

if(BUILD_TESTING)
  if(NOT TARGET uvc_static)
    message(FATAL_ERROR
      "BUILD_TESTING requires CMAKE_BUILD_TARGET=Static or Both")
  endif()
  if(NOT UNIX OR APPLE OR NOT CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    message(FATAL_ERROR
      "The libuvc regression tests require Linux and GNU-compatible --wrap")
  endif()

  add_executable(uvc_descriptor_assertions tests/descriptor_assertions.c)
  add_executable(uvc_negotiation_assertions tests/negotiation_assertions.c)
  add_executable(uvc_transfer_assertions tests/transfer_assertions.c)
  add_executable(uvc_frame_assertions tests/frame_assertions.c)
  add_executable(uvc_teardown_assertions tests/teardown_assertions.c)
  add_executable(uvc_status_race_assertions tests/status_race_assertions.c)
  add_executable(uvc_event_thread_assertions tests/event_thread_assertions.c)

  set(UVC_TEST_TARGETS
    uvc_descriptor_assertions
    uvc_negotiation_assertions
    uvc_transfer_assertions
    uvc_frame_assertions
    uvc_teardown_assertions
    uvc_status_race_assertions
    uvc_event_thread_assertions)

  # The backstop is Linux-only and can be configured out, so its cases only
  # exist when it does.
  if(LIBUVC_REATTACH_GUARD)
    add_executable(uvc_reattach_guard_assertions tests/reattach_guard_assertions.c)
    list(APPEND UVC_TEST_TARGETS uvc_reattach_guard_assertions)
  endif()

  foreach(test_target ${UVC_TEST_TARGETS})
    target_link_libraries(${test_target}
      PRIVATE uvc_static LibUSB::LibUSB ${threads})
    if(JPEG_FOUND)
      target_link_libraries(${test_target} PRIVATE JPEG::JPEG)
    endif()
  endforeach()

  set_property(TARGET uvc_descriptor_assertions APPEND_STRING
    PROPERTY LINK_FLAGS " -Wl,--wrap=libusb_get_device_descriptor -Wl,--wrap=uvc_get_device_descriptor")

  set_property(TARGET uvc_negotiation_assertions APPEND_STRING
    PROPERTY LINK_FLAGS " -Wl,--wrap=libusb_control_transfer -Wl,--wrap=libusb_detach_kernel_driver -Wl,--wrap=libusb_claim_interface -Wl,--wrap=libusb_attach_kernel_driver -Wl,-Map=${CMAKE_CURRENT_BINARY_DIR}/02-link.map")
  set_property(TARGET uvc_transfer_assertions APPEND_STRING
    PROPERTY LINK_FLAGS " -Wl,--wrap=libusb_submit_transfer -Wl,--wrap=libusb_free_transfer -Wl,--wrap=free")
  foreach(seam fprintf malloc calloc realloc free pthread_create pthread_join pthread_cond_wait
      pthread_cond_timedwait pthread_cond_broadcast pthread_mutex_lock pthread_mutex_unlock
      clock_gettime libusb_cancel_transfer
      pthread_mutex_init pthread_cond_init libusb_control_transfer
      libusb_alloc_transfer libusb_free_transfer libusb_submit_transfer
      libusb_detach_kernel_driver libusb_claim_interface
      libusb_release_interface libusb_attach_kernel_driver libusb_set_interface_alt_setting)
    set_property(TARGET uvc_frame_assertions APPEND_STRING
      PROPERTY LINK_FLAGS " -Wl,--wrap=${seam}")
  endforeach()
  set_property(TARGET uvc_teardown_assertions APPEND_STRING
    PROPERTY LINK_FLAGS " -Wl,--wrap=libusb_submit_transfer -Wl,--wrap=libusb_cancel_transfer -Wl,--wrap=libusb_release_interface -Wl,--wrap=libusb_attach_kernel_driver -Wl,--wrap=libusb_set_interface_alt_setting -Wl,--wrap=libusb_close -Wl,--wrap=libusb_unref_device -Wl,--wrap=nanosleep")
  # nanosleep is deliberately NOT wrapped here: the race case needs uvc_close()'s
  # bounded drain to really sleep so the event thread really interleaves with it.
  set_property(TARGET uvc_status_race_assertions APPEND_STRING
    PROPERTY LINK_FLAGS " -Wl,--wrap=libusb_submit_transfer -Wl,--wrap=libusb_cancel_transfer -Wl,--wrap=libusb_release_interface -Wl,--wrap=libusb_attach_kernel_driver -Wl,--wrap=libusb_set_interface_alt_setting -Wl,--wrap=libusb_close -Wl,--wrap=libusb_unref_device")
  set_property(TARGET uvc_event_thread_assertions APPEND_STRING
    PROPERTY LINK_FLAGS " -Wl,--wrap=libusb_handle_events_completed -Wl,--wrap=libusb_close -Wl,--wrap=libusb_unref_device")

  foreach(case_name
      h264
      h265
      truncated_format
      truncated_frame
      degenerate_h26x
      scanner_vs_oversized
      scanner_vs_zero
      scanner_vs_header_short
      scanner_vc_oversized
      scanner_vc_zero
      scanner_vc_header_short
      interface_numbers
      missing_altsetting
      descriptor_lengths
      missing_format
      foreign_descriptor
      high_values
      diag_intervals
      format_intervals)
    add_test(NAME libuvc.descriptor.${case_name}
      COMMAND uvc_descriptor_assertions --case ${case_name})
  endforeach()
  set_tests_properties(
    libuvc.descriptor.scanner_vs_zero
    libuvc.descriptor.scanner_vc_zero
    PROPERTIES TIMEOUT 2)
  foreach(case_name h264 h265 near_match probe_set_error probe_get_error
      interface_fallback exact_interval exact_refusal exact_competing exact_readback
      exact_set_error exact_get_error integer_rates integer_refusal)
    add_test(NAME libuvc.negotiation.${case_name}
      COMMAND uvc_negotiation_assertions --case ${case_name})
  endforeach()
  foreach(case_name terminal_statuses retry_success retry_failure)
    add_test(NAME libuvc.transfer.${case_name}
      COMMAND uvc_transfer_assertions --case ${case_name})
  endforeach()
  foreach(case_name raw compressed metadata image wait_image meta_failure callback
      open_buffers sync transfer buffer thread submission bounds
      boundaries wire_bounds error_eof error_fid iso_damage iso_orders bulk_orders damage_callback
      delayed_callback damage_poll damage_delayed damage_stop retry_regressions
      bulk_timeouts iso_timeouts restart late_completion bulk_rest spec_bulk spec_iso
      bulk_sync header_fields stream_lost restart_inside header_warning live_bulk live_iso
      live_model cost_bulk cost_iso stream_interface endpoint_budget
      interface_lookup claim_numbers transfers_gone_bulk transfers_gone_iso)
    add_test(NAME libuvc.frame.${case_name}
      COMMAND uvc_frame_assertions --case ${case_name})
    set_tests_properties(libuvc.frame.${case_name} PROPERTIES TIMEOUT 5)
  endforeach()
  # cost_bulk replays 231,336 single losses, each through a stream open, start,
  # stop and close. That takes about a second of CPU in a Debug build, and a
  # slow shared runner needed more than 5 s. Bound it for a hang, not the work.
  set_tests_properties(libuvc.frame.cost_bulk PROPERTIES TIMEOUT 60)
  foreach(case_name
      status_xfer_stops_before_control_release
      every_claimed_interface_released_control_last
      no_status_endpoint_unchanged
      sparse_interfaces_control_released_last
      high_index_interfaces_released
      cancel_not_found_still_drains
      undeliverable_status_xfer_quarantines)
    add_test(NAME libuvc.teardown.${case_name}
      COMMAND uvc_teardown_assertions --case ${case_name})
  endforeach()
  set_tests_properties(
    libuvc.teardown.undeliverable_status_xfer_quarantines
    PROPERTIES TIMEOUT 5)

  if(LIBUVC_REATTACH_GUARD)
    # Asserts what a quarantining close leaves behind FOR the backstop, so it
    # only means anything when the backstop is compiled in.
    add_test(NAME libuvc.teardown.quarantined_handle_stays_armed
      COMMAND uvc_teardown_assertions --case quarantined_handle_stays_armed)
    set_tests_properties(libuvc.teardown.quarantined_handle_stays_armed
      PROPERTIES TIMEOUT 5)

    set_property(TARGET uvc_reattach_guard_assertions APPEND_STRING
      PROPERTY LINK_FLAGS " -Wl,--wrap=ioctl -Wl,--wrap=libusb_detach_kernel_driver -Wl,--wrap=libusb_claim_interface -Wl,--wrap=libusb_release_interface -Wl,--wrap=libusb_set_interface_alt_setting -Wl,--wrap=libusb_attach_kernel_driver -Wl,--wrap=libusb_get_device_descriptor -Wl,--wrap=libusb_get_bus_number -Wl,--wrap=libusb_get_device_address")
    foreach(case_name
        rebinds_after_sigkill
        disarmed_interfaces_are_not_rebound
        busy_interface_is_retried
        rebinds_despite_a_foreign_atfork_handler
        connect_ioctl_is_what_libusb_would_issue
        claiming_an_interface_arms_the_guard
        claim_failure_after_detach_reattaches
        failed_reattach_after_failed_claim_stays_armed
        detach_failure_leaves_nothing_armed)
      add_test(NAME libuvc.reattach.${case_name}
        COMMAND uvc_reattach_guard_assertions --case ${case_name})
    endforeach()
    # These wait on a forked helper rather than on anything they control, so the
    # bound is the helper's settle budget plus slack, not the work itself.
    set_tests_properties(
      libuvc.reattach.rebinds_after_sigkill
      libuvc.reattach.disarmed_interfaces_are_not_rebound
      libuvc.reattach.busy_interface_is_retried
      libuvc.reattach.rebinds_despite_a_foreign_atfork_handler
      PROPERTIES TIMEOUT 30)
  endif()

  add_test(NAME libuvc.race.close_races_status_callback
    COMMAND uvc_status_race_assertions --case close_races_status_callback)
  # Generous because the case is deliberately iterated, and a sanitized build
  # multiplies that; a hang here means the drain deadlocked, not that it is slow.
  set_tests_properties(libuvc.race.close_races_status_callback
    PROPERTIES TIMEOUT 180)

  add_test(NAME libuvc.event_thread.reopen_services_events
    COMMAND uvc_event_thread_assertions --case reopen_services_events)
  set_tests_properties(libuvc.event_thread.reopen_services_events
    PROPERTIES TIMEOUT 30)

  if(LIBUVC_SANITIZE MATCHES "address")
    # A clean run proves nothing if leaks go unreported. leak_control leaks on
    # purpose, and this passes only on LeakSanitizer's own exit code and report.
    # 23 tells that exit apart from a failed CHECK, which exits with 1, as
    # AddressSanitizer does by default.
    add_test(NAME libuvc.sanitizer.leak_is_reported
      COMMAND sh -c [[
        report=$(ASAN_OPTIONS=detect_leaks=1:exitcode=23 "$1" --case leak_control 2>&1)
        code=$?
        printf '%s\nexit code %s\n' "$report" "$code"
        [ "$code" -eq 23 ] || exit 1
        case $report in
          *'LeakSanitizer: detected memory leaks'*) exit 0 ;;
        esac
        exit 1]]
        sh $<TARGET_FILE:uvc_frame_assertions>)
    set_tests_properties(libuvc.sanitizer.leak_is_reported
      PROPERTIES TIMEOUT 30)
  endif()
endif()

if(BUILD_EXAMPLE)
  add_executable(example src/example.c)
  find_package(Threads)
  target_link_libraries(example
    PRIVATE
      LibUVC::UVC
      Threads::Threads
  )
endif()

if(BUILD_TEST)
  # OpenCV defines targets with transitive dependencies not with namespaces but using opencv_ prefix. 
  # This targets provide necessary include directories and linked flags.
  find_package(OpenCVPkg REQUIRED
    COMPONENTS
      opencv_core
      opencv_highgui
  )

  add_executable(uvc_test src/test.c)
  target_link_libraries(uvc_test
    PRIVATE
      LibUVC::UVC
      opencv_core
      opencv_highgui
  )
endif()


include(GNUInstallDirs)
set(CMAKE_INSTALL_CMAKEDIR ${CMAKE_INSTALL_LIBDIR}/cmake/libuvc)

install(
  TARGETS ${UVC_TARGETS}
  EXPORT libuvcTargets
  LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
  ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
  INCLUDES DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
  PUBLIC_HEADER DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/libuvc
)

install(EXPORT libuvcTargets
  FILE libuvcTargets.cmake
  NAMESPACE LibUVC::
  DESTINATION ${CMAKE_INSTALL_CMAKEDIR}
)

install(FILES 
    cmake/FindLibUSB.cmake
    cmake/FindJpegPkg.cmake
  DESTINATION ${CMAKE_INSTALL_CMAKEDIR}
)

include(CMakePackageConfigHelpers)
write_basic_package_version_file(libuvcConfigVersion.cmake
  COMPATIBILITY AnyNewerVersion
)

install(FILES
  ${CMAKE_CURRENT_BINARY_DIR}/libuvcConfigVersion.cmake
  DESTINATION ${CMAKE_INSTALL_CMAKEDIR}
)

if(JPEG_FOUND)
  # If we have used JPEG library we need to 
  # add linker flag for it in config file for pkgconfig
  set(PKGCONFIG_JPEG_LDFLAG "-ljpeg")
endif()

configure_file(libuvc.pc.in
  ${PROJECT_BINARY_DIR}/libuvc.pc
  @ONLY
)

install(FILES
  ${CMAKE_CURRENT_BINARY_DIR}/libuvc.pc
  DESTINATION ${CMAKE_INSTALL_LIBDIR}/pkgconfig
)

install(FILES libuvcConfig.cmake
  DESTINATION ${CMAKE_INSTALL_CMAKEDIR}
)

