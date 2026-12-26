cmake_minimum_required(VERSION 3.20)
project(InstantReplay LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

add_compile_definitions(
    UNICODE
    _UNICODE
    NOMINMAX
    _WIN32_WINNT=0x0A00
    WINVER=0x0A00
)

set(CORE_SOURCES
    src/config.cpp
    src/dxgi_capture.cpp
    src/video_encoder.cpp
    src/audio_capture.cpp
    src/replay_saver.cpp
    src/replay_engine.cpp
)

add_library(replay_core STATIC ${CORE_SOURCES})
target_include_directories(replay_core PUBLIC src)
target_link_libraries(replay_core PUBLIC
    d3d11
    dxgi
    mfplat
    mf
    mfreadwrite
    mfuuid
    wmcodecdspuuid
    ole32
    oleaut32
    avrt
    winmm
    shlwapi
    shcore
    psapi
    runtimeobject
)

add_executable(InstantReplay WIN32
    src/main.cpp
    src/app.manifest
)
target_link_libraries(InstantReplay PRIVATE
    replay_core
    user32
    gdi32
    shell32
    comctl32
    comdlg32
    dwmapi
    uxtheme
)

add_executable(test_replay
    tests/test_replay.cpp
)
target_link_libraries(test_replay PRIVATE
    replay_core
    user32
)

if(MSVC)
    target_compile_options(replay_core PRIVATE /W3 /EHsc /utf-8 /O2)
    target_compile_options(InstantReplay PRIVATE /W3 /EHsc /utf-8 /O2)
    target_compile_options(test_replay PRIVATE /W3 /EHsc /utf-8 /O2)
endif()
