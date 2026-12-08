#include "frame.h"
#include "annexb.h"
#include "pixels.h"
#include "gpu.h"
#include "hud.h"
#include "ui.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <switch.h>
#include <switch2/video/decoder.h>

#define TOUCH_WIDTH 1280U
#define TOUCH_HEIGHT 720U
#define MAX_DIMENSION 1920U
#define MAX_PARAMETER_SET 4096U
#define LOG_PATH "sdmc:/switch/parsec-direct/video.log"

typedef struct {
    uint8_t *nv12;
    size_t capacity;
    unsigned width;
    unsigned height;
    uint64_t ready_tick;
    uint64_t sample_ns;
    uint64_t decoded_tick;
} Picture;

static unsigned display_width = 1280;
static unsigned display_height = 720;
static ScaleMode scale_mode;
static bool prefer_gpu = true;

void frame_prefer_gpu(bool enabled)
{
    prefer_gpu = enabled;
}
#define MAX_OUTPUT_WIDTH 2560U

void frame_set_output(unsigned height, ScaleMode scaling)
{
    display_height = height == 1440 || height == 1080 ? height : 720U;
    display_width = display_height * 16 / 9;
    scale_mode = scaling;
}

static Mutex log_lock;

static struct {
    uint8_t sps[MAX_PARAMETER_SET];
    uint8_t pps[MAX_PARAMETER_SET];
    size_t sps_size;
    size_t pps_size;
    uint32_t generation;
    bool has_generation;
    bool noted_wait;
    Picture pictures[3];
    Mutex lock;
    CondVar ready;
    Thread presenter;
    bool presenter_started;
    bool display_initialized;
    bool quitting;
    bool failed;
    int pending;
    int reading;
    uint64_t replaced;
    uint64_t presented;
    unsigned displayed_width;
    unsigned displayed_height;
    VideoDecoder decoder;
    Framebuffer framebuffer;
    bool decoder_open;
    bool framebuffer_open;
    bool gpu_open;
    unsigned width;
    unsigned height;
    uint64_t shown;
    uint64_t previous_count;
    uint64_t last_report;
    double wait_ms;
    double convert_ms;
    double submit_ms;
    double picture_age_ms;
    double sample_age_ms;
    double sample_max_ms;
    double decode_wait_ms;
    double copy_ms;
    double presenter_wait_ms;
    double render_submit_ms;
    unsigned sample_count;
    uint64_t submit_timestamps[16];
    unsigned submit_index;
    unsigned decoded_with_newer[3];
    unsigned unmatched_timestamps;
    unsigned rounded_timestamps;
    unsigned b_slice_frames;
    unsigned submitted_frames;
} view;

void frame_log(const char *format, ...)
{
    mutexLock(&log_lock);
    FILE *file = fopen(LOG_PATH, "a");
    if (!file) {
        mutexUnlock(&log_lock);
        return;
    }
    va_list args;
    va_start(args, format);
    vfprintf(file, format, args);
    va_end(args);
    fputc('\n', file);
    fclose(file);
    mutexUnlock(&log_lock);
}

static bool copy_frame(const VideoFrame *frame, uint64_t decoded_tick)
{
    unsigned width = frame->width;
    unsigned height = frame->height;
    if (width < 2 || height < 2 || (width & 1U) || (height & 1U) ||
        width > MAX_DIMENSION || height > MAX_DIMENSION ||
        !frame->planes[0] || !frame->planes[1] ||
        frame->pitches[0] < width || frame->pitches[1] < width)
        return false;
    mutexLock(&view.lock);
    int slot = 0;
    while (slot == view.reading || slot == view.pending)
        ++slot;
    mutexUnlock(&view.lock);
    Picture *picture = &view.pictures[slot];

    size_t luma_size = (size_t)width * height;
    size_t size = luma_size + luma_size / 2;
    if (size > picture->capacity) {
        uint8_t *bytes = realloc(picture->nv12, size);
        if (!bytes)
            return false;
        picture->nv12 = bytes;
        picture->capacity = size;
    }
    picture->width = width;
    picture->height = height;
    for (unsigned row = 0; row < height; ++row)
        memcpy(picture->nv12 + row * width, frame->planes[0] + row * frame->pitches[0], width);
    for (unsigned row = 0; row < height / 2; ++row)
        memcpy(picture->nv12 + luma_size + row * width,
               frame->planes[1] + row * frame->pitches[1], width);

    picture->decoded_tick = decoded_tick;
    picture->sample_ns = frame->timestamp_ns > 0 ? (uint64_t)frame->timestamp_ns : 0;
    picture->ready_tick = armGetSystemTick();
    mutexLock(&view.lock);
    view.replaced += (view.pending >= 0);
    view.pending = slot;
    condvarWakeOne(&view.ready);
    mutexUnlock(&view.lock);
    return true;
}

