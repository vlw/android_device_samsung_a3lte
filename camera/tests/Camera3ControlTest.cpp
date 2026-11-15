// Explicit on-device check of camera3 controls through the NDK Camera2 API.
// Runs a repeating 640x480 YUV request, changes one control at a time and
// prints mean luma / chroma of the frames that follow. Run as root.
#include <camera/NdkCameraCaptureSession.h>
#include <camera/NdkCameraDevice.h>
#include <camera/NdkCameraManager.h>
#include <camera/NdkCameraMetadata.h>
#include <android/binder_process.h>
#include <media/NdkImageReader.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

static std::mutex gLock;
static double gY, gU, gV;
static int gFrames;
static std::atomic<uint8_t> gAeState{255}, gAfState{255}, gAwbState{255};

static void onImage(void *, AImageReader *reader) {
    AImage *img = nullptr;
    if (AImageReader_acquireLatestImage(reader, &img) != AMEDIA_OK || !img) return;
    uint8_t *y, *u, *v;
    int ylen, ulen, vlen, ystride, cstride, cstep;
    AImage_getPlaneData(img, 0, &y, &ylen);
    AImage_getPlaneData(img, 1, &u, &ulen);
    AImage_getPlaneData(img, 2, &v, &vlen);
    AImage_getPlaneRowStride(img, 0, &ystride);
    AImage_getPlaneRowStride(img, 1, &cstride);
    AImage_getPlanePixelStride(img, 1, &cstep);
    double sy = 0, su = 0, sv = 0;
    int n = 0, cn = 0;
    for (int r = 0; r < 480; r += 8)
        for (int c = 0; c < 640; c += 8) { sy += y[r * ystride + c]; n++; }
    for (int r = 0; r < 240; r += 4)
        for (int c = 0; c < 320; c += 4) { su += u[r * cstride + c * cstep]; sv += v[r * cstride + c * cstep]; cn++; }
    {
        std::lock_guard<std::mutex> l(gLock);
        gY = sy / n; gU = su / cn; gV = sv / cn; gFrames++;
    }
    AImage_delete(img);
}

static void onResult(void *, ACameraCaptureSession *, ACaptureRequest *, const ACameraMetadata *md) {
    ACameraMetadata_const_entry e;
    if (ACameraMetadata_getConstEntry(md, ACAMERA_CONTROL_AE_STATE, &e) == ACAMERA_OK) gAeState = e.data.u8[0];
    if (ACameraMetadata_getConstEntry(md, ACAMERA_CONTROL_AF_STATE, &e) == ACAMERA_OK) gAfState = e.data.u8[0];
    if (ACameraMetadata_getConstEntry(md, ACAMERA_CONTROL_AWB_STATE, &e) == ACAMERA_OK) gAwbState = e.data.u8[0];
}

static std::atomic<int> gFaceResults{0}, gFacesSeen{0}, gMaxFaces{0};
static void onFaceResult(void *, ACameraCaptureSession *, ACaptureRequest *, const ACameraMetadata *md) {
    ACameraMetadata_const_entry e;
    if (ACameraMetadata_getConstEntry(md, ACAMERA_STATISTICS_FACE_RECTANGLES, &e) == ACAMERA_OK) {
        gFaceResults++;
        int n = e.count / 4;
        if (n > 0) gFacesSeen++;
        if (n > gMaxFaces) gMaxFaces = n;
    }
}
static void noopDev(void *, ACameraDevice *) {}
static void errDev(void *, ACameraDevice *, int e) { printf("device error %d\n", e); }
static void noopSess(void *, ACameraCaptureSession *) {}


static std::atomic<int> gStillCount{0};
static double gStillLuma = -1;
static int gStillBytes = 0, gStillW = 0, gStillH = 0;
static bool gStillJpegOk = false;

