#pragma once

#include <Geode/Geode.hpp>

// Timing assists added on top of Click Between Frames:
//   * input timing offset (all platforms)
//   * predictive input buffer incl. wave/robot release buffering (Windows only)
//
// Predictive buffer by lilWC (port to 2.2091 by NitroRMX / n1tr0rmx_), integrated here.
namespace cbf_assist {
    struct Config {
        double offsetMs = 0.0;      // shifts every input earlier (-) or later (+)
        bool buffer = true;         // predictive buffer on/off
        int normalTicks = 10;       // max delay (ticks) in cube/ball/ufo/robot/spider/swing
        int waveTicks = 6;          // max delay (ticks) in wave
        bool bufferRelease = true;  // also buffer releases in wave/robot
        int spamInterval = 10;      // inputs closer than this many ticks count as "rapid"
        int spamStreak = 2;         // this many rapid inputs in a row switch the wave buffer off
        int catchUp = 2;            // max lag (ticks) of queued clicks once the backlog is draining
        bool safeMode = true;       // block progress on rated levels while an assist is active
    };

    extern Config cfg;

    void registerSettings();
    bool assistActive();

    void onInit(PlayLayer* pl);                                   // level loaded
    void onReset();                                               // level reset / death / pause
    void onStepStart(PlayLayer* pl, float stepDelta);             // once per physics step
    // Called when CBF is about to apply an input. Returns true if the buffer took the input
    // (it will be applied later), false if CBF should apply it right now.
    bool handleInput(PlayLayer* pl, PlayerButtonCommand const& in);
}
