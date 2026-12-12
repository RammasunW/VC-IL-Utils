#include "replay.h"

#include <algorithm>
#include <istream>
#include <limits>
#include <ostream>
#include <stdexcept>
#include <utility>

namespace tas {
namespace {
constexpr std::array<char, 8> magic{'V','C','T','A','S','0','0','1'};
constexpr std::uint64_t maxChannel = 2048;

void Read(std::istream& stream, void* buffer, std::size_t size) {
    if (size && !stream.read(static_cast<char*>(buffer), size))
        throw std::runtime_error("Truncated movie");
}

void Write(std::ostream& stream, const void* buffer, std::size_t size) {
    if (size && !stream.write(static_cast<const char*>(buffer), size))
        throw std::runtime_error("Movie write failed");
}

std::uint64_t ReadNumber(std::istream& stream) {
    std::array<std::uint8_t, 8> bytes;
    Read(stream, bytes.data(), bytes.size());
    std::uint64_t number = 0;
    for (auto it = bytes.rbegin(); it != bytes.rend(); ++it)
        number = (number << 8) | *it;
    return number;
}

void WriteNumber(std::ostream& stream, std::uint64_t number) {
    std::array<std::uint8_t, 8> bytes;
    for (auto& byte : bytes) {
        byte = static_cast<std::uint8_t>(number);
        number >>= 8;
    }
    Write(stream, bytes.data(), bytes.size());
}

void PrintDigest(std::ostream& log, const Digest& digest) {
    constexpr char hex[] = "0123456789abcdef";
    for (auto byte : digest)
        log << hex[byte >> 4] << hex[byte & 15];
}

void ValidateFrame(const Frame& frame) {
    for (const auto& channel : frame.input)
        if (channel.size() > maxChannel)
            throw std::runtime_error("Input channel exceeds size limit");
}

std::uint64_t TimeAt(std::uint64_t cursor) {
    return cursor * 1'000'000'000 / 30;
}
}

MovieReader::MovieReader(std::istream& stream) : stream_(stream) {
    decltype(magic)::value_type header[magic.size()];
    Read(stream, header, sizeof header);
    if (!std::equal(magic.begin(), magic.end(), header))
        throw std::runtime_error("Unsupported movie format");
    for (auto* digest : {&settings_.executable, &settings_.configuration, &settings_.snapshot})
        Read(stream, digest->data(), digest->size());
    auto schema = ReadNumber(stream);
    if (!schema || schema > std::numeric_limits<std::uint32_t>::max())
        throw std::runtime_error("Invalid input schema");
    settings_.adapterSchema = static_cast<std::uint32_t>(schema);
    rerecords_ = ReadNumber(stream);
    auto count = ReadNumber(stream);
    if (count > movieFrameLimit)
        throw std::runtime_error("Movie exceeds frame limit");
    frameCount_ = remaining_ = static_cast<std::size_t>(count);
}

Frame MovieReader::ReadFrame() {
    if (!remaining_)
        throw std::runtime_error("Read past the final movie frame");
    Frame frame;
    for (auto& channel : frame.input) {
        auto length = ReadNumber(stream_);
        if (length > maxChannel)
            throw std::runtime_error("Input channel exceeds size limit");
        channel.resize(static_cast<std::size_t>(length));
        Read(stream_, channel.data(), channel.size());
    }
    Read(stream_, frame.gameplay.data(), frame.gameplay.size());
    --remaining_;
    return frame;
}

void MovieReader::Finish() {
    if (remaining_ || stream_.peek() != std::char_traits<char>::eof() || stream_.bad())
        throw std::runtime_error("Invalid movie ending");
}

MovieWriter::MovieWriter(std::ostream& stream, const Settings& settings, std::uint64_t rerecords, std::size_t frameCount)
    : stream_(stream), remaining_(frameCount) {
    if (!settings.adapterSchema || frameCount > movieFrameLimit)
        throw std::runtime_error("Invalid movie settings or frame count");
    Write(stream, magic.data(), magic.size());
    for (const auto* digest : {&settings.executable, &settings.configuration, &settings.snapshot})
        Write(stream, digest->data(), digest->size());
    WriteNumber(stream, settings.adapterSchema);
    WriteNumber(stream, rerecords);
    WriteNumber(stream, frameCount);
}

void MovieWriter::WriteFrame(const Frame& frame) {
    if (!remaining_)
        throw std::runtime_error("Wrote past the final movie frame");
    ValidateFrame(frame);
    for (const auto& channel : frame.input) {
        WriteNumber(stream_, channel.size());
        Write(stream_, channel.data(), channel.size());
    }
    Write(stream_, frame.gameplay.data(), frame.gameplay.size());
    --remaining_;
}

void MovieWriter::Finish() const {
    if (remaining_ || !stream_)
        throw std::runtime_error("Movie write did not complete");
}

Movie ReadMovie(std::istream& stream) {
    MovieReader reader(stream);
    Movie movie{reader.GetSettings(), reader.Rerecords(), {}};
    movie.frames.reserve(reader.FrameCount());
    for (std::size_t i = 0; i < reader.FrameCount(); ++i)
        movie.frames.push_back(reader.ReadFrame());
    reader.Finish();
    return movie;
}

void WriteMovie(std::ostream& stream, const Movie& movie) {
    if (!movie.settings.adapterSchema || movie.frames.size() > movieFrameLimit)
        throw std::runtime_error("Invalid movie settings or frame count");
    for (const auto& frame : movie.frames)
        ValidateFrame(frame);
    MovieWriter writer(stream, movie.settings, movie.rerecords, movie.frames.size());
    for (const auto& frame : movie.frames)
        writer.WriteFrame(frame);
    writer.Finish();
}

bool Compare(std::ostream& log, const Movie& baseline, const Movie& candidate) {
    if (baseline.settings != candidate.settings) {
        log << "Movie settings differ\n";
        return false;
    }
    return CompareFrames(log, baseline.frames, candidate.frames, 0);
}

bool CompareFrames(std::ostream& log, std::span<const Frame> baseline, std::span<const Frame> candidate,
                   std::size_t firstFrame) {
    auto common = std::min(baseline.size(), candidate.size());
    for (std::size_t i = 0; i < common; ++i) {
        const auto& expected = baseline[i];
        const auto& actual = candidate[i];
        if (expected.input == actual.input && expected.gameplay == actual.gameplay)
            continue;
        log << "First difference at frame " << firstFrame + i << ", input "
            << (expected.input == actual.input ? "matches" : "differs") << ", expected ";
        PrintDigest(log, expected.gameplay);
        log << ", actual ";
        PrintDigest(log, actual.gameplay);
        log << '\n';
        return false;
    }
    if (baseline.size() != candidate.size()) {
        log << "Movie lengths differ after " << common << " matching frames\n";
        return false;
    }
    log << common << " frames match\n";
    return true;
}

Replay::Replay(Game& game, Movie movie, const Settings& active, Mode mode)
    : game_(game), movie_(std::move(movie)), mode_(mode) {
    if (movie_.settings != active || !active.adapterSchema ||
        movie_.frames.size() > movieFrameLimit ||
        (mode_ == Mode::Record && !movie_.frames.empty()))
        throw std::invalid_argument("Movie is incompatible with the active game");
    if (!game_.Load(active.snapshot))
        throw std::runtime_error("Could not restore the movie's starting snapshot");
    checkpoints_.push_back({active.snapshot, 0});
}

void Replay::Pause() {
    running_ = false;
    step_ = false;
}

void Replay::Run(std::chrono::milliseconds interval) {
    interval_ = std::max(interval, std::chrono::milliseconds(0));
    lastUpdate_.reset();
    step_ = false;
    running_ = true;
}

void Replay::Step() {
    running_ = false;
    step_ = true;
}

bool Replay::Tick(Clock::time_point now) {
    if (faulted_ || desync_ || (!running_ && !step_))
        return false;
    auto limit = mode_ == Mode::Playback ? movie_.frames.size() : movieFrameLimit;
    if (cursor_ >= limit) {
        Pause();
        return false;
    }
    if (!step_ && lastUpdate_ && now - *lastUpdate_ < interval_)
        return false;
    step_ = false;
    lastUpdate_ = now;
    const Frame* expected = mode_ == Mode::Playback
        ? &movie_.frames[static_cast<std::size_t>(cursor_)] : nullptr;
    auto elapsed = TimeAt(cursor_ + 1);
    // Any exception can leave the game advanced. Require a successful restore.
    faulted_ = true;
    auto actual = game_.Update(elapsed, elapsed - TimeAt(cursor_),
                               expected ? &expected->input : nullptr);
    if (expected) {
        if (expected->input != actual.input || expected->gameplay != actual.gameplay) {
            desync_ = cursor_;
            Pause();
        }
    } else {
        for (const auto& channel : actual.input)
            if (channel.size() > maxChannel)
                throw std::runtime_error("Adapter input channel exceeds size limit");
        movie_.frames.push_back(std::move(actual));
    }
    ++cursor_;
    faulted_ = false;
    return true;
}

Replay::Checkpoint Replay::Save() {
    if (faulted_ || desync_)
        throw std::logic_error("Cannot checkpoint a failed update");
    Checkpoint checkpoint{game_.Save(), cursor_};
    checkpoints_.push_back(checkpoint);
    return checkpoint;
}

bool Replay::Restore(Checkpoint checkpoint) {
    if (mode_ == Mode::Record && checkpoint.cursor != movie_.frames.size())
        return false;
    return LoadCheckpoint(checkpoint);
}

bool Replay::LoadCheckpoint(Checkpoint checkpoint) {
    auto same = [&](const Checkpoint& known) {
        return known.cursor == checkpoint.cursor && known.state == checkpoint.state;
    };
    if (checkpoint.cursor > movie_.frames.size() ||
        std::none_of(checkpoints_.begin(), checkpoints_.end(), same))
        return false;
    Pause();
    faulted_ = true;
    if (!game_.Load(checkpoint.state))
        return false;
    cursor_ = checkpoint.cursor;
    lastUpdate_.reset();
    desync_.reset();
    faulted_ = false;
    return true;
}

bool Replay::ForkRecording(Checkpoint checkpoint) {
    if (movie_.rerecords == std::numeric_limits<std::uint64_t>::max())
        return false;
    if (!LoadCheckpoint(checkpoint))
        return false;
    movie_.frames.resize(static_cast<std::size_t>(cursor_));
    std::erase_if(checkpoints_, [&](const Checkpoint& known) {
        return known.cursor > cursor_;
    });
    ++movie_.rerecords;
    mode_ = Mode::Record;
    return true;
}
}
