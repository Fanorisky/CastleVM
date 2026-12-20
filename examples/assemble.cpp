#include <fstream>
#include <iostream>
#include <rook/castle.h>
#include <rook/program.hpp>

int main(int argc, char** argv) {
    if (argc != 2) {
        std::cerr << "Usage: castle_assemble FILE.rbc\n";
        return 1;
    }

    using namespace rook;
    Program program;
    program.entry = 0;
    program.files = {"hello.rook"};
    program.strings = {"Hello from CastleVM!"};
    program.functions.push_back({"main", "Void", 0, {{"String", "message"}}, {}, {}});
    auto& code = program.functions.front().code;
    code.push_back({Op::String, {}, 0, -1, -1, 0, {}});
    code.push_back({Op::Builtin, {}, -1, -1, -1, CV_Print, {0}});
    code.push_back({Op::Return, {}, -1, -1, -1, 0, {}});

    verify(program);
    std::ofstream out(argv[1], std::ios::binary);
    save(program, out);
    out.close();
    return out ? 0 : 1;
}
