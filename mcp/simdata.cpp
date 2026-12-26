/*
 * KiCadD MCP - LEDs, resettable fuses and analog switches from the parts index's text. See simdata.h.
 *
 * This file is part of KiCadD and is licensed GPL-3.0-or-later, like KiCad.
 */

#include "simdata.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <sstream>
#include <vector>

namespace kicadd::mcp::simdata
{

namespace
{

/// "350mA" with "A" -> 0.35: the whole of aText is a number, a prefix perhaps, and the unit
bool quantity( const std::string& aText, const std::string& aUnit, double& aValue )
{
    if( aText.size() <= aUnit.size() || aText.compare( aText.size() - aUnit.size(), aUnit.size(), aUnit ) != 0
        || !std::isdigit( static_cast<unsigned char>( aText[0] ) ) )
        return false;

    std::string num = aText.substr( 0, aText.size() - aUnit.size() );
    double      mult = 1;

    if( !std::isdigit( static_cast<unsigned char>( num.back() ) ) )
    {
        switch( num.back() )
        {
        case 'm': mult = 1e-3; break;
        case 'u': mult = 1e-6; break;
        case 'n': mult = 1e-9; break;
        case 'p': mult = 1e-12; break;
        case 'k': mult = 1e3; break;
        case 'M': mult = 1e6; break;
        default:  return false;
        }

        num.pop_back();
    }

    if( num.empty() || num.find_first_not_of( "0123456789." ) != std::string::npos )
        return false;

    aValue = std::strtod( num.c_str(), nullptr ) * mult;
    return aValue > 0;
}

std::vector<std::string> words( const std::string& aText )
{
    std::istringstream       in( aText );
    std::vector<std::string> out;

    for( std::string w; in >> w; )
        out.push_back( w );

    return out;
}

bool has( const std::string& aSub, const std::string& aClass, std::initializer_list<const char*> aNames )
{
    std::string s = aSub.empty() ? aClass : aSub;
    std::transform( s.begin(), s.end(), s.begin(), []( unsigned char c ) { return (char) std::toupper( c ); } );

    return std::any_of( aNames.begin(), aNames.end(), [&]( const char* n ) { return s.find( n ) != std::string::npos; } );
}

} // namespace


LED ReadLed( const std::string& aDescription )
{
    LED                 out;
    int                 volts = 0;
    std::vector<double> amps;
    double              at = 0;

    for( const std::string& w : words( aDescription ) )
    {
        // "2.6V~3.1V", "2V", either with "@20mA"
        const size_t      t = w.find( '@' );
        const std::string head = w.substr( 0, t );
        const size_t      dash = head.find( '~' );
        double            lo = 0, hi = 0, i = 0;

        if( t != std::string::npos )
        {
            std::string cond = w.substr( t + 1 );

            if( cond.rfind( "IF=", 0 ) == 0 || cond.rfind( "If=", 0 ) == 0 )
                cond = cond.substr( 3 );

            if( quantity( cond, "A", i ) )
                at = i;
        }

        if( quantity( head.substr( 0, dash ), "V", lo ) && ( dash == std::string::npos || quantity( head.substr( dash + 1 ), "V", hi ) ) )
        {
            hi = std::max( lo, hi );

            if( ( lo + hi ) / 2 < 0.9 || hi > 4.2 )
                continue;

            volts++;
            out.vf = ( lo + hi ) / 2;
            out.vfLow = hi > lo ? lo : 0;
            out.vfHigh = hi > lo ? hi : 0;
        }
        else if( quantity( w, "A", i ) && i >= 0.5e-3 )
        {
            amps.push_back( i );
        }
    }

    if( volts != 1 )
        return {};

    out.tested = at > 0;
    out.current = at > 0 ? at : amps.size() == 1 ? amps[0] : 0;
    return out;
}


PTC ReadPtc( const std::string& aDescription )
{
    PTC                 out;
    std::vector<double> ohms, amps;

    for( const std::string& w : words( aDescription ) )
    {
        double v = 0;

        if( quantity( w, "Ω", v ) )
            ohms.push_back( v );
        else if( quantity( w, "A", v ) && v >= 1e-3 )
            amps.push_back( v );
    }

    if( ohms.size() == 1 || ohms.size() == 2 )
    {
        out.r = *std::max_element( ohms.begin(), ohms.end() );

        if( ohms.size() == 2 && ohms[0] != ohms[1] )
            out.rLow = *std::min_element( ohms.begin(), ohms.end() );
    }

    if( !amps.empty() )
        out.hold = *std::min_element( amps.begin(), amps.end() );

    return out;
}


SWITCH ReadSwitch( const std::string& aDescription )
{
    static const std::string comma = "、";   // several in one field: "245Ω@9V、2.5kΩ@5V"
    SWITCH                   out;

    for( const std::string& w : words( aDescription ) )
    {
        for( size_t at = 0; at <= w.size(); )
        {
            const size_t      end = std::min( w.find( comma, at ), w.size() );
            const std::string one = w.substr( at, end - at );
            const size_t      t = one.find( '@' );
            const std::string head = one.substr( 0, t );
            double            v = 0;

            if( quantity( head, "Ω", v ) )
            {
                out.ronLow = out.ron > 0 ? std::min( v, out.ronLow > 0 ? out.ronLow : out.ron ) : 0;

                if( v > out.ron )
                {
                    out.ron = v;
                    out.ronAt = t == std::string::npos ? "" : one.substr( t + 1 );
                }
            }
            else if( t == std::string::npos && quantity( head, "F", v ) )
            {
                out.c = std::max( out.c, v );
            }

            at = end + comma.size();
        }
    }

    return out;
}


bool IsLed( const std::string& aSubcategory, const std::string& aDescribed )
{
    return has( aSubcategory, aDescribed, { "LED INDICATION", "LIGHT EMITTING DIODE", "INFRARED LED", "INFRARED (IR) LED", "ULTRAVIOLET LED" } );
}


bool IsPtc( const std::string& aSubcategory, const std::string& aDescribed )
{
    return has( aSubcategory, aDescribed, { "RESETTABLE FUSE" } );
}


bool IsSwitch( const std::string& aSubcategory, const std::string& aDescribed )
{
    return has( aSubcategory, aDescribed, { "ANALOG SWITCH" } );
}

} // namespace kicadd::mcp::simdata
