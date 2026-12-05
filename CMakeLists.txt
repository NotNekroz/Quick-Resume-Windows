cmake_minimum_required(VERSION 3.24)
project(Quick-Resume-Windows VERSION 2.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_compile_definitions(
    UNICODE
    _UNICODE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    _WIN32_WINNT=0x0A00
    NTDDI_VERSION=0x0A00000C
)

# Enable AVX2 + SSE4.2 CRC32C hardware acceleration + section-level dead-code elimination
add_compile_options(-mavx2 -mcrc32 -ffunction-sections -fdata-sections)

set(STATIC_RUNTIME_FLAGS -static-libgcc -static-libstdc++ -Wl,-Bstatic -lstdc++ -lpthread -Wl,-Bdynamic -Wl,--gc-sections)

find_library(ZSTD_STATIC_LIB NAMES libzstd.a zstd REQUIRED)
find_library(LZ4_STATIC_LIB NAMES liblz4.a lz4 REQUIRED)

include_directories(${CMAKE_SOURCE_DIR}/include)

# 1. Core Static Library
add_library(qrw_core STATIC
    src/core/config.cpp
    src/core/process_tree.cpp
    src/core/save_guard.cpp
    src/core/desktop_state.cpp
    src/core/vram_evictor.cpp
    src/core/snapshot_engine.cpp
    src/core/storage_telemetry.cpp
    src/core/arbitrator.cpp
    src/core/xinput_pad.cpp
)

target_link_libraries(qrw_core PUBLIC
    ${ZSTD_STATIC_LIB}
    ${LZ4_STATIC_LIB}
    mincore
    ntdll
    bcrypt
    crypt32
    dwmapi
    dxgi
    d3d12
    gdi32
    ole32
    uuid
    shell32
    shlwapi
    psapi
    user32
    advapi32
    winmm
    powrprof
    version
)

# 2. Optional In-Process DXGI Trim Helper DLL (auto-skipped on anti-cheat games)
add_library(qresume_trim SHARED
    src/trim_helper/qresume_trim.cpp
)
set_target_properties(qresume_trim PROPERTIES PREFIX "")
target_link_options(qresume_trim PRIVATE ${STATIC_RUNTIME_FLAGS})
target_link_libraries(qresume_trim PRIVATE dxgi d3d11 ole32)

# 3. Main Direct2D/DirectWrite GUI & Tray Daemon (quick-resume-win.exe)
enable_language(RC)
add_executable(quick-resume-win WIN32
    src/ui/main_app.cpp
    src/ui/app.rc
)
target_link_options(quick-resume-win PRIVATE -municode ${STATIC_RUNTIME_FLAGS})
target_link_libraries(quick-resume-win PRIVATE
    qrw_core
    d2d1
    dwrite
    comctl32
    uxtheme
    msimg32
    windowscodecs
)

# 4. Command-Line IPC Controller (qrwctl.exe)
add_executable(qrwctl
    src/cli/qrwctl.cpp
    src/cli/qrwctl.rc
)
target_link_options(qrwctl PRIVATE -municode ${STATIC_RUNTIME_FLAGS})
target_link_libraries(qrwctl PRIVATE qrw_core)

# 5. Automated Verification & Benchmark Suite (qrw_tests.exe)
add_executable(qrw_tests
    tests/qrw_tests.cpp
)
target_link_options(qrw_tests PRIVATE ${STATIC_RUNTIME_FLAGS})
target_link_libraries(qrw_tests PRIVATE qrw_core)
