// camera3 device on top of the stock Samsung Camera1 HAL.
//
// The framework would otherwise run the rear camera as a LEGACY device. This
// adapter declares LIMITED capabilities, translates capture requests into
// Camera1 parameters, feeds preview-stream frames into the camera3 output
// buffers and captures JPEG through take_picture with ZSL preview kept alive.
#define LOG_TAG "A3Camera3"

#include "Camera3Hal1.h"

#include <camera/CameraMetadata.h>
#include <camera/CameraParameters.h>
#include <cutils/properties.h>
#include <log/log.h>
#include <sync/sync.h>
#include <sys/mman.h>
#include <unistd.h>
#include <ui/GraphicBuffer.h>
#include <ui/GraphicBufferMapper.h>
#include <utils/Timers.h>

#include <csetjmp>
#include <cstdio>
extern "C" {
#include <jpeglib.h>
}

#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using android::CameraMetadata;
using android::CameraParameters;
using android::GraphicBuffer;
using android::GraphicBufferMapper;
using android::sp;

namespace a3cam {
namespace {

using Sizes = std::vector<std::pair<int32_t, int32_t>>;

// Per-camera facts, from the stock Camera1 capability strings.
struct CameraSpec {
    uint8_t facing;
    int32_t orientation;
    int32_t activeW, activeH;
    float physW, physH;  // mm, 1.12 um pixels
    float focal, aperture, minFocus;
    bool af, flash, hdr;
    int32_t maxFaces;
    Sizes preview, picture;
};
const CameraSpec kRear = {
    ANDROID_LENS_FACING_BACK, 90, 3264, 2448, 3.68f, 2.76f, 3.30f, 2.4f, 10.0f, true, true, true, 2,
    {{1920, 1080}, {1440, 1080}, {1280, 720}, {960, 720}, {960, 540}, {800, 480},
     {720, 540}, {720, 480}, {640, 480}, {352, 288}, {320, 240}, {176, 144}},
    {{3264, 2448}, {3264, 1836}, {2560, 1920}, {2560, 1440}, {2048, 1536}, {2048, 1152},
     {1920, 1080}, {1600, 1200}, {1280, 960}, {1280, 720}, {640, 480}, {320, 240}}};
const CameraSpec kFront = {
    ANDROID_LENS_FACING_FRONT, 270, 2576, 1932, 2.89f, 2.16f, 1.92f, 2.2f, 0.0f, false, false, true, 2,
    {{1920, 1080}, {1440, 1080}, {1280, 720}, {960, 720}, {720, 720}, {720, 480},
     {640, 480}, {352, 288}, {320, 240}, {176, 144}},
    {{2576, 1932}, {2560, 1920}, {1920, 1920}, {2560, 1440}, {2048, 1536}, {2048, 1152},
     {1920, 1080}, {1440, 1080}, {1280, 960}, {1280, 720}, {1024, 768}, {640, 480}, {320, 240}}};
const CameraSpec &specFor(int id) { return id == 0 ? kRear : kFront; }
const int32_t kFpsRanges[] = {15, 30, 30, 30, 7, 30, 24, 24};
constexpr int64_t kFrame30 = 33333333LL;
constexpr int64_t kJpegStall = 300000000LL;
constexpr int32_t kJpegMax = 6 * 1024 * 1024;
constexpr uint32_t kPipelineDepth = 4;
constexpr float kMaxZoom = 4.0f;

bool isPreviewSize(const CameraSpec &S, int w, int h) {
    for (auto [pw, ph] : S.preview) if (pw == w && ph == h) return true;
    return false;
}

struct NameMap { uint8_t value; const char *name; };
const NameMap kAfModes[] = {
    {ANDROID_CONTROL_AF_MODE_OFF, CameraParameters::FOCUS_MODE_INFINITY},
    {ANDROID_CONTROL_AF_MODE_AUTO, CameraParameters::FOCUS_MODE_AUTO},
    {ANDROID_CONTROL_AF_MODE_MACRO, CameraParameters::FOCUS_MODE_MACRO},
    {ANDROID_CONTROL_AF_MODE_CONTINUOUS_VIDEO, CameraParameters::FOCUS_MODE_CONTINUOUS_VIDEO},
    {ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE, CameraParameters::FOCUS_MODE_CONTINUOUS_PICTURE}};
const NameMap kAwbModes[] = {
    {ANDROID_CONTROL_AWB_MODE_AUTO, CameraParameters::WHITE_BALANCE_AUTO},
    {ANDROID_CONTROL_AWB_MODE_INCANDESCENT, CameraParameters::WHITE_BALANCE_INCANDESCENT},
    {ANDROID_CONTROL_AWB_MODE_FLUORESCENT, CameraParameters::WHITE_BALANCE_FLUORESCENT},
    {ANDROID_CONTROL_AWB_MODE_WARM_FLUORESCENT, CameraParameters::WHITE_BALANCE_WARM_FLUORESCENT},
    {ANDROID_CONTROL_AWB_MODE_DAYLIGHT, CameraParameters::WHITE_BALANCE_DAYLIGHT},
    {ANDROID_CONTROL_AWB_MODE_CLOUDY_DAYLIGHT, CameraParameters::WHITE_BALANCE_CLOUDY_DAYLIGHT},
    {ANDROID_CONTROL_AWB_MODE_TWILIGHT, CameraParameters::WHITE_BALANCE_TWILIGHT},
    {ANDROID_CONTROL_AWB_MODE_SHADE, CameraParameters::WHITE_BALANCE_SHADE}};
const NameMap kEffects[] = {
    {ANDROID_CONTROL_EFFECT_MODE_OFF, CameraParameters::EFFECT_NONE},
    {ANDROID_CONTROL_EFFECT_MODE_MONO, CameraParameters::EFFECT_MONO},
    {ANDROID_CONTROL_EFFECT_MODE_NEGATIVE, CameraParameters::EFFECT_NEGATIVE},
    {ANDROID_CONTROL_EFFECT_MODE_SOLARIZE, CameraParameters::EFFECT_SOLARIZE},
    {ANDROID_CONTROL_EFFECT_MODE_SEPIA, CameraParameters::EFFECT_SEPIA},
    {ANDROID_CONTROL_EFFECT_MODE_POSTERIZE, CameraParameters::EFFECT_POSTERIZE},
    {ANDROID_CONTROL_EFFECT_MODE_WHITEBOARD, CameraParameters::EFFECT_WHITEBOARD},
    {ANDROID_CONTROL_EFFECT_MODE_BLACKBOARD, CameraParameters::EFFECT_BLACKBOARD},
    {ANDROID_CONTROL_EFFECT_MODE_AQUA, CameraParameters::EFFECT_AQUA}};
const NameMap kScenes[] = {
    {ANDROID_CONTROL_SCENE_MODE_ACTION, CameraParameters::SCENE_MODE_ACTION},
    {ANDROID_CONTROL_SCENE_MODE_PORTRAIT, CameraParameters::SCENE_MODE_PORTRAIT},
    {ANDROID_CONTROL_SCENE_MODE_LANDSCAPE, CameraParameters::SCENE_MODE_LANDSCAPE},
    {ANDROID_CONTROL_SCENE_MODE_NIGHT, CameraParameters::SCENE_MODE_NIGHT},
    {ANDROID_CONTROL_SCENE_MODE_NIGHT_PORTRAIT, CameraParameters::SCENE_MODE_NIGHT_PORTRAIT},
    {ANDROID_CONTROL_SCENE_MODE_THEATRE, CameraParameters::SCENE_MODE_THEATRE},
    {ANDROID_CONTROL_SCENE_MODE_BEACH, CameraParameters::SCENE_MODE_BEACH},
    {ANDROID_CONTROL_SCENE_MODE_SNOW, CameraParameters::SCENE_MODE_SNOW},
    {ANDROID_CONTROL_SCENE_MODE_SUNSET, CameraParameters::SCENE_MODE_SUNSET},
    {ANDROID_CONTROL_SCENE_MODE_STEADYPHOTO, CameraParameters::SCENE_MODE_STEADYPHOTO},
    {ANDROID_CONTROL_SCENE_MODE_FIREWORKS, CameraParameters::SCENE_MODE_FIREWORKS},
    {ANDROID_CONTROL_SCENE_MODE_SPORTS, CameraParameters::SCENE_MODE_SPORTS},
    {ANDROID_CONTROL_SCENE_MODE_PARTY, CameraParameters::SCENE_MODE_PARTY},
    {ANDROID_CONTROL_SCENE_MODE_CANDLELIGHT, CameraParameters::SCENE_MODE_CANDLELIGHT},
    {ANDROID_CONTROL_SCENE_MODE_HDR, "hdr"},  // stock SuperShot HDR in the wrapper
    // HAL1 face detection already drives face AE; required with face detection.
    {ANDROID_CONTROL_SCENE_MODE_FACE_PRIORITY, CameraParameters::SCENE_MODE_AUTO}};
const NameMap kAntibanding[] = {
    {ANDROID_CONTROL_AE_ANTIBANDING_MODE_OFF, CameraParameters::ANTIBANDING_OFF},
    {ANDROID_CONTROL_AE_ANTIBANDING_MODE_50HZ, CameraParameters::ANTIBANDING_50HZ},
    {ANDROID_CONTROL_AE_ANTIBANDING_MODE_60HZ, CameraParameters::ANTIBANDING_60HZ},
    {ANDROID_CONTROL_AE_ANTIBANDING_MODE_AUTO, CameraParameters::ANTIBANDING_AUTO}};

template <size_t N>
const char *lookup(const NameMap (&map)[N], uint8_t value) {
    for (const auto &m : map) if (m.value == value) return m.name;
    return nullptr;
}
template <size_t N>
std::vector<uint8_t> values(const NameMap (&map)[N]) {
    std::vector<uint8_t> v;
    for (const auto &m : map) v.push_back(m.value);
    return v;
}

camera_metadata_t *buildStaticInfo(const CameraSpec &S) {
    CameraMetadata m;
    auto u8 = [&](uint32_t tag, std::vector<uint8_t> v) { m.update(tag, v.data(), v.size()); };
    auto i32 = [&](uint32_t tag, std::vector<int32_t> v) { m.update(tag, v.data(), v.size()); };
    auto i64 = [&](uint32_t tag, std::vector<int64_t> v) { m.update(tag, v.data(), v.size()); };
    auto f = [&](uint32_t tag, std::vector<float> v) { m.update(tag, v.data(), v.size()); };

    u8(ANDROID_LENS_FACING, {S.facing});
    i32(ANDROID_SENSOR_ORIENTATION, {S.orientation});
    // Lineage Camera only offers the stock HDR scene on LEGACY devices, so the
    // level is selectable; the camera3 implementation is the same either way.
    char level[PROPERTY_VALUE_MAX];
    property_get("persist.vendor.camera.hal3.level", level, "limited");
    u8(ANDROID_INFO_SUPPORTED_HARDWARE_LEVEL, {!strcmp(level, "legacy")
        ? (uint8_t)ANDROID_INFO_SUPPORTED_HARDWARE_LEVEL_LEGACY
        : (uint8_t)ANDROID_INFO_SUPPORTED_HARDWARE_LEVEL_LIMITED});
    u8(ANDROID_REQUEST_AVAILABLE_CAPABILITIES,
       {ANDROID_REQUEST_AVAILABLE_CAPABILITIES_BACKWARD_COMPATIBLE});

    i32(ANDROID_SENSOR_INFO_ACTIVE_ARRAY_SIZE, {0, 0, S.activeW, S.activeH});
    i32(ANDROID_SENSOR_INFO_PRE_CORRECTION_ACTIVE_ARRAY_SIZE, {0, 0, S.activeW, S.activeH});
    i32(ANDROID_SENSOR_INFO_PIXEL_ARRAY_SIZE, {S.activeW, S.activeH});
    f(ANDROID_SENSOR_INFO_PHYSICAL_SIZE, {S.physW, S.physH});
    u8(ANDROID_SENSOR_INFO_TIMESTAMP_SOURCE, {ANDROID_SENSOR_INFO_TIMESTAMP_SOURCE_UNKNOWN});
    i64(ANDROID_SENSOR_INFO_MAX_FRAME_DURATION, {142857142LL});
    i32(ANDROID_SENSOR_AVAILABLE_TEST_PATTERN_MODES, {ANDROID_SENSOR_TEST_PATTERN_MODE_OFF});

    std::vector<int32_t> configs;
    std::vector<int64_t> minDur, stall;
    for (auto [w, h] : S.preview) {
        for (int32_t fmt : {HAL_PIXEL_FORMAT_IMPLEMENTATION_DEFINED, HAL_PIXEL_FORMAT_YCbCr_420_888}) {
            configs.insert(configs.end(), {fmt, w, h, ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT});
            minDur.insert(minDur.end(), {fmt, w, h, kFrame30});
            stall.insert(stall.end(), {fmt, w, h, 0});
        }
    }
    for (auto [w, h] : S.picture) {
        if (!isPreviewSize(S, w, h)) {
            // Full-resolution YUV comes from a raw NV21 snapshot.
            configs.insert(configs.end(), {HAL_PIXEL_FORMAT_YCbCr_420_888, w, h, ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT});
            minDur.insert(minDur.end(), {HAL_PIXEL_FORMAT_YCbCr_420_888, w, h, kJpegStall});
            stall.insert(stall.end(), {HAL_PIXEL_FORMAT_YCbCr_420_888, w, h, 0});
        }
        configs.insert(configs.end(), {HAL_PIXEL_FORMAT_BLOB, w, h, ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT});
        minDur.insert(minDur.end(), {HAL_PIXEL_FORMAT_BLOB, w, h, kFrame30});
        stall.insert(stall.end(), {HAL_PIXEL_FORMAT_BLOB, w, h, kJpegStall});
    }
    i32(ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS, configs);
    i64(ANDROID_SCALER_AVAILABLE_MIN_FRAME_DURATIONS, minDur);
    i64(ANDROID_SCALER_AVAILABLE_STALL_DURATIONS, stall);
    f(ANDROID_SCALER_AVAILABLE_MAX_DIGITAL_ZOOM, {kMaxZoom});
    u8(ANDROID_SCALER_CROPPING_TYPE, {ANDROID_SCALER_CROPPING_TYPE_CENTER_ONLY});

    u8(ANDROID_CONTROL_AVAILABLE_MODES, {ANDROID_CONTROL_MODE_AUTO, ANDROID_CONTROL_MODE_USE_SCENE_MODE});
    if (S.flash)
        u8(ANDROID_CONTROL_AE_AVAILABLE_MODES, {ANDROID_CONTROL_AE_MODE_ON,
           ANDROID_CONTROL_AE_MODE_ON_AUTO_FLASH, ANDROID_CONTROL_AE_MODE_ON_ALWAYS_FLASH});
    else
        u8(ANDROID_CONTROL_AE_AVAILABLE_MODES, {ANDROID_CONTROL_AE_MODE_ON});
    i32(ANDROID_CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES,
        std::vector<int32_t>(std::begin(kFpsRanges), std::end(kFpsRanges)));
    i32(ANDROID_CONTROL_AE_COMPENSATION_RANGE, {-20, 20});
    camera_metadata_rational_t step = {1, 10};
    m.update(ANDROID_CONTROL_AE_COMPENSATION_STEP, &step, 1);
    u8(ANDROID_CONTROL_AE_LOCK_AVAILABLE, {ANDROID_CONTROL_AE_LOCK_AVAILABLE_TRUE});
    u8(ANDROID_CONTROL_AE_AVAILABLE_ANTIBANDING_MODES, values(kAntibanding));
    if (S.af) u8(ANDROID_CONTROL_AF_AVAILABLE_MODES, values(kAfModes));
    else u8(ANDROID_CONTROL_AF_AVAILABLE_MODES, {ANDROID_CONTROL_AF_MODE_OFF});
    u8(ANDROID_CONTROL_AWB_AVAILABLE_MODES, values(kAwbModes));
    u8(ANDROID_CONTROL_AWB_LOCK_AVAILABLE, {ANDROID_CONTROL_AWB_LOCK_AVAILABLE_TRUE});
    u8(ANDROID_CONTROL_AVAILABLE_EFFECTS, values(kEffects));
    std::vector<uint8_t> scenes = values(kScenes);
    if (!S.hdr) scenes.erase(std::remove(scenes.begin(), scenes.end(), (uint8_t)ANDROID_CONTROL_SCENE_MODE_HDR), scenes.end());
    u8(ANDROID_CONTROL_AVAILABLE_SCENE_MODES, scenes);
    std::vector<uint8_t> overrides;
    for (size_t i = 0; i < scenes.size(); i++)
        overrides.insert(overrides.end(), {ANDROID_CONTROL_AE_MODE_ON, ANDROID_CONTROL_AWB_MODE_AUTO,
                                           S.af ? (uint8_t)ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE
                                                : (uint8_t)ANDROID_CONTROL_AF_MODE_OFF});
    u8(ANDROID_CONTROL_SCENE_MODE_OVERRIDES, overrides);
    u8(ANDROID_CONTROL_AVAILABLE_VIDEO_STABILIZATION_MODES, {ANDROID_CONTROL_VIDEO_STABILIZATION_MODE_OFF});
    i32(ANDROID_CONTROL_MAX_REGIONS, {1, 0, S.af ? 1 : 0});  // AE, AWB, AF

    u8(ANDROID_FLASH_INFO_AVAILABLE, {S.flash ? (uint8_t)ANDROID_FLASH_INFO_AVAILABLE_TRUE
                                              : (uint8_t)ANDROID_FLASH_INFO_AVAILABLE_FALSE});
    f(ANDROID_LENS_INFO_AVAILABLE_FOCAL_LENGTHS, {S.focal});
    f(ANDROID_LENS_INFO_AVAILABLE_APERTURES, {S.aperture});
    f(ANDROID_LENS_INFO_AVAILABLE_FILTER_DENSITIES, {0.0f});
    u8(ANDROID_LENS_INFO_AVAILABLE_OPTICAL_STABILIZATION, {ANDROID_LENS_OPTICAL_STABILIZATION_MODE_OFF});
    f(ANDROID_LENS_INFO_MINIMUM_FOCUS_DISTANCE, {S.minFocus});
    f(ANDROID_LENS_INFO_HYPERFOCAL_DISTANCE, {0.0f});
    u8(ANDROID_LENS_INFO_FOCUS_DISTANCE_CALIBRATION, {ANDROID_LENS_INFO_FOCUS_DISTANCE_CALIBRATION_UNCALIBRATED});
    i32(ANDROID_LENS_INFO_SHADING_MAP_SIZE, {1, 1});

    i32(ANDROID_JPEG_AVAILABLE_THUMBNAIL_SIZES, {0, 0, 176, 144, 320, 240, 512, 288, 512, 384});
    i32(ANDROID_JPEG_MAX_SIZE, {kJpegMax});

    u8(ANDROID_STATISTICS_INFO_AVAILABLE_FACE_DETECT_MODES,
       {ANDROID_STATISTICS_FACE_DETECT_MODE_OFF, ANDROID_STATISTICS_FACE_DETECT_MODE_SIMPLE});
    i32(ANDROID_STATISTICS_INFO_MAX_FACE_COUNT, {S.maxFaces});
    u8(ANDROID_STATISTICS_INFO_AVAILABLE_HOT_PIXEL_MAP_MODES, {ANDROID_STATISTICS_HOT_PIXEL_MAP_MODE_OFF});
    u8(ANDROID_STATISTICS_INFO_AVAILABLE_LENS_SHADING_MAP_MODES, {ANDROID_STATISTICS_LENS_SHADING_MAP_MODE_OFF});
    u8(ANDROID_NOISE_REDUCTION_AVAILABLE_NOISE_REDUCTION_MODES, {ANDROID_NOISE_REDUCTION_MODE_FAST});
    u8(ANDROID_EDGE_AVAILABLE_EDGE_MODES, {ANDROID_EDGE_MODE_FAST});
    u8(ANDROID_COLOR_CORRECTION_AVAILABLE_ABERRATION_MODES, {ANDROID_COLOR_CORRECTION_ABERRATION_MODE_FAST});
    u8(ANDROID_HOT_PIXEL_AVAILABLE_HOT_PIXEL_MODES, {ANDROID_HOT_PIXEL_MODE_FAST});
    u8(ANDROID_SHADING_AVAILABLE_MODES, {ANDROID_SHADING_MODE_FAST});

    i32(ANDROID_REQUEST_MAX_NUM_OUTPUT_STREAMS, {0, 3, 1});
    i32(ANDROID_REQUEST_MAX_NUM_INPUT_STREAMS, {0});
    u8(ANDROID_REQUEST_PIPELINE_MAX_DEPTH, {kPipelineDepth + 2});
    i32(ANDROID_REQUEST_PARTIAL_RESULT_COUNT, {1});
    i32(ANDROID_SYNC_MAX_LATENCY, {ANDROID_SYNC_MAX_LATENCY_UNKNOWN});

    std::vector<int32_t> requestKeys = {
        ANDROID_COLOR_CORRECTION_ABERRATION_MODE, ANDROID_CONTROL_AE_ANTIBANDING_MODE,
        ANDROID_CONTROL_AE_EXPOSURE_COMPENSATION, ANDROID_CONTROL_AE_LOCK, ANDROID_CONTROL_AE_MODE,
        ANDROID_CONTROL_AE_REGIONS, ANDROID_CONTROL_AE_TARGET_FPS_RANGE,
        ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER, ANDROID_CONTROL_AF_MODE, ANDROID_CONTROL_AF_REGIONS,
        ANDROID_CONTROL_AF_TRIGGER, ANDROID_CONTROL_AWB_LOCK, ANDROID_CONTROL_AWB_MODE,
        ANDROID_CONTROL_CAPTURE_INTENT, ANDROID_CONTROL_EFFECT_MODE, ANDROID_CONTROL_MODE,
        ANDROID_CONTROL_SCENE_MODE, ANDROID_CONTROL_VIDEO_STABILIZATION_MODE, ANDROID_EDGE_MODE,
        ANDROID_FLASH_MODE, ANDROID_JPEG_GPS_COORDINATES, ANDROID_JPEG_GPS_PROCESSING_METHOD,
        ANDROID_JPEG_GPS_TIMESTAMP, ANDROID_JPEG_ORIENTATION, ANDROID_JPEG_QUALITY,
        ANDROID_JPEG_THUMBNAIL_QUALITY, ANDROID_JPEG_THUMBNAIL_SIZE, ANDROID_LENS_FOCAL_LENGTH,
        ANDROID_LENS_APERTURE, ANDROID_LENS_OPTICAL_STABILIZATION_MODE, ANDROID_NOISE_REDUCTION_MODE,
        ANDROID_SCALER_CROP_REGION, ANDROID_STATISTICS_FACE_DETECT_MODE};
    i32(ANDROID_REQUEST_AVAILABLE_REQUEST_KEYS, requestKeys);
    std::vector<int32_t> resultKeys = requestKeys;
    resultKeys.insert(resultKeys.end(), {ANDROID_CONTROL_AE_STATE, ANDROID_CONTROL_AF_STATE,
        ANDROID_CONTROL_AWB_STATE, ANDROID_FLASH_STATE, ANDROID_LENS_STATE, ANDROID_SENSOR_TIMESTAMP,
        ANDROID_REQUEST_PIPELINE_DEPTH, ANDROID_STATISTICS_SCENE_FLICKER,
        ANDROID_STATISTICS_FACE_RECTANGLES, ANDROID_STATISTICS_FACE_SCORES});
    i32(ANDROID_REQUEST_AVAILABLE_RESULT_KEYS, resultKeys);
    i32(ANDROID_REQUEST_AVAILABLE_CHARACTERISTICS_KEYS, {
        ANDROID_LENS_FACING, ANDROID_SENSOR_ORIENTATION, ANDROID_INFO_SUPPORTED_HARDWARE_LEVEL,
        ANDROID_REQUEST_AVAILABLE_CAPABILITIES, ANDROID_SENSOR_INFO_ACTIVE_ARRAY_SIZE,
        ANDROID_SENSOR_INFO_PRE_CORRECTION_ACTIVE_ARRAY_SIZE, ANDROID_SENSOR_INFO_PIXEL_ARRAY_SIZE,
        ANDROID_SENSOR_INFO_PHYSICAL_SIZE, ANDROID_SENSOR_INFO_TIMESTAMP_SOURCE,
        ANDROID_SENSOR_INFO_MAX_FRAME_DURATION, ANDROID_SENSOR_AVAILABLE_TEST_PATTERN_MODES,
        ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS, ANDROID_SCALER_AVAILABLE_MIN_FRAME_DURATIONS,
        ANDROID_SCALER_AVAILABLE_STALL_DURATIONS, ANDROID_SCALER_AVAILABLE_MAX_DIGITAL_ZOOM,
        ANDROID_SCALER_CROPPING_TYPE, ANDROID_CONTROL_AVAILABLE_MODES, ANDROID_CONTROL_AE_AVAILABLE_MODES,
        ANDROID_CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES, ANDROID_CONTROL_AE_COMPENSATION_RANGE,
        ANDROID_CONTROL_AE_COMPENSATION_STEP, ANDROID_CONTROL_AE_LOCK_AVAILABLE,
        ANDROID_CONTROL_AE_AVAILABLE_ANTIBANDING_MODES, ANDROID_CONTROL_AF_AVAILABLE_MODES,
        ANDROID_CONTROL_AWB_AVAILABLE_MODES, ANDROID_CONTROL_AWB_LOCK_AVAILABLE,
        ANDROID_CONTROL_AVAILABLE_EFFECTS, ANDROID_CONTROL_AVAILABLE_SCENE_MODES,
        ANDROID_CONTROL_SCENE_MODE_OVERRIDES, ANDROID_CONTROL_AVAILABLE_VIDEO_STABILIZATION_MODES,
        ANDROID_CONTROL_MAX_REGIONS, ANDROID_FLASH_INFO_AVAILABLE, ANDROID_LENS_INFO_AVAILABLE_FOCAL_LENGTHS,
        ANDROID_LENS_INFO_AVAILABLE_APERTURES, ANDROID_LENS_INFO_AVAILABLE_FILTER_DENSITIES,
        ANDROID_LENS_INFO_AVAILABLE_OPTICAL_STABILIZATION, ANDROID_LENS_INFO_MINIMUM_FOCUS_DISTANCE,
        ANDROID_LENS_INFO_HYPERFOCAL_DISTANCE, ANDROID_LENS_INFO_FOCUS_DISTANCE_CALIBRATION,
        ANDROID_LENS_INFO_SHADING_MAP_SIZE, ANDROID_JPEG_AVAILABLE_THUMBNAIL_SIZES, ANDROID_JPEG_MAX_SIZE,
        ANDROID_STATISTICS_INFO_AVAILABLE_FACE_DETECT_MODES, ANDROID_STATISTICS_INFO_MAX_FACE_COUNT,
        ANDROID_STATISTICS_INFO_AVAILABLE_HOT_PIXEL_MAP_MODES,
        ANDROID_STATISTICS_INFO_AVAILABLE_LENS_SHADING_MAP_MODES,
        ANDROID_NOISE_REDUCTION_AVAILABLE_NOISE_REDUCTION_MODES, ANDROID_EDGE_AVAILABLE_EDGE_MODES,
        ANDROID_COLOR_CORRECTION_AVAILABLE_ABERRATION_MODES, ANDROID_HOT_PIXEL_AVAILABLE_HOT_PIXEL_MODES,
        ANDROID_SHADING_AVAILABLE_MODES, ANDROID_REQUEST_MAX_NUM_OUTPUT_STREAMS,
        ANDROID_REQUEST_MAX_NUM_INPUT_STREAMS, ANDROID_REQUEST_PIPELINE_MAX_DEPTH,
        ANDROID_REQUEST_PARTIAL_RESULT_COUNT, ANDROID_SYNC_MAX_LATENCY});
    return m.release();
}

// --- Preview window the HAL1 device renders into --------------------------

struct PreviewWindow;
struct Device;

struct PreviewBuffer {
    sp<GraphicBuffer> gb;
    buffer_handle_t handle;
    bool dequeued = false;
};

struct PreviewWindow {
    preview_stream_ops_t ops{};
    Device *dev = nullptr;
    std::mutex lock;
    std::condition_variable cv;
    std::vector<PreviewBuffer> buffers;
    int count = 6, width = 0, height = 0, format = HAL_PIXEL_FORMAT_YCrCb_420_SP;
    uint64_t usage = 0;
    int64_t timestamp = 0;

