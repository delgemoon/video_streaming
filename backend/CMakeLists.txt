cmake_minimum_required(VERSION 3.22)
project(vsp_backend LANGUAGES CXX VERSION 0.1.0)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

find_package(PkgConfig REQUIRED)
pkg_check_modules(GST REQUIRED IMPORTED_TARGET
  gstreamer-1.0>=1.20
  gstreamer-app-1.0
  gstreamer-pbutils-1.0
  gstreamer-video-1.0
  gstreamer-audio-1.0)
pkg_check_modules(SQLITE3 REQUIRED IMPORTED_TARGET sqlite3)
find_package(Boost 1.78 REQUIRED)
find_package(nlohmann_json 3.10 REQUIRED)
find_package(spdlog REQUIRED)
find_package(Threads REQUIRED)

option(VSP_ENABLE_ONNXRUNTIME "Enable the ONNX Runtime GPU dependency" OFF)
set(VSP_ONNXRUNTIME_ROOT "" CACHE PATH "Root of the extracted ONNX Runtime GPU package")
if(VSP_ENABLE_ONNXRUNTIME)
  if(NOT VSP_ONNXRUNTIME_ROOT)
    message(FATAL_ERROR "Set VSP_ONNXRUNTIME_ROOT to the extracted ONNX Runtime GPU package")
  endif()
  find_path(_vsp_onnxruntime_include_dir onnxruntime_cxx_api.h
    HINTS "${VSP_ONNXRUNTIME_ROOT}/buildTransitive/native/include"
          "${VSP_ONNXRUNTIME_ROOT}/include"
    NO_DEFAULT_PATH NO_CACHE REQUIRED)
  find_library(_vsp_onnxruntime_library onnxruntime
    HINTS "${VSP_ONNXRUNTIME_ROOT}/runtimes/linux-x64/native"
          "${VSP_ONNXRUNTIME_ROOT}/lib"
    NO_DEFAULT_PATH NO_CACHE REQUIRED)
  get_filename_component(_vsp_onnxruntime_library_dir "${_vsp_onnxruntime_library}" DIRECTORY)
  if(NOT EXISTS "${_vsp_onnxruntime_library_dir}/libonnxruntime_providers_cuda.so")
    message(FATAL_ERROR "ONNX Runtime CUDA provider not found next to ${_vsp_onnxruntime_library}")
  endif()
  add_library(onnxruntime::onnxruntime SHARED IMPORTED)
  set_target_properties(onnxruntime::onnxruntime PROPERTIES
    IMPORTED_LOCATION "${_vsp_onnxruntime_library}"
    INTERFACE_INCLUDE_DIRECTORIES "${_vsp_onnxruntime_include_dir}")
endif()

