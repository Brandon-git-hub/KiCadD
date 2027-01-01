/*
 * KiCadD: pads whose thermal relief has fewer spokes than the rules ask (KiCad's
 * starved_thermal), and the short tracks across the relief gap that make up for them.
 *
 * The count is KiCad's own (drc_test_provider_zone_connections.cpp): the pour's crossings of the
 * middle of the gap, plus tracks from the pad that end in the pour on that layer.
 *
 * This file is part of KiCadD and is licensed GPL-3.0-or-later, like KiCad.
 */

#pragma once

#include <memory>
#include <string>
#include <vector>

#include <layer_ids.h>
#include <math/vector2d.h>

class BOARD;
class PAD;
class PCB_TRACK;
class ZONE;

namespace kicadd::thermals
{

struct STARVED
{
    PAD*         pad = nullptr;
    ZONE*        zone = nullptr;
    PCB_LAYER_ID layer = UNDEFINED_LAYER;
    int          spokes = 0;       ///< to the net's copper, a track by hand included
    int          wanted = 0;
    bool         custom = false;   ///< the pad draws its own spokes: tracks do not count
};

/// Every pad and pour layer KiCad's DRC reports, by the fills as they are (refill first).
std::vector<STARVED> Find( BOARD* aBoard );


struct PLAN
{
    /// not on the board; empty for a pad that cannot get all the spokes it lacks
    std::vector<std::vector<std::unique_ptr<PCB_TRACK>>> tracks;
    std::vector<std::string>                             why;   ///< then: what is in the way
};

/// Straight tracks, as wide as the pour's spokes, from each pad to its pour past the gap, where
/// the pour has no spoke; none that breaks a rule or runs over another net's pour.
PLAN PlanTracks( BOARD* aBoard, const std::vector<STARVED>& aPads );

/// What aTrack (not on the board) would do to the pours of other nets, by the fills as they are:
/// "the +3V3 pour" when a track runs over one, or a via cuts one in two or leaves less than its
/// minimum width; empty when none. DRC has nothing to say about it: the refill goes round the
/// track, and both halves may still be joined elsewhere (a thin way for the current).
std::string OtherPourInWay( BOARD* aBoard, const PCB_TRACK* aTrack );

/// How far past the pad's edge a track may go
constexpr int REACH = 2000000;

} // namespace kicadd::thermals
