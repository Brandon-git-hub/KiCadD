/*
 * KiCadD: parts search by specification. See kicadd_parts.h.
 *
 * This file is part of KiCadD and is licensed GPL-3.0-or-later, like KiCad.
 */

#include "lcsc/kicadd_parts.h"
#include "lcsc/kicadd_lcsc.h"

#include <footprint.h>     // PART owns one (MSVC wants the type complete for its destructor)

#include <kicad_curl/kicad_curl.h>
#include <kicad_curl/kicad_curl_easy.h>
#include <paths.h>

#include <wx/filename.h>
#include <wx/utils.h>

#include <sqlite3.h>
#include <zlib.h>

#include <algorithm>
#include <sstream>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <vector>

namespace kicadd::lcsc
{

namespace
{

const char* DEFAULT_URL = "https://github.com/Brandon-git-hub/KiCadD/releases/download/parts-index/parts.db.gz";
const char* AGENT = "KiCadD/0.1 (+https://github.com/Brandon-git-hub/KiCadD)";
const int   MAX_AGE_DAYS = 7;

std::mutex g_lock;     // one download at a time

std::string env( const char* aName )
{
    wxString v;
    return wxGetEnv( wxString::FromUTF8( aName ), &v ) ? v.ToStdString( wxConvUTF8 ) : std::string();
}

wxString indexPath()
{
    wxFileName fn( PATHS::GetUserCachePath(), wxS( "parts.db" ) );
    fn.AppendDir( wxS( "kicadd" ) );

    if( !wxFileName::DirExists( fn.GetPath() ) )
        wxFileName::Mkdir( fn.GetPath(), wxS_DIR_DEFAULT, wxPATH_MKDIR_FULL );

    return fn.GetFullPath();
}

/// gzip in memory -> file
bool gunzip( const std::string& aData, const wxString& aPath, std::string& aError )
{
    std::ofstream out( aPath.fn_str(), std::ios::binary | std::ios::trunc );

    if( !out )
    {
        aError = "cannot write " + aPath.ToStdString( wxConvUTF8 );
        return false;
    }

    z_stream z{};

    if( inflateInit2( &z, 16 + MAX_WBITS ) != Z_OK )
    {
        aError = "zlib";
        return false;
    }

    z.next_in = reinterpret_cast<Bytef*>( const_cast<char*>( aData.data() ) );
    z.avail_in = (uInt) aData.size();
    std::vector<char> buf( 1 << 20 );
    int               rc = Z_OK;

    while( rc != Z_STREAM_END )
    {
        z.next_out = reinterpret_cast<Bytef*>( buf.data() );
        z.avail_out = (uInt) buf.size();
        rc = inflate( &z, Z_NO_FLUSH );

        if( rc != Z_OK && rc != Z_STREAM_END )
        {
            inflateEnd( &z );
            aError = "the parts index download is damaged (" + std::to_string( rc ) + ")";
            return false;
        }

        out.write( buf.data(), buf.size() - z.avail_out );
    }

    inflateEnd( &z );
    return (bool) out;
}

bool download( const wxString& aPath, std::string& aError )
{
    std::string url = env( "KICADD_PARTS_URL" );

    if( url.empty() )
        url = DEFAULT_URL;

    KICAD_CURL_EASY curl;
    curl.SetUserAgent( AGENT );
    curl.SetFollowRedirects( true );
    curl.SetConnectTimeout( 20 );
    curl.SetTimeout( 600 );

    if( !curl.SetURL( url ) )
    {
        aError = "bad parts index URL " + url;
        return false;
    }

    if( int rc = curl.Perform(); rc != CURLE_OK )
    {
        aError = "downloading the parts index failed: " + curl.GetErrorText( rc );
        return false;
    }

    if( int status = curl.GetResponseStatusCode(); status != 200 )
    {
        aError = "downloading the parts index: HTTP " + std::to_string( status ) + " from " + url;
        return false;
    }

    // a file of this process's own (two KiCads may fetch it at once), moved over the old one in one
    // step: another process reads the one or the other, never half of one
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path  target( aPath.ToStdWstring() );

    // what processes that ended in the middle left
    for( const auto& e : fs::directory_iterator( target.parent_path(), ec ) )
    {
        const std::wstring name = e.path().filename().wstring();

        if( name.rfind( target.filename().wstring() + L".", 0 ) == 0 && e.path().extension() == L".part"
            && fs::file_time_type::clock::now() - e.last_write_time( ec ) > std::chrono::hours( 1 ) )
            fs::remove( e.path(), ec );
    }

    const wxString tmp = aPath + wxString::Format( wxS( ".%lu.part" ), wxGetProcessId() );
    const fs::path part( tmp.ToStdWstring() );

    if( !gunzip( curl.GetBuffer(), tmp, aError ) )
    {
        fs::remove( part, ec );
        return false;
    }

    fs::rename( part, target, ec );

    if( ec )
    {
        // (Windows: another KiCad has it open)
        aError = "the parts index could not be replaced: " + ec.message();
        fs::remove( part, ec );
        return false;
    }

    return true;
}

struct DB
{
    sqlite3* db = nullptr;
    ~DB() { if( db ) sqlite3_close( db ); }
};

struct STMT
{
    sqlite3_stmt* st = nullptr;
    ~STMT() { if( st ) sqlite3_finalize( st ); }
};

std::string text( sqlite3_stmt* aSt, int aCol )
{
    const unsigned char* t = sqlite3_column_text( aSt, aCol );
    return t ? reinterpret_cast<const char*>( t ) : std::string();
}

std::string meta( sqlite3* aDb, const char* aKey )
{
    STMT s;

    if( sqlite3_prepare_v2( aDb, "SELECT value FROM meta WHERE key = ?", -1, &s.st, nullptr ) != SQLITE_OK )
        return {};

    sqlite3_bind_text( s.st, 1, aKey, -1, SQLITE_TRANSIENT );
    return sqlite3_step( s.st ) == SQLITE_ROW ? text( s.st, 0 ) : std::string();
}

/// days since "2026-11-11", large when unknown
int ageDays( const std::string& aDate )
{
    int y, m, d;

    if( std::sscanf( aDate.c_str(), "%d-%d-%d", &y, &m, &d ) != 3 )
        return 9999;

    std::tm t{};
    t.tm_year = y - 1900;
    t.tm_mon = m - 1;
    t.tm_mday = d;
    t.tm_hour = 12;
    std::time_t then = std::mktime( &t );
    return (int) ( std::difftime( std::time( nullptr ), then ) / 86400 );
}

std::string lower( std::string s )
{
    std::transform( s.begin(), s.end(), s.begin(), []( unsigned char c ) { return (char) std::tolower( c ); } );
    return s;
}

// ---------------------------------------------------------------------------- the class of a part

/// The index's subcategories in lower case (read once per index date).
const std::set<std::string>& subcategories( sqlite3* aDb )
{
    static std::set<std::string> names;
    static std::string           of;
    const std::string            date = meta( aDb, "date" );

    if( of == date && !names.empty() )
        return names;

    names.clear();
    of = date;
    STMT s;

    if( sqlite3_prepare_v2( aDb, "SELECT DISTINCT subcategory FROM parts WHERE subcategory <> ''", -1, &s.st, nullptr ) == SQLITE_OK )
    {
        while( sqlite3_step( s.st ) == SQLITE_ROW )
            names.insert( lower( text( s.st, 0 ) ) );
    }

    return names;
}

/// The class a part's description ends in, for the quarter of the index that has no category:
/// "... 300mA SOT-23 MOSFETs ROHS" -> "MOSFETs". What follows the package, or (no package in the
/// text, or it is cut short: "Aluminum Electrolytic Capacitors - SMD") the longest known
/// subcategory it ends with. Only the end: a gate driver's text says MOSFET too. "" none.
std::string classOf( const std::string& aDescription, const std::string& aPackage, const std::set<std::string>& aKnown )
{
    std::string d = aDescription;
    auto        trim = []( std::string& t )
    {
        while( !t.empty() && std::isspace( static_cast<unsigned char>( t.back() ) ) )
            t.pop_back();
    };

    trim( d );

    if( d.size() >= 4 && lower( d.substr( d.size() - 4 ) ) == "rohs" && ( d.size() == 4 || d[d.size() - 5] == ' ' ) )
    {
        d.resize( d.size() - 4 );
        trim( d );
    }

    std::string after;

    if( !aPackage.empty() )
    {
        for( size_t at = d.rfind( aPackage ); at != std::string::npos; at = at ? d.rfind( aPackage, at - 1 ) : std::string::npos )
        {
            const size_t e = at + aPackage.size();

            if( ( at == 0 || d[at - 1] == ' ' ) && e + 1 < d.size() && d[e] == ' ' )
            {
                after = d.substr( e + 1 );
                break;
            }
        }
    }

    const std::string low = lower( d );

    for( size_t at = 0; at < d.size() && d.size() - at > after.size(); )
    {
        if( aKnown.count( low.substr( at ) ) )
            return d.substr( at );

        at = low.find( ' ', at );

        if( at == std::string::npos )
            break;

        ++at;
    }

    return after;
}

/// SQL: kd_class_has(description, package, word): the class at the description's end holds word
void sqlClassHas( sqlite3_context* aCtx, int, sqlite3_value** aArgs )
{
    auto arg = [&]( int i )
    {
        const unsigned char* t = sqlite3_value_text( aArgs[i] );
        return t ? std::string( reinterpret_cast<const char*>( t ) ) : std::string();
    };

    const std::string d = arg( 0 ), word = arg( 2 );
    const auto&       known = *static_cast<const std::set<std::string>*>( sqlite3_user_data( aCtx ) );

    // (most do not have the word at all)
    const bool has = lower( d ).find( word ) != std::string::npos && lower( classOf( d, arg( 1 ), known ) ).find( word ) != std::string::npos;
    sqlite3_result_int( aCtx, has ? 1 : 0 );
}

// ---------------------------------------------------------------------------- part parameters

struct PARAM_NAME
{
    int         ord = 0;
    std::string label, unit, classes;
};

/// The index's param_names (empty: an index from before the parameters).
std::map<std::string, PARAM_NAME> paramNames( sqlite3* aDb )
{
    std::map<std::string, PARAM_NAME> out;
    STMT                              s;

    if( sqlite3_prepare_v2( aDb, "SELECT name, ord, label, unit, classes FROM param_names", -1, &s.st, nullptr ) != SQLITE_OK )
        return out;

    while( sqlite3_step( s.st ) == SQLITE_ROW )
        out[text( s.st, 0 )] = { sqlite3_column_int( s.st, 1 ), text( s.st, 2 ), text( s.st, 3 ), text( s.st, 4 ) };

    return out;
}

/// "mosfet: vds (V), rds_on (Ω) ...; ldo: ..."
std::string paramList( const std::map<std::string, PARAM_NAME>& aNames )
{
    std::vector<std::pair<int, std::string>>   order;
    std::map<std::string, std::vector<std::string>> byClass;
    std::vector<std::string>                   classes;

    for( const auto& [name, n] : aNames )
        order.push_back( { n.ord, name } );

    std::sort( order.begin(), order.end() );

    for( const auto& [ord, name] : order )
    {
        const PARAM_NAME& n = aNames.at( name );
        const std::string cls = n.classes.substr( 0, n.classes.find( ',' ) );

        if( !byClass.count( cls ) )
            classes.push_back( cls );

        byClass[cls].push_back( name + ( n.unit.empty() ? "" : " (" + n.unit + ")" ) );
    }

    std::string out;

    for( const std::string& c : classes )
    {
        std::string list;

        for( const std::string& p : byClass[c] )
            list += ( list.empty() ? "" : ", " ) + p;

        out += ( out.empty() ? "" : "; " ) + c + ": " + list;
    }

    return out;
}

const std::vector<std::pair<std::string, double>>& prefixes()
{
    static const std::vector<std::pair<std::string, double>> p = { { "f", 1e-15 }, { "p", 1e-12 }, { "n", 1e-9 },
                                                                   { "u", 1e-6 },  { "µ", 1e-6 },  { "m", 1e-3 },
                                                                   { "k", 1e3 },   { "K", 1e3 },   { "M", 1e6 },
                                                                   { "G", 1e9 } };
    return p;
}

/// The unit as written after a number: Ω also ohm / R, √Hz also rtHz, us also µs.
bool isUnit( const std::string& aText, const std::string& aUnit )
{
    if( aText == aUnit || lower( aText ) == lower( aUnit ) )
        return true;

    if( aUnit == "Ω" )
        return lower( aText ) == "ohm" || aText == "R" || aText == "r";

    if( aUnit == "V/√Hz" )
        return lower( aText ) == "v/rthz" || lower( aText ) == "v/sqrthz";

    if( aUnit == "V/us" )
        return aText == "V/µs";

    if( aUnit == "Vrms" )
        return aText == "V" || aText == "v";

    return false;
}

/// "20m", "20mΩ", "30V", "2.2u", "1MHz" in aUnit -> SI; false when it is not that.
bool readValue( const std::string& aText, const std::string& aUnit, double& aValue )
{
    std::string s;

    for( char c : aText )
    {
        if( !std::isspace( static_cast<unsigned char>( c ) ) )
            s += c;
    }

    char*  end = nullptr;
    double v = std::strtod( s.c_str(), &end );

    if( end == s.c_str() )
        return false;

    const std::string rest( end );

    if( rest.empty() || rest == aUnit )
    {
        aValue = v;
        return true;
    }

    for( const auto& [p, f] : prefixes() )
    {
        if( rest.compare( 0, p.size(), p ) == 0 && ( rest.size() == p.size() || isUnit( rest.substr( p.size() ), aUnit ) ) )
        {
            aValue = v * f;
            return true;
        }
    }

    if( isUnit( rest, aUnit ) )
    {
        aValue = v;
        return true;
    }

    return false;
}

/// "<=20m" -> ("<=", 0.02); "1u..10u" -> ("..", 1e-6, 1e-5); "3.3" / "=3.3" -> ("..", within 0.1%)
bool parseCondition( const std::string& aCond, const std::string& aUnit, std::string& aOp, double& aLo, double& aHi,
                     std::string& aWhy )
{
    std::string c = aCond;
    c.erase( 0, c.find_first_not_of( " " ) );

    if( size_t dots = c.find( ".." ); dots != std::string::npos )
    {
        aOp = "..";

        if( !readValue( c.substr( 0, dots ), aUnit, aLo ) || !readValue( c.substr( dots + 2 ), aUnit, aHi ) )
        {
            aWhy = "is not a range of two numbers";
            return false;
        }

        if( aLo > aHi )
            std::swap( aLo, aHi );

        return true;
    }

    for( const char* op : { "<=", ">=", "<", ">", "=" } )
    {
        if( c.compare( 0, std::strlen( op ), op ) == 0 )
        {
            aOp = op;
            c = c.substr( std::strlen( op ) );
            break;
        }
    }

    if( !readValue( c, aUnit, aLo ) )
    {
        aWhy = "is not a number";
        return false;
    }

    if( aOp.empty() || aOp == "=" )
    {
        aOp = "..";
        aHi = aLo * ( aLo < 0 ? 0.999 : 1.001 );
        aLo = aLo * ( aLo < 0 ? 1.001 : 0.999 );

        if( aLo == 0 && aHi == 0 )
            aHi = 1e-30;
    }

    return true;
}

/// The value column to compare for a parameter: a rejection (PSRR, CMRR) by its size, since a few
/// parts have it as a negative gain (-72 dB); every other parameter as it is.
bool isRejection( const std::string& aName )
{
    return aName == "psrr" || aName == "cmrr";
}

/// A condition on the params table's value ("BETWEEN ? AND ?" / "<= ?"), its numbers bound in order.
/// false with aWhy: a rejection asked for as a negative number.
template <typename BIND_NUM>
bool valueCondition( const std::string& aName, const std::string& aOp, double aLo, double aHi, BIND_NUM aBind, std::string& aSql,
                     std::string& aWhy )
{
    const bool rejection = isRejection( aName );

    if( rejection && ( aLo < 0 || ( aOp == ".." && aHi < 0 ) ) )
    {
        aWhy = "is negative; " + aName + " is compared by its size (the index has both signs): e.g. \">=60\"";
        return false;
    }

    aSql = rejection ? "abs(value) " : "value ";

    if( aOp == ".." )
    {
        aSql += "BETWEEN " + aBind( aLo ) + " AND ";
        aSql += aBind( aHi );
    }
    else
    {
        aSql += aOp + " " + aBind( aLo );
    }

    return true;
}

/// 0.012 "Ω" -> "12 mΩ"; dB, V/us as they are; a flag (no unit) "yes" / "no"
std::string formatValue( double aValue, const std::string& aUnit )
{
    if( aUnit.empty() )
        return aValue != 0 ? "yes" : "no";

    char        buf[48];
    std::string prefix;
    double      v = aValue;

    if( aUnit != "dB" && aUnit != "V/us" && v != 0 )
    {
        static const std::vector<std::pair<const char*, double>> scale = {
            { "G", 1e9 }, { "M", 1e6 }, { "k", 1e3 }, { "", 1 }, { "m", 1e-3 }, { "µ", 1e-6 }, { "n", 1e-9 }, { "p", 1e-12 },
            { "f", 1e-15 } };

        for( const auto& [p, f] : scale )
        {
            if( std::fabs( v ) >= f * 0.9995 || f == 1e-15 )
            {
                v /= f;
                prefix = p;
                break;
            }
        }
    }

    std::snprintf( buf, sizeof( buf ), "%.3g", v );
    return std::string( buf ) + " " + prefix + aUnit;
}

/// "Vds 60 V, Id 83 A, Rds(on) 12 mΩ @10V, ..." in param_names order
std::string partParams( sqlite3* aDb, int64_t aLcsc, const std::map<std::string, PARAM_NAME>& aNames )
{
    STMT s;

    if( sqlite3_prepare_v2( aDb, "SELECT name, value, cond FROM params WHERE lcsc = ?", -1, &s.st, nullptr ) != SQLITE_OK )
        return {};

    sqlite3_bind_int64( s.st, 1, aLcsc );
    std::vector<std::pair<int, std::string>> items;

    while( sqlite3_step( s.st ) == SQLITE_ROW )
    {
        auto it = aNames.find( text( s.st, 0 ) );

        if( it == aNames.end() )
            continue;

        const std::string cond = text( s.st, 2 );
        items.push_back( { it->second.ord, it->second.label + " " + formatValue( sqlite3_column_double( s.st, 1 ), it->second.unit )
                                                   + ( cond.empty() ? "" : " @" + cond ) } );
    }

    std::sort( items.begin(), items.end() );
    std::string out;

    for( const auto& [ord, t] : items )
        out += ( out.empty() ? "" : ", " ) + t;

    return out;
}

} // namespace


bool ParseValue( const std::string& aText, double& aValue, std::string& aUnit )
{
    std::string s;

    for( char c : aText )
    {
        if( !std::isspace( static_cast<unsigned char>( c ) ) )
            s += c;
    }

    // unit at the end
    std::string unit;
    auto        ends = [&]( const char* suffix )
    {
        std::string x = suffix;
        return s.size() >= x.size() && lower( s.substr( s.size() - x.size() ) ) == lower( x );
    };

    if( ends( "ohm" ) ) { unit = "Ω"; s.resize( s.size() - 3 ); }
    else if( s.size() >= 2 && s.compare( s.size() - 2, 2, "Ω" ) == 0 ) { unit = "Ω"; s.resize( s.size() - 2 ); }
    else if( ends( "Hz" ) ) { unit = "Hz"; s.resize( s.size() - 2 ); }   // crystals, oscillators: 12MHz
    else if( ends( "F" ) ) { unit = "F"; s.pop_back(); }
    else if( ends( "H" ) ) { unit = "H"; s.pop_back(); }
    else if( ends( "A" ) ) { unit = "A"; s.pop_back(); }                  // fuses, inductors: 500mA, 2A

    if( s.empty() )
        return false;

    // a multiplier letter, at the end or as the decimal point ("4k7", "2R2", "4n7")
    static const std::map<std::string, double> mult = { { "p", 1e-12 }, { "n", 1e-9 }, { "u", 1e-6 },
                                                         { "µ", 1e-6 },  { "m", 1e-3 }, { "R", 1.0 },
                                                         { "r", 1.0 },   { "k", 1e3 },  { "K", 1e3 },
                                                         { "M", 1e6 },   { "G", 1e9 } };
    double      factor = 1.0;
    std::string number = s;

    for( const auto& [key, f] : mult )
    {
        size_t at = s.find( key );

        if( at == std::string::npos || at == 0 )
            continue;

        number = s.substr( 0, at ) + ( at + key.size() < s.size() ? "." + s.substr( at + key.size() ) : "" );
        factor = f;

        if( key == "R" || key == "r" )
            unit = "Ω";
        else if( unit.empty() && ( key == "k" || key == "K" || key == "M" || key == "G" ) )
            unit = "Ω";     // 10k, 1M: resistors

        break;
    }

    char*  end = nullptr;
    double v = std::strtod( number.c_str(), &end );

    if( !end || *end != '\0' )
        return false;

    aValue = v * factor;

    if( !unit.empty() )
        aUnit = unit;

    return true;
}


/// One keyword word as an FTS5 term: a prefix, with the ways the index spells it otherwise. A
/// hyphenated word also as one word and as separate words ("TYPE-C": TYPEC, "Type C"); a pin
/// count ("16PIN", "16-PIN", "16POS") also as the catalogue's "16P".
static std::string keywordTerm( const std::string& aWord )
{
    auto quoted = []( const std::string& aText )
    {
        std::string q = "\"";

        for( char c : aText )
            q += c == '"' ? std::string( "\"\"" ) : std::string( 1, c );

        return q + "\"";
    };

    std::vector<std::string> alt = { quoted( aWord ) + "*" };
    std::string              up;

    for( char c : aWord )
        up += (char) std::toupper( static_cast<unsigned char>( c ) );

    // 16PIN / 16-PIN / 16PINS / 16POS / 16P: "16P" (exact: 16P* would find 16PF), and the long forms
    size_t digits = 0;

    while( digits < up.size() && std::isdigit( static_cast<unsigned char>( up[digits] ) ) )
        digits++;

    if( digits > 0 && digits < up.size() )
    {
        std::string rest = up.substr( digits );

        if( rest[0] == '-' )
            rest = rest.substr( 1 );

        if( rest == "P" || rest == "PIN" || rest == "PINS" || rest == "POS" || rest == "POSITION" || rest == "WAY" )
        {
            const std::string n = up.substr( 0, digits );
            alt = { quoted( n + "P" ), quoted( n + "PIN" ) + "*", quoted( n + "POS" ) + "*", quoted( n + "-PIN" ) + "*" };
        }
    }

    if( aWord.find( '-' ) != std::string::npos && aWord.front() != '-' && aWord.back() != '-' && alt.size() == 1 )
    {
        std::string joined, spaced;

        for( char c : aWord )
        {
            joined += c == '-' ? std::string() : std::string( 1, c );
            spaced += c == '-' ? ' ' : c;
        }

        alt.push_back( quoted( joined ) + "*" );
        alt.push_back( quoted( spaced ) + "*" );
    }

    if( alt.size() == 1 )
        return alt[0];

    std::string t;

    for( const std::string& a : alt )
        t += ( t.empty() ? "(" : " OR " ) + a;

    return t + ")";
}

bool IndexEntry( const std::string& aLcsc, INDEX_ENTRY& aOut )
{
    std::lock_guard<std::mutex> lock( g_lock );
    wxString path = wxString::FromUTF8( env( "KICADD_PARTS_DB" ) );

    if( path.IsEmpty() )
        path = indexPath();

    std::string digits = aLcsc;

    if( !digits.empty() && ( digits[0] == 'C' || digits[0] == 'c' ) )
        digits = digits.substr( 1 );

    if( digits.empty() || digits.find_first_not_of( "0123456789" ) != std::string::npos || digits.size() > 15
        || !wxFileName::FileExists( path ) )
        return false;

    DB db;

    if( sqlite3_open_v2( path.ToStdString( wxConvUTF8 ).c_str(), &db.db, SQLITE_OPEN_READONLY, nullptr ) != SQLITE_OK )
        return false;

    aOut.date = meta( db.db, "date" );
    STMT one;

    if( aOut.date.empty()
        || sqlite3_prepare_v2( db.db, "SELECT basic, preferred, stock, subcategory, description, package, mfr, manufacturer, value, unit "
                                       "FROM parts WHERE lcsc = ?", -1, &one.st, nullptr ) != SQLITE_OK )
        return false;

    sqlite3_bind_int64( one.st, 1, std::stoll( digits ) );

    if( sqlite3_step( one.st ) != SQLITE_ROW )
        return false;

    aOut.kind = sqlite3_column_int( one.st, 0 ) ? "basic" : sqlite3_column_int( one.st, 1 ) ? "preferred" : "extended";
    aOut.stock = sqlite3_column_int64( one.st, 2 );
    aOut.cls = text( one.st, 3 );

    if( aOut.cls.empty() )
        aOut.cls = classOf( text( one.st, 4 ), text( one.st, 5 ), subcategories( db.db ) );

    aOut.description = text( one.st, 4 );
    aOut.package = text( one.st, 5 );
    aOut.mfr = text( one.st, 6 );
    aOut.manufacturer = text( one.st, 7 );
    aOut.unit = text( one.st, 9 );

    if( sqlite3_column_type( one.st, 8 ) != SQLITE_NULL )
        aOut.value = sqlite3_column_double( one.st, 8 );

    return true;
}


bool SearchParts( const kicadd::board::LcscSearch& aReq, kicadd::board::LcscSearchResponse& aOut, std::string& aError )
{
    std::unique_lock<std::mutex> lock( g_lock );

    // --- the index
    wxString path = wxString::FromUTF8( env( "KICADD_PARTS_DB" ) );
    bool     fixed = !path.IsEmpty();

    if( !fixed )
        path = indexPath();

    std::string note;

    auto open = [&]( DB& aDb ) -> bool
    {
        return sqlite3_open_v2( path.ToStdString( wxConvUTF8 ).c_str(), &aDb.db, SQLITE_OPEN_READONLY, nullptr ) == SQLITE_OK
               && !meta( aDb.db, "date" ).empty();
    };

    std::unique_ptr<DB> db = std::make_unique<DB>();
    bool                have = wxFileName::FileExists( path ) && open( *db );

    if( !fixed && ( !have || aReq.update() || ageDays( meta( db->db, "date" ) ) > MAX_AGE_DAYS ) )
    {
        db.reset();
        std::string err;

        if( download( path, err ) )
        {
            note = have ? "parts index updated" : "parts index downloaded";
        }
        else if( have )
        {
            note = "could not update the parts index (" + err + "); using the old one";
        }
        else
        {
            aError = err + " (the parts index is needed once, about 45 MB)";
            return false;
        }

        db = std::make_unique<DB>();

        if( !open( *db ) )
        {
            aError = "the parts index could not be opened";
            return false;
        }
    }
    else if( !have )
    {
        aError = "no parts index at " + path.ToStdString( wxConvUTF8 );
        return false;
    }

    aOut.set_index_date( meta( db->db, "date" ) );

    // --- the second-order parameters the index has (an index from before them: none)
    std::map<std::string, PARAM_NAME> names = paramNames( db->db );

    // --- these parts by number (the simulator's models): structured, any stock, no live check
    if( aReq.lcsc_size() > 0 )
    {
        STMT one;
        STMT par;

        if( sqlite3_prepare_v2( db->db,
                                "SELECT lcsc, mfr, manufacturer, package, description, basic, preferred, stock, price, "
                                "subcategory, value, unit, voltage, dielectric, tolerance, power, current FROM parts WHERE lcsc = ?",
                                -1, &one.st, nullptr ) != SQLITE_OK
            || ( !names.empty()
                 && sqlite3_prepare_v2( db->db, "SELECT name, value, cond FROM params WHERE lcsc = ?", -1, &par.st, nullptr ) != SQLITE_OK ) )
        {
            aError = std::string( "parts index query: " ) + sqlite3_errmsg( db->db );
            return false;
        }

        for( const std::string& code : aReq.lcsc() )
        {
            std::string digits = code;

            if( !digits.empty() && ( digits[0] == 'C' || digits[0] == 'c' ) )
                digits = digits.substr( 1 );

            if( digits.empty() || digits.find_first_not_of( "0123456789" ) != std::string::npos || digits.size() > 15 )
                continue;

            const int64_t n = std::stoll( digits );
            sqlite3_reset( one.st );
            sqlite3_bind_int64( one.st, 1, n );

            if( sqlite3_step( one.st ) != SQLITE_ROW )
                continue;

            kicadd::board::LcscHit* h = aOut.add_hits();
            h->set_lcsc( "C" + digits );
            h->set_mfr( text( one.st, 1 ) );
            h->set_manufacturer( text( one.st, 2 ) );
            h->set_package( text( one.st, 3 ) );
            h->set_description( text( one.st, 4 ) );
            h->set_basic( sqlite3_column_int( one.st, 5 ) != 0 );
            h->set_preferred( sqlite3_column_int( one.st, 6 ) != 0 );
            h->set_stock( sqlite3_column_int64( one.st, 7 ) );
            h->set_price( sqlite3_column_type( one.st, 8 ) == SQLITE_NULL ? -1 : sqlite3_column_double( one.st, 8 ) );
            h->set_live_stock( -1 );
            h->set_subcategory( text( one.st, 9 ) );

            if( h->subcategory().empty() )
                h->set_described_class( classOf( h->description(), h->package(), subcategories( db->db ) ) );

            h->set_value( sqlite3_column_double( one.st, 10 ) );
            h->set_unit( text( one.st, 11 ) );
            h->set_voltage( sqlite3_column_double( one.st, 12 ) );
            h->set_dielectric( text( one.st, 13 ) );
            h->set_tolerance( sqlite3_column_double( one.st, 14 ) );
            h->set_power( sqlite3_column_double( one.st, 15 ) );
            h->set_current( sqlite3_column_double( one.st, 16 ) );

            if( par.st )
            {
                sqlite3_reset( par.st );
                sqlite3_bind_int64( par.st, 1, n );

                while( sqlite3_step( par.st ) == SQLITE_ROW )
                {
                    ( *h->mutable_values() )[text( par.st, 0 )] = sqlite3_column_double( par.st, 1 );

                    if( !text( par.st, 2 ).empty() )
                        ( *h->mutable_conds() )[text( par.st, 0 )] = text( par.st, 2 );
                }

                h->set_params( partParams( db->db, n, names ) );
            }
        }

        aOut.set_total( aOut.hits_size() );
        aOut.set_note( note );
        return true;
    }

    // --- the query
    std::vector<std::string> where;
    std::string              sql;

    struct BIND
    {
        bool        isText;
        std::string s;
        double      d;
    };

    std::vector<BIND> binds;
    std::string       described;   // the category's word, where the parts without one are matched too
    auto bindText = [&]( const std::string& s ) { binds.push_back( { true, s, 0 } ); return std::string( "?" ); };
    auto bindNum = [&]( double d ) { binds.push_back( { false, {}, d } ); return std::string( "?" ); };

    std::string unit;
    std::string cat = lower( aReq.category() );

    if( cat.find( "capacitor" ) != std::string::npos || cat == "cap" || cat == "c" )
        unit = "F";
    else if( cat.find( "resistor" ) != std::string::npos || cat == "res" || cat == "r" )
        unit = "Ω";
    else if( cat.find( "inductor" ) != std::string::npos || cat == "l" )
        unit = "H";
    else if( !cat.empty() )
    {
        // (one bind per statement: the operands of + are evaluated in no fixed order)
        std::string a = bindText( "%" + cat + "%" );
        std::string b = bindText( "%" + cat + "%" );
        // a quarter of the parts have no category in the data: theirs is what the description ends in
        std::string c = bindText( cat );
        described = cat;
        where.push_back( "(lower(p.category) LIKE " + a + " OR lower(p.subcategory) LIKE " + b
                         + " OR (p.subcategory = '' AND kd_class_has(p.description, p.package, " + c + ")))" );

        if( sqlite3_create_function( db->db, "kd_class_has", 3, SQLITE_UTF8 | SQLITE_DETERMINISTIC,
                                     const_cast<std::set<std::string>*>( &subcategories( db->db ) ), sqlClassHas, nullptr, nullptr )
            != SQLITE_OK )
        {
            aError = std::string( "parts index query: " ) + sqlite3_errmsg( db->db );
            return false;
        }
    }

    const std::string catUnit = unit;   // the category's (an inductor's H), kept for a value in A

    if( !aReq.value().empty() )
    {
        double v = 0;

        if( !ParseValue( aReq.value(), v, unit ) )
        {
            aError = "value \"" + aReq.value() + "\" not understood (e.g. 100nF, 10k, 4k7, 2.2uH, 12MHz, 500mA)";
            return false;
        }

        if( unit.empty() )
        {
            aError = "value \"" + aReq.value() + "\": give a unit (F, H, Ω, Hz, A) or a category";
            return false;
        }

        if( unit == "Hz" || unit == "A" )
        {
            // no column of its own for a frequency; a current is the rating column (fuses,
            // switches) or, for an inductor, a word of the description: matched as the words the
            // catalogue writes ("12MHz", "32.768kHz", "500mA", "1.5A")
            static const std::vector<std::pair<double, std::string>> prefixes = {
                { 1e9, "G" }, { 1e6, "M" }, { 1e3, "k" }, { 1, "" }, { 1e-3, "m" }, { 1e-6, "u" } };
            std::vector<std::string> words;

            for( const auto& [f, pre] : prefixes )
            {
                const double n = v / f;

                if( n < 1 - 1e-9 && f != 1e-6 )
                    continue;

                char buf[48];
                std::snprintf( buf, sizeof( buf ), "%.10g", n );
                words.push_back( std::string( buf ) + pre + unit );

                for( const char* fmt : { "%.1f", "%.3f" } )
                {
                    std::snprintf( buf, sizeof( buf ), fmt, n );
                    std::string w = std::string( buf ) + pre + unit;

                    if( std::find( words.begin(), words.end(), w ) == words.end() && std::fabs( std::atof( buf ) - n ) < 1e-9 * n )
                        words.push_back( w );
                }

                break;
            }

            std::string any;

            for( const std::string& w : words )
                any += ( any.empty() ? "" : " OR " ) + std::string( "(' ' || p.description || ' ') LIKE " ) + bindText( "% " + w + " %" );

            if( unit == "A" )
            {
                std::string lo = bindNum( v * 0.999 );
                std::string hi = bindNum( v * 1.001 );
                any += " OR p.current BETWEEN " + lo + " AND " + hi;
            }

            where.push_back( "(" + any + ")" );

            if( !catUnit.empty() && catUnit != unit )
                where.push_back( "p.unit = " + bindText( catUnit ) );
        }
        else
        {
            where.push_back( "p.unit = " + bindText( unit ) );
            std::string lo = bindNum( v * 0.999 );
            std::string hi = bindNum( v * 1.001 );
            where.push_back( "p.value BETWEEN " + lo + " AND " + hi );
        }
    }
    else if( !unit.empty() )
    {
        where.push_back( "p.unit = " + bindText( unit ) );
    }

    if( !aReq.package().empty() )
    {
        // the package name or a run of its words: "LQFP-48" finds LQFP-48(7x7), "3225" finds
        // SMD-3225-4P, "SOT-23" finds SOT-23-3 (words split at - _ ( ) , / and space)
        auto words = []( const std::string& aCol )
        {
            std::string e = "upper(" + aCol + ")";

            for( const char* d : { "-", "_", "(", ")", ",", "/" } )
                e = "replace(" + e + ", '" + d + "', ' ')";

            return "(' ' || " + e + " || ' ')";
        };

        std::string pkg;

        for( char c : aReq.package() )
            pkg += std::strchr( "-_(),/", c ) ? ' ' : (char) std::toupper( (unsigned char) c );

        std::string a = bindText( aReq.package() );
        std::string b = bindText( "% " + pkg + " %" );
        where.push_back( "(p.package = " + a + " OR " + words( "p.package" ) + " LIKE " + b + ")" );
    }

    if( aReq.tolerance() > 0 )
        where.push_back( "p.tolerance <= " + bindNum( aReq.tolerance() + 1e-9 ) );

    if( aReq.voltage_min() > 0 )
        where.push_back( "p.voltage >= " + bindNum( aReq.voltage_min() - 1e-9 ) );

    if( !aReq.dielectric().empty() )
    {
        std::string d = aReq.dielectric();
        std::transform( d.begin(), d.end(), d.begin(), ::toupper );

        if( d == "NP0" || d == "COG" )
            d = "C0G";

        where.push_back( "p.dielectric = " + bindText( d ) );
    }

    if( aReq.basic_only() )
        where.push_back( "p.basic = 1" );

    if( !aReq.where().empty() && names.empty() )
    {
        aError = "this parts index has no part parameters yet (it predates them): try update=true";
        return false;
    }

    // where_known: the parameter's condition, or no value for it (sorted after; said per hit)
    std::vector<std::string> knownNames;

    if( !aReq.where_known().empty() && names.empty() )
    {
        aError = "this parts index has no part parameters yet (it predates them): try update=true";
        return false;
    }

    for( const auto& [name, condition] : aReq.where_known() )
    {
        auto it = names.find( name );

        if( it == names.end() )
        {
            aError = "no parameter " + name + "; the index has " + paramList( names );
            return false;
        }

        double      lo = 0, hi = 0;
        std::string op, why;

        if( !parseCondition( condition, it->second.unit, op, lo, hi, why ) )
        {
            aError = name + ": \"" + condition + "\" " + why;
            return false;
        }

        const std::string n = bindText( name );
        std::string       sub = "(p.lcsc NOT IN (SELECT lcsc FROM params WHERE name = " + n + ") OR p.lcsc IN (SELECT lcsc FROM params WHERE name = ";
        std::string       cmp;
        sub += bindText( name ) + " AND ";

        if( !valueCondition( name, op, lo, hi, bindNum, cmp, why ) )
        {
            aError = name + ": \"" + condition + "\" " + why;
            return false;
        }

        where.push_back( sub + cmp + "))" );
        knownNames.push_back( name );   // one of the index's own names (checked above)
    }

    // (which conditions and values are where's: the parts they leave out for want of data are counted)
    const size_t paramCond = where.size(), paramBind = binds.size();

    for( const auto& [name, condition] : aReq.where() )
    {
        auto it = names.find( name );

        if( it == names.end() )
        {
            aError = "where: no parameter " + name + "; the index has " + paramList( names );
            return false;
        }

        double      lo = 0, hi = 0;
        std::string op, why;

        if( !parseCondition( condition, it->second.unit, op, lo, hi, why ) )
        {
            aError = "where " + name + ": \"" + condition + "\" " + why + " (e.g. \"<=20m\", \">=30\", \"1u..10u\"; "
                     + ( it->second.unit.empty() ? std::string( "1 yes, 0 no" ) : "in " + it->second.unit ) + ")";
            return false;
        }

        std::string sub = "p.lcsc IN (SELECT lcsc FROM params WHERE name = " + bindText( name ) + " AND ";
        std::string cmp;

        if( !valueCondition( name, op, lo, hi, bindNum, cmp, why ) )
        {
            aError = "where " + name + ": \"" + condition + "\" " + why;
            return false;
        }

        where.push_back( sub + cmp + ")" );
    }

    const size_t paramCondEnd = where.size(), paramBindEnd = binds.size();

    // a keyword of LCSC part numbers only ("C14289 C25804"): those parts, looked up by number
    // (the full-text index has no part numbers), in stock or not
    std::vector<int64_t> numbers;
    {
        std::istringstream in( aReq.keyword() );
        std::string        word;
        bool               all = !aReq.keyword().empty();

        while( all && in >> word )
        {
            while( !word.empty() && word.back() == ',' )
                word.pop_back();

            all = word.size() >= 2 && ( word[0] == 'C' || word[0] == 'c' )
                  && std::all_of( word.begin() + 1, word.end(), []( char c ) { return std::isdigit( (unsigned char) c ); } );

            if( all )
                numbers.push_back( std::stoll( word.substr( 1 ) ) );
        }

        if( !all )
            numbers.clear();
    }

    where.push_back( "p.stock >= " + bindNum( numbers.empty() ? (double) std::max<int64_t>( 1, aReq.min_stock() ) : 0.0 ) );

    std::string from = "parts p";

    if( !numbers.empty() )
    {
        std::string in;

        for( int64_t n : numbers )
            in += ( in.empty() ? "" : ", " ) + bindNum( (double) n );

        where.push_back( "p.lcsc IN (" + in + ")" );
    }
    else if( !aReq.keyword().empty() )
    {
        // every word, as a prefix ("AMS1117" finds "AMS1117-3.3")
        std::string match, word;
        std::string kw = aReq.keyword() + " ";

        for( char c : kw )
        {
            if( std::isspace( static_cast<unsigned char>( c ) ) || c == ',' )
            {
                if( !word.empty() )
                {
                    match += ( match.empty() ? "" : " AND " ) + keywordTerm( word );
                    word.clear();
                }
            }
            else
            {
                word += c;
            }
        }

        if( !match.empty() )
        {
            from = "fts JOIN parts p ON p.lcsc = fts.rowid";
            where.push_back( "fts MATCH " + bindText( match ) );
        }
    }

    if( where.size() <= 1 )
    {
        aError = "say what to look for: value, keyword, category, package...";
        return false;
    }

    std::string cond;

    for( const std::string& w : where )
        cond += ( cond.empty() ? " WHERE " : " AND " ) + w;

    auto bindAll = [&]( sqlite3_stmt* aSt )
    {
        for( size_t i = 0; i < binds.size(); ++i )
        {
            if( binds[i].isText )
                sqlite3_bind_text( aSt, (int) i + 1, binds[i].s.c_str(), -1, SQLITE_TRANSIENT );
            else
                sqlite3_bind_double( aSt, (int) i + 1, binds[i].d );
        }
    };

    {
        STMT s;

        if( sqlite3_prepare_v2( db->db, ( "SELECT count(*) FROM " + from + cond ).c_str(), -1, &s.st, nullptr ) != SQLITE_OK )
        {
            aError = std::string( "parts index query: " ) + sqlite3_errmsg( db->db );
            return false;
        }

        bindAll( s.st );

        if( sqlite3_step( s.st ) == SQLITE_ROW )
            aOut.set_total( sqlite3_column_int64( s.st, 0 ) );
    }

    // where: the category's parts with no parameters at all (no category in the data), left out
    if( !described.empty() && paramCondEnd > paramCond )
    {
        std::string rest = " WHERE p.subcategory = ''";

        for( size_t i = 0; i < where.size(); ++i )
        {
            if( i < paramCond || i >= paramCondEnd )
                rest += " AND " + where[i];
        }

        std::vector<BIND> all = binds;
        binds.erase( binds.begin() + paramBind, binds.begin() + paramBindEnd );
        STMT s;

        if( sqlite3_prepare_v2( db->db, ( "SELECT count(*) FROM " + from + rest ).c_str(), -1, &s.st, nullptr ) == SQLITE_OK )
        {
            bindAll( s.st );

            if( sqlite3_step( s.st ) == SQLITE_ROW )
                aOut.set_no_params( sqlite3_column_int64( s.st, 0 ) );
        }

        binds = all;
    }

    const int limit = numbers.empty() ? ( aReq.limit() > 0 ? std::min( aReq.limit(), 50 ) : 8 )
                                      : std::min<int>( 50, (int) numbers.size() );
    STMT      s;
    // where_known: the parts with every one of those values first (the names are the index's own)
    std::string known;

    if( !knownNames.empty() )
    {
        std::string in;

        for( const std::string& n : knownNames )
            in += ( in.empty() ? "'" : ", '" ) + n + "'";

        known = "(SELECT count(*) FROM params WHERE params.lcsc = p.lcsc AND params.name IN (" + in + ")) DESC, ";
    }

    sql = "SELECT p.lcsc, p.mfr, p.manufacturer, p.package, p.description, p.basic, p.preferred, p.stock, p.price FROM "
          + from + cond + " ORDER BY " + known + "p.basic DESC, p.preferred DESC, p.stock DESC LIMIT " + std::to_string( limit );

    if( sqlite3_prepare_v2( db->db, sql.c_str(), -1, &s.st, nullptr ) != SQLITE_OK )
    {
        aError = std::string( "parts index query: " ) + sqlite3_errmsg( db->db );
        return false;
    }

    bindAll( s.st );

    while( sqlite3_step( s.st ) == SQLITE_ROW )
    {
        kicadd::board::LcscHit* h = aOut.add_hits();
        h->set_lcsc( "C" + std::to_string( sqlite3_column_int64( s.st, 0 ) ) );
        h->set_mfr( text( s.st, 1 ) );
        h->set_manufacturer( text( s.st, 2 ) );
        h->set_package( text( s.st, 3 ) );
        h->set_description( text( s.st, 4 ) );
        h->set_basic( sqlite3_column_int( s.st, 5 ) != 0 );
        h->set_preferred( sqlite3_column_int( s.st, 6 ) != 0 );
        h->set_stock( sqlite3_column_int64( s.st, 7 ) );
        h->set_price( sqlite3_column_type( s.st, 8 ) == SQLITE_NULL ? -1 : sqlite3_column_double( s.st, 8 ) );
        h->set_live_stock( -1 );
    }

    if( !names.empty() )
    {
        for( kicadd::board::LcscHit& h : *aOut.mutable_hits() )
            h.set_params( partParams( db->db, std::stoll( h.lcsc().substr( 1 ) ), names ) );

        STMT has;

        if( !knownNames.empty()
            && sqlite3_prepare_v2( db->db, "SELECT 1 FROM params WHERE lcsc = ? AND name = ?", -1, &has.st, nullptr ) == SQLITE_OK )
        {
            for( kicadd::board::LcscHit& h : *aOut.mutable_hits() )
            {
                for( const std::string& n : knownNames )
                {
                    sqlite3_reset( has.st );
                    sqlite3_bind_int64( has.st, 1, std::stoll( h.lcsc().substr( 1 ) ) );
                    sqlite3_bind_text( has.st, 2, n.c_str(), -1, SQLITE_TRANSIENT );

                    if( sqlite3_step( has.st ) != SQLITE_ROW )
                        h.add_unknown( n );
                }
            }
        }
    }

    // --- stage 2: today's stock and assembly for the first few
    // each is an EasyEDA request, and it answers only some 17 of them in a few minutes: the one
    // nobody asked for takes today's answer from the cache, and leaves the rest of them to the
    // parts being fetched
    lock.unlock();     // (FetchPart may look into the index itself: IndexEntry)

    const bool asked = aReq.live() != 0;
    const int  live = asked ? std::max( 0, aReq.live() ) : 1;

    for( int i = 0; i < aOut.hits_size() && i < live; ++i )
    {
        kicadd::board::LcscHit* h = aOut.mutable_hits( i );
        PART                    part;
        std::string             err;

        const bool today = !asked && CachedToday( h->lcsc() );

        if( !asked && !today && RequestsLately() >= SPARE_REQUESTS )
        {
            h->set_live_note( "not looked up today: easyeda.com's few requests are left for lcsc_fetch / sch_add_part" );
            continue;
        }

        if( FetchPart( h->lcsc(), !today, part, err, false ) && !part.local )
        {
            h->set_live_stock( part.stock );
            h->set_live_class( part.jlcClass );
            h->set_live_smt( part.jlcSmt );

            if( !part.note.empty() )
                h->set_live_note( part.note );
        }
        else
        {
            h->set_live_note( part.local ? part.note : err );
        }
    }

    aOut.set_note( note );
    return true;
}

} // namespace kicadd::lcsc


bool KicaddLcscSearchService( const std::string& aRequest, std::string& aResponse, std::string& aError )
{
    kicadd::board::LcscSearch         req;
    kicadd::board::LcscSearchResponse out;

    if( !req.ParseFromString( aRequest ) )
    {
        aError = "bad LcscSearch request";
        return false;
    }

    try
    {
        if( !kicadd::lcsc::SearchParts( req, out, aError ) )
            return false;
    }
    catch( const std::exception& e )
    {
        aError = std::string( "parts search failed: " ) + e.what();
        return false;
    }

    aResponse = out.SerializeAsString();
    return true;
}
