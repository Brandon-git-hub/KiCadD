/*
 * KiCadD MCP - bipolar transistors for simulate. See bjt.h.
 *
 * This file is part of KiCadD and is licensed GPL-3.0-or-later, like KiCad.
 */

#include "bjt.h"

#include "sim.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <regex>
#include <sstream>
#include <vector>

namespace kicadd::mcp::bjt
{

namespace
{

constexpr double VT = 0.02585;

bool endsWith( const std::string& aText, const std::string& aEnd )
{
    return aText.size() >= aEnd.size() && aText.compare( aText.size() - aEnd.size(), aEnd.size(), aEnd ) == 0;
}

/// "300mV" with "V" -> 0.3; false when it is not a number with that unit ("" a bare number)
bool number( const std::string& aToken, const std::string& aUnit, double& aValue )
{
    if( aToken.empty() || !( std::isdigit( static_cast<unsigned char>( aToken[0] ) ) || aToken[0] == '.' ) )
        return false;

    if( aUnit.empty() )
    {
        if( aToken.find_first_not_of( "0123456789." ) != std::string::npos )
            return false;

        aValue = std::strtod( aToken.c_str(), nullptr );
        return true;
    }

    if( !endsWith( aToken, aUnit ) )
        return false;

    // the number and one prefix letter at most before the unit ("SOT-23A" is not amperes)
    const std::string head = aToken.substr( 0, aToken.size() - aUnit.size() );
    const size_t      n = head.find_first_not_of( "0123456789." );
    const std::string pre = n == std::string::npos ? std::string() : head.substr( n );

    if( !pre.empty() && pre != "p" && pre != "n" && pre != "u" && pre != "µ" && pre != "μ" && pre != "m" && pre != "k" && pre != "M"
        && pre != "G" )
        return false;

    return sim::ParseSI( head, aValue );
}

std::vector<std::string> split( const std::string& aText, const std::string& aAt )
{
    std::vector<std::string> out;
    size_t                   from = 0;

    while( true )
    {
        const size_t at = aText.find( aAt, from );
        out.push_back( aText.substr( from, at == std::string::npos ? at : at - from ) );

        if( at == std::string::npos )
            return out;

        from = at + aAt.size();
    }
}

} // namespace


DATA Read( const std::string& aMfr, const std::string& aDescription )
{
    DATA                     d;
    std::vector<std::string> words;
    std::istringstream       in( aDescription );

    for( std::string w; in >> w; )
        words.push_back( w );

    // the polarity: "1 NPN", "2 PNP", "1 NPN + 1 PNP" counts them, and the type stands again at the
    // end ("NPN", "NPN+PNP"). An hFE may sort right before that one ("1 NPN 80 NPN"): a count is 1 - 4
    int npnWord = 0, pnpWord = 0;

    auto type = []( const std::string& w, const char* aType ) { return w == aType || w == std::string( aType ) + ","; };

    for( size_t i = 0; i < words.size(); ++i )
    {
        const std::string& w = words[i];

        if( w.size() == 1 && w[0] >= '1' && w[0] <= '4' && i + 1 < words.size() && ( type( words[i + 1], "NPN" ) || type( words[i + 1], "PNP" ) ) )
        {
            ( words[i + 1][0] == 'N' ? d.npn : d.pnp ) += w[0] - '0';
            words[i].clear();
            words[++i].clear();
            continue;
        }

        for( const std::string& t : split( w, "+" ) )
        {
            npnWord += t == "NPN";
            pnpWord += t == "PNP";
        }

        if( w.find( "Pre-Biased" ) != std::string::npos || endsWith( w, "kΩ" ) )
            d.digital = true;

        if( w.find( "Darlington" ) != std::string::npos )
            d.darlington = true;
    }

    if( d.npn + d.pnp == 0 )
    {
        d.npn = npnWord;
        d.pnp = pnpWord;
    }
    else if( ( d.npn && !d.pnp && pnpWord && !npnWord ) || ( d.pnp && !d.npn && npnWord && !pnpWord ) )
    {
        d.conflict = true;
    }

    // the numbers, by unit and size
    std::vector<double> volts, sats, hfes;

    for( const std::string& word : words )
    {
        const size_t at = word.find( '@' );

        if( at != std::string::npos )
        {
            // "300mV@500mA,50mA": Vce(sat) at Ic, Ib. "200@500mA,2V": hFE at Ic, Vce
            const std::string              what = word.substr( 0, at );
            const std::vector<std::string> cond = split( word.substr( at + 1 ), "," );
            double                         v = 0, c1 = 0, c2 = 0;

            if( cond.empty() || !number( cond[0], "A", c1 ) || c1 <= 0 )
                continue;

            if( number( what, "V", v ) && v > 0 && cond.size() > 1 && number( cond[1], "A", c2 ) )
            {
                if( d.satIc == 0 || c1 > d.satIc )
                {
                    d.vceSat = v;
                    d.satIc = c1;
                    d.satIb = c2 > 0 && c2 < c1 ? c2 : 0;   // (a slip in the data: "@10mA,500A")
                }
            }
            else if( number( what, "", v ) && v >= 4 )
            {
                d.hfeFrom = HFE::TESTED;
                d.hfe = v;
                d.hfeIc = c1;
                d.hfeVce = cond.size() > 1 && number( cond[1], "V", c2 ) ? c2 : 0;
            }

            continue;
        }

        for( const std::string& t : split( word, "、" ) )
        {
            double v = 0;

            if( number( t, "Hz", v ) )
                d.ft = d.ft > 0 ? std::min( d.ft, v ) : v;
            else if( number( t, "V", v ) )
                ( v <= 2 ? sats : volts ).push_back( v );
            else if( number( t, "A", v ) && v >= 5e-3 )
                d.ic = std::max( d.ic, v );   // (smaller ones are leakage)
            else if( number( t, "", v ) && v >= 4 )
                hfes.push_back( v );
        }
    }

    // Vceo is the largest; 2 V and under is Vce(sat); what lies between is Vebo. Several Vce(sat):
    // the largest, the one at the larger current
    if( !volts.empty() )
        d.vceo = *std::max_element( volts.begin(), volts.end() );

    if( d.satIc == 0 && !sats.empty() )
        d.vceSat = *std::max_element( sats.begin(), sats.end() );

    // hFE without a test point: the range in the part number, else the text's number(s)
    if( d.hfeFrom == HFE::NONE )
    {
        static const std::regex range( R"((?:RANGE|HFE)\s*[:=]\s*(\d+)\s*[-~]\s*(\d+))", std::regex::icase );
        std::smatch             m;
        std::string             text = aMfr + " " + aDescription;

        for( const auto& [wide, plain] : { std::pair<std::string, std::string>{ "：", ":" }, { "–", "-" } } )
        {
            for( size_t at; ( at = text.find( wide ) ) != std::string::npos; )
                text.replace( at, wide.size(), plain );
        }

        if( std::regex_search( text, m, range ) && std::stod( m[1] ) >= 4 && std::stod( m[2] ) >= std::stod( m[1] ) )
        {
            d.hfeFrom = HFE::RANGE;
            d.hfeLow = std::stod( m[1] );
            d.hfeHigh = std::stod( m[2] );
        }
        else if( !hfes.empty() )
        {
            d.hfeFrom = hfes.size() > 1 ? HFE::LIST : HFE::NUMBER;
            d.hfeLow = *std::min_element( hfes.begin(), hfes.end() );
            d.hfeHigh = *std::max_element( hfes.begin(), hfes.end() );
        }

        d.hfe = std::sqrt( d.hfeLow * d.hfeHigh );
    }

    if( d.hfeFrom == HFE::TESTED || d.hfeFrom == HFE::NUMBER )
    {
        d.hfeLow = d.hfe / 2;
        d.hfeHigh = d.hfe * 2;
    }

    // two junctions in series do not go under ~0.7 V: 1000 up with about a volt (or none given) is one
    if( d.hfe >= 4000 || ( d.hfe >= 1000 && ( d.vceSat == 0 || d.vceSat >= 0.9 ) ) )
        d.darlington = true;

    return d;
}


MODEL Model( const DATA& aData, double aHfe, double aIs, double aVaf )
{
    MODEL m;
    m.br = 2;
    m.vaf = aVaf;
    m.ikf = aData.ic / 2;
    m.is = aIs > 0 ? aIs : aData.ic / 20 / std::exp( 0.7 / VT );
    m.cje = 8e-12 * aData.ic / 0.2;
    m.cjc = 4e-12 * aData.ic / 0.2;

    // hFE = BF / qb, with qb = q1 * (1 + Ic * q1 / IKF), q1 = 1 / (1 + Vcb / VAF)
    m.hfeAt = aData.hfeFrom == HFE::TESTED ? aData.hfeIc : aData.ic / 20;
    const double q1 = 1 / ( 1 + std::max( 0.0, aData.hfeVce - 0.7 ) / aVaf );
    m.bf = aHfe * q1 * ( 1 + m.hfeAt * q1 / m.ikf );

    if( aData.vceSat > 0 )
    {
        // what the junctions alone drop there (Ebers-Moll, saturated), the rest in RC
        m.satAt = aData.satIc > 0 ? aData.satIc : aData.ic / 2;
        const double ib = aData.satIb > 0 ? aData.satIb : m.satAt / 10;
        const double forced = m.satAt / ib;
        const double share = std::min( 0.95, forced / ( m.bf / ( 1 + m.satAt / m.ikf ) ) );
        const double vj = VT * std::log( ( 1 + ( 1 + forced ) / m.br ) / ( 1 - share ) );
        m.rc = std::max( 0.0, ( aData.vceSat - vj ) / m.satAt );
    }

    if( aData.ft > 0 )
        m.tf = 1 / ( 2 * 3.14159265358979323846 * aData.ft );

    return m;
}

} // namespace kicadd::mcp::bjt
