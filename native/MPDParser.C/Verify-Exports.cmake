if(MPD_APPLE)
    set(nm_options -gjU)
else()
    set(nm_options --dynamic --defined-only --format=just-symbols)
endif()

execute_process(
    COMMAND "${MPD_NM}" ${nm_options} "${MPD_LIBRARY}"
    COMMAND_ERROR_IS_FATAL ANY
    OUTPUT_VARIABLE exported_symbols
    OUTPUT_STRIP_TRAILING_WHITESPACE)
string(REPLACE "\n" ";" actual "${exported_symbols}")
string(REPLACE "," ";" expected "${MPD_EXPORTS}")
list(SORT actual)
list(SORT expected)

if(NOT actual STREQUAL expected)
    set(missing "${expected}")
    set(unexpected "${actual}")
    list(REMOVE_ITEM missing ${actual})
    list(REMOVE_ITEM unexpected ${expected})
    message(FATAL_ERROR "Native exports do not match exports.def. Missing: ${missing}. Unexpected: ${unexpected}.")
endif()
