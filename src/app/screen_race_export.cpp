// Video export (ours): from a replay's Select list, first a setup menu with the replay paused
// (frame rate 30 / 60, size 360p to 4K, aspect 4:3 / 16:9, shutter angle 0 to 180 degrees,
// Record; the choices kept in [video_export]), then the replay played again from its start, a
// frame every tick (60 fps) or two (30), each frame built the way photo mode builds a photo
// (screen_race_photo.cpp): kExportSamples renders, one an app frame, each at its own time while
// the shutter is open (the angle's share of the frame) and nudged by its own fraction of a pixel,
// into View3D's running mean (DrawOptions::accumulate), at the video's own size (its fixed size).
// Vsync and the frame limit are off meanwhile (App::set_unpaced), so the renders go as fast as
// the GPU draws them. The cars come from
// race::PhotoHistory as photo mode's do; the replay's camera is placed between the last two
// frames' placements (race::photo_view_between), except across a cut (photo_camera_cut). The
// replay waits while a frame is built, then steps its ticks, its camera director, smoke and timers
// with it at exactly the frame's ticks (update() runs at that dt), so an export never depends on how fast
// it renders.
//
// Each finished frame is read back (View3D::read_picture) and handed to a PngStreamWriter: PNG
// pictures one after another in segment files under videos/gt3r-<date>-<time>/ in the save
// folder, which ffmpeg reads as they are (README.txt there has the command). The screen shows the
// frame building (the preview), with a panel: progress, frames, time remaining, and Circle (or
// Start) to cancel, which keeps the frames written. The HUD is not drawn and the car sounds are
// silent meanwhile; the wheels' spin blur is off and the dynamic resolution holds its scale.
// (Race screen code map: docs/dev/RACE.md.)

#include "app/screen_race_impl.h"
#include "base/file.h"

