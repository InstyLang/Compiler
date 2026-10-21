# Checks the built-in ELF linker's output byte by byte, on any host.
#
# insty runs with PATH emptied, so a build that still shelled out to ld.lld (or
# an assembler for the Multiboot2 header) fails here rather than passing on a
# machine that happens to have one installed. The images are then read back and
# checked against the ELF and Multiboot2 specs; running them is left to
# wsl_run.cmake / native_run.cmake.
#
# Driven by CMakeLists via -P.
# Required -D vars: INSTY, FIXTURES (tests/fixtures), OUTDIR.

function(build name)
    execute_process(
        COMMAND ${CMAKE_COMMAND} -E env --unset=PATH "${INSTY}" ${ARGN}
        RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
    if(NOT rc EQUAL 0)
        message(FATAL_ERROR "${name}: build failed (${rc}) with no linker on PATH:\n${out}\n${err}")
    endif()
endfunction()

# Little-endian integer of `bytes` bytes at `offset` of a hex dump.
function(read_le hex offset bytes outvar)
    set(value "")
    math(EXPR last "${bytes} - 1")
    foreach(i RANGE ${last} 0 -1)
        math(EXPR at "(${offset} + ${i}) * 2")
        string(SUBSTRING "${hex}" ${at} 2 byte)
        string(APPEND value "${byte}")
    endforeach()
    set(${outvar} "${value}" PARENT_SCOPE)
endfunction()

function(expect_hex what actual expected)
    string(TOLOWER "${actual}" actual)
    if(NOT actual STREQUAL expected)
        message(FATAL_ERROR "${what}: got ${actual}, expected ${expected}")
    endif()
endfunction()

function(expect_contains what hex needle)
    string(HEX "${needle}" needle_hex)
    string(FIND "${hex}" "${needle_hex}00" at)
    if(at EQUAL -1)
        message(FATAL_ERROR "${what}: '${needle}' not found in the image")
    endif()
endfunction()

file(MAKE_DIRECTORY "${OUTDIR}")

# --- static Linux executable --------------------------------------------------
set(static "${OUTDIR}/elf_static")
build(static --target x86_64_linux --no-std -o "${static}" "${FIXTURES}/return_value.ins")
file(READ "${static}" hex HEX)
string(SUBSTRING "${hex}" 0 8 magic)
expect_hex("static: magic" "${magic}" "7f454c46")
read_le("${hex}" 16 2 type)
expect_hex("static: e_type (ET_EXEC)" "${type}" "0002")
string(HEX "/lib64/ld-linux" interp_hex)
string(FIND "${hex}" "${interp_hex}" interp)
if(NOT interp EQUAL -1)
    message(FATAL_ERROR "static: has a dynamic loader path; expected a static image")
endif()

# --- dynamic glibc executable ---------------------------------------------------
set(dynamic "${OUTDIR}/elf_dynamic")
build(dynamic --target x86_64_linux -o "${dynamic}" "${FIXTURES}/elf_dynamic_libc.ins")
file(READ "${dynamic}" hex HEX)
read_le("${hex}" 16 2 type)
expect_hex("dynamic: e_type (ET_EXEC)" "${type}" "0002")
read_le("${hex}" 64 4 phdr0)
expect_hex("dynamic: first program header (PT_PHDR)" "${phdr0}" "00000006")
expect_contains("dynamic: PT_INTERP" "${hex}" "/lib64/ld-linux-x86-64.so.2")
expect_contains("dynamic: DT_NEEDED" "${hex}" "libc.so.6")
expect_contains("dynamic: imported symbol" "${hex}" "__libc_start_main")
expect_contains("dynamic: imported symbol" "${hex}" "strlen")

# --- InstantOS: dynamic PIE on mlibc --------------------------------------------
set(ios "${OUTDIR}/elf_instantos")
build(instantos --target x86_64_instantos -o "${ios}" "${FIXTURES}/elf_dynamic_libc.ins")
file(READ "${ios}" hex HEX)
read_le("${hex}" 16 2 type)
expect_hex("instantos: e_type (ET_DYN)" "${type}" "0003")
expect_contains("instantos: PT_INTERP" "${hex}" "/lib/mlibc/ld-instantos.so")
expect_contains("instantos: DT_NEEDED" "${hex}" "libc.so")
expect_contains("instantos: DT_RUNPATH" "${hex}" "/lib/mlibc")
expect_contains("instantos: imported symbol" "${hex}" "__mlibc_entry")

# --- higher-half Multiboot2 kernel ----------------------------------------------
set(kernel "${OUTDIR}/elf_kernel.elf")
build(kernel --target "${FIXTURES}/elf_kernel.toml" --freestanding -o "${kernel}"
      "${FIXTURES}/elf_kernel.ins")
file(READ "${kernel}" hex HEX)
read_le("${hex}" 24 8 entry)
expect_hex("kernel: e_entry in the higher half" "${entry}" "ffffffff80101000")
# First PT_LOAD: p_vaddr at +16, p_paddr at +24 of the header at e_phoff (64).
read_le("${hex}" 80 8 vaddr)
read_le("${hex}" 88 8 paddr)
expect_hex("kernel: p_vaddr" "${vaddr}" "ffffffff80100000")
expect_hex("kernel: p_paddr" "${paddr}" "0000000000100000")
# Multiboot2: magic 8-aligned in the first 32 KiB, checksum making the sum zero.
string(FIND "${hex}" "d65052e8" mb)
if(mb EQUAL -1)
    message(FATAL_ERROR "kernel: no Multiboot2 header")
endif()
math(EXPR mb_off "${mb} / 2")
math(EXPR misaligned "${mb_off} % 8")
if(mb_off GREATER 32760 OR NOT misaligned EQUAL 0)
    message(FATAL_ERROR "kernel: Multiboot2 header at ${mb_off} is not 8-aligned in the first 32 KiB")
endif()
math(EXPR ck_off "${mb_off} + 12")
read_le("${hex}" ${ck_off} 4 checksum)
expect_hex("kernel: Multiboot2 checksum" "${checksum}" "17adaf12")

# --- flat binary ------------------------------------------------------------------
# Same kernel without the Multiboot2 header (a flat image has nowhere to put the
# address tag a raw Multiboot2 image would need), linked at a boot-sector address.
file(READ "${FIXTURES}/elf_kernel.toml" spec)
string(REPLACE "multiboot2 = true" "multiboot2 = false" spec "${spec}")
file(WRITE "${OUTDIR}/elf_kernel_raw.toml" "${spec}")
set(raw "${OUTDIR}/elf_kernel.bin")
build(raw --target "${OUTDIR}/elf_kernel_raw.toml" --freestanding --raw-binary
      --base-address 0x7c00 -o "${raw}" "${FIXTURES}/elf_kernel.ins")
file(READ "${raw}" hex HEX)
string(SUBSTRING "${hex}" 0 8 head)
if(head STREQUAL "7f454c46")
    message(FATAL_ERROR "raw: still an ELF file")
endif()
