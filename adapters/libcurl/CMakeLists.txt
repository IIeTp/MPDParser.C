cmake_minimum_required(VERSION 3.21)
project(MPDParserCurl LANGUAGES C)

find_package(CURL 7.85 REQUIRED)

add_library(mpdparser_curl STATIC mpd-curl.c)
set_target_properties(mpdparser_curl PROPERTIES
    C_STANDARD 23
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS OFF
    POSITION_INDEPENDENT_CODE ON)
target_include_directories(mpdparser_curl PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/../../native/MPDParser.C")
target_link_libraries(mpdparser_curl PUBLIC CURL::libcurl)
