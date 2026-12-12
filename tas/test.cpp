#include "replay.h"
#ifdef _WIN32
#include "jp_movie.h"
#endif

#include <cassert>
#include <iostream>
#include <map>
#include <sstream>
#include <stdexcept>

namespace {
struct Fixture final : tas::Game {
    struct State { std::uint32_t frame = 0, position = 0; };
    State state;
    std::map<tas::Digest, State> snapshots;
    bool perturb = false;
    bool failLoad = false;

    tas::Frame Update(std::uint64_t elapsed, std::uint64_t delta,
                      const tas::Inputs* playback) override {
        assert(elapsed == (state.frame + 1ULL) * 1'000'000'000 / 30);
        assert(elapsed - delta == state.frame * 1'000'000'000ULL / 30);
        tas::Frame frame{};
        if (playback) {
            frame.input = *playback;
        } else {
            for (std::size_t i = 0; i < frame.input.size(); ++i)
                frame.input[i] = {static_cast<std::uint8_t>(state.frame + i)};
        }
        for (const auto& channel : frame.input)
            state.position = state.position * 31 + channel.at(0);
        if (perturb && state.frame == 437)
            ++state.position;
        ++state.frame;
        for (unsigned i = 0; i < 4; ++i)
            frame.gameplay[i] = static_cast<std::uint8_t>(state.position >> (8 * i));
        return frame;
    }

    tas::Digest Save() override {
        tas::Digest digest{};
        digest[0] = static_cast<std::uint8_t>(snapshots.size() + 1);
        snapshots.emplace(digest, state);
        return digest;
    }

    bool Load(const tas::Digest& snapshot) override {
        if (failLoad || !snapshots.contains(snapshot))
            return false;
        state = snapshots.at(snapshot);
        return true;
    }
};

#ifdef _WIN32
void TestDraftInputs() {
    std::array<jp::InputSample, 3> frames{};
    constexpr auto w = 0x18 + 'W' * 2;
    frames[0].input.keyboardNew[w] = 0xff;
    frames[1].input.keyboardOld = frames[0].input.keyboardNew;
    frames[1].keyboardEvents.keys[0] = 'A';
    frames[1].keyboardEvents.count = 1;
    const auto before = frames;
    auto edited = frames[1].input;
    edited.keyboardNew[w] = 0xff;
    edited.controllerNew[32] = 0xff;
    edited.mouseNew[0] = 1;
    jp::SetMouseAxes(edited.mouseNew, -1.5f, 17.0f);
    assert(jp::EditFrameInputs(frames, 1, edited));
    assert(!jp::EditFrameInputs(frames, 1, edited));
    assert(frames[0].input == before[0].input);
    assert(frames[1].input == edited && frames[1].keyboardEvents == before[1].keyboardEvents);
    assert(frames[2].input.keyboardOld == edited.keyboardNew);
    assert(frames[2].input.controllerOld == edited.controllerNew);
    assert(frames[2].input.mouseOld == edited.mouseNew);
    assert(frames[2].input.mouseNew == before[2].input.mouseNew);

    tas::Movie draft{{{}, {}, {}, jp::draftMovieSchema}, 1, {}};
    for (const auto& frame : frames)
        draft.frames.push_back(jp::EncodeMovieFrame(frame.input, {}, frame.keyboardEvents));
    std::stringstream file;
    tas::WriteMovie(file, draft);
    auto reopened = tas::ReadMovie(file);
    jp::InputSample decoded{};
    assert(jp::DecodeMovieInput(reopened.frames[1], decoded, reopened.settings.adapterSchema));
    assert(decoded.input == edited && decoded.keyboardEvents == before[1].keyboardEvents);
    reopened.frames[1].gameplay[0] = 1;
    assert(!jp::DecodeMovieInput(reopened.frames[1], decoded, reopened.settings.adapterSchema));
    assert(jp::DecodeMovieInput(reopened.frames[1], decoded, jp::keyboardMovieSchema));
}

void TestTimedMovie() {
    jp::ControlFrame frame{};
    frame.keyboardEvents.keys[0] = 'W';
    frame.keyboardEvents.count = 1;
    auto& timer = frame.retailTimer;
    timer.capture = true;
    timer.updates = 2;
    timer.samples[0].site = jp::timer.address;
    timer.samples[0].virtualClock = true;
    timer.samples[0].elapsedTicks = 333333;
    timer.samples[0].ticksPerMs = 10000;
    timer.samples[1].site = 0x45ada2;
    timer.samples[1].elapsedTicks = 17963;
    timer.samples[1].ticksPerMs = 10000;
    const auto clock = jp::CapturedClock(timer);
    assert(clock.count == 2);

    tas::Movie movie{{{}, {}, {}, jp::timedMovieSchema}, 0, {jp::EncodeMovieFrame(frame, &clock)}};
    std::stringstream file;
    tas::WriteMovie(file, movie);
    auto reopened = tas::ReadMovie(file);
    jp::InputSample decoded{};
    jp::RetailClockFrame replayClock{};
    assert(jp::DecodeMovieInput(reopened.frames[0], decoded, reopened.settings.adapterSchema, &replayClock));
    assert(decoded.input == frame.input && decoded.keyboardEvents == frame.keyboardEvents);
    const auto* extra = replayClock.Match(1, 0x45ada2, 10000);
    assert(replayClock.count == 2 && extra && extra->ticks == 17963);
    assert(!replayClock.Match(1, 0x459410, 10000) && !replayClock.Match(1, 0x45ada2, 9999));
    reopened.frames[0].input[tas::Frontend].pop_back();
    assert(!jp::DecodeMovieInput(reopened.frames[0], decoded, jp::timedMovieSchema));

    jp::MissionAudioStep audio{};
    audio.captured = true;
    audio.count = 3;
    audio.events[0].action = jp::MissionAudioAction::Load;
    audio.events[0].clip = {'b', 'u', 'd', '3', '_', '1', 'a'};
    audio.events[1].action = jp::MissionAudioAction::Loaded;
    audio.events[1].result = 1;
    audio.events[2].action = jp::MissionAudioAction::Finished;
    audio.events[2].result = 1;
    movie.settings.adapterSchema = jp::missionAudioMovieSchema;
    movie.frames[0] = jp::EncodeMovieFrame(frame, &clock, &audio);
    audio.events[2].clock = {57, 57};
    assert(jp::EncodeMovieFrame(frame, &clock, &audio).input == movie.frames[0].input);
    std::stringstream timedFile;
    tas::WriteMovie(timedFile, movie);
    auto timedMovie = tas::ReadMovie(timedFile);
    jp::MissionAudioStep audioReplay{};
    assert(jp::DecodeMovieInput(timedMovie.frames[0], decoded, timedMovie.settings.adapterSchema, &replayClock, &audioReplay));
    assert(audioReplay.Complete() && audioReplay.count == 3);
    assert(audioReplay.events[0].action == jp::MissionAudioAction::Load &&
           audioReplay.events[0].clip == audio.events[0].clip);
    auto actual = audioReplay.events[2];
    actual.result = 0;
    assert(jp::ApplyMissionAudioResult(&audioReplay.events[2], actual) == jp::MissionAudioMismatch::None);
    assert(actual.result == 1 && actual.liveResult == 0);
    actual = audioReplay.events[1];
    actual.result = 0;
    assert(jp::ApplyMissionAudioResult(&audioReplay.events[1], actual) == jp::MissionAudioMismatch::NotReady);
    assert(actual.result == 0);
    actual.slot = 1;
    assert(jp::ApplyMissionAudioResult(&audioReplay.events[1], actual) == jp::MissionAudioMismatch::Sequence);
    timedMovie.frames[0].input[tas::Frontend].pop_back();
    assert(!jp::DecodeMovieInput(timedMovie.frames[0], decoded, jp::missionAudioMovieSchema));

    jp::EngineAudioStep engine{};
    engine.captured = true;
    assert(engine.Observe(28, 0, nullptr) == 0);
    const auto withEngine = jp::EncodeMovieFrame(frame, &clock, &audio, &engine);
    jp::EngineAudioStep engineReplay{};
    assert(jp::DecodeMovieInput(withEngine, decoded, jp::engineAudioMovieSchema, &replayClock, &audioReplay, &engineReplay));
    assert(audioReplay.Complete() && engineReplay.Complete() && engineReplay.count == 1);
    assert(!jp::DecodeMovieInput(withEngine, decoded, jp::missionAudioMovieSchema));
    auto malformed = withEngine;
    malformed.input[tas::Frontend].back() = 2;
    assert(!jp::DecodeMovieInput(malformed, decoded, jp::engineAudioMovieSchema));
    jp::EngineAudioStep replayedEngine{};
    replayedEngine.captured = true;
    assert(replayedEngine.Observe(28, 1, &engineReplay) == 0);
    replayedEngine.Finish(&engineReplay);
    assert(replayedEngine.Complete() && replayedEngine.queries[0].liveResult == 1);
    replayedEngine = {};
    assert(replayedEngine.Observe(29, 1, &engineReplay) == 1 && replayedEngine.mismatchCall == 1);
    replayedEngine = {};
    replayedEngine.Finish(&engineReplay);
    assert(replayedEngine.mismatchCall == 1);

    frame.missionAudio = audio;
    frame.engineAudio = engine;
    const jp::RecordedFrame stored(frame);
    const auto restored = jp::EncodeMovieFrame(stored, jp::engineAudioMovieSchema);
    assert(restored.input == withEngine.input && restored.gameplay == withEngine.gameplay);

    constexpr auto skipSchema = jp::engineAudioMovieSchema | jp::worldInputSchemaFlag;
    frame.input.keyboardNew[jp::keyboardEnter] = 0xFF;
    const jp::InputStates cleared{};
    frame.worldInput = {jp::WorldInputDigest(cleared), true};
    const jp::RecordedFrame skip(frame);
    const auto encodedSkip = jp::EncodeMovieFrame(skip, skipSchema);
    assert(jp::DecodeMovieInput(encodedSkip, decoded, skipSchema, &replayClock, &audioReplay, &engineReplay));
    assert(decoded.input == frame.input && decoded.worldInput == frame.worldInput);
    assert(jp::MatchesWorldInput(decoded.input, cleared, decoded.worldInput, true));
    assert(!jp::MatchesWorldInput(decoded.input, cleared, decoded.worldInput, false));
    assert(!jp::MatchesWorldInput(decoded.input, frame.input, decoded.worldInput, true));
    assert(!jp::MatchesWorldInput(decoded.input, cleared, {}, true));
    auto beforeRelease = cleared;
    beforeRelease.keyboardOld[jp::keyboardEnter] = 0xff;
    beforeRelease.controllerOld[0] = 0xff;
    beforeRelease.controllerNew[0] = 0xff;
    const jp::WorldInputSample release{jp::WorldInputDigest(cleared), true};
    assert(jp::MatchesWorldInput(beforeRelease, cleared, release, false, true));
    assert(!jp::MatchesWorldInput(beforeRelease, cleared, release, false));
    auto unexpectedRelease = cleared;
    unexpectedRelease.controllerNew[0] = 1;
    assert(!jp::MatchesWorldInput(beforeRelease, unexpectedRelease,
        {jp::WorldInputDigest(unexpectedRelease), true}, false, true));
    assert(!jp::DecodeMovieInput(encodedSkip, decoded, jp::engineAudioMovieSchema));
    auto truncatedSkip = encodedSkip;
    truncatedSkip.input[tas::Frontend].erase(truncatedSkip.input[tas::Frontend].end() - 2);
    assert(!jp::DecodeMovieInput(truncatedSkip, decoded, skipSchema));
    assert(jp::DecodeMovieInput(jp::EncodeMovieFrame(stored, skipSchema), decoded, skipSchema));
    assert(!decoded.worldInput.recorded);

    constexpr auto replaySchema = skipSchema | jp::retailMovieSchemaFlag;
    frame.retail = {0, 0, static_cast<DWORD>(-20), 8000, 882, 1, 0, 0};
    const auto retail = jp::EncodeMovieFrame(jp::RecordedFrame(frame), replaySchema);
    assert(jp::DecodeMovieInput(retail, decoded, replaySchema, &replayClock, &audioReplay, &engineReplay));
    assert(decoded.retail == frame.retail && decoded.worldInput == frame.worldInput);
    auto invalidClip = retail;
    invalidClip.input[tas::Frontend][invalidClip.input[tas::Frontend].size() - 24] = 1;
    assert(!jp::DecodeMovieInput(invalidClip, decoded, replaySchema));
    assert(jp::DecodeMovieInput(jp::EncodeMovieFrame(stored, replaySchema), decoded, replaySchema));
    assert(!decoded.retail.Active());

    timer.samples[1].site = 0;
    assert(jp::CapturedClock(timer).count == 0);
}

void TestMissionAudioClock() {
    jp::MissionAudioClockSlot first{57};
    jp::MissionAudioClockSlot second{57};
    assert(!first.Sample(135).Finished());
    first.Start(136);
    assert(first.Sample(152).elapsed == 16 && !first.Sample(152).Finished());
    assert(!first.Sample(192).Finished() && first.Sample(193).Finished());
    second.Start(195);
    assert(!second.Sample(251).Finished() && second.Sample(252).Finished());
    first = {};
    assert(!first.Sample(250).Finished());

    jp::MissionAudioClockCatalog catalog{};
    assert(catalog.Add("mobring", 59));
    assert(catalog.Add("mob_11a", 100));
    assert(!catalog.Add("MOB_11A", 1));
    assert(!catalog.Add("../voice", 10));
    assert(catalog.FinishAfter("MobRING") == 59);
    assert(catalog.FinishAfter("mob_11z") == 0);
    jp::MissionAudioClockSlot phone{catalog.FinishAfter("MOB_11A")};
    phone.Start(1827);
    assert(!phone.Sample(1885).Finished() && !phone.Sample(1926).Finished());
    assert(phone.Sample(1927).Finished());
}

void TestPopulationBudgetMovie() {
    jp::ControlFrame frame{};
    frame.rngSeed = 0x12345678;
    frame.rngValid = true;
    frame.budget = {1, 2};
    frame.retailTimer.capture = true;
    frame.retailTimer.ordered = true;
    frame.retailTimer.updates = 1;
    frame.retailTimer.samples[0].site = 0x4A56A7;
    frame.retailTimer.samples[0].virtualClock = true;
    frame.retailTimer.samples[0].elapsedTicks = 333333;
    frame.retailTimer.samples[0].ticksPerMs = 10000;
    const auto schema = jp::timedMovieSchema | jp::populationBudgetSchemaFlag;
    auto movieFrame = jp::EncodeMovieFrame(jp::RecordedFrame(frame), schema);
    jp::InputSample decoded{};
    assert(jp::DecodeMovieInput(movieFrame, decoded, schema) && decoded.budget == frame.budget);
    assert(!decoded.budget.Matches({1, 1}) && decoded.budget.Matches({1, 2}));
    movieFrame.gameplay[13] = 2;
    assert(!jp::DecodeMovieInput(movieFrame, decoded, schema));
    movieFrame.gameplay[14] = 0;
    assert(jp::DecodeMovieInput(movieFrame, decoded, schema));
    assert(decoded.budget.Matches({2, 1}));
    const auto legacy = jp::EncodeMovieFrame(jp::RecordedFrame(frame), jp::timedMovieSchema);
    assert(jp::DecodeMovieInput(legacy, decoded, jp::timedMovieSchema));
    assert(decoded.budget.Matches({2, 2}) && decoded.budget == jp::PopulationBudget{});
}

void TestBatchComparison() {
    static_assert(jp::MovieBatchSize(2404, 0, 1000, 1820) == 1000);
    static_assert(jp::MovieBatchSize(2404, 1000, 1000, 1820) == 820);
    static_assert(jp::MovieBatchSize(2404, 1820, 1000, 1820) == 584);
    static_assert(jp::MovieBatchSize(587, 400, 200) == 187);
    std::array<tas::Frame, 3> expected{};
    auto actual = expected;
    std::ostringstream match;
    assert(tas::CompareFrames(match, expected, actual, 201));
    assert(match.str() == "3 frames match\n");
    actual[1].gameplay[0] = 1;
    std::ostringstream mismatch;
    assert(!tas::CompareFrames(mismatch, expected, actual, 201));
    assert(mismatch.str().starts_with("First difference at frame 202, input matches"));
}

void TestLongMovieFile() {
    jp::ControlFrame frame{};
    frame.keyboardEvents.keys.fill('W');
    frame.keyboardEvents.count = static_cast<std::uint8_t>(frame.keyboardEvents.keys.size());
    jp::RetailClockFrame clock{};
    clock.count = jp::retailTimerCapacity;
    clock.calls[0] = {jp::timer.address, 333333, 10000};
    for (DWORD i = 1; i < clock.count; ++i)
        clock.calls[i] = {0x45ada2, 17963, 10000};
    jp::MissionAudioStep audio{};
    audio.captured = true;
    audio.count = jp::missionAudioCapacity;
    for (auto& event : audio.events) {
        event.action = jp::MissionAudioAction::Finished;
        event.result = 1;
    }
    jp::EngineAudioStep engine{};
    engine.captured = true;
    for (unsigned i = 0; i < jp::engineAudioCapacity; ++i)
        assert(engine.Observe(i, 1, nullptr) == 1);

    const tas::Settings settings{{}, {}, {}, jp::engineAudioMovieSchema | jp::worldInputSchemaFlag};
    const jp::WorldInputSample world{jp::WorldInputDigest(frame.input), true};
    const auto encoded = jp::EncodeMovieFrame(frame.input, {}, frame.keyboardEvents, &clock, &audio, &engine, &world);
    constexpr std::size_t roundTripFrames = 2000;
    std::stringstream file;
    tas::MovieWriter writer(file, settings, 0, roundTripFrames);
    for (std::size_t i = 0; i < roundTripFrames; ++i)
        writer.WriteFrame(encoded);
    writer.Finish();
    const auto reopened = tas::ReadMovie(file);
    assert(reopened.frames.size() == roundTripFrames);
    jp::InputSample decoded{};
    assert(jp::DecodeMovieInput(reopened.frames[jp::captureLimit], decoded, reopened.settings.adapterSchema));
    assert(decoded.keyboardEvents == frame.keyboardEvents);
    assert(decoded.worldInput == world);

    struct ByteCounter : std::streambuf {
        std::uintmax_t bytes = 0;
        std::streamsize xsputn(const char*, std::streamsize count) override {
            bytes += static_cast<std::uintmax_t>(count);
            return count;
        }
    } counter;
    std::ostream fullRun(&counter);
    tas::MovieWriter fullWriter(fullRun, settings, 0, jp::authoringFrameLimit);
    for (unsigned i = 0; i < jp::authoringFrameLimit; ++i)
        fullWriter.WriteFrame(encoded);
    fullWriter.Finish();
    assert(jp::authoringFrameLimit >= 47 * 60 * 30);
    assert(counter.bytes <= jp::movieFileLimit);
}
#endif
}

int main() {
    static_assert(jp::MovieSeconds(0) == 0 && jp::MovieSeconds(29) == 0 && jp::MovieSeconds(30) == 1);
    static_assert(jp::MovieSeconds(12000) == 400 && jp::MovieSeconds(1800) == 60);
    static_assert(jp::PhoneDelayRemaining(20000, 0, 20000) == 1 &&
                  jp::PhoneDelayRemaining(20001, 0, 20000) == 0);
#ifdef _WIN32
    static_assert(jp::MissionAudioClockSample{1, 101}.FramesUntilPoll() == 101 &&
                  jp::MissionAudioClockSample{101, 101}.FramesUntilPoll() == 1 &&
                  jp::MissionAudioClockSample{102, 101}.FramesUntilPoll() == 0);
#endif
#ifdef _WIN32
    TestDraftInputs();
    TestTimedMovie();
    TestMissionAudioClock();
    TestPopulationBudgetMovie();
    TestBatchComparison();
    TestLongMovieFile();
#endif
    using namespace std::chrono_literals;
    using tas::Replay;
    Fixture game;
    tas::Settings settings{{}, {}, game.Save(), 1};
    Replay recording(game, {settings}, settings, Replay::Mode::Record);
    auto now = Replay::Clock::time_point{};
    assert(!recording.Tick(now));
    recording.Step();
    assert(recording.Tick(now));
    assert(!recording.Tick(now));
    auto checkpoint = recording.Save();
    recording.Run(500ms);
    assert(recording.Tick(now));
    assert(!recording.Tick(now + 499ms));
    assert(recording.Tick(now + 500ms));
    auto discarded = recording.Save();
    assert(!recording.Restore(checkpoint));
    game.failLoad = true;
    assert(!recording.ForkRecording(checkpoint));
    assert(recording.Cursor() == 3 && recording.GetMovie().frames.size() == 3);
    assert(!recording.Tick(now + 1s));
    game.failLoad = false;
    assert(recording.ForkRecording(checkpoint));
    assert(!recording.ForkRecording(discarded));
    assert(recording.GetMovie().rerecords == 1 && recording.Cursor() == 1);
    recording.Run(0ms);
    for (int i = 1; i < 1000; ++i)
        assert(recording.Tick(now));
    std::stringstream file;
    tas::WriteMovie(file, recording.GetMovie());
    auto baseline = tas::ReadMovie(file);
    auto truncated = file.str();
    truncated.pop_back();
    std::istringstream damaged(truncated);
    try {
        tas::ReadMovie(damaged);
        assert(false);
    } catch (const std::runtime_error&) {
    }
    Replay playback(game, baseline, settings, Replay::Mode::Playback);
    auto start = playback.Save();
    for (int pass = 0; pass < 2; ++pass) {
        assert(playback.Restore(start));
        playback.Run(pass == 0 ? 0ms : 100ms);
        for (int i = 0; i < 1000; ++i)
            assert(playback.Tick(now + i * 100ms));
        assert(!playback.Tick(now + 100s));
        assert(!playback.Desync() && playback.Cursor() == 1000);
    }
    assert(playback.Restore(start));
    game.perturb = true;
    playback.Run(0ms);
    for (int i = 0; i <= 437; ++i)
        assert(playback.Tick(now));
    assert(playback.Desync() == 437);
    assert(!playback.Tick(now));
    std::ostringstream log;
    assert(tas::Compare(log, recording.GetMovie(), baseline));
    baseline.frames[437].gameplay[0] ^= 1;
    assert(!tas::Compare(log, recording.GetMovie(), baseline));
    assert(log.str().find("First difference at frame 437") != std::string::npos);
    std::cout << "Two 1000-frame fixture replays matched; mismatch at frame 437 detected.\n";
}
