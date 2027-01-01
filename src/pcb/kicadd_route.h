/*
 * KiCadD: draw tracks the way the interactive router does (KiCad's push-and-shove router in
 * walkaround mode: 45-degree tracks around obstacles, the board's clearance rules, keepouts and
 * edge clearance), without a canvas. Not an autorouter: the caller says what to connect, and
 * through which points / vias; existing copper is never moved.
 *
 * A SESSION syncs the router's world from the board once and then routes any number of
 * connections; each new one sees the ones before. The tracks are not put on the board: the
 * caller takes them (one commit, one undo) or drops them (dry run).
 *
 * This file is part of KiCadD and is licensed GPL-3.0-or-later, like KiCad.
 */

#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <layer_ids.h>
#include <math/vector2d.h>

#include <kicadd/board.pb.h>

class BOARD;
class BOARD_CONNECTED_ITEM;
class PCB_TRACK;

namespace kicadd::route
{

struct STOP
{
    VECTOR2I     pos;
    PCB_LAYER_ID viaTo = UNDEFINED_LAYER;   ///< a via here, then on this layer; undefined: a waypoint
    bool         otherSide = false;         ///< a via here, then on the end's layer / the other outer layer
    int          widthAfter = 0;            ///< from here on this track width (a neck out of / into a fine-pitch pad), 0: as before
};


struct REQUEST
{
    BOARD_CONNECTED_ITEM* fromItem = nullptr;   ///< a pad, track or via
    VECTOR2I              from;
    BOARD_CONNECTED_ITEM* toItem = nullptr;     ///< null: route to the point `to` (a free end)
    VECTOR2I              to;
    std::vector<STOP>     stops;
    PCB_LAYER_ID          layer = UNDEFINED_LAYER;   ///< undefined: chosen from the ends
    int                   width = 0;                 ///< 0: the net class's / rules' width
    PCB_LAYER_ID          endViaTo = UNDEFINED_LAYER;   ///< end in a via down to this layer (fanout)
    bool                  strict = false;   ///< refuse a route that strays off the box between its points
    /// the caller's own say over the finished route, one call per new track / via: what is wrong
    /// with it, or empty. Anything said and the route is not kept.
    std::function<std::string( const PCB_TRACK* )> refuse;
};


struct RESULT
{
    bool        ok = false;
    std::string error;          ///< why not (ok == false)
    std::string net;
    std::string layer;          ///< the layers in route order: "B.Cu", "B.Cu -> F.Cu"
    int         width = 0;
    std::string widthFrom;      ///< the router's source of the width ("netclass 'Power'", "asked")
    long long   length = 0;     ///< nm, along the new tracks
    long long   along = 0;      ///< nm the router laid over the net's existing tracks (left out)
    long long   direct = 0;     ///< nm, from -> stops -> to in straight lines
    long long   ends = 0;       ///< nm, from -> to in one straight line
    int         segments = 0;
    int         vias = 0;
    int         minGap = -1;    ///< nm to the nearest other-net copper or the edge (-1: none within 5 mm)
    std::string gapTo;          ///< what that is
    std::optional<VECTOR2I> reached;     ///< failed: how far the route got
    std::string             blockedBy;   ///< failed: what is in the way there
    std::optional<VECTOR2I> blockedAt;   ///< where the route meets it
    std::optional<VECTOR2I> blockerAt;   ///< the item's own position (a pad's centre, a track's start)
    std::vector<board::DrcViolation> drc;   ///< clearance / edge violations of the new tracks
    long long               stray = 0;   ///< nm outside the box between two consecutive points of the path
    std::optional<VECTOR2I> strayAt;     ///< where
    std::string             neck;        ///< the caller's: a narrower stretch out of / into a pad, said

    /// Failed at a via (beta.25): where and its size. What is in its way and the free spots near
    /// it are looked up for the result that is reported only (SESSION::ViaBlockers).
    std::optional<VECTOR2I> viaAt;
    int                     viaDiameter = 0;
    int                     viaDrill = 0;
    std::vector<board::DrcViolation> viaBlockers;
    std::vector<VECTOR2I>   viaFree;         ///< nearest first
    long long               viaRadius = 0;   ///< nm searched for them (0: not searched)
};


class SESSION
{
public:
    explicit SESSION( BOARD* aBoard );
    ~SESSION();

    /// Route one connection. On success its tracks join the session (later routes go around
    /// them); on failure nothing is kept.
    RESULT Route( const REQUEST& aRequest );

    /// A through via of aNetCode at aPos, checked as a route's tracks are (clearance to other-net
    /// copper, hole to hole, the board edge and cut-outs, earlier vias of the session). Kept in
    /// the session when it breaks none of them.
    RESULT PlaceVia( const VECTOR2I& aPos, int aNetCode, int aDiameter, int aDrill );

    /// Whether a through via of aNetItem's net (its rules' sizes) fits at aPos: the router's
    /// copper clearances and the board edge, nothing more (a quick pre-test for via spots).
    bool ViaFits( const VECTOR2I& aPos, BOARD_CONNECTED_ITEM* aNetItem );

    /// Everything in the way of a through via of aNetCode at aPos, nearest violation of each item:
    /// the rules PlaceVia checks, measured, then what only the router knows (keepouts; required
    /// 0). Empty: the via fits there. Nothing is kept.
    std::vector<board::DrcViolation> ViaBlockers( const VECTOR2I& aPos, int aNetCode, int aDiameter, int aDrill );

    /// The new tracks / arcs / vias (not on the board; the caller owns them after this).
    std::vector<std::unique_ptr<PCB_TRACK>> TakeAdded();

    /// Board tracks the router replaced (e.g. merged into a new one): to remove with the add.
    std::vector<PCB_TRACK*> Replaced() const;

private:
    struct IMPL;
    std::unique_ptr<IMPL> m_impl;
};


/// "U1.5 [GND]", "track VCC", "via GND", "keepout", "board edge" ...
std::string Describe( const BOARD_CONNECTED_ITEM* aItem );

} // namespace kicadd::route
