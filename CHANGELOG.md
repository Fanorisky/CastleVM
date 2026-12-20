# Changelog

## 1.1.0

- CastleVM now builds and installs independently of the Rook compiler, SDL2, and libpng.
- The `CastleVM` CMake package exports `CastleVM::castle` for bytecode hosts and `CastleVM::castle_runtime` for generated C.
- C++ hosts can supply a platform factory per VM. The standalone command reports an error on the first platform call if no provider is linked.
- The bytecode format remains RBC 3. Files written in RBC 1 and 2 remain readable.

## 1.0.0

CastleVM shipped with RookLang. The combined toolchain introduced verified register bytecode, C embedding, debugging, profiling, and the runtime shared with the native backend.
