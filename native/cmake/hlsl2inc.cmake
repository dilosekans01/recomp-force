# An HLSL shader as a C string literal, for the Direct3D 11 presenter (runtime/video_d3d11.c), which compiles it at run
# time with D3DCompile. A line `#include "x"` is replaced by the file x beside the shader, comment lines and blank lines
# are left out (FidelityFX's headers are mostly comments).
#   cmake -DIN=<shader> -DOUT=<file.inc> -P hlsl2inc.cmake
get_filename_component(IN ${IN} ABSOLUTE)
get_filename_component(dir ${IN} DIRECTORY)
file(READ ${IN} text)
string(REGEX MATCHALL "\n#include \"[^\"]+\"" includes "\n${text}")
foreach(inc ${includes})
    string(REGEX REPLACE "\n#include \"([^\"]+)\"" "\\1" name "${inc}")
    file(READ ${dir}/${name} body)
    string(REPLACE "#include \"${name}\"" "${body}" text "${text}")
endforeach()
string(REPLACE "\r" "" text "${text}")
string(REGEX REPLACE "\n[ \t]*//[^\n]*" "" text "${text}")
string(REGEX REPLACE "\n[ \t]*\n" "\n" text "${text}")
string(REGEX REPLACE "\n[ \t]*\n" "\n" text "${text}")
set(hex "[0-9a-fA-F]")
string(REGEX REPLACE "(0[xX][89a-fA-F]${hex}${hex}${hex}${hex}${hex}${hex}${hex})([^uU0-9a-fA-F])" "\\1u\\2" text "${text}")
string(REPLACE "\\" "\\\\" text "${text}")
string(REPLACE "\"" "\\\"" text "${text}")
string(REPLACE "\n" "\\n\"\n\"" text "${text}")
file(WRITE ${OUT} "\"${text}\"\n")
