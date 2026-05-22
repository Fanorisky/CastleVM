#include <fstream>
#include <rook/castle.h>
#include <rook/program.hpp>
#include <utility>

int main(int argc, char** argv) {
    if (argc != 2) return 2;

    rook::Program program;
    program.entry = 0;
    program.files = {"gcprofile.rook"};
    rook::Function function;
    function.name = "main";
    function.result = "Void";
    function.regs.push_back({"[Int]", "item"});
    function.code.reserve(259);
    for (int i = 0; i < 257; ++i)
        function.code.push_back({rook::Op::Array, {}, 0, -1, -1, 0, {}});
    function.code.push_back({rook::Op::Builtin, {}, -1, -1, -1, CV_Collect, {}});
    function.code.push_back({rook::Op::Return, {}, -1, -1, -1, 0, {}});
    program.functions.push_back(std::move(function));
    rook::verify(program);

    std::ofstream output(argv[1], std::ios::binary);
    rook::save(program, output);
    output.close();
    return output ? 0 : 1;
}
