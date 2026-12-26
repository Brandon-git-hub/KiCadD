/*
 * KiCadD MCP - analog switch families by their control pins. See aswitch.h.
 *
 * Read for this (2026-12): TI SCHS051 (CD4066B), SCES323 (SN74LVC1G66), SCES325 (SN74LVC2G66),
 * SCES424 (SN74LVC1G3157), SCDS219 (TS5A3157), SCDS165 (TS5A23157), SCHS047 (CD4051B - CD4053B),
 * SCHS122 (CD74HC4051 - 4053), SCLS429 / 430 (SN74LV4052A / 4053A); onsemi MC14051B - 53B; Philips
 * 74HC4053. Traps among them:
 *   - 3157: TI's throws are B1 (S low) and B2 (S high), onsemi's B0 and B1
 *   - CD74HC4051: A is the common pin, not a select one (those are S0 - S2)
 *   - HEF4051 / 4052 count their select pins from S1, the 74HC ones from S0
 *   - MC14066: IN1 is a signal; TS5A3157, MAX4066: IN is the control
 *
 * This file is part of KiCadD and is licensed GPL-3.0-or-later, like KiCad.
 */

#include "aswitch.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <map>
#include <regex>
#include <set>

namespace kicadd::mcp::aswitch
{

namespace
{

std::string upper( std::string s )
{
    std::transform( s.begin(), s.end(), s.begin(), []( unsigned char c ) { return (char) std::toupper( c ); } );
    return s;
}

/// upper case, without overbars, spaces and separators: "~{E}" E, "1-COM" 1COM, "SIG_A_IN/OUT" SIGAIN/OUT
std::string plain( const std::string& aName )
{
    std::string out;

    for( char c : upper( aName ) )
    {
        if( !std::strchr( "~{} _-#'!.*\\", c ) )
            out += c;
    }

    return out;
}

/// a pin with no part in the switching
bool idle( const std::string& aName )
{
    static const std::regex re( R"(V[+-]|[AD]?(VDD|VCC|VSS|VEE|GND)[AD]?|NC|N/C|EP|EPAD|PAD|THERMAL ?PAD)" );
    std::string             n;

    for( char c : upper( aName ) )
    {
        if( c != '~' && c != '{' && c != '}' )
            n += c;
    }

    return std::regex_match( n, re );
}

/// the pins by plain name; a name twice is no pin at all
struct PINS
{
    std::map<std::string, int> at;
    std::set<std::string>      twice;

    int find( const std::string& aName ) const
    {
        auto it = at.find( aName );
        return it == at.end() || twice.count( aName ) ? -1 : it->second;
    }

