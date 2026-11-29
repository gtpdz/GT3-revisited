#pragma once

// The video export's MP4 (ours, app/screen_race_export.cpp): frames encoded to H.264 in an .mp4
// while the next ones render. Windows: Media Foundation's sink writer (its H.264 encoder, the
// GPU's own where there is one, MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS), fed NV12 frames we
// convert from RGBA (rgba_to_nv12: BT.709, limited range, each 2 x 2 block's colour averaged).
// Android: the NDK's MediaCodec (H.264, or HEVC where H.264 will not take the size) and
// MediaMuxer, into a path or a picked document folder. Elsewhere available() is false and the
// export writes PNG frames (formats/png_stream.h).
//
// As PngStreamWriter does: a writer thread converts and encodes while the caller renders;
// push() waits only when kQueue frames are already waiting. start() waits for the encoder to be
// set up and says whether it was. finish() (also on destruction) writes what is queued and
// closes the file, so a stopped export is still a playable video of the frames before.

#include "base/bytes.h"

#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace gt3r {

// RGBA8 (alpha ignored) to NV12 (a Y plane of width x height, then interleaved Cb Cr at half
// width and height), BT.709 limited range (Y 16..235, Cb Cr 16..240). Width and height even.
void rgba_to_nv12(u32 width, u32 height, const u32* rgba, u8* nv12);

// The bitrate the export asks for: about a quarter of a bit a pixel, 4 to 150 Mbit/s.
u32 mp4_bitrate(u32 width, u32 height, double fps);

class Mp4Writer {
public:
    static constexpr size_t kQueue = 3; // frames waiting at most
    static bool available();

    // Starts an .mp4 at `path` (replaced if there), `width` x `height` (even) at `fps`. False
    // (and nothing started) when it cannot; error_text() says why.
    bool start(const std::string& path, u32 width, u32 height, double fps, u32 bitrate);
    // Queues one frame (RGBA8, the size start() was given); waits while the queue is full. False
    // once stopped.
    bool push(u32 width, u32 height, std::vector<u32> rgba);
    void finish();
    ~Mp4Writer();

    u32 frames_written() const;
    bool error() const;
    std::string error_text() const;
    const std::string& path() const { return path_; }

    struct Encoder; // (the platform's)

private:
    void run();

    std::string path_;
    u32 w_ = 0, h_ = 0, bitrate_ = 0;
    double fps_ = 60;
    mutable std::mutex m_;
    std::condition_variable cv_;
    std::deque<std::vector<u32>> queue_;
    bool stop_ = false, failed_ = false, ready_ = false, started_ = false;
    std::string error_;
    u32 written_ = 0;
    std::thread thread_;
};

} // namespace gt3r
