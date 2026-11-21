#ifndef DNG_SDK_TILE_EXTENT_H_
#define DNG_SDK_TILE_EXTENT_H_

#include <algorithm>

// SDK dng_area_task::FindTileSize for one axis of a task without repeating
// tiles or unit cell (dng_area_task.cpp:97-196): at most 256, equalised over
// the tile count. The tiles are anchored at the bounds' top-left
// (dng_tile_iterator.cpp:51-77), and the concurrent host slices on tile
// multiples, so the grid does not depend on the thread count
// (concurrent_dng_host.h:136-200). No Halide include.
inline int computeSdkTileExtent(int extent) {
    if (extent <= 0) {
        return 1;
    }
    constexpr int kMaxTileExtent = 256;
    const int count = (extent + kMaxTileExtent - 1) / kMaxTileExtent;
    return std::max(1, (extent + count - 1) / count);
}

#endif  // DNG_SDK_TILE_EXTENT_H_
