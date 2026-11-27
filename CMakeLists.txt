cmake_minimum_required(VERSION 3.24)
project(P2PCall VERSION 0.1.0 LANGUAGES CXX)
if(APPLE)
    enable_language(OBJCXX) # AVFoundation camera, Metal import
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(P2P_BUILD_TESTS "Build unit tests" ON)

find_package(Qt6 6.7 REQUIRED COMPONENTS Core Network DBus Gui Quick ShaderTools Test)
qt_standard_project_setup(REQUIRES 6.7)

find_package(PkgConfig REQUIRED)
pkg_check_modules(SODIUM REQUIRED IMPORTED_TARGET libsodium)
pkg_check_modules(FFMPEG REQUIRED IMPORTED_TARGET libavcodec libavutil libswscale)
# Prefer a local libopus built with DRED (tools/build-opus-dred.sh) when present.
set(P2P_OPUS_PREFIX "${CMAKE_SOURCE_DIR}/build/third_party/opus" CACHE PATH "libopus with DRED")
if(EXISTS "${P2P_OPUS_PREFIX}/lib/pkgconfig/opus.pc")
    set(ENV{PKG_CONFIG_PATH} "${P2P_OPUS_PREFIX}/lib/pkgconfig:$ENV{PKG_CONFIG_PATH}")
    message(STATUS "Using libopus from ${P2P_OPUS_PREFIX}")
endif()
pkg_check_modules(OPUS REQUIRED IMPORTED_TARGET opus>=1.5)
pkg_check_modules(WEBRTC_APM IMPORTED_TARGET webrtc-audio-processing-1)
find_path(MINIAUDIO_INCLUDE_DIR miniaudio.h PATH_SUFFIXES miniaudio)

# ---------------------------------------------------------------------------
# Core library: everything except the GUI entry point, so tests can link it.
# ---------------------------------------------------------------------------
add_library(p2pcore STATIC
    src/core/clock.h
    src/net/crypto.h            src/net/crypto.cpp
    src/net/control_channel.h   src/net/control_channel.cpp
    src/net/discovery.h         src/net/discovery.cpp
    src/net/media_transport.h   src/net/media_transport.cpp
    src/net/fec.h                 src/net/fec.cpp
    src/net/port_check.h          src/net/port_check.cpp
    src/net/cc/transport_feedback.h    src/net/cc/transport_feedback.cpp
    src/net/cc/congestion_controller.h src/net/cc/congestion_controller.cpp
    src/audio/jitter_buffer.h   src/audio/jitter_buffer.cpp
    src/audio/drift_resampler.h src/audio/drift_resampler.cpp
    src/audio/opus_codec.h      src/audio/opus_codec.cpp
    src/audio/audio_processor.h src/audio/audio_processor.cpp
    src/audio/audio_io.h        src/audio/audio_io.cpp
    src/audio/audio_pipeline.h  src/audio/audio_pipeline.cpp
    src/app/media_session.h     src/app/media_session.cpp
    src/media/codec_caps.h      src/media/codec_caps.cpp
    src/video/codec_probe.h
    src/video/video_frame.h       src/video/video_frame.cpp
    src/video/video_source.h      src/video/test_pattern.cpp
    src/video/video_packetizer.h  src/video/video_packetizer.cpp
    src/video/video_encoder.h     src/video/video_encoder.cpp
    src/video/hevc_headers.h      src/video/hevc_headers.cpp
    src/video/window_fec.h        src/video/window_fec.cpp
    src/video/video_decoder.h     src/video/video_decoder.cpp
    src/video/rate_ladder.h       src/video/rate_ladder.cpp
    src/video/latency_stages.cpp
    src/video/flash_source.cpp
    src/video/video_stream.h      src/video/video_stream.cpp
    src/app/call_controller.h   src/app/call_controller.cpp
)
target_include_directories(p2pcore PUBLIC src)
# Test tooling: received-picture quality and the raw clip source. The
# metrics run per pixel on a worker thread: optimise them even in Debug.
target_sources(p2pcore PRIVATE src/video/video_quality.h src/video/video_quality.cpp
                               src/video/clip_source.h src/video/clip_source.cpp)
set_source_files_properties(src/video/video_quality.cpp PROPERTIES COMPILE_OPTIONS "-O3")
target_link_libraries(p2pcore
    PUBLIC  Qt6::Core Qt6::Network PkgConfig::SODIUM
    PRIVATE PkgConfig::FFMPEG PkgConfig::OPUS)
target_compile_options(p2pcore PRIVATE -Wall -Wextra)
find_package(Threads REQUIRED)
target_link_libraries(p2pcore PUBLIC Threads::Threads)

if(WEBRTC_APM_FOUND)
    target_compile_definitions(p2pcore PRIVATE P2P_HAVE_WEBRTC_APM)
    target_link_libraries(p2pcore PRIVATE PkgConfig::WEBRTC_APM)
    message(STATUS "WebRTC audio processing: ${WEBRTC_APM_VERSION}")
else()
    message(WARNING "webrtc-audio-processing-1 not found: echo cancellation disabled")
