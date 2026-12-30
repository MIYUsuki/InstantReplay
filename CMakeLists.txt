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
    advapi32
)

add_executable(InstantReplay WIN32
    src/main.cpp
    src/toast_overlay.cpp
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
    foreach(_tgt replay_core InstantReplay test_replay)
        target_compile_options(${_tgt} PRIVATE
            /W3 /EHsc /utf-8
            $<$<CONFIG:Release>:/O2 /Oi /Ot /Gy /GL>
        )
    endforeach()
    target_link_options(InstantReplay PRIVATE $<$<CONFIG:Release>:/LTCG /OPT:REF /OPT:ICF>)
    target_link_options(test_replay PRIVATE $<$<CONFIG:Release>:/LTCG /OPT:REF /OPT:ICF>)
endif()
