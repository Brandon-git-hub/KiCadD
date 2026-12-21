/*
 * KiCadD MCP - schematic PDFs without the design files (beta.21): pdf_open, pdf_render, pdf_find,
 * pdf_nets. Read with PDFium (BSD-3 + Apache-2.0): its text (with boxes and colours), its vector
 * paths and its rendering. Nothing here needs KiCad: the tools work with no project open.
 *
 * pdf_nets recovers connectivity from the drawing: wires and pins are straight axis-aligned
 * strokes, joined where an end meets another stroke (a crossing joins nothing); parts are the
 * shapes the pins end on, named by the nearest reference text; net names come from texts on a
 * wire (labels) or beside a symbol (power, off-page, port). Colours tell wires, pins and bodies
 * apart: guessed per document from the geometry, or given by the agent (roles). The tool reports
 * what it found and what it could not place (unresolved), so the agent can look (pdf_render)
 * instead of trusting a guess.
 *
 * Coordinates in and out are mm from the page's top-left corner as displayed (Y down).
 *
 * This file is part of KiCadD and is licensed GPL-3.0-or-later, like KiCad.
 */

#include "tools.h"
#include "plot.h"
#include "common/kicadd_names.h"

// PDFium's headers include <windows.h> on Windows: keep its macros (min, max, near, ...) out
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#endif

#include <fpdf_doc.h>
#include <fpdf_edit.h>
#include <fpdf_text.h>
#include <fpdfview.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <numeric>
#include <optional>
#include <regex>
#include <set>
#include <tuple>
#include <unordered_map>

using json = nlohmann::json;

namespace kicadd::mcp
{

namespace
{

constexpr double MM = 25.4 / 72.0;   // one PDF point in mm

std::filesystem::path toPath( const std::string& aUtf8 )
{
    return std::filesystem::path( std::u8string( aUtf8.begin(), aUtf8.end() ) );
}


std::string f1( double v )
{
    char b[32];
    std::snprintf( b, sizeof b, "%.1f", std::abs( v ) < 0.05 ? 0.0 : v );
    return b;
}


std::string hexColour( uint32_t c )
{
    char b[8];
    std::snprintf( b, sizeof b, "#%06X", c & 0xFFFFFF );
    return b;
}


/// "#800040" / "800040" / "#f00" → 0xRRGGBB, or nothing
std::optional<uint32_t> parseColour( std::string s )
{
    if( !s.empty() && s[0] == '#' )
        s.erase( 0, 1 );

    if( s.size() == 3 )
        s = std::string{ s[0], s[0], s[1], s[1], s[2], s[2] };

    if( s.size() != 6 || s.find_first_not_of( "0123456789abcdefABCDEF" ) != std::string::npos )
        return std::nullopt;

    return uint32_t( std::stoul( s, nullptr, 16 ) );
}


struct MMPT
{
    double x = 0, y = 0;
};


double dist( MMPT a, MMPT b )
{
    return std::hypot( a.x - b.x, a.y - b.y );
}


/// distance from p to the segment a-b
double distSeg( MMPT p, MMPT a, MMPT b )
{
    const double dx = b.x - a.x, dy = b.y - a.y, l2 = dx * dx + dy * dy;
    double       t = l2 > 0 ? ( ( p.x - a.x ) * dx + ( p.y - a.y ) * dy ) / l2 : 0;
    t = std::clamp( t, 0.0, 1.0 );
    return std::hypot( a.x + t * dx - p.x, a.y + t * dy - p.y );
}


struct BOX
{
    double x0 = 1e18, y0 = 1e18, x1 = -1e18, y1 = -1e18;

    void add( MMPT p )
    {
        x0 = std::min( x0, p.x );
        y0 = std::min( y0, p.y );
        x1 = std::max( x1, p.x );
        y1 = std::max( y1, p.y );
    }

    void add( const BOX& b )
    {
        add( MMPT{ b.x0, b.y0 } );
        add( MMPT{ b.x1, b.y1 } );
    }

    bool valid() const { return x0 <= x1 && y0 <= y1; }
    MMPT   centre() const { return { ( x0 + x1 ) / 2, ( y0 + y1 ) / 2 }; }

    double distTo( MMPT p ) const
    {
        return std::hypot( std::max( { x0 - p.x, 0.0, p.x - x1 } ), std::max( { y0 - p.y, 0.0, p.y - y1 } ) );
    }

    double distTo( const BOX& b ) const
    {
        return std::hypot( std::max( { x0 - b.x1, 0.0, b.x0 - x1 } ), std::max( { y0 - b.y1, 0.0, b.y0 - y1 } ) );
    }

    BOX grown( double d ) const { return { x0 - d, y0 - d, x1 + d, y1 + d }; }
};


// ---------------------------------------------------------------------------------------------
// what a page holds, in display mm (top-left origin, Y down)

struct WORD
{
    std::string text;
    BOX         box;
    MMPT          origin;            ///< the first glyph's baseline origin
    double      height = 0;        ///< glyph box height (mm)
    double      angle = 0;         ///< degrees, counter-clockwise as displayed (0, 90, ...)
    uint32_t    colour = 0;
    bool        odd = false;       ///< has U+FFFD / unmapped glyphs (a broken ToUnicode)
    bool        cjk = false;
};


struct STROKE
{
    MMPT       a, b;                 ///< a straight piece
    uint32_t colour = 0;
    int      path = -1;            ///< index into SHAPE (its whole path)
    bool     axis = false;         ///< horizontal or vertical
    double   len() const { return dist( a, b ); }
};


/// one path object: its pieces' indices, and what kind of path it is
struct SHAPE
{
    uint32_t         colour = 0;      ///< stroke colour (fill colour when only filled)
    bool             stroked = false, filled = false, curve = false, closed = false;
    int              pieces = 0;      ///< straight pieces (curves: their chord)
    double           width = 0;       ///< line width, mm (a thick line reaches width/2 past its centre)
    BOX              box;
    std::vector<int> strokes;
};


struct PAGE_DATA
{
    double              w = 0, h = 0;       ///< displayed size, mm
    std::vector<WORD>   words;
    std::vector<STROKE> strokes;
    std::vector<SHAPE>  shapes;
    int                 objects = 0;
    int                 images = 0;
    int                 chars = 0;
    std::set<std::tuple<long, long, long, long, uint32_t>> seen;   ///< pieces drawn twice (KiCad, fake bold)
};


// ---------------------------------------------------------------------------------------------
// the open document (one at a time; PDFium is not thread-safe: every call under g_lock)

std::mutex g_lock;
bool       g_init = false;

struct DOC
{
    std::string                          path;
    std::filesystem::file_time_type      mtime;
    std::string                          bytes;      ///< PDFium reads from memory (any path, any OS)
    FPDF_DOCUMENT                        doc = nullptr;
    int                                  pages = 0;
    std::map<int, std::shared_ptr<PAGE_DATA>> cache;

    ~DOC()
    {
        if( doc )
            FPDF_CloseDocument( doc );
    }
};

std::unique_ptr<DOC> g_doc;


std::string pdfiumError()
{
    switch( FPDF_GetLastError() )
    {
    case FPDF_ERR_FILE: return "the file cannot be read";
    case FPDF_ERR_FORMAT: return "not a PDF, or a damaged one";
    case FPDF_ERR_PASSWORD: return "the PDF needs a password (not supported)";
    case FPDF_ERR_SECURITY: return "the PDF's security handler is not supported";
    default: return "PDFium could not open it";
    }
}


/// the document at aPath (or the last one when aPath is empty); "" or why not
std::string useDoc( const std::string& aPath )
{
    namespace fs = std::filesystem;

    if( !g_init )
    {
        FPDF_LIBRARY_CONFIG cfg{};
        cfg.version = 2;
        FPDF_InitLibraryWithConfig( &cfg );
        g_init = true;
    }

    if( aPath.empty() )
        return g_doc ? "" : "path: no PDF open yet (give path)";

    std::error_code ec;
    fs::path        p = toPath( aPath );

    if( !fs::is_regular_file( p, ec ) )
        return "path: no such file: " + aPath;

    const auto mtime = fs::last_write_time( p, ec );

    if( g_doc && g_doc->path == aPath && g_doc->mtime == mtime )
        return "";

    const auto size = fs::file_size( p, ec );

    if( ec || size > 300ull * 1024 * 1024 )
        return "path: " + aPath + ( ec ? " cannot be read" : " is over 300 MB" );

    auto          d = std::make_unique<DOC>();
    std::ifstream in( p, std::ios::binary );
    d->bytes.resize( size );

    if( !in.read( d->bytes.data(), (std::streamsize) size ) )
        return "path: " + aPath + " cannot be read";

    d->doc = FPDF_LoadMemDocument64( d->bytes.data(), d->bytes.size(), nullptr );

    if( !d->doc )
        return "path: " + aPath + ": " + pdfiumError();

    d->path = aPath;
    d->mtime = mtime;
    d->pages = FPDF_GetPageCount( d->doc );
    g_doc = std::move( d );
    return "";
}


/// page → display mm
struct XFORM
{
    FPDF_PAGE page;
    int       w100, h100;     ///< display size in 1/100 mm (PDFium's device ints)

    MMPT toMm( double x, double y ) const
    {
        int dx = 0, dy = 0;
        FPDF_PageToDevice( page, 0, 0, w100, h100, 0, x, y, &dx, &dy );
        return { dx / 100.0, dy / 100.0 };
    }
};


void collectPaths( FPDF_PAGEOBJECT aObj, const FS_MATRIX& aParent, const XFORM& aXf, PAGE_DATA& aOut );


FS_MATRIX compose( const FS_MATRIX& a, const FS_MATRIX& b )   // a then b
{
    return { a.a * b.a + a.b * b.c, a.a * b.b + a.b * b.d, a.c * b.a + a.d * b.c, a.c * b.b + a.d * b.d,
             a.e * b.a + a.f * b.c + b.e, a.e * b.b + a.f * b.d + b.f };
}


void addPath( FPDF_PAGEOBJECT o, const FS_MATRIX& m, const XFORM& xf, PAGE_DATA& out )
{
    int       fillMode = 0;
    FPDF_BOOL stroke = 0;
    FPDFPath_GetDrawMode( o, &fillMode, &stroke );

    if( !stroke && !fillMode )
        return;   // a clip or nothing drawn

    unsigned r = 0, g = 0, b = 0, a = 255;

    if( stroke )
        FPDFPageObj_GetStrokeColor( o, &r, &g, &b, &a );
    else
        FPDFPageObj_GetFillColor( o, &r, &g, &b, &a );

    if( a == 0 )
        return;

    SHAPE sh;
    sh.colour = ( r << 16 ) | ( g << 8 ) | b;
    sh.stroked = stroke;
    sh.filled = fillMode != 0;

    if( float lw = 0; stroke && FPDFPageObj_GetStrokeWidth( o, &lw ) )
        sh.width = std::min( 3.0, lw * std::sqrt( std::abs( m.a * m.d - m.b * m.c ) ) * MM );
    const int shapeIdx = (int) out.shapes.size();

    auto at = [&]( FPDF_PATHSEGMENT s )
    {
        float x = 0, y = 0;
        FPDFPathSegment_GetPoint( s, &x, &y );
        return xf.toMm( m.a * x + m.c * y + m.e, m.b * x + m.d * y + m.f );
    };

    const int n = FPDFPath_CountSegments( o );
    MMPT        start{}, cur{};
    bool      have = false;

    auto piece = [&]( MMPT p0, MMPT p1 )
    {
        if( dist( p0, p1 ) < 1e-4 )
            return;

        // the same piece drawn again: once is enough (a second copy would be a second pin)
        MMPT q0 = p0, q1 = p1;

        if( q0.x > q1.x || ( q0.x == q1.x && q0.y > q1.y ) )
            std::swap( q0, q1 );

        if( !out.seen.insert( { std::lround( q0.x * 50 ), std::lround( q0.y * 50 ), std::lround( q1.x * 50 ), std::lround( q1.y * 50 ), sh.colour } ).second )
            return;

        STROKE s;
        s.a = p0;
        s.b = p1;
        s.colour = sh.colour;
        s.path = shapeIdx;
        s.axis = std::abs( p0.x - p1.x ) < 0.02 || std::abs( p0.y - p1.y ) < 0.02;
        sh.strokes.push_back( (int) out.strokes.size() );
        out.strokes.push_back( s );
        sh.pieces++;
    };

    for( int i = 0; i < n; ++i )
    {
        FPDF_PATHSEGMENT s = FPDFPath_GetPathSegment( o, i );
        const int        t = FPDFPathSegment_GetType( s );
        MMPT               p = at( s );
        sh.box.add( p );

        if( t == FPDF_SEGMENT_MOVETO )
        {
            start = cur = p;
            have = true;
        }
        else if( have )
        {
            if( t == FPDF_SEGMENT_BEZIERTO )
            {
                sh.curve = true;

                // a Bézier comes as three points; only its end is a joint
                if( i + 2 < n )
                {
                    sh.box.add( at( FPDFPath_GetPathSegment( o, i + 1 ) ) );
                    p = at( FPDFPath_GetPathSegment( o, i + 2 ) );
                    sh.box.add( p );
                    i += 2;
                    s = FPDFPath_GetPathSegment( o, i );
                }
            }
            else
            {
                piece( cur, p );
            }

            cur = p;
        }

        if( FPDFPathSegment_GetClose( s ) && have )
        {
            if( !sh.curve )
                piece( cur, start );

            sh.closed = true;
            cur = start;
        }
    }

    // "re" and a polygon ending where it began count as closed
    if( !sh.closed && sh.pieces >= 3 && !sh.strokes.empty()
        && dist( out.strokes[sh.strokes.front()].a, out.strokes[sh.strokes.back()].b ) < 0.01 )
        sh.closed = true;

    // nothing new (every piece a copy) and not a curve: a second drawing of a shape
    if( sh.box.valid() && ( !sh.strokes.empty() || sh.curve ) )
        out.shapes.push_back( std::move( sh ) );
}


void collectPaths( FPDF_PAGEOBJECT o, const FS_MATRIX& parent, const XFORM& xf, PAGE_DATA& out )
{
    FS_MATRIX m{ 1, 0, 0, 1, 0, 0 };
    FPDFPageObj_GetMatrix( o, &m );
    const FS_MATRIX full = compose( m, parent );
    const int       t = FPDFPageObj_GetType( o );

    if( t == FPDF_PAGEOBJ_PATH )
        addPath( o, full, xf, out );
    else if( t == FPDF_PAGEOBJ_IMAGE )
        out.images++;
    else if( t == FPDF_PAGEOBJ_FORM )
    {
        for( int i = 0, n = FPDFFormObj_CountObjects( o ); i < n; ++i )
            collectPaths( FPDFFormObj_GetObject( o, i ), full, xf, out );
    }
}


std::string utf8( unsigned u )
{
    std::string s;

    if( u < 0x80 )
        s += char( u );
    else if( u < 0x800 )
        s += { char( 0xC0 | ( u >> 6 ) ), char( 0x80 | ( u & 0x3F ) ) };
    else if( u < 0x10000 )
        s += { char( 0xE0 | ( u >> 12 ) ), char( 0x80 | ( ( u >> 6 ) & 0x3F ) ), char( 0x80 | ( u & 0x3F ) ) };
    else
        s += { char( 0xF0 | ( u >> 18 ) ), char( 0x80 | ( ( u >> 12 ) & 0x3F ) ), char( 0x80 | ( ( u >> 6 ) & 0x3F ) ),
               char( 0x80 | ( u & 0x3F ) ) };

    return s;
}


/// development switches, read once (KICADD_PDF_DEBUG, _DUMP, _TRACE, _TRACE_REF: stderr only)
const char* devEnv( const char* aName )
{
    static const std::map<std::string, const char*> env = []
    {
        std::map<std::string, const char*> m;

        for( const char* n : { "KICADD_PDF_DEBUG", "KICADD_PDF_DUMP", "KICADD_PDF_TRACE", "KICADD_PDF_TRACE_REF", "KICADD_PDF_TRACE_NUM" } )
            m[n] = std::getenv( n );

        return m;
    }();
    auto it = env.find( aName );
    return it == env.end() ? nullptr : it->second;
}


void collectWords( FPDF_PAGE page, const XFORM& xf, PAGE_DATA& out )
{
    FPDF_TEXTPAGE tp = FPDFText_LoadPage( page );

    if( !tp )
        return;

    const int n = FPDFText_CountChars( tp );
    out.chars = n;
    WORD      w;
    BOX       lastBox;
    MMPT        lastOrigin{};

    auto flush = [&]()
    {
        if( !w.text.empty() )
            out.words.push_back( w );

        w = WORD();
    };

    for( int i = 0; i < n; ++i )
    {
        const unsigned u = FPDFText_GetUnicode( tp, i );

        if( FPDFText_IsGenerated( tp, i ) == 1 || u == ' ' || u == '\t' || u == '\r' || u == '\n' || u == 0xA0 )
        {
            flush();
            continue;
        }

        // text drawn invisibly (a searchable layer over outlines, hidden fields): its boxes are
        // not where anything is drawn
        if( FPDF_PAGEOBJECT to = FPDFText_GetTextObject( tp, i ) )
        {
            if( FPDFTextObj_GetTextRenderMode( to ) == FPDF_TEXTRENDERMODE_INVISIBLE )
            {
                flush();
                continue;
            }
        }

        double l = 0, r = 0, b = 0, t = 0;
        FPDFText_GetCharBox( tp, i, &l, &r, &b, &t );

        double ox = 0, oy = 0;
        FPDFText_GetCharOrigin( tp, i, &ox, &oy );
        BOX cb;
        cb.add( xf.toMm( l, b ) );
        cb.add( xf.toMm( r, t ) );
        const MMPT     o = xf.toMm( ox, oy );
        const double angle = std::fmod( std::round( FPDFText_GetCharAngle( tp, i ) * 180 / M_PI ) + 360, 360 );
        const bool   vertical = std::abs( std::fmod( angle, 180.0 ) - 90 ) < 1;
        unsigned     cr = 0, cg = 0, cbl = 0, ca = 0;
        FPDFText_GetFillColor( tp, i, &cr, &cg, &cbl, &ca );
        const uint32_t colour = ( cr << 16 ) | ( cg << 8 ) | cbl;
        // the glyph's size across the text direction (a "-" box is flat: the font size helps)
        double         ch = vertical ? cb.x1 - cb.x0 : cb.y1 - cb.y0;
        const double   fs = FPDFText_GetFontSize( tp, i ) * MM;

        if( fs > 0.3 && fs < 20 )
            ch = std::max( ch, fs * 0.7 );

        ch = std::max( ch, 0.3 );

        // the same word goes on while the glyphs keep to one line (their origins in line across
        // the text direction) and touch or nearly touch (box gap under about half a glyph)
        if( !w.text.empty() )
        {
            const double hh = std::max( w.height, ch );
            const double across = vertical ? std::abs( o.x - lastOrigin.x ) : std::abs( o.y - lastOrigin.y );
            const double gap = lastBox.distTo( cb );

            if( colour != w.colour || angle != w.angle || across > hh * 0.35 || gap > hh * 0.6 )
                flush();
        }

        if( w.text.empty() )
        {
            w.origin = o;
            w.angle = angle;
            w.colour = colour;
        }

        // a glyph the font maps to a control code (KiCad's "-" sometimes) or to nothing: kept
        // as U+FFFD, the word marked (its other letters still name a net)
        w.text += utf8( u < 0x20 || u == 0xFFFD ? 0xFFFD : u );
        w.box.add( cb );
        w.height = std::max( w.height, ch );

        if( u == 0xFFFD || u < 0x20 )
            w.odd = true;

        if( ( u >= 0x3000 && u <= 0x9FFF ) || ( u >= 0xF900 && u <= 0xFAFF ) || ( u >= 0xAC00 && u <= 0xD7AF ) )
            w.cjk = true;

        lastBox = cb;
        lastOrigin = o;
    }

    flush();
    FPDFText_ClosePage( tp );

    // overprinted copies (fake bold: the same word drawn 2-3 times a hair apart; KiCad draws
    // some texts twice)
    std::set<std::tuple<std::string, long, long>> seen;
    std::vector<WORD>                              kept;

    for( WORD& wd : out.words )
    {
        const MMPT c = wd.box.centre();
        bool     dup = false;

        for( long dx = -1; dx <= 1 && !dup; ++dx )
            for( long dy = -1; dy <= 1 && !dup; ++dy )
                dup = seen.count( { wd.text, std::lround( c.x / 0.4 ) + dx, std::lround( c.y / 0.4 ) + dy } ) > 0;

        if( dup )
            continue;

        seen.insert( { wd.text, std::lround( c.x / 0.4 ), std::lround( c.y / 0.4 ) } );
        kept.push_back( std::move( wd ) );
    }

    out.words = std::move( kept );
}


/// the page's text and vectors (cached per document)
std::shared_ptr<PAGE_DATA> pageData( int aIndex )
{
    auto it = g_doc->cache.find( aIndex );

    if( it != g_doc->cache.end() )
        return it->second;

    auto      pd = std::make_shared<PAGE_DATA>();
    FPDF_PAGE page = FPDF_LoadPage( g_doc->doc, aIndex );

    if( page )
    {
        pd->w = FPDF_GetPageWidthF( page ) * MM;
        pd->h = FPDF_GetPageHeightF( page ) * MM;
        XFORM xf{ page, (int) std::lround( pd->w * 100 ), (int) std::lround( pd->h * 100 ) };
        pd->objects = FPDFPage_CountObjects( page );

        for( int i = 0; i < pd->objects; ++i )
            collectPaths( FPDFPage_GetObject( page, i ), FS_MATRIX{ 1, 0, 0, 1, 0, 0 }, xf, *pd );

        collectWords( page, xf, *pd );
        FPDF_ClosePage( page );
    }

    if( const char* dump = devEnv( "KICADD_PDF_DUMP" ) )   // "x0,y0,x1,y1": shapes there (development)
    {
        BOX r;

        if( std::sscanf( dump, "%lf,%lf,%lf,%lf", &r.x0, &r.y0, &r.x1, &r.y1 ) == 4 )
            for( const SHAPE& sh : pd->shapes )
                if( r.distTo( sh.box.centre() ) == 0 )
                {
                    std::fprintf( stderr, "p%d shape %s w %.2f stroked %d filled %d curve %d closed %d pieces %d box %.2f,%.2f-%.2f,%.2f:", aIndex + 1,
                                  hexColour( sh.colour ).c_str(), sh.width, sh.stroked, sh.filled, sh.curve, sh.closed, sh.pieces, sh.box.x0, sh.box.y0, sh.box.x1,
                                  sh.box.y1 );

                    for( int k : sh.strokes )
                        std::fprintf( stderr, " (%.2f,%.2f)-(%.2f,%.2f)", pd->strokes[k].a.x, pd->strokes[k].a.y, pd->strokes[k].b.x, pd->strokes[k].b.y );

                    std::fprintf( stderr, "\n" );
                }
    }

    g_doc->cache[aIndex] = pd;
    return pd;
}


/// pages from "page" (1-based; default all); "" or why not
std::string pagesArg( const json& a, std::vector<int>& aOut )
{
    if( a.contains( "page" ) )
    {
        const int p = a["page"].get<int>();

        if( p < 1 || p > g_doc->pages )
            return "page: 1.." + std::to_string( g_doc->pages ) + "; got " + std::to_string( p );

        aOut = { p - 1 };
    }
    else
    {
        aOut.resize( g_doc->pages );
        std::iota( aOut.begin(), aOut.end(), 0 );
    }

    return "";
}


std::string at( int aPage, MMPT p )
{
    return "p" + std::to_string( aPage + 1 ) + " (" + f1( p.x ) + ", " + f1( p.y ) + ")";
}


std::string docName()
{
    const std::u8string n = toPath( g_doc->path ).filename().u8string();
    return std::string( n.begin(), n.end() );
}


std::string meta( const char* aTag )
{
    unsigned long n = FPDF_GetMetaText( g_doc->doc, aTag, nullptr, 0 );

    if( n <= 2 )
        return "";

    std::vector<unsigned short> buf( n / 2 );
    FPDF_GetMetaText( g_doc->doc, aTag, buf.data(), n );
    std::string s;

    for( unsigned short c : buf )
    {
        if( !c )
            break;

        s += utf8( c );
    }

    return s;
}


/// "OrCAD", "Altium", "KiCad", "EasyEDA", ... from the metadata, else ""
std::string producerGuess( const std::string& aCreator, const std::string& aProducer, const PAGE_DATA& aFirst )
{
    const std::string all = aCreator + " " + aProducer;
    static const std::vector<std::pair<std::string, std::string>> known = {
        { "KiCad", "KiCad" },     { "Eeschema", "KiCad" },    { "OrCAD", "OrCAD Capture" },   { "Capture", "OrCAD Capture" },
        { "Altium", "Altium" },   { "EasyEDA", "EasyEDA" },   { "Allegro", "Allegro" },       { "PADS", "PADS" },
        { "Eagle", "Eagle" },     { "EAGLE", "Eagle" },       { "Fusion", "Fusion Electronics" },
        { "DesignSpark", "DesignSpark" }, { "Proteus", "Proteus" }, { "Mentor", "Xpedition" },  { "Xpedition", "Xpedition" } };

    for( const auto& [key, name] : known )
    {
        if( all.find( key ) != std::string::npos )
            return name;
    }

    // the title block's own words
    for( const WORD& w : aFirst.words )
    {
        if( w.text == "KiCad" )
            return "KiCad (title block)";
    }

    return "";
}


// ---------------------------------------------------------------------------------------------
// colours and their roles

struct COLOUR_STATS
{
    int    axis = 0, diagonal = 0, closed = 0, curves = 0, filled = 0;
    double axisLen = 0;
    std::vector<double> lens;
    int    words = 0;
    std::vector<std::string> samples;
};


struct ROLES
{
    std::set<uint32_t> wire, pin, body;
    std::set<uint32_t> label;          ///< text colours whose words name nets on wires (empty: any)
    std::set<uint32_t> part;           ///< text colours of references (empty: any)
    std::set<uint32_t> dimmed;         ///< KiCad's faded colours of a DNP part (in pin / body too)
    std::map<uint32_t, uint32_t> undim;   ///< a faded colour → the colour it fades
    std::set<std::string> repeated;    ///< reference-like texts drawn more than once: values, pin numbers
    std::set<uint32_t> notLabel;       ///< text colours that never label a wire (KiCad's fields)
    bool               guessed = true;
    std::string        why;            ///< how they were guessed
};


/// KiCad's plot of a DNP part's colour: desaturated (HSL lightness), then halfway to the
/// background (sch_pin.cpp / sch_shape.cpp / sch_field.cpp, aDimmed)
uint32_t kicadDimmed( uint32_t c, uint32_t bg )
{
    const int r = ( c >> 16 ) & 255, g = ( c >> 8 ) & 255, b = c & 255;
    const int l = ( std::max( { r, g, b } ) + std::min( { r, g, b } ) ) / 2;
    auto mix = [&]( int ch ) { return ( l + ch + 1 ) / 2; };
    return ( uint32_t( mix( ( bg >> 16 ) & 255 ) ) << 16 ) | ( uint32_t( mix( ( bg >> 8 ) & 255 ) ) << 8 ) | uint32_t( mix( bg & 255 ) );
}


/// a colour within a step or two of another (exports round the channels)
bool nearColour( uint32_t a, uint32_t b )
{
    for( int sh : { 16, 8, 0 } )
        if( std::abs( int( ( a >> sh ) & 255 ) - int( ( b >> sh ) & 255 ) ) > 2 )
            return false;

    return true;
}


std::string colourList( const std::set<uint32_t>& s )
{
    std::string t;

    for( uint32_t c : s )
        t += ( t.empty() ? "" : "+" ) + hexColour( c );

    return t.empty() ? "-" : t;
}


/// grid of stroke indices (cell 2 mm) for "what touches this point"
struct GRID
{
    std::unordered_map<int64_t, std::vector<int>> cells;
    static constexpr double C = 2.0;