static void onStill(void *, AImageReader *reader) {
    AImage *img = nullptr;
    if (AImageReader_acquireNextImage(reader, &img) != AMEDIA_OK || !img) return;
    int32_t fmt = 0, w = 0, h = 0;
    AImage_getFormat(img, &fmt); AImage_getWidth(img, &w); AImage_getHeight(img, &h);
    uint8_t *d; int len;
    AImage_getPlaneData(img, 0, &d, &len);
    std::lock_guard<std::mutex> l(gLock);
    gStillW = w; gStillH = h; gStillBytes = len;
    if (fmt == AIMAGE_FORMAT_JPEG) {
        gStillJpegOk = len > 1000 && d[0] == 0xFF && d[1] == 0xD8;
        if (FILE *f = fopen("/data/local/tmp/a3_still.jpg", "wb")) { fwrite(d, 1, len, f); fclose(f); }
    } else {
        int ys; AImage_getPlaneRowStride(img, 0, &ys);
        double sum = 0; int n = 0;
        for (int r = 0; r < h; r += 16) for (int c = 0; c < w; c += 16) { sum += d[r * ys + c]; n++; }
        gStillLuma = sum / n;
    }
    gStillCount++;
    AImage_delete(img);
}

static std::pair<int, int> largest(ACameraMetadata *chars, int32_t format) {
    ACameraMetadata_const_entry e;
    ACameraMetadata_getConstEntry(chars, ACAMERA_SCALER_AVAILABLE_STREAM_CONFIGURATIONS, &e);
    std::pair<int, int> best{0, 0};
    for (uint32_t i = 0; i + 3 < e.count; i += 4)
        if (e.data.i32[i] == format && e.data.i32[i + 3] == 0 &&
            (int64_t)e.data.i32[i + 1] * e.data.i32[i + 2] > (int64_t)best.first * best.second)
            best = {e.data.i32[i + 1], e.data.i32[i + 2]};
    return best;
}

struct Session {
    ACameraDevice *dev = nullptr;
    ACameraCaptureSession *sess = nullptr;
    ACaptureSessionOutputContainer *outs = nullptr;
};

static ANativeWindow *makeReader(int w, int h, int fmt, int n, AImageReader_ImageCallback cb, AImageReader **r) {
    AImageReader_new(w, h, fmt, n, r);
    AImageReader_ImageListener *il = new AImageReader_ImageListener{nullptr, cb};
    AImageReader_setImageListener(*r, il);
    ANativeWindow *win = nullptr;
    AImageReader_getWindow(*r, &win);
    return win;
}

static int openSession(ACameraManager *mgr, const char *id, std::vector<ANativeWindow *> wins, Session &s) {
    static ACameraDevice_StateCallbacks dcb{nullptr, noopDev, errDev};
    if (ACameraManager_openCamera(mgr, id, &dcb, &s.dev) != ACAMERA_OK) return -1;
    ACaptureSessionOutputContainer_create(&s.outs);
    for (auto *w : wins) {
        ACaptureSessionOutput *o; ACaptureSessionOutput_create(w, &o);
        ACaptureSessionOutputContainer_add(s.outs, o);
    }
    static ACameraCaptureSession_stateCallbacks scb{nullptr, noopSess, noopSess, noopSess};
    return ACameraDevice_createCaptureSession(s.dev, s.outs, &scb, &s.sess) == ACAMERA_OK ? 0 : -2;
}

static ACaptureRequest *makeRequest(ACameraDevice *dev, ACameraDevice_request_template t, std::vector<ANativeWindow *> wins) {
    ACaptureRequest *r; ACameraDevice_createCaptureRequest(dev, t, &r);
    for (auto *w : wins) { ACameraOutputTarget *tg; ACameraOutputTarget_create(w, &tg); ACaptureRequest_addTarget(r, tg); }
    return r;
}