endif()

if(MINIAUDIO_INCLUDE_DIR)
    # miniaudio's implementation lives in its own TU (third-party code, quiet warnings).
    target_sources(p2pcore PRIVATE src/audio/audio_device_miniaudio.cpp)
    target_include_directories(p2pcore SYSTEM PRIVATE ${MINIAUDIO_INCLUDE_DIR})
    target_link_libraries(p2pcore PRIVATE ${CMAKE_DL_LIBS} m)
    set_source_files_properties(src/audio/audio_device_miniaudio.cpp PROPERTIES COMPILE_OPTIONS "-w")
    if(APPLE)
        target_link_libraries(p2pcore PRIVATE "-framework CoreAudio" "-framework AudioToolbox" "-framework CoreFoundation")
    endif()
    message(STATUS "miniaudio: ${MINIAUDIO_INCLUDE_DIR}")
else()
    target_sources(p2pcore PRIVATE src/audio/audio_device_none.cpp)
    message(WARNING "miniaudio.h not found: only the simulated audio device is available")
endif()

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    pkg_check_modules(LIBVA REQUIRED IMPORTED_TARGET libva libva-drm)
    pkg_check_modules(PIPEWIRE REQUIRED IMPORTED_TARGET libpipewire-0.3)
    target_sources(p2pcore PRIVATE src/video/codec_probe_linux.cpp src/video/camera_v4l2.cpp src/video/jpeg_decode.cpp src/video/vaapi_device.cpp
                                   src/video/hevc_vaapi_encoder.cpp
                                   src/video/screen_capture_pipewire.cpp)
    target_link_libraries(p2pcore PRIVATE PkgConfig::LIBVA PkgConfig::PIPEWIRE Qt6::DBus)
    # SPA's C headers use designated initialisers and casts g++ warns about.
    set_source_files_properties(src/video/screen_capture_pipewire.cpp PROPERTIES COMPILE_OPTIONS
        "-Wno-missing-field-initializers;-Wno-pedantic")
    # Per-pixel colour conversion on the camera path: optimise even in Debug.
    set_source_files_properties(src/video/jpeg_decode.cpp PROPERTIES COMPILE_OPTIONS "-O3")
