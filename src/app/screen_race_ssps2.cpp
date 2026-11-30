// Super Sampled PS2 (ours): a replay played in real time, each frame on screen the mean of several
// renders as the video export builds its frames (screen_race_export.cpp), at GT3's 640 x 448
// (shown 4:3, as the original resolution's): across a 360 degree shutter (all the time since the
// last frame shown) for motion blur, each nudged by its own fraction of a pixel (anti-aliasing)
// and through its own point of the replay's lens where GT3 draws its depth of field (the post
// pass's off meanwhile), the car's reflection map built every kSsReflectEvery renders. The app's
// frames are held to 30 a second and each draws renders until its 1 / 30 s slot is nearly over
// (never fewer than kSsMinSamples); only the last shows the mean. The sound and the music go on
// as they are. The game area is 4:3 meanwhile (App::set_aspect_override: the HUD, menus and touch
// controls round the picture). A toggle in a replay's Select list, off again with a new
// RaceScreen (not saved).
//
// (Race screen code map: docs/dev/RACE.md.)

#include "app/screen_race_impl.h"

namespace gt3r::race_screen {

bool RaceScreen::ss_active() const {
    return ss_ && replaying_ && !photo_ && !export_ && !export_setup_ && !two_player_ && view_;
}

// Each update: the app's frames held to 30 while the mode draws (not over photo mode or the
// video export, which draw at their own pace); the mode off once the replay is.
void RaceScreen::ss_sync(App& app) {
    if (ss_) ss_->slot_ns = SDL_GetTicksNS(); // (this frame's slot: its renders end before the next)
    if (ss_ && !replaying_) set_super_sampled(app, false);
    app.set_frame_cap(ss_active() ? kSsFps : 0);
    // The game area 4:3 meanwhile (480 x 360 units: the HUD, the menus and the touch controls
    // laid out round the picture), whatever the aspect setting, which stays as it is.
    app.set_aspect_override(ss_active() ? std::optional(platform::Aspect::Classic) : std::nullopt);
}

void RaceScreen::set_super_sampled(App& app, bool on) {
    if (on == bool(ss_)) return;
    if (on) {
        ss_ = std::make_unique<SuperSampled>();
        app.hold_render_scale(true);
        LOG_INFO("Super Sampled PS2: on");
    } else {
        ss_.reset();
        photo_shear_ = {};
        app.hold_render_scale(false);
        app.set_frame_cap(0);
        app.set_aspect_override(std::nullopt);
        if (view_) view_->release_picture_targets(); // (640 x 448 and its mean: the screen's again)
        LOG_INFO("Super Sampled PS2: off");
    }
}

// The frame's renders: from the last frame's time on screen to this one's (a 360 degree shutter:
// all of it), as many as fit before the frame's 1 / 30 s slot ends (ss_more), at least
// kSsMinSamples. A frame that came late (past its slot, on average) keeps more of the slot's end
// free from then on; frames on time give it back slowly.
int RaceScreen::ss_begin_frame() {
    SuperSampled& s = *ss_;
    const u64 now = SDL_GetTicksNS();
    const double slot = 1000.0 / kSsFps;
    if (s.last_frame_ns) {
        const double ms = double(now - s.last_frame_ns) / 1e6;
        s.late += (std::max(0.0, ms - slot) - s.late) * 0.15; // (about the last ten frames)
        if (s.late > 1.0) s.margin_ms = std::min(s.margin_ms + 0.5, 20.0);
        else s.margin_ms = std::max(s.margin_ms - 0.05, 2.0);
    }
    s.last_frame_ns = now;
    s.loop_ns = now;
    const u64 slot_start = s.slot_ns && s.slot_ns <= now ? s.slot_ns : now;
    s.deadline_ns = slot_start + u64((slot - s.margin_ms) * 1e6);
    // The time on screen, in ticks: the ticks stepped plus where the frame lies between the last two.
    const double shown = double(photo_ticks_) + double(step_.alpha());
    const CameraRig::Pose pose = camera_.pose();
    s.span = s.have_prev ? float(std::clamp(shown - s.prev_shown, 0.0, 8.0)) : 0.0f;
    s.prev = s.have_prev ? s.last_pose : pose;
    s.pose = pose;
    s.last_pose = pose, s.prev_shown = shown, s.have_prev = true;
    s.end = step_.alpha() - 1.0f; // (photo_car_at's time of the moment shown: 0 the newest tick)
    s.cube_ok = false;
    s.last = false;
    if (view_) view_->reset_accumulation();
    return kSsMaxSamples;
}

bool RaceScreen::ss_more(double render_ms) {
    SuperSampled& s = *ss_;
    s.render_ms += (render_ms - s.render_ms) * 0.2;
    return !s.last;
}

// The next render: its time across the shutter by how far into the frame's renders it falls
// (the frame's count is not known before), its pixel and lens points photo_sample's sequence
// (even however many there are). It is the frame's last (and shows the mean) when another would
// not fit before the deadline, or at kSsMaxSamples.
RaceScreen::PhotoRender RaceScreen::ss_render() {
    using A = render::DrawOptions::Accumulate;
    SuperSampled& s = *ss_;
    const int j = view_->accumulated();
    if (j >= kSsMaxSamples) return {A::Show, {}};
    const double now = double(SDL_GetTicksNS());
    const double span_ns = std::max(1.0, double(s.deadline_ns) - double(s.loop_ns));
    const double mid = (now - double(s.loop_ns) + 0.5e6 * s.render_ms) / span_ns; // (this render's middle)
    const bool another = now + 2e6 * s.render_ms < double(s.deadline_ns);
    s.last = j + 1 >= kSsMaxSamples || (j + 1 >= kSsMinSamples && !another);
    const float open = s.end - s.span;
    race::PhotoSample p = race::photo_sample(j, kSsMaxSamples, {open, s.end});
    // (At least kSsMinSamples: spread evenly over the shutter when the time runs out first.)
    const double f = j + 1 < kSsMinSamples && !another ? (double(j) + 0.5) / kSsMinSamples : std::clamp(mid, 0.0, 1.0);
    p.t = open + s.span * float(f);
    return {A::Add, p};
}

void RaceScreen::begin_ss_render(const race::PhotoSample& sample) {
    SuperSampled& s = *ss_;
    const float t = sample.t;
    s.state = render_state_;
    photo_time_ = t;
    alpha_at_ = std::clamp(t + 1.0f, 0.0f, 1.0f);
    render_state_ = photo_car_at(0, t);
    // The camera between the last frame's placement and this one's, unless it cut.
    if (s.span > 0 && !race::photo_camera_cut(s.prev.eye, s.prev.view, s.pose.eye, s.pose.view)) {
        const float f = std::clamp(1.0f + (t - s.end) / s.span, 0.0f, 1.0f);
        const race::PhotoView v = race::photo_view_between(s.prev.eye, s.prev.view, s.pose.eye, s.pose.view, f);
        camera_.set_pose({v.eye, v.view, s.prev.fovy + (s.pose.fovy - s.prev.fovy) * f});
    }
    apply_replay_lens(sample);
}

void RaceScreen::end_ss_render() {
    SuperSampled& s = *ss_;
    camera_.set_pose(s.pose);
    render_state_ = s.state;
    photo_time_.reset(), alpha_at_.reset();
    photo_shear_ = {};
}

void RaceScreen::SuperSampled::Stats::add_frame(double passes_ms) {
    const u64 now = SDL_GetTicksNS();
    if (last_frame_ns) frame += double(now - last_frame_ns) / 1e6, ++frames;
    last_frame_ns = now;
    passes += passes_ms;
    if (!window_ns) window_ns = now;
    if (now - window_ns < 500'000'000ull || frames == 0 || samples == 0) return;
    show_samples = double(samples) / frames, show_frame = frame / frames, show_passes = passes / frames;
    show_env = env / samples, show_collect = collect / samples, show_draw = draw / samples;
    window_ns = now, frames = samples = 0, env = collect = draw = passes = frame = 0;
}

// The readout (step 0 of making the mode lighter): where a frame's time goes, top left of the
// picture. The rest of the frame (frame less renders) is the replay's update, the HUD, the present
// and any wait for the GPU or the display.
void RaceScreen::render_ss_stats(Ui& ui) {
    const SuperSampled::Stats& st = ss_->stats;
    if (st.show_frame <= 0) return;
    char l1[96], l2[128], l3[96];
    std::snprintf(l1, sizeof l1, "SS PS2  %.1f renders a frame  %.1f fps", st.show_samples, 1000.0 / st.show_frame);
    std::snprintf(l2, sizeof l2, "a render: map %.2f  scene %.2f  draw %.2f  = %.2f ms", st.show_env, st.show_collect,
                  st.show_draw, st.show_env + st.show_collect + st.show_draw);
    std::snprintf(l3, sizeof l3, "a frame: %.1f ms, renders %.1f ms, rest %.1f ms", st.show_frame, st.show_passes,
                  std::max(0.0, st.show_frame - st.show_passes));
    const float x = frame_rect_.x + 4, y = frame_rect_.y + 4;
    const float w = std::ceil(std::max({Ui::text_width(l1), Ui::text_width(l2), Ui::text_width(l3)})) + 10;
    ui.fill(x, y, w, 40, Color{0, 0, 0, 160});
    ui.text(x + 5, y + 4, l1, colors::kAccent);
    ui.text(x + 5, y + 16, l2, colors::kText);
    ui.text(x + 5, y + 28, l3, colors::kText);
}

bool RaceScreen::ss_env_cube() {
    SuperSampled& s = *ss_;
    const int j = view_->accumulated();
    if (j % kSsReflectEvery != 0 && s.cube_ok) return true;
    // Every kSsReflectEvery renders: the map with the cars at this render's time (renders
    // further on are not timed yet).
    s.cube_ok = update_env_cube();
    return s.cube_ok;
}

} // namespace gt3r::race_screen
