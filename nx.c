#include <switch.h>
#include "frame.h"
#include "hud.h"
#include "ui.h"
#include "gpu.h"
#include "sound.h"
#include "online.h"
#include "native.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define CONFIG_DIR "sdmc:/switch/parsec-direct/"
#define QUALITY_SETTINGS "sdmc:/switch/parsec-direct/quality.txt"
#define SESSION_FILE CONFIG_DIR "session.txt"
#define SESSION_TEMP CONFIG_DIR "session.tmp"
#define MIN_ADAPTIVE 10U
#define MAX_ADAPTIVE 80U
#define ADAPTIVE_STEP 5U
#define CONTROL_PORT 44902
#define MEDIA_PORT 44903

static PadState pad;
static struct {
    Thread thread;
    Mutex lock;
    PadState latest;
    atomic_bool stop;
    bool running;
    u64 samples;
    u64 max_gap_ticks;
} pad_worker;
static int media_fd = -1;
static int media6_fd = -1;
static unsigned send_retryable;
static unsigned send_errors;
static bool stop_requested;
static bool streaming;
static u64 shortcut_buttons;
static bool xbox_guide;
static const unsigned fixed_rates[] = {8, 15, 25, 35, 50};
static unsigned chosen_height;
static unsigned chosen_rate;
static unsigned output_height;
static ScaleMode scaling;
static bool remember_login;
static bool use_gpu = true;
static bool gradient_dither;
static unsigned adaptive_limit = 30;
static bool quality_changed;

static bool step_limit(bool up)
{
    unsigned before = adaptive_limit;
    if (up && adaptive_limit < MAX_ADAPTIVE)
        adaptive_limit += ADAPTIVE_STEP;
    if (!up && adaptive_limit > MIN_ADAPTIVE)
        adaptive_limit -= ADAPTIVE_STEP;
    return adaptive_limit != before;
}
static bool mouse_initialized;
static bool joy_mouse;
static bool mouse_chord;

static struct {
    HidVibrationDeviceHandle handles[2];
    HidNpadIdType id;
    u32 style;
    int count;
    bool active;
    unsigned received;
    unsigned applied;
} rumble;

static Result send_rumble(unsigned low, unsigned high)
{
    HidVibrationValue value = {
        .amp_low = (float)low / 255.0f, .freq_low = 160.0f,
        .amp_high = (float)high / 255.0f, .freq_high = 320.0f,
    };
    HidVibrationValue values[] = {value, value};
    return hidSendVibrationValues(rumble.handles, values, rumble.count);
}

static void stop_rumble(void)
{
    if (rumble.active)
        send_rumble(0, 0);
    rumble.active = false;
}

static HidNpadIdType rumble_id(void)
{
    return padIsHandheld(&pad) ? HidNpadIdType_Handheld : HidNpadIdType_No1;
}

void nx_rumble(unsigned low, unsigned high)
{
    ++rumble.received;
    if (!low && !high) {
        stop_rumble();
        return;
    }
    if (!padIsConnected(&pad))
        return;
    HidNpadIdType id = rumble_id();
    u32 style = hidGetNpadStyleSet(id) & HidNpadStyleSet_NpadStandard;
    // Pass one style to HID even if the style set contains several bits.
    style &= 0U - style;
    if (!rumble.count || rumble.id != id || rumble.style != style) {
        stop_rumble();
        rumble.count = 0;
        if (!style)
            return;
        int count = (style & HidNpadStyleSet_NpadFullCtrl) ? 2 : 1;
        Result result = hidInitializeVibrationDevices(rumble.handles, count, id, style);
        if (R_FAILED(result) && count == 2) {
            count = 1;
            result = hidInitializeVibrationDevices(rumble.handles, count, id, style);
        }
        if (R_FAILED(result)) {
            if (rumble.received == 1)
                frame_log("Rumble device init failed: 0x%x", result);
            return;
        }
        rumble.id = id;
        rumble.style = style;
        rumble.count = count;
    }
    Result result = send_rumble(low, high);
    if (R_SUCCEEDED(result)) {
        rumble.active = true;
        if (++rumble.applied == 1)
            frame_log("First controller rumble applied");
    } else if (rumble.received == 1) {
        frame_log("Rumble send failed: 0x%x", result);
    }
}

extern int nx_run(const unsigned char *, const unsigned char *, const unsigned char *,
                  const unsigned char *, size_t, const unsigned char *, const unsigned char *);

static void sample_pad(void *unused)
{
    (void)unused;
    PadState sampled;
    padInitializeDefault(&sampled);
    u64 last = 0;
    while (!atomic_load_explicit(&pad_worker.stop, memory_order_relaxed)) {
        padUpdate(&sampled);
        u64 now = armGetSystemTick();
        if (last && now - last > pad_worker.max_gap_ticks)
            pad_worker.max_gap_ticks = now - last;
        last = now;
        ++pad_worker.samples;
        mutexLock(&pad_worker.lock);
        pad_worker.latest = sampled;
        mutexUnlock(&pad_worker.lock);
        svcSleepThread(2000000);
    }
}

static void start_stream_controls(void)
{
    shortcut_buttons = 0;
    xbox_guide = false;
    streaming = true;
    send_errors = 0;
    pad_worker.latest = pad;
    pad_worker.samples = 0;
    pad_worker.max_gap_ticks = 0;
    atomic_store_explicit(&pad_worker.stop, false, memory_order_relaxed);
    Result result = threadCreate(&pad_worker.thread, sample_pad, NULL, NULL, 0x4000, 0x2b, -2);
    if (R_SUCCEEDED(result)) {
        result = threadStart(&pad_worker.thread);
        if (R_SUCCEEDED(result)) {
            pad_worker.running = true;
            return;
        }
        threadClose(&pad_worker.thread);
    }
    frame_log("Controller sampler unavailable (0x%x); polling on stream thread", result);
}

static void stop_stream_controls(void)
{
    streaming = false;
    if (!pad_worker.running)
        return;
    atomic_store_explicit(&pad_worker.stop, true, memory_order_relaxed);
    threadWaitForExit(&pad_worker.thread);
    threadClose(&pad_worker.thread);
    pad_worker.running = false;
    frame_log("Controller sampler: %llu samples, max sample gap %.2f ms",
              (unsigned long long)pad_worker.samples,
              pad_worker.max_gap_ticks * 1000.0 / armGetSystemTickFreq());
}

static void refresh_pad(void)
{
    if (!pad_worker.running) {
        padUpdate(&pad);
        return;
    }
    u64 previous = pad.buttons_cur;
    mutexLock(&pad_worker.lock);
    pad = pad_worker.latest;
    mutexUnlock(&pad_worker.lock);
    pad.buttons_old = previous;
}

