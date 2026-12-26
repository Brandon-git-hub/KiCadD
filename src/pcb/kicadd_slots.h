/*
 * KiCadD: slots in the planes made by holes in a row (the board audit's "plane_slot"). Each via or
 * pad of another net has its clearance hole in a plane; where they stand close these run together
 * and the plane has a slot the return current goes round. Pure geometry on the fills as they are.
 *
 * Two holes are joined when no copper of the plane net lies on the line between them, and the net's
 * copper is on both sides of that line (a row along the plane's edge is the edge, not a slot; past
 * another net's pour it is a split, the "plane" check's). What is joined is one slot: its length
 * (end to end, the clearance holes included), width, holes and nets, the layers it is on, whether it
 * is in a BGA's field (often no way round), and the signal tracks that cross it on the layers that
 * have this plane as their reference.
 *
 * Made for an agent, like kicadd_refplane: without limits a header with the longest (plane_limit:
 * rows), no verdicts; with plane_slot {plane net glob: mm} the longer ones as warnings.
 *
 * This file is part of KiCadD and is licensed GPL-3.0-or-later, like KiCad.
 */

#pragma once

#include <map>
#include <vector>

#include <kicadd/board.pb.h>

#include "pcb/kicadd_fills.h"

class BOARD;

namespace kicadd
{

/// The slots into @a aOut. @a aFills: each copper layer's fills; @a aPlanes: the plane layers of each
/// copper layer (a signal layer's reference planes), as CheckReferencePlanes has them.
void CheckPlaneSlots( const BOARD& aBoard, const kicadd::board::BoardAudit& aReq, const std::map<int, fills::LAYER_FILLS>& aFills,
                      const std::map<int, std::vector<int>>& aPlanes, kicadd::board::BoardAuditResponse& aOut );

} // namespace kicadd
