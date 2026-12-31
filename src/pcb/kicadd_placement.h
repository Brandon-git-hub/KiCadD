/*
 * KiCadD: where the parts are, kept under a name and measured (beta.30, tool "placement").
 *
 * A placement is each footprint's place, orientation and side, by UUID. Measure() says what a
 * placement comes to on the board as it is now (its nets, its outline), whether the parts are
 * there or not: what is not where the board has it is put there on a copy.
 *
 * This file is part of KiCadD and is licensed GPL-3.0-or-later, like KiCad.
 */

#pragma once

#include <map>
#include <string>
#include <vector>

#include <geometry/eda_angle.h>
#include <kiid.h>
#include <math/vector2d.h>

class BOARD;
class FOOTPRINT;

namespace kicadd::placement
{

struct POSE
{
    VECTOR2I    pos;
    EDA_ANGLE   orient;
    bool        back = false;
    std::string ref;            ///< as it was called then (for a part that is gone)

    bool At( const FOOTPRINT& aFp ) const;
};

using POSES = std::map<KIID, POSE>;

struct SAVED
{
    std::string name;
    POSES       poses;
};

/// Every footprint of the board
POSES Take( const BOARD& aBoard );

/// The part there: the side first, then the orientation, then the place
void Put( FOOTPRINT& aFp, const POSE& aPose );

struct NUMBERS
{
    int    parts = 0;           ///< on the board (a part with all its pads outside the outline: off)
    int    off = 0;
    double wire = 0;            ///< mm, half-perimeter over every net, as auto_place counts it
    int    crossings = 0;       ///< of the straight connections; nets with a pour, ground and big nets left out
    int    overlaps = 0;        ///< pairs of courtyards of one side over each other
    std::vector<std::string> overlapping;    ///< "C3 x U1", the first few
};

/// aPoses: null = the board as it is; a part it does not have stays where the board has it
NUMBERS Measure( const BOARD& aBoard, const POSES* aPoses = nullptr );

} // namespace kicadd::placement