bool nx_running(void)
{
    refresh_pad();
    if (rumble.count && (!padIsConnected(&pad) || rumble.id != rumble_id())) {
        stop_rumble();
        rumble.count = 0;
    }
    const u64 exit_buttons = HidNpadButton_Plus | HidNpadButton_Minus;
    stop_requested |= (padGetButtons(&pad) & exit_buttons) == exit_buttons;
    const u64 mouse_buttons = HidNpadButton_StickL | HidNpadButton_StickR;
    bool chord = (padGetButtons(&pad) & mouse_buttons) == mouse_buttons;
    if (mouse_initialized && chord && !mouse_chord) {
        joy_mouse = !joy_mouse;
        frame_log("Joy-Con mouse mode %s", joy_mouse ? "on" : "off");
    }
    mouse_chord = chord;
    const u64 held = padGetButtons(&pad);
    // Once consumed by a shortcut, an individual button stays masked until
    // physically released, even if the modifier is released first.
    shortcut_buttons = streaming ? shortcut_buttons & held : 0;
    xbox_guide = false;
    const u64 arrows = HidNpadButton_Left | HidNpadButton_Right;
    const u64 keys = arrows | HidNpadButton_X | HidNpadButton_Y | HidNpadButton_Down;
    if (streaming && !(held & HidNpadButton_Plus) &&
        (held & HidNpadButton_Minus) && (held & keys)) {
        shortcut_buttons |= HidNpadButton_Minus | (held & keys);
        const u64 pressed = padGetButtonsDown(&pad);
        xbox_guide = (held & HidNpadButton_X) != 0;
        if (pressed & HidNpadButton_Y)
            hud_toggle();
        if (pressed & HidNpadButton_Down) {
            gradient_dither = !gradient_dither;
            gpu_set_dither(gradient_dither);
            frame_log("GPU gradient dither: %s", gradient_dither ? "on" : "off");
        }
        if (pressed & arrows) {
            bool up = (pressed & HidNpadButton_Right) != 0;
            unsigned before = chosen_rate;
            if (chosen_rate == 1) {
                quality_changed |= step_limit(up);
            } else {
                for (unsigned i = 0; i < sizeof(fixed_rates) / sizeof(fixed_rates[0]); ++i) {
                    if (up && fixed_rates[i] > before) {
                        chosen_rate = fixed_rates[i];
                        break;
                    }
                    if (!up && fixed_rates[i] < before)
                        chosen_rate = fixed_rates[i];
                }
                quality_changed |= chosen_rate != before;
            }
        }
    }
    return appletMainLoop() && !stop_requested;
}

static void write_axis(unsigned char *out, int value)
{
    if (value > -1800 && value < 1800)
        value = 0;
    const uint16_t bits = (uint16_t)value;
    out[0] = (unsigned char)(bits >> 8);
    out[1] = (unsigned char)bits;
}

bool nx_pad_state(unsigned char *body)
{
    if (!padIsConnected(&pad))
        return false;
    if ((joy_mouse || mouse_chord) || xbox_guide) {
        // Guide gets a standalone report to avoid a host shortcut with any
        // other mapped face button, trigger, or stick held.
        memset(body, 0, 15);
        if (xbox_guide)
            body[3] = 0x04;
        return true;
    }
    static const struct {
        u64 source;
        uint16_t target;
    } mapping[] = {
        {HidNpadButton_Up, 1}, {HidNpadButton_Down, 2},
        {HidNpadButton_Left, 4}, {HidNpadButton_Right, 8},
        {HidNpadButton_Plus, 16}, {HidNpadButton_Minus, 32},
        {HidNpadButton_StickL, 64}, {HidNpadButton_StickR, 128},
        {HidNpadButton_L, 256}, {HidNpadButton_R, 512},
        // Match Xbox by position: Switch B/A/Y/X are south/east/west/north.
        {HidNpadButton_B, 4096}, {HidNpadButton_A, 8192},
        {HidNpadButton_Y, 16384}, {HidNpadButton_X, 32768},
    };
    const u64 held = padGetButtons(&pad) & ~shortcut_buttons;
    uint16_t buttons = 0;
    for (size_t i = 0; i < sizeof(mapping) / sizeof(mapping[0]); ++i) {
        if (held & mapping[i].source)
            buttons |= mapping[i].target;
    }

    body[0] = 0;
    body[1] = 0;
    body[2] = 0;
    body[3] = (unsigned char)(buttons >> 8);
    body[4] = (unsigned char)buttons;
    HidAnalogStickState left = padGetStickPos(&pad, 0);
    HidAnalogStickState right = padGetStickPos(&pad, 1);
    write_axis(body + 5, left.x);
    write_axis(body + 7, left.y);
    write_axis(body + 9, right.x);
    write_axis(body + 11, right.y);
    body[13] = (held & HidNpadButton_ZL) ? 255 : 0;
    body[14] = (held & HidNpadButton_ZR) ? 255 : 0;
    return true;
}

typedef struct {
    HidNmouseHandle handle;
    u64 last_sample;
    bool attached;
} MouseSource;

static MouseSource joy_source, usb_source;
double nx_time(void);

static void use_mouse(MouseSource *source, const HidNmouseHandle *handle)
{
    if (source->attached && handle && source->handle.handle == handle->handle)
        return;
    if (source->attached)
        hidEnableNmousePointer(source->handle, false);
    source->attached = false;
    source->last_sample = 0;
    if (handle && R_SUCCEEDED(hidEnableNmousePointer(*handle, true))) {
        source->handle = *handle;
        source->attached = true;
        frame_log("Nmouse device attached");
    }
}

static bool find_joy_mouse(HidNmouseHandle *chosen)
{
    HidNmouseHandle handles[HID_NMOUSE_HANDLES_PER_NPAD];
    s32 count = 0;
    if (R_FAILED(hidGetNmouseHandles(handles, HID_NMOUSE_HANDLES_PER_NPAD,
                                    HidNpadIdType_No1, &count)))
        return false;
    bool found = false;
    for (s32 i = 0; i < count && i < HID_NMOUSE_HANDLES_PER_NPAD; ++i) {
        u32 type = 0;
        if (R_FAILED(hidGetNmouseTypeSet(handles[i], &type)))
            continue;
        if (type & HidNmouseType_JoyRight) {
            *chosen = handles[i];
            return true;
        }
        if (type & HidNmouseType_JoyLeft) {
            *chosen = handles[i];
            found = true;
        }
    }
    return found;
}

static int bounded_add(int value, int delta)
{
    int64_t sum = (int64_t)value + delta;
    return sum < -4096 ? -4096 : sum > 4096 ? 4096 : (int)sum;
}

static void read_mouse(MouseSource *source, int *dx, int *dy, int *wheel, unsigned *buttons)
{
    if (!source->attached)
        return;
    HidNmouseStateWithDelta states[16];
    size_t count = 0;
    if (R_FAILED(hidGetNmouseStatesWithDelta(source->handle, states, 16, &count)) || !count)
        return;
    *buttons |= states[0].buttons & 31U;
    if (source->last_sample) {
        for (size_t i = count; i > 0; --i) {
            const HidNmouseStateWithDelta *state = &states[i - 1];
            if (state->sampling_number <= source->last_sample)
                continue;
            if (state->flags & 2U) {
                *dx = bounded_add(*dx, state->delta_x);
                *dy = bounded_add(*dy, state->delta_y);
            }
            *wheel = bounded_add(*wheel, state->wheel_delta_y);
        }
    }
    source->last_sample = states[0].sampling_number;
}

