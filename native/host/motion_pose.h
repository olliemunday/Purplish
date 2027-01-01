// A device held in the hand, for hosts without one: how it is turned and leaned, and what its accelerometer and
// gyroscope read then. Angles in radians.
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <numbers>

#include "host/display.h"

namespace host {

class MotionPose {
public:
    static constexpr double kPi = std::numbers::pi, kMaxLean = 50 * kPi / 180;
    static constexpr double kTurnMs = 300, kFollowMs = 60;

    // Quarter turns as they lie in the window: + counterclockwise. It gets there in kTurnMs, as a hand would.
    void turn(int by, uint64_t now) {
        from_ = turned(now), to_ += by * kPi / 2, turn_at_ = now;
    }
    // A lean that lasts while it is asked for: clockwise (the steering wheel to the right), top edge away.
    void lean(double clockwise, double away) {
        want_roll_ = -std::clamp(clockwise, -kMaxLean, kMaxLean);
        want_pitch_ = -std::clamp(away, -kMaxLean, kMaxLean);
    }
    // Turning on the spot and looking up; stays.
    void look(double right, double up) {
        yaw_to_ -= right;
        look_to_ = std::clamp(look_to_ + up, -kPi / 2, kPi / 2);
    }
    void recentre() { yaw_to_ = look_to_ = want_roll_ = want_pitch_ = 0; }

    // Neither moving nor leaned. A turned device is at rest too.
    bool resting(uint64_t now) const {
        return turned(now) == to_ && near(roll_, 0) && near(pitch_, 0) && near(yaw_, yaw_to_) && near(look_, 0) &&
               !want_roll_ && !want_pitch_ && !look_to_;
    }
    double roll() const { return -roll_; }     // as lean() takes them
    double away() const { return -pitch_; }

    // The readings now. The gyroscope is the mean rate since the last call, so what it adds up to is the turn made.
    MotionSample sample(uint64_t now) {
        const double ms = started_ ? (double)(now - last_) : 0;
        const double f = started_ ? 1 - std::exp(-ms / kFollowMs) : 0;
        auto follow = [&](double& v, double to) { v = near(v, to) ? to : v + (to - v) * f; };
        follow(roll_, want_roll_), follow(pitch_, want_pitch_), follow(yaw_, yaw_to_), follow(look_, look_to_);
        Mat r = mul(mul(rot(1, yaw_), rot(0, pitch_ + look_)), rot(2, turned(now) + roll_));   // device -> world
        MotionSample m;
        m.hasAccel = m.hasGyro = true;
        m.ax = clean(-r.m[1][0]), m.ay = clean(-r.m[1][1]), m.az = clean(-r.m[1][2]);   // world down in device axes
        // A rate over a long gap says nothing (nobody was listening).
        if (started_ && ms > 0 && ms < 500) {
            double d[3][3] = {};   // what the device did, in its own axes
            for (int i = 0; i < 3; i++)
                for (int j = 0; j < 3; j++)
                    for (int k = 0; k < 3; k++) d[i][j] += r_.m[k][i] * r.m[k][j];
            const double a = std::acos(std::clamp((d[0][0] + d[1][1] + d[2][2] - 1) / 2, -1.0, 1.0));
            const double k = (a < 1e-6 ? 0.5 : a / (2 * std::sin(a))) * 1000 / ms;
            m.gx = clean((d[2][1] - d[1][2]) * k), m.gy = clean((d[0][2] - d[2][0]) * k), m.gz = clean((d[1][0] - d[0][1]) * k);
        }
        r_ = r, last_ = now, started_ = true;
        return m;
    }

private:
    struct Mat { double m[3][3]; };
    static bool near(double a, double b) { return std::abs(a - b) < 1e-4; }
    static float clean(double v) { return std::abs(v) < 1e-6 ? 0.0f : (float)v; }
    static Mat rot(int axis, double a) {
        const int i = (axis + 1) % 3, j = (axis + 2) % 3;
        Mat r{};
        r.m[axis][axis] = 1, r.m[i][i] = r.m[j][j] = std::cos(a), r.m[i][j] = -std::sin(a), r.m[j][i] = std::sin(a);
        return r;
    }
    static Mat mul(const Mat& a, const Mat& b) {
        Mat r{};
        for (int i = 0; i < 3; i++)
            for (int j = 0; j < 3; j++)
                for (int k = 0; k < 3; k++) r.m[i][j] += a.m[i][k] * b.m[k][j];
        return r;
    }
    double turned(uint64_t now) const {
        const double t = (double)(now - turn_at_) / kTurnMs;
        return t >= 1 ? to_ : from_ + (to_ - from_) * t * t * (3 - 2 * t);
    }

    double from_ = 0, to_ = 0;
    uint64_t turn_at_ = 0, last_ = 0;
    double roll_ = 0, pitch_ = 0, yaw_ = 0, look_ = 0;
    double want_roll_ = 0, want_pitch_ = 0, yaw_to_ = 0, look_to_ = 0;
    bool started_ = false;
    Mat r_{};
};

}  // namespace host