    static PreviewWindow *self(preview_stream_ops *w) { return reinterpret_cast<PreviewWindow *>(w); }
    void reallocate();
};

// --- camera3 device ---------------------------------------------------------

struct Request {
    uint32_t frame;
    CameraMetadata settings;
    std::vector<camera3_stream_buffer_t> previewBuffers;  // filled from preview frames
    std::vector<camera3_stream_buffer_t> blobBuffers;     // filled from take_picture
    bool yuvStill = false;                                // blobBuffers hold a full-size YUV
    bool hdrJpeg = false;                                 // HDR delivers JPEG even for YUV stills
    bool shutterSent = false;
    bool resultSent = false;
    int64_t timestamp = 0;
};

struct Device {
    camera3_device_t base{};
    camera3_device_ops_t ops{};
    camera_device_t *hal1 = nullptr;
    const CameraSpec *spec = &kRear;
    const camera3_callback_ops_t *cb = nullptr;
    PreviewWindow window;

    // `lock` guards the request queues and 3A state; HAL1 callbacks only take
    // it. `halLock` serialises calls into the HAL1 device, which may block on
    // its own callback threads, so `lock` is never held across them. Work
    // triggered by callbacks runs on `worker`.
    std::mutex lock, halLock, taskLock;
    std::condition_variable cv, taskCv;
    std::deque<std::function<void()>> tasks;
    std::thread worker;
    bool stopping = false;
    std::deque<std::shared_ptr<Request>> pending;     // waiting for a preview frame
    std::deque<std::shared_ptr<Request>> capturing;   // waiting for JPEG
    CameraMetadata last;                              // latest request settings
    CameraParameters params;
    bool previewRunning = false, pictureInFlight = false, flushing = false;
    int previewW = 0, previewH = 0, pictureW = 0, pictureH = 0;

