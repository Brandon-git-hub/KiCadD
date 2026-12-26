/*
 * KiCadD MCP - the analog switches whose control logic is the same whoever makes them (4066, 1G66 /
 * 2G66, 3157, 4051 / 4052 / 4053): which pins each control pin connects, for simulate.
 *
 * The family is told by the part number, the pins by their names, against the names of the
 * datasheets read for this (aswitch.cpp lists them). A pin whose name is not one of those means no
 * mapping: nothing is taken from pin numbers or guessed.
 *
 * This file is part of KiCadD and is licensed GPL-3.0-or-later, like KiCad.
 */

#ifndef KICADD_MCP_ASWITCH_H
#define KICADD_MCP_ASWITCH_H

#include <string>
#include <utility>
#include <vector>

namespace kicadd::mcp::aswitch
{

/// "SN74LVC1G3157DBVR" -> "3157"; "" none of the families
std::string Family( const std::string& aPartNumber );

struct CHANNEL
{
    int                               a = -1, b = -1;   ///< the pins it connects (into the names)
    std::vector<std::pair<int, bool>> when;             ///< closed when each of these is high (true) / low
};

/// aNames: every pin's name, as in the symbol; empty: they are not those of the family
std::vector<CHANNEL> Map( const std::string& aFamily, const std::vector<std::string>& aNames );

} // namespace kicadd::mcp::aswitch

#endif
