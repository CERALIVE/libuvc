cmake_minimum_required(VERSION 3.21)
project(libuvc
  VERSION 0.0.10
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
option(DISABLE_JPEG "Disable JPEG support" OFF)
option(ENABLE_WARNINGS "Build with a common set of compiler warnings enabled" ON)
option(WARNINGS_AS_ERRORS "Turn compiler warnings into errors (used by CI)" OFF)
option(LIBUVC_BUILD_GTEST
  "Build upstream's GoogleTest suite in test/, separate from BUILD_TESTING (CeraLive)" OFF)
option(BUILD_FUZZERS "Build the libFuzzer targets (requires clang and LIBUVC_BUILD_GTEST)" OFF)
option(LIBUVC_INSTALL "Generate the install rules" ON)
set(LIBUVC_PACKETS_PER_TRANSFER_MAX "" CACHE STRING
  "Maximum isochronous packets per transfer, 1 to 32 (empty: 32); lower it if streaming fails with ENOMEM, e.g. on Android")
set(LIBUVC_SANITIZE "" CACHE STRING
  "Sanitizer to build library and tests with: thread, address, undefined, address,undefined or empty (CeraLive)")
set_property(CACHE LIBUVC_SANITIZE PROPERTY STRINGS "" thread address undefined address,undefined)

# Applied to every target defined below, including the example and test
# programs. Kept off for MSVC, which does not understand these flags.
if(ENABLE_WARNINGS AND NOT MSVC)
  add_compile_options(-Wall -Wextra)
endif()
if(WARNINGS_AS_ERRORS)
  if(MSVC)
    add_compile_options(/WX)
  else()
    add_compile_options(-Werror)
  endif()
endif()

if(LIBUVC_SANITIZE)
  if(NOT CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    message(FATAL_ERROR "LIBUVC_SANITIZE requires a GNU-compatible compiler")
  endif()
  # Instrumentation has to reach the library, not just the test executable:
  # the races being hunted live in src/device.c, on the libusb event thread.
  # An undefined-behavior report only prints by default; make it fail the test.
  add_compile_options(-fsanitize=${LIBUVC_SANITIZE} -fno-sanitize-recover=undefined
    -fno-omit-frame-pointer -g)
  add_link_options(-fsanitize=${LIBUVC_SANITIZE})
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

# Not JPEG_FOUND: a parent project that uses JPEG itself has set that already.
set(LIBUVC_HAS_JPEG FALSE)
if(DISABLE_JPEG)
  message(STATUS "libuvc will not support JPEG decoding.")
else()
  # JpegPkg name to differ from shipped with CMake
  find_package(JpegPkg QUIET)
  if(JPEG_FOUND)
    message(STATUS "Building libuvc with JPEG support.")
    set(LIBUVC_HAS_JPEG TRUE)
    list(APPEND SOURCES src/frame-mjpeg.c)
  else()
    message(WARNING "JPEG not found. libuvc will not support JPEG decoding.")
  endif()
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
  if(LIBUVC_HAS_JPEG)
    target_link_libraries(${target_name}
      PRIVATE JPEG::JPEG
    )
  endif()
  set_target_properties(${target_name} PROPERTIES
      PUBLIC_HEADER "include/libuvc/libuvc.h;${CMAKE_CURRENT_BINARY_DIR}/include/libuvc/libuvc_config.h"
  )
  if(NOT "${LIBUVC_PACKETS_PER_TRANSFER_MAX}" STREQUAL "")
    target_compile_definitions(${target_name}
      PRIVATE
        LIBUVC_PACKETS_PER_TRANSFER_MAX=${LIBUVC_PACKETS_PER_TRANSFER_MAX}
    )
  endif()
  if(ENABLE_UVC_DEBUGGING)
    target_compile_definitions(${target_name}
      PRIVATE
        UVC_DEBUGGING
    )
    # UVC_DEBUG goes to logcat on Android and to stderr elsewhere, so only
    # Android needs liblog. Looking it up unconditionally left non-Android
    # builds linking against log-lib-NOTFOUND.
    if(ANDROID)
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
  if(ENABLE_UVC_DEBUGGING)
    target_compile_definitions(uvc_frame_assertions PRIVATE LIBUVC_TEST_DEBUG_TRACES)
  endif()
  add_executable(uvc_whole_picture_assertions tests/whole_picture_assertions.c)
  add_executable(uvc_teardown_assertions tests/teardown_assertions.c)
  add_executable(uvc_status_race_assertions tests/status_race_assertions.c)
  add_executable(uvc_registration_assertions tests/registration_assertions.c)
  add_executable(uvc_event_thread_assertions tests/event_thread_assertions.c)
  add_executable(uvc_control_assertions tests/control_assertions.c)
  # Its own copy of device.c, so that the debug messages are compiled too.
  add_executable(uvc_status_assertions tests/status_assertions.c src/device.c)
  target_compile_definitions(uvc_status_assertions PRIVATE UVC_DEBUGGING)
  add_executable(uvc_reattach_guard_assertions tests/reattach_guard_assertions.c)

  set(UVC_TEST_TARGETS
    uvc_descriptor_assertions
    uvc_negotiation_assertions
    uvc_transfer_assertions
    uvc_frame_assertions
    uvc_whole_picture_assertions
    uvc_teardown_assertions
    uvc_status_race_assertions
    uvc_registration_assertions
    uvc_event_thread_assertions
    uvc_control_assertions
    uvc_status_assertions
    uvc_reattach_guard_assertions)

  # The MJPEG decoder can be left out, so its cases only exist when it is there.
  if(LIBUVC_HAS_JPEG)
    add_executable(uvc_mjpeg_assertions tests/mjpeg_assertions.c)
    list(APPEND UVC_TEST_TARGETS uvc_mjpeg_assertions)
  endif()

  foreach(test_target ${UVC_TEST_TARGETS})
    # The cases count packets too, so they need the library's limit.
    if(NOT "${LIBUVC_PACKETS_PER_TRANSFER_MAX}" STREQUAL "")
      target_compile_definitions(${test_target}
        PRIVATE LIBUVC_PACKETS_PER_TRANSFER_MAX=${LIBUVC_PACKETS_PER_TRANSFER_MAX})
    endif()
    target_link_libraries(${test_target}
      PRIVATE uvc_static LibUSB::LibUSB ${threads})
    if(LIBUVC_HAS_JPEG)
      target_link_libraries(${test_target} PRIVATE JPEG::JPEG)
    endif()
  endforeach()

  foreach(seam malloc calloc realloc strdup free uvc_get_device_descriptor
      libusb_get_device_descriptor libusb_get_device_list libusb_free_device_list
      libusb_get_config_descriptor libusb_free_config_descriptor
      libusb_ref_device libusb_unref_device libusb_get_device
      libusb_open libusb_wrap_sys_device libusb_close
      libusb_get_bus_number libusb_get_device_address libusb_get_string_descriptor_ascii
      libusb_set_auto_detach_kernel_driver libusb_detach_kernel_driver
      libusb_attach_kernel_driver libusb_claim_interface
      libusb_release_interface libusb_set_interface_alt_setting
      libusb_alloc_transfer libusb_free_transfer
      libusb_submit_transfer libusb_cancel_transfer
      libusb_handle_events_timeout_completed nanosleep)
    set_property(TARGET uvc_descriptor_assertions APPEND_STRING
      PROPERTY LINK_FLAGS " -Wl,--wrap=${seam}")
  endforeach()

  set_property(TARGET uvc_negotiation_assertions APPEND_STRING
    PROPERTY LINK_FLAGS " -Wl,--wrap=libusb_alloc_transfer")
  set_property(TARGET uvc_negotiation_assertions APPEND_STRING
    PROPERTY LINK_FLAGS " -Wl,--wrap=libusb_control_transfer -Wl,--wrap=libusb_detach_kernel_driver -Wl,--wrap=libusb_claim_interface -Wl,--wrap=libusb_attach_kernel_driver -Wl,-Map=${CMAKE_CURRENT_BINARY_DIR}/02-link.map")
  set_property(TARGET uvc_transfer_assertions APPEND_STRING
    PROPERTY LINK_FLAGS " -Wl,--wrap=libusb_submit_transfer -Wl,--wrap=libusb_free_transfer -Wl,--wrap=free")
  foreach(seam fprintf __fprintf_chk __vfprintf_chk
      malloc calloc realloc free pthread_create pthread_join pthread_cond_wait
      pthread_cond_timedwait pthread_cond_broadcast pthread_mutex_lock pthread_mutex_unlock
      clock_gettime libusb_cancel_transfer
      pthread_mutex_init pthread_cond_init libusb_control_transfer
      libusb_alloc_transfer libusb_free_transfer libusb_submit_transfer
      libusb_detach_kernel_driver libusb_claim_interface
      libusb_release_interface libusb_attach_kernel_driver libusb_set_interface_alt_setting
      libusb_clear_halt libusb_init libusb_exit libusb_open libusb_close libusb_ref_device libusb_unref_device
      libusb_get_config_descriptor libusb_free_config_descriptor
      libusb_get_device_descriptor
      libusb_get_bus_number libusb_get_device_address
      libusb_handle_events_timeout_completed libusb_interrupt_event_handler
      libusb_get_ss_endpoint_companion_descriptor uvc_reattach_guard_destroy)
    set_property(TARGET uvc_frame_assertions APPEND_STRING
      PROPERTY LINK_FLAGS " -Wl,--wrap=${seam}")
  endforeach()
  foreach(seam pthread_cond_timedwait libusb_control_transfer libusb_submit_transfer
      libusb_cancel_transfer libusb_claim_interface libusb_release_interface
      libusb_detach_kernel_driver libusb_attach_kernel_driver libusb_clear_halt
      libusb_set_interface_alt_setting libusb_get_ss_endpoint_companion_descriptor)
    set_property(TARGET uvc_whole_picture_assertions APPEND_STRING
      PROPERTY LINK_FLAGS " -Wl,--wrap=${seam}")
  endforeach()
  set_property(TARGET uvc_teardown_assertions APPEND_STRING
    PROPERTY LINK_FLAGS " -Wl,--wrap=libusb_clear_halt -Wl,--wrap=libusb_free_config_descriptor")
  set_property(TARGET uvc_teardown_assertions APPEND_STRING
    PROPERTY LINK_FLAGS " -Wl,--wrap=libusb_control_transfer -Wl,--wrap=libusb_set_auto_detach_kernel_driver -Wl,--wrap=libusb_submit_transfer -Wl,--wrap=libusb_cancel_transfer -Wl,--wrap=libusb_release_interface -Wl,--wrap=libusb_attach_kernel_driver -Wl,--wrap=libusb_set_interface_alt_setting -Wl,--wrap=libusb_close -Wl,--wrap=libusb_unref_device -Wl,--wrap=libusb_handle_events_timeout_completed -Wl,--wrap=nanosleep")
  # nanosleep is deliberately NOT wrapped here: the race case needs uvc_close()'s
  # bounded drain to really sleep so the event thread really interleaves with it.
  set_property(TARGET uvc_status_race_assertions APPEND_STRING
    PROPERTY LINK_FLAGS " -Wl,--wrap=libusb_submit_transfer -Wl,--wrap=libusb_cancel_transfer -Wl,--wrap=libusb_release_interface -Wl,--wrap=libusb_attach_kernel_driver -Wl,--wrap=libusb_set_interface_alt_setting -Wl,--wrap=libusb_close -Wl,--wrap=libusb_unref_device -Wl,--wrap=libusb_handle_events_timeout_completed")
  foreach(seam libusb_handle_events_timeout_completed libusb_interrupt_event_handler
      libusb_open libusb_close libusb_ref_device libusb_unref_device
      libusb_get_config_descriptor libusb_free_config_descriptor libusb_get_device_descriptor
      libusb_detach_kernel_driver libusb_claim_interface libusb_set_interface_alt_setting
      libusb_release_interface libusb_attach_kernel_driver libusb_submit_transfer)
    set_property(TARGET uvc_event_thread_assertions APPEND_STRING
      PROPERTY LINK_FLAGS " -Wl,--wrap=${seam}")
  endforeach()
  set_property(TARGET uvc_control_assertions APPEND_STRING
    PROPERTY LINK_FLAGS " -Wl,--wrap=libusb_control_transfer")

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
      format_intervals
      diag_depth
      format_depth
      no_match
      unreadable_device
      no_camera_terminal
      encoding_unit
      after_endpoint
      parser_short_block
      format_fields
      null_endpoint_control
      no_linked_stream
      no_linked_stream_encoding_unit
      alloc_sweep_open
      alloc_sweep_wrap
      alloc_sweep_list
      alloc_sweep_find
      libusb_no_mem_open
      libusb_no_mem_list
      libusb_no_mem_find
      open_reads_no_names)
    add_test(NAME libuvc.descriptor.${case_name}
      COMMAND uvc_descriptor_assertions --case ${case_name})
  endforeach()
  set_tests_properties(
    libuvc.descriptor.scanner_vs_zero
    libuvc.descriptor.scanner_vc_zero
    PROPERTIES TIMEOUT 2)
  foreach(case_name h264 h265 near_match probe_set_error probe_get_error
      payload_commit_explicit_empty payload_commit_sizes payload_commit_unknown_max payload_commit_start
      probe_size_lengths probe_size_answers probe_size_short probe_size_max
      interface_fallback exact_interval exact_refusal exact_competing exact_readback
      exact_set_error exact_get_error integer_rates integer_refusal
      null_format_id format_ids still_interface still_interface_host_sizes answer_time)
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
      oversize_bulk oversize_iso oversize_split oversize_markerless oversize_loss oversize_notify
      oversize_loss_short oversize_notify_short
      delayed_callback damage_poll damage_delayed damage_stop retry_regressions
      bulk_timeouts iso_timeouts restart late_completion bulk_rest spec_bulk spec_iso
      bulk_sync header_fields stream_lost restart_inside header_warning live_bulk live_iso
      live_compressed live_model cost_bulk cost_compressed cost_iso stream_interface endpoint_budget
      interface_lookup claim_numbers transfers_gone_bulk transfers_gone_iso
      frame_source empty_frame refused_growth duplicate_metadata duplicate_refused
      odd_size_start resize_poll mode_poll current_ctrl
      start_cause_no_device start_cause_no_mem start_cause_busy start_cause_access
      start_cause_io start_cause_other thread_failure_first_open thread_failure_reopen
      thread_failure_second_device open_status_refused
      open_transfer_refused companion_no_mem init_no_mem
      null_endpoint_bulk null_endpoint_iso stop_request_bulk stop_request_iso)
    add_test(NAME libuvc.frame.${case_name}
      COMMAND uvc_frame_assertions --case ${case_name})
    set_tests_properties(libuvc.frame.${case_name} PROPERTIES TIMEOUT 5)
  endforeach()
  # cost_bulk replays 231,336 single losses, each through a stream open, start,
  # stop and close. That takes about a second of CPU in a Debug build, and a
  # slow shared runner needed more than 5 s. Bound it for a hang, not the work.
  set_tests_properties(libuvc.frame.cost_bulk libuvc.frame.cost_compressed PROPERTIES TIMEOUT 60)
  # Real picture sizes, for every camera, format and seed: bound a hang, not the work.
  foreach(case_name all_whole all_whole_noise exact_empty exact_no_empty padded no_eof eof_if_it_fits
      error_flag faults restart_inside restart_fresh leftover_at_start lookalikes
      other_header_length other_header_inside shared_request changed_header bare_header
      one_look_alike rests_name_nothing nothing_earns_trust
      ceiling endless unplugged storm split_pictures changing_headers mode_change wire requests
      raw_unchanged iso_unchanged callback_gets_both hard_ceiling)
    add_test(NAME libuvc.whole_picture.${case_name}
      COMMAND uvc_whole_picture_assertions --case ${case_name})
    set_tests_properties(libuvc.whole_picture.${case_name} PROPERTIES TIMEOUT 60)
  endforeach()
  foreach(case_name
      status_xfer_stops_before_control_release
      every_claimed_interface_released_control_last
      no_status_endpoint_unchanged
      sparse_interfaces_control_released_last
      high_index_interfaces_released
      cancel_not_found_still_drains
      undeliverable_status_xfer_quarantines
      linked_stream_released_after_status
      silent_camera_closes_in_time
      question_decides_close)
    add_test(NAME libuvc.teardown.${case_name}
      COMMAND uvc_teardown_assertions --case ${case_name})
  endforeach()
  set_tests_properties(
    libuvc.teardown.undeliverable_status_xfer_quarantines
    PROPERTIES TIMEOUT 5)

  set_property(TARGET uvc_reattach_guard_assertions APPEND_STRING
    PROPERTY LINK_FLAGS " -Wl,--wrap=pipe2 -Wl,--wrap=ioctl -Wl,--wrap=setsid -Wl,--wrap=syscall -Wl,--wrap=libusb_control_transfer -Wl,--wrap=libusb_set_auto_detach_kernel_driver -Wl,--wrap=libusb_detach_kernel_driver -Wl,--wrap=libusb_claim_interface -Wl,--wrap=libusb_release_interface -Wl,--wrap=libusb_set_interface_alt_setting -Wl,--wrap=libusb_attach_kernel_driver -Wl,--wrap=libusb_get_device_descriptor -Wl,--wrap=libusb_get_bus_number -Wl,--wrap=libusb_get_device_address")
  # What a claim still owes the kernel does not depend on the backstop.
  foreach(case_name
      driver_owed_after_detach_error
      driver_owed_after_missing_driver
      driver_owed_after_silent_release)
    add_test(NAME libuvc.claim.${case_name}
      COMMAND uvc_reattach_guard_assertions --case ${case_name})
  endforeach()

  # The backstop is Linux-only and can be configured out, so its cases only
  # exist when it does.
  if(LIBUVC_REATTACH_GUARD)
    # These assert what a quarantining close leaves behind FOR the backstop, so
    # they only mean anything when the backstop is compiled in.
    foreach(case_name
        quarantined_handle_stays_armed
        quarantined_status_keeps_linked_stream
        quarantined_stream_keeps_other_stream)
      add_test(NAME libuvc.teardown.${case_name}
        COMMAND uvc_teardown_assertions --case ${case_name})
      set_tests_properties(libuvc.teardown.${case_name} PROPERTIES TIMEOUT 5)
    endforeach()

    foreach(case_name
        rebinds_after_sigkill
        disarmed_interfaces_are_not_rebound
        busy_interface_is_retried
        rebinds_despite_a_foreign_atfork_handler
        connect_ioctl_is_what_libusb_would_issue
        claiming_an_interface_arms_the_guard
        claim_failure_after_detach_reattaches
        claim_failure_without_detach_not_found
        claim_failure_without_detach_not_supported
        claim_failure_without_detach_after_failed_reattach
        failed_reattach_after_failed_claim_stays_armed
        detach_failure_leaves_nothing_armed
        dead_helper_is_not_relied_on)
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
      libuvc.reattach.dead_helper_is_not_relied_on
      PROPERTIES TIMEOUT 30)
  endif()

  if(LIBUVC_HAS_JPEG)
    foreach(seam jpeg_std_error jpeg_CreateDecompress jpeg_destroy_decompress
        jpeg_read_header jpeg_calc_output_dimensions jpeg_start_decompress
        jpeg_read_scanlines jpeg_finish_decompress realloc uvc_ensure_frame_size)
      set_property(TARGET uvc_mjpeg_assertions APPEND_STRING
        PROPERTY LINK_FLAGS " -Wl,--wrap=${seam}")
    endforeach()
    foreach(case_name pixels geometry broken_input cut_off odd_pictures
        output_size decoder_errors no_memory)
      add_test(NAME libuvc.mjpeg.${case_name}
        COMMAND uvc_mjpeg_assertions --case ${case_name})
      # A bound for a hang: each case takes milliseconds.
      set_tests_properties(libuvc.mjpeg.${case_name} PROPERTIES TIMEOUT 30)
    endforeach()
  endif()

  foreach(case_name power_mode short_transfer answer_time response)
    add_test(NAME libuvc.control.${case_name}
      COMMAND uvc_control_assertions --case ${case_name})
  endforeach()
  foreach(case_name short_error_packet reserved_attribute)
    add_test(NAME libuvc.status.${case_name}
      COMMAND uvc_status_assertions --case ${case_name})
  endforeach()

  foreach(case_name status_registration button_registration)
    add_test(NAME libuvc.race.${case_name}
      COMMAND uvc_registration_assertions --case ${case_name})
    set_tests_properties(libuvc.race.${case_name} PROPERTIES TIMEOUT 60)
  endforeach()

  add_test(NAME libuvc.race.close_races_status_callback
    COMMAND uvc_status_race_assertions --case close_races_status_callback)
  # Generous because the case is deliberately iterated, and a sanitized build
  # multiplies that; a hang here means the drain deadlocked, not that it is slow.
  set_tests_properties(libuvc.race.close_races_status_callback
    PROPERTIES TIMEOUT 180)

  foreach(case_name reopen_services_events failed_open_stops_thread close_stops_thread)
    add_test(NAME libuvc.event_thread.${case_name}
      COMMAND uvc_event_thread_assertions --case ${case_name})
    set_tests_properties(libuvc.event_thread.${case_name} PROPERTIES TIMEOUT 30)
  endforeach()

  add_test(NAME libuvc.generated.current COMMAND bash tests/check-controls.sh
    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}")
  foreach(case_name stale missing_marker)
    add_test(NAME libuvc.generated.${case_name}
      COMMAND bash tests/controls-negative.sh ${case_name}
      WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}")
  endforeach()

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
  # Only the test program is C++; the library itself is C, so do not
  # require a C++ compiler unless the test is actually built.
  enable_language(CXX)

  # OpenCV defines targets with transitive dependencies not with namespaces but using opencv_ prefix. 
  # This targets provide necessary include directories and linked flags.
  find_package(OpenCVPkg REQUIRED
    COMPONENTS
      opencv_core
      opencv_highgui
  )

  add_executable(uvc_test src/test.cxx)
  target_link_libraries(uvc_test
    PRIVATE
      LibUVC::UVC
      opencv_core
      opencv_highgui
  )
endif()

if(LIBUVC_BUILD_GTEST)
  # Upstream's suite. BUILD_TESTING is our C suite in tests/, whose exact list of
  # cases CI checks, so the two are switched separately. enable_language(CXX)
  # happens inside test/, so a build without it never requires a C++ compiler.
  enable_testing()
  add_subdirectory(test)
elseif(BUILD_FUZZERS)
  message(FATAL_ERROR "BUILD_FUZZERS requires LIBUVC_BUILD_GTEST=ON")
endif()

# A parent project that uses libuvc with add_subdirectory() and builds libusb
# itself, providing it as a target of its own, has to turn LIBUVC_INSTALL off:
# the exported targets can only depend on IMPORTED targets, like the ones the
# find modules create, and CMake refuses to generate the build otherwise.
if(LIBUVC_INSTALL)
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

  if(LIBUVC_HAS_JPEG)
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
endif()
