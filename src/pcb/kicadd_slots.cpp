/*
 * KiCadD: slots in the planes made by holes in a row. See kicadd_slots.h.
 *
 * This file is part of KiCadD and is licensed GPL-3.0-or-later, like KiCad.
 */

#include "pcb/kicadd_slots.h"
#include "pcb/kicadd_netnames.h"

#include <board.h>
#include <board_design_settings.h>
#include <drc/drc_engine.h>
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
constexpr double CROSSED = 5e6;   // a slot a signal crosses comes first from this length on
constexpr double REACH = 5e6;     // how far the plane's copper may be on either side
constexpr double SLIVER = 0.3e6;  // between two clearance holes that nearly touch: too thin to be filled
constexpr double THIN = 0.5e6;    // without plane_web: rows with up to this much copper between the holes ...
constexpr double THIN_ROW = 10e6; // ... and at least this long (three times their width: a row, not a
                                  // field of vias) are named, not listed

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
    const PAD* pad = nullptr;
};

struct LINK
{
    int    a, b;      // holes
    double ca, cb;    // the radius each keeps clear of the plane
    double pitch;     // centre to centre
    double web;       // the plane's copper left on the line between them
    bool   solid;     // none at all, and neither hole the plane's own: a slot whatever plane_web is
};

struct SLOT
{
    int                net = 0;        // the plane's
    std::vector<int>   layers;
    std::vector<int>   holes;          // sorted; those of other nets
    int                own = 0;        // pads of the plane's own net in the row (their thermal relief)
    std::vector<LINK>  links;
    VECTOR2I           from, to;       // the two holes farthest apart
    double             length = 0, width = 0;
    std::string        bga;
    std::set<int>      crossing;       // signal nets
    std::set<int>      crossingLayers;
    std::set<int>      beside;         // signal nets that cross it next to a hole of their own
    std::vector<SLOT>  others;         // the same holes in planes of other nets

