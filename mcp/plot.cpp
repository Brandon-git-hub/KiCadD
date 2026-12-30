/*
 * KiCadD MCP - charts as PNG (see plot.h).
 *
 * This file is part of KiCadD and is licensed GPL-3.0-or-later, like KiCad.
 */

#include "plot.h"

#include <algorithm>
#include <cmath>
#include <climits>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <iterator>
#include <map>
#include <mutex>
#include <utility>

#include <zlib.h>

namespace kicadd::mcp::plot
{

std::string EncodePng( int w, int h, const uint8_t* rgb )
{
    std::string raw;
    raw.reserve( size_t( h ) * ( w * 3 + 1 ) );

    for( int y = 0; y < h; ++y )
    {
        raw += '\0';
        raw.append( reinterpret_cast<const char*>( &rgb[size_t( y ) * w * 3] ), size_t( w ) * 3 );
    }

    uLongf      zlen = compressBound( raw.size() );
    std::string z( zlen, '\0' );

    if( compress2( reinterpret_cast<Bytef*>( z.data() ), &zlen, reinterpret_cast<const Bytef*>( raw.data() ), raw.size(), 6 ) != Z_OK )
        return {};

    z.resize( zlen );

    std::string out = "\x89PNG\r\n\x1a\n";

    auto be32 = []( uint32_t v )
    {
        std::string s( 4, '\0' );
        s[0] = char( v >> 24 );
        s[1] = char( v >> 16 );
        s[2] = char( v >> 8 );
        s[3] = char( v );
        return s;
    };

    auto chunk = [&]( const char* aType, const std::string& aData )
    {
        std::string body = std::string( aType, 4 ) + aData;
        out += be32( (uint32_t) aData.size() ) + body
               + be32( (uint32_t) crc32( 0, reinterpret_cast<const Bytef*>( body.data() ), (uInt) body.size() ) );
    };

    std::string ihdr = be32( w ) + be32( h ) + std::string( "\x08\x02\x00\x00\x00", 5 );
    chunk( "IHDR", ihdr );
    chunk( "IDAT", z );
    chunk( "IEND", "" );
    return out;
}


namespace
{

#include "plot_font.inc"

struct RGB
{
    uint8_t r, g, b;
};

// told apart with colour blindness too, in this order
const RGB PALETTE[] = { { 37, 125, 224 }, { 244, 114, 48 },  { 0, 184, 148 }, { 242, 166, 0 },
                        { 238, 127, 172 }, { 0, 138, 23 }, { 106, 76, 226 } };
const RGB INK = { 25, 25, 25 }, INK2 = { 102, 102, 102 }, GRID = { 222, 222, 222 }, MINOR = { 241, 241, 241 },
          FRAME = { 194, 194, 194 }, PAPER = { 255, 255, 255 };

using POINTS = std::vector<std::pair<double, double>>;


struct GLYPH
{
    double              advance = 0;
    std::vector<POINTS> contours;   ///< 1 to the em, Y down
};


const std::map<char32_t, GLYPH>& glyphs( bool aBold )
{
    auto load = []( const FONT_DEF* aDef, size_t aCount )
    {
        std::map<char32_t, GLYPH> out;

        for( size_t k = 0; k < aCount; ++k )
        {
            GLYPH       gl;
            const char* p = aDef[k].path;
            gl.advance = aDef[k].advance / 1000.0;

            auto point = [&p]() -> std::pair<double, double>
            {
                char*  end = nullptr;
                long   x = std::strtol( p, &end, 10 );
                long   y = std::strtol( end, &end, 10 );
                p = end;
                return { x / 1000.0, -y / 1000.0 };
            };

            while( *p )
            {
                const char op = *p++;

                if( op == 'M' )
                {
                    gl.contours.push_back( { point() } );
                }
                else if( op == 'L' )
                {
                    gl.contours.back().push_back( point() );
                }
                else
                {
                    const auto [ax, ay] = gl.contours.back().back();
                    const auto [bx, by] = point();
                    const auto [cx, cy] = point();

                    for( int i = 1; i <= 6; ++i )
                    {
                        const double t = i / 6.0, u = 1 - t;
                        gl.contours.back().emplace_back( u * u * ax + 2 * u * t * bx + t * t * cx,
                                                         u * u * ay + 2 * u * t * by + t * t * cy );
                    }
                }
            }

            out[aDef[k].cp] = std::move( gl );
        }

        return out;
    };

    static const std::map<char32_t, GLYPH> regular = load( PLOT_FONT, std::size( PLOT_FONT ) );
    static const std::map<char32_t, GLYPH> bold = load( PLOT_FONT_BOLD, std::size( PLOT_FONT_BOLD ) );
    return aBold ? bold : regular;
}


std::u32string decode( const std::string& aText )
{
    std::u32string out;

    for( size_t i = 0; i < aText.size(); )
    {
        unsigned char c = aText[i];

        if( c < 0x80 )
        {
            out += c;
            i += 1;
        }
        else if( ( c & 0xE0 ) == 0xC0 && i + 1 < aText.size() )
        {
            out += ( ( c & 0x1F ) << 6 ) | ( aText[i + 1] & 0x3F );
            i += 2;
        }
        else if( ( c & 0xF0 ) == 0xE0 && i + 2 < aText.size() )
        {
            out += ( ( c & 0x0F ) << 12 ) | ( ( aText[i + 1] & 0x3F ) << 6 ) | ( aText[i + 2] & 0x3F );
            i += 3;
        }
        else
        {
            out += U'?';
            i += 1;
        }
    }

    return out;
}


/// Drawn in the chart's own units (960 wide); aScale pixels to the unit.
class RASTER
{
public:
    RASTER( int aW, int aH, double aScale ) :
            k( aScale ), w( (int) std::lround( aW * aScale ) ), h( (int) std::lround( aH * aScale ) ), rgb( size_t( w ) * h * 3, 255 ),
            cov( size_t( w ) * h, 0.f )
    {
        unclip();
    }

