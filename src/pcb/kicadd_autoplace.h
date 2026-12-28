/*
 * KiCadD M5c: automatic placement.
 *
 * A deterministic placer for the parts an agent has just brought onto a board (sync_pcb puts
 * them outside the outline) or for all unlocked parts:
 *
 *   1. global: every part is pulled to the weighted centre of the pins it connects to (clique
 *      weights 1/(k-1); nets touching a large share of the parts, typically GND, are left out
 *      so they don't collapse everything into one point), small passives additionally to the
 *      nearest pin of the biggest part they share a net with (decoupling caps go to their
 *      supply pin, pull-ups to their signal)
 *   2. legal: biggest parts first, each at the free spot nearest its target: courtyards apart
 *      by `spacing`, inside the board outline by `edge`, clear of the fixed parts
 *   blocks (when parts carry a group): each part is also pulled to the centre of the other parts
 *      of its functional block, in all steps, with groupWeight (1 = like one two-pin net); the
 *      result reports how mixed the blocks are (parts whose nearest neighbour is in another)
 *   3. refine: each part in turn tries the legal spot nearest its connection centre in all four
 *      rotations; kept when the total wire length (half-perimeter per net, plus a price per crossing of
 *      the straight connections: what crosses does not route) goes down
 *
 * Works on a plain model (no BOARD) so it can be tested and reasoned about on its own; the
 * handler builds the model from the board and applies the result as one undoable edit.
 *
 * This file is part of KiCadD and is licensed GPL-3.0-or-later, like KiCad.
 */

#pragma once

#include <atomic>
#include <string>
#include <vector>

#include <math/box2.h>
#include <math/vector2d.h>
#include <geometry/shape_poly_set.h>

namespace kicadd::autoplace
{

struct PAD
{
    VECTOR2I offset;      ///< from the anchor, at rotation 0
    int      net = -1;    ///< index into the net list, -1 = no net
    BOX2I    box;         ///< its copper, relative to the anchor at rotation 0
    bool     hole = false;
    bool     power = false;   ///< its symbol pin is a power input / output
};

struct PART
{
    std::string      ref;
    bool             movable = true;
    VECTOR2I         pos;             ///< anchor
    int              rot = 0;         ///< quarter turns (counter-clockwise, KiCad's sense)
    std::vector<VECTOR2I> outline;    ///< courtyard (or body) points relative to the anchor, rotation 0
    std::vector<VECTOR2I> copper;     ///< pad extents, same frame: what must clear the obstacles
    std::vector<PAD> pads;
    bool             cap = false;       ///< a capacitor (reference C<n>)
    bool             connector = false; ///< J / P / CN ...: its pins ask for no decoupling
    int              group = -1;      ///< functional block (0 .. groups-1), -1 = none
    bool             back = false;    ///< on the bottom side: shares no room with the top's parts...
    bool             tht = false;     ///< ... except through-hole parts: their pads go through both sides
    int              holeGap = 0;     ///< its holes' own clearance (pad / footprint override), nm
    int              escape = 0;      ///< a fine-pitch IC: nm past its pads' box no other part's courtyard takes (its side)

    /// May go to the other side: its shape there (mirrored), same frame and pad order as above
    bool                  canFlip = false;
    bool                  flipIfSatellite = false;   ///< canFlip only when it belongs to an IC pin

    // Rules from the agent (hard: a spot breaking them is not legal)
    int   edgeSide = -1;      ///< EDGE_*: its courtyard at that side of the board, -1 none
    bool  hasRegion = false;  ///< its courtyard inside region
    BOX2I region;
    int   fixedRot = -1;      ///< only this rotation (quarter turns), -1 free
    bool  along = false;      ///< with edgeSide: its courtyard's long side along that edge (a pin header)

    /// A connector over the board edge (with edgeSide): its opening (EDGE_LEFT .. EDGE_BOTTOM at
    /// rotation 0) faces that edge and the board edge runs edgeLine from the anchor that way;
    /// what is beyond it hangs over. The rest keeps edge from the other sides as usual.
    bool  overhang = false;
    int   mouth = -1;
    int   edgeLine = 0;       ///< nm
    std::vector<VECTOR2I> flipOutline, flipCopper, flipPadOffset;
    std::vector<BOX2I>    flipPadBox;
};

enum { EDGE_LEFT = 0, EDGE_RIGHT, EDGE_TOP, EDGE_BOTTOM, EDGE_ANY };

/// Parts kept within maxDist of each other; soft, reported when broken. Measured between the
/// centres of the parts' pads, or (beta.25) to a pin: where a part has pins given, from the
/// nearest of them to the other's pad on the same net. With pins, only pairs with a pin count
/// (C1, C2 and U1.5: each capacitor to the pin, not to each other).
struct NEAR_RULE
{
    std::vector<int> parts;     ///< indices into the parts
    std::vector<std::vector<int>> pins;   ///< per part its pads given ({} = the part); empty: no pins at all
    int              maxDist = 0;
    std::vector<std::string> names;   ///< per part as given: "Y1", "U1.17"
    std::string      label;     ///< "Y1 U1"
};


/// Shared with a placement running on another thread: progress out, cancel in.
struct PROGRESS
{
    std::atomic<bool> cancel{ false };   ///< stop now; the result is then not to be used
    std::atomic<int>  placed{ 0 };       ///< parts given a legal spot (the furthest start)
    std::atomic<int>  passes{ 0 };       ///< improving passes finished (the furthest start)
    std::atomic<bool> improving{ false };
};


struct OPTIONS
{
    int  spacing = 250000;     ///< courtyard to courtyard, nm
    int  edge = 500000;        ///< courtyard to board edge, nm
    int  holeClearance = 250000;  ///< pads to the holes of through-hole parts (either side), nm
    int  grid = 250000;        ///< placement grid, nm
    bool rotate = true;
    int  refinePasses = 6;
    int  starts = 8;           ///< independent starts (run in parallel), the best kept
    int  groups = 0;           ///< PART::group runs 0 .. groups-1
    double groupWeight = 3.0;  ///< pull to the block's centre (0 = blocks ignored)
    /// nm of wire length one crossing of the straight connections costs, 0 = not looked at.
    /// Measured with autoplace_bench.py --route on four demo boards: 2 mm helps too, a bit less
    double crossWeight = 6000000;
    int  seed = 0;             ///< another set of starts (benchmarks: spread of the results)

