# game-suspend

A C++20 library for games that go on exactly where they were left: after openSU suspended them, or after Android closed them in the
background. It keeps the state file, asks the game for a state at a moment when it can give one, and says at the next start what
there is to go on from. It knows nothing of any game: the port writes and reads its state as named parts, each with its own version.

- `game_suspend/store.hpp`: the files. One a game, written to a new file and renamed over the old one, compressed with zstd, checked
  whole before anything is loaded. Parts are written and read in pieces, so none has to fit in memory a second time.
- `game_suspend/keeper.hpp`: the moments. The order of the calls is at its top.

## Use

```cmake
add_subdirectory(game-suspend)          # uses the target zstd::libzstd when there is one, else find_package(zstd)
target_link_libraries(port PRIVATE game_suspend::game_suspend)
```

```cpp
game_suspend::Keeper keeper{{folder, game_suspend::sameWriter(coreRevision)}, takeState};

while (running) {
    playFrame();
    keeper.service();
}
```

With openSU's port SDK (its `suspendDone` and `resumeDone` are not on openSU's `main` yet):

```cpp
port.suspend = [&] { keeper.suspend([&](const std::string& refused) { link.suspendDone(refused); }); };
port.resume  = [&] { resumeOnceBooted = true; };   // later: keeper.resume(game), then link.resumeDone()
```

## Not there yet

Only the pages that changed since the last state; a foreground service for a large write on Android. Nothing here has run on Android
or in a real game yet.

## Tests

```sh
cmake -S . -B build/agent -G Ninja -DCMAKE_CXX_COMPILER=clang++ && cmake --build build/agent && ctest --test-dir build/agent
```

MIT. Built with AI assistance (Claude and other LLMs).
