/*
 * KiCadD: silkscreen tidying — references (and values) moved off pads, off each other and onto
 * the board, next to their part.
 *
 * This file is part of KiCadD and is licensed GPL-3.0-or-later, like KiCad.
 */

#pragma once

#include <kicadd/board.pb.h>

#include <geometry/eda_angle.h>
#include <math/vector2d.h>

#include <string>
#include <vector>

class BOARD;
class FOOTPRINT;
class PCB_FIELD;

namespace kicadd
{

struct SILK_MOVE
{
    FOOTPRINT*  fp;
    PCB_FIELD*  field;
    VECTOR2I    pos;
    EDA_ANGLE   angle;
    std::string text;   // "R5 reference (88.9, 112.3) -> (88.9, 109.9), above"
    bool        hide = false;   // hide_stuck: hidden where it is (no free spot)
};

struct SILK_PLAN
{
    std::vector<SILK_MOVE>   moves;
    std::vector<std::string> stuck;   // no free place found
    std::vector<std::string> hidden;  // hide_stuck: hidden instead
    int                      checked = 0;
    int                      problemsBefore = 0;
    int                      problemsAfter = 0;   // as planned
    int                      nearerBefore = 0;    // texts nearer another part's courtyard than their own
    int                      nearerAfter = 0;     // as planned
    std::vector<std::string> nearer;              // those, as planned: "C3 reference: 0.2 mm from C4, 0.6 mm from its own"
    int                      farBefore = 0;       // texts with a gap to their part over far_heights text heights
    int                      farAfter = 0;
    std::vector<std::string> tooFar;              // those, as planned: "C3 reference: 4.1 mm from its part"
    std::vector<std::string> onOutlines;          // texts over another part's silkscreen, as planned: allowed, said
};

/// Where the texts @a aReq asks about should go. Nothing is changed.
SILK_PLAN PlanSilk( BOARD& aBoard, const kicadd::board::SilkTidy& aReq );

/// The texts @a aReq asks about that are over a pad, another text or part's outline, or off the board, as they are
std::vector<std::string> SilkProblems( BOARD& aBoard, const kicadd::board::SilkTidy& aReq );

} // namespace kicadd
