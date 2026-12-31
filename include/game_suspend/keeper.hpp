// Takes a running game's state when it is wanted, and brings it back at a later start.
//
// The order of the calls:
//
//   start      Keeper keeper{store, take};
//              openSU says resume, or automaticStart() names a state     -> which game to boot
//              boot it, then keeper.resume(game) hands over the state    -> load it
//              resume.done() or resume.failed(reason)
//   each frame keeper.service() at a place where a state could be taken
//   leaving    keeper.leave(limit), from Android's leave event           -> on disk when it returns
//              keeper.returned() when the player comes back, not killed
//   openSU     keeper.suspend(told) from the SDK's `suspend`             -> told once it is on disk
//   quitting   keeper.clear(game), from the game's own quit and on the way back to a title selector
#pragma once

#include "game_suspend/store.hpp"

#include <chrono>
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

/// How a leave ended.
struct Left {
  enum class Kept {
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

/// A state on its way back. Marked as tried until one of the two is called; let go without either,
/// it stays marked.
class Resume {
public:
  Resume(Resume &&) noexcept;
  Resume &operator=(Resume &&) noexcept;
  Resume(const Resume &) = delete;
  Resume &operator=(const Resume &) = delete;
  ~Resume();

  [[nodiscard]] const State &state() const;
  /// The game goes on from there; the file goes.
  void done();
  /// The file stays, and is not loaded by itself again. A later leave or suspend replaces it.
  void failed(const std::string &reason);

private:
  friend class Keeper;
  struct Data;
  explicit Resume(std::unique_ptr<Data> data);
  std::unique_ptr<Data> data_;
};

class Keeper {
public:
  /// `take` runs only inside `service`, or inside `leave` when the game's own thread calls that.
  Keeper(Store store, std::function<Taken()> take);
  ~Keeper();
  Keeper(const Keeper &) = delete;
  Keeper &operator=(const Keeper &) = delete;
  Keeper(Keeper &&) = delete;
  Keeper &operator=(Keeper &&) = delete;

  /// On the game's thread, at a frame boundary. Reads one flag when no state is wanted.
  void service();
  /// Why no state could be had right now, or empty; for the SDK's `saves().suspend`. The port
  /// keeps it up to date.
  void available(std::string reasonNot = {});

  /// Just before a stretch in which none can be taken: what a leave in it falls back to. Held in
  /// memory until `forget` or the next one.
  void keep(State state);
  void forget();

  /// From any thread. Waits for `service` to take the state, `limit` at most, and writes it, or
  /// the one from `keep`. The files are complete when it returns.
  Left leave(std::chrono::milliseconds limit);
  /// The player came back and the process still lives: what `leave` wrote goes.
  void returned();

  /// Asks for a state and returns at once. `told` runs in a later `service`: empty once the
  /// state is on disk and the port may close, or why it could not be. Never an earlier state.
  void suspend(std::function<void(const std::string &refused)> told);

  /// The state a start without openSU goes on from: the newest usable one never tried. Android's
  /// start asks this; one by openSU goes by what openSU says.
  [[nodiscard]] std::optional<Header> automaticStart() const;
  [[nodiscard]] std::variant<Resume, Refusal> resume(const std::string &game);

  void clear(const std::string &game);

private:
  struct Data;
  std::unique_ptr<Data> data_;
};

} // namespace game_suspend