static void report_error(const char *stage, Result result)
{
    frame_log("%s failed: 0x%x", stage, result);
}

static void present_loop(void *unused);

static bool open_presenter_backend(void)
{
    if (prefer_gpu) {
        frame_log("Starting experimental GPU presenter");
        view.gpu_open = gpu_open(display_width, display_height);
        if (view.gpu_open)
            return true;
        frame_log("GPU unavailable; falling back to CPU presenter");
    }
    Result result = framebufferCreate(&view.framebuffer, nwindowGetDefault(),
                                      display_width, display_height, PIXEL_FORMAT_RGBA_8888, 2);
    if (R_FAILED(result)) {
        frame_log("framebufferCreate before decoder failed: 0x%x", result);
        return false;
    }
    view.framebuffer_open = true;
    result = framebufferMakeLinear(&view.framebuffer);
    if (R_FAILED(result))
        frame_log("framebufferMakeLinear before decoder failed: 0x%x", result);
    return R_SUCCEEDED(result);
}

static bool display_open(void)
{
    if (view.presenter_started)
        return !view.failed;

    ui_suspend();
    mutexInit(&view.lock);
    condvarInit(&view.ready);
    view.reading = view.pending = -1;
    Result result = threadCreate(&view.presenter, present_loop, NULL, NULL, 0x20000, 0x2c, -2);
    if (R_FAILED(result)) {
        frame_log("Display thread create failed: 0x%x", result);
        return false;
    }
    result = threadStart(&view.presenter);
    if (R_FAILED(result)) {
        frame_log("Display thread start failed: 0x%x", result);
        threadClose(&view.presenter);
        return false;
    }
    view.presenter_started = true;
    mutexLock(&view.lock);
    while (!view.display_initialized) {
        result = condvarWait(&view.ready, &view.lock);
        if (R_FAILED(result)) {
            mutexUnlock(&view.lock);
            return false;
        }
    }
    bool ready = !view.failed;
    mutexUnlock(&view.lock);
    return ready;
}

static bool decoder_open(unsigned width, unsigned height)
{
    if (!width || !height || width > MAX_DIMENSION || height > MAX_DIMENSION)
        return false;
    static const uint8_t start[] = {0, 0, 0, 1};
    uint8_t config[2 * (MAX_PARAMETER_SET + sizeof(start))];
    size_t pps_offset = sizeof(start) + view.sps_size;
    memcpy(config, start, sizeof(start));
    memcpy(config + sizeof(start), view.sps, view.sps_size);
    memcpy(config + pps_offset, start, sizeof(start));
    memcpy(config + pps_offset + sizeof(start), view.pps, view.pps_size);
    const VideoDecoderConfig settings = {
        .codec = ViddecCodec_H264,
        .width = width,
        .height = height,
        .image_count = 4,
        .frame_rate = 60,
        .tiling = ViddecTilingMode_PitchLinear,
        .max_sample_size = 2U * 1024U * 1024U,
        .codec_config = config,
        .codec_config_size = pps_offset + sizeof(start) + view.pps_size,
    };
    if (!display_open())
        return false;
    Result result = videoDecoderCreate(&view.decoder, &settings);
    if (R_FAILED(result)) {
        report_error("videoDecoderCreate", result);
        return false;
    }
    view.decoder_open = true;
    view.width = width;
    view.height = height;
    frame_log("Hardware decoder opened %ux%u SPS=%zu PPS=%zu", width, height,
              view.sps_size, view.pps_size);
    return true;
}

