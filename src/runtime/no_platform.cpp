#include "rook/runtime.hpp"

namespace rook {
std::unique_ptr<Platform> makePlatform(const Options&) {
    throw std::runtime_error(
        "no game platform linked. Run this program with the Castrel Engine SDK");
}
} // namespace rook
