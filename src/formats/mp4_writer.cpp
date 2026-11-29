#include "formats/mp4_writer.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#elif defined(__ANDROID__)
#include <SDL3/SDL_iostream.h>
#include <SDL3/SDL_log.h>
#include <dlfcn.h>
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaFormat.h>
#include <media/NdkMediaMuxer.h>

#include <cstring>

#include "base/file.h"
#endif

namespace gt3r {

void rgba_to_nv12(u32 width, u32 height, const u32* rgba, u8* nv12) {
    // BT.709 in 8.8 fixed point, limited range: Y = 16 + .1826 R + .6142 G + .0620 B,
    // Cb = 128 - .1006 R - .3386 G + .4392 B (each row's sum 0 in
    // fixed point, so greys have no colour), Cr = 128 + .4392 R - .3989 G - .0403 B.
    auto r_of = [](u32 c) { return int(c & 0xFF); };
    auto g_of = [](u32 c) { return int((c >> 8) & 0xFF); };
    auto b_of = [](u32 c) { return int((c >> 16) & 0xFF); };
    u8* y_plane = nv12;
    u8* uv = nv12 + size_t(width) * height;
    for (u32 y = 0; y < height; ++y) {
        const u32* row = rgba + size_t(y) * width;
        u8* out = y_plane + size_t(y) * width;
        for (u32 x = 0; x < width; ++x) {
            const u32 c = row[x];
            out[x] = u8((47 * r_of(c) + 157 * g_of(c) + 16 * b_of(c) + 128 + (16 << 8)) >> 8);
        }
    }
    for (u32 y = 0; y < height; y += 2) {
        const u32* r0 = rgba + size_t(y) * width;
        const u32* r1 = rgba + size_t(std::min(y + 1, height - 1)) * width;
        u8* out = uv + size_t(y / 2) * width;
        for (u32 x = 0; x < width; x += 2) {
            const u32 x1 = std::min(x + 1, width - 1);
            const u32 p[4] = {r0[x], r0[x1], r1[x], r1[x1]};
            int r = 0, g = 0, b = 0;
            for (u32 c : p) r += r_of(c), g += g_of(c), b += b_of(c);
            // (the sums are 4x: the 8.8 coefficients' shift is 10)
            const int cb = (-26 * r - 86 * g + 112 * b + 512) >> 10;
            const int cr = (112 * r - 102 * g - 10 * b + 512) >> 10;
            out[x] = u8(std::clamp(128 + cb, 16, 240));
            out[x + 1] = u8(std::clamp(128 + cr, 16, 240));
        }
    }
}

u32 mp4_bitrate(u32 width, u32 height, double fps) {
    const double bits = 0.25 * double(width) * double(height) * std::max(1.0, fps);
    return u32(std::clamp(bits, 4e6, 150e6));
}

#if defined(_WIN32)

namespace {

template <class T>
void release(T*& p) {
    if (p) p->Release(), p = nullptr;
}

std::string hr_text(const char* what, HRESULT hr) {
    char b[96];
    std::snprintf(b, sizeof b, "%s failed (0x%08lx)", what, static_cast<unsigned long>(hr));
    return b;
}

std::wstring wide(const std::string& s) {
    std::string p = s;
    std::replace(p.begin(), p.end(), '/', '\\');
    const int n = MultiByteToWideChar(CP_UTF8, 0, p.c_str(), -1, nullptr, 0);
    std::wstring w(size_t(std::max(n, 1)), L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, p.c_str(), -1, w.data(), n);
    w.resize(w.size() - 1); // (the terminator)
    return w;
}

// The video type both ends share: its size, rate, shape and colour.
HRESULT video_type(IMFMediaType* t, const GUID& subtype, u32 w, u32 h, double fps) {
    HRESULT hr = t->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    if (SUCCEEDED(hr)) hr = t->SetGUID(MF_MT_SUBTYPE, subtype);
    if (SUCCEEDED(hr)) hr = t->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    if (SUCCEEDED(hr)) hr = MFSetAttributeSize(t, MF_MT_FRAME_SIZE, w, h);
    const bool whole = std::fabs(fps - std::round(fps)) < 1e-6;
    if (SUCCEEDED(hr))
        hr = MFSetAttributeRatio(t, MF_MT_FRAME_RATE, whole ? UINT32(std::lround(fps)) : UINT32(std::llround(fps * 1000)),
                                 whole ? 1 : 1000);
    if (SUCCEEDED(hr)) hr = MFSetAttributeRatio(t, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    if (SUCCEEDED(hr)) hr = t->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
    if (SUCCEEDED(hr)) hr = t->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
    if (SUCCEEDED(hr)) hr = t->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
    if (SUCCEEDED(hr)) hr = t->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709);
    return hr;
}

} // namespace

struct Mp4Writer::Encoder {
    bool com = false, mf = false;
    IMFSinkWriter* writer = nullptr;
    DWORD stream = 0;
    u32 w = 0, h = 0;
    double fps = 60;

