# cmake -DIN=<font.ttf> -DOUT=<file.c> -DNAME=<symbol> -P embed.cmake
# Writes the file's bytes, unchanged, as a C array (see CMakeLists.txt).
file(READ "${IN}" hex HEX)
string(LENGTH "${hex}" n)
math(EXPR bytes "${n} / 2")
string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," body "${hex}")
file(WRITE "${OUT}" "const unsigned char ${NAME}[] = {${body}};\nconst unsigned int ${NAME}_size = ${bytes};\n")
