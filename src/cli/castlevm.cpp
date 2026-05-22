#include "rook/vm.hpp"
#include <fstream>
#include <iostream>
int main(int argc, char** argv) {
    using namespace rook;
    if (argc == 2 && std::string(argv[1]) == "--version") {
        std::cout << "CastleVM " << CASTLEVM_VERSION << " / RBC " << bytecodeVersion << "\n";
        return 0;
    }
    if (argc < 2 || std::string(argv[1]) == "--help" || std::string(argv[1]) == "-h") {
        std::cerr << "Usage: castlevm FILE.rbc [--debug] [--profile] [--limit N] [--interpret] [--headless] "
                     "[--frames N] [--assets DIR] [--input FILE] [--screenshot FILE.png] "
                     "[--renderer NAME] [--render-stats] [--trust-plugins --plugin FILE] [-- ARG...]\n";
        return argc < 2 ? 1 : 0;
    }
    try {
        std::ifstream in(argv[1], std::ios::binary);
        if (!in) throw std::runtime_error("cannot open " + std::string(argv[1]));
        auto p = load(in);
        Options opts;
        opts.assets = defaultAssets(argv[1]);
        parseOptions(opts, {argv + 2, argv + argc}, true);
        return VM(std::move(p), opts).run();
    } catch (const std::exception& e) {
        std::cerr << e.what() << "\n";
        return 1;
    }
}
