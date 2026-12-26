/*
 * KiCadD: slots in the planes made by holes in a row. See kicadd_slots.h.
 *
 * This file is part of KiCadD and is licensed GPL-3.0-or-later, like KiCad.
 */

#include "pcb/kicadd_slots.h"
#include "pcb/kicadd_netnames.h"

#include <board.h>
#include <footprint.h>
#include <netinfo.h>
#include <pad.h>
#include <pcb_track.h>
#include <zone.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <numeric>
#include <set>
#include <string>

namespace kicadd
{

using namespace kicadd::board;
using fills::LAYER_FILLS;

namespace
{

constexpr double LISTED = 2e6;    // nm: shorter slots are not counted (two vias side by side)
constexpr double REACH = 5e6;     // how far the plane's copper may be on either side
constexpr double SLIVER = 0.3e6;  // between two clearance holes that nearly touch: too thin to be filled

std::string str( const wxString& s )
{
    return s.ToStdString( wxConvUTF8 );
}

std::string mm( double aNm, int aDigits = 2 )
{
    char buf[32];
    std::snprintf( buf, sizeof( buf ), "%.*f", aDigits, aNm / 1e6 );
    std::string s( buf );

    if( s.find( '.' ) != std::string::npos )
    {
        while( s.back() == '0' )
            s.pop_back();

        if( s.back() == '.' )
            s.pop_back();
    }

    return s;
}

std::string at( const VECTOR2I& p )
{
    return "(" + mm( p.x ) + ", " + mm( p.y ) + ")";
}

struct HOLE
{
    VECTOR2I pos;
    int      net;
    bool     via;
    LSET     layers;
    double   radius;      // of its copper (the hole's, without any)
    double   clearance;   // its own, net class and all
};

struct LINK
{
    int    a, b;      // holes
    double ca, cb;    // the radius each keeps clear of the plane
};

struct SLOT
{
    int                net = 0;        // the plane's
    std::vector<int>   layers;
    std::vector<int>   holes;          // sorted
    std::vector<LINK>  links;
    VECTOR2I           from, to;       // the two holes farthest apart
    double             length = 0, width = 0;
    std::string        bga;
    std::set<int>      crossing;       // signal nets
    std::set<int>      crossingLayers;
};

struct BGA
{
    std::string ref;
    BOX2I       box;
};

} // namespace


void CheckPlaneSlots( const BOARD& aBoard, const BoardAudit& aReq, const std::map<int, LAYER_FILLS>& aFills,
                      const std::map<int, std::vector<int>>& aPlanes, BoardAuditResponse& aOut )
{
    // the plane layers, each with the signal layers it is the reference of
    std::map<int, std::vector<int>> under;

    for( const auto& [layer, planes] : aPlanes )
    {
        for( int p : planes )
            under[p].push_back( layer );
    }

    if( under.empty() )
        return;

    auto netName = [&]( int aCode )
    {
        NETINFO_ITEM* n = aBoard.FindNet( aCode );
        return n && aCode > 0 ? str( n->GetNetname() ) : std::string( "no net" );
    };
    auto layerName = [&]( int aLayer ) { return str( aBoard.GetLayerName( PCB_LAYER_ID( aLayer ) ) ); };

    netnames::GLOBS limits;
    double          shortest = LISTED;

    for( const auto& [g, v] : aReq.plane_slot() )
    {
        limits.add( g, v );
        shortest = std::min( shortest, v * 1e6 );
    }

    // ---- the holes, and the BGAs' fields
    std::vector<HOLE> holes;
    std::vector<BGA>  bgas;

    for( const PCB_TRACK* t : aBoard.Tracks() )
    {
        if( t->Type() == PCB_VIA_T )
            holes.push_back( { t->GetPosition(), t->GetNetCode(), true, t->GetLayerSet() & LSET::AllCuMask(),
                               static_cast<const PCB_VIA*>( t )->GetWidth( t->GetLayer() ) / 2.0, (double) t->GetOwnClearance( t->GetLayer() ) } );
    }

    for( const FOOTPRINT* fp : aBoard.Footprints() )
    {
        BOX2I box;
        bool  first = true;

        for( const PAD* pad : fp->Pads() )
        {
            if( first )
                box = BOX2I( pad->GetPosition(), VECTOR2I( 0, 0 ) );
            else
                box.Merge( pad->GetPosition() );

            first = false;

            if( pad->GetDrillSize().x > 0 )
            {
                const bool   bare = pad->GetAttribute() == PAD_ATTRIB::NPTH;
                const double r = std::max( { pad->GetDrillSize().x, pad->GetDrillSize().y, bare ? 0 : pad->GetSize( F_Cu ).x,
                                             bare ? 0 : pad->GetSize( F_Cu ).y } ) / 2.0;
                holes.push_back( { pad->GetPosition(), pad->GetNetCode(), false, LSET::AllCuMask(), r, (double) pad->GetOwnClearance( F_Cu ) } );
            }
        }

        if( fp->GetFPID().GetLibItemName().wx_str().Upper().Contains( wxS( "BGA" ) ) )
            bgas.push_back( { str( fp->GetReference() ), box } );
    }

    if( holes.size() < 2 )
        return;

    // by x, so a hole's neighbours are next to it
    std::sort( holes.begin(), holes.end(), []( const HOLE& a, const HOLE& b ) { return a.pos.x != b.pos.x ? a.pos.x < b.pos.x : a.pos.y < b.pos.y; } );

    std::vector<SLOT> slots;

    for( const auto& [layer, signals] : under )
    {
        auto f = aFills.find( layer );

        if( f == aFills.end() )
            continue;

        const LAYER_FILLS& fills = f->second;
        std::vector<const ZONE*> zones;
        std::set<int>            nets;   // plane nets on this layer

        for( const ZONE* z : aBoard.Zones() )
        {
            if( !z->GetIsRuleArea() && z->GetNetCode() > 0 && z->IsOnLayer( PCB_LAYER_ID( layer ) ) )
            {
                zones.push_back( z );
                nets.insert( z->GetNetCode() );
            }
        }

        // whose copper would be where each hole is: the zone of the highest priority there (outside
        // every outline no hole took the plane's copper away)
        std::vector<const ZONE*> owner( holes.size(), nullptr );

        for( size_t i = 0; i < holes.size(); i++ )
        {
            for( const ZONE* z : zones )
            {
                if( ( !owner[i] || z->GetAssignedPriority() > owner[i]->GetAssignedPriority() ) && z->GetBoundingBox().Contains( holes[i].pos )
                    && z->Outline()->Contains( holes[i].pos ) )
                    owner[i] = z;
            }
        }

        for( int net : nets )
        {
            // each hole of another net in the plane: how far its nearest copper is
            std::vector<int>    in;
            std::vector<double> clear;
            double              widest = 0;

            for( int i = 0; i < (int) holes.size(); i++ )
            {
                const HOLE& h = holes[i];

                if( h.net == net || !h.layers.Contains( PCB_LAYER_ID( layer ) ) )
                    continue;

                if( !owner[i] || owner[i]->GetNetCode() != net )
                    continue;

                const double zoneClearance = owner[i]->GetLocalClearance().value_or( 0 );

                // what this hole keeps clear: the distance to the copper there is, at most its own
                // clearance (inside a wider gap the rest is not its doing)
                const double own = h.radius + std::max( { zoneClearance, h.clearance, 0.3e6 } ) + SLIVER;
                const double found = fills.nearest( net, h.pos, own );
                const double c = found < 0 ? own - SLIVER : found;

                in.push_back( i );
                clear.push_back( c );
                widest = std::max( widest, c );
            }

            // ---- the pairs with no copper of the plane between them, and some on both sides
            std::vector<LINK> links;
            std::vector<int>  parent( in.size() );
            std::iota( parent.begin(), parent.end(), 0 );

            auto root = [&]( int i )
            {
                while( parent[i] != i )
                    i = parent[i] = parent[parent[i]];

                return i;
            };

            std::vector<double> ts;

            for( int i = 0; i < (int) in.size(); i++ )
            {
                for( int j = i + 1; j < (int) in.size(); j++ )
                {
                    const VECTOR2I a = holes[in[i]].pos, b = holes[in[j]].pos;

                    if( b.x - a.x > clear[i] + widest + SLIVER )
                        break;

                    const double d = ( b - a ).EuclideanNorm();

                    if( d < 1 || d > clear[i] + clear[j] + SLIVER )
                        continue;

                    ts.clear();
                    fills.cuts( a, b, ts, net );

                    if( !ts.empty() )
                        continue;

                    // (copper of another pour between them, or of this one all along: a fill gone stale)
                    const VECTOR2I mid = a + ( b - a ) / 2;

                    if( fills.any( mid ) )
                        continue;

                    const VECTOR2D across = VECTOR2D( -( b.y - a.y ), b.x - a.x ) * ( REACH / d );
                    bool           both = true;

                    for( int side : { 1, -1 } )
                    {
                        ts.clear();
                        fills.cuts( mid, mid + VECTOR2I( across * side ), ts, net );
                        both = both && !ts.empty();
                    }

                    if( !both )
                        continue;

                    links.push_back( { i, j, clear[i], clear[j] } );
                    parent[root( i )] = root( j );
                }
            }

            // ---- what is joined, as slots
            std::map<int, std::vector<LINK>> joined;

            for( const LINK& l : links )
                joined[root( l.a )].push_back( { in[l.a], in[l.b], l.ca, l.cb } );

            for( auto& [r, list] : joined )
            {
                std::map<int, double> of;   // hole -> clear

                for( const LINK& l : list )
                {
                    of[l.a] = l.ca;
                    of[l.b] = l.cb;
                }

                SLOT s;
                s.net = net;
                s.layers = { layer };
                s.links = list;

                for( const auto& [h, c] : of )
                    s.holes.push_back( h );

                for( auto p = of.begin(); p != of.end(); ++p )
                {
                    for( auto q = std::next( p ); q != of.end(); ++q )
                    {
                        const double len = ( holes[p->first].pos - holes[q->first].pos ).EuclideanNorm() + p->second + q->second;

                        if( len > s.length )
                        {
                            s.length = len;
                            s.from = holes[p->first].pos;
                            s.to = holes[q->first].pos;
                        }
                    }
                }

                if( s.length < shortest )
                    continue;

                // across: how far the clearance holes reach to either side of the line end to end
                const VECTOR2D dir = VECTOR2D( s.to - s.from ).Resize( 1.0 );
                double         left = 0, right = 0;

                for( const auto& [h, c] : of )
                {
                    const VECTOR2D v = VECTOR2D( holes[h].pos - s.from );
                    const double   off = v.x * dir.y - v.y * dir.x;
                    left = std::max( left, off + c );
                    right = std::max( right, c - off );
                }

                s.width = left + right;

                // the same holes on another layer of the same plane net: one slot on both
                SLOT* same = nullptr;

                for( SLOT& o : slots )
                {
                    if( o.net != net )
                        continue;

                    std::vector<int> both;
                    std::set_intersection( o.holes.begin(), o.holes.end(), s.holes.begin(), s.holes.end(), std::back_inserter( both ) );

                    if( 2 * both.size() > std::max( o.holes.size(), s.holes.size() ) )
                        same = &o;
                }

                if( same )
                {
                    s.layers = same->layers;
                    s.layers.push_back( layer );

                    if( s.length > same->length )
                        *same = s;
                    else
                        same->layers = s.layers;
                }
                else
                {
                    slots.push_back( s );
                }
            }
        }
    }

    // ---- where they are: a BGA's field; the signal tracks across them
    std::set<int> zoneNets;

    for( const ZONE* z : aBoard.Zones() )
    {
        if( !z->GetIsRuleArea() )
            zoneNets.insert( z->GetNetCode() );
    }

    for( SLOT& s : slots )
    {
        for( const BGA& b : bgas )
        {
            const size_t inside = std::count_if( s.holes.begin(), s.holes.end(), [&]( int h ) { return b.box.Contains( holes[h].pos ); } );

            if( 2 * inside > s.holes.size() )
                s.bga = b.ref;
        }
    }

    for( const PCB_TRACK* t : aBoard.Tracks() )
    {
        if( slots.empty() )
            break;

        const int net = t->GetNetCode();

        if( t->Type() == PCB_VIA_T || net <= 0 || zoneNets.count( net ) )
            continue;

        std::vector<SEG> segs;

        if( t->Type() == PCB_ARC_T )
        {
            const VECTOR2I mid = static_cast<const PCB_ARC*>( t )->GetMid();
            segs = { SEG( t->GetStart(), mid ), SEG( mid, t->GetEnd() ) };
        }
        else
        {
            segs = { SEG( t->GetStart(), t->GetEnd() ) };
        }

        for( SLOT& s : slots )
        {
            const bool over = std::any_of( s.layers.begin(), s.layers.end(), [&]( int l )
                                           { return std::count( under[l].begin(), under[l].end(), (int) t->GetLayer() ) > 0; } );

            if( !over || net == s.net || s.crossing.count( net ) )
                continue;

            for( const LINK& l : s.links )
            {
                const HOLE &a = holes[l.a], &b = holes[l.b];
                const SEG   link( a.pos, b.pos );

                for( const SEG& seg : segs )
                {
                    const OPT_VECTOR2I x = seg.Intersect( link );

                    // (a track that leaves one of these very holes does not cross the slot there)
                    if( !x || ( a.net == net && ( *x - a.pos ).EuclideanNorm() < l.ca ) || ( b.net == net && ( *x - b.pos ).EuclideanNorm() < l.cb ) )
                        continue;

                    s.crossing.insert( net );
                    s.crossingLayers.insert( t->GetLayer() );
                }
            }
        }
    }

    // supply tracks are no signals
    for( SLOT& s : slots )
        std::erase_if( s.crossing, [&]( int n ) { return netnames::SupplyName( netName( n ) ); } );

    std::sort( slots.begin(), slots.end(), []( const SLOT& a, const SLOT& b ) { return a.length > b.length; } );

    // ---- the answer
    auto line = [&]( const char* aSeverity, const std::string& aMsg, const SLOT* aSlot = nullptr )
    {
        BoardAuditFinding* f = aOut.add_findings();
        f->set_category( "plane_slot" );
        f->set_severity( aSeverity );
        f->set_message( aMsg );

        if( aSlot )
        {
            const VECTOR2I mid = aSlot->from + ( aSlot->to - aSlot->from ) / 2;
            f->mutable_at()->set_x( mid.x );
            f->mutable_at()->set_y( mid.y );
        }
    };

    auto few = [&]( const std::set<int>& aNets )
    {
        std::string s;
        size_t      n = 0;

        for( int code : aNets )
        {
            if( n++ < 3 )
                s += ( n > 1 ? ", " : "" ) + netName( code );
        }

        return s + ( n > 3 ? " +" + std::to_string( n - 3 ) : "" );
    };

    auto row = [&]( const SLOT& s )
    {
        std::string   layers, over;
        std::set<int> nets;
        int           vias = 0;

        for( int l : s.layers )
            layers += ( layers.empty() ? "" : ", " ) + layerName( l );

        for( int l : s.crossingLayers )
            over += ( over.empty() ? "" : ", " ) + layerName( l );

        for( int h : s.holes )
        {
            nets.insert( holes[h].net );
            vias += holes[h].via;
        }

        const int pads = (int) s.holes.size() - vias;
        return netName( s.net ) + " (" + layers + "): " + mm( s.length ) + " mm long, " + mm( s.width ) + " mm wide, " + at( s.from ) + " to "
               + at( s.to ) + ", " + ( vias ? std::to_string( vias ) + " via(s)" : "" ) + ( vias && pads ? " and " : "" )
               + ( pads ? std::to_string( pads ) + " pad(s)" : "" ) + " of " + few( nets )
               + ( s.bga.empty() ? "" : ", in " + s.bga + "'s field" )
               + ( s.crossing.empty() ? "; no signal track across it"
                                      : "; " + std::to_string( s.crossing.size() ) + " signal net(s) across it on " + over + ": " + few( s.crossing ) );
    };

    const size_t      rowLimit = aReq.plane_limit() > 0 ? aReq.plane_limit() : 10;
    const std::string what = "where the clearance holes of a row run together";
    const size_t      listed = std::count_if( slots.begin(), slots.end(), []( const SLOT& s ) { return s.length >= LISTED; } );
    aOut.set_plane_slots( (int) listed );

    if( limits.empty() )
    {
        if( slots.empty() )
        {
            line( "info", "no slot of " + mm( LISTED ) + " mm or more in the planes " + what );
            return;
        }

        const size_t inBga = std::count_if( slots.begin(), slots.end(), []( const SLOT& s ) { return !s.bga.empty(); } );
        const bool   rows = aReq.plane_limit() > 0;
        std::string  head = std::to_string( slots.size() ) + " slot(s) of " + mm( LISTED ) + " mm or more in the planes " + what
                            + ( inBga ? ", " + std::to_string( inBga ) + " in a BGA's field" : "" );

        if( !rows )
        {
            head += ". The longest: " + row( slots[0] );

            // (a BGA's field often has no way round: the longest elsewhere is the one to look at)
            if( !slots[0].bga.empty() )
            {
                auto out = std::find_if( slots.begin(), slots.end(), []( const SLOT& s ) { return s.bga.empty(); } );

                if( out != slots.end() )
                    head += ". Outside a BGA's field: " + row( *out );
            }
        }

        line( "info", head + ". No verdicts: judge them, or pass plane_slot {plane net glob: mm}" + ( rows ? "" : "; all: plane_limit" ),
              rows ? nullptr : &slots[0] );

        for( size_t i = 0; rows && i < slots.size() && i < rowLimit; i++ )
            line( "info", row( slots[i] ), &slots[i] );

        if( rows && slots.size() > rowLimit )
            line( "info", std::to_string( slots.size() - rowLimit ) + " more (plane_limit)" );

        return;
    }

    // the agent's limits, by the plane's net: a count line per rule, passing or not, then the longest
    std::map<const netnames::GLOBS::GLOB*, std::vector<const SLOT*>> over;
    std::map<const netnames::GLOBS::GLOB*, std::set<int>>            judged;

    for( const auto& [layer, signals] : under )
    {
        if( auto f = aFills.find( layer ); f != aFills.end() )
        {
            for( const fills::FILL& fill : f->second.fills )
            {
                if( const auto* g = limits.match( netName( fill.net ) ) )
                    judged[g].insert( fill.net );
            }
        }
    }

    for( const SLOT& s : slots )
    {
        if( const auto* g = limits.match( netName( s.net ) ); g && s.length > g->value * 1e6 )
            over[g].push_back( &s );
    }

    std::vector<const netnames::GLOBS::GLOB*> rules;

    for( const netnames::GLOBS::GLOB& g : limits.list )
        rules.push_back( &g );

    std::sort( rules.begin(), rules.end(), []( const auto* a, const auto* b ) { return a->value != b->value ? a->value < b->value : a->pattern < b->pattern; } );
    size_t budget = 3 * rowLimit;

    for( const auto* g : rules )
    {
        const std::vector<const SLOT*>& bad = over[g];

        if( judged[g].empty() )
        {
            line( "warning", "plane_slot: no plane net matches " + g->pattern );
            continue;
        }

        const size_t inBga = std::count_if( bad.begin(), bad.end(), []( const SLOT* s ) { return !s->bga.empty(); } );
        line( bad.empty() ? "info" : "warning",
              g->pattern + " (max " + mm( g->value * 1e6 ) + " mm): " + std::to_string( judged[g].size() ) + " plane net(s) judged, "
                      + ( bad.empty() ? std::string( "all within" )
                                      : std::to_string( bad.size() ) + " slot(s) over" + ( inBga ? ", " + std::to_string( inBga ) + " in a BGA's field" : "" ) ) );

        size_t shown = 0;

        for( ; shown < bad.size() && shown < rowLimit && budget > 0; shown++, budget-- )
            line( "warning", row( *bad[shown] ), bad[shown] );

        if( shown < bad.size() )
            line( "warning", std::to_string( bad.size() - shown ) + " more over for " + g->pattern + " (plane_limit)" );
    }
}

} // namespace kicadd
