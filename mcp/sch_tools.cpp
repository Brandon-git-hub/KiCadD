/*
 * KiCadD MCP - M5a schematic tools (proto/kicadd/schematic.proto).
 *
 * Text answers like the board tools: one line per part / net, mm, "REF.PIN" pin names.
 *
 * This file is part of KiCadD and is licensed GPL-3.0-or-later, like KiCad.
 */

#include "tools.h"
#include "ipc_client.h"
#include "sim.h"
#include "drc.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <regex>
#include <tuple>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cctype>
#include <map>
#include <set>
#include <climits>
#include <thread>
#include <vector>

#include <kicadd/schematic.pb.h>
#include <kicadd/board.pb.h>

using json = nlohmann::json;
namespace ks = kicadd::schematic;
namespace kb = kicadd::board;

namespace kicadd::mcp
{

/// tools.cpp: a local DRC answer as text ("drc: clean" / the violations)
std::string RenderDrc( const google::protobuf::RepeatedPtrField<kb::DrcViolation>& aDrc, bool aDetail );

namespace
{

TOOL_RESULT fail( const std::string& aMsg ) { return { aMsg, true }; }

std::string num( double aMm )
{
    char buf[32];
    std::snprintf( buf, sizeof( buf ), "%.2f", aMm );
    std::string s = buf;

    while( s.size() > 1 && s.back() == '0' )
        s.pop_back();

    if( s.back() == '.' )
        s.pop_back();

    return s == "-0" ? "0" : s;
}

/// a text for a list: past 60 bytes cut with "...", never inside a UTF-8 character ("10KΩ")
std::string shortText( const std::string& aText )
{
    if( aText.size() <= 60 )
        return aText;

    size_t cut = 57;

    while( cut > 0 && ( (unsigned char) aText[cut] & 0xC0 ) == 0x80 )
        cut--;

    return aText.substr( 0, cut ) + "...";
}

std::string str( const json& a, const char* k )
{
    auto it = a.find( k );
    return it != a.end() && it->is_string() ? it->get<std::string>() : std::string();
}

/// "U1 STM32F103C8T6 LCSC:STM32F103C8T6 [LCSC:LQFP-48...] @50.8,63.5 r90 (C8734)"
std::string symbolLine( const ks::SchSymbol& s )
{
    std::string t = s.ref() + " " + s.value() + " " + s.lib_id();

    if( !s.footprint().empty() )
        t += " [" + s.footprint() + "]";

    t += " @" + num( s.x() ) + "," + num( s.y() );

    if( s.rotation() )
        t += " r" + std::to_string( s.rotation() );

    if( s.units() > 1 )
        t += " unit " + std::to_string( s.unit() ) + "/" + std::to_string( s.units() );

    if( !s.lcsc().empty() )
        t += " (" + s.lcsc() + ")";

    if( !s.sheet().empty() && s.sheet() != "/" )
        t += " on " + s.sheet();

    for( const std::string& attr : s.attributes() )
        t += " " + attr;

    if( !s.fields().empty() )
    {
        // sorted: the map's order is not stable
        std::map<std::string, std::string> fields( s.fields().begin(), s.fields().end() );
        t += "\n  fields:";

        for( const auto& [k, v] : fields )
        {
            t += " " + k + "=" + shortText( v ) + ";";
        }

        t.pop_back();
    }

    return t;
}

/// "SHEET Power /Power/ (Power.kicad_sch) on / @x,y 50.8x25.4, 3 parts, pins: VOUT output right -> +5V"
std::string sheetLine( const ks::SchSheet& s )
{
    std::string t = "SHEET " + s.name() + " " + s.path() + " (" + s.file() + ") on " + s.parent() + " @"
                    + num( s.x() ) + "," + num( s.y() ) + " " + num( s.width() ) + "x" + num( s.height() ) + ", "
                    + std::to_string( s.parts() ) + " part(s)";

    for( const ks::SchSheetPin& p : s.pins() )
        t += "\n  pin " + p.name() + " " + p.direction() + " " + p.side() + " @" + num( p.x() ) + "," + num( p.y() )
             + ( p.net().empty() ? " (not connected on " + s.parent() + ")" : " -> " + p.net() );

    return t;
}

/// "  1 VBAT power_in left @x,y -> +3V3"
std::string pinLines( const ks::SchSymbol& s )
{
    std::string t;

    for( const ks::SchPin& p : s.pins() )
    {
        t += "\n  " + p.number();

        if( !p.name().empty() && p.name() != p.number() && p.name() != "~" )
            t += " " + p.name();

        if( !p.polarity().empty() )
            t += " (" + p.polarity() + ")";

        t += " " + p.type() + " " + p.side() + " @" + num( p.x() ) + "," + num( p.y() );
        t += !p.net().empty() ? " -> " + p.net() : p.no_connect() ? std::string( " NC" ) : std::string( " (unconnected)" );
    }

    return t;
}

TOOL_RESULT connectResult( const ks::SchConnectResponse& r, const std::string& aWhat )
{
    std::string t = std::to_string( r.done() ) + " " + aWhat;

    for( const std::string& e : r.errors() )
        t += "\n  error: " + e;

    for( const std::string& w : r.warnings() )
        t += "\n  warning: " + w;

    for( const std::string& n : r.notes() )
        t += "\n  " + n;

    return { t, r.done() == 0 && r.errors_size() > 0 };
}

/// "R1.2" -> ("R1", "2")
bool splitPin( const std::string& aText, ks::SchPinNet& aOut )
{
    size_t dot = aText.find( '.' );

    if( dot == std::string::npos || dot == 0 || dot + 1 >= aText.size() )
        return false;

    aOut.set_ref( aText.substr( 0, dot ) );
    aOut.set_pin( aText.substr( dot + 1 ) );
    return true;
}

std::string lowerOf( std::string s )
{
    for( char& c : s )
        c = (char) std::tolower( static_cast<unsigned char>( c ) );

    return s;
}

/// The chip size in a footprint name: "Resistor_SMD:R_0603_1608Metric" -> "0603"
std::string chipSize( const std::string& aFootprint )
{
    std::string name = aFootprint.substr( aFootprint.find( ':' ) + 1 );

    for( const char* size : { "01005", "0201", "0402", "0603", "0805", "1206", "1210", "1812", "2010", "2512" } )
    {
        size_t at = 0;

        while( ( at = name.find( size, at ) ) != std::string::npos )
        {
            size_t end = at + std::strlen( size );
            bool   before = at == 0 || !std::isalnum( static_cast<unsigned char>( name[at - 1] ) );
            bool   after = end == name.size() || !std::isalnum( static_cast<unsigned char>( name[end] ) );

            // the LCSC library's names: letters right before it ("R0603", "C0805", "LED0603-RD"), a
            // letter after it but no more digits and not "Metric" (0603Metric is 0201)
            size_t word = at;

            while( word > 0 && std::isalpha( static_cast<unsigned char>( name[word - 1] ) ) )
                word--;

            bool letters = word < at && ( word == 0 || !std::isalnum( static_cast<unsigned char>( name[word - 1] ) ) );

            if( letters && !after )
                after = !std::isdigit( static_cast<unsigned char>( name[end] ) ) && name.compare( end, 6, "Metric" ) != 0;

            // "R_0603_1608Metric", "LED_0805", "C_0402", "R0603"; not "1608Metric"
            if( ( before || letters ) && after )
                return size;

            at = end;
        }
    }

    // metric names ("R_1005_C", "1608_C", "C_2012Metric"): the codes no imperial size uses; a
    // bare "0603" is imperial, metric 0603 (0201) only spelled "0603Metric"
    static const std::pair<const char*, const char*> metric[] = {
        { "1005", "0402" }, { "1608", "0603" }, { "2012", "0805" }, { "3216", "1206" }, { "3225", "1210" },
        { "4532", "1812" }, { "5025", "2010" }, { "6332", "2512" }, { "0603Metric", "0201" }, { "0402Metric", "01005" }
    };

    for( const auto& [code, size] : metric )
    {
        size_t at = 0;

        while( ( at = name.find( code, at ) ) != std::string::npos )
        {
            size_t end = at + std::strlen( code );
            bool   before = at == 0 || !std::isalnum( static_cast<unsigned char>( name[at - 1] ) );
            bool   after = end == name.size() || !std::isalnum( static_cast<unsigned char>( name[end] ) )
                         || name.compare( end, 6, "Metric" ) == 0;

            if( before && after )
                return size;

            at = end;
        }
    }

    // EasyEDA's body sizes in mm ("LED-SMD_L1.6-W0.8-R-RD", "CAP-SMD_L3.2-W1.6"): the chip size
    // within 0.15 mm
    static const std::regex lw( R"((?:^|[^A-Za-z])L(\d+(?:\.\d+)?)-W(\d+(?:\.\d+)?)(?![\d.]))" );
    std::smatch             m;

    if( std::regex_search( name, m, lw ) )
    {
        static const std::tuple<double, double, const char*> chips[] = {
            { 0.4, 0.2, "01005" }, { 0.6, 0.3, "0201" }, { 1.0, 0.5, "0402" }, { 1.6, 0.8, "0603" }, { 2.0, 1.25, "0805" },
            { 3.2, 1.6, "1206" },  { 3.2, 2.5, "1210" }, { 4.5, 3.2, "1812" }, { 5.0, 2.5, "2010" }, { 6.4, 3.2, "2512" }
        };
        const double l = std::stod( m[1].str() ), w = std::stod( m[2].str() );

        for( const auto& [cl, cw, size] : chips )
        {
            if( std::fabs( l - cl ) <= 0.15 && std::fabs( w - cw ) <= 0.15 )
                return size;
        }
    }

    return {};
}


/// A diode pin's side from its name: 'A' anode, 'K' cathode, 0 neither
char diodeSide( const std::string& aName )
{
    std::string n;

    for( char c : aName )
    {
        if( std::isalnum( static_cast<unsigned char>( c ) ) )
            n += (char) std::toupper( static_cast<unsigned char>( c ) );
    }

    if( n == "A" || n == "AN" || n == "ANODE" )
        return 'A';

    if( n == "K" || n == "KA" || n == "CATHODE" )
        return 'K';

    return 0;
}

/// A diode / LED whose new package (LCSC number and / or footprint) has pad numbers the other way
/// round from its symbol's A / K pins: the warning, "" when it matches or cannot be told. The
/// package's pads by name come from the LCSC part's own symbol (its footprint is LCSC:<package>)
/// or KiCad's convention for its LED_* / Diode_* libraries (pad 1 the cathode). aCache: per call.
std::string polarityWarning( IPC_CLIENT& aIpc, const ks::SchSymbol& aSym, const std::string& aLcsc,
                             const std::string& aFootprint,
                             std::map<std::string, kb::FetchLcscResponse>& aCache )
{
    std::map<std::string, char> sym;
    bool                        named = false;

    for( const ks::SchPin& p : aSym.pins() )
    {
        sym[p.number()] = diodeSide( p.name() );
        named |= sym[p.number()] != 0;
    }

    // "A" with "C": C is the cathode there
    if( !named )
    {
        std::set<std::string> names;

        for( const ks::SchPin& p : aSym.pins() )
            names.insert( p.name() );

        if( aSym.pins_size() == 2 && names == std::set<std::string>{ "A", "C" } )
        {
            for( const ks::SchPin& p : aSym.pins() )
                sym[p.number()] = p.name() == "A" ? 'A' : 'K';

            named = true;
        }
    }

    if( !named || aFootprint.empty() )
        return "";

    const std::string lib = aFootprint.substr( 0, aFootprint.find( ':' ) );
    const std::string fp = aFootprint.substr( aFootprint.find( ':' ) + 1 );
    std::map<std::string, char> pads;
    std::string                 source;

    if( lib == "LCSC" && !aLcsc.empty() )
    {
        auto it = aCache.find( aLcsc );

        if( it == aCache.end() )
        {
            kb::FetchLcsc         q;
            kb::FetchLcscResponse r;
            std::string           err;
            q.set_lcsc( aLcsc );
            q.set_no_model( true );

            if( !aIpc.Call( q, r, err ) )
                r.Clear();

            it = aCache.emplace( aLcsc, r ).first;
        }

        // the LCSC number's own footprint only: another package's pads say nothing of this one
        if( it->second.package() != fp )
            return "";

        for( const auto& [number, name] : it->second.symbol().pin_names() )
            pads[number] = diodeSide( name );

        source = "on " + aLcsc + "'s own symbol";
    }
    else if( lib.rfind( "LED_", 0 ) == 0 || lib.rfind( "Diode_", 0 ) == 0 )
    {
        pads = { { "1", 'K' }, { "2", 'A' } };
        source = "by KiCad's " + lib + " convention";
    }

    std::string wrong;

    for( const auto& [number, side] : sym )
    {
        auto it = pads.find( number );

        if( side && it != pads.end() && it->second && it->second != side )
        {
            wrong += ( wrong.empty() ? "" : ", " ) + std::string( "pin " ) + number + " is " + side
                     + " on the symbol but pad " + number + " is " + it->second;
        }
    }

    if( wrong.empty() )
        return "";

    return aSym.ref() + ": polarity reversed: " + wrong + " (" + aFootprint + ", " + source
           + "); it would be fitted backwards. Use the part's own symbol (sch_add_part lcsc=" + ( aLcsc.empty() ? "..." : aLcsc )
           + " in its place) or a footprint whose pads match";
}


/// lcsc_match: parts without an LCSC number, grouped by value + footprint, matched in the parts
/// index (resistors, capacitors, inductors, ferrite beads, LEDs in chip packages)
// A part's fields that still describe the part it was (LCSC aOld) once its LCSC number is aNew
// ("" when cleared), into aOut: Supplier Part -> aNew, Manufacturer Part -> aMfr (cleared when
// that is not known), a Description / Datasheet naming the old number -> aDescription / cleared.
// aKeep: names set in the same edit, left alone. Returns how many were rewritten.
int rewriteOldPart( const std::map<std::string, std::string>& aFields, const std::string& aOld,
                    const std::string& aNew, const std::string& aMfr, const std::string& aDescription,
                    google::protobuf::Map<std::string, std::string>& aOut, const std::set<std::string>& aKeep = {} )
{
    int n = 0;

    for( const auto& [name, value] : aFields )
    {
        if( aKeep.count( name ) )
            continue;

        const std::string low = lowerOf( name );
        const bool        moved = !aOld.empty() && aOld != aNew;
        std::string       next;
        bool              touch = false;

        if( low == "supplier part" || low == "lcsc part" || low == "lcsc part #" || low == "jlcpcb part" )
        {
            next = aNew;
            touch = value != next;
        }
        else if( low == "manufacturer part" || low == "mpn" || low == "mfr part" )
        {
            next = aMfr;
            touch = value != next && ( !aMfr.empty() || moved );
        }
        else if( moved && value.find( aOld ) != std::string::npos )
        {
            // a description or datasheet naming the old number: the new part's, or none
            next = low == "description" ? aDescription : std::string();
            touch = true;
        }

        if( touch )
        {
            aOut[name] = next;
            n++;
        }
    }

    return n;
}


TOOL_RESULT lcscMatch( IPC_CLIENT& aIpc, const json& aArgs )
{
    ks::GetSchSummary sreq;
    sreq.set_with_pins( true );     // the attributes come with the pins
    ks::SchSummary    sum;
    std::string       err;

    if( !aIpc.Call( sreq, sum, err ) )
        return fail( err );

    const bool apply = aArgs.value( "apply", false );
    const bool replace = aArgs.value( "replace", false );
    const bool live = aArgs.value( "live", true );
    const bool basicOnly = aArgs.value( "basic_only", false );

    std::set<std::string> only;

    for( const json& r : aArgs.value( "refs", json::array() ) )
    {
        if( r.is_string() )
            only.insert( r.get<std::string>() );
    }

    std::map<std::string, std::string> pick;   // ref -> LCSC number for its group

    if( aArgs.contains( "pick" ) && aArgs["pick"].is_object() )
    {
        for( const auto& [ref, v] : aArgs["pick"].items() )
        {
            if( v.is_string() )
                pick[ref] = v.get<std::string>();
        }
    }

    struct GROUP
    {
        std::string              value, footprint;
        std::vector<std::string> refs;
        std::string              lcsc, line, why;   // the match, its description, or why none
        bool                     picked = false;
        std::string              mfr, description;  // of the match, for the part's other fields
    };

    // each part's fields now (the old part's Supplier / Manufacturer Part, Description, Datasheet
    // are rewritten with the new number)
    std::map<std::string, std::map<std::string, std::string>> fieldsOf;
    std::map<std::string, std::string>                        oldLcsc;

    std::map<std::pair<std::string, std::string>, GROUP> groups;
    std::set<std::string>                                seen;
    int                                                  have = 0, skipped = 0;

    for( const ks::SchSymbol& sym : sum.symbols() )
    {
        const std::string& ref = sym.ref();

        if( ref.empty() || ref[0] == '#' || ref.back() == '?' || !seen.insert( ref ).second )
            continue;

        if( !only.empty() && !only.count( ref ) )
            continue;

        bool out = false;

        for( const std::string& attr : sym.attributes() )
            out |= attr == "dnp" || attr == "exclude_from_bom" || attr == "exclude_from_board";

        if( out )
        {
            skipped++;
            continue;
        }

        if( !sym.lcsc().empty() && !replace && !pick.count( ref ) )
        {
            have++;
            continue;
        }

        fieldsOf[ref] = std::map<std::string, std::string>( sym.fields().begin(), sym.fields().end() );
        oldLcsc[ref] = sym.lcsc();

        GROUP& g = groups[{ sym.value(), sym.footprint() }];
        g.value = sym.value();
        g.footprint = sym.footprint();
        g.refs.push_back( ref );
    }

    for( const std::string& r : std::vector<std::string>( only.begin(), only.end() ) )
    {
        if( !seen.count( r ) )
            return fail( "not in the schematic: " + r );
    }

    int matched = 0;

    for( auto& [key, g] : groups )
    {
        std::sort( g.refs.begin(), g.refs.end(),
                   []( const std::string& a, const std::string& b )
                   {
                       size_t da = a.find_first_of( "0123456789" ), db = b.find_first_of( "0123456789" );
                       std::string pa = a.substr( 0, da ), pb = b.substr( 0, db );

                       if( pa != pb )
                           return pa < pb;

                       return std::atol( a.c_str() + std::min( da, a.size() ) )
                              < std::atol( b.c_str() + std::min( db, b.size() ) );
                   } );

        for( const std::string& r : g.refs )
        {
            auto it = pick.find( r );

            if( it != pick.end() )
            {
                g.lcsc = it->second;
                g.picked = true;
            }
        }

        if( g.picked )
        {
            // checked against the index: the number exists, its value and size are the group's
            kb::LcscSearch         one;
            kb::LcscSearchResponse lr;
            std::string            serr;
            one.add_lcsc( g.lcsc );
            one.set_live( -1 );

            if( !aIpc.Call( one, lr, serr ) || lr.hits_size() == 0 )
            {
                g.why = "pick " + g.lcsc + ": not in the parts index (" + ( serr.empty() ? "no such part in stock" : serr )
                        + "): lcsc_search for the number";
                g.lcsc.clear();
                continue;
            }

            const kb::LcscHit& h = lr.hits( 0 );
            std::string        mismatch;
            double             want = 0;
            std::string        first = g.value.substr( 0, g.value.find( ' ' ) );

            if( h.value() > 0 && sim::ParseSI( first, want ) && want > 0 && std::fabs( h.value() / want - 1 ) > 0.01 )
                mismatch = "its value is " + sim::FormatSI( h.value(), h.unit() ) + ", the parts' " + g.value;

            for( const char* size : { "0201", "0402", "0603", "0805", "1206", "1210", "2512" } )
            {
                const bool inFp = g.footprint.find( size ) != std::string::npos;
                const bool inHit = h.package().find( size ) != std::string::npos;

                if( inFp && !inHit && !h.package().empty() && std::isdigit( (unsigned char) h.package()[0] ) )
                    mismatch += std::string( mismatch.empty() ? "" : "; " ) + "its package is " + h.package() + ", the footprint " + size;
            }

            if( !mismatch.empty() )
            {
                g.why = "pick " + g.lcsc + " (" + h.mfr() + ") does not fit: " + mismatch + " (set the value / footprint, or pick another)";
                g.lcsc.clear();
                continue;
            }

            g.line = "your pick: " + std::string( h.basic() ? "BASIC" : h.preferred() ? "preferred" : "extended" ) + " " + h.mfr()
                     + "; " + ( h.description().size() > 90 ? h.description().substr( 0, 87 ) + "..." : h.description() );
            g.mfr = h.mfr();
            g.description = h.description();
            matched++;
            continue;
        }

        // what kind of part: the reference's letters, the footprint for LEDs
        std::string prefix;

        for( char c : g.refs[0] )
        {
            if( !std::isalpha( static_cast<unsigned char>( c ) ) )
                break;

            prefix += (char) std::toupper( static_cast<unsigned char>( c ) );
        }

        const std::string fpLow = lowerOf( g.footprint );
        const std::string valLow = lowerOf( g.value );
        std::string       category;

        if( prefix == "R" )
            category = "resistor";
        else if( prefix == "C" )
            category = "capacitor";
        else if( prefix == "L" )
            category = "inductor";
        else if( prefix == "FB" )
            category = "ferrite";
        else if( prefix == "LED" || ( prefix == "D" && ( fpLow.find( "led" ) != std::string::npos
                                                          || valLow.find( "led" ) != std::string::npos ) ) )
            category = "led";

        if( category.empty() )
        {
            g.why = "only resistors, capacitors, inductors, ferrite beads and LEDs are matched: lcsc_search, then "
                    "pick";
            continue;
        }

        if( g.footprint.empty() )
        {
            g.why = "no footprint: the package is not known (sch_set_fields Footprint first)";
            continue;
        }

        const std::string size = chipSize( g.footprint );

        if( size.empty() )
        {
            g.why = "not a chip package (0402, 0603, ...): lcsc_search package=..., then pick";
            continue;
        }

        kb::LcscSearch q;
        q.set_package( size );
        q.set_basic_only( basicOnly );
        q.set_limit( 10 );
        q.set_live( -1 );

        std::string colour;

        if( category == "led" )
        {
            for( const char* c : { "red", "green", "blue", "yellow", "white", "orange", "amber", "pink", "purple" } )
            {
                if( valLow.find( c ) != std::string::npos )
                    colour = c;
            }

            if( colour.empty() )
            {
                g.why = "the colour is not in the value (\"LED red\", \"green\"): set the value, or pick";
                continue;
            }

            q.set_category( "LED Indication" );
            q.set_keyword( colour );
        }
        else if( category == "ferrite" )
        {
            // "600R", "600R@100MHz", "600 ohm": the description says "600Ω@100MHz"
            std::string z;

            for( char c : g.value )
            {
                if( !std::isdigit( static_cast<unsigned char>( c ) ) && c != '.' )
                    break;

                z += c;
            }

            if( z.empty() )
            {
                g.why = "the impedance at 100 MHz is not in the value (\"600R\"): set the value, or pick";
                continue;
            }

            q.set_category( "Ferrite Beads" );
            q.set_keyword( z + "Ω@100MHz" );
        }
        else
        {
            // "100nF 50V X7R", "10k 1%", "4.7uF/25V"
            std::string v = g.value;

            for( char& c : v )
            {
                if( c == '/' || c == ',' )
                    c = ' ';
            }

            std::string tok, first;
            v += " ";

            for( char c : v )
            {
                if( c != ' ' )
                {
                    tok += c;
                    continue;
                }

                if( tok.empty() )
                    continue;

                std::string up = tok;
                std::transform( up.begin(), up.end(), up.begin(), ::toupper );

                if( first.empty() )
                    first = tok;
                else if( up.back() == 'V' && std::isdigit( static_cast<unsigned char>( up[0] ) ) )
                    q.set_voltage_min( std::atof( up.c_str() ) );
                else if( up.back() == '%' )
                    q.set_tolerance( std::atof( up.c_str() ) );
                else if( up == "X7R" || up == "X5R" || up == "C0G" || up == "NP0" || up == "X7S" || up == "Y5V" )
                    q.set_dielectric( up );

                tok.clear();
            }

            q.set_category( category );
            q.set_value( first );
        }

        kb::LcscSearchResponse r;
        std::string            serr;

        if( !aIpc.Call( q, r, serr ) )
        {
            g.why = serr;
            continue;
        }

        const kb::LcscHit* best = nullptr;

        for( const kb::LcscHit& h : r.hits() )
        {
            std::string d = lowerOf( h.description() );

            // a white LED with a yellow lens is not a yellow LED
            if( !colour.empty() && colour != "white" && d.find( "white" ) != std::string::npos )
                continue;

            best = &h;
            break;
        }

        if( !best )
        {
            g.why = "nothing in stock at JLCPCB for " + g.value + " " + size
                    + ( basicOnly ? " (basic only)" : "" ) + ": lcsc_search with fewer conditions, then pick";
            continue;
        }

        kb::LcscHit chosen = *best;

        // today's stock and assembly for the chosen one (one fetch); an empty shelf: the next two
        if( live )
        {
            const int at = (int) ( best - &r.hits( 0 ) );
            bool      ok = false;

            for( int width : { at + 1, at + 3 } )
            {
                kb::LcscSearch one = q;
                one.set_limit( width );
                one.set_live( width );
                kb::LcscSearchResponse lr;

                if( !aIpc.Call( one, lr, serr ) )
                    break;

                for( int k = width == at + 1 ? at : at + 1; k < lr.hits_size(); ++k )
                {
                    const kb::LcscHit& h = lr.hits( k );
                    std::string        d = lowerOf( h.description() );

                    if( !colour.empty() && colour != "white" && d.find( "white" ) != std::string::npos )
                        continue;

                    if( h.lcsc() == chosen.lcsc() )
                        chosen = h;      // with its live numbers, good or not

                    // JLCPCB assembles from its own stock: LCSC's retail stock may be 0 for a basic part
                    if( h.live_smt() )
                    {
                        chosen = h;
                        ok = true;
                        break;
                    }
                }

                if( ok || lr.hits_size() <= at + 1 )
                    break;
            }
        }

        g.lcsc = chosen.lcsc();
        g.mfr = chosen.mfr();
        g.description = chosen.description();
        g.line = std::string( chosen.basic() ? "BASIC" : chosen.preferred() ? "preferred" : "extended" ) + " "
                 + chosen.mfr() + "; JLCPCB assembly stock " + std::to_string( chosen.stock() ) + " (index "
                 + r.index_date() + ")";

        if( !chosen.live_class().empty() || chosen.live_stock() >= 0 )
            g.line += std::string( chosen.live_smt() ? ", JLCPCB assembles it now" : ", NOT assembled by JLCPCB now" )
                      + ", LCSC retail stock now " + std::to_string( std::max<int64_t>( 0, chosen.live_stock() ) );

        g.line += "; " + ( chosen.description().size() > 110 ? chosen.description().substr( 0, 107 ) + "..."
                                                              : chosen.description() );

        if( r.total() > 1 )
            g.line += "; first of " + std::to_string( r.total() ) + " matching parts";

        matched++;
    }

    for( const auto& [ref, num] : pick )
    {
        if( !seen.count( ref ) )
            return fail( "pick: not in the schematic: " + ref );
    }

    std::string t;

    if( groups.empty() )
    {
        t = "nothing to match: " + std::to_string( have ) + " part(s) have an LCSC number already";

        if( skipped )
            t += ", " + std::to_string( skipped ) + " not assembled (DNP / not in the BOM)";

        return TOOL_RESULT{ t + " (replace=true matches them again)", false };
    }

    t = std::to_string( groups.size() ) + " group(s) of parts without an LCSC number (same value and footprint): "
        + std::to_string( matched ) + " matched, " + std::to_string( groups.size() - matched ) + " not";

    if( have )
        t += "; " + std::to_string( have ) + " part(s) have one already";

    if( skipped )
        t += "; " + std::to_string( skipped ) + " not assembled (DNP / not in the BOM)";

    t += "\nfirst basic, then preferred, then the most in stock (jlcparts index; check the voltage and "
         "dielectric of the capacitors)";

    // in reference order: C1 C2 ... R1 R2 ... R10
    auto refKey = []( const std::string& aRef )
    {
        size_t d = aRef.find_first_of( "0123456789" );
        return std::make_pair( aRef.substr( 0, d ), d == std::string::npos ? 0L : std::atol( aRef.c_str() + d ) );
    };

    std::vector<const GROUP*> order;

    for( auto& [key, g] : groups )
        order.push_back( &g );

    std::sort( order.begin(), order.end(),
               [&]( const GROUP* a, const GROUP* b ) { return refKey( a->refs[0] ) < refKey( b->refs[0] ); } );

    ks::SchSetFields set;

    for( const GROUP* gp : order )
    {
        const GROUP& g = *gp;
        std::string  refs;

        for( size_t i = 0; i < g.refs.size(); ++i )
        {
            if( i == 8 )
            {
                refs += " +" + std::to_string( g.refs.size() - 8 );
                break;
            }

            refs += ( i ? " " : "" ) + g.refs[i];
        }

        std::string fp = g.footprint.substr( g.footprint.find( ':' ) + 1 );
        t += "\n" + refs + " (" + g.value + ", " + ( fp.empty() ? "no footprint" : fp ) + ")";

        if( g.lcsc.empty() )
        {
            t += ": not matched: " + g.why;
            continue;
        }

        t += " -> " + g.lcsc + " " + g.line;

        int rewritten = 0;

        for( const std::string& r : g.refs )
        {
            ks::SchFieldEdit* e = set.add_parts();
            e->set_ref( r );
            ( *e->mutable_fields() )["LCSC"] = g.lcsc;

            // the fields that still describe the part it was copied from (or the number it had)
            rewritten += rewriteOldPart( fieldsOf[r], oldLcsc[r], g.lcsc, g.mfr, g.description, *e->mutable_fields() );
        }

        if( rewritten )
            t += " (" + std::to_string( rewritten ) + " field(s) of the old part rewritten: Supplier / Manufacturer Part, "
                 "a Description or Datasheet naming the old number)";
    }

    if( !apply )
    {
        t += "\ndry run: apply=true writes these LCSC numbers (one undo {target: schematic}); pick {\"R1\": \"C25804\"} uses "
             "another part for R1's group (or one for a group not matched)";
        return TOOL_RESULT{ t, false };
    }

    if( set.parts().empty() )
        return TOOL_RESULT{ t + "\nnothing written", false };

    ks::SchConnectResponse r;

    if( !aIpc.Call( set, r, err ) )
        return fail( t + "\nwriting them failed: " + err );

    t += "\nLCSC number set on " + std::to_string( r.done() ) + " part(s) (undo {target: schematic} takes it back; sync_pcb "
         "carries it to the board)";

    for( const std::string& e : r.errors() )
        t += "\n  error: " + e;

    return TOOL_RESULT{ t, false };
}

} // namespace


void AddSchematicTools( std::vector<TOOL>& aTools, IPC_CLIENT& aIpc )
{

    aTools.push_back( { "sch_summary",
            "The open schematic: its hierarchical sheets (with their pins and the nets on them), its "
            "parts (ref, value, symbol, footprint, position, sheet), net count and unconnected pins. "
            "with_pins lists every pin with its net.", json::object(),
            [&aIpc]( const json& a )
            {
                ks::GetSchSummary req;
                req.set_with_pins( a.value( "with_pins", false ) );
                ks::SchSummary r;
                std::string    err;

                if( !aIpc.Call( req, r, err ) )
                    return fail( err );

                std::string t = r.file() + ": " + std::to_string( r.symbols_size() ) + " parts, "
                                + std::to_string( r.nets() ) + " nets, " + std::to_string( r.unconnected_pins() )
                                + " unconnected pins, " + std::to_string( r.sheets() ) + " sheet(s)";

                if( r.agent_paused() )
                    t += "\nnote: the user paused the agent's edits (Co-pilot panel): edits are refused until resumed; reads work";

                // a sheet file used more than once: its instances share the parts (references
                // per instance)
                std::map<std::string, std::vector<std::string>> instances;

                for( const ks::SchSheet& s : r.sheet_list() )
                    instances[s.file()].push_back( s.path() );

                for( auto& [file, paths] : instances )
                {
                    if( paths.size() < 2 )
                        continue;

                    std::sort( paths.begin(), paths.end() );
                    t += "\nfile " + file + ": " + std::to_string( paths.size() ) + " instances (";

                    for( size_t i = 0; i < paths.size(); ++i )
                        t += ( i ? " " : "" ) + paths[i];

                    t += "): parts, values and wiring shared, a reference per instance; an edit there changes all";
                }

                for( const ks::SchSheet& s : r.sheet_list() )
                    t += "\n" + sheetLine( s );

                for( const ks::SchSymbol& s : r.symbols() )
                    t += "\n" + symbolLine( s ) + ( req.with_pins() ? pinLines( s ) : "" );

                return TOOL_RESULT{ t, false };
            }, "", std::vector<params::PARAM>{
                              params::Boolean( "with_pins" ) }} );

    aTools.push_back( { "sch_add_part",
            "Place a symbol on the schematic: an LCSC part (lcsc \"C25804\": fetched from the "
            "JLCEDA/EasyEDA Official Library, symbol + footprint saved to the project's LCSC "
            "libraries; the usual way for a new part) or a symbol from the project's sym-lib-table "
            "(lib_id \"Library:Symbol\"; KiCadD ships no symbol libraries: power:* is generated, "
            "and a lib_id the schematic already uses is taken from its own copy when the library "
            "is not here; not found, the reply names what the schematic uses instead). ref \"R?\" "
            "or empty is numbered automatically; the ref of a multi-unit part already there (\"U1\") with "
            "the same lib_id adds another of its units (unit, default the first not placed; one placed "
            "already is refused, with the units placed). Without x/y it goes to the next free spot. Returns "
            "its pins (number, name, type, side) to connect with sch_connect. block names the "
            "functional block the part belongs to (\"LDO\", \"MCU\", \"USB\"): auto_place keeps "
            "each block's parts together on the board. On a sheet file used more than once (sheet: one "
            "instance's name or path) the part is in every instance: ref is the one there, the others "
            "are numbered (listed).", json::object(),
            [&aIpc]( const json& a )
            {
                ks::SchAddPart req;
                req.set_lib_id( str( a, "lib_id" ) );
                req.set_lcsc( str( a, "lcsc" ) );
                req.set_ref( str( a, "ref" ) );
                req.set_value( str( a, "value" ) );
                req.set_footprint( str( a, "footprint" ) );

                if( a.contains( "x" ) && a["x"].is_number() && a.contains( "y" ) && a["y"].is_number() )
                {
                    req.set_x( a["x"].get<double>() );
                    req.set_y( a["y"].get<double>() );
                }

                req.set_rotation( a.value( "rotation", 0 ) );
                req.set_unit( a.value( "unit", 0 ) );
                req.set_block( str( a, "block" ) );
                req.set_sheet( str( a, "sheet" ) );

                ks::SchPartResponse r;
                std::string         err;

                if( !aIpc.Call( req, r, err ) )
                    return fail( err );

                std::string t = "added " + symbolLine( r.symbol() ) + pinLines( r.symbol() );

                if( !r.note().empty() )
                    t += "\n  " + r.note();

                // a value given that is not the LCSC part's (a symbol copied from another value, or
                // lcsc= with another value): its LCSC / supplier fields describe the other part
                if( !r.symbol().lcsc().empty() && !str( a, "value" ).empty() )
                {
                    kb::LcscSearch         one;
                    kb::LcscSearchResponse lr;
                    std::string            serr;
                    one.add_lcsc( r.symbol().lcsc() );
                    one.set_live( -1 );
                    double            want = 0;
                    const std::string v = str( a, "value" );

                    if( aIpc.Call( one, lr, serr ) && lr.hits_size() && lr.hits( 0 ).value() > 0
                        && sim::ParseSI( v.substr( 0, v.find( ' ' ) ), want ) && want > 0
                        && std::fabs( lr.hits( 0 ).value() / want - 1 ) > 0.01 )
                    {
                        t += "\n  warning: its LCSC number " + r.symbol().lcsc() + " is " + sim::FormatSI( lr.hits( 0 ).value(), lr.hits( 0 ).unit() )
                             + " (" + lr.hits( 0 ).mfr() + "), not " + v + ": the LCSC / supplier fields describe that part. "
                             "lcsc_match refs=[\"" + r.symbol().ref() + "\"] replace=true apply=true finds one for " + v;
                    }
                }

                return TOOL_RESULT{ t, false };
            }, "", std::vector<params::PARAM>{
                              params::String( "block", "functional block, e.g. LDO" ),
                              params::String( "footprint", "Library:Footprint, overrides the symbol's" ),
                              params::String( "lcsc" ),
                              params::String( "lib_id" ),
                              params::String( "ref" ),
                              params::Integer( "rotation" ).Allowed( { 0, 90, 180, 270 } ),
                              params::String( "sheet", "sheet to put it on (name or path; default the root)" ),
                              params::Integer( "unit", "which unit (default 1)" ).Range( 1 ),
                              params::String( "value", "e.g. 10k, 100nF" ),
                              params::Number( "x", "mm" ).Unit( "mm" ),
                              params::Number( "y", "mm, down is +" ).Unit( "mm" ) }} );

    aTools.push_back( { "sch_part",
            "One part of the schematic with all its pins and their nets.", json::object(),
            [&aIpc]( const json& a )
            {
                ks::SchGetPart req;
                req.set_ref( str( a, "ref" ) );
                ks::SchPartResponse r;
                std::string         err;

                if( !aIpc.Call( req, r, err ) )
                    return fail( err );

                return TOOL_RESULT{ symbolLine( r.symbol() ) + pinLines( r.symbol() ), false };
            }, "", std::vector<params::PARAM>{
                              params::String( "ref" ).Required() }} );

    aTools.push_back( { "sch_connect",
            "Connect pins to nets, as {\"nets\": {\"GND\": [\"R1.2\", \"C1.2\"], \"VCC\": [\"U1.VDD\"]}}. "
            "Each pin gets a short wire and a net label, so pins on the same net name are connected; "
            "net \"NC\" marks pins as not connected. A pin already on another net is refused "
            "(sch_disconnect it first); all or none: with any error nothing is connected, also when a "
            "stub, label or power symbol would land on another pin or net (two asked nets made one, a "
            "pin not asked joined): the pins are listed. partial=true connects what fits and lists only "
            "the pins at fault (a big batch is not lost to one clash; one undo step per batch that went). Hierarchy: a net named in ports is a port of the pins' sheet "
            "(a hierarchical label inside, a sheet pin of that name on the sheet's symbol: inputs on "
            "the left, the rest on the right); on the parent the sheet pin is SHEET.PIN, like a part's, "
            "e.g. {\"+5V\": [\"Power.VOUT\", \"U2.3\"]}. global uses global labels instead (every "
            "sheet sees the net by name). Nets in power get a power symbol instead of a label (GND, "
            "+3V3, VCC: global on every sheet, the usual way for supplies; ground-like names get a "
            "ground symbol). A net name has no \"/\" (that is a sheet path: /CH1/OUT). Pins in a sheet "
            "file used more than once are connected in every instance: a local label is a net per "
            "instance (/CH1/X, /CH2/X), a power symbol or global label one net for all.", json::object(),
            [&aIpc]( const json& a )
            {
                ks::SchConnect req;
                req.set_global( a.value( "global", false ) );
                req.set_partial( a.value( "partial", false ) );

                for( const json& p : a.value( "power", json::array() ) )
                    if( p.is_string() )
                        req.add_power( p.get<std::string>() );

                for( const json& p : a.value( "ports", json::array() ) )
                    if( p.is_string() )
                        req.add_ports( p.get<std::string>() );
                std::string bad;

                if( !a.contains( "nets" ) || !a["nets"].is_object() )
                    return fail( "nets must be an object: net name -> [\"REF.PIN\", ...]" );

                for( auto& [net, pins] : a["nets"].items() )
                {
                    for( const json& p : pins )
                    {
                        ks::SchPinNet link;

                        if( !p.is_string() || !splitPin( p.get<std::string>(), link ) )
                        {
                            bad += " " + p.dump();
                            continue;
                        }

                        link.set_net( net );
                        *req.add_links() = link;
                    }
                }

                if( !bad.empty() )
                    return fail( "pins must be \"REF.PIN\":" + bad );

                ks::SchConnectResponse r;
                std::string            err;

                if( !aIpc.Call( req, r, err ) )
                    return fail( err );

                return connectResult( r, "pin(s) connected" );
            }, "", std::vector<params::PARAM>{
                              params::Boolean( "global" ),
                              params::Map( "nets", params::Strings( "", "\"REF.PIN\", e.g. [\"R1.2\", \"U1.VDD\"]" ), "net name -> pins" ).ItemSchema().Required(),
                              params::Boolean( "partial", "connect what fits, list the pins at fault (default: all or none)" ),
                              params::Strings( "ports", "nets that are ports of their sheet: \"VOUT\" or \"VOUT:output\" (input, output, bidirectional, tri_state, passive)" ),
                              params::Strings( "power", "nets connected with a power symbol, e.g. [\"GND\", \"+3V3\"]" ) }} );

    aTools.push_back( { "sch_disconnect",
            "Take pins off their nets: removes the wire from the pin (through its bends, up to where it "
            "meets another pin, a junction, a label or another wire) with a label left on nothing, "
            "or the no-connect flag.", json::object(),
            [&aIpc]( const json& a )
            {
                ks::SchDisconnect req;

                for( const json& p : a.value( "pins", json::array() ) )
                {
                    ks::SchPinNet pin;

                    if( p.is_string() && splitPin( p.get<std::string>(), pin ) )
                        *req.add_pins() = pin;
                }

                ks::SchConnectResponse r;
                std::string            err;

                if( !aIpc.Call( req, r, err ) )
                    return fail( err );

                return connectResult( r, "pin(s) disconnected" );
            }, "", std::vector<params::PARAM>{
                              params::Strings( "pins", "\"REF.PIN\", e.g. [\"R1.2\", \"U1.VDD\"]" ).Required() }} );

    aTools.push_back( { "sch_netlist",
            "Nets of the schematic with their pins (\"REF.PIN\"), the pins on no net (unconnected) and "
            "the ones marked no-connect (X) on purpose. net filters to one net.", json::object(),
            [&aIpc]( const json& a )
            {
                ks::GetSchNetlist req;
                req.set_net( str( a, "net" ) );
                ks::SchNetlist r;
                std::string    err;

                if( !aIpc.Call( req, r, err ) )
                    return fail( err );

                std::string t = std::to_string( r.nets_size() ) + " nets";

                for( const ks::SchNet& n : r.nets() )
                {
                    t += "\n" + n.name() + ":";

                    for( const std::string& p : n.pins() )
                        t += " " + p;
                }

                if( r.unconnected_size() )
                {
                    t += "\nunconnected (" + std::to_string( r.unconnected_size() ) + "):";

                    for( const std::string& p : r.unconnected() )
                        t += " " + p;
                }

                if( r.no_connect_size() )
                {
                    t += "\nno-connect (" + std::to_string( r.no_connect_size() ) + "):";

                    for( const std::string& p : r.no_connect() )
                        t += " " + p;
                }

                return TOOL_RESULT{ t, false };
            }, "", std::vector<params::PARAM>{
                              params::String( "net" ) }} );

    aTools.push_back( { "sch_add_sheet",
            "Add a hierarchical sheet (a new .kicad_sch file) on a sheet (default the root). Then put "
            "parts on it with sch_add_part sheet, connect them there with sch_connect, and make the "
            "nets that leave the sheet ports (sch_connect ports): they become sheet pins, wired on "
            "the parent as SHEET.PIN. file naming a sheet file this schematic has already adds another "
            "instance of it (a repeated block: channels, phases): same parts, values, footprints and "
            "wiring (one file), a reference per instance (numbered here as KiCad annotates), the same "
            "sheet pins; its local nets are its own (/NAME/NET). Edits in that file then change every "
            "instance (the replies say so); only references and DNP / exclude flags are per instance.", json::object(),
            [&aIpc]( const json& a )
            {
                ks::SchAddSheet req;
                req.set_name( str( a, "name" ) );
                req.set_file( str( a, "file" ) );
                req.set_parent( str( a, "parent" ) );

                if( a.contains( "x" ) && a["x"].is_number() && a.contains( "y" ) && a["y"].is_number() )
                {
                    req.set_x( a["x"].get<double>() );
                    req.set_y( a["y"].get<double>() );
                }

                if( a.contains( "width" ) && a["width"].is_number() )
                    req.set_width( a["width"].get<double>() );

                if( a.contains( "height" ) && a["height"].is_number() )
                    req.set_height( a["height"].get<double>() );

                ks::SchSheetResponse r;
                std::string          err;

                if( !aIpc.Call( req, r, err ) )
                    return fail( err );

                std::string t = "added " + sheetLine( r.sheet() );

                if( !r.note().empty() )
                    t += "\n  " + r.note();

                return TOOL_RESULT{ t, false };
            }, "", std::vector<params::PARAM>{
                              params::String( "file", "default <name>.kicad_sch; a sheet file already here: another instance" ),
                              params::Number( "height", "mm, default 25.4; grows with its pins" ).Unit( "mm" ).Positive(),
                              params::String( "name", "e.g. Power; unique among its siblings" ).Required(),
                              params::String( "parent", "sheet name or path (default the root)" ),
                              params::Number( "width", "mm, default 50.8" ).Unit( "mm" ).Positive(),
                              params::Number( "x", "top left, mm (default: a free spot)" ).Unit( "mm" ),
                              params::Number( "y" ).Unit( "mm" ) }} );

    aTools.push_back( { "sch_delete",
            "Delete from the schematic: refs (parts, with their wire stubs and labels; a sheet's "
            "name deletes the sheet with everything on it, its file stays on disk), wires (a point "
            "[x, y] on a wire deletes that wire: its segments through bends, up to where it meets a "
            "pin, junction, label or another wire; labels and junctions left on nothing go with it), "
            "dangling=true (every wire with an end on nothing, every label on nothing: ERC's label_dangling, and every group of "
            "wires, labels and power symbols that reaches no part's pin, sheet pin or hierarchical label: a GND symbol left by "
            "sch_disconnect; a group with a global label, or with a PWR_FLAG (a power output, there to tell ERC the net is driven), is kept and listed). dry_run: what would go, each group said. sheet: for wires / dangling. "
            "In a sheet file used more than once a part or wire goes from every instance; a sheet's name "
            "deletes only that instance (the file stays in the others).", json::object(),
            [&aIpc]( const json& a )
            {
                ks::SchDeleteParts req;

                for( const json& r : a.value( "refs", json::array() ) )
                {
                    if( r.is_string() )
                        req.add_refs( r.get<std::string>() );
                }

                for( const json& p : a.value( "wires", json::array() ) )
                {
                    if( !p.is_array() || p.size() != 2 || !p[0].is_number() || !p[1].is_number() )
                        return fail( "wires: [[x, y], ...] in mm, a point on each wire" );

                    ks::SchPoint* pt = req.add_wires();
                    pt->set_x( p[0].get<double>() );
                    pt->set_y( p[1].get<double>() );
                }

                req.set_dangling( a.value( "dangling", false ) );
                req.set_sheet( str( a, "sheet" ) );
                req.set_dry_run( a.value( "dry_run", false ) );

                if( req.refs().empty() && req.wires().empty() && !req.dangling() )
                    return fail( "give refs, wires or dangling=true" );

                ks::SchConnectResponse r;
                std::string            err;

                if( !aIpc.Call( req, r, err ) )
                    return fail( err );

                // "delete 1 part(s), 2 wire(s)" -> "deleted 1 part(s), 2 wire(s)"
                const std::string& label = r.history_label();

                if( req.dry_run() )
                    return connectResult( r, label.empty() ? "to delete (dry run)" : label.substr( 0, label.find( " (dry run" ) ) + " (dry run)" );

                return connectResult( r, label.rfind( "delete ", 0 ) == 0 ? "deleted: " + label.substr( 7 ) : "deleted" );
            }, "", std::vector<params::PARAM>{
                              params::Boolean( "dangling" ),
                              params::Boolean( "dry_run" ),
                              params::Strings( "refs" ),
                              params::String( "sheet" ),
                              params::Array( "wires", params::Array( "", params::Number( "" ) ) ) }} );

    aTools.push_back( { "sync_pcb",
            "Update PCB from Schematic: brings the board in line with the schematic as it is now "
            "(unsaved edits included; the schematic file is not written: sch_save saves it) "
            "(new footprints from each symbol's Footprint field, nets on the pads, changed values). "
            "New footprints land outside the board outline until placed (auto_place). dry_run "
            "reports without changing anything; delete_extra removes footprints the schematic no "
            "longer has. A reference already on the board but not linked to its symbol (placed "
            "by hand) is warned about: the sync would add it a second time. update_footprints=true "
            "replaces footprints whose library link (Footprint field) changed; \"changed\" also reloads "
            "those the library now has otherwise (a footprint edited in lcsc.pretty, a library update), "
            "keeping place, side, fields and their layout, and lists what differed. One undoable edit.", json::object(),
            [&aIpc]( const json& a )
            {
                std::string err;
                // Headless: the schematic side's netlist from memory, the user's file untouched
                // (beta.19 report: even a dry run saved it). In the Schematic Editor (AS_UNHANDLED)
                // the board side asks the editor; no schematic handler (the PCB Editor on its
                // own): the board side netlists the saved file.
                ks::GetSchNetlistText ask;
                ks::SchNetlistText    net;
                const bool             headless = aIpc.Call( ask, net, err );

                if( !headless && err.rfind( "AS_UNHANDLED", 0 ) != 0 && err.find( "no handler" ) == std::string::npos )
                    return fail( "netlisting the schematic: " + err );

                err.clear();

                kicadd::board::SyncFromSchematic req;
                req.set_dry_run( a.value( "dry_run", false ) );

                if( headless )
                    req.set_netlist( net.netlist() );
                req.set_delete_extra( a.value( "delete_extra", false ) );
                if( a.contains( "update_footprints" ) && a["update_footprints"].is_string() )
                {
                    if( a["update_footprints"].get<std::string>() != "changed" )
                        return fail( "update_footprints is true (library links that changed) or \"changed\" "
                                     "(and footprints the library has otherwise now)" );

                    req.set_update_footprints( true );
                    req.set_update_changed( true );
                }
                else
                {
                    req.set_update_footprints( a.value( "update_footprints", false ) );
                }
                kicadd::board::SyncFromSchematicResponse r;

                if( !aIpc.Call( req, r, err ) )
                    return fail( err );

                std::string t = std::string( req.dry_run() ? "dry run: " : "" ) + std::to_string( r.added() )
                                + " footprint(s) added";
                std::set<std::string> swappedRefs;

                for( const std::string& s : r.swapped() )
                    swappedRefs.insert( s.substr( 0, s.find( ' ' ) ) );

                std::string newList;

                for( const std::string& ref : r.new_refs() )
                {
                    if( !swappedRefs.count( ref ) )
                        newList += " " + ref;
                }

                if( !newList.empty() )
                    t += ":" + newList;

                if( r.updated_size() )
                {
                    t += std::string( "; " ) + std::to_string( r.updated_size() ) + " footprint(s) "
                         + ( req.dry_run() ? "would be " : "" ) + "reloaded from the library (place, fields and "
                         "their layout kept):";

                    const int cap = a.value( "detail", false ) ? INT_MAX : 25;

                    for( int i = 0; i < r.updated_size() && i < cap; ++i )
                        t += "\n  " + r.updated( i );

                    if( r.updated_size() > cap )
                        t += "\n  ... " + std::to_string( r.updated_size() - cap ) + " more (detail=true lists all)";
                }

                for( const std::string& s : r.not_updated() )
                    t += "\n  not updated: " + s;

                if( r.updated_size() || r.not_updated_size() )
                    t += "\n";

                if( r.swapped_size() )
                {
                    t += "; " + std::to_string( r.swapped_size() ) + " footprint(s) changed:";

                    for( const std::string& s : r.swapped() )
                        t += "\n  " + s;

                    // their copper against what is around them now (tracks that ran between
                    // the old pads)
                    if( !req.dry_run() )
                    {
                        std::string drc = RenderDrc( r.drc(), a.value( "detail", false ) );

                        while( !drc.empty() && drc.back() == '\n' )
                            drc.pop_back();

                        // the violations indented under the line
                        for( size_t i = 0; ( i = drc.find( '\n', i ) ) != std::string::npos; i += 5 )
                            drc.replace( i, 1, "\n    " );

                        t += "\n  swapped parts' " + drc;
                    }
                }

                // a dry run: the new footprints tried in the old ones' places (nothing changed);
                // said when clean too (silence would not say it ran)
                if( req.dry_run() && ( r.drc_size() || r.drc_tried_size() ) )
                {
                    std::string drc = RenderDrc( r.drc(), a.value( "detail", false ) );

                    while( !drc.empty() && drc.back() == '\n' )
                        drc.pop_back();

                    for( size_t i = 0; ( i = drc.find( '\n', i ) ) != std::string::npos; i += 5 )
                        drc.replace( i, 1, "\n    " );

                    std::string refs;

                    for( const std::string& ref : r.drc_tried() )
                        refs += ( refs.empty() ? "" : " " ) + ref;

                    t += "\n  after the footprint swaps (" + ( refs.empty() ? std::string() : refs + " " )
                         + "tried in place, not applied): " + drc;
                }

                t += std::string( req.dry_run() ? "; board has " : "; board now " ) + std::to_string( r.footprints() )
                     + " footprints, " + std::to_string( r.nets() ) + " nets"
                     + ( req.dry_run() ? " (unchanged: dry run)" : "" ) + "; " + std::to_string( r.errors() )
                     + " errors, " + std::to_string( r.warnings() ) + " warnings";

                if( r.from_editor() )
                    t += " (from the open Schematic Editor)";

                // The updater's report without its routine lines: errors and warnings first,
                // then the changes; "Update R1 fields." lines are only counted.
                std::vector<std::string> problems, changes, attrs;
                int                      fieldUpdates = 0;
                // fabrication attributes come from the symbol: one set on the board only is
                // dropped. Always shown, with the call that keeps it ({ref: {key: true}})
                std::map<std::string, std::vector<std::string>> lost;   // sch_set_fields key -> refs
                static const std::pair<const char*, const char*> attrKeys[] = {
                        { "'exclude from position files'", "exclude_from_pos" },
                        { "'exclude from BOM'", "exclude_from_bom" },
                        { "'Do not place'", "dnp" } };
                // the report's lines; the footprints this sync adds ("Add(ed) R1 (footprint ..."):
                // their library defaults (value, fabrication attributes) giving way to the
                // symbol's are part of adding them, no change to report
                std::vector<std::string> lines;
                std::set<std::string>    fresh;

                for( size_t from = 0; from < r.report().size(); )
                {
                    size_t to = r.report().find( '\n', from );
                    lines.push_back( r.report().substr( from, to == std::string::npos ? std::string::npos : to - from ) );
                    from = to == std::string::npos ? r.report().size() : to + 1;
                }

                auto word2 = []( const std::string& aLine )
                {
                    size_t sp = aLine.find( ' ' ), sp2 = sp == std::string::npos ? sp : aLine.find( ' ', sp + 1 );
                    return sp2 == std::string::npos ? std::string() : aLine.substr( sp + 1, sp2 - sp - 1 );
                };

                for( const std::string& line : lines )
                    if( ( line.rfind( "Add ", 0 ) == 0 || line.rfind( "Added ", 0 ) == 0 )
                        && line.find( " (footprint '" ) != std::string::npos )
                        fresh.insert( word2( line ) );

                for( const std::string& line : lines )
                {
                    if( fresh.count( word2( line ) )
                        && ( line.find( "attribute." ) != std::string::npos
                             || ( line.rfind( "Change", 0 ) == 0 && line.find( " value from " ) != std::string::npos ) ) )
                        continue;

                    // routine bookkeeping of new parts: the summary line above says it
                    static const char* routine[] = { "Processing symbol", "Updated ", "Changed REF**",
                                                     "Connected ", "Add net ", "Added ", "Total warnings" };

                    if( line.find( "fabrication attribute." ) != std::string::npos )
                    {
                        attrs.push_back( line );
                        size_t sp = line.find( ' ' ), sp2 = sp == std::string::npos ? sp : line.find( ' ', sp + 1 );

                        if( line.rfind( "Remove", 0 ) == 0 && sp2 != std::string::npos )
                        {
                            for( const auto& [what, key] : attrKeys )
                            {
                                if( line.find( what ) != std::string::npos )
                                    lost[key].push_back( line.substr( sp + 1, sp2 - sp - 1 ) );
                            }
                        }

                        continue;
                    }

                    if( line.empty() || std::any_of( std::begin( routine ), std::end( routine ),
                                                     [&]( const char* r ) { return line.rfind( r, 0 ) == 0; } ) )
                        continue;

                    if( line.rfind( "error: ", 0 ) == 0 || line.rfind( "warning: ", 0 ) == 0 )
                        problems.push_back( line );
                    else if( line.rfind( "Update ", 0 ) == 0 && line.size() > 8
                             && line.compare( line.size() - 8, 8, " fields." ) == 0 )
                        fieldUpdates++;
                    else
                        changes.push_back( line );
                }

                const size_t limit = a.value( "detail", false ) ? SIZE_MAX : 25;
                size_t       shown = 0, more = 0;

                for( const std::vector<std::string>* list : { &problems, &attrs, &changes } )
                {
                    for( const std::string& line : *list )
                    {
                        if( shown < limit || list != &changes )
                        {
                            t += "\n  " + line;
                            shown++;
                        }
                        else
                        {
                            more++;
                        }
                    }
                }

                if( fieldUpdates )
                    t += "\n  " + std::string( req.dry_run() ? "would update" : "updated" ) + " the fields of "
                         + std::to_string( fieldUpdates ) + " footprint(s)";

                if( more )
                    t += "\n  ... " + std::to_string( more ) + " more line(s) (detail=true lists all)";

                if( !lost.empty() )
                {
                    json keep = json::object();

                    for( const auto& [key, refs] : lost )
                    {
                        for( const std::string& ref : refs )
                            keep[ref][key] = true;
                    }

                    t += "\nnote: fabrication attributes come from the schematic: the ones above were set on the "
                         "board only and " + std::string( req.dry_run() ? "would be" : "were" )
                         + " dropped. To keep them, set them on the symbols and sync again: sch_set_fields "
                         + json( { { "parts", keep } } ).dump();
                }

                if( !r.history_label().empty() )
                    t += "\nundo takes all of it back: \"" + r.history_label() + "\"";

                // a dry run's errors are what it found, not a failure of the call
                return TOOL_RESULT{ t, r.errors() > 0 && !req.dry_run() };
            }, "", std::vector<params::PARAM>{
                              params::Boolean( "delete_extra" ),
                              params::Boolean( "detail", "list every change line (default: the first 25)" ),
                              params::Boolean( "dry_run" ),
                              params::Any( "update_footprints", { "boolean", "string" },
                                           "true, or \"changed\": also reload edited ones" ) }} );

    aTools.push_back( { "auto_place",
            "Place parts automatically inside the board outline: each part goes near what it "
            "connects to (decoupling caps and pull-ups next to their IC pin), courtyards kept apart, "
            "rotations tried, as one undoable edit. Default: the parts outside the board (new from "
            "sync_pcb); refs for chosen parts, all for every unlocked part; fixed keeps parts where "
            "they are (place connectors first, then lock or fix them). Mounting holes (board_outline's "
            "H1..., MountingHole footprints) stay unless refs names them. Functional blocks are kept "
            "together: from groups, else the parts' Block field (sch_add_part block); groups "
            "\"sheets\" uses the schematic sheets, false none. Keeping blocks together costs some "
            "wire length (group_weight trades one for the other). Bottom side: back lists parts that "
            "may go there, back_decaps lets decoupling caps (C*) go under their IC pin (SMD only; off by "
            "default: two-sided assembly costs more); with either given, other SMD parts already on the "
            "bottom come to the top (without, parts keep their side). A dense board: spacing / edge 0 are taken, and "
            "silk_room=false keeps room for the courtyards only, as DRC does (no room for references and silk "
            "outlines; silk_tidy after); "
            "a \"no room\" says the area per side. Reports wire length before/after, how mixed "
            "the blocks are and how far the small passives (decaps, pull-ups) are from their IC pin. "
            "Decoupling caps (C* from a supply to ground) are dealt out one per power pin of the ICs on "
            "that supply (by the symbols' pin types; bulk ones last), placed right after their IC, and "
            "listed with their pin and distance; a near rule with a pin puts one elsewhere. A near rule "
            "not met says how near the part could be, and what is there. "
            "A fine-pitch IC (QFN / QFP / BGA) keeps a ring past its pads free for its escape (escape_room). "
            "Existing tracks and vias are obstacles: on a routed board fewer parts find room, so "
            "place before routing (right after sync_pcb), or delete_tracks first. Runs beside "
            "the editor (it stays responsive); if the board is changed meanwhile nothing is moved. "
            "When every part is already placed (no overlaps, no rules), a result that is not better "
            "than the current placement is not applied (force applies it anyway). Moving parts "
            "leaves the board's tracks behind and copper zones in their old shape: refill_zones "
            "before run_drc.", json::object(),
            [&aIpc]( const json& a )
            {
                kicadd::board::AutoPlace req;

                if( a.contains( "groups" ) )
                {
                    const json& g = a["groups"];

                    if( g.is_boolean() )
                    {
                        req.set_no_groups( !g.get<bool>() );
                    }
                    else if( g.is_string() && g.get<std::string>() == "sheets" )
                    {
                        req.set_groups_from_sheets( true );
                    }
                    else if( g.is_object() )
                    {
                        for( const auto& [name, refs] : g.items() )
                        {
                            kicadd::board::PartGroup* pg = req.add_groups();
                            pg->set_name( name );

                            for( const json& r : refs )
                                if( r.is_string() )
                                    pg->add_refs( r.get<std::string>() );
                        }
                    }
                    else
                    {
                        return fail( "groups: an object {block: [refs]}, \"sheets\" or false" );
                    }
                }

                if( a.contains( "group_weight" ) && a["group_weight"].is_number() )
                    req.set_group_weight( a["group_weight"].get<double>() );

                for( const json& r : a.value( "back", json::array() ) )
                    if( r.is_string() )
                        req.add_back( r.get<std::string>() );

                req.set_back_decaps( a.value( "back_decaps", false ) );
                req.set_measure_only( a.value( "measure_only", false ) );
                req.set_force( a.value( "force", false ) );

                if( a.contains( "time_limit" ) && a["time_limit"].is_number() )
                    req.set_time_limit( a["time_limit"].get<double>() );

                if( a.contains( "rules" ) )
                {
                    const json& rules = a["rules"];

                    if( !rules.is_object() )
                        return fail( "rules: an object with edge, region, rotation, near" );

                    // A misplaced rule (a ref at the top, a typo) is refused, not ignored: the
                    // placement would come out without it and nothing would say so.
                    for( const auto& [key, val] : rules.items() )
                    {
                        if( key == "edge" || key == "region" || key == "rotation" || key == "near" )
                            continue;

                        std::string hint;

                        if( val.is_string() || ( val.is_object() && val.contains( "side" ) ) )
                            hint = " (a board edge rule? {\"edge\": {\"" + key + "\": ...}})";
                        else if( val.is_array() && val.size() == 4 )
                            hint = " (a region rule? {\"region\": {\"" + key + "\": [x0, y0, x1, y1]}})";
                        else if( val.is_number() )
                            hint = " (a rotation rule? {\"rotation\": {\"" + key + "\": deg}})";

                        return fail( "rules: unknown key \"" + key + "\"; the keys are edge, region, rotation, near" + hint );
                    }

                    // (named: items() of a temporary would dangle in the loop)
                    const json edge = rules.value( "edge", json::object() );
                    const json region = rules.value( "region", json::object() );
                    const json rotation = rules.value( "rotation", json::object() );
                    const json nearRules = rules.value( "near", json::array() );

                    if( !edge.is_object() || !region.is_object() || !rotation.is_object() || !nearRules.is_array() )
                        return fail( "rules: edge, region, rotation are objects (ref -> ...), near a list" );

                    for( const auto& [ref, side] : edge.items() )
                    {
                        kicadd::board::EdgeRule* r = req.add_edge_rules();
                        r->set_ref( ref );

                        if( side.is_object() )
                        {
                            for( const auto& [k, v] : side.items() )
                                if( k != "side" && k != "overhang" && k != "inside" && k != "along" )
                                    return fail( "edge rule " + ref + ": unknown key \"" + k
                                                 + "\"; the keys are side, overhang, inside, along" );

                            if( !side.contains( "side" ) || !side["side"].is_string() )
                                return fail( "edge rule " + ref + ": {\"side\": \"left\"|\"right\"|\"top\"|\"bottom\"|\"any\", ...}" );

                            r->set_side( side.value( "side", std::string() ) );

                            if( side.contains( "overhang" ) )
                            {
                                if( !side["overhang"].is_number() )
                                    return fail( "edge rule " + ref + ": overhang is in mm" );

                                r->set_overhang( side["overhang"].get<double>() );
                            }

                            r->set_inside( side.value( "inside", false ) );
                            r->set_along( side.value( "along", false ) );
                        }
                        else
                        {
                            if( !side.is_string() )
                                return fail( "edge rule " + ref + ": a side (\"left\", ...) or {\"side\": ..., \"overhang\": mm}" );

                            r->set_side( side.get<std::string>() );
                        }
                    }

                    for( const auto& [ref, box] : region.items() )
                    {
                        if( !box.is_array() || box.size() != 4 || !std::all_of( box.begin(), box.end(),
                                                                               []( const json& v ) { return v.is_number(); } ) )
                            return fail( "region rule " + ref + ": [x0, y0, x1, y1] in mm" );

                        kicadd::board::RegionRule* r = req.add_region_rules();
                        r->set_ref( ref );
                        r->mutable_min()->set_x( std::llround( box[0].get<double>() * 1e6 ) );
                        r->mutable_min()->set_y( std::llround( box[1].get<double>() * 1e6 ) );
                        r->mutable_max()->set_x( std::llround( box[2].get<double>() * 1e6 ) );
                        r->mutable_max()->set_y( std::llround( box[3].get<double>() * 1e6 ) );
                    }

                    for( const auto& [ref, deg] : rotation.items() )
                    {
                        kicadd::board::RotationRule* r = req.add_rotation_rules();
                        r->set_ref( ref );
                        r->set_degrees( deg.is_number() ? deg.get<int>() : 1 );
                    }

                    for( const json& near : nearRules )
                    {
                        if( !near.is_object() || !near.contains( "refs" ) || !near.contains( "max" ) || !near["max"].is_number() )
                            return fail( "near rule: {\"refs\": [...], \"max\": mm}" );

                        kicadd::board::NearRule* r = req.add_near_rules();
                        r->set_max_distance( std::llround( near["max"].get<double>() * 1e6 ) );

                        for( const json& ref : near["refs"] )
                            if( ref.is_string() )
                                r->add_refs( ref.get<std::string>() );
                    }
                }

                for( const json& r : a.value( "refs", json::array() ) )
                    if( r.is_string() )
                        req.add_refs( r.get<std::string>() );

                for( const json& r : a.value( "fixed", json::array() ) )
                    if( r.is_string() )
                        req.add_fixed( r.get<std::string>() );

                req.set_all( a.value( "all", false ) );
                req.set_no_rotate( !a.value( "rotate", true ) );

                if( a.contains( "spacing" ) && a["spacing"].is_number() )
                    req.set_spacing( (int64_t) std::llround( a["spacing"].get<double>() * 1e6 ) );

                if( a.contains( "edge" ) && a["edge"].is_number() )
                    req.set_edge( (int64_t) std::llround( a["edge"].get<double>() * 1e6 ) );

                if( ( a.contains( "spacing" ) && a["spacing"].is_number() && a["spacing"].get<double>() < 0 )
                    || ( a.contains( "edge" ) && a["edge"].is_number() && a["edge"].get<double>() < 0 ) )
                    return TOOL_RESULT{ "spacing / edge: mm, 0 or more", true };

                req.set_no_silk_room( !a.value( "silk_room", true ) );

                if( a.contains( "track_room" ) )
                {
                    if( !a["track_room"].is_number() || a["track_room"].get<double>() < 0 )
                        return TOOL_RESULT{ "track_room: mm, 0 or more", true };

                    req.set_track_room( (int64_t) std::llround( a["track_room"].get<double>() * 1e6 ) );
                }

                if( a.contains( "escape_room" ) )
                {
                    if( !a["escape_room"].is_number() || a["escape_room"].get<double>() < 0 )
                        return TOOL_RESULT{ "escape_room: mm, 0 or more", true };

                    req.set_escape_room( (int64_t) std::llround( a["escape_room"].get<double>() * 1e6 ) );
                }

                if( a.contains( "keepout" ) )
                {
                    if( !a["keepout"].is_array() )
                        return TOOL_RESULT{ "keepout: a list of [x0, y0, x1, y1] (mm) or {\"area\": [...], \"side\": ...}", true };

                    for( const json& k : a["keepout"] )
                    {
                        const json  area = k.is_object() ? k.value( "area", json() ) : k;
                        std::string side = k.is_object() ? k.value( "side", std::string( "both" ) ) : std::string( "both" );

                        if( !area.is_array() || area.size() != 4
                            || !std::all_of( area.begin(), area.end(), []( const json& v ) { return v.is_number(); } ) )
                            return TOOL_RESULT{ "keepout: each [x0, y0, x1, y1] in mm (or {\"area\": [...], \"side\": \"top\"})", true };

                        kicadd::board::PlaceKeepout* ko = req.add_keepouts();
                        auto mmNm = []( const json& v ) { return (int64_t) std::llround( v.get<double>() * 1e6 ); };
                        ko->mutable_min()->set_x( std::min( mmNm( area[0] ), mmNm( area[2] ) ) );
                        ko->mutable_min()->set_y( std::min( mmNm( area[1] ), mmNm( area[3] ) ) );
                        ko->mutable_max()->set_x( std::max( mmNm( area[0] ), mmNm( area[2] ) ) );
                        ko->mutable_max()->set_y( std::max( mmNm( area[1] ), mmNm( area[3] ) ) );
                        ko->set_side( side );
                    }
                }

                kicadd::board::AutoPlaceResponse r;
                std::string                      err;

                // On another thread in the editor (it stays responsive; a long run used to freeze
                // it and time out every call queued behind it); ask until it's done.
                req.set_background( true );

                if( !aIpc.Call( req, r, err ) )
                    return fail( err );

                const auto t0 = std::chrono::steady_clock::now();
                const double limit = req.time_limit() > 0 ? req.time_limit() : 10.0;
                const double giveUp = ( req.time_limit() < 0 ? 600.0 : limit + 300.0 );
                bool         cancelSent = false;
                std::string  lastProgress;

                while( r.running() )
                {
                    lastProgress = r.progress();
                    std::this_thread::sleep_for( std::chrono::milliseconds( 200 ) );
                    const double waited = std::chrono::duration<double>( std::chrono::steady_clock::now() - t0 ).count();

                    kicadd::board::AutoPlaceStatus st;

                    if( waited > giveUp && !cancelSent )
                    {
                        st.set_cancel( true );
                        cancelSent = true;
                    }

                    kicadd::board::AutoPlaceResponse next;

                    if( !aIpc.Call( st, next, err ) )
                    {
                        // done, but the user is routing / in a dialog: it is applied when they finish
                        if( err.find( "interactive tool" ) != std::string::npos && waited < giveUp )
                            continue;

                        return fail( err );
                    }

                    r = std::move( next );
                }

                if( r.cancelled() )
                    return fail( "auto_place gave up after " + num( giveUp ) + " s (" + lastProgress
                                 + "); nothing was moved" );

                std::string t = a.value( "measure_only", false ) ? std::string( "measured (nothing moved)" )
                                : r.kept_current() ? std::string( "kept the current placement (nothing moved): the new one "
                                                                  "was not better" )
                                                   : "placed " + std::to_string( r.moved() ) + " part(s)";

                if( r.moved() )
                {
                    t += ":";
                    const bool detail = a.value( "detail", false );
                    int        n = 0;

                    for( const std::string& ref : r.refs() )
                    {
                        if( !detail && n++ >= 15 )
                        {
                            t += " ... (" + std::to_string( r.refs_size() ) + " in all; detail=true lists them)";
                            break;
                        }

                        t += " " + ref;
                    }
                }

                t += std::string( r.kept_current() ? "; wire length (half-perimeter) now " : "; wire length (half-perimeter) " )
                     + num( r.hpwl_before_mm() ) + ( r.kept_current() ? ", new one " : " -> " ) + num( r.hpwl_after_mm() )
                     + " mm";

                if( r.decaps() > 0 )
                    t += "; " + std::to_string( r.decaps() ) + " passive(s) tied to an IC pin "
                         + num( r.decap_after_mm() ) + " mm from it on average"
                         + ( r.decap_before_mm() > 0 ? " (before " + num( r.decap_before_mm() ) + ")" : "" );

                if( !r.kept_current() && ( r.on_back() > 0 || r.flipped() > 0 ) )
                    t += "; " + std::to_string( r.on_back() ) + " on the bottom side ("
                         + std::to_string( r.flipped() ) + " changed side)";

                if( r.groups() > 0 )
                    t += "; " + std::to_string( r.groups() ) + " blocks (" + r.group_source() + "), "
                         + std::to_string( r.mixed() ) + " part(s) with their nearest neighbour in another block (before "
                         + std::to_string( r.mixed_before() ) + ")";

                if( !r.edit().history_label().empty() )
                    t += "; undo: \"" + r.edit().history_label() + "\"";

                if( r.timed_out() )
                    t += "\n  stopped improving at the time limit (" + num( r.seconds() ) + " s, "
                         + std::to_string( r.refine_passes() ) + " pass(es)): the placement is legal; "
                         "time_limit gives it longer";

                if( r.unplaced_size() )
                {
                    t += "\n  no room for:";

                    for( const std::string& ref : r.unplaced() )
                        t += " " + ref;

                    t += r.kept_current() ? " (in the new one)" : " (left where they were; the others keep clear of them)";

                    for( int k = 0; k < r.blocked_size() && k < 8; ++k )
                        t += "\n    " + r.blocked( k );

                    if( r.blocked_size() > 8 )
                        t += "\n    +" + std::to_string( r.blocked_size() - 8 ) + " more";

                    if( !r.room_note().empty() )
                        t += "\n  why: " + r.room_note();

                    if( r.track_obstacles() > 0 )
                        t += "\n  the board's " + std::to_string( r.track_obstacles() )
                             + " tracks/vias are obstacles: delete_tracks all=true first, or place right "
                               "after sync_pcb";
                }

                if( r.kept_current() )
                    t += "\n  force=true applies it anyway";

                for( const std::string& note : r.edit().notes() )
                    t += "\n  " + note;

                if( r.moved() > 0 && ( r.tracks_left() > 0 || r.zones() > 0 ) )
                {
                    t += "\n  the moved parts left";

                    if( r.tracks_left() > 0 )
                        t += " their " + std::to_string( r.tracks_left() )
                             + " track(s)/via(s) behind (reroute, or delete_tracks refs=[...])";

                    if( r.zones() > 0 )
                        t += std::string( r.tracks_left() > 0 ? " and" : "" ) + " the "
                             + std::to_string( r.zones() ) + " copper zone(s) in their old shape: "
                             "refill_zones before run_drc";
                }

                for( const std::string& n : r.edge_notes() )
                    t += "\n  edge: " + n;

                if( r.escape_rooms_size() && r.moved() > 0 )
                {
                    t += "\n  escape room kept free past the pads of";

                    for( int k = 0; k < r.escape_rooms_size(); ++k )
                        t += std::string( k ? "," : "" ) + " " + r.escape_rooms( k );

                    t += " (escape_room=0: none)";
                }

                // among existing tracks: how much room the placed pads have to be wired
                if( r.track_obstacles() > 0 && r.moved() > 0 )
                {
                    t += "\n  pads kept " + num( r.track_room() / 1e6 ) + " mm more than clearance from the tracks/vias"
                         + ( r.track_room() == 0 ? " (track_room=0)" : " (track_room)" );

                    if( r.tight_pads_size() )
                    {
                        t += "; " + std::to_string( r.tight_count() ) + " placed pad(s) with no room for a track to "
                             "an other-net track/via; tightest:";

                        for( const std::string& p : r.tight_pads() )
                            t += " " + p + ";";

                        t.pop_back();
                    }
                }

                // which pin each decoupling cap is for (its own: near rules with a pin change it)
                if( r.decap_pins_size() && r.moved() > 0 )
                {
                    const bool all = a.value( "detail", false );
                    const int  shown = all ? r.decap_pins_size() : std::min( 6, r.decap_pins_size() );
                    int        untyped = 0;

                    t += "\n  decoupling, pad to pin" + std::string( shown > 1 ? ", farthest first" : "" ) + ":";

                    for( int k = 0; k < r.decap_pins_size(); ++k )
                    {
                        const kicadd::board::DecapPin& d = r.decap_pins( k );
                        untyped += d.by_net_only();

                        if( k < shown )
                            t += std::string( k ? ", " : " " ) + d.cap() + " " + d.pin() + " " + num( d.mm() ) + " mm";
                    }

                    if( shown < r.decap_pins_size() )
                        t += ", " + std::to_string( r.decap_pins_size() - shown ) + " more nearer (detail=true)";

                    if( untyped )
                        t += "; " + std::to_string( untyped ) + " by net alone (no pin types on the board: sync_pcb brings them)";
                }

                if( r.rule_violations_size() )
                {
                    t += "\n  rules not met:";

                    for( const std::string& v : r.rule_violations() )
                        t += "\n    " + v;
                }

                if( r.skipped_size() )
                {
                    t += "\n  kept:";

                    for( const std::string& ref : r.skipped() )
                        t += " " + ref;
                }

                return TOOL_RESULT{ t, r.moved() == 0 && r.unplaced_size() > 0 && !r.kept_current()
                                               && !a.value( "measure_only", false ) };
            }, "", std::vector<params::PARAM>{
                              params::Boolean( "all" ),
                              params::Strings( "back", "parts that may go to the bottom side, e.g. [\"C*\", \"R12\"]" ),
                              params::Boolean( "back_decaps", "decoupling caps may go to the bottom, under their IC pin" ),
                              params::Boolean( "detail", "list every moved part (default: the first 15)" ),
                              params::Number( "edge", "courtyard to board edge, mm (default 0.5)" ).Unit( "mm" ).Range( 0 ).Advanced(),
                              params::Number( "escape_room", "mm kept free past a fine-pitch IC's pads (QFN / QFP / BGA, 0.65 mm pitch or less) for its escape (default 2 pitches + a track; 0 none)" ).Unit( "mm" ).Range( 0 ).Advanced(),
                              params::Strings( "fixed" ),
                              params::Boolean( "force", "apply the result even when the current placement is better" ),
                              params::Number( "group_weight", "pull to the block's centre, 1 = like a two-pin net (default 3)" ).Range( 0 ).Advanced(),
                              params::Any( "groups", {}, "{\"LDO\": [\"U2\", \"C3\"], ...} blocks to keep together, \"sheets\", or false: no blocks" ),
                              params::Array( "keepout", params::Any( "", {} ), "areas no part may go: [[x0, y0, x1, y1], ...] or [{\"area\": [...], \"side\": \"top\"|\"bottom\"|\"both\"}]" ),
                              params::Boolean( "measure_only", "move nothing, report the numbers for the parts as they are" ),
                              params::Strings( "refs" ),
                              params::Boolean( "rotate", "try 90/180/270 (default true)" ).Advanced(),
                              params::Map( "rules", params::Any( "", {} ), "placement rules; refs may be patterns (\"J*\"). edge: {\"J1\": \"left\"} (left/right/top/bottom/any: the courtyard at that board edge); a connector (USB, RJ45, DC jack: its courtyard well past its pads on one side) is turned to open over that edge, the footprint's own \"PCB Edge\" line on the edge (else its front flush with it); {\"J1\": {\"side\": \"left\", \"overhang\": 1}} puts its front 1 mm past the edge, \"inside\": true keeps it inside like any part, \"along\": true its long side along the edge (a pin header's row parallel to it; inside the board); region: {\"U1\": [x0, y0, x1, y1]} (mm, the courtyard inside; \"block:AFE\" for every part of a block); rotation: {\"J1\": 90}; near: [{\"refs\": [\"Y1\", \"U1\"], \"max\": 5}] (mm between the centres of their pads), or to a pin: [{\"refs\": [\"C5\", \"U1.17\"], \"max\": 2}] (from the pin to C5's pad on its net, as audit's max_decap_mm; the nearest pad when several have that number). edge/region/rotation are hard, near is reported when it can't be met" ),
                              params::Boolean( "silk_room", "room for silkscreen (default true)" ),
                              params::Number( "spacing", "courtyard gap, mm (default 0.25)" ).Unit( "mm" ).Range( 0 ),
                              params::Number( "time_limit", "seconds for improving the wire length after every part has a legal spot (default 10, -1 no limit); the placement is legal either way" ).Unit( "s" ).Range( -1 ).Advanced(),
                              params::Number( "track_room", "mm a pad keeps from existing tracks / vias beyond clearance (default one track + clearance; 0 none)" ).Unit( "mm" ).Range( 0 ).Advanced() }} );

    aTools.push_back( { "sch_move",
            "Move and/or rotate a placed part on the schematic (or move a hierarchical sheet: ref its "
            "name, x/y its top-left corner; the wires on its sheet pins are dragged): x/y (mm, the new anchor) or dx/dy, "
            "rotation 0/90/180/270. Its wire stubs, net labels, power symbols and no-connect flags go "
            "with it (re-drawn on the side each pin now faces), so its connections stay; other wires "
            "ending on its pins are dragged along and listed (straight, an L where it would run "
            "askew, or removed when left zero length). unit picks one unit of a multi-unit part (needed "
            "with x/y; dx/dy moves all units). A move that would change any pin's net (a pin, stub "
            "or label landing on another net) is refused and undone, with the per-pin diff, unless "
            "allow_rewire. Returns the part's pins at their new place.", json::object(),
            [&aIpc]( const json& a )
            {
                ks::SchMove req;
                req.set_allow_rewire( a.value( "allow_rewire", false ) );
                req.set_ref( str( a, "ref" ) );
                req.set_unit( a.value( "unit", 0 ) );

                if( a.contains( "x" ) && a["x"].is_number() )
                    req.set_x( a["x"].get<double>() );

                if( a.contains( "y" ) && a["y"].is_number() )
                    req.set_y( a["y"].get<double>() );

                if( a.contains( "dx" ) && a["dx"].is_number() )
                    req.set_dx( a["dx"].get<double>() );

                if( a.contains( "dy" ) && a["dy"].is_number() )
                    req.set_dy( a["dy"].get<double>() );

                if( a.contains( "rotation" ) && a["rotation"].is_number() )
                    req.set_rotation( a["rotation"].get<int>() );

                if( !req.has_x() && !req.has_y() && req.dx() == 0 && req.dy() == 0 && !req.has_rotation() )
                    return fail( "say where: x/y, dx/dy or rotation" );

                ks::SchPartResponse r;
                std::string         err;

                if( !aIpc.Call( req, r, err ) )
                    return fail( err );

                // a sheet: no symbol, the note says where it went
                if( r.symbol().ref().empty() )
                    return TOOL_RESULT{ "moved " + r.note(), false };

                std::string t = "moved " + symbolLine( r.symbol() ) + pinLines( r.symbol() );

                if( !r.note().empty() )
                    t += "\n  " + r.note();

                return TOOL_RESULT{ t, false };
            }, "", std::vector<params::PARAM>{
                              params::Boolean( "allow_rewire", "even if pin nets change" ),
                              params::Number( "dx" ).Unit( "mm" ),
                              params::Number( "dy" ).Unit( "mm" ),
                              params::String( "ref" ).Required(),
                              params::Integer( "rotation" ).Allowed( { 0, 90, 180, 270 } ),
                              params::Integer( "unit" ).Range( 1 ),
                              params::Number( "x" ).Unit( "mm" ),
                              params::Number( "y" ).Unit( "mm" ) }} );

    aTools.push_back( { "sch_text",
            "The schematic's notes: texts, text boxes and graphics (rect, circle, arc, poly, line; e.g. a box round a "
            "block with its title). Never labels, wires or parts (sch_connect, sch_wire). No arguments: everything, "
            "with ids and sheets; sheet, area [x0, y0, x1, y1] (wholly inside, on sheet: default the root), kinds [text, textbox, rect, circle, "
            "arc, poly, line] narrow it. add: [{text, at: [x, y], size (mm, default 1.27), angle (0 / 90 / 180 / 270), "
            "justify, bold, italic}] for a text, or {kind, points [[x, y], ...] (rect / textbox 2 corners, line 2, "
            "arc 3: start, a point on it, end, circle its centre + radius, poly 2 or more), width (mm, 0 the "
            "default), style (solid / dash / dot / dash_dot), fill, text (a text box)}; on sheet (default the root). "
            "edit: [{id | match (a text's words), and new values, by: [dx, dy]}]; remove: [id | {match}]. "
            "move_by [dx, dy] moves the selection (area / kinds / sheet), e.g. a block's box and title together; "
            "remove_selected=true deletes it. One undoable edit (undo target=schematic); a sheet file used more "
            "than once changes in every instance (said).", json::object(),
            [&aIpc]( const json& a )
            {
                ks::SchText req;
                std::string bad;

                auto spec = [&]( const json& aIn, ks::SchTextSpec* aOut, const std::string& aWhat )
                {
                    if( aIn.is_string() )
                    {
                        aOut->set_id( aIn.get<std::string>() );
                        return;
                    }

                    if( !aIn.is_object() )
                    {
                        bad = aWhat + ": an object";
                        return;
                    }

                    aOut->set_id( aIn.value( "id", std::string() ) );
                    aOut->set_match( aIn.value( "match", std::string() ) );
                    aOut->set_kind( aIn.value( "kind", std::string() ) );

                    auto num = [&]( const char* aKey, auto aSet )
                    {
                        if( aIn.contains( aKey ) && aIn[aKey].is_number() )
                            aSet( aIn[aKey].get<double>() );
                    };

                    auto flag = [&]( const char* aKey, auto aSet )
                    {
                        if( aIn.contains( aKey ) && aIn[aKey].is_boolean() )
                            aSet( aIn[aKey].get<bool>() );
                    };

                    if( aIn.contains( "text" ) )    aOut->set_text( aIn.value( "text", std::string() ) );
                    if( aIn.contains( "justify" ) ) aOut->set_justify( aIn.value( "justify", std::string() ) );
                    if( aIn.contains( "style" ) )   aOut->set_style( aIn.value( "style", std::string() ) );

                    num( "radius", [&]( double v ) { aOut->set_radius( v ); } );
                    num( "size", [&]( double v ) { aOut->set_size( v ); } );
                    num( "angle", [&]( double v ) { aOut->set_angle( v ); } );
                    num( "width", [&]( double v ) { aOut->set_width( v ); } );
                    flag( "fill", [&]( bool v ) { aOut->set_fill( v ); } );
                    flag( "bold", [&]( bool v ) { aOut->set_bold( v ); } );
                    flag( "italic", [&]( bool v ) { aOut->set_italic( v ); } );

                    auto pts = [&]( const json& aList )
                    {
                        for( const json& p : aList )
                        {
                            if( !p.is_array() || p.size() != 2 || !p[0].is_number() || !p[1].is_number() )
                            {
                                bad = aWhat + ": points [[x, y], ...] mm";
                                return;
                            }

                            aOut->add_points( p[0].get<double>() );
                            aOut->add_points( p[1].get<double>() );
                        }
                    };

                    if( aIn.contains( "at" ) )
                        pts( json::array( { aIn["at"] } ) );

                    if( aIn.contains( "points" ) )
                        pts( aIn["points"].is_array() ? aIn["points"] : json::array( { nullptr } ) );

                    if( aIn.contains( "by" ) )
                    {
                        const json& v = aIn["by"];

                        if( !v.is_array() || v.size() != 2 || !v[0].is_number() || !v[1].is_number() )
                            bad = aWhat + ": by is [dx, dy] mm";
                        else
                            aOut->add_by( v[0].get<double>() ), aOut->add_by( v[1].get<double>() );
                    }
                };

                auto items = [&]( const char* aKey )
                {
                    json v = a.contains( aKey ) ? a[aKey] : json::array();
                    return v.is_array() ? v : json::array( { v } );
                };

                int n = 0;

                for( const json& s : items( "add" ) )
                    spec( s, req.add_add(), "add " + std::to_string( ++n ) );

                n = 0;

                for( const json& s : items( "edit" ) )
                    spec( s, req.add_edit(), "edit " + std::to_string( ++n ) );

                for( const json& s : items( "remove" ) )
                    spec( s, req.add_remove(), "remove" );

                for( const json& k : items( "kinds" ) )
                {
                    if( k.is_string() )
                        req.add_kinds( k.get<std::string>() );
                }

                req.set_sheet( str( a, "sheet" ) );

                if( a.contains( "area" ) )
                {
                    const json& v = a["area"];

                    if( !v.is_array() || v.size() != 4 || !std::all_of( v.begin(), v.end(), []( const json& x ) { return x.is_number(); } ) )
                        bad = "area is [x0, y0, x1, y1] mm";
                    else
                        for( const json& x : v )
                            req.add_area( x.get<double>() );
                }

                if( a.contains( "move_by" ) )
                {
                    const json& v = a["move_by"];

                    if( !v.is_array() || v.size() != 2 || !v[0].is_number() || !v[1].is_number() )
                        bad = "move_by is [dx, dy] mm";
                    else
                        req.add_move_by( v[0].get<double>() ), req.add_move_by( v[1].get<double>() );
                }

                req.set_remove_selected( a.value( "remove_selected", false ) );

                if( !bad.empty() )
                    return fail( bad );

                ks::SchTextResponse r;
                std::string         err;

                if( !aIpc.Call( req, r, err ) )
                    return fail( err );

                auto mm = []( double aV )
                {
                    char buf[32];
                    std::snprintf( buf, sizeof( buf ), "%.3f", aV );
                    std::string v = buf;
                    v.erase( v.find_last_not_of( '0' ) + 1 );

                    if( v.back() == '.' )
                        v.pop_back();

                    return v == "-0" ? std::string( "0" ) : v;
                };

                const bool listing = req.add().empty() && req.edit().empty() && req.remove().empty() && req.move_by().empty()
                                     && !req.remove_selected();
                const int  cap = a.value( "detail", false ) ? INT_MAX : 60;
                std::string t;

                if( listing )
                    t = r.items().empty() ? std::string( "no texts or graphics there" )
                                          : std::to_string( r.items_size() ) + " item(s) (id kind sheet points mm ...):";
                else
                    t = r.history_label().empty() ? "nothing changed" : r.history_label() + " (undo target=schematic takes it back)";

                int shown = 0;

                for( const ks::SchTextItem& i : r.items() )
                {
                    if( shown++ >= cap )
                        break;

                    std::string pts;

                    for( int k = 0; k + 1 < i.points_size(); k += 2 )
                        pts += ( pts.empty() ? "" : " " ) + mm( i.points( k ) ) + "," + mm( i.points( k + 1 ) );

                    t += "\n  " + i.id() + " " + i.kind() + " " + i.sheet() + " " + pts
                         + ( i.radius() > 0 ? " r" + mm( i.radius() ) : "" )
                         + ( i.kind() != "text" && i.width() > 0 ? " w" + mm( i.width() ) : "" ) + ( i.fill() ? " filled" : "" )
                         + ( i.text().empty() ? "" : " \"" + shortText( i.text() ) + "\" " + mm( i.size() ) + "mm" )
                         + ( !i.text().empty() && i.angle() != 0 ? " " + mm( i.angle() ) + "deg" : "" )
                         + ( !i.text().empty() && i.justify() != "left" && i.kind() == "text" ? " " + i.justify() : "" );
                }

                if( shown > cap )
                    t += "\n  ... " + std::to_string( r.items_size() - cap ) + " more (sheet / area / kinds narrow it; detail=true lists all)";

                if( r.moved() )
                    t += "\nmoved " + std::to_string( r.moved() ) + " item(s)";

                for( const std::string& rm : r.removed() )
                    t += "\n  removed " + rm;

                if( !r.missing().empty() )
                {
                    t += "\nnot found:";

                    for( const std::string& m : r.missing() )
                        t += " " + m + ";";

                    t.pop_back();
                }

                for( const std::string& note : r.notes() )
                    t += "\nnote: " + note;

                return TOOL_RESULT{ t + "\n", !listing && r.history_label().empty() && !r.missing().empty() };
            }, "", std::vector<params::PARAM>{
                              params::Array( "add", params::Any( "", {} ) ),
                              params::Array( "area", params::Number( "" ), "[x0, y0, x1, y1] mm" ),
                              params::Boolean( "detail" ),
                              params::Array( "edit", params::Any( "", {} ) ),
                              params::Strings( "kinds" ),
                              params::Array( "move_by", params::Number( "" ), "[dx, dy] mm" ),
                              params::Array( "remove", params::Any( "", {} ) ),
                              params::Boolean( "remove_selected" ),
                              params::String( "sheet" ) }} );

    aTools.push_back( { "sch_wire",
            "Draw a wire through points [[x, y], ...] (mm, snapped to the 1.27 mm grid), one segment "
            "per pair; give corner points for right angles. A point on a pin, label or wire connects "
            "there: junction dots are added where three or more meet and wires it lands on are split. "
            "Use it for readable schematics; sch_connect (stub + label) needs no routing. Returns the "
            "net the wire is on and its pins.", json::object(),
            [&aIpc]( const json& a )
            {
                ks::SchWire req;
                req.set_sheet( str( a, "sheet" ) );

                for( const json& p : a.value( "points", json::array() ) )
                {
                    if( !p.is_array() || p.size() != 2 || !p[0].is_number() || !p[1].is_number() )
                        return fail( "points: [[x, y], [x, y], ...] in mm" );

                    ks::SchPoint* pt = req.add_points();
                    pt->set_x( p[0].get<double>() );
                    pt->set_y( p[1].get<double>() );
                }

                ks::SchWireResponse r;
                std::string         err;

                if( !aIpc.Call( req, r, err ) )
                    return fail( err );

                std::string t = std::to_string( r.segments() ) + " segment(s), " + std::to_string( r.junctions() )
                                + " junction(s)";

                if( !r.net().empty() )
                {
                    t += "; net " + r.net() + ":";

                    for( const std::string& p : r.pins() )
                        t += " " + p;
                }

                if( !r.note().empty() )
                    t += "\n  " + r.note();

                return TOOL_RESULT{ t, false };
            }, "", std::vector<params::PARAM>{
                              params::Array( "points", params::Array( "", params::Number( "" ) ) ).Required(),
                              params::String( "sheet" ) }} );

    aTools.push_back( { "run_erc",
            "Electrical Rules Check on the schematic as it is now (unsaved edits included): pins of "
            "different drivers on one net, power inputs not driven (a PWR_FLAG or a regulator output "
            "is missing), unconnected pins, labels on one pin only, duplicate references... Errors "
            "listed, warnings counted (warnings=true lists them too).", json::object(),
            [&aIpc]( const json& a )
            {
                ks::SchRunErc req;
                req.set_include_warnings( a.value( "warnings", a.value( "include_warnings", false ) ) );   // (run_drc's name)

                ks::SchErcResponse r;
                std::string        err;

                if( !aIpc.Call( req, r, err ) )
                    return fail( err );

                std::string t = "ERC: " + std::to_string( r.errors() ) + " error(s), " + std::to_string( r.warnings() )
                                + " warning(s)";

                std::map<std::string, int> byType;

                for( const ks::SchErcViolation& v : r.violations() )
                    byType[v.type()]++;

                if( !byType.empty() )
                {
                    t += " (";
                    bool first = true;

                    for( const auto& [type, n] : byType )
                    {
                        t += std::string( first ? "" : ", " ) + type + " " + std::to_string( n );
                        first = false;
                    }

                    t += ")";
                }

                int shown = 0;

                for( const ks::SchErcViolation& v : r.violations() )
                {
                    if( ++shown > 40 )
                    {
                        t += "\n  ... " + std::to_string( r.violations_size() - 40 ) + " more";
                        break;
                    }

                    t += "\n  " + v.severity() + " " + v.type() + ": " + v.description();

                    if( !v.sheet().empty() && v.sheet() != "/" )
                        t += " [" + v.sheet() + "]";

                    for( const std::string& item : v.items() )
                        t += "\n    " + item;
                }

                auto names = []( const auto& aList )
                {
                    std::string l;

                    for( const std::string& n : aList )
                        l += ( l.empty() ? "" : ", " ) + n;

                    return l;
                };

                if( !r.ignored().empty() )
                    t += "\n  ignored by the project's ERC settings: " + names( r.ignored() );

                if( !r.ignored_default().empty() )
                    t += "\n  ignored by KiCad's defaults: " + names( r.ignored_default() );

                return TOOL_RESULT{ t, false };
            }, "", std::vector<params::PARAM>{
                              params::Boolean( "include_warnings", "the same as warnings" ).Advanced(),
                              params::Boolean( "warnings" ) }} );

    aTools.push_back( { "audit",
            "Design review by rules, for you to judge (not a sign-off). Schematic: decoupling (each IC "
            "power pin with a capacitor from its net to ground; on the board, how far the nearest one is, "
            "flagged beyond max_decap_mm, default 5), power (every supply net has a source: power "
            "output, regulator or connector, else a PWR_FLAG), ESD (connector nets without a TVS / ESD "
            "part), nets with one pin only. Board: currents {\"VCC\": 1.5} (A) checks each net's "
            "narrowest track per layer against IPC-2221 (temp_rise, default 10 C; the stackup's copper); "
            "voltages {\"VPP\": 13} (V; nets named like +12V or 3V3 are read from the name, others "
            "count as 0 V) checks the closest copper of other nets per layer against IPC-2221B table 6-1; "
            "silkscreen text over pads and overlapping references; nets without a test point; "
            "track corners under 90 degrees outside pads and vias (track_angle: places, no verdict); "
            "connector openings (mouth: J* P* CN* USB*, or mouth_refs globs): which way each opens, its "
            "front's distance to the board edge it faces, the parts in front of it (before the edge), "
            "a guess from the pads alone is said to be one and not measured, "
            "\"opening unknown\" when the footprint does not tell; mouth_edge_mm / mouth_clear_mm make "
            "warnings. Reference "
            "planes (refill zones first): along each signal track, plane splits and stretches with no "
            "plane under it (plane); at each via that changes planes, the nearest return via of the "
            "plane net, the nearest on the other side, BGA fields, or the capacitor between different "
            "plane nets (return_via); slots in the planes where the clearance holes of vias / pads in a row run "
            "together (plane_slot: 2 mm or more; length, width, holes, layers, the signal nets across it, those crossed first; plane_limit rows, "
            "limit plane_slot {plane net glob: mm}, e.g. {\"GND\": 5}; plane_web 0.5: rows with thin copper left between the holes too, "
            "as a row of test points; board_render marks show the place). Without limits: an overview, no verdicts (by default one line "
            "each with the worst net; plane_limit n, plane_nets [globs] or pairs_only true list nets "
            "and pairs, worst first). You set the limits by net glob in mm (a count line per rule, "
            "passing or not, the tightest first, then its worst), e.g. "
            "return_via {\"*PCIE*\": 1.0, \"*DDR*\": 2, \"*\": 3}, plane_gap {\"*USB*\": 0.5}, "
            "two_sided [\"*PCIE*\"] (G-S-S-G), bga_return_via_mm; plane_nets [globs] / pairs_only pick "
            "the nets (default: tracks, no zone, no supply name). Diff pairs (diff_pair; X+/X-, X_P/X_N): "
            "both lengths as KiCad's net inspector and the skew, the gap to the partner where coupled "
            "(target: the net class's diff pair gap, else the pair's median), uncoupled track, vias; "
            "header only by default, rows with length_limit n or length_nets [globs] (which also lists "
            "those nets' lengths). Limits by glob in mm: skew {\"*USB*\": 0.15}, uncoupled "
            "{\"*\": 5}, pair_gap (tolerance) {\"*\": 0.02}; length_match {\"*DDR_DQ*\": 0.5} "
            "(each glob a group, a pair as its mean; says what each short net needs), max_length / "
            "min_length {glob: mm}. A dead-end branch to a TVS / ESD part (by value, footprint, description; D* that are "
            "not LEDs; through vias too) is left out of lengths, skew, uncoupled and pair order, and named; stub_parts [ref globs] names those parts instead, "
            "keep_stubs=true counts them (as KiCad's net inspector). Checks only: the human tunes on the desktop. DC IR drop (ir_drop) per "
            "supply rail (not ground unless in ir_nets): the zone fills, tracks and via barrels as a "
            "resistor network from the source pads to the loads; the drop at the worst load (per A "
            "unless currents gives the rail's A), where the loss is (tracks / planes / vias), the "
            "busiest via, the most loaded track. The source is guessed (an output pin, else an "
            "inductor, else a connector) and said; ir_source {\"+3V3\": \"U1.5\"} sets it, ir_loads "
            "{\"+3V3\": \"U5:0.8,U7\"} the loads (default: the rail's ICs, split per part). Header only "
            "by default; rows with ir_limit n or ir_nets [globs]; ir_mesh_mm for a finer mesh than a big pour gets "
            "(rows say the mesh). Limits: ir_drop {glob: mV}, "
            "via_current {glob: A}. Crosstalk pre-screen (crosstalk): signal tracks of two nets side by side "
            "on one layer with an edge gap under 3H (H: the dielectric to the nearest plane, as impedance takes it; "
            "xtalk_spacing sets the multiple), per net pair the length, per layer, and the closest gap "
            "(diff pair partners together and supplies left out; a pair is one name). Header only by "
            "default; rows with xtalk_limit n or xtalk_nets [globs]. Limits: xtalk_length {glob: mm} "
            "(a pair takes the tightest glob of its nets). Impedance along the line (impedance): each signal "
            "track piece by piece from its width, its layer and the copper over / under that spot (a pour "
            "on a signal layer between is the plane there; none: off plane), a diff pair's Zdiff at its gap "
            "there; the nets that vary most from their own main Z. Header only by default; rows with "
            "z_limit n or z_nets [globs]. Targets: z_target {glob: ohm} (Z0 of nets), z_diff_target "
            "{glob: ohm} (Zdiff of pairs), z_tolerance (%, default 10), z_off_mm (default 1). "
            "Run run_erc and run_drc too. sections [\"drc\", \"unrouted\", \"impedance\", ...] gives only those (the header line always, counting only the sections shown; diff_pair brings length along; drc: a full DRC's counts, unrouted: the unrouted connections per net), e.g. while routing.", json::object(),
            [&aIpc]( const json& a )
            {
                kicadd::board::BoardAudit boardReq;

                // (the parameter table checked every value: types, units, ranges)
                auto numbers = [&]( const char* aKey, google::protobuf::Map<std::string, double>* aOut )
                {
                    const json m = a.value( aKey, json::object() );   // (a copy: items() of a temporary dangles)

                    for( const auto& [k, v] : m.items() )
                        ( *aOut )[k] = v.get<double>();
                };
                auto strings = [&]( const char* aKey, google::protobuf::Map<std::string, std::string>* aOut )
                {
                    const json m = a.value( aKey, json::object() );

                    for( const auto& [k, v] : m.items() )
                        ( *aOut )[k] = v.get<std::string>();
                };
                auto globs = [&]( const char* aKey, google::protobuf::RepeatedPtrField<std::string>* aOut )
                {
                    const json l = a.value( aKey, json::array() );

                    for( const json& n : l )
                        *aOut->Add() = n.get<std::string>();
                };

                numbers( "currents", boardReq.mutable_currents() );
                numbers( "voltages", boardReq.mutable_voltages() );
                numbers( "skew", boardReq.mutable_skew() );
                numbers( "uncoupled", boardReq.mutable_uncoupled() );
                numbers( "pair_gap", boardReq.mutable_pair_gap() );
                numbers( "length_match", boardReq.mutable_length_match() );
                numbers( "max_length", boardReq.mutable_max_length() );
                numbers( "min_length", boardReq.mutable_min_length() );
                numbers( "ir_drop", boardReq.mutable_ir_drop() );
                numbers( "via_current", boardReq.mutable_via_current() );
                numbers( "xtalk_length", boardReq.mutable_xtalk_length() );
                numbers( "z_target", boardReq.mutable_z_target() );
                numbers( "z_diff_target", boardReq.mutable_z_diff_target() );
                numbers( "plane_gap", boardReq.mutable_plane_gap() );
                numbers( "plane_slot", boardReq.mutable_plane_slot() );
                numbers( "return_via", boardReq.mutable_return_via() );
                strings( "ir_source", boardReq.mutable_ir_source() );
                strings( "ir_loads", boardReq.mutable_ir_loads() );
                globs( "length_nets", boardReq.mutable_length_nets() );
                globs( "ir_nets", boardReq.mutable_ir_nets() );
                globs( "xtalk_nets", boardReq.mutable_xtalk_nets() );
                globs( "z_nets", boardReq.mutable_z_nets() );
                globs( "plane_nets", boardReq.mutable_plane_nets() );
                globs( "two_sided", boardReq.mutable_two_sided() );
                globs( "stub_parts", boardReq.mutable_stub_parts() );
                boardReq.set_keep_stubs( a.value( "keep_stubs", false ) );

                if( a.contains( "temp_rise" ) )
                    boardReq.set_temp_rise( a["temp_rise"].get<double>() );

                if( a.contains( "xtalk_spacing" ) )
                    boardReq.set_xtalk_spacing( a["xtalk_spacing"].get<double>() );

                if( a.contains( "z_tolerance" ) )
                    boardReq.set_z_tolerance( a["z_tolerance"].get<double>() );

                if( a.contains( "z_off_mm" ) )
                    boardReq.set_z_off_mm( a["z_off_mm"].get<double>() );

                if( a.contains( "ir_mesh_mm" ) )
                    boardReq.set_ir_mesh_mm( a["ir_mesh_mm"].get<double>() );

                if( a.contains( "bga_return_via_mm" ) )
                    boardReq.set_bga_return_via_mm( a["bga_return_via_mm"].get<double>() );

                for( const json& g : a.value( "mouth_refs", json::array() ) )
                    boardReq.add_mouth_refs( g.get<std::string>() );

                boardReq.set_mouth_edge_mm( a.value( "mouth_edge_mm", 0.0 ) );
                boardReq.set_mouth_clear_mm( a.value( "mouth_clear_mm", 0.0 ) );

                boardReq.set_pairs_only( a.value( "pairs_only", false ) );
                boardReq.set_length_limit( a.value( "length_limit", 0 ) );
                boardReq.set_ir_limit( a.value( "ir_limit", 0 ) );
                boardReq.set_xtalk_limit( a.value( "xtalk_limit", 0 ) );
                boardReq.set_z_limit( a.value( "z_limit", 0 ) );
                boardReq.set_plane_limit( a.value( "plane_limit", 0 ) );
                boardReq.set_plane_web( a.value( "plane_web", 0.0 ) );

                ks::SchAudit           req;
                ks::SchAuditResponse   r;
                std::string            err, schErr, boardErr;
                const bool             haveSch = aIpc.Call( req, r, schErr );

                kicadd::board::BoardAuditResponse br;
                const bool                        haveBoard = aIpc.Call( boardReq, br, boardErr );

                if( !haveSch && !haveBoard )
                    return fail( schErr );

                const double limit = a.contains( "max_decap_mm" ) && a["max_decap_mm"].is_number()
                                             ? a["max_decap_mm"].get<double>()
                                             : 5.0;

                // On the board: the nearest decoupling cap of each IC power pin
                std::map<std::string, std::pair<double, double>> pads;
                std::set<std::string>                            asked;
                bool                                             board = haveBoard;

                for( const ks::SchDecapPair& d : r.decaps() )
                {
                    if( !board || !asked.insert( d.net() ).second )
                        continue;

                    kicadd::board::QueryNet q;
                    q.set_net( d.net() );
                    q.set_limit( 2000 );
                    kicadd::board::QueryResponse qr;

                    if( !aIpc.Call( q, qr, err ) )
                    {
                        board = false;
                        break;
                    }

                    for( const auto& item : qr.items() )
                    {
                        if( item.kind() == kicadd::board::IK_PAD )
                            pads[item.handle()] = { item.pos().x() / 1e6, item.pos().y() / 1e6 };
                    }
                }

                std::map<std::string, std::pair<double, std::string>> nearest;   // IC pin -> mm, cap

                for( const ks::SchDecapPair& d : r.decaps() )
                {
                    auto a1 = pads.find( d.ic() ), a2 = pads.find( d.cap() );

                    if( a1 == pads.end() || a2 == pads.end() )
                        continue;

                    double dist = std::hypot( a1->second.first - a2->second.first, a1->second.second - a2->second.second );
                    auto   it = nearest.find( d.ic() );

                    if( it == nearest.end() || dist < it->second.first )
                        nearest[d.ic()] = { dist, d.cap().substr( 0, d.cap().find( '.' ) ) };
                }

                // sections: only these (the header line always); drc / unrouted: a full DRC's
                // counts and the nets most left unrouted (the routing phase's three questions).
                // diff_pair brings length along: length_match / max_length / length_limit rows
                // are diff pair arguments. The header counts only the sections shown.
                std::set<std::string> only;

                for( const json& s : a.value( "sections", json::array() ) )
                {
                    if( s.is_string() )
                        only.insert( s.get<std::string>() );
                }

                const bool onlyDiffPair = only.count( "diff_pair" ) > 0;

                if( onlyDiffPair )
                    only.insert( "length" );

                auto shown = [&]( const std::string& c ) { return only.empty() || only.count( c ) > 0; };

                int warnings = 0, infos = 0;
                std::string body;
                std::map<std::string, std::string> byCat;

                for( const ks::SchAuditFinding& f : r.findings() )
                {
                    if( shown( f.category() ) )
                        ( f.severity() == "warning" ? warnings : infos )++;

                    byCat[f.category()] += "\n  " + f.severity() + ": " + f.message();
                }

                for( const kicadd::board::BoardAuditFinding& f : br.findings() )
                {
                    if( shown( f.category() ) )
                        ( f.severity() == "warning" ? warnings : infos )++;

                    byCat[f.category()] += "\n  " + f.severity() + ": " + f.message();
                }

                std::string far;
                int         farCount = 0;

                for( const auto& [pin, d] : nearest )
                {
                    if( d.first > limit )
                    {
                        farCount++;
                        far += "\n  warning: " + pin + ": nearest decoupling cap " + d.second + " is "
                               + num( d.first ) + " mm away (pad to pad; max " + num( limit ) + ")";
                    }
                }

                if( shown( "decoupling" ) )
                    warnings += farCount;

                std::string t = "audit: " + std::to_string( warnings ) + " warning(s), " + std::to_string( infos ) + " note(s)";

                if( haveSch )
                    t += "; " + std::to_string( r.ics() ) + " IC(s), " + std::to_string( r.power_nets() ) + " supply net(s), "
                         + std::to_string( r.connectors() ) + " connector(s)";
                else
                    t += "; no schematic (" + schErr + "): board checks only";

                if( haveBoard )
                    t += "; board: " + num( br.outer_copper_um() ) + " um outer copper"
                         + ( br.inner_copper_um() > 0 ? ", " + num( br.inner_copper_um() ) + " um inner" : std::string() )
                         + ", " + std::to_string( br.silk_checked() ) + " silkscreen items, "
                         + std::to_string( br.test_points() ) + " test point(s)"
                         + ( br.plane_nets() > 0
                                     ? ", " + std::to_string( br.plane_nets() ) + " signal net(s) checked against their planes ("
                                               + num( br.plane_covered_mm() ) + " of " + num( br.plane_track_mm() )
                                               + " mm of track over a plane, " + std::to_string( br.plane_vias() )
                                               + " via(s) changing planes)"
                                     : std::string() );
                else
                    t += "; no board (" + boardErr + "): schematic checks only";

                static const std::vector<std::string> CATS = { "decoupling", "power", "esd", "net", "current", "voltage",
                                                               "silk", "testpoint", "track_angle", "mouth", "plane", "plane_slot", "return_via", "diff_pair",
                                                               "length", "ir_drop", "crosstalk", "impedance" };

                for( const std::string& s : only )
                {
                    if( s != "drc" && s != "unrouted" && std::find( CATS.begin(), CATS.end(), s ) == CATS.end() )
                    {
                        std::string names = "drc, unrouted";

                        for( const std::string& c : CATS )
                            names += ", " + c;

                        return TOOL_RESULT{ "sections: no section " + s + "; they are: " + names, true };
                    }
                }

                for( const std::string& catName : CATS )
                {
                    const char* cat = catName.c_str();

                    if( !only.empty() && !only.count( catName ) )
                        continue;

                    std::string extra = std::string( cat ) == "decoupling" ? far : "";

                    if( byCat.count( cat ) || !extra.empty() )
                        t += "\n" + std::string( cat ) + ":" + byCat[cat] + extra;
                    else if( haveBoard && std::string( cat ) == "silk" && br.silk_checked() > 0 )
                        t += "\nsilk: clean (no text over an exposed pad, on another text or past the board edge; "
                             "the glyphs judged, not their boxes)";
                }

                if( haveBoard && ( only.count( "drc" ) || only.count( "unrouted" ) ) )
                {
                    DRC_REPORT  drc;
                    std::string drcErr;

                    if( !RunFullDrc( aIpc, drc, drcErr ) )
                    {
                        t += "\ndrc: not run (" + drcErr + ")";
                    }
                    else
                    {
                        if( only.count( "drc" ) )
                        {
                            int         e = 0, w = 0;
                            std::string types;

                            for( const auto& [k, n] : drc.errors )
                            {
                                e += n;
                                types += ( types.empty() ? "" : ", " ) + k + " " + std::to_string( n );
                            }

                            for( const auto& [k, n] : drc.warnings )
                                w += n;

                            t += "\ndrc:\n  " + std::to_string( e ) + " error(s)" + ( types.empty() ? "" : " (" + types + ")" ) + ", "
                                 + std::to_string( w ) + " warning(s) (run_drc lists them; zones as filled: refill_zones first)";
                        }

                        if( only.count( "unrouted" ) )
                        {
                            std::map<std::string, int> perNet;
                            int                        total = 0;

                            for( const DRC_ENTRY& en : drc.entries )
                            {
                                if( en.type == "unconnected_items" )
                                {
                                    perNet[en.netA.empty() ? en.netB : en.netA]++;
                                    total++;
                                }
                            }

                            std::vector<std::pair<std::string, int>> rows( perNet.begin(), perNet.end() );
                            std::sort( rows.begin(), rows.end(), []( const auto& x, const auto& y ) { return x.second > y.second; } );
                            std::string list;

                            for( size_t i = 0; i < rows.size() && i < 12; ++i )
                                list += ( list.empty() ? "" : ", " ) + rows[i].first + " " + std::to_string( rows[i].second );

                            t += "\nunrouted:\n  " + std::to_string( total ) + " connection(s) on " + std::to_string( rows.size() )
                                 + " net(s)" + ( list.empty() ? "" : ": " + list + ( rows.size() > 12 ? ", ..." : "" ) );
                        }
                    }
                }

                if( !nearest.empty() && ( only.empty() || only.count( "decoupling" ) ) )
                {
                    double worst = 0;

                    for( const auto& [pin, d] : nearest )
                        worst = std::max( worst, d.first );

                    t += "\non the board: " + std::to_string( nearest.size() ) + " IC power pin(s) measured, farthest "
                         "decoupling cap " + num( worst ) + " mm";
                }
                else if( r.decaps_size() > 0 && ( only.empty() || only.count( "decoupling" ) ) )
                {
                    t += "\nnot on a board yet (sync_pcb) or no board open: cap distances not measured";
                }

                return TOOL_RESULT{ t, false };
            }, "", std::vector<params::PARAM>{
                              params::Number( "bga_return_via_mm" ).Unit( "mm" ).Range( 0 ).Advanced(),
                              params::Map( "currents", params::Number( "", "", "A" ).Range( 0 ), "net -> A" ),
                              params::Map( "ir_drop", params::Number( "", "", "mV" ).Range( 0 ), "net glob -> mV" ),
                              params::Integer( "ir_limit" ).Range( 0 ).Advanced(),
                              params::Map( "ir_loads", params::String( "" ), "net glob -> \"U5:0.5,U7\" (A per part)" ),
                              params::Number( "ir_mesh_mm", "cell size (default 0.1, coarser on big pours)" ).Unit( "mm" ).Positive().Advanced(),
                              params::Strings( "ir_nets" ),
                              params::Map( "ir_source", params::String( "" ), "net glob -> \"U1\" / \"U1.5,U1.6\"" ),
                              params::Integer( "length_limit" ).Range( 0 ).Advanced(),
                              params::Map( "length_match", params::Number( "", "", "mm" ).Range( 0 ), "net glob -> mm" ),
                              params::Strings( "length_nets" ),
                              params::Number( "max_decap_mm" ).Unit( "mm" ).Positive().Advanced(),
                              params::Number( "mouth_clear_mm", "a part this near in front: warning" ).Unit( "mm" ).Positive().Advanced(),
                              params::Number( "mouth_edge_mm", "front farther from the edge: warning" ).Unit( "mm" ).Range( 0 ).Advanced(),
                              params::Strings( "mouth_refs", "connector ref globs (default J* P* CN* USB*)" ).Advanced(),
                              params::Map( "max_length", params::Number( "", "", "mm" ).Range( 0 ), "net glob -> mm" ),
                              params::Map( "min_length", params::Number( "", "", "mm" ).Range( 0 ), "net glob -> mm" ),
                              params::Map( "pair_gap", params::Number( "", "", "mm" ).Range( 0 ), "net glob -> mm tolerance" ),
                              params::Boolean( "pairs_only" ),
                              params::Map( "plane_gap", params::Number( "", "", "mm" ).Range( 0 ), "net glob -> mm" ),
                              params::Integer( "plane_limit" ).Range( 0 ).Advanced(),
                              params::Map( "plane_slot", params::Number( "", "", "mm" ).Range( 0 ), "plane net glob -> mm" ).Advanced(),
                              params::Number( "plane_web", "plane_slot: up to this much copper between the holes still joins them" ).Unit( "mm" ).Range( 0, 5 ).Advanced(),
                              params::Strings( "plane_nets" ),
                              params::Map( "return_via", params::Number( "", "", "mm" ).Range( 0 ), "net glob -> mm" ),
                              params::Strings( "sections", "only these, e.g. [\"drc\", \"unrouted\"]" ),
                              params::Map( "skew", params::Number( "", "", "mm" ).Range( 0 ), "net glob -> mm" ),
                              params::Strings( "stub_parts", "ref globs: protection parts (default: TVS / ESD)" ).Advanced(),
                              params::Boolean( "keep_stubs", "count branches to protection parts too" ).Advanced(),
                              params::Number( "temp_rise", "C over ambient (10)" ).Unit( "°C" ).Positive().Default( 10 ).Advanced(),
                              params::Strings( "two_sided" ),
                              params::Map( "uncoupled", params::Number( "", "", "mm" ).Range( 0 ), "net glob -> mm" ),
                              params::Map( "via_current", params::Number( "", "", "A" ).Range( 0 ), "net glob -> A per via" ),
                              params::Map( "voltages", params::Number( "", "", "V" ), "net -> V" ),
                              params::Map( "xtalk_length", params::Number( "", "", "mm" ).Range( 0 ), "net glob -> mm coupled" ),
                              params::Integer( "xtalk_limit" ).Range( 0 ).Advanced(),
                              params::Strings( "xtalk_nets" ),
                              params::Number( "xtalk_spacing", "the gap limit in H (default 3)" ).Positive().Default( 3 ),
                              params::Map( "z_diff_target", params::Number( "", "", "Ω" ).Positive(), "diff pair glob -> ohm (Zdiff)" ),
                              params::Integer( "z_limit" ).Range( 0 ).Advanced(),
                              params::Strings( "z_nets" ),
                              params::Number( "z_off_mm", "mm off target allowed (default 1)" ).Unit( "mm" ).Positive().Default( 1 ),
                              params::Map( "z_target", params::Number( "", "", "Ω" ).Positive(), "net glob -> ohm (Z0)" ),
                              params::Number( "z_tolerance", "percent (default 10)" ).Unit( "%" ).Positive().Default( 10 ) }} );

    aTools.push_back( { "lib_create_symbol",
            "Make a box symbol from a pin list and save it to the project library \"kicadd\" "
            "(kicadd.kicad_sym, added to sym-lib-table on first use); then sch_add_part lib_id "
            "\"kicadd:<name>\". pins: [{number, name, type, side}], type input / output / "
            "bidirectional / tri_state / passive / power_in / power_out / open_collector / no_connect "
            "(default passive), side left / right / top / bottom (default: inputs and power inputs left, "
            "the rest right; in the order given, top to bottom). Prefer lcsc_fetch / sch_add_part lcsc "
            "when the part is at LCSC.", json::object(),
            [&aIpc]( const json& a )
            {
                ks::SchCreateSymbol req;
                req.set_name( str( a, "name" ) );
                req.set_reference( str( a, "reference" ) );
                req.set_value( str( a, "value" ) );
                req.set_footprint( str( a, "footprint" ) );
                req.set_datasheet( str( a, "datasheet" ) );
                req.set_description( str( a, "description" ) );
                req.set_lcsc( str( a, "lcsc" ) );
                req.set_manufacturer( str( a, "manufacturer" ) );
                req.set_mfr_part( str( a, "mfr_part" ) );
                req.set_replace( a.value( "replace", false ) );

                for( const json& p : a.value( "pins", json::array() ) )
                {
                    if( !p.is_object() )
                        return fail( "pins: [{\"number\": \"1\", \"name\": \"VCC\", \"type\": \"power_in\"}, ...]" );

                    ks::SchSymbolPin* pin = req.add_pins();
                    pin->set_number( p.contains( "number" ) && p["number"].is_number() ? std::to_string( p["number"].get<int>() )
                                                                                       : str( p, "number" ) );
                    pin->set_name( str( p, "name" ) );
                    pin->set_type( str( p, "type" ) );
                    pin->set_side( str( p, "side" ) );
                    pin->set_hidden( p.value( "hidden", false ) );
                }

                ks::SchCreateSymbolResponse r;
                std::string                 err;

                if( !aIpc.Call( req, r, err ) )
                    return fail( err );

                std::string t = "made " + r.lib_id() + ": " + std::to_string( r.pins() ) + " pins, body "
                                + num( r.width() ) + " x " + num( r.height() ) + " mm, in " + r.file()
                                + ( r.registered() ? " (kicadd added to sym-lib-table)" : "" );

                if( !r.note().empty() )
                    t += "\n  " + r.note();

                return TOOL_RESULT{ t, false };
            }, "", std::vector<params::PARAM>{
                              params::String( "datasheet" ),
                              params::String( "description" ),
                              params::String( "footprint" ),
                              params::String( "lcsc" ),
                              params::String( "manufacturer" ),
                              params::String( "mfr_part", "its part number" ),
                              params::String( "name" ).Required(),
                              params::Array( "pins", params::Object( "",
                                      { params::Boolean( "hidden" ),
                                      params::String( "name" ),
                                      params::String( "number" ).Required(),
                                      params::String( "side" ),
                                      params::String( "type" ) } ) ).Required(),
                              params::String( "reference", "prefix, default U" ),
                              params::Boolean( "replace" ),
                              params::String( "value" ) }} );

    aTools.push_back( { "lib_create_footprint",
            "Make a footprint for a common package from a few numbers, saved to the project library "
            "\"kicadd\" (kicadd.pretty, added to fp-lib-table on first use): kind chip (size 0201..2512, "
            "prefix R/C/L/LED), sot23 (pins 3/5/6), soic (pins, pitch 1.27, body 3.9 or 7.5), so (pins, "
            "pitch, body, span: TSSOP / MSOP), qfn (pins, pitch, body, ep), qfp (pins, pitch, body, span), "
            "header (pins, rows 1/2, pitch). Pads by IPC-7351-like margins on nominal leads; check them "
            "against the datasheet's land pattern. Odd shapes: the Footprint Editor.", json::object(),
            [&aIpc]( const json& a )
            {
                kicadd::board::FpCreate req;
                req.set_kind( str( a, "kind" ) );
                req.set_size( a.contains( "size" ) && a["size"].is_number() ? std::to_string( a["size"].get<int>() )
                                                                            : str( a, "size" ) );

                if( req.size().size() == 3 )     // 402 -> 0402
                    req.set_size( "0" + req.size() );

                req.set_prefix( str( a, "prefix" ) );
                req.set_pins( a.value( "pins", 0 ) );
                req.set_pitch( a.value( "pitch", 0.0 ) );
                req.set_body( a.value( "body", 0.0 ) );
                req.set_span( a.value( "span", 0.0 ) );
                req.set_ep( a.value( "ep", 0.0 ) );
                req.set_rows( a.value( "rows", 1 ) );
                req.set_name( str( a, "name" ) );
                req.set_replace( a.value( "replace", false ) );

                kicadd::board::FpCreateResponse r;
                std::string                     err;

                if( !aIpc.Call( req, r, err ) )
                    return fail( err );

                std::string t = "made " + r.lib_id() + ": " + std::to_string( r.pads() ) + " pads, courtyard "
                                + num( r.courtyard().x() / 1e6 ) + " x " + num( r.courtyard().y() / 1e6 ) + " mm"
                                + ( r.registered() ? " (kicadd added to fp-lib-table)" : "" )
                                + "; use it as footprint \"" + r.lib_id() + "\"";

                if( !r.note().empty() )
                    t += "\n  " + r.note();

                return TOOL_RESULT{ t, false };
            }, "", std::vector<params::PARAM>{
                              params::Number( "body" ).Unit( "mm" ).Positive(),
                              params::Number( "ep" ).Unit( "mm" ).Range( 0 ),
                              params::String( "kind" ).Required(),
                              params::String( "name" ),
                              params::Integer( "pins" ).Range( 1 ),
                              params::Number( "pitch" ).Unit( "mm" ).Positive(),
                              params::String( "prefix" ),
                              params::Boolean( "replace" ),
                              params::Integer( "rows" ).Range( 1 ),
                              params::Any( "size", { "string", "number" } ).Doc( "\"0402\" or 402, \"SOD-123\" ..." ),
                              params::Number( "span" ).Unit( "mm" ).Positive() }} );

    aTools.push_back( { "lib_register",
            "Add a library that is already on disk to the project: a symbol library (.kicad_sym) to "
            "sym-lib-table, a footprint library (.pretty folder) to fp-lib-table, so sch_add_part / "
            "add_footprint can use \"Nickname:Item\". path absolute or relative to the project; nickname "
            "defaults to the file name.", json::object(),
            [&aIpc]( const json& a )
            {
                ks::RegisterLibrary req;
                req.set_path( str( a, "path" ) );
                req.set_nickname( str( a, "nickname" ) );

                ks::RegisterLibraryResponse r;
                std::string                 err;

                if( !aIpc.Call( req, r, err ) )
                    return fail( err );

                std::string t = std::string( r.added() ? "added " : "" ) + r.nickname() + " -> " + r.uri() + " in "
                                + r.table() + " (" + std::to_string( r.items() )
                                + ( r.table() == "sym-lib-table" ? " symbol(s))" : " footprint(s))" );

                if( !r.note().empty() )
                    t += "\n  " + r.note();

                return TOOL_RESULT{ t, false };
            }, "", std::vector<params::PARAM>{
                              params::String( "nickname" ),
                              params::String( "path" ).Required() }} );

    aTools.push_back( { "sch_set_fields",
            "Change parts' fields and attributes as one edit (all units; undo {target: schematic} takes it back; "
            "sync_pcb carries it to the board). parts: {\"R1\": {\"Value\": \"10k\", \"LCSC\": "
            "\"C25804\", \"Footprint\": \"Lib:Name\", \"dnp\": true}}, or refs [...] with set {...} "
            "for the same change on many. Value, Footprint, Datasheet, Description are the symbol's own "
            "fields; any other name is a user field (added hidden when missing; null removes it). "
            "Reference renumbers the part, all its units: {\"U3\": {\"Reference\": \"U7\"}} (to a free "
            "reference; sync_pcb then renames its footprint). Attributes: dnp, exclude_from_bom, exclude_from_board, exclude_from_sim, exclude_from_pos "
            "(true / false). Refs that are not found are listed; the other parts are changed anyway. "
            "A part in a sheet file used more than once: its fields change in every instance (the "
            "reply lists them); Reference and the attributes are per instance.", json::object(),
            [&aIpc]( const json& a )
            {
                ks::SchSetFields req;
                std::string      bad;

                auto add = [&]( const std::string& aRef, const json& aSet )
                {
                    ks::SchFieldEdit* e = req.add_parts();
                    e->set_ref( aRef );

                    for( const auto& [rawKey, v] : aSet.items() )
                    {
                        // the attributes in any case when true / false ("DNP": true is dnp; beta.23)
                        std::string key = rawKey, lower = rawKey;
                        std::transform( lower.begin(), lower.end(), lower.begin(), ::tolower );

                        if( v.is_boolean() && ( lower == "dnp" || lower.rfind( "exclude_from_", 0 ) == 0 ) )
                            key = lower;

                        if( key == "dnp" || key.rfind( "exclude_from_", 0 ) == 0 )
                        {
                            if( !v.is_boolean() )
                            {
                                bad = key + " is true or false";
                                continue;
                            }

                            bool b = v.get<bool>();

                            if( key == "dnp" )                          e->set_dnp( b );
                            else if( key == "exclude_from_bom" )        e->set_exclude_from_bom( b );
                            else if( key == "exclude_from_board" )      e->set_exclude_from_board( b );
                            else if( key == "exclude_from_sim" )        e->set_exclude_from_sim( b );
                            else if( key == "exclude_from_pos" )        e->set_exclude_from_pos( b );
                            else                                        bad = "unknown attribute " + key;
                        }
                        else if( v.is_null() )
                        {
                            e->add_remove( key );
                        }
                        else if( v.is_string() )
                        {
                            ( *e->mutable_fields() )[key] = v.get<std::string>();
                        }
                        else if( v.is_number() )
                        {
                            ( *e->mutable_fields() )[key] = v.dump();
                        }
                        else
                        {
                            bad = key + ": a field's text is a string (null removes it); attributes are dnp, exclude_from_bom, "
                                        "exclude_from_board, exclude_from_sim, exclude_from_pos: true / false";
                        }
                    }
                };

                if( a.contains( "parts" ) && a["parts"].is_object() )
                {
                    for( const auto& [ref, set] : a["parts"].items() )
                    {
                        if( set.is_object() )
                            add( ref, set );
                    }
                }

                if( a.contains( "set" ) && a["set"].is_object() )
                {
                    for( const json& r : a.value( "refs", json::array() ) )
                    {
                        if( r.is_string() )
                            add( r.get<std::string>(), a["set"] );
                    }
                }

                if( !bad.empty() )
                    return fail( bad );

                if( req.parts().empty() )
                    return fail( "give parts {ref: {field: text}} or refs [...] with set {...}" );

                // a new (or no) LCSC number: the fields still naming the old part go with it, as
                // lcsc_match does (unless set in this same call)
                int rewritten = 0;

                for( ks::SchFieldEdit& e : *req.mutable_parts() )
                {
                    const bool cleared = std::find( e.remove().begin(), e.remove().end(), "LCSC" ) != e.remove().end();

                    if( !e.fields().count( "LCSC" ) && !cleared )
                        continue;

                    ks::SchGetPart     q;
                    ks::SchPartResponse part;
                    std::string        qerr;
                    q.set_ref( e.ref() );

                    if( !aIpc.Call( q, part, qerr ) )
                        continue;   // said by the edit itself

                    const std::string now = cleared ? std::string() : e.fields().at( "LCSC" );

                    if( now == part.symbol().lcsc() )
                        continue;

                    std::string mfr, description;

                    if( !now.empty() )
                    {
                        kb::LcscSearch         one;
                        kb::LcscSearchResponse lr;
                        std::string            serr;
                        one.add_lcsc( now );
                        one.set_live( -1 );

                        if( aIpc.Call( one, lr, serr ) && lr.hits_size() )
                        {
                            mfr = lr.hits( 0 ).mfr();
                            description = lr.hits( 0 ).description();
                        }
                    }

                    std::set<std::string> keep( e.remove().begin(), e.remove().end() );

                    for( const auto& [name, v] : e.fields() )
                        keep.insert( name );

                    std::map<std::string, std::string> fields( part.symbol().fields().begin(), part.symbol().fields().end() );
                    rewritten += rewriteOldPart( fields, part.symbol().lcsc(), now, mfr, description,
                                                 *e.mutable_fields(), keep );
                }

                // a diode / LED given another package: its pads against the symbol's A / K
                std::vector<std::string>                     polarity;
                std::map<std::string, kb::FetchLcscResponse> fetched;

                for( const ks::SchFieldEdit& e : req.parts() )
                {
                    if( !e.fields().count( "LCSC" ) && !e.fields().count( "Footprint" ) )
                        continue;

                    ks::SchGetPart      q;
                    ks::SchPartResponse part;
                    std::string         qerr;
                    q.set_ref( e.ref() );

                    if( !aIpc.Call( q, part, qerr ) )
                        continue;

                    const std::string lcsc = e.fields().count( "LCSC" ) ? e.fields().at( "LCSC" ) : part.symbol().lcsc();
                    const std::string fp = e.fields().count( "Footprint" ) ? e.fields().at( "Footprint" )
                                                                           : part.symbol().footprint();

                    if( std::string w = polarityWarning( aIpc, part.symbol(), lcsc, fp, fetched ); !w.empty() )
                        polarity.push_back( w );
                }

                ks::SchConnectResponse r;
                std::string            err;

                if( !aIpc.Call( req, r, err ) )
                    return fail( err );

                for( const std::string& w : polarity )
                    r.add_warnings( w );

                TOOL_RESULT res = connectResult( r, "part(s) changed" );

                if( rewritten && !res.isError )
                    res.text += "\n  " + std::to_string( rewritten ) + " field(s) of the old part rewritten with the "
                                "LCSC number (Supplier / Manufacturer Part, a Description or Datasheet naming the old one)";

                return res;
            }, "", std::vector<params::PARAM>{
                              params::Map( "parts", params::Map( "", params::Any( "", {} ) ) ).ItemSchema(),
                              params::Strings( "refs" ),
                              params::Map( "set", params::Any( "", {} ) ) }} );

    aTools.push_back( { "sch_render",
            "A picture (PNG) of one schematic sheet as it is now, to see what the coordinates do not "
            "show: overlapping parts or text, crossing wires, labels away from their wires, how the "
            "sheet reads. KiCad's own plot. refs are framed and labelled, nets drawn bright (wires, "
            "labels, pins); with either it zooms to them (zoom=false keeps the sheet) and picks the "
            "sheet of the first ref. sheet: a name or path (default the root); area [x0, y0, x1, y1] "
            "mm; frame=true the whole page with its title block (refs / nets still marked, no zoom). mm rulers on the top and left. size: "
            "pixels on the long side (default 1600). path also saves the PNG (relative: the project "
            "folder).", json::object(),
            [&aIpc]( const json& a )
            {
                ks::SchRender req;
                req.set_sheet( str( a, "sheet" ) );

                for( const char* key : { "refs", "nets" } )
                {
                    for( const json& v : a.value( key, json::array() ) )
                    {
                        if( v.is_string() )
                            ( std::string( key ) == "refs" ? req.add_refs( v.get<std::string>() )
                                                           : req.add_nets( v.get<std::string>() ) );
                    }
                }

                if( a.contains( "area" ) )
                {
                    const json& b = a["area"];

                    if( !b.is_array() || b.size() != 4
                        || !std::all_of( b.begin(), b.end(), []( const json& v ) { return v.is_number(); } ) )
                        return fail( "area is [x0, y0, x1, y1] in mm" );

                    for( const json& v : b )
                        req.add_area( v.get<double>() );
                }

                req.set_frame( a.value( "frame", false ) );
                req.set_zoom( a.value( "zoom", req.refs_size() + req.nets_size() > 0 && !req.frame() ) );
                req.set_size( a.value( "size", 0 ) );
                req.set_margin( a.value( "margin", 0.0 ) );
                req.set_path( str( a, "path" ) );

                if( std::string why = MissingFolder( req.path() ); !why.empty() )
                    return TOOL_RESULT{ why, true };

                ks::SchRenderResponse r;
                std::string           err;

                if( !aIpc.Call( req, r, err ) )
                    return fail( err );

                std::string t = "picture of " + r.sheet() + " " + std::to_string( r.width() ) + "x"
                                + std::to_string( r.height() ) + " px, " + num( r.mm_per_px() * 1000 ) + " um/px; x "
                                + num( r.area( 0 ) ) + " .. " + num( r.area( 2 ) ) + ", y " + num( r.area( 1 ) )
                                + " .. " + num( r.area( 3 ) ) + " mm (rulers on the top and left)";

                if( req.refs_size() )
                    t += "\nmagenta frames: the parts asked for";

                if( req.nets_size() )
                    t += "\nblue: the nets asked for (wires, labels, pins)";

                if( !r.note().empty() )
                    t += "\n" + r.note();

                for( const std::string& e : r.elsewhere() )
                    t += "\nelsewhere: " + e;

                if( !r.missing().empty() )
                {
                    t += "\nnot found:";

                    for( const std::string& m : r.missing() )
                        t += " " + m;
                }

                if( !r.path().empty() )
                    t += "\nsaved: " + r.path();

                TOOL_RESULT out{ t, false };
                out.image = r.png();
                return out;
            }, "", std::vector<params::PARAM>{
                              params::Array( "area", params::Number( "" ), "[x0, y0, x1, y1] mm" ),
                              params::Boolean( "frame" ),
                              params::Number( "margin", "mm around a zoom (5)" ).Unit( "mm" ).Range( 0 ),
                              params::Strings( "nets" ),
                              params::String( "path" ),
                              params::Strings( "refs" ),
                              params::String( "sheet" ),
                              params::Integer( "size" ).Range( 0 ),
                              params::Boolean( "zoom" ) }} );

    aTools.push_back( { "sch_export_pdf",
            "The whole schematic as one PDF for review or the fab's documents: every sheet in page "
            "order with its frame and title block, sheets linked (click a sheet symbol to go to it). "
            "From the schematic as it is now, unsaved edits included. path: default the project folder, "
            "<schematic name>.pdf (relative: the project folder); black_and_white for printing.", json::object(),
            [&aIpc]( const json& a )
            {
                ks::SchExportPdf req;
                req.set_path( str( a, "path" ) );
                req.set_black_and_white( a.value( "black_and_white", false ) );

                ks::SchExportPdfResponse r;
                std::string              err;

                if( !aIpc.Call( req, r, err ) )
                    return fail( err );

                std::string t = "schematic PDF: " + r.path() + " (" + std::to_string( r.pages_size() ) + " page(s))";

                for( const std::string& p : r.pages() )
                    t += "\n  page " + p;

                return TOOL_RESULT{ t + "\n", false };
            }, "", std::vector<params::PARAM>{
                              params::Boolean( "black_and_white" ),
                              params::String( "path" ) }} );

    aTools.push_back( { "simulate", SimulateDescription(), json::object(),
            [&aIpc]( const json& a ) { return Simulate( aIpc, a ); }, "", SimulateParams() } );

    aTools.push_back( { "sch_annotate",
            "Number the parts (the editor's Annotate). Parts without a number (\"R?\") get the first "
            "free one; reset=true numbers every part in scope again, in position order: order \"x\" "
            "(default: left to right, then down) or \"y\" (top to bottom, then right), page by page. "
            "Scope: all (default), sheet (a name or path, with the sheets below it) or refs. start: the "
            "first number (1); per_sheet \"100\" / \"1000\": page 2 gets R201.. / R2001... Units of a "
            "multi-unit part stay together; power symbols are not touched. dry_run lists the changes "
            "only. One schematic undo step. The board keeps the old references until sync_pcb (parts are "
            "matched by their UUID, so placement and routing stay).", json::object(),
            [&aIpc]( const json& a )
            {
                ks::SchAnnotate req;

                for( const json& v : a.value( "refs", json::array() ) )
                {
                    if( v.is_string() )
                        req.add_refs( v.get<std::string>() );
                }

                req.set_sheet( str( a, "sheet" ) );
                req.set_reset( a.value( "reset", false ) );
                req.set_order( str( a, "order" ) );
                req.set_start( a.value( "start", 0 ) );
                req.set_per_sheet( str( a, "per_sheet" ) );
                req.set_dry_run( a.value( "dry_run", false ) );

                ks::SchAnnotateResponse r;
                std::string             err;

                if( !aIpc.Call( req, r, err ) )
                    return fail( err );

                std::string t = std::string( r.dry_run() ? "dry run: " : "" ) + std::to_string( r.changes_size() )
                                + " part(s) " + ( r.dry_run() ? "would be " : "" ) + "renumbered of "
                                + std::to_string( r.checked() ) + " in scope";

                for( const std::string& c : r.changes() )
                    t += "\n  " + c;

                for( const std::string& n : r.notes() )
                    t += "\nnote: " + n;

                for( const std::string& e : r.errors() )
                    t += "\nproblem: " + e;

                if( !r.dry_run() && r.changes_size() )
                    t += "\nundo {target: schematic} takes it back; sync_pcb gives the board the new references";

                return TOOL_RESULT{ t + "\n", false };
            }, "", std::vector<params::PARAM>{
                              params::Boolean( "dry_run" ),
                              params::Enum( "order", { "x", "y" } ),
                              params::Enum( "per_sheet", { "100", "1000" } ),
                              params::Strings( "refs" ),
                              params::Boolean( "reset" ),
                              params::String( "sheet" ),
                              params::Integer( "start" ).Range( 0 ) }} );

    aTools.push_back( { "lcsc_match",
            "Find LCSC / JLCPCB numbers for the schematic's parts that have none, many at once: parts of "
            "the same value and footprint are one group; resistors, capacitors, inductors, ferrite beads "
            "(FB) and LEDs (colour in the value) in chip packages (0402, 0603, ...) are matched in the "
            "parts index (basic first, then preferred, then stock; the chosen one checked live), the "
            "others are listed. Dry run first: apply=true writes the LCSC fields as one schematic undo. pick "
            "{\"R1\": \"C25804\"} sets the part for R1's group instead (also for a group not matched). "
            "The value may carry the rating: \"100nF 50V X7R\", \"10k 1%\". refs limits it to some "
            "parts; replace=true matches parts that have a number already. Then sync_pcb.", json::object(),
            [&aIpc]( const json& a ) { return lcscMatch( aIpc, a ); }, "", std::vector<params::PARAM>{
                              params::Boolean( "apply", "write them (default: dry run)" ),
                              params::Boolean( "basic_only" ),
                              params::Boolean( "live", "check today's stock (default true)" ),
                              params::Map( "pick", params::String( "" ), "ref -> LCSC number for that ref's group" ).ItemSchema(),
                              params::Strings( "refs" ),
                              params::Boolean( "replace" ) }} );

    for( bool redo : { false, true } )
    {
        aTools.push_back( { redo ? "sch_redo" : "sch_undo",
                redo ? "Redo the agent's last undone schematic edit."
                     : "Undo the agent's last schematic edit (sch_add_part, sch_connect, sch_wire, sch_move, "
                       "sch_delete, ...; not the user's). What the user changed since is left as it is and "
                       "counted; an edit the user already undid in the editor (Ctrl+Z) is said so. The "
                       "agent keeps its last 50 edits; PCB edits have undo / redo.", json::object(),
                [&aIpc, redo]( const json& )
                {
                    ks::SchUndo req;
                    req.set_redo( redo );
                    ks::SchHistoryResponse r;
                    std::string            err;

                    if( !aIpc.Call( req, r, err ) )
                        return fail( err );

                    const std::string verb = redo ? "redo" : "undo";
                    std::string       t;

                    if( r.label().empty() )
                        t = "nothing to " + verb;
                    else if( r.ok() )
                        t = std::string( redo ? "redid: " : "undid: " ) + r.label() + " ("
                            + std::to_string( r.items() ) + " item(s))";
                    else if( r.changed() == 0 )
                        t = "\"" + r.label() + "\" was already " + ( redo ? "redone" : "undone" )
                            + " (in the editor); nothing changed";
                    else
                        t = "did not " + verb + " \"" + r.label() + "\": its items were changed since";

                    if( r.ok() && r.changed() )
                        t += "; " + std::to_string( r.changed() ) + " item(s) changed since, left as they are";

                    if( r.ok() && r.already() )
                        t += "; " + std::to_string( r.already() ) + " already as they were";

                    t += "\nschematic history: " + std::to_string( r.undo_size() ) + " undo, "
                         + std::to_string( r.redo_size() ) + " redo";

                    if( !r.next_undo().empty() )
                        t += "; next undo: " + r.next_undo();

                    return TOOL_RESULT{ t, false };
                }, "", std::vector<params::PARAM>{}} );
    }

    aTools.push_back( { "sch_title_block",
            "Read or set the schematic's title block (the drawing frame): title, revision, date, company, "
            "comments {\"1\": \"...\", ... \"9\"}. Only what is given changes (\"\" clears it); no "
            "arguments: what it says now. sheet: which sheet (name or path, default the root); all_sheets=true "
            "sets every sheet (a revision or date for the whole design). Not taken back by sch_undo: the "
            "answer has the values to put back. sch_save writes it.", json::object(),
            [&aIpc]( const json& a )
            {
                ks::SchTitleBlock req;

                for( const char* k : { "title", "revision", "date", "company" } )
                {
                    if( !a.contains( k ) )
                        continue;

                    const std::string v = a[k].get<std::string>();
                    std::string key = k;

                    if( key == "title" )         req.set_title( v );
                    else if( key == "revision" ) req.set_revision( v );
                    else if( key == "date" )     req.set_date( v );
                    else                         req.set_company( v );
                }

                if( a.contains( "comments" ) && a["comments"].is_object() )
                {
                    for( const auto& [k, v] : a["comments"].items() )
                    {
                        int idx = 0;

                        try
                        {
                            idx = std::stoi( k );
                        }
                        catch( ... )
                        {
                        }

                        if( idx < 1 || idx > 9 || std::to_string( idx ) != k || !v.is_string() )
                            return fail( "comments: {\"1\": \"text\", ... \"9\"}" );

                        ( *req.mutable_comments() )[idx] = v.get<std::string>();
                    }
                }

                req.set_sheet( str( a, "sheet" ) );
                req.set_all_sheets( a.value( "all_sheets", false ) );

                ks::SchTitleBlockResponse r;
                std::string               err;

                if( !aIpc.Call( req, r, err ) )
                    return fail( err );

                std::string t = r.changed() ? "title block set on " + std::to_string( r.changed() ) + " sheet(s) (not saved: sch_save)\n"
                                            : std::string();

                if( !r.note().empty() )
                    t += r.note() + "\n";
                t += "title block of " + r.sheet() + ": title \"" + r.title() + "\", rev \"" + r.revision() + "\", date \""
                     + r.date() + "\", company \"" + r.company() + "\"";

                std::map<int, std::string> sorted( r.comments().begin(), r.comments().end() );

                for( const auto& [i, c] : sorted )
                    t += "\n  comment " + std::to_string( i ) + ": " + c;

                return TOOL_RESULT{ t + "\n", false };
            }, "", std::vector<params::PARAM>{
                    params::Boolean( "all_sheets", "set it on every sheet" ),
                    params::Map( "comments", params::String( "" ) ).Doc( "{\"1\": \"text\", ... \"9\"}" ),
                    params::String( "company" ),
                    params::String( "date", "e.g. 2026-12-06" ),
                    params::String( "revision", "e.g. 1.1" ),
                    params::String( "sheet", "name or path (default the root)" ),
                    params::String( "title" ) }} );

    aTools.push_back( { "sch_save",
            "Write the schematic to its .kicad_sch file(s), every sheet. They are written in this "
            "build's file format (KiCad nightly, 10.99): files from KiCad 9 / 10 are upgraded and "
            "those versions may not open them any more (as when KiCad itself saves them). Refused when "
            "a sheet file changed on disk since KiCad read it (edited outside): project {reload: true} "
            "takes the disk's version, overwrite=true keeps the open one.", json::object(),
            [&aIpc]( const json& a )
            {
                ks::SchSave            req;
                ks::SchConnectResponse r;
                std::string            err;
                req.set_overwrite( a.value( "overwrite", false ) );

                if( !aIpc.Call( req, r, err ) )
                    return fail( err );

                return TOOL_RESULT{ r.history_label(), false };
            }, "", std::vector<params::PARAM>{
                    params::Boolean( "overwrite", "save over sheet files changed on disk" ) }} );
}

} // namespace kicadd::mcp
