/*
 * KiCadD: TVS / ESD parts by the series their part number starts with, for texts that say neither
 * ("SM712", "P6KE36CA"): the schematic audit's connector check and the board's branch checks. The
 * series are the ones the parts index files under "ESD And Surge Protection (TVS/ESD)" and next to
 * nothing else; an index at hand answers better (its class of the very part).
 *
 * This file is part of KiCadD and is licensed GPL-3.0-or-later, like KiCad.
 */

#pragma once

#include <regex>
#include <string>

namespace kicadd
{

/// aText (any case) has a word starting with such a series
inline bool ProtectionSeries( const std::string& aText )
{
    static const std::regex series( "(^|[^A-Za-z0-9.])("
                                    "P?SM712|SM0[35](?![0-9B(])|SM24CAN|SM6T[0-9]|SM15T[0-9]|"     // (SM05B is a JST header)
                                    "SZ?P[46]SM[AB]|P[46]SM[AB]|SZ?P[46]KE|P[46]KE|(SZ)?1\\.5(KE|SMC)|"
                                    "([0-9]+(\\.[0-9])?)?SM[DL]J[0-9]|SMC30J|"         // 400 W - 5 kW
                                    "CDSO[DT][0-9]|(SZ)?NUP[0-9]|GBLC[0-9]|UCLAMP|SLVU[0-9]|PSM[0-9])",
                                    std::regex::icase );
    return std::regex_search( aText, series );
}

} // namespace kicadd