    /// a signal's return current goes round a slot worth the name: these come first
    bool first() const { return !crossing.empty() && length >= CROSSED; }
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
                holes.push_back( { pad->GetPosition(), pad->GetNetCode(), false, LSET::AllCuMask(), r, (double) pad->GetOwnClearance( F_Cu ), pad } );
            }
        }

        if( fp->GetFPID().GetLibItemName().wx_str().Upper().Contains( wxS( "BGA" ) ) )
            bgas.push_back( { str( fp->GetReference() ), box } );
    }

    if( holes.size() < 2 )
        return;

    // by x, so a hole's neighbours are next to it
    std::sort( holes.begin(), holes.end(), []( const HOLE& a, const HOLE& b ) { return a.pos.x != b.pos.x ? a.pos.x < b.pos.x : a.pos.y < b.pos.y; } );

    // a pad's thermal gap as the zone filler takes it (ZONE::GetThermalReliefGap( pad ) is 0 for a pad
    // with no gap of its own)
    auto reliefGap = [&]( const PAD& aPad, const ZONE& aZone, PCB_LAYER_ID aLayer ) -> double
    {
        if( const std::shared_ptr<DRC_ENGINE>& engine = aBoard.GetDesignSettings().m_DRCEngine )
        {
            const DRC_CONSTRAINT c = engine->EvalRules( THERMAL_RELIEF_GAP_CONSTRAINT, &aPad, &aZone, aLayer );

            if( c.GetValue().HasMin() )
                return c.GetValue().Min();
        }

        return aPad.GetLocalThermalGapOverride().value_or( aZone.GetThermalReliefGap() );
    };

    // how much copper between two holes still makes them one row: what is asked, and what is named
    const double asked = std::max( 0.0, aReq.plane_web() * 1e6 );
    const double widestWeb = asked > 0 ? asked : THIN;

    std::vector<SLOT> slots, thin;   // thin: without plane_web, the long rows with thin copper in them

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
            // each hole of another net in the plane: how far its nearest copper is. The plane's own pads
            // with a thermal relief are in the row too (a GND pin in a header): a ring with spokes
            std::vector<int>    in;
            std::vector<double> clear;
            double              widest = 0;

            for( int i = 0; i < (int) holes.size(); i++ )
            {
                const HOLE& h = holes[i];

                if( !h.layers.Contains( PCB_LAYER_ID( layer ) ) || !owner[i] || owner[i]->GetNetCode() != net )
                    continue;

                if( h.net == net )
                {
                    if( !h.pad )
                        continue;

                    // a relief: bare for a quarter of the way round, or more (else joined solid)
                    const double gap = reliefGap( *h.pad, *owner[i], PCB_LAYER_ID( layer ) );
                    int          bare = 0;

                    for( int k = 0; k < 16; k++ )
                    {
                        const double turn = ( k + 0.5 ) * M_PI / 8, r = h.radius + gap / 2;
                        bare += !fills.over( net, h.pos + VECTOR2I( KiROUND( r * std::cos( turn ) ), KiROUND( r * std::sin( turn ) ) ) );
                    }

                    if( bare < 4 )
                        continue;

                    in.push_back( i );
                    clear.push_back( h.radius + gap );
                    widest = std::max( widest, clear.back() );
                    continue;
                }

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

            // ---- the pairs with no copper of the plane between them, or little, and some on both sides
            std::vector<LINK>   links;
            std::vector<double> ts;

            for( int i = 0; i < (int) in.size(); i++ )
            {
                for( int j = i + 1; j < (int) in.size(); j++ )
                {
                    const HOLE& ha = holes[in[i]];
                    const HOLE& hb = holes[in[j]];
                    VECTOR2I    a = ha.pos, b = hb.pos;

                    if( b.x - a.x > clear[i] + widest + SLIVER + widestWeb )
                        break;

                    const double d = ( b - a ).EuclideanNorm();

                    if( d < 1 || d > clear[i] + clear[j] + SLIVER + widestWeb )
                        continue;

                    const VECTOR2D along = VECTOR2D( b - a ) / d;

                    // two of the plane's own whose rings run together: nothing between but their spokes
                    const bool rings = ha.net == net && hb.net == net && d <= clear[i] + clear[j];

                    // up to the ring of the plane's own pad: a spoke in it is no copper between the holes
                    if( ha.net == net )
                        a += VECTOR2I( along * clear[i] );

                    if( hb.net == net )
                        b -= VECTOR2I( along * clear[j] );

                    ts.clear();

                    if( !rings )
                        fills.cuts( a, b, ts, net );

                    const VECTOR2I mid = a + ( b - a ) / 2;
                    const bool     none = ts.empty();

                    // (copper of another pour between them, or of this one all along: a fill gone stale)
                    if( none && ( d > clear[i] + clear[j] + SLIVER || ( !rings && fills.any( mid ) ) ) )
                        continue;

                    const double web = none ? 0 : fills.copper( net, a, b, ts );

                    if( web > widestWeb )
                        continue;

                    const double   past = none ? 0 : std::max( clear[i], clear[j] );
                    const VECTOR2D across = VECTOR2D( -along.y, along.x );
                    bool           both = true;

                    for( int side : { 1, -1 } )
                    {
                        if( !both || past >= REACH )
                        {
                            both = false;
                            break;
                        }

                        const VECTOR2I from = mid + VECTOR2I( across * ( side * past ) ), to = mid + VECTOR2I( across * ( side * REACH ) );
                        ts.clear();
                        fills.cuts( from, to, ts, net );

                        // the copper between the holes reaches out past them: there it is to be the plane
                        both = both && ( !ts.empty() || ( !none && fills.over( net, from ) ) );
                    }

                    if( both )
                        links.push_back( { in[i], in[j], clear[i], clear[j], d, web, none && ha.net != net && hb.net != net } );
                }
            }

            // ---- what is joined, as slots: with up to aWeb of copper left between two holes (0: none)
            auto join = [&]( double aWeb, double aShortest, std::vector<SLOT>& aSlots )
            {
                std::vector<LINK> use;

                for( const LINK& l : links )
                {
                    if( l.solid || ( aWeb > 0 && l.web <= aWeb ) )
                        use.push_back( l );
                }

                // a row does not end in the plane's own pads: they are no obstacle of their own
                for( bool trimmed = true; trimmed; )
                {
                    std::map<int, int> degree;

                    for( const LINK& l : use )
                    {
                        degree[l.a]++;
                        degree[l.b]++;
                    }

                    auto end = [&]( int h ) { return holes[h].net == net && degree[h] < 2; };
                    trimmed = std::erase_if( use, [&]( const LINK& l ) { return end( l.a ) || end( l.b ); } ) > 0;
                }

                std::map<int, int> parent;

                auto root = [&]( int h )
                {
                    parent.try_emplace( h, h );

                    while( parent[h] != h )
                        h = parent[h] = parent[parent[h]];

                    return h;
                };

                for( const LINK& l : use )
                    parent[root( l.a )] = root( l.b );

                std::map<int, std::vector<LINK>> joined;

                for( const LINK& l : use )
                    joined[root( l.a )].push_back( l );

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
                    {
                        if( holes[h].net == net )
                            s.own++;
                        else
                            s.holes.push_back( h );
                    }

                    if( s.holes.size() < 2 )
                        continue;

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

                    if( s.length < aShortest )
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

                    for( SLOT& o : aSlots )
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
                        aSlots.push_back( s );
                    }
                }
            };

            join( asked, shortest, slots );

            if( asked <= 0 )
                join( THIN, THIN_ROW, thin );
        }
    }

    // named only when it is a row, and news: not a slot listed anyway with a hole or two more
    std::erase_if( thin, [&]( const SLOT& t )
                   {
                       return 3 * t.width > t.length || std::any_of( slots.begin(), slots.end(), [&]( const SLOT& o )
                                           {
                                               std::vector<int> both;
                                               std::set_intersection( o.holes.begin(), o.holes.end(), t.holes.begin(), t.holes.end(), std::back_inserter( both ) );
                                               return o.net == t.net && 2 * both.size() > t.holes.size();
                                           } );
                   } );

    // ---- where they are: a BGA's field; the signal tracks across them
    std::set<int> zoneNets;

    for( const ZONE* z : aBoard.Zones() )
    {
        if( !z->GetIsRuleArea() )
            zoneNets.insert( z->GetNetCode() );
    }

    std::vector<SLOT*> all;

    for( std::vector<SLOT>* list : { &slots, &thin } )
    {
        for( SLOT& s : *list )
            all.push_back( &s );
    }

    for( SLOT* p : all )
    {
        SLOT& s = *p;

        for( const BGA& b : bgas )
        {
            const size_t inside = std::count_if( s.holes.begin(), s.holes.end(), [&]( int h ) { return b.box.Contains( holes[h].pos ); } );

            if( 2 * inside > s.holes.size() )
                s.bga = b.ref;
        }
    }

    for( const PCB_TRACK* t : aBoard.Tracks() )
    {
        if( all.empty() )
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

        for( SLOT* p : all )
        {
            SLOT&      s = *p;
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

                    // between its own via or pin and the next hole: that is where it goes in, not over
                    if( a.net == net || b.net == net )
                    {
                        s.beside.insert( net );
                        continue;
                    }

                    s.crossing.insert( net );
                    s.crossingLayers.insert( t->GetLayer() );
                }
            }
        }
    }

    // supply tracks are no signals
    for( SLOT* s : all )
    {
        std::erase_if( s->crossing, [&]( int n ) { return netnames::SupplyName( netName( n ) ); } );
        std::erase_if( s->beside, [&]( int n ) { return s->crossing.count( n ) || netnames::SupplyName( netName( n ) ); } );
    }

    for( std::vector<SLOT>* list : { &slots, &thin } )
    {
        // the same holes in the planes of several nets (GND and +3V3): one row, the longest says it
        std::stable_sort( list->begin(), list->end(), []( const SLOT& a, const SLOT& b ) { return a.length > b.length; } );
        std::vector<SLOT> rows;

        for( SLOT& s : *list )
        {
            auto same = std::find_if( rows.begin(), rows.end(), [&]( const SLOT& o )
                                      {
                                          if( o.net == s.net || std::any_of( o.others.begin(), o.others.end(), [&]( const SLOT& x ) { return x.net == s.net; } ) )
                                              return false;

                                          std::vector<int> both;
                                          std::set_intersection( o.holes.begin(), o.holes.end(), s.holes.begin(), s.holes.end(), std::back_inserter( both ) );
                                          return 2 * both.size() > std::max( o.holes.size(), s.holes.size() );
                                      } );

            if( same == rows.end() )
            {
                rows.push_back( std::move( s ) );
                continue;
            }

            same->crossing.insert( s.crossing.begin(), s.crossing.end() );
            same->crossingLayers.insert( s.crossingLayers.begin(), s.crossingLayers.end() );
            same->beside.insert( s.beside.begin(), s.beside.end() );
            std::erase_if( same->beside, [&]( int n ) { return same->crossing.count( n ) > 0; } );
            same->others.push_back( std::move( s ) );
        }

        *list = std::move( rows );

        // those a signal crosses first, then by length
        std::stable_sort( list->begin(), list->end(), []( const SLOT& a, const SLOT& b )
                          { return a.first() != b.first() ? a.first() : a.length > b.length; } );
    }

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

    auto layersOf = [&]( const SLOT& s )
    {
        std::string layers;

        for( int l : s.layers )
            layers += ( layers.empty() ? "" : ", " ) + layerName( l );

        return netName( s.net ) + " (" + layers + ")";
    };

    // the copper between the holes, where there is any
    auto left = [&]( const SLOT& s )
    {
        double least = 1e12, most = 0, webs = 0, pitches = 0;

        for( const LINK& l : s.links )
        {
            least = std::min( least, l.web );
            most = std::max( most, l.web );
            webs += l.web;
            pitches += l.pitch;
        }

        if( most <= 0 )
            return std::string();

        return ", " + ( most - least < 0.02e6 ? mm( most ) : mm( least ) + " to " + mm( most ) ) + " mm of copper left between them ("
               + std::to_string( (int) std::lround( 100 * webs / pitches ) ) + "%)";
    };

    auto row = [&]( const SLOT& s )
    {
        std::string   over;
        std::set<int> nets;
        int           vias = 0;

        for( int l : s.crossingLayers )
            over += ( over.empty() ? "" : ", " ) + layerName( l );

        for( int h : s.holes )
        {
            nets.insert( holes[h].net );
            vias += holes[h].via;
        }

        const int   pads = (int) s.holes.size() - vias;
        std::string text = layersOf( s ) + ": " + mm( s.length ) + " mm long, " + mm( s.width ) + " mm wide, " + at( s.from ) + " to "
                           + at( s.to ) + ", " + ( vias ? std::to_string( vias ) + " via(s)" : "" ) + ( vias && pads ? " and " : "" )
                           + ( pads ? std::to_string( pads ) + " pad(s)" : "" ) + " of " + few( nets )
                           + ( s.own ? " (and " + std::to_string( s.own ) + " of " + netName( s.net ) + "'s own, thermal relief)" : "" ) + left( s )
                           + ( s.bga.empty() ? "" : ", in " + s.bga + "'s field" )
                           + ( s.crossing.empty() ? "; no signal track across it"
                                                  : "; " + std::to_string( s.crossing.size() ) + " signal net(s) across it on " + over + ": " + few( s.crossing ) )
                           + ( s.beside.empty() ? "" : "; next to a hole of their own: " + few( s.beside ) );

        for( const SLOT& o : s.others )
            text += "; the same holes in " + layersOf( o ) + ": " + mm( o.length ) + " mm" + left( o );

        return text;
    };

    const size_t      rowLimit = aReq.plane_limit() > 0 ? aReq.plane_limit() : 10;
    const std::string what = "where the clearance holes of a row run together"
                             + ( asked > 0 ? " or leave up to " + mm( asked ) + " mm of copper between them" : std::string() );

    // a row of test points or header pins leaves thin copper between its holes: no slot, but named
    auto sayThin = [&]()
    {
        if( !thin.empty() )
            line( "info", "not counted: " + std::to_string( thin.size() ) + " row(s) of " + mm( THIN_ROW ) + " mm or more with thin copper left between the holes (up to "
                                  + mm( THIN ) + " mm). The longest" + ( thin[0].first() ? " with a signal across it" : "" ) + ": " + row( thin[0] )
                                  + ". All: plane_web " + mm( THIN ), &thin[0] );
    };

    const size_t      listed = std::count_if( slots.begin(), slots.end(), []( const SLOT& s ) { return s.length >= LISTED; } );
    aOut.set_plane_slots( (int) listed );

    if( limits.empty() )
    {
        if( slots.empty() )
        {
            line( "info", "no slot of " + mm( LISTED ) + " mm or more in the planes " + what );
            sayThin();
            return;
        }

        const size_t inBga = std::count_if( slots.begin(), slots.end(), []( const SLOT& s ) { return !s.bga.empty(); } );
        const size_t crossed = std::count_if( slots.begin(), slots.end(), []( const SLOT& s ) { return !s.crossing.empty(); } );
        const size_t first = std::count_if( slots.begin(), slots.end(), []( const SLOT& s ) { return s.first(); } );
        const bool   rows = aReq.plane_limit() > 0;
        std::string  head = std::to_string( slots.size() ) + " slot(s) of " + mm( LISTED ) + " mm or more in the planes " + what
                            + ( inBga ? ", " + std::to_string( inBga ) + " in a BGA's field" : "" ) + ", "
                            + ( crossed ? std::to_string( crossed ) : "none" ) + " with a signal track across"
                            + ( crossed ? " (" + ( first ? std::to_string( first ) : std::string( "none" ) ) + " of them " + mm( CROSSED ) + " mm or longer)" : "" );

        if( !rows )
        {
            head += std::string( ". The longest" ) + ( first ? " of these" : "" ) + ": " + row( slots[0] );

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

        sayThin();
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
        std::set<const netnames::GLOBS::GLOB*> by;   // once per rule, whichever of its planes is over it

        auto judge = [&]( const SLOT& o )
        {
            if( const auto* g = limits.match( netName( o.net ) ); g && o.length > g->value * 1e6 && by.insert( g ).second )
                over[g].push_back( &s );
        };

        judge( s );

        for( const SLOT& o : s.others )
            judge( o );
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

    sayThin();
}

} // namespace kicadd