    static int64_t key( int gx, int gy ) { return ( int64_t( gx ) << 32 ) ^ uint32_t( gy ); }

    void add( int i, MMPT a, MMPT b )
    {
        for( int gx = int( std::floor( std::min( a.x, b.x ) / C ) ); gx <= int( std::floor( std::max( a.x, b.x ) / C ) ); ++gx )
            for( int gy = int( std::floor( std::min( a.y, b.y ) / C ) ); gy <= int( std::floor( std::max( a.y, b.y ) / C ) ); ++gy )
                cells[key( gx, gy )].push_back( i );
    }

    template <class F>
    void nearby( MMPT p, F&& f ) const
    {
        const int gx = int( std::floor( p.x / C ) ), gy = int( std::floor( p.y / C ) );

        for( int dx = -1; dx <= 1; ++dx )
            for( int dy = -1; dy <= 1; ++dy )
                if( auto it = cells.find( key( gx + dx, gy + dy ) ); it != cells.end() )
                    for( int i : it->second )
                        f( i );
    }
};


constexpr double TOUCH = 0.06;   // mm: an end on another stroke (exports round to ~0.01 mm)
constexpr double BODY_GAP = 0.25; // mm: pieces of one body (OrCAD draws a resistor's zigzag with gaps)


/// roles guessed from the pages' geometry: wires = the colour of the longest straight axis
/// strokes; pins = the colour whose short axis strokes most often end on a wire; bodies = the
/// colours at the pins' other ends
void kicadRoles( const std::vector<std::shared_ptr<PAGE_DATA>>& aPages, const std::map<uint32_t, COLOUR_STATS>& aStats, ROLES& r );

ROLES guessRoles( const std::vector<std::shared_ptr<PAGE_DATA>>& aPages, bool aKiCad )
{
    ROLES                           r;
    std::map<uint32_t, COLOUR_STATS> st;

    // wires: many medium strokes that meet each other (corners, T-joints); frame and title-block
    // lines are long, pins short and alone. score = count × median length × (share that meets
    // another of its colour)²
    std::map<uint32_t, int> joined, numbered;

    for( const auto& pd : aPages )
    {
        const double longest = 0.4 * std::min( pd->w, pd->h );
        GRID         grid;
        std::vector<char> ok( pd->strokes.size(), 0 );

        for( int i = 0; i < (int) pd->strokes.size(); ++i )
        {
            const STROKE& s = pd->strokes[i];
            const SHAPE&  sh = pd->shapes[s.path];

            if( !sh.stroked || sh.curve || sh.closed || !s.axis || sh.pieces != 1 || s.len() > longest )
                continue;

            ok[i] = 1;
            grid.add( i, s.a, s.b );
            st[s.colour].axis++;
            st[s.colour].axisLen += s.len();
            st[s.colour].lens.push_back( s.len() );
        }

        for( int i = 0; i < (int) pd->strokes.size(); ++i )
        {
            if( !ok[i] )
                continue;

            const STROKE& s = pd->strokes[i];
            bool          meets = false;

            for( MMPT e : { s.a, s.b } )
                grid.nearby( e, [&]( int j )
                           {
                               meets = meets || ( j != i && ok[j] && pd->strokes[j].colour == s.colour
                                                  && distSeg( e, pd->strokes[j].a, pd->strokes[j].b ) < TOUCH );
                           } );

            joined[s.colour] += meets;
        }

        // a short number beside a stroke's middle: a pin's number (wires have none)
        static const std::regex num( R"(^[0-9]{1,3}$)" );
        std::set<int>           numberedSet;

        for( const WORD& w : pd->words )
        {
            if( !std::regex_match( w.text, num ) )
                continue;

            const MMPT c = w.box.centre();
            grid.nearby( c, [&]( int j )
                       {
                           const STROKE& s = pd->strokes[j];
                           const double  dx = s.b.x - s.a.x, dy = s.b.y - s.a.y, l2 = dx * dx + dy * dy;
                           const double  t = l2 > 0 ? ( ( c.x - s.a.x ) * dx + ( c.y - s.a.y ) * dy ) / l2 : -1;

                           if( ok[j] && t > 0.15 && t < 0.85 && distSeg( c, s.a, s.b ) < std::max( 1.2, w.height * 1.3 ) )
                               numberedSet.insert( j );
                       } );
        }

        for( int j : numberedSet )
            numbered[pd->strokes[j].colour]++;
    }

    double   best = 0;
    uint32_t wire = 0;

    for( auto& [c, s] : st )
    {
        if( s.lens.size() < 10 )
            continue;

        std::nth_element( s.lens.begin(), s.lens.begin() + s.lens.size() / 2, s.lens.end() );
        const double share = double( joined[c] ) / s.lens.size();
        const double pins = std::min( 1.0, double( numbered[c] ) / s.lens.size() * 2 );
        const double score = s.lens.size() * s.lens[s.lens.size() / 2] * share * share * ( 1 - pins ) * ( 1 - pins );

        if( devEnv( "KICADD_PDF_DEBUG" ) )
            std::fprintf( stderr, "wire? %s n %zu median %.2f joined %.2f numbered %.2f score %.1f\n", hexColour( c ).c_str(), s.lens.size(),
                          s.lens[s.lens.size() / 2], share, pins, score );

        if( score > best )
        {
            best = score;
            wire = c;
        }
    }

    if( !best )
    {
        r.why = "no straight strokes that meet: not a vector schematic?";
        return r;
    }

    r.wire.insert( wire );

    // pins: single straight axis pieces of another colour with an end on a wire
    std::map<uint32_t, int> onWire;
    std::map<uint32_t, int> atInner;

    for( const auto& pd : aPages )
    {
        GRID wires;

        for( int i = 0; i < (int) pd->strokes.size(); ++i )
            if( pd->strokes[i].colour == wire && pd->strokes[i].axis )
                wires.add( i, pd->strokes[i].a, pd->strokes[i].b );

        GRID all;

        for( int i = 0; i < (int) pd->strokes.size(); ++i )
            all.add( i, pd->strokes[i].a, pd->strokes[i].b );

        for( int i = 0; i < (int) pd->strokes.size(); ++i )
        {
            const STROKE& s = pd->strokes[i];
            const SHAPE&  sh = pd->shapes[s.path];

            if( s.colour == wire || !s.axis || sh.pieces != 1 || sh.curve || s.len() > 15 )
                continue;

            for( int e = 0; e < 2; ++e )
            {
                const MMPT end = e ? s.b : s.a, other = e ? s.a : s.b;
                bool     hit = false;
                wires.nearby( end, [&]( int j ) { hit = hit || distSeg( end, pd->strokes[j].a, pd->strokes[j].b ) < TOUCH; } );

                if( !hit )
                    continue;

                onWire[s.colour]++;

                // what the other end sits on
                all.nearby( other, [&]( int j )
                          {
                              if( j != i && pd->strokes[j].colour != wire && distSeg( other, pd->strokes[j].a, pd->strokes[j].b ) < TOUCH )
                                  atInner[pd->strokes[j].colour]++;
                          } );
                break;
            }
        }
    }

    if( !onWire.empty() )
    {
        auto p = std::max_element( onWire.begin(), onWire.end(), []( auto& a, auto& b ) { return a.second < b.second; } );
        r.pin.insert( p->first );
    }

    int total = 0;

    for( auto& [c, n] : atInner )
        total += n;

    for( auto& [c, n] : atInner )
        if( n * 10 >= total )   // a colour at ≥10 % of the pins' inner ends
            r.body.insert( c );

    if( r.pin.empty() )
        r.pin = r.wire;

    if( r.body.empty() )
        r.body = r.pin;

    r.why = "guessed from the geometry";

    if( aKiCad )
        kicadRoles( aPages, st, r );

    return r;
}


/// A KiCad PDF: its default colours rather than a guess when they are there (a design with many
/// net-class colours can outscore the green wires), the net-class colours of wires, and the
/// faded colours of DNP parts
void kicadRoles( const std::vector<std::shared_ptr<PAGE_DATA>>& aPages, const std::map<uint32_t, COLOUR_STATS>& aStats, ROLES& r )
{
    constexpr uint32_t WIRE = 0x009600, PART = 0x840000, FILL = 0xFFFFC2, BUS = 0x000084;
    // KiCad's default colours of what is no wire: bus, notes and graphics / no-connect, fields,
    // references, pin numbers and names, sheets, hidden text
    static const std::set<uint32_t> kicadOwn = { BUS, 0x0000C2, 0x840084, 0x006464, 0xA90000, 0x725600, 0x840000, 0xC2C2C2, 0x000000 };
    auto axisCount = [&]( uint32_t c ) { auto it = aStats.find( c ); return it == aStats.end() ? 0 : it->second.axis; };

    if( axisCount( WIRE ) >= 10 && axisCount( PART ) >= 10 )
    {
        r.wire = { WIRE };
        r.pin = { PART };
        r.body = { PART };
        r.why = "KiCad's colours";

        // references, values and fields, pin numbers, and their DNP fades: a wire's label is
        // another colour (local #0F0F0F, global #840000, hierarchical #725600)
        for( uint32_t c : { 0x006464u, 0x840084u, 0xA90000u } )
        {
            r.notLabel.insert( c );

            for( uint32_t bg : { 0xF5F4EFu, 0xFFFFFFu } )
                r.notLabel.insert( kicadDimmed( c, bg ) );
        }

        for( const auto& pd : aPages )
            for( const SHAPE& sh : pd->shapes )
                if( sh.colour == FILL && sh.filled )
                    r.body.insert( FILL );
    }

    // DNP: every part colour faded against KiCad's background, or white (no colour theme)
    for( uint32_t bg : { 0xF5F4EFu, 0xFFFFFFu } )
    {
        for( const auto* set : { &r.pin, &r.body } )
            for( uint32_t c : std::set<uint32_t>( *set ) )
            {
                if( r.wire.count( c ) )
                    continue;

                const uint32_t d = kicadDimmed( c, bg );
                r.dimmed.insert( d );
                r.undim[d] = c;
            }
    }

    // the exports round: take the faded colours as they appear in the document
    std::set<uint32_t> present;

    for( const auto& pd : aPages )
        for( const SHAPE& sh : pd->shapes )
            present.insert( sh.colour );

    for( uint32_t c : present )
        for( auto [d, from] : std::map<uint32_t, uint32_t>( r.undim ) )
            if( c != d && nearColour( c, d ) )
            {
                r.dimmed.insert( c );
                r.undim[c] = from;
            }

    // net-class colours: straight single pieces that meet a wire, a pin or each other at their ends
    // a bus is drawn twice as thick as a wire: only the wires' own width
    std::vector<double> widths;

    for( const auto& pd : aPages )
        for( const SHAPE& sh : pd->shapes )
            if( r.wire.count( sh.colour ) && sh.stroked && !sh.curve && sh.width > 0 )
                widths.push_back( sh.width );

    std::nth_element( widths.begin(), widths.begin() + widths.size() / 2, widths.end() );
    const double wireWidth = widths.empty() ? 0.15 : widths[widths.size() / 2];
    std::map<uint32_t, int> pieces, meeting;

    for( const auto& pd : aPages )
    {
        GRID grid;

        for( int i = 0; i < (int) pd->strokes.size(); ++i )
            grid.add( i, pd->strokes[i].a, pd->strokes[i].b );

        for( int i = 0; i < (int) pd->strokes.size(); ++i )
        {
            const STROKE& s = pd->strokes[i];
            const SHAPE&  sh = pd->shapes[s.path];

            if( !sh.stroked || sh.curve || sh.closed || !s.axis || sh.pieces != 1 || kicadOwn.count( s.colour ) || r.wire.count( s.colour )
                || r.pin.count( s.colour ) || r.body.count( s.colour ) || r.dimmed.count( s.colour ) || s.len() < 1.0
                || std::abs( sh.width - wireWidth ) > 0.3 * wireWidth )
                continue;

            pieces[s.colour]++;
            bool meets = false;

            for( MMPT e : { s.a, s.b } )
                grid.nearby( e, [&]( int j )
                           {
                               const STROKE& o = pd->strokes[j];

                               if( meets || j == i || !o.axis || pd->shapes[o.path].curve )
                                   return;

                               const bool conductor = o.colour == s.colour || r.wire.count( o.colour );
                               const bool pinEnd = r.pin.count( o.colour ) && ( dist( e, o.a ) < TOUCH || dist( e, o.b ) < TOUCH );
                               meets = ( conductor && distSeg( e, o.a, o.b ) < TOUCH ) || pinEnd;
                           } );

            meeting[s.colour] += meets;
        }
    }

    std::set<uint32_t> netClass;

    for( auto [c, n] : pieces )
        if( n >= 3 && meeting[c] * 10 >= n * 6 )
            netClass.insert( c );

    r.wire.insert( netClass.begin(), netClass.end() );

    if( !netClass.empty() )
        r.why += ", net-class wire colours";

    for( auto [d, from] : r.undim )
    {
        if( r.pin.count( from ) )
            r.pin.insert( d );

        if( r.body.count( from ) )
            r.body.insert( d );
    }
}


/// roles: the agent's {wire, pin, body, label, part} (each a colour or a list), the rest guessed
std::string rolesArg( const json& a, const std::vector<std::shared_ptr<PAGE_DATA>>& aPages, ROLES& aOut )
{
    aOut = guessRoles( aPages, producerGuess( meta( "Creator" ), meta( "Producer" ), *aPages.front() ).starts_with( "KiCad" ) );

    if( !a.contains( "roles" ) )
        return "";

    const json& ro = a["roles"];

    for( const char* key : { "wire", "pin", "body", "label", "part" } )
    {
        if( !ro.contains( key ) )
            continue;

        std::set<uint32_t> s;
        json               v = ro[key].is_array() ? ro[key] : json::array( { ro[key] } );

        for( const json& c : v )
        {
            auto col = c.is_string() ? parseColour( c.get<std::string>() ) : std::nullopt;

            if( !col )
                return std::string( "roles." ) + key + ": a colour \"#RRGGBB\" or a list of them; got " + c.dump();

            s.insert( *col );
        }

        std::string k = key;
        ( k == "wire" ? aOut.wire : k == "pin" ? aOut.pin : k == "body" ? aOut.body : k == "label" ? aOut.label : aOut.part ) = s;
        aOut.guessed = false;
    }

    return "";
}


// ---------------------------------------------------------------------------------------------
// pdf_open

TOOL_RESULT pdfOpen( const json& a )
{
    std::lock_guard<std::mutex> lock( g_lock );

    if( std::string why = useDoc( a.value( "path", std::string() ) ); !why.empty() )
        return { why, true };

    std::vector<std::shared_ptr<PAGE_DATA>> pages;

    for( int i = 0; i < g_doc->pages; ++i )
        pages.push_back( pageData( i ) );

    const PAGE_DATA& p0 = *pages.front();
    std::string      creator = meta( "Creator" ), producer = meta( "Producer" ), title = meta( "Title" );
    std::string      t = docName() + ": " + std::to_string( g_doc->pages ) + " page(s), " + f1( p0.w ) + " x " + f1( p0.h ) + " mm";

    if( std::string g = producerGuess( creator, producer, p0 ); !g.empty() )
        t += ", from " + g;

    t += "\n";

    if( !title.empty() )
        t += "title: " + title + "\n";

    if( !creator.empty() || !producer.empty() )
        t += "creator: " + ( creator.empty() ? "-" : creator ) + "; producer: " + ( producer.empty() ? "-" : producer ) + "\n";

    int words = 0, strokes = 0, images = 0, odd = 0, cjk = 0;

    for( const auto& pd : pages )
    {
        words += (int) pd->words.size();
        strokes += (int) pd->strokes.size();
        images += pd->images;

        for( const WORD& w : pd->words )
        {
            odd += w.odd;
            cjk += w.cjk;
        }
    }

    if( !words )
    {
        t += "no text layer: a scan or text drawn as outlines. pdf_find and pdf_nets need text: only pdf_render "
             "(look at it) works here; there is no OCR.\n";

        if( !strokes )
            return { t };
    }

    // pages in a line each (short)
    for( int i = 0; i < (int) pages.size() && i < 40; ++i )
    {
        const PAGE_DATA& pd = *pages[i];
        // the page's title: its largest word (a sheet title is usually big)
        std::string big;
        double      bh = 0;

        for( const WORD& w : pd.words )
        {
            if( w.height > bh && w.text.size() > 2 && !w.odd && !w.cjk )
            {
                bh = w.height;
                big = w.text;
            }
        }

        t += "page " + std::to_string( i + 1 ) + ": " + std::to_string( pd.words.size() ) + " words, " + std::to_string( pd.strokes.size() )
             + " strokes" + ( pd.images ? ", " + std::to_string( pd.images ) + " image(s)" : "" )
             + ( big.empty() ? "" : "; largest text \"" + big + "\"" ) + "\n";
    }

    if( pages.size() > 40 )
        t += "... " + std::to_string( pages.size() - 40 ) + " more pages\n";

    if( images && !strokes )
        t += "the pages are images (a scan): only pdf_render works\n";

    if( odd || cjk )
        t += "text decoding: " + std::to_string( odd ) + " word(s) with unmapped glyphs, " + std::to_string( cjk )
             + " with CJK characters (a font's ToUnicode map may be wrong: if pdf_render shows other characters, "
               "trust the picture; names in Latin letters are unaffected)\n";

    // colours: strokes by kind, text by count with examples
    std::map<uint32_t, COLOUR_STATS> st;

    for( const auto& pd : pages )
    {
        for( const SHAPE& sh : pd->shapes )
        {
            COLOUR_STATS& s = st[sh.colour];

            if( sh.curve )
                s.curves++;
            else if( sh.closed )
                s.closed++;
            else if( sh.filled && !sh.stroked )
                s.filled++;

            if( sh.curve || sh.closed || !sh.stroked )
                continue;

            for( int k : sh.strokes )
            {
                const STROKE& p = pd->strokes[k];

                if( p.axis )
                {
                    s.axis++;
                    s.axisLen += p.len();
                }
                else
                {
                    s.diagonal++;
                }
            }
        }

        for( const WORD& w : pd->words )
        {
            COLOUR_STATS& s = st[w.colour];
            s.words++;

            if( s.samples.size() < 6 && w.text.size() >= 2 && !w.odd
                && std::find( s.samples.begin(), s.samples.end(), w.text ) == s.samples.end() )
                s.samples.push_back( w.text );
        }
    }

    ROLES       roles = guessRoles( pages, producerGuess( creator, producer, p0 ).starts_with( "KiCad" ) );
    const bool  detail = a.value( "detail", false );
    int         shown = 0;
    std::string rows;

    std::vector<std::pair<uint32_t, COLOUR_STATS>> order( st.begin(), st.end() );
    std::sort( order.begin(), order.end(),
               []( auto& x, auto& y ) { return x.second.axis + x.second.diagonal + x.second.closed + x.second.curves + x.second.words
                                               > y.second.axis + y.second.diagonal + y.second.closed + y.second.curves + y.second.words; } );

    for( auto& [c, s] : order )
    {
        if( ++shown > ( detail ? 40 : 10 ) )
            break;

        std::string role;

        if( roles.dimmed.count( c ) )
            role = " = DNP fade?";
        else if( roles.wire.count( c ) )
            role = " = wires?";
        else if( roles.pin.count( c ) && roles.body.count( c ) )
            role = " = pins + bodies?";
        else if( roles.pin.count( c ) )
            role = " = pins?";
        else if( roles.body.count( c ) )
            role = " = bodies?";

        std::string l = "  " + hexColour( c ) + role + ":";

        if( s.axis )
            l += " " + std::to_string( s.axis ) + " straight (" + f1( s.axisLen ) + " mm)";

        if( s.diagonal )
            l += " " + std::to_string( s.diagonal ) + " slanted";

        if( s.closed )
            l += " " + std::to_string( s.closed ) + " closed";

        if( s.curves )
            l += " " + std::to_string( s.curves ) + " curved";

        if( s.words )
        {
            l += " " + std::to_string( s.words ) + " words";

            if( !s.samples.empty() )
            {
                l += " (";

                for( size_t k = 0; k < s.samples.size(); ++k )
                    l += ( k ? " " : "" ) + s.samples[k];

                l += ")";
            }
        }

        rows += l + "\n";
    }

    if( order.size() > (size_t) shown )
        rows += "  ... " + std::to_string( order.size() - shown ) + " more colours (detail)\n";

    t += "colours (strokes / words):\n" + rows;
    auto unfaded = [&]( const std::set<uint32_t>& c )
    {
        std::set<uint32_t> o;

        for( uint32_t x : c )
            if( !roles.dimmed.count( x ) )
                o.insert( x );

        return colourList( o );
    };

    t += "roles " + roles.why + ": wire " + colourList( roles.wire ) + ", pin " + unfaded( roles.pin ) + ", body "
         + unfaded( roles.body ) + ( roles.dimmed.empty() ? "" : " (+ their DNP fades)" )
         + " (pdf_nets roles {wire, pin, body, label, part} overrides)\n";
    return { t };
}


// ---------------------------------------------------------------------------------------------
// pdf_find

TOOL_RESULT pdfFind( const json& a )
{
    std::lock_guard<std::mutex> lock( g_lock );

    if( std::string why = useDoc( a.value( "path", std::string() ) ); !why.empty() )
        return { why, true };

    std::vector<int> pages;

    if( std::string why = pagesArg( a, pages ); !why.empty() )
        return { why, true };

    const std::string q = a["text"].get<std::string>();
    const int         limit = a.value( "limit", 30 );

    if( q.empty() )
        return { "text: empty (a word, part of one, a glob \"TA*\" or /regex/)", true };
    std::optional<std::regex> re;

    if( q.size() >= 2 && q.front() == '/' && q.back() == '/' )
    {
        try
        {
            // ECMAScript, case ignored already: an inline (?i) (PCRE / Python) is taken off, not refused
            std::string body = q.substr( 1, q.size() - 2 );

            if( body.rfind( "(?i)", 0 ) == 0 )
                body = body.substr( 4 );

            re = std::regex( body, std::regex::icase );
        }
        catch( const std::regex_error& )
        {
            return { "text: a bad regular expression: " + q + " (ECMAScript syntax, case ignored; no inline flags "
                     "such as (?s) or lookbehind)", true };
        }
    }

    const bool  glob = !re && q.find_first_of( "*?" ) != std::string::npos;
    std::string lq = q;
    std::transform( lq.begin(), lq.end(), lq.begin(), ::tolower );

    std::string rows;
    int         hits = 0;
    std::map<std::string, int> perText;

    for( int pi : pages )
    {
        auto pd = pageData( pi );

        for( const WORD& w : pd->words )
        {
            bool ok;

            if( re )
                ok = std::regex_search( w.text, *re );
            else if( glob )
                ok = names::WildMatch( q, w.text );
            else
            {
                std::string lw = w.text;
                std::transform( lw.begin(), lw.end(), lw.begin(), ::tolower );
                ok = a.value( "exact", false ) ? lw == lq : lw.find( lq ) != std::string::npos;
            }

            if( !ok )
                continue;

            ++hits;
            perText[w.text]++;

            if( hits <= limit )
                rows += "  " + w.text + "  " + at( pi, w.box.centre() ) + " " + hexColour( w.colour ) + " " + f1( w.height )
                        + " mm" + ( w.angle ? " " + std::to_string( (int) w.angle ) + "°" : "" ) + "\n";
        }
    }

    if( !hits )
        return { "\"" + q + "\": not found on " + ( pages.size() == 1 ? "page " + std::to_string( pages[0] + 1 ) : "any page" )
                 + " (case is ignored; a substring matches unless exact; * ? globs, /re/ regex)\n" };

    std::string t = "\"" + q + "\": " + std::to_string( hits ) + " hit(s)";

    if( perText.size() > 1 )
        t += ", " + std::to_string( perText.size() ) + " different words";

    t += " (centre, mm from the top-left; colour; text height)\n" + rows;

    if( hits > limit )
        t += "  ... " + std::to_string( hits - limit ) + " more (limit)\n";

    return { t };
}


// ---------------------------------------------------------------------------------------------
// pdf_render

TOOL_RESULT pdfRender( const json& a )
{
    std::lock_guard<std::mutex> lock( g_lock );

    if( std::string why = useDoc( a.value( "path", std::string() ) ); !why.empty() )
        return { why, true };

    int         page = a.value( "page", 1 );
    std::string note;

    // around a text with no page given: the first page it is on (beta.23: it looked on page 1 only)
    if( !a.contains( "page" ) && a.contains( "around" ) && a["around"].is_string() && g_doc->pages > 1 )
    {
        std::string lq = a["around"].get<std::string>();
        std::transform( lq.begin(), lq.end(), lq.begin(), ::tolower );
        std::vector<std::pair<int, int>> exact, partial;   // (page, times)

        for( int pi = 0; pi < g_doc->pages; ++pi )
        {
            int e = 0, p = 0;

            for( const WORD& w : pageData( pi )->words )
            {
                std::string lw = w.text;
                std::transform( lw.begin(), lw.end(), lw.begin(), ::tolower );
                e += lw == lq;
                p += lw.find( lq ) != std::string::npos;
            }

            if( e )
                exact.emplace_back( pi + 1, e );
            else if( p )
                partial.emplace_back( pi + 1, p );
        }

        const auto& on = !exact.empty() ? exact : partial;

        if( on.empty() )
            return { "around: \"" + a["around"].get<std::string>() + "\" is on none of the " + std::to_string( g_doc->pages )
                             + " pages (pdf_find for spellings)", true };

        page = on.front().first;

        if( on.size() > 1 )
        {
            note = "\"" + a["around"].get<std::string>() + "\" is on pages";

            for( const auto& [pg, n] : on )
                note += " " + std::to_string( pg ) + ( n > 1 ? " (" + std::to_string( n ) + " times)" : "" );

            note += ": this is page " + std::to_string( page ) + " (give page for another)";
        }
    }

    if( page < 1 || page > g_doc->pages )
        return { "page: 1.." + std::to_string( g_doc->pages ) + "; got " + std::to_string( page ), true };

    auto pd = pageData( page - 1 );
    BOX  region{ 0, 0, pd->w, pd->h };
    bool whole = true;

    if( a.contains( "region" ) )
    {
        const json& r = a["region"];

        if( !r.is_array() || r.size() != 4 )
            return { "region: [x0, y0, x1, y1] in mm from the page's top-left", true };

        region = { std::min( r[0].get<double>(), r[2].get<double>() ), std::min( r[1].get<double>(), r[3].get<double>() ),
                   std::max( r[0].get<double>(), r[2].get<double>() ), std::max( r[1].get<double>(), r[3].get<double>() ) };
        whole = false;
    }
    else if( a.contains( "around" ) )
    {
        const json& ar = a["around"];
        MMPT          c{};

        if( ar.is_array() && ar.size() == 2 )
        {
            c = { ar[0].get<double>(), ar[1].get<double>() };
        }
        else if( ar.is_string() )
        {
            // the first word equal to it (case ignored), else the first containing it
            const std::string q = ar.get<std::string>();
            std::string       lq = q;
            std::transform( lq.begin(), lq.end(), lq.begin(), ::tolower );
            const WORD* best = nullptr;
            int         count = 0;

            for( const WORD& w : pd->words )
            {
                std::string lw = w.text;
                std::transform( lw.begin(), lw.end(), lw.begin(), ::tolower );

                if( lw == lq )
                {
                    if( !best || count == 0 )
                        best = &w;

                    ++count;
                }
            }

            if( !best )
            {
                for( const WORD& w : pd->words )
                {
                    std::string lw = w.text;
                    std::transform( lw.begin(), lw.end(), lw.begin(), ::tolower );

                    if( lw.find( lq ) != std::string::npos )
                    {
                        best = &w;
                        break;
                    }
                }
            }

            if( !best )
                return { "around: \"" + q + "\" is not on page " + std::to_string( page ) + " (pdf_find looks on every page)", true };

            if( count > 1 )
                note += std::string( note.empty() ? "" : "; " ) + "\"" + q + "\" is on page " + std::to_string( page ) + " "
                        + std::to_string( count ) + " times: this is the first (pdf_find lists them; give around [x, y])";

            c = best->box.centre();
        }
        else
        {
            return { "around: a text on the page or [x, y] in mm", true };
        }

        double sw = 60, shh = 40;

        if( a.contains( "size" ) )
        {
            const json& s = a["size"];

            if( s.is_number() )
                sw = shh = s.get<double>();
            else if( s.is_array() && s.size() == 2 )
            {
                sw = s[0].get<double>();
                shh = s[1].get<double>();
            }
        }

        region = { c.x - sw / 2, c.y - shh / 2, c.x + sw / 2, c.y + shh / 2 };
        whole = false;
    }

    region.x0 = std::max( region.x0, 0.0 );
    region.y0 = std::max( region.y0, 0.0 );
    region.x1 = std::min( region.x1, pd->w );
    region.y1 = std::min( region.y1, pd->h );

    if( region.x1 - region.x0 < 1 || region.y1 - region.y0 < 1 )
        return { "region: under 1 mm across, or outside the page (" + f1( pd->w ) + " x " + f1( pd->h ) + " mm; [x0, y0, x1, y1])", true };

    double       dpi = a.value( "dpi", whole ? 110.0 : 300.0 );
    const double maxPx = 2400;
    const double wIn = ( region.x1 - region.x0 ) / 25.4, hIn = ( region.y1 - region.y0 ) / 25.4;

    if( std::max( wIn, hIn ) * dpi > maxPx )
    {
        const double was = dpi;
        dpi = std::floor( maxPx / std::max( wIn, hIn ) );
        note += std::string( note.empty() ? "" : "; " ) + "dpi " + f1( was ) + " → " + f1( dpi )
                + " (at most 2400 px a side: give a smaller region for detail)";
    }

    const int W = std::max( 1, (int) std::lround( wIn * dpi ) ), H = std::max( 1, (int) std::lround( hIn * dpi ) );
    const int fullW = (int) std::lround( pd->w / 25.4 * dpi ), fullH = (int) std::lround( pd->h / 25.4 * dpi );
    const int offX = (int) std::lround( region.x0 / 25.4 * dpi ), offY = (int) std::lround( region.y0 / 25.4 * dpi );

    FPDF_PAGE p = FPDF_LoadPage( g_doc->doc, page - 1 );

    if( !p )
        return { "page " + std::to_string( page ) + " cannot be loaded", true };

    FPDF_BITMAP bm = FPDFBitmap_Create( W, H, 0 );

    if( !bm )
    {
        FPDF_ClosePage( p );
        return { "out of memory for a " + std::to_string( W ) + "x" + std::to_string( H ) + " picture", true };
    }

    FPDFBitmap_FillRect( bm, 0, 0, W, H, 0xFFFFFFFF );
    FPDF_RenderPageBitmap( bm, p, -offX, -offY, fullW, fullH, 0, FPDF_ANNOT | FPDF_PRINTING );

    std::vector<uint8_t> rgb( size_t( W ) * H * 3 );
    const uint8_t*       buf = static_cast<const uint8_t*>( FPDFBitmap_GetBuffer( bm ) );
    const int            stride = FPDFBitmap_GetStride( bm );

    for( int y = 0; y < H; ++y )
    {
        for( int x = 0; x < W; ++x )
        {
            const uint8_t* q = buf + size_t( y ) * stride + size_t( x ) * 4;   // BGRx
            uint8_t*       o = &rgb[( size_t( y ) * W + x ) * 3];
            o[0] = q[2];
            o[1] = q[1];
            o[2] = q[0];
        }
    }

    FPDFBitmap_Destroy( bm );
    FPDF_ClosePage( p );

    TOOL_RESULT r;
    r.text = docName() + " page " + std::to_string( page ) + ( whole ? "" : " region (" + f1( region.x0 ) + ", " + f1( region.y0 ) + ")-("
                                                                         + f1( region.x1 ) + ", " + f1( region.y1 ) + ") mm" )
             + ": " + std::to_string( W ) + "x" + std::to_string( H ) + " px at " + f1( dpi ) + " dpi"
             + ( note.empty() ? "" : "\nnote: " + note ) + "\n";
    r.image = plot::EncodePng( W, H, rgb.data() );

    if( r.image.empty() )
        return { "the PNG could not be made", true };

    return r;
}


// ---------------------------------------------------------------------------------------------
// pdf_nets

struct DSU
{
    std::vector<int> p;
    explicit DSU( size_t n ) : p( n ) { std::iota( p.begin(), p.end(), 0 ); }