namespace gt3r::race_screen {

namespace {

std::string clock_text(double seconds) {
    const long s = long(std::max(0.0, seconds) + 0.5);
    char b[32];
    if (s >= 3600) std::snprintf(b, sizeof b, "%ld:%02ld:%02ld", s / 3600, s / 60 % 60, s % 60);
    else std::snprintf(b, sizeof b, "%ld:%02ld", s / 60, s % 60);
    return b;
}

constexpr int kExportHeights[] = {360, 720, 1080, 2160};
constexpr int kShutterStep = 15; // degrees

const char* size_name(int height) {
    switch (height) {
    case 360: return "360p";
    case 720: return "720p";
    case 1080: return "1080p";
    default: return "4K";
    }
}

// The setup menu's panel (render_export_setup, export_setup_pointer): its rows kRowStep apart.
constexpr float kSetupW = 300, kRowStep = 18, kRowTop = 30, kValueX = 110;
constexpr int kSetupRows = 6; // (RaceScreen::kExportSetupRows)
float setup_top(float H) { return std::max(10.0f, H / 2 - (kRowTop + kRowStep * kSetupRows + 34) / 2); }

} // namespace

int RaceScreen::ExportSettings::width() const {
    const int w = int(std::lround(double(height) * (wide ? 16.0 : 4.0) / (wide ? 9.0 : 3.0)));
    return (w + 1) & ~1;
}

void RaceScreen::open_export_setup(App& app) {
    if (!photo_allowed()) return;
#if GT3R_XR
    if (vr_stereo(app, false)) {
        toast("Video export is not available in VR");
        return;
    }
#endif
    if (!export_settings_loaded_) { // the last choices ([video_export])
        export_settings_loaded_ = true;
        const IniDocument& c = app.config();
        auto num = [&](const char* key, int def) {
            const auto v = c.get("video_export", key);
            return v ? std::atoi(v->c_str()) : def;
        };
        ExportSettings& s = export_settings_;
        s.fps = num("fps", 60) == 30 ? 30 : 60;
        s.height = num("height", 1080);
        if (std::find(std::begin(kExportHeights), std::end(kExportHeights), s.height) == std::end(kExportHeights)) s.height = 1080;
        s.wide = c.get("video_export", "aspect").value_or("16:9") != "4:3";
        s.shutter = std::clamp(num("shutter", 180) / kShutterStep * kShutterStep, 0, 180);
    }
    close_photo();
    export_setup_ = 4; // (on Record)
    if (view_) view_->reset_accumulation();
}

void RaceScreen::step_export_setting(App& app, int row, int dir) {
    ExportSettings& s = export_settings_;
    if (row == 0) s.fps = s.fps == 30 ? 60 : 30;
    else if (row == 1) {
        int i = int(std::find(std::begin(kExportHeights), std::end(kExportHeights), s.height) - std::begin(kExportHeights));
        i = std::clamp(i + dir, 0, int(std::size(kExportHeights)) - 1);
        s.height = kExportHeights[i];
    } else if (row == 2) s.wide = !s.wide;
    else if (row == 3) s.shutter = std::clamp(s.shutter + dir * kShutterStep, 0, 180);
    else return;
    IniDocument& c = app.config();
    c.set("video_export", "fps", std::to_string(s.fps));
    c.set("video_export", "height", std::to_string(s.height));
    c.set("video_export", "aspect", s.wide ? "16:9" : "4:3");
    c.set("video_export", "shutter", std::to_string(s.shutter));
    app.save_config();
}

// Taps (touch) and clicks: a row's left half steps its value down, its right half up; Record
// records, Back goes back to Select's list. A hover moves the cursor.
bool RaceScreen::export_setup_pointer(App& app) {
    using K = PointerInput::Action::Kind;
    const float W = app.ui().width(), H = app.ui().height();
    const float x = W / 2 - kSetupW / 2, y = setup_top(H);
    for (const PointerInput::Action& a : menu_pointer_.take()) {
        if (a.kind == K::Back) {
            export_setup_.reset();
            return true;
        }
        if (a.kind != K::Hover && a.kind != K::Click) continue;
        if (a.x < x || a.x >= x + kSetupW) continue;
        const int row = int(std::floor((a.y - (y + kRowTop - 3)) / kRowStep));
        if (row < 0 || row >= kExportSetupRows) continue;
        export_setup_ = row;
        if (a.kind != K::Click) continue;
        if (row == 4) {
            start_video_export(app);
            return true;
        }
        if (row == 5) {
            export_setup_.reset();
            return true;
        }
        step_export_setting(app, row, a.x < x + kValueX + (kSetupW - kValueX) / 2 ? -1 : 1);
    }
    return false;
}

void RaceScreen::update_export_setup(App& app) {
    if (export_setup_pointer(app) || !export_setup_) return;
    const MenuInput& m = app.menu();
    int& row = *export_setup_;
    if (m.pressed(PadButton::Circle) || m.pressed(PadButton::Triangle) || m.pressed(PadButton::Select)) {
        export_setup_.reset(); // (back to Select's list)
        return;
    }
    if (const int v = m.vertical()) row = (row + (v > 0 ? 1 : -1) + kExportSetupRows) % kExportSetupRows;
    if (const int h = m.horizontal()) step_export_setting(app, row, h > 0 ? 1 : -1);
    if (m.pressed(PadButton::Cross) || m.pressed(PadButton::Start)) {
        if (row == 5) export_setup_.reset();
        else if (row < 4) step_export_setting(app, row, 1);
        else start_video_export(app);
    }
}

void RaceScreen::render_export_setup(Ui& ui) {
    const float W = ui.width(), H = ui.height();
    const ExportSettings& s = export_settings_;
    const float x = W / 2 - kSetupW / 2, y = setup_top(H);
    const float ph = kRowTop + kRowStep * kExportSetupRows + 34;
    ui.fill(x, y, kSetupW, ph, Color{0, 0, 0, 190});
    ui.text(x + 10, y + 8, "VIDEO EXPORT", colors::kAccent);
    char fps[16], size[32], shutter[16];
    std::snprintf(fps, sizeof fps, "%d fps", s.fps);
    std::snprintf(size, sizeof size, "%s  (%d x %d)", size_name(s.height), s.width(), s.height);
    std::snprintf(shutter, sizeof shutter, "%d deg", s.shutter);
    const std::string values[] = {fps, size, s.wide ? "16:9" : "4:3", shutter};
    static constexpr const char* kNames[] = {"Frame rate", "Size", "Aspect", "Shutter angle", "Record", "Back"};
    const int sel = export_setup_.value_or(0);
    for (int i = 0; i < kExportSetupRows; ++i) {
        const float ry = y + kRowTop + float(i) * kRowStep;
        if (i == sel) ui.fill(x + 4, ry - 3, kSetupW - 8, 15, colors::kHighlight);
        if (i < 4) {
            ui.text(x + 10, ry, kNames[i], colors::kText);
            ui.text(x + kValueX, ry, "< " + values[i] + " >", colors::kText);
        } else {
            const char* t = i == 4 ? "RECORD" : "Back";
            ui.text(x + kSetupW / 2 - Ui::text_width(t) / 2, ry, t, i == 4 ? colors::kAccent : colors::kText);
        }
    }
    // What it will make: the frames, and the video's length.
    const double tick_hz = 1.0 / step_.step();
    const int k = std::max(1, int(std::lround(tick_hz / s.fps)));
    const u32 frames = (replay_.ticks() + u32(k) - 1) / u32(k);
    char info[96];
    std::snprintf(info, sizeof info, "%u frames, %s of video", frames, clock_text(double(frames) * k / tick_hz).c_str());
    ui.text(x + 10, y + ph - 30, info, colors::kText);
    const char* help = "Cross choose   Circle back";
    ui.text(x + 10, y + ph - 16, help, colors::kText);
}

void RaceScreen::start_video_export(App& app) {
    if (!photo_allowed()) return;
    export_setup_.reset();
    close_photo();
    pause_more_ = replay_opts_open_ = false;
    music_.stop(app.audio());
    start_playback(Replay(replay_)); // (from the replay's start)
    if (!replaying_) return;
    paused_ = false;
    auto e = std::make_unique<VideoExport>();
    SDL_Time now = 0;
    SDL_DateTime t{};
    char name[48] = "gt3r-video";
    if (SDL_GetCurrentTime(&now) && SDL_TimeToDateTime(now, &t, true))
        std::snprintf(name, sizeof name, "gt3r-video-%04d%02d%02d-%02d%02d%02d", t.year, t.month, t.day, t.hour, t.minute,
                      t.second);
    e->dir = app.data_dir() + "videos/" + name;
    if (!e->writer.start(e->dir)) {
        toast("Could not make the video folder");
        return;
    }
    const ExportSettings& s = export_settings_;
    const double tick_hz = 1.0 / step_.step();
    e->ticks_per_frame = std::max(1, int(std::lround(tick_hz / s.fps)));
    e->fps = tick_hz / e->ticks_per_frame;
    e->total = (replay_.ticks() + u32(e->ticks_per_frame) - 1) / u32(e->ticks_per_frame);
    e->shutter_deg = s.shutter;
    e->shutter_ticks = float(s.shutter) / 360.0f * float(e->ticks_per_frame);
    e->width = s.width(), e->height = s.height;
    e->start_ns = SDL_GetTicksNS();
    e->prev = camera_.pose();
    silence(app);
    step_.reset();
    if (view_) view_->reset_accumulation();
    app.hold_render_scale(true);
    app.set_unpaced(true); // (no vsync or frame limit: the renders as fast as they draw)
    export_ = std::move(e);
    LOG_INFO("Video export: %u frames at %.3f fps, %d x %d, %d degree shutter, into %s", export_->total, export_->fps,
             export_->width, export_->height, export_->shutter_deg, export_->dir.c_str());
}

void RaceScreen::finish_video_export(App& app, bool cancelled) {
    if (!export_) return;
    VideoExport& e = *export_;
    e.writer.finish();
    const u32 n = e.writer.frames_written();
    // How to make a video of it (ffmpeg reads the segments one after another, as they are).
    std::string files;
    for (u32 i = 0; i < e.writer.files(); ++i) files += (i ? "|" : "") + PngStreamWriter::segment_name(i);
    char text[1024];
    std::snprintf(text, sizeof text,
                  "GT3 Revisited video export\n"
                  "%u frames at %.3f fps (%d replay tick%s each), %d x %d, %d renders each, %d degree shutter.\n"
                  "frames-NNN.pngs: PNG pictures one after another, %u in each file.\n\n"
                  "A video with ffmpeg:\n"
                  "ffmpeg -framerate %.3f -f image2pipe -c:v png -i \"concat:%s\" -c:v libx264 -pix_fmt yuv420p -crf 16 "
                  "video.mp4\n",
                  n, e.fps, e.ticks_per_frame, e.ticks_per_frame == 1 ? "" : "s", e.width, e.height, kExportSamples,
                  e.shutter_deg, 600u, e.fps, files.c_str());
    write_host_file(e.dir + "/README.txt", ByteSpan(reinterpret_cast<const u8*>(text), std::strlen(text)));
    const bool failed = e.writer.error() || e.failed;
    LOG_INFO("Video export: %s, %u frames in %s", failed ? "failed" : cancelled ? "cancelled" : "done", n, e.dir.c_str());
    char msg[96];
    std::snprintf(msg, sizeof msg, "%s: %u frames saved", failed ? "Video export failed" : cancelled ? "Video export cancelled" : "Video exported", n);
    toast(msg);
    export_.reset();
    app.hold_render_scale(false);
    app.set_unpaced(false);
    if (view_) view_->reset_accumulation();
    step_.reset();
}

bool RaceScreen::update_export(App& app) {
    const MenuInput& m = app.menu();
    if (export_->failed) {
        finish_video_export(app, false);
        return false;
    }
    if (export_->advance && player_.done()) { // the last frame is written: done (the replay's end follows)
        finish_video_export(app, false);
        return false;
    }
    if (m.pressed(PadButton::Circle) || m.pressed(PadButton::Start) || paused_ || !replaying_) {
        finish_video_export(app, true);
        return false;
    }
    if (!export_->advance) return false; // (the frame is still being built)
    export_->advance = false;
    export_->prev = camera_.pose(); // (the last frame's placement: the next renders start from it)
    if (view_) view_->reset_accumulation();
    step_.reset(); // (update() then steps exactly the frame's ticks)
    return true;
}

RaceScreen::PhotoRender RaceScreen::export_render() {
    using A = render::DrawOptions::Accumulate;
    if (!export_ || !view_) return {};
    const int n = view_->accumulated();
    if (n >= kExportSamples) return {A::Show, {}};
    return {A::Add, race::photo_sample(n, kExportSamples, {-export_->shutter_ticks, 0})};
}

void RaceScreen::begin_export_render(const race::PhotoSample& sample) {
    VideoExport& e = *export_;
    const float t = sample.t;
    e.state = render_state_, e.pose = camera_.pose();
    photo_time_ = t;
    alpha_at_ = std::clamp(t + 1.0f, 0.0f, 1.0f);
    render_state_ = photo_car_at(0, t);
    // The camera between the last frame's placement (ticks_per_frame ticks back) and this one's (at
    // 0), unless it cut.
    if (!race::photo_camera_cut(e.prev.eye, e.prev.view, e.pose.eye, e.pose.view)) {
        const float f = std::clamp(1.0f + t / float(e.ticks_per_frame), 0.0f, 1.0f);
        const race::PhotoView v = race::photo_view_between(e.prev.eye, e.prev.view, e.pose.eye, e.pose.view, f);
        camera_.set_pose({v.eye, v.view, e.prev.fovy + (e.pose.fovy - e.prev.fovy) * f});
    }
}

void RaceScreen::end_export_render() {
    VideoExport& e = *export_;
    camera_.set_pose(e.pose);
    render_state_ = e.state;
    photo_time_.reset(), alpha_at_.reset();
    if (view_ && view_->accumulated() >= kExportSamples && !e.advance) { // the frame is built: to the writer
        std::vector<u32> px;
        int w = 0, h = 0;
        if (!view_->read_picture(px, w, h) || !e.writer.push(u32(w), u32(h), std::move(px))) {
            e.failed = true;
            return; // (update_export ends it: advance stays off, so finish from here)
        }
        ++e.done;
        e.advance = true;
    }
}

void RaceScreen::render_export(Ui& ui) {
    const VideoExport& e = *export_;
    const float W = ui.width(), H = ui.height();
    const float pw = std::min(360.0f, W - 40), ph = 74, x = W / 2 - pw / 2, y = H - ph - 16;
    ui.fill(x, y, pw, ph, Color{0, 0, 0, 180});
    ui.text(x + 10, y + 8, "VIDEO EXPORT", colors::kAccent);
    char what[64];
    std::snprintf(what, sizeof what, "%dx%d  %.0f fps  %d deg", e.width, e.height, e.fps, e.shutter_deg);
    ui.text(x + 110, y + 8, what, colors::kText);
    const float frac = e.total ? std::min(1.0f, float(e.done) / float(e.total)) : 0.0f;
    char line[96];
    std::snprintf(line, sizeof line, "Frame %u / %u  (%.1f%%)", e.done, e.total, double(frac) * 100);
    ui.text(x + 10, y + 26, line, colors::kText);
    // Time left: the time per frame so far, over the frames left (after a few, to settle).
    std::string left = "Time remaining: estimating";
    const double elapsed = double(SDL_GetTicksNS() - e.start_ns) / 1e9;
    if (e.done >= 5) left = "Time remaining: " + clock_text(elapsed / e.done * double(e.total - std::min(e.total, e.done)));
    ui.text(x + 10, y + 42, left + "   (" + clock_text(elapsed) + " so far)", colors::kText);
    // The frame's renders, and the export's progress.
    const int n = view_ ? std::min(view_->accumulated(), kExportSamples) : 0;
    ui.fill(x + 10, y + ph - 14, pw - 20, 6, Color{60, 60, 60, 220});
    ui.fill(x + 10, y + ph - 14, (pw - 20) * frac, 6, colors::kAccent);
    ui.fill(x + 10, y + ph - 6, (pw - 20) * float(n) / float(kExportSamples), 2, colors::kText);
    const char* cancel = "Circle cancel";
    ui.text(x + pw - 10 - Ui::text_width(cancel), y + 8, cancel, colors::kText);
}

} // namespace gt3r::race_screen
