Stand-ins for the standard headers the lifted game code includes (through `scarborough/cpu.h`, `dispatch.h` and `iat.h`).

`scarborough-recomp compile` puts this folder on the include path instead of the system's headers, so a player's PC
compiles the game with the clang shipped in a release (`deps/llvm`) and nothing else: no libstdc++ or glibc headers.
Everything here maps to a compiler builtin. A header the lifted code starts to use needs a stand-in here, and the
release workflow fails until it has one.
