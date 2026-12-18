# Release packs are inputs to the build. The installed keyboard loads only
# the extracted files next to its module and never downloads model data.
set(FRAMEKEYBOARD_MODEL_PACK_DIR "$ENV{FRAMEKEYBOARD_MODEL_PACK_DIR}" CACHE PATH
    "Directory containing the two pinned Full Keyboard 15M Chinese model archives")
set(model_packs "${FRAMEKEYBOARD_MODEL_PACK_DIR}")
if(FRAMEKEYBOARD_MODEL_RELEASE_DIR)
    set(model_packs "${FRAMEKEYBOARD_MODEL_RELEASE_DIR}")
    file(READ "${model_packs}/release.json" model_release)
    string(JSON model_tag GET "${model_release}" tag)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${model_packs}/release.json")
elseif(NOT model_packs AND IS_DIRECTORY "${PROJECT_SOURCE_DIR}/../framekeyboard_models/dist")
    set(model_packs "${PROJECT_SOURCE_DIR}/../framekeyboard_models/dist")
endif()

set(model_output "${CMAKE_CURRENT_BINARY_DIR}/engines/chinese")
# Remove only the previous implementation's build products on reconfigure.
file(REMOVE "${CMAKE_CURRENT_BINARY_DIR}/engines/framekeyboard-libime.so"
            "${CMAKE_CURRENT_BINARY_DIR}/engines/framekeyboard-mcbopomofo.so")
file(REMOVE_RECURSE "${model_output}/libime" "${model_output}/mcbopomofo" "${model_output}/opencc")
file(REMOVE "${model_output}/libIMECore.so.0" "${model_output}/libIMEPinyin.so.0"
            "${model_output}/libFcitx5Utils.so.2")

function(framekeyboard_model_pack name digest)
    if(FRAMEKEYBOARD_MODEL_RELEASE_DIR)
        string(JSON release_digest GET "${model_release}" archives "${name}")
        if(model_tag STREQUAL "v1.1.0" AND NOT release_digest STREQUAL digest)
            message(FATAL_ERROR "Model release v1.1.0 differs from the pinned archive for ${name}")
        endif()
        set(digest "${release_digest}")
    endif()
    set(archive "${model_packs}/${name}.tar.gz")
    if(NOT EXISTS "${archive}")
        message(FATAL_ERROR "Missing model pack: ${archive}")
    endif()
    file(SHA256 "${archive}" actual)
    if(NOT actual STREQUAL digest)
        message(FATAL_ERROR "SHA-256 mismatch for model pack ${name}")
    endif()
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${archive}")
    file(REMOVE_RECURSE "${model_output}/${name}")
    file(ARCHIVE_EXTRACT INPUT "${archive}" DESTINATION "${model_output}")
    # The simulator installs just this component into its AppDir.
    install(DIRECTORY "${model_output}/${name}" DESTINATION lib/framekeyboard/chinese
            COMPONENT chinese-models)
    # Keep the original notices tree intact, with an immediately visible
    # attribution document beside the weights and their LICENSE.
    install(FILES "${model_output}/${name}/notices/ATTRIBUTIONS.md"
            DESTINATION "lib/framekeyboard/chinese/${name}" RENAME NOTICES.md COMPONENT chinese-models)
    install(FILES "${model_output}/${name}/notices/MASSIVE-NOTICE.md"
            DESTINATION "lib/framekeyboard/chinese/${name}" COMPONENT chinese-models)
endfunction()

if(model_packs AND FRAMEKEYBOARD_WHISPER_DIR)
    framekeyboard_model_pack(zh-cn-15m.v1.q8_0 d9261df3abe552b4c2ab4a746bd5aeb692ee39307a7a4926016667718895c5d8)
    framekeyboard_model_pack(zh-tw-15m.v1.q8_0 6f3a87814ca16aae7c9a8d14742a619ecbd5c0e4c581942ede1669479a837983)
    file(REMOVE_RECURSE "${model_output}/zh-cn-30m.v1.q8_0" "${model_output}/zh-tw-30m.v1.q8_0")
    pkg_check_modules(MODEL_RUNTIME REQUIRED IMPORTED_TARGET json-c glib-2.0)
    add_library(cjk_models MODULE src/cjk_models.cpp src/chinese_model.cpp src/private_file.cpp)
    # The interactive host preview uses the same beam search as the headset.
    # Keep the decoder optimized while retaining Debug symbols in that build.
    set_property(SOURCE src/chinese_model.cpp APPEND PROPERTY COMPILE_OPTIONS "$<$<CONFIG:Debug>:-O2>")
    target_include_directories(cjk_models PRIVATE include)
    target_link_libraries(cjk_models PRIVATE ggml::ggml PkgConfig::MODEL_RUNTIME ${CMAKE_DL_LIBS})
    target_compile_options(cjk_models PRIVATE -Wall -Wextra -Wpedantic)
    # Only the adapter hooks are public. GGML stays private to this module.
    target_link_options(cjk_models PRIVATE LINKER:--exclude-libs,ALL)
    if(CMAKE_CROSSCOMPILING)
        target_link_options(cjk_models PRIVATE -fuse-ld=lld)
    endif()
    set_target_properties(cjk_models PROPERTIES PREFIX "" OUTPUT_NAME "framekeyboard-models"
        LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/engines"
        CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN YES)
    add_dependencies(keyboard_core cjk_models)
    install(TARGETS cjk_models LIBRARY DESTINATION lib/framekeyboard)
    set(FRAMEKEYBOARD_CHINESE_MODELS ON)
else()
    if(CMAKE_CROSSCOMPILING OR FRAMEKEYBOARD_MODEL_PACK_DIR)
        message(FATAL_ERROR "Chinese conversion needs FRAMEKEYBOARD_MODEL_PACK_DIR and the pinned GGML in FRAMEKEYBOARD_WHISPER_DIR (docs/building.md)")
    endif()
    file(REMOVE "${CMAKE_CURRENT_BINARY_DIR}/engines/framekeyboard-models.so")
    file(REMOVE_RECURSE "${model_output}")
    message(STATUS "Chinese phonetic models unavailable in this host build (docs/building.md)")
endif()