    // 3A state reported in results
    uint8_t afState = ANDROID_CONTROL_AF_STATE_INACTIVE;
    uint8_t aeState = ANDROID_CONTROL_AE_STATE_INACTIVE;
    int precaptureFrames = 0;
    bool awbLocked = false;
    bool faceDetect = false;                          // HAL1 face detection running
    std::vector<int32_t> faceRects;                   // active array coordinates
    std::vector<uint8_t> faceScores;
    void onFaces(const camera_frame_metadata_t *md);

    Device();
    ~Device();
    void post(std::function<void()> fn);
    void runTasks();
    void takePicture();
    int initialize(const camera3_callback_ops_t *ops);
    int configure(camera3_stream_configuration_t *list);
    const camera_metadata_t *defaults(int type);
    int process(camera3_capture_request_t *req);
    int flush();
    void applySettings(const CameraMetadata &s, bool *wantPicture);
    void onPreviewFrame(buffer_handle_t frame, int64_t ts);
    void onJpeg(const camera_memory_t *mem, int32_t msg);
    void onNotify(int32_t msg, int32_t ext1, int32_t ext2);
    void sendShutter(Request &r, int64_t ts);
    void sendResult(Request &r, std::vector<camera3_stream_buffer_t> &bufs, bool final);
    void returnBuffers(Request &r, std::vector<camera3_stream_buffer_t> &bufs, int status);
    void failCaptures();
    std::vector<CameraMetadata> templates = std::vector<CameraMetadata>(CAMERA3_TEMPLATE_COUNT);
    std::vector<camera_metadata_t *> templateRaw = std::vector<camera_metadata_t *>(CAMERA3_TEMPLATE_COUNT, nullptr);
};

Device *dev(const camera3_device *d) { return reinterpret_cast<Device *>(const_cast<camera3_device *>(d)); }

// Wait for and close an acquire fence.
void waitFence(camera3_stream_buffer_t &b) {
    if (b.acquire_fence >= 0) {
        sync_wait(b.acquire_fence, 1000);
        close(b.acquire_fence);
        b.acquire_fence = -1;
    }
}

// Copy (and nearest-scale, centre-cropping to the destination aspect) a YCbCr
// image between two locked layouts.
void copyYcbcr(const android_ycbcr &s, int sw, int sh, const android_ycbcr &d, int dw, int dh) {
    // centre crop of the source matching the destination aspect
    int cw = sw, ch = sh;
    if ((int64_t)sw * dh > (int64_t)dw * sh) cw = (int)((int64_t)sh * dw / dh); else ch = (int)((int64_t)sw * dh / dw);
    int ox = ((sw - cw) / 2) & ~1, oy = ((sh - ch) / 2) & ~1;
    const uint8_t *sy = (const uint8_t *)s.y;
    uint8_t *dy = (uint8_t *)d.y;
    if (cw == dw && ch == dh) {
        for (int r = 0; r < dh; r++) memcpy(dy + r * d.ystride, sy + (r + oy) * s.ystride + ox, dw);
    } else {
        std::vector<int> xs(dw);
        for (int x = 0; x < dw; x++) xs[x] = ox + (int)((int64_t)x * cw / dw);
        for (int r = 0; r < dh; r++) {
            const uint8_t *src = sy + (oy + (int)((int64_t)r * ch / dh)) * s.ystride;
            uint8_t *dst = dy + r * d.ystride;
            for (int x = 0; x < dw; x++) dst[x] = src[xs[x]];
        }
    }
    const uint8_t *scb = (const uint8_t *)s.cb, *scr = (const uint8_t *)s.cr;
    uint8_t *dcb = (uint8_t *)d.cb, *dcr = (uint8_t *)d.cr;
    int cdw = dw / 2, cdh = dh / 2;
    bool unscaled = cw == dw && ch == dh;
    bool srcSemi = s.chroma_step == 2 && std::abs(scr - scb) == 1;
    bool dstSemi = d.chroma_step == 2 && std::abs(dcr - dcb) == 1;
    bool swap = srcSemi && dstSemi && (scr - scb) != (dcr - dcb);
    // Destination buffers may be uncached (video encoder): build each chroma
    // row in a cached scratch row and write it with one memcpy.
    std::vector<uint8_t> row(cdw * 2);
    for (int r = 0; r < cdh; r++) {
        int sr = (oy / 2) + (int)((int64_t)r * ch / dh);
        const uint8_t *sb = scb + sr * s.cstride, *sc = scr + sr * s.cstride;
        uint8_t *db = dcb + r * d.cstride, *dc = dcr + r * d.cstride;
        if (unscaled && srcSemi && dstSemi) {
            const uint8_t *sp = std::min(sb, sc) + ox;
            uint8_t *dp = std::min(db, dc);
            if (!swap) { memcpy(dp, sp, cdw * 2); continue; }
            const uint16_t *s16 = (const uint16_t *)sp;  // ox is even, rows 2-byte aligned
            uint16_t *r16 = (uint16_t *)row.data();
            for (int x = 0; x < cdw; x++) r16[x] = (uint16_t)((s16[x] >> 8) | (s16[x] << 8));
            memcpy(dp, row.data(), cdw * 2);
            continue;
        }
        if (dstSemi) {
            uint8_t *rb = row.data() + (db < dc ? 0 : 1), *rc = row.data() + (db < dc ? 1 : 0);
            for (int x = 0; x < cdw; x++) {
                int sx = (ox / 2) + (int)((int64_t)x * cw / dw);
                rb[x * 2] = sb[sx * s.chroma_step];
                rc[x * 2] = sc[sx * s.chroma_step];
            }
            memcpy(std::min(db, dc), row.data(), cdw * 2);
            continue;
        }
        for (int x = 0; x < cdw; x++) {
            int sx = (ox / 2) + (int)((int64_t)x * cw / dw);
            db[x * d.chroma_step] = sb[sx * s.chroma_step];
            dc[x * d.chroma_step] = sc[sx * s.chroma_step];
        }
    }
}

// Decode a JPEG (e.g. the stock HDR result) into a YCbCr 4:2:0 buffer.
struct JpegError { jpeg_error_mgr mgr; jmp_buf jump; };

bool decodeJpeg(const uint8_t *data, size_t size, const android_ycbcr &d, int w, int h) {
    jpeg_decompress_struct cinfo;
    JpegError err;
    cinfo.err = jpeg_std_error(&err.mgr);
    err.mgr.error_exit = [](j_common_ptr c) {
        (*c->err->output_message)(c);
        longjmp(reinterpret_cast<JpegError *>(c->err)->jump, 1);
    };
    if (setjmp(err.jump)) { jpeg_destroy_decompress(&cinfo); return false; }
    jpeg_create_decompress(&cinfo);
    jpeg_mem_src(&cinfo, const_cast<uint8_t *>(data), size);
    jpeg_read_header(&cinfo, TRUE);
    cinfo.out_color_space = JCS_YCbCr;
    jpeg_start_decompress(&cinfo);
    if ((int)cinfo.output_width != w || (int)cinfo.output_height != h) {
        ALOGE("HDR JPEG %ux%u for %dx%d", cinfo.output_width, cinfo.output_height, w, h);
        jpeg_destroy_decompress(&cinfo);
        return false;
    }
    std::vector<uint8_t> row(w * 3);
    for (int r = 0; r < h; r++) {
        uint8_t *line = row.data();
        jpeg_read_scanlines(&cinfo, &line, 1);
        uint8_t *dy = (uint8_t *)d.y + r * d.ystride;
        for (int x = 0; x < w; x++) dy[x] = line[x * 3];
        if (!(r & 1)) {
            uint8_t *db = (uint8_t *)d.cb + (r / 2) * d.cstride, *dc = (uint8_t *)d.cr + (r / 2) * d.cstride;
            for (int x = 0; x < w / 2; x++) {
                db[x * d.chroma_step] = line[x * 6 + 1];
                dc[x * d.chroma_step] = line[x * 6 + 2];
            }
        }
    }
    jpeg_finish_decompress(&cinfo);
    jpeg_destroy_decompress(&cinfo);
    return true;
}

// --- HAL1 callbacks ---------------------------------------------------------

void hal1Notify(int32_t msg, int32_t ext1, int32_t ext2, void *user) {
    static_cast<Device *>(user)->onNotify(msg, ext1, ext2);
}
void hal1Data(int32_t msg, const camera_memory_t *mem, unsigned int, camera_frame_metadata_t *md, void *user) {
    if ((msg & CAMERA_MSG_PREVIEW_METADATA) && md) { static_cast<Device *>(user)->onFaces(md); return; }
    if (msg == CAMERA_MSG_COMPRESSED_IMAGE || msg == CAMERA_MSG_RAW_IMAGE) {
        static_cast<Device *>(user)->onJpeg(mem, msg);
    }
}
void hal1Timestamp(nsecs_t, int32_t, const camera_memory_t *, unsigned, void *) {}

struct Memory { camera_memory_t mem; void *map; size_t len; bool mapped; };
void memRelease(camera_memory_t *m) {
    auto *mm = reinterpret_cast<Memory *>(m);
    if (mm->mapped) munmap(mm->map, mm->len); else free(mm->map);
    delete mm;
}
camera_memory_t *hal1Memory(int fd, size_t size, unsigned int num, void *) {
    auto *m = new Memory{};
    m->len = size * num;
    if (fd >= 0) {
        m->map = mmap(nullptr, m->len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (m->map == MAP_FAILED) { delete m; return nullptr; }
        m->mapped = true;
    } else {
        m->map = calloc(1, m->len);
        if (!m->map) { delete m; return nullptr; }
    }
    m->mem.data = m->map;
    m->mem.size = m->len;
    m->mem.handle = m;
    m->mem.release = memRelease;
    return &m->mem;
}

// --- preview_stream_ops -----------------------------------------------------

void PreviewWindow::reallocate() {
    buffers.clear();
    if (!width || !height) return;
    // HAL1 asks for uncached buffers; CPU reads of those cost ~40 ms per
    // 1080p frame, so keep them cached (gralloc maintains coherency on lock).
    constexpr uint64_t kPrivateUncached = 0x02000000;
    uint64_t u = (usage & ~kPrivateUncached) | GRALLOC_USAGE_SW_READ_OFTEN;
    ALOGV("preview buffers usage 0x%llx -> 0x%llx", (unsigned long long)usage, (unsigned long long)u);
    for (int i = 0; i < count; i++) {
        sp<GraphicBuffer> gb = new GraphicBuffer(width, height, format, 1, u, "a3cam-preview");
        if (gb->initCheck() != android::OK) { ALOGE("preview buffer alloc failed"); buffers.clear(); return; }
        buffers.push_back({gb, gb->handle, false});
    }
}

int pwDequeue(preview_stream_ops *w, buffer_handle_t **buffer, int *stride) {
    auto *pw = PreviewWindow::self(w);
    std::unique_lock<std::mutex> l(pw->lock);
    if (pw->buffers.empty()) pw->reallocate();
    for (int tries = 0; tries < 100; tries++) {
        for (auto &b : pw->buffers) {
            if (!b.dequeued) {
                b.dequeued = true;
                *buffer = &b.handle;
                *stride = b.gb->getStride();
                return 0;
            }
        }
        pw->cv.wait_for(l, std::chrono::milliseconds(10));
    }
    return -EBUSY;
}
PreviewBuffer *findBuffer(PreviewWindow *pw, buffer_handle_t *h) {
    for (auto &b : pw->buffers) if (&b.handle == h || b.handle == *h) return &b;
    return nullptr;
}
int pwEnqueue(preview_stream_ops *w, buffer_handle_t *buffer) {
    auto *pw = PreviewWindow::self(w);
    PreviewBuffer *b;
    int64_t ts;
    {
        std::lock_guard<std::mutex> l(pw->lock);
        b = findBuffer(pw, buffer);
        ts = pw->timestamp;
    }
    if (!b) return -EINVAL;
    pw->dev->onPreviewFrame(b->handle, ts ? ts : systemTime(SYSTEM_TIME_MONOTONIC));
    std::lock_guard<std::mutex> l(pw->lock);
    b->dequeued = false;
    pw->cv.notify_all();
    return 0;
}
int pwCancel(preview_stream_ops *w, buffer_handle_t *buffer) {
    auto *pw = PreviewWindow::self(w);
    std::lock_guard<std::mutex> l(pw->lock);
    if (auto *b = findBuffer(pw, buffer)) b->dequeued = false;
    pw->cv.notify_all();
    return 0;
}
int pwSetCount(preview_stream_ops *w, int count) {
    auto *pw = PreviewWindow::self(w);
    std::lock_guard<std::mutex> l(pw->lock);
    pw->count = std::max(count, 2);
    pw->buffers.clear();
    return 0;
}
int pwSetGeometry(preview_stream_ops *w, int width, int height, int format) {
    auto *pw = PreviewWindow::self(w);
    std::lock_guard<std::mutex> l(pw->lock);
    pw->width = width; pw->height = height; pw->format = format;
    ALOGV("preview window geometry %dx%d fmt 0x%x", width, height, format);
    pw->buffers.clear();
    return 0;
}
int pwSetUsage(preview_stream_ops *w, int usage) {
    auto *pw = PreviewWindow::self(w);
    std::lock_guard<std::mutex> l(pw->lock);
    pw->usage = (uint32_t)usage;
    pw->buffers.clear();
    return 0;
}
int pwSetTimestamp(preview_stream_ops *w, int64_t ts) {
    auto *pw = PreviewWindow::self(w);
    std::lock_guard<std::mutex> l(pw->lock);
    pw->timestamp = ts;
    return 0;
}
int pwSetCrop(preview_stream_ops *, int, int, int, int) { return 0; }
int pwSetSwap(preview_stream_ops *, int) { return 0; }
int pwMinUndequeued(const preview_stream_ops *, int *count) { *count = 2; return 0; }
int pwLock(preview_stream_ops *, buffer_handle_t *) { return 0; }

// --- Device implementation --------------------------------------------------

Device::Device() : worker([this] { runTasks(); }) {}

void Device::post(std::function<void()> fn) {
    std::lock_guard<std::mutex> l(taskLock);
    tasks.push_back(std::move(fn));
    taskCv.notify_one();
}

void Device::runTasks() {
    for (;;) {
        std::function<void()> fn;
        {
            std::unique_lock<std::mutex> l(taskLock);
            taskCv.wait(l, [&] { return stopping || !tasks.empty(); });
            if (tasks.empty()) return;
            fn = std::move(tasks.front());
            tasks.pop_front();
        }
        std::lock_guard<std::mutex> h(halLock);
        fn();
    }
}

Device::~Device() {
    {
        std::lock_guard<std::mutex> l(taskLock);
        stopping = true;
        taskCv.notify_one();
    }
    if (worker.joinable()) worker.join();
    std::lock_guard<std::mutex> h(halLock);
    if (hal1) {
        hal1->ops->stop_preview(hal1);
        hal1->ops->set_preview_window(hal1, nullptr);
        hal1->ops->release(hal1);
        hal1->common.close(&hal1->common);
    }
    for (auto *t : templateRaw) if (t) free_camera_metadata(t);
}

int Device::initialize(const camera3_callback_ops_t *ops_) {
    cb = ops_;
    hal1->ops->set_callbacks(hal1, hal1Notify, hal1Data, hal1Timestamp, hal1Memory, this);
    hal1->ops->enable_msg_type(hal1, CAMERA_MSG_FOCUS | CAMERA_MSG_FOCUS_MOVE |
                                     CAMERA_MSG_SHUTTER | CAMERA_MSG_COMPRESSED_IMAGE | CAMERA_MSG_RAW_IMAGE | CAMERA_MSG_ERROR);
    char *raw = hal1->ops->get_parameters(hal1);
    params.unflatten(android::String8(raw));
    hal1->ops->put_parameters(hal1, raw);
    return 0;
}

bool isBlob(const camera3_stream_t *s) { return s->format == HAL_PIXEL_FORMAT_BLOB; }

int Device::configure(camera3_stream_configuration_t *list) {
    if (!list || !list->num_streams) return -EINVAL;
    {
        std::lock_guard<std::mutex> l(lock);
        if (!pending.empty() || !capturing.empty()) return -EBUSY;
    }
    std::lock_guard<std::mutex> h(halLock);
    if (previewRunning) { hal1->ops->stop_preview(hal1); previewRunning = false; }
    int pw = 0, ph = 0, jw = 0, jh = 0;
    bool video = false;
    for (uint32_t i = 0; i < list->num_streams; i++) {
        camera3_stream_t *s = list->streams[i];
        if (s->stream_type != CAMERA3_STREAM_OUTPUT) return -EINVAL;
        if (isBlob(s)) {
            jw = s->width; jh = s->height;
            s->usage |= GRALLOC_USAGE_SW_WRITE_OFTEN;
        } else if (!isPreviewSize(*spec, s->width, s->height)) {
            jw = s->width; jh = s->height;  // full-size YUV snapshot
            s->usage |= GRALLOC_USAGE_HW_CAMERA_WRITE | GRALLOC_USAGE_SW_WRITE_OFTEN;
        } else {
            if ((int64_t)s->width * s->height > (int64_t)pw * ph) { pw = s->width; ph = s->height; }
            // gralloc resolves IMPLEMENTATION_DEFINED from the camera-write bit
            s->usage |= GRALLOC_USAGE_HW_CAMERA_WRITE | GRALLOC_USAGE_SW_WRITE_OFTEN;
        }
        if (s->usage & GRALLOC_USAGE_HW_VIDEO_ENCODER) video = true;
        s->max_buffers = kPipelineDepth + 2;
        s->priv = nullptr;
        ALOGV("stream %u: fmt 0x%x %ux%u usage 0x%x ds 0x%x rot %d", i, s->format, s->width,
              s->height, s->usage, s->data_space, s->rotation);
    }
    // The HAL1 preview runs at the largest supported preview size covering
    // the largest processed stream; smaller streams are scaled from it.
    if (!pw) { pw = 1280; ph = 720; }
    const Sizes &sizes = spec->preview;
    auto fit = std::find_if(sizes.rbegin(), sizes.rend(), [&](auto &s) {
        return s.first >= pw && s.second >= ph; });
    if (fit == sizes.rend()) fit = sizes.rend() - 1;
    previewW = fit->first; previewH = fit->second;
    pictureW = jw ? jw : spec->picture[0].first;
    pictureH = jh ? jh : spec->picture[0].second;
    params.setPreviewSize(previewW, previewH);
    params.setPictureSize(pictureW, pictureH);
    params.set("zsl", "on");  // keep preview alive across take_picture
    // Recording hint keeps the requested fixed video frame rate in the wrapper.
    params.set(CameraParameters::KEY_RECORDING_HINT, video ? "true" : "false");
    int rc = hal1->ops->set_parameters(hal1, params.flatten().string());
    if (rc) ALOGE("configure: set_parameters %d", rc);
    hal1->ops->set_preview_window(hal1, &window.ops);
    ALOGI("configured preview %dx%d picture %dx%d (%u streams)", previewW, previewH, pictureW,
          pictureH, list->num_streams);
    return 0;
}

const camera_metadata_t *Device::defaults(int type) {
    if (type < CAMERA3_TEMPLATE_PREVIEW || type >= CAMERA3_TEMPLATE_COUNT) return nullptr;
    if (type == CAMERA3_TEMPLATE_MANUAL) return nullptr;
    if (templateRaw[type]) return templateRaw[type];
    CameraMetadata t;
    auto u8 = [&](uint32_t tag, uint8_t v) { t.update(tag, &v, 1); };
    auto i32 = [&](uint32_t tag, std::vector<int32_t> v) { t.update(tag, v.data(), v.size()); };
    uint8_t intent = ANDROID_CONTROL_CAPTURE_INTENT_PREVIEW;
    uint8_t af = spec->af ? ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE : ANDROID_CONTROL_AF_MODE_OFF;
    std::vector<int32_t> fps = {15, 30};
    switch (type) {
        case CAMERA3_TEMPLATE_STILL_CAPTURE: intent = ANDROID_CONTROL_CAPTURE_INTENT_STILL_CAPTURE; break;
        case CAMERA3_TEMPLATE_VIDEO_RECORD: intent = ANDROID_CONTROL_CAPTURE_INTENT_VIDEO_RECORD;
            if (spec->af) af = ANDROID_CONTROL_AF_MODE_CONTINUOUS_VIDEO;
            fps = {30, 30}; break;
        case CAMERA3_TEMPLATE_VIDEO_SNAPSHOT: intent = ANDROID_CONTROL_CAPTURE_INTENT_VIDEO_SNAPSHOT;
            if (spec->af) af = ANDROID_CONTROL_AF_MODE_CONTINUOUS_VIDEO;
            fps = {30, 30}; break;
        case CAMERA3_TEMPLATE_ZERO_SHUTTER_LAG: intent = ANDROID_CONTROL_CAPTURE_INTENT_ZERO_SHUTTER_LAG; break;
        default: break;
    }
    u8(ANDROID_CONTROL_CAPTURE_INTENT, intent);
    u8(ANDROID_CONTROL_MODE, ANDROID_CONTROL_MODE_AUTO);
    u8(ANDROID_CONTROL_AE_MODE, ANDROID_CONTROL_AE_MODE_ON);
    u8(ANDROID_CONTROL_AE_LOCK, ANDROID_CONTROL_AE_LOCK_OFF);
    u8(ANDROID_CONTROL_AE_ANTIBANDING_MODE, ANDROID_CONTROL_AE_ANTIBANDING_MODE_AUTO);
    u8(ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER, ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER_IDLE);
    i32(ANDROID_CONTROL_AE_EXPOSURE_COMPENSATION, {0});
    i32(ANDROID_CONTROL_AE_TARGET_FPS_RANGE, fps);
    i32(ANDROID_CONTROL_AE_REGIONS, {0, 0, 0, 0, 0});
    u8(ANDROID_CONTROL_AF_MODE, af);
    u8(ANDROID_CONTROL_AF_TRIGGER, ANDROID_CONTROL_AF_TRIGGER_IDLE);
    i32(ANDROID_CONTROL_AF_REGIONS, {0, 0, 0, 0, 0});
    u8(ANDROID_CONTROL_AWB_MODE, ANDROID_CONTROL_AWB_MODE_AUTO);
    u8(ANDROID_CONTROL_AWB_LOCK, ANDROID_CONTROL_AWB_LOCK_OFF);
    u8(ANDROID_CONTROL_EFFECT_MODE, ANDROID_CONTROL_EFFECT_MODE_OFF);
    u8(ANDROID_CONTROL_SCENE_MODE, ANDROID_CONTROL_SCENE_MODE_DISABLED);
    u8(ANDROID_CONTROL_VIDEO_STABILIZATION_MODE, ANDROID_CONTROL_VIDEO_STABILIZATION_MODE_OFF);
    u8(ANDROID_FLASH_MODE, ANDROID_FLASH_MODE_OFF);
    u8(ANDROID_JPEG_QUALITY, 95);
    u8(ANDROID_JPEG_THUMBNAIL_QUALITY, 90);
    i32(ANDROID_JPEG_THUMBNAIL_SIZE, {320, 240});
    i32(ANDROID_JPEG_ORIENTATION, {0});
    i32(ANDROID_SCALER_CROP_REGION, {0, 0, spec->activeW, spec->activeH});
    u8(ANDROID_STATISTICS_FACE_DETECT_MODE, ANDROID_STATISTICS_FACE_DETECT_MODE_OFF);
    u8(ANDROID_NOISE_REDUCTION_MODE, ANDROID_NOISE_REDUCTION_MODE_FAST);
    u8(ANDROID_EDGE_MODE, ANDROID_EDGE_MODE_FAST);
    u8(ANDROID_COLOR_CORRECTION_ABERRATION_MODE, ANDROID_COLOR_CORRECTION_ABERRATION_MODE_FAST);
    u8(ANDROID_LENS_OPTICAL_STABILIZATION_MODE, ANDROID_LENS_OPTICAL_STABILIZATION_MODE_OFF);
    float fl = spec->focal, ap = spec->aperture;
    t.update(ANDROID_LENS_FOCAL_LENGTH, &fl, 1);
    t.update(ANDROID_LENS_APERTURE, &ap, 1);
    templates[type] = t;
    templateRaw[type] = templates[type].release();
    return templateRaw[type];
}

// Convert a camera2 region (active array coordinates) to Camera1 [-1000, 1000].
std::string toArea(const camera_metadata_ro_entry_t &e, const int32_t crop[4]) {
    if (e.count < 5 || e.data.i32[4] == 0 || e.data.i32[2] <= e.data.i32[0]) return "(0,0,0,0,0)";
    auto mapx = [&](int32_t x) { return std::clamp((int)((x - crop[0]) * 2000LL / crop[2] - 1000), -1000, 1000); };
    auto mapy = [&](int32_t y) { return std::clamp((int)((y - crop[1]) * 2000LL / crop[3] - 1000), -1000, 1000); };
    int l = mapx(e.data.i32[0]), t = mapy(e.data.i32[1]), r = mapx(e.data.i32[2]), b = mapy(e.data.i32[3]);
    if (r <= l || b <= t) return "(0,0,0,0,0)";
    char buf[64];
    snprintf(buf, sizeof(buf), "(%d,%d,%d,%d,%d)", l, t, r, b, std::clamp(e.data.i32[4], 1, 1000));
    return buf;
}

void Device::applySettings(const CameraMetadata &s, bool *wantPicture) {
    CameraParameters p = params;
    auto u8 = [&](uint32_t tag, uint8_t def) {
        camera_metadata_ro_entry_t e = s.find(tag);
        return e.count ? e.data.u8[0] : def;
    };
    uint8_t controlMode = u8(ANDROID_CONTROL_MODE, ANDROID_CONTROL_MODE_AUTO);
    uint8_t scene = u8(ANDROID_CONTROL_SCENE_MODE, ANDROID_CONTROL_SCENE_MODE_DISABLED);
    const char *sceneName = controlMode == ANDROID_CONTROL_MODE_USE_SCENE_MODE ? lookup(kScenes, scene) : nullptr;
    p.set(CameraParameters::KEY_SCENE_MODE, sceneName ? sceneName : CameraParameters::SCENE_MODE_AUTO);

    if (spec->af)
        if (const char *n = lookup(kAfModes, u8(ANDROID_CONTROL_AF_MODE, ANDROID_CONTROL_AF_MODE_AUTO)))
            p.set(CameraParameters::KEY_FOCUS_MODE, n);
    if (const char *n = lookup(kAwbModes, u8(ANDROID_CONTROL_AWB_MODE, ANDROID_CONTROL_AWB_MODE_AUTO)))
        p.set(CameraParameters::KEY_WHITE_BALANCE, n);
    if (const char *n = lookup(kEffects, u8(ANDROID_CONTROL_EFFECT_MODE, ANDROID_CONTROL_EFFECT_MODE_OFF)))
        p.set(CameraParameters::KEY_EFFECT, n);
    if (const char *n = lookup(kAntibanding, u8(ANDROID_CONTROL_AE_ANTIBANDING_MODE, ANDROID_CONTROL_AE_ANTIBANDING_MODE_AUTO)))
        p.set(CameraParameters::KEY_ANTIBANDING, n);
    p.set(CameraParameters::KEY_AUTO_EXPOSURE_LOCK,
          u8(ANDROID_CONTROL_AE_LOCK, 0) == ANDROID_CONTROL_AE_LOCK_ON ? "true" : "false");
    p.set(CameraParameters::KEY_AUTO_WHITEBALANCE_LOCK,
          u8(ANDROID_CONTROL_AWB_LOCK, 0) == ANDROID_CONTROL_AWB_LOCK_ON ? "true" : "false");

    camera_metadata_ro_entry_t e = s.find(ANDROID_CONTROL_AE_EXPOSURE_COMPENSATION);
    if (e.count) p.set(CameraParameters::KEY_EXPOSURE_COMPENSATION, std::clamp(e.data.i32[0], -20, 20));
    e = s.find(ANDROID_CONTROL_AE_TARGET_FPS_RANGE);
    if (e.count == 2) {
        char fps[32];
        snprintf(fps, sizeof(fps), "%d,%d", e.data.i32[0] * 1000, e.data.i32[1] * 1000);
        p.set(CameraParameters::KEY_PREVIEW_FPS_RANGE, fps);
    }

    uint8_t aeMode = u8(ANDROID_CONTROL_AE_MODE, ANDROID_CONTROL_AE_MODE_ON);
    uint8_t flash = u8(ANDROID_FLASH_MODE, ANDROID_FLASH_MODE_OFF);
    const char *flashName = CameraParameters::FLASH_MODE_OFF;
    if (aeMode == ANDROID_CONTROL_AE_MODE_ON_AUTO_FLASH) flashName = CameraParameters::FLASH_MODE_AUTO;
    else if (aeMode == ANDROID_CONTROL_AE_MODE_ON_ALWAYS_FLASH) flashName = CameraParameters::FLASH_MODE_ON;
    else if (flash == ANDROID_FLASH_MODE_TORCH) flashName = CameraParameters::FLASH_MODE_TORCH;
    if (spec->flash) p.set(CameraParameters::KEY_FLASH_MODE, flashName);

    int32_t crop[4] = {0, 0, spec->activeW, spec->activeH};
    e = s.find(ANDROID_SCALER_CROP_REGION);
    if (e.count == 4 && e.data.i32[2] > 0 && e.data.i32[3] > 0) memcpy(crop, e.data.i32, sizeof(crop));
    const char *ratios = params.get(CameraParameters::KEY_ZOOM_RATIOS);
    if (ratios) {
        float want = std::min((float)spec->activeW / crop[2], (float)spec->activeH / crop[3]) * 100.0f;
        int idx = 0, i = 0;
        for (const char *c = ratios; *c; i++) {
            if (atoi(c) <= want + 0.5f) idx = i;
            c = strchr(c, ',');
            if (!c) break;
            c++;
        }
        p.set(CameraParameters::KEY_ZOOM, idx);
    }
    // Touch AF+AE: apps that set only an AF region (e.g. Lineage Camera) get
    // the exposure metered at the same point, as with the stock camera.
    std::string aeArea = toArea(s.find(ANDROID_CONTROL_AE_REGIONS), crop);
    if (aeArea == "(0,0,0,0,0)") aeArea = toArea(s.find(ANDROID_CONTROL_AF_REGIONS), crop);
    p.set(CameraParameters::KEY_METERING_AREAS, aeArea.c_str());
    p.set(CameraParameters::KEY_FOCUS_AREAS, toArea(s.find(ANDROID_CONTROL_AF_REGIONS), crop).c_str());

    if (wantPicture && *wantPicture) {
        e = s.find(ANDROID_JPEG_ORIENTATION);
        p.set(CameraParameters::KEY_ROTATION, e.count ? e.data.i32[0] : 0);
        p.set(CameraParameters::KEY_JPEG_QUALITY, u8(ANDROID_JPEG_QUALITY, 95));
        p.set(CameraParameters::KEY_JPEG_THUMBNAIL_QUALITY, u8(ANDROID_JPEG_THUMBNAIL_QUALITY, 90));
        e = s.find(ANDROID_JPEG_THUMBNAIL_SIZE);
        if (e.count == 2) {
            p.set(CameraParameters::KEY_JPEG_THUMBNAIL_WIDTH, e.data.i32[0]);
            p.set(CameraParameters::KEY_JPEG_THUMBNAIL_HEIGHT, e.data.i32[1]);
        }
        e = s.find(ANDROID_JPEG_GPS_COORDINATES);
        if (e.count == 3) {
            p.setFloat(CameraParameters::KEY_GPS_LATITUDE, e.data.d[0]);
            p.setFloat(CameraParameters::KEY_GPS_LONGITUDE, e.data.d[1]);
            p.setFloat(CameraParameters::KEY_GPS_ALTITUDE, e.data.d[2]);
            camera_metadata_ro_entry_t ts = s.find(ANDROID_JPEG_GPS_TIMESTAMP);
            if (ts.count) p.set(CameraParameters::KEY_GPS_TIMESTAMP, std::to_string(ts.data.i64[0]).c_str());
            camera_metadata_ro_entry_t pm = s.find(ANDROID_JPEG_GPS_PROCESSING_METHOD);
            if (pm.count) p.set(CameraParameters::KEY_GPS_PROCESSING_METHOD,
                                std::string((const char *)pm.data.u8, strnlen((const char *)pm.data.u8, pm.count)).c_str());
        } else {
            p.remove(CameraParameters::KEY_GPS_LATITUDE);
            p.remove(CameraParameters::KEY_GPS_LONGITUDE);
            p.remove(CameraParameters::KEY_GPS_ALTITUDE);
            p.remove(CameraParameters::KEY_GPS_TIMESTAMP);
            p.remove(CameraParameters::KEY_GPS_PROCESSING_METHOD);
        }
    }

    android::String8 next = p.flatten();
    if (next != params.flatten()) {
        int rc = hal1->ops->set_parameters(hal1, next.string());
        if (rc) ALOGW("set_parameters failed %d", rc); else params = p;
    }

    bool wantFaces = u8(ANDROID_STATISTICS_FACE_DETECT_MODE, ANDROID_STATISTICS_FACE_DETECT_MODE_OFF) !=
                     ANDROID_STATISTICS_FACE_DETECT_MODE_OFF;
    if (wantFaces != faceDetect) {
        if (wantFaces) {
            hal1->ops->enable_msg_type(hal1, CAMERA_MSG_PREVIEW_METADATA);
            faceDetect = hal1->ops->send_command(hal1, CAMERA_CMD_START_FACE_DETECTION,
                                                 CAMERA_FACE_DETECTION_HW, 0) == 0;
        } else {
            hal1->ops->send_command(hal1, CAMERA_CMD_STOP_FACE_DETECTION, 0, 0);
            hal1->ops->disable_msg_type(hal1, CAMERA_MSG_PREVIEW_METADATA);
            faceDetect = false;
            std::lock_guard<std::mutex> l(lock);
            faceRects.clear(); faceScores.clear();
        }
    }

    // Triggers. State changes before the HAL1 call so a fast focus callback
    // cannot be overwritten.
    uint8_t afTrigger = spec->af ? u8(ANDROID_CONTROL_AF_TRIGGER, ANDROID_CONTROL_AF_TRIGGER_IDLE)
                                 : (uint8_t)ANDROID_CONTROL_AF_TRIGGER_IDLE;
    {
        std::lock_guard<std::mutex> l(lock);
        awbLocked = u8(ANDROID_CONTROL_AWB_LOCK, 0) == ANDROID_CONTROL_AWB_LOCK_ON;
        if (afTrigger == ANDROID_CONTROL_AF_TRIGGER_START) afState = ANDROID_CONTROL_AF_STATE_ACTIVE_SCAN;
        else if (afTrigger == ANDROID_CONTROL_AF_TRIGGER_CANCEL) afState = ANDROID_CONTROL_AF_STATE_INACTIVE;
        if (u8(ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER, 0) == ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER_START) {
            aeState = ANDROID_CONTROL_AE_STATE_PRECAPTURE;
            precaptureFrames = 3;
        }
    }
    if (afTrigger == ANDROID_CONTROL_AF_TRIGGER_START) {
        hal1->ops->auto_focus(hal1);
    }
    else if (afTrigger == ANDROID_CONTROL_AF_TRIGGER_CANCEL) hal1->ops->cancel_auto_focus(hal1);
}

int Device::process(camera3_capture_request_t *req) {
    if (!req || !req->num_output_buffers) return -EINVAL;
    std::unique_lock<std::mutex> h(halLock);
    if (req->settings) last = req->settings;
    if (last.isEmpty()) return -EINVAL;
    auto r = std::make_shared<Request>();
    r->frame = req->frame_number;
    r->settings = last;
    for (uint32_t i = 0; i < req->num_output_buffers; i++) {
        const camera3_stream_buffer_t &b = req->output_buffers[i];
        bool still = isBlob(b.stream) || !isPreviewSize(*spec, b.stream->width, b.stream->height);
        if (still && !isBlob(b.stream)) r->yuvStill = true;
        (still ? r->blobBuffers : r->previewBuffers).push_back(b);
    }
    bool wantPicture = !r->blobBuffers.empty();
    applySettings(last, &wantPicture);
    if (!previewRunning) {
        int rc = hal1->ops->start_preview(hal1);
        if (rc) { ALOGE("start_preview %d", rc); return -ENODEV; }
        previewRunning = true;
    }
    h.unlock();
    std::unique_lock<std::mutex> l(lock);
    // Every request takes the next preview frame in order for its shutter and
    // result metadata; still buffers are completed later by the capture.
    pending.push_back(r);
    // Throttle the framework to the pipeline depth.
    cv.wait_for(l, std::chrono::seconds(2), [&] { return pending.size() <= kPipelineDepth || flushing; });
    return 0;
}

// Runs on the worker with halLock held.
void Device::takePicture() {
    bool yuv = false;
    int w = pictureW, h = pictureH;
    {
        std::lock_guard<std::mutex> l(lock);
        if (!capturing.empty()) {
            auto &r = capturing.front();
            yuv = r->yuvStill;
            const char *scene = params.get(CameraParameters::KEY_SCENE_MODE);
            r->hdrJpeg = scene && !strcmp(scene, "hdr");
            if (!r->blobBuffers.empty()) { w = r->blobBuffers[0].stream->width; h = r->blobBuffers[0].stream->height; }
            if (!yuv) for (auto &b : r->blobBuffers) if (isBlob(b.stream)) { w = pictureW; h = pictureH; }
        }
    }
    CameraParameters p = params;
    p.set(CameraParameters::KEY_PICTURE_FORMAT, yuv ? "nv21" : CameraParameters::PIXEL_FORMAT_JPEG);
    p.setPictureSize(w, h);
    if (p.flatten() != params.flatten()) {
        if (hal1->ops->set_parameters(hal1, p.flatten().string()) == 0) params = p;
        else ALOGW("picture format %s %dx%d rejected", yuv ? "nv21" : "jpeg", w, h);
    }
    int rc = hal1->ops->take_picture(hal1);
    if (rc) {
        ALOGE("take_picture %d", rc);
        std::lock_guard<std::mutex> l(lock);
        pictureInFlight = false;
        failCaptures();
    }
}

// Fails every queued still capture; `lock` held.
void Device::failCaptures() {
    while (!capturing.empty()) {
        auto r = capturing.front(); capturing.pop_front();
        camera3_notify_msg_t m{};
        m.type = CAMERA3_MSG_ERROR;
        m.message.error.frame_number = r->frame;
        m.message.error.error_code = CAMERA3_MSG_ERROR_BUFFER;
        for (auto &b : r->blobBuffers) { m.message.error.error_stream = b.stream; cb->notify(cb, &m); }
        returnBuffers(*r, r->blobBuffers, CAMERA3_BUFFER_STATUS_ERROR);
        sendResult(*r, r->blobBuffers, r->previewBuffers.empty());
    }
    cv.notify_all();
}

void Device::sendShutter(Request &r, int64_t ts) {
    if (r.shutterSent) return;
    r.shutterSent = true;
    r.timestamp = ts;
    camera3_notify_msg_t m{};
    m.type = CAMERA3_MSG_SHUTTER;
    m.message.shutter.frame_number = r.frame;
    m.message.shutter.timestamp = ts;
    cb->notify(cb, &m);
}

void Device::sendResult(Request &r, std::vector<camera3_stream_buffer_t> &bufs, bool withMeta) {
    CameraMetadata meta;
    camera3_capture_result_t res{};
    res.frame_number = r.frame;
    if (withMeta && !r.resultSent) {
        meta = r.settings;
        uint8_t awb = awbLocked ? ANDROID_CONTROL_AWB_STATE_LOCKED : ANDROID_CONTROL_AWB_STATE_CONVERGED;
        uint8_t ae = aeState;
        if (ae == ANDROID_CONTROL_AE_STATE_INACTIVE) ae = ANDROID_CONTROL_AE_STATE_CONVERGED;
        auto lockE = r.settings.find(ANDROID_CONTROL_AE_LOCK);
        if (ae != ANDROID_CONTROL_AE_STATE_PRECAPTURE && lockE.count && lockE.data.u8[0] == ANDROID_CONTROL_AE_LOCK_ON)
            ae = ANDROID_CONTROL_AE_STATE_LOCKED;
        uint8_t lens = ANDROID_LENS_STATE_STATIONARY;
        uint8_t flashState = ANDROID_FLASH_STATE_READY;
        uint8_t depth = kPipelineDepth;
        uint8_t flicker = ANDROID_STATISTICS_SCENE_FLICKER_NONE;
        meta.update(ANDROID_SENSOR_TIMESTAMP, &r.timestamp, 1);
        meta.update(ANDROID_CONTROL_AE_STATE, &ae, 1);
        meta.update(ANDROID_CONTROL_AF_STATE, &afState, 1);
        meta.update(ANDROID_CONTROL_AWB_STATE, &awb, 1);
        meta.update(ANDROID_LENS_STATE, &lens, 1);
        meta.update(ANDROID_FLASH_STATE, &flashState, 1);
        meta.update(ANDROID_REQUEST_PIPELINE_DEPTH, &depth, 1);
        meta.update(ANDROID_STATISTICS_SCENE_FLICKER, &flicker, 1);
        auto fd = r.settings.find(ANDROID_STATISTICS_FACE_DETECT_MODE);
        if (fd.count && fd.data.u8[0] != ANDROID_STATISTICS_FACE_DETECT_MODE_OFF) {
            // Publish the keys even without faces; a null data pointer is rejected.
            static const int32_t noRect = 0;
            static const uint8_t noScore = 0;
            meta.update(ANDROID_STATISTICS_FACE_RECTANGLES, faceRects.empty() ? &noRect : faceRects.data(), faceRects.size());
            meta.update(ANDROID_STATISTICS_FACE_SCORES, faceScores.empty() ? &noScore : faceScores.data(), faceScores.size());
        }
        res.result = meta.getAndLock();
        res.partial_result = 1;
        r.resultSent = true;
    }
    res.num_output_buffers = bufs.size();
    res.output_buffers = bufs.empty() ? nullptr : bufs.data();
    res.input_buffer = nullptr;
    cb->process_capture_result(cb, &res);
    if (res.result) meta.unlock(res.result);
}

void Device::returnBuffers(Request &r, std::vector<camera3_stream_buffer_t> &bufs, int status) {
    for (auto &b : bufs) {
        if (b.acquire_fence >= 0) { close(b.acquire_fence); b.acquire_fence = -1; }
        b.release_fence = -1;
        b.status = status;
    }
    (void)r;
}

void Device::onPreviewFrame(buffer_handle_t frame, int64_t ts) {
    std::shared_ptr<Request> r;
    bool startPicture = false;
    {
        std::lock_guard<std::mutex> l(lock);
        if (pending.empty()) return;
        r = pending.front();
        pending.pop_front();
        if (precaptureFrames > 0 && --precaptureFrames == 0) aeState = ANDROID_CONTROL_AE_STATE_CONVERGED;
        if (!r->blobBuffers.empty()) { capturing.push_back(r); startPicture = !pictureInFlight; }
        cv.notify_all();
    }
    sendShutter(*r, ts);
    auto &mapper = GraphicBufferMapper::get();
    android_ycbcr src{};
    bool srcOk = mapper.lockYCbCr(frame, GRALLOC_USAGE_SW_READ_OFTEN,
                                  android::Rect(window.width, window.height), &src) == android::OK;
    for (auto &b : r->previewBuffers) {
        waitFence(b);
        android_ycbcr dst{};
        int status = CAMERA3_BUFFER_STATUS_ERROR;
        bool locked = srcOk && mapper.lockYCbCr(*b.buffer, GRALLOC_USAGE_SW_WRITE_OFTEN,
                                      android::Rect(b.stream->width, b.stream->height), &dst) == android::OK;
        if (locked) {
            copyYcbcr(src, window.width, window.height, dst, b.stream->width, b.stream->height);
            mapper.unlock(*b.buffer);
            status = CAMERA3_BUFFER_STATUS_OK;
        }
        b.release_fence = -1;
        b.status = status;
    }
    if (srcOk) mapper.unlock(frame);
    {
        std::lock_guard<std::mutex> l(lock);
        sendResult(*r, r->previewBuffers, true);
        if (startPicture) { pictureInFlight = true; post([this] { takePicture(); }); }
    }
}

void Device::onJpeg(const camera_memory_t *mem, int32_t msg) {
    std::lock_guard<std::mutex> l(lock);
    if (capturing.empty()) return;
    // An NV21 snapshot arrives as both RAW_IMAGE and COMPRESSED_IMAGE; take
    // RAW for YUV stills and COMPRESSED for JPEG so each capture fills once.
    const auto &front = capturing.front();
    if (msg != (front->yuvStill && !front->hdrJpeg ? CAMERA_MSG_RAW_IMAGE : CAMERA_MSG_COMPRESSED_IMAGE)) return;
    pictureInFlight = false;
    auto r = capturing.front();
    capturing.pop_front();
    if (!r->shutterSent) sendShutter(*r, systemTime(SYSTEM_TIME_MONOTONIC));
    auto &mapper = GraphicBufferMapper::get();
    for (auto &b : r->blobBuffers) {
        if (!isBlob(b.stream)) {
            waitFence(b);
            b.status = CAMERA3_BUFFER_STATUS_ERROR;
            b.release_fence = -1;
            int w = b.stream->width, h = b.stream->height;
            // NV21 snapshot; derive the plane stride/scanline from its size.
            int stride = w, scan = h;
            if (mem && mem->data) {
                for (int a : {1, 16, 32, 64, 128}) {
                    int st = (w + a - 1) / a * a;
                    for (int sa : {1, 16, 32, 64}) {
                        int sc = (h + sa - 1) / sa * sa;
                        if ((size_t)st * sc * 3 / 2 <= mem->size) { stride = st; scan = sc; }
                    }
                    if ((size_t)stride * scan * 3 / 2 == mem->size) break;
                }
            }
            android_ycbcr src{}, dst{};
            if (r->hdrJpeg) {
                if (mem && mem->data &&
                    mapper.lockYCbCr(*b.buffer, GRALLOC_USAGE_SW_WRITE_OFTEN, android::Rect(w, h), &dst) == android::OK) {
                    if (decodeJpeg((const uint8_t *)mem->data, mem->size, dst, w, h))
                        b.status = CAMERA3_BUFFER_STATUS_OK;
                    mapper.unlock(*b.buffer);
                }
                continue;
            }
            if (mem && mem->data && mem->size >= (size_t)stride * scan * 3 / 2) {
                src.y = mem->data;
                src.cr = (uint8_t *)mem->data + (size_t)stride * scan;
                src.cb = (uint8_t *)src.cr + 1;
                src.ystride = stride;
                src.cstride = stride;
                src.chroma_step = 2;
                if (mapper.lockYCbCr(*b.buffer, GRALLOC_USAGE_SW_WRITE_OFTEN, android::Rect(w, h), &dst) == android::OK) {
                    copyYcbcr(src, w, h, dst, w, h);
                    mapper.unlock(*b.buffer);
                    b.status = CAMERA3_BUFFER_STATUS_OK;
                }
            } else {
                ALOGE("YUV still: %zu bytes for %dx%d", mem ? mem->size : 0, w, h);
            }
            continue;
        }
        waitFence(b);
        void *out = nullptr;
        // The framework sizes BLOB buffers itself; read the real size from the
        // dma-buf behind the handle.
        uint32_t size = 0;
        if ((*b.buffer)->numFds > 0) {
            off_t end = lseek((*b.buffer)->data[0], 0, SEEK_END);
            if (end > 0) size = (uint32_t)end;
        }
        if (!size) size = kJpegMax;
        int status = CAMERA3_BUFFER_STATUS_ERROR;
        if (mem && mem->data && mapper.lock(*b.buffer, GRALLOC_USAGE_SW_WRITE_OFTEN,
                                            android::Rect((int)size, 1), &out) == android::OK) {
            size_t jpegSize = mem->size;
            // trim trailing padding after EOI
            const uint8_t *j = (const uint8_t *)mem->data;
            for (size_t i = jpegSize; i >= 2; i--) if (j[i - 2] == 0xFF && j[i - 1] == 0xD9) { jpegSize = i; break; }
            if (jpegSize + sizeof(camera3_jpeg_blob_t) <= size) {
                memcpy(out, mem->data, jpegSize);
                camera3_jpeg_blob_t blob{CAMERA3_JPEG_BLOB_ID, (uint32_t)jpegSize};
                memcpy((uint8_t *)out + size - sizeof(blob), &blob, sizeof(blob));
                status = CAMERA3_BUFFER_STATUS_OK;
            } else {
                ALOGE("JPEG %zu does not fit %u", jpegSize, size);
            }
            mapper.unlock(*b.buffer);
        }
        b.release_fence = -1;
        b.status = status;
    }
    sendResult(*r, r->blobBuffers, r->previewBuffers.empty());
    cv.notify_all();
    bool more = !capturing.empty();
    if (more) pictureInFlight = true;
    post([this, more] {
        // A non-ZSL capture stops the HAL1 preview; resume it.
        if (!hal1->ops->preview_enabled(hal1)) previewRunning = hal1->ops->start_preview(hal1) == 0;
        if (more) takePicture();
    });
}

void Device::onNotify(int32_t msg, int32_t ext1, int32_t) {
    std::lock_guard<std::mutex> l(lock);
    if (msg == CAMERA_MSG_FOCUS) {
        afState = ext1 ? ANDROID_CONTROL_AF_STATE_FOCUSED_LOCKED : ANDROID_CONTROL_AF_STATE_NOT_FOCUSED_LOCKED;
    } else if (msg == CAMERA_MSG_FOCUS_MOVE) {
        if (afState != ANDROID_CONTROL_AF_STATE_FOCUSED_LOCKED &&
            afState != ANDROID_CONTROL_AF_STATE_NOT_FOCUSED_LOCKED &&
            afState != ANDROID_CONTROL_AF_STATE_ACTIVE_SCAN)
            afState = ext1 ? ANDROID_CONTROL_AF_STATE_PASSIVE_SCAN : ANDROID_CONTROL_AF_STATE_PASSIVE_FOCUSED;
    } else if (msg == CAMERA_MSG_ERROR) {
        camera3_notify_msg_t m{};
        m.type = CAMERA3_MSG_ERROR;
        m.message.error.error_code = CAMERA3_MSG_ERROR_DEVICE;
        cb->notify(cb, &m);
    }
}

// HAL1 faces use [-1000, 1000] over the full field of view.
void Device::onFaces(const camera_frame_metadata_t *md) {
    std::lock_guard<std::mutex> l(lock);
    faceRects.clear();
    faceScores.clear();
    for (int i = 0; i < md->number_of_faces && i < spec->maxFaces; i++) {
        const camera_face_t &f = md->faces[i];
        auto x = [&](int v) { return std::clamp((v + 1000) * spec->activeW / 2000, 0, spec->activeW - 1); };
        auto y = [&](int v) { return std::clamp((v + 1000) * spec->activeH / 2000, 0, spec->activeH - 1); };
        faceRects.insert(faceRects.end(), {x(f.rect[0]), y(f.rect[1]), x(f.rect[2]), y(f.rect[3])});
        faceScores.push_back((uint8_t)std::clamp(f.score, 1, 100));
    }
}

int Device::flush() {
    std::unique_lock<std::mutex> l(lock);
    flushing = true;
    cv.notify_all();
    auto fail = [&](std::shared_ptr<Request> r) {
        camera3_notify_msg_t m{};
        m.type = CAMERA3_MSG_ERROR;
        m.message.error.frame_number = r->frame;
        m.message.error.error_code = CAMERA3_MSG_ERROR_REQUEST;
        cb->notify(cb, &m);
        std::vector<camera3_stream_buffer_t> all = r->previewBuffers;
        all.insert(all.end(), r->blobBuffers.begin(), r->blobBuffers.end());
        returnBuffers(*r, all, CAMERA3_BUFFER_STATUS_ERROR);
        camera3_capture_result_t res{};
        res.frame_number = r->frame;
        res.num_output_buffers = all.size();
        res.output_buffers = all.data();
        cb->process_capture_result(cb, &res);
    };
    while (!pending.empty()) { fail(pending.front()); pending.pop_front(); }
    // In-flight JPEG captures complete normally; wait briefly for them.
    cv.wait_for(l, std::chrono::seconds(3), [&] { return capturing.empty(); });
    while (!capturing.empty()) { fail(capturing.front()); capturing.pop_front(); }
    flushing = false;
    return 0;
}

// --- camera3_device_ops trampolines -------------------------------------------

int opsInitialize(const camera3_device *d, const camera3_callback_ops_t *o) { return dev(d)->initialize(o); }
int opsConfigure(const camera3_device *d, camera3_stream_configuration_t *l) { return dev(d)->configure(l); }
const camera_metadata_t *opsDefaults(const camera3_device *d, int t) { return dev(d)->defaults(t); }
int opsProcess(const camera3_device *d, camera3_capture_request_t *r) { return dev(d)->process(r); }
void opsDump(const camera3_device *, int) {}
int opsFlush(const camera3_device *d) { return dev(d)->flush(); }
int opsClose(hw_device_t *d) { delete reinterpret_cast<Device *>(d); return 0; }

}  // namespace

bool hal3Enabled(int camera_id) {
    return (camera_id == 0 || camera_id == 1) && property_get_bool("persist.vendor.camera.hal3", true);
}

const camera_metadata_t *staticInfo(int camera_id) {
    static camera_metadata_t *rear = buildStaticInfo(kRear);
    static camera_metadata_t *front = buildStaticInfo(kFront);
    return camera_id == 0 ? rear : front;
}

int openCamera3(const hw_module_t *module, int camera_id, Hal1OpenFn open, hw_device_t **device) {
    auto d = std::make_unique<Device>();
    d->spec = &specFor(camera_id);
    int rc = open(module, camera_id, &d->hal1);
    if (rc) return rc;
    d->base.common.tag = HARDWARE_DEVICE_TAG;
    d->base.common.version = CAMERA_DEVICE_API_VERSION_3_4;
    d->base.common.module = const_cast<hw_module_t *>(module);
    d->base.common.close = opsClose;
    d->ops.initialize = opsInitialize;
    d->ops.configure_streams = opsConfigure;
    d->ops.construct_default_request_settings = opsDefaults;
    d->ops.process_capture_request = opsProcess;
    d->ops.dump = opsDump;
    d->ops.flush = opsFlush;
    d->base.ops = &d->ops;
    d->base.priv = d.get();
    auto &w = d->window;
    w.dev = d.get();
    w.ops.dequeue_buffer = pwDequeue;
    w.ops.enqueue_buffer = pwEnqueue;
    w.ops.cancel_buffer = pwCancel;
    w.ops.set_buffer_count = pwSetCount;
    w.ops.set_buffers_geometry = pwSetGeometry;
    w.ops.set_crop = pwSetCrop;
    w.ops.set_usage = pwSetUsage;
    w.ops.set_swap_interval = pwSetSwap;
    w.ops.get_min_undequeued_buffer_count = pwMinUndequeued;
    w.ops.lock_buffer = pwLock;
    w.ops.set_timestamp = pwSetTimestamp;
    *device = &d.release()->base.common;
    return 0;
}

}  // namespace a3cam
