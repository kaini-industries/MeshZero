# SPDX-License-Identifier: GPL-3.0-only
cmake_minimum_required(VERSION 3.22)
project(meshzero VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_STANDARD 11)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

option(MESHZERO_SDL "Build the SDL desktop window backend (needs libsdl2-dev)" OFF)
option(MESHZERO_BUILD_UI "Build the LVGL user interface" ON)
option(MESHZERO_SANITIZE "Build everything with AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
set(MESHZERO_LVGL_VERSION "v9.3.0" CACHE STRING "LVGL release tag")
# Pins the exact archive. Change it together with the version:
#   curl -L https://github.com/lvgl/lvgl/archive/refs/tags/<tag>.tar.gz | sha256sum
set(MESHZERO_LVGL_SHA256 "4933becfd3603b29158a5d04138139582836ef2bc17beb6c39dccda9cb0d32e7"
    CACHE STRING "SHA-256 of the LVGL release archive")

include(GNUInstallDirs)

if(MESHZERO_SANITIZE)
    add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer -g)
    add_link_options(-fsanitize=address,undefined)
endif()

# ---------------------------------------------------------------- protocol
file(GLOB MESHZERO_PROTO_SOURCES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/src/proto/gen/*.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/proto/gen/meshtastic/*.c")
add_library(mz_proto STATIC
    ${MESHZERO_PROTO_SOURCES}
    third_party/nanopb/pb_common.c
    third_party/nanopb/pb_decode.c
    third_party/nanopb/pb_encode.c)
target_include_directories(mz_proto PUBLIC third_party/nanopb src/proto/gen)

add_library(mz_common STATIC
    src/common/history.cpp
    src/common/proto.cpp
    src/common/util.cpp)
target_include_directories(mz_common PUBLIC src)
target_link_libraries(mz_common PUBLIC mz_proto)
target_compile_options(mz_common PRIVATE -Wall -Wextra)

# The client-side model of the mesh. It has no LVGL dependency, so it is a
# library of its own that the unit tests can link.
add_library(mz_mesh STATIC
    src/ui/mesh.cpp
    src/ui/names_gen.cpp)
target_link_libraries(mz_mesh PUBLIC mz_common)
target_compile_options(mz_mesh PRIVATE -Wall -Wextra -Wno-missing-field-initializers)

# ------------------------------------------------------------------ daemon
add_executable(meshzerod
    src/daemon/hw.cpp
    src/daemon/main.cpp)
target_link_libraries(meshzerod PRIVATE mz_common)
target_compile_options(meshzerod PRIVATE -Wall -Wextra)

# Preloaded into the radio daemon to keep its own API port on the loopback
# interface (see src/shim/bindlocal.c). It is loaded into another program, so
# it is built without the sanitizers whatever MESHZERO_SANITIZE says.
add_library(mzbind SHARED src/shim/bindlocal.c)
set_target_properties(mzbind PROPERTIES
    COMPILE_OPTIONS "-Wall;-Wextra"
    LINK_OPTIONS "$<$<CONFIG:Release>:-s>")
target_link_libraries(mzbind PRIVATE ${CMAKE_DL_LIBS})

# ---------------------------------------------------------------------- UI
if(MESHZERO_BUILD_UI)
    include(FetchContent)
    # SOURCE_SUBDIR names a directory without a CMakeLists.txt on purpose: the
    # sources are only downloaded, and compiled by the target below.
    FetchContent_Declare(lvgl_src
        URL "https://github.com/lvgl/lvgl/archive/refs/tags/${MESHZERO_LVGL_VERSION}.tar.gz"
        URL_HASH SHA256=${MESHZERO_LVGL_SHA256}
        DOWNLOAD_EXTRACT_TIMESTAMP TRUE
        SOURCE_SUBDIR docs)
    FetchContent_MakeAvailable(lvgl_src)

    # Compile LVGL from its C sources directly so no optional backends, demos
    # or assembly variants are pulled in.
    file(GLOB_RECURSE MESHZERO_LVGL_SOURCES "${lvgl_src_SOURCE_DIR}/src/*.c")
    add_library(lvgl STATIC ${MESHZERO_LVGL_SOURCES})
    target_include_directories(lvgl PUBLIC "${lvgl_src_SOURCE_DIR}" "${CMAKE_CURRENT_SOURCE_DIR}/src/ui/config")
    target_compile_definitions(lvgl PUBLIC LV_CONF_INCLUDE_SIMPLE)
    target_compile_options(lvgl PRIVATE -w)

    file(GLOB MESHZERO_UI_SOURCES CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/src/ui/*.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/ui/screens/*.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/ui/fonts/*.c")
    # Built as mz_mesh above.
    list(FILTER MESHZERO_UI_SOURCES EXCLUDE REGEX "/src/ui/(mesh|names_gen)\\.cpp$")
    add_executable(meshzero ${MESHZERO_UI_SOURCES})
    target_include_directories(meshzero PRIVATE src)
    target_link_libraries(meshzero PRIVATE mz_mesh mz_common lvgl m)
    target_compile_options(meshzero PRIVATE -Wall -Wextra -Wno-missing-field-initializers)
    set(MESHZERO_FONT_SOURCE_DIR "${lvgl_src_SOURCE_DIR}/scripts/built_in_font")
    target_compile_definitions(meshzero PRIVATE
        MESHZERO_VERSION="${PROJECT_VERSION}"
        MESHZERO_DEV_FONT_DIR="${MESHZERO_FONT_SOURCE_DIR}"
        MESHZERO_DEV_EMOJI_DIR="${CMAKE_CURRENT_SOURCE_DIR}/assets/fonts")

    if(MESHZERO_SDL)
        find_package(SDL2 REQUIRED)
        target_compile_definitions(lvgl PUBLIC MESHZERO_SDL=1)
        target_include_directories(lvgl PUBLIC ${SDL2_INCLUDE_DIRS})
        target_link_libraries(meshzero PRIVATE ${SDL2_LIBRARIES})
    endif()
endif()

# ----------------------------------------------------------------- tests
option(MESHZERO_BUILD_TESTS "Build unit tests" ON)
if(MESHZERO_BUILD_TESTS)
    enable_testing()
    add_executable(mz_tests tests/test_common.cpp)
    target_link_libraries(mz_tests PRIVATE mz_common)
    add_test(NAME common COMMAND mz_tests)

    add_executable(mz_mesh_tests tests/test_mesh.cpp)
    target_link_libraries(mz_mesh_tests PRIVATE mz_mesh)
    add_test(NAME mesh COMMAND mz_mesh_tests)

    # End-to-end tests against the fake radio; they need the reference Python
    # client (pip install meshtastic).
    find_package(Python3 COMPONENTS Interpreter)
    if(Python3_FOUND)
        execute_process(COMMAND "${Python3_EXECUTABLE}" -c "import meshtastic"
            RESULT_VARIABLE _mz_no_meshtastic OUTPUT_QUIET ERROR_QUIET)
        if(_mz_no_meshtastic EQUAL 0)
            add_test(NAME proxy COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_proxy.py" "$<TARGET_FILE:meshzerod>")
            if(TARGET meshzero)
                # Flush budget of an idle interface, on a small and a large mesh
                # (label "idle": ctest -L idle). Each run gets its own ports.
                set(_mz_port 4431)
                foreach(_mz_nodes 9 200)
                    math(EXPR _mz_api_port "${_mz_port} + 1")
                    add_test(NAME ui_idle_${_mz_nodes} COMMAND "${CMAKE_CURRENT_SOURCE_DIR}/tools/uitest.sh"
                        "${CMAKE_CURRENT_SOURCE_DIR}/tools/idle.txt" --quiet-mesh --nodes ${_mz_nodes})
                    set_tests_properties(ui_idle_${_mz_nodes} PROPERTIES LABELS idle TIMEOUT 180 ENVIRONMENT
                        "MESHZERO_BUILD_DIR=$<TARGET_FILE_DIR:meshzero>;PYTHON=${Python3_EXECUTABLE};RADIO_PORT=${_mz_port};API_PORT=${_mz_api_port}")
                    math(EXPR _mz_port "${_mz_port} + 2")
                endforeach()
            endif()
        else()
            message(STATUS "Python package 'meshtastic' not found; skipping the end-to-end tests")
        endif()
    endif()
endif()

include(cmake/package.cmake OPTIONAL)
