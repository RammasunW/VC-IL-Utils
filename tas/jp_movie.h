#pragma once

#include "jp_probe.h"
#include "replay.h"

#include <algorithm>
#include <span>

namespace jp {
constexpr std::uint32_t movieSchema = 0x4A500001;
constexpr std::uint32_t keyboardMovieSchema = 0x4A500002;
constexpr std::uint32_t timedMovieSchema = 0x4A500003;
constexpr std::uint32_t missionAudioMovieSchema = 0x4A500004;
constexpr std::uint32_t engineAudioMovieSchema = 0x4A500005;
constexpr std::uint32_t draftMovieSchema = 0x4A50D002;
constexpr std::uint32_t worldInputSchemaFlag = 0x00010000;
constexpr std::uint32_t retailMovieSchemaFlag = 0x00020000;
constexpr std::uint32_t populationBudgetSchemaFlag = 0x00040000;
constexpr unsigned authoringFrameLimit = static_cast<unsigned>(tas::movieFrameLimit);
constexpr std::uintmax_t movieFileLimit = 192ULL * 1024 * 1024;
constexpr std::size_t clockCallFileSize = 12;
constexpr std::size_t missionAudioEventFileSize = 14;
constexpr std::size_t engineAudioQueryFileSize = 5;

constexpr std::size_t MovieBatchSize(std::size_t total, std::size_t offset, std::size_t capacity,
                                     std::size_t split = 0) {
    const auto end = offset < split ? split : total;
    return (std::min)(capacity, end - offset);
}

struct RecordedFrame {
    struct AudioReply {
        DWORD slot;
        std::array<char, 9> clip;
        MissionAudioAction action;
        BYTE result;
    };

    InputStates input;
    KeyboardEvents keyboardEvents;
    std::uint64_t gameplay;
    DWORD rngSeed;
    bool rngValid, audioCaptured;
    RetailClockFrame clock;
    std::vector<AudioReply> audioReplies;
    EngineAudioStep engineAudio;
    WorldInputSample worldInput;
    RetailMovieStep retail;
    PopulationBudget budget;

    explicit RecordedFrame(const ControlFrame& frame)
        : input(frame.input), keyboardEvents(frame.keyboardEvents), gameplay(frame.gameplay), rngSeed(frame.rngSeed),
          rngValid(frame.rngValid), audioCaptured(frame.missionAudio.Complete()), clock(CapturedClock(frame.retailTimer)),
          engineAudio(frame.engineAudio.Complete() ? frame.engineAudio : EngineAudioStep{}), worldInput(frame.worldInput),
          retail(frame.retail), budget(frame.budget) {
        if (audioCaptured) {
            audioReplies.reserve(frame.missionAudio.count);
            for (unsigned i = 0; i < frame.missionAudio.count; ++i) {
                const auto& event = frame.missionAudio.events[i];
                audioReplies.push_back({event.slot, event.clip, event.action, event.result});
            }
        }
    }

    MissionAudioStep MissionAudio() const {
        MissionAudioStep step{};
        step.captured = audioCaptured;
        step.count = static_cast<unsigned>(audioReplies.size());
        for (unsigned i = 0; i < step.count; ++i) {
            const auto& reply = audioReplies[i];
            auto& event = step.events[i];
            event.slot = reply.slot;
            event.clip = reply.clip;
            event.action = reply.action;
            event.result = event.liveResult = reply.result;
        }
        return step;
    }

