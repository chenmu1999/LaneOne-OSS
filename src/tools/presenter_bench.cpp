#include "bench.hpp"
#include "blocks.hpp"
#include "common/log.hpp"
#include "common/stream.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <vector>

namespace laneone::bench {
namespace {

std::vector<std::byte> background(const Config& cfg) {
    const auto cols = blocks(cfg.width), rows = blocks(cfg.height);
    const unsigned bytes = cfg.codec == Codec::bc7 ? 16 : 8;
    std::vector<std::byte> result(cfg.bytes);
    for (unsigned y = 0; y < rows; ++y)
        for (unsigned x = 0; x < cols; ++x)
            solid(result.data() + (y * cols + x) * bytes, cfg.codec,
                  pattern(4 * x, 4 * y, cfg.width, cfg.height));
    return result;
}

int run(int argc, char** argv) {
    const auto opts = parse(argc, argv, false);
    if (opts.help) return 0;
    TestWindow window(opts, "LaneOne | presenter benchmark");
    Producer producer(window.config());
    auto still = background(window.config());
    Pacer pacer(opts.fps);
    std::uint64_t n = 0;
    while ((!opts.frames || n < opts.frames) && window.pump()) {
        const auto cfg = window.config();
        if (cfg.generation != producer.config().generation) {
            producer.configure(cfg);
            still = background(cfg);
        }
        const auto dest = producer.writable();
        std::memcpy(dest.data(), still.data(), dest.size());
        const unsigned bytes = cfg.codec == Codec::bc7 ? 16 : 8;
        const auto cols = blocks(cfg.width), rows = blocks(cfg.height);
        const unsigned x = n % cols;
        for (unsigned y = 0; y < rows; ++y) {
            solid(dest.data() + (y * cols + x) * bytes, cfg.codec, {255,255,255});
            solid(dest.data() + (y * cols + (x + 1) % cols) * bytes, cfg.codec, {0,0,0});
        }
        producer.publish();
        ++n;
        pacer.tick();
    }
    producer.flush();
    std::printf("%llu frames published at %.2f fps, %llu superseded (see presenter for display fps)\n",
                static_cast<unsigned long long>(n), pacer.rate(),
                static_cast<unsigned long long>(producer.dropped()));
    return 0;
}

} // namespace
} // namespace laneone::bench

int main(int argc, char** argv) {
    try {
        return laneone::bench::run(argc, argv);
    } catch (const std::exception& e) {
        laneone::log(laneone::Level::error, "%s", e.what());
        return 1;
    }
}
