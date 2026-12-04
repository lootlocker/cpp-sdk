#pragma once

// `Optional<T>` (D1). Public: an adopter sees this name in `Client` and `Player` signatures.
//
// A thin alias over `std::optional`, kept as our own name so the type can change later
// without a breaking change. D1's C++17 floor is what makes `std::optional` available at
// all; under the superseded C++14 decision this would have been a hand-rolled type.
//
// **Its own header, not a member of `client.h`.** `player.h` needs it and must not include
// `client.h` - that would pull the whole client into every translation unit that only wants
// the handle, and it is the include cycle the facade split exists to avoid. A type that two
// public headers share belongs in a third.

#include <optional>

namespace lootlocker {

template <typename T>
using Optional = std::optional<T>;

} // namespace lootlocker
