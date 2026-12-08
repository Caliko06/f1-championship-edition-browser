// Headless host backend: no window, no audio, neutral pad. Used for bring-up and CI.
#include "host.h"
#include "kernel.h"
#include "overlay.h"

namespace host {
void init() { LOG_I("host: headless backend"); }
PadState pad_state(int) { return {}; }
int pad_count() { return 1; }
bool kb_connected() { return false; }
bool kb_pop(KbEvent&) { return false; }
void kb_clear() {}
void kb_set_typing(bool) {}
bool kb_typing() { return false; }
void open_lobby() {}
void rooms_refresh() {}
void online_warm() {}
void track_warm(const char*) {}
std::string rooms_data() { return {}; }
u32 rooms_gen() { return 0; }
int take_practice_launch_cal() { return 0; }
void practice_stop() {}
void native_launch(const std::string&) {}
void select_profile(const std::string&, const std::string&, const std::string&) {}
ProfileChoice profile_choice() { return {}; }
u32 debug_keys() { return 0; }
void pad_rumble(float, float) {}
const char* const WHEEL_BUTTON_KEYS[WHEEL_BUTTONS] = {};
WheelInput wheel_input() { return {}; }
void wheel_forces(const WheelForces&) {}
void wheel_lock_deg(int) {}
bool wheel_constant_ratio() { return false; }
bool wheel_ffb() { return false; }
void input_clock_reset() {}
double input_time() { return 0; }
bool quit_requested() { return false; }
void request_quit() {}
bool audio_push(const float*, u32) { return true; }
int audio_queued_ms() { return -1; }
MouseState mouse_state() { return {}; }
void present(u32 ea, u32 pitch, u32 width, u32 height) {
    static u32 frames = 0;
    if (++frames % 60 == 1) LOG_I("present #%u: fb %08x %ux%u pitch %u", frames, ea, width, height, pitch);
}
bool gl_begin() { return false; }
void* gl_proc(const char*) { return nullptr; }
void gl_swap() {}
void* gl_create_shared_context(bool) { return nullptr; }
bool gl_make_current(void*) { return false; }
void gl_drawable_size(int* w, int* h) { *w = *h = 0; }
bool dump_frame_due() { return false; }
void dump_frame(const u32*, u32, u32) {}
}  // namespace host

// no window: no system dialogs (the save data HLE then picks by itself)
namespace overlay {
bool frame(u32, u32, Image*) { return false; }
bool input_captured() { return false; }
void toggle_fps() {}
void toggle_laptimes() {}
void set_penalty_banner(const PenaltyBanner&) {}
void set_mfd_state(const MfdState&) {}
void set_replay_bar(const ReplayBar&) {}
ReplayBarInput take_replay_input() { return {}; }
int save_list(SaveMode, const std::vector<SaveEntry>&, int) { return UNAVAILABLE; }
bool message(const std::string&) { return false; }
}  // namespace overlay
