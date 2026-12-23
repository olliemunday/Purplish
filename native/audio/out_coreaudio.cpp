// audio/out_device.h on the default output AudioUnit (macOS: DefaultOutput, iOS: RemoteIO). The unit follows
// route changes itself and stamps every buffer with the host time it plays at. Kept apart from audio.cpp so
// the AudioToolbox / mach headers never meet the kern:: headers.
#include <TargetConditionals.h>
#include "audio/out_device.h"

#include <AudioToolbox/AudioToolbox.h>

#include <cstdio>

namespace audio::out {
namespace {

class CoreAudioDevice final : public Device {
public:
    CoreAudioDevice(Render render, void* ctx) : render_(render), ctx_(ctx) {}
    ~CoreAudioDevice() override {
        if (running_) AudioOutputUnitStop(unit_);
        if (unit_) AudioComponentInstanceDispose(unit_);
    }

    bool init(uint32_t rate) {
        #if TARGET_OS_IPHONE
        const OSType kOutSub = kAudioUnitSubType_RemoteIO;
#else
        const OSType kOutSub = kAudioUnitSubType_DefaultOutput;
#endif
        AudioComponentDescription d{kAudioUnitType_Output, kOutSub, kAudioUnitManufacturer_Apple, 0, 0};
        AudioComponent c = AudioComponentFindNext(nullptr, &d);
        if (!c || AudioComponentInstanceNew(c, &unit_) != noErr) { fprintf(stderr, "[audio] host: no default output unit\n"); unit_ = nullptr; return false; }
        AudioStreamBasicDescription f{};
        f.mSampleRate = rate;
        f.mFormatID = kAudioFormatLinearPCM;
        f.mFormatFlags = kAudioFormatFlagIsSignedInteger | kAudioFormatFlagIsPacked;
        f.mBytesPerPacket = f.mBytesPerFrame = 4;
        f.mFramesPerPacket = 1;
        f.mChannelsPerFrame = 2;
        f.mBitsPerChannel = 16;
        AURenderCallbackStruct cb{&CoreAudioDevice::pull, this};
        OSStatus e = AudioUnitSetProperty(unit_, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input, 0, &f, sizeof f);
        if (!e) e = AudioUnitSetProperty(unit_, kAudioUnitProperty_SetRenderCallback, kAudioUnitScope_Input, 0, &cb, sizeof cb);
        if (!e) e = AudioUnitInitialize(unit_);
        return !e || failed(e);
    }

    bool start() override {
        resync_ = true;
        const OSStatus e = AudioOutputUnitStart(unit_);
        if (e) return !started_ && failed(e);   // only the first start says why
        running_ = started_ = true;
        return true;
    }
    bool stop() override {
        if (AudioOutputUnitStop(unit_) != noErr) return false;
        running_ = false;
        return true;
    }

private:
    static bool failed(OSStatus e) {
        fprintf(stderr, "[audio] host: output unit setup failed (%d)\n", (int)e);
        return false;
    }
    static OSStatus pull(void* self, AudioUnitRenderActionFlags*, const AudioTimeStamp* ts, UInt32, UInt32 frames, AudioBufferList* io) {
        auto* d = static_cast<CoreAudioDevice*>(self);
        const Timing t{d->frame_, (ts->mFlags & kAudioTimeStampHostTimeValid) ? ts->mHostTime : 0, d->resync_};
        d->frame_ += frames;
        d->resync_ = false;
        d->render_(d->ctx_, (int16_t*)io->mBuffers[0].mData, frames, t);
        return noErr;
    }

    Render render_;
    void* ctx_;
    AudioComponentInstance unit_ = nullptr;
    uint64_t frame_ = 0;
    bool resync_ = true, running_ = false, started_ = false;
};

}  // namespace

std::unique_ptr<Device> open(uint32_t rate, Render render, void* ctx) {
    auto d = std::make_unique<CoreAudioDevice>(render, ctx);
    if (!d->init(rate)) return nullptr;
    return d;
}

}  // namespace audio::out
