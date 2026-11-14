set(cal_libs "${CMAKE_SOURCE_DIR}/component_libs")
set(cal_symbols "${cal_libs}/component_as_lib_symbols.c")
set(cal_abi "${cal_libs}/component_as_lib_abi.c")
set(cal_sources)

function(cal_table_pre_link)
    idf_build_get_property(cal_elf EXECUTABLE)
    get_property(cal_command GLOBAL PROPERTY CAL_TABLE_COMMAND)
    add_custom_command(TARGET ${cal_elf} PRE_LINK
        COMMAND ${cal_command}
        VERBATIM
        COMMENT "component_as_lib: core symbol table from the built archives")
endfunction()

if(NOT CMAKE_SCRIPT_MODE_FILE AND EXISTS "${cal_libs}/manifest.json")
    idf_build_get_property(python PYTHON)
    file(GLOB_RECURSE cal_inputs CONFIGURE_DEPENDS
        "${cal_libs}/*.cpp" "${cal_libs}/*.c" "${cal_libs}/*.h" "${cal_libs}/*.hpp")
    list(REMOVE_ITEM cal_inputs "${cal_symbols}" "${cal_abi}")
    add_custom_command(
        OUTPUT "${cal_symbols}"
        COMMAND ${python} "${CMAKE_CURRENT_LIST_DIR}/tools/build_libs.py" prelink
                "${CMAKE_SOURCE_DIR}" "${CMAKE_BINARY_DIR}"
        DEPENDS ${cal_inputs} "${cal_libs}/manifest.key"
        VERBATIM
        COMMENT "component_as_lib: packages and the symbols they need")
    set(cal_sources "${cal_symbols}")
    set_property(GLOBAL PROPERTY CAL_TABLE_COMMAND
        ${python} "${CMAKE_CURRENT_LIST_DIR}/tools/build_libs.py" table "${CMAKE_SOURCE_DIR}" "${CMAKE_BINARY_DIR}")
    cmake_language(DEFER DIRECTORY "${CMAKE_SOURCE_DIR}" CALL cal_table_pre_link)
endif()

if(NOT CMAKE_SCRIPT_MODE_FILE AND EXISTS "${cal_abi}")
    list(APPEND cal_sources "${cal_abi}")
endif()

idf_component_register(
    SRCS ${cal_sources}
    INCLUDE_DIRS "."
    WHOLE_ARCHIVE
)