    void fill( double x0, double y0, double x1, double y1, RGB c, double aAlpha = 1 )
    {
        for( int y = std::max( 0, px( y0 ) ); y < std::min( h, px( y1 ) ); ++y )
            for( int x = std::max( 0, px( x0 ) ); x < std::min( w, px( x1 ) ); ++x )
                put( x, y, c, aAlpha );
    }

    /// hairlines, on whole pixels
    void hline( double x0, double x1, double y, RGB c ) { rule( px( x0 ), px( y ), px( x1 ) + hair(), px( y ) + hair(), c ); }
    void vline( double x, double y0, double y1, RGB c ) { rule( px( x ), px( y0 ), px( x ) + hair(), px( y1 ) + hair(), c ); }

    /// a polyline, antialiased, aWidth units, inside the clip
    void stroke( const POINTS& aPts, double aWidth, RGB aColor, double aAlpha, bool aDashed = false )
    {
        if( aPts.size() < 2 )
            return;

        if( !aDashed )
        {
            solid( aPts, aWidth, aColor, aAlpha );
            return;
        }

        // 6 on, 4 off, along the line
        const double on = 6, period = 10;
        double       along = 0;
        POINTS       run;

        for( size_t i = 1; i < aPts.size(); ++i )
        {
            auto [x0, y0] = aPts[i - 1];
            auto [x1, y1] = aPts[i];
            double len = std::hypot( x1 - x0, y1 - y0 );
            double t = 0;

            while( t < len )
            {
                double phase = std::fmod( along, period );
                double step = std::max( std::min( len - t, phase < on ? on - phase : period - phase ), 1e-9 );
                std::pair<double, double> a{ x0 + ( x1 - x0 ) * t / len, y0 + ( y1 - y0 ) * t / len };
                std::pair<double, double> b{ x0 + ( x1 - x0 ) * ( t + step ) / len, y0 + ( y1 - y0 ) * ( t + step ) / len };

                if( phase < on )
                {
                    if( run.empty() )
                        run.push_back( a );

                    run.push_back( b );
                }
                else if( !run.empty() )
                {
                    solid( run, aWidth, aColor, aAlpha );
                    run.clear();
                }

                t += step;
                along += step;
            }
        }

        solid( run, aWidth, aColor, aAlpha );
    }

    void dot( double x, double y, double r, RGB aColor ) { solid( { { x, y }, { x, y } }, 2 * r, aColor, 1 ); }

    double measure( const std::string& aText, double aSize, bool aBold = false ) const
    {
        double width = 0;

        for( char32_t c : decode( aText ) )
            width += glyph( c, aBold ).advance * aSize;

        return width;
    }

    /// text with its baseline at y; anchor 0 left, 0.5 centre, 1 right; aUp: reading upwards
    double text( const std::string& aText, double x, double y, double aSize, RGB aColor, double aAnchor = 0, bool aBold = false, bool aUp = false )
    {
        const double width = measure( aText, aSize, aBold );
        double       pen = -width * aAnchor;

        for( char32_t c : decode( aText ) )
        {
            const GLYPH&        gl = glyph( c, aBold );
            std::vector<POINTS> outline = gl.contours;

            for( POINTS& contour : outline )
            {
                for( auto& [gx, gy] : contour )
                {
                    const double along = pen + gx * aSize, across = gy * aSize;
                    gx = ( aUp ? x + across : x + along ) * k;
                    gy = ( aUp ? y - along : y + across ) * k;
                }
            }

            fillOutline( outline, aColor );
            pen += gl.advance * aSize;
        }

        return width;
    }