    bool open(const std::string& path, u32 width, u32 height, double rate, u32 bitrate, std::string& err) {
        w = width, h = height, fps = rate;
        HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        com = SUCCEEDED(hr);
        hr = MFStartup(MF_VERSION, MFSTARTUP_LITE);
        if (FAILED(hr)) return err = hr_text("MFStartup", hr), false;
        mf = true;
        IMFAttributes* attrs = nullptr;
        IMFMediaType *out = nullptr, *in = nullptr;
        hr = MFCreateAttributes(&attrs, 3);
        if (SUCCEEDED(hr)) hr = attrs->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
        if (SUCCEEDED(hr)) hr = attrs->SetGUID(MF_TRANSCODE_CONTAINERTYPE, MFTranscodeContainerType_MPEG4);
        if (SUCCEEDED(hr)) hr = attrs->SetUINT32(MF_SINK_WRITER_DISABLE_THROTTLING, TRUE);
        const char* step = "MFCreateAttributes";
        if (SUCCEEDED(hr)) {
            step = "MFCreateSinkWriterFromURL";
            hr = MFCreateSinkWriterFromURL(wide(path).c_str(), nullptr, attrs, &writer);
        }
        if (SUCCEEDED(hr)) {
            step = "the H.264 type";
            hr = MFCreateMediaType(&out);
            if (SUCCEEDED(hr)) hr = video_type(out, MFVideoFormat_H264, w, h, fps);
            if (SUCCEEDED(hr)) hr = out->SetUINT32(MF_MT_AVG_BITRATE, bitrate);
            if (SUCCEEDED(hr)) hr = out->SetUINT32(MF_MT_MPEG2_PROFILE, 100); // eAVEncH264VProfile_High
        }
        if (SUCCEEDED(hr)) step = "AddStream", hr = writer->AddStream(out, &stream);
        if (SUCCEEDED(hr)) {
            step = "the NV12 type";
            hr = MFCreateMediaType(&in);
            if (SUCCEEDED(hr)) hr = video_type(in, MFVideoFormat_NV12, w, h, fps);
            if (SUCCEEDED(hr)) hr = in->SetUINT32(MF_MT_DEFAULT_STRIDE, w);
        }
        if (SUCCEEDED(hr)) step = "SetInputMediaType", hr = writer->SetInputMediaType(stream, in, nullptr);
        if (SUCCEEDED(hr)) step = "BeginWriting", hr = writer->BeginWriting();
        release(attrs), release(out), release(in);
        if (FAILED(hr)) {
            err = hr_text(step, hr);
            release(writer);
            return false;
        }
        return true;
    }

    std::string write(const std::vector<u8>& nv12, u32 index) {
        IMFMediaBuffer* buf = nullptr;
        IMFSample* sample = nullptr;
        const DWORD size = DWORD(nv12.size());
        HRESULT hr = MFCreateMemoryBuffer(size, &buf);
        BYTE* p = nullptr;
        if (SUCCEEDED(hr)) hr = buf->Lock(&p, nullptr, nullptr);
        if (SUCCEEDED(hr)) {
            std::copy(nv12.begin(), nv12.end(), p);
            buf->Unlock();
            hr = buf->SetCurrentLength(size);
        }
        if (SUCCEEDED(hr)) hr = MFCreateSample(&sample);
        if (SUCCEEDED(hr)) hr = sample->AddBuffer(buf);
        // The times in 100 ns units, each from the frame's number (no drift at 1/60 s).
        const LONGLONG t0 = std::llround(double(index) * 1e7 / fps), t1 = std::llround(double(index + 1) * 1e7 / fps);
        if (SUCCEEDED(hr)) hr = sample->SetSampleTime(t0);
        if (SUCCEEDED(hr)) hr = sample->SetSampleDuration(t1 - t0);
        if (SUCCEEDED(hr)) hr = writer->WriteSample(stream, sample);
        release(sample), release(buf);
        return SUCCEEDED(hr) ? std::string() : hr_text("WriteSample", hr);
    }

