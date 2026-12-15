# Compiles one program RUNS times and requires byte-identical output. A
# compiler that reads freed or uninitialized memory tends to vary with the heap
# layout, which ASLR changes on every run.
#   -DINSTY=<compiler> -DSRC=<main.ins> -DOUTDIR=<dir> [-DRUNS=n] [-DTARGET=t]
if(NOT RUNS)
    set(RUNS 40)
endif()
if(NOT TARGET)
    set(TARGET x86_64_linux)
endif()
file(MAKE_DIRECTORY "${OUTDIR}")
get_filename_component(SRC_DIR "${SRC}" DIRECTORY)
set(first "")
foreach(i RANGE 1 ${RUNS})
    set(out "${OUTDIR}/out_${i}.bin")
    execute_process(
        COMMAND "${INSTY}" --target ${TARGET} "${SRC}" -o "${out}"
        WORKING_DIRECTORY "${SRC_DIR}"
        RESULT_VARIABLE rc OUTPUT_VARIABLE so ERROR_VARIABLE se)
    if(NOT rc EQUAL 0)
        message(FATAL_ERROR "compile ${i}/${RUNS} failed (rc=${rc}):\n${so}${se}")
    endif()
    file(MD5 "${out}" h)
    if(first STREQUAL "")
        set(first "${h}")
    elseif(NOT h STREQUAL first)
        message(FATAL_ERROR "compile ${i}/${RUNS} produced different output (${h} vs ${first})")
    endif()
endforeach()
message(STATUS "${RUNS} compiles of ${SRC}: identical (${first})")
