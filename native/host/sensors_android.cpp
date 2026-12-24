// app.h: the phone's motion sensors and location, handed to the guest; and what the guest uses of them and of the
// camera (media/camera_android.cpp). The motion sensors are read here through the NDK: the guest's sample period
// arrives in the core (Display::motionWanted), and no sample has to cross into Java. Location is LocationManager's,
// which only Java has (Sensors.java, through purplish_app_location).
#include "plat/android/app.h"

#include <android/looper.h>
#include <android/sensor.h>
#include <pthread.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>

#include "hid/gps.h"
#include "host/display.h"
#include "host/sensors_android.h"
#include "host/sensors_axes.h"
#include "media/camera_android.h"

// plat/android/app.cpp: hands a sample to the guest's sensors. Weak: without it samples go nowhere.
namespace purplish_app {
__attribute__((weak)) void motion(const host::MotionSample&);
}

namespace sensors_android {
namespace {

std::mutex g_mu;
uint32_t g_asked[3];       // the sample period the guest wants of each sensor, us; 0: none
bool g_active = true;      // the app is in front
bool g_thread;             // the reader thread runs
ALooper* g_looper;         // its looper, to wake it
std::atomic<int> g_rotation{0};

const int kTypes[3] = {ASENSOR_TYPE_ACCELEROMETER, ASENSOR_TYPE_GYROSCOPE, ASENSOR_TYPE_MAGNETIC_FIELD};
const char* const kNames[3] = {"accelerometer", "gyroscope", "compass"};

void deliver(const ASensorEvent& e) {
    float out[3];
    const int turned = g_rotation.load(std::memory_order_relaxed);
    if (e.type == ASENSOR_TYPE_ACCELEROMETER) {
        ios_accel(turned, e.data, out);
        purplish_app_motion(out, nullptr, nullptr);
    } else if (e.type == ASENSOR_TYPE_GYROSCOPE) {
        ios_vector(turned, e.data, out);
        purplish_app_motion(nullptr, out, nullptr);
    } else if (e.type == ASENSOR_TYPE_MAGNETIC_FIELD) {
        ios_vector(turned, e.data, out);
        purplish_app_motion(nullptr, nullptr, out);
    }
}

// Runs while a sensor is wanted.
void reader() {
    pthread_setname_np(pthread_self(), "sensors");
    ALooper* looper = ALooper_prepare(ALOOPER_PREPARE_ALLOW_NON_CALLBACKS);
    ALooper_acquire(looper);
    ASensorManager* manager = ASensorManager_getInstanceForPackage("org.purplish.app");
    ASensorEventQueue* queue = ASensorManager_createEventQueue(manager, looper, 1, nullptr, nullptr);
    const ASensor* sensor[3];
    for (int i = 0; i < 3; i++) sensor[i] = ASensorManager_getDefaultSensor(manager, kTypes[i]);
    uint32_t on[3] = {};   // the period each runs at
    for (;;) {
        uint32_t want[3];
        {
            std::lock_guard<std::mutex> lk(g_mu);
            g_looper = looper;
            bool any = false;
            for (int i = 0; i < 3; i++) any |= (want[i] = g_active ? sample_period(i, g_asked[i]) : 0) != 0;
            if (!any || !queue) {
                g_looper = nullptr, g_thread = false;
                break;
            }
        }
        for (int i = 0; i < 3; i++) {
            if (want[i] == on[i] || !sensor[i]) continue;
            const int32_t us = (int32_t)std::max<uint32_t>(want[i], (uint32_t)std::max(ASensor_getMinDelay(sensor[i]), 0));
            if (!want[i]) ASensorEventQueue_disableSensor(queue, sensor[i]);
            else if (!on[i]) ASensorEventQueue_registerSensor(queue, sensor[i], us, 0);
            else ASensorEventQueue_setEventRate(queue, sensor[i], us);
            on[i] = want[i];
            fprintf(stderr, "[sensors] %s %s", kNames[i], want[i] ? "every " : "off\n");
            if (want[i]) fprintf(stderr, "%u ms\n", want[i] / 1000);
        }
        if (ALooper_pollOnce(-1, nullptr, nullptr, nullptr) == ALOOPER_POLL_ERROR) break;
        ASensorEvent event;
        while (ASensorEventQueue_getEvents(queue, &event, 1) > 0) deliver(event);
    }
    if (queue) {
        for (int i = 0; i < 3; i++)
            if (on[i]) {
                ASensorEventQueue_disableSensor(queue, sensor[i]);
                fprintf(stderr, "[sensors] %s off\n", kNames[i]);
            }
        ASensorManager_destroyEventQueue(manager, queue);
    }
    {
        std::lock_guard<std::mutex> lk(g_mu);   // ended by an error: a later change starts a new thread
        if (g_looper == looper) g_looper = nullptr, g_thread = false;
    }
    ALooper_release(looper);
}

void changed() {   // g_mu held
    if (g_looper) ALooper_wake(g_looper);
    if (!g_thread && g_active && (g_asked[0] || g_asked[1] || g_asked[2])) {
        g_thread = true;
        std::thread(reader).detach();
    }
}

}  // namespace

void motion_wanted(int sensor, uint32_t us) {
    if (sensor < 0 || sensor > 2) return;
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_asked[sensor] == us) return;
    g_asked[sensor] = us;
    changed();
}

void app_active(bool active) {
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_active = active;
        changed();
    }
    camera_android::app_active(active);
}

uint32_t wanted() {
    uint32_t bits = 0;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (!g_active) return 0;
        for (int i = 0; i < 3; i++)
            if (g_asked[i]) bits |= 1u << i;
    }
    if (gps::in_use()) bits |= 1u << 3;
    if (camera_android::wanted()) bits |= 1u << 5;
    return bits;
}

int rotation() { return g_rotation.load(std::memory_order_relaxed); }

}  // namespace sensors_android

void purplish_app_rotation(int quarter_turns) { sensors_android::g_rotation = quarter_turns & 3; }

void purplish_app_motion(const float* accel, const float* gyro, const float* mag) {
    if (!purplish_app::motion) return;
    host::MotionSample m;
    if (accel) m.hasAccel = true, m.ax = accel[0], m.ay = accel[1], m.az = accel[2];
    if (gyro) m.hasGyro = true, m.gx = gyro[0], m.gy = gyro[1], m.gz = gyro[2];
    if (mag) m.hasMag = true, m.mx = mag[0], m.my = mag[1], m.mz = mag[2];
    purplish_app::motion(m);
}

void purplish_app_location(double lat, double lon, double accuracy, double alt, double speed, double course) {
    gps::Fix f;
    f.lat = lat, f.lon = lon, f.accuracy = accuracy, f.alt = alt, f.speed = speed, f.course = course;
    gps::set_fix(f);   // drops what cannot be
}

void purplish_app_location_clear(void) { gps::clear_fix(); }