void frame_reset(void)
{
    if (view.decoder_open) {
        uint64_t start = armGetSystemTick();
        videoDecoderClose(&view.decoder);
        double elapsed = (armGetSystemTick() - start) * 1000.0 / armGetSystemTickFreq();
        frame_log("Decoder close: %.2f ms", elapsed);
        view.decoder_open = false;
        memset(view.submit_timestamps, 0, sizeof(view.submit_timestamps));
        view.submit_index = 0;
    }
}

int frame_receive(const uint8_t *unit, size_t bytes, unsigned width, unsigned height,
                  uint32_t generation)
{
    if (!view.has_generation || view.generation != generation) {
        frame_reset();
        view.has_generation = true;
        view.generation = generation;
        view.sps_size = 0;
        view.pps_size = 0;
        view.noted_wait = false;
    }
    bool idr = false;
    bool picture = false;
    bool b_slice = false;
    size_t position = 0;
    Nal nal;
    while (annexb_next(unit, bytes, &position, &nal)) {
        if (nal.type == 7) {
            view.sps_size = nal.size <= sizeof(view.sps) ? nal.size : 0;
            memcpy(view.sps, nal.data, view.sps_size);
        } else if (nal.type == 8) {
            view.pps_size = nal.size <= sizeof(view.pps) ? nal.size : 0;
            memcpy(view.pps, nal.data, view.pps_size);
        } else if (nal.type >= 1 && nal.type <= 5) {
            picture = true;
            idr |= nal.type == 5;
            b_slice |= annexb_b_slice(&nal);
        }
    }
    if (!picture)
        return 0;
    if (view.decoder_open && (width != view.width || height != view.height))
        frame_reset();
    if (!view.decoder_open) {
        if (!idr || !view.sps_size || !view.pps_size) {
            if (idr && !view.noted_wait) {
                frame_log("IDR arrived without usable parameter sets");
                view.noted_wait = true;
            }
            return 1;
        }
        if (!decoder_open(width, height))
            return -1;
    }
    if (bytes > 2U * 1024U * 1024U) {
        frame_log("Oversized access unit: %zu bytes", bytes);
        frame_reset();
        return 1;
    }
    uint64_t timestamp = armTicksToNs(armGetSystemTick());
    Result result = videoDecoderSubmit(&view.decoder, unit, bytes, (s64)timestamp,
                                       false, 2000000ULL);
    if (R_FAILED(result)) {
        report_error("videoDecoderSubmit", result);
        frame_reset();
        return 1;
    }
    view.submit_timestamps[view.submit_index++ % 16] = timestamp;
    ++view.submitted_frames;
    if (b_slice)
        ++view.b_slice_frames;
    return 0;
}

static void fit(unsigned width, unsigned height, unsigned *out_width, unsigned *out_height,
                unsigned *crop_top, unsigned *source_height)
{
    *crop_top = 0;
    *source_height = height;
    *out_width = display_width;
    if (scale_mode == SCALE_STRETCH) {
        *out_height = display_height;
        return;
    }
    if (scale_mode == SCALE_INTEGER || scale_mode == SCALE_INTEGER_CROP) {
        unsigned horizontal = display_width / width;
        unsigned vertical = display_height / height;
        // Only crop modest aspect mismatches when it enables a whole-number upscale.
        if (scale_mode == SCALE_INTEGER_CROP && horizontal >= 2 && horizontal > vertical) {
            unsigned visible = display_height / horizontal;
            if (visible && visible < height && visible * 5 >= height * 4) {
                *crop_top = (height - visible) / 2;
                *source_height = visible;
                vertical = horizontal;
            }
        }
        unsigned factor = horizontal < vertical ? horizontal : vertical;
        if (factor) {
            *out_width = width * factor;
            *out_height = *source_height * factor;
            return;
        }
    }
    *out_height = height * display_width / width;
    if (*out_height > display_height) {
        *out_height = display_height;
        *out_width = width * display_height / height;
    }
}

