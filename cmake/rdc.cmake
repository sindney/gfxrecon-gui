set(_apitrace "${CMAKE_CURRENT_SOURCE_DIR}/thirdparty/apitrace")
set(_zip "${_apitrace}/thirdparty/zlib")
set(_snappy "${_apitrace}/thirdparty/snappy")
if(NOT WIN32 OR NOT EXISTS "${_snappy}/CMakeLists.txt" OR NOT EXISTS "${_zip}/contrib/minizip/unzip.c")
    return()
endif()

set(SNAPPY_BUILD_TESTS OFF)
set(SNAPPY_BUILD_BENCHMARKS OFF)
set(SNAPPY_INSTALL OFF)
add_subdirectory("${_snappy}" "${CMAKE_CURRENT_BINARY_DIR}/rdc-snappy" EXCLUDE_FROM_ALL)

add_library(gfxrecon_rdc_zip STATIC
    "${_zip}/adler32.c"
    "${_zip}/crc32.c"
    "${_zip}/inflate.c"
    "${_zip}/inffast.c"
    "${_zip}/inftrees.c"
    "${_zip}/zutil.c"
    "${_zip}/contrib/minizip/ioapi.c"
    "${_zip}/contrib/minizip/iowin32.c"
    "${_zip}/contrib/minizip/unzip.c"
)
target_include_directories(gfxrecon_rdc_zip PUBLIC "${_zip}" "${_zip}/contrib/minizip")

add_library(gfxrecon_rdc_writer STATIC
    "${_apitrace}/lib/trace/trace_model.cpp"
    "${_apitrace}/lib/trace/trace_writer.cpp"
    "${_apitrace}/lib/trace/trace_writer_model.cpp"
    "${_apitrace}/lib/trace/trace_ostream_snappy.cpp"
    "${_apitrace}/lib/os/os_win32.cpp"
)
target_include_directories(gfxrecon_rdc_writer PUBLIC "${_apitrace}/lib/trace"
    PRIVATE "${_apitrace}/lib/os" "${_apitrace}/lib/compat")
target_link_libraries(gfxrecon_rdc_writer PRIVATE snappy shell32)
target_compile_definitions(gfxrecon_rdc_writer PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)

target_sources(gfxrecon_cli_lib PRIVATE src/convert/rdc_structured.cpp src/convert/rdc_to_trace.cpp src/convert/rdc_setup.cpp)
target_link_libraries(gfxrecon_cli_lib PRIVATE gfxrecon_rdc_writer gfxrecon_rdc_zip xmllite shlwapi winhttp)
target_compile_definitions(gfxrecon_cli_lib PRIVATE GFXRECON_RDC_CONVERTER)
