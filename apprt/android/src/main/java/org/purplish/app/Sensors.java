package org.purplish.app;

import android.Manifest;
import android.content.Context;
import android.content.pm.PackageManager;
import android.hardware.display.DisplayManager;
import android.location.Location;
import android.location.LocationListener;
import android.location.LocationManager;
import android.os.Build;
import android.os.Bundle;
import android.os.Looper;
import android.os.SystemClock;
import android.util.Log;
import android.view.Display;

/**
 * The part of the phone's sensors that only Java has, for the core's process: location from LocationManager (no Google
 * Play services), and the screen's turn, which the motion sensors and the camera need (native code reads those two).
 *
 * The service calls {@link #update} with what the guest uses each time it looks at the core's status, and
 * {@code update(0)} when the app leaves the front or the core ends. Nothing is registered while nothing is wanted.
 * Main thread only.
 */
final class Sensors implements LocationListener, DisplayManager.DisplayListener {
    /** The core's functions (app.h). */
    interface Core {
        void location(double lat, double lon, double accuracy, double alt, double speed, double course);
        void locationClear();
        /** Display.getRotation(), 0 to 3 (purplish_app_rotation). */
        void rotation(int quarterTurns);
    }

    /** Bits of purplish_app_wanted. */
    private static final int MOTION = 1 | 2 | 4, LOCATION = 8, CAMERA = 32;
    private static final String TAG = "purplish";
    private static final int INTERVAL_MS = 5000;

    private final Context context;
    private final Core core;
    private final LocationManager locations;
    private final DisplayManager displays;
    private boolean watchingDisplay;
    private int listening;   // 0: not, 1: approximate, 2: precise
    private float lastAccuracy;
    private long lastFixMs;
    private boolean saidNoPermission;
    private long retryMs;   // no provider would take us: when to try again
    private boolean saidNoProvider;

    Sensors(Context context, Core core) {
        this.context = context;
        this.core = core;
        locations = context.getSystemService(LocationManager.class);
        displays = context.getSystemService(DisplayManager.class);
    }

    void update(int wanted) {
        watchDisplay((wanted & (MOTION | CAMERA)) != 0);
        int want = 0;
        if ((wanted & LOCATION) != 0 && locations != null) {
            if (granted(Manifest.permission.ACCESS_FINE_LOCATION)) want = 2;
            else if (granted(Manifest.permission.ACCESS_COARSE_LOCATION)) want = 1;
            else if (!saidNoPermission) {
                saidNoPermission = true;
                Log.i(TAG, "location: no permission, the guest has no fix");
            }
        }
        if (want != listening && (want == 0 || SystemClock.elapsedRealtime() >= retryMs)) listen(want);
    }

    private boolean granted(String permission) {
        return context.checkSelfPermission(permission) == PackageManager.PERMISSION_GRANTED;
    }

    private void listen(int want) {
        if (listening != 0) {
            locations.removeUpdates(this);
            listening = 0;
            core.locationClear();   // a place nobody follows any more must not look current later
            Log.i(TAG, "location: off");
        }
        if (want == 0) return;
        saidNoPermission = false;
        lastAccuracy = 0;
        lastFixMs = 0;
        // Android 12 has its own fused provider; before it, GPS needs the precise permission.
        String[] providers;
        if (Build.VERSION.SDK_INT >= 31 && locations.hasProvider(LocationManager.FUSED_PROVIDER)) {
            providers = new String[] {LocationManager.FUSED_PROVIDER};
        } else if (want == 2) {
            providers = new String[] {LocationManager.GPS_PROVIDER, LocationManager.NETWORK_PROVIDER};
        } else {
            providers = new String[] {LocationManager.NETWORK_PROVIDER};
        }
        int on = 0;
        Location known = null;
        for (String provider : providers) {
            try {
                if (!locations.getAllProviders().contains(provider)) continue;
                Location last = locations.getLastKnownLocation(provider);
                if (last != null && (known == null || last.getElapsedRealtimeNanos() > known.getElapsedRealtimeNanos())) known = last;
                // iOS 6 keeps its GPS open from boot (hid/gps.h), so this runs whenever the app is in front: a fix
                // every few seconds, not every one.
                locations.requestLocationUpdates(provider, INTERVAL_MS, 0, this, Looper.getMainLooper());
                on++;
            } catch (SecurityException | IllegalArgumentException e) {
                Log.w(TAG, "location: " + provider + ": " + e.getMessage());
            }
        }
        if (on == 0) {
            if (!saidNoProvider) Log.i(TAG, "location: the phone has no provider for this permission");
            saidNoProvider = true;
            retryMs = SystemClock.elapsedRealtime() + INTERVAL_MS;
            return;
        }
        listening = want;
        saidNoProvider = false;
        Log.i(TAG, "location: on, " + (want == 2 ? "precise" : "approximate"));
        // The last place the phone knew, if it is recent: the guest need not wait for the first new one.
        if (known != null && SystemClock.elapsedRealtimeNanos() - known.getElapsedRealtimeNanos() < 120_000_000_000L)
            onLocationChanged(known);
    }

    @Override
    public void onLocationChanged(Location l) {
        float accuracy = l.hasAccuracy() ? l.getAccuracy() : 100;
        long now = SystemClock.elapsedRealtime();
        // Two providers: the rougher one's fix does not replace a much better one that is still fresh.
        if (lastFixMs != 0 && now - lastFixMs < 10_000 && accuracy > lastAccuracy * 3) return;
        lastAccuracy = accuracy;
        lastFixMs = now;
        core.location(l.getLatitude(), l.getLongitude(), accuracy, l.hasAltitude() ? l.getAltitude() : 0,
                l.hasSpeed() ? l.getSpeed() : -1, l.hasBearing() ? l.getBearing() : -1);
    }

    @Override public void onProviderEnabled(String provider) { }
    @Override public void onProviderDisabled(String provider) { }
    @SuppressWarnings("deprecation")
    @Override public void onStatusChanged(String provider, int status, Bundle extras) { }

    private void watchDisplay(boolean watch) {
        if (watch == watchingDisplay || displays == null) return;
        watchingDisplay = watch;
        if (watch) {
            displays.registerDisplayListener(this, null);
            turned();
        } else {
            displays.unregisterDisplayListener(this);
        }
    }

    private void turned() {
        Display d = displays.getDisplay(Display.DEFAULT_DISPLAY);
        if (d != null) core.rotation(d.getRotation());
    }

    @Override public void onDisplayAdded(int id) { }
    @Override public void onDisplayRemoved(int id) { }
    @Override public void onDisplayChanged(int id) {
        if (id == Display.DEFAULT_DISPLAY) turned();
    }
}
