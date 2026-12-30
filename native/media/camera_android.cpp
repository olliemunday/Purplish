// Android: the guest's camera from the phone's, through the NDK's Camera2 (libcamera2ndk) and an AImageReader.
// Without CAMERA permission, or while the camera is taken or refused, the guest gets camera.cpp's test pattern.
// JPEG and picture decoding are camera_host.cpp's (libavcodec).
#include "media/camera.h"
#include "media/camera_android.h"
#include "media/camera_convert.h"
#include "host/sensors_android.h"

#include <camera/NdkCameraDevice.h>
#include <camera/NdkCameraManager.h>
#include <camera/NdkCameraMetadata.h>
#include <media/NdkImageReader.h>
#include <pthread.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>

// camera_host.cpp's jpeg() and decode(), under a namespace of their own (it also has the off-Apple start, stop and
// frame, which this file replaces). What it includes is included here first, so that it lands outside the namespace.
#if __has_include(<libavcodec/avcodec.h>)
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/pixdesc.h>
}
#endif
namespace camera_android_shared {
#include "media/camera_host.cpp"
}

namespace media::camera {
namespace {

std::mutex g_mu;   // what is asked for
std::condition_variable g_cv;
int g_users;                    // guest captures running
bool g_front, g_active = true;
int g_w, g_h;                   // the guest's picture
uint64_t g_asked;               // counts the changes to the above
bool g_thread;                  // the control thread runs
std::atomic<bool> g_lost{false};   // the open camera was taken away or failed

std::mutex g_frame_mu;          // the open camera's pictures
AImageReader* g_reader;
AImage* g_image;                // the newest one, kept until the next
bool g_refused;                 // the last open failed, or the camera went away: test pattern
bool g_open_front;
int g_sensor;                   // the open camera's ACAMERA_SENSOR_ORIENTATION
uint32_t g_patterns;

// The open camera (control thread only).
struct Camera {
    ACameraDevice* device = nullptr;
    ACaptureSessionOutputContainer* outputs = nullptr;
    ACaptureSessionOutput* output = nullptr;
    ACameraOutputTarget* target = nullptr;
    ACaptureRequest* request = nullptr;
    ACameraCaptureSession* session = nullptr;
    AImageReader* reader = nullptr;

