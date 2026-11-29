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

#else

struct Mp4Writer::Encoder {
    bool open(const std::string&, u32, u32, double, u32, std::string& err) {
        err = "MP4 recording is only on Windows for now";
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