elseif(APPLE)
    target_sources(p2pcore PRIVATE src/video/codec_probe_macos.cpp src/video/camera_avfoundation.mm
                                   src/video/cv_image.h src/video/cv_image.cpp
                                   src/video/screen_sck.mm
                                   src/video/hevc_vt_encoder.cpp)
    set_source_files_properties(src/video/camera_avfoundation.mm src/video/screen_sck.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
    target_link_libraries(p2pcore PRIVATE "-framework VideoToolbox" "-framework CoreMedia" "-framework CoreVideo"
                                          "-framework CoreFoundation" "-framework AVFoundation" "-framework Foundation"
                                          "-framework ScreenCaptureKit" "-framework CoreGraphics")
else()
    target_sources(p2pcore PRIVATE src/video/codec_probe_generic.cpp src/video/camera_none.cpp
                                   src/video/screen_none.cpp)
endif()

# ---------------------------------------------------------------------------
# Application
# ---------------------------------------------------------------------------
qt_add_executable(p2pcall src/app/main.cpp)
qt_add_qml_module(p2pcall
    URI P2PCall
    VERSION 1.0
    # Not the default build/<dir>/P2PCall: on case-insensitive filesystems
    # (macOS) that directory collides with the p2pcall executable.
    OUTPUT_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/qml/P2PCall
    QML_FILES qml/Main.qml
    SOURCES src/app/video_view.h src/app/video_view.cpp)
qt_add_shaders(p2pcall "p2pcall_shaders"
    PREFIX "/"
    FILES shaders/nv12.vert shaders/nv12.frag)
# QRhi (used by the video renderer) is semi-public: on some distros its
# headers only come with the private dev package / GuiPrivate target.
# (Qt 6.8 defines Qt6::GuiPrivate with Gui; 6.9+ makes it a separate component.)
if(NOT TARGET Qt6::GuiPrivate)
    find_package(Qt6 REQUIRED COMPONENTS GuiPrivate)
endif()
target_link_libraries(p2pcall PRIVATE p2pcore Qt6::Gui Qt6::GuiPrivate Qt6::Quick)
if(APPLE)
    # VideoToolbox frames -> Metal textures without a copy (Objective-C++).
    target_sources(p2pcall PRIVATE src/app/metal_nv12_import.h src/app/metal_nv12_import.mm)
    target_link_libraries(p2pcall PRIVATE "-framework Metal" "-framework CoreVideo")
    # An app bundle: its Info.plist carries the camera / microphone usage
    # strings, and launched as an app (`open`, Finder) it gets its own
    # privacy permissions. Run from a terminal, the terminal app is asked.
    set_target_properties(p2pcall PROPERTIES
        MACOSX_BUNDLE TRUE
        MACOSX_BUNDLE_INFO_PLIST ${CMAKE_SOURCE_DIR}/macos/Info.plist.in
        MACOSX_BUNDLE_GUI_IDENTIFIER dev.p2pcall.p2pcall
        MACOSX_BUNDLE_BUNDLE_NAME p2pcall
        MACOSX_BUNDLE_SHORT_VERSION_STRING ${PROJECT_VERSION}
        MACOSX_BUNDLE_BUNDLE_VERSION ${PROJECT_VERSION})
    # Signed after every link. "-" is ad hoc: macOS then knows the app by
    # this exact build, so permissions granted to it don't survive a rebuild.
    # A code-signing certificate's name here keeps them (see README).
    set(P2P_CODESIGN_IDENTITY "-" CACHE STRING "codesign identity for p2pcall.app (- = ad hoc)")
    add_custom_command(TARGET p2pcall POST_BUILD
        COMMAND codesign --force --sign "${P2P_CODESIGN_IDENTITY}" --identifier dev.p2pcall.p2pcall
                "$<TARGET_BUNDLE_DIR:p2pcall>"
        # build/<preset>/p2pcall keeps working (README, scripts).
        COMMAND ${CMAKE_COMMAND} -E create_symlink "p2pcall.app/Contents/MacOS/p2pcall"
                "${CMAKE_CURRENT_BINARY_DIR}/p2pcall"
        VERBATIM)
endif()
target_include_directories(p2pcall PRIVATE src/app) # qmltyperegistrar includes headers by bare name
target_compile_options(p2pcall PRIVATE -Wall -Wextra)

# ---------------------------------------------------------------------------
# Tests
# ---------------------------------------------------------------------------
# Glass-to-glass latency probe (tools/latency_probe/main.cpp).
qt_add_executable(latency_probe tools/latency_probe/main.cpp)
target_link_libraries(latency_probe PRIVATE p2pcore Qt6::Gui)
target_compile_options(latency_probe PRIVATE -O2) # the analysis is a brute-force lag search

if(P2P_BUILD_TESTS)
    enable_testing()
    foreach(t test_crypto test_negotiation test_jitter_buffer test_drift_resampler test_transport test_fec test_window_fec test_video_packetizer test_congestion test_call)
        qt_add_executable(${t} tests/${t}.cpp)
        target_link_libraries(${t} PRIVATE p2pcore Qt6::Test)
        add_test(NAME ${t} COMMAND ${t})
    endforeach()
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        qt_add_executable(test_jpeg_decode tests/test_jpeg_decode.cpp)
        target_link_libraries(test_jpeg_decode PRIVATE p2pcore Qt6::Test PkgConfig::FFMPEG)
        add_test(NAME test_jpeg_decode COMMAND test_jpeg_decode)
        qt_add_executable(test_hevc_encoder tests/test_hevc_encoder.cpp)
        target_link_libraries(test_hevc_encoder PRIVATE p2pcore Qt6::Test)
        add_test(NAME test_hevc_encoder COMMAND test_hevc_encoder)
    elseif(APPLE)
        qt_add_executable(test_vt_encoder tests/test_vt_encoder.cpp)
        target_link_libraries(test_vt_encoder PRIVATE p2pcore Qt6::Test "-framework CoreVideo" "-framework CoreFoundation")
        add_test(NAME test_vt_encoder COMMAND test_vt_encoder)
        # The real camera (skips unless access was already granted).
        qt_add_executable(test_camera_macos tests/test_camera_macos.mm)
        set_source_files_properties(tests/test_camera_macos.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
        target_link_libraries(test_camera_macos PRIVATE p2pcore Qt6::Test "-framework AVFoundation" "-framework Foundation")
        add_test(NAME test_camera_macos COMMAND test_camera_macos)
        # The main display (skips unless Screen Recording access was already granted).
        qt_add_executable(test_screen_macos tests/test_screen_macos.mm)
        set_source_files_properties(tests/test_screen_macos.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
        target_link_libraries(test_screen_macos PRIVATE p2pcore Qt6::Test "-framework CoreGraphics")
        add_test(NAME test_screen_macos COMMAND test_screen_macos)
        # Renderer on Metal: imported VideoToolbox frames vs uploaded ones (opens a window).
        qt_add_executable(test_video_view tests/test_video_view.cpp src/app/video_view.h src/app/video_view.cpp
                          src/app/metal_nv12_import.h src/app/metal_nv12_import.mm)
        qt_add_shaders(test_video_view "test_video_view_shaders" PREFIX "/" FILES shaders/nv12.vert shaders/nv12.frag)
        target_link_libraries(test_video_view PRIVATE p2pcore Qt6::Test Qt6::Gui Qt6::GuiPrivate Qt6::Quick
                              "-framework Metal" "-framework CoreVideo")
        add_test(NAME test_video_view COMMAND test_video_view)
    endif()
endif()

# Received-picture quality metrics (src/video/video_quality.h).
if(P2P_BUILD_TESTS)
    qt_add_executable(test_video_quality tests/test_video_quality.cpp)
    target_link_libraries(test_video_quality PRIVATE p2pcore Qt6::Test)
    add_test(NAME test_video_quality COMMAND test_video_quality)
endif()
