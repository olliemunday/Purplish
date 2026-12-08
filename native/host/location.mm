// Host CoreLocation -> gps::set_fix (hid/gps.h), for the iPhone and Mac apps. Started on the first guest open
// of gps::kDevice (locationd at boot, iOS 6), so other profiles never ask for location permission. Low power:
// 100 m accuracy, 50 m distance filter, When In Use. PURPLISH_LOCATION=<lat>,<lon> in the app's environment
// overrides it (as in the CLI).
#import <CoreLocation/CoreLocation.h>
#import <Foundation/Foundation.h>

#include <cstdio>
#include <cstdlib>

#include "hid/gps.h"

@interface PurplishLocation : NSObject <CLLocationManagerDelegate>
@property(nonatomic, strong) CLLocationManager* manager;
@end

@implementation PurplishLocation
- (void)apply:(CLAuthorizationStatus)s {
    if (s == kCLAuthorizationStatusNotDetermined) { [self.manager requestWhenInUseAuthorization]; return; }
    bool ok = s == kCLAuthorizationStatusAuthorizedAlways;
#if TARGET_OS_IPHONE
    ok = ok || s == kCLAuthorizationStatusAuthorizedWhenInUse;
#endif
    fprintf(stderr, "[host] location: %s\n", ok ? "on" : "not authorized (guest has no GPS fix)");
    if (ok) [self.manager startUpdatingLocation];
}
- (void)locationManagerDidChangeAuthorization:(CLLocationManager*)m { [self apply:m.authorizationStatus]; }
- (void)locationManager:(CLLocationManager*)m didUpdateLocations:(NSArray<CLLocation*>*)locs {
    CLLocation* l = locs.lastObject;
    if (!l || l.horizontalAccuracy < 0) return;
    gps::Fix f;
    f.lat = l.coordinate.latitude, f.lon = l.coordinate.longitude;
    f.alt = l.verticalAccuracy >= 0 ? l.altitude : 0;
    f.accuracy = l.horizontalAccuracy;
    f.speed = l.speed, f.course = l.course;
    gps::set_fix(f);
}
- (void)locationManager:(CLLocationManager*)m didFailWithError:(NSError*)e {
    fprintf(stderr, "[host] location error: %s\n", e.localizedDescription.UTF8String);
}
@end

namespace host {
void start_location() {
    if (getenv("PURPLISH_LOCATION") || getenv("IOSUSER_LOCATION")) return;   // fixed location from the environment
    dispatch_async(dispatch_get_main_queue(), ^{
        static PurplishLocation* p = nil;
        if (p) return;
        p = [PurplishLocation new];
        p.manager = [CLLocationManager new];
        p.manager.delegate = p;   // delivers the current authorization at once (locationManagerDidChangeAuthorization)
        p.manager.desiredAccuracy = kCLLocationAccuracyHundredMeters;
        p.manager.distanceFilter = 50;
    });
}
}  // namespace host
