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

static void noopDev(void *, ACameraDevice *) {}
static void errDev(void *, ACameraDevice *, int e) { printf("device error %d\n", e); }
static void noopSess(void *, ACameraCaptureSession *) {}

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