void nx_mouse(int *dx, int *dy, int *wheel, unsigned *buttons)
{
    *dx = *dy = *wheel = 0;
    *buttons = 0;
    if (!mouse_initialized)
        return;
    HidNmouseHandle handle;
    use_mouse(&joy_source, joy_mouse && find_joy_mouse(&handle) ? &handle : NULL);
    read_mouse(&joy_source, dx, dy, wheel, buttons);
    // One detent per 80 ms keeps the Joy-Con stick useful for scrolling.
    static double last_scroll;
    if (*wheel) {
        double now = nx_time();
        if (now - last_scroll >= 80.0) {
            *wheel = *wheel > 0 ? 1 : -1;
            last_scroll = now;
        } else {
            *wheel = 0;
        }
    }
    use_mouse(&usb_source, R_SUCCEEDED(hidGetStandardMouseNmouseHandle(&handle)) ? &handle : NULL);
    read_mouse(&usb_source, dx, dy, wheel, buttons);
}

static void mouse_open(void)
{
    Result result = hidInitializeNmouse(NULL, 0, 1280, 720, HidNmousePointerType_Default);
    mouse_initialized = R_SUCCEEDED(result);
    if (!mouse_initialized) {
        frame_log("Nmouse init failed: 0x%x", result);
        return;
    }
    const HidNmouseButtonConfigJoyRightJcms right = {{1, 2, 0, 0, 0, 0, 3, 0}};
    const HidNmouseButtonConfigJoyLeftJcms left = {{1, 2, 0, 0, 0, 0, 3, 0}};
    Result r = hidSetNmouseButtonConfigJoyRightJcms(&right);
    Result l = hidSetNmouseButtonConfigJoyLeftJcms(&left);
    frame_log("Nmouse ready; Joy-Con mapping right=0x%x left=0x%x", r, l);
}

static void mouse_close(void)
{
    if (!mouse_initialized)
        return;
    use_mouse(&joy_source, NULL);
    use_mouse(&usb_source, NULL);
    Result result = hidFinalizeNmouse();
    if (R_FAILED(result))
        frame_log("Nmouse finalize failed: 0x%x", result);
}

uint32_t nx_keyboard(uint64_t keys[4])
{
    HidKeyboardState state = {0};
    hidGetKeyboardStates(&state, 1);
    memcpy(keys, state.keys, sizeof(state.keys));
    static const uint32_t flags[] = {64, 1, 256, 1024, 128, 2, 512, 2048};
    static const uint64_t modifiers[] = {
        HidKeyboardModifier_Control, HidKeyboardModifier_Shift,
        HidKeyboardModifier_LeftAlt, HidKeyboardModifier_Gui,
    };
    for (unsigned i = 0; i < 4; ++i) {
        const uint64_t pair = (1ULL << (32 + i)) | (1ULL << (36 + i));
        if (!(keys[3] & pair) && (state.modifiers & modifiers[i]))
            keys[3] |= 1ULL << (32 + i);
    }
    if (state.modifiers & HidKeyboardModifier_RightAlt)
        keys[3] |= 1ULL << 38;
    uint32_t mods = 0;
    for (unsigned i = 0; i < 8; ++i) {
        if (keys[3] & (1ULL << (32 + i)))
            mods |= flags[i];
    }
    if (state.modifiers & HidKeyboardModifier_NumLock)
        mods |= 4096;
    if (state.modifiers & HidKeyboardModifier_CapsLock)
        mods |= 8192;
    return mods;
}

bool nx_touch(unsigned *x, unsigned *y)
{
    static bool tracking, accepted;
    static u32 finger;
    HidTouchScreenState sample;
    if (!hidGetTouchScreenStates(&sample, 1))
        return false;
    for (s32 i = 0; i < sample.count && i < 16; ++i) {
        const HidTouchState *touch = &sample.touches[i];
        if ((touch->attributes & HidTouchAttribute_End) ||
            (tracking && touch->finger_id != finger))
            continue;
        if (!tracking) {
            tracking = true;
            finger = touch->finger_id;
            accepted = frame_touch_position(touch->x, touch->y, false, x, y);
            return accepted;
        }
        return accepted && frame_touch_position(touch->x, touch->y, true, x, y);
    }
    tracking = false;
    accepted = false;
    return false;
}

void nx_touch_report(unsigned count)
{
    frame_log("Touchscreen presses queued=%u", count);
}

void nx_input_timing(unsigned polls, double gap_ms, unsigned receive_yields)
{
    frame_log("Controller polls=%u | max poll gap=%.2f ms | receive slices yielded=%u",
              polls, gap_ms, receive_yields);
}

void nx_pad_report(unsigned reports)
{
    frame_log("Controller reports queued=%u", reports);
}

void nx_pause(void) { svcSleepThread(1000000); }
double nx_time(void) { return (double)armGetSystemTick() * 1000.0 / armGetSystemTickFreq(); }

int nx_receive(unsigned char *bytes, size_t capacity, unsigned char *ip, uint16_t *port, bool *ipv6)
{
    static bool prefer_ipv6;
    for (unsigned i = 0; i < 2; ++i) {
        bool v6 = i == 0 ? prefer_ipv6 : !prefer_ipv6;
        int fd = v6 ? media6_fd : media_fd;
        if (fd < 0)
            continue;
        struct sockaddr_storage source = {0};
        socklen_t len = sizeof(source);
        ssize_t size = recvfrom(fd, bytes, capacity, 0, (struct sockaddr *)&source, &len);
        if (size < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
                continue;
            return -1;
        }
        if (!size)
            continue;
        if (source.ss_family == AF_INET6 && len >= sizeof(struct sockaddr_in6)) {
            const struct sockaddr_in6 *address = (const void *)&source;
            memcpy(ip, &address->sin6_addr, 16);
            *port = ntohs(address->sin6_port);
            *ipv6 = true;
        } else if (source.ss_family == AF_INET && len >= sizeof(struct sockaddr_in)) {
            const struct sockaddr_in *address = (const void *)&source;
            memcpy(ip, &address->sin_addr, 4);
            *port = ntohs(address->sin_port);
            *ipv6 = false;
        } else {
            continue;
        }
        prefer_ipv6 = !v6;
        return (int)size;
    }
    return 0;
}

