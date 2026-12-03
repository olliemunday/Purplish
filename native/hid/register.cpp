// Glue into the iokit server. Built only into the main ios-user target (needs kern/iokit/registry.cpp).
#include <string>

#include "hid.h"
#include "profile/profile.h"

#include <cstdlib>

namespace hid {

// Registry properties per CONTRACTS.md section 2. IOHIDEventSystem matches
// {IOProviderClass=IOService, IOPropertyMatch={HIDServiceSupport=true}}; the class only picks our factory.
static std::string props(int page, int usage, const char* product, bool display = false) {
    auto num = [](int v) { return "<integer size=\"32\">" + std::to_string(v) + "</integer>"; };
    std::string x = "<dict>";
    x += "<key>HIDServiceSupport</key><true/>";
    x += "<key>IOCFPlugInTypes</key><dict><key>0516B563-B15B-11DA-96EB-0014519758EF</key>"
         "<string>IOHIDFamily.kext/PlugIns/IOHIDLib.plugin</string></dict>";
    x += "<key>PrimaryUsagePage</key>" + num(page);
    x += "<key>PrimaryUsage</key>" + num(usage);
    x += "<key>DeviceUsagePairs</key><array><dict><key>DeviceUsagePage</key>" + num(page) +
         "<key>DeviceUsage</key>" + num(usage) + "</dict></array>";
    x += "<key>Transport</key><string>SPI</string>";
    x += "<key>Manufacturer</key><string>Apple</string>";
    x += std::string("<key>Product</key><string>") + product + "</string>";
    x += "<key>SerialNumber</key><string></string>";
    for (const char* k : {"VendorID", "ProductID", "VersionNumber", "CountryCode", "LocationID"})
        x += std::string("<key>") + k + "</key>" + num(0);
    // iOS 7 backboardd asks every service for Built-In / DisplayIntegrated (IOHIDEventService::start sets them on
    // hardware); iOS 6 never does, so its registry stays as it was.
    if (atoi(profile::os().version) >= 7) {
        x += "<key>Built-In</key><true/>";
        if (display) x += "<key>DisplayIntegrated</key><true/>";
    }
    x += "</dict>";
    return x;
}

void registerUserClients(std::shared_ptr<Hid> h, bool sensors) {
    using kern::iokit::register_user_client;
    using kern::iokit::register_service;
    register_service(kTouchscreenClass, {kTouchscreenClass, "IOHIDEventService"}, props(0x0d, 0x0c, "Multitouch", true));
    register_service(kButtonsClass, {kButtonsClass, "IOHIDEventService"}, props(0x0c, 0x01, "Buttons"));
    register_user_client(kTouchscreenClass, [h](const std::string&, uint32_t) { return makeTouchscreenClient(h); });
    register_user_client(kButtonsClass, [h](const std::string&, uint32_t) { return makeButtonsClient(h); });
    if (sensors) {   // iOS 6 only (SENSORS-PLAN.md); events come from Hid::motion
        register_service(kAccelClass, {kAccelClass, "IOHIDEventService"}, props(0xff00, 3, "Accelerometer"));
        register_service(kGyroClass, {kGyroClass, "IOHIDEventService"}, props(0xff00, 9, "Gyro"));
        register_user_client(kAccelClass, [h](const std::string&, uint32_t) { return makeSensorClient(h, Sensor::Accel); });
        register_user_client(kGyroClass, [h](const std::string&, uint32_t) { return makeSensorClient(h, Sensor::Gyro); });
    }
}

}  // namespace hid
