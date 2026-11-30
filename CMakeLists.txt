cmake_minimum_required(VERSION 3.24)
project(MinimalAlarm VERSION 1.0.0 LANGUAGES CXX RC)

if(NOT WIN32 OR NOT MSVC)
    message(FATAL_ERROR "MinimalAlarm requires Windows and MSVC.")
endif()

include(FetchContent)
FetchContent_Declare(imgui
    URL https://codeload.github.com/ocornut/imgui/zip/refs/tags/v1.93.1
    URL_HASH SHA256=46995be2b3185c6132491673635945b0b18b22a4d28f31ef0e6f331ac165a267
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
)
FetchContent_MakeAvailable(imgui)
file(TO_NATIVE_PATH "${imgui_SOURCE_DIR}/LICENSE.txt" IMGUI_LICENSE)
string(REPLACE "\\" "/" IMGUI_LICENSE "${IMGUI_LICENSE}")
configure_file(resources.rc.in "${CMAKE_CURRENT_BINARY_DIR}/resources.rc" @ONLY)

add_executable(MinimalAlarm WIN32
    main.cpp
    "${CMAKE_CURRENT_BINARY_DIR}/resources.rc"
    "${imgui_SOURCE_DIR}/imgui.cpp"
    "${imgui_SOURCE_DIR}/imgui_draw.cpp"
    "${imgui_SOURCE_DIR}/imgui_tables.cpp"
    "${imgui_SOURCE_DIR}/imgui_widgets.cpp"
    "${imgui_SOURCE_DIR}/backends/imgui_impl_dx11.cpp"
    "${imgui_SOURCE_DIR}/backends/imgui_impl_win32.cpp"
)
set_property(TARGET MinimalAlarm PROPERTY MSVC_RUNTIME_LIBRARY
    "MultiThreaded$<$<CONFIG:Debug>:Debug>")
target_include_directories(MinimalAlarm PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}" "${imgui_SOURCE_DIR}" "${imgui_SOURCE_DIR}/backends")
target_compile_features(MinimalAlarm PRIVATE cxx_std_20)
target_compile_definitions(MinimalAlarm PRIVATE
    UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX WINVER=0x0A00 _WIN32_WINNT=0x0A00
    IMGUI_DISABLE_DEMO_WINDOWS IMGUI_DISABLE_DEBUG_TOOLS IMGUI_USE_WCHAR32
)
target_compile_options(MinimalAlarm PRIVATE $<$<COMPILE_LANGUAGE:CXX>:/utf-8 /W4>)
target_link_options(MinimalAlarm PRIVATE /MANIFEST:NO)
target_link_libraries(MinimalAlarm PRIVATE d3d11 dxgi dwmapi shell32 advapi32 winmm)