static int stillTest(ACameraManager *mgr, const char *id, ACameraMetadata *chars, bool flash, bool hdr = false) {
    int fails = 0;
    for (int32_t fmt : {AIMAGE_FORMAT_JPEG, AIMAGE_FORMAT_YUV_420_888}) {
        auto sz = largest(chars, fmt);
        AImageReader *pr, *sr;
        ANativeWindow *pw = makeReader(640, 480, AIMAGE_FORMAT_YUV_420_888, 8, onImage, &pr);
        ANativeWindow *sw = makeReader(sz.first, sz.second, fmt, 2, onStill, &sr);
        Session s;
        if (openSession(mgr, id, {pw, sw}, s)) { printf("still: session failed\n"); return 1; }
        ACaptureRequest *prev = makeRequest(s.dev, TEMPLATE_PREVIEW, {pw});
        if (flash) { uint8_t m = ACAMERA_CONTROL_AE_MODE_ON_ALWAYS_FLASH; ACaptureRequest_setEntry_u8(prev, ACAMERA_CONTROL_AE_MODE, 1, &m); }
        auto setHdr = [&](ACaptureRequest *q) {
            if (!hdr) return;
            uint8_t cm = ACAMERA_CONTROL_MODE_USE_SCENE_MODE, sm = ACAMERA_CONTROL_SCENE_MODE_HDR;
            ACaptureRequest_setEntry_u8(q, ACAMERA_CONTROL_MODE, 1, &cm);
            ACaptureRequest_setEntry_u8(q, ACAMERA_CONTROL_SCENE_MODE, 1, &sm);
        };
        setHdr(prev);
        ACameraCaptureSession_setRepeatingRequest(s.sess, nullptr, 1, &prev, nullptr);
        std::this_thread::sleep_for(std::chrono::seconds(3));
        if (flash) {
            ACaptureRequest *pre = makeRequest(s.dev, TEMPLATE_PREVIEW, {pw});
            uint8_t m = ACAMERA_CONTROL_AE_MODE_ON_ALWAYS_FLASH, t = ACAMERA_CONTROL_AE_PRECAPTURE_TRIGGER_START;
            ACaptureRequest_setEntry_u8(pre, ACAMERA_CONTROL_AE_MODE, 1, &m);
            ACaptureRequest_setEntry_u8(pre, ACAMERA_CONTROL_AE_PRECAPTURE_TRIGGER, 1, &t);
            ACameraCaptureSession_capture(s.sess, nullptr, 1, &pre, nullptr);
            std::this_thread::sleep_for(std::chrono::milliseconds(800));
        }
        ACaptureRequest *cap = makeRequest(s.dev, TEMPLATE_STILL_CAPTURE, {sw});
        if (flash) { uint8_t m = ACAMERA_CONTROL_AE_MODE_ON_ALWAYS_FLASH; ACaptureRequest_setEntry_u8(cap, ACAMERA_CONTROL_AE_MODE, 1, &m); }
        setHdr(cap);
        int before = gStillCount;
        gStillJpegOk = false; gStillLuma = -1;
        ACameraCaptureSession_capture(s.sess, nullptr, 1, &cap, nullptr);
        for (int i = 0; i < 150 && gStillCount == before; i++) std::this_thread::sleep_for(std::chrono::milliseconds(100));
        bool ok = gStillCount > before && gStillW == sz.first && gStillH == sz.second &&
                  (fmt == AIMAGE_FORMAT_JPEG ? gStillJpegOk : gStillLuma > 5);
        printf("still %s%s%s %dx%d: %s (got %dx%d, %d bytes, luma %.1f)\n", fmt == AIMAGE_FORMAT_JPEG ? "JPEG" : "YUV",
               flash ? "+flash" : "", hdr ? "+hdr" : "", sz.first, sz.second, ok ? "OK" : "FAIL", gStillW, gStillH, gStillBytes, gStillLuma);
        if (!ok) fails++;
        // preview must keep running after the capture (HDR restarts it)
        std::this_thread::sleep_for(std::chrono::seconds(1));
        { std::lock_guard<std::mutex> l(gLock); gFrames = 0; }
        std::this_thread::sleep_for(std::chrono::seconds(1));
        { std::lock_guard<std::mutex> l(gLock); printf("  preview after capture: %d frames/s\n", gFrames); if (gFrames < 5) fails++; }
        ACameraCaptureSession_stopRepeating(s.sess);
        ACameraCaptureSession_close(s.sess);
        ACameraDevice_close(s.dev);
        AImageReader_delete(pr); AImageReader_delete(sr);
    }
    return fails;
}