bool frame_touch_position(unsigned x, unsigned y, bool dragging,
                          unsigned *remote_x, unsigned *remote_y)
{
    if (!view.presenter_started)
        return false;
    mutexLock(&view.lock);
    unsigned width = view.displayed_width, height = view.displayed_height;
    mutexUnlock(&view.lock);
    if (!width || !height)
        return false;
    if (x >= TOUCH_WIDTH)
        x = TOUCH_WIDTH - 1;
    if (y >= TOUCH_HEIGHT)
        y = TOUCH_HEIGHT - 1;
    x = x * (display_width - 1) / (TOUCH_WIDTH - 1);
    y = y * (display_height - 1) / (TOUCH_HEIGHT - 1);
    unsigned fitted_width, fitted_height, crop_top, source_height;
    fit(width, height, &fitted_width, &fitted_height, &crop_top, &source_height);
    if (!fitted_width || !fitted_height)
        return false;
    unsigned left = (display_width - fitted_width) / 2, top = (display_height - fitted_height) / 2;
    unsigned right = left + fitted_width - 1, bottom = top + fitted_height - 1;
    if (!dragging && (x < left || x > right || y < top || y > bottom))
        return false;
    x = x < left ? left : x > right ? right : x;
    y = y < top ? top : y > bottom ? bottom : y;
    *remote_x = fitted_width > 1 ? (x - left) * (width - 1) / (fitted_width - 1) : 0;
    *remote_y = crop_top + (fitted_height > 1 ?
                           (y - top) * (source_height - 1) / (fitted_height - 1) : 0);
    return true;
}

static void render_pixels(const Picture *picture, uint8_t *pixels, u32 stride,
                          unsigned output_width, unsigned output_height,
                          unsigned crop_top, unsigned source_height)
{
    unsigned width = picture->width;
    unsigned height = picture->height;

    unsigned left = (display_width - output_width) / 2;
    unsigned top = (display_height - output_height) / 2;
    unsigned columns[MAX_OUTPUT_WIDTH];
    const bool double_x = output_width == width * 2;
    const unsigned conversion_width = double_x ? width : output_width;
    uint32_t converted_line[MAX_DIMENSION];
    for (unsigned x = 0; x < conversion_width; ++x)
        columns[x] = x * width / conversion_width;
    PixelGather gathers[MAX_OUTPUT_WIDTH / 8];
    for (unsigned x = 0; x + 8 <= conversion_width; x += 8)
        gathers[x / 8] = pixel_gather(columns + x, width);
    unsigned previous_y = height;
    const uint8_t *uv = picture->nv12 + width * height;
    for (unsigned row = 0; row < display_height; ++row) {
        uint32_t *destination = (uint32_t *)(pixels + row * stride);
        if (row < top || row >= top + output_height) {
            for (unsigned x = 0; x < display_width; ++x)
                destination[x] = 0xff000000U;
            continue;
        }
        unsigned y = crop_top + (row - top) * source_height / output_height;
        if (y == previous_y) {
            memcpy(destination, pixels + (row - 1) * stride, display_width * sizeof(*destination));
            continue;
        }
        previous_y = y;
        const uint8_t *luma = picture->nv12 + y * width;
        const uint8_t *chroma = uv + (y / 2) * width;
        for (unsigned x = 0; x < left; ++x)
            destination[x] = 0xff000000U;
        uint32_t *line = double_x ? converted_line : destination + left;
        unsigned x = 0;
        for (; x + 8 <= conversion_width; x += 8) {
            PixelGather gather = gathers[x / 8];
            if (gather.base != width) {
                rgba_gather((uint8_t *)(line + x), luma, chroma, gather);
                continue;
            }
            uint8_t y8[8], u8[8], v8[8];
            for (unsigned lane = 0; lane < 8; ++lane) {
                unsigned source = columns[x + lane];
                y8[lane] = luma[source];
                u8[lane] = chroma[source & ~1U];
                v8[lane] = chroma[(source & ~1U) + 1];
            }
            rgba_eight((uint8_t *)(line + x), y8, u8, v8);
        }
        for (; x < conversion_width; ++x) {
            unsigned source = columns[x];
            unsigned pair = source & ~1U;
            line[x] = rgba_pixel(luma[source], chroma[pair], chroma[pair + 1]);
        }
        if (double_x) {
            for (unsigned source = 0; source < conversion_width; ++source) {
                destination[left + source * 2] = line[source];
                destination[left + source * 2 + 1] = line[source];
            }
        }
        for (unsigned x = left + output_width; x < display_width; ++x)
            destination[x] = 0xff000000U;
    }
}

