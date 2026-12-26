/*
 * KiCadD MCP - what the parts index's text says of an LED and of a resettable fuse, for simulate.
 *
 * The index has no parameters for either, only a description whose numbers are sorted as text and
 * carry no names ("100mW 120° 2.6V~3.1V 430mcd 525nm 5mA Discrete Diode ..."): each is told by its
 * unit and size, and what is not there is not guessed.
 *
 * This file is part of KiCadD and is licensed GPL-3.0-or-later, like KiCad.
 */

#ifndef KICADD_MCP_SIMDATA_H
#define KICADD_MCP_SIMDATA_H

#include <string>

namespace kicadd::mcp::simdata
{

struct LED
{
    double vf = 0;                 ///< V; the middle of a range; 0: not said, or not to be told which
    double vfLow = 0, vfHigh = 0;  ///< the range (0: one number)
    double current = 0;            ///< A: the one its Vf is taken at; 0: not said
    bool   tested = false;         ///< ... written with the Vf or as IF=, not only the one current there
};

/// The forward voltage is the one number (or range) of 0.9 to 4.2 V: 5 V is a reverse voltage, kV an
/// ESD rating, a two-colour part ("1.8V~2.4V、2.6V~3.2V") has none of its own.
LED ReadLed( const std::string& aDescription );

struct PTC
{
    double r = 0;       ///< Ω: the higher of two (usually R1max, after a trip and reflow); 0: not said
    double rLow = 0;    ///< the lower of two (usually Rmin); 0: one number
    double hold = 0;    ///< A: the lowest current (hold, trip and the fault current it stands); 0: not said
};

PTC ReadPtc( const std::string& aDescription );

/// By the index's category, else the class its description ends with ("" for either)
bool IsLed( const std::string& aSubcategory, const std::string& aDescribed );
bool IsPtc( const std::string& aSubcategory, const std::string& aDescribed );

} // namespace kicadd::mcp::simdata

#endif
