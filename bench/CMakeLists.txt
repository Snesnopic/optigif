# research harness: gifsicle and flexigif from the forks chisel vendored, at the commits it shipped
if(CMAKE_VERSION VERSION_LESS 3.28)
    message(FATAL_ERROR "the research harness needs CMake 3.28 or newer")
endif()
include(FetchContent)

set(BUILD_GIFSICLE_CLI OFF CACHE BOOL "" FORCE)
set(BUILD_GIFDIFF ON CACHE BOOL "" FORCE)
set(BUILD_GIFVIEW OFF CACHE BOOL "" FORCE)
FetchContent_Declare(gifsicle
        GIT_REPOSITORY https://github.com/Snesnopic/gifsicle.git
        GIT_TAG e76d4c0dea403f8991f9256e7afe66ba548614bb
        EXCLUDE_FROM_ALL)
FetchContent_Declare(flexigif
        GIT_REPOSITORY https://github.com/Snesnopic/flexigif.git
        GIT_TAG bd6248057ba8c898fbc7b3dd60c45e0d21a20742
        EXCLUDE_FROM_ALL)
FetchContent_MakeAvailable(gifsicle flexigif)

add_executable(stage_bench stage_bench.cpp)
target_include_directories(stage_bench PRIVATE
        "${gifsicle_SOURCE_DIR}/include"
        "${flexigif_SOURCE_DIR}/core")
target_link_libraries(stage_bench PRIVATE libgifsicle flexigif_core)
target_compile_options(stage_bench PRIVATE -g -fno-omit-frame-pointer)

add_executable(inst_bench instrumented/inst_bench.cpp instrumented/LzwEncoder_inst.cpp)
target_include_directories(inst_bench PRIVATE
        "${flexigif_SOURCE_DIR}/core"
        instrumented)
target_link_libraries(inst_bench PRIVATE flexigif_core)
target_compile_options(inst_bench PRIVATE -g -fno-omit-frame-pointer)

# cross-check: our decoder against gifsicle's on the same file
add_executable(decode_check decode_check.cpp)
target_include_directories(decode_check PRIVATE "${gifsicle_SOURCE_DIR}/include")
target_link_libraries(decode_check PRIVATE optigif_core libgifsicle)

add_executable(encode_check encode_check.cpp)
target_include_directories(encode_check PRIVATE "${gifsicle_SOURCE_DIR}/include")
target_link_libraries(encode_check PRIVATE optigif_core libgifsicle)

# throwaway experiment: how much does greedy lzw parsing leave on the table
add_executable(parse_probe parse_probe.cpp)
target_link_libraries(parse_probe PRIVATE optigif_core)

add_executable(beam_probe beam_probe.cpp)
target_link_libraries(beam_probe PRIVATE optigif_core)