static bool present_picture(const Picture *picture, uint8_t *pixels, u32 stride,
                            uint64_t begin, uint64_t acquired)
{
    const uint64_t render_start = armGetSystemTick();
    unsigned width = picture->width, height = picture->height;
    unsigned output_width, output_height, crop_top, source_height;
    fit(width, height, &output_width, &output_height, &crop_top, &source_height);
    if (view.gpu_open) {
        unsigned left = (display_width - output_width) / 2;
        unsigned bottom = (display_height - output_height + 1) / 2;
        if (!view.shown)
            frame_log("First GPU draw: source=%ux%u image=%ux%u left=%u bottom=%u canvas=%ux%u",
                      width, height, output_width, output_height, left, bottom, display_width, display_height);
        if (!gpu_draw(picture->nv12, width, height, crop_top, source_height, left, bottom,
                      output_width, output_height))
            return false;
    } else {
        render_pixels(picture, pixels, stride, output_width, output_height, crop_top, source_height);
        uint8_t overlay[HUD_WIDTH * HUD_HEIGHT];
        if (hud_snapshot(overlay)) {
            for (unsigned y = 0; y < HUD_HEIGHT * HUD_SCALE; ++y) {
                uint32_t *row = (uint32_t *)(pixels + (HUD_MARGIN + y) * stride) + HUD_MARGIN;
                for (unsigned x = 0; x < HUD_WIDTH * HUD_SCALE; ++x) {
                    uint32_t tone = overlay[(y / HUD_SCALE) * HUD_WIDTH + x / HUD_SCALE];
                    row[x] = 0xff000000U | tone * 0x010101U;
                }
            }
        }
    }
    uint64_t converted = armGetSystemTick();
    bool ok = true;
    if (view.gpu_open)
        ok = gpu_present();
    else
        framebufferEnd(&view.framebuffer);
    if (!ok)
        return false;
    const uint64_t submitted = armGetSystemTick();
    const double to_ms = 1000.0 / armGetSystemTickFreq();
    view.wait_ms += (acquired - begin) * to_ms;
    view.convert_ms += (converted - acquired) * to_ms;
    view.submit_ms += (submitted - converted) * to_ms;
    view.picture_age_ms += (submitted - picture->ready_tick) * to_ms;
    uint64_t now = armTicksToNs(submitted);
    uint64_t decoded_ns = armTicksToNs(picture->decoded_tick);
    if (picture->sample_ns && picture->sample_ns <= decoded_ns &&
        picture->decoded_tick <= picture->ready_tick && picture->ready_tick <= render_start) {
        double age = (now - picture->sample_ns) / 1e6;
        view.sample_age_ms += age;
        if (age > view.sample_max_ms)
            view.sample_max_ms = age;
        view.decode_wait_ms += (decoded_ns - picture->sample_ns) / 1e6;
        view.copy_ms += (picture->ready_tick - picture->decoded_tick) * to_ms;
        view.presenter_wait_ms += (render_start - picture->ready_tick) * to_ms;
        view.render_submit_ms += (submitted - render_start) * to_ms;
        ++view.sample_count;
    }
    ++view.shown;
    if (view.shown == 1) {
        frame_log("First frame presented: source=%ux%u crop_top=%u visible_height=%u image=%ux%u canvas=%ux%u",
                  width, height, crop_top, source_height, output_width, output_height,
                  display_width, display_height);
        view.last_report = now;
        view.previous_count = 1;
        view.wait_ms = view.convert_ms = view.submit_ms = view.picture_age_ms = 0;
        view.sample_age_ms = view.sample_max_ms = view.decode_wait_ms = 0;
        view.copy_ms = view.presenter_wait_ms = view.render_submit_ms = 0;
        view.sample_count = 0;
    } else if (now - view.last_report >= 5000000000ULL) {
        double fps = (view.shown - view.previous_count) * 1e9 / (now - view.last_report);
        frame_log("Presented %llu frames (%.1f fps over last interval)",
                  (unsigned long long)view.shown, fps);
        double frames = (double)(view.shown - view.previous_count);
        frame_log("Display avg ms: acquire=%.2f convert=%.2f submit=%.2f",
                  view.wait_ms / frames, view.convert_ms / frames, view.submit_ms / frames);
        frame_log("Decoded picture ready to submit (newest after buffer wait): %.2f ms average",
                  view.picture_age_ms / frames);
        if (view.sample_count) {
            double samples = view.sample_count;
            frame_log("Frame latency ms: decoder wait=%.2f copy=%.2f presenter wait=%.2f render+submit=%.2f",
                      view.decode_wait_ms / samples, view.copy_ms / samples,
                      view.presenter_wait_ms / samples, view.render_submit_ms / samples);
            frame_log("Decoder submit to display submit: %.2f ms average, %.2f ms max (%u samples)",
                      view.sample_age_ms / samples, view.sample_max_ms, view.sample_count);
        }
        view.wait_ms = view.convert_ms = view.submit_ms = view.picture_age_ms = 0;
        view.sample_age_ms = view.sample_max_ms = view.decode_wait_ms = 0;
        view.copy_ms = view.presenter_wait_ms = view.render_submit_ms = 0;
        view.sample_count = 0;
        view.last_report = now;
        view.previous_count = view.shown;
    }
    return true;
}

