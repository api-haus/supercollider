/*
    SuperCollider real time audio synthesis system
    Unity Audio Callback Driver

    This audio driver doesn't play audio itself. Instead, it provides a callback API
    that Unity can use to pull audio from scsynth via OnAudioFilterRead.

    This enables portability to platforms without native audio APIs (e.g., WASM).
*/

#include "SC_CoreAudio.h"
#include "SC_Prototypes.h"
#include "SC_HiddenWorld.h"
#include "SC_WorldOptions.h"

#include <cstring>
#include <cmath>

#if SC_AUDIO_API == SC_AUDIO_API_CALLBACK

// ============================================================================
// SC_CallbackAudioDriver
// ============================================================================

class SC_CallbackAudioDriver : public SC_AudioDriver {
public:
    SC_CallbackAudioDriver(World* inWorld);
    virtual ~SC_CallbackAudioDriver();

    // Called by Unity to render audio
    int RenderAudio(float* outputBuffer, int numFrames, int numChannels);

protected:
    virtual bool DriverSetup(int* outNumSamplesPerCallback, double* outSampleRate) override;
    virtual bool DriverStart() override;
    virtual bool DriverStop() override;

private:
    int mOutputChannelCount;
    int mBufferSize;
    double mSampleRateInternal;
    int64 mOSCTime;
};

SC_AudioDriver* SC_NewAudioDriver(World* inWorld) {
    return new SC_CallbackAudioDriver(inWorld);
}

SC_CallbackAudioDriver::SC_CallbackAudioDriver(World* inWorld)
    : SC_AudioDriver(inWorld)
    , mOutputChannelCount(0)
    , mBufferSize(0)
    , mSampleRateInternal(44100.0)
    , mOSCTime(0) {
}

SC_CallbackAudioDriver::~SC_CallbackAudioDriver() {
}

bool SC_CallbackAudioDriver::DriverSetup(int* outNumSamplesPerCallback, double* outSampleRate) {
    // Use preferred settings from WorldOptions
    mSampleRateInternal = mPreferredSampleRate > 0 ? mPreferredSampleRate : 44100;
    mBufferSize = mPreferredHardwareBufferFrameSize > 0 ? mPreferredHardwareBufferFrameSize : 512;
    mOutputChannelCount = mWorld->mNumOutputs;

    *outNumSamplesPerCallback = mBufferSize;
    *outSampleRate = mSampleRateInternal;

    scprintf("SC_CallbackAudioDriver: Setup complete\n");
    scprintf("  Sample rate: %.0f\n", mSampleRateInternal);
    scprintf("  Buffer size: %d\n", mBufferSize);
    scprintf("  Output channels: %d\n", mOutputChannelCount);

    return true;
}

bool SC_CallbackAudioDriver::DriverStart() {
    scprintf("SC_CallbackAudioDriver: Started (callback mode, no hardware audio)\n");
    mRunThreadFlag = true;
    mOSCTime = 0;
    return true;
}

bool SC_CallbackAudioDriver::DriverStop() {
    scprintf("SC_CallbackAudioDriver: Stopped\n");
    mRunThreadFlag = false;
    return true;
}

