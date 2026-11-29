cmake_minimum_required(VERSION 3.16)
project(bk0010-emulator LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)
set(CMAKE_AUTOUIC ON)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

find_package(Qt6 REQUIRED COMPONENTS Core Gui Widgets OpenGLWidgets)
# Multimedia is optional (used only for sound, Stage 3). Build works without it.
find_package(Qt6 QUIET COMPONENTS Multimedia)
# zlib — сжатие кадров видео (кодек ZMBV)
find_package(ZLIB REQUIRED)

# --- Core emulation library (no Qt dependency) ---
add_library(bkcore STATIC
    src/core/Memory.cpp
    src/core/Cpu.cpp
    src/core/Disasm.cpp
    src/core/Screen.cpp
    src/core/GigaScreen.cpp
    src/core/ScreenOcr.cpp
    src/core/Speaker.cpp
    src/core/Ay8910.cpp
    src/core/Menestrel.cpp
    src/core/Vp037.cpp
    src/core/Smk.cpp
    src/core/Fdd.cpp
    src/core/Hdd.cpp
    src/core/Kngmd.cpp
    src/core/Board.cpp
    src/core/Tape.cpp
    src/core/Typist.cpp
    src/core/Az.cpp
    src/core/AzVideo.cpp
    src/core/AzSound.cpp
    src/core/AzBlitter.cpp
    src/core/AzCtrl.cpp
    src/core/AzNet.cpp
    src/core/AzNetApps.cpp
    src/core/AzCrypto.cpp
    src/core/McuFiber.cpp
    src/core/NetPort.cpp
    src/core/Vm1Timing.cpp
    src/core/AviWriter.cpp
    src/core/Zmbv.cpp
    src/core/VideoCapture.cpp
    src/core/VideoSink.cpp
)
target_include_directories(bkcore PUBLIC src/core)
find_package(Threads REQUIRED)
target_link_libraries(bkcore PUBLIC ZLIB::ZLIB Threads::Threads)
# FFmpeg (необязательно) — запись видео в MP4: H.264 (libx264) + AAC, формат для Telegram.
find_package(PkgConfig QUIET)
if(PkgConfig_FOUND)
    pkg_check_modules(FFMPEG IMPORTED_TARGET libavcodec libavformat libavutil libswscale)
endif()
if(FFMPEG_FOUND)
    target_sources(bkcore PRIVATE src/core/FfmpegVideo.cpp)
    target_compile_definitions(bkcore PUBLIC BK_HAVE_FFMPEG=1)
    target_link_libraries(bkcore PUBLIC PkgConfig::FFMPEG)
    message(STATUS "FFmpeg found: video recording to MP4 (H.264 + AAC) enabled")
else()
    message(STATUS "FFmpeg NOT found: MP4 recording disabled, AVI (ZMBV) only")
endif()

# --- GUI application ---
set(APP_SOURCES
    src/main.cpp
    src/ui/MainWindow.cpp
    src/ui/GlScreen.cpp
    src/ui/DebuggerWindow.cpp
    src/ui/MemVisWidget.cpp
    src/ui/SmkRamWidget.cpp
    src/ui/HexPageView.cpp
    src/ui/BkRamWidget.cpp
    src/ui/AzRamWidget.cpp
    src/ui/HotPathWidget.cpp
    src/ui/CallGraphWidget.cpp
    src/ui/FlameWidget.cpp
    src/ui/FlameChartWidget.cpp
    src/ui/HotChartWidget.cpp
    src/ui/ProfilerView.h
    src/ui/AudioOut.cpp
    src/ui/BkKeymap.cpp
    src/ui/Gamepad.cpp
    src/ui/TapeDialog.cpp
    src/ui/BkKeyboardWidget.cpp
    src/mcp/McpServer.cpp
)

qt_add_executable(bk0010-emulator ${APP_SOURCES})
target_link_libraries(bk0010-emulator PRIVATE
    bkcore
    Qt6::Core Qt6::Gui Qt6::Widgets Qt6::OpenGLWidgets
)

if(Qt6Multimedia_FOUND)
    target_compile_definitions(bk0010-emulator PRIVATE HAVE_QT_MULTIMEDIA=1)
    target_link_libraries(bk0010-emulator PRIVATE Qt6::Multimedia)
    message(STATUS "Qt6 Multimedia found: sound enabled")
else()
    message(STATUS "Qt6 Multimedia NOT found: sound disabled (install qt6-qtmultimedia-devel)")
endif()
# Геймпад (порт 0177714) читается напрямую через /dev/input/js0 на Linux — без
# внешних зависимостей (см. src/ui/Gamepad.cpp).

# ROM path passed to the app so it can find roms/ next to the source tree by default
target_compile_definitions(bk0010-emulator PRIVATE
    BK_DEFAULT_ROM_DIR="${CMAKE_CURRENT_SOURCE_DIR}/roms"
)

# --- Unit tests for the CPU core ---
enable_testing()
add_executable(cpu_tests tests/cpu_tests.cpp)
target_link_libraries(cpu_tests PRIVATE bkcore)
# Тестам OCR нужен знакогенератор из ПЗУ монитора (тест пропускается, если ПЗУ нет),
# сквозному тесту СМК — сторонний SMKTEST.bin из tests/data.
target_compile_definitions(cpu_tests PRIVATE
    BK_DEFAULT_ROM_DIR="${CMAKE_CURRENT_SOURCE_DIR}/roms"
    BK_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/data"
)
add_test(NAME cpu_tests COMMAND cpu_tests)

# Защищённые кассеты (19 игр, медленно): кассеты вне репозитория — BK_PROTECTED_TAPES или
# ~/emulators/БК-0010-01/tapes/protected; без них тест пропускается (код 77).
# В ctest отключён (DISABLED): запускать вручную, ./build/tape_tests.
add_executable(tape_tests tests/tape_tests.cpp)
target_link_libraries(tape_tests PRIVATE bkcore)
target_compile_definitions(tape_tests PRIVATE
    BK_DEFAULT_ROM_DIR="${CMAKE_CURRENT_SOURCE_DIR}/roms"
    BK_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/data"
)
add_test(NAME tape_tests COMMAND tape_tests)
set_tests_properties(tape_tests PROPERTIES SKIP_RETURN_CODE 77 LABELS slow TIMEOUT 1800 DISABLED TRUE)
