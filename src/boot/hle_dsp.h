#pragma once
// High-level emulation of the audio side of the DSP (ISI device 0x0C, resource 0xF3).
#include <functional>
#include <vector>

#include "common/types.h"
namespace taurus {
class Raps2;
namespace boot {
constexpr int kAudioRate = 48000;
// Receives what the phone plays: interleaved stereo, 48 kHz, in blocks of 10 ms or a multiple.
using AudioSink = std::function<void(const std::vector<s16>&)>;
void install_dsp_audio(Raps2& m);
void install_dsp_audio_c201(Raps2& m);
void set_battery_c201(Raps2& m, int percent);  // show the host's battery level
// Camera: the host stands in for the sensor.
void set_camera_enabled(bool on);
bool camera_active(const Raps2& m);      // the viewfinder is running
u32 camera_captures();                   // times "Capture" has been pressed
void set_audio_sink(AudioSink sink);
}  // namespace boot
}  // namespace taurus