    std::string close() {
        std::string err;
        if (writer) {
            const HRESULT hr = writer->Finalize();
            if (FAILED(hr)) err = hr_text("Finalize", hr);
        }
        release(writer);
        if (mf) MFShutdown(), mf = false;
        if (com) CoUninitialize(), com = false;
        return err;
    }
};

bool Mp4Writer::available() { return true; }

#elif defined(__ANDROID__)

// Android: the NDK's MediaCodec (the phone's own H.264 encoder, or HEVC where H.264 will not take
// the size, as 4K on some phones) fed NV12 byte buffers, and MediaMuxer writing the .mp4 to a file
// descriptor: a path's own, or a picked document folder's (SDL opens content:// URIs read-write).
struct Mp4Writer::Encoder {
    SDL_IOStream* io = nullptr;
    AMediaCodec* codec = nullptr;
    AMediaMuxer* muxer = nullptr;
    ssize_t track = -1;
    bool muxing = false;
    u32 w = 0, h = 0;
    double fps = 60;
    int32_t stride = 0, slice = 0; // the encoder's input layout (API 28 tells it; else tight)

    static constexpr int64_t kWaitUs = 10'000;
    static constexpr int32_t kNv12 = 21; // COLOR_FormatYUV420SemiPlanar

    bool configure(const char* mime, u32 bitrate) {
        codec = AMediaCodec_createEncoderByType(mime);
        if (!codec) return false;
        AMediaFormat* f = AMediaFormat_new();
        AMediaFormat_setString(f, AMEDIAFORMAT_KEY_MIME, mime);
        AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_WIDTH, int32_t(w));
        AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_HEIGHT, int32_t(h));
        AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_COLOR_FORMAT, kNv12);
        AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_BIT_RATE, int32_t(bitrate));
        AMediaFormat_setFloat(f, AMEDIAFORMAT_KEY_FRAME_RATE, float(fps));
        AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_I_FRAME_INTERVAL, 1);
        AMediaFormat_setInt32(f, "bitrate-mode", 1);  // BITRATE_MODE_VBR
        AMediaFormat_setInt32(f, "color-standard", 1); // BT.709
        AMediaFormat_setInt32(f, "color-range", 2);    // limited
        AMediaFormat_setInt32(f, "color-transfer", 3); // SDR video
        const media_status_t st = AMediaCodec_configure(codec, f, nullptr, nullptr, AMEDIACODEC_CONFIGURE_FLAG_ENCODE);
        AMediaFormat_delete(f);
        if (st != AMEDIA_OK || AMediaCodec_start(codec) != AMEDIA_OK) {
            AMediaCodec_delete(codec);
            codec = nullptr;
            return false;
        }
        SDL_Log("Video export: %s encoder, %ux%u at %.0f Mbit/s", mime, w, h, double(bitrate) / 1e6);
        return true;
    }

    // The input layout, from AMediaCodec_getInputFormat (API 28: looked up, the app runs from 24).
    void input_layout() {
        stride = int32_t(w), slice = int32_t(h);
        using GetFormat = AMediaFormat* (*)(AMediaCodec*);
        auto get = reinterpret_cast<GetFormat>(dlsym(RTLD_DEFAULT, "AMediaCodec_getInputFormat"));
        if (!get) return;
        if (AMediaFormat* f = get(codec)) {
            int32_t v = 0;
            if (AMediaFormat_getInt32(f, "stride", &v) && v >= int32_t(w)) stride = v;
            if (AMediaFormat_getInt32(f, "slice-height", &v) && v >= int32_t(h)) slice = v;
            AMediaFormat_delete(f);
        }
    }

    bool open(const std::string& path, u32 width, u32 height, double rate, u32 bitrate, std::string& err) {
        w = width, h = height, fps = rate;
        io = host_open_read_write(path);
        if (!io) return err = "the file could not be made", false;
        const int fd = int(SDL_GetNumberProperty(SDL_GetIOProperties(io), SDL_PROP_IOSTREAM_FILE_DESCRIPTOR_NUMBER, -1));
        if (fd < 0) return err = "no file descriptor", false;
        muxer = AMediaMuxer_new(fd, AMEDIAMUXER_OUTPUT_FORMAT_MPEG_4);
        if (!muxer) return err = "AMediaMuxer_new failed", false;
        for (const char* mime : {"video/avc", "video/hevc"})
            for (u32 b : {bitrate, bitrate / 2, bitrate / 4})
                if (configure(mime, b)) {
                    input_layout();
                    return true;
                }
        err = "no encoder takes this size";
        return false;
    }

    // Takes what the encoder has made (to the end of the stream with `eos`).
    std::string drain(bool eos) {
        for (int waits = 0;;) {
            AMediaCodecBufferInfo info{};
            const ssize_t i = AMediaCodec_dequeueOutputBuffer(codec, &info, eos ? kWaitUs * 10 : 0);
            if (i == AMEDIACODEC_INFO_TRY_AGAIN_LATER) {
                if (!eos) return {};
                if (++waits > 300) return "the encoder did not finish"; // (30 s)
                continue; // (until the end of the stream comes out)
            }
            if (i == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
                AMediaFormat* f = AMediaCodec_getOutputFormat(codec);
                track = AMediaMuxer_addTrack(muxer, f);
                AMediaFormat_delete(f);
                if (track < 0 || AMediaMuxer_start(muxer) != AMEDIA_OK) return "the muxer would not start";
                muxing = true;
                continue;
            }
            if (i < 0) continue; // (output buffers changed: nothing to do with the NDK's)
            size_t size = 0;
            u8* data = AMediaCodec_getOutputBuffer(codec, size_t(i), &size);
            const bool config = info.flags & AMEDIACODEC_BUFFER_FLAG_CODEC_CONFIG;
            if (data && info.size > 0 && !config && muxing)
                AMediaMuxer_writeSampleData(muxer, size_t(track), data + info.offset, &info);
            AMediaCodec_releaseOutputBuffer(codec, size_t(i), false);
            if (info.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) return {};
        }
    }

    int64_t time_us(u32 index) const { return std::llround(double(index) * 1e6 / fps); }

    // An input buffer, taking the encoder's output while it waits for one.
    ssize_t input(std::string& err) {
        for (int tries = 0; tries < 1000; ++tries) {
            const ssize_t i = AMediaCodec_dequeueInputBuffer(codec, kWaitUs);
            if (i >= 0) return i;
            if (!(err = drain(false)).empty()) return -1;
        }
        err = "the encoder stopped taking frames";
        return -1;
    }

    std::string write(const std::vector<u8>& nv12, u32 index) {
        std::string err;
        const ssize_t i = input(err);
        if (i < 0) return err;
        size_t cap = 0;
        u8* buf = AMediaCodec_getInputBuffer(codec, size_t(i), &cap);
        const size_t need = size_t(stride) * size_t(slice) + size_t(stride) * (h / 2);
        if (!buf || cap < need) {
            // (a layout it did not report: tight, if that fits)
            stride = int32_t(w), slice = int32_t(h);
            if (!buf || cap < nv12.size()) return "the encoder's buffer is too small";
        }
        const u8* y = nv12.data();
        const u8* uv = nv12.data() + size_t(w) * h;
        for (u32 r = 0; r < h; ++r) std::memcpy(buf + size_t(r) * size_t(stride), y + size_t(r) * w, w);
        u8* out_uv = buf + size_t(stride) * size_t(slice);
        for (u32 r = 0; r < h / 2; ++r) std::memcpy(out_uv + size_t(r) * size_t(stride), uv + size_t(r) * w, w);
        const size_t used = size_t(stride) * size_t(slice) + size_t(stride) * (h / 2);
        if (AMediaCodec_queueInputBuffer(codec, size_t(i), 0, used, uint64_t(time_us(index)), 0) != AMEDIA_OK)
            return "queueInputBuffer failed";
        return drain(false);
    }

    std::string close() {
        std::string err;
        if (codec) {
            const ssize_t i = input(err);
            if (i >= 0) {
                AMediaCodec_queueInputBuffer(codec, size_t(i), 0, 0, 0, AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM);
                err = drain(true);
            }
            AMediaCodec_stop(codec);
            AMediaCodec_delete(codec);
            codec = nullptr;
        }
        if (muxer) {
            if (muxing && AMediaMuxer_stop(muxer) != AMEDIA_OK && err.empty()) err = "the muxer would not finish";
            AMediaMuxer_delete(muxer);
            muxer = nullptr;
        }
        if (io) SDL_CloseIO(io), io = nullptr;
        return err;
    }
};