option(VSP_ENABLE_COVERAGE "Instrument backend code for gcov coverage (GCC only)" OFF)
if(VSP_ENABLE_COVERAGE)
  if(NOT CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    message(FATAL_ERROR "VSP_ENABLE_COVERAGE requires GCC/gcov")
  endif()
  add_compile_options(--coverage -O0 -g)
  add_link_options(--coverage)
endif()

add_library(vsp_core STATIC
  src/core/config.cpp
  src/core/util.cpp
  src/storage/database.cpp
  src/media/gst_init.cpp
  src/media/mxf_fixup.cpp
  src/media/encoder_detect.cpp
  src/media/probe.cpp
  src/media/ladder.cpp
  src/media/mp4_box.cpp
  src/media/cmaf_packager.cpp
  src/media/transcoder.cpp
  src/media/thumbnail.cpp
  src/jobs/job_queue.cpp
  src/http/events.cpp
  src/http/router.cpp
  src/http/static_files.cpp
  src/http/api.cpp
  src/http/server.cpp
  src/http/playlist_registry.cpp
  src/live/rtmp/amf0.cpp
  src/live/rtmp/chunk.cpp
  src/live/rtmp/session.cpp
  src/live/rtmp/server.cpp
  src/live/live_output.cpp
  src/live/live_pipeline.cpp
  src/live/live_manager.cpp
  src/observability/metrics.cpp
  src/observability/vsp_metrics.cpp
  src/observability/tracing.cpp
  src/observability/system_stats.cpp)

target_include_directories(vsp_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(vsp_core PUBLIC
  PkgConfig::GST
  PkgConfig::SQLITE3
  Boost::headers
  nlohmann_json::nlohmann_json
  spdlog::spdlog
  Threads::Threads
  ${CMAKE_DL_LIBS})
if(VSP_ENABLE_ONNXRUNTIME)
  target_link_libraries(vsp_core PUBLIC onnxruntime::onnxruntime)
endif()
target_compile_definitions(vsp_core PUBLIC
  SPDLOG_ACTIVE_LEVEL=SPDLOG_LEVEL_TRACE
  BOOST_ASIO_NO_DEPRECATED
  VSP_VERSION="${PROJECT_VERSION}")
target_compile_options(vsp_core PUBLIC -Wall -Wextra -Wno-unused-parameter)

add_executable(vsp-server src/main.cpp)
target_link_libraries(vsp-server PRIVATE vsp_core)

add_executable(vsp-probe tools/probe_main.cpp)
target_link_libraries(vsp-probe PRIVATE vsp_core)
if(VSP_ENABLE_ONNXRUNTIME)
  add_executable(vsp-yolo-smoke tools/yolo_smoke.cpp)
  target_link_libraries(vsp-yolo-smoke PRIVATE vsp_core onnxruntime::onnxruntime)
endif()

include(CTest)
if(BUILD_TESTING)
  add_library(vsp_test_main STATIC tests/test_main.cpp)
  target_link_libraries(vsp_test_main PUBLIC Boost::headers)
  function(vsp_add_test name source)
    add_executable(vsp-${name}-tests tests/${source})
    target_link_libraries(vsp-${name}-tests PRIVATE vsp_core vsp_test_main)
    add_test(NAME ${name}_tests COMMAND vsp-${name}-tests --report_level=detailed)
    set_tests_properties(${name}_tests PROPERTIES TIMEOUT 90 LABELS unit)
  endfunction()
  vsp_add_test(mp4 mp4_box_tests.cpp)
  vsp_add_test(rtmp rtmp_tests.cpp)
  vsp_add_test(metrics metrics_tests.cpp)
  vsp_add_test(packager packager_tests.cpp)
  vsp_add_test(live-storage live_storage_tests.cpp)
  vsp_add_test(rtsp-transport rtsp_transport_tests.cpp)
  vsp_add_test(core core_tests.cpp)
  vsp_add_test(storage storage_tests.cpp)
  vsp_add_test(encoder encoder_tests.cpp)
  vsp_add_test(system-stats system_stats_tests.cpp)
  vsp_add_test(api api_tests.cpp)
  vsp_add_test(events events_tests.cpp)
  vsp_add_test(media media_tests.cpp)
  set_tests_properties(media_tests PROPERTIES LABELS "integration;cpu")
  add_library(vsp_fake_nvml SHARED tests/fake_nvml.cpp)
  set_target_properties(vsp_fake_nvml PROPERTIES OUTPUT_NAME nvidia-ml SOVERSION 1
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/test-libs")
  add_dependencies(vsp-system-stats-tests vsp_fake_nvml)
  set_tests_properties(system-stats_tests PROPERTIES
    ENVIRONMENT "LD_LIBRARY_PATH=$<TARGET_FILE_DIR:vsp_fake_nvml>;VSP_TEST_NVML_MODE=available")
  foreach(mode IN ITEMS unavailable empty unsupported partial lost)
    add_test(NAME system-stats_${mode} COMMAND vsp-system-stats-tests --report_level=detailed)
    set_tests_properties(system-stats_${mode} PROPERTIES TIMEOUT 30 LABELS unit
      ENVIRONMENT "LD_LIBRARY_PATH=$<TARGET_FILE_DIR:vsp_fake_nvml>;VSP_TEST_NVML_MODE=${mode}")
  endforeach()
endif()

install(TARGETS vsp-server vsp-probe RUNTIME DESTINATION bin)
