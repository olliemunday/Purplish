# cmake -DIN=<file> -DOUT=<inc> -P embed.cmake: the bytes of IN as a C initializer list, for
# compilers without #embed (clang 18). Used by ipsw/CMakeLists.txt off Apple.
file(READ "${IN}" hex HEX)
string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," bytes "${hex}")
file(WRITE "${OUT}" "${bytes}\n")
