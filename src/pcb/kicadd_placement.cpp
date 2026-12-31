/*
 * KiCadD: placements kept under a name and measured. See kicadd_placement.h.
 *
 * This file is part of KiCadD and is licensed GPL-3.0-or-later, like KiCad.
 */

#include "kicadd_placement.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <memory>
#include <regex>
#include <set>

#include <board.h>
#include <footprint.h>
#include <geometry/shape_poly_set.h>
#include <layer_ids.h>
#include <netinfo.h>
#include <pad.h>
#include <zone.h>

namespace kicadd::placement
{

namespace
{

constexpr size_t MAX_TREE = 40;     ///< pads of a net whose connections are still told apart by eye

struct EDGE
{
    VECTOR2I a, b;
};

bool crosses( const EDGE& a, const EDGE& b )
{
    auto side = []( const VECTOR2I& o, const VECTOR2I& d, const VECTOR2I& q )
    {
        const int64_t c = (int64_t) ( d.x - o.x ) * ( q.y - o.y ) - (int64_t) ( d.y - o.y ) * ( q.x - o.x );
        return c > 0 ? 1 : c < 0 ? -1 : 0;
    };

    return side( a.a, a.b, b.a ) * side( a.a, a.b, b.b ) < 0 && side( b.a, b.b, a.a ) * side( b.a, b.b, a.b ) < 0;
}

/// The shortest tree over a net's pads
void tree( const std::vector<VECTOR2I>& aPads, std::vector<EDGE>& aOut )
{
    const size_t        n = aPads.size();
    std::vector<double> dist( n, std::numeric_limits<double>::max() );
    std::vector<size_t> from( n, 0 );
    std::vector<char>   in( n, 0 );
    size_t              last = 0;
    in[0] = 1;

    for( size_t step = 1; step < n; ++step )
    {
        size_t next = n;

        for( size_t k = 0; k < n; ++k )
        {
            if( in[k] )
                continue;

            if( const double d = ( aPads[k] - aPads[last] ).SquaredEuclideanNorm(); d < dist[k] )
            {
                dist[k] = d;
                from[k] = last;
            }

            if( next == n || dist[k] < dist[next] )
                next = k;
        }

        in[next] = 1;
        aOut.push_back( { aPads[from[next]], aPads[next] } );
        last = next;
    }
}

} // namespace


bool POSE::At( const FOOTPRINT& aFp ) const
{
    return aFp.GetPosition() == pos && aFp.GetOrientation() == orient && aFp.IsFlipped() == back;
}


POSES Take( const BOARD& aBoard )
{
    POSES out;

    for( const FOOTPRINT* fp : aBoard.Footprints() )
        out[fp->m_Uuid] = { fp->GetPosition(), fp->GetOrientation(), fp->IsFlipped(), fp->GetReference().ToStdString( wxConvUTF8 ) };

    return out;
}


void Put( FOOTPRINT& aFp, const POSE& aPose )
{
    if( aFp.IsFlipped() != aPose.back )
        aFp.Flip( aFp.GetPosition(), FLIP_DIRECTION::LEFT_RIGHT );

    aFp.SetOrientation( aPose.orient );
    aFp.SetPosition( aPose.pos );
}


NUMBERS Measure( const BOARD& aBoard, const POSES* aPoses )
{
    NUMBERS        out;
    SHAPE_POLY_SET outline;
    const bool     closed = const_cast<BOARD&>( aBoard ).GetBoardPolygonOutlines( outline, false ) && outline.OutlineCount() > 0;

    std::vector<std::unique_ptr<FOOTPRINT>> copies;
    std::map<int, std::vector<VECTOR2I>>    nets;

    struct BODY
    {
        std::string    ref;
        SHAPE_POLY_SET shape;
        bool           back;
    };

    std::vector<BODY> bodies;

    for( FOOTPRINT* fp : aBoard.Footprints() )
    {
        const auto it = aPoses ? aPoses->find( fp->m_Uuid ) : POSES::const_iterator();

        if( aPoses && it != aPoses->end() && !it->second.At( *fp ) )
        {
            copies.emplace_back( static_cast<FOOTPRINT*>( fp->Clone() ) );
            fp = copies.back().get();
            Put( *fp, it->second );
            fp->BuildCourtyardCaches();
        }

        bool on = fp->Pads().empty() || !closed;

        for( const PAD* pad : fp->Pads() )
        {
            on = on || outline.Contains( pad->GetPosition() );

            if( pad->GetNetCode() > 0 )
                nets[pad->GetNetCode()].push_back( pad->GetPosition() );
        }

        ( on ? out.parts : out.off )++;

        for( PCB_LAYER_ID layer : { F_CrtYd, B_CrtYd } )
        {
            const SHAPE_POLY_SET& yard = fp->GetCourtyard( layer );

            if( yard.OutlineCount() > 0 )
                bodies.push_back( { fp->GetReference().ToStdString( wxConvUTF8 ), yard, layer == B_CrtYd } );
        }
    }

    std::set<int> poured;

    for( const ZONE* z : aBoard.Zones() )
    {
        if( !z->GetIsRuleArea() && !z->IsTeardropArea() )
            poured.insert( z->GetNetCode() );
    }

    static const std::regex ground( R"(^(.*/)?([ADPS]?GND.*|.*[_-]GND|VSS.*|EARTH|0V)$)", std::regex::icase );
    std::vector<std::pair<int, EDGE>> edges;

    for( const auto& [net, pads] : nets )
    {
        if( pads.size() < 2 )
            continue;

        BOX2I box( pads[0], VECTOR2I( 0, 0 ) );

        for( const VECTOR2I& p : pads )
            box.Merge( p );

        out.wire += ( (double) box.GetWidth() + box.GetHeight() ) / 1e6;

        const NETINFO_ITEM* info = aBoard.FindNet( net );

        if( pads.size() > MAX_TREE || poured.count( net )
            || ( info && std::regex_match( info->GetNetname().ToStdString( wxConvUTF8 ), ground ) ) )
            continue;

        std::vector<EDGE> one;
        tree( pads, one );

        for( const EDGE& e : one )
            edges.emplace_back( net, e );
    }

    for( size_t i = 0; i < edges.size(); ++i )
    {
        for( size_t j = i + 1; j < edges.size(); ++j )
            out.crossings += edges[i].first != edges[j].first && crosses( edges[i].second, edges[j].second );
    }

    for( size_t i = 0; i < bodies.size(); ++i )
    {
        const BOX2I box = bodies[i].shape.BBox();

        for( size_t j = i + 1; j < bodies.size(); ++j )
        {
            if( bodies[i].back != bodies[j].back || bodies[i].ref == bodies[j].ref || !box.Intersects( bodies[j].shape.BBox() ) )
                continue;

            SHAPE_POLY_SET both;
            both.BooleanIntersection( bodies[i].shape, bodies[j].shape );

            if( both.Area() < 1e9 )     // (0.001 mm2: they touch)
                continue;

            if( out.overlaps++ < 6 )
                out.overlapping.push_back( bodies[i].ref + " x " + bodies[j].ref );
        }
    }

    return out;
}

} // namespace kicadd::placement