int nx_send(const unsigned char *bytes, size_t size, const unsigned char *ip, uint16_t port,
            bool probe, bool ipv6)
{
    int fd = ipv6 ? media6_fd : media_fd;
    if (fd < 0)
        return 1;
    struct sockaddr_in address = {.sin_family = AF_INET, .sin_port = htons(port)};
    struct sockaddr_in6 address6 = {.sin6_family = AF_INET6, .sin6_port = htons(port)};
    if (ipv6)
        memcpy(&address6.sin6_addr, ip, 16);
    else
        memcpy(&address.sin_addr, ip, 4);
    const struct sockaddr *destination = ipv6 ? (const void *)&address6 : (const void *)&address;
    socklen_t destination_size = ipv6 ? sizeof(address6) : sizeof(address);
    probe = probe && !ipv6;
    int previous_ttl;
    if (probe) {
        socklen_t length = sizeof(previous_ttl);
        int probe_ttl = 4;
        if (getsockopt(fd, IPPROTO_IP, IP_TTL, &previous_ttl, &length) != 0 ||
            setsockopt(fd, IPPROTO_IP, IP_TTL, &probe_ttl, sizeof(probe_ttl)) != 0) {
            frame_log("UDP mapping probe skipped: could not set IP TTL (errno %d)", errno);
            return 1;
        }
    }
    ssize_t sent = sendto(fd, bytes, size, 0, destination, destination_size);
    int error = errno;
    if (probe && setsockopt(fd, IPPROTO_IP, IP_TTL, &previous_ttl, sizeof(previous_ttl)) != 0) {
        frame_log("UDP mapping probe could not restore IP TTL (errno %d)", errno);
        return -1;
    }
    if (sent >= 0)
        return 0;
    if (error == EAGAIN || error == EWOULDBLOCK || error == EINTR || error == ENOBUFS) {
        ++send_retryable;
        return 0;
    }
    if (send_errors++ < 6)
        frame_log("UDP IPv%u send failed: errno=%d (%s)", ipv6 ? 6U : 4U, error, strerror(error));
    if (error == EHOSTUNREACH || error == ENETUNREACH || error == EHOSTDOWN ||
        error == EADDRNOTAVAIL || error == EACCES)
        return 1;
    return -1;
}

void nx_output_error(const char *kind, size_t length)
{
    frame_log("UDP output generation failed: %.*s", (int)length, kind);
}

void nx_input_error(const char *kind, size_t length, size_t datagram_len, bool bud)
{
    frame_log("Rejected incoming packet: %.*s | bytes=%zu | BUD marker=%s",
              (int)length, kind, datagram_len, bud ? "yes" : "no");
}

void nx_udp_diagnostic(unsigned received, unsigned from_new, unsigned verified, unsigned rejected)
{
    frame_log("UDP checks: received=%u new-source=%u authenticated-new=%u rejected=%u",
              received, from_new, verified, rejected);
}

static int32_t host_disconnect_status;

void nx_host_status(unsigned opcode, uint32_t a0, uint32_t a1, uint32_t a2, size_t bytes)
{
    if (opcode == 10)
        host_disconnect_status = (int32_t)a0;
    frame_log("Host control 0x%02x: a0=%d a1=%d a2=%d body bytes=%zu",
              opcode, (int32_t)a0, (int32_t)a1, (int32_t)a2, bytes);
}

void nx_media_stall(unsigned event)
{
    if (event == 0)
        frame_log("Media stalled: no audio or video; requested a keyframe");
    else if (event == 1)
        frame_log("Media arrivals resumed after stall");
    else
        frame_log("Media stalled for 6 seconds; leaving stream");
}

void nx_startup_probe(unsigned event, unsigned value)
{
    switch (event) {
        case 0:
            frame_log("Stream init queued: requested height=%u (0=Auto), output=%u (0=Auto), scaling=%u",
                      value, output_height, (unsigned)scaling);
            break;
        case 1:
            frame_log("No video after 3 seconds; control send window=%u", value);
            break;
        case 2:
            frame_log("Requested a startup keyframe");
            break;
        case 3:
            frame_log("Host startup control opcode=0x%02x", value);
            break;
    }
}

static void status_screen(const char *title, const char *detail, const char *controls);

void nx_stage(unsigned stage)
{
    status_screen("Connecting", stage == 1 ? "Checking direct UDP path..."
                                            : "Waiting for the first video frame...",
                  "Plus + Minus  Cancel");
}

void nx_stream_status(uint64_t video, uint64_t audio, uint64_t messages, uint64_t shown,
                      uint32_t video_gap, uint32_t audio_gap, uint32_t recoveries)
{
    frame_log("BUD fragments v=%llu a=%llu | video units=%llu shown=%llu | gaps v=%u a=%u | recoveries=%u",
              (unsigned long long)video, (unsigned long long)audio,
              (unsigned long long)messages, (unsigned long long)shown,
              video_gap, audio_gap, recoveries);
}

void nx_transport_status(uint64_t late, uint64_t duplicates, uint64_t outside,
                         uint64_t oversized, uint64_t nacks, uint32_t pending,
                         uint32_t receive_budget_hits, uint32_t input_errors,
                         double max_loop_ms, double rtt_ms, double video_mbps)
{
    frame_log("Transport v totals: late=%llu duplicate=%llu outside=%llu oversized=%llu nacks=%llu pending=%u",
              (unsigned long long)late, (unsigned long long)duplicates, (unsigned long long)outside,
              (unsigned long long)oversized, (unsigned long long)nacks, pending);
    frame_log("UDP interval: loop_max=%.2fms full_batches=%u input_errors=%u send_retryable=%u rtt=%.2fms video=%.2fMbps",
              max_loop_ms, receive_budget_hits, input_errors, send_retryable, rtt_ms, video_mbps);
    send_retryable = 0;
}

static void configure_udp_buffer(int fd)
{
    int before = 0;
    socklen_t length = sizeof(before);
    getsockopt(fd, SOL_SOCKET, SO_RCVBUF, &before, &length);
    int requested = 0;
    const int targets[] = {1024 * 1024, 512 * 1024, 256 * 1024};
    for (size_t i = 0; i < sizeof(targets) / sizeof(targets[0]); ++i) {
        if (targets[i] <= before)
            break;
        if (setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &targets[i], sizeof(targets[i])) == 0) {
            requested = targets[i];
            break;
        }
    }
    int granted = 0;
    length = sizeof(granted);
    getsockopt(fd, SOL_SOCKET, SO_RCVBUF, &granted, &length);
    frame_log("UDP SO_RCVBUF bytes: before=%d requested=%d granted=%d", before, requested, granted);
}

static bool io_all(int fd, unsigned char *buffer, size_t len, bool sending)
{
    double deadline = nx_time() + 55000.0;
    while (len && nx_running() && nx_time() < deadline) {
        struct pollfd p = {.fd = fd, .events = sending ? POLLOUT : POLLIN};
        int ready = poll(&p, 1, 200);
        if (ready == 0 || (ready < 0 && errno == EINTR))
            continue;
        if (ready < 0 || !(p.revents & p.events))
            return false;
        ssize_t count = sending ? send(fd, buffer, len, 0) : recv(fd, buffer, len, 0);
        if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
            continue;
        if (count <= 0)
            return false;
        buffer += count;
        len -= (size_t)count;
    }
    return len == 0;
}

