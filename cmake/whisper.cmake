# The upstream packages use HINTS, so CMAKE_PREFIX_PATH can win over their
# own directory. Resolve all four static archives here. Normal variables
# survive GGML's cache resets and expire after this package lookup.
function(framekeyboard_find_whisper prefix)
    set(whisper_DIR "${prefix}/lib/cmake/whisper")
    set(ggml_DIR "${prefix}/lib/cmake/ggml")
    foreach(name IN ITEMS whisper ggml ggml-base ggml-cpu)
        set(variable whisper_LIBRARY)
        if(NOT name STREQUAL "whisper")
            string(TOUPPER "${name}" upper)
            string(REPLACE "-" "_" variable "${upper}_LIBRARY")
        endif()
        unset(${variable} CACHE)
        find_library(${variable} NAMES "lib${name}.a" REQUIRED NO_CACHE
            PATHS "${prefix}/lib" NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH)
    endforeach()
    find_package(whisper 1.9.6 EXACT REQUIRED CONFIG NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH)
    if(NOT GGML_VERSION VERSION_EQUAL "1.0.0")
        message(FATAL_ERROR "Expected GGML 1.0.0 from the pinned whisper.cpp build")
    endif()
endfunction()

framekeyboard_find_whisper("${FRAMEKEYBOARD_WHISPER_DIR}")
