/*
 * KiCadD: parts search by specification (LcscSearch). The index is a SQLite file built by
 * ci/build_parts_index.py from jlcparts' data and published by KiCadD's CI; it is downloaded to
 * the user cache on first use and refreshed when a week old.
 *
 * KICADD_PARTS_DB: use this index file as it is (no download). KICADD_PARTS_URL: where
 * parts.db.gz comes from (default the KiCadD release "parts-index").
 *
 * This file is part of KiCadD and is licensed GPL-3.0-or-later, like KiCad.
 */

#pragma once

#include <kicadd/board.pb.h>

#include <string>

namespace kicadd::lcsc
{

bool SearchParts( const kicadd::board::LcscSearch& aReq, kicadd::board::LcscSearchResponse& aOut, std::string& aError );

/// What the parts index on disk says of one part (never downloads): its JLC stock and class and
/// the index's date. false when there is no index or the part is not in it.
struct INDEX_ENTRY
{
    long long   stock = 0;
    std::string kind;   ///< "basic" / "preferred" / "extended"
    std::string date;   ///< the index's date
    std::string cls;    ///< its subcategory, or the class its description ends in ("" neither)
    std::string mfr, package, manufacturer, description;
    double      value = -1;   ///< of a resistor / capacitor, -1 when the index has none
    std::string unit;
};

bool IndexEntry( const std::string& aLcsc, INDEX_ENTRY& aOut );

/// "100nF" -> 1e-7 with unit "F"; "4k7" -> 4700 "Ω"; aUnit is the default when none is given.
bool ParseValue( const std::string& aText, double& aValue, std::string& aUnit );

} // namespace kicadd::lcsc

/**
 * pcbnew export KIFACE_KICADD_LCSC_SEARCH: SearchParts on serialized messages, for the API
 * server's own handler (KICADD_LCSC_RELAY), so a parts search needs no board open.
 * aRequest is a kicadd.board.LcscSearch, aResponse gets a kicadd.board.LcscSearchResponse.
 */
bool KicaddLcscSearchService( const std::string& aRequest, std::string& aResponse, std::string& aError );