    void close() {
        {
            std::lock_guard<std::mutex> lk(g_frame_mu);
            if (g_image) AImage_delete(g_image);
            g_image = nullptr, g_reader = nullptr;
        }
        if (session) ACameraCaptureSession_close(session);
        if (request) ACaptureRequest_free(request);
        if (target) ACameraOutputTarget_free(target);
        if (outputs) ACaptureSessionOutputContainer_free(outputs);
        if (output) ACaptureSessionOutput_free(output);
        if (device) ACameraDevice_close(device);
        if (reader) AImageReader_delete(reader);
        *this = {};
    }
};

// The callbacks run on the camera library's own thread; closing is the control thread's work.
void camera_lost(const char* why, int code) {
    if (!g_lost.exchange(true)) fprintf(stderr, "[camera] phone: camera %s (%d)\n", why, code);
    std::lock_guard<std::mutex> lk(g_mu);
    g_asked++;
    g_cv.notify_all();
}
void on_disconnected(void*, ACameraDevice*) { camera_lost("taken away", 0); }
void on_error(void*, ACameraDevice*, int error) { camera_lost("error", error); }
void on_session(void*, ACameraCaptureSession*) {}

// The camera facing front or back, its sensor's turn and its YUV sizes.
bool find(ACameraManager* manager, bool front, std::string& id, int& sensor, std::vector<std::pair<int, int>>& sizes) {
    ACameraIdList* list = nullptr;
    if (ACameraManager_getCameraIdList(manager, &list) != ACAMERA_OK || !list) return false;
    const uint8_t facing = front ? ACAMERA_LENS_FACING_FRONT : ACAMERA_LENS_FACING_BACK;
    bool found = false;
    for (int i = 0; i < list->numCameras && !found; i++) {
        ACameraMetadata* meta = nullptr;
        if (ACameraManager_getCameraCharacteristics(manager, list->cameraIds[i], &meta) != ACAMERA_OK) continue;
        ACameraMetadata_const_entry e{};
        if (ACameraMetadata_getConstEntry(meta, ACAMERA_LENS_FACING, &e) == ACAMERA_OK && e.data.u8[0] == facing) {
            found = true;
            id = list->cameraIds[i];
            sensor = ACameraMetadata_getConstEntry(meta, ACAMERA_SENSOR_ORIENTATION, &e) == ACAMERA_OK ? e.data.i32[0] : 90;
            if (ACameraMetadata_getConstEntry(meta, ACAMERA_SCALER_AVAILABLE_STREAM_CONFIGURATIONS, &e) == ACAMERA_OK)
                for (uint32_t k = 0; k + 3 < e.count; k += 4)   // format, width, height, is input
                    if (e.data.i32[k] == AIMAGE_FORMAT_YUV_420_888 && !e.data.i32[k + 3])
                        sizes.push_back({e.data.i32[k + 1], e.data.i32[k + 2]});
        }
        ACameraMetadata_free(meta);
    }
    ACameraManager_deleteCameraIdList(list);
    return found;
}

// False: with the reason in why. What was made stays in c for close().
bool open(ACameraManager* manager, bool front, int w, int h, Camera& c, std::string& why) {
    std::string id;
    int sensor = 90;
    std::vector<std::pair<int, int>> sizes;
    if (!find(manager, front, id, sensor, sizes)) { why = "the phone has no such camera"; return false; }
    const bool quarter = camera_android::guest_turn(front, sensor, sensors_android::rotation() * 90) % 180;
    const auto size = camera_android::pick_size(sizes, quarter ? h : w, quarter ? w : h);
    if (!size.first) { why = "no YUV sizes"; return false; }

    static ACameraDevice_StateCallbacks device_callbacks{nullptr, on_disconnected, on_error};
    camera_status_t s = ACameraManager_openCamera(manager, id.c_str(), &device_callbacks, &c.device);
    if (s != ACAMERA_OK) {
        c.device = nullptr;
        why = s == ACAMERA_ERROR_PERMISSION_DENIED  ? "no CAMERA permission"
              : s == ACAMERA_ERROR_CAMERA_IN_USE    ? "the camera is in use"
              : s == ACAMERA_ERROR_MAX_CAMERA_IN_USE ? "too many cameras are in use"
              : s == ACAMERA_ERROR_CAMERA_DISABLED  ? "the camera is disabled"
                                                    : "open failed (" + std::to_string((int)s) + ")";
        return false;
    }
    ANativeWindow* window = nullptr;
    if (AImageReader_new(size.first, size.second, AIMAGE_FORMAT_YUV_420_888, 4, &c.reader) != AMEDIA_OK ||
        AImageReader_getWindow(c.reader, &window) != AMEDIA_OK) { why = "no image reader"; return false; }
    static ACameraCaptureSession_stateCallbacks session_callbacks{nullptr, on_session, on_session, on_session};
    bool ok = ACaptureSessionOutputContainer_create(&c.outputs) == ACAMERA_OK &&
              ACaptureSessionOutput_create(window, &c.output) == ACAMERA_OK &&
              ACaptureSessionOutputContainer_add(c.outputs, c.output) == ACAMERA_OK &&
              ACameraOutputTarget_create(window, &c.target) == ACAMERA_OK &&
              ACameraDevice_createCaptureRequest(c.device, TEMPLATE_PREVIEW, &c.request) == ACAMERA_OK &&
              ACaptureRequest_addTarget(c.request, c.target) == ACAMERA_OK &&
              ACameraDevice_createCaptureSession(c.device, c.outputs, &session_callbacks, &c.session) == ACAMERA_OK &&
              ACameraCaptureSession_setRepeatingRequest(c.session, nullptr, 1, &c.request, nullptr) == ACAMERA_OK;
    if (!ok) { why = "the capture session failed"; return false; }
    fprintf(stderr, "[camera] phone: %s camera %s open %dx%d for %dx%d, sensor %d\n", front ? "front" : "back",
            id.c_str(), size.first, size.second, w, h, sensor);
    std::lock_guard<std::mutex> lk(g_frame_mu);
    g_reader = c.reader, g_sensor = sensor, g_open_front = front, g_refused = false;
    return true;
}

// Opens and closes the camera to follow what is asked for. Ends when nothing is asked for.
void control() {
    pthread_setname_np(pthread_self(), "camera");
    ACameraManager* manager = ACameraManager_create();
    Camera camera;
    bool open_front = false;
    int open_w = 0, open_h = 0;
    std::string said;   // the last reason for no camera, so that retries stay quiet
    std::unique_lock<std::mutex> lk(g_mu);
    for (;;) {
        const bool want = g_users > 0 && g_active;
        const bool front = g_front;
        const int w = g_w, h = g_h;
        const uint64_t asked = g_asked;
        const bool lost = g_lost.exchange(false);
        if (camera.device && (!want || lost || front != open_front || w != open_w || h != open_h)) {
            lk.unlock();
            camera.close();
            if (!lost) fprintf(stderr, "[camera] phone: camera closed\n");
            else {
                std::lock_guard<std::mutex> f(g_frame_mu);
                g_refused = true;
            }
            lk.lock();
            if (lost) g_cv.wait_for(lk, std::chrono::seconds(1));
            continue;
        }
        if (!want) break;
        if (!camera.device) {
            lk.unlock();
            std::string why;
            const bool ok = open(manager, front, w, h, camera, why);
            if (!ok) {
                camera.close();
                if (why != said) fprintf(stderr, "[camera] phone: %s: test pattern\n", why.c_str());
                std::lock_guard<std::mutex> f(g_frame_mu);
                g_refused = true;
            }
            said = why;
            lk.lock();
            if (ok) open_front = front, open_w = w, open_h = h;
            else   // try again: the permission may arrive, the other app may let go
                g_cv.wait_for(lk, std::chrono::seconds(1), [&] { return g_asked != asked; });
            continue;
        }
        g_cv.wait(lk, [&] { return g_asked != asked; });
    }
    g_thread = false;
    lk.unlock();
    ACameraManager_delete(manager);
}

void changed() {   // g_mu held
    g_asked++;
    if (!g_thread && g_users > 0 && g_active) {
        g_thread = true;
        std::thread(control).detach();
    }
    g_cv.notify_all();
}

}  // namespace

bool start(bool front, int w, int h) {
    std::lock_guard<std::mutex> lk(g_mu);
    if (!g_users) {
        std::lock_guard<std::mutex> f(g_frame_mu);
        g_refused = false;
    }
    g_users++, g_front = front, g_w = w, g_h = h;
    changed();
    return true;   // always: frame() gives the test pattern when there is no camera, and the camera once there is
}

void stop() {
    std::lock_guard<std::mutex> lk(g_mu);
    if (!g_users) return;
    g_users--;
    changed();
}

// The newest picture, or while there is none: the test pattern if the camera was refused, else black (it is opening).
bool frame(int w, int h, std::vector<uint8_t>& y, std::vector<uint8_t>& uv) {
    std::lock_guard<std::mutex> lk(g_frame_mu);
    if (g_reader) {
        AImage* next = nullptr;
        if (AImageReader_acquireLatestImage(g_reader, &next) == AMEDIA_OK && next) {
            if (g_image) AImage_delete(g_image);
            g_image = next;
        }
    }
    if (g_image) {
        camera_android::Source s{};
        uint8_t* data[3] = {};
        int len[3] = {}, row[3] = {}, step[3] = {};
        int32_t sw = 0, sh = 0;
        bool ok = AImage_getWidth(g_image, &sw) == AMEDIA_OK && AImage_getHeight(g_image, &sh) == AMEDIA_OK;
        for (int i = 0; i < 3 && ok; i++)
            ok = AImage_getPlaneData(g_image, i, &data[i], &len[i]) == AMEDIA_OK &&
                 AImage_getPlaneRowStride(g_image, i, &row[i]) == AMEDIA_OK &&
                 AImage_getPlanePixelStride(g_image, i, &step[i]) == AMEDIA_OK;
        // The last row of a plane may stop at its last pixel.
        for (int i = 0; i < 3 && ok; i++) {
            const int64_t pw = i ? sw / 2 : sw, ph = i ? sh / 2 : sh;
            ok = pw > 0 && ph > 0 && (ph - 1) * row[i] + (pw - 1) * step[i] < len[i];
        }
        if (ok && step[0] == 1) {
            s = {data[0], data[1], data[2], sw, sh, row[0], row[1], row[2], step[1], step[2]};
            const int turn = camera_android::guest_turn(g_open_front, g_sensor, sensors_android::rotation() * 90);
            camera_android::convert(s, turn, w, h, true, y, uv);
            return true;
        }
    }
    if (g_refused) media::testPattern(w, h, g_patterns++, g_open_front, y, uv);
    else y.assign((size_t)w * h, 16), uv.assign((size_t)w * ((h + 1) / 2), 128);
    return true;
}

bool jpeg(const uint8_t* y, size_t yRow, const uint8_t* uv, size_t uvRow, int w, int h, bool fullRange, float quality,
          std::vector<uint8_t>& out) {
    return camera_android_shared::media::camera::jpeg(y, yRow, uv, uvRow, w, h, fullRange, quality, out);
}

bool decode(const uint8_t* file, size_t len, int w, int h, std::vector<uint8_t>& rgbx) {
    return camera_android_shared::media::camera::decode(file, len, w, h, rgbx);
}

}  // namespace media::camera

namespace camera_android {
bool wanted() {
    std::lock_guard<std::mutex> lk(media::camera::g_mu);
    return media::camera::g_users > 0;
}
void app_active(bool active) {
    std::lock_guard<std::mutex> lk(media::camera::g_mu);
    if (media::camera::g_active == active) return;
    media::camera::g_active = active;
    media::camera::changed();
}
}  // namespace camera_android
