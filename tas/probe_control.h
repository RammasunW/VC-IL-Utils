#pragma once

#include "jp_probe.h"

#include <cstdio>
#include <cstddef>
#include <iosfwd>
#include <span>
#include <string>
#include <vector>

bool ReadTrace(const wchar_t* path, std::vector<jp::InputSample>& frames, std::size_t maxFrames);
void PreparePlayback(jp::Report& report, std::span<const jp::InputSample> trace, LONG restoreMs,
                     unsigned rngFrame = 0, jp::PedStreamOptions streaming = {}, unsigned ioLimit = 0,
                     bool retailTest = false);
bool WritePlayback(std::FILE* output, jp::Report& report, bool align, bool relative = false,
                   LONG firstFrame = 0, LONG totalFrames = 0);
void WriteSceneLighting(std::FILE* output, const jp::SceneLighting& lighting);
void WriteGameplayTrace(std::FILE* output, LONG movieFrame, const jp::GameplayTrace& trace);
void WriteRetailTimer(std::FILE* output, LONG movieFrame, const jp::RetailTimerStep& timer);
bool ReadRetailClockFrame(std::istream& input, const std::string& header, DWORD frame, jp::RetailClockFrame& clock);
void WriteWantedStep(std::FILE* output, LONG movieFrame, const jp::WantedStep& step);
void WriteMissionAudioStep(std::FILE* output, LONG movieFrame, const jp::MissionAudioStep& step);
void WriteEngineAudioStep(std::FILE* output, LONG movieFrame, const jp::EngineAudioStep& step);
bool ControlGame(jp::Report& report, HWND window, const wchar_t* providerLog, bool restoreCheckpointRng,
                 std::span<const jp::InputSample> driveTrace, bool preciseMouse, bool startFrozen = false);