static void attempt(struct in_addr local, struct in_addr mac, const unsigned char *key)
{
    struct sockaddr_in udp = {.sin_family = AF_INET, .sin_addr = local,
                              .sin_port = htons(MEDIA_PORT)};
    struct sockaddr_in tcp = {.sin_family = AF_INET, .sin_addr = mac,
                              .sin_port = htons(CONTROL_PORT)};
    media_fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (media_fd < 0 || fcntl(media_fd, F_SETFL, O_NONBLOCK) < 0 ||
        bind(media_fd, (struct sockaddr *)&udp, sizeof(udp)) < 0) {
        printf("Could not bind UDP %d (errno %d). Check the Switch IP.\n", MEDIA_PORT, errno);
        return;
    }
    configure_udp_buffer(media_fd);
    int control = socket(AF_INET, SOCK_STREAM, 0);
    if (control < 0) {
        puts("Could not open signaling handoff socket.");
        return;
    }
    if (fcntl(control, F_SETFL, O_NONBLOCK) < 0) {
        close(control);
        puts("Could not set handoff socket nonblocking.");
        return;
    }
    int connected = connect(control, (struct sockaddr *)&tcp, sizeof(tcp));
    if (connected < 0 && errno == EINPROGRESS) {
        struct pollfd p = {.fd = control, .events = POLLOUT};
        int error = 0;
        socklen_t len = sizeof(error);
        if (poll(&p, 1, 5000) > 0 && getsockopt(control, SOL_SOCKET, SO_ERROR, &error, &len) == 0 &&
            error == 0)
            connected = 0;
    }
    unsigned char challenge[16], seed[16], header[8], sealed[2048];
    randomGet(challenge, sizeof(challenge));
    randomGet(seed, sizeof(seed));
    if (connected < 0 || !io_all(control, challenge, sizeof(challenge), true) ||
        !io_all(control, header, sizeof(header), false)) {
        close(control);
        puts("No signaling handoff. Check the helper terminal.");
        return;
    }
    size_t length = ((size_t)header[4] << 24) | ((size_t)header[5] << 16) |
                    ((size_t)header[6] << 8) | header[7];
    if (!length || length > sizeof(sealed) || !io_all(control, sealed, length, false)) {
        close(control);
        puts("Invalid handoff length.");
        return;
    }
    start_stream_controls();
    int status = nx_run(key, header, challenge, sealed, length,
                        (const unsigned char *)&local, seed);
    stop_stream_controls();
    stop_rumble();
    frame_log("Controller rumble received=%u applied=%u", rumble.received, rumble.applied);
    close(control);
    sound_close();
    frame_close();
    if (status) {
        printf("FAIL stage %d\n", status);
        frame_log("Probe failure stage %d", status);
    }
}

unsigned nx_video_profile(void)
{
    return chosen_height;
}

unsigned nx_bitrate_profile(void)
{
    return chosen_rate;
}

unsigned nx_adaptive_limit(void)
{
    return adaptive_limit;
}

static void load_quality(void)
{
    FILE *file = fopen(QUALITY_SETTINGS, "r");
    if (!file)
        return;
    unsigned height = 0, rate = 0, ceiling = 0, output = 0, scale = 0, remember = 0, gpu = 1;
    int fields = fscanf(file, "%u %u %u %u %u %u %u", &height, &rate, &ceiling,
                        &output, &scale, &remember, &gpu);
    fclose(file);
    if (fields < 3)
        return;
    if (height == 0 || height == 720 || height == 1080)
        chosen_height = height;
    if (rate == 0 || rate == 1 || rate == 8 || rate == 15 || rate == 25 ||
        rate == 35 || rate == 50)
        chosen_rate = rate;
    if (ceiling >= MIN_ADAPTIVE && ceiling <= MAX_ADAPTIVE && ceiling % ADAPTIVE_STEP == 0)
        adaptive_limit = ceiling;
    if (fields >= 4 && (output == 720 || output == 1080 || output == 1440))
        output_height = output;
    if (fields >= 5 && scale <= SCALE_INTEGER_CROP)
        scaling = (ScaleMode)scale;
    if (fields >= 6)
        remember_login = remember == 1;
    if (fields >= 7)
        use_gpu = gpu != 0;
}

static void save_quality(void)
{
    FILE *file = fopen(QUALITY_SETTINGS, "w");
    if (!file) {
        frame_log("Could not save quality settings");
        return;
    }
    int result = fprintf(file, "%u %u %u %u %u %u %u\n", chosen_height, chosen_rate,
                         adaptive_limit, output_height, (unsigned)scaling, (unsigned)remember_login,
                         (unsigned)use_gpu);
    int closed = fclose(file);
    if (result < 0 || closed != 0)
        frame_log("Could not write quality settings");
    quality_changed = false;
}

void nx_bitrate_requested(unsigned mbps)
{
    frame_log("Requested host bitrate cap: %u Mbps", mbps);
}

typedef struct {
    const char *name;
    struct in_addr helper;
    struct in_addr local;
    unsigned char key[32];
} Connection;

static bool load_connection(Connection *connection, const char *path, const char *name)
{
    char helper_ip[16], switch_ip[16], hex[65], extra;
    FILE *file = fopen(path, "r");
    if (!file)
        return false;
    int fields = fscanf(file, "%15s %15s %64s %c", helper_ip, switch_ip, hex, &extra);
    fclose(file);
    if (fields != 3 || strlen(hex) != 64 || strspn(hex, "0123456789abcdefABCDEF") != 64 ||
        inet_pton(AF_INET, helper_ip, &connection->helper) != 1 ||
        inet_pton(AF_INET, switch_ip, &connection->local) != 1)
        return false;
    for (size_t i = 0; i < sizeof(connection->key); ++i) {
        char pair[] = {hex[i * 2], hex[i * 2 + 1], 0};
        connection->key[i] = (unsigned char)strtoul(pair, NULL, 16);
    }
    connection->name = name;
    return true;
}

static void screen_header(const char *title)
{
    ui_console();
    consoleClear();
    puts("\n\n    " CONSOLE_ESC(46m) CONSOLE_ESC(30m) "   PARSEC DIRECT   " CONSOLE_RESET);
    printf("\n    " CONSOLE_WHITE "%s" CONSOLE_RESET "\n", title);
    puts("    ----------------------------------------------------------\n");
}

static void menu_header(const char *title)
{
    if (!ui_begin(title))
        screen_header(title);
}

static void menu_present(void)
{
    if (ui_active())
        ui_present();
    else
        consoleUpdate(NULL);
}

static void screen_footer(const char *controls)
{
    if (ui_active()) {
        ui_footer(controls);
        return;
    }
    puts("\n    ----------------------------------------------------------");
    printf("    " CONSOLE_CYAN "%s" CONSOLE_RESET "\n", controls);
}

static void screen_row(bool focused, const char *label, const char *value)
{
    if (ui_active()) {
        ui_row(focused, label, value);
        return;
    }
    const char *highlight = focused ? CONSOLE_ESC(46m) CONSOLE_ESC(30m) : CONSOLE_RESET;
    if (*value)
        printf("    %s %c %-25.25s %-25.25s " CONSOLE_RESET "\n\n",
               highlight, focused ? '>' : ' ', label, value);
    else
        printf("    %s %c %-51.51s " CONSOLE_RESET "\n\n",
               highlight, focused ? '>' : ' ', label);
}

static void status_screen(const char *title, const char *detail, const char *controls)
{
    menu_header(title);
    if (ui_active())
        ui_note(detail);
    else
        printf("    %s\n", detail);
    if (controls)
        screen_footer(controls);
    menu_present();
}

static void show_settings(bool session_active);