    int find( int x )
    {
        while( p[x] != x )
            x = p[x] = p[p[x]];

        return x;
    }

    void join( int a, int b ) { p[find( a )] = find( b ); }
};


const std::regex& refRe()
{
    static const std::regex re( R"(^[A-Z]{1,4}[1-9][0-9]{0,3}[A-Z]?$)" );   // "R0603" is a package
    return re;
}


/// a reference with a long or mixed-case prefix ("Module301", "Battery1"): only in the
/// references' colour
const std::regex& refWideRe()
{
    static const std::regex re( R"(^[A-Z][A-Za-z_]{1,11}[0-9]{1,4}[A-Z]?$)" );
    return re;
}


/// a plain number (a pin's, or a page's grid): never a name
const std::regex& numRe()
{
    static const std::regex re( R"(^[0-9]{1,4}$)" );
    return re;
}


const std::regex& pinNumRe()
{
    static const std::regex re( R"(^([0-9]{1,3}|[A-Z]{1,2}[0-9]{1,2})$)" );
    return re;
}


struct PIN
{
    int         stroke = -1;
    int         group = -1;           ///< the shape group it sits on
    MMPT          inner, outer;
    std::string number;               ///< "" when none was found
    int         net = -1;             ///< conductor root
    bool        connected = false;    ///< outer end meets a wire / pin / symbol
    bool        nc = false;           ///< a no-connect cross on its end
    double      bubble = 0;           ///< size of the bubble its inner end is on (inverted input)
};


struct GROUP                          ///< shapes that touch: a part's body, or a symbol
{
    BOX              box;
    std::vector<int> pins;
    std::string      ref;             ///< a part's reference ("" = a symbol: power, port, off-page)
    std::string      value;
    std::vector<std::pair<int, MMPT>> touching;   ///< conductor strokes that end on it directly (no pin), and where
    bool             ground = false;  ///< drawn as a ground symbol (stacked bars)
    std::vector<int> strokes;         ///< its graphic pieces
};


struct NAME
{
    std::string text;
    std::string how;                  ///< "label" / "symbol" / "ground symbol" / "unnamed symbol"
    MMPT          where;
    bool        ground = false;       ///< an unnamed symbol hanging below its wire (a ground's shape)
    std::string shape;                ///< a named symbol's shape ("\x01" + hash): teaches its unnamed twins
    int         sym = -1;             ///< the symbol group it came from (this page)
};

/// an unnamed symbol's name before the document is seen whole: "\x01" + its shape's hash
constexpr char SHAPE_NAME = '\x01';


struct NET_PART                       ///< one page's piece of a net
{
    int               page = 0;
    std::vector<std::string> pins;    ///< "R7.2"
    std::vector<NAME> names;
    MMPT                where;          ///< a point on it (for unnamed ones)
};


struct PAGE_NETS
{
    int                     page = 0;
    std::vector<NET_PART>   nets;
    std::map<std::string, std::string> parts;   ///< ref → value
    std::set<std::string>   dnp;                ///< parts drawn faded: KiCad's DNP
    std::map<std::string, std::vector<std::pair<std::string, int>>> partPins;   ///< ref → (pin, net index)
    int                     pins = 0, hidden = 0, unconnected = 0, ncMarked = 0;
    std::vector<std::string> unresolved;   ///< "p1 (x, y) text 'FOO' near no wire"
    std::vector<std::string> dangling;     ///< wire ends on nothing
    std::vector<std::string> bodiesWithoutRef;
    std::vector<std::string> openPins;     ///< "U3.5 p1 (x, y)": pins on nothing and not marked NC
};


/// a word that names a net: not a value, a package, a footprint or a remark
bool nameLike( const std::string& s );

bool looksLikeValue( const std::string& s )
{
    static const std::regex v( R"(^([0-9.]+[pnuµmkKMGRrFHΩ]?[0-9]*[a-zA-Z/%Ω]*|NC|DNP|[A-Z][0-9]{4}.*|[A-Z]{1,3}-?[0-9]{3,}.*|[0-9]+[xX*][0-9.]+[pnuµmkKMGRrΩ]?[0-9]*)$)" );   // "8x10K": a network
    return std::regex_match( s, v );
}


/// a reference with a usual designator ("R12", "U3", "CN1"), as against a value that looks like
/// one ("BAT43", "BC237")
bool knownPrefix( const std::string& s )
{
    static const std::set<std::string> known = { "R", "C", "L", "D", "Q", "U", "J", "P", "K", "F", "Y", "X", "T", "SW", "TP", "FB",
                                                 "CN", "JP", "LED", "IC", "BT", "RV", "VR", "Z", "ZD", "TR", "M", "S", "H", "MH", "FID",
                                                 "RN", "RR", "RA", "CR", "BZ", "LS", "MK", "DS", "PS", "TC", "EC", "CE", "CP", "VD", "VT", "XT", "G", "W", "MT", "MP", "NT" };
    size_t i = 0;

    while( i < s.size() && std::isalpha( (unsigned char) s[i] ) )
        ++i;

    return known.count( s.substr( 0, i ) ) > 0;
}


bool isPackage( const std::string& s );

bool nameLike( const std::string& s )
{
    static const std::regex pkg( R"(^((R|C|L|D|LED)-?[0-9]{4}[A-Z]*|SOT-?[0-9]+.*|SOD-?[0-9]+.*|SO-?[0-9]+|SOIC.*|SOP.*|TSSOP.*|MSOP.*|QFN.*|QFP.*|LQFP.*|DFN.*|DIP.*|TO-?[0-9]+.*|SMA|SMB|SMC|HEADER.*|BEAD|DIODE|NC|DNP|N-MOSFET|P-MOSFET|NPN|PNP|PWR_FLAG)$)",
                                std::regex::icase );

    if( s.size() < 2 || s.find( ':' ) != std::string::npos || std::regex_match( s, pkg ) || looksLikeValue( s ) )
        return false;

    // a bus ("DQ[0..15]", "{A B}") names no one wire; a sheet's file is no net
    static const std::regex bus( R"(.*\[[0-9]+\.\.[0-9]+\].*|.*\{.*\}.*|.*\.(kicad_sch|sch|SchDoc|DSN)$)" );

    if( std::regex_match( s, bus ) && s.find( "{slash}" ) == std::string::npos )
        return false;

    // a remark or a formula, not a name
    return s.find_first_of( "()=<>" ) == std::string::npos;
}


/// a word whose letters mostly did not decode (one odd glyph in a name is kept)
bool mostlyOdd( const WORD& w )
{
    if( !w.odd )
        return false;

    int odd = 0, all = 0;

    for( size_t i = 0; i < w.text.size(); ++i )
    {
        if( ( w.text[i] & 0xC0 ) == 0x80 )
            continue;

        ++all;
        odd += w.text.compare( i, 3, "\xEF\xBF\xBD" ) == 0;
    }

    return odd * 3 > all;
}


/// a package name that looks like a reference ("SOT223", "SOD123", "TO220")
bool isPackage( const std::string& s )
{
    static const std::regex pkg( R"(^(SOT|SOD|SOIC|SOP|SSOP|TSSOP|MSOP|QFN|QFP|LQFP|TQFP|DFN|DIP|SIP|TO|DO|SMA|SMB|SMC|BGA|LGA|PLCC)-?[0-9]+.*$)" );
    return std::regex_match( s, pkg );
}


PAGE_NETS netsOfPage( int aPage, const PAGE_DATA& pd, const ROLES& roles )
{
    PAGE_NETS out;
    out.page = aPage;
    const int N = (int) pd.strokes.size();

    // --- conductors: straight axis single pieces in wire or pin colours, open paths
    auto isWire = [&]( int i )
    {
        const STROKE& s = pd.strokes[i];
        const SHAPE&  sh = pd.shapes[s.path];
        return roles.wire.count( s.colour ) && s.axis && sh.stroked && !sh.curve && !sh.closed;
    };
    auto isPinCandidate = [&]( int i )
    {
        const STROKE& s = pd.strokes[i];
        const SHAPE&  sh = pd.shapes[s.path];
        return roles.pin.count( s.colour ) && !roles.wire.count( s.colour ) && s.axis && sh.stroked && !sh.curve && !sh.closed
               && sh.pieces == 1 && s.len() < 20;
    };
    // graphics: every other stroke in a pin or body colour (wire colour too when it is drawn as
    // shapes: KiCad's junction dots are filled circles in the wire colour, ignored)
    auto isGraphic = [&]( int i )
    {
        const STROKE& s = pd.strokes[i];
        return ( roles.pin.count( s.colour ) || roles.body.count( s.colour ) ) && !isWire( i );
    };

    GRID grid;

    for( int i = 0; i < N; ++i )
        grid.add( i, pd.strokes[i].a, pd.strokes[i].b );

    auto touches = [&]( MMPT p, auto&& pred )
    {
        int hit = -1;
        grid.nearby( p, [&]( int j )
                   {
                       if( hit < 0 && pred( j ) && distSeg( p, pd.strokes[j].a, pd.strokes[j].b ) < TOUCH )
                           hit = j;
                   } );
        return hit;
    };

    // --- pins: a pin-colour piece with exactly one end on a graphic (other than pin candidates)
    std::vector<int>  pinOf( N, -1 );
    std::vector<PIN>  pins;
    std::vector<char> graphic( N, 0 );

    for( int i = 0; i < N; ++i )
        graphic[i] = isGraphic( i );

    std::vector<int> filledBodies;
    std::vector<int> curveShapes;
    std::vector<int> ambiguous;   ///< pin-like strokes with both ends on graphics
    std::vector<std::pair<int, int>> reunite;   ///< groups one shape's edge joins

    for( int k = 0; k < (int) pd.shapes.size(); ++k )
    {
        const SHAPE& sh = pd.shapes[k];

        if( sh.filled && ( sh.closed || sh.curve ) && ( roles.pin.count( sh.colour ) || roles.body.count( sh.colour ) )
            && !roles.wire.count( sh.colour ) && sh.box.x1 - sh.box.x0 < 15 && sh.box.y1 - sh.box.y0 < 15 )
            filledBodies.push_back( k );

        // small curved outlines (an inverting bubble, a power symbol's circle): pins end on them
        if( sh.curve && ( roles.pin.count( sh.colour ) || roles.body.count( sh.colour ) ) && !roles.wire.count( sh.colour )
            && sh.box.x1 - sh.box.x0 < 15 && sh.box.y1 - sh.box.y0 < 15 )
            curveShapes.push_back( k );
    }

    for( int i = 0; i < N; ++i )
    {
        if( !isPinCandidate( i ) )
            continue;

        const STROKE& s = pd.strokes[i];
        auto onBody = [&]( MMPT p )
        {
            bool hit = false;
            grid.nearby( p, [&]( int j )
                       {
                           if( hit || j == i || !graphic[j] )
                               return;

                           const STROKE& g = pd.strokes[j];

                           if( isPinCandidate( j ) && ( dist( g.a, p ) < TOUCH || dist( g.b, p ) < TOUCH ) )
                               return;   // two pins end to end

                           // a thick body line (a capacitor's plate) reaches half its width past its centre
                           hit = distSeg( p, g.a, g.b ) < TOUCH + pd.shapes[g.path].width / 2;
                       } );

            if( hit )
                return true;

            // inside a filled body shape (KiCad's thick capacitor plates are filled rectangles)
            for( int k : filledBodies )
                if( pd.shapes[k].box.grown( TOUCH ).distTo( p ) == 0 )
                    return true;

            for( int k : curveShapes )
                if( pd.shapes[k].box.grown( TOUCH + pd.shapes[k].width / 2 ).distTo( p ) == 0 )
                    return true;

            return false;
        };
        const bool ea = onBody( s.a ), eb = onBody( s.b );

        if( const char* tr = devEnv( "KICADD_PDF_TRACE" ) )
        {
            double tx = 0, ty = 0;

            if( std::sscanf( tr, "%lf,%lf", &tx, &ty ) == 2 && ( dist( s.a, { tx, ty } ) < 0.5 || dist( s.b, { tx, ty } ) < 0.5 ) )
                std::fprintf( stderr, "pin? (%.2f,%.2f)-(%.2f,%.2f) ends on body: %d %d\n", s.a.x, s.a.y, s.b.x, s.b.y, ea, eb );
        }

        if( ea && eb )
            ambiguous.push_back( i );   // between a body and a symbol (KiCad's GND on a pin): later

        if( ea == eb )
            continue;

        PIN p;
        p.stroke = i;
        p.inner = ea ? s.a : s.b;
        p.outer = ea ? s.b : s.a;
        pinOf[i] = (int) pins.size();
        pins.push_back( p );
    }

    std::vector<std::pair<int, int>> pinChain;   ///< (pin stroke, its continuation)

    // a pin that goes on in line past its outer end (KiCad 10's capacitor: a short line from the
    // plate, then the pin itself): the pin reaches the far end, the piece is its conductor
    {
        std::set<int> ambiguousSet( ambiguous.begin(), ambiguous.end() );

        for( PIN& p : pins )
        {
            for( int step = 0; step < 3; ++step )
            {
                const STROKE& ps = pd.strokes[p.stroke];
                const bool    vertical = std::abs( ps.a.x - ps.b.x ) < 0.02;
                int           next = -1;

                grid.nearby( p.outer, [&]( int j )
                           {
                               const STROKE& o = pd.strokes[j];

                               if( next >= 0 || j == p.stroke || pinOf[j] >= 0 || ambiguousSet.count( j ) || !isPinCandidate( j ) || !graphic[j] )
                                   return;

                               if( ( std::abs( o.a.x - o.b.x ) < 0.02 ) != vertical )
                                   return;

                               if( dist( o.a, p.outer ) < TOUCH || dist( o.b, p.outer ) < TOUCH )
                                   next = j;
                           } );

                if( next < 0 )
                    break;

                // only onto a wire: a piece whose far end is on a shape is that
                // shape's own (a power symbol's stem drawn on the pin's end)
                const STROKE& o = pd.strokes[next];
                const MMPT    farEnd = dist( o.a, p.outer ) < TOUCH ? o.b : o.a;
                bool          onShape = false;

                grid.nearby( farEnd, [&]( int j )
                           {
                               onShape = onShape || ( j != next && graphic[j] && distSeg( farEnd, pd.strokes[j].a, pd.strokes[j].b ) < TOUCH + pd.shapes[pd.strokes[j].path].width / 2 );
                           } );

                for( int k : curveShapes )
                    onShape = onShape || pd.shapes[k].box.grown( TOUCH ).distTo( farEnd ) == 0;

                bool onWire = false;

                grid.nearby( farEnd, [&]( int j ) { onWire = onWire || ( isWire( j ) && distSeg( farEnd, pd.strokes[j].a, pd.strokes[j].b ) < TOUCH ); } );

                if( onShape || !onWire )
                    break;

                if( devEnv( "KICADD_PDF_DEBUG" ) )
                    std::fprintf( stderr, "chain pin (%.1f,%.1f)->(%.1f,%.1f) on to (%.1f,%.1f)\n", p.inner.x, p.inner.y, p.outer.x, p.outer.y, farEnd.x, farEnd.y );

                p.outer = farEnd;
                graphic[next] = 0;   // a conductor now, joined to the pin end to end
                pinOf[next] = pinOf[p.stroke];
                pinChain.push_back( { p.stroke, next } );
            }
        }
    }

    // a thick body stub read as a pin and a thin pin read backwards (its "body" the power symbol
    // on its end) meeting outer end to outer end on one line: one pin of the part, from the body
    // to the symbol (an op-amp's supply pin drawn down to GND)
    {
        std::vector<char> dead( pins.size(), 0 );

        for( int a = 0; a < (int) pins.size(); ++a )
        {
            if( dead[a] )
                continue;

            PIN&          p = pins[a];
            const STROKE& ps = pd.strokes[p.stroke];
            const bool    vertical = std::abs( ps.a.x - ps.b.x ) < 0.02;

            for( int b = 0; b < (int) pins.size(); ++b )
            {
                if( b == a || dead[b] || dist( pins[b].outer, p.outer ) >= TOUCH )
                    continue;

                const STROKE& os = pd.strokes[pins[b].stroke];

                if( ( std::abs( os.a.x - os.b.x ) < 0.02 ) != vertical
                    || pd.shapes[ps.path].width <= pd.shapes[os.path].width + 0.04 )
                    continue;

                if( devEnv( "KICADD_PDF_DEBUG" ) )
                    std::fprintf( stderr, "stub pin (%.1f,%.1f)->(%.1f,%.1f) on to (%.1f,%.1f)\n", p.inner.x, p.inner.y, p.outer.x, p.outer.y,
                                  pins[b].inner.x, pins[b].inner.y );

                p.outer = pins[b].inner;
                pinChain.push_back( { p.stroke, pins[b].stroke } );
                dead[b] = 1;
                break;
            }
        }

        if( std::find( dead.begin(), dead.end(), 1 ) != dead.end() )
        {
            std::vector<PIN> kept;
            std::vector<int> to( pins.size(), -1 );

            for( int k = 0; k < (int) pins.size(); ++k )
                if( !dead[k] )
                {
                    to[k] = (int) kept.size();
                    kept.push_back( pins[k] );
                }

            // a dead pin's stroke is the pin it joined
            for( auto [x, y] : pinChain )
                if( pinOf[y] >= 0 && dead[pinOf[y]] )
                    pinOf[y] = pinOf[x];

            for( int i = 0; i < N; ++i )
                if( pinOf[i] >= 0 )
                    pinOf[i] = to[pinOf[i]];

            pins = std::move( kept );
        }
    }

    // graphics minus pins → groups of touching shapes
    for( const PIN& p : pins )
        graphic[p.stroke] = 0;

    for( auto [x, y] : pinChain )
        graphic[y] = 0;

    for( int i : ambiguous )
        graphic[i] = 0;

    DSU g( N );

    for( int i = 0; i < N; ++i )
    {
        if( !graphic[i] )
            continue;

        // pieces of one path belong together
        const SHAPE& sh = pd.shapes[pd.strokes[i].path];

        if( !sh.strokes.empty() )
            g.join( i, sh.strokes.front() );

        for( MMPT e : { pd.strokes[i].a, pd.strokes[i].b } )
            grid.nearby( e, [&]( int j )
                       {
                           if( j != i && graphic[j] && distSeg( e, pd.strokes[j].a, pd.strokes[j].b ) < BODY_GAP )
                               g.join( i, j );
                       } );
    }

    // closed shapes and curves (circles, filled triangles) have no pieces in `strokes` when
    // curved: give each curve shape its own group by box
    std::map<int, int> groupOfRoot;
    std::vector<GROUP> groups;

    auto groupFor = [&]( int root )
    {
        auto it = groupOfRoot.find( root );

        if( it != groupOfRoot.end() )
            return it->second;

        groupOfRoot[root] = (int) groups.size();
        groups.emplace_back();
        return (int) groups.size() - 1;
    };

    for( int i = 0; i < N; ++i )
        if( graphic[i] )
            groups[groupFor( g.find( i ) )].box.add( BOX{ std::min( pd.strokes[i].a.x, pd.strokes[i].b.x ), std::min( pd.strokes[i].a.y, pd.strokes[i].b.y ),
                                                          std::max( pd.strokes[i].a.x, pd.strokes[i].b.x ), std::max( pd.strokes[i].a.y, pd.strokes[i].b.y ) } );

    // curved shapes (power-symbol circles, OrCAD off-page arrows drawn with curves): a group of
    // their own unless their box touches a group already
    std::map<int, int> groupOfCurve;   ///< curve shape → its group

    for( int ci = 0; ci < (int) pd.shapes.size(); ++ci )
    {
        const SHAPE& sh = pd.shapes[ci];

        if( !sh.curve || !( roles.pin.count( sh.colour ) || roles.body.count( sh.colour ) ) || roles.wire.count( sh.colour ) )
            continue;

        // the group of a graphic stroke touching the curve's box (not a group whose box merely
        // holds it: the page frame's holds everything)
        int        found = -1;
        const BOX  nearby = sh.box.grown( TOUCH + sh.width / 2 );
        const MMPT   c = sh.box.centre();

        grid.nearby( c, [&]( int j )
                   {
                       if( found >= 0 || !graphic[j] || !groupOfRoot.count( g.find( j ) ) )
                           return;

                       const STROKE& st = pd.strokes[j];
                       const MMPT      corners[4] = { { nearby.x0, nearby.y0 }, { nearby.x1, nearby.y0 }, { nearby.x0, nearby.y1 }, { nearby.x1, nearby.y1 } };
                       bool          hit = nearby.distTo( st.a ) == 0 || nearby.distTo( st.b ) == 0;

                       // a long side crossing the box: does the segment pass between its corners?
                       for( int q = 0; q < 4 && !hit; ++q )
                           hit = distSeg( corners[q], st.a, st.b ) < std::min( nearby.x1 - nearby.x0, nearby.y1 - nearby.y0 ) / 2;

                       if( hit )
                           found = groupOfRoot[g.find( j )];
                   } );

        for( int k = (int) groups.size() - 1; k >= 0 && found < 0; --k )   // curve-only groups
            if( !std::count_if( groupOfRoot.begin(), groupOfRoot.end(), [&]( auto& e ) { return e.second == k; } )
                && groups[k].box.distTo( sh.box ) < TOUCH )
                found = k;

        if( found < 0 )
        {
            groups.emplace_back();
            found = (int) groups.size() - 1;
        }

        groups[found].box.add( sh.box );
        groupOfCurve[ci] = found;
    }

    auto groupAt = [&]( MMPT p ) -> int
    {
        // a thick line (a capacitor's plate) reaches half its width past its centre
        int    j = -1;
        double bestD = 1e9;
        grid.nearby( p, [&]( int k )
                   {
                       if( !graphic[k] )
                           return;

                       const double d = distSeg( p, pd.strokes[k].a, pd.strokes[k].b );

                       if( d < TOUCH + pd.shapes[pd.strokes[k].path].width / 2 && d < bestD )
                       {
                           bestD = d;
                           j = k;
                       }
                   } );

        if( j >= 0 )
            return groupOfRoot.count( g.find( j ) ) ? groupOfRoot[g.find( j )] : -1;

        // on a curve shape (a pin ending on an inverting bubble)
        for( int k : curveShapes )
            if( groupOfCurve.count( k ) && pd.shapes[k].box.grown( TOUCH + pd.shapes[k].width / 2 ).distTo( p ) == 0 )
                return groupOfCurve[k];

        // a curve shape's box
        for( int k = 0; k < (int) groups.size(); ++k )
            if( groups[k].box.distTo( p ) < TOUCH && groupOfRoot.end() == std::find_if( groupOfRoot.begin(), groupOfRoot.end(), [&]( auto& e ) { return e.second == k; } ) )
                return k;

        return -1;
    };

    for( int k = 0; k < (int) pins.size(); ++k )
    {
        pins[k].group = groupAt( pins[k].inner );

        for( int ci : curveShapes )
        {
            const BOX&   cb = pd.shapes[ci].box;
            const double size = std::max( cb.x1 - cb.x0, cb.y1 - cb.y0 );

            // an inversion bubble is small; a transistor's circle is the body itself
            if( size < 2.0 && cb.grown( TOUCH + pd.shapes[ci].width / 2 ).distTo( pins[k].inner ) == 0 )
                pins[k].bubble = size;
        }

        if( const char* tr = devEnv( "KICADD_PDF_TRACE" ) )
        {
            double tx = 0, ty = 0;

            if( std::sscanf( tr, "%lf,%lf", &tx, &ty ) == 2 && dist( pins[k].inner, { tx, ty } ) < 0.5 )
                std::fprintf( stderr, "pin (%.2f,%.2f)->(%.2f,%.2f) group %d\n", pins[k].inner.x, pins[k].inner.y, pins[k].outer.x, pins[k].outer.y, pins[k].group );
        }

        if( pins[k].group >= 0 )
            groups[pins[k].group].pins.push_back( k );
    }

    // two or more such strokes between the same two shapes: the sides of one outline (a tube's
    // envelope between its arcs), not pins
    std::map<std::pair<int, int>, int> between;

    for( int i : ambiguous )
    {
        const int ga = groupAt( pd.strokes[i].a ), gb = groupAt( pd.strokes[i].b );

        if( ga >= 0 && gb >= 0 && ga != gb )
            between[{ std::min( ga, gb ), std::max( ga, gb ) }]++;
    }

    // a stroke between two shapes: a pin of the one with pins (a part), its outer end on the
    // other (a symbol drawn right on the pin)
    // an edge back among the graphics: its shape's (pins ending on it find that shape)
    auto edgeOf = [&]( int i, int gk )
    {
        graphic[i] = 1;
        groupOfRoot[g.find( i )] = gk;
        groups[gk].box.add( BOX{ std::min( pd.strokes[i].a.x, pd.strokes[i].b.x ), std::min( pd.strokes[i].a.y, pd.strokes[i].b.y ),
                                 std::max( pd.strokes[i].a.x, pd.strokes[i].b.x ), std::max( pd.strokes[i].a.y, pd.strokes[i].b.y ) } );
    };

    std::vector<std::pair<int, int>> edges;   ///< (stroke, group): made graphics once all are seen

    for( int i : ambiguous )
    {
        const STROKE& s = pd.strokes[i];
        const int     ga = groupAt( s.a ), gb = groupAt( s.b );

        if( ga < 0 || gb < 0 )
            continue;

        if( ga == gb )
        {
            edges.push_back( { i, ga } );   // both ends on one shape: its edge (an op-amp's back)
            continue;
        }

        if( between[{ std::min( ga, gb ), std::max( ga, gb ) }] >= 2 )
        {
            reunite.push_back( { ga, gb } );
            edges.push_back( { i, ga } );
            continue;
        }

        // a piece of a part drawn apart from it (a capacitor's second plate): next to a group with pins
        auto besidePart = [&]( int gk )
        {
            for( int x = 0; x < (int) groups.size(); ++x )
                if( x != gk && !groups[x].pins.empty() && groups[x].box.distTo( groups[gk].box ) < 1.3 )
                    return true;

            return false;
        };

        bool aIsPart = groups[ga].pins.size() > groups[gb].pins.size();

        if( groups[ga].pins.size() == groups[gb].pins.size() )
        {
            const bool pa = besidePart( ga ), pb = besidePart( gb );

            if( pa == pb )
            {
                // no pin: an edge of one shape (an off-page arrow's top), which joins its halves
                reunite.push_back( { ga, gb } );
                edges.push_back( { i, ga } );
                continue;
            }

            aIsPart = pa;   // the plate's pin, its outer end on a symbol (KiCad's GND on a capacitor)
        }

        PIN        p;
        p.stroke = i;
        p.inner = aIsPart ? s.a : s.b;
        p.outer = aIsPart ? s.b : s.a;
        p.group = aIsPart ? ga : gb;
        pinOf[i] = (int) pins.size();
        groups[p.group].pins.push_back( (int) pins.size() );
        pins.push_back( p );
    }

    for( auto [i, gk] : edges )
        edgeOf( i, gk );

    // pins ending on such an edge: their shape now
    if( !edges.empty() )
        for( int k = 0; k < (int) pins.size(); ++k )
            if( pins[k].group < 0 )
            {
                pins[k].group = groupAt( pins[k].inner );

                if( pins[k].group >= 0 )
                    groups[pins[k].group].pins.push_back( k );
            }

    // pieces of one part drawn apart (a capacitor's two plates, a crystal's can): groups with
    // pins whose boxes come within 1.3 mm become one
    {
        DSU gm( groups.size() );

        // pieces of one part are of a size; a capacitor beside a chip's body is not the chip's
        auto akin = [&]( int x, int y )
        {
            auto area = [&]( const BOX& b ) { return std::max( 0.25, ( b.x1 - b.x0 ) * ( b.y1 - b.y0 ) ); };
            const double ax = area( groups[x].box ), ay = area( groups[y].box );
            return std::max( ax, ay ) < 20 * std::min( ax, ay );
        };

        for( int x = 0; x < (int) groups.size(); ++x )
            for( int y = x + 1; y < (int) groups.size(); ++y )
                if( !groups[x].pins.empty() && !groups[y].pins.empty() && groups[x].box.distTo( groups[y].box ) < 1.3 && akin( x, y ) )
                    gm.join( x, y );
                else if( groups[x].pins.size() == 1 && groups[y].pins.size() == 1 && groups[x].box.distTo( groups[y].box ) < 2.0 )
                {
                    // a capacitor's two thick plates: one pin each, on one line, pointing apart
                    const PIN& px = pins[groups[x].pins[0]];
                    const PIN& py = pins[groups[y].pins[0]];
                    const bool vx = std::abs( px.inner.x - px.outer.x ) < 0.02, vy = std::abs( py.inner.x - py.outer.x ) < 0.02;
                    const bool inLine = vx == vy && ( vx ? std::abs( px.inner.x - py.inner.x ) < 0.05 : std::abs( px.inner.y - py.inner.y ) < 0.05 );
                    const double apart = dist( px.outer, py.outer ) - dist( px.inner, py.inner );

                    if( inLine && apart > 0.5 )
                        gm.join( x, y );
                }

        for( auto [x, y] : reunite )
            gm.join( x, y );

        std::vector<GROUP> merged;
        std::map<int, int> to;

        for( int x = 0; x < (int) groups.size(); ++x )
        {
            const int r = gm.find( x );

            if( !to.count( r ) )
            {
                to[r] = (int) merged.size();
                merged.emplace_back();
            }

            GROUP& m = merged[to[r]];
            m.box.add( groups[x].box );
            m.pins.insert( m.pins.end(), groups[x].pins.begin(), groups[x].pins.end() );
        }

        for( PIN& p : pins )
            if( p.group >= 0 )
                p.group = to[gm.find( p.group )];

        for( auto& [root, gi] : groupOfRoot )
            gi = to[gm.find( gi )];

        for( auto& [shape, gi] : groupOfCurve )
            gi = to[gm.find( gi )];

        groups = std::move( merged );
    }

    for( int i = 0; i < N; ++i )
    {
        if( !graphic[i] )
            continue;

        if( groupOfRoot.count( g.find( i ) ) )
            groups[groupOfRoot[g.find( i )]].strokes.push_back( i );
        else if( int gi = groupAt( pd.strokes[i].a ); gi >= 0 )   // a reunited edge
            groups[gi].strokes.push_back( i );
    }

    // ground symbols: a group of ≥3 parallel horizontal pieces, stacked and shrinking
    for( auto& [root, gi] : groupOfRoot )
    {
        std::vector<const STROKE*> hs;

        for( int i = 0; i < N; ++i )
            if( graphic[i] && g.find( i ) == root && std::abs( pd.strokes[i].a.y - pd.strokes[i].b.y ) < 0.02 )
                hs.push_back( &pd.strokes[i] );

        if( hs.size() < 3 || hs.size() > 6 )
            continue;

        std::sort( hs.begin(), hs.end(), []( auto* x, auto* y ) { return x->a.y < y->a.y; } );
        bool shrinking = true, down = true;

        for( size_t k = 1; k < hs.size(); ++k )
            down = down && hs[k]->len() < hs[k - 1]->len() - 0.05;

        if( !down )
        {
            shrinking = true;

            for( size_t k = 1; k < hs.size(); ++k )
                shrinking = shrinking && hs[k]->len() > hs[k - 1]->len() + 0.05;
        }
        else
        {
            shrinking = true;
        }

        if( shrinking && groups[gi].box.x1 - groups[gi].box.x0 < 8 )
            groups[gi].ground = true;
    }

    // --- conductor connectivity: wires + pins + pin-colour pieces that are no graphic (stems)
    std::vector<char> cond( N, 0 );

    for( int i = 0; i < N; ++i )
        cond[i] = isWire( i ) || pinOf[i] >= 0;

    DSU c( N );

    for( int i = 0; i < N; ++i )
    {
        if( !cond[i] )
            continue;

        for( MMPT e : { pd.strokes[i].a, pd.strokes[i].b } )
        {
            // a pin joins at its outer end only
            if( pinOf[i] >= 0 && dist( e, pins[pinOf[i]].outer ) > TOUCH )
                continue;

            grid.nearby( e, [&]( int j )
                       {
                           if( j == i || !cond[j] || distSeg( e, pd.strokes[j].a, pd.strokes[j].b ) >= TOUCH )
                               return;

                           // a pin is met only at its outer end
                           if( pinOf[j] >= 0 && dist( e, pins[pinOf[j]].outer ) >= TOUCH )
                               return;

                           c.join( i, j );
                       } );
        }
    }

    for( auto [a, b] : pinChain )
        c.join( a, b );


    // a no-connect cross: two slanted short strokes through a point, each near its middle
    auto ncCross = [&]( MMPT at )
    {
        int diag = 0;
        grid.nearby( at, [&]( int k )
                   {
                       const STROKE& s = pd.strokes[k];
                       const MMPT      m{ ( s.a.x + s.b.x ) / 2, ( s.a.y + s.b.y ) / 2 };

                       if( !s.axis && s.len() < 4 && distSeg( at, s.a, s.b ) < TOUCH * 2 && dist( m, at ) < s.len() * 0.2 )
                           ++diag;
                   } );
        return diag >= 2;
    };

    for( PIN& p : pins )
    {
        p.net = c.find( p.stroke );
        p.connected = touches( p.outer, [&]( int j ) { return cond[j] && j != p.stroke && pinOf[j] != pinOf[p.stroke]; } ) >= 0;

        if( !p.connected )
        {
            // on a symbol directly (OrCAD off-page arrows on the pin's end), or a no-connect cross
            int j = touches( p.outer, [&]( int k ) { return graphic[k] && k != p.stroke; } );

            if( j >= 0 )
                p.connected = true;

            if( ncCross( p.outer ) )
                p.nc = true;
        }
    }

    // conductors ending on a symbol directly (no pin): that symbol names them
    for( int i = 0; i < N; ++i )
    {
        if( !isWire( i ) )
            continue;

        for( MMPT e : { pd.strokes[i].a, pd.strokes[i].b } )
        {
            int gi = groupAt( e );

            if( gi >= 0 )
                groups[gi].touching.push_back( { i, e } );
        }
    }

    // a small piece with a pin or two drawn inside a larger part (a tube's cathode in its
    // envelope): that part's, before any text is matched
    for( int o = 0; o < (int) groups.size(); ++o )
    {
        GROUP& og = groups[o];

        if( og.pins.empty() || og.pins.size() > 3 || og.ground || !og.box.valid() )
            continue;

        const double area = std::max( 0.01, ( og.box.x1 - og.box.x0 ) * ( og.box.y1 - og.box.y0 ) );

        for( int t = 0; t < (int) groups.size(); ++t )
        {
            GROUP& tg = groups[t];

            if( t == o || tg.pins.empty() || !tg.box.valid() || ( tg.box.x1 - tg.box.x0 ) * ( tg.box.y1 - tg.box.y0 ) < area * 4 )
                continue;

            const BOX in = tg.box.grown( 0.3 );

            if( in.distTo( MMPT{ og.box.x0, og.box.y0 } ) > 0 || in.distTo( MMPT{ og.box.x1, og.box.y1 } ) > 0 )
                continue;

            for( int pk : og.pins )
            {
                pins[pk].group = t;
                tg.pins.push_back( pk );
            }

            tg.strokes.insert( tg.strokes.end(), og.strokes.begin(), og.strokes.end() );
            tg.touching.insert( tg.touching.end(), og.touching.begin(), og.touching.end() );
            og.pins.clear();
            og.strokes.clear();
            og.touching.clear();
            og.box = BOX();
            break;
        }
    }

    // a "pin" whose end reaches, by a short bar of the part's colour, the inner end of another pin
    // of its part: a line inside the symbol (a dual diode's anodes to their common pin), no pin
    for( int gk = 0; gk < (int) groups.size(); ++gk )
    {
        GROUP& gr = groups[gk];

        if( gr.pins.size() < 3 )
            continue;

        std::set<int> innerRoots;   // conductors touching a pin's inner end, not that pin's own

        for( int q : gr.pins )
            grid.nearby( pins[q].inner, [&]( int j )
                       {
                           if( cond[j] && j != pins[q].stroke && pinOf[j] < 0 && !isWire( j ) && distSeg( pins[q].inner, pd.strokes[j].a, pd.strokes[j].b ) < TOUCH )
                               innerRoots.insert( c.find( j ) );
                       } );

        std::vector<int> kept;

        for( int pk : gr.pins )
        {
            // its outer end back on its own part's lines, meeting no wire
            const bool home = groupAt( pins[pk].outer ) == gk
                              && touches( pins[pk].outer, [&]( int j ) { return isWire( j ); } ) < 0;

            if( ( home || innerRoots.count( c.find( pins[pk].stroke ) ) ) && std::none_of( gr.pins.begin(), gr.pins.end(), [&]( int q )
                                                                                { return q != pk && dist( pins[q].inner, pins[pk].outer ) < TOUCH; } ) )
            {
                if( devEnv( "KICADD_PDF_DEBUG" ) )
                    std::fprintf( stderr, "inner line, no pin: (%.1f,%.1f)->(%.1f,%.1f)\n", pins[pk].inner.x, pins[pk].inner.y, pins[pk].outer.x, pins[pk].outer.y );

                pins[pk].group = -1;
                continue;
            }

            kept.push_back( pk );
        }

        gr.pins = kept;
    }

    // --- words: references, values, pin numbers, names
    std::vector<char> used( pd.words.size(), 0 );

    auto colourOk = []( const std::set<uint32_t>& s, uint32_t c ) { return s.empty() || s.count( c ); };

    // references → groups with pins (one each, nearest first)
    struct CAND
    {
        double d;
        int    w, g;
        bool   pinName;   ///< also reads as the name of a pin (a last resort)
        bool   wide = false;   ///< only the long-prefix form: the references' colour only
    };
    std::vector<CAND> cand;

    // a reference heads its fields (KiCad: reference, value, then other fields, line under line);
    // the part is past the stack's foot or beside it, not over its head
    std::map<int, BOX> stacks;
    std::map<int, int> stackLines;

    auto stackOf = [&]( int w, int& lines )
    {
        const WORD& wd = pd.words[w];
        BOX         st = wd.box;
        lines = 0;

        if( std::abs( std::fmod( wd.angle, 360.0 ) ) > 1 )
            return st;

        for( bool grew = true; grew && lines < 3; )
        {
            grew = false;

            for( int o = 0; o < (int) pd.words.size(); ++o )
            {
                const WORD& ow = pd.words[o];
                const BOX&  q = ow.box;

                if( o == w || std::abs( std::fmod( ow.angle, 360.0 ) ) > 1 || ow.height > wd.height * 1.5 || q.y0 < st.y1 - 0.2 || q.y0 > st.y1 + wd.height * 0.8
                    || std::min( q.x1, st.x1 ) - std::max( q.x0, st.x0 ) <= 0 )
                    continue;

                st.add( q );
                lines++;
                grew = true;
                break;
            }
        }

        return st;
    };

    for( int w = 0; w < (int) pd.words.size(); ++w )
    {
        const WORD& wd = pd.words[w];

        const bool narrow = std::regex_match( wd.text, refRe() );

        if( !( narrow || std::regex_match( wd.text, refWideRe() ) ) || !colourOk( roles.part, wd.colour ) || isPackage( wd.text ) )
            continue;

        stacks[w] = stackOf( w, stackLines[w] );

        for( int k = 0; k < (int) groups.size(); ++k )
        {
            if( groups[k].pins.empty() || groups[k].ground )
                continue;

            // one pin: a test point ("TP3") or a power symbol drawn like one (VCC's circle on a
            // stem), which takes no value or name as its reference
            if( groups[k].pins.size() == 1 && !knownPrefix( wd.text ) )
                continue;

            const BOX& b = groups[k].box;
            const double size = std::max( b.x1 - b.x0, b.y1 - b.y0 );
            double       d = b.distTo( wd.box );

            if( stackLines[w] > 0 )
            {
                // measured from the stack; a part over the stack's head is a neighbour's
                d = std::min( d, b.distTo( stacks[w] ) );

                if( wd.box.centre().y > b.y1 && b.distTo( wd.box ) < 3 )
                    d += 3;
            }

            // beside a pin's inner end, inside the body: a pin name ("RA1", "GP2"), not the reference
            bool pinName = false;

            for( int pk : groups[k].pins )
            {
                // past the inner end, in the pin's direction (a reference on the body's edge
                // next to a power pin is on the pin's own side)
                const PIN&   pp = pins[pk];
                const MMPT     c = wd.box.centre();
                const double len = std::max( 1e-6, dist( pp.inner, pp.outer ) );
                const double ahead = ( ( c.x - pp.inner.x ) * ( pp.inner.x - pp.outer.x ) + ( c.y - pp.inner.y ) * ( pp.inner.y - pp.outer.y ) ) / len;

                // and on the pin's line (a name continues the pin; a reference beside a round
                // body is off it)
                const double across = std::abs( ( c.x - pp.inner.x ) * ( pp.inner.y - pp.outer.y ) - ( c.y - pp.inner.y ) * ( pp.inner.x - pp.outer.x ) ) / len;

                pinName = pinName || ( wd.box.distTo( pp.inner ) < std::max( 1.0, wd.height * 1.2 ) + pp.bubble && ahead > -0.2 && across < std::max( 0.6, wd.height * 0.5 )
                                       && b.grown( 0.3 ).distTo( c ) == 0 );
            }

            if( const char* tr = devEnv( "KICADD_PDF_TRACE_REF" ); tr && wd.text == tr )   // development
                std::fprintf( stderr, "ref? %s group %d box %.1f,%.1f-%.1f,%.1f d %.2f pinName %d\n", wd.text.c_str(), k, b.x0, b.y0, b.x1, b.y1, d, pinName );

            if( d < std::max( 8.0, size * 0.8 ) )
                // both touching: the usual designator, then the one that does not read as a value
                // ("BT812" has a battery's prefix)
                cand.push_back( { ( knownPrefix( wd.text ) ? d + ( looksLikeValue( wd.text ) ? 0.5 : 0.0 ) : d * 6.0 + ( looksLikeValue( wd.text ) ? 6.0 : 3.0 ) )
                                          + ( narrow ? 0.0 : 3.0 ),
                                  w, k, pinName, !narrow } );
        }
    }

    // the side a reference takes of its part (KiCad: right of an upright capacitor), learnt from
    // the plain cases (one part near the word, one word near the part) per body orientation; a
    // word on a rare side loses to one on the usual side (a row of capacitors, each reference
    // between two bodies)
    {
        auto sideOf = [&]( const CAND& cd )
        {
            const BOX& b = groups[cd.g].box;
            const MMPT   c = pd.words[cd.w].box.centre();
            // upright: its pins vertical (an upright capacitor's plates are wide), else its box
            int        tall = ( b.y1 - b.y0 ) > ( b.x1 - b.x0 ) ? 1 : 0;
            int        vert = 0, hor = 0;

            for( int pk : groups[cd.g].pins )
                ( std::abs( pins[pk].inner.x - pins[pk].outer.x ) < 0.02 ? vert : hor )++;

            if( vert != hor )
                tall = vert > hor ? 1 : 0;

            const int  side = c.x > b.x1 ? 1 : c.x < b.x0 ? 2 : c.y > b.y1 ? 3 : c.y < b.y0 ? 4 : 0;
            return tall * 8 + side;
        };

        std::map<int, int> nearW, nearG;   // close candidates per word / per group

        for( const CAND& cd : cand )
            if( cd.d < 3 && !cd.pinName )
            {
                nearW[cd.w]++;
                nearG[cd.g]++;
            }

        std::map<int, int> sides, perTall;

        for( const CAND& cd : cand )
            if( cd.d < 3 && !cd.pinName && nearW[cd.w] == 1 && nearG[cd.g] == 1 && sideOf( cd ) % 8 )
            {
                sides[sideOf( cd )]++;
                perTall[sideOf( cd ) / 8]++;
            }

        if( devEnv( "KICADD_PDF_DEBUG" ) )
            for( auto [sd, n] : sides )
                std::fprintf( stderr, "ref side %s %d: %d\n", sd / 8 ? "upright" : "lying", sd % 8, n );

        for( CAND& cd : cand )
        {
            const int sd = sideOf( cd );

            const int all = perTall[sd / 8], here = sides[sd];

            if( sd % 8 && ( ( all >= 5 && here * 4 < all ) || ( all >= 3 && here == 0 ) ) )
                cd.d += 1.0;

            if( const char* tr = devEnv( "KICADD_PDF_TRACE_REF" ); tr && pd.words[cd.w].text == tr && cd.d < 10 )
                std::fprintf( stderr, "ref side? %s group %d side %d d %.2f\n", tr, cd.g, sd, cd.d );
        }
    }

    std::sort( cand.begin(), cand.end(), []( const CAND& x, const CAND& y ) { return x.d < y.d; } );

    // a first pass finds the references' colour; then words of other colours (pin numbers "M12",
    // labels "REF10") and words that also read as pin names only take a part nothing else names
    std::map<uint32_t, int> trial;
    {
        std::vector<char> tu( pd.words.size(), 0 ), tg( groups.size(), 0 );

        for( const CAND& cd : cand )
            if( !cd.pinName && !tu[cd.w] && !tg[cd.g] && knownPrefix( pd.words[cd.w].text ) )
            {
                tu[cd.w] = tg[cd.g] = 1;
                trial[pd.words[cd.w].colour]++;
            }
    }

    int      trialAll = 0, trialTop = 0;
    uint32_t refColour = 0;

    for( auto [c, n] : trial )
    {
        trialAll += n;

        if( n > trialTop )
            trialTop = n, refColour = c;
    }

    const bool oneColour = trialAll >= 3 && trialTop * 10 >= trialAll * 7;

    if( devEnv( "KICADD_PDF_DEBUG" ) )
        std::fprintf( stderr, "refs: colour %s %d of %d%s\n", hexColour( refColour ).c_str(), trialTop, trialAll, oneColour ? " (one colour)" : "" );

    // one colour for the references: another colour is no reference (a BGA's pin numbers, a
    // label), save the references' own colour faded (KiCad's DNP)
    auto refColourOk = [&]( uint32_t c )
    {
        if( c == refColour )
            return true;

        if( !roles.dimmed.empty() )
            for( uint32_t bg : { 0xF5F4EFu, 0xFFFFFFu } )
                if( nearColour( c, kicadDimmed( refColour, bg ) ) )
                    return true;

        return false;
    };

    std::erase_if( cand, [&]( const CAND& cd )
                   { return ( oneColour && !refColourOk( pd.words[cd.w].colour ) ) || ( cd.wide && ( trialTop == 0 || !refColourOk( pd.words[cd.w].colour ) ) ); } );

    // a text drawn more than once is rarely a reference (references are unique; values and pin
    // names repeat: "OPA2333" on both units, "ECC83"): only where nothing better is near
    std::vector<CAND> repeatedCand;

    for( CAND& cd : cand )
        if( roles.repeated.count( pd.words[cd.w].text ) )
            cd.d += 8;

    for( CAND& cd : cand )
    {
        if( cd.pinName )
            cd.d += 50;

        // a two-terminal designator (R, C, L, FB) on a part with three pins or more, or on one pin:
        // a neighbour's (a potentiometer next to a capacitor, a power arrow above one)
        static const std::regex twoTerminal( R"(^(R|C|L|FB)[0-9]+$)" );

        if( groups[cd.g].pins.size() != 2 && std::regex_match( pd.words[cd.w].text, twoTerminal ) )
            cd.d += 4;
    }

    std::stable_sort( cand.begin(), cand.end(), []( const CAND& x, const CAND& y ) { return x.d < y.d; } );
    std::map<uint32_t, int> refColours;   ///< colours of the references found (a reference-like
                                          ///< word of another colour can be a label: "BIT1")

    for( const CAND& cd : cand )
    {
        if( const char* tr = devEnv( "KICADD_PDF_TRACE_REF" ); tr && pd.words[cd.w].text == tr )   // development
            std::fprintf( stderr, "ref! %s group %d d %.2f used %d taken '%s'\n", tr, cd.g, cd.d, used[cd.w], groups[cd.g].ref.c_str() );

        if( used[cd.w] || !groups[cd.g].ref.empty() )
            continue;

        groups[cd.g].ref = pd.words[cd.w].text;
        used[cd.w] = 1;
        refColours[pd.words[cd.w].colour]++;
    }

    // a piece with pins and no reference inside a named part's outline (a tube's cathode below
    // its envelope, one diode of a BAV99): that part's
    for( int o = 0; o < (int) groups.size(); ++o )
    {
        GROUP& og = groups[o];

        if( !og.ref.empty() || og.pins.empty() || og.ground || og.pins.size() > 6 )
            continue;

        int    best = -1;
        double bd = 1e9;

        for( int t = 0; t < (int) groups.size(); ++t )
        {
            const GROUP& tg = groups[t];

            if( t == o || tg.ref.empty() )
                continue;

            // the part's outline: its box and the pinless shapes over it (a tube's envelope)
            BOX hull = tg.box;

            bool extended = false;

            for( const GROUP& sg : groups )
                if( sg.pins.empty() && sg.ref.empty() && sg.box.distTo( tg.box.grown( 0.5 ) ) == 0
                    && std::any_of( sg.strokes.begin(), sg.strokes.end(), [&]( int si ) { return pd.shapes[pd.strokes[si].path].curve; } ) )
                {
                    hull.add( sg.box );
                    extended = true;
                }

            const double d = tg.box.distTo( og.box );
            const BOX    within = hull.grown( 0.3 );
            const bool   inside = extended && d < 8 && within.distTo( MMPT{ og.box.x0, og.box.y0 } ) == 0
                                && within.distTo( MMPT{ og.box.x1, og.box.y1 } ) == 0;

            if( ( d < 1.5 || inside ) && d < bd )
                bd = d, best = t;
        }

        if( best < 0 )
            continue;

        GROUP& tg = groups[best];

        for( int pk : og.pins )
        {
            pins[pk].group = best;
            tg.pins.push_back( pk );
        }

        tg.box.add( og.box );
        tg.strokes.insert( tg.strokes.end(), og.strokes.begin(), og.strokes.end() );
        tg.touching.insert( tg.touching.end(), og.touching.begin(), og.touching.end() );
        og.pins.clear();
        og.strokes.clear();
        og.touching.clear();
        og.box = BOX();
    }

    for( const CAND& cd : repeatedCand )
    {
        if( used[cd.w] || !groups[cd.g].ref.empty() || groups[cd.g].pins.empty() || cd.pinName )
            continue;

        groups[cd.g].ref = pd.words[cd.w].text;
        used[cd.w] = 1;
        refColours[pd.words[cd.w].colour]++;
    }

    // values: the nearest unused word to the reference, close by and of the reference's colour
    for( GROUP& gr : groups )
    {
        if( gr.ref.empty() )
            continue;

        const WORD* ref = nullptr;

        for( const WORD& w : pd.words )
            if( w.text == gr.ref )
            {
                if( !ref || w.box.distTo( gr.box ) < ref->box.distTo( gr.box ) )
                    ref = &w;
            }

        int    best = -1;
        double bd = 1e9;

        for( int w = 0; w < (int) pd.words.size(); ++w )
        {
            const WORD& wd = pd.words[w];

            // inside the body: a pin's name ("OUT" in an op-amp), never the value
            if( used[w] || !ref || wd.colour != ref->colour || std::regex_match( wd.text, pinNumRe() ) || gr.box.distTo( wd.box.centre() ) == 0 )
                continue;

            const double d = ref->box.distTo( wd.box );

            if( d >= ref->height * 2.5 || d >= bd )
                continue;

            // nearer a symbol without a reference than this part: the symbol's name ("+12V" by a
            // capacitor's reference, its power arrow just above)
            const double own = gr.box.distTo( wd.box );

            if( std::any_of( groups.begin(), groups.end(), [&]( const GROUP& o )
                             { return &o != &gr && o.ref.empty() && o.pins.size() <= 1 && o.box.distTo( wd.box ) < own; } ) )
                continue;

            {
                bd = d;
                best = w;
            }
        }

        if( best >= 0 )
        {
            gr.value = pd.words[best].text;
            used[best] = 1;
        }
    }

    // a colour, or it faded (KiCad's DNP parts) either way
    auto sameOrFaded = [&]( uint32_t c, uint32_t main )
    {
        if( c == main )
            return true;

        if( roles.dimmed.empty() )
            return false;

        for( uint32_t bg : { 0xF5F4EFu, 0xFFFFFFu } )
            if( nearColour( c, kicadDimmed( main, bg ) ) || nearColour( main, kicadDimmed( c, bg ) ) )
                return true;

        return false;
    };

    // pin numbers: short numbers beside a pin; first any colour, then only the commonest one
    auto assignNumbers = [&]( std::optional<uint32_t> aColour )
    {
        std::vector<CAND> pc;

        for( int w = 0; w < (int) pd.words.size(); ++w )
        {
            const WORD& wd = pd.words[w];

            if( used[w] || !std::regex_match( wd.text, pinNumRe() ) || ( aColour && !sameOrFaded( wd.colour, *aColour ) ) )
                continue;

            for( int k = 0; k < (int) pins.size(); ++k )
            {
                if( !pins[k].number.empty() )
                    continue;

                // the whole pin, from the body to its end (a pin joined from two pieces)
                const STROKE s{ pins[k].inner, pins[k].outer };
                const MMPT      cw = wd.box.centre();
                double        d = distSeg( cw, s.a, s.b );

                if( d >= std::max( 1.6, wd.height * 1.6 ) )
                    continue;

                // numbers are drawn above a horizontal pin and left of a vertical one (KiCad,
                // OrCAD, Altium): the other side is the next pin's
                const bool horiz = std::abs( s.a.y - s.b.y ) < 0.02;

                if( horiz ? cw.y > s.a.y : cw.x > s.a.x )
                    d *= 3;

                if( const char* tr = devEnv( "KICADD_PDF_TRACE_NUM" ) )   // development
                {
                    double tx = 0, ty = 0;

                    if( std::sscanf( tr, "%lf,%lf", &tx, &ty ) == 2 && dist( cw, { tx, ty } ) < 3 )
                        std::fprintf( stderr, "num? '%s' at %.1f,%.1f %s pin (%.1f,%.1f)-(%.1f,%.1f) d %.2f\n", wd.text.c_str(), cw.x, cw.y,
                                      hexColour( wd.colour ).c_str(), s.a.x, s.a.y, s.b.x, s.b.y, d );
                }

                pc.push_back( { d, w, k } );
            }
        }

        std::sort( pc.begin(), pc.end(), []( const CAND& x, const CAND& y ) { return x.d < y.d; } );
        std::map<uint32_t, int> colours;

        for( const CAND& cd : pc )
        {
            if( used[cd.w] || !pins[cd.g].number.empty() )
                continue;

            // a number is one pin's; never two pins of a part with the same number
            const int   gi = pins[cd.g].group;
            bool        clash = false;

            if( gi >= 0 )
                for( int o : groups[gi].pins )
                    clash = clash || pins[o].number == pd.words[cd.w].text;

            if( clash )
                continue;

            pins[cd.g].number = pd.words[cd.w].text;
            used[cd.w] = 1;
            colours[pd.words[cd.w].colour]++;
        }

        return colours;
    };

    {
        // a dry run to find the pin-number colour, then the real one restricted to it
        std::vector<char> save = used;
        std::vector<PIN>  savePins = pins;
        auto              colours = assignNumbers( std::nullopt );
        used = save;
        pins = savePins;
        std::optional<uint32_t> main;
        int                     tot = 0, top = 0;

        for( auto& [col, n] : colours )
        {
            tot += n;
            int with = 0;   // this colour and its fades

            for( auto& [c2, n2] : colours )
                if( sameOrFaded( c2, col ) )
                    with += n2;

            if( with > top )
            {
                top = with;
                main = col;
            }
        }

        assignNumbers( top * 10 >= tot * 7 ? main : std::nullopt );
    }

    // --- names
    std::map<int, std::vector<NAME>> names;   // conductor root → names

    // a word running on into another on its line (a value with its rating, "CSTCE16M0V53-R0
    // 16MHz"): a phrase, no net's name (a label or a power symbol's name stands alone)
    auto inPhrase = [&]( int w )
    {
        const WORD&  wd = pd.words[w];
        const bool   vertical = std::abs( std::fmod( wd.angle, 180.0 ) ) == 90;
        const BOX&   b = wd.box;

        for( int o = 0; o < (int) pd.words.size(); ++o )
        {
            const WORD& ow = pd.words[o];

            // a rating: a number with a unit (16MHz, 10k, 100nF, 50V, 1%); two power symbols side by
            // side ("VCC +5V") are no phrase
            static const std::regex rating( R"(^[0-9]+([.,][0-9]+)?[0-9]*\s*(p|n|u|µ|m|k|K|M|G)?(F|H|Hz|HZ|hz|V|A|W|R|Ω|ohm|%)?$)" );

            if( o == w || ow.angle != wd.angle || std::abs( ow.height - wd.height ) > wd.height * 0.15 || !std::regex_match( ow.text, rating )
                || std::regex_match( ow.text, numRe() ) )
                continue;

            const BOX&   q = ow.box;
            const double gapAlong = vertical ? std::max( q.y0 - b.y1, b.y0 - q.y1 ) : std::max( q.x0 - b.x1, b.x0 - q.x1 );
            const double offLine = vertical ? std::abs( q.centre().x - b.centre().x ) : std::abs( q.centre().y - b.centre().y );

            if( gapAlong > -0.05 && gapAlong < wd.height * 0.8 && offLine < wd.height * 0.25 )
            {
                if( devEnv( "KICADD_PDF_DEBUG" ) )
                    std::fprintf( stderr, "phrase '%s' + '%s' at %.1f,%.1f\n", wd.text.c_str(), ow.text.c_str(), b.centre().x, b.centre().y );

                return true;
            }
        }

        return false;
    };

    // labels: a word lying along a wire (just above or on it, parallel to it)
    for( int w = 0; w < (int) pd.words.size(); ++w )
    {
        const WORD& wd = pd.words[w];

        if( used[w] || !colourOk( roles.label, wd.colour ) || ( roles.label.empty() && roles.notLabel.count( wd.colour ) ) || !nameLike( wd.text ) || std::regex_match( wd.text, numRe() ) || ( std::regex_match( wd.text, refRe() ) && refColours[wd.colour] * 4 >= (int) groups.size() ) || mostlyOdd( wd ) || wd.cjk )
            continue;

        const bool vertical = std::abs( std::fmod( wd.angle, 180.0 ) ) == 90;
        int        best = -1;
        double     bd = 1e9;
        const BOX& b = wd.box;
        const double tol = std::max( 0.4, wd.height * 0.6 );

        if( inPhrase( w ) )
            continue;

        for( double gx = b.x0 - 2; gx <= b.x1 + 2; gx += GRID::C )
            for( double gy = b.y0 - 2; gy <= b.y1 + 2; gy += GRID::C )
                grid.nearby( MMPT{ gx, gy }, [&]( int i )
                           {
                               if( !cond[i] || pinOf[i] >= 0 )
                                   return;

                               const STROKE& s = pd.strokes[i];
                               const bool    horiz = std::abs( s.a.y - s.b.y ) < 0.02;

                               if( horiz == vertical )
                                   return;

                               double gap, overlap;

                               if( horiz )
                               {
                                   gap = s.a.y - b.y1;   // the text's bottom above the wire
                                   overlap = std::min( b.x1, std::max( s.a.x, s.b.x ) ) - std::max( b.x0, std::min( s.a.x, s.b.x ) );
                               }
                               else
                               {
                                   gap = std::min( std::abs( s.a.x - b.x1 ), std::abs( s.a.x - b.x0 ) );
                                   gap = ( s.a.x >= b.x0 - tol && s.a.x <= b.x1 + tol ) ? std::min( gap, std::abs( s.a.x - b.x1 ) ) : gap;
                                   overlap = std::min( b.y1, std::max( s.a.y, s.b.y ) ) - std::max( b.y0, std::min( s.a.y, s.b.y ) );
                               }

                               if( gap < -tol * 0.5 || gap > tol || overlap < -tol )
                                   return;

                               const double d = std::abs( gap ) - std::min( overlap, 0.0 );

                               if( d < bd )
                               {
                                   bd = d;
                                   best = i;
                               }
                           } );

        // or across a wire's free end, the word starting (or ending) at it (KiCad's label on an
        // upright stub reads level)
        if( best < 0 )
            for( double gx = b.x0 - 1; gx <= b.x1 + 1; gx += GRID::C )
                grid.nearby( MMPT{ gx, b.centre().y }, [&]( int i )
                           {
                               if( best >= 0 || !cond[i] || pinOf[i] >= 0 )
                                   return;

                               const STROKE& s = pd.strokes[i];
                               const bool    horiz = std::abs( s.a.y - s.b.y ) < 0.02;

                               if( horiz != vertical )
                                   return;

                               for( MMPT e : { s.a, s.b } )
                               {
                                   const double along = vertical ? std::min( std::abs( e.y - b.y0 ), std::abs( e.y - b.y1 ) )
                                                                 : std::min( std::abs( e.x - b.x0 ), std::abs( e.x - b.x1 ) );
                                   const bool   level = vertical ? e.x > b.x0 - tol && e.x < b.x1 + tol : e.y > b.y0 - tol && e.y < b.y1 + tol;
                                   const MMPT   other = e.x == s.a.x && e.y == s.a.y ? s.b : s.a;
                                   const bool   away = vertical ? ( other.y < b.y0 ) != ( other.y > b.y1 ) && ( other.y < b.y0 || other.y > b.y1 )
                                                                : ( other.x < b.x0 ) != ( other.x > b.x1 ) && ( other.x < b.x0 || other.x > b.x1 );

                                   if( along < 0.8 && level && away
                                       && touches( e, [&]( int j ) { return j != i && ( cond[j] || graphic[j] ); } ) < 0 )
                                   {
                                       best = i;
                                       return;
                                   }
                               }
                           } );

        if( best >= 0 )
        {
            names[c.find( best )].push_back( { wd.text, "label", b.centre() } );
            used[w] = 1;
        }
    }

    // flags (KiCad's global and hierarchical labels, sheet pins): a small closed outline of a
    // colour that is no wire, pin or body, on a wire's end, its word just past it in the same colour
    for( const SHAPE& sh : pd.shapes )
    {
        if( !sh.closed || sh.filled || roles.wire.count( sh.colour ) || roles.pin.count( sh.colour ) || roles.body.count( sh.colour )
            || std::min( sh.box.x1 - sh.box.x0, sh.box.y1 - sh.box.y0 ) > 5 || std::max( sh.box.x1 - sh.box.x0, sh.box.y1 - sh.box.y0 ) > 60 )
            continue;

        const BOX touch = sh.box.grown( TOUCH + sh.width / 2 );
        int       end = -1;
        MMPT        at{};

        grid.nearby( sh.box.centre(), [&]( int i )
                   {
                       if( end >= 0 || !cond[i] || pinOf[i] >= 0 )
                           return;

                       for( MMPT q : { pd.strokes[i].a, pd.strokes[i].b } )
                           if( end < 0 && touch.distTo( q ) == 0 )
                               end = i, at = q;
                   } );

        // a long flag (a long name inside a sheet pin) reaches past the grid's reach: its ends
        for( MMPT q : { MMPT{ sh.box.x0, sh.box.centre().y }, MMPT{ sh.box.x1, sh.box.centre().y }, MMPT{ sh.box.centre().x, sh.box.y0 },
                      MMPT{ sh.box.centre().x, sh.box.y1 } } )
            if( end < 0 )
                grid.nearby( q, [&]( int i )
                           {
                               if( end >= 0 || !cond[i] || pinOf[i] >= 0 )
                                   return;

                               for( MMPT e : { pd.strokes[i].a, pd.strokes[i].b } )
                                   if( end < 0 && touch.distTo( e ) == 0 )
                                       end = i, at = e;
                           } );

        if( end < 0 )
            continue;

        int    best = -1;
        double bd = 1e9;

        for( int w = 0; w < (int) pd.words.size(); ++w )
        {
            const WORD& wd = pd.words[w];

            if( used[w] || wd.colour != sh.colour || !nameLike( wd.text ) || mostlyOdd( wd ) || wd.cjk )
                continue;

            // beside the flag or inside it, in line with the wire's end
            const MMPT     cw = wd.box.centre();
            const bool   vertical = std::abs( std::fmod( wd.angle, 180.0 ) - 90 ) < 1;
            const double across = vertical ? std::abs( cw.x - at.x ) : std::abs( cw.y - at.y );
            const double d = sh.box.distTo( wd.box );

            if( across < std::max( 0.6, wd.height * 0.7 ) && d < wd.height * 1.5 && d < bd )
                bd = d, best = w;
        }

        if( best >= 0 )
        {
            if( devEnv( "KICADD_PDF_DEBUG" ) )
                std::fprintf( stderr, "flag %s at %.1f,%.1f box %.1f,%.1f-%.1f,%.1f wire end %.1f,%.1f\n", pd.words[best].text.c_str(), pd.words[best].box.centre().x,
                              pd.words[best].box.centre().y, sh.box.x0, sh.box.y0, sh.box.x1, sh.box.y1, at.x, at.y );

            names[c.find( end )].push_back( { pd.words[best].text, "flag label", pd.words[best].box.centre() } );
            used[best] = 1;
        }
    }

    // symbols (groups without a reference): their words go to the conductors meeting them,
    // nearest first (stacked off-page arrows share one group)
    struct SYM_CAND
    {
        double d;
        int    w, k, e;
    };
    std::vector<SYM_CAND>                                symWords;
    std::map<int, std::vector<std::pair<MMPT, int>>> symEnds;

    for( int k = 0; k < (int) groups.size(); ++k )
    {
        GROUP& gr = groups[k];

        if( !gr.ref.empty() )
            continue;   // a part

        // numbered pins: a part whose reference is not drawn (a unit of a multi-unit part), whose
        // words are its pins' names, no net's
        int numbered = 0;

        for( int pk : gr.pins )
            numbered += !pins[pk].number.empty();

        if( numbered >= 2 )
            continue;

        // pins but no reference: stacked off-page arrows with stubs, or a part whose reference
        // was not found; only words inside it name its ends (a part's value is outside)
        const bool insideOnly = gr.pins.size() > 1;

        std::vector<std::pair<MMPT, int>> ends;   // (point, conductor root)

        for( int pk : gr.pins )
            ends.push_back( { pins[pk].outer, c.find( pins[pk].stroke ) } );

        for( const auto& [wi, pt] : gr.touching )
            ends.push_back( { pt, c.find( wi ) } );

        // pins of other parts ending on this symbol (OrCAD off-page arrows on a pin's end)
        for( const PIN& p : pins )
            if( p.group != k && gr.box.distTo( p.outer ) < TOUCH && groupAt( p.outer ) == k )
                ends.push_back( { p.outer, c.find( p.stroke ) } );

        if( ends.empty() )
            continue;


        std::vector<CAND> wc;
        const BOX         nearby = gr.box;

        for( int w = 0; w < (int) pd.words.size(); ++w )
        {
            const WORD& wd = pd.words[w];

            if( used[w] || !nameLike( wd.text ) || mostlyOdd( wd ) || wd.cjk || std::regex_match( wd.text, numRe() ) || std::regex_match( wd.text, refRe() ) || inPhrase( w ) )
                continue;

            // close to the symbol (a power symbol's name), or further but on the line of one of its
            // connections (OrCAD leaves about 2 glyph heights between an off-page arrow and its name)
            const double dd = nearby.distTo( wd.box );

            if( dd > std::max( 1.0, wd.height * 3.2 ) )
                continue;

            // a part's own word (its value, a pin's name): nearer that part than this symbol
            if( dd > 0 && std::any_of( groups.begin(), groups.end(), [&]( const GROUP& o )
                                       { return &o != &gr && !o.ref.empty() && o.box.distTo( wd.box ) < dd; } ) )
                continue;

            if( dd > std::max( 1.0, wd.height * 1.5 ) )
            {
                const MMPT c = wd.box.centre();
                bool     inLine = false;

                for( const auto& e : ends )
                {
                    const bool vertical = std::abs( std::fmod( wd.angle, 180.0 ) - 90 ) < 1;
                    inLine = inLine || ( vertical ? std::abs( c.x - e.first.x ) : std::abs( c.y - e.first.y ) ) < wd.height * 0.6;
                }

                if( !inLine )
                    continue;
            }

            if( insideOnly && nearby.distTo( wd.box.centre() ) > 0 )
                continue;

            // a one-end symbol's name lies past its body, away from where it connects (KiCad's GND
            // name under it, a rotated one's beside it): a word off that line is a neighbour's
            // (a connector's value beside the GND on its pins)
            double off = 0;

            if( ends.size() == 1 )
            {
                const MMPT   bc = gr.box.centre(), wc0 = wd.box.centre();
                const double vx = bc.x - ends[0].first.x, vy = bc.y - ends[0].first.y, vl = std::hypot( vx, vy );
                const double ux = wc0.x - bc.x, uy = wc0.y - bc.y, ul = std::hypot( ux, uy );

                if( vl > 0.3 && ul > 0.3 && ( ux * vx + uy * vy ) / vl < 0.5 * ul )
                    off = 3.0;
            }

            for( int e = 0; e < (int) ends.size(); ++e )
                wc.push_back( { wd.box.distTo( ends[e].first ) + off, w, e } );
        }

        for( const CAND& cd : wc )
            symWords.push_back( { cd.d, cd.w, k, cd.g } );

        symEnds[k] = ends;
    }

    // every symbol's words at once, nearest first: a word between two symbols names the nearer
    // (a GND drawn without its name next to a VCC's name)
    std::sort( symWords.begin(), symWords.end(), []( const SYM_CAND& x, const SYM_CAND& y ) { return x.d < y.d; } );
    std::map<int, std::set<int>> symDone;

    for( const SYM_CAND& cd : symWords )
    {
        if( used[cd.w] || symDone[cd.k].count( cd.e ) )
            continue;

        // one word per end; a symbol with one word names every end
        NAME nm{ pd.words[cd.w].text, "symbol", pd.words[cd.w].box.centre() };
        nm.sym = cd.k;
        names[symEnds[cd.k][cd.e].second].push_back( nm );
        used[cd.w] = 1;
        symDone[cd.k].insert( cd.e );
    }

    for( auto& [k, ends] : symEnds )
    {
        GROUP&               gr = groups[k];
        const std::set<int>& done = symDone[k];

        // no word: a symbol whose name is not drawn (KiCad hides GND's). The same shape elsewhere is
        // the same symbol: named by its shape, joined across the pages, shown as "GND?" / "SYMBOL?"
        // only a symbol with one connection (stacked off-page arrows touch each other, and one
        // name for all their wires would join them) and no word nearby it at all (a name drawn
        // but not matched must not be replaced by a guess)
        std::set<int> roots;

        for( auto& e : ends )
            roots.insert( e.second );

        bool wordNear = false;

        for( const WORD& wd : pd.words )
        {
            const double dw = gr.box.distTo( wd.box );

            if( wordNear || used[&wd - &pd.words[0]] || mostlyOdd( wd ) || std::regex_match( wd.text, numRe() )
                || wd.text.find( ':' ) != std::string::npos /* a footprint */ || dw >= std::max( 1.0, wd.height * 3.2 ) )
                continue;

            // a part's own word (a pin's name "A", "K"): nearer that part than this symbol
            bool partsWord = false;

            for( const GROUP& other : groups )
                partsWord = partsWord || ( &other != &gr && !other.ref.empty() && other.box.distTo( wd.box ) < dw );

            wordNear = !partsWord;
        }

        const bool shaped = roots.size() == 1 && gr.pins.size() <= 1 && gr.strokes.size() >= 2 && gr.strokes.size() <= 40
                            && gr.box.x1 - gr.box.x0 < 12 && gr.box.y1 - gr.box.y0 < 12
                            && std::max( gr.box.x1 - gr.box.x0, gr.box.y1 - gr.box.y0 ) >= 1.5;   // a mark (a label's arrow tip) is no symbol
        std::string sig;

        if( shaped )
        {
            const MMPT                 o = ends.front().first;
            std::vector<std::string> pieces;

            // the pieces relative to where the wire meets it, in the quarter turn that sorts first
            // (a ground drawn turned is the same ground; a mirror image is not taken for it)

            for( int turn = 0; turn < 4; ++turn )
            {
                std::vector<std::string> pieces;

                for( int si : gr.strokes )
                {
                    auto rot = [&]( MMPT p )
                    {
                        MMPT q{ p.x - o.x, p.y - o.y };

                        for( int r = 0; r < turn; ++r )
                            q = MMPT{ -q.y, q.x };

                        return MMPT{ std::round( q.x * 10 ) / 10 + 0.0, std::round( q.y * 10 ) / 10 + 0.0 };
                    };
                    MMPT pa = rot( pd.strokes[si].a ), pb = rot( pd.strokes[si].b );

                    if( pa.x > pb.x || ( pa.x == pb.x && pa.y > pb.y ) )
                        std::swap( pa, pb );

                    char b[64];
                    std::snprintf( b, sizeof b, "%.1f,%.1f,%.1f,%.1f", pa.x, pa.y, pb.x, pb.y );
                    pieces.push_back( b );
                }

                std::sort( pieces.begin(), pieces.end() );
                std::string one;

                for( const std::string& x : pieces )
                    one += x + ";";

                if( turn == 0 || one < sig )
                    sig = one;
            }

        }

        // a named one teaches its shape's name to the same shape drawn without it (KiCad hides
        // GND's name on some and shows it on others)
        if( shaped && !done.empty() )
            for( auto& [pt, root] : ends )
                for( NAME& nm : names[root] )
                    if( nm.sym == k )
                        nm.shape = std::string( 1, SHAPE_NAME ) + std::to_string( std::hash<std::string>{}( sig ) );

        if( done.empty() && !wordNear && shaped )
        {
            const MMPT o = ends.front().first;
            // hanging below the wire, widest at the top: a ground
            double topW = 0, botW = 0;
            const double mid = ( gr.box.y0 + gr.box.y1 ) / 2;

            for( int si : gr.strokes )
            {
                const STROKE& st = pd.strokes[si];

                if( std::abs( st.a.y - st.b.y ) < 0.02 )
                    ( st.a.y < mid ? topW : botW ) = std::max( st.a.y < mid ? topW : botW, st.len() );
            }

            const bool below = gr.box.centre().y > o.y + 0.3;
            const bool ground = gr.ground || ( below && topW > 0.8 && topW >= botW );

            if( devEnv( "KICADD_PDF_DEBUG" ) )
                std::fprintf( stderr, "unnamed p%d at %.1f,%.1f shape %s ground %d box %.1fx%.1f\n", aPage + 1, gr.box.centre().x, gr.box.centre().y,
                              std::to_string( std::hash<std::string>{}( sig ) ).substr( 0, 6 ).c_str(), ground, gr.box.x1 - gr.box.x0, gr.box.y1 - gr.box.y0 );

            for( auto& [pt, root] : ends )
                names[root].push_back( { std::string( 1, SHAPE_NAME ) + std::to_string( std::hash<std::string>{}( sig ) ), "unnamed symbol",
                                         gr.box.centre(), ground } );
        }

        if( done.size() == 1 && ends.size() > 1 && roots.size() == 1 )
        {
            const NAME nm = names[ends[*done.begin()].second].back();

            for( int e = 0; e < (int) ends.size(); ++e )
                if( !done.count( e ) )
                    names[ends[e].second].push_back( nm );
        }
    }

    // --- nets of this page
    std::map<int, int> netIndex;

    auto netFor = [&]( int root, MMPT where )
    {
        auto it = netIndex.find( root );

        if( it != netIndex.end() )
            return it->second;

        netIndex[root] = (int) out.nets.size();
        out.nets.push_back( NET_PART{ aPage, {}, {}, where } );
        return (int) out.nets.size() - 1;
    };

    for( auto& [root, nm] : names )
    {
        int n = netFor( root, pd.strokes[root].a );
        auto& v = out.nets[n].names;

        for( const NAME& x : nm )
            if( std::none_of( v.begin(), v.end(), [&]( const NAME& y ) { return y.text == x.text; } ) )
                v.push_back( x );
    }

    for( GROUP& gr : groups )
    {
        if( gr.ref.empty() )
            continue;

        // a unit of a multi-unit part ("U2A", "U1B"): the netlist's part is U2
        {
            static const std::regex unit( R"(^([A-Z]{1,4}[0-9]{1,4})[A-H]$)" );
            std::smatch             m;

            if( std::regex_match( gr.ref, m, unit ) )
                gr.ref = m[1];
        }

        out.parts[gr.ref] = gr.value;

        // drawn in faded colours: KiCad's DNP (its cross is in a colour of its own)
        if( !roles.dimmed.empty() )
        {
            int faded = 0;

            for( int si : gr.strokes )
                faded += roles.dimmed.count( pd.strokes[si].colour ) > 0;

            if( faded * 2 > (int) gr.strokes.size() )
                out.dnp.insert( gr.ref );
        }
        std::vector<int> mine = gr.pins;
        // hidden numbers: "~1", "~2" left / top first
        std::sort( mine.begin(), mine.end(), [&]( int x, int y )
                   { return std::abs( pins[x].outer.x - pins[y].outer.x ) > 0.1 ? pins[x].outer.x < pins[y].outer.x : pins[x].outer.y < pins[y].outer.y; } );
        int k = 0;

        for( int pk : mine )
        {
            PIN&        p = pins[pk];
            std::string num = p.number.empty() ? "~" + std::to_string( ++k ) : p.number;
            out.pins++;
            out.hidden += p.number.empty();

            if( !p.connected )
            {
                if( p.nc )
                    out.ncMarked++;
                else
                {
                    out.unconnected++;
                    out.openPins.push_back( gr.ref + "." + num + " " + at( aPage, p.outer ) );
                }

                out.partPins[gr.ref].push_back( { num, -1 } );
                continue;
            }

            const int n = netFor( p.net, p.outer );
            out.nets[n].pins.push_back( gr.ref + "." + num );
            out.partPins[gr.ref].push_back( { num, n } );
        }
    }

    if( const char* dbg = devEnv( "KICADD_PDF_DEBUG" ) )
    {
        for( const GROUP& gr : groups )
        {
            if( gr.pins.empty() && gr.touching.empty() )
                continue;

            std::fprintf( stderr, "group p%d box %.1f,%.1f-%.1f,%.1f pins %zu touching %zu ref '%s' ground %d strokes %zu:", aPage + 1, gr.box.x0, gr.box.y0,
                          gr.box.x1, gr.box.y1, gr.pins.size(), gr.touching.size(), gr.ref.c_str(), gr.ground, gr.strokes.size() );

            for( int pk : gr.pins )
                std::fprintf( stderr, " pin(%.1f,%.1f)->(%.1f,%.1f)#%s", pins[pk].inner.x, pins[pk].inner.y, pins[pk].outer.x, pins[pk].outer.y, pins[pk].number.c_str() );

            std::fprintf( stderr, "\n" );
        }
    }

    for( const GROUP& gr : groups )
        if( gr.ref.empty() && gr.pins.size() >= 2 && !gr.ground && gr.box.x1 - gr.box.x0 > 3 && gr.box.y1 - gr.box.y0 > 3 )
            out.bodiesWithoutRef.push_back( at( aPage, gr.box.centre() ) + " (" + std::to_string( gr.pins.size() ) + " pins)" );

    // wire ends meeting nothing: a broken connection, or one drawn a hair short
    for( int i = 0; i < N; ++i )
    {
        if( !isWire( i ) )
            continue;

        for( MMPT e : { pd.strokes[i].a, pd.strokes[i].b } )
        {
            const bool other = touches( e, [&]( int j ) { return j != i && ( cond[j] || graphic[j] ); } ) >= 0;

            if( !other && groupAt( e ) < 0 )
            {
                // a label's own stub (KiCad labels sit on a wire end): its name there, or a flag's
                // outline (global, hierarchical labels) on it; no broken connection
                const int root = c.find( i );
                bool      labelled = false;

                if( names.count( root ) )
                    for( const WORD& wd : pd.words )
                        if( !labelled && wd.box.grown( 1.5 ).distTo( e ) == 0 )
                            for( const NAME& nm : names[root] )
                                labelled = labelled || nm.text == wd.text;

                for( const SHAPE& sh : pd.shapes )
                    if( !labelled && sh.closed && !roles.wire.count( sh.colour ) && std::max( sh.box.x1 - sh.box.x0, sh.box.y1 - sh.box.y0 ) < 60
                        && sh.box.grown( TOUCH + sh.width / 2 ).distTo( e ) == 0 )
                        labelled = true;

                // a bus entry's end on its bus (drawn thicker, no wire colour)
                const bool onBus = touches( e, [&]( int j )
                                            { return j != i && !roles.wire.count( pd.strokes[j].colour ) && pd.shapes[pd.strokes[j].path].width > pd.shapes[pd.strokes[i].path].width * 1.5; } ) >= 0;

                // a stroke of the wire colour on it (a slanted bus entry is none of the conductors)
                const bool onEntry = touches( e, [&]( int j ) { return j != i && roles.wire.count( pd.strokes[j].colour ); } ) >= 0;

                // the free end of a stub that carries its own label (KiCad's ERC lets it be)
                if( names.count( root ) )
                    for( const NAME& nm : names[root] )
                        labelled = labelled || ( nm.how == "label" && distSeg( nm.where, pd.strokes[i].a, pd.strokes[i].b ) < 2.5 );

                if( labelled || onBus || onEntry || ncCross( e ) )
                    continue;

                std::string why = at( aPage, e );

                if( names.count( root ) )
                    why += " (on " + names[root].front().text + ")";

                out.dangling.push_back( why );
            }
        }
    }

    // words that look like net names but went nowhere
    for( int w = 0; w < (int) pd.words.size(); ++w )
    {
        const WORD& wd = pd.words[w];

        if( used[w] || wd.odd || wd.cjk || wd.text.size() < 2 || !colourOk( roles.label, wd.colour ) )
            continue;

        if( std::regex_match( wd.text, refRe() ) || std::regex_match( wd.text, numRe() ) || !nameLike( wd.text ) )
            continue;

        // close to a wire or a pin's end at least (far ones are notes, titles)
        bool nearWire = false;
        grid.nearby( wd.box.centre(), [&]( int i ) { nearWire = nearWire || ( cond[i] && distSeg( wd.box.centre(), pd.strokes[i].a, pd.strokes[i].b ) < 3 ); } );

        if( nearWire )
            out.unresolved.push_back( "'" + wd.text + "' " + at( aPage, wd.box.centre() ) + " " + hexColour( wd.colour ) );
    }

    return out;
}


struct NET
{
    std::set<std::string>    names;
    std::vector<NAME>        why;
    std::set<std::string>    pins;
    std::set<int>            pages;
    MMPT                       where;
    int                      page = 0;
};


TOOL_RESULT pdfNets( const json& a )
{
    std::lock_guard<std::mutex> lock( g_lock );

    if( std::string why = useDoc( a.value( "path", std::string() ) ); !why.empty() )
        return { why, true };

    std::vector<int> pages;

    if( std::string why = pagesArg( a, pages ); !why.empty() )
        return { why, true };

    std::vector<std::shared_ptr<PAGE_DATA>> all;

    for( int i = 0; i < g_doc->pages; ++i )
        all.push_back( pageData( i ) );

    ROLES roles;

    if( std::string why = rolesArg( a, all, roles ); !why.empty() )
        return { why, true };

    if( roles.wire.empty() )
        return { "no wires found (" + roles.why + "): a scan, or a drawing without straight strokes; pdf_render to look", true };

    const int  limit = a.value( "limit", 40 );
    const std::string show = a.value( "show", std::string( "summary" ) );

    // pages → nets, joined by name across pages (a flat netlist)
    std::vector<PAGE_NETS> per;

    // reference-like texts drawn more than once in the document
    {
        std::map<std::string, int> seen;

        for( const auto& pd : all )
            for( const WORD& w : pd->words )
                if( std::regex_match( w.text, refRe() ) || std::regex_match( w.text, refWideRe() ) )
                    seen[w.text]++;

        for( auto& [t, n] : seen )
            if( n > 1 )
                roles.repeated.insert( t );
    }

    for( int pi : pages )
        per.push_back( netsOfPage( pi, *all[pi], roles ) );

    // unnamed symbols: the commonest ground-like shape is "GND?", others "GND?2", ...; the rest
    // "SYMBOL?1", ... (a guess: their names are not drawn)
    {
        std::map<std::string, std::pair<int, bool>> shapes;   // hash → (count, ground)

        for( const PAGE_NETS& p : per )
            for( const NET_PART& np : p.nets )
                for( const NAME& nm : np.names )
                    if( !nm.text.empty() && nm.text[0] == SHAPE_NAME )
                    {
                        shapes[nm.text].first++;
                        shapes[nm.text].second = nm.ground;
                    }

        std::vector<std::pair<std::string, std::pair<int, bool>>> order( shapes.begin(), shapes.end() );
        std::sort( order.begin(), order.end(), []( auto& x, auto& y ) { return x.second.first > y.second.first; } );
        std::map<std::string, std::string> rename;
        int                                grounds = 0, others = 0;

        // the name the same shape carries where it is drawn: one name, or one that 4 in 5 of
        // them carry (a shape shared evenly by two names, a plain arrow, teaches nothing)
        std::map<std::string, std::map<std::string, int>> taught;

        for( const PAGE_NETS& p : per )
            for( const NET_PART& np : p.nets )
                for( const NAME& nm : np.names )
                    if( !nm.shape.empty() )
                        taught[nm.shape][nm.text]++;

        if( devEnv( "KICADD_PDF_DEBUG" ) )
        {
            for( auto& [h, cg] : order )
                std::fprintf( stderr, "unnamed shape %s x%d ground %d\n", h.substr( 1, 6 ).c_str(), cg.first, cg.second );

            for( auto& [h, ns] : taught )
                for( auto& [n, c] : ns )
                    std::fprintf( stderr, "taught shape %s = %s x%d\n", h.substr( 1, 6 ).c_str(), n.c_str(), c );
        }

        for( auto& [h, cg] : order )
        {
            std::string best;
            int         top = 0, all = 0;

            if( auto it = taught.find( h ); it != taught.end() )
                for( auto& [n, c] : it->second )
                {
                    all += c;

                    if( c > top )
                        top = c, best = n;
                }

            if( top > 0 && top * 5 >= all * 4 )
                rename[h] = best;
            else
                rename[h] = cg.second ? ( ++grounds == 1 ? std::string( "GND?" ) : "GND?" + std::to_string( grounds ) )
                                      : "SYMBOL?" + std::to_string( ++others );
        }

        for( PAGE_NETS& p : per )
            for( NET_PART& np : p.nets )
                for( NAME& nm : np.names )
                    if( !nm.text.empty() && nm.text[0] == SHAPE_NAME )
                    {
                        if( rename[nm.text].find( '?' ) == std::string::npos )
                            nm.how = "unnamed symbol, the shape of " + rename[nm.text] + " elsewhere";

                        nm.text = rename[nm.text];
                    }
    }

    std::vector<NET>  nets;
    std::map<std::string, int> byName;
    std::map<std::pair<int, int>, int> pieceNet;   // (page slot, piece) → net

    DSU join( 1 );
    std::vector<std::pair<int, int>> pieces;

    for( int s = 0; s < (int) per.size(); ++s )
        for( int n = 0; n < (int) per[s].nets.size(); ++n )
            pieces.push_back( { s, n } );

    join = DSU( pieces.size() );

    // joined by name, pieces with one name first; never a ground with a supply (a name read onto
    // the wrong wire would join whole power nets): such a piece joins one side,
    // and its other name shows as a net with two names
    std::vector<int> joinOrder( pieces.size() );
    std::iota( joinOrder.begin(), joinOrder.end(), 0 );
    std::stable_sort( joinOrder.begin(), joinOrder.end(), [&]( int x, int y )
                      { return per[pieces[x].first].nets[pieces[x].second].names.size() < per[pieces[y].first].nets[pieces[y].second].names.size(); } );

    std::map<int, std::set<std::string>> supplies;   // root → its supply names ("" = a ground)

    auto powerOf = []( const std::string& n ) -> std::optional<std::string>
    {
        static const std::regex ground( R"(^(.*[^A-Z])?(GND|VSS|GROUND)([^A-Z].*)?$|^0V$)", std::regex::icase );
        static const std::regex supply( R"(^([+-][0-9.]+V.*|[+-]?V(CC|DD|EE|BAT|BUS|SYS|IN)[A-Z0-9_.]*|\+[A-Z0-9_.]+|[0-9]+V[0-9]+.*)$)", std::regex::icase );
        std::string t = n;

        while( !t.empty() && t.back() == '?' )
            t.pop_back();

        if( std::regex_match( t, ground ) )
            return std::string();

        if( std::regex_match( t, supply ) )
            return t;

        return std::nullopt;
    };

    auto clash = [&]( const std::set<std::string>& a, const std::set<std::string>& b )
    {
        // a ground ("") with a supply; two supplies on one wire are one net in KiCad (VCC = +5V)
        auto ground = []( const std::set<std::string>& s ) { return s.count( "" ) > 0; };
        auto supply = []( const std::set<std::string>& s ) { return s.size() > ( s.count( "" ) ? 1u : 0u ); };
        return ( ground( a ) && supply( b ) ) || ( supply( a ) && ground( b ) );
    };

    for( int k : joinOrder )
    {
        for( const NAME& nm : per[pieces[k].first].nets[pieces[k].second].names )
        {
            const int rk = join.find( k );

            if( auto pw = powerOf( nm.text ) )
            {
                std::set<std::string> mine = { *pw };

                if( clash( supplies[rk], mine ) )
                    continue;   // this piece is already another power net's: not this name's too

                supplies[rk].insert( *pw );
            }

            auto it = byName.find( nm.text );

            if( it == byName.end() )
            {
                byName[nm.text] = k;
                continue;
            }

            const int ro = join.find( it->second );

            if( ro == rk || clash( supplies[rk], supplies[ro] ) )
                continue;

            join.join( k, it->second );
            const int r = join.find( k );
            std::set<std::string> both = supplies[rk];
            both.insert( supplies[ro].begin(), supplies[ro].end() );
            supplies[r] = both;
        }
    }

    std::map<int, int> rootNet;

    for( int k = 0; k < (int) pieces.size(); ++k )
    {
        const NET_PART& np = per[pieces[k].first].nets[pieces[k].second];
        const int       r = join.find( k );

        if( !rootNet.count( r ) )
        {
            rootNet[r] = (int) nets.size();
            nets.emplace_back();
            nets.back().where = np.where;
            nets.back().page = np.page;
        }

        NET& n = nets[rootNet[r]];

        for( const NAME& nm : np.names )
        {
            if( n.names.insert( nm.text ).second )
                n.why.push_back( nm );
        }

        n.pins.insert( np.pins.begin(), np.pins.end() );
        n.pages.insert( np.page );
        pieceNet[pieces[k]] = rootNet[r];
    }

    // --- counts
    int parts = 0, dnpCount = 0, pinCount = 0, hidden = 0, open = 0, ncMarked = 0;
    std::vector<std::string> unresolved, dangling, noRef, openPins;

    for( const PAGE_NETS& p : per )
    {
        parts += (int) p.parts.size();
        dnpCount += (int) p.dnp.size();
        pinCount += p.pins;
        hidden += p.hidden;
        open += p.unconnected;
        ncMarked += p.ncMarked;
        unresolved.insert( unresolved.end(), p.unresolved.begin(), p.unresolved.end() );
        dangling.insert( dangling.end(), p.dangling.begin(), p.dangling.end() );
        noRef.insert( noRef.end(), p.bodiesWithoutRef.begin(), p.bodiesWithoutRef.end() );
        openPins.insert( openPins.end(), p.openPins.begin(), p.openPins.end() );
    }

    int named = 0, unnamedWithPins = 0, singlePin = 0, conflicts = 0;
    std::vector<std::string> alone;   ///< pins whose net has no other pin and no name

    for( const NET& n : nets )
    {
        if( !n.names.empty() )
        {
            ++named;
            singlePin += n.pins.size() == 1;
            conflicts += n.names.size() > 1;
        }
        else if( !n.pins.empty() )
        {
            ++unnamedWithPins;

            // one pin on a wire that reaches no other pin and no name: as unconnected as a pin on
            // nothing (a wire drawn a hair short of its part, a missed power symbol)
            if( n.pins.size() == 1 )
                alone.push_back( *n.pins.begin() + " " + at( n.page, n.where ) );
        }
    }

    std::string t = docName() + ( pages.size() == 1 ? " page " + std::to_string( pages[0] + 1 ) : " pages 1-" + std::to_string( g_doc->pages ) ) + ": "
                    + std::to_string( parts ) + " parts" + ( dnpCount ? " (" + std::to_string( dnpCount ) + " DNP: faded)" : "" ) + ", "
                    + std::to_string( pinCount ) + " pins"
                    + ( hidden ? " (" + std::to_string( hidden ) + " numbers hidden: ~1 ~2 left/top first)" : "" ) + ", "
                    + std::to_string( named ) + " named nets, " + std::to_string( unnamedWithPins ) + " unnamed\n";
    auto unfaded = [&]( const std::set<uint32_t>& c )
    {
        std::set<uint32_t> o;

        for( uint32_t x : c )
            if( !roles.dimmed.count( x ) )
                o.insert( x );

        return colourList( o );
    };

    t += "roles (" + std::string( roles.guessed ? "guessed" : "given" ) + "): wire " + colourList( roles.wire ) + ", pin " + unfaded( roles.pin )
         + ", body " + unfaded( roles.body ) + ( roles.label.empty() ? "" : ", label " + colourList( roles.label ) )
         + ( roles.part.empty() ? "" : ", part " + colourList( roles.part ) ) + ( roles.dimmed.empty() ? "" : " (+ their DNP fades)" ) + "\n";

    // a colour given that nothing is drawn in: a typo, or another page's colours
    if( !roles.guessed )
    {
        std::set<uint32_t> strokeColours, wordColours;

        for( int pi : pages )
        {
            const std::shared_ptr<PAGE_DATA> pd = pageData( pi );

            for( const SHAPE& sh : pd->shapes )
                strokeColours.insert( sh.colour );

            for( const WORD& w : pd->words )
                wordColours.insert( w.colour );
        }

        std::string missing;

        for( const auto* set : { &roles.wire, &roles.pin, &roles.body } )
            for( uint32_t c : *set )
                if( !strokeColours.count( c ) )
                    missing += " " + hexColour( c );

        for( const auto* set : { &roles.label, &roles.part } )
            for( uint32_t c : *set )
                if( !wordColours.count( c ) )
                    missing += " " + hexColour( c );

        if( !missing.empty() )
            t += "warning: nothing on these pages is drawn in" + missing + " (pdf_open lists the colours)\n";
    }

    t += "to check: " + std::to_string( conflicts ) + " net(s) with two names, " + std::to_string( singlePin ) + " named net(s) on one pin, "
         + std::to_string( open ) + " pin(s) on nothing" + ( ncMarked ? " (+" + std::to_string( ncMarked ) + " marked no-connect)" : "" ) + ", "
         + std::to_string( alone.size() ) + " pin(s) alone on a wire, " + std::to_string( dangling.size() ) + " wire end(s) on nothing, " + std::to_string( unresolved.size() ) + " name-like text(s) on no net, "
         + std::to_string( noRef.size() ) + " bod(ies) without a reference\n";

    if( pages.size() > 1 || g_doc->pages > 1 )
        t += "note: the same name on different pages is one net (a flat design; local labels of a hierarchical one would join wrongly)\n";

    auto netLine = [&]( const NET& n, bool aWhy )
    {
        std::string l = n.names.empty() ? "(unnamed " + at( n.page, n.where ) + ")" : "";

        for( const std::string& nm : n.names )
            l += ( l.empty() ? "" : " = " ) + nm;

        l += " (" + std::to_string( n.pins.size() ) + "):";
        int k = 0;

        for( const std::string& p : n.pins )
        {
            if( ++k > 24 )
            {
                l += " +" + std::to_string( n.pins.size() - 24 );
                break;
            }

            l += " " + p;
        }

        if( aWhy )
        {
            l += "  [";

            for( size_t i = 0; i < n.why.size() && i < 4; ++i )
                l += ( i ? "; " : "" ) + n.why[i].text + ": " + n.why[i].how + " at " + f1( n.why[i].where.x ) + ", " + f1( n.why[i].where.y );

            l += "]";
        }

        return l + "\n";
    };

    auto list = [&]( const std::vector<std::string>& v, const std::string& title )
    {
        if( v.empty() )
            return std::string();

        std::string s = title + ":\n";

        for( size_t i = 0; i < v.size() && (int) i < limit; ++i )
            s += "  " + v[i] + "\n";

        if( (int) v.size() > limit )
            s += "  ... " + std::to_string( v.size() - limit ) + " more (limit)\n";

        return s;
    };

    // --- what to list
    std::vector<std::string> netGlobs, partGlobs;

    if( a.contains( "nets" ) )
        for( const json& g : a["nets"] )
            netGlobs.push_back( g.get<std::string>() );

    if( a.contains( "parts" ) )
        for( const json& g : a["parts"] )
            partGlobs.push_back( g.get<std::string>() );

    const bool why = a.value( "why", false );

    if( !partGlobs.empty() )
    {
        int shown = 0;

        for( const PAGE_NETS& p : per )
        {
            for( const auto& [ref, value] : p.parts )
            {
                if( std::none_of( partGlobs.begin(), partGlobs.end(), [&]( const std::string& g ) { return names::WildMatch( g, ref ); } ) )
                    continue;

                if( ++shown > limit )
                    break;

                std::string l = ref + ( value.empty() ? "" : " " + value ) + ( p.dnp.count( ref ) ? " DNP" : "" ) + " (p"
                                + std::to_string( p.page + 1 ) + "):";

                for( const auto& [num, n] : p.partPins.at( ref ) )
                {
                    std::string net = "on nothing";

                    if( n >= 0 )
                    {
                        const NET& nn = nets[pieceNet.at( { int( &p - &per[0] ), n } )];
                        net = nn.names.empty() ? "(unnamed, " + std::to_string( nn.pins.size() ) + " pins)" : *nn.names.begin();

                        if( nn.names.empty() && nn.pins.size() <= 4 )
                        {
                            net = "(";

                            for( const std::string& o : nn.pins )
                                if( o.rfind( ref + ".", 0 ) != 0 )
                                    net += ( net.size() > 1 ? " " : "" ) + o;

                            net += ")";
                        }
                    }

                    l += " " + num + "=" + net;
                }

                t += l + "\n";
            }
        }

        if( !shown )
            t += "parts: none matches (references found: " + std::to_string( parts ) + "; pdf_find to look for one)\n";

        return { t };
    }

    if( !netGlobs.empty() )
    {
        int shown = 0;

        for( const NET& n : nets )
        {
            bool hit = std::any_of( n.names.begin(), n.names.end(), [&]( const std::string& nm )
                                    { return std::any_of( netGlobs.begin(), netGlobs.end(), [&]( const std::string& g ) { return names::GlobMatch( g, nm ); } ); } );

            if( hit && ++shown <= limit )
                t += netLine( n, true );
        }

        if( !shown )
            t += "nets: none matches\n";

        return { t };
    }

    std::vector<const NET*> order;

    for( const NET& n : nets )
        order.push_back( &n );

    std::stable_sort( order.begin(), order.end(), []( const NET* x, const NET* y ) { return x->pins.size() > y->pins.size(); } );

    if( show == "summary" || show == "nets" )
    {
        int shown = 0;
        int cap = show == "summary" ? std::min( limit, 15 ) : limit;

        for( const NET* n : order )
            if( !n->names.empty() && !n->pins.empty() && ++shown <= cap )
                t += netLine( *n, why );

        if( shown > cap )
            t += "... " + std::to_string( shown - cap ) + " more named nets (show \"nets\", limit; nets [globs])\n";
    }

    if( show == "netlist" )
    {
        // every net with a pin, all its pins: name<TAB>pins (unnamed: "?p1@x,y")
        const int cap = a.contains( "limit" ) ? limit : 1 << 30;
        int       k = 0;

        for( const NET* n : order )
        {
            if( n->pins.empty() || ++k > cap )
                continue;

            std::string l = n->names.empty() ? "?" + at( n->page, n->where ) : "";

            for( const std::string& nm : n->names )
                l += ( l.empty() ? "" : "=" ) + nm;

            l += "\t";

            for( const std::string& p : n->pins )
                l += p + " ";

            t += l + "\n";
        }

        return { t };
    }

    if( show == "unnamed" )
    {
        int shown = 0;

        for( const NET* n : order )
            if( n->names.empty() && !n->pins.empty() && ++shown <= limit )
                t += netLine( *n, false );
    }

    if( show == "summary" || show == "issues" )
    {
        std::string issues;
        int         k = 0;

        for( const NET* n : order )
            if( n->names.size() > 1 && k++ < limit )
                issues += "  " + netLine( *n, true );

        if( !issues.empty() )
            t += "two names on one net (a real short, a power port and a label, or a misread):\n" + issues;

        issues.clear();
        k = 0;

        for( const NET* n : order )
            if( n->names.size() == 1 && n->pins.size() == 1 && k++ < limit )
                issues += "  " + netLine( *n, true );

        if( !issues.empty() && show == "issues" )
            t += "named nets on one pin (a typo in a label, an off-page with no partner, or a test point):\n" + issues;

        if( show == "issues" )
        {
            t += list( openPins, "pins on nothing, no no-connect mark" );
            t += list( alone, "pins alone on a wire (no other pin, no name)" );
            t += list( dangling, "wire ends on nothing" );
            t += list( unresolved, "name-like texts nearby a wire, on no net (pdf_render around them)" );
            t += list( noRef, "bodies with pins but no reference" );
        }
        else if( !openPins.empty() || !alone.empty() || !dangling.empty() || !unresolved.empty() )
        {
            t += "(show \"issues\" lists the pins on nothing or alone, wire ends, texts on no net)\n";
        }
    }

    return { t };
}


std::vector<params::PARAM> pathParam()
{
    return { params::String( "path", "default: the last opened" ) };
}

} // namespace


void AddPdfTools( std::vector<TOOL>& aTools )
{
    using namespace params;

    auto with = []( std::vector<PARAM> v )
    {
        std::vector<PARAM> p = pathParam();
        p.insert( p.end(), v.begin(), v.end() );
        return p;
    };

    aTools.push_back( { "pdf_open",
            "Open a schematic PDF (exported from any EDA tool; no design files needed) and describe it: pages, size, "
            "the program that made it, whether it has a text layer (a scan has none: only pdf_render works, there is "
            "no OCR), text that decodes badly (CJK fonts with a wrong ToUnicode map), and the colours with what they "
            "draw (straight / slanted / closed / curved strokes, words with examples) plus a guess of which colour is "
            "wires, pins and bodies, the roles pdf_nets uses. Works with no project open. The other pdf_* tools use "
            "the last PDF opened unless given path.",
            json::object(), pdfOpen, "", with( { Boolean( "detail", "every colour (default: the 10 commonest)" ) } ) } );

    aTools.push_back( { "pdf_render",
            "A PDF page, or part of one, as a picture: region [x0, y0, x1, y1] (mm from the page's top-left, as "
            "pdf_find / pdf_nets give them) or around a text (\"U3\": the first one; no page given: on the first page it is on) or a point [x, y] "
            "with size [w, h] mm (default 60 x 40). dpi default 110 for the whole page, 300 for a region (at most "
            "2400 px a side). Look before trusting a guess: a label between two wires, an off-page name, a ground "
            "symbol without a name.",
            json::object(), pdfRender, "",
            with( { Integer( "page", "default 1 / around's" ).Range( 1 ),
                    Array( "region", Number( "" ), "[x0, y0, x1, y1] mm" ),
                    Any( "around", { "string", "array" }, "a text, or [x, y] mm" ),
                    Any( "size", { "number", "array" }, "[w, h] mm (default [60, 40])" ),
                    Number( "dpi" ).Range( 20, 1200 ) } ) } );

    aTools.push_back( { "pdf_find",
            "Find text on a PDF's pages: references, net names, values, part numbers. A substring blind to case "
            "unless exact; * ? as globs; /re/ a regular expression (ECMAScript, case ignored too: /^fig/ finds Fig; "
            "a leading (?i) is allowed and does nothing). Each hit: the word, its page and centre (mm from "
            "the top-left), colour and height. Then pdf_render around it to see it.",
            json::object(), pdfFind, "",
            with( { String( "text" ).Required(), Integer( "page", "default: all" ).Range( 1 ),
                    Boolean( "exact", "the whole word" ), Integer( "limit" ).Range( 1, 500 ).Default( 30 ).Advanced() } ) } );

    aTools.push_back( { "pdf_nets",
            "The connectivity read from a schematic PDF's drawing: parts (reference, value), their pins and the nets, "
            "named by labels on wires, label flags and power / off-page / port symbols, joined by name across "
            "pages (right for a flat design; a hierarchical one's local labels of one name join wrongly). A "
            "reconstruction, not the design: it reports what it could not place so you can look (pdf_render) "
            "rather than trust it. Default: counts, the colour roles used, what to check (nets with two names, "
            "named nets on one pin, pins on nothing, pins alone on a wire, wire ends on nothing, name-like texts "
            "on no net) and the largest nets. A DNP part (KiCad draws it faded) is read and marked DNP. parts [\"U3\", \"R1*\"]: each pin and its net. nets [globs]: those nets with where each "
            "name came from. show \"nets\" / \"unnamed\" / \"issues\", or \"netlist\" (every net: name, tab, pins; "
            "to compare with a netlist). Pin numbers that are not drawn (two-pin parts) are ~1 ~2, left/top first. "
            "An unnamed symbol is GND? or SYMBOL?n (one shape, one name). A glyph the font does not decode shows as "
            "\uFFFD (KiCad's PDFs: often a \"-\"). Wrong colours (pdf_open shows them)? roles {wire, pin, body, "
            "label, part}: a colour \"#RRGGBB\" or a list each.",
            json::object(), pdfNets, "",
            with( { Integer( "page", "default: all" ).Range( 1 ),
                    Strings( "nets", "globs" ),
                    Strings( "parts", "references or globs" ),
                    Enum( "show", { "summary", "nets", "unnamed", "issues", "netlist" } ).Default( "summary" ),
                    Boolean( "why", "where names came from" ),
                    Object( "roles", { Any( "wire", { "string", "array" } ), Any( "pin", { "string", "array" } ), Any( "body", { "string", "array" } ),
                                       Any( "label", { "string", "array" } ), Any( "part", { "string", "array" } ) },
                            "{wire: \"#800040\", pin, body, label, part}" )
                            .Flat(),
                    Integer( "limit" ).Range( 1, 1000 ).Default( 40 ).Advanced() } ) } );
}

} // namespace kicadd::mcp
