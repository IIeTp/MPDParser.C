cmake_minimum_required(VERSION 3.21)
project(MPDParserC LANGUAGES C)

if(NOT APPLE AND NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
    message(FATAL_ERROR "Use Build-Native.ps1 for the Windows DLL.")
endif()

set(source_list "${CMAKE_CURRENT_SOURCE_DIR}/sources.txt")
set(export_definition "${CMAKE_CURRENT_SOURCE_DIR}/exports.def")
set(export_check "${CMAKE_CURRENT_SOURCE_DIR}/Verify-Exports.cmake")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${source_list}" "${export_definition}" "${export_check}")
file(STRINGS "${source_list}" sources REGEX "[.]c$")
file(STRINGS "${export_definition}" exports REGEX "^[ \t]+[A-Za-z_][A-Za-z0-9_]*[ \t]+@[0-9]+$")
list(TRANSFORM exports REPLACE "^[ \t]*([A-Za-z_][A-Za-z0-9_]*).*$" "\\1")
if(NOT exports)
    message(FATAL_ERROR "No public exports listed in exports.def.")
endif()

add_library(mpdparser_c_objects OBJECT ${sources})
set_target_properties(mpdparser_c_objects PROPERTIES
    C_STANDARD 23
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS OFF
    POSITION_INDEPENDENT_CODE ON)
target_compile_options(mpdparser_c_objects PRIVATE -ffreestanding -fno-builtin -Wall -Wextra -Werror -pedantic-errors)

add_library(mpdparser_c SHARED $<TARGET_OBJECTS:mpdparser_c_objects>)
add_library(mpdparser_c_test STATIC EXCLUDE_FROM_ALL $<TARGET_OBJECTS:mpdparser_c_objects>)
find_package(Threads REQUIRED)
target_link_libraries(mpdparser_c_objects PRIVATE Threads::Threads)
target_link_libraries(mpdparser_c PRIVATE Threads::Threads)
target_link_libraries(mpdparser_c_test PUBLIC Threads::Threads)

set(export_list "${CMAKE_CURRENT_BINARY_DIR}/mpdparser-exports")
if(APPLE)
    list(TRANSFORM exports PREPEND "_")
    string(JOIN "\n" export_contents ${exports})
    set(export_contents "${export_contents}\n")
    target_link_options(mpdparser_c PRIVATE "LINKER:-exported_symbols_list,${export_list}")
else()
    string(JOIN ";\n    " export_contents ${exports})
    set(export_contents "{\n  global:\n    ${export_contents};\n  local: *;\n};\n")
    target_link_options(mpdparser_c PRIVATE "LINKER:--version-script=${export_list}" "LINKER:-z,defs")
endif()
file(GENERATE OUTPUT "${export_list}" CONTENT "${export_contents}")
set_property(TARGET mpdparser_c APPEND PROPERTY LINK_DEPENDS "${export_list}" "${export_check}")

string(REPLACE ";" "," export_argument "${exports}")
add_custom_command(TARGET mpdparser_c POST_BUILD
    COMMAND "${CMAKE_COMMAND}"
        "-DMPD_NM=${CMAKE_NM}"
        "-DMPD_LIBRARY=$<TARGET_FILE:mpdparser_c>"
        "-DMPD_EXPORTS=${export_argument}"
        "-DMPD_APPLE=${APPLE}"
        -P "${export_check}"
    VERBATIM)