static int fpsTest(ACameraManager *mgr, const char *id) {
    AImageReader *r;
    ANativeWindow *w = makeReader(1920, 1080, AIMAGE_FORMAT_YUV_420_888, 8, onImage, &r);
    AImageReader *pr;
    ANativeWindow *pw = makeReader(640, 480, AIMAGE_FORMAT_YUV_420_888, 8, onImage, &pr);
    Session s;
    if (openSession(mgr, id, {w, pw}, s)) { printf("fps: session failed\n"); return 1; }
    ACaptureRequest *req = makeRequest(s.dev, TEMPLATE_RECORD, {w, pw});
    ACameraCaptureSession_setRepeatingRequest(s.sess, nullptr, 1, &req, nullptr);
    std::this_thread::sleep_for(std::chrono::seconds(2));
    { std::lock_guard<std::mutex> l(gLock); gFrames = 0; }
    std::this_thread::sleep_for(std::chrono::seconds(5));
    int frames; { std::lock_guard<std::mutex> l(gLock); frames = gFrames; }
    // both readers count; report per stream
    printf("record template 1080p+preview: %.1f fps per stream\n", frames / 2 / 5.0);
    ACameraCaptureSession_stopRepeating(s.sess);
    ACameraCaptureSession_close(s.sess);
    ACameraDevice_close(s.dev);
    AImageReader_delete(r); AImageReader_delete(pr);
    return frames / 10.0 < 20;
}

static int facesTest(ACameraManager *mgr, const char *id) {
    AImageReader *r;
    ANativeWindow *w = makeReader(640, 480, AIMAGE_FORMAT_YUV_420_888, 8, onImage, &r);
    Session s;
    if (openSession(mgr, id, {w}, s)) { printf("faces: session failed\n"); return 1; }
    ACaptureRequest *req = makeRequest(s.dev, TEMPLATE_PREVIEW, {w});
    uint8_t m = ACAMERA_STATISTICS_FACE_DETECT_MODE_SIMPLE;
    ACaptureRequest_setEntry_u8(req, ACAMERA_STATISTICS_FACE_DETECT_MODE, 1, &m);
    ACameraCaptureSession_captureCallbacks cb{};
    cb.onCaptureCompleted = onFaceResult;
    { std::lock_guard<std::mutex> l(gLock); gFrames = 0; }
    ACameraCaptureSession_setRepeatingRequest(s.sess, &cb, 1, &req, nullptr);
    std::this_thread::sleep_for(std::chrono::seconds(6));
    int frames; { std::lock_guard<std::mutex> l(gLock); frames = gFrames; }
    printf("faces: %d frames, %d results with face keys, %d with faces, max %d\n", frames, (int)gFaceResults,
           (int)gFacesSeen, (int)gMaxFaces);
    ACameraCaptureSession_close(s.sess);
    ACameraDevice_close(s.dev);
    AImageReader_delete(r);
    // Without a face in view the face keys stay empty; only streaming is checked.
    return frames < 30;
}

static int reopenTest(ACameraManager *mgr, const char *id) {
    int fails = 0;
    for (int i = 0; i < 5; i++) {
        AImageReader *r;
        ANativeWindow *w = makeReader(1280, 720, AIMAGE_FORMAT_YUV_420_888, 8, onImage, &r);
        Session s;
        if (openSession(mgr, id, {w}, s)) { printf("reopen %d: session failed\n", i); fails++; continue; }
        ACaptureRequest *req = makeRequest(s.dev, TEMPLATE_PREVIEW, {w});
        { std::lock_guard<std::mutex> l(gLock); gFrames = 0; }
        ACameraCaptureSession_setRepeatingRequest(s.sess, nullptr, 1, &req, nullptr);
        std::this_thread::sleep_for(std::chrono::milliseconds(1500));
        int frames; { std::lock_guard<std::mutex> l(gLock); frames = gFrames; }
        printf("reopen %d: %d frames\n", i, frames);
        if (frames < 5) fails++;
        ACameraCaptureSession_close(s.sess);  // close without stopRepeating: flush path
        ACameraDevice_close(s.dev);
        AImageReader_delete(r);
    }
    return fails;
}

