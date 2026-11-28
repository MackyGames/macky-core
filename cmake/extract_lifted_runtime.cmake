# Writes X86StaticLifter::RuntimePrelude() (the raw string in x86_lifter.cpp) to a header, so the
# host runtime (x86_hybrid.cpp) compiles the very same macky_lifted::X86State as the lifted modules.
# Usage: cmake -DSRC=<x86_lifter.cpp> -DOUT=<header> -P extract_lifted_runtime.cmake
file(READ "${SRC}" text)
set(open_tag "R\"MACKY_PRELUDE(")
set(close_tag ")MACKY_PRELUDE\"")
string(FIND "${text}" "${open_tag}" begin)
string(FIND "${text}" "${close_tag}" end)
if(begin EQUAL -1 OR end EQUAL -1 OR end LESS begin)
    message(FATAL_ERROR "RuntimePrelude() raw string not found in ${SRC}")
endif()
string(LENGTH "${open_tag}" open_len)
math(EXPR begin "${begin} + ${open_len}")
math(EXPR len "${end} - ${begin}")
string(SUBSTRING "${text}" ${begin} ${len} prelude)
file(WRITE "${OUT}.tmp" "${prelude}")
execute_process(COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${OUT}.tmp" "${OUT}")
file(REMOVE "${OUT}.tmp")