    void clip( double x0, double y0, double x1, double y1 )
    {
        clipX0 = std::max( 0, px( x0 ) );
        clipY0 = std::max( 0, px( y0 ) );
        clipX1 = std::min( w, px( x1 ) );
        clipY1 = std::min( h, px( y1 ) );
    }

    void unclip()
    {
        clipX0 = clipY0 = 0;
        clipX1 = w;
        clipY1 = h;
    }

    std::string png() const { return EncodePng( w, h, rgb.data() ); }

    const double k;
    const int    w, h;   ///< pixels

private:
    int px( double v ) const { return (int) std::lround( v * k ); }
    int hair() const { return std::max( 1, (int) std::lround( k * 0.75 ) ); }

    static const GLYPH& glyph( char32_t c, bool aBold )
    {
        const auto& g = glyphs( aBold );
        auto        it = g.find( c );
        return it == g.end() ? g.at( U'?' ) : it->second;
    }

    void rule( int x0, int y0, int x1, int y1, RGB c )
    {
        for( int y = std::max( 0, y0 ); y < std::min( h, y1 ); ++y )
            for( int x = std::max( 0, x0 ); x < std::min( w, x1 ); ++x )
                put( x, y, c, 1 );
    }

    void solid( const POINTS& aPts, double aWidth, RGB aColor, double aAlpha )
    {
        const double r = aWidth * k / 2;
        int          bx0 = w, by0 = h, bx1 = -1, by1 = -1;

        for( size_t i = 1; i < aPts.size(); ++i )
        {
            const double x0 = aPts[i - 1].first * k, y0 = aPts[i - 1].second * k, x1 = aPts[i].first * k, y1 = aPts[i].second * k;

            if( !std::isfinite( x0 ) || !std::isfinite( y0 ) || !std::isfinite( x1 ) || !std::isfinite( y1 ) )
                continue;

            // (clamped as doubles: a value far off the axis does not fit an int)
            int ix0 = (int) std::clamp( std::floor( std::min( x0, x1 ) - r - 1 ), (double) clipX0, (double) clipX1 );
            int ix1 = (int) std::clamp( std::ceil( std::max( x0, x1 ) + r + 1 ), (double) clipX0, (double) clipX1 );
            int iy0 = (int) std::clamp( std::floor( std::min( y0, y1 ) - r - 1 ), (double) clipY0, (double) clipY1 );
            int iy1 = (int) std::clamp( std::ceil( std::max( y0, y1 ) + r + 1 ), (double) clipY0, (double) clipY1 );

            if( ix0 >= ix1 || iy0 >= iy1 )
                continue;

            const double dx = x1 - x0, dy = y1 - y0, l2 = dx * dx + dy * dy;

            for( int y = iy0; y < iy1; ++y )
            {
                for( int x = ix0; x < ix1; ++x )
                {
                    double qx = x + 0.5 - x0, qy = y + 0.5 - y0;
                    double t = l2 > 0 ? std::clamp( ( qx * dx + qy * dy ) / l2, 0.0, 1.0 ) : 0;
                    double d = std::hypot( qx - t * dx, qy - t * dy );
                    float  a = (float) std::clamp( r + 0.5 - d, 0.0, 1.0 );

                    if( a > 0 )
                    {
                        float& c = cov[size_t( y ) * w + x];
                        c = std::max( c, a );
                    }
                }
            }

            bx0 = std::min( bx0, ix0 );
            by0 = std::min( by0, iy0 );
            bx1 = std::max( bx1, ix1 );
            by1 = std::max( by1, iy1 );
        }

        for( int y = by0; y < by1; ++y )
        {
            for( int x = bx0; x < bx1; ++x )
            {
                float& c = cov[size_t( y ) * w + x];

                if( c > 0 )
                {
                    put( x, y, aColor, c * aAlpha );
                    c = 0;
                }
            }
        }
    }

