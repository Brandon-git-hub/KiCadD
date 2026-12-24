/*
 * KiCadD: tracks and vias made elsewhere (add_tracks: an external router's result) checked as
 * one batch before they go on the board: against the board's copper, holes, edge, keepouts and
 * size limits, and against each other. Every violation is found, not the first.
 *
 * Rules come from the board's DRC_ENGINE (net classes, custom rules, net ties). Zone fills are
 * not looked at: they are stale until the refill that follows.
 *
 * This file is part of KiCadD and is licensed GPL-3.0-or-later, like KiCad.
 */

#pragma once

#include <memory>
#include <optional>
#include <unordered_set>
#include <vector>

#include <math/vector2d.h>

#include <kicadd/board.pb.h>

class BOARD;
class BOARD_ITEM;
class PCB_TRACK;
class PCB_VIA;

namespace kicadd
{

class NEW_TRACK_CHECK
{
public:
    struct VIOLATION
    {
        board::DrcViolation drc;      ///< b: the other item, or what the limit is of
        int                 a = -1;   ///< index into the new items
        int                 b = -1;   ///< the other item is a new one too
    };

    /// aNew (not on the board, their board and net set) stay the caller's; aGone: board tracks to
    /// take as removed already (they are replaced in the same edit).
    NEW_TRACK_CHECK( BOARD* aBoard, const std::vector<PCB_TRACK*>& aNew,
                     const std::unordered_set<const BOARD_ITEM*>& aGone );
    ~NEW_TRACK_CHECK();

    /// All violations, shorts first, then the most clearance missing. One per pair and kind.
    std::vector<VIOLATION> Run();

    /// The nearest place within aRadius where new via aIndex (its net and size) breaks nothing,
    /// off every pad; nothing when there is none (or the search budget is spent).
    std::optional<VECTOR2I> FreeSpot( int aIndex, int aRadius );

private:
    struct IMPL;
    std::unique_ptr<IMPL> m;
};

} // namespace kicadd