    bool SameInput(const ControlFrame& other) const {
        return input == other.input && keyboardEvents == other.keyboardEvents;
    }
};

constexpr std::uint32_t BaseMovieSchema(std::uint32_t schema) {
    return schema & ~(worldInputSchemaFlag | retailMovieSchemaFlag | populationBudgetSchemaFlag);
}
constexpr bool HasWorldInput(std::uint32_t schema) { return (schema & worldInputSchemaFlag) != 0; }
constexpr bool HasRetailReplay(std::uint32_t schema) { return (schema & retailMovieSchemaFlag) != 0; }
constexpr bool HasPopulationBudget(std::uint32_t schema) { return (schema & populationBudgetSchemaFlag) != 0; }
constexpr bool HasEngineAudio(std::uint32_t schema) { return BaseMovieSchema(schema) == engineAudioMovieSchema; }

constexpr bool HasMissionAudio(std::uint32_t schema) {
    return BaseMovieSchema(schema) == missionAudioMovieSchema || HasEngineAudio(schema);
}

constexpr bool HasRecordedClock(std::uint32_t schema) {
    return BaseMovieSchema(schema) == timedMovieSchema || HasMissionAudio(schema);
}

inline tas::Digest MovieFrameDigest(std::uint64_t gameplay, DWORD rngSeed, bool rngValid, PopulationBudget budget = {}) {
    tas::Digest digest{};
    for (unsigned i = 0; i < 8; ++i)
        digest[i] = static_cast<std::uint8_t>(gameplay >> (8 * i));
    if (rngValid) {
        for (unsigned i = 0; i < 4; ++i)
            digest[8 + i] = static_cast<std::uint8_t>(rngSeed >> (8 * i));
        digest[12] = 1;
    }
    digest[13] = budget.streaming;
    digest[14] = budget.population;
    return digest;
}

inline tas::Frame EncodeMovieFrame(const InputStates& input, const tas::Digest& gameplay,
                                   const KeyboardEvents& keyboardEvents, const RetailClockFrame* clock = nullptr,
                                   const MissionAudioStep* missionAudio = nullptr,
                                   const EngineAudioStep* engineAudio = nullptr,
                                   const WorldInputSample* worldInput = nullptr,
                                   const RetailMovieStep* retail = nullptr) {
    tas::Frame encoded;
    auto copy = [&](tas::InputChannel channel, const auto& bytes) {
        encoded.input[channel].assign(bytes.begin(), bytes.end());
    };
    copy(tas::KeyboardOld, input.keyboardOld);
    copy(tas::KeyboardNew, input.keyboardNew);
    copy(tas::MouseOld, input.mouseOld);
    copy(tas::MouseNew, input.mouseNew);
    copy(tas::ControllerOld, input.controllerOld);
    copy(tas::ControllerNew, input.controllerNew);
    auto& frontendData = encoded.input[tas::Frontend];
    if (clock)
        frontendData.push_back(keyboardEvents.count);
    frontendData.insert(frontendData.end(), keyboardEvents.keys.begin(), keyboardEvents.keys.begin() + keyboardEvents.count);
    if (clock) {
        const auto appendDword = [&](DWORD field) {
            for (unsigned shift = 0; shift < 32; shift += 8)
                frontendData.push_back(static_cast<std::uint8_t>(field >> shift));
        };
        frontendData.push_back(static_cast<std::uint8_t>(clock->count));
        for (DWORD i = 0; i < clock->count; ++i) {
            const auto& call = clock->calls[i];
            for (auto field : {call.site, call.ticks, call.ticksPerMs})
                appendDword(field);
        }
        if (missionAudio) {
            frontendData.push_back(static_cast<std::uint8_t>(missionAudio->count));
            for (unsigned i = 0; i < missionAudio->count; ++i) {
                const auto& event = missionAudio->events[i];
                frontendData.push_back(static_cast<BYTE>(event.action));
                frontendData.push_back(event.result);
                appendDword(event.slot);
                for (std::size_t j = 0; j + 1 < event.clip.size(); ++j)
                    frontendData.push_back(static_cast<std::uint8_t>(event.clip[j]));
            }
        }
        if (engineAudio) {
            frontendData.push_back(static_cast<BYTE>(engineAudio->count));
            for (unsigned i = 0; i < engineAudio->count; ++i) {
                appendDword(engineAudio->queries[i].channel);
                frontendData.push_back(engineAudio->queries[i].result);
            }
        }
    }
    if (worldInput) {
        if (worldInput->recorded) {
            for (unsigned shift = 0; shift < 64; shift += 8)
                frontendData.push_back(static_cast<std::uint8_t>(worldInput->digest >> shift));
        }
        frontendData.push_back(worldInput->recorded ? 1 : 0);
    }
    if (retail) {
        const auto append = [&](std::uint64_t field, unsigned size) {
            for (unsigned i = 0; i < size; ++i)
                frontendData.push_back(static_cast<std::uint8_t>(field >> (8 * i)));
        };
        if (retail->Active()) {
            append(retail->savedClip, 8);
            append(retail->openedClip, 8);
            append(retail->timerDelta, 4);
            append(retail->milliseconds, 4);
            append(retail->endFrame, 4);
            frontendData.push_back(retail->modeBefore);
            frontendData.push_back(retail->modeAfter);
            frontendData.push_back(retail->files);
        }
        frontendData.push_back(retail->Active() ? 1 : 0);
    }
    encoded.gameplay = gameplay;
    return encoded;
}

inline tas::Frame EncodeMovieFrame(const ControlFrame& frame, const RetailClockFrame* clock = nullptr,
                                   const MissionAudioStep* missionAudio = nullptr,
                                   const EngineAudioStep* engineAudio = nullptr) {
    return EncodeMovieFrame(frame.input, MovieFrameDigest(frame.gameplay, frame.rngSeed, frame.rngValid),
                            frame.keyboardEvents, clock, missionAudio, engineAudio);
}

inline tas::Frame EncodeMovieFrame(const RecordedFrame& frame, std::uint32_t schema) {
    const auto audio = HasMissionAudio(schema) ? frame.MissionAudio() : MissionAudioStep{};
    const auto budget = HasPopulationBudget(schema) ? frame.budget : PopulationBudget{};
    return EncodeMovieFrame(frame.input, MovieFrameDigest(frame.gameplay, frame.rngSeed, frame.rngValid, budget),
                            frame.keyboardEvents, HasRecordedClock(schema) ? &frame.clock : nullptr,
                            HasMissionAudio(schema) ? &audio : nullptr,
                            HasEngineAudio(schema) ? &frame.engineAudio : nullptr,
                            HasWorldInput(schema) ? &frame.worldInput : nullptr,
                            HasRetailReplay(schema) ? &frame.retail : nullptr);
}

inline bool DecodeMovieInput(const tas::Frame& frame, InputSample& sample, std::uint32_t schema,
                             RetailClockFrame* clock = nullptr, MissionAudioStep* missionAudio = nullptr,
                             EngineAudioStep* engineAudio = nullptr) {
    auto& input = sample.input;
    auto& events = sample.keyboardEvents;
    sample.budget = {};
    if (HasPopulationBudget(schema)) {
        if (!HasRecordedClock(schema) || frame.gameplay[13] > 2 || frame.gameplay[14] > 2 ||
            (frame.gameplay[14] != 0 && frame.gameplay[13] != 1))
            return false;
        sample.budget = {frame.gameplay[13], frame.gameplay[14]};
        schema &= ~populationBudgetSchemaFlag;
    }
    std::span<const std::uint8_t> keys(frame.input[tas::Frontend]);
    sample.retail = {};
    if (HasRetailReplay(schema)) {
        schema &= ~retailMovieSchemaFlag;
        if (!HasRecordedClock(schema) || keys.empty() || keys.back() > 1)
            return false;
        const bool active = keys.back() != 0;
        keys = keys.first(keys.size() - 1);
        if (active) {
            constexpr std::size_t size = 31;
            if (keys.size() < size)
                return false;
            auto fields = keys.last(size);
            const auto read = [&](unsigned count) {
                std::uint64_t value = 0;
                for (unsigned i = 0; i < count; ++i)
                    value |= static_cast<std::uint64_t>(fields[i]) << (8 * i);
                fields = fields.subspan(count);
                return value;
            };
            auto& step = sample.retail;
            step.savedClip = read(8);
            step.openedClip = read(8);
            step.timerDelta = static_cast<DWORD>(read(4));
            step.milliseconds = static_cast<DWORD>(read(4));
            step.endFrame = static_cast<DWORD>(read(4));
            step.modeBefore = fields[0];
            step.modeAfter = fields[1];
            step.files = fields[2];
            if (!step.Active() || step.modeBefore > 1 || step.modeAfter > 1 || step.files > 3 ||
                (step.savedClip && !(step.files & 1)) || (step.openedClip && !(step.files & 2)))
                return false;
            keys = keys.first(keys.size() - size);
        }
    }
    sample.worldInput = {};
    if (HasWorldInput(schema)) {
        schema = BaseMovieSchema(schema);
        if ((schema != keyboardMovieSchema && !HasRecordedClock(schema)) || keys.empty() || keys.back() > 1)
            return false;
        const bool recorded = keys.back() != 0;
        keys = keys.first(keys.size() - 1);
        if (recorded) {
            constexpr std::size_t digestSize = sizeof(sample.worldInput.digest);
            if (keys.size() < digestSize)
                return false;
            const auto digest = keys.last(digestSize);
            for (unsigned i = 0; i < digestSize; ++i)
                sample.worldInput.digest |= static_cast<std::uint64_t>(digest[i]) << (i * 8);
            sample.worldInput.recorded = true;
            keys = keys.first(keys.size() - digestSize);
        }
    }
    if (clock)
        *clock = {};
    if (missionAudio)
        *missionAudio = {};
    if (engineAudio)
        *engineAudio = {};
    if (HasRecordedClock(schema)) {
        if (keys.empty() || keys.size() < 2U + keys.front())
            return false;
        const auto keyCount = keys.front();
        auto bytes = keys.subspan(1U + keyCount);
        keys = keys.subspan(1, keyCount);
        RetailClockFrame timed{};
        timed.count = bytes.front();
        bytes = bytes.subspan(1);
        if (!timed.count || timed.count > retailTimerCapacity || bytes.size() < timed.count * clockCallFileSize)
            return false;
        auto readDword = [&bytes] {
            DWORD bits = 0;
            for (unsigned i = 0; i < 4; ++i)
                bits |= static_cast<DWORD>(bytes[i]) << (i * 8);
            bytes = bytes.subspan(4);
            return bits;
        };
        for (DWORD i = 0; i < timed.count; ++i) {
            timed.calls[i] = {readDword(), readDword(), readDword()};
            if (!ValidClockCall(timed.calls[i], i == 0))
                return false;
        }
        if (clock)
            *clock = timed;
        if (HasMissionAudio(schema)) {
            if (bytes.empty())
                return false;
            MissionAudioStep audio{};
            audio.count = bytes.front();
            bytes = bytes.subspan(1);
            if (audio.count > missionAudioCapacity || bytes.size() < audio.count * missionAudioEventFileSize)
                return false;
            for (unsigned i = 0; i < audio.count; ++i) {
                auto& event = audio.events[i];
                event.action = static_cast<MissionAudioAction>(bytes[0]);
                if (event.action > MissionAudioAction::Clear)
                    return false;
                event.result = bytes[1];
                bytes = bytes.subspan(2);
                event.slot = readDword();
                std::copy_n(bytes.begin(), event.clip.size() - 1, event.clip.begin());
                bytes = bytes.subspan(event.clip.size() - 1);
                const bool query = event.action == MissionAudioAction::Loaded || event.action == MissionAudioAction::Finished;
                if ((!query && event.result) || (event.action == MissionAudioAction::Finished && event.result > 1) ||
                    (event.action != MissionAudioAction::Load && event.clip != std::array<char, 9>{}))
                    return false;
            }
            audio.captured = true;
            if (missionAudio)
                *missionAudio = audio;
        }
        if (schema == engineAudioMovieSchema) {
            if (bytes.empty())
                return false;
            EngineAudioStep engine{};
            engine.captured = true;
            engine.count = bytes.front();
            bytes = bytes.subspan(1);
            if (engine.count > engineAudioCapacity || bytes.size() != engine.count * engineAudioQueryFileSize)
                return false;
            for (unsigned i = 0; i < engine.count; ++i) {
                const auto channel = readDword();
                const auto result = bytes.front();
                if (result > 1)
                    return false;
                bytes = bytes.subspan(1);
                engine.queries[i] = {channel, result, result};
            }
            if (engineAudio)
                *engineAudio = engine;
        }
        if (!bytes.empty()) {
            return false;
        }
    }
    if ((schema == movieSchema && !keys.empty()) ||
        (schema != movieSchema && schema != keyboardMovieSchema && !HasRecordedClock(schema) &&
         schema != draftMovieSchema) ||
        (schema == draftMovieSchema && frame.gameplay != tas::Digest{}) ||
        keys.size() > events.keys.size() || std::find(keys.begin(), keys.end(), 0xFF) != keys.end())
        return false;
    events = {};
    events.count = static_cast<std::uint8_t>(keys.size());
    std::copy(keys.begin(), keys.end(), events.keys.begin());
    auto copy = [&](tas::InputChannel channel, auto& bytes) {
        const auto& contents = frame.input[channel];
        if (contents.size() != bytes.size())
            return false;
        std::copy(contents.begin(), contents.end(), bytes.begin());
        return true;
    };
    return copy(tas::KeyboardOld, input.keyboardOld) && copy(tas::KeyboardNew, input.keyboardNew) &&
           copy(tas::MouseOld, input.mouseOld) && copy(tas::MouseNew, input.mouseNew) &&
           copy(tas::ControllerOld, input.controllerOld) && copy(tas::ControllerNew, input.controllerNew) &&
           FiniteMouseAxes(input.mouseOld) && FiniteMouseAxes(input.mouseNew);
}

inline bool EditFrameInputs(std::span<InputSample> frames, std::size_t index, const InputStates& replacement) {
    auto& state = frames[index].input;
    auto* next = index + 1 < frames.size() ? &frames[index + 1].input : nullptr;
    bool changed = false;
    auto set = [&](auto InputStates::*current, auto InputStates::*prior) {
        if (state.*current == replacement.*current)
            return;
        state.*current = replacement.*current;
        if (next)
            next->*prior = state.*current;
        changed = true;
    };
    set(&InputStates::keyboardNew, &InputStates::keyboardOld);
    set(&InputStates::mouseNew, &InputStates::mouseOld);
    set(&InputStates::controllerNew, &InputStates::controllerOld);
    return changed;
}
}