    int any( const std::vector<std::string>& aNames ) const
    {
        int found = -1;

        for( const std::string& n : aNames )
        {
            if( const int i = find( n ); i >= 0 )
            {
                if( found >= 0 )
                    return -1;

                found = i;
            }
        }

        return found;
    }
};

/// every pin that is not a supply has a place in aChannels
bool complete( const std::vector<std::string>& aNames, const std::vector<CHANNEL>& aChannels )
{
    std::set<int> used;

    for( const CHANNEL& c : aChannels )
    {
        used.insert( { c.a, c.b } );

        for( const auto& [pin, high] : c.when )
            used.insert( pin );
    }

    for( size_t i = 0; i < aNames.size(); ++i )
    {
        if( !used.count( (int) i ) && !idle( aNames[i] ) )
            return false;
    }

    return true;
}

/// one switch (or aCount of them) per control pin, closed when it is high
std::vector<CHANNEL> single( const std::vector<std::string>& aNames, int aCount )
{
    // each scheme: one side, the other, the control; the switch's number or letter is the group
    struct SCHEME
    {
        const char *a, *b, *c;
    };

    static const SCHEME schemes[] = {
        { "([1-4]?)A|A([1-4])", "([1-4]?)B|B([1-4])", "([1-4]?)C|C([1-4])" },
        { "([1-4]?)Y|Y([1-4])", "([1-4]?)Z|Z([1-4])", "([1-4]?)E|E([1-4])" },
        { "([1-4]?)[I1]?/O", "([1-4]?)O/I", "([1-4]?)C|C([1-4])" },   // (EasyEDA has "1/O" for one 1I/O)
        { "IN([1-4])", "OUT([1-4])", "(?:CONTROL|CONTORL|CNTR|CTRL|CNTL|CTL)([1-4])" },
        { "SIG([A-D])I+N/OUT", "SIG([A-D])OUT/IN", "(?:CONTROL|CONTORL|CNTR|CTRL|CNTL|CTL)([A-D])" },
        { "NO([1-4]?)|([1-4])NO", "COM([1-4]?)|([1-4])COM", "IN([1-4]?)|([1-4])IN" },
    };

    for( const SCHEME& s : schemes )
    {
        std::map<std::string, CHANNEL> by;
        bool                           ok = true;

        for( size_t i = 0; i < aNames.size() && ok; ++i )
        {
            const std::string n = plain( aNames[i] );

            for( int role = 0; role < 3; ++role )
            {
                std::smatch m;

                if( !std::regex_match( n, m, std::regex( role == 0 ? s.a : role == 1 ? s.b : s.c ) ) )
                    continue;

                CHANNEL& ch = by[m[1].matched || m.size() < 3 ? m[1].str() : m[2].str()];

                if( role == 2 )
                {
                    ok = ch.when.empty();
                    ch.when = { { (int) i, true } };
                }
                else
                {
                    int& end = role == 0 ? ch.a : ch.b;
                    ok = end < 0;
                    end = (int) i;
                }

                break;
            }
        }

        std::vector<CHANNEL> out;

        for( const auto& [no, ch] : by )
        {
            ok = ok && ch.a >= 0 && ch.b >= 0 && ch.when.size() == 1;
            out.push_back( ch );
        }

        if( ok && (int) out.size() == aCount && complete( aNames, out ) )
            return out;
    }

    return {};
}

/// 2:1 (one or two of them): the first throw with the control low, the second with it high
std::vector<CHANNEL> twoWay( const PINS& aPins, const std::vector<std::string>& aNames )
{
    struct SCHEME
    {
        std::vector<std::string> low, high, common, control;
    };

    static const std::vector<SCHEME> schemes = {
        { { "B0" }, { "B1" }, { "A" }, { "S", "SEL", "SELECT" } },
        { { "B1" }, { "B2" }, { "A" }, { "S", "SEL", "SELECT" } },
        { { "Y0" }, { "Y1" }, { "Z" }, { "S", "SEL", "SELECT" } },
        { { "NC" }, { "NO" }, { "COM" }, { "IN" } },
    };

    for( const SCHEME& s : schemes )
    {
        std::vector<CHANNEL> out;

        for( const std::string no : { "", "1", "2" } )
        {
            auto pin = [&]( const std::vector<std::string>& aWant )
            {
                std::vector<std::string> n;

                for( const std::string& w : aWant )
                {
                    n.push_back( w + no );

                    if( !no.empty() )
                        n.push_back( no + w );
                }

                return aPins.any( n );
            };

            // ("B0" with a "1" after it is no name of theirs: only the NC / NO ones come in twos)
            if( !no.empty() && s.common[0] != "COM" )
                continue;

            const int lo = pin( s.low ), hi = pin( s.high ), com = pin( s.common ), in = pin( s.control );

            if( lo < 0 || hi < 0 || com < 0 || in < 0 )
                continue;

            out.push_back( { lo, com, { { in, false } } } );
            out.push_back( { hi, com, { { in, true } } } );
        }

        if( !out.empty() && complete( aNames, out ) )
            return out;
    }

    return {};
}

/// 4051 (one 8:1), 4052 (two 4:1 together), 4053 (three 2:1, a select pin each); all open with the
/// inhibit / enable pin high
std::vector<CHANNEL> mux( const std::string& aFamily, const PINS& aPins, const std::vector<std::string>& aNames )
{
    const int  ways = aFamily == "4051" ? 8 : aFamily == "4052" ? 4 : 2;
    const int  banks = aFamily == "4051" ? 1 : aFamily == "4052" ? 2 : 3;
    const int  selects = aFamily == "4052" ? 2 : 3;
    const int  off = aPins.any( { "INH", "INHIBIT", "E", "EN", "ENABLE", "/E" } );

    if( off < 0 )
        return {};

    // the select pins, the lowest bit (or the first bank's) first
    auto line = [&]( const std::vector<std::string>& aWant )
    {
        std::vector<int> out;

        for( int i = 0; i < selects; ++i )
            out.push_back( aPins.find( aWant[i] ) );

        return std::count( out.begin(), out.end(), -1 ) ? std::vector<int>() : out;
    };

    std::vector<int> abc = line( { "A", "B", "C" } ), s = line( { "S0", "S1", "S2" } );

    if( s.empty() )
        s = line( { "S1", "S2", "S3" } );

    // each scheme: the banks' prefixes, and the common pins' names made from them ("#" the prefix)
    struct SCHEME
    {
        std::vector<std::string> bank, common;
        bool                     letters;   ///< select pins A, B, C are possible (else S0 ...: A, B, C are banks)
    };

    const std::vector<SCHEME> schemes = {
        { { "X", "Y", "Z" }, { "#", "COM#", "#COM" }, true },
        { { "1Y", "2Y", "3Y" }, {}, true },
        { { "A", "B", "C" }, { "#", "#N", "COM#", "#COM" }, false },
        { { "Y" }, { "Z" }, true },
        { { "" }, {}, true },
    };

    for( const SCHEME& sc : schemes )
    {
        if( (int) sc.bank.size() < banks )
            continue;

        for( const bool letters : { true, false } )
        {
            const std::vector<int>& sel = letters ? abc : s;

            if( sel.empty() || ( letters && !sc.letters ) )
                continue;

            std::vector<CHANNEL> out;
            bool                 ok = true;

            for( int k = 0; k < banks && ok; ++k )
            {
                std::vector<std::string> names;

                for( std::string n : sc.common )
                {
                    if( const size_t at = n.find( '#' ); at != std::string::npos )
                        n.replace( at, 1, sc.bank[k] );

                    names.push_back( n );
                }

                if( sc.bank[k].size() == 2 )   // 1Y0 ...: 1Z, 1COM
                    names = { sc.bank[k].substr( 0, 1 ) + "Z", sc.bank[k].substr( 0, 1 ) + "COM" };

                if( banks == 1 )
                    names.push_back( "COM" );

                const int common = aPins.any( names );

                for( int w = 0; w < ways && ok; ++w )
                {
                    const int ch = aPins.find( sc.bank[k] + std::to_string( w ) );
                    CHANNEL   c = { ch, common, { { off, false } } };
                    ok = ch >= 0 && common >= 0;

                    if( banks == 3 )
                    {
                        c.when.push_back( { sel[k], w == 1 } );
                    }
                    else
                    {
                        for( int bit = 0; bit < selects; ++bit )
                            c.when.push_back( { sel[bit], ( ( w >> bit ) & 1 ) == 1 } );
                    }

                    out.push_back( c );
                }
            }

            if( ok && complete( aNames, out ) )
                return out;
        }
    }

    // TI's CD4053B: each bank's throws are x (low) and y (high): AX, AY, common "AX OR AY"
    if( banks == 3 && !abc.empty() )
    {
        std::vector<CHANNEL> out;

        for( int k = 0; k < 3; ++k )
        {
            const std::string p( 1, (char) ( 'A' + k ) );
            const int         x = aPins.find( p + "X" ), y = aPins.find( p + "Y" );
            const int         common = aPins.any( { p + "XOR" + p + "Y", p + "X/" + p + "Y", p + "X" + p + "Y", "COM" + p, p + "COM" } );

            if( x < 0 || y < 0 || common < 0 )
                return {};

            out.push_back( { x, common, { { off, false }, { abc[k], false } } } );
            out.push_back( { y, common, { { off, false }, { abc[k], true } } } );
        }

        if( complete( aNames, out ) )
            return out;
    }

    return {};
}

} // namespace


std::string Family( const std::string& aPartNumber )
{
    // (4000 series numbers may have a 1 before them: MC14051, XD14053)
    static const std::regex mux4000( R"((?:^|[A-Z]|[A-Z]1)(4051|4052|4053|4066)(?![0-9]).*)" );
    static const std::regex gate( R"(([12]G66)(?![0-9]))" );
    static const std::regex spdt( R"(3157(?![0-9]))" );
    const std::string       n = upper( aPartNumber );
    std::smatch             m;

    if( std::regex_search( n, m, gate ) )
        return m[1].str();

    if( std::regex_search( n, m, spdt ) )
        return "3157";

    if( std::regex_search( n, m, mux4000 ) )
        return m[1].str();

    return {};
}


std::vector<CHANNEL> Map( const std::string& aFamily, const std::vector<std::string>& aNames )
{
    PINS pins;

    for( size_t i = 0; i < aNames.size(); ++i )
    {
        std::string n = plain( aNames[i] );

        // the multiplexers' names around the channel: "CH A4 IN/OUT" A4, "COM OUT/IN" COM, "Y CH 0" Y0
        if( aFamily.rfind( "405", 0 ) == 0 )
        {
            for( const char* word : { "IN/OUT", "OUT/IN", "CHANNEL", "CH" } )
            {
                if( const size_t at = n.find( word ); at != std::string::npos )
                    n.erase( at, std::string( word ).size() );
            }
        }

        // (supplies come in twos; "NC" is the normally closed throw of a 3157)
        if( n.empty() || ( idle( aNames[i] ) && !( aFamily == "3157" && n.rfind( "NC", 0 ) == 0 ) ) )
            continue;

        if( !pins.at.emplace( n, (int) i ).second )
            pins.twice.insert( n );
    }

    if( aFamily == "4066" || aFamily == "1G66" || aFamily == "2G66" )
        return single( aNames, aFamily == "4066" ? 4 : aFamily == "2G66" ? 2 : 1 );
    else if( aFamily == "3157" )
        return twoWay( pins, aNames );
    else if( !aFamily.empty() )
        return mux( aFamily, pins, aNames );

    return {};
}

} // namespace kicadd::mcp::aswitch
