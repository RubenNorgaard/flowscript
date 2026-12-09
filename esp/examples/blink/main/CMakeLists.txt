# blink.fs is compiled to blink.fsb on the host (flowscript compile) and built in as the
# program the board runs until another one is deployed.
# (flowscript from this repository, or installed: pip install flowscript-vm)
set(fsb "${CMAKE_CURRENT_BINARY_DIR}/blink.fsb")
idf_component_register(SRCS "main.c" REQUIRES flowscript EMBED_FILES "${fsb}")

if(NOT CMAKE_BUILD_EARLY_EXPANSION)
    add_custom_command(OUTPUT "${fsb}"
        COMMAND ${CMAKE_COMMAND} -E env "PYTHONPATH=${CMAKE_CURRENT_LIST_DIR}/../../../.."
                ${PYTHON} -m flowscript compile "${CMAKE_CURRENT_LIST_DIR}/blink.fs" -o "${fsb}"
        DEPENDS "${CMAKE_CURRENT_LIST_DIR}/blink.fs"
        VERBATIM)
    add_custom_target(blink_fsb DEPENDS "${fsb}")
    add_dependencies(${COMPONENT_LIB} blink_fsb)
    set_property(DIRECTORY "${COMPONENT_DIR}" APPEND PROPERTY ADDITIONAL_CLEAN_FILES "${fsb}")
endif()
