// Gameplay rules: judgement, scoring, health, holds and misses.
// Pure logic, no rendering or audio, so it is deterministic and testable.
#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <deque>
#include <string>
#include <vector>

#include "chart.hpp"

namespace gh {

enum Rating : uint8_t { kDivine = 0, kGrace, kMortal, kSinful, kRatingCount };

struct RatingInfo {
    const char* name;
    double windowMs;  // real-time window (scaled by playback rate in song time)
    int score;
    double accuracy;
    double health;
};
const RatingInfo& ratingInfo(Rating r);
constexpr double kMissWindowMs = 166.0;

enum NoteState : uint8_t { kPending = 0, kHit, kMissed, kHolding, kHeldDone, kDropped, kMineHit, kMinePassed };

struct LaneNote {
    double t = 0;
    double len = 0;
    uint8_t kind = kNormal;
    uint8_t flags = 0;
    uint8_t state = kPending;
    uint16_t type = 0;
    uint16_t stack = 1;  // stacked notes of the file it stands for
    uint32_t id = 0;     // index of the note in the chart (script note id)
};

struct GameEvent {
    enum Type : uint8_t { PlayerHit, PlayerMiss, PlayerMine, GhostMiss, HoldDrop, HoldDone, OpponentHit } type;
    uint8_t lane = 0;
    Rating rating = kDivine;
    double time = 0;     // note time (ms)
    double errMs = 0;    // real-time error (negative = early)
    double length = 0;   // sustain length (ms)
    uint8_t flags = 0;
    uint16_t noteType = 0;
    uint32_t id = 0;
};

struct SessionConfig {
    bool ghostTapping = true;
    bool botplay = false;
    bool practice = false;
    double rate = 1.0;  // playback rate; windows are constant in real time
};

class Session {
public:
    void init(const Chart& chart, const SessionConfig& cfg);
    void press(int lane, double songMs);
    void release(int lane, double songMs);
    void update(double songMs);
    // Notes from `songMs` on can be played again (JS Engine loopTheSong); stats stay.
    void rewindTo(double songMs);

    // Accessors used for rendering.
    int keys() const { return keys_; }
    const std::deque<LaneNote>& lane(int side, int lane) const { return lanes_[side][lane]; }
    std::deque<LaneNote>& laneMut(int side, int lane) { return lanes_[side][lane]; }
    double maxSustain(int side, int lane) const { return maxSus_[side][lane]; }
    bool isHolding(int side, int lane) const { return activeHold_[side][lane] >= 0; }
    long long activeHold(int side, int lane) const { return activeHold_[side][lane]; }
    void setBotplay(bool b) { cfg_.botplay = b; }
    // Lanes the bot plays for the player (JS Engine bot energy), one bit per lane.
    void setAutoLanes(unsigned mask) { autoLanes_ = mask; }
    // Each player/opponent hit counts this many notes (JS Engine "Change Note Multiplier").
    void setNoteMultiplier(int side, long long m) { mult_[side & 1] = std::max(1LL, m); }
    void setPractice(bool b) { cfg_.practice = b; }
    bool botplay() const { return cfg_.botplay; }
    bool keyHeld(int lane) const { return held_[lane]; }

    // Streaming charts (.raid): init() runs on the metadata-only Chart (no
    // notes), then notes are fed incrementally with appendLaneNote() in
    // non-decreasing time order per lane. setTotals() supplies the file's
    // note counts (they cannot be counted without materializing). Notes
    // resolved well behind the playhead are dropped by gcBefore() so lane
    // memory stays bounded; mid-song rewind beyond the kept window is not
    // supported for streaming charts.
    void setTotals(uint64_t player, uint64_t opponent);
    void appendLaneNote(int side, int lane, const LaneNote& n);
    void gcBefore(double songMs);
    // Resolved notes are kept this long past their end before GC may drop
    // them — must cover the slowest visual fade/scroll-off. PlayState feeds
    // the real scroll reach each frame; default preserves old behavior.
    void setGcMarginMs(double ms) { gcMarginMs_ = ms; }
    // Sustain-note index per lane: (deque index, note time) for every
    // resident note with len > 0, kept in sync with lanes_ by init/append/
    // gcBefore. Lets rendering iterate only sustain notes instead of the
    // whole visible window. Indices are positions in lanes_[side][lane].
    const std::deque<std::pair<size_t, double>>& sustainIndex(int side, int lane) const {
        return susIdx_[side][lane];
    }

    std::vector<GameEvent> events;  // consumed (cleared) by the caller

    // Stats. Every note of the file counts, stacked ones included.
    // 64-bit everywhere: spam charts pass two billion notes.
    long long score = 0;
    long long combo = 0, maxCombo = 0, misses = 0;
    std::array<long long, kRatingCount> counts{};
    long long opponentHits = 0;
    double health = 1.0;  // 0..2
    void setHealth(double v) { health = 0; addHealth(v); }
    bool dead = false;
    long long judged() const;
    double accuracy() const;   // 0..1 (1 when nothing judged)
    std::string rank() const;  // S+, S, A, B, C, D
    std::string clearLabel() const;
    struct HitError { float t, err; };
    std::vector<HitError> hitErrors;
    uint64_t totalPlayerNotes = 0, totalOpponentNotes = 0;  // every note of the file, stacked ones included
    bool allResolved() const;

private:
    void hitNote(int lane, size_t idx, double songMs, bool bot);
    void addHealth(double v);
    void missNote(int lane, size_t idx);

    SessionConfig cfg_;
    int keys_ = 4;
    std::deque<LaneNote> lanes_[2][9];
    size_t cursor_[2][9]{};
    // gcBefore resume hints: leading notes already confirmed dead per lane.
    size_t gcScan_[2][9]{};
    std::deque<std::pair<size_t, double>> susIdx_[2][9];
    long long activeHold_[2][9];
    double maxSus_[2][9]{};
    bool held_[9]{};
    double lastMs_ = -1e18;
    // 5s covers the slowest scroll-off/fade; the old 30s default retained
    // ~30s of resolved LaneNotes, which at spam-chart densities is GBs.
    // Streaming charts don't support mid-song rewind past the kept
    // window anyway, so a longer margin buys nothing.
    double gcMarginMs_ = 5000.0;
    double accSum_ = 0;
    unsigned autoLanes_ = 0;
    long long mult_[2] = {1, 1};
    static constexpr size_t kMaxHitErrors = size_t(1) << 21;
    uint64_t errStride_ = 1, errTick_ = 0;
    double lastGcMs_ = -1e18;
};

}  // namespace gh
