#pragma once
// Back buffer dump at Present, for looking at what a game draws without screen recording rights.
//
//   MACKY_DUMP_PRESENT_DIR=<dir>          turns it on; PNGs go to <dir>/present_<n>.png
//   MACKY_DUMP_PRESENT_EVERY=<N>          every Nth Present (1-based count of non-TEST Presents)
//   MACKY_DUMP_PRESENT_LIST=1,50,2300     these Presents too (both may be given; neither = every 100)
//   MACKY_DUMP_PRESENT_FLASH=1            looks at every Present and writes only the ones that turn into (nearly)
//                                         one colour, or whose mean colour jumps from the Present before: a
//                                         flash of one frame, which EVERY=N misses. Alone, it writes nothing else.
//
// Asynchronous: the Present records a blit of the back buffer into a CPU-visible buffer in the
// list that carries the frame; a later Present (or Flush) picks it up once the GPU has passed that
// Submit, and a writer thread converts it to 8-bit RGB and writes the PNG. The presenting thread
// never waits for the GPU or the disk. Off (no DIR) the swap chain holds no dumper: one pointer
// test per Present.
#include "macky/gpu/gpu_device.hpp"

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace macky::dxgi {

struct PresentDumpConfig {
    std::string dir;                     // empty = off
    uint64_t every = 0;                  // 0 = only `list`
    std::vector<uint64_t> list;          // sorted
    bool flash = false;                  // look at every Present, write the ones FlashDetector picks
    // Test hook, called on the writer thread after the PNG is written (or instead, if dir is empty).
    std::function<void(uint64_t present, uint32_t w, uint32_t h, const uint32_t* argb)> sink;

    bool Enabled() const { return !dir.empty() || sink; }
    bool Wants(uint64_t present) const;
    // From the environment (read once per call). Disabled when MACKY_DUMP_PRESENT_DIR is unset.
    static PresentDumpConfig FromEnv();
};

// Texels of `format` (rows of `pitch` bytes) -> 0xAARRGGBB, sRGB-encoded 8-bit as a PNG expects.
// UNORM and _sRGB formats are copied as stored (the bytes already are what the display gets);
// float formats are scRGB (linear, 1.0 = SDR white): clamped to [0, 1] and sRGB-encoded.
// false for formats without a conversion (compressed, depth, integer).
bool ConvertToArgb(gpu::GpuFormat format, const uint8_t* src, size_t pitch, uint32_t w, uint32_t h,
                   std::vector<uint32_t>* out);

// Tells a flash from ordinary play, on a grid of samples of each frame.
class FlashDetector {
public:
    // True when the frame is one colour (black excluded: loading screens) while the one before was not, or when its
    // mean colour is far from the one before. `why` gets the numbers.
    bool Check(const std::vector<uint32_t>& samples, std::string* why);

private:
    bool has_last_ = false, last_flat_ = false;
    float last_[3] = {};
};

class PresentDumper {
public:
    PresentDumper(gpu::GpuDevice& device, PresentDumpConfig config);
    ~PresentDumper();   // Flush()
    PresentDumper(const PresentDumper&) = delete;
    PresentDumper& operator=(const PresentDumper&) = delete;

    bool Wants(uint64_t present) const { return config_.flash || config_.Wants(present); }
    // Records the copy of level 0 / slice 0 of `tex` into `list` (outside a render pass). The
    // list's Submit timeline is taken at the next Poll (device.SubmittedValue()).
    void Capture(gpu::GpuCommandList* list, gpu::GpuTexture* tex, uint64_t present);
    // Hands every capture whose Submit the GPU has passed to the writer thread. Never waits.
    void Poll();
    // Waits for the GPU and the writer: every capture so far is on disk when it returns.
    void Flush();
    uint64_t Written() const;

private:
    struct Pending {
        uint64_t present = 0;
        gpu::GpuBuffer* staging = nullptr;
        gpu::GpuTimeline t = 0;       // 0 until the list carrying the copy is submitted
        gpu::GpuFormat format = gpu::GpuFormat::Invalid;
        uint32_t w = 0, h = 0, pitch = 0;
    };
    struct Job {
        uint64_t present = 0;
        gpu::GpuFormat format = gpu::GpuFormat::Invalid;
        uint32_t w = 0, h = 0, pitch = 0;
        std::vector<uint8_t> bytes;
    };
    void Hand(Pending& p);
    bool Flash(const Pending& p);
    void WriterLoop();

    gpu::GpuDevice& device_;
    PresentDumpConfig config_;
    std::deque<Pending> pending_;     // presenting thread only
    FlashDetector flash_;             // presenting thread only
    mutable std::mutex mu_;
    std::condition_variable cv_;
    std::deque<Job> jobs_;
    bool busy_ = false, stop_ = false;
    uint64_t written_ = 0;
    std::thread writer_;
};

} // namespace macky::dxgi