int SC_CallbackAudioDriver::RenderAudio(float* outputBuffer, int numFrames, int numChannels) {
    if (!mRunThreadFlag || !mWorld) {
        // Fill with silence if not running
        std::memset(outputBuffer, 0, numFrames * numChannels * sizeof(float));
        return numFrames;
    }

    World* world = mWorld;
    int bufLength = world->mBufLength;
    int numBufs = numFrames / bufLength;
    int remainder = numFrames % bufLength;

    if (remainder != 0) {
        // For simplicity, require numFrames to be multiple of bufLength
        // This matches Unity's typical buffer sizes (512, 1024, etc.)
        scprintf("SC_CallbackAudioDriver: Warning - numFrames %d not multiple of bufLength %d\n",
                 numFrames, bufLength);
    }

    float* outBuses = world->mAudioBus;
    int32* outTouched = world->mAudioBusTouched;

    // Time calculations
    double oscToSeconds = 1.0 / std::pow(2.0, 32.0);
    double oscToSamples = mSampleRateInternal * oscToSeconds;
    int64 oscInc = (int64)((double)bufLength / oscToSamples);

    int outputOffset = 0;

    // Process one bufLength at a time
    for (int i = 0; i < numBufs; ++i, world->mBufCounter++) {
        int32 bufCounter = world->mBufCounter;
        int64 oscTime = mOSCTime;
        int64 nextTime = oscTime + oscInc;

        // Process OSC messages from engine
        mFromEngine.Free();
        mToEngine.Perform();
        mOscPacketsToEngine.Perform();

        // Process scheduled events
        int64 schedTime;
        while ((schedTime = mScheduler.NextTime()) <= nextTime) {
            float diffTime = (float)(schedTime - oscTime) * oscToSamples + 0.5f;
            float diffTimeFloor = std::floor(diffTime);
            world->mSampleOffset = (int)diffTimeFloor;
            world->mSubsampleOffset = diffTime - diffTimeFloor;

            if (world->mSampleOffset < 0)
                world->mSampleOffset = 0;
            else if (world->mSampleOffset >= world->mBufLength)
                world->mSampleOffset = world->mBufLength - 1;

            SC_ScheduledEvent event = mScheduler.Remove();
            event.Perform();
        }
        world->mSampleOffset = 0;
        world->mSubsampleOffset = 0.0f;

        // Run the synth graph - this fills mAudioBus with output
        World_Run(world);

        // Copy output from non-interleaved buses to interleaved output buffer
        int minChannels = (numChannels < mOutputChannelCount) ? numChannels : mOutputChannelCount;

        for (int frame = 0; frame < bufLength; ++frame) {
            for (int ch = 0; ch < minChannels; ++ch) {
                // Check if this bus was touched (has data)
                if (outTouched[ch] == bufCounter) {
                    outputBuffer[outputOffset + frame * numChannels + ch] =
                        outBuses[ch * bufLength + frame];
                } else {
                    outputBuffer[outputOffset + frame * numChannels + ch] = 0.0f;
                }
            }
            // Fill remaining channels with silence
            for (int ch = minChannels; ch < numChannels; ++ch) {
                outputBuffer[outputOffset + frame * numChannels + ch] = 0.0f;
            }
        }

        outputOffset += bufLength * numChannels;
        mOSCTime = mOSCbuftime = nextTime;
    }

    return numBufs * bufLength;
}

// ============================================================================
// C API for Unity
// ============================================================================

extern "C" {

// Render audio - called from Unity's OnAudioFilterRead
// Returns number of frames actually rendered
SCSYNTH_DLLEXPORT_C int World_RenderAudio(
    World* world,
    float* outputBuffer,
    int numFrames,
    int numChannels
) {
    if (!world || !world->hw || !world->hw->mAudioDriver) {
        // Fill with silence
        if (outputBuffer && numFrames > 0 && numChannels > 0) {
            std::memset(outputBuffer, 0, numFrames * numChannels * sizeof(float));
        }
        return 0;
    }

    SC_CallbackAudioDriver* driver =
        dynamic_cast<SC_CallbackAudioDriver*>(world->hw->mAudioDriver);

    if (!driver) {
        // Wrong driver type - this happens if using PortAudio build
        // Fill with silence
        if (outputBuffer && numFrames > 0 && numChannels > 0) {
            std::memset(outputBuffer, 0, numFrames * numChannels * sizeof(float));
        }
        return 0;
    }

    return driver->RenderAudio(outputBuffer, numFrames, numChannels);
}

// Get recommended buffer size for Unity (matches world->mBufLength)
SCSYNTH_DLLEXPORT_C int World_GetBufferSize(World* world) {
    if (!world) return 512;
    return world->mBufLength;
}

// Get sample rate
SCSYNTH_DLLEXPORT_C double World_GetSampleRate(World* world) {
    if (!world || !world->hw || !world->hw->mAudioDriver) return 44100.0;
    return world->hw->mAudioDriver->GetSampleRate();
}

} // extern "C"

// Time functions required by audio driver
int32 server_timeseed() {
    return (int32)std::time(nullptr);
}

int64 oscTimeNow() {
    // Get current time as OSC timestamp
    auto now = std::chrono::high_resolution_clock::now();
    auto duration = now.time_since_epoch();
    auto seconds = std::chrono::duration_cast<std::chrono::seconds>(duration).count();
    auto nanos = std::chrono::duration_cast<std::chrono::nanoseconds>(duration).count() % 1000000000;

    // OSC time: upper 32 bits = seconds since 1900, lower 32 bits = fractional seconds
    // For simplicity, use Unix epoch
    int64 oscTime = ((int64)seconds << 32) | ((int64)(nanos * 4.294967296) & 0xFFFFFFFF);
    return oscTime;
}

void initializeScheduler() {
    // Nothing needed for callback driver
}

#endif // SC_AUDIO_API == SC_AUDIO_API_CALLBACK
