/*
 * KiCadD MCP - bipolar transistors for simulate: what the parts index's text says of one, and the
 * Gummel-Poon parameters made from it.
 *
 * The index has no parameters for transistors, only a description whose numbers are sorted as text
 * and carry no names ("1 NPN 100 100nA 200mA 200mW 300MHz 300mV 40V 6V NPN SOT-23 Bipolar (BJT)"):
 * each is told by its unit and size.
 *
 * This file is part of KiCadD and is licensed GPL-3.0-or-later, like KiCad.
 */

#ifndef KICADD_MCP_BJT_H
#define KICADD_MCP_BJT_H

#include <string>

namespace kicadd::mcp::bjt
{

/// where the hFE comes from (the first that there is)
enum class HFE
{
    NONE,
    GIVEN,    ///< models.hfe
    TESTED,   ///< the description's, with its Ic (and Vce)
    RANGE,    ///< the part number's or the description's "RANGE:100-300"
    LIST,     ///< several numbers in the description (grades, a minimum and a maximum)
    NUMBER    ///< one number, minimum or typical or maximum: not said which
};

struct DATA
{
    int    npn = 0, pnp = 0;   ///< how many of each
    bool   conflict = false;   ///< it says NPN and PNP of the same single transistor
    bool   digital = false;    ///< built-in resistors ("Pre-Biased", kΩ)
    bool   darlington = false; ///< by its word, or an hFE of 1000 up with a Darlington's Vce(sat)
    double ic = 0;             ///< A, rated
    double vceo = 0;           ///< V
    double vceSat = 0;         ///< V; at satIc / satIb when they are said
    double satIc = 0, satIb = 0;
    double ft = 0;             ///< Hz
    HFE    hfeFrom = HFE::NONE;
    double hfe = 0, hfeLow = 0, hfeHigh = 0;
    double hfeIc = 0, hfeVce = 0;   ///< its test point (TESTED)
};

/// Read a transistor's part number and description.
DATA Read( const std::string& aMfr, const std::string& aDescription );

/// ngspice's Gummel-Poon parameters, and the test points they were taken at
struct MODEL
{
    double is = 0, bf = 0, br = 0, vaf = 0, ikf = 0, rc = 0, tf = 0, cje = 0, cjc = 0;
    double hfeAt = 0;   ///< the collector current the hFE is taken at
    double satAt = 0;   ///< ... and the Vce(sat)
};

/// The model of aData at an hFE of aHfe (its test point as in aData, else at Ic / 20). aIs: 0, or
/// the saturation current given; aVaf the Early voltage.
MODEL Model( const DATA& aData, double aHfe, double aIs, double aVaf );

} // namespace kicadd::mcp::bjt

#endif
