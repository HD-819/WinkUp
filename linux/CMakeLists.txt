cmake_minimum_required(VERSION 3.16)
project(winkup VERSION 1.5.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(Threads REQUIRED)
find_package(PkgConfig REQUIRED)

pkg_check_modules(GTK3 REQUIRED IMPORTED_TARGET gtk+-3.0)
pkg_check_modules(CURL REQUIRED IMPORTED_TARGET libcurl)

# Prefer WebKit2GTK 4.1 (Ubuntu 24.04+ / libsoup3), automatically fall back to 4.0
pkg_check_modules(WEBKIT2GTK IMPORTED_TARGET webkit2gtk-4.1)
if(WEBKIT2GTK_FOUND)
    message(STATUS "WinkUp: using webkit2gtk-4.1 (${WEBKIT2GTK_VERSION})")
    set(WINKUP_WEBKIT_API 41)
else()
    pkg_check_modules(WEBKIT2GTK REQUIRED IMPORTED_TARGET webkit2gtk-4.0)
    message(STATUS "WinkUp: using webkit2gtk-4.0 (${WEBKIT2GTK_VERSION})")
    set(WINKUP_WEBKIT_API 40)
endif()

# Optional X11 + XTest / XRecord support for global selection & input hooks on X11
pkg_check_modules(X11 IMPORTED_TARGET x11)
pkg_check_modules(XTST IMPORTED_TARGET xtst)
set(WINKUP_USE_X11 OFF)
if(X11_FOUND AND XTST_FOUND)
    include(CheckIncludeFiles)
    set(CMAKE_REQUIRED_INCLUDES ${X11_INCLUDE_DIRS} ${XTST_INCLUDE_DIRS})
    check_include_files("X11/Xlib.h;X11/extensions/record.h" WINKUP_HAVE_XRECORD_H)
    check_include_files("X11/Xlib.h;X11/extensions/XTest.h" WINKUP_HAVE_XTEST_H)
    if(WINKUP_HAVE_XRECORD_H AND WINKUP_HAVE_XTEST_H)
        set(WINKUP_USE_X11 ON)
        message(STATUS "WinkUp: X11 + XTest + XRecord support ENABLED")
    else()
        message(WARNING "WinkUp: X11/Xtst found but record.h/XTest.h missing; building without X11 hooks")
    endif()
else()
    message(STATUS "WinkUp: X11/Xtst not found; building Wayland-only mode")
endif()

# Optional Ayatana AppIndicator (also dynamically loaded at runtime via dlopen)
pkg_check_modules(APPINDICATOR ayatana-appindicator3-0.1)
if(APPINDICATOR_FOUND)
    message(STATUS "WinkUp: ayatana-appindicator3-0.1 detected (will load dynamically via dlopen)")
else()
    message(STATUS "WinkUp: ayatana-appindicator3-0.1 not found at build time (runtime dlopen + GtkStatusIcon fallback)")
endif()

# Bundled SQLite3 amalgamation (shared with Windows build)
add_library(winkup_sqlite STATIC
    ${CMAKE_CURRENT_SOURCE_DIR}/../third_party/sqlite/sqlite3.c
)
target_include_directories(winkup_sqlite PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/../third_party/sqlite
)
target_compile_definitions(winkup_sqlite PRIVATE
    SQLITE_THREADSAFE=1
    SQLITE_ENABLE_FTS5
    SQLITE_OMIT_LOAD_EXTENSION
)
target_compile_options(winkup_sqlite PRIVATE
    -O2
    -Wno-unused-parameter
    -Wno-unused-but-set-variable
    -Wno-implicit-fallthrough
    -Wno-cast-function-type
)
target_link_libraries(winkup_sqlite PUBLIC Threads::Threads ${CMAKE_DL_LIBS} m)

# Core library (Storage + DictManager) shared by main binary and unit tests
add_library(winkup_core STATIC
    src/storage.cpp
    src/dict_manager.cpp
)
target_include_directories(winkup_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/../third_party/sqlite
    ${CMAKE_CURRENT_SOURCE_DIR}/../third_party/json
)
target_compile_options(winkup_core PRIVATE
    -O2 -Wall -Wextra -Wno-unused-parameter
)
target_link_libraries(winkup_core PUBLIC
    winkup_sqlite
    PkgConfig::CURL
    Threads::Threads
)

# Main native Linux GTK3 + WebKitGTK application
add_executable(winkup
    src/main.cpp
    src/selection.cpp
    src/input_monitor.cpp
    src/ocr.cpp
    src/webview_host.cpp
    src/updater.cpp
    src/telemetry.cpp
)
target_include_directories(winkup PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/../third_party/sqlite
    ${CMAKE_CURRENT_SOURCE_DIR}/../third_party/json
)
target_compile_definitions(winkup PRIVATE
    WINKUP_WEBKIT_API=${WINKUP_WEBKIT_API}
)
target_compile_options(winkup PRIVATE
    -O2 -Wall -Wextra -Wno-unused-parameter
)
target_link_libraries(winkup PRIVATE
    winkup_core
    PkgConfig::GTK3
    PkgConfig::WEBKIT2GTK
    PkgConfig::CURL
    Threads::Threads
    ${CMAKE_DL_LIBS}
)
if(WINKUP_USE_X11)
    target_compile_definitions(winkup PRIVATE WINKUP_HAVE_X11=1)
    target_link_libraries(winkup PRIVATE PkgConfig::X11 PkgConfig::XTST)
endif()

# Automated unit tests
enable_testing()
add_executable(winkup_tests
    tests/test_core.cpp
)
target_include_directories(winkup_tests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/../third_party/sqlite
    ${CMAKE_CURRENT_SOURCE_DIR}/../third_party/json
)
target_compile_options(winkup_tests PRIVATE
    -O2 -Wall -Wextra -Wno-unused-parameter
)
target_link_libraries(winkup_tests PRIVATE
    winkup_core
)
add_test(NAME winkup_core_tests COMMAND winkup_tests)