static void present_loop(void *unused)
{
    (void)unused;
    bool ready = open_presenter_backend();
    if (ready)
        frame_log("Video presenter thread ready at %ux%u (%s)",
                  display_width, display_height, view.gpu_open ? "GPU" : "CPU");
    mutexLock(&view.lock);
    view.failed = !ready;
    view.display_initialized = true;
    condvarWakeOne(&view.ready);
    while (ready && !view.quitting) {
        if (view.pending < 0) {
            Result result = condvarWait(&view.ready, &view.lock);
            if (R_FAILED(result)) {
                view.failed = true;
                break;
            }
            continue;
        }
        // The older pending picture may be replaced while VI waits for a buffer.
        mutexUnlock(&view.lock);
        uint64_t begin = armGetSystemTick();
        u32 stride = 0;
        uint8_t *pixels = view.gpu_open ? NULL : framebufferBegin(&view.framebuffer, &stride);
        uint64_t acquired = armGetSystemTick();
        mutexLock(&view.lock);
        if (!view.gpu_open && !pixels) {
            view.failed = true;
            frame_log("framebufferBegin returned no buffer");
            break;
        }
        if (view.quitting) {
            mutexUnlock(&view.lock);
            if (pixels) {
                memset(pixels, 0, (size_t)stride * display_height);
                framebufferEnd(&view.framebuffer);
            }
            mutexLock(&view.lock);
            break;
        }
        view.reading = view.pending;
        view.pending = -1;
        mutexUnlock(&view.lock);
        bool ok = present_picture(&view.pictures[view.reading], pixels, stride, begin, acquired);
        mutexLock(&view.lock);
        if (!ok) {
            view.failed = true;
            view.reading = -1;
            break;
        }
        view.displayed_width = view.pictures[view.reading].width;
        view.displayed_height = view.pictures[view.reading].height;
        view.reading = -1;
        ++view.presented;
    }
    mutexUnlock(&view.lock);
    if (view.gpu_open) {
        frame_log("Closing GPU presenter");
        gpu_close();
        frame_log("GPU presenter closed");
    }
}