bool Mp4Writer::available() { return true; }

#else

struct Mp4Writer::Encoder {
    bool open(const std::string&, u32, u32, double, u32, std::string& err) {
        err = "MP4 recording is only on Windows and Android for now";
        return false;
    }
    std::string write(const std::vector<u8>&, u32) { return "no encoder"; }
    std::string close() { return {}; }
};

bool Mp4Writer::available() { return false; }

#endif

Mp4Writer::~Mp4Writer() { finish(); }

bool Mp4Writer::start(const std::string& path, u32 width, u32 height, double fps, u32 bitrate) {
    finish();
    path_ = path, w_ = width & ~1u, h_ = height & ~1u, fps_ = fps > 0 ? fps : 60, bitrate_ = bitrate;
    {
        std::lock_guard lock(m_);
        queue_.clear();
        stop_ = failed_ = ready_ = started_ = false;
        error_.clear();
        written_ = 0;
    }
    if (w_ == 0 || h_ == 0) {
        error_ = "no size";
        return false;
    }
    thread_ = std::thread([this] { run(); });
    std::unique_lock lock(m_);
    cv_.wait(lock, [&] { return ready_; });
    if (!started_) {
        lock.unlock();
        thread_.join();
        return false;
    }
    return true;
}

bool Mp4Writer::push(u32 width, u32 height, std::vector<u32> rgba) {
    std::unique_lock lock(m_);
    if (!thread_.joinable() || failed_ || stop_ || !started_) return false;
    if (width != w_ || height != h_ || rgba.size() < size_t(w_) * h_) {
        failed_ = true, error_ = "a frame of another size";
        cv_.notify_all();
        return false;
    }
    cv_.wait(lock, [&] { return queue_.size() < kQueue || failed_; });
    if (failed_) return false;
    queue_.push_back(std::move(rgba));
    cv_.notify_all();
    return true;
}