static bool account_input(const char *label, const char *guide, const char *confirm,
                          char *value, size_t length, bool masked)
{
    SwkbdConfig keyboard;
    if (R_FAILED(swkbdCreate(&keyboard, 0)))
        return false;
    if (masked)
        swkbdConfigMakePresetPassword(&keyboard);
    else
        swkbdConfigMakePresetDefault(&keyboard);
    swkbdConfigSetHeaderText(&keyboard, label);
    // The applet forces box mode for longer entries and hides the header.
    swkbdConfigSetGuideText(&keyboard, guide);
    swkbdConfigSetInitialCursorPos(&keyboard, 0);
    swkbdConfigSetOkButtonText(&keyboard, confirm);
    swkbdConfigSetStringLenMax(&keyboard, length - 1);
    menu_header("Sign in to Parsec");
    if (ui_active())
        ui_row(true, guide, "");
    else
        printf("    %s\n\n", guide);
    screen_footer("B  Cancel");
    menu_present();
    Result result = swkbdShow(&keyboard, value, length);
    ui_close();
    swkbdClose(&keyboard);
    padUpdate(&pad);
    return R_SUCCEEDED(result);
}

static void wait_status_back(void)
{
    while (nx_running() && !(padGetButtonsDown(&pad) & HidNpadButton_B))
        svcSleepThread(8000000);
}

static void account_error(const char *step, int status)
{
    char detail[120];
    if (status > 0)
        snprintf(detail, sizeof(detail), "%s (HTTP %d)", step, status);
    else if (status <= -100)
        snprintf(detail, sizeof(detail), "%s (network / TLS %d)", step, -status - 100);
    else
        snprintf(detail, sizeof(detail), "%s", step);
    status_screen("Connection status", detail, "B  Back");
    wait_status_back();
}

extern int nx_run_native(const unsigned char *, size_t, const void *, const unsigned char *);

static void native_status(const char *status)
{
    status_screen("Connecting to Parsec computer", status, "Plus + Minus  Cancel");
    frame_log("%s", status);
}

static int open_ipv6_media(struct sockaddr_in6 *local)
{
    int discovery = socket(AF_INET6, SOCK_DGRAM, 0);
    if (discovery < 0)
        return -1;
    // UDP connect selects a source address without sending a packet.
    struct sockaddr_in6 route = {.sin6_family = AF_INET6, .sin6_port = htons(53)};
    inet_pton(AF_INET6, "2606:4700:4700::1111", &route.sin6_addr);
    socklen_t length = sizeof(*local);
    bool usable = connect(discovery, (struct sockaddr *)&route, sizeof(route)) == 0 &&
                  getsockname(discovery, (struct sockaddr *)local, &length) == 0 &&
                  (local->sin6_addr.s6_addr[0] & 0xe0) == 0x20;
    close(discovery);
    if (!usable)
        return -1;
    local->sin6_port = htons(MEDIA_PORT);
    int fd = socket(AF_INET6, SOCK_DGRAM, 0);
    if (fd < 0)
        return -1;
    if (fcntl(fd, F_SETFL, O_NONBLOCK) < 0 ||
        bind(fd, (struct sockaddr *)local, sizeof(*local)) < 0) {
        close(fd);
        return -1;
    }
    configure_udp_buffer(fd);
    return fd;
}

static void connect_computer(const OnlineSession *session, const OnlineComputer *computer)
{
    if (!computer->peer[0]) {
        account_error("This computer did not include a usable peer ID", -2);
        return;
    }
    struct sockaddr_in local = {.sin_family = AF_INET, .sin_port = htons(MEDIA_PORT)};
    Result net = nifmInitialize(NifmServiceType_User);
    if (R_SUCCEEDED(net)) {
        net = nifmGetCurrentIpAddress(&local.sin_addr.s_addr);
        nifmExit();
    }
    if (R_FAILED(net) || !local.sin_addr.s_addr) {
        account_error("Could not find the Switch's IPv4 address", -2);
        return;
    }
    media_fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (media_fd < 0 || fcntl(media_fd, F_SETFL, O_NONBLOCK) < 0 ||
        bind(media_fd, (struct sockaddr *)&local, sizeof(local)) < 0) {
        account_error("Could not bind the UDP socket", -2);
    } else {
        configure_udp_buffer(media_fd);
        struct sockaddr_in6 local6 = {0};
        media6_fd = open_ipv6_media(&local6);
        frame_log("Switch direct IPv6 route: %s", media6_fd >= 0 ? "available" : "unavailable");
        WebSocket connection = {0};
        char config[1024] = {0};
        const char *error = native_negotiate(session, computer, local,
                                             media6_fd >= 0 ? &local6 : NULL, media_fd,
                                             &connection, config, sizeof(config), native_status);
        if (!error && !stop_requested) {
            unsigned char seed[16];
            randomGet(seed, sizeof(seed));
            frame_set_output(output_height ? output_height : chosen_height, scaling);
            frame_prefer_gpu(use_gpu);
            start_stream_controls();
            int status = nx_run_native((const unsigned char *)config, strlen(config), &local.sin_addr, seed);
            stop_stream_controls();
            stop_rumble();
            sound_close();
            frame_close();
            if (status && !stop_requested) {
                char detail[120];
                if (status == 11 && host_disconnect_status == 11)
                    snprintf(detail, sizeof(detail), "All guest slots on this host are in use (Parsec 11).");
                else if (status == 11)
                    snprintf(detail, sizeof(detail), "The host ended this session (Parsec %d).", host_disconnect_status);
                else
                    snprintf(detail, sizeof(detail), "%s (stage %d)",
                             status == 4 ? "No reachable direct UDP path" :
                             status == 7 ? "UDP send failed" :
                             status == 10 ? "Media session timed out" :
                             status == 12 ? "The audio and video stream stopped" :
                                            "Video stream did not start", status);
                frame_log("Native media failure stage %d", status);
                status_screen("Stream ended", detail, "B  Back to computers");
                wait_status_back();
            }
            if (stop_requested) {
                const u64 chord = HidNpadButton_Plus | HidNpadButton_Minus;
                while (appletMainLoop()) {
                    padUpdate(&pad);
                    if ((padGetButtons(&pad) & chord) != chord) {
                        stop_requested = false;
                        break;
                    }
                    svcSleepThread(8000000);
                }
            }
        } else if (error && !stop_requested) {
            frame_log("%s", error);
            account_error(error, -2);
        }
        online_clear(config, sizeof(config));
        ws_close(&connection);
    }
    if (media_fd >= 0)
        close(media_fd);
    media_fd = -1;
    if (media6_fd >= 0)
        close(media6_fd);
    media6_fd = -1;
}

static bool load_session(OnlineSession *session)
{
    FILE *file = fopen(SESSION_FILE, "r");
    if (!file)
        return false;
    char extra;
    int fields = fscanf(file, "%1023s %c", session->token, &extra);
    fclose(file);
    if (fields == 1)
        return true;
    online_clear(session, sizeof(*session));
    return false;
}

static bool save_session(const OnlineSession *session)
{
    int fd = open(SESSION_TEMP, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0)
        return false;
    FILE *file = fdopen(fd, "w");
    if (!file) {
        close(fd);
        unlink(SESSION_TEMP);
        return false;
    }
    bool written = fprintf(file, "%s\n", session->token) > 0;
    bool closed = fclose(file) == 0;
    if (written && closed && rename(SESSION_TEMP, SESSION_FILE) == 0)
        return true;
    unlink(SESSION_TEMP);
    return false;
}