    /// closed contours in pixels, filled: each edge adds its signed area to the pixels it crosses,
    /// a running sum along the row gives the coverage
    void fillOutline( const std::vector<POINTS>& aContours, RGB aColor )
    {
        double x0 = 1e9, y0 = 1e9, x1 = -1e9, y1 = -1e9;

        for( const POINTS& c : aContours )
        {
            for( auto [x, y] : c )
            {
                x0 = std::min( x0, x );
                y0 = std::min( y0, y );
                x1 = std::max( x1, x );
                y1 = std::max( y1, y );
            }
        }

        if( x0 > x1 || x1 < 0 || y1 < 0 || x0 > w || y0 > h )
            return;

        const int          ox = (int) std::floor( x0 ), oy = (int) std::floor( y0 );
        const int          bw = (int) std::ceil( x1 ) - ox + 3, bh = (int) std::ceil( y1 ) - oy + 1;
        std::vector<float> acc( size_t( bw ) * bh, 0.f );

        auto edge = [&]( double ax, double ay, double bx, double by )
        {
            if( ay == by )
                return;

            const double dir = ay < by ? 1 : -1;

            if( ay > by )
            {
                std::swap( ax, bx );
                std::swap( ay, by );
            }

            const double slope = ( bx - ax ) / ( by - ay );
            double       x = ax;

            for( int row = (int) ay; row < bh && row < by; ++row )
            {
                const double dy = std::min( row + 1.0, by ) - std::max( (double) row, ay );
                const double next = x + slope * dy, d = dy * dir;
                const double lo = std::min( x, next ), hi = std::max( x, next );
                const int    first = (int) lo, last = std::max( first + 1, (int) std::ceil( hi ) );
                float*       a = &acc[size_t( row ) * bw];
                double       before = 0;   // the edge's area share left of each pixel's right side

                for( int i = first; i < last; ++i )
                {
                    // mean over the crossed height of the part of pixel i to the right of the edge
                    double part;

                    if( hi - lo < 1e-9 )
                    {
                        part = i + 1 - lo;
                    }
                    else
                    {
                        const double from = std::max( lo, (double) i ), to = std::min( hi, i + 1.0 );
                        part = ( ( from - lo ) + ( to - from ) * ( i + 1 - ( from + to ) / 2 ) ) / ( hi - lo );
                    }

                    a[i] += (float) ( d * ( part - before ) );
                    before = part;
                }

                a[last] += (float) ( d * ( 1 - before ) );
                x = next;
            }
        };

        for( const POINTS& c : aContours )
        {
            for( size_t i = 0; i < c.size(); ++i )
            {
                const auto& p = c[i];
                const auto& q = c[( i + 1 ) % c.size()];
                edge( p.first - ox, p.second - oy, q.first - ox, q.second - oy );
            }
        }

        for( int y = 0; y < bh; ++y )
        {
            float sum = 0;

            for( int x = 0; x < bw; ++x )
            {
                sum += acc[size_t( y ) * bw + x];
                put( ox + x, oy + y, aColor, std::min( 1.f, std::fabs( sum ) ) );
            }
        }
    }

    void put( int x, int y, RGB c, double a )
    {
        if( x < 0 || y < 0 || x >= w || y >= h || a <= 0.002 )
            return;

        uint8_t* p = &rgb[( size_t( y ) * w + x ) * 3];
        p[0] = uint8_t( p[0] + ( c.r - p[0] ) * a + 0.5 );
        p[1] = uint8_t( p[1] + ( c.g - p[1] ) * a + 0.5 );
        p[2] = uint8_t( p[2] + ( c.b - p[2] ) * a + 0.5 );
    }

    std::vector<uint8_t> rgb;
    std::vector<float>   cov;
    int                  clipX0 = 0, clipY0 = 0, clipX1 = 0, clipY1 = 0;
};


RGB lighter( RGB c, double k )
{
    return { uint8_t( c.r + ( 255 - c.r ) * k ), uint8_t( c.g + ( 255 - c.g ) * k ), uint8_t( c.b + ( 255 - c.b ) * k ) };
}


struct AXIS
{
    double lo = 0, hi = 1;
    bool   log = false;

    double map( double v, double a0, double a1 ) const
    {
        double t = log ? ( std::log10( v ) - std::log10( lo ) ) / ( std::log10( hi ) - std::log10( lo ) ) : ( v - lo ) / ( hi - lo );
        return a0 + t * ( a1 - a0 );
    }

    /// the 2..9 between a log axis's decades
    std::vector<double> minor() const
    {
        std::vector<double> out;

        for( int d = (int) std::floor( std::log10( lo ) ); log && d <= (int) std::floor( std::log10( hi ) ); ++d )
        {
            for( int m = 2; m <= 9; ++m )
            {
                const double v = m * std::pow( 10.0, d );

                if( v > lo && v < hi )
                    out.push_back( v );
            }
        }

        return out;
    }

