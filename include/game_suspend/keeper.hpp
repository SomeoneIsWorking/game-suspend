// Takes a running game's state when it is wanted, and brings it back at a later start.
//
// The order of the calls:
//
//   start      Keeper keeper{store, take};
//              openSU says resume, or automaticStart() names a state     -> which game to boot
//              boot it, then keeper.resume(game) hands over the state    -> load it
//              resume.done() or resume.failed()
//   each frame keeper.service() at a place where a state could be taken
//   leaving    keeper.leave(limit), from Android's leave event; or askLeave(limit) there and
//              endLeave() once the frame is over, where both are the game's own thread
//              keeper.returned() when the player comes back, not killed
//   openSU     keeper.suspend(told) from the SDK's `suspend`             -> told once it is on disk
//   quitting   keeper.clear(game), from the game's own quit and on the way back to a title selector
//
// Android does not wait for a leave: the process may be stopped at any point of it. The state on
// disk is then the one from before, whole, so a leave starts at once and is kept short.
#pragma once

#include "game_suspend/store.hpp"

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <variant>

namespace game_suspend {

/// The game has to go on a few frames first; `take` is asked again at the next `service`.
struct NotYet {};
/// Not in this stretch: a movie, a save being written, no game running. The reason is for the
/// player.
using NotNow = Refusal;
using Taken = std::variant<State, NotYet, NotNow>;
/// Gives the state. One that runs the game on until it can stops at `deadline`.
using Take = std::function<Taken(std::chrono::steady_clock::time_point deadline)>;

/// How a leave ended.
struct Left {
    enum class Kept : std::uint8_t {
        /// The very moment.
        Now,
        /// The one handed over earlier with `keep`, since this one could not be had.
        Earlier,
        Nothing,
    };
    Kept kept{Kept::Nothing};
    /// Why it is not the moment itself, for the log.
    std::string reason;
};

/// A state on its way back. Marked as tried until `done`, so that `automaticStart` passes it over
/// after a failure or a crash.
class Resume {
  public:
    Resume(Resume&&) noexcept;
    Resume& operator=(Resume&&) noexcept;
    Resume(const Resume&) = delete;
    Resume& operator=(const Resume&) = delete;
    ~Resume();

    /// The state, read in pieces. Read all that is needed before `done`.
    [[nodiscard]] Reading& reading();
    /// The game goes on from there; the file goes.
    void done();
    /// The file stays for another `resume`. A later leave or suspend replaces it.
    void failed();

  private:
    friend class Keeper;
    struct Data;
    explicit Resume(std::unique_ptr<Data> data);
    std::unique_ptr<Data> data_;
};

class Keeper {
  public:
    /// `take` runs only inside `service`, or inside `leave` when the game's own thread calls that.
    /// The parts it gives are written before that call returns: the game stands still meanwhile.
    Keeper(Store store, Take take);
    ~Keeper();
    Keeper(const Keeper&) = delete;
    Keeper& operator=(const Keeper&) = delete;
    Keeper(Keeper&&) = delete;
    Keeper& operator=(Keeper&&) = delete;

    /// At a frame boundary; the thread that calls it is the game's. Reads one flag when no state is
    /// wanted.
    void service();

    /// A stretch in which none can be taken, and why, such as a movie or a menu that keeps
    /// `service` from running: a leave then falls back at once. `available` ends it.
    void unavailable(std::string reason);
    void available();

    /// On the game's thread, just before such a stretch: written beside, as what a leave in it
    /// falls back to, until `forget` or the next one.
    std::optional<Refusal> keep(const State& state);
    void forget();

    /// From any thread. Waits for `service` to take the state, `limit` at most. On the game's own
    /// thread `take` runs right here, once, with that deadline. A `NotYet` at the end of it, or a
    /// `NotNow`, falls back to the state from `keep`, or to nothing.
    Left leave(std::chrono::milliseconds limit);
    /// The same in two steps, for a leave event in the middle of a frame on the game's thread: the
    /// frame goes on, `service` takes the state, and `endLeave` tells what came of it. Without a
    /// `service` in between it falls back.
    void askLeave(std::chrono::milliseconds limit);
    Left endLeave();
    /// The player came back and the process still lives: what the leave wrote goes.
    void returned();

    /// Asks for a state and returns at once. `told` runs in a later `service`: empty once the state
    /// is on disk and the port may close, or why it could not be; after 15 s of `NotYet` too. Never
    /// an earlier state.
    void suspend(std::function<void(const std::string& refused)> told);

    /// The state a start without openSU goes on from: the newest usable one never tried. A start by
    /// openSU goes by what openSU says.
    [[nodiscard]] std::optional<Header> automaticStart() const;
    [[nodiscard]] std::variant<Resume, Refusal> resume(const std::string& game);

    void clear(const std::string& game);

  private:
    struct Data;
    std::unique_ptr<Data> data_;
};

} // namespace game_suspend