static void forget_session(void)
{
    OnlineSession session = {0};
    bool loaded = load_session(&session);
    bool removed = unlink(SESSION_FILE) == 0 || errno == ENOENT;
    unlink(SESSION_TEMP);
    int status = 0;
    if (loaded) {
        if (R_SUCCEEDED(socketInitializeDefault())) {
            status = online_logout(&session);
            socketExit();
        } else {
            status = -1;
        }
    }
    online_clear(&session, sizeof(session));
    if (!removed || (loaded && status != 200 && status != 204 && status != 401)) {
        account_error(removed ? "Saved login removed. Parsec revocation unconfirmed"
                              : "Could not remove saved login from the SD card", status ? status : -1);
    }
}

static int prompt_login(OnlineSession *session)
{
    char email[255] = {0}, password[255] = {0}, code[32] = {0};
    int status = -3;
    bool entered = account_input("Parsec email", "Enter your Parsec email", "Next",
                                 email, sizeof(email), false) && *email &&
                   account_input("Parsec password", "Enter your Parsec password", "Next",
                                 password, sizeof(password), true) && *password &&
                   account_input("Two-factor code (optional)", "Leave blank if unused", "Sign in",
                                 code, sizeof(code), true);
    if (entered) {
        status_screen("Signing in", "Checking your Parsec account...", NULL);
        status = online_login(session, email, password, code);
    }
    online_clear(email, sizeof(email));
    online_clear(password, sizeof(password));
    online_clear(code, sizeof(code));
    return status;
}

static void show_computers(void)
{
    if (R_FAILED(socketInitializeDefault())) {
        account_error("Network setup failed", -1);
        return;
    }
    OnlineSession session = {0};
    bool cached = remember_login && load_session(&session);
    int status = cached ? 0 : prompt_login(&session);
    if (status == -3) {
        socketExit();
        return;
    }
    if (status) {
        account_error("Sign-in failed", status);
    } else {
        OnlineComputer computers[128];
        size_t count;
        status_screen("Computers", "Loading your list...", NULL);
        status = online_list(&session, computers, sizeof(computers) / sizeof(computers[0]), &count);
        if (cached && status == 401) {
            unlink(SESSION_FILE);
            online_clear(&session, sizeof(session));
            cached = false;
            status = prompt_login(&session);
            if (status == 0)
                status = online_list(&session, computers, sizeof(computers) / sizeof(computers[0]), &count);
        }
        if (!cached && status == 0 && remember_login)
            cached = save_session(&session);
        if (status == -3) {
            // The user canceled the replacement login.
        } else if (status) {
            account_error("Could not load computers", status);
        } else {
            size_t selected = 0;
            bool redraw = true;
            while (nx_running()) {
                if (redraw) {
                    size_t page = selected / 8 * 8;
                    menu_header("Parsec computers");
                    if (!count) {
                        if (ui_active())
                            ui_note("No computers were returned for this account.");
                        else
                            puts("    No computers were returned for this account.\n");
                    }
                    for (size_t i = page; i < count && i < page + 8; ++i)
                        screen_row(i == selected, computers[i].name, computers[i].peer[0] ? "" : "Unavailable");
                    if (count) {
                        char page_label[48];
                        snprintf(page_label, sizeof(page_label), "%zu of %zu computers", selected + 1, count);
                        if (ui_active())
                            ui_note(page_label);
                        else
                            printf("    %s\n", page_label);
                    }
                    screen_footer("A  Connect    +  Settings    X  Refresh    B  Back");
                    menu_present();
                    redraw = false;
                }
                u64 buttons = padGetButtonsDown(&pad);
                if (buttons & HidNpadButton_B)
                    break;
                if (buttons & HidNpadButton_Plus) {
                    show_settings(true);
                    redraw = true;
                } else if (buttons & HidNpadButton_X) {
                    size_t capacity = sizeof(computers) / sizeof(computers[0]);
                    OnlineComputer *refreshed = calloc(capacity, sizeof(*refreshed));
                    if (!refreshed) {
                        account_error("Could not allocate the computer list", -1);
                        redraw = true;
                        continue;
                    }
                    size_t refreshed_count = 0;
                    status_screen("Computers", "Refreshing your list...", NULL);
                    int refreshed_status = online_list(&session, refreshed,
                        capacity, &refreshed_count);
                    if (!refreshed_status) {
                        size_t next = 0;
                        if (count && computers[selected].peer[0]) {
                            for (size_t i = 0; i < refreshed_count; ++i)
                                if (!strcmp(computers[selected].peer, refreshed[i].peer)) {
                                    next = i;
                                    break;
                                }
                        }
                        memcpy(computers, refreshed, refreshed_count * sizeof(refreshed[0]));
                        count = refreshed_count;
                        selected = next;
                    } else {
                        account_error("Refresh failed", refreshed_status);
                    }
                    online_clear(refreshed, capacity * sizeof(*refreshed));
                    free(refreshed);
                    redraw = true;
                } else if ((buttons & HidNpadButton_A) && count) {
                    connect_computer(&session, &computers[selected]);
                    redraw = true;
                } else if ((buttons & HidNpadButton_Up) && selected) {
                    --selected;
                    redraw = true;
                } else if ((buttons & HidNpadButton_Down) && selected + 1 < count) {
                    ++selected;
                    redraw = true;
                }
                svcSleepThread(8000000);
            }
        }
        ui_close();
        online_clear(computers, sizeof(computers));
        if (!cached && session.token[0]) {
            int logout = online_logout(&session);
            if (logout != 200 && logout != 204)
                frame_log("Parsec did not confirm session revocation: %d", logout);
        }
    }
    online_clear(&session, sizeof(session));
    socketExit();
}

static const unsigned resolutions[] = {0, 720, 1080};
static const unsigned canvases[] = {0, 720, 1080, 1440};
static const unsigned bitrates[] = {0, 1, 8, 15, 25, 35, 50};
static const char *const resolution_labels[] = {"Auto", "720p", "1080p", "1440p (experimental)"};
static const char *const scaling_labels[] = {"Fit", "Integer", "Stretch", "Integer (crop)"};
static const char *const bitrate_labels[] = {
    "Host default", "Adaptive", "8 Mbps", "15 Mbps", "25 Mbps", "35 Mbps", "50 Mbps",
};

static unsigned option_index(const unsigned *values, unsigned count, unsigned value)
{
    for (unsigned i = 0; i < count; ++i)
        if (values[i] == value)
            return i;
    return 0;
}

static unsigned step_option(unsigned current, unsigned count, bool right)
{
    return (current + (right ? 1 : count - 1)) % count;
}

