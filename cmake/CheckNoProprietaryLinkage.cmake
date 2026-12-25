if(NOT READELF OR NOT BINARY)
    message(FATAL_ERROR "READELF and BINARY must be defined")
endif()

execute_process(
    COMMAND "${READELF}" -d "${BINARY}"
    OUTPUT_VARIABLE _readelf_out
    ERROR_VARIABLE _readelf_err
    RESULT_VARIABLE _rc
)

if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "readelf failed on ${BINARY}: ${_readelf_err}")
endif()

set(_forbidden_libs
    "libcuda"
    "libnvidia-encode"
    "libnvcuvid"
)

foreach(_lib IN LISTS _forbidden_libs)
    string(FIND "${_readelf_out}" "${_lib}" _idx)
    if(NOT _idx EQUAL -1)
        message(FATAL_ERROR "Forbidden hard-linked proprietary GPU library '${_lib}' found in DT_NEEDED of ${BINARY}")
    endif()
endforeach()

message(STATUS "Linkage audit passed for ${BINARY}: no forbidden GPU libraries in DT_NEEDED")