uint64_t frame_presented(void)
{
    if (!view.presenter_started)
        return 0;
    mutexLock(&view.lock);
    uint64_t count = view.presented;
    mutexUnlock(&view.lock);
    return count;
}

static void note_decode_order(const VideoFrame *frame)
{
    if (frame->timestamp_ns <= 0) {
        ++view.unmatched_timestamps;
        return;
    }
    uint64_t timestamp = (uint64_t)frame->timestamp_ns;
    unsigned count = view.submit_index < 16 ? view.submit_index : 16;
    unsigned best = count;
    uint64_t best_delta = 2000001, second = UINT64_MAX;
    for (unsigned later = 0; later < count; ++later) {
        unsigned slot = (view.submit_index - 1 - later) % 16;
        uint64_t submitted = view.submit_timestamps[slot];
        uint64_t delta = submitted > timestamp ? submitted - timestamp : timestamp - submitted;
        if (delta < best_delta) {
            second = best_delta;
            best = later;
            best_delta = delta;
        } else if (delta < second) {
            second = delta;
        }
    }
    if (best == count || (best_delta && second <= best_delta + 250000)) {
        ++view.unmatched_timestamps;
        return;
    }
    if (best_delta)
        ++view.rounded_timestamps;
    ++view.decoded_with_newer[best < 2 ? best : 2];
}

uint64_t frame_replaced(void)
{
    if (!view.presenter_started)
        return 0;
    mutexLock(&view.lock);
    uint64_t count = view.replaced;
    mutexUnlock(&view.lock);
    return count;
}

int frame_tick(void)
{
    if (view.presenter_started) {
        mutexLock(&view.lock);
        bool failed = view.failed;
        mutexUnlock(&view.lock);
        if (failed)
            return -1;
    }
    if (!view.decoder_open)
        return 0;
    VideoFrame latest = {0};
    uint64_t decoded_tick = 0;
    bool held = false;
    for (unsigned count = 0; count < 4; ++count) {
        VideoFrame next = {0};
        Result result = videoDecoderGetFrame(&view.decoder, &next, 0);
        if (R_VALUE(result) == KERNELRESULT(TimedOut))
            break;
        if (R_FAILED(result)) {
            if (held)
                videoDecoderReleaseFrame(&view.decoder, &latest);
            report_error("videoDecoderGetFrame", result);
            frame_reset();
            return 2;
        }
        decoded_tick = armGetSystemTick();
        note_decode_order(&next);
        if (held)
            videoDecoderReleaseFrame(&view.decoder, &latest);
        latest = next;
        held = true;
    }
    if (!held)
        return 0;
    bool copied = copy_frame(&latest, decoded_tick);
    videoDecoderReleaseFrame(&view.decoder, &latest);
    if (!copied) {
        frame_log("Decoded NV12 frame could not be copied");
        return -1;
    }
    return 1;
}

void frame_close(void)
{
    if (view.presenter_started) {
        mutexLock(&view.lock);
        view.quitting = true;
        condvarWakeOne(&view.ready);
        mutexUnlock(&view.lock);
        threadWaitForExit(&view.presenter);
        threadClose(&view.presenter);
    }
    frame_reset();
    if (view.framebuffer_open)
        framebufferClose(&view.framebuffer);
    for (unsigned slot = 0; slot < 3; ++slot)
        free(view.pictures[slot].nv12);
    frame_log("Session finished: %llu presented, %llu replaced before display",
              (unsigned long long)view.shown, (unsigned long long)view.replaced);
    if (view.submitted_frames) {
        frame_log("Decoder order: newer submitted=0:%u 1:%u 2+:%u rounded=%u unmatched=%u",
                  view.decoded_with_newer[0], view.decoded_with_newer[1],
                  view.decoded_with_newer[2], view.rounded_timestamps, view.unmatched_timestamps);
        frame_log("H.264 access units: submitted=%u with B slices=%u",
                  view.submitted_frames, view.b_slice_frames);
    }
    memset(&view, 0, sizeof(view));
}
