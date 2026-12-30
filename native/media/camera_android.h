// Android: the parts of media/camera_android.cpp that host/sensors_android.cpp calls.
#pragma once

namespace camera_android {
bool wanted();                 // the guest is filming or previewing
void app_active(bool active);  // false: close the camera; true: open it again if still wanted
}