void Mp4Writer::finish() {
    {
        std::lock_guard lock(m_);
        stop_ = true;
    }
    cv_.notify_all();
    if (thread_.joinable()) thread_.join();
}

u32 Mp4Writer::frames_written() const {
    std::lock_guard lock(m_);
    return written_;
}

bool Mp4Writer::error() const {
    std::lock_guard lock(m_);
    return failed_;
}

std::string Mp4Writer::error_text() const {
    std::lock_guard lock(m_);
    return error_;
}

void Mp4Writer::run() {
    auto enc = std::make_unique<Encoder>();
    std::string err;
    const bool ok = enc->open(path_, w_, h_, fps_, bitrate_, err);
    {
        std::lock_guard lock(m_);
        ready_ = true, started_ = ok;
        if (!ok) failed_ = true, error_ = err;
    }
    cv_.notify_all();
    if (!ok) {
        enc->close();
        return;
    }
    std::vector<u8> nv12(size_t(w_) * h_ * 3 / 2);
    u32 index = 0;
    for (;;) {
        std::vector<u32> frame;
        {
            std::unique_lock lock(m_);
            cv_.wait(lock, [&] { return stop_ || !queue_.empty(); });
            if (queue_.empty()) break; // (stopping, and nothing left)
            frame = std::move(queue_.front());
            queue_.pop_front();
        }
        cv_.notify_all(); // (room in the queue)
        rgba_to_nv12(w_, h_, frame.data(), nv12.data());
        const std::string e = enc->write(nv12, index);
        std::lock_guard lock(m_);
        if (!e.empty()) {
            failed_ = true, error_ = e;
            queue_.clear();
            cv_.notify_all();
            break;
        }
        ++index, ++written_;
    }
    const std::string e = enc->close();
    if (!e.empty()) {
        std::lock_guard lock(m_);
        if (error_.empty()) failed_ = true, error_ = e;
    }
}

} // namespace gt3r