static void show_settings(bool session_active)
{
    enum { VIDEO, NETWORK, ACCOUNT, CONTROLS };
    const unsigned resolution_count = sizeof(resolutions) / sizeof(resolutions[0]);
    const unsigned canvas_count = sizeof(canvases) / sizeof(canvases[0]);
    const unsigned bitrate_count = sizeof(bitrates) / sizeof(bitrates[0]);
    unsigned page = VIDEO, row = 0;
    bool redraw = true;
    while (nx_running()) {
        unsigned resolution = option_index(resolutions, resolution_count, chosen_height);
        unsigned canvas = option_index(canvases, canvas_count, output_height);
        unsigned rate = option_index(bitrates, bitrate_count, chosen_rate);
        unsigned rows = page == VIDEO ? 5 : page == ACCOUNT || (page == NETWORK && chosen_rate == 1) ? 2 : 1;
        if (redraw) {
            menu_header("Settings");
            static const char *const tabs[] = {"Video", "Network", "Account", "Controls"};
            if (ui_active()) {
                ui_tabs(tabs, 4, page, session_active ? ACCOUNT : 4);
            } else {
                printf("    L   ");
                for (unsigned i = 0; i < 4; ++i)
                    if (!(session_active && i == ACCOUNT))
                        printf("%s %-9s " CONSOLE_RESET,
                               i == page ? CONSOLE_ESC(46m) CONSOLE_ESC(30m) : "", tabs[i]);
                puts("   R\n");
            }
            if (page == VIDEO) {
                screen_row(row == 0, "Stream resolution", resolution_labels[resolution]);
                screen_row(row == 1, "Output canvas", resolution_labels[canvas]);
                screen_row(row == 2, "Scaling", scaling_labels[scaling]);
                screen_row(row == 3, "Renderer", use_gpu ? "GPU (experimental)" : "CPU");
                screen_row(row == 4, "Gradient dither", gradient_dither ? "On (GPU)" : "Off");
            } else if (page == NETWORK) {
                screen_row(row == 0, "Bitrate", bitrate_labels[rate]);
                if (chosen_rate == 1) {
                    char ceiling[16];
                    snprintf(ceiling, sizeof(ceiling), "%u Mbps", adaptive_limit);
                    screen_row(row == 1, "Adaptive ceiling", ceiling);
                }
            } else if (page == ACCOUNT) {
                screen_row(row == 0, "Remember login", remember_login ? "On (token on SD)" : "Off");
                screen_row(row == 1, "Clear saved login", "A  Clear");
            } else {
                screen_row(false, "Toggle stats overlay", "Minus + Y");
                screen_row(false, "Xbox Home", "Minus + X");
                screen_row(false, "Adjust bitrate", "Minus + Left / Right");
                screen_row(false, "Toggle GPU dither", "Minus + Down");
                screen_row(false, "Toggle Joy-Con mouse", "Press both sticks");
                screen_row(false, "Leave stream", "Plus + Minus");
            }
            screen_footer("D-pad  Navigate / Change    L / R  Tabs    B  Back");
            menu_present();
            redraw = false;
        }
        u64 pressed = padGetButtonsDown(&pad);
        if (pressed & HidNpadButton_B)
            break;
        if (pressed & (HidNpadButton_L | HidNpadButton_R)) {
            bool right = (pressed & HidNpadButton_R) != 0;
            page = step_option(page, 4, right);
            if (session_active && page == ACCOUNT)
                page = step_option(page, 4, right);
            row = 0;
            redraw = true;
        } else if (pressed & (HidNpadButton_Up | HidNpadButton_Down)) {
            row = step_option(row, rows, (pressed & HidNpadButton_Down) != 0);
            redraw = true;
        } else if (page == ACCOUNT && row == 1 && (pressed & HidNpadButton_A)) {
            forget_session();
            redraw = true;
        } else if (pressed & (HidNpadButton_Left | HidNpadButton_Right)) {
            bool right = (pressed & HidNpadButton_Right) != 0;
            if (page == VIDEO) {
                switch (row) {
                    case 0: chosen_height = resolutions[step_option(resolution, resolution_count, right)]; break;
                    case 1: output_height = canvases[step_option(canvas, canvas_count, right)]; break;
                    case 2: scaling = (ScaleMode)step_option(scaling, 4, right); break;
                    case 3: use_gpu = !use_gpu; break;
                    case 4:
                        gradient_dither = !gradient_dither;
                        gpu_set_dither(gradient_dither);
                        break;
                }
            } else if (page == NETWORK) {
                if (row == 0)
                    chosen_rate = bitrates[step_option(rate, bitrate_count, right)];
                else
                    step_limit(right);
            } else if (page == ACCOUNT && row == 0) {
                if (remember_login)
                    forget_session();
                remember_login = !remember_login;
            }
            quality_changed = true;
            redraw = true;
        }
        svcSleepThread(8000000);
    }
    if (quality_changed)
        save_quality();
}

static const Connection *show_home(const Connection *connections, unsigned count)
{
    unsigned row = 0;
    bool redraw = true;
    while (nx_running()) {
        if (redraw) {
            menu_header("Connect");
            screen_row(row == 0, "Parsec computers", "Sign in or browse");
            screen_row(row == 1, "Settings", "Video, network, account");
            for (unsigned i = 0; i < count; ++i)
                screen_row(row == i + 2, connections[i].name, "Signaling helper");
            screen_footer("A  Open    X  Computers    +  Settings    B  Exit");
            menu_present();
            redraw = false;
        }
        u64 pressed = padGetButtonsDown(&pad);
        if (pressed & HidNpadButton_B)
            break;
        if ((pressed & HidNpadButton_X) || ((pressed & HidNpadButton_A) && row == 0)) {
            show_computers();
            redraw = true;
        } else if ((pressed & HidNpadButton_Plus) || ((pressed & HidNpadButton_A) && row == 1)) {
            show_settings(false);
            redraw = true;
        } else if (pressed & HidNpadButton_A) {
            frame_set_output(output_height ? output_height : chosen_height, scaling);
            frame_prefer_gpu(use_gpu);
            return &connections[row - 2];
        } else if (pressed & (HidNpadButton_Up | HidNpadButton_Down)) {
            row = step_option(row, count + 2, (pressed & HidNpadButton_Down) != 0);
            redraw = true;
        }
        svcSleepThread(8000000);
    }
    return NULL;
}

int main(void)
{
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    padInitializeDefault(&pad);
    hidInitializeTouchScreen();
    hidInitializeKeyboard();
    FILE *log = fopen(CONFIG_DIR "video.log", "w");
    if (log)
        fclose(log);
    frame_log("Live video started");
    mouse_open();
    load_quality();

    Connection connections[3];
    unsigned count = 0;
    if (load_connection(&connections[count], CONFIG_DIR "deck.txt", "Steam Deck"))
        ++count;
    if (load_connection(&connections[count], CONFIG_DIR "mac.txt", "Mac"))
        ++count;
    if (load_connection(&connections[count], CONFIG_DIR "settings.txt", "Default"))
        ++count;

    const Connection *selected = show_home(connections, count);
    if (selected) {
        char detail[96];
        snprintf(detail, sizeof(detail), "Waiting for %s signaling...", selected->name);
        status_screen("Connecting", detail, "Plus + Minus  Cancel");
        Result result = socketInitializeDefault();
        if (R_SUCCEEDED(result)) {
            attempt(selected->local, selected->helper, selected->key);
            if (media_fd >= 0)
                close(media_fd);
            socketExit();
        } else {
            frame_log("Socket initialization failed: 0x%x", result);
        }
        if (!stop_requested) {
            status_screen("Connection ended", "See video.log for details.", "B  Exit");
            wait_status_back();
        }
    }
    if (quality_changed)
        save_quality();
    ui_shutdown();
    mouse_close();
    return 0;
}