int main(int argc, char **argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    ABinderProcess_startThreadPool();  // serves the ImageReader BufferQueue
    const char *id = argc > 1 ? argv[1] : "0";
    ACameraManager *mgr = ACameraManager_create();
    ACameraMetadata *chars = nullptr;
    if (ACameraManager_getCameraCharacteristics(mgr, id, &chars) != ACAMERA_OK) { printf("no camera %s\n", id); return 1; }
    ACameraMetadata_const_entry lvl;
    ACameraMetadata_getConstEntry(chars, ACAMERA_INFO_SUPPORTED_HARDWARE_LEVEL, &lvl);
    printf("hardware level %d\n", lvl.data.u8[0]);
    const char *mode = argc > 2 ? argv[2] : "controls";
    if (strcmp(mode, "controls")) {
        int fails = 0;
        if (!strcmp(mode, "still")) fails = stillTest(mgr, id, chars, argc > 3 && !strcmp(argv[3], "flash"),
                                                      argc > 3 && !strcmp(argv[3], "hdr"));
        else if (!strcmp(mode, "faces")) fails = facesTest(mgr, id);
        else if (!strcmp(mode, "fps")) fails = fpsTest(mgr, id);
        else if (!strcmp(mode, "reopen")) fails = reopenTest(mgr, id);
        printf("%s: %s\n", mode, fails ? "FAIL" : "PASS");
        ACameraMetadata_free(chars);
        ACameraManager_delete(mgr);
        return fails ? 1 : 0;
    }

    ACameraDevice_StateCallbacks dcb{nullptr, noopDev, errDev};
    ACameraDevice *dev = nullptr;
    if (ACameraManager_openCamera(mgr, id, &dcb, &dev) != ACAMERA_OK) { printf("open failed\n"); return 1; }

    AImageReader *reader = nullptr;
    AImageReader_new(640, 480, AIMAGE_FORMAT_YUV_420_888, 8, &reader);
    AImageReader_ImageListener il{nullptr, onImage};
    AImageReader_setImageListener(reader, &il);
    ANativeWindow *win = nullptr;
    AImageReader_getWindow(reader, &win);

    ACaptureSessionOutputContainer *outs = nullptr;
    ACaptureSessionOutputContainer_create(&outs);
    ACaptureSessionOutput *out = nullptr;
    ACaptureSessionOutput_create(win, &out);
    ACaptureSessionOutputContainer_add(outs, out);
    ACameraCaptureSession_stateCallbacks scb{nullptr, noopSess, noopSess, noopSess};
    ACameraCaptureSession *sess = nullptr;
    if (ACameraDevice_createCaptureSession(dev, outs, &scb, &sess) != ACAMERA_OK) { printf("session failed\n"); return 1; }

    ACaptureRequest *req = nullptr;
    printf("createCaptureRequest %d\n", ACameraDevice_createCaptureRequest(dev, TEMPLATE_PREVIEW, &req));
    ACameraOutputTarget *tgt = nullptr;
    ACameraOutputTarget_create(win, &tgt);
    ACaptureRequest_addTarget(req, tgt);
    ACameraCaptureSession_captureCallbacks ccb{};
    ccb.onCaptureCompleted = onResult;

    auto run = [&](const char *label, int settleMs) {
        int rc = ACameraCaptureSession_setRepeatingRequest(sess, &ccb, 1, &req, nullptr);
        if (rc) printf("setRepeatingRequest %d\n", rc);
        std::this_thread::sleep_for(std::chrono::milliseconds(settleMs));
        std::lock_guard<std::mutex> l(gLock);
        printf("%-28s Y %6.1f U %6.1f V %6.1f frames %d ae %d af %d awb %d\n", label, gY, gU, gV, gFrames,
               (int)gAeState, (int)gAfState, (int)gAwbState);
        gFrames = 0;
    };
    auto setU8 = [&](uint32_t tag, uint8_t v) { ACaptureRequest_setEntry_u8(req, tag, 1, &v); };
    auto setI32 = [&](uint32_t tag, int32_t v) { ACaptureRequest_setEntry_i32(req, tag, 1, &v); };

    run("baseline", 3000);
    setI32(ACAMERA_CONTROL_AE_EXPOSURE_COMPENSATION, 20); run("ev +2", 2500);
    setI32(ACAMERA_CONTROL_AE_EXPOSURE_COMPENSATION, -20); run("ev -2", 2500);
    setI32(ACAMERA_CONTROL_AE_EXPOSURE_COMPENSATION, 0); run("ev 0", 2500);
    setU8(ACAMERA_CONTROL_AE_LOCK, ACAMERA_CONTROL_AE_LOCK_ON); run("ae lock", 1500);
    setI32(ACAMERA_CONTROL_AE_EXPOSURE_COMPENSATION, 20); run("ae lock + ev +2 (no change)", 2500);
    setU8(ACAMERA_CONTROL_AE_LOCK, ACAMERA_CONTROL_AE_LOCK_OFF); run("ae unlock (ev +2 applies)", 2500);
    setI32(ACAMERA_CONTROL_AE_EXPOSURE_COMPENSATION, 0); run("ev 0", 2500);
    setU8(ACAMERA_CONTROL_AWB_MODE, ACAMERA_CONTROL_AWB_MODE_INCANDESCENT); run("awb incandescent", 2500);
    setU8(ACAMERA_CONTROL_AWB_MODE, ACAMERA_CONTROL_AWB_MODE_CLOUDY_DAYLIGHT); run("awb cloudy", 2500);
    setU8(ACAMERA_CONTROL_AWB_MODE, ACAMERA_CONTROL_AWB_MODE_AUTO); run("awb auto", 2500);
    setU8(ACAMERA_CONTROL_AWB_LOCK, ACAMERA_CONTROL_AWB_LOCK_ON); run("awb lock", 1500);
    setU8(ACAMERA_CONTROL_AWB_LOCK, ACAMERA_CONTROL_AWB_LOCK_OFF); run("awb unlock", 1500);
    setU8(ACAMERA_CONTROL_EFFECT_MODE, ACAMERA_CONTROL_EFFECT_MODE_MONO); run("effect mono", 2000);
    setU8(ACAMERA_CONTROL_EFFECT_MODE, ACAMERA_CONTROL_EFFECT_MODE_OFF); run("effect off", 2000);
    int32_t crop[4] = {1224, 918, 816, 612};  // 4x centre
    ACaptureRequest_setEntry_i32(req, ACAMERA_SCALER_CROP_REGION, 4, crop); run("zoom 4x", 2500);
    int32_t full[4] = {0, 0, 3264, 2448};
    ACaptureRequest_setEntry_i32(req, ACAMERA_SCALER_CROP_REGION, 4, full); run("zoom 1x", 2500);
    setU8(ACAMERA_FLASH_MODE, ACAMERA_FLASH_MODE_TORCH); run("torch on", 2500);
    setU8(ACAMERA_FLASH_MODE, ACAMERA_FLASH_MODE_OFF); run("torch off", 2500);

    ACameraCaptureSession_stopRepeating(sess);
    ACameraCaptureSession_close(sess);
    ACameraDevice_close(dev);
    AImageReader_delete(reader);
    ACameraMetadata_free(chars);
    ACameraManager_delete(mgr);
    printf("done\n");
    return 0;
}
