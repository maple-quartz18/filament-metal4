if (NOT DEFINED AR OR NOT DEFINED RANLIB OR NOT DEFINED OUTPUT)
    message(FATAL_ERROR "AR, RANLIB and OUTPUT are required")
endif()

set(work "${OUTPUT}.objects")
file(REMOVE_RECURSE "${work}")
file(MAKE_DIRECTORY "${work}")

foreach(archive IN LISTS DEPS)
    execute_process(
            COMMAND "${AR}" -x "${archive}"
            WORKING_DIRECTORY "${work}"
            RESULT_VARIABLE result
            OUTPUT_VARIABLE output
            ERROR_VARIABLE error)
    if (NOT result EQUAL 0)
        message(FATAL_ERROR "Unable to extract ${archive}: ${error}")
    endif()
endforeach()

file(GLOB objects "${work}/*.o")
execute_process(
        COMMAND "${CMAKE_COMMAND}" -E rm -f "${OUTPUT}"
        COMMAND_ERROR_IS_FATAL ANY)
execute_process(
        COMMAND "${AR}" qc "${OUTPUT}" ${objects}
        COMMAND_ERROR_IS_FATAL ANY)
execute_process(
        COMMAND "${RANLIB}" "${OUTPUT}"
        COMMAND_ERROR_IS_FATAL ANY)
file(REMOVE_RECURSE "${work}")
