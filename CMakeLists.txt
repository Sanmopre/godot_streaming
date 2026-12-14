cmake_minimum_required(VERSION 3.24)
project(godot_streaming LANGUAGES CXX)

# godot_streaming: stream any Godot viewport / camera / texture (H.264, HEVC, AV1, MJPEG over SRT, UDP, RTP,
# RTSP, WHIP or to a file) through FFmpeg's libraries. Windows x64 (MSVC) and Linux x86_64 (GCC/Clang).
#   tools/fetch_ffmpeg.sh     FFmpeg (LGPL shared) into third_party/ffmpeg
#   build.bat / build.sh      configure + build; the library and FFmpeg's runtime land in the addon's bin/

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

option(GODOT_STREAMING_TESTS "Build the C++ unit tests (no Godot needed)" ON)
set(FFMPEG_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/ffmpeg" CACHE PATH "FFmpeg (include/, lib/, bin/): tools/fetch_ffmpeg.sh")
set(ADDON_BIN "${CMAKE_CURRENT_SOURCE_DIR}/project/addons/godot_streaming/bin" CACHE PATH "Where the extension and FFmpeg's runtime are copied")

# One library for the editor and both export templates; the oldest Godot it runs on is 4.4
# (RenderingDevice.buffer_get_data_async).
set(GODOTCPP_TARGET "editor" CACHE STRING "" FORCE)
set(GODOTCPP_API_VERSION "4.4" CACHE STRING "" FORCE)
if(MSVC)
  set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded" CACHE STRING "" FORCE) # static CRT: no runtime to ship
else()
  set(CMAKE_POSITION_INDEPENDENT_CODE ON)
endif()

# ---------------------------------------------------------------- FFmpeg
if(NOT EXISTS "${FFMPEG_DIR}/include/libavcodec/avcodec.h")
  message(FATAL_ERROR "No FFmpeg in ${FFMPEG_DIR}: run tools/fetch_ffmpeg.sh (or set FFMPEG_DIR)")
endif()
set(FFMPEG_LIBS avcodec avformat avutil swscale)
add_library(ffmpeg INTERFACE)
target_include_directories(ffmpeg INTERFACE "${FFMPEG_DIR}/include")
foreach(lib ${FFMPEG_LIBS})
  find_library(FFMPEG_${lib}_LIB NAMES ${lib} PATHS "${FFMPEG_DIR}/lib" NO_DEFAULT_PATH REQUIRED)
  target_link_libraries(ffmpeg INTERFACE "${FFMPEG_${lib}_LIB}")
endforeach()
# The shared libraries shipped with the extension (avformat and avcodec need swresample)
if(WIN32)
  file(GLOB FFMPEG_RUNTIME "${FFMPEG_DIR}/bin/avcodec-*.dll" "${FFMPEG_DIR}/bin/avformat-*.dll" "${FFMPEG_DIR}/bin/avutil-*.dll"
    "${FFMPEG_DIR}/bin/swscale-*.dll" "${FFMPEG_DIR}/bin/swresample-*.dll")
else()
  # Under their SONAMEs (libavcodec.so.62), what the loader looks for
  file(GLOB FFMPEG_RUNTIME "${FFMPEG_DIR}/lib/libavcodec.so.[0-9]*" "${FFMPEG_DIR}/lib/libavformat.so.[0-9]*"
    "${FFMPEG_DIR}/lib/libavutil.so.[0-9]*" "${FFMPEG_DIR}/lib/libswscale.so.[0-9]*" "${FFMPEG_DIR}/lib/libswresample.so.[0-9]*")
  list(FILTER FFMPEG_RUNTIME EXCLUDE REGEX "\\.so\\.[0-9]+\\.[0-9]")
endif()

# ---------------------------------------------------------------- core (no Godot): encoder, muxer, ring
file(GLOB CORE_SOURCES CONFIGURE_DEPENDS src/core/*.cpp src/core/*.h)
add_library(gs_core STATIC ${CORE_SOURCES})
target_include_directories(gs_core PUBLIC src/core)
target_link_libraries(gs_core PUBLIC ffmpeg)
find_package(Threads REQUIRED)
target_link_libraries(gs_core PUBLIC Threads::Threads ${CMAKE_DL_LIBS})

if(MSVC)
  set(GS_WARNINGS /W3 /utf-8 /permissive- /Zc:__cplusplus /EHsc)
  target_compile_definitions(gs_core PUBLIC NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
else()
  set(GS_WARNINGS -Wall -Wextra -Wno-unused-parameter)
endif()
target_compile_options(gs_core PRIVATE ${GS_WARNINGS})

# ---------------------------------------------------------------- the GDExtension
add_subdirectory(extern/godot-cpp EXCLUDE_FROM_ALL)
file(GLOB EXT_SOURCES CONFIGURE_DEPENDS src/godot/*.cpp src/godot/*.h)
add_library(godot_streaming SHARED ${EXT_SOURCES})
target_include_directories(godot_streaming PRIVATE src/godot)
target_link_libraries(godot_streaming PRIVATE godot::cpp gs_core)
if(MSVC)
  target_compile_options(godot_streaming PRIVATE /W1 /utf-8 /permissive- /Zc:__cplusplus /EHsc) # godot-cpp's headers are noisy at /W3
else()
  target_compile_options(godot_streaming PRIVATE ${GS_WARNINGS})
endif()
# Class reference (Help in the editor) from doc_classes/*.xml
file(GLOB DOC_XML CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/project/addons/godot_streaming/doc_classes/*.xml")
if(DOC_XML)
  find_package(Python3 REQUIRED COMPONENTS Interpreter) # the generator runs in this scope
  target_doc_sources(godot_streaming "${DOC_XML}")
endif()
set_target_properties(godot_streaming PROPERTIES OUTPUT_NAME "godot_streaming" PREFIX "lib")
if(WIN32)
  set_target_properties(godot_streaming PROPERTIES PREFIX "")
  target_link_options(godot_streaming PRIVATE /DEBUG /OPT:REF /OPT:ICF)
else()
  # FFmpeg's libraries next to the extension, in the addon and in an export
  set_target_properties(godot_streaming PROPERTIES BUILD_RPATH "$ORIGIN" INSTALL_RPATH "$ORIGIN" BUILD_WITH_INSTALL_RPATH ON)
  # DT_RPATH, not DT_RUNPATH: the loader also uses an RPATH for the libraries' own dependencies (libavcodec needs
  # libswresample next to it); a RUNPATH applies only to this library's direct ones
  target_link_options(godot_streaming PRIVATE -Wl,--disable-new-dtags)
  target_link_options(godot_streaming PRIVATE -Wl,--no-undefined)
endif()

add_custom_command(TARGET godot_streaming POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E make_directory "${ADDON_BIN}"
  COMMAND ${CMAKE_COMMAND} -E copy_if_different "$<TARGET_FILE:godot_streaming>" "${ADDON_BIN}/")
# The licences go along with the libraries (FFmpeg is LGPL: its licence and version must ship with it)
add_custom_command(TARGET godot_streaming POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_if_different "${CMAKE_SOURCE_DIR}/LICENSE" "${ADDON_BIN}/godot_streaming.LICENSE.txt"
  COMMAND ${CMAKE_COMMAND} -E copy_if_different "${CMAKE_SOURCE_DIR}/THIRD_PARTY_NOTICES.txt" "${ADDON_BIN}/THIRD_PARTY_NOTICES.txt"
  COMMAND ${CMAKE_COMMAND} -E copy_if_different "${FFMPEG_DIR}/LICENSE.txt" "${ADDON_BIN}/ffmpeg.LICENSE.txt"
  COMMAND ${CMAKE_COMMAND} -E copy_if_different "${FFMPEG_DIR}/VERSION.txt" "${ADDON_BIN}/ffmpeg.VERSION.txt")
foreach(lib ${FFMPEG_RUNTIME})
  get_filename_component(name "${lib}" NAME)
  add_custom_command(TARGET godot_streaming POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy "${lib}" "${ADDON_BIN}/${name}")
endforeach()

# ---------------------------------------------------------------- unit tests (ctest)
if(GODOT_STREAMING_TESTS)
  enable_testing()
  add_executable(gs_unit_tests tests/unit/unit_tests.cpp)
  target_link_libraries(gs_unit_tests PRIVATE gs_core)
  target_compile_options(gs_unit_tests PRIVATE ${GS_WARNINGS})
  if(WIN32)
    foreach(lib ${FFMPEG_RUNTIME})
      add_custom_command(TARGET gs_unit_tests POST_BUILD COMMAND ${CMAKE_COMMAND} -E copy_if_different "${lib}" "$<TARGET_FILE_DIR:gs_unit_tests>")
    endforeach()
  else()
    set_target_properties(gs_unit_tests PROPERTIES BUILD_RPATH "${FFMPEG_DIR}/lib")
    target_link_options(gs_unit_tests PRIVATE -Wl,--disable-new-dtags)
  endif()
  add_test(NAME unit COMMAND gs_unit_tests WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}")
endif()