    /// Areas no pad may touch: copper graphics and text on the board, tracks, vias, footprint
    /// keep-outs (already grown by the clearance they need). Silk may go over them.
    std::vector<BOX2I> obstacles;
    /// Per obstacle (or empty: all sides): OBST_FRONT | OBST_BACK | OBST_INNER. SMD pads meet
    /// their own side's only, through-hole pads every layer.
    std::vector<int>   obstacleLayers;

    /// Extra room a pad keeps from track / via obstacles (OBST_PADS), nm: one track and its
    /// clearance, so a part does not land in a channel it can sit in but not be wired from
    int trackRoom = 0;
    /// Per obstacle (or empty): the net index of a track / via, -1 none. A pad of that net keeps
    /// only the clearance from it, not trackRoom (its own track is where its wire goes)
    std::vector<int> obstacleNet;

    /// Decoupling caps (two pads, one on ground, tied to an IC pin) may go to the back too,
    /// under the pin (when they have canFlip shapes)
    bool backSatellites = false;
    int  backPenalty = 500000;     ///< nm of distance a spot on the back must win by

    bool measureOnly = false;      ///< place nothing: the "before" values only

    /// Seconds for improving (refine) after every part has its legal spot, 0 = no limit. The
    /// placement stays legal when it runs out; only the wire length is less good.
    double timeLimit = 0;

    PROGRESS* progress = nullptr;  ///< optional

    /// Every movable part already on the board without overlaps, and no agent rules: keep that
    /// placement when the new one is not better (more parts left out, or longer wire length).
    bool keepBetterStart = false;
    bool startOverlaps = false;    ///< the movable parts' courtyards overlap where they are now

    std::vector<NEAR_RULE> nearRules;

    /// Per net: ground by its name (empty or none: the largest net is taken for it)
    std::vector<char> ground;
};

enum { OBST_FRONT = 1, OBST_BACK = 2, OBST_INNER = 4,
       OBST_PADS = 8,     ///< only the pads must clear it (tracks may run between a part's pins)
       OBST_BODY = 16,    ///< no courtyard in it at all (an area the agent keeps free)
       OBST_AREA = 32 };  ///< the board's own keep-out (what to call it, no other rule)


struct RESULT
{
    double                   hpwlBefore = 0;   ///< mm, nets with movable parts, before (only parts inside)
    double                   hpwlAfter = 0;    ///< mm
    std::vector<std::string> unplaced;          ///< no room left
    std::vector<std::string> blocked;           ///< of them, what the search for a spot mostly ran into
    int                      moved = 0;
    int                      mixed = 0;         ///< placed parts in a block whose nearest neighbour is in another
    int                      mixedBefore = 0;   ///< the same before (parts on the board)
    int                      onBack = 0;        ///< placed parts on the back side (movable ones)
    int                      flipped = 0;       ///< of them, moved there from the front (or back to front)
    int                      satellites = 0;    ///< small passives tied to an IC pin (decaps, pull-ups), placed
    double                   satBefore = 0;     ///< their mean distance to the pin, mm, before (on the board)
    double                   satAfter = 0;      ///< mm
    std::vector<std::string> violations;        ///< rules not met: "Y1 U1: 7.2 mm apart (max 5)", and why

    /// Each decoupling capacitor and the IC pad it was placed for
    struct DECAP
    {
        int    cap = -1, ic = -1, pad = -1;
        double dist = 0;       ///< mm, pad to pad
        bool   typed = false;  ///< the IC's pad is a power pin by its symbol (else: by its net only)
    };

    std::vector<DECAP>       decaps;            ///< worst first
    double                   scoreBefore = 0;   ///< what the starts are compared by: wire length and
    double                   score = 0;         ///< the decoupling distances (mm)
    int                      refinePasses = 0;  ///< improving passes run (the last one may be cut short)
    bool                     timedOut = false;  ///< stopped improving at OPTIONS::timeLimit
    bool                     cancelled = false; ///< PROGRESS::cancel: the positions are not usable
    bool                     startUsable = false; ///< every movable part on the board, no overlaps, no rules
    bool                     keptStart = false;   ///< OPTIONS::keepBetterStart: the start won, parts unchanged
};

/**
 * Place the movable parts of @a aParts (positions and rotations updated in place).
 * @param aNetCount  nets are 0 .. aNetCount-1
 * @param aOutline   the board outline (Edge.Cuts polygons)
 */
RESULT Place( std::vector<PART>& aParts, int aNetCount, const SHAPE_POLY_SET& aOutline, const OPTIONS& aOptions );

/// The side (EDGE_*) a part's opening faces in rotation aRot (quarter turns); -1: none.
int MouthAt( int aMouth, int aRot );

/// Total half-perimeter wire length, mm, over nets with at least two pads (all nets).
double Hpwl( const std::vector<PART>& aParts, int aNetCount );

} // namespace kicadd::autoplace