    /// (value, labelled)
    std::vector<std::pair<double, bool>> ticks() const
    {
        std::vector<std::pair<double, bool>> out;

        if( log )
        {
            int d0 = (int) std::floor( std::log10( lo ) + 1e-9 ), d1 = (int) std::ceil( std::log10( hi ) - 1e-9 );
            int every = std::max( 1, ( d1 - d0 + 7 ) / 8 );

            for( int d = d0; d <= d1; ++d )
            {
                for( int m : { 1, 2, 5 } )
                {
                    if( m != 1 && d1 - d0 > 3 )
                        continue;

                    double v = m * std::pow( 10.0, d );

                    if( v >= lo * ( 1 - 1e-9 ) && v <= hi * ( 1 + 1e-9 ) )
                        out.emplace_back( v, m == 1 ? ( d - d0 ) % every == 0 : d1 - d0 <= 1 );
                }
            }

            return out;
        }

        double raw = ( hi - lo ) / 6, mag = std::pow( 10.0, std::floor( std::log10( raw ) ) ), step = mag;

        for( double k : { 1.0, 2.0, 5.0, 10.0 } )
        {
            if( k * mag >= raw )
            {
                step = k * mag;
                break;
            }
        }

        for( double v = std::ceil( lo / step - 1e-9 ) * step; v <= hi + step * 1e-9; v += step )
            out.emplace_back( std::fabs( v ) < step * 1e-9 ? 0.0 : v, true );

        return out;
    }
};


AXIS range( std::vector<double> aValues, bool aLog, double aPad )
{
    AXIS a;
    a.log = aLog;
    double lo = 1e300, hi = -1e300;

    for( double v : aValues )
    {
        if( !std::isfinite( v ) || ( aLog && v <= 0 ) )
            continue;

        lo = std::min( lo, v );
        hi = std::max( hi, v );
    }

    if( lo > hi )
    {
        lo = aLog ? 1 : 0;
        hi = aLog ? 10 : 1;
    }

    if( aLog )
    {
        if( hi / lo < 1.5 )
        {
            lo /= 1.25;
            hi *= 1.25;
        }

        double k = std::pow( hi / lo, aPad );
        a.lo = lo / k;
        a.hi = hi * k;
    }
    else
    {
        if( hi - lo < 1e-12 * std::max( 1.0, std::fabs( hi ) ) )
        {
            double d = std::fabs( hi ) > 0 ? std::fabs( hi ) * 0.1 : 1;
            lo -= d;
            hi += d;
        }

        double d = ( hi - lo ) * aPad;
        a.lo = lo - d;
        a.hi = hi + d;
    }

    return a;
}


std::string number( double v, int aSig = 3 )
{
    char buf[48];
    std::snprintf( buf, sizeof buf, "%.*g", aSig, v );
    std::string s = buf;

    if( s.find( 'e' ) == std::string::npos && s.find( '.' ) != std::string::npos )
    {
        while( s.back() == '0' )
            s.pop_back();

        if( s.back() == '.' )
            s.pop_back();
    }

    return s == "-0" ? "0" : s;
}

} // namespace


std::string Tick( double aValue, const std::string& aUnit, double aStep )
{
    // enough digits that neighbouring ticks differ: a 2 mV span at 3.13 V reads 3.1305 V, not 3.13 V
    int sig = 3;

    if( aStep > 0 && aValue != 0 )
        sig = std::clamp( (int) std::floor( std::log10( std::fabs( aValue ) ) + 1e-9 ) - (int) std::floor( std::log10( aStep ) + 1e-9 ) + 1, 3, 9 );

    if( aUnit == "dB" || aUnit == "°" || aUnit == "%" || aUnit.empty() )
        return number( aValue, sig ) + ( aUnit.empty() ? "" : aUnit == "°" || aUnit == "%" ? aUnit : " " + aUnit );

    if( aValue == 0 )
        return "0";

    static const char* PREFIX[] = { "f", "p", "n", "µ", "m", "", "k", "M", "G", "T" };
    int                e = (int) std::floor( std::log10( std::fabs( aValue ) ) / 3 + 1e-9 );
    e = std::clamp( e, -5, 4 );
    return number( aValue / std::pow( 1000.0, e ), sig ) + " " + PREFIX[e + 5] + aUnit;
}


namespace
{

/// an axis's name when the tool gives none
std::string quantity( const std::string& aUnit )
{
    static const std::map<std::string, std::string> NAMES = { { "Hz", "Frequency" }, { "s", "Time" },      { "V", "Voltage" },
                                                              { "A", "Current" },    { "Ω", "Impedance" }, { "dB", "Magnitude" },
                                                              { "°", "Phase" } };
    auto it = NAMES.find( aUnit );
    return it == NAMES.end() ? std::string() : it->second;
}


/// one name in the legend above a panel
struct KEY
{
    std::string label;
    RGB         color;
    bool        faint = false, dashed = false;
    double      x = 0;
    int         row = 0;
};

const double TEXT = 12, KEY_LINE = 22, KEY_ROW = 19;


/// the panel's legend laid out in rows between x0 and x1, three at most ("+4 more")
std::vector<KEY> legend( const PANEL& aPanel, const RASTER& aImg, double x0, double x1 )
{
    std::vector<KEY> keys;
    double           x = x0;
    int              row = 0;
    size_t           skipped = 0;

    for( size_t si = 0; si < aPanel.series.size(); ++si )
    {
        const SERIES& s = aPanel.series[si];

        if( s.label.empty() )
            continue;

        const double width = KEY_LINE + 7 + aImg.measure( s.label, TEXT );

        if( x > x0 && x + width > x1 )
        {
            x = x0;
            row++;
        }

        if( row > 2 || ( row == 2 && x + width > x1 - 70 ) )
        {
            skipped++;
            continue;
        }

        keys.push_back( { s.label, PALETTE[( s.color >= 0 ? s.color : (int) si ) % std::size( PALETTE )], s.faint, s.dashed, x, row } );
        x += width + 22;
    }

    if( skipped )
        keys.push_back( { "+" + std::to_string( skipped ) + " more", PAPER, false, false, x1 - 70 - KEY_LINE, 2 } );

    return keys;
}


/// pixels to the unit: 1 for the agent (an image's size is its cost); KICADD_PLOT_SCALE for
/// pictures meant for people
double plotScale()
{
    const char* e = std::getenv( "KICADD_PLOT_SCALE" );
    const double k = e ? std::atof( e ) : 1;
    return k >= 1 && k <= 4 ? k : 1;
}

} // namespace


std::string Png( const CHART& aChart )
{
    if( aChart.panels.empty() )
        return {};

    const int    W = std::clamp( aChart.width, 320, 2400 );
    const double left = 88, right = 28, top = aChart.title.empty() ? 12 : 42, gap = 20, bottom = 52;
    const double x0 = left, x1 = W - right;
    const double scale = plotScale();
    std::vector<std::vector<KEY>> keys;
    double                        height = top + bottom + gap * ( aChart.panels.size() - 1.0 );

    auto keysHeight = []( const std::vector<KEY>& aKeys ) { return aKeys.empty() ? 0.0 : ( aKeys.back().row + 1 ) * KEY_ROW + 6; };

    {
        const RASTER ruler( 1, 1, 1 );

        for( const PANEL& p : aChart.panels )
        {
            keys.push_back( legend( p, ruler, x0, x1 ) );
            height += keysHeight( keys.back() ) + aChart.panelHeight;
        }
    }

    RASTER img( W, (int) std::ceil( height ), scale );

    // the shared x axis
    std::vector<double> xs;

    for( const PANEL& p : aChart.panels )
        for( const SERIES& s : p.series )
            xs.insert( xs.end(), s.x.begin(), s.x.end() );

    AXIS xa = range( xs, aChart.logX, 0 );

    if( !aChart.title.empty() )
        img.text( aChart.title, x0, 26, 16, INK, 0, true );

    double y0 = top;

    for( size_t pi = 0; pi < aChart.panels.size(); ++pi )
    {
        const PANEL& p = aChart.panels[pi];

        for( const KEY& key : keys[pi] )
        {
            const double ky = y0 + key.row * KEY_ROW + 8;
            img.stroke( { { key.x, ky }, { key.x + KEY_LINE, ky } }, key.faint ? 1.4 : 2.2, key.faint ? lighter( key.color, 0.35 ) : key.color, 1,
                        key.dashed );
            img.text( key.label, key.x + KEY_LINE + 7, ky + 4.3, TEXT, INK );
        }

        y0 += keysHeight( keys[pi] );

        const double        y1 = y0 + aChart.panelHeight;
        std::vector<double> ys;

        for( const SERIES& s : p.series )
        {
            for( size_t i = 0; i < s.y.size() && i < s.x.size(); ++i )
            {
                if( s.x[i] >= xa.lo && s.x[i] <= xa.hi )
                    ys.push_back( s.y[i] );
            }
        }

        if( p.limit )
            ys.push_back( *p.limit );

        AXIS ya = range( ys, p.logY, 0.05 );

        // grid and ticks; a linear axis's labels as precise as its step
        auto stepOf = []( const AXIS& aAx, const std::vector<std::pair<double, bool>>& aT )
        { return !aAx.log && aT.size() > 1 ? std::fabs( aT[1].first - aT[0].first ) : 0.0; };
        const auto   xt = xa.ticks(), yt = ya.ticks();
        const double xStep = stepOf( xa, xt ), yStep = stepOf( ya, yt );

        // (only where they stand clear of each other: a decade 40 or more wide)
        if( xa.log && std::fabs( xa.map( xa.lo * 10, x0, x1 ) - x0 ) >= 40 )
        {
            for( double v : xa.minor() )
                img.vline( xa.map( v, x0, x1 ), y0, y1, MINOR );
        }

        if( ya.log && std::fabs( ya.map( ya.lo * 10, y1, y0 ) - y1 ) >= 40 )
        {
            for( double v : ya.minor() )
                img.hline( x0, x1, ya.map( v, y1, y0 ), MINOR );
        }

        for( auto [v, lab] : xt )
        {
            const double x = xa.map( v, x0, x1 );
            img.vline( x, y0, y1, GRID );

            if( lab && pi + 1 == aChart.panels.size() )
                img.text( Tick( v, aChart.xUnit, xStep ), x, y1 + 18, TEXT, INK2, 0.5 );
        }

        for( auto [v, lab] : yt )
        {
            const double y = ya.map( v, y1, y0 );
            img.hline( x0, x1, y, GRID );

            if( lab )
                img.text( Tick( v, p.yUnit, yStep ), x0 - 8, y + 4.3, TEXT, INK2, 1 );
        }

        img.hline( x0, x1, y1, FRAME );
        img.vline( x0, y0, y1, FRAME );
        img.text( p.yLabel.empty() ? quantity( p.yUnit ) : p.yLabel, 18, ( y0 + y1 ) / 2, TEXT, INK2, 0.5, false, true );

        if( pi + 1 == aChart.panels.size() )
            img.text( aChart.xLabel.empty() ? quantity( aChart.xUnit ) : aChart.xLabel, ( x0 + x1 ) / 2, y1 + 40, TEXT, INK2, 0.5 );

        img.clip( x0, y0, x1 + 1, y1 + 1 );
        POINTS drawn;   // the lines, a point every few units (labels keep off them)

        if( p.limit )
        {
            double y = ya.map( *p.limit, y1, y0 );
            img.stroke( { { x0, y }, { x1, y } }, 1.5, INK2, 1, true );
        }

        // faint ones under the others
        for( int pass : { 0, 1 } )
        {
            for( size_t si = 0; si < p.series.size(); ++si )
            {
                const SERIES& s = p.series[si];

                if( s.faint != ( pass == 0 ) )
                    continue;

                const RGB    col = PALETTE[( s.color >= 0 ? s.color : (int) si ) % std::size( PALETTE )];
                POINTS       pts;
                const size_t n = std::min( s.x.size(), s.y.size() );

                // many more points than pixels: each pixel column's first, min, max and last
                if( n > size_t( 4 * ( x1 - x0 ) * scale ) )
                {
                    int    col0 = -1;
                    double fy = 0, mn = 0, mx = 0, ly = 0, cx = 0;
                    size_t imn = 0, imx = 0;

                    auto flush = [&]()
                    {
                        if( col0 < 0 )
                            return;

                        pts.emplace_back( cx, fy );
                        pts.emplace_back( cx, imn < imx ? mn : mx );
                        pts.emplace_back( cx, imn < imx ? mx : mn );
                        pts.emplace_back( cx, ly );
                    };

                    for( size_t i = 0; i < n; ++i )
                    {
                        if( ( xa.log && s.x[i] <= 0 ) || ( ya.log && s.y[i] <= 0 ) || !std::isfinite( s.y[i] ) )
                            continue;

                        double qx = xa.map( s.x[i], x0, x1 ), qy = ya.map( s.y[i], y1, y0 );
                        int    c = (int) ( qx * scale );

                        if( c != col0 )
                        {
                            flush();
                            col0 = c;
                            cx = qx;
                            fy = mn = mx = ly = qy;
                            imn = imx = i;
                        }

                        if( qy < mn )
                        {
                            mn = qy;
                            imn = i;
                        }

                        if( qy > mx )
                        {
                            mx = qy;
                            imx = i;
                        }

                        ly = qy;
                    }

                    flush();
                }
                else
                {
                    for( size_t i = 0; i < n; ++i )
                    {
                        if( ( xa.log && s.x[i] <= 0 ) || ( ya.log && s.y[i] <= 0 ) || !std::isfinite( s.y[i] ) )
                            continue;

                        pts.emplace_back( xa.map( s.x[i], x0, x1 ), ya.map( s.y[i], y1, y0 ) );
                    }
                }

                // a lone point: a short tick, still seen
                if( pts.size() == 1 )
                    pts.push_back( { pts[0].first + 2, pts[0].second } );

                img.stroke( pts, s.faint ? 1.4 : 2.0, s.faint ? lighter( col, 0.35 ) : col, s.faint ? 0.85 : 1, s.dashed );

                for( size_t i = 1; i < pts.size(); ++i )
                {
                    const double dx = pts[i].first - pts[i - 1].first, dy = pts[i].second - pts[i - 1].second;
                    const int    steps = (int) std::clamp( std::hypot( dx, dy ) / 4, 1.0, 1000.0 );

                    for( int t = 0; t < steps; ++t )
                        drawn.emplace_back( pts[i - 1].first + dx * t / steps, pts[i - 1].second + dy * t / steps );
                }
            }
        }

        img.unclip();

        // a text at the place (left end, baseline) with the least of the lines under it, the first
        // of equals; inside the panel
        auto place = [&]( const std::string& aText, const POINTS& aPlaces, RGB aColor )
        {
            const double tw = img.measure( aText, TEXT );
            size_t       least = SIZE_MAX;
            double       bx = 0, by = 0;

            for( auto [tx, ty] : aPlaces )
            {
                size_t n = 0;

                if( tx < x0 + 2 || tx + tw > x1 - 2 || ty - TEXT < y0 + 1 || ty + 4 > y1 - 1 )
                    n += 1000000;

                for( auto [qx, qy] : drawn )
                {
                    if( qx >= tx - 3 && qx <= tx + tw + 3 && qy >= ty - TEXT && qy <= ty + 4 )
                        n++;
                }

                if( n < least )
                {
                    least = n;
                    bx = tx;
                    by = ty;
                }
            }

            bx = std::max( x0 + 2, std::min( bx, x1 - 2 - tw ) );
            img.fill( bx - 2, by - TEXT + 1, bx + tw + 2, by + 3.5, PAPER, 0.8 );
            img.text( aText, bx, by, TEXT, aColor );
            drawn.emplace_back( bx, by - 4 );
            drawn.emplace_back( bx + tw / 2, by - 4 );
            drawn.emplace_back( bx + tw, by - 4 );
        };

        for( const MARK& m : p.marks )
        {
            const double mx = xa.map( m.x, x0, x1 ), my = ya.map( m.y, y1, y0 ), tw = img.measure( m.label, TEXT );

            if( !std::isfinite( mx ) || !std::isfinite( my ) || mx < x0 || mx > x1 || my < y0 || my > y1 )
                continue;

            img.dot( mx, my, 5.5, PAPER );
            img.dot( mx, my, 4, PALETTE[std::max( 0, m.color ) % std::size( PALETTE )] );
            place( m.label, { { mx + 10, my + 4 }, { mx - 10 - tw, my + 4 }, { mx - tw / 2, my - 10 }, { mx + 10, my - 8 }, { mx - 10 - tw, my - 8 } }, INK );
        }

        if( p.limit && !p.limitLabel.empty() )
        {
            const double y = ya.map( *p.limit, y1, y0 ), tw = img.measure( p.limitLabel, TEXT );
            place( p.limitLabel, { { x0 + 8, y - 6 }, { x1 - 8 - tw, y - 6 }, { x0 + 8, y + 15 }, { x1 - 8 - tw, y + 15 } }, INK2 );
        }

        y0 = y1 + gap;
    }

    return img.png();
}


namespace
{
std::mutex                                                     g_sinkMutex;
std::function<void( const CHART&, const std::string& )>        g_sink;
} // namespace


void SetSink( std::function<void( const CHART&, const std::string& )> aSink )
{
    std::lock_guard<std::mutex> lock( g_sinkMutex );
    g_sink = std::move( aSink );
}


bool HasSink()
{
    std::lock_guard<std::mutex> lock( g_sinkMutex );
    return (bool) g_sink;
}


void Publish( const CHART& aChart, const std::string& aTool )
{
    std::function<void( const CHART&, const std::string& )> sink;

    {
        std::lock_guard<std::mutex> lock( g_sinkMutex );
        sink = g_sink;
    }

    if( sink && !aChart.panels.empty() )
        sink( aChart, aTool );
}

} // namespace kicadd::mcp::plot
